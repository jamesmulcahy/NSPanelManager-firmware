#include <NetworkManager.hpp>
#include <PanelRestart.hpp>
#include <ConfigManager.hpp>
#include <MqttManager.hpp>
#include <iterator>
#include <EspMqttTransport.hpp>
#include <MqttDisconnectLog.hpp>
#include <MqttOutbound.hpp>
#include <MqttSubscriptions.hpp>
#include <PanelMetrics.hpp>
#include <PsramTask.hpp>
#include <NSPM_ConfigManager.hpp>
#include <WiFiManager.hpp>
#include <esp_log.h>
#include <esp_netif.h>
#include <JsonParse.hpp>
#include <nlohmann/json.hpp>
#include <algorithm>
#include <esp_heap_caps.h>
#include <esp_timer.h>
#include <esp_tls_errors.h>
#include <esp_transport.h>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <lwip/sockets.h>
#include <errno.h>

// Defined here, not `static inline` in the header: see check_static_init.py.
std::string MqttManager::_state_topic;
std::string MqttManager::_last_will_message;
std::string MqttManager::_online_status_message;

// SUBSCRIBEs allowed to be awaiting a SUBACK at once. esp_mqtt_client_subscribe_single() holds
// esp-mqtt's internal API lock across its socket write, and the MQTT client task needs that same
// lock to read from the socket. While we are sending, nothing can be received — including the
// SUBACKs we are waiting for. Keeping few in flight bounds how long a stalled write can lock the
// client task out.
#define SUBSCRIBE_MAX_IN_FLIGHT 4
// Timeout handed to esp-mqtt for a single network operation. Set explicitly rather than left at 0
// (which makes esp-mqtt substitute its own MQTT_NETWORK_TIMEOUT_MS) because SUBACK_TIMEOUT_MS is
// derived from it and that default lives in a header private to the component.
#define MQTT_WRITE_TIMEOUT_MS 10000
// Resend a SUBSCRIBE that has not been acknowledged after this long. A stalled write blocks the
// MQTT client task for a whole MQTT_WRITE_TIMEOUT_MS, so this has to outlast a full set of
// in-flight writes stalling back to back — otherwise every in-flight SUBSCRIBE expires at once and
// one slow write becomes a self-sustaining resend storm.
#define SUBACK_TIMEOUT_MS 60000
static_assert(SUBACK_TIMEOUT_MS > SUBSCRIBE_MAX_IN_FLIGHT * MQTT_WRITE_TIMEOUT_MS,
              "SUBACK_TIMEOUT_MS must outlast SUBSCRIBE_MAX_IN_FLIGHT stalled writes, or a single "
              "slow write expires every in-flight SUBSCRIBE and triggers a resend storm");
// Backoff after a failed SUBSCRIBE doubles from 1s up to this limit.
#define SUBSCRIBE_MAX_BACKOFF_MS 30000
// Number of unmatched SUBACKs/UNSUBACKs to remember (see Subscriptions::_remember_early_ack). Never
// needs to hold more than SUBSCRIBE_MAX_IN_FLIGHT of them, with room to spare.
#define EARLY_ACKS_MAX 32
// Retained values that take at least this long to arrive after subscribe() are logged at INFO rather than DEBUG,
// so panels that only log INFO and above still report slow page switches.
#define SUBSCRIBE_LATENCY_INFO_MS 250

void MqttManager::_record_handler_duration(int id, int64_t elapsed_us) {
  PanelMetrics::mqtt_handler_duration[id].observe_us(elapsed_us);
}

// Handle of the subscription task, notified whenever there is work to do.
static TaskHandle_t manage_subscriptions_task_handle = NULL;

static void wake_subscriptions() {
  if (manage_subscriptions_task_handle != NULL) [[likely]] {
    xTaskNotifyGive(manage_subscriptions_task_handle);
  }
}

// Handle of the delivery task (mqtt_dispatch), notified whenever there are callbacks to run.
static TaskHandle_t dispatch_task_handle = NULL;

static void wake_dispatch() {
  if (dispatch_task_handle != NULL) [[likely]] {
    xTaskNotifyGive(dispatch_task_handle);
  }
}

// mqtt_dispatch's stack. Internal RAM: callbacks may write flash, and a task with a PSRAM stack
// must never touch flash. Watch nspanel_task_stack_unused_bytes{task="mqtt_dispatch"} as consumers move to it.
// Measured on a panel at 5 KB: a thermostat state decode left about 2.2 KB free (protobuf-c recurses per
// nested message), before the config moves here. nspanel_mqtt_handler_stack_peak_bytes says which handler is deepest.
#define DISPATCH_TASK_STACK 6144
// Below the MQTT client (10), so on_data() returns before its callbacks run, and above the page
// tasks (6), so a delivery is not held up behind drawing.
#define DISPATCH_TASK_PRIORITY 7
// How long to wait between attempts to publish the online status.
#define ONLINE_STATUS_RETRY_MS 5000

// Times each delivered callback in nspanel_mqtt_handler_duration_seconds, keyed by the metrics id
// passed to mqtt::subscribe() (a PanelMetrics::MqttHandler). An id out of range is not recorded.
static void record_callback_duration(int id, int64_t elapsed_us) {
  if (id >= 0 && id < PanelMetrics::HANDLER_COUNT) [[likely]] {
    PanelMetrics::mqtt_handler_duration[id].observe_us(elapsed_us);
  }
}

// Lowest free stack mqtt_dispatch has had so far, in bytes (uxTaskGetStackHighWaterMark() is in bytes on
// ESP-IDF). Only touched on mqtt_dispatch. Logged whenever a callback drives it lower, to find which
// consumer is the deepest.
static UBaseType_t dispatch_stack_low = UINT32_MAX;

static void log_dispatch_stack_after(int id, std::string_view topic) {
  UBaseType_t free_now = uxTaskGetStackHighWaterMark(NULL); // Read before logging: the log call uses stack.
  if (free_now >= dispatch_stack_low) [[likely]] {
    return;
  }
  UBaseType_t was = dispatch_stack_low;
  dispatch_stack_low = free_now;
  // Also a metric: lows set during the boot burst are often dropped from the log (queue full).
  if (id >= 0 && id < PanelMetrics::HANDLER_COUNT) [[likely]] {
    PanelMetrics::mqtt_handler_stack_peak[id].set_max(static_cast<int32_t>(DISPATCH_TASK_STACK - free_now));
  }
  ESP_LOGI("MqttManager", "mqtt_dispatch stack low %u B free after '%.*s' (id %d), was %u", static_cast<unsigned>(free_now),
           static_cast<int>(topic.size()), topic.data(), id, static_cast<unsigned>(was));
}

// Payloads, the cache and the per-filter bookkeeping. PSRAM, falling back to internal RAM.
static void *subscriptions_alloc(size_t size) {
  return heap_caps_malloc_prefer(size, 2, MALLOC_CAP_SPIRAM, MALLOC_CAP_DEFAULT);
}

static void subscriptions_log(mqtt::LogLevel level, const char *format, va_list args) {
  static const esp_log_level_t levels[] = {ESP_LOG_ERROR, ESP_LOG_WARN, ESP_LOG_INFO, ESP_LOG_DEBUG};
  esp_log_level_t esp_level = levels[static_cast<int>(level)];
  if (esp_level > LOG_LOCAL_LEVEL || esp_level > esp_log_level_get("MqttManager")) {
    return; // Not formatted at all, as with ESP_LOGx.
  }
  char line[160];
  vsnprintf(line, sizeof(line), format, args);
  ESP_LOG_LEVEL_LOCAL(esp_level, "MqttManager", "%s", line);
}

/**
 * Log how long the broker took to deliver the retained value of a newly subscribed topic, the first time
 * one arrives after subscribe() or a reconnect. Called on the MQTT client task.
 */
static void log_subscribe_latency(const mqtt::LatencyReport &found) {
  int64_t now = found.received_ms;
  int64_t total_ms = now - found.requested_ms;
  // sent_ms is the latest SUBSCRIBE, so with several attempts the queue figure includes the earlier ones.
  int64_t queued_ms = found.sent_ms - found.requested_ms;
  // sent_ms is stamped once esp_mqtt_client_subscribe_single() has returned, and a quick SUBACK can be
  // received on the MQTT task before then, so this can come out a millisecond or so negative.
  int64_t suback_ms = std::max<int64_t>(found.suback_ms - found.sent_ms, 0);
  LatencyHistogram *latency = PanelMetrics::subscribe_latency[found.after_reconnect ? PanelMetrics::CAUSE_RECONNECT : PanelMetrics::CAUSE_SUBSCRIBE];
  latency[PanelMetrics::STAGE_TOTAL].observe_ms(total_ms);
  latency[PanelMetrics::STAGE_QUEUED].observe_ms(queued_ms);
  if (found.suback_ms > 0) {
    latency[PanelMetrics::STAGE_SUBACK].observe_ms(suback_ms);
    latency[PanelMetrics::STAGE_DATA].observe_ms(now - found.suback_ms);
  }
  const char *cause = found.after_reconnect ? "reconnect" : "subscribe()";
  // Reconnects replay every topic at once, so only a slow subscribe() is worth an INFO line.
  esp_log_level_t level = (!found.after_reconnect && total_ms >= SUBSCRIBE_LATENCY_INFO_MS) ? ESP_LOG_INFO : ESP_LOG_DEBUG;
  int topic_len = static_cast<int>(found.topic.size());
  if (found.suback_ms > 0) {
    ESP_LOG_LEVEL_LOCAL(level, "MqttManager", "Retained value for '%.*s' arrived %lldms after %s (SUBSCRIBE sent +%lldms, SUBACK +%lldms, data +%lldms, %u attempt(s)).",
                        topic_len, found.topic.data(), total_ms, cause, queued_ms, suback_ms, now - found.suback_ms, found.attempts);
  } else {
    // The SUBACK has not been matched to this subscription yet (see the early acks in MqttSubscriptions).
    ESP_LOG_LEVEL_LOCAL(level, "MqttManager", "Retained value for '%.*s' arrived %lldms after %s (SUBSCRIBE sent +%lldms, data +%lldms, SUBACK not yet matched, %u attempt(s)).",
                        topic_len, found.topic.data(), total_ms, cause, queued_ms, now - found.sent_ms, found.attempts);
  }
}

static mqtt::Hooks subscriptions_hooks() {
  mqtt::Hooks hooks;
  hooks.now_us = &esp_timer_get_time;
  hooks.alloc = &subscriptions_alloc;
  hooks.free = &heap_caps_free;
  hooks.wake_service = &wake_subscriptions;
  hooks.wake_delivery = &wake_dispatch;
  hooks.log = &subscriptions_log;
  hooks.latency = &log_subscribe_latency;
  hooks.callback_duration = &record_callback_duration;
  hooks.callback_done = &log_dispatch_stack_after;
  return hooks;
}

static mqtt::Limits subscriptions_limits() {
  mqtt::Limits limits;
  limits.qos = 2;
  limits.max_subscribes_in_flight = SUBSCRIBE_MAX_IN_FLIGHT;
  limits.ack_timeout_ms = SUBACK_TIMEOUT_MS;
  limits.max_backoff_ms = SUBSCRIBE_MAX_BACKOFF_MS;
  limits.early_acks_max = EARLY_ACKS_MAX;
  return limits;
}

// publish_async(): the queue of messages for mqtt_out, and the log lines queued behind them.
#define OUTBOUND_QUEUE_LENGTH 16
#define LOG_QUEUE_LENGTH 16
// mqtt_out publishes (and so can run _handle_event and the connection listeners from inside it, like mqtt_subs).
// PSRAM STACK (fleet min unused 2544 of 4096 B over 3 weeks, 2026-12; #124). Flash audit: it drains the publish_async()
// queue and the log queue into esp_mqtt_client_publish() and frees the buffers; the only other code it can reach is the
// listeners described at mqtt_subs's create site. No NVS, LittleFS, OTA or save_config().
#define OUTBOUND_TASK_STACK 4096
// Below the UI (5) and mqtt_dispatch (7), so callers of publish_async() always return first.
#define OUTBOUND_TASK_PRIORITY 3
// Drops are logged at most this often, with the counts since the last line.
#define OUTBOUND_DROP_LOG_INTERVAL_US 60000000LL

static TaskHandle_t outbound_task_handle = NULL;
static QueueHandle_t outbound_queue = NULL;
static QueueHandle_t log_queue = NULL;
// Log lines dropped because log_queue was full. Reported (and reset) by mqtt_out; PanelMetrics::log_lines_dropped is the running total.
static std::atomic<uint32_t> dropped_log_lines = 0;

static void *outbound_alloc(size_t size) {
  return heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
}

static void *outbound_alloc_fallback(size_t size) {
  return heap_caps_malloc(size, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
}

static bool outbound_queue_send(mqtt::OutboundMessage *message) {
  return outbound_queue != NULL && xQueueSend(outbound_queue, &message, 0) == pdTRUE;
}

static mqtt::OutboundMessage *outbound_queue_receive() {
  mqtt::OutboundMessage *message = NULL;
  if (outbound_queue != NULL && xQueueReceive(outbound_queue, &message, 0) == pdTRUE) {
    return message;
  }
  return NULL;
}

static size_t outbound_queue_depth() {
  return outbound_queue != NULL ? uxQueueMessagesWaiting(outbound_queue) : 0;
}

static void outbound_wake() {
  if (outbound_task_handle != NULL) [[likely]] {
    xTaskNotifyGive(outbound_task_handle);
  }
}

static bool outbound_connected() {
  return MqttManager::connected();
}

// Drops by reason since the last report line, and when that was. Any task.
static std::atomic<uint32_t> outbound_dropped_unreported[static_cast<size_t>(mqtt::DropReason::COUNT)];
static std::atomic<int64_t> outbound_drop_last_log_us = 0;

static void outbound_on_drop(mqtt::DropReason reason, std::string_view topic) {
  outbound_dropped_unreported[static_cast<size_t>(reason)]++;
  int64_t now = esp_timer_get_time();
  int64_t last = outbound_drop_last_log_us.load();
  if (now - last < OUTBOUND_DROP_LOG_INTERVAL_US && last != 0) {
    return;
  }
  if (!outbound_drop_last_log_us.compare_exchange_strong(last, now)) {
    return; // Another task is logging it.
  }
  uint32_t full = outbound_dropped_unreported[static_cast<size_t>(mqtt::DropReason::FULL)].exchange(0);
  uint32_t disconnected = outbound_dropped_unreported[static_cast<size_t>(mqtt::DropReason::DISCONNECTED)].exchange(0);
  uint32_t nomem = outbound_dropped_unreported[static_cast<size_t>(mqtt::DropReason::NOMEM)].exchange(0);
  uint32_t stale = outbound_dropped_unreported[static_cast<size_t>(mqtt::DropReason::STALE)].exchange(0);
  ESP_LOGW("MqttManager", "publish_async dropped messages since the last report: full %lu, disconnected %lu, nomem %lu, stale %lu (latest topic '%.*s').",
           full, disconnected, nomem, stale, static_cast<int>(topic.size()), topic.data());
}

static mqtt::Outbound outbound([] {
  mqtt::OutboundHooks hooks;
  hooks.now_us = &esp_timer_get_time;
  hooks.alloc = &outbound_alloc;
  hooks.alloc_fallback = &outbound_alloc_fallback;
  hooks.free = &heap_caps_free;
  hooks.connected = &outbound_connected;
  hooks.queue_send = &outbound_queue_send;
  hooks.queue_receive = &outbound_queue_receive;
  hooks.queue_depth = &outbound_queue_depth;
  hooks.wake = &outbound_wake;
  hooks.on_drop = &outbound_on_drop;
  return hooks;
}());

// Why each MQTT connection dropped (issue #124). The panel's logs travel over MQTT, so a disconnect cannot be logged
// while it happens: each one is classified and recorded here, and the records are logged once the next connection is
// up. Every MQTT event reaches _handle_event() under esp-mqtt's API lock (whichever task it is dispatched on), so these
// are only touched by one task at a time and need no lock of their own. All static: disconnects come in bursts when
// internal RAM is short, so nothing here allocates.
#define DISCONNECT_LOG_LENGTH 8
static mqtt::DisconnectLog<DISCONNECT_LOG_LENGTH> disconnect_log;
// The last MQTT_EVENT_ERROR since the last connect or disconnect: esp-mqtt reports the error just before the
// MQTT_EVENT_DISCONNECTED it causes.
static mqtt::DisconnectError disconnect_error;
// The connection that is up: when it came up (0 while disconnected), the interface it went over, and that
// interface's loss count then, so a disconnect can tell whether the network went away underneath it.
static int64_t connection_up_since_us = 0;
static NetworkManager::Interface connection_interface = NetworkManager::Interface::NONE;
static uint32_t connection_interface_losses = 0;

// classify_disconnect() works on copies of these, to stay buildable without ESP-IDF.
static_assert(mqtt::disconnect_codes::ERROR_TYPE_NONE == MQTT_ERROR_TYPE_NONE);
static_assert(mqtt::disconnect_codes::ERROR_TYPE_TCP_TRANSPORT == MQTT_ERROR_TYPE_TCP_TRANSPORT);
static_assert(mqtt::disconnect_codes::ERROR_TYPE_CONNECTION_REFUSED == MQTT_ERROR_TYPE_CONNECTION_REFUSED);
static_assert(mqtt::disconnect_codes::ESP_ERR_NO_MEM_CODE == ESP_ERR_NO_MEM);
static_assert(mqtt::disconnect_codes::TLS_TCP_CLOSED_FIN == ESP_ERR_ESP_TLS_TCP_CLOSED_FIN);
static_assert(mqtt::disconnect_codes::ERRNO_ENOMEM == ENOMEM);
static_assert(mqtt::disconnect_codes::ERRNO_ENOBUFS == ENOBUFS);

static void record_disconnect_error(const esp_mqtt_error_codes_t *error) {
  // A failed SUBSCRIBE is reported in MQTT_EVENT_SUBSCRIBED's error handle and drops nothing.
  if (error == NULL || error->error_type == MQTT_ERROR_TYPE_SUBSCRIBE_FAILED) {
    return;
  }
  disconnect_error.seen = true;
  disconnect_error.error_type = error->error_type;
  disconnect_error.esp_tls_last_esp_err = error->esp_tls_last_esp_err;
  disconnect_error.esp_transport_sock_errno = error->esp_transport_sock_errno;
  disconnect_error.connect_return_code = error->connect_return_code;
}

static void record_connect() {
  connection_up_since_us = esp_timer_get_time();
  connection_interface = NetworkManager::active_interface();
  connection_interface_losses = NetworkManager::losses(connection_interface);
  disconnect_error = {};
}

// Classify the disconnect, count it and keep its record. esp-mqtt sends MQTT_EVENT_DISCONNECTED for a failed connect
// attempt too, so this sees those as well (connected_ms 0).
static void record_disconnect(bool requested) {
  int64_t now_us = esp_timer_get_time();
  bool was_connected = connection_up_since_us != 0;
  mqtt::DisconnectInputs inputs;
  inputs.error = disconnect_error;
  inputs.requested = requested;
  inputs.network_lost = was_connected && NetworkManager::losses(connection_interface) != connection_interface_losses;

  mqtt::DisconnectRecord record;
  record.reason = mqtt::classify_disconnect(inputs);
  record.uptime_ms = static_cast<uint32_t>(now_us / 1000);
  record.connected_ms = was_connected ? static_cast<uint32_t>(std::max<int64_t>((now_us - connection_up_since_us) / 1000, 1)) : 0;
  record.heap_free = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  record.heap_largest = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  record.error_type = static_cast<uint8_t>(disconnect_error.error_type);
  record.tls_err = disconnect_error.esp_tls_last_esp_err;
  record.sock_errno = disconnect_error.esp_transport_sock_errno;
  record.connect_return_code = static_cast<uint8_t>(disconnect_error.connect_return_code);
  NetworkManager::Interface interface = was_connected ? connection_interface : NetworkManager::active_interface();
  record.interface = static_cast<uint8_t>(interface);
  if (inputs.network_lost && interface == NetworkManager::Interface::WIFI) {
    record.wifi_reason = NetworkManager::last_wifi_disconnect_reason();
  }
  disconnect_log.push(record);

  PanelMetrics::mqtt_disconnects_by_reason[static_cast<size_t>(record.reason)].add();
  if (was_connected) {
    PanelMetrics::mqtt_last_connection_seconds.set(static_cast<int32_t>(record.connected_ms / 1000));
  }
  connection_up_since_us = 0;
  disconnect_error = {};
}

// Log the disconnects that could not be logged when they happened. Called once connected, so the lines are queued
// for MQTT. One line each, at most DISCONNECT_LOG_LENGTH, which leaves room in the 16-line log queue.
static void report_disconnects() {
  disconnect_log.take_unreported([](const mqtt::DisconnectRecord &r, uint32_t lost) {
    if (lost > 0) {
      ESP_LOGW("MqttManager", "MQTT disconnect history: %lu older records were overwritten before they could be reported.", lost);
    }
    ESP_LOGW("MqttManager",
             "MQTT disconnect at %lu ms: reason %s, up %lu ms, x%u, iface %s, wifi_reason %u, error_type %u, tls_err 0x%lx, errno %ld, connack %u, internal heap free %lu largest %lu.",
             r.uptime_ms, mqtt::disconnect_reason_name(r.reason), r.connected_ms, r.repeats,
             NetworkManager::interface_name(static_cast<NetworkManager::Interface>(r.interface)), r.wifi_reason, r.error_type,
             static_cast<unsigned long>(r.tls_err), static_cast<long>(r.sock_errno), r.connect_return_code, r.heap_free, r.heap_largest);
  });
}

static EspMqttTransport transport;
static mqtt::Subscriptions subscriptions(transport, subscriptions_hooks(), subscriptions_limits());

void MqttManager::start(std::string *server, uint16_t *port, std::string *username, std::string *password) {
  esp_log_level_set("MqttManager", ConfigManager::log_level);
  ESP_LOGI("MqttManager", "Starting MQTTManager, will connect to %s:%d", server->c_str(), *port);
  MqttManager::_connected = false;
  if (xTaskCreatePinnedToCore(MqttManager::_task_dispatch, "mqtt_dispatch", DISPATCH_TASK_STACK, NULL, DISPATCH_TASK_PRIORITY, &dispatch_task_handle, 1) != pdPASS) {
    // No mqtt::subscribe() callback will run without this task. Legacy subscribers, which read
    // esp-mqtt's events themselves, still work.
    ESP_LOGE("MqttManager", "Failed to create MQTT dispatch task!");
    dispatch_task_handle = NULL;
  }
  // PSRAM STACK, flash audit (fleet min unused 2616 of 4096 B over 3 weeks, 2026-12; moved to give internal RAM back, #124).
  // mqtt_subs only publishes the online status and sends SUBSCRIBE/UNSUBSCRIBE (esp_mqtt_client_*, socket writes), and
  // logs. publish() can run _handle_event() and the connection listeners on this task (esp_mqtt_client_publish()
  // dispatches MQTT_EVENT_DISCONNECTED inline); those are Subscriptions::on_disconnected(), the metrics, and
  // ButtonManager's / NSPM_ConfigManager's listeners (a publish, a notify and xTaskCreate): no NVS, LittleFS, OTA or
  // save_config() is reachable. Subscription callbacks run on mqtt_dispatch, not here.
  if (create_task_psram_stack(MqttManager::_task_manage_subscriptions, "mqtt_subs", 4096, NULL, 4, &manage_subscriptions_task_handle, 1) != pdPASS) {
    // Nothing will send SUBSCRIBE or UNSUBSCRIBE without this task, and the panel never announces
    // itself as online, so the manager only ever sees the retained last will. subscribe() and
    // unsubscribe() check the handle and report the failure to their callers.
    ESP_LOGE("MqttManager", "Failed to create MQTT subscription task!");
    manage_subscriptions_task_handle = NULL;
  }
  // The queues before the task: queue_log_line() and publish_async() check the handles, and mqtt_out drains both.
  outbound_queue = xQueueCreate(OUTBOUND_QUEUE_LENGTH, sizeof(mqtt::OutboundMessage *));
  log_queue = xQueueCreate(LOG_QUEUE_LENGTH, sizeof(char *));
  if (outbound_queue == NULL || log_queue == NULL ||
      create_task_psram_stack(MqttManager::_task_outbound, "mqtt_out", OUTBOUND_TASK_STACK, NULL, OUTBOUND_TASK_PRIORITY, &outbound_task_handle, 1) != pdPASS) {
    // No log lines reach MQTT, and publish_async() drops everything (counted as full). publish() still works.
    ESP_LOGE("MqttManager", "Failed to create the MQTT outbound sender (mqtt_out)!");
    outbound_task_handle = NULL;
  }
  MqttManager::_mqtt_config.broker.address.hostname = server->c_str();
  MqttManager::_mqtt_config.broker.address.port = *port;
  MqttManager::_mqtt_config.broker.address.transport = esp_mqtt_transport_t::MQTT_TRANSPORT_OVER_TCP;
  if (username->size() > 0 && password->size() > 0) {
    MqttManager::_mqtt_config.credentials.username = username->c_str();
    MqttManager::_mqtt_config.credentials.authentication.password = password->c_str();
  }
  std::string mqtt_client_id = "NSPMPanel-";
  mqtt_client_id.append(NetworkManager::mac_string());

  MqttManager::_mqtt_config.credentials.client_id = mqtt_client_id.c_str();
  MqttManager::_mqtt_config.buffer.size = 4096;
  MqttManager::_mqtt_config.buffer.out_size = 4096;

  MqttManager::_mqtt_config.task.priority = 10;
  // esp-mqtt creates this task itself, with an internal stack, so it cannot move to PSRAM: trimmed instead. Fleet min
  // unused 4244 of 8192 B over 3 weeks (2026-12), i.e. 3948 B peak; 7168 keeps 3.2 KB over that for _handle_event(),
  // the listeners and MQTT_EVENT_DATA reassembly (#124).
  MqttManager::_mqtt_config.task.stack_size = 7168;

  MqttManager::_mqtt_config.network.timeout_ms = MQTT_WRITE_TIMEOUT_MS;
  // After a write timeout (or any read/write error) esp-mqtt aborts the connection and waits this long before
  // reconnecting; its default is 10 s. 3 s recovers sooner. The task polls at half this, so the wait is 3-4.5 s.
  MqttManager::_mqtt_config.network.reconnect_timeout_ms = 3000;

  MqttManager::_state_topic = "nspanel/";
  MqttManager::_state_topic.append(NetworkManager::mac_string());
  MqttManager::_state_topic.append("/status");

  std::string mac_string = NetworkManager::mac_string();
  {
    // Build "offline" last-will payload
    nlohmann::json json;
    json["mac"] = mac_string.c_str();
    json["state"] = "offline";
    MqttManager::_last_will_message = dump_json(json);
  }

  {
    // Build "online" payload (pre-built so the retry task owns no heap allocation)
    nlohmann::json json;
    json["mac"] = mac_string.c_str();
    json["state"] = "online";
    MqttManager::_online_status_message = dump_json(json);
  }

  // Set last will message in config and update config of client
  MqttManager::_mqtt_config.session.last_will.msg = MqttManager::_last_will_message.c_str();
  MqttManager::_mqtt_config.session.last_will.msg_len = MqttManager::_last_will_message.length();
  MqttManager::_mqtt_config.session.last_will.topic = MqttManager::_state_topic.c_str();
  MqttManager::_mqtt_config.session.last_will.retain = true;
  MqttManager::_mqtt_config.session.last_will.qos = 0;

  // Initialize MQTT client with built config
  MqttManager::_mqtt_client = esp_mqtt_client_init(&MqttManager::_mqtt_config);
  if (MqttManager::_mqtt_client == NULL) {
    ESP_LOGE("MqttManager", "Failed to create MQTT client!");
    PanelRestart::restart();
    return;
  }
  transport.set_client(MqttManager::_mqtt_client);
  mqtt::set_default(&subscriptions);

  // Register event handler for MQTT events
  esp_err_t result = esp_mqtt_client_register_event(MqttManager::_mqtt_client, esp_mqtt_event_id_t::MQTT_EVENT_ANY, &MqttManager::_mqtt_event_handler, NULL);
  switch (result) {
  case ESP_ERR_NO_MEM:
    ESP_LOGE("MqttManager", "Failed to allocate MQTT event handler!");
    PanelRestart::restart();
    break;

  case ESP_ERR_INVALID_ARG:
    ESP_LOGE("MqttManager", "Failed to initialize MQTT event handler!");
    PanelRestart::restart();
    break;

  case ESP_OK:
    ESP_LOGV("MqttManager", "Attached MQTT event handler.");
    break;

  default:
    ESP_LOGW("MqttManager", "Unknown status code when registering MQTT event handler: %s", esp_err_to_name(result));
    break;
  }

  // The client starts before the network is up, so its first connect fails and esp-mqtt waits out
  // reconnect_timeout_ms before the next one. The task checks at half that interval, so the wait is up to 1.5x
  // the timeout: with esp-mqtt's default 10 s, every boot came online 10-15 s after it had an IP. Retry as soon
  // as an IP arrives instead, which also shortens the outage after a Wi-Fi drop. Registered once, at boot,
  // before the default loop is busy (see CLAUDE.md).
  esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &MqttManager::_got_ip_event_handler, NULL);
  esp_event_handler_register(IP_EVENT, IP_EVENT_ETH_GOT_IP, &MqttManager::_got_ip_event_handler, NULL);
  // Failover and fail-back between Ethernet and Wi-Fi.
  NetworkManager::set_interface_change_listener(&MqttManager::_network_path_changed_handler);

  // Start the MQTT client
  result = esp_mqtt_client_start(MqttManager::_mqtt_client);
  switch (result) {
  case ESP_ERR_INVALID_ARG:
    ESP_LOGE("MqttManager", "Failed to start MQTT client!");
    PanelRestart::restart();
    break;

  case ESP_OK:
    ESP_LOGI("MqttManager", "Started MQTT client.");
    break;

  default:
    ESP_LOGW("MqttManager", "Unknown status code when registering MQTT event handler: %s", esp_err_to_name(result));
    break;
  }
}

void MqttManager::_mqtt_event_handler(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data) {
  // The only handler on esp-mqtt's event loop. Timed as nspanel_mqtt_handler_duration_seconds{handler="mqtt_manager"}:
  // how long each event holds the MQTT client task, including the connection listeners it calls.
  int64_t start_us = esp_timer_get_time();
  MqttManager::_handle_event(event_id, event_data);
  MqttManager::_record_handler_duration(PanelMetrics::HANDLER_MQTT_MANAGER, esp_timer_get_time() - start_us);
}

void MqttManager::_handle_event(int32_t event_id, void *event_data) {
  esp_mqtt_event_handle_t event = (esp_mqtt_event_handle_t)event_data;
  // esp_mqtt_client_handle_t client = event->client;

  switch ((esp_mqtt_event_id_t)event_id) {
  case MQTT_EVENT_CONNECTED:
    MqttManager::_connected = true;
    PanelMetrics::mqtt_connects.add();
    record_connect();
    {
      // Turn off Nagle's algorithm on the broker connection. With it on, a small packet such as a
      // SUBSCRIBE is held back until everything sent before it has been acknowledged, and the panel
      // is almost always sending something (log lines, status). The broker host delays its ACKs by
      // 40ms or more, so every page switch waited that long for its SUBACK, and often much longer.
      // The socket is new on every connect, so this has to be done each time.
      esp_transport_handle_t transport = esp_mqtt_client_get_transport(MqttManager::_mqtt_client, (char *)"mqtt");
      int sock = transport != NULL ? esp_transport_get_socket(transport) : -1;
      int nodelay = 1;
      if (sock >= 0 && setsockopt(sock, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay)) == 0) {
        ESP_LOGD("MqttManager", "Set TCP_NODELAY on MQTT socket %d.", sock);
      } else {
        ESP_LOGW("MqttManager", "Failed to set TCP_NODELAY on MQTT socket %d: errno %d.", sock, errno);
      }
    }
    // Supersede any retry still running for an earlier connection. The new generation tells
    // mqtt_subs to publish the retained "online" status for this one, before its SUBSCRIBEs.
    MqttManager::_online_update_generation++;
    ESP_LOGI("MqttManager", "Connected to MQTT server. Online status generation %lu.", MqttManager::_online_update_generation.load());
    // Now that log lines reach MQTT again, say why the previous connections dropped.
    report_disconnects();

    // Sessions are clean (disable_clean_session is not set), so the broker has dropped all
    // our subscriptions: subscribe to everything again, and there is nothing left to unsubscribe
    // from. mqtt_subs then publishes the online status first and sends the SUBSCRIBEs after it.
    subscriptions.on_connected();
    // on_connected() wakes mqtt_subs too, but the online status must not depend on that.
    wake_subscriptions();
    MqttManager::_notify_connection_listeners(true);
    break;

  case MQTT_EVENT_SUBSCRIBED:
    subscriptions.on_suback(event->msg_id, event->error_handle->error_type == MQTT_ERROR_TYPE_SUBSCRIBE_FAILED);
    break;

  case MQTT_EVENT_UNSUBSCRIBED:
    subscriptions.on_unsuback(event->msg_id);
    break;

  case MQTT_EVENT_DATA:
    // A publish larger than the MQTT buffer arrives as several MQTT_EVENT_DATA events. The
    // subscription core reassembles them (up to its payload limit) and logs a real drop itself.
    // It queues the message for the callbacks of mqtt::Subscription holders, and logs subscribe
    // latency.
    subscriptions.on_data(EspMqttTransport::data_event(event));
    break;

  case MQTT_EVENT_DISCONNECTED: {
    MqttManager::_connected = false;
    PanelMetrics::mqtt_disconnects.add();
    // Read the flag here, but only clear it below where the reconnect is decided.
    bool requested = MqttManager::_reconnect_on_disconnect.load();
    record_disconnect(requested);
    // Stop any online-status retry still running for the connection that just dropped. This
    // handler can be running on that very task — esp_mqtt_client_publish() dispatches
    // MQTT_EVENT_DISCONNECTED inline when its write fails — so it must never delete it.
    MqttManager::_online_update_generation++;
    ESP_LOGW("MqttManager", "Lost connection to MQTT server. Online status generation %lu.", MqttManager::_online_update_generation.load());
    subscriptions.on_disconnected();
    MqttManager::_notify_connection_listeners(false);
    // The drop was asked for by _network_path_changed_handler(): the client is waiting to reconnect (its state is set
    // before this event), so skip the wait. esp_mqtt_client_reconnect() takes no lock, so this is safe here.
    if (MqttManager::_reconnect_on_disconnect.exchange(false)) {
      if (esp_mqtt_client_reconnect(MqttManager::_mqtt_client) == ESP_OK) {
        ESP_LOGI("MqttManager", "Reconnecting to the MQTT server over the new network path.");
      }
    }
    break;
  }

  case MQTT_EVENT_ERROR:
    ESP_LOGI("MqttManager", "MQTT_EVENT_ERROR");
    record_disconnect_error(event->error_handle);
    if (event->error_handle->error_type == MQTT_ERROR_TYPE_TCP_TRANSPORT) {
      if (event->error_handle->esp_tls_last_esp_err != 0) {
        ESP_LOGE("MqttManager", "Error report from esp-tls!");
      } else if (event->error_handle->esp_tls_stack_err != 0) {
        ESP_LOGE("MqttManager", "Error report from tls stack!");
      } else if (event->error_handle->esp_transport_sock_errno != 0) {
        ESP_LOGE("MqttManager", "Captured as transport's socket errno!");
      }
      ESP_LOGI("MqttManager", "Last errno string (%s)", strerror(event->error_handle->esp_transport_sock_errno));
    }
    break;

  default:
    break;
  }
}

// On a wired boot Wi-Fi's lease usually arrives a few seconds before Ethernet's, and connecting over Wi-Fi only to
// reconnect over Ethernet moments later is two connects (and two online/offline blips) for nothing. While the
// Ethernet link is up and its lease pending, within the first seconds after boot, hold off the immediate retry that
// a Wi-Fi lease would trigger. Ethernet's own lease triggers it; if that never comes, the client's regular retry
// (every few seconds) connects over Wi-Fi anyway, so the wait is bounded.
static bool should_wait_for_ethernet_lease() {
  static constexpr int64_t BOOT_WINDOW_US = 15 * 1000 * 1000;
  return NetworkManager::ethernet_pending() && esp_timer_get_time() < BOOT_WINDOW_US;
}

void MqttManager::_got_ip_event_handler(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data) {
  if (MqttManager::_mqtt_client == NULL || MqttManager::connected()) {
    return;
  }
  if (event_id == IP_EVENT_STA_GOT_IP && should_wait_for_ethernet_lease()) {
    ESP_LOGI("MqttManager", "Wi-Fi got an IP; waiting for the Ethernet lease before connecting to the MQTT server.");
    return;
  }
  // Safe on the default loop: esp_mqtt_client_reconnect() takes no lock. It only zeroes the wait and
  // sets a bit that wakes the client task, and does nothing unless the client is waiting to
  // reconnect. If a connect is already under way the request is ignored, and that attempt (or the
  // normal wait after it fails) carries on as before. A failed attempt restores the full wait, so
  // this can cause at most one extra attempt per IP event.
  if (esp_mqtt_client_reconnect(MqttManager::_mqtt_client) == ESP_OK) {
    ESP_LOGI("MqttManager", "Got an IP; reconnecting to the MQTT server now.");
  }
}

void MqttManager::_network_path_changed_handler(NetworkManager::Interface from, NetworkManager::Interface to) {
  if (MqttManager::_mqtt_client == NULL) {
    return;
  }
  if (!MqttManager::connected()) {
    // Not connected (boot, or the old path already failed it): retry now instead of at the end of the wait. This is
    // all that is needed when the first interface comes up, so boot is not a reconnect storm. A no-op unless the client
    // is waiting to reconnect.
    if (to != NetworkManager::Interface::NONE && !(to == NetworkManager::Interface::WIFI && should_wait_for_ethernet_lease())) {
      esp_mqtt_client_reconnect(MqttManager::_mqtt_client);
    }
    return;
  }
  // The socket is bound to the interface that carried it. If that is gone it would only be noticed at the keepalive,
  // and when Ethernet returns while on Wi-Fi nothing would fail at all, so drop it and reconnect on the new path.
  // esp_mqtt_client_disconnect() only sets a bit for the client task; the reconnect follows from the DISCONNECTED event.
  ESP_LOGI("MqttManager", "Network path changed from %s to %s, reconnecting to the MQTT server.", NetworkManager::interface_name(from), NetworkManager::interface_name(to));
  MqttManager::_reconnect_on_disconnect = true;
  esp_mqtt_client_disconnect(MqttManager::_mqtt_client);
}

bool MqttManager::add_connection_listener(void (*listener)(bool connected), int metrics_id) {
  size_t count = MqttManager::_connection_listener_count.load();
  if (count >= std::size(MqttManager::_connection_listeners)) {
    return false;
  }
  MqttManager::_connection_listeners[count] = {listener, metrics_id};
  MqttManager::_connection_listener_count.store(count + 1);
  return true;
}

void MqttManager::_notify_connection_listeners(bool connected) {
  size_t count = MqttManager::_connection_listener_count.load();
  for (size_t i = 0; i < count; i++) {
    int64_t start_us = esp_timer_get_time();
    MqttManager::_connection_listeners[i].listener(connected);
    MqttManager::_record_handler_duration(MqttManager::_connection_listeners[i].metrics_id, esp_timer_get_time() - start_us);
  }
}

void MqttManager::_send_online_update(OnlineUpdate &online) {
  // A connect and a disconnect both bump the generation. The connect handler sets _connected
  // before it bumps, and the disconnect handler clears it before it bumps, so a new generation
  // seen while connected is a connect that owes an "online".
  uint32_t generation = MqttManager::_online_update_generation.load();
  if (generation != online.generation) {
    if (online.pending) {
      ESP_LOGD("MqttManager", "Online status task parked; generation %lu -> %lu, connected=%d.",
               online.generation, generation, MqttManager::connected());
    }
    online.generation = generation;
    online.pending = MqttManager::connected();
    online.next_attempt_us = 0;
    if (online.pending) {
      ESP_LOGD("MqttManager", "Online status task woke for generation %lu.", generation);
    }
  }
  if (!online.pending || esp_timer_get_time() < online.next_attempt_us) {
    return;
  }
  // The publish can deliver MQTT_EVENT_DISCONNECTED to _mqtt_event_handler on this task before it
  // returns, so the generation may already have moved on by the time it does.
  if (MqttManager::_online_update_generation.load() == online.generation && MqttManager::connected()) {
    if (MqttManager::publish(MqttManager::_state_topic,
                             MqttManager::_online_status_message.c_str(),
                             MqttManager::_online_status_message.size(),
                             true) == ESP_OK) {
      ESP_LOGD("MqttManager", "Published online status for generation %lu.", online.generation);
    } else {
      // If the connection has gone, the next pass parks without publishing.
      ESP_LOGE("MqttManager", "Failed to publish online status to %s. Will retry in 5s.", MqttManager::_state_topic.c_str());
      online.next_attempt_us = esp_timer_get_time() + ONLINE_STATUS_RETRY_MS * 1000LL;
      return;
    }
  }
  // Published, superseded by a newer generation, or disconnected. If a wake is not followed by this
  // line, the task is still inside publish(), which is the state that used to wedge the client for good.
  ESP_LOGD("MqttManager", "Online status task parked; generation %lu -> %lu, connected=%d.",
           online.generation, MqttManager::_online_update_generation.load(), MqttManager::connected());
  online.pending = false;
}

void MqttManager::_task_dispatch(void *param) {
  dispatch_stack_low = uxTaskGetStackHighWaterMark(NULL);
  ESP_LOGI("MqttManager", "mqtt_dispatch started, %u B stack free", static_cast<unsigned>(dispatch_stack_low));
  for (;;) {
    // Waits only for work: deliver() never waits on the network, and every callback runs without
    // the subscriptions lock. A notification while deliver() runs brings it straight back.
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    subscriptions.deliver();
  }
}

mqtt::OutboundStats MqttManager::outbound_stats() {
  return outbound.stats();
}

bool MqttManager::publish_async(std::string_view topic, const void *data, size_t length, bool retain, int qos, uint32_t max_age_ms) {
  return outbound.publish_async(topic, data, length, retain, qos, max_age_ms);
}

void MqttManager::queue_log_line(char *line) {
  // Not connected: nothing to send it to. (The mqtt_out task would only discard it.)
  if (log_queue == NULL || outbound_task_handle == NULL || !connected()) {
    free(line);
    return;
  }
  if (xQueueSend(log_queue, &line, 0) != pdTRUE) {
    free(line);
    dropped_log_lines++;
    PanelMetrics::log_lines_dropped.add(); // dropped_log_lines is reset when reported; this one is a running total.
    return;
  }
  PanelMetrics::log_queue_high_water.set_max(uxQueueMessagesWaiting(log_queue));
  outbound_wake();
}

/** Publish every queued publish_async() message. mqtt_out only. */
static void drain_outbound() {
  while (mqtt::OutboundMessage *message = outbound.next()) {
    // topic() and payload() are NUL-terminated, and a zero length makes esp-mqtt strlen() the payload, which is empty.
    MqttManager::publish(std::string(message->topic(), message->topic_len), reinterpret_cast<const char *>(message->payload()),
                         message->payload_len, message->retain, message->qos);
    PanelMetrics::publish_async_wait.observe_us(outbound.finish(message));
  }
}

void MqttManager::_task_outbound(void *param) {
  // The log topic, from the MAC; built here (not in start()) so the Wi-Fi MAC is certainly known.
  std::string log_topic;
  for (;;) {
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    drain_outbound();
    char *line;
    while (xQueueReceive(log_queue, &line, 0) == pdTRUE) {
      size_t line_len = strlen(line);
      if (line_len > 0 && connected()) {
        if (log_topic.empty()) {
          log_topic = std::string("nspanel/") + NetworkManager::mac_string() + "/log";
        }
        // Report lines lost to a full queue in the same format as an ESP_LOGW line. Published
        // directly rather than logged, which would only queue it behind the overflow it reports.
        uint32_t dropped = dropped_log_lines.exchange(0);
        if (dropped > 0) {
          char dropped_message[96];
          int dropped_len = snprintf(dropped_message, sizeof(dropped_message), "W (%lu) Main: %lu log lines dropped (log queue full)\n", esp_log_timestamp(), dropped);
          if (dropped_len > 0) {
            MqttManager::publish(log_topic, dropped_message, std::min<size_t>(dropped_len, sizeof(dropped_message) - 1), false);
          }
        }
        MqttManager::publish(log_topic, line, line_len, false);
      }
      free(line);
      // A tap queued while that line was going out, or while the burst of lines was, goes before the next line.
      drain_outbound();
    }
  }
}

bool MqttManager::connected() {
  return MqttManager::_connected;
}

mqtt::Stats MqttManager::subscription_stats() {
  return subscriptions.stats();
}

void MqttManager::_task_manage_subscriptions(void *param) {
  OnlineUpdate online;
  for (;;) {
    TickType_t wait = pdMS_TO_TICKS(1000);
    if (online.pending && online.next_attempt_us > 0) {
      // Wake for the online status retry when it is due, not up to a second later.
      int64_t until_us = online.next_attempt_us - esp_timer_get_time();
      TickType_t until = until_us > 0 ? pdMS_TO_TICKS((until_us + 999) / 1000) : 0;
      wait = std::min(wait, until);
    }
    ulTaskNotifyTake(pdTRUE, wait);
    // The online status first: on a connect, it goes out before this connection's SUBSCRIBEs, so
    // the manager is not kept waiting behind them on a weak link.
    MqttManager::_send_online_update(online);
    subscriptions.service();
  }
}

esp_err_t MqttManager::publish(std::string topic, const char *data, size_t length, bool retain, int qos) {
  if (MqttManager::connected()) {
    int64_t start_us = esp_timer_get_time();
    int result_code = esp_mqtt_client_publish(MqttManager::_mqtt_client, topic.c_str(), data, length, qos, retain);
    PanelMetrics::publish_duration.observe_us(esp_timer_get_time() - start_us);
    if (result_code >= 0) {
      return ESP_OK;
    } else {
      PanelMetrics::publish_failures_error.add();
      ESP_LOGE("MqttManager", "Failed to publish to '%s'. Got return code: %d", topic.c_str(), result_code);
    }
  } else {
    PanelMetrics::publish_failures_disconnected.add();
    ESP_LOGE("MqttManager", "Failed to publish to MQTT topic. Not connected to MQTT server.");
  }
  return ESP_ERR_NOT_FINISHED;
}


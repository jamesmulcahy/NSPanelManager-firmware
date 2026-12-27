#include <AllocFailMonitor.hpp>
#include <HeapMetrics.hpp>
#include <atomic>
#include <MqttDisconnectLog.hpp>
#include <MqttManager.hpp>
#include <MqttOutbound.hpp>
#include <MqttSubscriptions.hpp>
#include <NetworkManager.hpp>
#include <NextionWindow.hpp>
#include <PanelMetrics.hpp>
#include <esp_err.h>
#include <esp_heap_caps.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

namespace PanelMetrics {

LatencyHistogram subscribe_latency[CAUSE_COUNT][STAGE_COUNT];
Counter mqtt_connects;
Counter mqtt_disconnects;
Counter mqtt_disconnects_by_reason[MQTT_DISCONNECT_REASON_COUNT];
Gauge mqtt_last_connection_seconds;
FastHistogram publish_duration;
Counter publish_failures_error;
Counter publish_failures_disconnected;
LatencyHistogram publish_async_wait;
FastHistogram log_call_duration;
FastHistogram log_serial_write_duration;
Counter log_lines_dropped;
Gauge log_queue_high_water;
Counter button_events_dropped;
Counter heap_alloc_failures[POOL_COUNT];
Gauge heap_alloc_failure_last_size;
Gauge boot_after_alloc_failure;
FastHistogram esp_timer_callback_duration[TIMER_COUNT];
FastHistogram mqtt_handler_duration[HANDLER_COUNT];
Gauge mqtt_handler_stack_peak[HANDLER_COUNT];
FastHistogram nextion_window_wait[NEXTION_WRITE_COUNT];
Counter wifi_disconnects[WIFI_DISCONNECT_COUNT];
Counter wifi_ap_changes[WIFI_AP_CHANGE_COUNT];
Counter eth_link_downs;
Counter config_saves[CONFIG_SAVE_CALLER_COUNT][CONFIG_SAVE_OUTCOME_COUNT];
LatencyHistogram config_write_duration;
Counter config_written_bytes;
Gauge config_file_bytes;
Gauge config_load_state;
Gauge clock_source;
Counter clock_sets[CLOCK_SOURCE_COUNT];
#if defined(BOARD_CUSTOM)
Counter voice_recordings[VOICE_OUTCOME_COUNT];
Counter voice_limit;
Counter voice_recorded_ms;
Counter voice_announce_failures;
Counter voice_http_requests[VOICE_HTTP_COUNT];
Counter voice_http_bytes;
Counter voice_http_aborted;
Counter voice_sink_overruns;
Counter screencast_frames[SCREENCAST_RESULT_COUNT];
FastHistogram screencast_encode_duration;
FastHistogram screencast_swap_wait;
Counter screencast_bytes;
Counter screencast_send_stalls;
Gauge screencast_active;
#endif

namespace {
// Wi-Fi power save time keeping. Indexed by mode: 0 WIFI_PS_NONE, 1 WIFI_PS_MIN_MODEM. Counted from
// boot as modem sleep, the driver's default until esp_wifi_set_ps() first succeeds. A failed set
// leaves the time with the mode last applied, as the driver keeps it. The 64-bit values are guarded by
// a spinlock held only for a few loads and stores, so the scrape never waits on _apply_power_save().
portMUX_TYPE power_save_lock = portMUX_INITIALIZER_UNLOCKED;
int64_t power_save_us[2] = {0, 0};
int64_t power_save_since_us = 0;
uint8_t power_save_mode = 1;
bool power_save_mode_known = false;
Counter power_save_set_failures;

void power_save_switch(int64_t now_us, uint8_t mode, bool known) {
  taskENTER_CRITICAL(&power_save_lock);
  power_save_us[power_save_mode] += now_us - power_save_since_us;
  power_save_since_us = now_us;
  power_save_mode = mode;
  power_save_mode_known = known;
  taskEXIT_CRITICAL(&power_save_lock);
}

bool sample_network_interface(int64_t *value) {
  *value = static_cast<int64_t>(NetworkManager::active_interface()); // NONE 0, WIFI 1, ETHERNET 2
  return true;
}

bool sample_power_save_mode(int64_t *value) {
  taskENTER_CRITICAL(&power_save_lock);
  bool known = power_save_mode_known;
  *value = power_save_mode;
  taskEXIT_CRITICAL(&power_save_lock);
  return known;
}

// Stored total plus the part of the current period so far, without changing what is stored.
template <uint8_t Mode>
bool sample_power_save_seconds(int64_t *value) {
  int64_t now_us = esp_timer_get_time();
  taskENTER_CRITICAL(&power_save_lock);
  int64_t total_us = power_save_us[Mode] + (power_save_mode == Mode ? now_us - power_save_since_us : 0);
  taskEXIT_CRITICAL(&power_save_lock);
  *value = total_us / 1000000;
  return true;
}
} // namespace

void wifi_power_save_applied(bool low_latency) {
  power_save_switch(esp_timer_get_time(), low_latency ? 0 : 1, true);
}

void wifi_power_save_failed() {
  power_save_set_failures.add();
  taskENTER_CRITICAL(&power_save_lock);
  power_save_mode_known = false;
  taskEXIT_CRITICAL(&power_save_lock);
}

namespace {

// Heap pools, by capability. Internal RAM is the scarce one: with CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL
// every allocation under 16 KB comes from it. Same caps as the status report's heap_used_pct, so the
// two agree. A pool the board does not have (no PSRAM) is left out of the scrape.
constexpr uint32_t HEAP_INTERNAL = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
constexpr uint32_t HEAP_PSRAM = MALLOC_CAP_SPIRAM;

template <uint32_t Caps>
bool sample_heap_size(int64_t *value) {
  *value = heap_caps_get_total_size(Caps);
  return *value > 0;
}

template <uint32_t Caps>
bool sample_heap_free(int64_t *value) {
  *value = heap_caps_get_free_size(Caps);
  return heap_caps_get_total_size(Caps) > 0;
}

template <uint32_t Caps>
bool sample_heap_min_free(int64_t *value) {
  // Not heap_caps_get_minimum_free_size(): while the per-scrape window runs it reports the window's
  // minimum. HeapMetrics keeps the real since-boot value.
  return HeapMetrics::min_free_since_boot(Caps, value);
}

// Largest single allocation that would succeed now: fragmentation, not total free, is what makes
// an allocation fail.
template <uint32_t Caps>
bool sample_heap_largest_free_block(int64_t *value) {
  *value = heap_caps_get_largest_free_block(Caps);
  return heap_caps_get_total_size(Caps) > 0;
}

// NextionWindow's counts. They only ever go up, so they are served as counters.
template <uint32_t NextionWindow::stats_t::*Field>
bool sample_nextion_window_stat(int64_t *value) {
  *value = NextionWindow::stats().*Field;
  return true;
}

template <NextionWindow::write_class Kind>
bool sample_nextion_window_bytes(int64_t *value) {
  *value = NextionWindow::window_bytes(Kind);
  return true;
}

bool sample_nextion_window_inflight(int64_t *value) {
  *value = NextionWindow::inflight_bytes();
  return true;
}

// The MQTT subscriptions' stats, taken once per scrape in write() so every series in it is from the
// same moment. Only touched under scrape_mutex.
mqtt::Stats mqtt_stats;
// Likewise publish_async()'s.
mqtt::OutboundStats outbound_stats;

template <mqtt::DropReason Reason>
bool sample_outbound_dropped(int64_t *value) {
  *value = outbound_stats.dropped[static_cast<size_t>(Reason)];
  return true;
}

bool sample_outbound_high_water(int64_t *value) {
  *value = outbound_stats.high_water;
  return true;
}

template <uint32_t mqtt::Stats::*Field>
bool sample_mqtt_stat(int64_t *value) {
  *value = mqtt_stats.*Field;
  return true;
}

bool sample_uptime(int64_t *value) {
  *value = esp_timer_get_time() / 1000000;
  return true;
}

// The last timed firmware update (see firmware_update_timed()). Set once per boot at most, and the flag
// last, so a scrape that sees it sees the values too.
std::atomic<uint32_t> firmware_phase_ms[FIRMWARE_PHASE_COUNT];
std::atomic<uint32_t> firmware_image_bytes{0};
std::atomic<bool> firmware_update_known{false};

template <FirmwareUpdatePhase Phase>
bool sample_firmware_phase_ms(int64_t *value) {
  if (!firmware_update_known.load(std::memory_order_acquire)) {
    return false;
  }
  *value = firmware_phase_ms[Phase].load(std::memory_order_relaxed);
  return true;
}

bool sample_firmware_image_bytes(int64_t *value) {
  if (!firmware_update_known.load(std::memory_order_acquire)) {
    return false;
  }
  *value = firmware_image_bytes.load(std::memory_order_relaxed);
  return true;
}

#define SUBSCRIBE_LATENCY(cause, cause_label, stage, stage_label) \
  metric("nspanel_mqtt_subscribe_latency_seconds", subscribe_latency[cause][stage], {"cause", cause_label}, {"stage", stage_label})

#define CONFIG_SAVE(caller, caller_label, outcome, outcome_label) \
  metric("nspanel_config_saves_total", config_saves[caller][outcome], {"caller", caller_label}, {"outcome", outcome_label})
// The reason label is disconnect_reason_name(), so it cannot drift from the log lines.
#define MQTT_DISCONNECTS_BY(reason) \
  metric("nspanel_mqtt_disconnects_by_reason_total", mqtt_disconnects_by_reason[static_cast<size_t>(reason)], {"reason", mqtt::disconnect_reason_name(reason)})
static_assert(static_cast<size_t>(mqtt::DisconnectReason::COUNT) == MQTT_DISCONNECT_REASON_COUNT);
#define CONFIG_SAVES_BY(caller, caller_label)                                                          \
  CONFIG_SAVE(caller, caller_label, CONFIG_SAVE_WRITTEN, "written"),                                   \
      CONFIG_SAVE(caller, caller_label, CONFIG_SAVE_UNCHANGED, "unchanged"),                           \
      CONFIG_SAVE(caller, caller_label, CONFIG_SAVE_REFUSED_UNREADABLE, "refused_unreadable"),         \
      CONFIG_SAVE(caller, caller_label, CONFIG_SAVE_LOCK_TIMEOUT, "lock_timeout"),                     \
      CONFIG_SAVE(caller, caller_label, CONFIG_SAVE_FAILED, "failed")

// Series of the same metric must be listed together (checked below).
#if defined(BOARD_CUSTOM)
bool sample_voice_recorded_seconds(int64_t *value) {
  *value = voice_recorded_ms.value() / 1000;
  return true;
}
#endif

constexpr MetricDesc registry[] = {
    // Time from subscribe() (or a reconnect) to the topic's retained value, by stage: total, queued
    // (until the SUBSCRIBE was sent), suback (SUBSCRIBE to SUBACK) and data (SUBACK to the value).
    SUBSCRIBE_LATENCY(CAUSE_SUBSCRIBE, "subscribe", STAGE_TOTAL, "total"),
    SUBSCRIBE_LATENCY(CAUSE_SUBSCRIBE, "subscribe", STAGE_QUEUED, "queued"),
    SUBSCRIBE_LATENCY(CAUSE_SUBSCRIBE, "subscribe", STAGE_SUBACK, "suback"),
    SUBSCRIBE_LATENCY(CAUSE_SUBSCRIBE, "subscribe", STAGE_DATA, "data"),
    SUBSCRIBE_LATENCY(CAUSE_RECONNECT, "reconnect", STAGE_TOTAL, "total"),
    SUBSCRIBE_LATENCY(CAUSE_RECONNECT, "reconnect", STAGE_QUEUED, "queued"),
    SUBSCRIBE_LATENCY(CAUSE_RECONNECT, "reconnect", STAGE_SUBACK, "suback"),
    SUBSCRIBE_LATENCY(CAUSE_RECONNECT, "reconnect", STAGE_DATA, "data"),
    // Time each MQTT event handler holds the MQTT client task, per call. Every handler is called for
    // every event it registered for and returns early for topics it does not own, so _count is calls
    // and the slow buckets show which handler holds the task up, and for how long.
    metric("nspanel_mqtt_handler_duration_seconds", mqtt_handler_duration[HANDLER_MQTT_MANAGER], {"handler", "mqtt_manager"}),
    metric("nspanel_mqtt_handler_duration_seconds", mqtt_handler_duration[HANDLER_NSPM_CONFIG_MANAGER], {"handler", "nspm_config_manager"}),
    metric("nspanel_mqtt_handler_duration_seconds", mqtt_handler_duration[HANDLER_ROOM_MANAGER], {"handler", "room_manager"}),
    metric("nspanel_mqtt_handler_duration_seconds", mqtt_handler_duration[HANDLER_INTERFACE_MANAGER], {"handler", "interface_manager"}),
    metric("nspanel_mqtt_handler_duration_seconds", mqtt_handler_duration[HANDLER_BUTTON_MANAGER], {"handler", "button_manager"}),
    metric("nspanel_mqtt_handler_duration_seconds", mqtt_handler_duration[HANDLER_UPDATE_MANAGER], {"handler", "update_manager"}),
    metric("nspanel_mqtt_handler_duration_seconds", mqtt_handler_duration[HANDLER_BUZZER_MANAGER], {"handler", "buzzer_manager"}),
    metric("nspanel_mqtt_handler_duration_seconds", mqtt_handler_duration[HANDLER_PANEL_CLOCK], {"handler", "panel_clock"}),
    metric("nspanel_mqtt_handler_duration_seconds", mqtt_handler_duration[HANDLER_SCREENSAVER_PAGE], {"handler", "screensaver_page"}),
    metric("nspanel_mqtt_handler_duration_seconds", mqtt_handler_duration[HANDLER_ENTITY_PAGE], {"handler", "entity_page"}),
    // How deep mqtt_dispatch's stack went, credited to the handler whose callback set each new peak.
    metric("nspanel_mqtt_handler_stack_peak_bytes", mqtt_handler_stack_peak[HANDLER_MQTT_MANAGER], {"handler", "mqtt_manager"}),
    metric("nspanel_mqtt_handler_stack_peak_bytes", mqtt_handler_stack_peak[HANDLER_NSPM_CONFIG_MANAGER], {"handler", "nspm_config_manager"}),
    metric("nspanel_mqtt_handler_stack_peak_bytes", mqtt_handler_stack_peak[HANDLER_ROOM_MANAGER], {"handler", "room_manager"}),
    metric("nspanel_mqtt_handler_stack_peak_bytes", mqtt_handler_stack_peak[HANDLER_INTERFACE_MANAGER], {"handler", "interface_manager"}),
    metric("nspanel_mqtt_handler_stack_peak_bytes", mqtt_handler_stack_peak[HANDLER_BUTTON_MANAGER], {"handler", "button_manager"}),
    metric("nspanel_mqtt_handler_stack_peak_bytes", mqtt_handler_stack_peak[HANDLER_UPDATE_MANAGER], {"handler", "update_manager"}),
    metric("nspanel_mqtt_handler_stack_peak_bytes", mqtt_handler_stack_peak[HANDLER_BUZZER_MANAGER], {"handler", "buzzer_manager"}),
    metric("nspanel_mqtt_handler_stack_peak_bytes", mqtt_handler_stack_peak[HANDLER_PANEL_CLOCK], {"handler", "panel_clock"}),
    metric("nspanel_mqtt_handler_stack_peak_bytes", mqtt_handler_stack_peak[HANDLER_SCREENSAVER_PAGE], {"handler", "screensaver_page"}),
    metric("nspanel_mqtt_handler_stack_peak_bytes", mqtt_handler_stack_peak[HANDLER_ENTITY_PAGE], {"handler", "entity_page"}),
    // Writes to the display, paced by NextionWindow so they never overflow its serial buffer. Every
    // write is in the wait histogram, so its _count is writes by class and its buckets how long they
    // waited for room. Bulk writes may use only half the window, keeping the rest for normal ones.
    metric("nspanel_nextion_window_wait_seconds", nextion_window_wait[NEXTION_WRITE_NORMAL], {"class", "normal"}),
    metric("nspanel_nextion_window_wait_seconds", nextion_window_wait[NEXTION_WRITE_BULK], {"class", "bulk"}),
    sampled_counter("nspanel_nextion_window_waits_total", sample_nextion_window_stat<&NextionWindow::stats_t::waits>),
    sampled_counter("nspanel_nextion_window_wait_timeouts_total", sample_nextion_window_stat<&NextionWindow::stats_t::wait_timeouts>),
    metric("nspanel_nextion_window_wait_max_milliseconds", sample_nextion_window_stat<&NextionWindow::stats_t::wait_max_ms>),
    metric("nspanel_nextion_window_bytes", sample_nextion_window_bytes<NextionWindow::write_class::NORMAL>, {"class", "normal"}),
    metric("nspanel_nextion_window_bytes", sample_nextion_window_bytes<NextionWindow::write_class::BULK>, {"class", "bulk"}),
    metric("nspanel_nextion_window_inflight_bytes", sample_nextion_window_inflight),
    sampled_counter("nspanel_nextion_commands_total", sample_nextion_window_stat<&NextionWindow::stats_t::commands>),
    sampled_counter("nspanel_nextion_command_errors_total", sample_nextion_window_stat<&NextionWindow::stats_t::errors>),
    // Commands the display never answered: dropped in an overflow it reported, or for no known reason.
    sampled_counter("nspanel_nextion_commands_unanswered_total", sample_nextion_window_stat<&NextionWindow::stats_t::lost_in_overflow>, {"reason", "overflow"}),
    sampled_counter("nspanel_nextion_commands_unanswered_total", sample_nextion_window_stat<&NextionWindow::stats_t::missing>, {"reason", "missing"}),
    sampled_counter("nspanel_nextion_unsolicited_replies_total", sample_nextion_window_stat<&NextionWindow::stats_t::unsolicited>),
    sampled_counter("nspanel_nextion_window_resets_total", sample_nextion_window_stat<&NextionWindow::stats_t::resets>),
    metric("nspanel_wifi_disconnects_total", wifi_disconnects[WIFI_DISCONNECT_BEACON_TIMEOUT], {"reason", "beacon_timeout"}),
    metric("nspanel_wifi_disconnects_total", wifi_disconnects[WIFI_DISCONNECT_NO_AP_FOUND], {"reason", "no_ap_found"}),
    metric("nspanel_wifi_disconnects_total", wifi_disconnects[WIFI_DISCONNECT_AUTH_FAIL], {"reason", "auth_fail"}),
    metric("nspanel_wifi_disconnects_total", wifi_disconnects[WIFI_DISCONNECT_ASSOC_FAIL], {"reason", "assoc_fail"}),
    metric("nspanel_wifi_disconnects_total", wifi_disconnects[WIFI_DISCONNECT_AP_DISASSOC], {"reason", "ap_disassoc"}),
    metric("nspanel_wifi_disconnects_total", wifi_disconnects[WIFI_DISCONNECT_CONNECTION_FAIL], {"reason", "connection_fail"}),
    metric("nspanel_wifi_disconnects_total", wifi_disconnects[WIFI_DISCONNECT_OTHER], {"reason", "other"}),
    metric("nspanel_wifi_ap_changes_total", wifi_ap_changes[WIFI_AP_CHANGE_STALLED], {"reason", "stalled"}),
    metric("nspanel_wifi_ap_changes_total", wifi_ap_changes[WIFI_AP_CHANGE_ROAMED], {"reason", "roamed"}),
    metric("nspanel_eth_link_downs_total", eth_link_downs),
    metric("nspanel_network_interface", sample_network_interface),
    metric("nspanel_wifi_power_save_mode", sample_power_save_mode),
    sampled_counter("nspanel_wifi_power_save_seconds_total", sample_power_save_seconds<0>, {"mode", "none"}),
    sampled_counter("nspanel_wifi_power_save_seconds_total", sample_power_save_seconds<1>, {"mode", "modem_sleep"}),
    metric("nspanel_wifi_power_save_set_failures_total", power_save_set_failures),
    metric("nspanel_mqtt_connects_total", mqtt_connects),
    metric("nspanel_mqtt_disconnects_total", mqtt_disconnects),
    // The same disconnects by why (mqtt::DisconnectReason). The panel also logs each one, with its raw error codes
    // and the heap at the time, once it is connected again.
    MQTT_DISCONNECTS_BY(mqtt::DisconnectReason::NETWORK_DOWN),
    MQTT_DISCONNECTS_BY(mqtt::DisconnectReason::REQUESTED),
    MQTT_DISCONNECTS_BY(mqtt::DisconnectReason::NO_MEM),
    MQTT_DISCONNECTS_BY(mqtt::DisconnectReason::CLOSED_BY_BROKER),
    MQTT_DISCONNECTS_BY(mqtt::DisconnectReason::CONNECTION_REFUSED),
    MQTT_DISCONNECTS_BY(mqtt::DisconnectReason::TRANSPORT),
    MQTT_DISCONNECTS_BY(mqtt::DisconnectReason::TIMEOUT),
    MQTT_DISCONNECTS_BY(mqtt::DisconnectReason::UNKNOWN),
    metric("nspanel_mqtt_last_connection_seconds", mqtt_last_connection_seconds),
    // The subscriptions core (MqttSubscriptions): filters it keeps subscribed at the broker, and the
    // released STATE filters it keeps for 60 s in case they are wanted again.
    metric("nspanel_mqtt_subscriptions", sample_mqtt_stat<&mqtt::Stats::filters_active>, {"state", "active"}),
    metric("nspanel_mqtt_subscriptions", sample_mqtt_stat<&mqtt::Stats::filters_lingering>, {"state", "lingering"}),
    // Handles held by the managers (one filter can have several).
    metric("nspanel_mqtt_subscription_holders", sample_mqtt_stat<&mqtt::Stats::holders>),
    // The last value of every STATE topic that something holds (or held in the last 60 s).
    metric("nspanel_mqtt_cache_entries", sample_mqtt_stat<&mqtt::Stats::cache_entries>),
    metric("nspanel_mqtt_cache_bytes", sample_mqtt_stat<&mqtt::Stats::cache_bytes>),
    // Messages received and not yet handed to their holders: a growing value means mqtt_dispatch is behind.
    metric("nspanel_mqtt_deliveries_pending", sample_mqtt_stat<&mqtt::Stats::state_pending>, {"kind", "state"}),
    metric("nspanel_mqtt_deliveries_pending", sample_mqtt_stat<&mqtt::Stats::commands_pending>, {"kind", "command"}),
    sampled_counter("nspanel_mqtt_messages_received_total", sample_mqtt_stat<&mqtt::Stats::messages_received>),
    // STATE values replaced by a newer one before mqtt_dispatch delivered them (only the newest is delivered).
    sampled_counter("nspanel_mqtt_state_coalesced_total", sample_mqtt_stat<&mqtt::Stats::state_coalesced>),
    // Retained values the broker replayed after a reconnect that were identical to what was cached.
    sampled_counter("nspanel_mqtt_replays_skipped_total", sample_mqtt_stat<&mqtt::Stats::replays_skipped>),
    // Messages we could not deliver: too large, cut short by a disconnect, or no room in the command queue.
    sampled_counter("nspanel_mqtt_messages_dropped_total", sample_mqtt_stat<&mqtt::Stats::dropped_oversize>, {"reason", "oversize"}),
    sampled_counter("nspanel_mqtt_messages_dropped_total", sample_mqtt_stat<&mqtt::Stats::dropped_fragments>, {"reason", "fragment"}),
    sampled_counter("nspanel_mqtt_messages_dropped_total", sample_mqtt_stat<&mqtt::Stats::dropped_commands>, {"reason", "command_queue_full"}),
    // SUBSCRIBE and UNSUBSCRIBE packets sent (including the retries and those that failed to send).
    sampled_counter("nspanel_mqtt_subscribe_requests_total", sample_mqtt_stat<&mqtt::Stats::subscribes_sent>, {"op", "subscribe"}),
    sampled_counter("nspanel_mqtt_subscribe_requests_total", sample_mqtt_stat<&mqtt::Stats::unsubscribes_sent>, {"op", "unsubscribe"}),
    // Sent again after a failed send, a rejection or no ack in 60 s.
    sampled_counter("nspanel_mqtt_subscribe_retries_total", sample_mqtt_stat<&mqtt::Stats::subscribe_retries>, {"op", "subscribe"}),
    sampled_counter("nspanel_mqtt_subscribe_retries_total", sample_mqtt_stat<&mqtt::Stats::unsubscribe_retries>, {"op", "unsubscribe"}),
    // No SUBACK/UNSUBACK within 60 s of the packet going out.
    sampled_counter("nspanel_mqtt_subscribe_timeouts_total", sample_mqtt_stat<&mqtt::Stats::subscribe_timeouts>, {"op", "subscribe"}),
    sampled_counter("nspanel_mqtt_subscribe_timeouts_total", sample_mqtt_stat<&mqtt::Stats::unsubscribe_timeouts>, {"op", "unsubscribe"}),
    // Time spent in esp_mqtt_client_publish(), which waits for esp-mqtt's lock and the socket.
    metric("nspanel_mqtt_publish_duration_seconds", publish_duration),
    metric("nspanel_mqtt_publish_failures_total", publish_failures_error, {"reason", "error"}),
    metric("nspanel_mqtt_publish_failures_total", publish_failures_disconnected, {"reason", "disconnected"}),
    // MqttManager::publish_async(): messages not sent, by why. stale = queued longer than its deadline.
    sampled_counter("nspanel_mqtt_publish_async_dropped_total", sample_outbound_dropped<mqtt::DropReason::FULL>, {"reason", "full"}),
    sampled_counter("nspanel_mqtt_publish_async_dropped_total", sample_outbound_dropped<mqtt::DropReason::DISCONNECTED>, {"reason", "disconnected"}),
    sampled_counter("nspanel_mqtt_publish_async_dropped_total", sample_outbound_dropped<mqtt::DropReason::NOMEM>, {"reason", "nomem"}),
    sampled_counter("nspanel_mqtt_publish_async_dropped_total", sample_outbound_dropped<mqtt::DropReason::STALE>, {"reason", "stale"}),
    // Most messages ever queued for the mqtt_out sender at once (the queue holds 16).
    metric("nspanel_mqtt_publish_async_queue_high_water", sample_outbound_high_water),
    // Queued to the publish returning: the delay publish_async() takes off its callers' tasks.
    metric("nspanel_mqtt_publish_async_wait_seconds", publish_async_wait),
    // Cost of a log call to whichever task logs, and of its serial echo when there is one.
    metric("nspanel_log_call_duration_seconds", log_call_duration),
    metric("nspanel_log_serial_write_duration_seconds", log_serial_write_duration),
    // Lines lost because the queue to the MQTT log publisher was full.
    metric("nspanel_log_lines_dropped_total", log_lines_dropped),
    // Button edges the queue to the buttons task had no room for (a press or release lost).
    metric("nspanel_button_events_dropped_total", button_events_dropped),
    // config.json saves by what asked for them and outcome; "unchanged" is a save skipped because nothing
    // changed. Writes only in the duration histogram, so its _count is writes attempted and its buckets the
    // flash cost.
    CONFIG_SAVES_BY(CONFIG_SAVE_BY_BOOT_DEFAULTS, "boot_defaults"),
    CONFIG_SAVES_BY(CONFIG_SAVE_BY_BUTTONS, "buttons"),
    CONFIG_SAVES_BY(CONFIG_SAVE_BY_US_LAYOUT, "us_layout"),
    CONFIG_SAVES_BY(CONFIG_SAVE_BY_LOOK, "look"),
    CONFIG_SAVES_BY(CONFIG_SAVE_BY_LOOK_CONFIRMED, "look_confirmed"),
    CONFIG_SAVES_BY(CONFIG_SAVE_BY_PANEL_NAME, "panel_name"),
    CONFIG_SAVES_BY(CONFIG_SAVE_BY_TIMERS, "timers"),
    CONFIG_SAVES_BY(CONFIG_SAVE_BY_FIRMWARE_UPDATE, "firmware_update"),
    CONFIG_SAVES_BY(CONFIG_SAVE_BY_GUI_UPDATE, "gui_update"),
    CONFIG_SAVES_BY(CONFIG_SAVE_BY_COMMAND, "command"),
    CONFIG_SAVES_BY(CONFIG_SAVE_BY_WEB_UI, "web_ui"),
    CONFIG_SAVES_BY(CONFIG_SAVE_BY_TIMEZONE, "timezone"),
    metric("nspanel_config_write_duration_seconds", config_write_duration),
    metric("nspanel_config_written_bytes_total", config_written_bytes),
    metric("nspanel_config_file_bytes", config_file_bytes),
    metric("nspanel_config_load_state", config_load_state),
    // What set the wall clock last (0 not set, 1 SNTP, 2 the manager), and how often each one has.
    metric("nspanel_clock_source", clock_source),
    metric("nspanel_clock_sets_total", clock_sets[CLOCK_SOURCE_SNTP], {"source", "sntp"}),
    metric("nspanel_clock_sets_total", clock_sets[CLOCK_SOURCE_MANAGER], {"source", "manager"}),
    // The last firmware update, by phase. Kept across the reboot that ends it.
    metric("nspanel_firmware_update_last_phase_milliseconds", sample_firmware_phase_ms<FIRMWARE_PHASE_CONNECT>, {"phase", "connect"}),
    metric("nspanel_firmware_update_last_phase_milliseconds", sample_firmware_phase_ms<FIRMWARE_PHASE_ERASE>, {"phase", "erase"}),
    metric("nspanel_firmware_update_last_phase_milliseconds", sample_firmware_phase_ms<FIRMWARE_PHASE_TRANSFER>, {"phase", "transfer"}),
    metric("nspanel_firmware_update_last_phase_milliseconds", sample_firmware_phase_ms<FIRMWARE_PHASE_FINISH>, {"phase", "finish"}),
    metric("nspanel_firmware_update_last_image_bytes", sample_firmware_image_bytes),
    metric("nspanel_log_queue_high_water", log_queue_high_water),
    // Time spent in each of our esp_timer callbacks. They share one task with every other timer,
    // Wi-Fi's included, so a slow one delays them all.
    metric("nspanel_esp_timer_callback_duration_seconds", esp_timer_callback_duration[TIMER_STATUS_UPDATE], {"callback", "status_update"}),
    metric("nspanel_esp_timer_callback_duration_seconds", esp_timer_callback_duration[TIMER_BUZZER_STEP], {"callback", "buzzer_step"}),
    metric("nspanel_esp_timer_callback_duration_seconds", esp_timer_callback_duration[TIMER_BUTTON], {"callback", "button"}),
    metric("nspanel_esp_timer_callback_duration_seconds", esp_timer_callback_duration[TIMER_SPECIAL_MODE], {"callback", "special_mode"}),
    metric("nspanel_esp_timer_callback_duration_seconds", esp_timer_callback_duration[TIMER_SPECIAL_MODE_TIMEOUT], {"callback", "special_mode_timeout"}),
    metric("nspanel_esp_timer_callback_duration_seconds", esp_timer_callback_duration[TIMER_ALLOC_FAIL_REPORT], {"callback", "alloc_fail_report"}),
    metric("nspanel_heap_size_bytes", sample_heap_size<HEAP_INTERNAL>, {"pool", "internal"}),
    metric("nspanel_heap_size_bytes", sample_heap_size<HEAP_PSRAM>, {"pool", "psram"}),
    metric("nspanel_heap_free_bytes", sample_heap_free<HEAP_INTERNAL>, {"pool", "internal"}),
    metric("nspanel_heap_free_bytes", sample_heap_free<HEAP_PSRAM>, {"pool", "psram"}),
    metric("nspanel_heap_min_free_bytes", sample_heap_min_free<HEAP_INTERNAL>, {"pool", "internal"}),
    metric("nspanel_heap_min_free_bytes", sample_heap_min_free<HEAP_PSRAM>, {"pool", "psram"}),
    metric("nspanel_heap_largest_free_block_bytes", sample_heap_largest_free_block<HEAP_INTERNAL>, {"pool", "internal"}),
    // Failed heap allocations (the callback in AllocFailMonitor.cpp), by the pool the request was for.
    metric("nspanel_heap_alloc_failures_total", heap_alloc_failures[POOL_INTERNAL], {"pool", "internal"}),
    metric("nspanel_heap_alloc_failures_total", heap_alloc_failures[POOL_PSRAM], {"pool", "psram"}),
    metric("nspanel_heap_alloc_failures_total", heap_alloc_failures[POOL_OTHER], {"pool", "other"}),
    metric("nspanel_heap_alloc_failure_last_size_bytes", heap_alloc_failure_last_size),
    metric("nspanel_boot_after_alloc_failure", boot_after_alloc_failure),
    metric("nspanel_uptime_seconds", sample_uptime),
#if defined(BOARD_CUSTOM)
    metric("nspanel_voice_recordings_total", voice_recordings[VOICE_SENT], {"outcome", "sent"}),
    metric("nspanel_voice_recordings_total", voice_recordings[VOICE_CANCELLED], {"outcome", "cancelled"}),
    metric("nspanel_voice_recordings_total", voice_recordings[VOICE_TOO_SHORT], {"outcome", "too_short"}),
    metric("nspanel_voice_recordings_total", voice_recordings[VOICE_CAPTURE_FAILED], {"outcome", "capture_failed"}),
    metric("nspanel_voice_recordings_total", voice_recordings[VOICE_BUSY], {"outcome", "busy"}),
    metric("nspanel_voice_recordings_limit_total", voice_limit),
    sampled_counter("nspanel_voice_recorded_seconds_total", sample_voice_recorded_seconds),
    metric("nspanel_voice_announce_failures_total", voice_announce_failures),
    metric("nspanel_voice_http_requests_total", voice_http_requests[VOICE_HTTP_200], {"status", "200"}),
    metric("nspanel_voice_http_requests_total", voice_http_requests[VOICE_HTTP_206], {"status", "206"}),
    metric("nspanel_voice_http_requests_total", voice_http_requests[VOICE_HTTP_404], {"status", "404"}),
    metric("nspanel_voice_http_requests_total", voice_http_requests[VOICE_HTTP_410], {"status", "410"}),
    metric("nspanel_voice_http_requests_total", voice_http_requests[VOICE_HTTP_416], {"status", "416"}),
    metric("nspanel_voice_http_bytes_total", voice_http_bytes),
    metric("nspanel_voice_http_aborted_total", voice_http_aborted),
    metric("nspanel_voice_sink_overruns_total", voice_sink_overruns),
    metric("nspanel_screencast_frames_total", screencast_frames[SCREENCAST_ENCODED], {"result", "encoded"}),
    metric("nspanel_screencast_frames_total", screencast_frames[SCREENCAST_SENT], {"result", "sent"}),
    metric("nspanel_screencast_frames_total", screencast_frames[SCREENCAST_SKIPPED], {"result", "skipped"}),
    metric("nspanel_screencast_frames_total", screencast_frames[SCREENCAST_TORN], {"result", "torn"}),
    metric("nspanel_screencast_frames_total", screencast_frames[SCREENCAST_DROPPED], {"result", "dropped"}),
    metric("nspanel_screencast_frames_total", screencast_frames[SCREENCAST_FAILED], {"result", "failed"}),
    metric("nspanel_screencast_encode_duration_seconds", screencast_encode_duration),
    metric("nspanel_screencast_swap_wait_seconds", screencast_swap_wait),
    metric("nspanel_screencast_bytes_total", screencast_bytes),
    metric("nspanel_screencast_send_stalls_total", screencast_send_stalls),
    metric("nspanel_screencast_active", screencast_active),
#endif
};
static_assert(metrics_names_grouped(registry), "List every series of a metric next to each other in the registry");

// 64-bit totals for the scrape (see Metrics::write_text()). Only touched under scrape_mutex.
uint64_t totals[metrics_n_totals(registry)];
SemaphoreHandle_t scrape_mutex = NULL;

} // namespace

void init() {
  if (scrape_mutex == NULL) {
    scrape_mutex = xSemaphoreCreateMutex();
  }
}

void firmware_update_timed(const uint32_t phase_ms[FIRMWARE_PHASE_COUNT], uint32_t image_bytes) {
  for (int i = 0; i < FIRMWARE_PHASE_COUNT; i++) {
    firmware_phase_ms[i].store(phase_ms[i], std::memory_order_relaxed);
  }
  firmware_image_bytes.store(image_bytes, std::memory_order_relaxed);
  firmware_update_known.store(true, std::memory_order_release);
}

esp_err_t write(Metrics::Sink sink, void *ctx) {
  // esp_http_server runs every handler on its one task, so scrapes cannot overlap today. The lock
  // keeps the totals consistent should that change (e.g. an async handler).
  if (scrape_mutex == NULL || xSemaphoreTake(scrape_mutex, pdMS_TO_TICKS(1000)) != pdPASS) {
    return ESP_ERR_TIMEOUT;
  }
  // First: the heap low-point window must close before this scrape allocates anything.
  HeapMetrics::scrape_begin();
  mqtt_stats = MqttManager::subscription_stats();
  outbound_stats = MqttManager::outbound_stats();
  bool ok = Metrics::write_text(registry, sizeof(registry) / sizeof(registry[0]), totals, sink, ctx);
  if (ok) {
    Metrics::TextWriter extra(sink, ctx);
    HeapMetrics::write(extra);
    AllocFailMonitor::write_reset_reason(extra);
    ok = extra.flush();
  }
  xSemaphoreGive(scrape_mutex);
  return ok ? ESP_OK : ESP_FAIL;
}

} // namespace PanelMetrics

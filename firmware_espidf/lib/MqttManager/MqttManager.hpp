#pragma once
#include <NetworkManager.hpp>
#include <atomic>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <esp_timer.h>
#include <mqtt_client.h>
#include <atomic>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace mqtt {
struct Stats;
struct OutboundStats;
}

class MqttManager {
public:
  /** Size and traffic counters of the MQTT subscriptions, for the metrics. Any task. */
  static mqtt::Stats subscription_stats();

  /** Drop counts and queue high-water mark of publish_async(), for the metrics. Any task. */
  static mqtt::OutboundStats outbound_stats();

  /**
   * @brief Start the MQTT client and try to connecto to @param server with given port, username and password
   * @param server: Address to MQTT server
   * @param port: port number used to connect to MQTT server
   * @param username: Login username, blank if anonymous
   * @param password: Login password, blank if anonymous
   */
  static void start(std::string *server, uint16_t *port, std::string *username, std::string *password);

  /**
   * @brief Check if currently connected to MQTT
   * @return True if connected, otherwise false
   */
  static bool connected();

  /**
   * @brief Send data to the given topic
   * @param topic: The MQTT topic to send data to
   * @param data: The data to send
   * @param data_length: The length of the data to send (number of bytes)
   * @param retain: Should MQTT retain the message
   * @param qos: MQTT quality of service: 0 (the default), 1 or 2
   * @return ESP_OK in case it was successful or ESP_ERR_NOT_FINISHED in case publish failed.
   */
  static esp_err_t publish(std::string topic, const char *data, size_t data_length, bool retain, int qos = 0);

  /**
   * @brief Queue a message for the mqtt_out task to publish, and return at once. The rule: use
   * publish_async() from any task that is not a dedicated one, and publish() only from a task whose
   * only job is to wait on the network. publish() blocks its caller for up to network.timeout_ms
   * (10 s) on a stalled link, and holds up everything queued behind that caller (the UI, the
   * default event loop, mqtt_dispatch); this does not.
   *
   * Never blocks and may be called from any task. The topic and payload are copied (PSRAM first, then
   * internal RAM), so the caller keeps its buffers. The queue holds 16 messages. Messages are published
   * in order, ahead of any log lines.
   *
   * A message is dropped, not retried, if MQTT is not connected (when queued, and again when it comes
   * up for sending), the queue is full, there is no memory for the copy, or it waited longer than
   * max_age_ms. Drops are counted in nspanel_mqtt_publish_async_dropped_total{reason} and logged at
   * most once a minute. Whether the publish itself succeeded is not reported: it is logged by publish().
   *
   * @param max_age_ms: Drop the message as stale if it is still queued after this long, because
   * replaying a tap seconds late is worse than losing it. 0 = no deadline, for state that must go out.
   * @return false if the message was dropped here (queue full, not connected, no memory).
   */
  static bool publish_async(std::string_view topic, const void *data, size_t length, bool retain, int qos = 0, uint32_t max_age_ms = 0);

  /**
   * @brief Queue a log line for the mqtt_out task to publish on the panel's log topic. Takes ownership
   * of @param line (heap, NUL-terminated, freed with free()), whether or not it is queued. Never blocks:
   * it runs on whichever task logs. If the queue (16 lines) is full the line is dropped and counted, and
   * mqtt_out reports the count to the manager.
   */
  static void queue_log_line(char *line);

  /**
   * @brief Be told when the broker connection comes up or goes down. Called on the MQTT client task, after
   * MqttManager has dealt with the event itself, with true for a connect and false for a disconnect. Timed as
   * metrics_id (a PanelMetrics::MqttHandler) like a handler. Unlike a message callback it runs on the MQTT task, so
   * it must be quick and must not wait on MQTT. Up to four listeners; register at start-up, not from a callback.
   * @return false if the table is full.
   */
  static bool add_connection_listener(void (*listener)(bool connected), int metrics_id);

private:
  // In MqttManager.cpp, so this header does not need PanelMetrics.hpp (PlatformIO's LDF does not
  // follow includes made from another library's headers).
  static void _record_handler_duration(int id, int64_t elapsed_us);

  struct ConnectionListener {
    void (*listener)(bool connected);
    int metrics_id;
  };
  static inline ConnectionListener _connection_listeners[4];
  static inline std::atomic<size_t> _connection_listener_count = 0;
  static void _notify_connection_listeners(bool connected);

  /**
   * The one handler on esp-mqtt's event loop: times _handle_event() as the "mqtt_manager" handler in
   * nspanel_mqtt_handler_duration_seconds, which is how long each event holds the MQTT client task.
   * Consumers subscribe with mqtt::subscribe() (MqttSubscriptions.hpp) and get their messages on the
   * mqtt_dispatch task, never here.
   */
  static void _mqtt_event_handler(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data);

  /** Handle one MQTT event: connection state, the subscription core, the connection listeners. */
  static void _handle_event(int32_t event_id, void *event_data);

  /**
   * Default event loop handler for IP_EVENT_STA_GOT_IP and IP_EVENT_ETH_GOT_IP: retries the broker
   * now rather than at the end of esp-mqtt's reconnect wait.
   */
  static void _got_ip_event_handler(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data);

  /**
   * NetworkManager's interface change listener (default event loop): the default route moved between Ethernet and
   * Wi-Fi, so the connection is dropped and re-made at once on the new path.
   */
  static void _network_path_changed_handler(NetworkManager::Interface from, NetworkManager::Interface to);
  // Set when _network_path_changed_handler() dropped the connection: the DISCONNECTED event then skips the reconnect wait.
  static inline std::atomic<bool> _reconnect_on_disconnect = false;

  /**
   * The broker housekeeping task (mqtt_subs): on every pass it first publishes the "online"
   * status if a connect still owes it (_send_online_update), then sends whatever
   * SUBSCRIBE/UNSUBSCRIBE traffic is due (mqtt::Subscriptions::service(), see MqttSubscriptions.hpp).
   * Both can block for seconds on a weak link, so neither happens on the MQTT client task or the
   * default event loop. Woken by mqtt::Subscription changes, connect and SUBACK and otherwise every
   * second (sooner when an online status retry is due), to retry failed or unacknowledged packets
   * and end lingers. Created once in start() and never deleted: esp-mqtt dispatches its events
   * synchronously on whichever task called into it, so MQTT_EVENT_DISCONNECTED can be delivered
   * to _mqtt_event_handler on this very task, from inside a publish or a subscribe. Deleting it
   * from there would orphan esp-mqtt's internal API lock and wedge the client for good.
   */
  static void _task_manage_subscriptions(void *param);

  /**
   * Where the online status stands, for _send_online_update. Only mqtt_subs touches it.
   */
  struct OnlineUpdate {
    uint32_t generation = 0;      // The _online_update_generation last seen.
    bool pending = false;         // That generation is a connect whose "online" is not published yet.
    int64_t next_attempt_us = 0;  // After a failed publish, when to try again (esp_timer clock).
  };

  /**
   * Publish the retained "online" status once per connect, retrying every 5s until it succeeds.
   * Gives up when its generation is superseded (a disconnect or a newer connect) or the client is
   * disconnected. Never sleeps: a retry is due at next_attempt_us, and the task's wait is cut short
   * for it, so a failing publish does not hold up the SUBSCRIBE traffic.
   */
  static void _send_online_update(OnlineUpdate &online);

  /**
   * The sender task (mqtt_out): publishes what publish_async() queued, then the log lines queued by
   * queue_log_line(). It drains publish_async() messages first on every wake, and again after every
   * log line, so a tap never waits behind a burst of logs (only behind the one line in flight). Woken
   * by a task notification, sent after each message is queued. Created once in start() and never
   * deleted, for the same reason as mqtt_subs: esp-mqtt can deliver MQTT_EVENT_DISCONNECTED to
   * _mqtt_event_handler on this task from inside a publish.
   */
  static void _task_outbound(void *param);

  /**
   * The delivery task (mqtt_dispatch): runs the callbacks of mqtt::Subscription holders, through
   * mqtt::Subscriptions::deliver(), off the MQTT client task. Woken by a task notification whenever
   * there is something to deliver. Its stack is internal RAM, never PSRAM: callbacks may write flash.
   */
  static void _task_dispatch(void *param);

  /**
   * The configuration used to init and setup the MQTT client.
   */
  static inline esp_mqtt_client_config_t _mqtt_config;

  /**
   * The underlying MQTT client that is used
   */
  static inline esp_mqtt_client_handle_t _mqtt_client;

  /**
   * Are we connected to the MQTT manager?
   */
  static inline bool _connected = false;

  /**
   * Topic to send state updates (online/offline) to when connected/disconnected
   */
  static inline std::string _state_topic;

  /**
   * When disconnected from MQTT, send this message to tell all other entities on MQTT that the panel is offline.
   */
  static inline std::string _last_will_message;

  /**
   * Pre-built "online" JSON payload published by _send_online_update.
   * Built once in start() so the task holds no heap allocation of its own.
   */
  static inline std::string _online_status_message;

  /**
   * Bumped on every connect and every disconnect. _send_online_update picks up a new connect from
   * it and stops retrying as soon as it changes, so a retry left over from a dropped connection
   * can never publish "online" on behalf of a connection that is gone.
   */
  static inline std::atomic<uint32_t> _online_update_generation = 0;
};
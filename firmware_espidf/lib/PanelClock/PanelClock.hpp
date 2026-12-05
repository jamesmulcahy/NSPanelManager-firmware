#pragma once
#include <atomic>
#include <esp_event.h>
#include <MqttSubscriptions.hpp>
#include <PanelMetrics.hpp>
#include <cstdint>
#include <sys/time.h>
#include <string>

ESP_EVENT_DECLARE_BASE(PANEL_CLOCK_EVENT);

enum panel_clock_event {
  // The wall clock was set for the first time since boot, by SNTP or from the manager. Posted once to the default
  // event loop, with no data. From then on is_set() is true.
  CLOCK_SET,
};

// Sets the panel's wall clock by SNTP, from the NTP server the DHCP server names (option 42), and otherwise from
// the time the manager sends on nspanel/mqttmanager_<address>/status/epoch. The manager's time is only used while
// SNTP has not synced recently (_SNTP_FRESH_FOR_SYNC_INTERVALS), so a network without an NTP server, or one whose
// server is down, still gets the time. The timezone comes from NSPanelConfig.tz_posix, and is kept in config.json
// (ConfigManager::tz_posix) and applied at boot, so local time is right from the first SNTP sync, before the manager
// is reachable or without it. With no NTP server and an older manager, which sends neither, the clock is never set
// and is_set() stays false, so anything using the wall clock must check is_set() first.
class PanelClock {
public:
  /**
   * @brief Apply the timezone saved in config.json and start SNTP, taking its server from DHCP. Call after
   * ConfigManager::load_config(), after NetworkManager::init() and before WiFiManager::start_client() and EthernetManager::start(): lwIP only takes
   * the NTP server from a DHCP lease that arrives once this has run.
   */
  static void start_sntp();

  /**
   * @brief Register for config updates, which give the manager address to subscribe to the epoch topic of and
   * the timezone, and for MQTT messages on that topic. Call after MqttManager::start().
   */
  static void init();

  /**
   * @brief Whether the wall clock has been set, by SNTP or from the manager, since boot. Until then time() and
   * gettimeofday() count from the Unix epoch at boot and must not be shown or used as the real time.
   */
  static bool is_set();

private:
  /**
   * @brief Subscribe to the epoch topic for the current manager address, moving the subscription if the
   * address has changed, and apply the timezone from the config, saving it to config.json if it differs.
   */
  static void _config_event_handler(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data);

  /**
   * @brief Set the clock from a message on the epoch topic, unless SNTP has synced recently.
   */
  static void _mqtt_message_handler(const mqtt::Message &message, void *context);

  /**
   * @brief Called by lwIP on the tcpip task once SNTP has set the clock.
   */
  static void _sntp_sync_handler(struct timeval *tv);

  /**
   * @brief Restart SNTP on a new IP address, so the first sync happens now instead of at the next retry. The
   * lease has given lwIP the NTP server by then.
   */
  static void _ip_event_handler(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data);

  /**
   * @brief Whether SNTP has set the clock within the last _SNTP_FRESH_FOR_SYNC_INTERVALS sync intervals.
   */
  static bool _sntp_is_fresh();

  /**
   * @brief Record in the metrics that @param source set the clock and, the first time since boot, log it and post
   * CLOCK_SET. Callable from any task: the post does not wait.
   */
  static void _clock_was_set(PanelMetrics::ClockSource source, int64_t epoch_ms);

  /**
   * @brief Set the TZ environment variable to tz_posix and call tzset(), unless it is already set to that.
   * An empty rule unsets TZ, so local time is UTC. @param source names where the rule came from, for the log.
   */
  static void _apply_timezone(const std::string &tz_posix, const char *source);

  /**
   * @brief Log the local time, as the panel's own clock and timezone give it, so the rule newlib actually applied
   * can be checked against tz_posix.
   */
  static void _log_local_time();

  static inline std::atomic<bool> _clock_set = false;

  // When SNTP last set the clock, by esp_timer_get_time(), or -1 if it hasn't since boot.
  static inline std::atomic<int64_t> _last_sntp_sync_us = -1;

  // SNTP syncs every CONFIG_LWIP_SNTP_UPDATE_DELAY. Missing one is normal (a lost packet, a slow retry); missing two
  // means the server is gone, and the manager's time takes over again.
  static constexpr int64_t _SNTP_FRESH_FOR_SYNC_INTERVALS = 2;

  // The epoch topic's STATE hold, replaced (and _generation bumped, which its deliveries carry as context) when the
  // manager address changes. _epoch_topic is only accessed from the default event loop task.
  static inline mqtt::Subscription _subscription;
  static inline std::atomic<uint32_t> _generation = 0;
  static inline std::string _epoch_topic;

  // Only accessed from app_main (start_sntp(), before the default event loop runs any of this class's handlers) and
  // then the default event loop task.
  static inline std::string _tz_posix;
};

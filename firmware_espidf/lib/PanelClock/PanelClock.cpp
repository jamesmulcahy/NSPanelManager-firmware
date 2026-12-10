#include <ConfigManager.hpp>
#include <EpochParser.hpp>
#include <MqttSubscriptions.hpp>
#include <PanelMetrics.hpp>
#include <NSPM_ConfigManager.hpp>
#include <NSPM_ConfigManager_event.hpp>
#include <PanelClock.hpp>
#include <cstdlib>
#include <ctime>
#include <esp_log.h>
#include <esp_netif.h>
#include <esp_netif_sntp.h>
#include <esp_sntp.h>
#include <esp_timer.h>
#include <sys/time.h>

// Defined here, not `static inline` in the header: see check_static_init.py.
mqtt::Subscription PanelClock::_subscription;
std::string PanelClock::_epoch_topic;
std::string PanelClock::_tz_posix;

ESP_EVENT_DEFINE_BASE(PANEL_CLOCK_EVENT);

void PanelClock::start_sntp() {
  esp_log_level_set("PanelClock", ConfigManager::log_level);

  // The manager's last timezone, so local time is right as soon as SNTP sets the clock, without waiting for the
  // manager's config (which may never come, if the manager is down).
  PanelClock::_apply_timezone(ConfigManager::tz_posix, "config.json");

  // No servers of its own: the panel only asks the NTP server the network names, never one on the internet.
  // Without one, the manager's time is all there is.
  esp_sntp_config_t config = ESP_NETIF_SNTP_DEFAULT_CONFIG_MULTIPLE(0, {});
  config.server_from_dhcp = true;
  config.wait_for_sync = false;
  config.sync_cb = &PanelClock::_sntp_sync_handler;
  esp_err_t res = esp_netif_sntp_init(&config);
  if (res != ESP_OK) {
    ESP_LOGE("PanelClock", "Failed to start SNTP: %s. The clock will only be set from the manager.", esp_err_to_name(res));
    return;
  }

  // QEMU's network is Ethernet.
  esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &PanelClock::_ip_event_handler, NULL);
  esp_event_handler_register(IP_EVENT, IP_EVENT_ETH_GOT_IP, &PanelClock::_ip_event_handler, NULL);
}

void PanelClock::_ip_event_handler(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data) {
  // lwIP's SNTP state belongs to the tcpip task, which wrote the server from the lease before this event was posted.
  ip_addr_t server = {};
  esp_netif_tcpip_exec(
      [](void *ctx) -> esp_err_t {
        const ip_addr_t *current = esp_sntp_getserver(0);
        if (current != NULL) {
          ip_addr_copy(*static_cast<ip_addr_t *>(ctx), *current);
        }
        return ESP_OK;
      },
      &server);
  if (ip_addr_isany(&server)) {
    ESP_LOGW("PanelClock", "The DHCP server names no NTP server. The clock will only be set from the manager.");
    return;
  }

  char address[IPADDR_STRLEN_MAX];
  ipaddr_ntoa_r(&server, address, sizeof(address));
  ESP_LOGI("PanelClock", "Syncing the clock with %s, the NTP server from DHCP.", address);
  if (esp_netif_sntp_start() != ESP_OK) {
    ESP_LOGW("PanelClock", "Failed to restart SNTP; it will sync at its next retry.");
  }
}

void PanelClock::_sntp_sync_handler(struct timeval *tv) {
  PanelClock::_last_sntp_sync_us = esp_timer_get_time();
  struct timeval now;
  if (tv == NULL) {
    gettimeofday(&now, NULL);
    tv = &now;
  }
  int64_t epoch_ms = static_cast<int64_t>(tv->tv_sec) * 1000 + tv->tv_usec / 1000;
  ESP_LOGD("PanelClock", "Clock synced by SNTP.");
  PanelClock::_clock_was_set(PanelMetrics::CLOCK_SOURCE_SNTP, epoch_ms);
}

bool PanelClock::_sntp_is_fresh() {
  int64_t last_us = PanelClock::_last_sntp_sync_us.load();
  if (last_us < 0) {
    return false;
  }
  int64_t fresh_for_us = static_cast<int64_t>(esp_sntp_get_sync_interval()) * 1000 * PanelClock::_SNTP_FRESH_FOR_SYNC_INTERVALS;
  return esp_timer_get_time() - last_us < fresh_for_us;
}

void PanelClock::_clock_was_set(PanelMetrics::ClockSource source, int64_t epoch_ms) {
  PanelMetrics::clock_sets[source].add();
  PanelMetrics::clock_source.set(static_cast<int32_t>(source) + 1); // 0 is "not set".

  if (!PanelClock::_clock_set.exchange(true)) {
    ESP_LOGI("PanelClock", "Clock set by %s to %lld ms since the Unix epoch.", source == PanelMetrics::CLOCK_SOURCE_SNTP ? "SNTP" : "the manager", epoch_ms);
    PanelClock::_log_local_time();
    // Timeout 0: this runs on the mqtt_dispatch or tcpip task, neither of which may wait on the default loop's
    // queue (see CLAUDE.md).
    if (esp_event_post(PANEL_CLOCK_EVENT, panel_clock_event::CLOCK_SET, NULL, 0, 0) != ESP_OK) {
      ESP_LOGW("PanelClock", "Failed to post CLOCK_SET; things waiting for the clock will not be told.");
    }
  }
}

void PanelClock::init() {
  esp_log_level_set("PanelClock", ConfigManager::log_level);

  esp_event_handler_register(NSPM_CONFIGMANAGER_EVENT, nspm_configmanager_event::CONFIG_LOADED, PanelClock::_config_event_handler, NULL);
}

bool PanelClock::is_set() {
  return PanelClock::_clock_set;
}

void PanelClock::_config_event_handler(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data) {
  // The manager address is only known once a register_accept has arrived, so the topic can't be subscribed earlier.
  std::string manager_address = NSPM_ConfigManager::get_manager_address();
  if (!manager_address.empty()) {
    std::string new_topic = "nspanel/mqttmanager_";
    new_topic.append(manager_address);
    new_topic.append("/status/epoch");

    if (new_topic != PanelClock::_epoch_topic) {
      PanelClock::_epoch_topic = new_topic;
      // Replacing the handle releases the old topic (none on the first config of this boot). A delivery from the
      // old hold that is still queued carries the old generation and is dropped.
      uint32_t generation = ++PanelClock::_generation;
      PanelClock::_subscription = mqtt::subscribe(new_topic, mqtt::Kind::STATE, &PanelClock::_mqtt_message_handler, reinterpret_cast<void *>(static_cast<uintptr_t>(generation)),
                                                  PanelMetrics::HANDLER_PANEL_CLOCK);
      if (!PanelClock::_subscription.active()) [[unlikely]] {
        ESP_LOGE("PanelClock", "Failed to subscribe to %s. The clock will not be set.", new_topic.c_str());
      }
    }
  }

  std::shared_ptr<NSPanelConfig> config;
  if (NSPM_ConfigManager::get_config(&config) == ESP_OK) {
    // An older manager doesn't send tz_posix, which then decodes as an empty string.
    std::string tz_posix = config->tz_posix != NULL ? config->tz_posix : "";
    PanelClock::_apply_timezone(tz_posix, "manager");
    // Kept for the next boot. Only this task changes ConfigManager::tz_posix, so reading it here needs no lock.
    if (tz_posix != ConfigManager::tz_posix) {
      if (ConfigManager::change(CONFIG_SAVE_BY_TIMEZONE, [&tz_posix]() { ConfigManager::tz_posix = tz_posix; }) == ESP_OK) {
        ESP_LOGI("PanelClock", "Saved timezone '%s'.", tz_posix.c_str());
      } else {
        ESP_LOGW("PanelClock", "Failed to save timezone '%s'; the next boot starts with '%s' until the manager sends it again.", tz_posix.c_str(),
                 ConfigManager::tz_posix.c_str());
      }
    }
  } else {
    ESP_LOGE("PanelClock", "Failed to get config, keeping the current timezone.");
  }
}

void PanelClock::_mqtt_message_handler(const mqtt::Message &message, void *context) {
  if (static_cast<uint32_t>(reinterpret_cast<uintptr_t>(context)) != PanelClock::_generation.load() || message.payload.empty()) {
    return; // A hold replaced since, or a cleared retained value.
  }

  // The manager never retains the time. A retained one was left by something else and could be any age. Neither
  // is one replayed from the cache.
  if (message.retained || message.cached) {
    ESP_LOGW("PanelClock", "Ignoring retained time on %.*s.", (int)message.topic.size(), message.topic.data());
    return;
  }

  std::optional<int64_t> epoch_ms = EpochParser::parse_ms(reinterpret_cast<const char *>(message.payload.data()), message.payload.size());
  if (!epoch_ms.has_value()) {
    ESP_LOGW("PanelClock", "Ignoring invalid time from manager: '%.*s'.", (int)message.payload.size(), reinterpret_cast<const char *>(message.payload.data()));
    return;
  }

  struct timeval now;
  gettimeofday(&now, NULL);
  int64_t now_ms = static_cast<int64_t>(now.tv_sec) * 1000 + now.tv_usec / 1000;

  // SNTP is the more accurate of the two, so the manager's time (which includes however long the message took to
  // arrive) would only move a good clock away from the right time.
  if (PanelClock::_sntp_is_fresh()) {
    ESP_LOGD("PanelClock", "Ignoring the manager's time, SNTP is in sync. The manager is %lld ms off the panel.", epoch_ms.value() - now_ms);
    return;
  }

  struct timeval new_time;
  new_time.tv_sec = static_cast<time_t>(epoch_ms.value() / 1000);
  new_time.tv_usec = static_cast<suseconds_t>((epoch_ms.value() % 1000) * 1000);
  // The clock is kept in UTC. Local time comes from the TZ rule (_apply_timezone()), so the panel follows DST
  // changes on its own, even while the manager is offline.
  if (settimeofday(&new_time, NULL) != 0) {
    ESP_LOGE("PanelClock", "Failed to set the clock to %lld ms.", epoch_ms.value());
    return;
  }

  // How far the clock had drifted since the last time, plus however long this message took to arrive.
  ESP_LOGD("PanelClock", "Clock set from manager, moved by %lld ms.", epoch_ms.value() - now_ms);
  PanelClock::_clock_was_set(PanelMetrics::CLOCK_SOURCE_MANAGER, epoch_ms.value());
}

void PanelClock::_apply_timezone(const std::string &rule, const char *source) {
  if (rule == PanelClock::_tz_posix) {
    return;
  }

  // newlib's tzset() and localtime_r() take the same lock, so _log_local_time() on the MQTT task can't see a
  // half-applied rule.
  if (rule.empty()) {
    unsetenv("TZ");
    ESP_LOGI("PanelClock", "No timezone from %s, local time is UTC.", source);
  } else {
    setenv("TZ", rule.c_str(), 1);
    ESP_LOGI("PanelClock", "Timezone set from %s to '%s'.", source, rule.c_str());
  }
  tzset();
  PanelClock::_tz_posix = rule;

  // Before the clock is set, local time would be some time on 1970-01-01, which says nothing about the rule.
  if (PanelClock::_clock_set) {
    PanelClock::_log_local_time();
  }
}

void PanelClock::_log_local_time() {
  time_t now = time(NULL);
  struct tm local;
  localtime_r(&now, &local);

  // newlib falls back to UTC for a rule it can't parse, so this shows whether tz_posix was understood.
  char formatted[64];
  strftime(formatted, sizeof(formatted), "%Y-%m-%d %H:%M:%S %Z (UTC%z)", &local);
  ESP_LOGI("PanelClock", "Local time is %s at %lld s since the Unix epoch.", formatted, static_cast<long long>(now));
}

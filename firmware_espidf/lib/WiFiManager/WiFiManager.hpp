#pragma once
#include <MutexWrapper.hpp>
#include <PanelMetrics.hpp>
#include <WifiApPolicy.hpp>
#include <atomic>
#include <dns_server.hpp>
#include <esp_wifi.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <string>
#include <vector>

#define WIFI_TIMEOUT_MS (1 * 60 * 1000)

class WiFiManager {
public:
  // Initialize WiFi
  static void init();

  /**
   * @brief Start the WiFi client in STA-mode and try to connect to given SSID.
   * @param ssid: The name of the WiFi to connect to.
   * @param psk: The password to connect to the WiFi.
   * @param hostname: The hostname of this device
   */
  static void start_client(std::string *ssid, std::string *psk, std::string *hostname, std::string *fallback_ssid);

  /**
   * @brief Start the WiFi access point for initial configuration.
   * @param ssid: The name of the WiFi to broadcast.
   * @param psk: The password of the WiFi.
   */
  static void start_ap(std::string *ssid);

  /**
   * @brief Get a list of available networks
   * @return A std::vector with entities of type wifi_ap_record_t that contains information about the network
   */
  static std::vector<wifi_ap_record_t> search_available_networks();

  /**
   * @brief Check if the Wi-Fi station has an IP (set on got-IP, cleared on lost-IP and disconnect).
   * Use NetworkManager::connected() for "is there a network".
   * @return True if the station is addressable, otherwise false.
   */
  static bool connected();

  /**
   * @brief Is the setup/fallback access point (captive portal) currently active?
   */
  static bool ap_active() { return _ap_active; }

  /**
   * @brief Tell the Wi-Fi manager whether Ethernet holds an IP (NetworkManager does, on every change).
   * While it does: the setup/fallback AP is not started (and is stopped if it is up), and failed station
   * connects are retried at a growing interval instead of every few seconds, as the station is only a hot standby.
   * When it stops, fast retries resume, and the fallback timer is re-armed if Wi-Fi is not connected either.
   */
  static void set_wired_active(bool active);

  /**
   * @brief Get the last esp_netif_ip_info_t that was handed to the ESP32
   * @return Latest network IP information handed to the ESP32.
   */
  static esp_netif_ip_info_t ip_info();

  /**
   * @brief Get current IP address formatted as a string
   * @return Current IP formatted as string in format 111.222.333.444
   */
  static std::string ip_string();

  /**
   * @brief Get MAC address formatted as a string
   * @return MAC formatted as string in format AA:BB:CC:DD:EE:FF
   */
  static const char *mac_string();

  /**
   * @brief The panel's MAC address, the Wi-Fi station's: what the manager knows the panel by.
   * Read once by init(); valid after it. On the custom PCB (ESP32-P4) it is the ESP32-C6's, read over
   * ESP-Hosted: the P4 has no radio, and its own eFuse MAC is not what the network sees.
   */
  static void mac(uint8_t out[6]);

  /**
   * @brief Say whether the page now shown wants the Wi-Fi radio kept awake.
   * With the IDF default (WIFI_PS_MIN_MODEM) the radio sleeps between the AP's beacons and the AP
   * holds every packet for the panel until the next one, which adds up to a few hundred ms to each
   * incoming packet. Low latency (WIFI_PS_NONE) keeps the radio awake, at the cost of power and heat.
   * An update in progress (see set_update_in_progress()) keeps the radio awake whatever is asked here.
   * Only calls into the Wi-Fi driver when the resulting mode changes.
   * @param low_latency: True for WIFI_PS_NONE, false for WIFI_PS_MIN_MODEM.
   */
  static void set_low_latency(bool low_latency);

  /**
   * @brief Keep the Wi-Fi radio awake for the length of a firmware or GUI update.
   * The download runs for minutes, and in modem sleep every downlink packet waits for a beacon.
   * A reconnect during the update shows the screensaver again, which would otherwise put the radio
   * back into modem sleep halfway through the download.
   * Call with true when the update task starts and false when it ends without rebooting.
   */
  static void set_update_in_progress(bool in_progress);

  /**
   * @brief Hand over the current signal strength, from which the Wi-Fi manager decides whether to look for a better
   * access point. StatusUpdateManager does, as it reads it for every status report.
   * @param rssi: dBm, 0 if not known.
   */
  static void note_rssi(int rssi) { _rssi = rssi; }

private:
  // Stop the setup/fallback AP and go back to station mode. No-op when it is not up.
  static void _stop_ap();
  // Close the AP with _ap_mutex held.
  static void _stop_ap_locked();
  // Retry connecting to the configured Wi-Fi after a failure, at once or (while wired) after a growing delay.
  static void _schedule_reconnect();
  static void _reconnect_timer_callback(TimerHandle_t timer);

  /**
   * Leaving an access point that passes no traffic. An AP can keep a panel joined, at a good signal, while nothing gets
   * through; the driver sees nothing wrong, so the panel would stay there for good. _ap_check_timer watches for it
   * (WifiApPolicy::StallWatch) and starts _check_ap() on a task of its own, as scanning blocks for seconds.
   */
  static void _ap_check_timer_callback(TimerHandle_t timer);
  // Ask the gateway, and if it does not answer, move to another AP.
  static void _check_ap();
  // The other reason to move (WifiApPolicy::RoamWatch): the AP works but is weak. Look for a much stronger one.
  static void _look_for_better_ap();
  // Does the gateway answer ARP over Wi-Fi? Blocks for up to 5 s.
  static bool _gateway_answers();
  // The APs broadcasting the configured SSID. Blocks for a few seconds. Empty if the scan failed.
  static std::vector<WifiApPolicy::Candidate> _scan_own_ssid();
  // Leave the current AP and join @param to. The event handler does it, once the driver has disconnected.
  static bool _change_ap(const WifiApPolicy::Candidate &to, PanelMetrics::WifiApChangeReason reason);
  // Before a (re)connect, on the default event loop: aim at the AP _change_ap() chose, or at any AP again after that.
  static void _apply_join_target();

  // Apply the power save mode that the page and any update in progress call for.
  static void _apply_power_save();

  static void _event_handler(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data);

  // This callback is run if the WiFi has not been connected within set limit and start the AP as a "backup"
  // to get back into the NSPanel.
  static void _fallback_timer_callback(TimerHandle_t timer);

  // Does Ethernet hold an IP (set_wired_active())?
  static inline std::atomic<bool> _wired_active = false;
  // Consecutive failed station connects while wired; sets the retry interval.
  static inline std::atomic<uint32_t> _wired_retries = 0;
  static inline TimerHandle_t _reconnect_timer = NULL;
  // Serializes the AP's start and stop: they run on the fallback task, the default event loop and app_main.
  static inline SemaphoreHandle_t _ap_mutex = NULL;
  // Is the captive portal DNS server running? (The object is kept once created.)
  static inline bool _dns_running = false;

  static inline TimerHandle_t _ap_check_timer = NULL;
  // While true the policy state below belongs to the task running _check_ap() or _look_for_better_ap(), otherwise to _ap_check_timer_callback().
  static inline std::atomic<bool> _ap_check_running = false;
  static inline WifiApPolicy::StallWatch _stall_watch;
  static inline WifiApPolicy::RoamWatch _roam_watch;
  static inline WifiApPolicy::AvoidList _avoided_aps;
  static inline std::atomic<int> _rssi = 0; // See note_rssi().
  // The last AP change, to be logged once the broker is connected again: until then logs do not leave the panel.
  static inline char _ap_change_report[128] = "";
  // Joined to an AP (with or without an IP)?
  static inline std::atomic<bool> _associated = false;
  // _change_ap()'s target; written before _join_requested is set and not changed until the attempt has ended.
  static inline WifiApPolicy::Bssid _join_bssid = {};
  static inline std::atomic<bool> _join_requested = false;
  // The driver's config is limited to _join_bssid, and whether that AP was joined since.
  static inline std::atomic<bool> _join_pinned = false;
  static inline std::atomic<bool> _join_succeeded = false;
  // The attempt to join _join_bssid failed: _ap_check_timer_callback() adds it to _avoided_aps.
  static inline std::atomic<bool> _join_failed = false;

  // Timer to start the fallback AP if wifi is not connected within WIFI_TIMEOUT_MS threshold
  static inline TimerHandle_t _fallback_timer;

  // DNS Server to handle captive portal
  static inline espp::DnsServer *_dns_server = nullptr;

  // WiFi initialization config
  static inline wifi_init_config_t _init_config;

  // WiFi connection config
  static inline wifi_config_t _config;

  // Is the WiFi connected?
  static inline std::atomic<bool> _connected = false;

  // Is the WiFi connected?
  static inline std::atomic<bool> _ap_active = false;

  // Current IP address
  static MutexWrapped<esp_netif_ip_info_t> _ip_info;

  // Connection default for WiFi to connect to
  static std::string _fallback_ssid;

  // Flag to indicate to start_ap function that the _config variable is in fact configured and we are starting a fallback AP.
  static inline bool _has_wifi_config = false;

  // MAC address of the Wi-Fi station (mac()), and as text (mac_string()).
  static inline uint8_t _mac[6] = {};
  static inline char _mac_address[18];
  static void _set_mac(const uint8_t mac[6]);

  // Whether the shown page wants the radio awake (set_low_latency()).
  static inline std::atomic<bool> _page_wants_low_latency = true;
  // Whether an update is running (set_update_in_progress()). Overrides the page.
  static inline std::atomic<bool> _update_in_progress = false;
  // Serializes _apply_power_save(), which is called from both the page_transitions task and the update tasks.
  static inline SemaphoreHandle_t _power_save_mutex = NULL;
  // Power save mode last applied, under _power_save_mutex: 1 low latency, 0 power saving, -1 not set (or the last attempt failed).
  static inline int8_t _applied_low_latency = -1;
};
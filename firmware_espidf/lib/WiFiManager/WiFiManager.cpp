#include <ConfigManager.hpp>
#include <MqttManager.hpp>
#include <PanelMetrics.hpp>
#include <WiFiManager.hpp>
#include <WifiLimits.hpp>
#include <esp_event.h>
#include <esp_log.h>
#include <esp_mac.h>
#include <esp_netif.h>
#include <esp_netif_net_stack.h>
#include <esp_private/wifi.h>
#include <esp_timer.h>
#include <lwip/etharp.h>
#include <cstring>
#include <string>

// Defined here, not `static inline` in the header: see check_static_init.py.
MutexWrapped<esp_netif_ip_info_t> WiFiManager::_ip_info;
std::string WiFiManager::_fallback_ssid;

// Helper
#define min(a, b) ((a) < (b) ? (a) : (b))

static int64_t now_ms() {
  return esp_timer_get_time() / 1000;
}

void WiFiManager::init() {
  WiFiManager::_power_save_mutex = xSemaphoreCreateMutex();
  WiFiManager::_ap_mutex = xSemaphoreCreateMutex();
  WiFiManager::_fallback_timer = xTimerCreate("wifi_fallback", pdMS_TO_TICKS(WIFI_TIMEOUT_MS), pdFALSE, NULL, WiFiManager::_fallback_timer_callback);
  WiFiManager::_reconnect_timer = xTimerCreate("wifi_reconnect", pdMS_TO_TICKS(1000), pdFALSE, NULL, WiFiManager::_reconnect_timer_callback);
  // NetworkManager::init() has called esp_netif_init().

#if defined(NSPM_QEMU)
  // QEMU emulates no Wi-Fi radio, so there is no Wi-Fi driver to initialise.
  // EthernetManager brings the network up instead.
  uint8_t qemu_mac[6];
  esp_read_mac(qemu_mac, ESP_MAC_WIFI_STA);
  WiFiManager::_set_mac(qemu_mac);
  return;
#endif

  esp_netif_create_default_wifi_sta();

  // Create AP netif now; it gets attached when APSTA mode starts.
  // (Safe to create up front — it just isn't used in STA-only mode.)
  esp_netif_create_default_wifi_ap();

  esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &WiFiManager::_event_handler, NULL);
  esp_event_handler_register(IP_EVENT, ESP_EVENT_ANY_ID, &WiFiManager::_event_handler, NULL);

  WiFiManager::_init_config = WIFI_INIT_CONFIG_DEFAULT();
  esp_err_t wifi_init_res = esp_wifi_init(&WiFiManager::_init_config);
  if (wifi_init_res != ESP_OK) {
    ESP_LOGE("WiFiManager", "Failed to init WiFi, error: %s", esp_err_to_name(wifi_init_res));
  }
  ESP_ERROR_CHECK(wifi_init_res);
  // The driver's own copy of the settings stays in RAM. The panel's are in config.json and are set on every boot, so the
  // copy in NVS was never used, and writing it would hold up the default event loop in _apply_join_target().
  esp_err_t storage_res = esp_wifi_set_storage(WIFI_STORAGE_RAM);
  if (storage_res != ESP_OK) {
    ESP_LOGW("WiFiManager", "Failed to keep the Wi-Fi driver's settings in RAM: %s", esp_err_to_name(storage_res));
  }
  // The Wi-Fi libraries are precompiled, so the compile-time cap on ESP-IDF's logging (CMakeLists.txt)
  // cannot reach them. esp_wifi_init() sets their own level to CONFIG_LOG_MAXIMUM_LEVEL (DEBUG), which
  // ESP-IDF's per-tag "wifi" level (INFO) used to filter; with one global level it no longer does, and
  // every keep-alive frame logged several lines. Keep them at INFO.
  // On the custom PCB the Wi-Fi libraries run on the ESP32-C6, which logs on its own UART; the remote API has
  // no such call.
#if !defined(CONFIG_ESP_WIFI_REMOTE_ENABLED)
  esp_wifi_internal_set_log_level(WIFI_LOG_INFO);
#endif

  uint8_t mac[6] = {};
#if defined(CONFIG_ESP_WIFI_REMOTE_ENABLED)
  // The ESP32-C6's station MAC, over ESP-Hosted (esp_wifi_init() above brought the link up). The P4's own
  // eFuse MAC (esp_read_mac()) is not the radio's.
  esp_err_t mac_res = esp_wifi_get_mac(WIFI_IF_STA, mac);
  if (mac_res != ESP_OK) {
    ESP_LOGE("WiFiManager", "Failed to read the Wi-Fi MAC from the ESP32-C6: %s", esp_err_to_name(mac_res));
  }
  ESP_ERROR_CHECK(mac_res);
#else
  esp_read_mac(mac, ESP_MAC_WIFI_STA); // Read MAC address for Wi-Fi Station
#endif
  WiFiManager::_set_mac(mac);
  ESP_LOGI("WiFiManager", "Wi-Fi MAC %s", WiFiManager::_mac_address);
}

void WiFiManager::_set_mac(const uint8_t mac[6]) {
  memcpy(WiFiManager::_mac, mac, sizeof(WiFiManager::_mac));
  snprintf(WiFiManager::_mac_address, sizeof(WiFiManager::_mac_address), "%02X:%02X:%02X:%02X:%02X:%02X", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
}

void WiFiManager::start_client(std::string *ssid, std::string *psk, std::string *hostname, std::string *fallback_ssid) {
  esp_log_level_set("WiFiManager", ConfigManager::log_level);
  ESP_LOGI("WiFiManager", "Configuring fallback ssid to %s", fallback_ssid->c_str());
  WiFiManager::_fallback_ssid = *fallback_ssid;

  WiFiManager::_connected = false;
  WiFiManager::_ip_info.set({});

#if defined(NSPM_QEMU)
  // No Wi-Fi radio: the emulated Ethernet (EthernetManager) carries the network, and there is no fallback AP.
  return;
#endif

  esp_netif_t *netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
  if (esp_netif_set_hostname(netif, hostname->c_str()) != ESP_OK) {
    ESP_LOGW("WiFiManager", "Failed to set hostname!");
  }

  // The setup page refuses values the driver cannot take, but config.json may hold some anyway (an older build
  // saved them, or it was edited). Returning here would leave the panel with no Wi-Fi and, as the fallback timer is
  // only armed below, no setup AP either: start the AP now, so the page can be used to fix them.
  WifiLimits::Check check = WifiLimits::check_credentials(*ssid, *psk);
  if (check != WifiLimits::Check::OK) {
    ESP_LOGE("WiFiManager", "The stored Wi-Fi settings cannot be used (%s). Starting the setup AP.", WifiLimits::message(check));
    WiFiManager::_has_wifi_config = false;
    WiFiManager::start_ap(&WiFiManager::_fallback_ssid);
    return;
  }

  // Set SSID
  memset(WiFiManager::_config.sta.ssid, 0, sizeof(WiFiManager::_config.sta.ssid));
  ssid->copy((char *)WiFiManager::_config.sta.ssid, ssid->size(), 0); // Set WiFi SSID
  ESP_LOGI("WiFiManager", "Will connect to WiFi %s", WiFiManager::_config.sta.ssid);

  // Set passwork/PSK
  memset(WiFiManager::_config.sta.password, 0, sizeof(WiFiManager::_config.sta.password));
  psk->copy((char *)WiFiManager::_config.sta.password, psk->size(), 0);
  WiFiManager::_has_wifi_config = !ssid->empty(); // No SSID: nothing to connect to (a wired panel needs none).

  // Join the strongest AP broadcasting this SSID, not the first one found. The IDF default,
  // WIFI_FAST_SCAN, scans channel by channel and connects to the first match, so sort_method never
  // gets a say: with several APs on one SSID a panel can sit next to one AP and still join a distant
  // one on a lower channel, every boot and every reconnect (they reuse _config). A full scan costs a
  // few hundred ms more per connect.
  WiFiManager::_config.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
  WiFiManager::_config.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;

  ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
  esp_err_t config_res = esp_wifi_set_config(WIFI_IF_STA, &WiFiManager::_config);
  if (config_res != ESP_OK) {
    // The driver knows rules WifiLimits does not (and an abort here would loop the panel through reboots).
    ESP_LOGE("WiFiManager", "The driver refused the stored Wi-Fi settings (%s). Starting the setup AP.", esp_err_to_name(config_res));
    WiFiManager::_has_wifi_config = false;
    WiFiManager::start_ap(&WiFiManager::_fallback_ssid);
    return;
  }
  ESP_ERROR_CHECK(esp_wifi_start());

  // The panel boots awake (loading page, then the default page), and registering with the manager
  // and loading the config is all request/response traffic, so start with the radio awake.
  // InterfaceManager switches to power saving whenever the screensaver is shown.
  WiFiManager::set_low_latency(true);

  // Start fallback timer and start an AP if we have not connected to WiFi within threshold
  if (WiFiManager::_wired_active) {
    ESP_LOGI("WiFiManager", "Ethernet is up, not arming the fallback WiFi AP timeout.");
  } else {
    ESP_LOGI("WiFiManager", "Starting fallback WiFi AP timeout.");
    xTimerStart(WiFiManager::_fallback_timer, 0);
  }

  WiFiManager::_ap_check_timer = xTimerCreate("wifi_ap_check", pdMS_TO_TICKS(5000), pdTRUE, NULL, WiFiManager::_ap_check_timer_callback);
  if (WiFiManager::_ap_check_timer == NULL || xTimerStart(WiFiManager::_ap_check_timer, 0) != pdPASS) {
    ESP_LOGE("WiFiManager", "Failed to start the timer that checks the access point.");
  }
}

void WiFiManager::start_ap(std::string *ssid) {
  esp_log_level_set("WiFiManager", ConfigManager::log_level);
  WiFiManager::_connected = false;
  WiFiManager::_ip_info.set({});

#if defined(NSPM_QEMU)
  // No Wi-Fi radio to run an AP on: the Ethernet link (EthernetManager) stands in, so that the setup page of a
  // panel without settings can be reached (and tested) in QEMU.
  return;
#endif

  // The AP's start and stop are serialized, and the wired check is made under the lock: whichever of
  // set_wired_active(true) and this runs first, the AP does not stay up on a panel that is online over Ethernet.
  struct ApLock {
    bool held;
    ApLock() : held(xSemaphoreTake(WiFiManager::_ap_mutex, pdMS_TO_TICKS(10000)) == pdTRUE) {}
    ~ApLock() {
      if (held) {
        xSemaphoreGive(WiFiManager::_ap_mutex);
      }
    }
  } lock;
  if (WiFiManager::_wired_active) {
    ESP_LOGI("WiFiManager", "Ethernet holds an IP, not starting the setup AP.");
    return;
  }
  if (WiFiManager::_ap_active) {
    return;
  }

  // The panel's name is the manager's (up to 100 characters), so the SSID is cut to the 32 bytes the driver
  // takes. Done before the Wi-Fi is stopped: a refusal after that would leave the panel without any Wi-Fi.
  char default_name[24];
  snprintf(default_name, sizeof(default_name), "NSPanel-%02X%02X%02X", WiFiManager::_mac[3], WiFiManager::_mac[4], WiFiManager::_mac[5]);
  std::string ap_name = WifiLimits::ap_ssid(*ssid, default_name);

  esp_wifi_stop();

  wifi_config_t ap_config = {};

  // Set SSID
  ap_name.copy((char *)ap_config.ap.ssid, ap_name.size(), 0); // Set WiFi SSID
  ap_config.ap.ssid_len = ap_name.length();
  ESP_LOGI("WiFiManager", "Will setup AP with SSID: %s", ap_name.c_str());

  // Setup other default AP parameters
  ap_config.ap.max_connection = 4;
  ap_config.ap.authmode = wifi_auth_mode_t::WIFI_AUTH_OPEN;

  esp_err_t wifi_mode_res = esp_wifi_set_mode(WIFI_MODE_APSTA);
  if (wifi_mode_res != ESP_OK) {
    ESP_LOGE("WiFiManager", "Failed to set WiFi mode, error: %s", esp_err_to_name(wifi_mode_res));
  }
  ESP_ERROR_CHECK(wifi_mode_res);

  esp_err_t wifi_config_res = esp_wifi_set_config(WIFI_IF_AP, &ap_config);
  if (wifi_config_res != ESP_OK) {
    ESP_LOGE("WiFiManager", "Failed to config WiFi, error: %s", esp_err_to_name(wifi_config_res));
  }
  ESP_ERROR_CHECK(wifi_config_res);

  esp_err_t wifi_start_res = esp_wifi_start();
  if (wifi_start_res != ESP_OK) {
    ESP_LOGE("WiFiManager", "Failed to start WiFi, error: %s", esp_err_to_name(wifi_start_res));
  }
  ESP_ERROR_CHECK(wifi_start_res);

  // WiFi started, start DHCP-server
  // esp_netif_dhcps_start(esp_netif_get_handle_from_ifkey("WIFI_AP_DEF"));
  esp_netif_ip_info_t ip_info;
  esp_netif_t *netif_handle = esp_netif_get_handle_from_ifkey("WIFI_AP_DEF");
  esp_netif_get_ip_info(netif_handle, &ip_info);
  WiFiManager::_ip_info.set(ip_info);
  char ip_addr_str[IP4ADDR_STRLEN_MAX];
  sprintf(ip_addr_str, IPSTR, IP2STR(&ip_info.ip));
  ESP_LOGI("WiFiManager", "SoftAP started with IP %s", ip_addr_str);

  if (WiFiManager::_dns_server == nullptr) {
    espp::DnsServer::Config dns_config{
        .ip_address = "192.168.4.1",
        .log_level = espp::Logger::Verbosity::INFO,
    };

    WiFiManager::_dns_server = new espp::DnsServer(dns_config);
  }
  if (!WiFiManager::_dns_running) {
    std::error_code ec;
    if (WiFiManager::_dns_server->start(ec)) {
      WiFiManager::_dns_running = true;
      ESP_LOGI("WiFiManager", "DNS Server for captive portal popup started.");
    } else {
      ESP_LOGE("WiFiManager", "Failed to start DNS server. Captive portal popup will not work in client device. Error code: %d", ec.value());
    }
  }

  std::string captive_portal_url = "http://";
  captive_portal_url.append(ip_addr_str);

  esp_netif_dhcps_stop(netif_handle);
  esp_netif_dhcps_option(netif_handle, ESP_NETIF_OP_SET, ESP_NETIF_CAPTIVEPORTAL_URI, (void *)captive_portal_url.c_str(), captive_portal_url.length() + 1);
  esp_netif_dhcps_start(netif_handle);

  if (WiFiManager::_has_wifi_config) {
    // We are starting the fallback AP. Keep trying to reconnect to WiFi in the background.
    WiFiManager::_join_requested = false;
    WiFiManager::_join_pinned = false;
    esp_wifi_set_config(WIFI_IF_STA, &WiFiManager::_config);
    esp_wifi_connect();
  }

  WiFiManager::_ap_active = true;
}

void WiFiManager::_stop_ap() {
  if (WiFiManager::_ap_mutex == NULL || xSemaphoreTake(WiFiManager::_ap_mutex, pdMS_TO_TICKS(10000)) != pdTRUE) {
    ESP_LOGW("WiFiManager", "Failed to take the AP lock; not stopping the AP.");
    return;
  }
  WiFiManager::_stop_ap_locked();
  xSemaphoreGive(WiFiManager::_ap_mutex);
}

void WiFiManager::_stop_ap_locked() {
  if (!WiFiManager::_ap_active) {
    return;
  }
  if (WiFiManager::_dns_server != nullptr && WiFiManager::_dns_running) {
    WiFiManager::_dns_server->stop();
    WiFiManager::_dns_running = false;
  }
  if (WiFiManager::_has_wifi_config) {
    esp_wifi_set_mode(WIFI_MODE_STA);
    esp_wifi_set_config(WIFI_IF_STA, &WiFiManager::_config);
    esp_wifi_connect();
  } else {
    esp_wifi_stop(); // Nothing to connect to: the radio has no more use.
  }
  WiFiManager::_ap_active = false;
}

void WiFiManager::set_wired_active(bool active) {
#if defined(NSPM_QEMU)
  (void)active; // No radio, no AP and no fallback timer.
  return;
#else
  if (WiFiManager::_wired_active.exchange(active) == active) {
    return;
  }
  if (active) {
    if (WiFiManager::_fallback_timer != NULL) {
      xTimerStop(WiFiManager::_fallback_timer, 0);
    }
    if (WiFiManager::_ap_active) {
      ESP_LOGI("WiFiManager", "Ethernet got an IP. Closing the setup AP.");
      WiFiManager::_stop_ap();
    }
    return;
  }
  // The wire is gone: back to fast Wi-Fi retries, and the usual fallback if Wi-Fi is not up either.
  WiFiManager::_wired_retries = 0;
  if (!WiFiManager::_connected && WiFiManager::_has_wifi_config) {
    if (WiFiManager::_reconnect_timer != NULL) {
      xTimerStop(WiFiManager::_reconnect_timer, 0);
    }
    esp_wifi_connect();
  }
  if (!WiFiManager::_connected && !WiFiManager::_ap_active && WiFiManager::_fallback_timer != NULL) {
    ESP_LOGI("WiFiManager", "Ethernet lost its IP and Wi-Fi is not connected. Re-arming the fallback WiFi AP timeout.");
    xTimerReset(WiFiManager::_fallback_timer, 0);
  }
#endif
}

void WiFiManager::_schedule_reconnect() {
  if (!WiFiManager::_has_wifi_config) {
    return; // No SSID configured: there is nothing to connect to.
  }
  if (!WiFiManager::_wired_active || WiFiManager::_reconnect_timer == NULL) {
    ESP_LOGI("WiFiManager", "Lost connection to Wifi, will try to reconnect.");
    esp_wifi_connect();
    return;
  }
  // Ethernet carries the panel and Wi-Fi is a standby: 5 s, 10 s, 20 s, 40 s, then every 60 s.
  uint32_t retries = WiFiManager::_wired_retries.fetch_add(1);
  uint32_t delay_ms = retries >= 4 ? 60000 : (5000u << retries);
  esp_log_level_t level = retries == 0 ? ESP_LOG_INFO : ESP_LOG_DEBUG;
  ESP_LOG_LEVEL_LOCAL(level, "WiFiManager", "Wi-Fi is not connected and Ethernet is active, retrying in %lu s.", (unsigned long)(delay_ms / 1000));
  xTimerChangePeriod(WiFiManager::_reconnect_timer, pdMS_TO_TICKS(delay_ms), 0); // Starts the timer.
}

void WiFiManager::_reconnect_timer_callback(TimerHandle_t timer) {
  if (!WiFiManager::_connected && !WiFiManager::_ap_active) {
    esp_wifi_connect();
  }
}

// Bucket a wifi_err_reason_t (IDF 5.5 esp_wifi_types_generic.h) for nspanel_wifi_disconnects_total.
// Some codes have two names in this IDF; the bucket follows the current (non-deprecated) one.
//   beacon_timeout:  BEACON_TIMEOUT (200)
//   no_ap_found:     NO_AP_FOUND (201), NO_AP_FOUND_W_COMPATIBLE_SECURITY (210),
//                    NO_AP_FOUND_IN_AUTHMODE_THRESHOLD (211), NO_AP_FOUND_IN_RSSI_THRESHOLD (212)
//   auth_fail:       AUTH_EXPIRE (2), NOT_AUTHED / CLASS2_FRAME_FROM_NONAUTH_STA (6), ASSOC_NOT_AUTHED (9),
//                    MIC_FAILURE (14), 4WAY_HANDSHAKE_TIMEOUT (15), GROUP_KEY_UPDATE_TIMEOUT (16),
//                    IE_IN_4WAY_DIFFERS (17), GROUP_CIPHER_INVALID .. CIPHER_SUITE_REJECTED (18-24),
//                    BAD_CIPHER_OR_AKM (29), INVALID_PMKID (49), AUTH_FAIL (202), HANDSHAKE_TIMEOUT (204),
//                    SA_QUERY_TIMEOUT (209)
//   assoc_fail:      ASSOC_TOOMANY (5), NOT_ASSOCED / CLASS3_FRAME_FROM_NONASSOC_STA (7),
//                    DISASSOC_PWRCAP_BAD (10), DISASSOC_SUPCHAN_BAD (11), IE_INVALID (13), ASSOC_FAIL (203),
//                    ASSOC_COMEBACK_TIME_TOO_LONG (208)
//   ap_disassoc:     AUTH_LEAVE (3), DISASSOC_DUE_TO_INACTIVITY / ASSOC_EXPIRE (4), ASSOC_LEAVE (8),
//                    BSS_TRANSITION_DISASSOC (12), SSP_REQUESTED_DISASSOC (27), PEER_INITIATED (46),
//                    AP_INITIATED (47)
//   connection_fail: CONNECTION_FAIL (205)
//   other:           everything else (UNSPECIFIED, TIMEOUT, AP_TSF_RESET, ROAMING, ...)
static PanelMetrics::WifiDisconnectReason wifi_disconnect_reason(uint8_t reason) {
  using namespace PanelMetrics;
  switch (reason) {
  case WIFI_REASON_BEACON_TIMEOUT:
    return WIFI_DISCONNECT_BEACON_TIMEOUT;
  case WIFI_REASON_NO_AP_FOUND:
  case WIFI_REASON_NO_AP_FOUND_W_COMPATIBLE_SECURITY:
  case WIFI_REASON_NO_AP_FOUND_IN_AUTHMODE_THRESHOLD:
  case WIFI_REASON_NO_AP_FOUND_IN_RSSI_THRESHOLD:
    return WIFI_DISCONNECT_NO_AP_FOUND;
  case WIFI_REASON_AUTH_EXPIRE:
  case WIFI_REASON_CLASS2_FRAME_FROM_NONAUTH_STA:
  case WIFI_REASON_ASSOC_NOT_AUTHED:
  case WIFI_REASON_MIC_FAILURE:
  case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:
  case WIFI_REASON_GROUP_KEY_UPDATE_TIMEOUT:
  case WIFI_REASON_IE_IN_4WAY_DIFFERS:
  case WIFI_REASON_GROUP_CIPHER_INVALID:
  case WIFI_REASON_PAIRWISE_CIPHER_INVALID:
  case WIFI_REASON_AKMP_INVALID:
  case WIFI_REASON_UNSUPP_RSN_IE_VERSION:
  case WIFI_REASON_INVALID_RSN_IE_CAP:
  case WIFI_REASON_802_1X_AUTH_FAILED:
  case WIFI_REASON_CIPHER_SUITE_REJECTED:
  case WIFI_REASON_BAD_CIPHER_OR_AKM:
  case WIFI_REASON_INVALID_PMKID:
  case WIFI_REASON_AUTH_FAIL:
  case WIFI_REASON_HANDSHAKE_TIMEOUT:
  case WIFI_REASON_SA_QUERY_TIMEOUT:
    return WIFI_DISCONNECT_AUTH_FAIL;
  case WIFI_REASON_ASSOC_TOOMANY:
  case WIFI_REASON_CLASS3_FRAME_FROM_NONASSOC_STA:
  case WIFI_REASON_DISASSOC_PWRCAP_BAD:
  case WIFI_REASON_DISASSOC_SUPCHAN_BAD:
  case WIFI_REASON_IE_INVALID:
  case WIFI_REASON_ASSOC_FAIL:
  case WIFI_REASON_ASSOC_COMEBACK_TIME_TOO_LONG:
    return WIFI_DISCONNECT_ASSOC_FAIL;
  case WIFI_REASON_AUTH_LEAVE:
  case WIFI_REASON_DISASSOC_DUE_TO_INACTIVITY:
  case WIFI_REASON_ASSOC_LEAVE:
  case WIFI_REASON_BSS_TRANSITION_DISASSOC:
  case WIFI_REASON_SSP_REQUESTED_DISASSOC:
  case WIFI_REASON_PEER_INITIATED:
  case WIFI_REASON_AP_INITIATED:
    return WIFI_DISCONNECT_AP_DISASSOC;
  case WIFI_REASON_CONNECTION_FAIL:
    return WIFI_DISCONNECT_CONNECTION_FAIL;
  default:
    return WIFI_DISCONNECT_OTHER;
  }
}

void WiFiManager::_event_handler(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data) {
  if (event_base == WIFI_EVENT) {
    switch (event_id) {
    case WIFI_EVENT_STA_START:
      if (WiFiManager::_has_wifi_config) {
        esp_wifi_connect(); // WiFi station started, start trying to connect to configured wifi.
      }
      break;
    case WIFI_EVENT_STA_DISCONNECTED:
      // One relaxed atomic add: this runs on the default loop, ahead of the esp_wifi_connect() below.
      PanelMetrics::wifi_disconnects[wifi_disconnect_reason(((wifi_event_sta_disconnected_t *)event_data)->reason)].add();
      WiFiManager::_connected = false;
      WiFiManager::_associated = false;
      WiFiManager::_rssi = 0; // The next AP's is not known yet.
      WiFiManager::_apply_join_target();
      WiFiManager::_schedule_reconnect(); // We lost connection, try to reconnect.
      break;
    case WIFI_EVENT_STA_CONNECTED: {
      wifi_event_sta_connected_t *connected = (wifi_event_sta_connected_t *)event_data;
      ESP_LOGI("WiFiManager", "Connected to WiFi, AP " MACSTR " on channel %d.", MAC2STR(connected->bssid), connected->channel);
      WiFiManager::_associated = true;
      WiFiManager::_join_succeeded = true;
      // Associated, not yet addressable: connected() follows the IP (STA_GOT_IP).
      if (WiFiManager::_dns_server != nullptr && WiFiManager::_dns_running) {
        WiFiManager::_dns_server->stop();
        WiFiManager::_dns_running = false;
      }
      break;
    }

    default:
      break;
    }
  } else if (event_base == IP_EVENT) {
    switch (event_id) {
    case IP_EVENT_STA_GOT_IP: {
      ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;
      WiFiManager::_ip_info.set(event->ip_info);
      WiFiManager::_connected = true;
      WiFiManager::_wired_retries = 0;
      ESP_LOGI("WiFiManager", "Got IP: " IPSTR ", Netmask: " IPSTR ", Gateway: " IPSTR, IP2STR(&event->ip_info.ip), IP2STR(&event->ip_info.netmask), IP2STR(&event->ip_info.gw));

      if (!WiFiManager::_ap_active) {
        ESP_LOGI("WiFiManager", "Stopping fallback WiFi AP timeout.");
        xTimerStop(WiFiManager::_fallback_timer, 0); // Stop fallback timer as we connected successfully
      } else {
        ESP_LOGI("WiFiManager", "Connected to WiFi. Closing fallback AP.");
        WiFiManager::_stop_ap();
      }
      break;
    }

    case IP_EVENT_STA_LOST_IP:
      WiFiManager::_connected = false;
      ESP_LOGI("WiFiManager", "Lost IP.");
      break;

    default:
      break;
    }
  }
}

void WiFiManager::_apply_join_target() {
  if (WiFiManager::_join_requested.exchange(false)) {
    wifi_config_t config = WiFiManager::_config;
    config.sta.bssid_set = true;
    std::copy(WiFiManager::_join_bssid.begin(), WiFiManager::_join_bssid.end(), config.sta.bssid);
    esp_err_t err = esp_wifi_set_config(WIFI_IF_STA, &config);
    if (err != ESP_OK) {
      ESP_LOGW("WiFiManager", "Failed to choose the access point, joining the strongest: %s", esp_err_to_name(err));
      return;
    }
    WiFiManager::_join_succeeded = false;
    WiFiManager::_join_pinned = true;
    return;
  }
  if (WiFiManager::_join_pinned.exchange(false)) {
    // The chosen AP could not be joined, or was joined and is lost now. Any AP will do again: it may be gone.
    esp_err_t err = esp_wifi_set_config(WIFI_IF_STA, &WiFiManager::_config);
    if (err != ESP_OK) {
      ESP_LOGE("WiFiManager", "Failed to allow every access point again: %s", esp_err_to_name(err));
      WiFiManager::_join_pinned = true; // Try again on the next disconnect.
      return;
    }
    if (!WiFiManager::_join_succeeded) {
      WiFiManager::_join_failed = true;
    }
  }
}

void WiFiManager::_ap_check_timer_callback(TimerHandle_t timer) {
  if (WiFiManager::_ap_check_running) {
    return;
  }
  int64_t now = now_ms();
  if (WiFiManager::_join_failed.exchange(false)) {
    WiFiManager::_avoided_aps.add(WiFiManager::_join_bssid, now);
  }
  bool broker_connected = MqttManager::connected();
  if (broker_connected && WiFiManager::_connected && WiFiManager::_ap_change_report[0] != '\0') {
    ESP_LOGW("WiFiManager", "%s", WiFiManager::_ap_change_report);
    WiFiManager::_ap_change_report[0] = '\0';
  }
  if (WiFiManager::_wired_active || WiFiManager::_ap_active) {
    return; // Wi-Fi is only a standby, or someone may be using the setup page: scanning would interrupt it.
  }
  WifiApPolicy::StallWatch::State state = {
      .associated = WiFiManager::_associated,
      .has_ip = WiFiManager::_connected,
      .broker_connected = broker_connected,
  };
  bool stalled = WiFiManager::_stall_watch.tick(now, state);
  WifiApPolicy::RoamWatch::State link = {
      .online = broker_connected && WiFiManager::_connected && !WiFiManager::_update_in_progress,
      .screensaver = !WiFiManager::_page_wants_low_latency,
      .rssi = WiFiManager::_rssi,
  };
  bool weak = WiFiManager::_roam_watch.tick(now, link);
  if (!stalled && !weak) {
    return;
  }
  WiFiManager::_ap_check_running = true;
  // Internal stack: esp_wifi_scan_start() and friends hand the Wi-Fi task pointers into it.
  if (xTaskCreate([](void *arg) {
        if (arg != NULL) {
          WiFiManager::_check_ap();
        } else {
          WiFiManager::_look_for_better_ap();
        }
        WiFiManager::_ap_check_running = false;
        vTaskDelete(NULL);
      },
                  "wifi_ap_check", 4096, stalled ? (void *)1 : NULL, 1, NULL) != pdPASS) {
    ESP_LOGW("WiFiManager", "Failed to start the task that checks the access point. Will try again.");
    WiFiManager::_ap_check_running = false;
  }
}

bool WiFiManager::_gateway_answers() {
  // ARP rather than ping: every gateway answers it. The table is emptied first, so that an entry in it is a new answer.
  struct Probe {
    struct netif *netif;
    ip4_addr_t gateway;
    bool first;
    bool answered;
  } probe = {};
  esp_netif_t *netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
  probe.netif = netif == NULL ? NULL : (struct netif *)esp_netif_get_netif_impl(netif);
  probe.gateway.addr = WiFiManager::_ip_info.get().gw.addr;
  if (probe.netif == NULL || probe.gateway.addr == 0) {
    return true; // No gateway to ask: nothing to hold against the AP.
  }
  probe.first = true;
  for (int i = 0; i <= 5; i++) {
    esp_err_t err = esp_netif_tcpip_exec([](void *arg) -> esp_err_t {
      Probe *probe = (Probe *)arg;
      if (probe->first) {
        probe->first = false;
        etharp_cleanup_netif(probe->netif);
      }
      struct eth_addr *mac;
      const ip4_addr_t *ip;
      probe->answered = etharp_find_addr(probe->netif, &probe->gateway, &mac, &ip) >= 0;
      if (!probe->answered) {
        etharp_request(probe->netif, &probe->gateway);
      }
      return ESP_OK;
    },
                                         &probe);
    if (err != ESP_OK || probe.answered) {
      return true;
    }
    vTaskDelay(pdMS_TO_TICKS(1000));
  }
  return false;
}

std::vector<WifiApPolicy::Candidate> WiFiManager::_scan_own_ssid() {
  std::vector<WifiApPolicy::Candidate> candidates;
  uint8_t ssid[sizeof(WiFiManager::_config.sta.ssid) + 1] = {}; // A 32 byte SSID is not terminated in the config.
  memcpy(ssid, WiFiManager::_config.sta.ssid, sizeof(WiFiManager::_config.sta.ssid));
  wifi_scan_config_t scan_config = {};
  scan_config.ssid = ssid;
  scan_config.show_hidden = true;
  esp_err_t err = esp_wifi_scan_start(&scan_config, true);
  if (err != ESP_OK) {
    ESP_LOGW("WiFiManager", "Failed to scan for other access points: %s", esp_err_to_name(err));
    return candidates;
  }
  std::vector<wifi_ap_record_t> records(16);
  uint16_t count = records.size();
  if (esp_wifi_scan_get_ap_records(&count, records.data()) != ESP_OK) {
    esp_wifi_clear_ap_list();
    return candidates;
  }
  for (uint16_t i = 0; i < count; i++) {
    WifiApPolicy::Candidate candidate = {.bssid = {}, .rssi = records[i].rssi};
    std::copy(std::begin(records[i].bssid), std::end(records[i].bssid), candidate.bssid.begin());
    candidates.push_back(candidate);
  }
  return candidates;
}

bool WiFiManager::_change_ap(const WifiApPolicy::Candidate &to, PanelMetrics::WifiApChangeReason reason) {
  WiFiManager::_join_failed = false; // About the previous target, if it is set at all.
  WiFiManager::_join_bssid = to.bssid;
  WiFiManager::_join_requested = true;
  esp_err_t err = esp_wifi_disconnect(); // WIFI_EVENT_STA_DISCONNECTED follows; _apply_join_target() takes it from there.
  if (err != ESP_OK) {
    WiFiManager::_join_requested = false;
    ESP_LOGW("WiFiManager", "Failed to leave the access point: %s", esp_err_to_name(err));
    return false;
  }
  PanelMetrics::wifi_ap_changes[reason].add();
  return true;
}

void WiFiManager::_check_ap() {
  wifi_ap_record_t current = {};
  if (esp_wifi_sta_get_ap_info(&current) != ESP_OK) {
    return; // Not joined any more.
  }
  if (WiFiManager::_connected && WiFiManager::_gateway_answers()) {
    ESP_LOGD("WiFiManager", "The gateway answers: the access point is fine, the MQTT server is not.");
    WiFiManager::_stall_watch.ap_is_fine(now_ms());
    return;
  }
  std::vector<WifiApPolicy::Candidate> candidates = WiFiManager::_scan_own_ssid();
  if (MqttManager::connected() || WiFiManager::_ap_active || WiFiManager::_wired_active) {
    return; // It came back, or something else has taken over meanwhile.
  }
  int64_t now = now_ms();
  WifiApPolicy::Candidate from = {.bssid = {}, .rssi = current.rssi};
  std::copy(std::begin(current.bssid), std::end(current.bssid), from.bssid.begin());
  WiFiManager::_avoided_aps.add(from.bssid, now);
  const WifiApPolicy::Candidate *to = WifiApPolicy::pick_replacement(candidates.data(), candidates.size(), from.bssid, WiFiManager::_avoided_aps, now);
  if (to == nullptr) {
    to = &from; // The only AP: joining it afresh is all there is to try.
  }
  if (WiFiManager::_change_ap(*to, PanelMetrics::WIFI_AP_CHANGE_STALLED)) {
    snprintf(WiFiManager::_ap_change_report, sizeof(WiFiManager::_ap_change_report), "Left AP " MACSTR " (%d dBm), which passed no traffic, for " MACSTR " (%d dBm).", MAC2STR(from.bssid), from.rssi, MAC2STR(to->bssid), to->rssi);
  }
  WiFiManager::_stall_watch.ap_changed(now);
}

void WiFiManager::_look_for_better_ap() {
  bool roamed = false;
  wifi_ap_record_t current = {};
  if (esp_wifi_sta_get_ap_info(&current) == ESP_OK) {
    std::vector<WifiApPolicy::Candidate> candidates = WiFiManager::_scan_own_ssid();
    WifiApPolicy::Bssid from;
    std::copy(std::begin(current.bssid), std::end(current.bssid), from.begin());
    const WifiApPolicy::Candidate *to = WifiApPolicy::pick_better(candidates.data(), candidates.size(), from, current.rssi, WiFiManager::_avoided_aps, now_ms());
    // An update may have started or the link been lost during the scan: then not now.
    if (to != nullptr && WiFiManager::_connected && !WiFiManager::_update_in_progress && !WiFiManager::_wired_active) {
      roamed = WiFiManager::_change_ap(*to, PanelMetrics::WIFI_AP_CHANGE_ROAMED);
    }
    if (roamed) {
      snprintf(WiFiManager::_ap_change_report, sizeof(WiFiManager::_ap_change_report), "Left AP " MACSTR " (%d dBm) for the stronger " MACSTR " (%d dBm).", MAC2STR(from), current.rssi, MAC2STR(to->bssid), to->rssi);
    } else {
      ESP_LOGD("WiFiManager", "Signal %d dBm, but not moving to another access point (%d seen).", current.rssi, (int)candidates.size());
    }
  }
  WiFiManager::_roam_watch.scanned(now_ms(), roamed);
}

void WiFiManager::_fallback_timer_callback(TimerHandle_t timer) {
  if (WiFiManager::_ap_active) {
    return;
  }
  if (WiFiManager::_wired_active) {
    ESP_LOGI("WiFiManager", "Fallback WiFi AP timeout expired, but Ethernet holds an IP. Not starting the AP.");
    return;
  }
  ESP_LOGE("WiFiManager", "Fallback WiFi AP callback called. Starting fallback AP.");

  // Start AP in task a to handle a higher requirement of stack depth.
  if (xTaskCreate([](void *arg) {
        WiFiManager::start_ap(&WiFiManager::_fallback_ssid);
        vTaskDelete(NULL); // Start AP then exit task cleanly.
      },
                  "start_ap_fallback", 6000, NULL, 1, NULL) != pdPASS) {
    ESP_LOGE("WiFiManager", "Failed to start task to start fallback SoftAP as we've failed to connect to WiFi.");
  }
}

void WiFiManager::set_low_latency(bool low_latency) {
  WiFiManager::_page_wants_low_latency = low_latency;
  WiFiManager::_apply_power_save();
}

void WiFiManager::set_update_in_progress(bool in_progress) {
  WiFiManager::_update_in_progress = in_progress;
  ESP_LOGD("WiFiManager", "%s", in_progress ? "Update in progress, keeping the radio awake." : "Update ended, Wi-Fi power save follows the shown page again.");
  WiFiManager::_apply_power_save();
}

void WiFiManager::_apply_power_save() {
#if defined(NSPM_QEMU)
  return; // No Wi-Fi driver, so no power save to set: esp_wifi_set_ps() fails with ESP_ERR_WIFI_NOT_INIT.
#endif
  // Both inputs are written before this runs and read under the lock, so whichever caller applies
  // last applies the newest combination: interleaved calls can't leave a stale mode behind.
  if (WiFiManager::_power_save_mutex == NULL || xSemaphoreTake(WiFiManager::_power_save_mutex, pdMS_TO_TICKS(1000)) != pdTRUE) {
    ESP_LOGW("WiFiManager", "Failed to take power save mutex. Will apply on the next change.");
    return;
  }
  bool low_latency = WiFiManager::_page_wants_low_latency || WiFiManager::_update_in_progress;
  int8_t wanted = low_latency ? 1 : 0;
  if (WiFiManager::_applied_low_latency != wanted) {
    // The power save type is a global setting of the Wi-Fi driver: it is kept across disconnects,
    // reconnects and mode changes, so it only needs setting when it changes.
    esp_err_t result = esp_wifi_set_ps(low_latency ? WIFI_PS_NONE : WIFI_PS_MIN_MODEM);
    if (result == ESP_OK) {
      WiFiManager::_applied_low_latency = wanted;
      PanelMetrics::wifi_power_save_applied(low_latency);
      ESP_LOGD("WiFiManager", "Wi-Fi power save set to %s.", low_latency ? "none (low latency)" : "modem sleep (power saving)");
    } else {
      WiFiManager::_applied_low_latency = -1; // Try again on the next call.
      PanelMetrics::wifi_power_save_failed();
      ESP_LOGW("WiFiManager", "Failed to set Wi-Fi power save to %s: %s", low_latency ? "none" : "modem sleep", esp_err_to_name(result));
    }
  }
  xSemaphoreGive(WiFiManager::_power_save_mutex);
}

std::vector<wifi_ap_record_t> WiFiManager::search_available_networks() {
  std::vector<wifi_ap_record_t> return_vector;

  // Config to scan for all networks, including hidden.
  wifi_scan_config_t scan_config = {};
  scan_config.ssid = NULL;
  scan_config.bssid = NULL;
  scan_config.channel = 0;
  scan_config.show_hidden = true;

  // Scan for networks
  esp_wifi_scan_start(&scan_config, true);

  uint16_t num_networks_found;
  esp_wifi_scan_get_ap_num(&num_networks_found);
  ESP_LOGI("WiFiManager", "Found %d networks in AP scan.", num_networks_found);

  return_vector.resize(num_networks_found);
  esp_wifi_scan_get_ap_records(&num_networks_found, return_vector.data());

  return return_vector;
}

bool WiFiManager::connected() {
  return WiFiManager::_connected;
}

esp_netif_ip_info_t WiFiManager::ip_info() {
  return WiFiManager::_ip_info.get();
}

std::string WiFiManager::ip_string() {
  char ip_str[IP4ADDR_STRLEN_MAX];
  esp_netif_ip_info_t info = WiFiManager::_ip_info.get();
  sprintf(ip_str, IPSTR, IP2STR(&info.ip));
  return std::string(ip_str);
}

const char *WiFiManager::mac_string() {
  return WiFiManager::_mac_address;
}

void WiFiManager::mac(uint8_t out[6]) {
  memcpy(out, WiFiManager::_mac, sizeof(WiFiManager::_mac));
}
#pragma once
#include <freertos/FreeRTOS.h>
#include <atomic>
#include <esp_event.h>
#include <esp_netif.h>
#include <string>

/**
 * The panel's network, whichever interface carries it. Sits above WiFiManager and EthernetManager: they bring the
 * interfaces up, this says whether there is a network and which interface the traffic takes.
 *
 * Ethernet is preferred. Its netif has a higher route priority than the Wi-Fi station's, so lwIP takes it as the
 * default route whenever it holds an IP and falls back to Wi-Fi (kept associated as a hot standby) when it loses it.
 * active_interface() follows the same rule. Whenever the active interface changes, the MQTT connection is dropped and
 * re-made at once: its socket is bound to the old path and would only notice after its keepalive.
 */
class NetworkManager {
public:
  enum class Interface { NONE, WIFI, ETHERNET };

  /**
   * @brief Call esp_netif_init() and watch the interfaces' link and IP events. Needs the default event loop. Call
   * before WiFiManager::init() and EthernetManager::start().
   */
  static void init();

  // True while any interface holds an IP.
  static bool connected();

  // True while the Ethernet PHY reports a link (always false on boards without Ethernet).
  static bool ethernet_link_up();
  // True while Ethernet has a link but no lease yet: a lease is likely to follow within seconds.
  static bool ethernet_pending();

  // The interface that carries the default route: Ethernet if it holds an IP, else Wi-Fi if it does, else NONE.
  static Interface active_interface();
  static const char *interface_name(Interface interface);

  // The lease of the active interface. Without any lease: the Wi-Fi manager's address (the setup AP's, or all zeros).
  static esp_netif_ip_info_t ip_info();
  // ip_info().ip as "111.222.333.444".
  static std::string ip_string();

  // The panel's MAC, the Wi-Fi station's (the ESP32-C6's on the custom PCB), whichever interface is active: it is what the
  // manager knows the panel by, so it must not change with the interface. See WiFiManager::mac().
  static void mac(uint8_t out[6]);
  static const char *mac_string();

  /**
   * @brief Register a function to be called (on the default event loop task) whenever the active interface changes.
   * Only one listener; MqttManager uses it. Call before the network is up.
   */
  static void set_interface_change_listener(void (*listener)(Interface from, Interface to));

  /**
   * How many times @param interface has lost its link or its IP since boot (a Wi-Fi station disconnect, an Ethernet
   * link down or stop, a lost-IP event). MqttManager reads it at connect and at disconnect to tell whether the
   * network went away under the connection. Any task.
   */
  static uint32_t losses(Interface interface);
  // The wifi_err_reason_t of the last Wi-Fi station disconnect, 0 before the first. Any task.
  static uint8_t last_wifi_disconnect_reason();

private:
  static void _event_handler(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data);
  // Recompute the active interface after an event, log and notify if it changed.
  static void _update(const char *cause);

  static inline std::atomic<bool> _wifi_has_ip{false};
  static inline std::atomic<bool> _eth_has_ip{false};
  // The leases are written on the default event loop task and read from any task; _ip_lock guards both.
  static inline portMUX_TYPE _ip_lock = portMUX_INITIALIZER_UNLOCKED;
  static inline esp_netif_ip_info_t _wifi_ip{};
  static inline esp_netif_ip_info_t _eth_ip{};
  static void _store_ip(esp_netif_ip_info_t &slot, const esp_netif_ip_info_t &value);
  static esp_netif_ip_info_t _load_ip(const esp_netif_ip_info_t &slot);
  static inline std::atomic<Interface> _active{Interface::NONE};
  static inline void (*_listener)(Interface from, Interface to) = nullptr;
  static inline std::atomic<uint32_t> _wifi_losses{0};
  static inline std::atomic<uint32_t> _eth_losses{0};
  static inline std::atomic<uint8_t> _last_wifi_reason{0};
};

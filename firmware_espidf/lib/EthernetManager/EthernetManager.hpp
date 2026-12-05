#pragma once
#if defined(BOARD_CUSTOM) || defined(NSPM_QEMU)
#include <esp_eth.h>
#include <esp_event.h>
#include <esp_netif.h>
#include <atomic>
#include <string>

// The wired Ethernet port: on the Waveshare ESP32-P4 ETH-2RO, the P4's internal EMAC with the IP101GRI PHY on the
// core board (RMII, 50 MHz reference clock from the PHY); in QEMU, the emulated openeth MAC. Only the MAC and PHY
// constructors differ. Its netif outranks Wi-Fi's for the default route (route_prio 200 vs 100), and
// NetworkManager decides what that means for the rest of the firmware.
class EthernetManager {
public:
  /**
   * @brief Start Ethernet on a task of its own and return at once: installing the drivers and esp_eth_start() take
   * 2 to 4 s, and must not hold up Wi-Fi. Needs NetworkManager::init() (esp_netif_init and the default event loop).
   * Every failure is logged, so a dead PHY never stops the boot or Wi-Fi. Only the first call does anything.
   * @param hostname: The DHCP hostname of the Ethernet netif.
   */
  static void start(const std::string &hostname);

  // True while the PHY reports a link.
  static bool link_up() { return _link_up; }
  // True while the Ethernet netif holds a DHCP lease.
  static bool has_ip() { return _has_ip; }
  // The lease, valid while has_ip().
  static esp_netif_ip_info_t ip_info() { return _ip_info; }

private:
  static void _start_task(void *arg);
  static void _init();
  static void _event_handler(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data);

  static inline std::atomic<bool> _started{false};
  static inline std::string _hostname;
  static inline esp_eth_handle_t _eth_handle = nullptr;
  static inline esp_netif_t *_netif = nullptr;
  static inline std::atomic<bool> _link_up{false};
  static inline std::atomic<bool> _has_ip{false};
  static inline esp_netif_ip_info_t _ip_info = {};
};
#endif

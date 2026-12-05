#pragma once
#if defined(BOARD_CUSTOM) && !defined(NSPM_QEMU)
#include <esp_eth.h>
#include <esp_event.h>
#include <esp_netif.h>
#include <atomic>

// The wired Ethernet port of the Waveshare ESP32-P4 ETH-2RO: the P4's internal EMAC with the IP101GRI PHY on the
// core board (RMII, 50 MHz reference clock from the PHY). Bring-up only for now: it logs link, speed/duplex and
// the DHCP lease, but Wi-Fi stays the default route and nothing else uses it yet.
class EthernetManager {
public:
  /**
   * @brief Install the EMAC and PHY drivers, create the netif and start Ethernet. Needs esp_netif_init() and the
   * default event loop (WiFiManager::init() does both), and the loaded config for the hostname.
   * Every failure is logged and returns, so a dead PHY never stops the boot or Wi-Fi.
   */
  static void init();

  // True while the PHY reports a link.
  static bool link_up() { return _link_up; }
  // True while the Ethernet netif holds a DHCP lease.
  static bool has_ip() { return _has_ip; }
  // The lease, valid while has_ip().
  static esp_netif_ip_info_t ip_info() { return _ip_info; }

private:
  static void _event_handler(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data);

  static inline esp_eth_handle_t _eth_handle = nullptr;
  static inline esp_netif_t *_netif = nullptr;
  static inline std::atomic<bool> _link_up{false};
  static inline std::atomic<bool> _has_ip{false};
  static inline esp_netif_ip_info_t _ip_info = {};
};
#endif

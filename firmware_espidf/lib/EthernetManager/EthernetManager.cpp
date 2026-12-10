#if defined(BOARD_CUSTOM) || defined(NSPM_QEMU)
#include "EthernetManager.hpp"
#include <ConfigSaveCaller.hpp> // Names lib/ConfigManager for the library finder: PanelMetrics.hpp needs it.
#include <PanelMetrics.hpp>

#include <esp_eth_phy.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#if defined(NSPM_QEMU)
#include <esp_eth_mac_openeth.h>
#else
#include <esp_eth_mac_esp.h>
#endif

// Defined here, not `static inline` in the header: see check_static_init.py.
std::string EthernetManager::_hostname;

static const char *TAG = "EthernetManager";

// Waveshare ESP32-P4 ETH-2RO: IP101GRI PHY on the core board. The RMII data pins (TX_EN 49, TXD0 34, TXD1 35,
// CRS_DV 28, RXD0 29, RXD1 30) and the external 50 MHz REF_CLK input on GPIO50 are the ESP32-P4 defaults of
// ETH_ESP32_EMAC_DEFAULT_CONFIG(), and match the schematic. GPIO35 (TXD1) is also the P4's BOOT strap.
static constexpr int ETH_MDC_GPIO = 31;
static constexpr int ETH_MDIO_GPIO = 52;
static constexpr int ETH_PHY_RESET_GPIO = 51;
static constexpr int ETH_PHY_ADDR = 1;

// Route priority of the Ethernet netif. The Wi-Fi station's is 100 (IDF default), so lwIP takes the default route over
// Ethernet whenever it holds an IP, and over Wi-Fi when it does not.
static constexpr int ETH_ROUTE_PRIO = 200;

void EthernetManager::start(const std::string &hostname) {
  if (_started.exchange(true)) {
    return;
  }
  _hostname = hostname;
  // esp_eth_start() blocks for 2 to 4 s (PHY reset, link negotiation), which on the boot path delayed Wi-Fi. A task of
  // its own keeps app_main, and with it Wi-Fi and everything after, moving.
  if (xTaskCreate(&EthernetManager::_start_task, "eth_start", 6144, nullptr, 3, nullptr) != pdPASS) {
    ESP_LOGE(TAG, "Failed to create the Ethernet start task.");
  }
}

void EthernetManager::_start_task(void *arg) {
  _init();
  vTaskDelete(NULL);
}

void EthernetManager::_init() {
  eth_mac_config_t mac_config = ETH_MAC_DEFAULT_CONFIG();
  eth_phy_config_t phy_config = ETH_PHY_DEFAULT_CONFIG();
#if defined(NSPM_QEMU)
  // QEMU's openeth models a standard 802.3 PHY. Same driver, same netif and events as the real port below.
  phy_config.autonego_timeout_ms = 100;
  esp_eth_mac_t *mac = esp_eth_mac_new_openeth(&mac_config);
#else
  eth_esp32_emac_config_t emac_config = ETH_ESP32_EMAC_DEFAULT_CONFIG();
  emac_config.smi_gpio.mdc_num = ETH_MDC_GPIO;
  emac_config.smi_gpio.mdio_num = ETH_MDIO_GPIO;
  phy_config.phy_addr = ETH_PHY_ADDR;
  phy_config.reset_gpio_num = ETH_PHY_RESET_GPIO;
  esp_eth_mac_t *mac = esp_eth_mac_new_esp32(&emac_config, &mac_config);
#endif
  if (mac == nullptr) {
    ESP_LOGE(TAG, "PHY init failed: could not create the EMAC driver.");
    return;
  }
  // IDF 6 has no IP101 driver in-tree; the generic 802.3 PHY driver handles it.
  esp_eth_phy_t *phy = esp_eth_phy_new_generic(&phy_config);
  if (phy == nullptr) {
    ESP_LOGE(TAG, "PHY init failed: could not create the PHY driver.");
    mac->del(mac);
    return;
  }

  esp_eth_config_t eth_config = ETH_DEFAULT_CONFIG(mac, phy);
  esp_err_t err = esp_eth_driver_install(&eth_config, &_eth_handle);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "PHY init failed: esp_eth_driver_install returned %s (PHY addr %d, reset GPIO %d, MDC %d, MDIO %d).", esp_err_to_name(err), ETH_PHY_ADDR, ETH_PHY_RESET_GPIO, ETH_MDC_GPIO, ETH_MDIO_GPIO);
    _eth_handle = nullptr;
    // A failed install leaves the drivers to us.
    phy->del(phy);
    mac->del(mac);
    return;
  }
  ESP_LOGI(TAG, "PHY init OK (generic 802.3 driver, PHY addr %d, reset GPIO %d, MDC %d, MDIO %d).", ETH_PHY_ADDR, ETH_PHY_RESET_GPIO, ETH_MDC_GPIO, ETH_MDIO_GPIO);

  uint8_t eth_mac[6] = {0};
  if (esp_eth_ioctl(_eth_handle, ETH_CMD_G_MAC_ADDR, eth_mac) == ESP_OK) {
    ESP_LOGI(TAG, "EMAC MAC address: %02x:%02x:%02x:%02x:%02x:%02x", eth_mac[0], eth_mac[1], eth_mac[2], eth_mac[3], eth_mac[4], eth_mac[5]);
  } else {
    ESP_LOGW(TAG, "Could not read the EMAC MAC address.");
  }

  esp_netif_config_t netif_config = ESP_NETIF_DEFAULT_ETH();
  _netif = esp_netif_new(&netif_config);
  if (_netif == nullptr) {
    ESP_LOGE(TAG, "Failed to create the Ethernet netif.");
    return;
  }
  esp_eth_netif_glue_handle_t glue = esp_eth_new_netif_glue(_eth_handle);
  if (glue == nullptr) {
    ESP_LOGE(TAG, "Failed to create the Ethernet netif glue.");
    return;
  }
  err = esp_netif_attach(_netif, glue);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "Failed to attach the Ethernet netif: %s", esp_err_to_name(err));
    return;
  }

  if (!_hostname.empty()) {
    if (esp_netif_set_hostname(_netif, _hostname.c_str()) != ESP_OK) {
      ESP_LOGW(TAG, "Failed to set hostname!");
    }
  }
  // route_prio makes Ethernet the default netif, which covers off-link destinations (via the gateway). For a peer on a
  // subnet both interfaces share (the usual case: the MQTT broker on the same LAN), lwIP's ip4_route() ignores the
  // default and takes the first up netif whose subnet matches. netif_add() prepends, and this netif is added after the
  // Wi-Fi STA one, so Ethernet still comes first while its link is up and Wi-Fi takes over when it drops. An open TCP
  // socket keeps its source address either way, hence MqttManager's reconnect on a path change.
  esp_netif_set_route_prio(_netif, ETH_ROUTE_PRIO);

  esp_event_handler_register(ETH_EVENT, ESP_EVENT_ANY_ID, &EthernetManager::_event_handler, NULL);
  esp_event_handler_register(IP_EVENT, IP_EVENT_ETH_GOT_IP, &EthernetManager::_event_handler, NULL);
  esp_event_handler_register(IP_EVENT, IP_EVENT_ETH_LOST_IP, &EthernetManager::_event_handler, NULL);

  err = esp_eth_start(_eth_handle);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "esp_eth_start failed: %s", esp_err_to_name(err));
    return;
  }
  ESP_LOGI(TAG, "Ethernet started, waiting for link.");
}

void EthernetManager::_event_handler(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data) {
  if (event_base == ETH_EVENT) {
    switch (event_id) {
    case ETHERNET_EVENT_START:
      ESP_LOGI(TAG, "Ethernet driver started.");
      break;
    case ETHERNET_EVENT_STOP:
      ESP_LOGI(TAG, "Ethernet driver stopped.");
      _link_up = false;
      _has_ip = false;
      break;
    case ETHERNET_EVENT_CONNECTED: {
      eth_speed_t speed = ETH_SPEED_10M;
      eth_duplex_t duplex = ETH_DUPLEX_HALF;
      esp_eth_ioctl(_eth_handle, ETH_CMD_G_SPEED, &speed);
      esp_eth_ioctl(_eth_handle, ETH_CMD_G_DUPLEX_MODE, &duplex);
      _link_up = true;
      ESP_LOGI(TAG, "Link up: %d Mbps, %s duplex.", speed == ETH_SPEED_100M ? 100 : 10, duplex == ETH_DUPLEX_FULL ? "full" : "half");
      break;
    }
    case ETHERNET_EVENT_DISCONNECTED:
      _link_up = false;
      PanelMetrics::eth_link_downs.add();
      ESP_LOGI(TAG, "Link down.");
      break;
    default:
      break;
    }
  } else if (event_base == IP_EVENT && event_id == IP_EVENT_ETH_GOT_IP) {
    ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;
    _ip_info = event->ip_info;
    _has_ip = true;
    ESP_LOGI(TAG, "Got IP " IPSTR " gw " IPSTR " netmask " IPSTR, IP2STR(&event->ip_info.ip), IP2STR(&event->ip_info.gw), IP2STR(&event->ip_info.netmask));
  } else if (event_base == IP_EVENT && event_id == IP_EVENT_ETH_LOST_IP) {
    _has_ip = false;
    ESP_LOGI(TAG, "Lost IP.");
  }
}
#endif

#include "NetworkManager.hpp"

#include <WiFiManager.hpp>
#if defined(BOARD_CUSTOM) || defined(NSPM_QEMU)
#include <EthernetManager.hpp>
#include <esp_eth.h>
#define NSPM_HAS_ETH 1
#endif
#include <esp_log.h>

static const char *TAG = "NetworkManager";

void NetworkManager::init() {
  esp_netif_init();
  esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &NetworkManager::_event_handler, NULL);
  esp_event_handler_register(IP_EVENT, IP_EVENT_STA_LOST_IP, &NetworkManager::_event_handler, NULL);
  esp_event_handler_register(IP_EVENT, IP_EVENT_ETH_GOT_IP, &NetworkManager::_event_handler, NULL);
  esp_event_handler_register(IP_EVENT, IP_EVENT_ETH_LOST_IP, &NetworkManager::_event_handler, NULL);
  esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, &NetworkManager::_event_handler, NULL);
#ifdef NSPM_HAS_ETH
  esp_event_handler_register(ETH_EVENT, ETHERNET_EVENT_DISCONNECTED, &NetworkManager::_event_handler, NULL);
  esp_event_handler_register(ETH_EVENT, ETHERNET_EVENT_STOP, &NetworkManager::_event_handler, NULL);
#endif
}

void NetworkManager::_store_ip(esp_netif_ip_info_t &slot, const esp_netif_ip_info_t &value) {
  portENTER_CRITICAL(&_ip_lock);
  slot = value;
  portEXIT_CRITICAL(&_ip_lock);
}

esp_netif_ip_info_t NetworkManager::_load_ip(const esp_netif_ip_info_t &slot) {
  portENTER_CRITICAL(&_ip_lock);
  esp_netif_ip_info_t copy = slot;
  portEXIT_CRITICAL(&_ip_lock);
  return copy;
}

void NetworkManager::_event_handler(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data) {
  const char *cause = "";
  if (event_base == IP_EVENT) {
    switch (event_id) {
    case IP_EVENT_STA_GOT_IP:
      _store_ip(_wifi_ip, ((ip_event_got_ip_t *)event_data)->ip_info);
      _wifi_has_ip = true;
      cause = "Wi-Fi got an IP";
      break;
    case IP_EVENT_ETH_GOT_IP:
      _store_ip(_eth_ip, ((ip_event_got_ip_t *)event_data)->ip_info);
      _eth_has_ip = true;
      cause = "Ethernet got an IP";
      break;
    case IP_EVENT_STA_LOST_IP:
      _wifi_has_ip = false;
      _wifi_losses++;
      cause = "Wi-Fi lost its IP";
      break;
    case IP_EVENT_ETH_LOST_IP:
      _eth_has_ip = false;
      _eth_losses++;
      cause = "Ethernet lost its IP";
      break;
    default:
      return;
    }
  } else if (event_base == WIFI_EVENT) {
    // The lost-IP event only follows a disconnect after a long timer, so the link event clears it.
    _wifi_has_ip = false;
    // Stored before the count, so a reader that sees the new count sees this reason.
    _last_wifi_reason = ((wifi_event_sta_disconnected_t *)event_data)->reason;
    _wifi_losses++;
    cause = "Wi-Fi disconnected";
#ifdef NSPM_HAS_ETH
  } else if (event_base == ETH_EVENT) {
    _eth_has_ip = false;
    _eth_losses++;
    cause = event_id == ETHERNET_EVENT_STOP ? "Ethernet stopped" : "Ethernet link down";
#endif
  } else {
    return;
  }
  // Wi-Fi's setup AP and retry pace depend on whether the wire carries the panel. Before _update(), which may reconnect MQTT.
  WiFiManager::set_wired_active(_eth_has_ip);
  _update(cause);
}

void NetworkManager::_update(const char *cause) {
  Interface now = _eth_has_ip ? Interface::ETHERNET : (_wifi_has_ip ? Interface::WIFI : Interface::NONE);
  Interface before = _active.exchange(now);
  if (now == before) {
    return;
  }
  if (now == Interface::NONE) {
    ESP_LOGW(TAG, "No active interface (%s)", cause);
  } else {
    char ip[IP4ADDR_STRLEN_MAX];
    esp_netif_ip_info_t info = _load_ip(now == Interface::ETHERNET ? _eth_ip : _wifi_ip);
    snprintf(ip, sizeof(ip), IPSTR, IP2STR(&info.ip));
    ESP_LOGI(TAG, "Active interface %s (%s) (%s)", interface_name(now), ip, cause);
  }
  if (_listener != nullptr) {
    _listener(before, now);
  }
}

bool NetworkManager::ethernet_link_up() {
#ifdef NSPM_HAS_ETH
  return EthernetManager::link_up();
#else
  return false;
#endif
}

bool NetworkManager::ethernet_pending() {
#ifdef NSPM_HAS_ETH
  return EthernetManager::link_up() && !_eth_has_ip;
#else
  return false;
#endif
}

bool NetworkManager::connected() {
  return _eth_has_ip || _wifi_has_ip;
}

NetworkManager::Interface NetworkManager::active_interface() {
  return _active;
}

const char *NetworkManager::interface_name(Interface interface) {
  switch (interface) {
  case Interface::WIFI:
    return "WIFI";
  case Interface::ETHERNET:
    return "ETHERNET";
  default:
    return "NONE";
  }
}

esp_netif_ip_info_t NetworkManager::ip_info() {
  if (_eth_has_ip) {
    return _load_ip(_eth_ip);
  }
  return WiFiManager::ip_info();
}

std::string NetworkManager::ip_string() {
  char ip_str[IP4ADDR_STRLEN_MAX];
  esp_netif_ip_info_t info = ip_info();
  snprintf(ip_str, sizeof(ip_str), IPSTR, IP2STR(&info.ip));
  return std::string(ip_str);
}

void NetworkManager::mac(uint8_t out[6]) {
  WiFiManager::mac(out);
}

const char *NetworkManager::mac_string() {
  return WiFiManager::mac_string();
}

uint32_t NetworkManager::losses(Interface interface) {
  switch (interface) {
  case Interface::WIFI:
    return _wifi_losses;
  case Interface::ETHERNET:
    return _eth_losses;
  default:
    return 0;
  }
}

uint8_t NetworkManager::last_wifi_disconnect_reason() {
  return _last_wifi_reason;
}

void NetworkManager::set_interface_change_listener(void (*listener)(Interface from, Interface to)) {
  _listener = listener;
}

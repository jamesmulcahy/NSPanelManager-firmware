#pragma once
#include <cstddef>
#include <cstdint>

// Why the MQTT connection dropped, and a small in-RAM history of the last few drops.
//
// A disconnect cannot report itself: the panel's log lines travel over the very connection that has just gone.
// So MqttManager classifies each MQTT_EVENT_DISCONNECTED here, keeps a record of it in a fixed ring, and logs the
// records once the next connection is up (see MqttManager::_handle_event()).
//
// Plain C++ with no ESP-IDF includes, so test/host/mqtt_disconnect_log can run it. The ESP-IDF constants it needs
// are copied below; MqttManager.cpp static_asserts that they still match the real ones. Nothing here allocates:
// disconnects come thick and fast exactly when internal RAM is short.
namespace mqtt {

enum class DisconnectReason : uint8_t {
  // An interface the connection depended on lost its link or its IP while the connection was up.
  NETWORK_DOWN,
  // The firmware asked esp-mqtt to drop the connection (today only on a network path change).
  REQUESTED,
  // A socket or esp-tls call failed for lack of memory (ESP_ERR_NO_MEM, ENOMEM or ENOBUFS).
  NO_MEM,
  // The broker closed the socket cleanly (read returned EOF): it dropped us, e.g. for a duplicate client id.
  CLOSED_BY_BROKER,
  // The broker answered CONNECT with a refusal (bad credentials, server unavailable...).
  CONNECTION_REFUSED,
  // Any other transport failure: reset, unreachable, connect failed, socket error.
  TRANSPORT,
  // esp-mqtt dropped the connection without reporting an error first. It does that when no PINGRESP came within
  // the keepalive, when a write timed out, and when a message stopped arriving halfway: all timeouts.
  TIMEOUT,
  // An error type esp-mqtt did not have when this was written.
  UNKNOWN,
  COUNT
};

constexpr const char *disconnect_reason_name(DisconnectReason reason) {
  switch (reason) {
  case DisconnectReason::NETWORK_DOWN:
    return "network_down";
  case DisconnectReason::REQUESTED:
    return "requested";
  case DisconnectReason::NO_MEM:
    return "no_mem";
  case DisconnectReason::CLOSED_BY_BROKER:
    return "closed_by_broker";
  case DisconnectReason::CONNECTION_REFUSED:
    return "connection_refused";
  case DisconnectReason::TRANSPORT:
    return "transport";
  case DisconnectReason::TIMEOUT:
    return "timeout";
  default:
    return "unknown";
  }
}

// Copies of the ESP-IDF and esp-mqtt values that classify_disconnect() tests for.
namespace disconnect_codes {
constexpr int ERROR_TYPE_NONE = 0;               // MQTT_ERROR_TYPE_NONE
constexpr int ERROR_TYPE_TCP_TRANSPORT = 1;      // MQTT_ERROR_TYPE_TCP_TRANSPORT
constexpr int ERROR_TYPE_CONNECTION_REFUSED = 2; // MQTT_ERROR_TYPE_CONNECTION_REFUSED
constexpr int ESP_ERR_NO_MEM_CODE = 0x101;       // ESP_ERR_NO_MEM
constexpr int TLS_TCP_CLOSED_FIN = 0x8008;       // ESP_ERR_ESP_TLS_TCP_CLOSED_FIN
constexpr int ERRNO_ENOMEM = 12;                 // ENOMEM (newlib and lwIP)
constexpr int ERRNO_ENOBUFS = 105;               // ENOBUFS (newlib and lwIP)
} // namespace disconnect_codes

// The last MQTT_EVENT_ERROR's esp_mqtt_error_codes_t fields, as far as they explain a disconnect. Cleared on every
// connect and after every disconnect, so `seen` means "esp-mqtt reported an error for this connection or attempt".
struct DisconnectError {
  bool seen = false;
  int error_type = 0;
  int esp_tls_last_esp_err = 0;
  int esp_transport_sock_errno = 0;
  int connect_return_code = 0;
};

struct DisconnectInputs {
  DisconnectError error;
  bool requested = false;    // MqttManager had called esp_mqtt_client_disconnect() for this drop.
  bool network_lost = false; // The interface carrying the connection lost its link or IP while it was up.
};

// The network comes first: when the link goes, the socket error that follows is only a symptom. A requested drop
// comes next, since whatever esp-mqtt reports while closing is our own doing. Then the error esp-mqtt reported.
inline DisconnectReason classify_disconnect(const DisconnectInputs &in) {
  using namespace disconnect_codes;
  if (in.network_lost) {
    return DisconnectReason::NETWORK_DOWN;
  }
  if (in.requested) {
    return DisconnectReason::REQUESTED;
  }
  if (!in.error.seen || in.error.error_type == ERROR_TYPE_NONE) {
    return DisconnectReason::TIMEOUT;
  }
  switch (in.error.error_type) {
  case ERROR_TYPE_CONNECTION_REFUSED:
    return DisconnectReason::CONNECTION_REFUSED;
  case ERROR_TYPE_TCP_TRANSPORT:
    if (in.error.esp_tls_last_esp_err == ESP_ERR_NO_MEM_CODE || in.error.esp_transport_sock_errno == ERRNO_ENOMEM ||
        in.error.esp_transport_sock_errno == ERRNO_ENOBUFS) {
      return DisconnectReason::NO_MEM;
    }
    if (in.error.esp_tls_last_esp_err == TLS_TCP_CLOSED_FIN) {
      return DisconnectReason::CLOSED_BY_BROKER;
    }
    return DisconnectReason::TRANSPORT;
  default:
    return DisconnectReason::UNKNOWN;
  }
}

// One disconnect, or a run of identical failed connection attempts. Fixed size, no pointers.
struct DisconnectRecord {
  uint32_t uptime_ms = 0;       // When it happened (the last of a run of failed attempts).
  uint32_t connected_ms = 0;    // How long the connection had been up; 0 for a connect attempt that failed.
  uint32_t heap_free = 0;       // Internal heap free at the time, bytes.
  uint32_t heap_largest = 0;    // Largest free internal block at the time, bytes.
  int32_t tls_err = 0;          // esp_tls_last_esp_err.
  int32_t sock_errno = 0;       // esp_transport_sock_errno.
  uint16_t repeats = 1;         // How many failed attempts this record stands for (saturates).
  DisconnectReason reason = DisconnectReason::UNKNOWN;
  uint8_t error_type = 0;       // esp_mqtt_error_codes_t::error_type; 0 when no error was reported.
  uint8_t connect_return_code = 0;
  uint8_t wifi_reason = 0;      // wifi_err_reason_t of a Wi-Fi drop during the connection, else 0.
  uint8_t interface = 0;        // NetworkManager::Interface that carried it: 0 none, 1 Wi-Fi, 2 Ethernet.
};

// The last N records, oldest overwritten first. Records not yet logged are handed out once by take_unreported().
// Not thread-safe: MqttManager only touches it on the MQTT client task (its event handler).
template <size_t N> class DisconnectLog {
public:
  void push(const DisconnectRecord &record) {
    // A broker that is down or a network without a route makes esp-mqtt retry every few seconds, each attempt a
    // disconnect. Fold a failed attempt into the newest record when that is an identical, still unreported failed
    // attempt, so an outage does not push every real drop out of the ring.
    if (record.connected_ms == 0 && _written > _reported) {
      DisconnectRecord &newest = _records[(_written - 1) % N];
      if (newest.connected_ms == 0 && newest.reason == record.reason && newest.error_type == record.error_type &&
          newest.tls_err == record.tls_err && newest.sock_errno == record.sock_errno &&
          newest.connect_return_code == record.connect_return_code) {
        uint16_t repeats = newest.repeats;
        newest = record;
        newest.repeats = repeats == UINT16_MAX ? repeats : static_cast<uint16_t>(repeats + 1);
        return;
      }
    }
    _records[_written % N] = record;
    _written++;
  }

  // Call fn(record, lost) for each record not yet handed out, oldest first, and mark them handed out. `lost` is
  // how many unreported records were overwritten before this call, passed with the first record only.
  template <typename Fn> void take_unreported(Fn &&fn) {
    uint32_t lost = 0;
    if (_written - _reported > N) {
      lost = _written - _reported - N;
      _reported = _written - N;
    }
    for (; _reported < _written; _reported++) {
      fn(_records[_reported % N], lost);
      lost = 0;
    }
  }

  uint32_t total() const { return _written; }

private:
  DisconnectRecord _records[N];
  uint32_t _written = 0;  // Records ever pushed (a folded attempt is not a new one).
  uint32_t _reported = 0; // Records handed out by take_unreported().
};

} // namespace mqtt

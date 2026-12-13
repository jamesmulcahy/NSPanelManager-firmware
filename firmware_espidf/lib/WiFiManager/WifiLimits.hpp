#pragma once
// Limits of the Wi-Fi driver's SSID and password fields, and the AP name. Plain C++ (no ESP-IDF), so that
// test/host/wifi_limits can run it. wifi_config_t holds a 32 byte SSID and a 64 byte password, neither
// necessarily NUL-terminated.
#include <cstddef>
#include <string>

namespace WifiLimits {

constexpr size_t SSID_MAX = 32;
constexpr size_t PSK_MIN = 8;       // WPA passphrase, 8 to 63 characters,
constexpr size_t PSK_PASSPHRASE_MAX = 63;
constexpr size_t PSK_HEX_LEN = 64;  // or a raw PSK of 64 hex digits

enum class Check { OK, SSID_TOO_LONG, SSID_HAS_NUL, PSK_TOO_SHORT, PSK_TOO_LONG, PSK_BAD_HEX, PSK_HAS_NUL };

/** The longest prefix of `text` that is at most `max_bytes` long and does not end inside a UTF-8 sequence. */
inline std::string truncate_utf8(const std::string &text, size_t max_bytes) {
  if (text.size() <= max_bytes) {
    return text;
  }
  size_t end = max_bytes;
  // A byte of the form 10xxxxxx continues a sequence: step back to the lead byte and cut before it.
  while (end > 0 && (static_cast<unsigned char>(text[end]) & 0xC0) == 0x80) {
    end--;
  }
  return text.substr(0, end);
}

inline bool is_hex(char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); }

/**
 * Can the driver take this SSID and password? An empty SSID means "no Wi-Fi" (a wired panel) and passes whatever
 * the password is. An empty password is an open network. Otherwise the password is a WPA passphrase of 8 to 63
 * bytes or 64 hex digits.
 */
inline Check check_credentials(const std::string &ssid, const std::string &psk) {
  if (ssid.empty()) {
    return Check::OK;
  }
  if (ssid.size() > SSID_MAX) {
    return Check::SSID_TOO_LONG;
  }
  if (ssid.find('\0') != std::string::npos) {
    return Check::SSID_HAS_NUL;
  }
  if (psk.empty()) {
    return Check::OK;
  }
  if (psk.find('\0') != std::string::npos) {
    return Check::PSK_HAS_NUL;
  }
  if (psk.size() < PSK_MIN) {
    return Check::PSK_TOO_SHORT;
  }
  if (psk.size() > PSK_HEX_LEN) {
    return Check::PSK_TOO_LONG;
  }
  if (psk.size() == PSK_HEX_LEN) {
    for (char c : psk) {
      if (!is_hex(c)) {
        return Check::PSK_BAD_HEX;
      }
    }
  }
  return Check::OK;
}

inline const char *message(Check check) {
  switch (check) {
  case Check::OK:
    return "";
  case Check::SSID_TOO_LONG:
    return "The Wi-Fi name is over 32 bytes (a non-ASCII character takes 2 to 4)";
  case Check::SSID_HAS_NUL:
    return "The Wi-Fi name has a NUL character";
  case Check::PSK_TOO_SHORT:
    return "The Wi-Fi password must be 8 to 63 characters, or 64 hex digits (or empty for an open network)";
  case Check::PSK_TOO_LONG:
    return "The Wi-Fi password must be 8 to 63 characters, or 64 hex digits";
  case Check::PSK_BAD_HEX:
    return "A 64 character Wi-Fi password must be all hex digits";
  case Check::PSK_HAS_NUL:
    return "The Wi-Fi password has a NUL character";
  }
  return "";
}

/** The setup AP's SSID: `name` cut to 32 bytes on a character boundary, or `fallback` if that leaves nothing. */
inline std::string ap_ssid(const std::string &name, const std::string &fallback) {
  std::string ssid = truncate_utf8(name, SSID_MAX);
  return ssid.empty() ? truncate_utf8(fallback, SSID_MAX) : ssid;
}

} // namespace WifiLimits

#pragma once

#include <charconv>
#include <cstdint>
#include <optional>
#include <string_view>

// Parses the payload of a brightness_cmd / brightness_screensaver_cmd message. Plain C++ (no ESP-IDF), so the
// host tests build it. Never throws (the firmware builds without exceptions, so std::stoi on bad text aborts).
//
// Accepted: an optionally signed whole number, or a decimal whose fraction is digits only ("50.0", "49.9" -> 49),
// with ASCII whitespace around it. Home Assistant sends "50.0" for a float number entity, and the old std::stoi
// accepted it. The value is clamped to 0-100 BEFORE narrowing to uint8_t, so 300 is 100 and -1 is 0; a number too
// large for an int is clamped the same way. Anything else is rejected (nullopt): empty text, "unavailable", "50%",
// "5 0", "1e2", "0x10", a lone sign or dot, "50.", ".5", and trailing junk (the old std::stoi read "50abc" as 50,
// which is more likely a mangled payload than an intended 50).
namespace brightness_payload {

inline bool _is_space(char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; }
inline bool _is_digit(char c) { return c >= '0' && c <= '9'; }

inline std::optional<uint8_t> parse(std::string_view text) {
  while (!text.empty() && _is_space(text.front())) {
    text.remove_prefix(1);
  }
  while (!text.empty() && _is_space(text.back())) {
    text.remove_suffix(1);
  }
  bool negative = false;
  if (!text.empty() && (text.front() == '+' || text.front() == '-')) {
    negative = text.front() == '-';
    text.remove_prefix(1);
  }
  size_t digits = 0;
  while (digits < text.size() && _is_digit(text[digits])) {
    digits++;
  }
  if (digits == 0) {
    return std::nullopt;
  }
  std::string_view whole = text.substr(0, digits);
  std::string_view rest = text.substr(digits);
  if (!rest.empty()) { // Only ".<digits>" may follow
    if (rest.size() < 2 || rest.front() != '.') {
      return std::nullopt;
    }
    for (char c : rest.substr(1)) {
      if (!_is_digit(c)) {
        return std::nullopt;
      }
    }
  }
  int value = 0;
  auto result = std::from_chars(whole.data(), whole.data() + whole.size(), value);
  if (result.ec == std::errc::result_out_of_range) {
    value = 100000; // Digits only, too many for an int: well past the clamp
  } else if (result.ec != std::errc()) {
    return std::nullopt;
  }
  if (negative) {
    value = -value;
  }
  if (value < 0) {
    value = 0;
  } else if (value > 100) {
    value = 100;
  }
  return static_cast<uint8_t>(value);
}

} // namespace brightness_payload

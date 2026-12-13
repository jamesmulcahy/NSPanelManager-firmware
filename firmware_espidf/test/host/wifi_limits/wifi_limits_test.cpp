// Wi-Fi credential limits and AP name shortening (lib/WiFiManager/WifiLimits.hpp). Plain C++: test/host/wifi_limits/build.sh.

#include "WifiLimits.hpp"

#include <cstdio>
#include <string>

using namespace WifiLimits;

static int failures = 0;

static void expect(const char *what, bool ok) {
  if (!ok) {
    std::printf("FAIL: %s\n", what);
    failures++;
  }
}

int main() {
  const std::string e_acute = "\xC3\xA9";         // 2 bytes
  const std::string euro = "\xE2\x82\xAC";        // 3 bytes
  const std::string emoji = "\xF0\x9F\x98\x80";   // 4 bytes

  // truncate_utf8
  expect("short text untouched", truncate_utf8("abc", 32) == "abc");
  expect("exact fit untouched", truncate_utf8(std::string(32, 'a'), 32) == std::string(32, 'a'));
  expect("ASCII cut at the limit", truncate_utf8(std::string(40, 'a'), 32) == std::string(32, 'a'));
  std::string two;
  for (int i = 0; i < 20; i++) two += e_acute; // 40 bytes
  expect("2-byte characters cut on a boundary", truncate_utf8(two, 32) == two.substr(0, 32));
  std::string three = std::string(31, 'a') + euro; // 34 bytes, the euro sign straddles byte 32
  expect("3-byte character straddling the limit is dropped", truncate_utf8(three, 32) == std::string(31, 'a'));
  std::string four = std::string(30, 'a') + emoji; // 34 bytes
  expect("4-byte character straddling the limit is dropped", truncate_utf8(four, 32) == std::string(30, 'a'));
  std::string fits = std::string(28, 'a') + emoji + "zz"; // 34 bytes: the emoji ends at byte 32
  expect("character ending exactly at the limit is kept", truncate_utf8(fits, 32) == std::string(28, 'a') + emoji);
  expect("empty stays empty", truncate_utf8("", 32).empty());
  expect("zero limit", truncate_utf8("abc", 0).empty());
  expect("a lone continuation run cannot loop past 0", truncate_utf8("\x80\x80\x80\x80", 2).empty());

  // ap_ssid
  expect("name used as is", ap_ssid("Kitchen", "NSPanel-0102") == "Kitchen");
  expect("empty name falls back", ap_ssid("", "NSPanel-0102") == "NSPanel-0102");
  expect("long name shortened", ap_ssid(std::string(100, 'x'), "f") == std::string(32, 'x'));
  expect("long name shortened on a boundary", ap_ssid(three, "f") == std::string(31, 'a'));

  // check_credentials
  expect("ordinary pair", check_credentials("home", "password1") == Check::OK);
  expect("open network", check_credentials("cafe", "") == Check::OK);
  expect("32 byte SSID", check_credentials(std::string(32, 's'), "") == Check::OK);
  expect("33 byte SSID", check_credentials(std::string(33, 's'), "") == Check::SSID_TOO_LONG);
  expect("SSID counted in bytes", check_credentials(std::string(17, 'a') + two.substr(0, 16) /* 33 bytes */, "") == Check::SSID_TOO_LONG);
  expect("NUL in SSID", check_credentials(std::string("a\0b", 3), "") == Check::SSID_HAS_NUL);
  expect("empty SSID is no Wi-Fi, whatever the password", check_credentials("", "x") == Check::OK);
  expect("7 character password", check_credentials("s", "1234567") == Check::PSK_TOO_SHORT);
  expect("8 character password", check_credentials("s", "12345678") == Check::OK);
  expect("63 character password", check_credentials("s", std::string(63, 'p')) == Check::OK);
  expect("64 hex digits", check_credentials("s", std::string(63, 'a') + "F") == Check::OK);
  expect("64 characters, not hex", check_credentials("s", std::string(63, 'a') + "g") == Check::PSK_BAD_HEX);
  expect("65 characters", check_credentials("s", std::string(65, 'a')) == Check::PSK_TOO_LONG);
  expect("NUL in password", check_credentials("s", std::string("1234\0678", 8)) == Check::PSK_HAS_NUL);
  expect("every failure has a message", std::string(message(Check::PSK_BAD_HEX)) != "" && std::string(message(Check::SSID_TOO_LONG)) != "");

  if (failures != 0) {
    std::printf("%d failure(s)\n", failures);
    return 1;
  }
  std::printf("wifi_limits: all passed\n");
  return 0;
}

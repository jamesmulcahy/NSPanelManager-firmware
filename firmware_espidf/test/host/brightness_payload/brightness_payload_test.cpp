// Tests for brightness_payload::parse (lib/InterfaceManager/BrightnessPayload.hpp). The cases document the choices:
// whitespace and a leading '+' are accepted, a decimal keeps its integer part (Home Assistant sends "50.0"; the
// old std::stoi took it), out-of-range numbers clamp to 0-100 before narrowing, anything else is rejected.
#include <BrightnessPayload.hpp>

#include <cstdio>
#include <cstdlib>
#include <string>

static int failures = 0;

static void expect(const char *text, int want) { // want < 0: rejected
  auto got = brightness_payload::parse(text);
  bool ok = want < 0 ? !got.has_value() : (got.has_value() && *got == want);
  if (!ok) {
    std::printf("FAIL: \"%s\" -> %s, want %s\n", text, got ? std::to_string(*got).c_str() : "rejected",
                want < 0 ? "rejected" : std::to_string(want).c_str());
    failures++;
  }
}

int main() {
  // Plain numbers and the edges
  expect("0", 0);
  expect("1", 1);
  expect("50", 50);
  expect("100", 100);
  expect("007", 7);

  // Out of range: clamped, never wrapped by the uint8_t narrowing (300 used to become 44, 256 0, -1 100)
  expect("101", 100);
  expect("256", 100);
  expect("300", 100);
  expect("-1", 0);
  expect("-300", 0);
  expect("2147483648", 100);                        // too big for an int
  expect("99999999999999999999999999", 100);
  expect("-99999999999999999999999999", 0);

  // Sign
  expect("+50", 50);
  expect("-0", 0);
  expect("+", -1);
  expect("-", -1);
  expect("++5", -1);
  expect("+-5", -1);

  // Surrounding whitespace (a retained payload with a newline, a hand-typed one) is ignored; inner is not
  expect(" 50", 50);
  expect("50 ", 50);
  expect("\t50\r\n", 50);
  expect("5 0", -1);
  expect("   ", -1);

  // Decimals: the integer part is kept (truncated, not rounded); the fraction must be digits
  expect("50.0", 50);
  expect("49.9", 49);
  expect("100.0", 100);
  expect("100.5", 100);
  expect("150.0", 100);
  expect("-5.5", 0);
  expect("50.", -1);
  expect(".5", -1);
  expect("5.0.0", -1);
  expect("5.a", -1);
  expect("5,5", -1);

  // Not numbers
  expect("", -1);
  expect("unavailable", -1);
  expect("unknown", -1);
  expect("None", -1);
  expect("nan", -1);
  expect("inf", -1);
  expect("on", -1);
  expect("{\"brightness\": 50}", -1);

  // Trailing or leading junk: rejected (stoi read "50abc" as 50)
  expect("50abc", -1);
  expect("50%", -1);
  expect("abc50", -1);
  expect("1e2", -1);
  expect("0x10", -1);

  // Embedded NUL: rejected rather than read as the number before it
  {
    std::string with_nul("50\0" "x", 4);
    if (brightness_payload::parse(with_nul)) {
      std::printf("FAIL: embedded NUL accepted\n");
      failures++;
    }
  }

  if (failures != 0) {
    std::printf("%d failure(s)\n", failures);
    return 1;
  }
  std::printf("brightness_payload: all tests passed\n");
  return 0;
}

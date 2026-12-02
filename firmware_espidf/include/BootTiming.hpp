#pragma once
#include <atomic>
#include <cstdint>
#include <esp_log.h>

// When boot reached each milestone on the way to the first picture on the display, in the uptime
// that log lines carry (esp_log_timestamp(), ms). Most of them happen before MQTT connects, when
// log lines reach only the serial port, so main.cpp logs them as one line once the panel has
// registered. mark() only stores a number: it is safe from any task, and costs no log line.
namespace BootTiming {

enum Milestone : uint8_t {
  DISPLAY_START,  // Display bring-up began: Nextion::init().
  NEXTION_READY,  // "Nextion init complete": the display answered and the write window runs.
  RECEIVER_READY, // The terminal's receiver answered READY at 4 Mbaud (first session).
  FIRST_FRAME,    // The first rectangle LVGL drew reached the display.
  MILESTONE_COUNT,
};

// 0 means not reached (no milestone can be at uptime 0).
inline std::atomic<uint32_t> reached_ms[MILESTONE_COUNT] = {};

// Records the first time only.
inline void mark(Milestone milestone) {
  uint32_t expected = 0;
  uint32_t now = esp_log_timestamp();
  reached_ms[milestone].compare_exchange_strong(expected, now == 0 ? 1 : now);
}

// -1 if not reached, for logging with %ld.
inline long ms(Milestone milestone) {
  uint32_t value = reached_ms[milestone].load();
  return value == 0 ? -1 : (long)value;
}

} // namespace BootTiming

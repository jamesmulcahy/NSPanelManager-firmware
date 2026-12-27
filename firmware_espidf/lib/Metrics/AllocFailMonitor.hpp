#pragma once
#include <AllocFailRecord.hpp>
#include <Metrics.hpp>

// Failed-allocation telemetry. CONFIG_HEAP_ABORT_WHEN_ALLOCATION_FAILS is off, so C code (lwIP, the Wi-Fi
// driver, esp-mqtt, esp_http_client, xTaskCreate) gets NULL from a failed allocation and degrades quietly,
// while a failed C++ `new` panics and reboots with the reason only on the UART. This makes both visible:
//
//  - nspanel_heap_alloc_failures_total{pool} and nspanel_heap_alloc_failure_last_size_bytes count them;
//  - the last one is also written to an RTC_NOINIT record that survives the reset, and the next boot
//    reports it once MQTT logging is up. If that boot crashed soon after the failure, it may be the cause: a
//    WARNING line, and nspanel_boot_after_alloc_failure is 1. Otherwise (an update, a reboot command, a power
//    cut, or a crash much later) it is an INFO line and the gauge stays 0;
//  - nspanel_reset_reason{reason} names why the previous boot ended;
//  - each failure, live: a WARNING line with the size, caps, task, heap function and backtrace, logged within
//    5 s (start_reporting()). A call site that keeps failing gets a line a minute with its count since the
//    last one (AllocFailReport.hpp). Decode the backtrace against the build's firmware.elf, e.g.
//    `xtensa-esp32-elf-addr2line -pfiaC -e firmware.elf 0x400d1234 ...` (the ESP32 only: none on the P4).
namespace AllocFailMonitor {

/**
 * Read and clear the previous boot's record, note the reset reason, and register the failed-allocation
 * callback. Call once, as early in app_main as possible (before Wi-Fi).
 */
void init();

/** The line to log, once MQTT logging is up, about the previous boot; always set after init(). */
void log_boot_report();

/**
 * Start logging failed allocations as they happen (a 5 s esp_timer). Call once MQTT logging is up; failures
 * before then wait on a small ring, and those it could not hold are counted in the first line.
 */
void start_reporting();

/** Reset reason name for the nspanel_reset_reason series, e.g. "poweron", "sw", "panic", "task_wdt". */
const char *reset_reason_name();

/** Whether the previous boot recorded an allocation failure. */
bool previous_boot_had_failure();

/** Write nspanel_reset_reason (the other series are in PanelMetrics' registry). */
void write_reset_reason(Metrics::TextWriter &out);

#if defined(NSPM_QEMU)
/** Test hook: make one allocation fail on purpose (heap_caps_malloc of @param size with @param caps). */
void force_failure_for_test(size_t size, uint32_t caps);
#endif

} // namespace AllocFailMonitor

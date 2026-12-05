#include <AllocFailMonitor.hpp>
#include <PanelMetrics.hpp>
#include <esp_attr.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_private/cache_utils.h>
#include <esp_system.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

namespace AllocFailMonitor {

namespace {

using AllocFailRecord::Record;

// Survives a reset; undefined after a cold power-on (hence the magic and the checksum).
RTC_NOINIT_ATTR Record rtc_record;

// What init() read from rtc_record before clearing it.
Record previous_record;
bool previous_valid = false;
esp_reset_reason_t reset_reason = ESP_RST_UNKNOWN;

const char *reason_name(esp_reset_reason_t reason) {
  switch (reason) {
  case ESP_RST_POWERON:
    return "poweron";
  case ESP_RST_EXT:
    return "ext";
  case ESP_RST_SW:
    return "sw";
  case ESP_RST_PANIC:
    return "panic";
  case ESP_RST_INT_WDT:
    return "int_wdt";
  case ESP_RST_TASK_WDT:
    return "task_wdt";
  case ESP_RST_WDT:
    return "wdt";
  case ESP_RST_DEEPSLEEP:
    return "deepsleep";
  case ESP_RST_BROWNOUT:
    return "brownout";
  case ESP_RST_SDIO:
    return "sdio";
  case ESP_RST_USB:
    return "usb";
  case ESP_RST_JTAG:
    return "jtag";
  case ESP_RST_EFUSE:
    return "efuse";
  case ESP_RST_PWR_GLITCH:
    return "pwr_glitch";
  case ESP_RST_CPU_LOCKUP:
    return "cpu_lockup";
  default:
    return "unknown";
  }
}

// Called by the heap from inside a failed allocation: on any task or ISR, on either core, and with the flash
// cache off during a flash write (esp_heap_caps.h declares it HEAP_IRAM_ATTR for that reason). So: no
// logging, no allocation, no locks, and nothing that lives in flash is touched unless the cache is on.
// The record is not locked either: two failures at once can leave a record whose checksum does not match,
// which the next boot then discards, and that is the right trade for staying out of the allocator's way.
void IRAM_ATTR on_alloc_failed(size_t size, uint32_t caps, const char *function_name) {
  switch (AllocFailRecord::pool_of(caps)) {
  case AllocFailRecord::Pool::INTERNAL:
    PanelMetrics::heap_alloc_failures[PanelMetrics::POOL_INTERNAL].add();
    break;
  case AllocFailRecord::Pool::PSRAM:
    PanelMetrics::heap_alloc_failures[PanelMetrics::POOL_PSRAM].add();
    break;
  default:
    PanelMetrics::heap_alloc_failures[PanelMetrics::POOL_OTHER].add();
    break;
  }
  PanelMetrics::heap_alloc_failure_last_size.set(size > INT32_MAX ? INT32_MAX : static_cast<int32_t>(size));

  Record &r = rtc_record;
  r.count = AllocFailRecord::valid(r) ? r.count + 1 : 1;
  r.size = AllocFailRecord::saturate(size);
  r.caps = caps;
  // The function name is a string literal in flash, and the task name is in the TCB (internal RAM) but
  // reading it calls code in flash: both only with the cache on and outside an ISR.
  const bool names_ok = spi_flash_cache_enabled() && !xPortInIsrContext();
  AllocFailRecord::copy_text(r.function, sizeof(r.function), names_ok ? function_name : nullptr);
  AllocFailRecord::copy_text(r.task, sizeof(r.task), names_ok ? pcTaskGetName(nullptr) : nullptr);
  r.uptime_ms = names_ok ? static_cast<uint32_t>(esp_timer_get_time() / 1000) : 0;
  AllocFailRecord::seal(r);
}

} // namespace

void init() {
  reset_reason = esp_reset_reason();
  previous_valid = AllocFailRecord::valid(rtc_record);
  if (previous_valid) {
    previous_record = rtc_record;
  }
  // Invalid or not, start this boot with a clean record, so a count never continues from an older boot.
  AllocFailRecord::clear(rtc_record);
  PanelMetrics::boot_after_alloc_failure.set(previous_valid ? 1 : 0);
  if (heap_caps_register_failed_alloc_callback(on_alloc_failed) != ESP_OK) {
    ESP_LOGE("AllocFailMonitor", "Could not register the failed-allocation callback.");
  }
}

const char *reset_reason_name() { return reason_name(reset_reason); }

bool previous_boot_had_failure() { return previous_valid; }

void log_boot_report() {
  ESP_LOGI("AllocFailMonitor", "Reset reason: %s.", reset_reason_name());
  if (previous_valid) {
    ESP_LOGW("AllocFailMonitor",
             "The previous boot ended after a failed heap allocation (%u in all; the last at %u ms of uptime): reset reason %s, "
             "requested %u bytes with caps 0x%x, by task \"%s\" in %s.",
             static_cast<unsigned>(previous_record.count), static_cast<unsigned>(previous_record.uptime_ms), reset_reason_name(),
             static_cast<unsigned>(previous_record.size), static_cast<unsigned>(previous_record.caps),
             previous_record.task[0] != '\0' ? previous_record.task : "?", previous_record.function[0] != '\0' ? previous_record.function : "?");
  }
}

void write_reset_reason(Metrics::TextWriter &out) {
  out.put("# HELP nspanel_reset_reason Why the panel last reset (esp_reset_reason()): poweron, sw, panic, int_wdt, task_wdt, wdt, brownout, ... "
          "Always 1; the reason is the label. Set at boot.\n# TYPE nspanel_reset_reason gauge\nnspanel_reset_reason{reason=\"");
  out.put_escaped(reset_reason_name());
  out.put("\"} 1\n");
}

#if defined(NSPM_QEMU)
void force_failure_for_test(size_t size, uint32_t caps) {
  void *p = heap_caps_malloc(size, caps);
  if (p != nullptr) {
    heap_caps_free(p);
  }
}
#endif

} // namespace AllocFailMonitor

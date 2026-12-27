#include <AllocFailMonitor.hpp>
#include <AllocFailReport.hpp>
#include <PanelMetrics.hpp>
#include <TimedEspTimer.hpp>
#include <esp_attr.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_private/cache_utils.h>
#include <esp_system.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <new>
#include <sdkconfig.h>
#if CONFIG_IDF_TARGET_ARCH_XTENSA
#include <esp_cpu_utils.h>
#include <esp_debug_helpers.h>
#include <esp_memory_utils.h>
#endif

namespace AllocFailMonitor {

namespace {

using AllocFailRecord::Record;

// Survives a reset; undefined after a cold power-on (hence the magic and the checksum).
RTC_NOINIT_ATTR Record rtc_record;

// This boot's uptime at the reporter's last tick, so the next boot can tell how long after the last failure
// this one ended. Only read along with a valid rtc_record, and init() zeroes it, so it needs no checksum.
RTC_NOINIT_ATTR uint32_t rtc_alive_ms;

// The failures the reporter has not taken yet, in internal RAM (the callback may run with the flash cache, and so
// PSRAM, off). ring_head counts failures this boot; failure n goes to ring[n % RING], and ring_seq of that slot
// is n + 1 once it is complete (0 while it is being written), so the reporter can tell a slot that was
// overwritten or torn under it. Four is enough: a burst is nearly always one call site, and what the ring
// drops is still counted.
constexpr uint32_t RING = 4;
DRAM_ATTR Record ring[RING];
DRAM_ATTR uint32_t ring_seq[RING];
DRAM_ATTR uint32_t ring_head = 0;

// The reporter's state, only touched on the esp_timer task: in PSRAM where there is some.
struct Reporter {
  AllocFailReport::Coalescer coalescer;
  char line[AllocFailReport::LINE_LEN];
  uint32_t next_seq; // The first failure not yet taken off the ring.
};
Reporter *reporter = nullptr;
esp_timer_handle_t report_timer = nullptr;
constexpr uint64_t REPORT_PERIOD_US = 5 * 1000 * 1000;
constexpr int LINES_PER_TICK = 4; // The rest wait for the next tick, so a tick stays well inside its 2 ms.

// What init() read from rtc_record before clearing it.
Record previous_record;
bool previous_valid = false;
bool previous_blamed = false; // The previous boot may have ended because of that failure.
esp_reset_reason_t reset_reason = ESP_RST_UNKNOWN;

// Whether the reset was a crash, rather than a restart the firmware asked for, a power cut or a reset from outside.
bool is_crash(esp_reset_reason_t reason) {
  switch (reason) {
  case ESP_RST_PANIC:
  case ESP_RST_INT_WDT:
  case ESP_RST_TASK_WDT:
  case ESP_RST_WDT:
  case ESP_RST_CPU_LOCKUP:
    return true;
  default:
    return false;
  }
}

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

#if CONFIG_IDF_TARGET_ARCH_XTENSA
// The return addresses of the failing allocation's call stack, innermost first. The walk starts in the
// callback (the caller of this function), which is left out, so the first is the heap's own
// heap_caps_alloc_failed. esp_backtrace_get_start() spills the register windows to the stack and is in IRAM,
// as esp_backtrace_get_next_frame() is with CONFIG_ESP_SYSTEM_IN_IRAM; the rest is inline. It only reads the
// task's (or the ISR's) own stack, so it is safe with the flash cache off.
NOINLINE_ATTR IRAM_ATTR uint32_t capture_backtrace(uint32_t *out, uint32_t capacity) {
  esp_backtrace_frame_t frame = {};
  esp_backtrace_get_start(&frame.pc, &frame.sp, &frame.next_pc);
  uint32_t depth = 0;
  if (!esp_stack_ptr_is_sane(frame.sp) || frame.next_pc == 0 || !esp_backtrace_get_next_frame(&frame)) {
    return 0;
  }
  out[depth++] = esp_cpu_process_stack_pc(frame.pc);
  while (depth < capacity && frame.next_pc != 0 && esp_backtrace_get_next_frame(&frame)) {
    out[depth++] = esp_cpu_process_stack_pc(frame.pc);
  }
  return depth;
}
#else
// RISC-V (the custom_pcb's ESP32-P4) has no frame chain to walk without CONFIG_ESP_SYSTEM_USE_FRAME_POINTER.
IRAM_ATTR uint32_t capture_backtrace(uint32_t *, uint32_t) { return 0; }
#endif

// A word-by-word copy: a struct assignment may become a call to memcpy, which is not ours to call from here.
ALLOC_FAIL_INLINE void copy_record(Record &dest, const Record &src) {
  static_assert(sizeof(Record) % sizeof(uint32_t) == 0, "Record is copied by words");
  volatile uint32_t *d = reinterpret_cast<volatile uint32_t *>(&dest);
  const volatile uint32_t *from = reinterpret_cast<const volatile uint32_t *>(&src);
  for (size_t i = 0; i < sizeof(Record) / sizeof(uint32_t); i++) {
    d[i] = from[i];
  }
}

// Called by the heap from inside a failed allocation: on any task or ISR, on either core, and with the flash
// cache off during a flash write (esp_heap_caps.h declares it HEAP_IRAM_ATTR for that reason). So: no
// logging, no allocation, no locks, and nothing that lives in flash (or PSRAM) is touched unless the cache is on.
// It writes the failure to a ring slot that the reporter logs from (report_tick), and copies it to the RTC
// record that the next boot reports. Neither is locked: a ring slot carries its own sequence number, and two
// failures at once can leave an RTC record whose checksum does not match, which the next boot discards. That
// is the right trade for staying out of the allocator's way.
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

  const uint32_t seq = __atomic_fetch_add(&ring_head, 1, __ATOMIC_RELAXED);
  const uint32_t slot = seq % RING;
  __atomic_store_n(&ring_seq[slot], 0, __ATOMIC_RELEASE);
  Record &e = ring[slot];
  e.count = seq + 1;
  e.size = AllocFailRecord::saturate(size);
  e.caps = caps;
  // The function name is a string literal in flash, and the task name is in the TCB (internal RAM) but
  // reading it calls code in flash: both only with the cache on. In an ISR the task name would be the
  // interrupted task's, so it says "ISR" (also a literal in flash) instead.
  const bool cache_on = spi_flash_cache_enabled();
  const bool in_isr = xPortInIsrContext();
  AllocFailRecord::copy_text(e.function, sizeof(e.function), cache_on ? function_name : nullptr);
  AllocFailRecord::copy_text(e.task, sizeof(e.task), !cache_on ? nullptr : in_isr ? "ISR" : pcTaskGetName(nullptr));
  e.uptime_ms = cache_on && !in_isr ? static_cast<uint32_t>(esp_timer_get_time() / 1000) : 0;
  e.depth = capture_backtrace(e.backtrace, AllocFailRecord::BACKTRACE_LEN);
  for (uint32_t i = e.depth; i < AllocFailRecord::BACKTRACE_LEN; i++) {
    e.backtrace[i] = 0;
  }
  e.magic = 0;
  e.checksum = 0;
  __atomic_store_n(&ring_seq[slot], seq + 1, __ATOMIC_RELEASE);

  Record &r = rtc_record;
  const uint32_t count = AllocFailRecord::valid(r) ? r.count + 1 : 1;
  copy_record(r, e);
  r.count = count;
  AllocFailRecord::seal(r);
}

// Every REPORT_PERIOD_US on the esp_timer task, once MQTT logging is up: take what the callback left on the
// ring and log the lines the coalescer says are due. ESP_LOGW only queues the line for mqtt_out, so this
// never waits.
void report_tick(void *) {
  Reporter &rep = *reporter;
  const uint32_t now_ms = static_cast<uint32_t>(esp_timer_get_time() / 1000);
  rtc_alive_ms = now_ms;
  const uint32_t head = __atomic_load_n(&ring_head, __ATOMIC_ACQUIRE);
  if (head - rep.next_seq > RING) {
    rep.coalescer.add_missed(head - rep.next_seq - RING);
    rep.next_seq = head - RING;
  }
  for (; rep.next_seq != head; rep.next_seq++) {
    const uint32_t slot = rep.next_seq % RING;
    Record copy;
    const uint32_t before = __atomic_load_n(&ring_seq[slot], __ATOMIC_ACQUIRE);
    copy_record(copy, ring[slot]);
    const uint32_t after = __atomic_load_n(&ring_seq[slot], __ATOMIC_ACQUIRE);
    if (before != rep.next_seq + 1 || after != before) {
      rep.coalescer.add_missed(1); // Overwritten by a newer failure, or still being written.
      continue;
    }
    rep.coalescer.add(copy, now_ms);
  }
  for (int i = 0; i < LINES_PER_TICK && rep.coalescer.next_line(rep.line, sizeof(rep.line), now_ms); i++) {
    ESP_LOGW("AllocFailMonitor", "%s Internal heap now: %u bytes free, largest block %u.", rep.line,
             static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
             static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)));
  }
}

} // namespace

void init() {
  reset_reason = esp_reset_reason();
  previous_valid = AllocFailRecord::valid(rtc_record);
  if (previous_valid) {
    previous_record = rtc_record;
    previous_blamed = AllocFailRecord::may_have_ended_boot(previous_record, is_crash(reset_reason), rtc_alive_ms);
  }
  // Invalid or not, start this boot with a clean record, so a count never continues from an older boot.
  AllocFailRecord::clear(rtc_record);
  rtc_alive_ms = 0;
  PanelMetrics::boot_after_alloc_failure.set(previous_blamed ? 1 : 0);
  if (heap_caps_register_failed_alloc_callback(on_alloc_failed) != ESP_OK) {
    ESP_LOGE("AllocFailMonitor", "Could not register the failed-allocation callback.");
  }
}

const char *reset_reason_name() { return reason_name(reset_reason); }

bool previous_boot_had_failure() { return previous_valid; }

void start_reporting() {
  if (report_timer != nullptr) {
    return;
  }
  void *memory = heap_caps_calloc(1, sizeof(Reporter), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (memory == nullptr) {
    memory = heap_caps_calloc(1, sizeof(Reporter), MALLOC_CAP_DEFAULT);
  }
  if (memory == nullptr) {
    ESP_LOGE("AllocFailMonitor", "No memory for the failed-allocation reporter.");
    return;
  }
  reporter = new (memory) Reporter();
  esp_timer_create_args_t args = {};
  args.name = "alloc_fail_report";
  if (timed_esp_timer_create<report_tick, PanelMetrics::TIMER_ALLOC_FAIL_REPORT>(args, &report_timer) != ESP_OK ||
      esp_timer_start_periodic(report_timer, REPORT_PERIOD_US) != ESP_OK) {
    ESP_LOGE("AllocFailMonitor", "Could not start the failed-allocation reporter.");
  }
}

void log_boot_report() {
  ESP_LOGI("AllocFailMonitor", "Reset reason: %s.", reset_reason_name());
  if (previous_valid) {
    char backtrace[AllocFailRecord::BACKTRACE_LEN * 11 + 8];
    // Without a crash soon after it, the failure is history (and was logged as a WARNING when it happened).
    ESP_LOG_LEVEL(previous_blamed ? ESP_LOG_WARN : ESP_LOG_INFO, "AllocFailMonitor",
             "%s (%u in all; the last at %u ms of uptime): reset reason %s, "
             "requested %u bytes with caps 0x%x, by task \"%s\" in %s. Backtrace:%s",
             previous_blamed ? "The previous boot crashed soon after a failed heap allocation"
                             : "The previous boot had failed heap allocations, but did not end because of them",
             static_cast<unsigned>(previous_record.count), static_cast<unsigned>(previous_record.uptime_ms), reset_reason_name(),
             static_cast<unsigned>(previous_record.size), static_cast<unsigned>(previous_record.caps),
             previous_record.task[0] != '\0' ? previous_record.task : "?", previous_record.function[0] != '\0' ? previous_record.function : "?",
             AllocFailReport::format_backtrace(backtrace, sizeof(backtrace), previous_record));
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

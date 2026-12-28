#pragma once
#include <cstddef>
#include <cstdint>

// The record of the last failed heap allocation, kept in RTC memory (RTC_NOINIT_ATTR) so it survives the
// reset that an out-of-memory panic causes. Plain C++ with no ESP-IDF includes, so test/host/alloc_fail_record
// can run it. See AllocFailMonitor.hpp for how it is filled and read.
//
// RTC_NOINIT memory holds garbage after a cold power-on, so a record is only trusted when its magic word and
// its checksum are right. The checksum covers every field but itself.
namespace AllocFailRecord {

// The callback that uses these runs in IRAM, possibly with the flash cache off, so they must be inlined into it.
#define ALLOC_FAIL_INLINE inline __attribute__((always_inline))

constexpr uint32_t MAGIC = 0x4e534632; // "NSF2": the layout with a backtrace (a "NSFL" record from older firmware is discarded).
constexpr size_t FUNCTION_LEN = 24;
constexpr size_t TASK_LEN = 16; // FreeRTOS' configMAX_TASK_NAME_LEN.
// Return addresses kept per failure. The first three or four are the heap's own frames (the callback's caller,
// heap_caps_malloc_default, malloc or operator new), so this leaves about eight frames of the code that asked.
constexpr size_t BACKTRACE_LEN = 12;

struct Record {
  uint32_t magic;
  uint32_t count; // Failures since the record was last cleared, so since this boot (it is cleared at boot).
  uint32_t size;  // The last failure's request, saturated at UINT32_MAX.
  uint32_t caps;
  uint32_t uptime_ms;
  char function[FUNCTION_LEN]; // The heap's function name, e.g. "heap_caps_malloc", NUL-terminated.
  char task[TASK_LEN];         // The task that asked, NUL-terminated; empty if unknown (ISR, flash cache off).
  uint32_t depth;              // How many of `backtrace` are set: 0 where there is none (RISC-V, the custom_pcb's ESP32-P4).
  uint32_t backtrace[BACKTRACE_LEN]; // PCs, innermost first; decode with addr2line or gdb against the build's firmware.elf.
  uint32_t checksum;
};

// FNV-1a over the bytes before `checksum`. A word-by-word sum would do; this is no dearer and mixes better.
ALLOC_FAIL_INLINE uint32_t checksum_of(const Record &r) {
  const uint8_t *bytes = reinterpret_cast<const uint8_t *>(&r);
  uint32_t hash = 2166136261u;
  for (size_t i = 0; i < offsetof(Record, checksum); i++) {
    hash = (hash ^ bytes[i]) * 16777619u;
  }
  return hash;
}

ALLOC_FAIL_INLINE void seal(Record &r) {
  r.magic = MAGIC;
  r.checksum = checksum_of(r);
}

ALLOC_FAIL_INLINE bool valid(const Record &r) { return r.magic == MAGIC && r.checksum == checksum_of(r); }

inline void clear(Record &r) {
  volatile uint8_t *bytes = reinterpret_cast<volatile uint8_t *>(&r);
  for (size_t i = 0; i < sizeof(Record); i++) {
    bytes[i] = 0;
  }
}

// How long before the reset a failure may be and still be blamed for it. The uptime of the reset is only known
// to the reporter's 5 s tick, so this has to be longer than that.
constexpr uint32_t BLAME_WINDOW_MS = 30000;

// Whether the failure in @param r may be why the boot it is from ended: only if that boot ended in a crash
// (@param crashed; a restart the firmware asked for, or a power cut, is not one) that came soon after.
// @param alive_ms is the last uptime noted before the reset, 0 if none was. A failure with no uptime (in an
// ISR, or with the flash cache off) cannot be ruled out, so a crash is blamed on it.
inline bool may_have_ended_boot(const Record &r, bool crashed, uint32_t alive_ms) {
  if (!crashed) {
    return false;
  }
  // Signed: the failure may be later than the last tick, and uptime in ms wraps after 49 days.
  return r.uptime_ms == 0 || static_cast<int32_t>(alive_ms - r.uptime_ms) <= static_cast<int32_t>(BLAME_WINDOW_MS);
}

// Copy at most `capacity - 1` characters of `src` and always terminate. Header-only and loop-based so that it
// can be used from IRAM code (no libc call).
ALLOC_FAIL_INLINE void copy_text(char *dest, size_t capacity, const char *src) {
  size_t i = 0;
  if (src != nullptr) {
    for (; i + 1 < capacity && src[i] != '\0'; i++) {
      dest[i] = src[i];
    }
  }
  for (; i < capacity; i++) {
    dest[i] = '\0';
  }
}

ALLOC_FAIL_INLINE uint32_t saturate(size_t value) { return value > UINT32_MAX ? UINT32_MAX : static_cast<uint32_t>(value); }

// Identifies where a failure came from (task context only: not for the callback), so that repeats of one call site can be counted instead of logged:
// the request (size and caps), the task and the backtrace. Not the count, uptime or checksum.
inline uint32_t site_of(const Record &r) {
  uint32_t hash = 2166136261u;
  auto mix = [&hash](const void *data, size_t len) {
    const uint8_t *bytes = static_cast<const uint8_t *>(data);
    for (size_t i = 0; i < len; i++) {
      hash = (hash ^ bytes[i]) * 16777619u;
    }
  };
  mix(&r.size, sizeof(r.size));
  mix(&r.caps, sizeof(r.caps));
  mix(r.task, sizeof(r.task));
  const uint32_t depth = r.depth < BACKTRACE_LEN ? r.depth : BACKTRACE_LEN;
  mix(r.backtrace, depth * sizeof(r.backtrace[0]));
  return hash;
}

// The pool a request was for, as the `pool` label of nspanel_heap_alloc_failures_total.
enum class Pool : uint8_t { INTERNAL, PSRAM, OTHER };

// MALLOC_CAP_SPIRAM, _INTERNAL, _DMA, _8BIT and _DEFAULT by value (esp_heap_caps.h / multi_heap): the host test cannot include it.
constexpr uint32_t CAP_SPIRAM = 1u << 10;
constexpr uint32_t CAP_INTERNAL = 1u << 11;
constexpr uint32_t CAP_8BIT = 1u << 2;
constexpr uint32_t CAP_DMA = 1u << 3;
constexpr uint32_t CAP_DEFAULT = 1u << 12;

// SPIRAM -> psram; INTERNAL, DMA, 8BIT or DEFAULT (the default heap, which is internal) -> internal;
// anything else (e.g. executable memory alone) -> other.
ALLOC_FAIL_INLINE Pool pool_of(uint32_t caps) {
  if (caps & CAP_SPIRAM) {
    return Pool::PSRAM;
  }
  if (caps & (CAP_INTERNAL | CAP_DMA | CAP_DEFAULT | CAP_8BIT)) {
    return Pool::INTERNAL;
  }
  return Pool::OTHER;
}

} // namespace AllocFailRecord

#pragma once
// The screen recorder's logic that needs no ESP-IDF (lib/ScreenRecorder): the /screencast query, the
// multipart framing of a stream, the frame-rate gate, the output slots' bookkeeping, the touch ring and the
// statistics window. Plain C++, so test/host/screen_recorder/build.sh can run it.
//
// Not gated on the board: the host test compiles it. Only ScreenRecorder.cpp/.hpp are custom_pcb only.
#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace ScreenRecorderPure {

constexpr const char *BOUNDARY = "nspmframe";
constexpr int DEFAULT_FPS = 15, MIN_FPS = 1, MAX_FPS = 30;
constexpr int DEFAULT_QUALITY = 85, MIN_QUALITY = 1, MAX_QUALITY = 100;

// ---- The request's query: ?fps=15&q=85&touches=1 ----

struct Params {
  int fps = DEFAULT_FPS;
  int quality = DEFAULT_QUALITY;
  bool touches = true;
};

// The value of `key` in a query string ("a=1&b=2", no leading '?'): its text copied to `value`. False if
// absent or too long. An empty value is present.
inline bool query_value(const char *query, const char *key, char *value, size_t value_size) {
  if (query == nullptr || key == nullptr || value_size == 0) {
    return false;
  }
  const size_t key_length = strlen(key);
  const char *p = query;
  while (*p != '\0') {
    const char *end = p;
    while (*end != '\0' && *end != '&') {
      end++;
    }
    if (static_cast<size_t>(end - p) > key_length && strncmp(p, key, key_length) == 0 && p[key_length] == '=') {
      const char *v = p + key_length + 1;
      const size_t length = static_cast<size_t>(end - v);
      if (length >= value_size) {
        return false;
      }
      memcpy(value, v, length);
      value[length] = '\0';
      return true;
    }
    p = *end == '&' ? end + 1 : end;
  }
  return false;
}

// A whole decimal number clamped to [lo, hi]. `fallback` (not clamped) when `text` is not one.
inline int clamped_int(const char *text, int lo, int hi, int fallback) {
  if (text == nullptr || *text == '\0') {
    return fallback;
  }
  char *end = nullptr;
  long v = strtol(text, &end, 10);
  if (end == text || *end != '\0') {
    return fallback;
  }
  return v < lo ? lo : v > hi ? hi : static_cast<int>(v);
}

// Anything unreadable keeps its default: a typo in a query should not refuse the stream.
inline Params parse_query(const char *query) {
  Params p;
  char value[16];
  if (query_value(query, "fps", value, sizeof(value))) {
    p.fps = clamped_int(value, MIN_FPS, MAX_FPS, DEFAULT_FPS);
  }
  if (query_value(query, "q", value, sizeof(value))) {
    p.quality = clamped_int(value, MIN_QUALITY, MAX_QUALITY, DEFAULT_QUALITY);
  }
  if (query_value(query, "touches", value, sizeof(value))) {
    p.touches = strcmp(value, "0") != 0 && strcmp(value, "false") != 0;
  }
  return p;
}

// ---- The frame-rate gate ----

// Frames that arrive too soon after the last encoded one wait for the interval to pass, and the newest one
// then goes: an idle screen's last frame is never lost. The recorder's task sleeps in ticks (10 ms at 100 Hz),
// so a remaining time under half a tick counts as due.
class FpsGate {
public:
  static constexpr int64_t TOLERANCE_US = 5000;

  void set_fps(int fps) { _interval_us = 1000000 / std::clamp(fps, MIN_FPS, MAX_FPS); }
  void reset() { _has_last = false; }
  int64_t interval_us() const { return _interval_us; }

  // 0 if a frame may be encoded at `now_us`, else the microseconds to wait.
  int64_t delay_us(int64_t now_us) const {
    if (!_has_last) {
      return 0;
    }
    const int64_t remaining = _last_us + _interval_us - now_us;
    return remaining <= TOLERANCE_US ? 0 : remaining;
  }
  void mark(int64_t now_us) {
    _last_us = now_us;
    _has_last = true;
  }

private:
  int64_t _interval_us = 1000000 / DEFAULT_FPS;
  int64_t _last_us = 0;
  bool _has_last = false;
};

// Ticks to sleep for `delay_us`: at least 1, rounded to the nearest, `tick_us` per tick.
inline uint32_t delay_ticks(int64_t delay_us, uint32_t tick_us) {
  const int64_t ticks = (delay_us + tick_us / 2) / tick_us;
  return ticks < 1 ? 1 : static_cast<uint32_t>(ticks);
}

// ---- Output slots ----

enum class SlotState : uint8_t { FREE,
                                 ENCODING,
                                 READY,
                                 SENDING };
struct SlotInfo {
  SlotState state = SlotState::FREE;
  uint32_t seq = 0; // READY: the frame's sequence number
};

// The slot the encoder writes next: a free one, else the oldest READY one (a client that lags loses its
// oldest frame). -1 if there is none, which the single sender and single encoder make impossible with 3.
template <size_t N>
int slot_for_encoding(const std::array<SlotInfo, N> &slots) {
  int oldest = -1;
  for (size_t i = 0; i < N; i++) {
    if (slots[i].state == SlotState::FREE) {
      return static_cast<int>(i);
    }
    if (slots[i].state == SlotState::READY && (oldest < 0 || slots[i].seq < slots[oldest].seq)) {
      oldest = static_cast<int>(i);
    }
  }
  return oldest;
}

// The READY slot to send: the newest. -1 if none.
template <size_t N>
int slot_for_sending(const std::array<SlotInfo, N> &slots) {
  int newest = -1;
  for (size_t i = 0; i < N; i++) {
    if (slots[i].state == SlotState::READY && (newest < 0 || slots[i].seq > slots[newest].seq)) {
      newest = static_cast<int>(i);
    }
  }
  return newest;
}

// Frames shown between the last one taken and this one (both sequence numbers), which nobody encoded.
inline uint32_t skipped_between(uint32_t last_taken_seq, uint32_t seq) { return seq > last_taken_seq + 1 ? seq - last_taken_seq - 1 : 0; }

// ---- Multipart framing ----

// One JPEG part, header only (the JPEG follows, then "\r\n", which the sender appends to it). Returns the
// length written, or 0 if `capacity` is too small.
inline size_t format_frame_header(char *buffer, size_t capacity, size_t jpeg_bytes, int64_t t_us, uint32_t seq, uint32_t dropped) {
  int n = snprintf(buffer, capacity,
                   "--%s\r\n"
                   "Content-Type: image/jpeg\r\n"
                   "Content-Length: %zu\r\n"
                   "X-Timestamp-Us: %lld\r\n"
                   "X-Seq: %lu\r\n"
                   "X-Dropped: %lu\r\n\r\n",
                   BOUNDARY, jpeg_bytes, static_cast<long long>(t_us), static_cast<unsigned long>(seq), static_cast<unsigned long>(dropped));
  return n > 0 && static_cast<size_t>(n) < capacity ? static_cast<size_t>(n) : 0;
}

// One touch event as a whole part (header, JSON body, CRLF): {"t_us":123,"down":true,"x":10,"y":20}.
// Returns the length written, or 0 if `capacity` is too small.
inline size_t format_touch_part(char *buffer, size_t capacity, int64_t t_us, bool down, uint16_t x, uint16_t y) {
  char body[96];
  int body_length = snprintf(body, sizeof(body), "{\"t_us\":%lld,\"down\":%s,\"x\":%u,\"y\":%u}", static_cast<long long>(t_us), down ? "true" : "false",
                             static_cast<unsigned>(x), static_cast<unsigned>(y));
  if (body_length <= 0 || static_cast<size_t>(body_length) >= sizeof(body)) {
    return 0;
  }
  int n = snprintf(buffer, capacity,
                   "--%s\r\n"
                   "Content-Type: application/json\r\n"
                   "Content-Length: %d\r\n\r\n"
                   "%s\r\n",
                   BOUNDARY, body_length, body);
  return n > 0 && static_cast<size_t>(n) < capacity ? static_cast<size_t>(n) : 0;
}

// ---- The touch ring ----

struct TouchEvent {
  int64_t t_us;
  uint16_t x, y;
  bool down;
};

// Any number of producers (the touch task, and whichever task runs an lvgl_tap), one consumer (the streamer).
// Lock-free, and a bounded sequence-numbered ring (after Vyukov): a producer claims a slot with a CAS on the
// head and publishes it by setting the slot's sequence, so the consumer never sees a half-written event and no
// producer ever waits for another (a producer preempted mid-write only delays that one event). A full ring
// drops the new event (counted), so a producer never waits for the consumer either.
template <typename T, size_t N>
class MpscRing {
  static_assert((N & (N - 1)) == 0, "N must be a power of two");

public:
  MpscRing() {
    for (size_t i = 0; i < N; i++) {
      _cells[i].seq.store(i, std::memory_order_relaxed);
    }
  }
  bool push(const T &value) {
    size_t pos = _head.load(std::memory_order_relaxed);
    for (;;) {
      Cell &cell = _cells[pos & (N - 1)];
      const intptr_t diff = static_cast<intptr_t>(cell.seq.load(std::memory_order_acquire)) - static_cast<intptr_t>(pos);
      if (diff == 0) {
        if (_head.compare_exchange_weak(pos, pos + 1, std::memory_order_relaxed)) {
          cell.value = value;
          cell.seq.store(pos + 1, std::memory_order_release);
          return true;
        }
        // pos was reloaded by the failed CAS; try again
      } else if (diff < 0) {
        _dropped.fetch_add(1, std::memory_order_relaxed);
        return false; // The consumer has not freed this slot yet: full
      } else {
        pos = _head.load(std::memory_order_relaxed);
      }
    }
  }
  // Consumer only.
  bool pop(T *value) {
    Cell &cell = _cells[_tail & (N - 1)];
    if (cell.seq.load(std::memory_order_acquire) != _tail + 1) {
      return false; // Empty, or the producer has claimed the slot and not finished writing it
    }
    *value = cell.value;
    cell.seq.store(_tail + N, std::memory_order_release);
    _tail++;
    return true;
  }
  // Consumer only: forget everything queued.
  void clear() {
    T ignored;
    while (pop(&ignored)) {
    }
  }
  uint32_t dropped() const { return _dropped.load(std::memory_order_relaxed); }

private:
  struct Cell {
    std::atomic<size_t> seq;
    T value;
  };
  Cell _cells[N];
  std::atomic<size_t> _head{0};
  size_t _tail = 0; // Consumer only
  std::atomic<uint32_t> _dropped{0};
};

// ---- The periodic log's statistics window ----

class StatsWindow {
public:
  static constexpr size_t MAX_SAMPLES = 256;

  void add_encode_us(uint32_t us) {
    if (_n < MAX_SAMPLES) {
      _samples[_n++] = us;
    }
    _encode_max_us = std::max(_encode_max_us, us);
  }
  void add_swap_wait_us(uint32_t us) { _swap_wait_max_us = std::max(_swap_wait_max_us, us); }

  uint32_t encoded = 0, skipped = 0, torn = 0, dropped = 0, failed = 0, sent = 0, send_stalls = 0;
  uint64_t bytes = 0;

  uint32_t encode_max_us() const { return _encode_max_us; }
  uint32_t swap_wait_max_us() const { return _swap_wait_max_us; }
  // The median of the encode times kept (the lower one of the middle two); 0 with none.
  uint32_t encode_p50_us() const {
    if (_n == 0) {
      return 0;
    }
    uint32_t copy[MAX_SAMPLES];
    memcpy(copy, _samples, _n * sizeof(uint32_t));
    std::nth_element(copy, copy + (_n - 1) / 2, copy + _n);
    return copy[(_n - 1) / 2];
  }

private:
  uint32_t _samples[MAX_SAMPLES] = {};
  size_t _n = 0;
  uint32_t _encode_max_us = 0, _swap_wait_max_us = 0;
};

} // namespace ScreenRecorderPure

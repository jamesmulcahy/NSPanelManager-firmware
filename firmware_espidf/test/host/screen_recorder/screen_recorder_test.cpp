// The screen recorder's pure parts (lib/ScreenRecorder/ScreenRecorderPure.hpp). Plain C++:
// test/host/screen_recorder/build.sh compiles and runs it.

#include "ScreenRecorderPure.hpp"

#include <cstdio>
#include <string>
#include <thread>

using namespace ScreenRecorderPure;

static int failures = 0;

#define CHECK(cond)                                                        \
  do {                                                                     \
    if (!(cond)) {                                                         \
      std::printf("%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
      failures++;                                                          \
    }                                                                      \
  } while (0)

static void query() {
  Params p = parse_query(nullptr);
  CHECK(p.fps == 15 && p.quality == 85 && p.touches);
  p = parse_query("");
  CHECK(p.fps == 15 && p.quality == 85 && p.touches);
  p = parse_query("fps=30&q=60&touches=0");
  CHECK(p.fps == 30 && p.quality == 60 && !p.touches);
  p = parse_query("touches=1&fps=5");
  CHECK(p.fps == 5 && p.quality == 85 && p.touches);
  p = parse_query("fps=100&q=0");
  CHECK(p.fps == MAX_FPS && p.quality == MIN_QUALITY);
  p = parse_query("fps=0&q=500");
  CHECK(p.fps == MIN_FPS && p.quality == MAX_QUALITY);
  p = parse_query("fps=abc&q=&touches=false");
  CHECK(p.fps == 15 && p.quality == 85 && !p.touches);
  p = parse_query("fps=12x");
  CHECK(p.fps == 15);
  p = parse_query("xfps=30&fpss=30&fps");
  CHECK(p.fps == 15); // No key matches whole
  p = parse_query("q=70&q=90");
  CHECK(p.quality == 70); // The first one
  p = parse_query("fps=-5");
  CHECK(p.fps == MIN_FPS);

  char value[4];
  CHECK(query_value("a=1&b=2", "b", value, sizeof(value)) && std::string(value) == "2");
  CHECK(!query_value("a=12345", "a", value, sizeof(value))); // Too long for the buffer
  CHECK(query_value("a=&b=2", "a", value, sizeof(value)) && std::string(value).empty());
}

static void gate() {
  FpsGate g;
  g.set_fps(15);
  CHECK(g.interval_us() == 66666);
  CHECK(g.delay_us(0) == 0); // The first frame goes at once
  g.mark(1000000);
  CHECK(g.delay_us(1000000) == 66666);
  CHECK(g.delay_us(1030000) == 36666);
  CHECK(g.delay_us(1062000) == 0);   // Within half a tick of due
  CHECK(g.delay_us(1066666) == 0);
  CHECK(g.delay_us(5000000) == 0);   // Idle for long: due
  g.reset();
  CHECK(g.delay_us(1000001) == 0);
  g.set_fps(1000);
  CHECK(g.interval_us() == 1000000 / MAX_FPS);
  g.set_fps(0);
  CHECK(g.interval_us() == 1000000 / MIN_FPS);

  CHECK(delay_ticks(66666, 10000) == 7);
  CHECK(delay_ticks(36666, 10000) == 4);
  CHECK(delay_ticks(6000, 10000) == 1);
  CHECK(delay_ticks(100, 10000) == 1);

  // Simulate the recorder at 15 fps over a 60 fps screen on a 10 ms tick: the rate lands near 15.
  FpsGate rate;
  rate.set_fps(15);
  int64_t now = 0;
  int encoded = 0;
  while (now < 10000000) {
    int64_t wait = rate.delay_us(now);
    if (wait > 0) {
      now += delay_ticks(wait, 10000) * 10000;
      continue;
    }
    rate.mark(now);
    encoded++;
    now += 7000; // An encode
  }
  CHECK(encoded >= 140 && encoded <= 155);
}

static void slots() {
  std::array<SlotInfo, 3> s;
  CHECK(slot_for_encoding(s) == 0);
  CHECK(slot_for_sending(s) == -1);
  s[0] = {SlotState::SENDING, 0};
  s[1] = {SlotState::READY, 5};
  CHECK(slot_for_encoding(s) == 2); // The free one
  s[2] = {SlotState::READY, 7};
  CHECK(slot_for_encoding(s) == 1); // None free: the oldest READY
  CHECK(slot_for_sending(s) == 2);  // The newest
  s[1].seq = 9;
  CHECK(slot_for_encoding(s) == 2);
  CHECK(slot_for_sending(s) == 1);
  s[1].state = SlotState::SENDING;
  s[2].state = SlotState::ENCODING;
  CHECK(slot_for_encoding(s) == -1);
  CHECK(slot_for_sending(s) == -1);

  CHECK(skipped_between(0, 1) == 0);
  CHECK(skipped_between(3, 4) == 0);
  CHECK(skipped_between(3, 9) == 5);
  CHECK(skipped_between(9, 9) == 0);
}

static void framing() {
  char buffer[256];
  size_t n = format_frame_header(buffer, sizeof(buffer), 40960, 1234567, 42, 3);
  CHECK(n > 0);
  CHECK(std::string(buffer, n) ==
        "--nspmframe\r\nContent-Type: image/jpeg\r\nContent-Length: 40960\r\nX-Timestamp-Us: 1234567\r\nX-Seq: 42\r\nX-Dropped: 3\r\n\r\n");
  CHECK(format_frame_header(buffer, 20, 1, 2, 3, 4) == 0); // Too small
  n = format_frame_header(buffer, sizeof(buffer), 1, 9000000000000LL, 4000000000u, 4000000000u);
  CHECK(n > 0 && std::string(buffer, n).find("X-Timestamp-Us: 9000000000000\r\n") != std::string::npos);
  CHECK(std::string(buffer, n).find("X-Seq: 4000000000\r\n") != std::string::npos);

  n = format_touch_part(buffer, sizeof(buffer), 5000, true, 10, 700);
  const std::string body = "{\"t_us\":5000,\"down\":true,\"x\":10,\"y\":700}";
  CHECK(std::string(buffer, n) == "--nspmframe\r\nContent-Type: application/json\r\nContent-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body + "\r\n");
  n = format_touch_part(buffer, sizeof(buffer), 0, false, 0, 0);
  CHECK(std::string(buffer, n).find("\"down\":false") != std::string::npos);
  CHECK(format_touch_part(buffer, 30, 5000, true, 10, 700) == 0);
}

static void ring() {
  MpscRing<TouchEvent, 4> r;
  TouchEvent e{};
  CHECK(!r.pop(&e));
  for (int i = 0; i < 4; i++) {
    CHECK(r.push({i, (uint16_t)i, (uint16_t)(i * 2), i % 2 == 0}));
  }
  CHECK(!r.push({99, 0, 0, true})); // Full: the new one is dropped
  CHECK(r.dropped() == 1);
  for (int i = 0; i < 4; i++) {
    CHECK(r.pop(&e) && e.t_us == i && e.x == i && e.y == i * 2 && e.down == (i % 2 == 0));
  }
  CHECK(!r.pop(&e));
  CHECK(r.push({7, 1, 2, true}));
  r.clear();
  CHECK(!r.pop(&e));
  CHECK(r.push({8, 1, 2, true}) && r.pop(&e) && e.t_us == 8);

  // A producer and a consumer on two threads: every event arrives once, in order.
  static MpscRing<TouchEvent, 64> big;
  const int total = 200000;
  std::thread producer([&] {
    for (int i = 0; i < total;) {
      if (big.push({i, 0, 0, false})) {
        i++;
      }
    }
  });
  int next = 0;
  bool ordered = true;
  while (next < total) {
    TouchEvent got;
    if (big.pop(&got)) {
      ordered = ordered && got.t_us == next;
      next++;
    }
  }
  producer.join();
  CHECK(ordered);

  // Two producers (the touch task and an lvgl_tap) and a consumer: nothing is lost or duplicated, and each
  // producer's own events stay in order. x carries the producer, t_us its sequence number.
  static MpscRing<TouchEvent, 64> multi;
  const int each = 100000;
  auto produce = [&](uint16_t who) {
    for (int i = 0; i < each;) {
      if (multi.push({i, who, 0, false})) {
        i++;
      }
    }
  };
  std::thread p0(produce, 0), p1(produce, 1);
  int seen[2] = {0, 0};
  bool in_order = true;
  while (seen[0] < each || seen[1] < each) {
    TouchEvent got;
    if (multi.pop(&got)) {
      in_order = in_order && got.x < 2 && got.t_us == seen[got.x];
      seen[got.x & 1]++;
    }
  }
  p0.join();
  p1.join();
  TouchEvent extra;
  CHECK(in_order);
  CHECK(!multi.pop(&extra));
}

static void stats() {
  StatsWindow w;
  CHECK(w.encode_p50_us() == 0 && w.encode_max_us() == 0);
  for (uint32_t us : {9000u, 6000u, 7000u, 30000u, 6500u}) {
    w.add_encode_us(us);
  }
  CHECK(w.encode_p50_us() == 7000);
  CHECK(w.encode_max_us() == 30000);
  w.add_encode_us(8000);
  CHECK(w.encode_p50_us() == 7000); // Six samples: the lower of the middle two
  w.add_swap_wait_us(300);
  w.add_swap_wait_us(12000);
  w.add_swap_wait_us(50);
  CHECK(w.swap_wait_max_us() == 12000);
  for (size_t i = 0; i < 1000; i++) { // More than it keeps: no overflow, max still tracked
    w.add_encode_us(1000);
  }
  CHECK(w.encode_max_us() == 30000);
}

int main() {
  query();
  gate();
  slots();
  framing();
  ring();
  stats();
  if (failures != 0) {
    std::printf("%d check(s) failed\n", failures);
    return 1;
  }
  std::printf("screen_recorder: all checks passed\n");
  return 0;
}

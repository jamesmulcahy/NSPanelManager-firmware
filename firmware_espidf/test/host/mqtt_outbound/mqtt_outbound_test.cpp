// Tests for mqtt::Outbound (publish_async's core) with a fake clock, allocator and queue.
#include "MqttOutbound.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <set>
#include <string>
#include <vector>

using namespace mqtt;

static int failures = 0;
#define CHECK(cond)                                                         \
  do {                                                                      \
    if (!(cond)) {                                                          \
      printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                \
      failures++;                                                           \
    }                                                                       \
  } while (0)

struct Fake {
  int64_t now = 1000000;
  bool connected = true;
  size_t capacity = 16;
  bool fail_primary = false;
  bool fail_fallback = false;
  int primary_allocs = 0, fallback_allocs = 0, frees = 0, wakes = 0;
  std::set<void *> live;
  std::deque<OutboundMessage *> queue;
  std::vector<std::pair<DropReason, std::string>> drops;
};
static Fake f;

static void *track(size_t size) {
  void *p = malloc(size);
  f.live.insert(p);
  return p;
}
static Outbound make() {
  OutboundHooks h;
  h.now_us = [] { return f.now; };
  h.alloc = [](size_t s) -> void * { if (f.fail_primary) return nullptr; f.primary_allocs++; return track(s); };
  h.alloc_fallback = [](size_t s) -> void * { if (f.fail_fallback) return nullptr; f.fallback_allocs++; return track(s); };
  h.free = [](void *p) { f.frees++; f.live.erase(p); free(p); };
  h.connected = [] { return f.connected; };
  h.queue_send = [](OutboundMessage *m) { if (f.queue.size() >= f.capacity) return false; f.queue.push_back(m); return true; };
  h.queue_receive = []() -> OutboundMessage * { if (f.queue.empty()) return nullptr; auto *m = f.queue.front(); f.queue.pop_front(); return m; };
  h.queue_depth = [] { return f.queue.size(); };
  h.wake = [] { f.wakes++; };
  h.on_drop = [](DropReason r, std::string_view t) { f.drops.emplace_back(r, std::string(t)); };
  return Outbound(h);
}
static void reset() {
  CHECK(f.live.empty()); // Every test must end with nothing allocated.
  for (void *p : f.live) free(p);
  f = Fake();
}
static uint32_t dropped(const Outbound &o, DropReason r) { return o.stats().dropped[static_cast<size_t>(r)]; }

static void test_round_trip() {
  Outbound o = make();
  const uint8_t bin[] = {0, 1, 0xff, 0, 7};
  CHECK(o.publish_async("a/b/c", bin, sizeof(bin), true, 1, 0));
  CHECK(f.wakes == 1);
  OutboundMessage *m = o.next();
  CHECK(m != nullptr);
  CHECK(std::string(m->topic()) == "a/b/c");
  CHECK(m->topic_len == 5);
  CHECK(m->payload_len == sizeof(bin));
  CHECK(memcmp(m->payload(), bin, sizeof(bin)) == 0);
  CHECK(m->payload()[sizeof(bin)] == 0);
  CHECK(m->retain);
  CHECK(m->qos == 1);
  f.now += 2500;
  CHECK(o.finish(m) == 2500);
  CHECK(o.next() == nullptr);
  CHECK(f.primary_allocs == 1 && f.fallback_allocs == 0 && f.frees == 1);
  reset();
}

static void test_empty_payload() {
  Outbound o = make();
  CHECK(o.publish_async("t", nullptr, 0, false, 0, 0));
  OutboundMessage *m = o.next();
  CHECK(m && m->payload_len == 0);
  CHECK(m->payload()[0] == 0); // esp-mqtt's strlen on a length 0 payload sees nothing.
  CHECK(!m->retain && m->qos == 0);
  o.finish(m);
  reset();
}

static void test_deadline() {
  Outbound o = make();
  // 0 never expires.
  CHECK(o.publish_async("t", "x", 1, false, 0, 0));
  f.now += 3600LL * 1000000;
  OutboundMessage *m = o.next();
  CHECK(m != nullptr);
  o.finish(m);
  // Exactly at the deadline still goes out, one microsecond over is stale.
  CHECK(o.publish_async("t", "x", 1, false, 0, 2000));
  f.now += 2000 * 1000;
  m = o.next();
  CHECK(m != nullptr);
  o.finish(m);
  CHECK(o.publish_async("late", "x", 1, false, 0, 2000));
  f.now += 2000 * 1000 + 1;
  CHECK(o.next() == nullptr);
  CHECK(dropped(o, DropReason::STALE) == 1);
  CHECK(f.drops.size() == 1 && f.drops[0].first == DropReason::STALE && f.drops[0].second == "late");
  reset();
}

static void test_stale_skipped_for_next() {
  Outbound o = make();
  CHECK(o.publish_async("old", "x", 1, false, 0, 100));
  f.now += 50000;
  CHECK(o.publish_async("new", "y", 1, false, 0, 100));
  f.now += 60000; // old is 110 ms old, new 60 ms.
  OutboundMessage *m = o.next();
  CHECK(m && std::string(m->topic()) == "new");
  o.finish(m);
  CHECK(dropped(o, DropReason::STALE) == 1);
  reset();
}

static void test_full() {
  Outbound o = make();
  f.capacity = 2;
  CHECK(o.publish_async("a", "x", 1, false, 0, 0));
  CHECK(o.publish_async("b", "x", 1, false, 0, 0));
  CHECK(!o.publish_async("c", "x", 1, false, 0, 0));
  CHECK(dropped(o, DropReason::FULL) == 1);
  CHECK(f.live.size() == 2); // The refused copy was freed.
  CHECK(o.stats().high_water == 2);
  while (OutboundMessage *m = o.next()) o.finish(m);
  reset();
}

static void test_disconnected() {
  Outbound o = make();
  f.connected = false;
  CHECK(!o.publish_async("a", "x", 1, false, 0, 0));
  CHECK(dropped(o, DropReason::DISCONNECTED) == 1);
  CHECK(f.primary_allocs == 0 && f.queue.empty());
  // Queued while up, down by the time it is sent.
  f.connected = true;
  CHECK(o.publish_async("b", "x", 1, false, 0, 0));
  f.connected = false;
  CHECK(o.next() == nullptr);
  CHECK(dropped(o, DropReason::DISCONNECTED) == 2);
  reset();
}

static void test_nomem_and_fallback() {
  Outbound o = make();
  f.fail_primary = true;
  CHECK(o.publish_async("a", "x", 1, false, 0, 0));
  CHECK(f.fallback_allocs == 1);
  OutboundMessage *m = o.next();
  CHECK(m && std::string(m->topic()) == "a");
  o.finish(m);
  f.fail_fallback = true;
  CHECK(!o.publish_async("b", "x", 1, false, 0, 0));
  CHECK(dropped(o, DropReason::NOMEM) == 1);
  CHECK(f.queue.empty());
  reset();
}

static void test_balance() {
  Outbound o = make();
  f.capacity = 4;
  for (int i = 0; i < 20; i++) {
    o.publish_async("t", "payload", 7, false, 0, i % 2 ? 10 : 0);
    if (i % 5 == 4) {
      f.now += 20000;
      while (OutboundMessage *m = o.next()) o.finish(m);
    }
  }
  while (OutboundMessage *m = o.next()) o.finish(m);
  CHECK(f.live.empty());
  CHECK(f.primary_allocs == f.frees);
  reset();
}

int main() {
  test_round_trip();
  test_empty_payload();
  test_deadline();
  test_stale_skipped_for_next();
  test_full();
  test_disconnected();
  test_nomem_and_fallback();
  test_balance();
  if (failures) {
    printf("%d failure(s)\n", failures);
    return 1;
  }
  printf("mqtt_outbound: all tests passed\n");
  return 0;
}

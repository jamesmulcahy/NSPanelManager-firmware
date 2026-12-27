// When to leave an access point and for which one (lib/WiFiManager/WifiApPolicy.hpp). Plain C++:
// test/host/wifi_ap_policy/build.sh.

#include "WifiApPolicy.hpp"

#include <cstdio>
#include <vector>

using namespace WifiApPolicy;

static int failures = 0;

static void expect(const char *what, bool ok) {
  if (!ok) {
    std::printf("FAIL: %s\n", what);
    failures++;
  }
}

static constexpr int64_t TICK = 10 * 1000;
static constexpr int64_t MINUTE = 60 * 1000;
static const Bssid A = {1}, B = {2}, C = {3}, D = {4}, E = {5};

static constexpr StallWatch::State ONLINE = {true, true, true};
static constexpr StallWatch::State NO_BROKER = {true, true, false};
static constexpr StallWatch::State NO_LEASE = {true, false, false};
static constexpr StallWatch::State NO_WIFI = {false, false, false};

// Ticks until the watch asks for a check; returns how long that took, or -1 if not within limit_ms.
static int64_t run(StallWatch &watch, int64_t &now, const StallWatch::State &state, int64_t limit_ms) {
  int64_t start = now;
  while (now - start <= limit_ms) {
    if (watch.tick(now, state)) return now - start;
    now += TICK;
  }
  return -1;
}

static const Candidate *pick(const std::vector<Candidate> &seen, const Bssid &current, const AvoidList &avoid, int64_t now) {
  return pick_replacement(seen.data(), seen.size(), current, avoid, now);
}

static void test_stall_watch() {
  {
    StallWatch watch;
    int64_t now = 0;
    expect("online: never suspicious", run(watch, now, ONLINE, 24 * 60 * MINUTE) == -1);
    expect("broker gone: suspicious after 3 min", run(watch, now, NO_BROKER, 60 * MINUTE) == 3 * MINUTE);
    expect("stays due until handled", watch.tick(now, NO_BROKER));
    watch.ap_is_fine(now);
    expect("gateway fine: asked again after 3 min", run(watch, now, NO_BROKER, 60 * MINUTE) == 3 * MINUTE);
  }
  {
    StallWatch watch;
    int64_t now = 0;
    watch.tick(now, NO_BROKER);
    now += 2 * MINUTE;
    watch.tick(now, ONLINE);
    expect("a short broker outage leaves nothing behind", run(watch, now, NO_BROKER, 60 * MINUTE) == 3 * MINUTE);
  }
  {
    // The whole network down: every AP fails, so the panel must not hop between them for ever.
    StallWatch watch;
    int64_t now = 0;
    std::vector<int64_t> waits;
    for (int i = 0; i < 7; i++) {
      waits.push_back(run(watch, now, NO_BROKER, 60 * MINUTE) / MINUTE);
      watch.ap_changed(now);
    }
    expect("waits double up to 30 min", waits == std::vector<int64_t>({3, 6, 12, 24, 30, 30, 30}));
    for (int i = 0; i < 100; i++) watch.ap_changed(now);
    expect("no overflow after many changes", run(watch, now, NO_BROKER, 60 * MINUTE) == 30 * MINUTE);
    watch.tick(now, ONLINE);
    expect("back online resets the wait", run(watch, now, NO_BROKER, 60 * MINUTE) == 3 * MINUTE);
  }
  {
    StallWatch watch;
    int64_t now = 0;
    expect("boot onto a stalled AP: due before the 60 s setup AP", run(watch, now, NO_LEASE, 60 * MINUTE) == 30 * 1000);
    watch.ap_changed(now);
    expect("no lease again: longer", run(watch, now, NO_LEASE, 60 * MINUTE) == 60 * 1000);
  }
  {
    StallWatch watch;
    int64_t now = 0;
    expect("not joined: nothing to leave", run(watch, now, NO_WIFI, 60 * MINUTE) == -1);
    expect("joined after a long time without Wi-Fi: DHCP gets its 30 s", run(watch, now, NO_LEASE, 60 * MINUTE) == 30 * 1000);
  }
  {
    // A stalled AP that also drops the panel now and then.
    StallWatch watch;
    int64_t now = 0;
    bool due = false;
    for (; now < 3 * MINUTE + TICK && !due; now += TICK) {
      due = watch.tick(now, (now / TICK) % 6 == 5 ? NO_WIFI : NO_BROKER);
    }
    expect("rejoining the same AP does not restart the wait", due);
  }
}

static void test_avoid_list() {
  AvoidList avoid;
  expect("starts empty", !avoid.contains(A, 0) && !avoid.contains(Bssid{}, 0));
  avoid.add(A, 0);
  expect("avoided", avoid.contains(A, AvoidList::AVOID_MS - 1) && !avoid.contains(B, 0));
  expect("expires", !avoid.contains(A, AvoidList::AVOID_MS));
  avoid.add(B, 1);
  avoid.add(C, 2);
  avoid.add(D, 3);
  avoid.add(A, 4); // Renewed, not a second entry
  expect("renewing keeps the others", avoid.contains(A, 4) && avoid.contains(B, 4) && avoid.contains(C, 4) && avoid.contains(D, 4));
  avoid.add(E, 5);
  expect("full: the oldest makes room", !avoid.contains(B, 5) && avoid.contains(A, 5) && avoid.contains(E, 5));
}

static void test_pick_replacement() {
  AvoidList avoid;
  std::vector<Candidate> seen = {{A, -50}, {B, -75}, {C, -65}};
  expect("the strongest other AP, however strong the stalled one", pick(seen, A, avoid, 0)->bssid == C);
  avoid.add(C, 0);
  expect("not one just left", pick(seen, A, avoid, 0)->bssid == B);
  avoid.add(B, 0);
  expect("unless there is nothing else", pick(seen, A, avoid, 0)->bssid == C);
  expect("back to it once it expired", pick(seen, A, avoid, AvoidList::AVOID_MS)->bssid == C);
  expect("only the current AP", pick({{A, -50}}, A, avoid, 0) == nullptr);
  expect("nothing seen", pick({}, A, avoid, 0) == nullptr);
  expect("too weak to use", pick({{A, -50}, {B, -89}}, A, avoid, 0) == nullptr);
}

int main() {
  test_stall_watch();
  test_avoid_list();
  test_pick_replacement();
  if (failures == 0) std::printf("wifi_ap_policy: all tests passed\n");
  return failures == 0 ? 0 : 1;
}

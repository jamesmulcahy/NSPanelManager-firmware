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

// Ticks until a scan is due; returns how long that took, or -1 if not within limit_ms.
static int64_t run(RoamWatch &watch, int64_t &now, const RoamWatch::State &state, int64_t limit_ms) {
  int64_t start = now;
  while (now - start <= limit_ms) {
    if (watch.tick(now, state)) return now - start;
    now += TICK;
  }
  return -1;
}

static void test_roam_watch() {
  constexpr RoamWatch::State WEAK = {true, true, -77}, GOOD = {true, true, -60}, IN_USE = {true, false, -77};
  constexpr RoamWatch::State OFFLINE = {false, true, -77}, UNKNOWN = {true, true, 0};
  {
    RoamWatch watch;
    int64_t now = 0;
    expect("good signal: never scans", run(watch, now, GOOD, 24 * 60 * MINUTE) == -1);
    expect("offline or updating: never scans", run(watch, now, OFFLINE, 24 * 60 * MINUTE) == -1);
    expect("signal unknown: never scans", run(watch, now, UNKNOWN, 24 * 60 * MINUTE) == -1);
    expect("weak for 90 s: scans", run(watch, now, WEAK, 60 * MINUTE) == 90 * 1000);
    std::vector<int64_t> waits;
    for (int i = 0; i < 6; i++) {
      watch.scanned(now, false);
      waits.push_back(run(watch, now, WEAK, 120 * MINUTE) / MINUTE);
    }
    expect("nothing better: rarer, down to once an hour", waits == std::vector<int64_t>({5, 10, 20, 40, 60, 60}));
    watch.scanned(now, true);
    expect("left alone for 10 min after a move", run(watch, now, WEAK, 120 * MINUTE) == 10 * MINUTE);
    watch.scanned(now, false);
    expect("and starts at 5 min again", run(watch, now, WEAK, 120 * MINUTE) == 5 * MINUTE);
  }
  {
    RoamWatch watch;
    int64_t now = 0;
    bool scanned = false;
    for (; now < 60 * MINUTE; now += TICK) scanned |= watch.tick(now, (now / TICK) % 8 == 7 ? GOOD : WEAK);
    expect("a signal around the limit is not weak", !scanned);
  }
  {
    RoamWatch watch;
    int64_t now = 0;
    watch.tick(now, GOOD);
    expect("in use: waits for 30 min without a screensaver", run(watch, now, IN_USE, 60 * MINUTE) == 30 * MINUTE);
    RoamWatch other;
    now = 0;
    run(other, now, IN_USE, 5 * MINUTE);
    expect("in use, then the screensaver: at once", other.tick(now, WEAK));
  }
}

static void test_pick_better() {
  auto better = [](const std::vector<Candidate> &seen, int current_rssi, const AvoidList &avoid) {
    return pick_better(seen.data(), seen.size(), A, current_rssi, avoid, 0);
  };
  AvoidList avoid;
  expect("the strongest one", better({{A, -78}, {B, -60}, {C, -55}}, -77, avoid)->bssid == C);
  expect("exactly 10 dB is enough", better({{A, -77}, {B, -67}}, -77, avoid) != nullptr);
  expect("9 dB is not", better({{A, -77}, {B, -68}}, -77, avoid) == nullptr);
  expect("the scan saw the current AP stronger", better({{A, -68}, {B, -62}}, -77, avoid) == nullptr);
  expect("the scan missed the current AP", better({{B, -62}}, -77, avoid)->bssid == B);
  expect("only the current AP", better({{A, -50}}, -77, avoid) == nullptr);
  avoid.add(C, 0);
  expect("not a stalled one", better({{A, -78}, {B, -60}, {C, -55}}, -77, avoid)->bssid == B);
}

int main() {
  test_stall_watch();
  test_avoid_list();
  test_pick_replacement();
  test_roam_watch();
  test_pick_better();
  if (failures == 0) std::printf("wifi_ap_policy: all tests passed\n");
  return failures == 0 ? 0 : 1;
}

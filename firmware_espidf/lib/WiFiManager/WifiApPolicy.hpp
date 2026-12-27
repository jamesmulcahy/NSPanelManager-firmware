#pragma once
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>

/**
 * When to leave an access point, and for which one. Plain C++ without ESP-IDF, so that test/host/wifi_ap_policy can
 * run it; WiFiManager feeds it and does the scanning and joining. Not thread safe: see WiFiManager::_ap_check_running.
 * Times are milliseconds since boot.
 */
namespace WifiApPolicy {

using Bssid = std::array<uint8_t, 6>;

struct Candidate {
  Bssid bssid;
  int8_t rssi;
};

// Weaker than this, an AP is not worth joining even when the current one is dead.
constexpr int8_t MIN_USABLE_RSSI = -88;

// The APs left because nothing got through them, each for a while.
class AvoidList {
public:
  static constexpr int64_t AVOID_MS = 15 * 60 * 1000;

  void add(const Bssid &bssid, int64_t now_ms) {
    Entry *slot = &_entries[0];
    for (Entry &entry : _entries) {
      if (entry.until_ms > now_ms && entry.bssid == bssid) {
        slot = &entry;
        break;
      }
      if (entry.until_ms < slot->until_ms) {
        slot = &entry; // The expired or soonest to expire
      }
    }
    *slot = {bssid, now_ms + AVOID_MS};
  }

  bool contains(const Bssid &bssid, int64_t now_ms) const {
    return std::any_of(_entries.begin(), _entries.end(), [&](const Entry &entry) { return entry.until_ms > now_ms && entry.bssid == bssid; });
  }

private:
  struct Entry {
    Bssid bssid{};
    int64_t until_ms = 0;
  };
  std::array<Entry, 4> _entries{};
};

/**
 * Notices that the panel is joined to an AP but may not be getting anything through it. The broker being unreachable is
 * only the hint: the caller then asks the gateway (is the AP or the broker at fault?) before leaving the AP.
 */
class StallWatch {
public:
  // How long the broker must have been unreachable before the gateway is asked.
  static constexpr int64_t SUSPECT_MS = 3 * 60 * 1000;
  // Joined but without a lease: shorter, to be done before the fallback setup AP starts (WIFI_TIMEOUT_MS, 60 s).
  static constexpr int64_t NO_LEASE_MS = 30 * 1000;
  // Each AP change that does not help doubles the wait, up to this: then it is the network that is down, not the AP.
  static constexpr int64_t MAX_WAIT_MS = 30 * 60 * 1000;

  struct State {
    bool associated;
    bool has_ip;
    bool broker_connected;
  };

  // Call regularly. True when the AP should be checked now.
  bool tick(int64_t now_ms, const State &state) {
    if (state.broker_connected) {
      _waiting = false;
      _changes = 0;
      return false;
    }
    if (!_waiting) {
      _waiting = true;
      _since_ms = now_ms;
    }
    // Counted separately: a drop and rejoin of the same AP must not restart the wait for the broker, but does leave
    // the DHCP client a new NO_LEASE_MS.
    if (!state.associated || state.has_ip) {
      _no_lease = false;
    } else if (!_no_lease) {
      _no_lease = true;
      _no_lease_since_ms = now_ms;
    }
    if (!state.associated) {
      return false;
    }
    if (_no_lease) {
      return now_ms - _no_lease_since_ms >= _backed_off(NO_LEASE_MS);
    }
    return now_ms - _since_ms >= _backed_off(SUSPECT_MS);
  }

  // The gateway answered: the AP is fine and the broker is not. Look again after the usual wait.
  void ap_is_fine(int64_t now_ms) {
    _since_ms = now_ms;
    _changes = 0;
  }

  // The AP was left (or there was none to change to): start over with a longer wait.
  void ap_changed(int64_t now_ms) {
    _since_ms = now_ms;
    _no_lease = false;
    _changes = std::min(_changes + 1, 16);
  }

private:
  int64_t _backed_off(int64_t wait_ms) const {
    return std::min(wait_ms << _changes, MAX_WAIT_MS);
  }

  bool _waiting = false;
  bool _no_lease = false;
  int64_t _since_ms = 0;
  int64_t _no_lease_since_ms = 0;
  int _changes = 0;
};

/**
 * The AP to join instead of @param current, which passes no traffic: the strongest other one, preferably not one that
 * was itself left recently. nullptr if there is no other usable AP.
 */
inline const Candidate *pick_replacement(const Candidate *candidates, size_t count, const Bssid &current, const AvoidList &avoid, int64_t now_ms) {
  const Candidate *best = nullptr;
  bool best_avoided = false;
  for (size_t i = 0; i < count; i++) {
    const Candidate &candidate = candidates[i];
    if (candidate.bssid == current || candidate.rssi < MIN_USABLE_RSSI) {
      continue;
    }
    bool avoided = avoid.contains(candidate.bssid, now_ms);
    if (best == nullptr || (best_avoided && !avoided) || (best_avoided == avoided && candidate.rssi > best->rssi)) {
      best = &candidate;
      best_avoided = avoided;
    }
  }
  return best;
}

} // namespace WifiApPolicy

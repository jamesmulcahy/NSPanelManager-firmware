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
 * Notices that the panel works, but over a weak link, so that it is worth looking for a better AP: the driver only
 * chooses one when it connects. A scan takes the radio off the channel for a few seconds and a move costs a reconnect, so
 * both wait until nobody is using the panel, and scans that find nothing better get rarer.
 */
class RoamWatch {
public:
  static constexpr int8_t WEAK_RSSI = -70;
  // How long the signal must have stayed weak. Several samples: it is taken with every status report (30 s).
  static constexpr int64_t WEAK_MS = 90 * 1000;
  static constexpr int64_t MIN_SCAN_INTERVAL_MS = 5 * 60 * 1000;
  static constexpr int64_t MAX_SCAN_INTERVAL_MS = 60 * 60 * 1000;
  // After a move, however weak the new AP turns out to be.
  static constexpr int64_t AFTER_ROAM_MS = 10 * 60 * 1000;
  // Without the screensaver for this long, the panel is not in use either: it may be set never to show one.
  static constexpr int64_t AWAKE_IDLE_MS = 30 * 60 * 1000;

  struct State {
    bool online; // Over Wi-Fi, broker connected, and nothing going on (an update) that must not be interrupted.
    bool screensaver;
    int rssi; // 0: not known
  };

  // Call regularly. True when it is time to scan for a better AP.
  bool tick(int64_t now_ms, const State &state) {
    if (state.screensaver) {
      _awake_since_ms = now_ms;
    }
    bool idle = state.screensaver || now_ms - _awake_since_ms >= AWAKE_IDLE_MS;
    if (!state.online || state.rssi == 0 || state.rssi >= WEAK_RSSI) {
      _weak = false;
      if (state.online && state.rssi != 0) {
        _interval_ms = MIN_SCAN_INTERVAL_MS;
      }
      return false;
    }
    if (!_weak) {
      _weak = true;
      _weak_since_ms = now_ms;
    }
    return idle && now_ms - _weak_since_ms >= WEAK_MS && now_ms >= _next_scan_ms;
  }

  void scanned(int64_t now_ms, bool roamed) {
    if (roamed) {
      _interval_ms = MIN_SCAN_INTERVAL_MS;
      _next_scan_ms = now_ms + AFTER_ROAM_MS;
      return;
    }
    _next_scan_ms = now_ms + _interval_ms;
    _interval_ms = std::min(_interval_ms * 2, MAX_SCAN_INTERVAL_MS);
  }

private:
  bool _weak = false;
  int64_t _weak_since_ms = 0;
  int64_t _awake_since_ms = 0;
  int64_t _next_scan_ms = 0;
  int64_t _interval_ms = MIN_SCAN_INTERVAL_MS;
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

// How much stronger another AP must be to be worth a move. Large enough not to go back and forth between two.
constexpr int ROAM_GAIN_DB = 10;

/**
 * The strongest AP that is clearly better than @param current, a working one, or nullptr. @param current_rssi is the
 * signal while joined; if the scan saw the current AP stronger than that, the scan's value counts.
 */
inline const Candidate *pick_better(const Candidate *candidates, size_t count, const Bssid &current, int current_rssi, const AvoidList &avoid, int64_t now_ms) {
  const Candidate *best = nullptr;
  for (size_t i = 0; i < count; i++) {
    const Candidate &candidate = candidates[i];
    if (candidate.bssid == current) {
      current_rssi = std::max<int>(current_rssi, candidate.rssi);
    } else if (!avoid.contains(candidate.bssid, now_ms) && (best == nullptr || candidate.rssi > best->rssi)) {
      best = &candidate;
    }
  }
  return best != nullptr && best->rssi >= current_rssi + ROAM_GAIN_DB ? best : nullptr;
}

} // namespace WifiApPolicy

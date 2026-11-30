#pragma once
// What LvglUi knows of each press, kept per press number rather than for "the" press. The terminal's task starts
// presses and sees them move, the GUI task sees them land and release, and LvglUi's task decides what a swipe
// does; the GUI task may be several presses behind the terminal, so a flag for the press going on would be read
// against another press. Plain C++ (test/host/press_tracker).
#include <atomic>
#include <cstdint>

class PressTracker {
public:
  // The terminal's task: a press began. Returns its number, which tags every touch of it.
  uint32_t begin() { return ++_current; }
  uint32_t current() const { return _current; }

  // The terminal's task: press `seq` has moved far enough to be a swipe (its release must not click).
  void mark_swipe(uint32_t seq) { _swiped[seq % RING] = seq; }
  // Any task: did press `seq` become a swipe? False once RING newer presses have begun.
  bool swiped(uint32_t seq) const { return seq != 0 && _swiped[seq % RING] == seq; }

  // The GUI task saw press `seq` land, on a slider or something that scrolls (`blocks`) or not.
  void seen(uint32_t seq, bool blocks) {
    _seen[seq % RING] = ((uint64_t)seq << 1) | (blocks ? 1u : 0u);
    _seen_up_to = seq;
  }

  // What a sideways swipe of press `seq` should do now.
  enum class Turn { WAIT, YES, NO };
  Turn turn(uint32_t seq) const {
    const uint64_t entry = _seen[seq % RING];
    if (entry >> 1 == seq && seq != 0) {
      return (entry & 1) ? Turn::NO : Turn::YES; // A slider or a scrolling body keeps its own drag
    }
    // Not seen yet, unless the GUI task has gone past it: LVGL never saw this press (dropped), or the record is gone.
    return (int32_t)(_seen_up_to - seq) > 0 ? Turn::NO : Turn::WAIT;
  }
  // Has the GUI task seen press `seq` land? (Whether it blocks is turn()'s.)
  bool is_seen(uint32_t seq) const { return seq != 0 && (_seen[seq % RING] >> 1) == seq; }

private:
  static constexpr uint32_t RING = 8;
  std::atomic<uint32_t> _current = 0;
  std::atomic<uint32_t> _swiped[RING] = {};
  std::atomic<uint64_t> _seen[RING] = {};
  std::atomic<uint32_t> _seen_up_to = 0;
};

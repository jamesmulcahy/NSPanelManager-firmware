#pragma once
// The presses the host (LvglUi's swipes) asked the GUI task to drop, by press number (LvglRenderer::touch_tag). A few
// at a time, not one: a second swipe's request must not overwrite the first's while the GUI task lags and has not
// yet reached the first press. Plain C++ (test/host/press_tracker).
#include <array>
#include <atomic>
#include <cstdint>

class CancelRing {
public:
  // Any task: drop press `tag` when LVGL reaches it. With more than SIZE waiting, the oldest is forgotten.
  void add(uint32_t tag) {
    if (tag != 0) {
      _slots[_next.fetch_add(1) % SIZE] = tag;
    }
  }

  // GUI task, on every read of the pointer: `reading` is the press number of the touch LVGL read last, `pressed` whether
  // it is down. True when that press is one to drop (its entry is used up). Entries for presses already over (or that
  // LVGL has gone past) lapse so a cancel never lands on a later press; those for presses it has not reached wait.
  bool take(uint32_t reading, bool pressed) {
    bool drop = false;
    for (std::atomic<uint32_t> &slot : _slots) {
      uint32_t tag = slot;
      if (tag == 0) {
        continue;
      }
      uint32_t expected = tag; // Cleared only if still this one: a newer request may have taken the slot
      if (tag == reading && pressed) {
        if (slot.compare_exchange_strong(expected, 0)) {
          drop = true;
        }
      } else if ((int32_t)(tag - reading) <= 0) {
        slot.compare_exchange_strong(expected, 0);
      }
    }
    return drop;
  }

  // Whether `tag` is waiting.
  bool pending(uint32_t tag) const {
    for (const std::atomic<uint32_t> &slot : _slots) {
      if (tag != 0 && slot == tag) {
        return true;
      }
    }
    return false;
  }

  static constexpr uint32_t SIZE = 4;

private:
  std::array<std::atomic<uint32_t>, SIZE> _slots{};
  std::atomic<uint32_t> _next = 0;
};

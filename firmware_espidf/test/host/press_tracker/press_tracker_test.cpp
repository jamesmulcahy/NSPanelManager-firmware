// The touch bookkeeping LvglUi keeps per press (lib/LvglUi/PressTracker.hpp), replayed in the orders where a flag for
// "the press going on" went wrong while the GUI task lagged. Plain C++: test/host/press_tracker/build.sh runs it.

#include "CancelRing.hpp"
#include "PressTracker.hpp"

#include <cstdio>

static int failures = 0;

#define CHECK(condition)                                         \
  do {                                                           \
    if (!(condition)) {                                          \
      std::printf("%s:%d: %s\n", __FILE__, __LINE__, #condition); \
      failures++;                                                \
    }                                                            \
  } while (0)

using Turn = PressTracker::Turn;

// Two quick flicks while the GUI task lags: both presses and swipes are over before it sees either. The first
// swipe's release must still be kept from clicking a tile, and the first swipe must still turn the page.
static void two_quick_flicks_each_keep_their_own_swipe() {
  PressTracker press;
  const uint32_t one = press.begin();
  press.mark_swipe(one);
  const uint32_t two = press.begin(); // The terminal moved on
  press.mark_swipe(two);
  CHECK(press.swiped(one)); // The GUI task releases press 1 now: not a click
  CHECK(press.swiped(two));
  CHECK(press.turn(one) == Turn::WAIT);
  CHECK(press.turn(two) == Turn::WAIT);
  press.seen(one, false); // The GUI task catches up
  CHECK(press.turn(one) == Turn::YES);
  CHECK(press.turn(two) == Turn::WAIT);
  press.seen(two, false);
  CHECK(press.turn(two) == Turn::YES);
}

// A tap, then a slider drag: the tap's PRESSED must not stand for the drag's.
static void a_tap_does_not_vouch_for_the_drag_after_it() {
  PressTracker press;
  const uint32_t tap = press.begin();
  const uint32_t drag = press.begin();
  press.seen(tap, false);
  CHECK(!press.is_seen(drag));
  CHECK(press.turn(drag) == Turn::WAIT); // Not the tap's answer
  press.seen(drag, true);                // It landed on a slider
  CHECK(press.turn(drag) == Turn::NO);
  CHECK(press.turn(tap) == Turn::YES);   // The tap's own record is unchanged
}

static void a_press_the_gui_task_never_saw_is_dropped_once_it_has_gone_past() {
  PressTracker press;
  const uint32_t lost = press.begin();
  const uint32_t next = press.begin();
  CHECK(press.turn(lost) == Turn::WAIT);
  press.seen(next, false); // LVGL went on to the next press: the lost one is not coming
  CHECK(press.turn(lost) == Turn::NO);
}

static void a_tap_is_not_a_swipe() {
  PressTracker press;
  const uint32_t tap = press.begin();
  CHECK(!press.swiped(tap));
  CHECK(!press.swiped(0)); // No press yet
  const uint32_t swipe = press.begin();
  press.mark_swipe(swipe);
  CHECK(!press.swiped(tap));
  CHECK(press.swiped(swipe));
}

static void old_records_age_out_without_confusing_new_presses() {
  PressTracker press;
  const uint32_t first = press.begin();
  press.mark_swipe(first);
  press.seen(first, true);
  uint32_t last = first;
  for (int i = 0; i < 8; i++) {
    last = press.begin(); // Eight more presses reuse the slot
  }
  CHECK(!press.swiped(last));
  CHECK(!press.is_seen(last));
  CHECK(press.turn(last) == Turn::WAIT);
}

// Two swipes ask for their presses to be dropped before the GUI task has reached either: the second request must not
// overwrite the first's.
static void a_second_cancel_does_not_overwrite_the_first() {
  CancelRing ring;
  ring.add(5);
  ring.add(6);
  CHECK(ring.pending(5) && ring.pending(6));
  CHECK(!ring.take(4, true)); // LVGL has not reached either press
  CHECK(ring.pending(5) && ring.pending(6));
  CHECK(ring.take(5, true)); // Press 5 lands: dropped
  CHECK(!ring.pending(5) && ring.pending(6));
  CHECK(!ring.take(5, true)); // Still down, already dropped
  CHECK(!ring.take(6, false)); // Press 6 released before LVGL saw it down: lapses
  CHECK(!ring.pending(6));
  ring.add(7);
  CHECK(!ring.take(8, true)); // LVGL is past press 7: a cancel never lands on the press after it
  CHECK(!ring.pending(7));
}

static void the_ring_forgets_the_oldest_when_full() {
  CancelRing ring;
  for (uint32_t tag = 10; tag < 10 + CancelRing::SIZE + 1; tag++) {
    ring.add(tag);
  }
  CHECK(!ring.pending(10));
  CHECK(ring.pending(11) && ring.pending(10 + CancelRing::SIZE));
  ring.add(0); // None
  CHECK(ring.pending(11));
}

int main() {
  two_quick_flicks_each_keep_their_own_swipe();
  a_tap_does_not_vouch_for_the_drag_after_it();
  a_press_the_gui_task_never_saw_is_dropped_once_it_has_gone_past();
  a_tap_is_not_a_swipe();
  old_records_age_out_without_confusing_new_presses();
  a_second_cancel_does_not_overwrite_the_first();
  the_ring_forgets_the_oldest_when_full();
  if (failures != 0) {
    std::printf("%d failure(s)\n", failures);
    return 1;
  }
  std::printf("press tracker: all passed\n");
  return 0;
}

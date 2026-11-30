// The races TilesPage's bookkeeping settles (lib/Pages/TilesLogic.hpp), replayed in the orders that went wrong.
// Plain C++: test/host/tiles_logic/build.sh compiles and runs it.

#include "TilesLogic.hpp"

#include <cstdio>

static int failures = 0;

#define CHECK(condition)                                         \
  do {                                                           \
    if (!(condition)) {                                          \
      std::printf("%s:%d: %s\n", __FILE__, __LINE__, #condition); \
      failures++;                                                \
    }                                                            \
  } while (0)

// A flush F1 was queued for tile 2's update A; then a render read the states (A), and tile 2's update B came after
// that read. Posted in order: F1, render's apply, F2. F1 must not draw anything (it would show B, then the render
// would put A back over it), and B must get a flush of its own.
static void a_flush_queued_before_a_render_does_nothing_and_the_update_after_it_queues_its_own() {
  FlushGate gate;
  CHECK(gate.mark(2));              // Update A: queue F1
  const uint32_t f1 = gate.generation();
  CHECK(!gate.mark(3));             // Another tile before F1 runs: one flush covers both
  gate.begin_render();              // The render read A
  CHECK(gate.mark(2));              // Update B arrived after the read: its own flush
  const uint32_t f2 = gate.generation();
  CHECK(f1 != f2);
  CHECK(gate.take(f1) == 0);        // F1 runs first: nothing
  CHECK(gate.take(f2) == (1u << 2)); // F2 draws B, and only B: the render's read already had tile 3
}

static void updates_between_flushes_coalesce() {
  FlushGate gate;
  CHECK(gate.mark(0));
  CHECK(!gate.mark(1));
  CHECK(!gate.mark(0));
  CHECK(gate.take(gate.generation()) == 0b11);
  CHECK(gate.mark(1)); // The flush ran: the next update queues another
  CHECK(gate.take(gate.generation()) == 0b10);
}

static void a_dropped_flush_is_asked_for_again() {
  FlushGate gate;
  CHECK(gate.mark(4));
  gate.post_failed();
  CHECK(gate.mark(4));
  CHECK(gate.take(gate.generation()) == (1u << 4));
}

static void a_stale_flush_leaves_the_dirty_bits_of_the_new_generation() {
  FlushGate gate;
  CHECK(gate.mark(0));
  const uint32_t old = gate.generation();
  gate.begin_render();
  CHECK(gate.mark(5));
  CHECK(gate.take(old) == 0);
  CHECK(!gate.mark(1)); // The new generation's flush is still queued
  CHECK(gate.take(gate.generation()) == ((1u << 5) | (1u << 1)));
}

static std::vector<SlotRef> page(int first_id, int count) {
  std::vector<SlotRef> refs;
  for (int i = 0; i < count; i++) {
    refs.push_back({RoomTileKind::LIGHT, first_id + i, "topic/" + std::to_string(first_id + i)});
  }
  return refs;
}

// A tap on slot 1 of page 0 reached the GUI task; a swipe drew page 1 before the tap's work ran. The slot now
// holds another tile: the tap is dropped, not sent to the new page's tile.
static void a_tap_on_the_old_page_is_dropped_after_a_swipe() {
  TileSlots slots;
  slots.set(1, 0, page(100, 6));
  const TileSlots::Snapshot tap = slots.snapshot(1);
  CHECK(tap.valid && tap.ref.id == 101);
  CHECK(slots.current(tap));
  slots.set(1, 1, page(106, 6)); // The swipe's draw
  CHECK(!slots.current(tap));
  CHECK(slots.snapshot(1).ref.id == 107); // What the slot means now
}

static void a_redraw_of_the_same_tiles_keeps_a_tap_valid() {
  TileSlots slots;
  slots.set(1, 0, page(100, 6));
  const TileSlots::Snapshot tap = slots.snapshot(2);
  slots.set(1, 0, page(100, 6)); // The minute tick's render
  CHECK(slots.current(tap));
}

static void a_reordered_layout_or_another_room_drops_a_tap() {
  TileSlots slots;
  slots.set(1, 0, page(100, 6));
  const TileSlots::Snapshot tap = slots.snapshot(0);
  std::vector<SlotRef> moved = page(100, 6);
  std::swap(moved[0], moved[1]);
  slots.set(1, 0, moved);
  CHECK(!slots.current(tap));
  const TileSlots::Snapshot second = slots.snapshot(0);
  slots.set(2, 0, moved); // The same tiles in another room
  CHECK(!slots.current(second));
}

static void a_slot_with_no_tile_has_no_snapshot() {
  TileSlots slots;
  slots.set(1, 2, page(110, 3));
  CHECK(!slots.snapshot(3).valid);
  CHECK(!slots.snapshot(-1).valid);
  CHECK(!slots.current(TileSlots::Snapshot()));
  CHECK(slots.matches(2, {RoomTileKind::LIGHT, 112, "topic/112"}));
  CHECK(!slots.matches(2, {RoomTileKind::LIGHT, 113, "topic/113"}));
}

// A save hold keeps the generation of the page it started on: a swipe or another room ends it, a redraw of the same tiles does not.
static void a_save_hold_ends_when_the_page_it_started_on_is_redrawn_with_other_tiles() {
  TileSlots slots;
  slots.set(1, 0, page(110, 3));
  const uint32_t held = slots.snapshot(1).generation;
  CHECK(slots.current(held));
  slots.set(1, 0, page(110, 3)); // Redrawn the same
  CHECK(slots.current(held));
  slots.set(1, 1, page(113, 3)); // A swipe
  CHECK(!slots.current(held));
}

int main() {
  a_save_hold_ends_when_the_page_it_started_on_is_redrawn_with_other_tiles();
  a_flush_queued_before_a_render_does_nothing_and_the_update_after_it_queues_its_own();
  updates_between_flushes_coalesce();
  a_dropped_flush_is_asked_for_again();
  a_stale_flush_leaves_the_dirty_bits_of_the_new_generation();
  a_tap_on_the_old_page_is_dropped_after_a_swipe();
  a_redraw_of_the_same_tiles_keeps_a_tap_valid();
  a_reordered_layout_or_another_room_drops_a_tap();
  a_slot_with_no_tile_has_no_snapshot();
  if (failures != 0) {
    std::printf("%d failure(s)\n", failures);
    return 1;
  }
  std::printf("tiles logic: all passed\n");
  return 0;
}

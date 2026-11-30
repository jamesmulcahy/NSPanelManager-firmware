#pragma once
// The bookkeeping TilesPage needs to keep the tiles right while its tasks race (plain C++, so it has host tests:
// test/host/tiles_logic). No ESP-IDF, no LVGL, and no locking of its own: TilesPage serialises FlushGate with
// its _post_mutex, and TileSlots is the GUI task's.
#include <RoomLayout.hpp>
#include <atomic>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

/**
 * Which redraws are still worth running. A render (the whole page, read at one moment) starts a new generation;
 * a flush of single tiles queued before it must not run after it was read, or it draws a newer state that the
 * render's older one then overwrites. A flush is for the generation it was queued in, and does nothing in a later one.
 */
class FlushGate {
public:
  // A render read the states: everything dirty is in what it read, and a flush queued before it is stale.
  // Returns the render's generation.
  uint32_t begin_render() {
    _dirty = 0;
    _pending = false;
    return ++_generation;
  }

  // A tile changed. True if the caller must now queue a flush (for generation()): none is queued for this
  // generation yet. A failed post is undone with post_failed().
  bool mark(int slot) {
    _dirty |= 1u << slot;
    if (_pending) {
      return false;
    }
    _pending = true;
    return true;
  }
  void post_failed() { _pending = false; }
  uint32_t generation() const { return _generation; }

  // The flush queued in `generation` runs: the slots to redraw (bit per slot), none if it was queued before a render.
  uint32_t take(uint32_t generation) {
    if (generation != _generation) {
      return 0;
    }
    _pending = false;
    const uint32_t dirty = _dirty;
    _dirty = 0;
    return dirty;
  }

private:
  uint32_t _generation = 0;
  uint32_t _dirty = 0;
  bool _pending = false;
};

// What a slot of the page showed when it was drawn: what a tap or hold on it means.
struct SlotRef {
  RoomTileKind kind = RoomTileKind::UNSPECIFIED;
  int32_t id = 0;
  std::string state_topic;
  bool can_save = false; // A scene tile a hold saves (an NSPM scene)
  bool operator==(const SlotRef &) const = default;
};

/**
 * The slots of the page on screen, as the GUI task drew them. A tap is resolved against this, not against the
 * layout and page as they are when the tap is handled: by then a swipe, a room arrow or a layout republish
 * may have put other tiles in the slots. Snapshots are taken on the GUI task, when the tap reaches it, and
 * checked when the work gets to its own task: if the slots were redrawn with other tiles in between, the tap is dropped.
 */
class TileSlots {
public:
  struct Snapshot {
    bool valid = false;
    SlotRef ref;
    uint32_t generation = 0;
  };

  // GUI task: the page was drawn for `room`, tile page `page`, with `refs`. A different room, page or tile set is a new generation.
  void set(uint32_t room, int page, std::vector<SlotRef> refs) {
    if (room != _room || page != _page || refs != _refs) {
      _room = room;
      _page = page;
      _refs = std::move(refs);
      _generation++;
    }
  }
  // GUI task.
  Snapshot snapshot(int slot) const {
    Snapshot out;
    out.generation = _generation;
    if (slot >= 0 && slot < (int)_refs.size()) {
      out.valid = true;
      out.ref = _refs[slot];
    }
    return out;
  }
  bool matches(int slot, const SlotRef &ref) const { return slot >= 0 && slot < (int)_refs.size() && _refs[slot] == ref; }
  // Any task: is the page still the one a snapshot was taken of?
  bool current(const Snapshot &snapshot) const { return snapshot.valid && snapshot.generation == _generation; }
  // Any task: is the page still the one of generation `generation` (a Snapshot's, kept by something running longer)?
  bool current(uint32_t generation) const { return generation == _generation; }

private:
  uint32_t _room = 0;
  int _page = -1;
  std::vector<SlotRef> _refs;
  std::atomic<uint32_t> _generation = 0;
};

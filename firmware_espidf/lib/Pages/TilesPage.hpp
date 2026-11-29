#pragma once
#include <atomic>
#include <cstdint>
#include <esp_event.h>
#include <TilesLogic.hpp>
#include <mutex>

/**
 * One page of a room's tiles (RoomPages): a grid of the layout's tiles, as many as its density says, drawn with
 * TilesView. The page sequence, the swipes and the room arrows are RoomPages'; this fills the view's state from
 * RoomManager's layout and tile states, and handles the taps.
 *
 * A tap sends TileTap{kind, id}, except on a thermostat, which opens its detail page. A hold opens the detail
 * page of a light, media player, cover or thermostat (EntityPage); a switch has none. A tile's state arriving
 * redraws that tile alone (TilesView::show_tile), and only when it is on this page.
 */
class TilesPage {
public:
  /**
   * Show tile page `tile_page` (0 is the first) of the current room. Any task that may call begin_page().
   */
  static void show(int tile_page);
  static void unshow();

  /**
   * Draw the page from what the room has now, if it is the one showing. Any task.
   */
  static void render();

private:
  static void _handle_roommanager_event(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data);
  static void _tile_updated(int32_t index);
  static void _flush_tiles(uint32_t generation);
  // LvglUi's task. `tile` is what the slot showed when the tap or hold reached the GUI task (TileSlots).
  static void _action(int action, int32_t value, const TileSlots::Snapshot &tile);

  // render() and _tile_updated() take it around reading the state and posting what they read, so the GUI task
  // draws them in the order the states were read. It also guards _gate.
  static inline std::mutex _post_mutex;
  // Which flushes of single tiles are still worth running (a render makes the ones queued before it stale).
  static inline FlushGate _gate;
  // The page as the GUI task drew it last (GUI task, and TileSlots::current() from any).
  static inline TileSlots _slots;
};

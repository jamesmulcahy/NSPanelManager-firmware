#pragma once
#include <atomic>
#include <cstdint>
#include <esp_event.h>
#include <TilesLogic.hpp>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <mutex>

/**
 * One page of a room's tiles (RoomPages): a grid of the layout's tiles, as many as its density says, drawn with
 * TilesView. The page sequence, the swipes and the room arrows are RoomPages'; this fills the view's state from
 * RoomManager's layout and tile states, and handles the taps.
 *
 * A tap sends TileTap{kind, id}, except on a thermostat, which opens its detail page. A hold opens the detail
 * page of a light, media player, cover or thermostat (EntityPage); a switch has none. A hold on a scene tile
 * with can_save (an NSPM scene) fills a save bar over SAVE_HOLD_MS and then sends SaveScene{scene_id}
 * and plays the scene-saved sound; letting go sooner, or leaving the page, saves nothing. A tile's state arriving
 * redraws that tile alone (TilesView::show_tile), and only when it is on this page.
 */
class TilesPage {
public:
  // Holding a scene to save it: the bar fills in steps of SAVE_STEP percent over SAVE_HOLD_MS.
  static constexpr int SAVE_STEP = 2;
  static constexpr int SAVE_HOLD_MS = 3000;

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
  static void _task_save_scene(void *save);
  static void _show_save(int slot, int progress, uint32_t generation);
  static void _send_save_scene(int32_t scene_id);

  // render() and _tile_updated() take it around reading the state and posting what they read, so the GUI task
  // draws them in the order the states were read. It also guards _gate.
  static inline std::mutex _post_mutex;
  // Which flushes of single tiles are still worth running (a render makes the ones queued before it stale).
  static inline FlushGate _gate;
  // The page as the GUI task drew it last (GUI task, and TileSlots::current() from any).
  static inline TileSlots _slots;
  // The save in progress: whether its task is running, whether it may still complete, and what the page shows of
  // it (the tile's slot, the bar, and the TileSlots generation of the page it belongs to: the bar is only drawn
  // on that page, by the GUI task).
  static inline std::atomic<bool> _save_running = false;
  static inline std::atomic<bool> _saving = false;
  // The finger is still down on a held tile (set and cleared by the GUI task as the press happens, ahead of the queue).
  static inline std::atomic<bool> _held = false;
  static inline std::atomic<int> _save_slot = -1;
  static inline std::atomic<int> _save_progress = -1;
  static inline std::atomic<uint32_t> _save_generation = 0;
};

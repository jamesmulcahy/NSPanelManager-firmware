#pragma once
#include <atomic>
#include <RoomLayout.hpp>
#include <atomic>
#include <cstdint>
#include <memory>
#include <vector>
#include <esp_event.h>

/**
 * The first page of a room (RoomPages): its lights, scene chips and, from F4, the playing media player, all
 * covers and the thermostat, drawn with OverviewView. The page sequence, the swipes and the room arrows are
 * RoomPages'; this fills the view's state and handles its taps.
 *
 * Lights: the master toggle and level, the colour temperature and the two light groups' levels, from the room's
 * status. They send the commands the home page sent (FirstPageTurnLightOn: ALL for the master, CEILING_LIGHTS for
 * group A, TABLE_LIGHTS for group B). A scene chip sends TileTap{SCENE, id}.
 */
class OverviewPage {
public:
  /**
   * Show the overview of the current room. Any task that may call begin_page().
   */
  static void show();
  static void unshow();

  /**
   * Draw the page from what the room has now, if it is the one showing. Any task.
   */
  static void render();

private:
  static void _handle_roommanager_event(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data);

  // What the page showed when the user touched it, taken on the GUI task as the action reaches it (as TileSlots::snapshot
  // does for the tiles): the room and layout the page was drawn from, and the scene a chip stood for. A room or layout that
  // moved on before the action runs on LvglUi's task drops it, rather than acting on whatever the room is by then.
  struct Snapshot {
    uint32_t room = 0;
    std::shared_ptr<const RoomLayout> layout;
    int32_t scene_id = -1; // -1: not a scene chip
  };

  /**
   * An OverviewView action (OverviewView::Action, as int to keep LVGL out of this header), on LvglUi's task.
   */
  static void _action(int action, int32_t value, const Snapshot &snapshot);

  // `affect` is NSPanelMQTTManagerCommand.AffectLightsOptions: ALL, CEILING_LIGHTS (group A) or TABLE_LIGHTS (group B).
  static void _send_lights_command(uint32_t room, int affect, bool has_brightness, int32_t brightness, bool has_kelvin, int32_t kelvin);
  static void _toggle_lights(uint32_t room);

  // The room, layout and scene chips the GUI task drew last (GUI task only).
  static Snapshot _drawn; // Defined in OverviewPage.cpp: Snapshot's initializers are not complete inside the class
  static inline std::vector<int32_t> _drawn_chips;

  // The last level a slider set, which the master toggle turns the lights on to.
  static inline std::atomic<int32_t> _last_brightness = 0;
};

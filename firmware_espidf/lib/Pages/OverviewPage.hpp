#pragma once
#include <atomic>
#include <cstdint>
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

  /**
   * An OverviewView action (OverviewView::Action, as int to keep LVGL out of this header), on LvglUi's task.
   */
  static void _action(int action, int32_t value);

  // `affect` is NSPanelMQTTManagerCommand.AffectLightsOptions: ALL, CEILING_LIGHTS (group A) or TABLE_LIGHTS (group B).
  static void _send_lights_command(int affect, bool has_brightness, int32_t brightness, bool has_kelvin, int32_t kelvin);
  static void _toggle_lights();

  // The last level a slider set, which the master toggle turns the lights on to.
  static inline std::atomic<int32_t> _last_brightness = 0;
};

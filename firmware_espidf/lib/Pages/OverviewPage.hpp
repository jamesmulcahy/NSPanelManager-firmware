#pragma once
#include <atomic>
#include <cstdint>
#include <esp_event.h>
#include <mutex>
#include <RoomLayout.hpp>
#include <protobuf_nspanel.pb-c.h>
#include <vector>

struct OverviewState; // LvglRenderer/OverviewView.hpp

/**
 * The first page of a room (RoomPages): its lights, scene chips and, from F4, the playing media player, all
 * covers and the thermostat, drawn with OverviewView. The page sequence, the swipes and the room arrows are
 * RoomPages'; this fills the view's state and handles its taps.
 *
 * Lights: the master toggle and level, the colour temperature and the two light groups' levels, from the room's
 * status. They send the commands the home page sent (FirstPageTurnLightOn: ALL for the master, CEILING_LIGHTS for
 * group A, TABLE_LIGHTS for group B). A scene chip sends TileTap{SCENE, id}.
 *
 * The three rows below are derived from the room's tile states (RoomRows.hpp), and redrawn when one of those
 * tiles changes: the media player that is playing (else the first), the covers as one, and the first
 * thermostat. Their buttons send MediaPlayerCommand, RoomCoversCommand and ThermostatTemperatureCommand; a tap
 * on the media or climate row opens that entity's detail page.
 */
// The setpoint the last climate +/- asked for (see OverviewPage::_pending_setpoint).
struct OverviewPendingSetpoint {
  int32_t thermostat_id = -1;
  float value = 0;
  int64_t until_us = 0;
};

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
  static void _fill_rows(OverviewState &state, const RoomLayout &layout, const std::vector<RoomTileState> &tile_states);
  static void _log_rows(const OverviewState &state);
  static void _publish_command(NSPanelMQTTManagerCommand &cmd, const char *what);
  static void _media_action(int action);
  static void _covers_action(int action);
  static void _climate_action(int action);

  // The last level a slider set, which the master toggle turns the lights on to.
  static inline std::atomic<int32_t> _last_brightness = 0;

  // The setpoint the last climate +/- asked for, shown until the thermostat's state says it (or a few seconds
  // pass), as the thermostat page does, and so that quick taps compound. Under _pending_mutex.
  static inline std::mutex _pending_mutex;
  static inline OverviewPendingSetpoint _pending_setpoint;
};

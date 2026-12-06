#pragma once
#include <atomic>
#include <cstdint>
#include <memory>
#include <vector>
#include <esp_event.h>
#include <mutex>
#include <RoomLayout.hpp>
#include <protobuf_nspanel.pb-c.h>
#include <string>
#include <vector>

struct OverviewState; // LvglRenderer/OverviewView.hpp

/**
 * The first page of a room (RoomPages): its lights, scene chips and, from F4, the playing media player, all
 * covers and the thermostat, drawn with OverviewView. The page sequence, the swipes and the room arrows are
 * RoomPages'; this fills the view's state and handles its taps.
 *
 * Lights: the master toggle and level, the colour temperature and the two light groups' levels, from the room's
 * status. They send FirstPageTurnLightOn/Off (ALL for the master, GROUP_A for
 * group A, GROUP_B for group B). A scene chip sends TileTap{SCENE, id}.
 *
 * The three rows below are derived from the room's tile states (RoomRows.hpp), and redrawn when one of those
 * tiles changes: the media player that is playing (else the first), the covers as one, and the first
 * thermostat. Their buttons send MediaPlayerCommand, RoomCoversCommand and ThermostatTemperatureCommand; a tap
 * on the media or climate row opens that entity's detail page.
 */
// The setpoint the last climate +/- asked for (see OverviewPage::_pending_setpoint).
struct OverviewPendingSetpoint {
  int32_t thermostat_id = -1;
  float from = 0; // The state's setpoint when it was asked for: a state with another value has answered it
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

  // What the page showed when the user touched it, taken on the GUI task as the action reaches it (as TileSlots::snapshot
  // does for the tiles): the room and layout the page was drawn from, and the scene a chip stood for. A room or layout that
  // moved on before the action runs on LvglUi's task drops it, rather than acting on whatever the room is by then.
  struct Snapshot {
    uint32_t room = 0;
    std::shared_ptr<const RoomLayout> layout;
    int32_t scene_id = -1; // -1: not a scene chip
    // The rows as drawn: ids and topics of what they stood for, and the media row's playing flag (play or pause follows it).
    int32_t media_id = -1; // -1: no media row
    std::string media_topic;
    bool media_playing = false;
    int32_t climate_id = -1; // -1: no climate row
    int climate_index = -1;  // The thermostat's tile in `layout`
    std::string climate_topic;
    // The to-do rows as drawn: the tile id and state topic each stood for.
    std::vector<std::pair<int32_t, std::string>> todo_rows;
  };

  /**
   * An OverviewView action (OverviewView::Action, as int to keep LVGL out of this header), on LvglUi's task.
   */
  static void _action(int action, int32_t value, const Snapshot &snapshot);

  // `affect` is NSPanelMQTTManagerCommand.AffectLightsOptions: ALL, GROUP_A or GROUP_B.
  static void _send_lights_command(uint32_t room, int affect, bool has_brightness, int32_t brightness, bool has_kelvin, int32_t kelvin);
  // A toggle tapped: `affect`'s lights off if any is on, else on to the last level a slider set (or the default).
  static void _toggle_lights(uint32_t room, int affect);

  // Fills the rows from the row states and notes what they stand for in `snapshot` (media, climate), for the actions.
  static void _fill_rows(OverviewState &state, Snapshot &snapshot, const RoomLayout &layout, const std::vector<RoomTileState> &tile_states);
  static void _log_rows(const OverviewState &state);
  static void _publish_command(NSPanelMQTTManagerCommand &cmd, const char *what);
  static void _media_action(int action, const Snapshot &snapshot);
  static void _covers_action(int action, const Snapshot &snapshot);
  static void _climate_action(int action, const Snapshot &snapshot);
  static void _pending_expired(void *arg);

  // The room, layout, scene chips and rows the GUI task drew last (GUI task only).
  static Snapshot _drawn; // Defined in OverviewPage.cpp: Snapshot's initializers are not complete inside the class
  static inline std::vector<int32_t> _drawn_chips;

  // Reads and the posts that draw them stay in order: one render at a time (as TilesPage::_post_mutex).
  static inline std::mutex _render_mutex;

  // The last level a slider set, which the toggles turn the lights on to.
  static inline std::atomic<int32_t> _last_brightness = 0;

  // The setpoint the last climate +/- asked for, shown until the thermostat's state says it (or a few seconds
  // pass), as the thermostat page does, and so that quick taps compound. Under _pending_mutex.
  static inline std::mutex _pending_mutex;
  static inline OverviewPendingSetpoint _pending_setpoint;
};

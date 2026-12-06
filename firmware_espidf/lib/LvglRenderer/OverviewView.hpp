#pragma once
#include "RoomChrome.hpp"

#include <cstdint>
#include <lvgl.h>
#include <string>
#include <vector>

// A room's overview page (ROOM_PAGES_CONTRACT.md section 1.2): the room's lights, media player, covers,
// thermostat and scenes on one page under the room chrome, each section hidden when the room has none
// of it. Pure LVGL, no firmware headers: the controller (OverviewPage) fills an OverviewState and
// handles the actions. The view never pages and never subscribes; swipes are the host's.

constexpr int OVERVIEW_MAX_SCENE_CHIPS = 8; // D15
// To-do rows (KIDS_ROUTINE.md step 3): one per list with open items. Three: a kitchen with both kids' lists and one more
// (shopping) fits above a row of chips on the Kitchen layout; a fourth would push the chips off.
constexpr int OVERVIEW_MAX_TODO_ROWS = 3;

struct OverviewLightGroup {
  bool shown = false;      // The group has lights (from room status counts)
  std::string name;        // "Ceiling", "Table", or the room's group name
  int brightness = 0;      // 0-100, 0 = off
  bool on = false;         // Any light of the group on: its toggle's state
};

struct OverviewLights {
  bool shown = false;              // The room has lights (D14: hidden otherwise)
  bool on = false;                 // Any light on: the master toggle's state
  int brightness = 0;              // Master level, 0-100 (the room average)
  bool has_color_temperature = false; // Some light can change CT: show the CT slider
  int color_temperature = 0;       // 0-100, warm to cool
  OverviewLightGroup groups[2];    // Group A, group B (D5); each hidden when not shown
};

struct OverviewMedia {
  bool shown = false;
  std::string player;    // "Kitchen Sonos"
  std::string title;     // "" when idle
  std::string artist;
  bool playing = false;  // Play/pause button shows pause when true
  bool can_play_pause = true;
  bool can_next = true;
};

struct OverviewCovers {
  enum class State { UNKNOWN, OPEN, CLOSED, OPENING, CLOSING, MIXED };
  bool shown = false;
  int count = 0;         // "All covers" row; the count may be shown ("3 covers")
  State state = State::UNKNOWN;
};

struct OverviewClimate {
  bool shown = false;
  std::string name;        // "Lounge" (the thermostat's name)
  std::string current;     // "71°"
  std::string setpoint;    // "68°"; "" when the mode has none (off, fan only)
  const char *mode_icon = NULL; // NSPM_ICON_* for the HVAC mode; NULL draws none
};

struct OverviewTodoRow {
  std::string name;       // "Oliver's Routine"
  int open_count = 0;     // "2 left"
  std::string next;       // The first open item's summary, in list order; "" draws no second line
};

struct OverviewState {
  RoomChromeState chrome;
  OverviewLights lights;
  OverviewMedia media;
  OverviewCovers covers;
  OverviewClimate climate;
  std::vector<OverviewTodoRow> todos;   // At most OVERVIEW_MAX_TODO_ROWS lists that have open items, in room order; empty hides the section
  std::vector<std::string> scene_chips; // At most OVERVIEW_MAX_SCENE_CHIPS, in room order; empty hides
};

class OverviewView {
public:
  enum class Action {
    LIGHTS_TOGGLE,          // Master on/off
    GROUP_A_TOGGLE,         // Tap on a group's name: that group on/off
    GROUP_B_TOGGLE,
    BRIGHTNESS,             // value 0-100, on release
    COLOR_TEMPERATURE,      // value 0-100, on release
    GROUP_A_BRIGHTNESS,     // value 0-100, on release
    GROUP_B_BRIGHTNESS,
    MEDIA_OPEN,             // Tap on the media row: the media detail page
    MEDIA_PLAY_PAUSE,
    MEDIA_NEXT,
    COVERS_OPEN,
    COVERS_STOP,
    COVERS_CLOSE,
    CLIMATE_OPEN,           // Tap on the climate row: the thermostat detail page
    CLIMATE_DOWN,           // Setpoint -
    CLIMATE_UP,             // Setpoint +
    TODO_OPEN,              // value: index into todos; that list's detail page
    SCENE_CHIP,             // value: index into scene_chips
    SELECT_ROOM,            // value: index in the room list (from the chrome's picker)
    // Chrome actions are forwarded as these:
    PREV_ROOM, NEXT_ROOM, MENU,
    ROOM_PICKER,            // The room list opened (value 0): the host may keep swipes from the page meanwhile
  };
  static inline void (*on_action)(Action action, int32_t value) = nullptr;
  // Whether the press being released was a swipe (the host detects them): a tap or hold then does nothing.
  static inline bool (*is_swipe)() = nullptr;

  // The sections without the chips are taller than the body (height in px of the content, then of the body): it
  // clips them. No live room does; the host logs it. Called from show().
  static inline void (*on_overflow)(int content_px, int body_px) = nullptr;

  static void build(lv_obj_t *parent, bool landscape);
  static void show(const OverviewState &state);

private:
  static void _fit_chips(int chips);
  static void _make_room_for_todo();
  static int32_t _sections_bottom();
  static inline bool _landscape = false;
  static inline RoomChrome _chrome;
  static inline lv_obj_t *_body = NULL;
  static inline lv_obj_t *_columns = NULL;   // Landscape: the row holding the two columns
  static inline lv_obj_t *_column[2] = {};   // Landscape: the left and right columns

  static inline lv_obj_t *_lights = NULL;
  static inline lv_obj_t *_toggle = NULL;
  static inline lv_obj_t *_toggle_text = NULL;
  static inline lv_obj_t *_brightness = NULL;
  static inline lv_obj_t *_brightness_value = NULL;
  static inline lv_obj_t *_ct_row = NULL;
  static inline lv_obj_t *_ct = NULL;
  static inline lv_obj_t *_ct_value = NULL;
  static inline lv_obj_t *_groups = NULL;
  static inline lv_obj_t *_group[2] = {};
  static inline lv_obj_t *_group_toggle[2] = {};
  static inline lv_obj_t *_group_name[2] = {};
  static inline lv_obj_t *_group_slider[2] = {};
  static inline lv_obj_t *_group_value[2] = {};

  static inline lv_obj_t *_media = NULL;
  static inline lv_obj_t *_media_icon = NULL;
  static inline lv_obj_t *_media_title = NULL;
  static inline lv_obj_t *_media_detail = NULL;
  static inline lv_obj_t *_media_play = NULL;
  static inline lv_obj_t *_media_next = NULL;

  static inline lv_obj_t *_covers = NULL;
  static inline lv_obj_t *_covers_title = NULL;
  static inline lv_obj_t *_covers_detail = NULL;

  static inline lv_obj_t *_climate = NULL;
  static inline lv_obj_t *_climate_name = NULL;
  static inline lv_obj_t *_climate_current = NULL;
  static inline lv_obj_t *_climate_arrow = NULL;
  static inline lv_obj_t *_climate_setpoint = NULL;
  static inline lv_obj_t *_climate_down = NULL;
  static inline lv_obj_t *_climate_up = NULL;
  static inline lv_obj_t *_climate_mode = NULL;

  static inline lv_obj_t *_todo = NULL;      // The section: a column of rows, hidden when there are none
  static inline lv_obj_t *_todo_row[OVERVIEW_MAX_TODO_ROWS] = {};
  static inline lv_obj_t *_todo_name[OVERVIEW_MAX_TODO_ROWS] = {};
  static inline lv_obj_t *_todo_next[OVERVIEW_MAX_TODO_ROWS] = {};
  static inline lv_obj_t *_todo_count[OVERVIEW_MAX_TODO_ROWS] = {};

  static inline lv_obj_t *_chips = NULL;
  static inline lv_obj_t *_chip[OVERVIEW_MAX_SCENE_CHIPS] = {};
  static inline lv_obj_t *_chip_label[OVERVIEW_MAX_SCENE_CHIPS] = {};

  static void _build_lights(lv_obj_t *parent);
  static void _build_media(lv_obj_t *parent);
  static void _build_covers(lv_obj_t *parent);
  static void _build_climate(lv_obj_t *parent);
  static void _build_todo(lv_obj_t *parent);
  static void _build_chips(lv_obj_t *parent);
};

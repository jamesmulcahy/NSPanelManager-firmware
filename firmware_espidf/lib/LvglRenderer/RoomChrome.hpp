#pragma once
#include <lvgl.h>
#include <string>
#include <vector>

// The header and footer the room pages share (OverviewView, TilesView): `‹ Kitchen ›`, the panel's
// temperature, the clock and the menu button on top; the page dots and the room picker below. Pure
// LVGL, no firmware headers, like the views that own one (see ROOM_PAGES_CONTRACT.md section 1).

struct RoomChromeState {
  std::string room;          // "Kitchen"
  std::string time;          // The clock, as HomeState::time ("12:34 PM")
  std::string temperature;   // The panel's own sensor, formatted ("72°"); "" hides it
  bool can_prev_room = true; // ‹ in the header; false greys it (one room only)
  bool can_next_room = true; // ›
  int page_index = 0;        // Which dot is filled: 0 is the first page of the room
  int page_count = 1;        // Dots in the footer; 1 or less draws none
  // The room picker's list, and the current room's place in it (-1: not in it; the button then reads
  // as it does with one room). Not in the contract's struct: the picker is the home page's dropdown,
  // and a dropdown needs its options.
  std::vector<std::string> rooms;
  int room_index = -1;
};

class RoomChrome {
public:
  enum class Action { PREV_ROOM, NEXT_ROOM, MENU /* "…" as on HomeView */, ROOM_PICKER /* the list opened */ };
  void (*on_action)(Action action) = nullptr;
  // The room chosen in the picker: its index in RoomChromeState::rooms. The owning view reports it as
  // its SELECT_ROOM.
  void (*on_select_room)(int index) = nullptr;
  // Whether the press being released was a swipe (the host detects them): the buttons then do nothing.
  // The owning view points it at its own is_swipe hook.
  bool (*is_swipe)() = nullptr;

  // Builds the header at the top of `parent` and the footer at its bottom; returns the body area
  // between them, which the view lays out its content in.
  lv_obj_t *build(lv_obj_t *parent, bool landscape);
  void show(const RoomChromeState &state);

  // Whether the touch being released ended as a swipe: LVGL saw a gesture, or the host's `hook` says so.
  static bool swiped(bool (*hook)());
  // The most dots the footer has; more pages draw this many.
  static constexpr int MAX_DOTS = 16;

private:
  lv_obj_t *_room = NULL;
  lv_obj_t *_temperature = NULL;
  lv_obj_t *_time = NULL;
  lv_obj_t *_prev = NULL;
  lv_obj_t *_next = NULL;
  lv_obj_t *_menu = NULL;
  lv_obj_t *_dots = NULL;
  lv_obj_t *_dot[MAX_DOTS] = {};
  lv_obj_t *_picker = NULL;
  lv_obj_t *_catcher = NULL; // Under the open room list: takes the tap that closes it
  std::string _options;      // As last given to the dropdown

  static void _clicked(lv_event_t *event);
  static void _picker_event(lv_event_t *event);
  void _show_dots(int index, int count);
};

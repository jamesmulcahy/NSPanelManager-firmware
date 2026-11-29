#pragma once
#include "RoomChrome.hpp"

#include <lvgl.h>
#include <string>

// A room's tile page (ROOM_PAGES_CONTRACT.md section 1.3): one page of a grid of lights, switches,
// buttons, media players, covers, thermostats and scenes under the room chrome. Pure LVGL, no firmware
// headers: the controller (TilesPage) fills a TilesState with this page's tiles and handles the actions.
// The view never pages and never subscribes; swipes are the host's.

struct TileState {
  enum class Kind { LIGHT, SWITCH, BUTTON, MEDIA, COVER, CLIMATE, SCENE };
  Kind kind = Kind::LIGHT;
  std::string name;          // "Island"
  const char *icon = NULL;   // NSPM_ICON_*
  bool known = false;        // State has arrived (Q1: it fills in after the layout). Buttons and
                             // scenes are always known. Unknown draws neutral, never "off".
  bool on = false;           // Active colour (as EntitySlot::on)
  std::string detail;        // Optional second line: "70%", "Playing", "Open 40%", "68°"; "" none
};

struct TilesState {
  static constexpr int MAX_TILES = 8;
  RoomChromeState chrome;
  int density = 6;               // 4, 6 or 8 (D11): fixes the grid, even on a short last page
  int count = 0;                 // Tiles on this page, <= density
  TileState tiles[MAX_TILES];    // This page's tiles only: the controller pages, not the view
};

class TilesView {
public:
  enum class Action {
    TILE,       // value: index on this page. Tap: the primary action
    TILE_LONG,  // value: index. Hold: the detail page
    SELECT_ROOM, PREV_ROOM, NEXT_ROOM, MENU,
    ROOM_PICKER, // The room list opened (value 0): the host may keep swipes from the page meanwhile
  };
  static inline void (*on_action)(Action action, int32_t value) = nullptr;
  // Whether the press being released was a swipe (the host detects them): a tile then does nothing.
  static inline bool (*is_swipe)() = nullptr;

  static void build(lv_obj_t *parent, bool landscape);
  static void show(const TilesState &state);
  // One tile's state changed (Q1: per-tile topics). Redraws that tile only; must be cheap, since
  // a dimming light calls it many times a second.
  static void show_tile(int index, const TileState &tile);

private:
  static inline RoomChrome _chrome;
  static inline lv_obj_t *_grid = NULL;
  static inline lv_obj_t *_tile[TilesState::MAX_TILES] = {};
  static inline lv_obj_t *_icon[TilesState::MAX_TILES] = {};
  static inline lv_obj_t *_text[TilesState::MAX_TILES] = {}; // The column holding the name and the detail
  static inline lv_obj_t *_name[TilesState::MAX_TILES] = {};
  static inline lv_obj_t *_detail[TilesState::MAX_TILES] = {};
  static inline bool _landscape = false;
  static inline int _density = 0; // The grid as laid out; 0 before the first show()

  static void _layout(int density);
  static void _tile_clicked(lv_event_t *event);
  static void _tile_held(lv_event_t *event);
};

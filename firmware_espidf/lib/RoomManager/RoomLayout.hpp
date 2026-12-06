#pragma once
// A room's layout and its tiles' state, as RoomManager holds them (ROOM_PAGES_CONTRACT.md sections 2 and 3).
// Plain C++, no protobuf and no ESP-IDF: the pages (OverviewPage, TilesPage) read these, and the views
// never see them.
#include <cstdint>
#include <string>
#include <vector>

// The numbers are NSPanelRoomLayout.Tile.Kind's.
enum class RoomTileKind : uint8_t {
  UNSPECIFIED = 0,
  LIGHT = 1,
  SWITCH = 2,
  BUTTON = 3,
  MEDIA_PLAYER = 4,
  COVER = 5,
  THERMOSTAT = 6,
  SCENE = 7,
  TODO = 8,
};

struct RoomTile {
  RoomTileKind kind = RoomTileKind::UNSPECIFIED;
  int32_t id = 0;              // Entity id; scene id for SCENE
  std::string name;
  std::string state_topic;     // The tile's NSPanelEntityState topic; empty for BUTTON and SCENE
  bool can_save = false;       // SCENE only: an NSPM scene, which a hold saves (SaveScene)
  bool operator==(const RoomTile &) const = default;
};

// Never changed once built: RoomManager hands out shared_ptr<const RoomLayout>.
struct RoomLayout {
  int32_t room_id = 0;
  int density = 6;             // Tiles per page: 4, 6 or 8
  std::string group_a_name;
  std::string group_b_name;
  std::vector<RoomTile> tiles; // In room order
  bool operator==(const RoomLayout &) const = default;

  // Tiles a page holds, whatever the manager sent.
  int tiles_per_page() const { return density == 4 || density == 8 ? density : 6; }
  int tile_pages() const { return ((int)tiles.size() + tiles_per_page() - 1) / tiles_per_page(); }
};

// What a tile's state topic last said. `known` is false until the first state arrives (and for good on
// tiles with no topic: the pages treat BUTTON and SCENE as always known).
struct RoomTileState {
  bool known = false;
  bool on = false;             // Light and switch: state. Cover: open or opening. Media: playing or buffering. Thermostat: never
  std::string detail;          // "70%", "Off", "Playing", "Open 40%", "68°"; "" for none

  // The rest is for the overview's rows (F4).
  int media_state = 0;         // NSPanelEntityState.MediaPlayer.PlaybackState as a number; 4 is PLAYING
  int64_t media_changed_us = 0; // When media_state last changed (esp_timer); 0 for the first state seen
  std::string media_title;
  std::string media_artist;
  int cover_state = 0;         // NSPanelEntityState.Cover.CoverState as a number; 1 is OPEN
  int cover_position = -1;     // 0 closed to 100 open, -1 when the cover does not report it
  bool has_current_temperature = false;
  float current_temperature = 0;
  float set_temperature = 0;
  std::string thermostat_mode; // The option named "mode" (any case), else the first option; "" if none
  char thermostat_mode_icon = 0; // That option's current_icon glyph (the HMI icon font's); 0 if none
  float step_size = 0;         // The thermostat's setpoint step; 0 when the manager sent none
  int todo_open = 0;           // To-do list: items still to do (0 when unavailable)
  std::string todo_next;       // To-do list: the first open item's summary in HA's order, cut to 64 bytes on a UTF-8 boundary; "" if none

  bool operator==(const RoomTileState &) const = default;
};

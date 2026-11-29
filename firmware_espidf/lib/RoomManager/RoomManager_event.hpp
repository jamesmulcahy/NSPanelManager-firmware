#pragma once

#include <esp_event.h>

ESP_EVENT_DECLARE_BASE(ROOMMANAGER_EVENT);

enum roommanager_event_t {
  HOME_PAGE_UPDATED,
  HOME_PAGE_ALL_ROOMS_UPDATED,
  ROOM_ENTITIES_PAGE_UPDATED,
  ROOM_NAMES_UPDATED, // room_names() has more, or other, names
  ROOM_LAYOUT_UPDATED, // get_layout() changed: the room's layout arrived or changed, or the room changed (no layout until it arrives)
  ROOM_TILE_UPDATED,   // One tile's state changed; event_data is its index in the layout (int32_t, copied)
};
#pragma once
// What the overview's media, covers and climate rows take from the room's tiles (ROOM_PAGES_CONTRACT.md
// section 2). Plain C++, so the rules have host tests (test/host/room_rows).
#include "RoomLayout.hpp"
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace room_rows {

// NSPanelEntityState.MediaPlayer.PlaybackState
constexpr int MEDIA_PLAYING = 4;
constexpr int MEDIA_BUFFERING = 6;

// NSPanelEntityState.Cover.CoverState
constexpr int COVER_OPEN = 1;
constexpr int COVER_CLOSED = 2;
constexpr int COVER_OPENING = 3;
constexpr int COVER_CLOSING = 4;

// The order is OverviewCovers::State's.
enum class CoversAggregate { UNKNOWN, OPEN, CLOSED, OPENING, CLOSING, MIXED };

/**
 * The room's covers as one state: any cover moving gives OPENING or CLOSING (the direction most covers move,
 * a tie gives OPENING); else all OPEN is OPEN, all CLOSED is CLOSED, anything else MIXED. Covers not yet
 * known, unknown or unavailable are skipped; with none left the result is UNKNOWN.
 */
inline CoversAggregate aggregate_covers(const std::vector<RoomTile> &tiles, const std::vector<RoomTileState> &states) {
  int open = 0, closed = 0, opening = 0, closing = 0;
  for (size_t i = 0; i < tiles.size() && i < states.size(); i++) {
    if (tiles[i].kind != RoomTileKind::COVER || !states[i].known) {
      continue;
    }
    switch (states[i].cover_state) {
    case COVER_OPEN: open++; break;
    case COVER_CLOSED: closed++; break;
    case COVER_OPENING: opening++; break;
    case COVER_CLOSING: closing++; break;
    default: break; // Unknown, unavailable
    }
  }
  if (opening + closing > 0) {
    return opening >= closing ? CoversAggregate::OPENING : CoversAggregate::CLOSING;
  }
  if (open + closed == 0) {
    return CoversAggregate::UNKNOWN;
  }
  return closed == 0 ? CoversAggregate::OPEN : open == 0 ? CoversAggregate::CLOSED : CoversAggregate::MIXED;
}

inline int count_covers(const std::vector<RoomTile> &tiles) {
  int count = 0;
  for (const RoomTile &tile : tiles) {
    count += tile.kind == RoomTileKind::COVER ? 1 : 0;
  }
  return count;
}

/**
 * The media player the row shows: the first one (in layout order) that is playing or buffering, else the
 * first media player tile. -1 when the room has none.
 */
inline int pick_media(const std::vector<RoomTile> &tiles, const std::vector<RoomTileState> &states) {
  int first = -1;
  for (size_t i = 0; i < tiles.size(); i++) {
    if (tiles[i].kind != RoomTileKind::MEDIA_PLAYER) {
      continue;
    }
    if (first < 0) {
      first = (int)i;
    }
    if (i < states.size() && states[i].known && (states[i].media_state == MEDIA_PLAYING || states[i].media_state == MEDIA_BUFFERING)) {
      return (int)i;
    }
  }
  return first;
}

/**
 * The thermostat the row shows: the first thermostat tile in layout order. -1 when the room has none.
 */
inline int pick_climate(const std::vector<RoomTile> &tiles) {
  for (size_t i = 0; i < tiles.size(); i++) {
    if (tiles[i].kind == RoomTileKind::THERMOSTAT) {
      return (int)i;
    }
  }
  return -1;
}

/**
 * A temperature with the degree sign: whole degrees as "71°", else one decimal ("20.5°").
 */
inline std::string temperature_text(float value) {
  char text[24];
  if (std::fabs(value - std::round(value)) < 0.05f) {
    std::snprintf(text, sizeof(text), "%d\xC2\xB0", (int)std::lround(value));
  } else {
    std::snprintf(text, sizeof(text), "%.1f\xC2\xB0", value);
  }
  return text;
}

} // namespace room_rows

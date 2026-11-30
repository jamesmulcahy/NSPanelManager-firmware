// The overview's media, covers and climate rows' rules (lib/RoomManager/RoomRows.hpp).
// Plain C++: test/host/room_rows/build.sh compiles and runs it.

#include "RoomRows.hpp"

#include <cstdio>

using namespace room_rows;

static int failures = 0;

#define CHECK(cond)                                              \
  do {                                                           \
    if (!(cond)) {                                               \
      std::printf("%s:%d: CHECK(%s) failed\n", __FILE__, __LINE__, #cond); \
      failures++;                                                \
    }                                                            \
  } while (0)

static RoomTile tile(RoomTileKind kind) {
  RoomTile t;
  t.kind = kind;
  return t;
}

static RoomTileState cover(int state) {
  RoomTileState s;
  s.known = true;
  s.cover_state = state;
  return s;
}

static CoversAggregate aggregate(const std::vector<int> &cover_states) {
  std::vector<RoomTile> tiles;
  std::vector<RoomTileState> states;
  tiles.push_back(tile(RoomTileKind::LIGHT)); // Other kinds are ignored
  states.push_back(RoomTileState{});
  for (int state : cover_states) {
    tiles.push_back(tile(RoomTileKind::COVER));
    states.push_back(cover(state));
  }
  return aggregate_covers(tiles, states);
}

static void covers() {
  CHECK(aggregate({COVER_OPEN, COVER_OPEN}) == CoversAggregate::OPEN);
  CHECK(aggregate({COVER_CLOSED, COVER_CLOSED}) == CoversAggregate::CLOSED);
  CHECK(aggregate({COVER_OPEN, COVER_CLOSED}) == CoversAggregate::MIXED);
  CHECK(aggregate({COVER_OPEN}) == CoversAggregate::OPEN);
  // Moving beats everything, by the direction most move; a tie opens.
  CHECK(aggregate({COVER_OPENING, COVER_CLOSED}) == CoversAggregate::OPENING);
  CHECK(aggregate({COVER_CLOSING, COVER_OPEN}) == CoversAggregate::CLOSING);
  CHECK(aggregate({COVER_CLOSING, COVER_CLOSING, COVER_OPENING}) == CoversAggregate::CLOSING);
  CHECK(aggregate({COVER_OPENING, COVER_CLOSING}) == CoversAggregate::OPENING);
  // Unknown (0) and unavailable (5) are skipped
  CHECK(aggregate({COVER_OPEN, 5}) == CoversAggregate::OPEN);
  CHECK(aggregate({COVER_CLOSED, 0, 5}) == CoversAggregate::CLOSED);
  CHECK(aggregate({0, 5}) == CoversAggregate::UNKNOWN);
  CHECK(aggregate({}) == CoversAggregate::UNKNOWN);

  // A cover whose state has not arrived is skipped too
  std::vector<RoomTile> tiles = {tile(RoomTileKind::COVER), tile(RoomTileKind::COVER)};
  std::vector<RoomTileState> states = {cover(COVER_CLOSED), RoomTileState{}};
  CHECK(aggregate_covers(tiles, states) == CoversAggregate::CLOSED);
  CHECK(count_covers(tiles) == 2);
}

static void media() {
  std::vector<RoomTile> tiles = {tile(RoomTileKind::LIGHT), tile(RoomTileKind::MEDIA_PLAYER), tile(RoomTileKind::MEDIA_PLAYER),
                                 tile(RoomTileKind::MEDIA_PLAYER)};
  std::vector<RoomTileState> states(4);
  CHECK(pick_media(tiles, states) == 1); // None playing: the first
  states[2].known = true;
  states[2].media_state = 5; // Paused
  CHECK(pick_media(tiles, states) == 1);
  states[3].known = true;
  states[3].media_state = MEDIA_BUFFERING;
  CHECK(pick_media(tiles, states) == 3);
  states[2].media_state = MEDIA_PLAYING;
  CHECK(pick_media(tiles, states) == 2); // The first playing one
  CHECK(pick_media({tile(RoomTileKind::LIGHT)}, states) == -1);
  CHECK(pick_media({}, {}) == -1);
}

static void climate() {
  CHECK(pick_climate({tile(RoomTileKind::LIGHT)}) == -1);
  CHECK(pick_climate({tile(RoomTileKind::LIGHT), tile(RoomTileKind::THERMOSTAT), tile(RoomTileKind::THERMOSTAT)}) == 1);
  CHECK(temperature_text(71.0f) == "71\xC2\xB0");
  CHECK(temperature_text(70.6f) == "70.6\xC2\xB0");
  CHECK(temperature_text(20.5f) == "20.5\xC2\xB0");
}

int main() {
  covers();
  media();
  climate();
  if (failures != 0) {
    std::printf("%d failure(s)\n", failures);
    return 1;
  }
  std::printf("room_rows: all passed\n");
  return 0;
}

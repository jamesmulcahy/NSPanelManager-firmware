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

static RoomTileState media_state(int state, int64_t changed_us) {
  RoomTileState one;
  one.known = true;
  one.media_state = state;
  one.media_changed_us = changed_us;
  return one;
}

static void media() {
  std::vector<RoomTile> tiles = {tile(RoomTileKind::LIGHT), tile(RoomTileKind::MEDIA_PLAYER), tile(RoomTileKind::MEDIA_PLAYER),
                                 tile(RoomTileKind::MEDIA_PLAYER)};
  std::vector<RoomTileState> states(4);
  CHECK(pick_media(tiles, states) == 1); // None known: the first
  states[1] = media_state(MEDIA_OFF, 0);
  CHECK(pick_media(tiles, states) == 1); // None active: the first
  states[2] = media_state(MEDIA_PAUSED, 0);
  CHECK(pick_media(tiles, states) == 2); // Paused is active
  states[3] = media_state(MEDIA_BUFFERING, 0);
  CHECK(pick_media(tiles, states) == 3); // No history: playing or buffering beats paused
  states[2].media_state = MEDIA_PLAYING;
  CHECK(pick_media(tiles, states) == 2); // No history, both playing: layout order
  CHECK(pick_media({tile(RoomTileKind::LIGHT)}, states) == -1);
  CHECK(pick_media({}, {}) == -1);

  // The Lounge: the matrix (first) plays, the receiver reports playing whenever it is on, then the matrix is paused.
  std::vector<RoomTile> lounge = {tile(RoomTileKind::MEDIA_PLAYER), tile(RoomTileKind::MEDIA_PLAYER)};
  std::vector<RoomTileState> now = {media_state(MEDIA_IDLE, 0), media_state(MEDIA_OFF, 0)};
  now[1] = media_state(MEDIA_PLAYING, 100);                                  // Receiver on
  CHECK(pick_media(lounge, now) == 1);
  now[0] = media_state(MEDIA_PLAYING, 200); // Matrix plays
  CHECK(pick_media(lounge, now) == 0);
  now[0] = media_state(MEDIA_PAUSED, 300); // Matrix paused: it stays
  CHECK(pick_media(lounge, now) == 0);
  now[1] = media_state(MEDIA_OFF, 400); // Receiver off: still the matrix
  CHECK(pick_media(lounge, now) == 0);
  now[1] = media_state(MEDIA_PLAYING, 500); // Receiver back on: the most recent change wins
  CHECK(pick_media(lounge, now) == 1);
  now[0] = media_state(MEDIA_IDLE, 600); // Matrix idle: not active
  CHECK(pick_media(lounge, now) == 1);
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

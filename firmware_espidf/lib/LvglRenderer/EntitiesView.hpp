#pragma once
#include <lvgl.h>
#include <string>
#include <vector>

// A grid of slots under a header with back, previous and next: a media player's sources
// (lib/Pages/MediaSourcePage, which shows text-only slots). The grid follows the slot count and the
// screen's shape.

struct EntitySlot {
  std::string name;
  const char *icon = NULL; // An NSPM_ICON_*; NULL for a text-only slot (media sources)
  bool on = false;         // Icon (or, text-only, the name) in amber
  bool empty = true;       // Nothing configured in this slot: not drawn
};

struct EntitiesState {
  static constexpr int MAX_SLOTS = 12;
  std::string header;           // "Favorites", "Input"
  int size = 4;                 // 4, 8 or 12, as the manager's page type
  EntitySlot slots[MAX_SLOTS];
  bool can_prev = true;         // Header buttons
  bool can_next = true;
};

class EntitiesView {
public:
  enum class Action { BACK, PREV, NEXT, SLOT };
  static inline void (*on_action)(Action action, int32_t slot) = nullptr;

  static void build(lv_obj_t *parent, bool landscape);
  static void show(const EntitiesState &state);

private:
  static void _layout(int size);

  static inline bool _landscape = false;
  static inline int _size = 0;
  static inline int _columns = 1;
  static inline lv_obj_t *_title = NULL;
  static inline lv_obj_t *_prev = NULL;
  static inline lv_obj_t *_next = NULL;
  static inline lv_obj_t *_grid = NULL;
  static inline lv_obj_t *_tiles[EntitiesState::MAX_SLOTS] = {};
};

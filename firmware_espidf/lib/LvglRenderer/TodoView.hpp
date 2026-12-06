#pragma once
#include <lvgl.h>
#include <string>

// LVGL view of a to-do list (TODO_CONTRACT.md section 5): a back arrow, the list's name and "3 left" /
// "All done" on top, then big rows (a checkbox and the summary, the whole row is the tap target) and, when
// the list has more than one page, a "1/2" strip with previous / next. Paged, never scrolled: the
// controller (TodoPage) pages the items with rows_per_page() and passes this page's rows. Pure LVGL, no
// firmware headers.

struct TodoItemState {
  std::string uid;
  std::string summary;    // Full text; wraps (up to 2 lines), never cut mid-word by the view
  bool completed = false; // What the row shows: ticked and greyed. A pending row shows the value it is changing to.
  bool pending = false;   // Tapped, waiting for the manager's state: drawn as the new value, dimmed
};

struct TodoState {
  std::string name;              // "Oliver's Routine"
  bool available = true;         // false: "Unavailable", no rows
  int open_count = 0;
  int page = 0, page_count = 1;  // The controller pages (no scrolling); the view shows "1/2" + prev/next when > 1
  int count = 0;                 // Rows on this page
  static constexpr int MAX_ROWS = 6;
  TodoItemState rows[MAX_ROWS];  // This page's rows, open items first, then completed (greyed, ticked)
  std::string empty_text;        // Shown when there are no items at all: "Nothing to do"
};

class TodoView {
public:
  enum class Action { BACK, ITEM /* value: row index on this page */, PREV_PAGE, NEXT_PAGE };
  static inline void (*on_action)(Action action, int32_t value) = nullptr;
  static void build(lv_obj_t *parent, bool landscape);
  static void show(const TodoState &state);
  static int rows_per_page(bool landscape); // What fits: the controller pages with it (<= MAX_ROWS)

private:
  static inline lv_obj_t *_title = NULL;
  static inline lv_obj_t *_left = NULL;
  static inline lv_obj_t *_rows = NULL;
  static inline lv_obj_t *_row[TodoState::MAX_ROWS] = {};
  static inline lv_obj_t *_box[TodoState::MAX_ROWS] = {};
  static inline lv_obj_t *_tick[TodoState::MAX_ROWS] = {};
  static inline lv_obj_t *_text[TodoState::MAX_ROWS] = {};
  static inline lv_obj_t *_empty = NULL;
  static inline lv_obj_t *_pager = NULL;
  static inline lv_obj_t *_prev = NULL;
  static inline lv_obj_t *_next = NULL;
  static inline lv_obj_t *_page = NULL;
};

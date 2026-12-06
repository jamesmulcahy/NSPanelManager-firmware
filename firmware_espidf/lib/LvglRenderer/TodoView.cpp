#include "TodoView.hpp"
#include "Theme.hpp"
#include "Ui.hpp"

#include <cstdio>

static void emit(TodoView::Action action, int32_t value) {
  if (TodoView::on_action != nullptr) {
    TodoView::on_action(action, value);
  }
}

static void clicked(lv_event_t *event) { emit((TodoView::Action)(intptr_t)lv_event_get_user_data(event), 0); }
static void row_clicked(lv_event_t *event) { emit(TodoView::Action::ITEM, (int32_t)(intptr_t)lv_event_get_user_data(event)); }

// Row and layout metrics, in NSPanel pixels (Theme::px scales them). A row is at least 56 px tall, so a
// child's finger finds it; the rows share what is left under the header and above the page strip.
static int32_t row_gap() { return Theme::px(6); }
static int32_t strip_height() { return Theme::px(44); }
static int32_t rows_area(bool landscape) {
  // page_root: margins SPACE_M all round and a gap SPACE_M between the header, the rows and the strip.
  return Theme::usable_height(landscape) - 2 * Theme::SPACE_M - Theme::px(44) - strip_height() - 2 * Theme::SPACE_M;
}

int TodoView::rows_per_page(bool landscape) {
  int n = (rows_area(landscape) + row_gap()) / (Theme::px(56) + row_gap());
  return n < 1 ? 1 : n > TodoState::MAX_ROWS ? TodoState::MAX_ROWS : n;
}

void TodoView::build(lv_obj_t *parent, bool landscape) {
  Ui::Header header = Ui::header(parent, true, false);
  _title = header.title;
  lv_obj_add_event_cb(header.back, clicked, LV_EVENT_CLICKED, (void *)(intptr_t)Action::BACK);
  _left = Theme::label(header.right, "", Theme::body_font(), Theme::muted());
  lv_obj_set_style_pad_right(_left, Theme::SPACE_M, 0);

  _rows = Theme::group(parent, LV_FLEX_FLOW_COLUMN);
  lv_obj_set_width(_rows, lv_pct(100));
  lv_obj_set_flex_grow(_rows, 1);
  lv_obj_set_style_pad_all(_rows, 0, 0);
  lv_obj_set_style_pad_gap(_rows, row_gap(), 0);
  const int n = rows_per_page(landscape);
  const int32_t row_h = (rows_area(landscape) - (n - 1) * row_gap()) / n;
  const lv_font_t *font = Theme::title_font();
  for (int i = 0; i < TodoState::MAX_ROWS; i++) {
    lv_obj_t *row = Ui::tile(_rows, NSPM_ICON_CHECK, 24, "", true);
    _row[i] = row;
    lv_obj_set_size(row, lv_pct(100), row_h);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_hor(row, Theme::SPACE_L, 0);
    lv_obj_set_style_pad_gap(row, Theme::SPACE_L, 0);
    // The checkbox: the tile's icon (the tick) inside a rounded square.
    lv_obj_t *box = lv_obj_create(row);
    lv_obj_remove_style_all(box);
    lv_obj_remove_flag(box, (lv_obj_flag_t)(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));
    lv_obj_set_size(box, Theme::px(34), Theme::px(34));
    lv_obj_set_style_radius(box, Theme::RADIUS_INSET, 0);
    lv_obj_set_style_border_width(box, Theme::px(3), 0);
    lv_obj_set_style_border_color(box, Theme::muted(), 0);
    lv_obj_set_style_bg_opa(box, LV_OPA_TRANSP, 0);
    _box[i] = box;
    lv_obj_t *tick = Ui::tile_icon(row);
    lv_obj_set_parent(tick, box);
    lv_obj_center(tick);
    _tick[i] = tick;
    lv_obj_move_to_index(box, 0);
    // The summary wraps to two lines, then dots; whole words wrap, as LVGL breaks at spaces.
    lv_obj_t *text = Ui::tile_label(row);
    _text[i] = text;
    lv_obj_set_style_text_font(text, font, 0);
    lv_obj_set_style_text_align(text, LV_TEXT_ALIGN_LEFT, 0);
    lv_label_set_long_mode(text, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_width(text, 0);
    lv_obj_set_flex_grow(text, 1);
    lv_obj_set_height(text, LV_SIZE_CONTENT);
    lv_obj_set_style_max_height(text, 2 * lv_font_get_line_height(font), 0);
    lv_obj_add_event_cb(row, row_clicked, LV_EVENT_CLICKED, (void *)(intptr_t)i);
    lv_obj_add_flag(row, LV_OBJ_FLAG_HIDDEN);
  }
  _empty = Theme::label(_rows, "", font, Theme::muted());
  lv_obj_set_width(_empty, lv_pct(100));
  lv_obj_set_style_text_align(_empty, LV_TEXT_ALIGN_CENTER, 0);
  lv_obj_set_style_pad_top(_empty, Theme::px(40), 0);
  lv_obj_add_flag(_empty, LV_OBJ_FLAG_HIDDEN);

  // The page strip. Always taking its room (rows_per_page counts on it), drawn only with several pages.
  _pager = Theme::card(parent);
  lv_obj_set_size(_pager, lv_pct(100), strip_height());
  lv_obj_set_flex_flow(_pager, LV_FLEX_FLOW_ROW);
  lv_obj_set_flex_align(_pager, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
  lv_obj_set_style_pad_all(_pager, Theme::SPACE_XS, 0);
  _prev = Ui::icon_button(_pager, NSPM_ICON_CHEVRON_LEFT, 24);
  _page = Theme::label(_pager, "", Theme::title_font(), Theme::text());
  _next = Ui::icon_button(_pager, NSPM_ICON_CHEVRON_RIGHT, 24);
  lv_obj_add_event_cb(_prev, clicked, LV_EVENT_CLICKED, (void *)(intptr_t)Action::PREV_PAGE);
  lv_obj_add_event_cb(_next, clicked, LV_EVENT_CLICKED, (void *)(intptr_t)Action::NEXT_PAGE);
}

void TodoView::show(const TodoState &state) {
  Ui::set_text(_title, state.name);
  const bool items = state.available && state.count > 0;
  std::string left;
  lv_color_t left_color = Theme::muted();
  if (state.available && (items || state.open_count > 0)) {
    left = state.open_count > 0 ? std::to_string(state.open_count) + " left" : "All done";
    left_color = state.open_count > 0 ? Theme::text() : Theme::good();
  }
  Ui::set_text(_left, left);
  Ui::set_text_color(_left, left_color);
  for (int i = 0; i < TodoState::MAX_ROWS; i++) {
    const bool shown = items && i < state.count;
    Ui::set_visible(_row[i], shown);
    if (!shown) {
      continue;
    }
    const TodoItemState &item = state.rows[i];
    const bool done = item.completed;
    Ui::set_text(_text[i], item.summary);
    Ui::set_text_color(_text[i], done ? Theme::muted() : Theme::text());
    // Done: a filled box with a tick, greyed. Open: an empty box. Pending: the same, dimmed.
    lv_obj_set_style_bg_opa(_box[i], done ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
    lv_obj_set_style_bg_color(_box[i], Theme::track(), 0);
    lv_obj_set_style_border_color(_box[i], done ? Theme::muted() : Theme::text(), 0);
    Ui::set_visible(_tick[i], done);
    Ui::set_text_color(_tick[i], Theme::muted());
    lv_obj_set_style_opa(_row[i], item.pending ? LV_OPA_50 : LV_OPA_COVER, 0);
  }
  const bool nothing = !state.available || state.count <= 0;
  Ui::set_visible(_empty, nothing);
  Ui::set_text(_empty, !state.available ? std::string("Unavailable") : state.empty_text);
  const bool paged = state.available && state.page_count > 1;
  Ui::set_visible(_pager, paged);
  if (paged) {
    char text[16];
    snprintf(text, sizeof(text), "%d/%d", state.page + 1, state.page_count);
    Ui::set_text(_page, text);
    Ui::set_enabled(_prev, state.page > 0);
    Ui::set_enabled(_next, state.page + 1 < state.page_count);
  }
}

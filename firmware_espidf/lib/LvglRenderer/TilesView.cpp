#include "TilesView.hpp"
#include "Theme.hpp"
#include "Ui.hpp"

// Defined here, not `static inline` in the header: see check_static_init.py.
RoomChrome TilesView::_chrome;

static void emit(TilesView::Action action, int32_t value) {
  if (TilesView::on_action != nullptr) {
    TilesView::on_action(action, value);
  }
}

void TilesView::_tile_clicked(lv_event_t *event) {
  if (!RoomChrome::swiped(is_swipe)) {
    emit(Action::TILE, (int32_t)(intptr_t)lv_event_get_user_data(event));
  }
}

void TilesView::_tile_held(lv_event_t *event) {
  if (!RoomChrome::swiped(is_swipe)) {
    emit(Action::TILE_LONG, (int32_t)(intptr_t)lv_event_get_user_data(event));
  }
}

void TilesView::_tile_released(lv_event_t *event) {
  emit(Action::TILE_RELEASED, (int32_t)(intptr_t)lv_event_get_user_data(event));
}

void TilesView::build(lv_obj_t *parent, bool landscape) {
  _landscape = landscape;
  _save_shown = -1;
  _density = 0;
  _chrome.on_action = [](RoomChrome::Action action) {
    emit(action == RoomChrome::Action::PREV_ROOM   ? Action::PREV_ROOM
         : action == RoomChrome::Action::NEXT_ROOM ? Action::NEXT_ROOM
         : action == RoomChrome::Action::MENU      ? Action::MENU
                                                   : Action::ROOM_PICKER,
         0);
  };
  _chrome.on_select_room = [](int index) { emit(Action::SELECT_ROOM, index); };
  _chrome.is_swipe = []() { return is_swipe != nullptr && is_swipe(); };
  lv_obj_t *body = _chrome.build(parent, landscape);

  _grid = Ui::fill(body, LV_FLEX_FLOW_ROW);
  lv_obj_set_layout(_grid, LV_LAYOUT_GRID);
  lv_obj_set_style_pad_gap(_grid, Theme::SPACE_M, 0);
  for (int i = 0; i < TilesState::MAX_TILES; i++) {
    lv_obj_t *tile = Ui::tile(_grid, "", 40, "", false);
    _tile[i] = tile;
    _icon[i] = Ui::tile_icon(tile);
    _name[i] = Ui::tile_label(tile);
    // The name and the detail in one column, so a tile can put its icon beside them.
    _text[i] = Theme::group(tile, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_gap(_text[i], 0, 0);
    lv_obj_set_flex_align(_text[i], LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_remove_flag(_text[i], LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_parent(_name[i], _text[i]);
    _detail[i] = Theme::label(_text[i], "", Theme::body_font(), Theme::muted());
    lv_label_set_long_mode(_detail[i], LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_height(_detail[i], lv_font_get_line_height(Theme::body_font()));
    lv_obj_add_event_cb(tile, _tile_clicked, LV_EVENT_SHORT_CLICKED, (void *)(intptr_t)i);
    lv_obj_add_event_cb(tile, _tile_held, LV_EVENT_LONG_PRESSED, (void *)(intptr_t)i);
    lv_obj_add_event_cb(tile, _tile_released, LV_EVENT_RELEASED, (void *)(intptr_t)i);
    lv_obj_add_event_cb(tile, _tile_released, LV_EVENT_PRESS_LOST, (void *)(intptr_t)i); // A hold that became a swipe ends too
    // The save bar, as EntitiesView's: across the tile's foot, over its content, taking no part in its layout.
    lv_obj_t *bar = lv_bar_create(tile);
    _save[i] = bar;
    lv_obj_remove_style_all(bar);
    lv_obj_add_flag(bar, (lv_obj_flag_t)(LV_OBJ_FLAG_FLOATING | LV_OBJ_FLAG_HIDDEN));
    lv_obj_remove_flag(bar, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_size(bar, lv_pct(100), Theme::px(6));
    lv_obj_align(bar, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_set_style_radius(bar, Theme::RADIUS_BAR, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_bg_color(bar, Theme::track(), LV_PART_MAIN);
    lv_obj_set_style_radius(bar, Theme::RADIUS_BAR, LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(bar, Theme::on(), LV_PART_INDICATOR);
    lv_bar_set_value(bar, 0, LV_ANIM_OFF);
    lv_obj_add_flag(tile, LV_OBJ_FLAG_HIDDEN);
  }
}

// The grid for a density, and how a tile fills its cell. Portrait: 2 columns (4 = 2x2, 6 = 2x3,
// 8 = 2x4); landscape: 2x2, 3x2, 4x2. Cells are fr units, so a short last page keeps their size.
// A tile puts its icon over its text where the cell is tall enough for both (40 px icons on 4 and 6,
// 24 px ones on landscape's narrow cells), and beside it where it is not (portrait 8, landscape 4).
void TilesView::_layout(int density) {
  if (density == _density) {
    return;
  }
  _density = density;
  const bool landscape = _landscape;
  const int columns = landscape ? (density <= 4 ? 2 : density <= 6 ? 3 : 4) : 2;
  const int rows = landscape ? 2 : density / 2;
  static int32_t column_dsc[5], row_dsc[5];
  for (int i = 0; i < columns; i++) {
    column_dsc[i] = LV_GRID_FR(1);
  }
  column_dsc[columns] = LV_GRID_TEMPLATE_LAST;
  for (int i = 0; i < rows; i++) {
    row_dsc[i] = LV_GRID_FR(1);
  }
  row_dsc[rows] = LV_GRID_TEMPLATE_LAST;
  lv_obj_set_grid_dsc_array(_grid, column_dsc, row_dsc);

  const bool beside = landscape ? density <= 4 : density >= 8;
  const bool big_icon = landscape ? density <= 4 : density <= 6;
  const lv_font_t *name_font = !landscape && density <= 4 ? Theme::title_font() : Theme::body_font();
  for (int i = 0; i < TilesState::MAX_TILES; i++) {
    lv_obj_t *tile = _tile[i];
    if (i < density) {
      lv_obj_set_grid_cell(tile, LV_GRID_ALIGN_STRETCH, i % columns, 1, LV_GRID_ALIGN_STRETCH, i / columns, 1);
    }
    lv_obj_set_flex_flow(tile, beside ? LV_FLEX_FLOW_ROW : LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(tile, beside ? LV_FLEX_ALIGN_START : LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_left(tile, beside ? Theme::SPACE_L : Theme::px(6), 0);
    lv_obj_set_style_pad_right(tile, Theme::px(6), 0);
    lv_obj_set_style_pad_gap(tile, beside ? Theme::SPACE_M : Theme::SPACE_XS, 0);
    Ui::set_font(_icon[i], Theme::icon_font(big_icon ? 40 : 24));
    // The name wraps to two lines, then dots (a height limit, not a fixed height, so one line stays one).
    lv_obj_t *name = _name[i];
    lv_obj_set_style_text_font(name, name_font, 0);
    lv_obj_set_width(name, lv_pct(100));
    lv_obj_set_height(name, LV_SIZE_CONTENT);
    lv_obj_set_style_max_height(name, 2 * lv_font_get_line_height(name_font), 0);
    lv_obj_set_style_text_align(name, beside ? LV_TEXT_ALIGN_LEFT : LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_align(_detail[i], beside ? LV_TEXT_ALIGN_LEFT : LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_width(_detail[i], lv_pct(100));
    lv_obj_t *text = _text[i];
    lv_obj_set_flex_align(text, beside ? LV_FLEX_ALIGN_CENTER : LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, beside ? LV_FLEX_ALIGN_START : LV_FLEX_ALIGN_CENTER);
    if (beside) {
      lv_obj_set_width(text, 0);
      lv_obj_set_flex_grow(text, 1);
    } else {
      lv_obj_set_width(text, lv_pct(100));
      lv_obj_set_flex_grow(text, 0);
    }
  }
}

void TilesView::show_tile(int index, const TileState &tile) {
  if (index < 0 || index >= TilesState::MAX_TILES || _tile[index] == NULL) {
    return;
  }
  lv_obj_t *t = _tile[index];
  Ui::set_own_sound(t, tile.kind == TileState::Kind::SCENE); // The host raises the scene sound for a tap on a scene
  // Unknown (the state has not arrived) is neutral: dimmed, with nothing to claim "off".
  const bool known = tile.known;
  Ui::set_tile_on(t, known && tile.on);
  Ui::set_text(_icon[index], tile.icon != NULL ? tile.icon : "");
  Ui::set_visible(_icon[index], tile.icon != NULL);
  Ui::set_text_color(_icon[index], !known ? Theme::disabled() : tile.on ? Theme::on() : Theme::text());
  Ui::set_text(_name[index], tile.name);
  Ui::set_text_color(_name[index], known ? Theme::text() : Theme::muted());
  Ui::set_text_color(_detail[index], tile.on ? Theme::text() : Theme::muted()); // Muted grey is lost on the on tint
  Ui::set_text(_detail[index], known ? tile.detail : std::string());
  Ui::set_visible(_detail[index], known && !tile.detail.empty());
}

void TilesView::show_save(int index, int progress) {
  if (index < 0 || index >= TilesState::MAX_TILES || progress < 0) {
    index = -1;
  }
  if (_save_shown >= 0 && _save_shown != index && _save[_save_shown] != NULL) {
    Ui::set_visible(_save[_save_shown], false);
  }
  _save_shown = index;
  if (index >= 0 && _save[index] != NULL) {
    Ui::set_bar(_save[index], progress > 100 ? 100 : progress);
    Ui::set_visible(_save[index], true);
  }
}

void TilesView::show(const TilesState &state) {
  _chrome.show(state.chrome);
  _layout(state.density == 4 || state.density == 8 ? state.density : 6);
  const int count = state.count < 0 ? 0 : state.count > _density ? _density : state.count;
  for (int i = 0; i < TilesState::MAX_TILES; i++) {
    // Cells past the last tile keep their size but draw nothing.
    Ui::set_visible(_tile[i], i < count);
    if (i < count) {
      show_tile(i, state.tiles[i]);
    }
  }
  show_save(state.save_index < count ? state.save_index : -1, state.save_progress);
}

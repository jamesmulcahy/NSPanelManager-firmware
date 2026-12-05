#include "RoomChrome.hpp"
#include "Background.hpp"
#include "Theme.hpp"
#include "Ui.hpp"
#include <cstdio>

bool RoomChrome::swiped(bool (*hook)()) {
  lv_indev_t *indev = lv_indev_active();
  return (indev != NULL && lv_indev_get_gesture_dir(indev) != LV_DIR_NONE) || (hook != nullptr && hook());
}

// The arrows and the menu: the chrome is the event's user data, the button its target.
void RoomChrome::_clicked(lv_event_t *event) {
  RoomChrome *chrome = (RoomChrome *)lv_event_get_user_data(event);
  lv_obj_t *button = (lv_obj_t *)lv_event_get_target(event);
  if (chrome->on_action == nullptr || swiped(chrome->is_swipe)) {
    return;
  }
  chrome->on_action(button == chrome->_prev ? Action::PREV_ROOM : button == chrome->_next ? Action::NEXT_ROOM : Action::MENU);
}

// The room list, as HomeView's: a transparent layer under it takes the tap outside it, so that tap
// only closes the list (the dropdown closes on defocus, which needs input groups this UI does not use).
void RoomChrome::_picker_event(lv_event_t *event) {
  RoomChrome *chrome = (RoomChrome *)lv_event_get_user_data(event);
  lv_obj_t *picker = (lv_obj_t *)lv_event_get_current_target(event);
  switch (lv_event_get_code(event)) {
  case LV_EVENT_READY: {
    lv_obj_t *catcher = lv_obj_create(lv_obj_get_screen(picker));
    lv_obj_remove_style_all(catcher);
    lv_obj_add_flag(catcher, (lv_obj_flag_t)(LV_OBJ_FLAG_IGNORE_LAYOUT | LV_OBJ_FLAG_FLOATING));
    lv_obj_set_size(catcher, lv_pct(100), lv_pct(100));
    lv_obj_add_event_cb(catcher, [](lv_event_t *e) { lv_dropdown_close((lv_obj_t *)lv_event_get_user_data(e)); }, LV_EVENT_CLICKED, picker);
    lv_obj_move_foreground(lv_dropdown_get_list(picker));
    chrome->_catcher = catcher;
    Ui::popup_open = true; // No swipe-down menu while the list scrolls
    if (chrome->on_action != nullptr) {
      chrome->on_action(Action::ROOM_PICKER);
    }
    break;
  }
  case LV_EVENT_CANCEL:
  case LV_EVENT_DELETE:
    // Closed, or the page is going (the catcher is the screen's, not the page's).
    if (chrome->_catcher != NULL) {
      lv_obj_delete_async(chrome->_catcher);
      chrome->_catcher = NULL;
    }
    Ui::popup_open = false;
    break;
  case LV_EVENT_VALUE_CHANGED:
    if (chrome->on_select_room != nullptr) {
      chrome->on_select_room((int)lv_dropdown_get_selected(picker));
    }
    break;
  default:
    break;
  }
}

static lv_obj_t *nav_button(lv_obj_t *parent, const char *glyph, lv_event_cb_t cb, void *chrome, bool landscape) {
  lv_obj_t *button = Ui::icon_button(parent, glyph, 24);
  lv_obj_set_size(button, Theme::px(landscape ? 40 : 36), Theme::px(40));
  lv_obj_add_event_cb(button, cb, LV_EVENT_CLICKED, chrome);
  // Into the screen's corners and over the bar's padding, as the other pages' header buttons; a
  // margin of 4 keeps neighbours from losing touches.
  Ui::reach_screen_edges(button, Theme::px(24), Theme::px(4));
  return button;
}

lv_obj_t *RoomChrome::build(lv_obj_t *parent, bool landscape) {
  _catcher = NULL;
  _landscape = landscape;
  // The old screen's, if any, went with it (the delete handlers cleared these); a timer left over is stopped.
  if (_mic_timer != NULL) {
    lv_timer_delete(_mic_timer);
  }
  if (_toast_timer != NULL) {
    lv_timer_delete(_toast_timer);
  }
  _mic = _mic_icon = _mic_meter = _toast = _toast_icon = _toast_text = NULL;
  _mic_strip = _mic_dot = _mic_status = _mic_strip_meter = _mic_remaining = NULL;
  for (lv_obj_t *&edge : _mic_edges) {
    edge = NULL;
  }
  _mic_state = MicState::IDLE;
  _mic_timer = _toast_timer = NULL;
  _options.clear();
  Ui::popup_open = false;

  // Header: ‹ room ›, then the temperature, the clock and the menu.
  lv_obj_t *bar = Theme::card(parent);
  _bar = bar;
  lv_obj_set_size(bar, lv_pct(100), Theme::px(44));
  lv_obj_set_flex_flow(bar, LV_FLEX_FLOW_ROW);
  lv_obj_set_flex_align(bar, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
  lv_obj_set_style_pad_all(bar, Theme::SPACE_XS, 0);
  lv_obj_set_style_pad_left(bar, Theme::SPACE_S, 0);
  lv_obj_set_style_pad_gap(bar, 0, 0);
  // Fingers land past the buttons' edges: the bar's touch area grows with theirs (see Ui::header).
  lv_obj_add_flag(bar, LV_OBJ_FLAG_OVERFLOW_VISIBLE);
  lv_obj_add_event_cb(bar, [](lv_event_t *event) { lv_event_set_ext_draw_size(event, Theme::px(10)); }, LV_EVENT_REFR_EXT_DRAW_SIZE, NULL);
  lv_obj_refresh_ext_draw_size(bar);
  _prev = nav_button(bar, NSPM_ICON_CHEVRON_LEFT, _clicked, this, landscape);
  _room = Theme::label(bar, "", Theme::title_font(), Theme::text());
  lv_obj_set_flex_grow(_room, 1);
  // One line, with dots if it doesn't fit: DOTS needs the label's height fixed.
  lv_obj_set_height(_room, lv_font_get_line_height(Theme::title_font()));
  lv_label_set_long_mode(_room, LV_LABEL_LONG_MODE_DOTS);
  lv_obj_set_style_text_align(_room, LV_TEXT_ALIGN_CENTER, 0);
  _next = nav_button(bar, NSPM_ICON_CHEVRON_RIGHT, _clicked, this, landscape);
  _temperature = Theme::label(bar, "", Theme::body_font(), Theme::muted());
  lv_obj_set_style_pad_left(_temperature, Theme::SPACE_S, 0);
  _time = Theme::label(bar, "", Theme::body_font(), Theme::text());
  lv_obj_set_style_pad_left(_time, Theme::SPACE_M, 0);
  _menu = nav_button(bar, NSPM_ICON_DOTS_HORIZONTAL, _clicked, this, landscape);

  // The body, between the header and the footer.
  lv_obj_t *body = Ui::fill(parent, LV_FLEX_FLOW_COLUMN);
  lv_obj_set_style_pad_gap(body, Theme::SPACE_M, 0);

  // Footer: the page dots, centred, and the room picker at the right (a spacer as wide on the left).
  const int32_t picker_width = Theme::px(64), footer_height = Theme::px(landscape ? 40 : 44);
  lv_obj_t *footer = Theme::group(parent, LV_FLEX_FLOW_ROW);
  lv_obj_set_size(footer, lv_pct(100), footer_height);
  lv_obj_set_flex_align(footer, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
  lv_obj_set_style_pad_gap(footer, 0, 0);
  lv_obj_t *spacer = Theme::group(footer, LV_FLEX_FLOW_ROW);
  lv_obj_set_size(spacer, picker_width, 1);
  _dots = Theme::group(footer, LV_FLEX_FLOW_ROW);
  lv_obj_set_height(_dots, lv_pct(100));
  lv_obj_set_flex_grow(_dots, 1);
  lv_obj_set_flex_align(_dots, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
  lv_obj_set_style_pad_gap(_dots, Theme::px(6), 0);
  for (lv_obj_t *&dot : _dot) {
    dot = lv_obj_create(_dots);
    lv_obj_remove_style_all(dot);
    lv_obj_set_size(dot, Theme::px(8), Theme::px(8));
    lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_opa(dot, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(dot, Theme::track(), 0);
    lv_obj_add_flag(dot, LV_OBJ_FLAG_HIDDEN);
  }

  // The room picker: HomeView's dropdown, as an icon button. Its list opens upwards; a dropdown puts it
  // at its own left edge, so the list is given a fixed width and moved left to end where the button does.
  _picker = lv_dropdown_create(footer);
  lv_obj_remove_style_all(_picker);
  lv_obj_set_size(_picker, picker_width, lv_pct(100));
  lv_obj_set_style_radius(_picker, Theme::RADIUS_CARD, 0);
  lv_obj_set_style_bg_color(_picker, Theme::card(), 0);
  lv_obj_set_style_bg_opa(_picker, Theme::card_opa(), 0);
  Background::see_through(_picker);
  Theme::bottom_lip(_picker);
  lv_obj_set_style_bg_color(_picker, Theme::pressed(), LV_STATE_PRESSED);
  lv_obj_set_style_text_font(_picker, Theme::body_font(), 0);
  lv_obj_set_style_text_color(_picker, Theme::text(), 0);
  lv_obj_set_style_pad_hor(_picker, 0, 0);
  lv_obj_set_style_pad_ver(_picker, 0, 0);
  lv_dropdown_set_dir(_picker, LV_DIR_TOP);
  lv_dropdown_set_text(_picker, "");
  lv_dropdown_set_symbol(_picker, NSPM_ICON_HOME);
  lv_obj_set_style_text_font(_picker, Theme::icon_font(24), LV_PART_INDICATOR);
  lv_obj_set_style_text_color(_picker, Theme::text(), LV_PART_INDICATOR);
  // The symbol is drawn at the right padding: pad both sides to centre it.
  lv_obj_set_style_pad_hor(_picker, (picker_width - lv_font_get_line_height(Theme::icon_font(24))) / 2, 0);
  lv_obj_t *list = lv_dropdown_get_list(_picker);
  lv_obj_remove_style_all(list);
  lv_obj_set_style_bg_color(list, Theme::card(), 0);
  lv_obj_set_style_bg_opa(list, LV_OPA_COVER, 0);
  lv_obj_set_style_border_color(list, Theme::track(), 0);
  lv_obj_set_style_border_width(list, Theme::px(1), 0);
  lv_obj_set_style_border_post(list, true, 0);
  lv_obj_set_style_radius(list, Theme::RADIUS_CARD, 0);
  lv_obj_set_style_text_font(list, Theme::body_font(), 0);
  lv_obj_set_style_text_color(list, Theme::text(), 0);
  // Rows a finger can hit: 14 px text 26 px apart, six rows before the list scrolls.
  lv_obj_set_style_text_line_space(list, Theme::px(26), 0);
  lv_obj_set_style_pad_ver(list, Theme::px(14), 0);
  lv_obj_set_style_pad_hor(list, Theme::SPACE_XL, 0);
  const int32_t list_width = Theme::px(200);
  lv_obj_set_style_min_width(list, list_width, 0);
  lv_obj_set_style_max_width(list, list_width, 0);
  lv_obj_set_style_translate_x(list, picker_width - list_width, 0);
  lv_obj_set_style_max_height(list, 6 * (lv_font_get_line_height(Theme::body_font()) + Theme::px(26)) + Theme::px(2), 0);
  lv_obj_set_style_radius(list, Theme::RADIUS_CARD, LV_PART_SELECTED);
  lv_obj_set_style_bg_opa(list, LV_OPA_COVER, LV_PART_SELECTED);
  lv_obj_set_style_text_color(list, Theme::text(), LV_PART_SELECTED);
  lv_obj_set_style_bg_color(list, Theme::track(), (lv_style_selector_t)LV_PART_SELECTED | (lv_style_selector_t)LV_STATE_CHECKED);
  lv_obj_set_style_bg_color(list, Theme::pressed(), (lv_style_selector_t)LV_PART_SELECTED | (lv_style_selector_t)LV_STATE_PRESSED);
  lv_obj_set_style_text_color(list, Theme::on(), (lv_style_selector_t)LV_PART_SELECTED | (lv_style_selector_t)LV_STATE_CHECKED);
  lv_obj_set_style_bg_color(list, Theme::muted(), LV_PART_SCROLLBAR);
  lv_obj_set_style_bg_opa(list, LV_OPA_40, LV_PART_SCROLLBAR);
  lv_obj_set_style_bg_opa(list, LV_OPA_COVER, (lv_style_selector_t)LV_PART_SCROLLBAR | (lv_style_selector_t)LV_STATE_SCROLLED);
  lv_obj_set_style_radius(list, LV_RADIUS_CIRCLE, LV_PART_SCROLLBAR);
  lv_obj_set_style_width(list, Theme::px(4), LV_PART_SCROLLBAR);
  lv_obj_set_style_pad_all(list, Theme::px(6), LV_PART_SCROLLBAR);
  for (lv_event_code_t code : {LV_EVENT_READY, LV_EVENT_CANCEL, LV_EVENT_VALUE_CHANGED, LV_EVENT_DELETE}) {
    lv_obj_add_event_cb(_picker, _picker_event, code, this);
  }
  Ui::reach_screen_edges(_picker); // The footer is at the bottom edge
  return body;
}

// Dots for the first `count` pages (none for one page), the one at `index` filled. Setters only touch
// LVGL for what changed, so this is free when the page did not.
void RoomChrome::_show_dots(int index, int count) {
  count = count <= 1 ? 0 : count > MAX_DOTS ? MAX_DOTS : count;
  const int filled = index < 0 ? 0 : index >= count ? count - 1 : index;
  for (int i = 0; i < MAX_DOTS; i++) {
    Ui::set_visible(_dot[i], i < count);
    Ui::set_bg_color(_dot[i], i == filled ? Theme::text() : Theme::track());
  }
}

// The hold-to-talk button, between the clock and the menu: the end of the header is where a thumb rests, it
// leaves the room arrows where they were, and the room name (which dots off when short of room) gives up
// the width. Built at the arrows' size, once, the first time the state has a mic.
void RoomChrome::_build_mic(bool landscape) {
  lv_obj_t *button = Ui::icon_button(_bar, NSPM_ICON_MICROPHONE, 24);
  lv_obj_set_size(button, Theme::px(landscape ? 40 : 36), Theme::px(40));
  Ui::reach_screen_edges(button, Theme::px(24), Theme::px(4)); // As the arrows: neighbours keep their touches
  lv_obj_move_to_index(button, lv_obj_get_index(_menu)); // Before the menu
  _mic = button;
  _mic_icon = lv_obj_get_child(button, 0);
  // The meter: a fill behind the icon, rising with the level. Floating, so it takes no part in the layout.
  lv_obj_t *meter = lv_bar_create(button);
  lv_obj_remove_style_all(meter);
  lv_obj_add_flag(meter, (lv_obj_flag_t)(LV_OBJ_FLAG_IGNORE_LAYOUT | LV_OBJ_FLAG_FLOATING));
  lv_obj_remove_flag(meter, (lv_obj_flag_t)(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));
  lv_obj_set_size(meter, lv_pct(100), lv_pct(100));
  lv_obj_set_pos(meter, 0, 0);
  lv_bar_set_range(meter, 0, 100);
  lv_obj_set_style_radius(meter, Theme::RADIUS_INSET, LV_PART_MAIN);
  lv_obj_set_style_radius(meter, Theme::RADIUS_INSET, LV_PART_INDICATOR);
  lv_obj_set_style_bg_opa(meter, LV_OPA_TRANSP, LV_PART_MAIN);
  lv_obj_set_style_bg_opa(meter, LV_OPA_50, LV_PART_INDICATOR);
  lv_obj_set_style_bg_color(meter, Theme::danger(), LV_PART_INDICATOR);
  lv_obj_set_style_anim_duration(meter, 0, 0);
  lv_obj_move_to_index(meter, 0); // Behind the icon
  lv_obj_add_flag(meter, LV_OBJ_FLAG_HIDDEN);
  _mic_meter = meter;

  // The recording strip: over the header from its left edge to the button, sized when it is shown.
  lv_obj_t *strip = lv_obj_create(_bar);
  lv_obj_remove_style_all(strip);
  lv_obj_add_flag(strip, (lv_obj_flag_t)(LV_OBJ_FLAG_IGNORE_LAYOUT | LV_OBJ_FLAG_FLOATING | LV_OBJ_FLAG_HIDDEN));
  lv_obj_remove_flag(strip, (lv_obj_flag_t)(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));
  lv_obj_set_height(strip, lv_pct(100));
  lv_obj_set_flex_flow(strip, LV_FLEX_FLOW_ROW);
  lv_obj_set_flex_align(strip, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
  lv_obj_set_style_pad_hor(strip, Theme::SPACE_S, 0);
  lv_obj_set_style_pad_gap(strip, Theme::SPACE_M, 0);
  _mic_strip = strip;
  lv_obj_t *dot = lv_obj_create(strip);
  lv_obj_remove_style_all(dot);
  lv_obj_set_size(dot, Theme::px(12), Theme::px(12));
  lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, 0);
  lv_obj_set_style_bg_opa(dot, LV_OPA_COVER, 0);
  lv_obj_set_style_bg_color(dot, Theme::muted(), 0);
  _mic_dot = dot;
  _mic_status = Theme::label(strip, "", Theme::title_font(), Theme::text());
  lv_obj_t *level = lv_bar_create(strip);
  lv_obj_remove_style_all(level);
  lv_obj_remove_flag(level, (lv_obj_flag_t)(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));
  lv_obj_set_height(level, Theme::px(8));
  lv_obj_set_flex_grow(level, 1);
  lv_bar_set_range(level, 0, 100);
  lv_obj_set_style_radius(level, LV_RADIUS_CIRCLE, LV_PART_MAIN);
  lv_obj_set_style_radius(level, LV_RADIUS_CIRCLE, LV_PART_INDICATOR);
  lv_obj_set_style_bg_opa(level, LV_OPA_COVER, LV_PART_MAIN);
  lv_obj_set_style_bg_color(level, Theme::track(), LV_PART_MAIN);
  lv_obj_set_style_bg_opa(level, LV_OPA_COVER, LV_PART_INDICATOR);
  lv_obj_set_style_bg_color(level, Theme::danger(), LV_PART_INDICATOR);
  lv_obj_set_style_anim_duration(level, 0, 0);
  _mic_strip_meter = level;
  _mic_remaining = Theme::label(strip, "", Theme::body_font(), Theme::muted());

  // The edges: siblings of the header on the page, placed when they are shown.
  lv_obj_t *page = lv_obj_get_parent(_bar);
  for (int i = 0; i < 4; i++) {
    lv_obj_t *edge = lv_obj_create(page);
    lv_obj_remove_style_all(edge);
    lv_obj_add_flag(edge, (lv_obj_flag_t)(LV_OBJ_FLAG_IGNORE_LAYOUT | LV_OBJ_FLAG_FLOATING | LV_OBJ_FLAG_HIDDEN));
    lv_obj_remove_flag(edge, (lv_obj_flag_t)(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));
    lv_obj_set_style_bg_color(edge, Theme::danger(), 0);
    lv_obj_set_style_bg_opa(edge, LV_OPA_50, 0);
    _mic_edges[i] = edge;
    lv_obj_add_event_cb(edge, [](lv_event_t *e) { _mic_edges[(intptr_t)lv_event_get_user_data(e)] = NULL; }, LV_EVENT_DELETE, (void *)(intptr_t)i);
  }
  lv_obj_add_event_cb(button, _mic_deleted, LV_EVENT_DELETE, NULL);
  for (lv_event_code_t code : {LV_EVENT_PRESSED, LV_EVENT_RELEASED, LV_EVENT_PRESS_LOST}) {
    lv_obj_add_event_cb(button, _mic_event, code, this);
  }
}

// Pressed: DOWN. Released: UP, unless the press became a swipe (CANCEL); a press lost to a swipe is one too.
void RoomChrome::_mic_event(lv_event_t *event) {
  RoomChrome *chrome = (RoomChrome *)lv_event_get_user_data(event);
  if (on_mic == nullptr) {
    return;
  }
  switch (lv_event_get_code(event)) {
  case LV_EVENT_PRESSED:
    _show_mic_state(MicState::STARTING); // At once: start() takes a moment, and the host ends this either way
    on_mic(MicAction::DOWN);
    break;
  case LV_EVENT_PRESS_LOST:
    on_mic(MicAction::CANCEL);
    break;
  default:
    on_mic(swiped(chrome->is_swipe) ? MicAction::CANCEL : MicAction::UP);
    break;
  }
  // Let go before the recording began: the strip goes now, as the host may never show it recording (a DOWN
  // it dropped, a start() that failed). A recording that does begin is ended by the release just sent.
  if (lv_event_get_code(event) != LV_EVENT_PRESSED && _mic_state == MicState::STARTING) {
    _show_mic_state(MicState::IDLE);
  }
}

void RoomChrome::_mic_deleted(lv_event_t *) {
  if (_mic_timer != NULL) {
    lv_timer_delete(_mic_timer);
    _mic_timer = NULL;
  }
  if (_toast_timer != NULL) {
    lv_timer_delete(_toast_timer);
    _toast_timer = NULL;
  }
  if (_toast != NULL) {
    lv_obj_delete(_toast); // A sibling of the header: it may still be there
    _toast = NULL;
  }
  for (lv_obj_t *edge : _mic_edges) {
    if (edge != NULL) {
      lv_obj_delete(edge); // Siblings of the header too; their delete handlers clear _mic_edges
    }
  }
  _mic = _mic_icon = _mic_meter = NULL;
  _mic_strip = _mic_dot = _mic_status = _mic_strip_meter = _mic_remaining = NULL; // Children of the header
  _mic_state = MicState::IDLE;
}

void RoomChrome::show_mic_level(int level) {
  if (_mic_meter == NULL) {
    return;
  }
  _mic_shown = level < 0 ? 0 : level > 100 ? 100 : level;
  Ui::set_bar(_mic_meter, _mic_shown);
  Ui::set_bar(_mic_strip_meter, _mic_shown);
  // The edges glow with the voice, never out: half-strength at silence. In steps of 16, so that a level
  // that wobbles costs no redraws.
  const lv_opa_t opa = (lv_opa_t)((LV_OPA_50 + _mic_shown * (LV_OPA_COVER - LV_OPA_50) / 100) & ~15);
  for (lv_obj_t *edge : _mic_edges) {
    if (edge != NULL && lv_obj_get_style_bg_opa(edge, LV_PART_MAIN) != opa) {
      lv_obj_set_style_bg_opa(edge, opa, 0);
    }
  }
}

// The seconds left before the recorder sends on its own, red for the last five.
void RoomChrome::_show_mic_remaining() {
  if (_mic_remaining == NULL || mic_limit_ms == 0 || _mic_state != MicState::RECORDING) {
    Ui::set_text(_mic_remaining, "");
    return;
  }
  const uint32_t elapsed = lv_tick_elaps(_mic_started);
  const uint32_t left = elapsed >= mic_limit_ms ? 0 : (mic_limit_ms - elapsed + 999) / 1000;
  char text[8];
  snprintf(text, sizeof(text), "%us", (unsigned)left);
  Ui::set_text(_mic_remaining, text);
  Ui::set_text_color(_mic_remaining, left <= 5 ? Theme::danger() : Theme::muted());
}

void RoomChrome::_show_mic_state(MicState state) {
  if (_mic == NULL) {
    return;
  }
  const bool active = state != MicState::IDLE;
  if (active && _mic_state == MicState::IDLE) {
    // Over the header from its content's left edge to the button.
    lv_obj_t *bar = lv_obj_get_parent(_mic);
    lv_obj_update_layout(bar);
    lv_area_t content, button;
    lv_obj_get_content_coords(bar, &content);
    lv_obj_get_coords(_mic, &button);
    lv_obj_set_width(_mic_strip, LV_MAX(button.x1 - content.x1 - Theme::SPACE_S, 0));
    lv_obj_align(_mic_strip, LV_ALIGN_LEFT_MID, 0, 0);
    // The edges: the page's children, placed against the screen's edges (across the page's padding).
    lv_obj_t *page = lv_obj_get_parent(bar), *screen = lv_obj_get_screen(page);
    const int32_t thick = Theme::px(6), w = lv_obj_get_width(screen), h = lv_obj_get_height(screen);
    const int32_t size[4][2] = {{w, thick}, {w, thick}, {thick, h}, {thick, h}};
    const lv_align_t where[4] = {LV_ALIGN_TOP_MID, LV_ALIGN_BOTTOM_MID, LV_ALIGN_LEFT_MID, LV_ALIGN_RIGHT_MID};
    for (int i = 0; i < 4; i++) {
      if (_mic_edges[i] != NULL) {
        lv_obj_set_size(_mic_edges[i], size[i][0], size[i][1]);
        lv_obj_align_to(_mic_edges[i], screen, where[i], 0, 0);
        lv_obj_move_foreground(_mic_edges[i]);
      }
    }
  }
  // The header's other items fade out, keeping their places: the room's name, arrows, temperature and clock
  // under the strip, the menu past the button (under the hand, and not for use while talking).
  lv_obj_t *bar = lv_obj_get_parent(_mic);
  for (uint32_t i = 0; i < lv_obj_get_child_count(bar); i++) {
    lv_obj_t *child = lv_obj_get_child(bar, i);
    if (child != _mic && child != _mic_strip && lv_obj_get_style_opa(child, LV_PART_MAIN) != (active ? LV_OPA_TRANSP : LV_OPA_COVER)) {
      lv_obj_set_style_opa(child, active ? LV_OPA_TRANSP : LV_OPA_COVER, 0);
    }
  }
  Ui::set_visible(_mic_strip, active);
  for (lv_obj_t *edge : _mic_edges) {
    Ui::set_visible(edge, state == MicState::RECORDING);
  }
  Ui::set_bg_color(_mic_dot, state == MicState::RECORDING ? Theme::danger() : Theme::muted());
  Ui::set_text(_mic_status, state == MicState::RECORDING ? "Recording" : "Starting...");
  if (state == MicState::RECORDING && _mic_state != MicState::RECORDING) {
    _mic_started = lv_tick_get();
  }
  _mic_state = state;
  _show_mic_remaining();
}

void RoomChrome::_mic_poll(lv_timer_t *) {
  if (mic_holding != nullptr && _mic != NULL && lv_obj_has_state(_mic, LV_STATE_PRESSED)) {
    mic_holding();
  }
  int level = mic_level != nullptr ? mic_level() : 0;
  int fall = _mic_shown - 6;
  show_mic_level(level > fall ? level : fall);
  _show_mic_remaining();
}

void RoomChrome::show_mic_recording(bool recording) {
  if (_mic == NULL) {
    return;
  }
  Ui::set_visible(_mic_meter, recording);
  Ui::set_text_color(_mic_icon, recording ? Theme::danger() : Theme::text());
  _show_mic_state(recording ? MicState::RECORDING : MicState::IDLE);
  show_mic_level(0);
  if (recording && _mic_timer == NULL) {
    _mic_timer = lv_timer_create(_mic_poll, 50, NULL);
  } else if (!recording && _mic_timer != NULL) {
    lv_timer_delete(_mic_timer);
    _mic_timer = NULL;
  }
}

void RoomChrome::show_toast(const std::string &text, Toast kind) {
  if (_mic == NULL) {
    return;
  }
  lv_obj_t *bar = lv_obj_get_parent(_mic);
  lv_obj_t *page = lv_obj_get_parent(bar);
  if (_toast == NULL) {
    lv_obj_t *toast = Theme::card(page);
    _toast = toast;
    lv_obj_add_flag(toast, (lv_obj_flag_t)(LV_OBJ_FLAG_IGNORE_LAYOUT | LV_OBJ_FLAG_FLOATING));
    lv_obj_remove_flag(toast, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_size(toast, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(toast, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(toast, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_hor(toast, Theme::SPACE_XL, 0);
    lv_obj_set_style_pad_ver(toast, Theme::SPACE_M, 0);
    lv_obj_set_style_pad_gap(toast, Theme::SPACE_M, 0);
    // Opaque and a step brighter than the cards, so it reads over whatever is under it.
    lv_obj_set_style_bg_color(toast, Theme::track(), 0);
    lv_obj_set_style_bg_opa(toast, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(toast, Theme::RADIUS_CARD, 0);
    _toast_icon = Ui::icon(toast, NSPM_ICON_CHECK, 24, Theme::good());
    _toast_text = Theme::label(toast, "", Theme::title_font(), Theme::text());
    lv_obj_add_event_cb(
        toast, [](lv_event_t *) { _toast = _toast_icon = _toast_text = NULL; }, LV_EVENT_DELETE, NULL);
  }
  lv_label_set_text(_toast_icon, kind == Toast::OK ? NSPM_ICON_CHECK : kind == Toast::ERROR ? NSPM_ICON_CLOSE : NSPM_ICON_MICROPHONE);
  lv_obj_set_style_text_color(_toast_icon, kind == Toast::OK ? Theme::good() : kind == Toast::ERROR ? Theme::danger() : Theme::on(), 0);
  lv_label_set_text(_toast_text, text.c_str());
  lv_obj_move_foreground(_toast);
  lv_obj_remove_flag(_toast, LV_OBJ_FLAG_HIDDEN);
  lv_obj_update_layout(_toast);
  // Under the header, ending where the mic button does (it is near the right edge: centring would run off it).
  lv_obj_align_to(_toast, bar, LV_ALIGN_OUT_BOTTOM_RIGHT, -Theme::SPACE_M, Theme::SPACE_M);
  if (_toast_timer != NULL) {
    lv_timer_delete(_toast_timer);
  }
  _toast_timer = lv_timer_create(
      [](lv_timer_t *) {
        _toast_timer = NULL; // One shot: LVGL deletes it after this call
        if (_toast != NULL) {
          lv_obj_add_flag(_toast, LV_OBJ_FLAG_HIDDEN);
        }
      },
      2000, NULL);
  lv_timer_set_repeat_count(_toast_timer, 1);
}

void RoomChrome::show(const RoomChromeState &state) {
  if (state.has_mic && _mic == NULL) {
    _build_mic(_landscape);
  }
  Ui::set_text(_room, state.room);
  Ui::set_text(_temperature, state.temperature);
  Ui::set_visible(_temperature, !state.temperature.empty());
  Ui::set_text(_time, state.time);
  Ui::set_enabled(_prev, state.can_prev_room);
  Ui::set_enabled(_next, state.can_next_room);
  _show_dots(state.page_index, state.page_count);

  // The room list, as HomeView's: set only when it changed.
  std::string options;
  for (const std::string &name : state.rooms) {
    options += (options.empty() ? "" : "\n") + name;
  }
  if (options.empty()) {
    options = state.room;
  }
  if (options != _options) {
    _options = options;
    lv_dropdown_set_options(_picker, options.c_str());
  }
  if (state.room_index >= 0 && state.room_index < (int)state.rooms.size() && lv_dropdown_get_selected(_picker) != (uint32_t)state.room_index) {
    lv_dropdown_set_selected(_picker, state.room_index);
  }
}

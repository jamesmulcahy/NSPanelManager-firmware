#include "OverviewView.hpp"
#include "Background.hpp"
#include "Theme.hpp"
#include "Ui.hpp"

#include <cstdio>

// Row heights, in NSPanel pixels (Theme::px() scales them on the HD screen). Controls are 36-40 tall and
// answer touches a few pixels past their edge, so a finger of 44 px lands on them.
static constexpr int BUTTON_W = 44;
static constexpr int BUTTON_H = 40;
// The landscape page is 120 px lower and its columns narrower: its rows are a little thinner and its
// first column narrower.
static bool landscape_page = false;
static int row_height() { return landscape_page ? 34 : 36; }
static int slider_height() { return landscape_page ? 28 : 32; }
// The toggle, and the names of the sliders under it: the sliders line up.
static int left_cell() { return landscape_page ? 70 : 92; }

using Action = OverviewView::Action;

static void emit(Action action, int32_t value) {
  if (OverviewView::on_action != nullptr) {
    OverviewView::on_action(action, value);
  }
}

// user_data of a press: the action in the low byte, a value above it.
static void *pack(Action action, int value = 0) { return (void *)(intptr_t)((value << 8) | (int)action); }

// A tap, unless the press became a swipe.
static void clicked(lv_event_t *event) {
  const intptr_t packed = (intptr_t)lv_event_get_user_data(event);
  if (!RoomChrome::swiped(OverviewView::is_swipe)) {
    emit((Action)(packed & 0xFF), (int32_t)(packed >> 8));
  }
}

// A slider let go: its value, for the action it was built with.
static void released(lv_event_t *event) {
  lv_obj_t *slider = (lv_obj_t *)lv_event_get_target(event);
  emit((Action)(intptr_t)lv_event_get_user_data(event), lv_slider_get_value(slider));
}

static void on_click(lv_obj_t *obj, Action action, int value = 0) {
  lv_obj_add_event_cb(obj, clicked, LV_EVENT_SHORT_CLICKED, pack(action, value));
}

// A row of controls: as wide as its parent, as tall as what it holds, centred across.
static lv_obj_t *row(lv_obj_t *parent) {
  lv_obj_t *r = Theme::group(parent, LV_FLEX_FLOW_ROW);
  lv_obj_set_width(r, lv_pct(100));
  lv_obj_set_flex_align(r, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
  lv_obj_set_style_pad_gap(r, Theme::SPACE_M, 0);
  return r;
}

// A card holding one section: a row, or a column.
static lv_obj_t *section(lv_obj_t *parent, bool as_row) {
  lv_obj_t *card = Theme::card(parent);
  lv_obj_set_width(card, lv_pct(100));
  lv_obj_set_height(card, LV_SIZE_CONTENT);
  lv_obj_remove_flag(card, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_set_style_pad_all(card, Theme::px(landscape_page ? 4 : 6), 0);
  lv_obj_set_style_pad_row(card, Theme::px(landscape_page ? 3 : 4), 0);
  lv_obj_set_style_pad_column(card, landscape_page ? Theme::SPACE_S : Theme::SPACE_M, 0);
  if (as_row) {
    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(card, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
  }
  return card;
}

// A section that opens its page when tapped: the card itself is the button.
static void make_tappable(lv_obj_t *card, Action action) {
  lv_obj_add_flag(card, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_set_style_bg_color(card, Theme::pressed(), LV_STATE_PRESSED);
  on_click(card, action);
}

static lv_obj_t *button(lv_obj_t *parent, const char *glyph, Action action) {
  lv_obj_t *b = Ui::icon_button(parent, glyph, 24);
  lv_obj_set_size(b, Theme::px(BUTTON_W), Theme::px(BUTTON_H));
  // A margin of 4: a finger of 44 px lands on it, and neighbours 8 px apart lose nothing.
  Ui::reach_screen_edges(b, Theme::px(24), Theme::SPACE_S);
  on_click(b, action);
  return b;
}

// A line of text that ends in dots rather than wraps or runs on.
static lv_obj_t *line(lv_obj_t *parent, const lv_font_t *font, lv_color_t color) {
  lv_obj_t *label = Theme::label(parent, "", font, color);
  lv_obj_set_width(label, lv_pct(100));
  lv_obj_set_height(label, lv_font_get_line_height(font));
  lv_label_set_long_mode(label, LV_LABEL_LONG_MODE_DOTS);
  return label;
}

// Icons and text one above the other, taking what the row leaves.
static lv_obj_t *text_column(lv_obj_t *parent) {
  lv_obj_t *column = Theme::group(parent, LV_FLEX_FLOW_COLUMN);
  lv_obj_set_flex_grow(column, 1);
  lv_obj_set_width(column, 0);
  lv_obj_set_style_pad_gap(column, 0, 0);
  return column;
}

// As Ui's slider cards' sliders (style_slider() there is private), thinner: a row holds several.
static lv_obj_t *slider(lv_obj_t *parent, Action action) {
  lv_obj_t *s = lv_slider_create(parent);
  lv_obj_remove_style_all(s);
  lv_obj_remove_flag(s, LV_OBJ_FLAG_SCROLL_ON_FOCUS);
  lv_obj_set_style_radius(s, Theme::RADIUS_CONTROL, LV_PART_MAIN);
  lv_obj_set_style_bg_opa(s, LV_OPA_COVER, LV_PART_MAIN);
  lv_obj_set_style_bg_color(s, Theme::track(), LV_PART_MAIN);
  lv_obj_set_style_radius(s, Theme::RADIUS_CONTROL, LV_PART_INDICATOR);
  lv_obj_set_style_bg_opa(s, LV_OPA_COVER, LV_PART_INDICATOR);
  lv_obj_set_style_bg_color(s, Theme::indicator(), LV_PART_INDICATOR);
  lv_obj_set_ext_click_area(s, Theme::px(8)); // 32 + 2 x 8: a finger-high touch area
  lv_obj_set_flex_grow(s, 1);
  lv_obj_set_height(s, Theme::px(slider_height()));
  lv_obj_add_event_cb(s, released, LV_EVENT_RELEASED, (void *)(intptr_t)action);
  return s;
}

static lv_obj_t *value_label(lv_obj_t *parent) {
  lv_obj_t *label = Theme::label(parent, "", Theme::body_font(), Theme::muted());
  lv_obj_set_width(label, Theme::px(38));
  lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_RIGHT, 0);
  return label;
}

// Not while the user is dragging it: show() with the level they are setting would fight their finger.
static void show_slider(lv_obj_t *s, int value) {
  if (s != NULL && !lv_slider_is_dragged(s)) {
    Ui::set_slider(s, value < 0 ? 0 : value > 100 ? 100 : value);
  }
}

static void show_percent(lv_obj_t *label, int value) {
  char text[8];
  snprintf(text, sizeof(text), "%d%%", value < 0 ? 0 : value > 100 ? 100 : value);
  Ui::set_text(label, text);
}

void OverviewView::_build_lights(lv_obj_t *parent) {
  _lights = section(parent, false);

  // The master toggle and the room's level.
  lv_obj_t *master = row(_lights);
  _toggle = Ui::icon_button(master, NSPM_ICON_LIGHTBULB_OUTLINE, 24);
  lv_obj_set_size(_toggle, Theme::px(left_cell()), Theme::px(BUTTON_H));
  lv_obj_set_flex_flow(_toggle, LV_FLEX_FLOW_ROW);
  lv_obj_set_flex_align(_toggle, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
  lv_obj_set_style_pad_gap(_toggle, Theme::SPACE_S, 0);
  lv_obj_set_style_bg_opa(_toggle, LV_OPA_COVER, 0);
  lv_obj_set_style_bg_color(_toggle, Theme::track(), 0);
  lv_obj_set_style_bg_color(_toggle, Theme::on(), LV_STATE_CHECKED);
  lv_obj_set_style_text_color(_toggle, Theme::background(), LV_STATE_CHECKED);
  Theme::bottom_lip(_toggle);
  _toggle_text = Theme::label(_toggle, "Off", Theme::body_font(), Theme::text());
  lv_obj_set_style_text_color(_toggle_text, Theme::text(), 0);
  Ui::reach_screen_edges(_toggle, Theme::px(24), Theme::SPACE_S);
  on_click(_toggle, Action::LIGHTS_TOGGLE);
  _brightness = slider(master, Action::BRIGHTNESS);
  _brightness_value = value_label(master);

  // Colour temperature: warm to cool.
  _ct_row = row(_lights);
  lv_obj_t *cell = Theme::group(_ct_row, LV_FLEX_FLOW_ROW);
  lv_obj_set_size(cell, Theme::px(left_cell()), Theme::px(row_height()));
  lv_obj_set_flex_align(cell, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
  Ui::icon(cell, NSPM_ICON_THERMOMETER, 24, Theme::text());
  _ct = slider(_ct_row, Action::COLOR_TEMPERATURE);
  Ui::SliderCard card;
  card.slider = _ct;
  Ui::gradient_slider(card, lv_color_hex(0xF8A038), lv_color_hex(0xC8E0F8), false);
  _ct_value = value_label(_ct_row);

  // The two light groups: a row each, or side by side on one.
  const bool side_by_side = _landscape ? false : _variant >= 1;
  _groups = Theme::group(_lights, side_by_side ? LV_FLEX_FLOW_ROW : LV_FLEX_FLOW_COLUMN);
  lv_obj_set_width(_groups, lv_pct(100));
  lv_obj_set_style_pad_gap(_groups, side_by_side ? Theme::SPACE_L : Theme::SPACE_S, 0);
  for (int i = 0; i < 2; i++) {
    lv_obj_t *cell = row(_groups);
    _group[i] = cell;
    if (side_by_side) {
      lv_obj_set_flex_grow(cell, 1);
      lv_obj_set_width(cell, 0);
    }
    lv_obj_set_style_pad_gap(cell, side_by_side ? Theme::SPACE_S : Theme::SPACE_M, 0);
    lv_obj_t *name = Theme::label(cell, "", Theme::body_font(), Theme::muted());
    lv_obj_set_width(name, Theme::px(side_by_side ? 52 : left_cell()));
    lv_obj_set_height(name, lv_font_get_line_height(Theme::body_font()));
    lv_label_set_long_mode(name, LV_LABEL_LONG_MODE_DOTS);
    _group_name[i] = name;
    _group_slider[i] = slider(cell, i == 0 ? Action::GROUP_A_BRIGHTNESS : Action::GROUP_B_BRIGHTNESS);
    _group_value[i] = value_label(cell);
    lv_obj_set_width(_group_value[i], Theme::px(side_by_side ? 32 : 38));
  }
}

void OverviewView::_build_media(lv_obj_t *parent) {
  _media = section(parent, true);
  make_tappable(_media, Action::MEDIA_OPEN);
  _media_icon = Ui::icon(_media, NSPM_ICON_MUSIC, 24, Theme::text());
  Ui::set_visible(_media_icon, !_landscape); // The narrow columns keep the room for the text
  lv_obj_t *text = text_column(_media);
  _media_title = line(text, Theme::body_font(), Theme::text());
  _media_detail = line(text, Theme::body_font(), Theme::muted());
  _media_play = button(_media, NSPM_ICON_PLAY, Action::MEDIA_PLAY_PAUSE);
  _media_next = button(_media, NSPM_ICON_SKIP_NEXT, Action::MEDIA_NEXT);
}

void OverviewView::_build_covers(lv_obj_t *parent) {
  _covers = section(parent, true);
  Ui::set_visible(Ui::icon(_covers, NSPM_ICON_WINDOW_SHUTTER, 24, Theme::text()), !_landscape);
  lv_obj_t *text = text_column(_covers);
  _covers_title = line(text, Theme::body_font(), Theme::text());
  _covers_detail = line(text, Theme::body_font(), Theme::muted());
  button(_covers, NSPM_ICON_ARROW_UP, Action::COVERS_OPEN);
  button(_covers, NSPM_ICON_STOP, Action::COVERS_STOP);
  button(_covers, NSPM_ICON_ARROW_DOWN, Action::COVERS_CLOSE);
}

void OverviewView::_build_climate(lv_obj_t *parent) {
  _climate = section(parent, true);
  make_tappable(_climate, Action::CLIMATE_OPEN);
  Ui::set_visible(Ui::icon(_climate, NSPM_ICON_THERMOSTAT, 24, Theme::text()), !_landscape);
  lv_obj_t *text = text_column(_climate);
  _climate_name = line(text, Theme::body_font(), Theme::muted());
  // 71° > 68°: the room's temperature, then where it is set to.
  lv_obj_t *values = Theme::group(text, LV_FLEX_FLOW_ROW);
  lv_obj_set_width(values, lv_pct(100));
  lv_obj_set_flex_align(values, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
  lv_obj_set_style_pad_gap(values, Theme::SPACE_XS, 0);
  _climate_current = Theme::label(values, "", Theme::title_font(), Theme::text());
  _climate_arrow = Ui::icon(values, NSPM_ICON_CHEVRON_RIGHT, 24, Theme::muted());
  _climate_setpoint = Theme::label(values, "", Theme::title_font(), Theme::on());
  _climate_down = button(_climate, NSPM_ICON_MINUS, Action::CLIMATE_DOWN);
  _climate_up = button(_climate, NSPM_ICON_PLUS, Action::CLIMATE_UP);
  _climate_mode = Ui::icon(_climate, NSPM_ICON_SNOWFLAKE, 24, Theme::muted());
  lv_obj_set_style_pad_right(_climate_mode, Theme::SPACE_XS, 0);
}

// The scene chips: buttons that wrap onto rows; show() caps the rows, and what does not fit is cut off.
void OverviewView::_build_chips(lv_obj_t *parent) {
  _chips = Theme::group(parent, LV_FLEX_FLOW_ROW_WRAP);
  lv_obj_set_width(_chips, lv_pct(100));
  lv_obj_set_style_pad_gap(_chips, Theme::SPACE_M, 0);
  lv_obj_set_style_pad_row(_chips, Theme::px(6), 0);
  for (int i = 0; i < OVERVIEW_MAX_SCENE_CHIPS; i++) {
    lv_obj_t *chip = lv_button_create(_chips);
    // Flat, as Ui's buttons: no default theme, which animates the press.
    lv_obj_remove_style_all(chip);
    lv_obj_remove_flag(chip, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(chip, LV_SIZE_CONTENT, Theme::px(row_height()));
    lv_obj_set_style_radius(chip, Theme::RADIUS_CONTROL, 0);
    lv_obj_set_style_bg_opa(chip, Theme::card_opa(), 0);
    lv_obj_set_style_bg_color(chip, Theme::card(), 0);
    lv_obj_set_style_bg_color(chip, Theme::pressed(), LV_STATE_PRESSED);
    lv_obj_set_style_pad_hor(chip, Theme::SPACE_L, 0);
    lv_obj_set_flex_flow(chip, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(chip, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    Theme::bottom_lip(chip);
    Background::see_through(chip);
    // Names are cut to a chip's width (160) with dots.
    lv_obj_t *label = Theme::label(chip, "", Theme::body_font(), Theme::text());
    lv_obj_set_style_max_width(label, Theme::px(160), 0);
    lv_obj_set_height(label, lv_font_get_line_height(Theme::body_font()));
    lv_label_set_long_mode(label, LV_LABEL_LONG_MODE_DOTS);
    Ui::reach_screen_edges(chip, Theme::px(24), Theme::SPACE_S);
    on_click(chip, Action::SCENE_CHIP, i);
    _chip[i] = chip;
    _chip_label[i] = label;
  }
}

void OverviewView::build(lv_obj_t *parent, bool landscape) {
  _landscape = landscape;
  landscape_page = landscape;
  _column[0] = _column[1] = NULL;
  _chip_names.clear();
  _chip_names.push_back(std::string()); // Never equal to a state's chips: the first show() lays them out
  _chrome.on_action = [](RoomChrome::Action action) {
    emit(action == RoomChrome::Action::PREV_ROOM   ? Action::PREV_ROOM
         : action == RoomChrome::Action::NEXT_ROOM ? Action::NEXT_ROOM
         : action == RoomChrome::Action::MENU      ? Action::MENU
                                                   : Action::ROOM_PICKER,
         0);
  };
  _chrome.on_select_room = [](int index) { emit(Action::SELECT_ROOM, index); };
  _chrome.is_swipe = []() { return is_swipe != nullptr && is_swipe(); };
  _body = _chrome.build(parent, landscape);
  lv_obj_set_style_pad_gap(_body, Theme::px(6), 0);

  if (!landscape) {
    // One column: lights, media, covers, climate, chips.
    _build_lights(_body);
    _build_media(_body);
    _build_covers(_body);
    _build_climate(_body);
    _build_chips(_body);
    return;
  }
  // Two columns: the lights on the left; media, covers, climate (and the chips, in variant 0) on the right.
  lv_obj_t *columns = Theme::group(_body, LV_FLEX_FLOW_ROW);
  lv_obj_set_width(columns, lv_pct(100));
  lv_obj_set_flex_grow(columns, 1);
  lv_obj_set_style_pad_gap(columns, Theme::SPACE_M, 0);
  for (int i = 0; i < 2; i++) {
    _column[i] = Theme::group(columns, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_grow(_column[i], i == 0 ? 4 : 5); // The right one holds the text
    lv_obj_set_width(_column[i], 0);
    lv_obj_set_height(_column[i], lv_pct(100));
    lv_obj_set_style_pad_gap(_column[i], Theme::px(6), 0);
  }
  _build_lights(_column[0]);
  _build_media(_column[1]);
  _build_covers(_column[1]);
  _build_climate(_column[1]);
  _build_chips(_variant >= 1 ? _body : _column[1]);
}

// The cover row's two lines: "All covers (3)" and the state.
static std::string covers_title(const OverviewCovers &covers) { return covers.count > 1 && !landscape_page ? "All covers (" + std::to_string(covers.count) + ")" : "All covers"; }
static const char *covers_state(const OverviewCovers &covers) {
  static const char *const names[] = {"", "Open", "Closed", "Opening", "Closing", "Mixed"};
  return names[(int)covers.state];
}

void OverviewView::show(const OverviewState &state) {
  _chrome.show(state.chrome);

  // Lights.
  const OverviewLights &lights = state.lights;
  Ui::set_visible(_lights, lights.shown);
  Ui::set_checked(_toggle, lights.on);
  Ui::set_icon(_toggle, lights.on ? NSPM_ICON_LIGHTBULB : NSPM_ICON_LIGHTBULB_OUTLINE);
  Ui::set_text(_toggle_text, lights.on ? "On" : "Off");
  show_slider(_brightness, lights.brightness);
  show_percent(_brightness_value, lights.brightness);
  Ui::set_visible(_ct_row, lights.has_color_temperature);
  show_slider(_ct, lights.color_temperature);
  show_percent(_ct_value, lights.color_temperature);
  Ui::set_visible(_groups, lights.groups[0].shown || lights.groups[1].shown);
  for (int i = 0; i < 2; i++) {
    const OverviewLightGroup &group = lights.groups[i];
    Ui::set_visible(_group[i], group.shown);
    Ui::set_text(_group_name[i], group.name);
    show_slider(_group_slider[i], group.brightness);
    show_percent(_group_value[i], group.brightness);
  }

  // Media: the track (or the player, when idle), and its transport.
  const OverviewMedia &media = state.media;
  Ui::set_visible(_media, media.shown);
  const bool idle = media.title.empty();
  Ui::set_text(_media_title, idle ? media.player : media.title);
  Ui::set_text(_media_detail, idle ? std::string("Nothing playing") : media.artist.empty() ? media.player : media.artist);
  Ui::set_text_color(_media_icon, idle ? Theme::muted() : Theme::on());
  Ui::set_icon(_media_play, media.playing ? NSPM_ICON_PAUSE : NSPM_ICON_PLAY);
  Ui::set_enabled(_media_play, media.can_play_pause);
  Ui::set_enabled(_media_next, media.can_next);

  // Covers.
  Ui::set_visible(_covers, state.covers.shown);
  Ui::set_text(_covers_title, covers_title(state.covers));
  Ui::set_text(_covers_detail, covers_state(state.covers));

  // Climate.
  const OverviewClimate &climate = state.climate;
  Ui::set_visible(_climate, climate.shown);
  Ui::set_text(_climate_name, climate.name);
  Ui::set_text(_climate_current, climate.current);
  Ui::set_text(_climate_setpoint, climate.setpoint);
  Ui::set_visible(_climate_arrow, !climate.setpoint.empty());
  Ui::set_visible(_climate_setpoint, !climate.setpoint.empty());
  Ui::set_enabled(_climate_down, !climate.setpoint.empty());
  Ui::set_enabled(_climate_up, !climate.setpoint.empty());
  Ui::set_visible(_climate_mode, climate.mode_icon != NULL);
  Ui::set_text(_climate_mode, climate.mode_icon != NULL ? climate.mode_icon : "");

  // Scene chips, in rows of as many as fit. Portrait variant 2 keeps to one row when every section is
  // shown; otherwise two (the landscape bottom row, one). Chips past the last row are hidden, not cut:
  // the section's overflow is visible, as Ui::reach_screen_edges() makes it for the touch areas.
  // Only when the chips changed: showing them all to measure the rows would redraw them every time.
  if (state.scene_chips != _chip_names) {
    _chip_names = state.scene_chips;
    const int chips = (int)_chip_names.size() < OVERVIEW_MAX_SCENE_CHIPS ? (int)_chip_names.size() : OVERVIEW_MAX_SCENE_CHIPS;
    Ui::set_visible(_chips, chips > 0);
    for (int i = 0; i < OVERVIEW_MAX_SCENE_CHIPS; i++) {
      Ui::set_visible(_chip[i], i < chips);
      if (i < chips) {
        Ui::set_text(_chip_label[i], _chip_names[i]);
      }
    }
    const bool all_shown = lights.shown && media.shown && state.covers.shown && climate.shown;
    const int rows = _landscape ? 1 : (_variant >= 2 && all_shown ? 1 : 2);
    _cut_chips = 0;
    if (chips > 0) {
      lv_obj_update_layout(_chips);
      const int limit = rows * Theme::px(row_height()) + (rows - 1) * Theme::px(6);
      for (int i = 0; i < chips; i++) {
        const bool fits = lv_obj_get_y(_chip[i]) + lv_obj_get_height(_chip[i]) <= limit;
        Ui::set_visible(_chip[i], fits);
        _cut_chips += fits ? 0 : 1;
      }
    }
  }
  const int chips = (int)state.scene_chips.size();

  // The landscape columns go when they hold nothing, and the other takes the width.
  if (_column[0] != NULL) {
    Ui::set_visible(_column[0], lights.shown);
    Ui::set_visible(_column[1], media.shown || state.covers.shown || climate.shown || (chips > 0 && _variant < 1));
  }
}

// The pixels by which the children of `box` overrun it.
static int overrun(lv_obj_t *box) {
  lv_obj_update_layout(box);
  int total = 0, shown = 0;
  for (uint32_t i = 0; i < lv_obj_get_child_count(box); i++) {
    lv_obj_t *child = lv_obj_get_child(box, i);
    if (!lv_obj_has_flag(child, LV_OBJ_FLAG_HIDDEN)) {
      total += lv_obj_get_height(child);
      shown++;
    }
  }
  total += shown > 1 ? (shown - 1) * lv_obj_get_style_pad_row(box, LV_PART_MAIN) : 0;
  const int over = total - lv_obj_get_content_height(box);
  return over > 0 ? over : 0;
}

int OverviewView::spike_overflow() {
  lv_obj_update_layout(_body);
  int worst = 0;
  if (_column[0] == NULL) {
    worst = overrun(_body);
  } else {
    for (lv_obj_t *column : _column) {
      worst = LV_MAX(worst, overrun(column));
    }
    worst = LV_MAX(worst, overrun(_body));
  }
  return worst;
}

int OverviewView::spike_cut_chips() { return _cut_chips; }

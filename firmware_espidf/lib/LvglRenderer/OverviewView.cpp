#include "OverviewView.hpp"
#include "Background.hpp"
#include "Theme.hpp"
#include "Ui.hpp"

#include <cstdio>

// Defined here, not `static inline` in the header: see check_static_init.py.
RoomChrome OverviewView::_chrome;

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
  lv_obj_remove_flag(column, LV_OBJ_FLAG_CLICKABLE); // A tap on the text is the card's (the media and climate rows open their page)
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

// An on/off button in the lights' left column: the master's, or a group's name. On, its icon and text turn
// amber on the track colour (not white on an amber fill, which hardly shows); its children take the
// button's text colour.
static lv_obj_t *light_toggle(lv_obj_t *parent, int32_t height, Action action) {
  lv_obj_t *b = lv_button_create(parent);
  lv_obj_remove_style_all(b);
  lv_obj_remove_flag(b, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_set_size(b, Theme::px(left_cell()), height);
  lv_obj_set_style_radius(b, Theme::RADIUS_CONTROL, 0);
  lv_obj_set_flex_flow(b, LV_FLEX_FLOW_ROW);
  lv_obj_set_flex_align(b, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
  lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
  lv_obj_set_style_bg_color(b, Theme::track(), 0);
  lv_obj_set_style_bg_color(b, Theme::pressed(), LV_STATE_PRESSED);
  lv_obj_set_style_text_color(b, Theme::text(), 0);
  lv_obj_set_style_text_color(b, Theme::on(), LV_STATE_CHECKED);
  lv_obj_set_style_text_color(b, Theme::on(), LV_STATE_PRESSED);
  Theme::bottom_lip(b);
  Ui::reach_screen_edges(b, Theme::px(24), Theme::SPACE_S);
  on_click(b, action);
  return b;
}

void OverviewView::_build_lights(lv_obj_t *parent) {
  _lights = section(parent, false);

  // The master toggle and the room's level.
  lv_obj_t *master = row(_lights);
  _toggle = light_toggle(master, Theme::px(BUTTON_H), Action::LIGHTS_TOGGLE);
  lv_obj_set_style_pad_gap(_toggle, Theme::SPACE_S, 0);
  Ui::icon(_toggle, NSPM_ICON_LIGHTBULB_OUTLINE, 24, Theme::text());
  lv_obj_remove_local_style_prop(lv_obj_get_child(_toggle, 0), LV_STYLE_TEXT_COLOR, 0); // The button's colour: amber when on
  _toggle_text = Theme::label(_toggle, "Off", Theme::body_font(), Theme::text());
  lv_obj_remove_local_style_prop(_toggle_text, LV_STYLE_TEXT_COLOR, 0);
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

  // The two light groups, a row each.
  _groups = Theme::group(_lights, LV_FLEX_FLOW_COLUMN);
  lv_obj_set_width(_groups, lv_pct(100));
  lv_obj_set_style_pad_gap(_groups, Theme::SPACE_S, 0);
  for (int i = 0; i < 2; i++) {
    lv_obj_t *cell = row(_groups);
    _group[i] = cell;
    // The group's name is its toggle, as the master's.
    _group_toggle[i] = light_toggle(cell, Theme::px(row_height()), i == 0 ? Action::GROUP_A_TOGGLE : Action::GROUP_B_TOGGLE);
    lv_obj_set_style_pad_hor(_group_toggle[i], Theme::SPACE_S, 0);
    lv_obj_t *name = Theme::label(_group_toggle[i], "", Theme::body_font(), Theme::text());
    lv_obj_remove_local_style_prop(name, LV_STYLE_TEXT_COLOR, 0);
    lv_obj_set_width(name, lv_pct(100));
    lv_obj_set_height(name, lv_font_get_line_height(Theme::body_font()));
    lv_obj_set_style_text_align(name, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(name, LV_LABEL_LONG_MODE_DOTS);
    _group_name[i] = name;
    _group_slider[i] = slider(cell, i == 0 ? Action::GROUP_A_BRIGHTNESS : Action::GROUP_B_BRIGHTNESS);
    _group_value[i] = value_label(cell);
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
  lv_obj_remove_flag(values, LV_OBJ_FLAG_CLICKABLE);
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

// The to-do section: a card per list with open items, the whole card the tap target. The name and the first open
// item on the left, "2 left" on the right (a chevron says it opens). Two lines of body text plus padding make a
// card taller than a finger.
void OverviewView::_build_todo(lv_obj_t *parent) {
  _todo = Theme::group(parent, LV_FLEX_FLOW_COLUMN);
  lv_obj_set_width(_todo, lv_pct(100));
  lv_obj_set_style_pad_gap(_todo, Theme::px(6), 0);
  for (int i = 0; i < OVERVIEW_MAX_TODO_ROWS; i++) {
    lv_obj_t *card = section(_todo, true);
    lv_obj_add_flag(card, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_bg_color(card, Theme::pressed(), LV_STATE_PRESSED);
    on_click(card, Action::TODO_OPEN, i);
    lv_obj_set_style_pad_ver(card, Theme::px(landscape_page ? 4 : 6), 0);
    lv_obj_t *text = text_column(card);
    _todo_name[i] = line(text, Theme::body_font(), Theme::text());
    _todo_next[i] = line(text, Theme::body_font(), Theme::muted());
    // The narrow left column of the landscape page has no room for the count and a chevron: the count leads the
    // second line there.
    _todo_count[i] = Theme::label(card, "", Theme::body_font(), Theme::on());
    Ui::set_visible(_todo_count[i], !_landscape);
    Ui::set_visible(Ui::icon(card, NSPM_ICON_CHEVRON_RIGHT, 24, Theme::muted()), !_landscape);
    Ui::reach_screen_edges(card, Theme::px(24), Theme::SPACE_S);
    _todo_row[i] = card;
  }
}

// The scene chips: buttons that wrap onto rows; show() caps the rows, and what does not fit is cut off.
void OverviewView::_build_chips(lv_obj_t *parent) {
  _chips = Theme::group(parent, LV_FLEX_FLOW_ROW_WRAP);
  lv_obj_set_width(_chips, lv_pct(100));
  lv_obj_set_flex_grow(_chips, 1); // The rest of the body: show() draws the rows that fit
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
    Ui::set_own_sound(chip, true); // The host raises the scene sound for a tap, as for a scene tile
    _chip[i] = chip;
    _chip_label[i] = label;
  }
}

void OverviewView::build(lv_obj_t *parent, bool landscape) {
  _landscape = landscape;
  landscape_page = landscape;
  _column[0] = _column[1] = _columns = NULL;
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
  // Nothing scrolls: the sections take the height they need and the scene chips fill what is left (show()).
  // A body that cannot hold the sections alone clips at the bottom, and on_overflow says so.
  lv_obj_remove_flag(_body, LV_OBJ_FLAG_SCROLLABLE);

  if (!landscape) {
    // One column: lights, media, covers, climate, chips.
    _build_lights(_body);
    _build_media(_body);
    _build_covers(_body);
    _build_climate(_body);
    _build_todo(_body);
    _build_chips(_body);
    return;
  }
  // Two columns, the lights on the left and media, covers and climate on the right, and the chips in one
  // row across the bottom.
  _columns = Theme::group(_body, LV_FLEX_FLOW_ROW);
  lv_obj_t *columns = _columns;
  lv_obj_set_width(columns, lv_pct(100));
  lv_obj_set_style_pad_gap(columns, Theme::SPACE_M, 0);
  for (int i = 0; i < 2; i++) {
    _column[i] = Theme::group(columns, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_grow(_column[i], i == 0 ? 4 : 5); // The right one holds the text
    lv_obj_set_width(_column[i], 0);
    lv_obj_set_style_pad_gap(_column[i], Theme::px(6), 0);
  }
  _build_lights(_column[0]);
  _build_media(_column[1]);
  _build_covers(_column[1]);
  _build_climate(_column[1]);
  _build_todo(_column[0]); // Under the lights, which give way to it
  _build_chips(_body);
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
    Ui::set_checked(_group_toggle[i], group.on);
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

  // To-do lists with open items, above the chips.
  const int todos = (int)state.todos.size() < OVERVIEW_MAX_TODO_ROWS ? (int)state.todos.size() : OVERVIEW_MAX_TODO_ROWS;
  Ui::set_visible(_todo, todos > 0);
  for (int i = 0; i < OVERVIEW_MAX_TODO_ROWS; i++) {
    Ui::set_visible(_todo_row[i], i < todos);
    if (i < todos) {
      const OverviewTodoRow &todo = state.todos[i];
      Ui::set_text(_todo_name[i], todo.name);
      const std::string left = std::to_string(todo.open_count) + " left";
      Ui::set_text(_todo_next[i], _landscape ? (todo.next.empty() ? left : left + " \xC2\xB7 " + todo.next) : todo.next);
      Ui::set_visible(_todo_next[i], _landscape || !todo.next.empty());
      Ui::set_text(_todo_count[i], left);
    }
  }

  // Scene chips: all of them, in rows as wide as the page.
  const int chips = (int)state.scene_chips.size() < OVERVIEW_MAX_SCENE_CHIPS ? (int)state.scene_chips.size() : OVERVIEW_MAX_SCENE_CHIPS;
  Ui::set_visible(_chips, chips > 0);
  for (int i = 0; i < OVERVIEW_MAX_SCENE_CHIPS; i++) {
    Ui::set_visible(_chip[i], i < chips);
    if (i < chips) {
      Ui::set_text(_chip_label[i], state.scene_chips[i]);
    }
  }

  // The landscape columns go when they hold nothing, and the other takes the width.
  if (_column[0] != NULL) {
    const bool right = media.shown || state.covers.shown || climate.shown;
    const bool left = lights.shown || todos > 0;
    Ui::set_visible(_column[0], left);
    Ui::set_visible(_column[1], right);
    Ui::set_visible(_columns, left || right);
  }
  _make_room_for_todo();
  _fit_chips(chips);
}

// The chips are as many whole rows of whole chips as the body has room for below the other sections; the rest are not
// drawn (they are tiles too). If the sections alone are taller than the body, it clips them and on_overflow reports it.
static int32_t edge_bottom(lv_obj_t *obj) {
  lv_area_t area;
  lv_obj_get_coords(obj, &area);
  return area.y2;
}
static int32_t edge_top(lv_obj_t *obj) {
  lv_area_t area;
  lv_obj_get_coords(obj, &area);
  return area.y1;
}

// The lowest edge of the sections above the chips.
int32_t OverviewView::_sections_bottom() {
  int32_t bottom = 0;
  for (lv_obj_t *section : {_columns != NULL ? _columns : _lights, _media, _covers, _climate, _todo}) {
    if (section != NULL && !lv_obj_has_flag(section, LV_OBJ_FLAG_HIDDEN)) {
      bottom = LV_MAX(bottom, edge_bottom(section));
    }
  }
  if (_columns != NULL) {
    for (lv_obj_t *column : _column) {
      for (uint32_t k = 0; column != NULL && k < lv_obj_get_child_count(column); k++) {
        lv_obj_t *child = lv_obj_get_child(column, k);
        if (!lv_obj_has_flag(child, LV_OBJ_FLAG_HIDDEN)) {
          bottom = LV_MAX(bottom, edge_bottom(child));
        }
      }
    }
  }
  return bottom;
}

// To-do rows come first: a room that is out of height for them gives up the lights' colour temperature slider, then
// the light groups' rows (the master toggle and level stay), before anything is clipped. Those are on the Lights detail
// page too. Needs the sections' visibility set.
void OverviewView::_make_room_for_todo() {
  if (_todo == NULL || lv_obj_has_flag(_todo, LV_OBJ_FLAG_HIDDEN)) {
    return;
  }
  lv_obj_update_layout(_body);
  const int32_t body_bottom = edge_bottom(_body) - lv_obj_get_style_pad_bottom(_body, LV_PART_MAIN);
  for (lv_obj_t *squeezable : {_ct_row, _groups}) {
    if (_sections_bottom() <= body_bottom || lv_obj_has_flag(squeezable, LV_OBJ_FLAG_HIDDEN)) {
      continue;
    }
    Ui::set_visible(squeezable, false);
    lv_obj_update_layout(_body);
  }
}

void OverviewView::_fit_chips(int chips) {
  lv_obj_update_layout(_body);
  const int32_t body_bottom = edge_bottom(_body) - lv_obj_get_style_pad_bottom(_body, LV_PART_MAIN);
  for (int i = 0; i < chips; i++) {
    // Hidden chips take no room, so a chip is checked at its place with the ones before it showing.
    Ui::set_visible(_chip[i], true);
  }
  lv_obj_update_layout(_body);
  const int32_t room = edge_bottom(_chips);
  for (int i = 0; i < chips; i++) {
    if (edge_bottom(_chip[i]) > room || edge_bottom(_chip[i]) > body_bottom) {
      Ui::set_visible(_chip[i], false);
    }
  }
  const int32_t bottom = _sections_bottom();
  if (bottom > body_bottom && on_overflow != nullptr) {
    on_overflow(bottom - edge_top(_body), body_bottom - edge_top(_body));
  }
}

// Mock data for the Nextion page replacements: what a US (Fahrenheit) panel in this house would
// show. One PageCase per page and variant, in montage order, each with a typical update so the
// cost of a change is measured as well as the cost of the first frame.
#include "Pages.hpp"

#include "Background.hpp"
#include "BootScreen.hpp"
#include "CoverView.hpp"
#include "EntitiesView.hpp"
#include "LightView.hpp"
#include "LookView.hpp"
#include "MediaPlayerView.hpp"
#include "MenuView.hpp"
#include "OverviewView.hpp"
#include "TimerView.hpp"
#include "ScreensaverView.hpp"
#include "ThermostatView.hpp"
#include "TilesView.hpp"
#include "TodoView.hpp"
#include "Ui.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <set>
#include <string>
#include <vector>

// --- Album art -----------------------------------------------------------------------------------
// Generated, as there is no image to ship: a "photo" (sunset over hills, with the per-pixel grain a
// JPEG-decoded photo has, so almost every pixel differs from its neighbour) and a flat graphic
// cover (smooth gradient and solid shapes, as many album covers are). Both art_size() square RGB565, the
// size the manager scales album art to for the panel.

static uint16_t rgb565(double r, double g, double b) {
  auto c = [](double v) { return v < 0 ? 0 : v > 255 ? 255 : (int)v; };
  return (uint16_t)(((c(r) >> 3) << 11) | ((c(g) >> 2) << 5) | (c(b) >> 3));
}

static lv_image_dsc_t make_image(std::vector<uint16_t> &pixels, int size) {
  lv_image_dsc_t image = {};
  image.header.magic = LV_IMAGE_HEADER_MAGIC;
  image.header.cf = LV_COLOR_FORMAT_RGB565;
  image.header.w = size;
  image.header.h = size;
  image.header.stride = size * 2;
  image.data_size = pixels.size() * 2;
  image.data = reinterpret_cast<const uint8_t *>(pixels.data());
  return image;
}

static const lv_image_dsc_t *photo_art() {
  static std::vector<uint16_t> pixels;
  static lv_image_dsc_t image;
  const int n = MediaPlayerView::art_size(); // 180, or 270 on the hd screen: made again when it changes
  if (pixels.size() != (size_t)n * n) {
    pixels.resize(n * n);
    uint32_t seed = 12345;
    for (int y = 0; y < n; y++) {
      for (int x = 0; x < n; x++) {
        seed = seed * 1103515245u + 12345u;
        double grain = ((seed >> 16) & 0xFF) / 255.0 * 14 - 7;
        double t = y / (double)n;
        // Sky: deep blue at the top to orange at the horizon; a sun; two hill silhouettes.
        double r = 40 + 215 * t, g = 40 + 110 * t, b = 120 - 60 * t;
        double sun = std::hypot(x - 120.0, y - 98.0);
        if (sun < 22) {
          r = 255, g = 220 - sun * 2, b = 120;
        } else if (sun < 40) {
          double glow = (40 - sun) / 18;
          r += (255 - r) * glow * 0.6, g += (200 - g) * glow * 0.6;
        }
        double hill1 = 118 + 14 * std::sin(x / 23.0) + 6 * std::sin(x / 7.0);
        double hill2 = 140 + 10 * std::sin(x / 31.0 + 2) + 4 * std::sin(x / 5.0);
        if (y > hill2) {
          r = 20 + (y - hill2) * 0.3, g = 30 + (y - hill2) * 0.5, b = 40;
        } else if (y > hill1) {
          r = 60, g = 50, b = 80;
        }
        pixels[y * n + x] = rgb565(r + grain, g + grain, b + grain);
      }
    }
    image = make_image(pixels, n);
  }
  return &image;
}

static const lv_image_dsc_t *graphic_art() {
  static std::vector<uint16_t> pixels;
  static lv_image_dsc_t image;
  const int n = MediaPlayerView::art_size(); // 180, or 270 on the hd screen: made again when it changes
  if (pixels.size() != (size_t)n * n) {
    pixels.resize(n * n);
    for (int y = 0; y < n; y++) {
      for (int x = 0; x < n; x++) {
        // A vertical teal-to-navy gradient with a flat circle and band.
        double t = y / (double)n;
        uint16_t c = rgb565(32 * (1 - t) + 16, 160 * (1 - t) + 32, 168 * (1 - t) + 72);
        if (std::hypot(x - 90.0, y - 80.0) < 46) {
          c = rgb565(248, 200, 64);
        } else if (y > 140 && y < 152) {
          c = rgb565(240, 240, 240);
        }
        pixels[y * n + x] = c;
      }
    }
    image = make_image(pixels, n);
  }
  return &image;
}

// --- Pages -------------------------------------------------------------------------------------

static BootStatus boot;
static void build_boot(lv_obj_t *root, bool landscape) {
  BootScreen::build(root, landscape);
  boot = BootStatus();
  boot.time = "12:34";
  boot.date = "Friday 13 November";
  boot.wifi = "Home WiFi";
  boot.ip = "192.168.1.188";
  boot.mqtt = "MQTT connected";
  boot.loading = "Loading config and status";
  boot.version = "Firmware 0.3.1111";
  BootScreen::show(boot);
}
static void update_boot() {
  boot.loading = "Waiting for the manager";
  BootScreen::show(boot);
}

// The first dropdown under `obj`, depth first.
static lv_obj_t *find_dropdown(lv_obj_t *obj) {
  if (lv_obj_check_type(obj, &lv_dropdown_class)) {
    return obj;
  }
  for (uint32_t i = 0; i < lv_obj_get_child_count(obj); i++) {
    if (lv_obj_t *found = find_dropdown(lv_obj_get_child(obj, i))) {
      return found;
    }
  }
  return NULL;
}

static EntitiesState entities;
static void slot(int i, const char *name, const char *icon, bool on) {
  entities.slots[i].name = name;
  entities.slots[i].icon = icon;
  entities.slots[i].on = on;
  entities.slots[i].empty = false;
}

static void build_sources(lv_obj_t *root, bool landscape) {
  EntitiesView::build(root, landscape);
  entities = EntitiesState();
  entities.header = "Favorites";
  entities.size = 8;
  entities.can_prev = false;
  const char *names[] = {"Discover Weekly", "Jazz Classics", "KEXP 90.3", "Lo-Fi Beats",
                         "Morning Coffee", "Road Trip", "This Is Radiohead", "Chill Mix"};
  for (int i = 0; i < 8; i++) {
    slot(i, names[i], NULL, i == 2);
  }
  EntitiesView::show(entities);
}
static void update_sources() {
  entities.slots[2].on = false;
  entities.slots[5].on = true;
  EntitiesView::show(entities);
}

static LightState light;
static void build_light_kelvin(lv_obj_t *root, bool landscape) {
  LightView::build(root, landscape);
  light = LightState();
  light.name = "Kitchen pendants";
  light.brightness = 70;
  light.color_temperature = 40;
  LightView::show(light);
}
static void update_light_kelvin() {
  light.color_temperature = 75;
  LightView::show(light);
}

static void build_light_color(lv_obj_t *root, bool landscape) {
  LightView::build(root, landscape);
  light = LightState();
  light.name = "Accent strip";
  light.color_mode = true;
  light.brightness = 60;
  light.hue = 280;
  light.saturation = 80;
  LightView::show(light);
}
static void update_light_color() {
  light.hue = 120;
  LightView::show(light);
}

static ThermostatState thermostat;
static void build_thermostat(lv_obj_t *root, bool landscape) {
  ThermostatView::build(root, landscape);
  thermostat = ThermostatState();
  thermostat.name = "Lounge";
  thermostat.can_page = true;
  thermostat.current = "71.5\xC2\xB0" "F";
  thermostat.set_label = "Heat to";
  thermostat.set_value = "68\xC2\xB0" "F";
  struct {
    const char *name, *value, *icon;
  } options[] = {
      {"Mode", "Heat", NSPM_ICON_FIRE},     {"Fan", "Auto", NSPM_ICON_FAN_AUTO}, {"Preset", "Eco", NSPM_ICON_LEAF},
      {"Swing", "Off", NSPM_ICON_ARROW_OSCILLATING}, {"Speed", "Low", NSPM_ICON_FAN_SPEED_1},
  };
  for (int i = 0; i < 5; i++) {
    thermostat.options[i].name = options[i].name;
    thermostat.options[i].value = options[i].value;
    thermostat.options[i].icon = options[i].icon;
  }
  ThermostatView::show(thermostat);
}
static void update_thermostat() {
  thermostat.set_value = "69\xC2\xB0" "F";
  ThermostatView::show(thermostat);
}

static CoverState cover;
static void build_cover(lv_obj_t *root, bool landscape) {
  CoverView::build(root, landscape);
  cover = CoverState();
  cover.name = "Lounge blinds";
  cover.state = "Open, 75%";
  cover.is_open = true;
  cover.position = 75;
  CoverView::show(cover);
}
static void update_cover() {
  cover.state = "Closing";
  cover.position = 40;
  CoverView::show(cover);
}

static MediaPlayerState media;
static void media_mock(const lv_image_dsc_t *art) {
  media = MediaPlayerState();
  media.name = "James\xE2\x80\x99s Caf\xC3\xA9"; // Glyphs only the Latin fallback fonts have
  media.title = "Everything In Its Right Place";
  media.artist = "Radiohead";
  media.album = "Kid A";
  media.art = art;
  media.playing = true;
  media.volume = 40;
  media.position = 42;
  media.elapsed = "1:42";
  media.duration = "4:11";
  media.has_source = true;
}
static void build_media_photo(lv_obj_t *root, bool landscape) {
  MediaPlayerView::build(root, landscape);
  media_mock(photo_art());
  MediaPlayerView::show(media);
}
static void update_media_volume() {
  media.volume = 45;
  MediaPlayerView::show(media);
}
static void build_media_graphic(lv_obj_t *root, bool landscape) {
  MediaPlayerView::build(root, landscape);
  media_mock(graphic_art());
  media.title = "Teardrop";
  media.artist = "Massive Attack";
  media.album = "Mezzanine";
  MediaPlayerView::show(media);
}
static void update_media_track() {
  // Next track: new text and the photo replacing the graphic cover.
  media.title = "Everything In Its Right Place";
  media.artist = "Radiohead";
  media.album = "Kid A";
  media.art = photo_art();
  media.position = 0;
  media.elapsed = "0:00";
  MediaPlayerView::show(media);
}
static void build_media_noart(lv_obj_t *root, bool landscape) {
  MediaPlayerView::build(root, landscape);
  media_mock(NULL);
  media.title = "KEXP 90.3 FM";
  media.artist = "The Morning Show";
  media.album = "";
  media.position = -1;
  media.controlling_source = true;
  media.can_previous = media.can_next = false;
  MediaPlayerView::show(media);
}
static void update_media_pause() {
  media.playing = false;
  MediaPlayerView::show(media);
}

static ScreensaverState saver;
static void saver_mock() {
  saver = ScreensaverState();
  saver.time = "12:34";
  saver.am_pm = "PM";
  saver.date = "Friday 13 November";
  saver.outside_icon = NSPM_ICON_WEATHER_PARTLY_CLOUDY;
  saver.outside = "54\xC2\xB0" "F";
  saver.inside = "71\xC2\xB0" "F";
  saver.max_min = "61\xC2\xB0 / 47\xC2\xB0";
  saver.rain = "20%";
  saver.wind = "8 mph";
  saver.sunrise = "6:42 AM";
  saver.sunset = "4:51 PM";
  struct {
    const char *day, *icon, *max_min, *rain, *wind;
  } days[] = {
      {"Sat", NSPM_ICON_WEATHER_SUNNY, "58\xC2\xB0/44\xC2\xB0", "0%", "6 mph"},
      {"Sun", NSPM_ICON_WEATHER_PARTLY_CLOUDY, "60\xC2\xB0/46\xC2\xB0", "10%", "5 mph"},
      {"Mon", NSPM_ICON_WEATHER_RAINY, "55\xC2\xB0/45\xC2\xB0", "80%", "12 mph"},
      {"Tue", NSPM_ICON_WEATHER_CLOUDY, "52\xC2\xB0/41\xC2\xB0", "30%", "9 mph"},
      {"Wed", NSPM_ICON_WEATHER_POURING, "50\xC2\xB0/39\xC2\xB0", "60%", "14 mph"},
  };
  for (int i = 0; i < 5; i++) {
    saver.forecast[i].day = days[i].day;
    saver.forecast[i].icon = days[i].icon;
    saver.forecast[i].max_min = days[i].max_min;
    saver.forecast[i].rain = days[i].rain;
    saver.forecast[i].wind = days[i].wind;
  }
}
static void build_saver_weather(lv_obj_t *root, bool landscape) {
  ScreensaverView::build(root, landscape);
  saver_mock();
  ScreensaverView::show(saver);
}
static void update_saver_tick() {
  saver.time = "12:35";
  ScreensaverView::show(saver);
}
static void build_saver_clock(lv_obj_t *root, bool landscape) {
  ScreensaverView::build(root, landscape);
  saver_mock();
  saver.weather = false;
  saver.background = false;
  ScreensaverView::show(saver);
}

// The calendar card. Events as the page formats them: a heading per day, "time | title" rows, and
// the event under way as "Now".
static void saver_calendar(int events) {
  struct Event {
    const char *day, *time, *summary;
    bool now;
  };
  static const Event all[] = {
      {"Today", "Now", "Lunch with Sam", true},
      {"Today", "3:00 PM", "Dentist", false},
      {"Today", "5:30 PM", "Soccer practice (Oliver)", false},
      {"Today", "7:00 PM", "Book club", false},
      {"Tomorrow", "All day", "Bin day", false},
      {"Tomorrow", "9:00 AM", "Standup", false},
      {"Tomorrow", "12:30 PM", "Haircut", false},
      {"Tomorrow", "6:00 PM", "Dinner at Alex's", false},
      {"Wed 18", "All day", "School holiday", false},
      {"Wed 18", "8:15 AM", "Car service", false},
      {"Wed 18", "11:00 AM", "Plumber", false},
      {"Wed 18", "4:00 PM", "Piano lesson", false},
  };
  saver.calendar.clear();
  for (int i = 0; i < events && i < (int)(sizeof(all) / sizeof(all[0])); i++) {
    if (saver.calendar.empty() || saver.calendar.back().heading != all[i].day) {
      saver.calendar.push_back(CalendarDay{all[i].day, {}});
    }
    saver.calendar.back().rows.push_back(CalendarRow{all[i].time, all[i].summary, all[i].now});
  }
  saver.empty_text = "No events in the next 48 hours";
}
// The weather card, then the calendar card: shown on the calendar, as after the first turn.
static void saver_cards(lv_obj_t *root, bool landscape, int events, bool background) {
  ScreensaverView::build(root, landscape);
  saver_mock();
  saver.background = background;
  saver.base_seconds = 10;
  saver.cards = {{ScreensaverCardType::CALENDAR, 15}};
  saver_calendar(events);
  ScreensaverView::show(saver);
  ScreensaverView::next_card();
}
// Weather and calendar: the first frame is the weather, the update the turn to the calendar.
static void build_saver_rotation(lv_obj_t *root, bool landscape) {
  saver_cards(root, landscape, 7, true);
  ScreensaverView::next_card();
}
static void update_saver_turn() { ScreensaverView::next_card(); }
static void build_saver_weather_plain(lv_obj_t *root, bool landscape) {
  build_saver_weather(root, landscape);
  saver.background = false;
  ScreensaverView::show(saver);
}
static void build_saver_calendar_0(lv_obj_t *root, bool landscape) { saver_cards(root, landscape, 0, true); }
static void build_saver_calendar_1(lv_obj_t *root, bool landscape) { saver_cards(root, landscape, 1, true); }
static void build_saver_calendar_7(lv_obj_t *root, bool landscape) { saver_cards(root, landscape, 7, true); }
static void build_saver_calendar_12(lv_obj_t *root, bool landscape) { saver_cards(root, landscape, 12, true); }
static void build_saver_calendar_plain(lv_obj_t *root, bool landscape) { saver_cards(root, landscape, 7, false); }
static void build_saver_calendar_0_plain(lv_obj_t *root, bool landscape) { saver_cards(root, landscape, 0, false); }
// A title far too long for its row, with emoji the fonts lack, and a long "now" time.
static void build_saver_calendar_long(lv_obj_t *root, bool landscape) {
  saver_cards(root, landscape, 3, true);
  saver.calendar[0].rows[0].time = "Now \xC2\xB7 until 4:00 PM";
  saver.calendar[0].rows[0].summary = "Lunch with Sam at the new ramen place";
  saver.date = "Wednesday 30 September";
  saver.calendar[0].rows[1].summary = "\xF0\x9F\x8E\x82 Grandma's 90th birthday party \xF0\x9F\x8E\x89 at the community hall on Main Street";
  ScreensaverView::show(saver);
}
// Events come and go while the calendar is shown: the card stays, the lines change.
static void update_saver_calendar() {
  saver_calendar(4);
  ScreensaverView::show(saver);
}
// The date-time screensaver with the calendar as its only card: the clock header over it, no turns.
static void build_saver_datetime_calendar(lv_obj_t *root, bool landscape) {
  ScreensaverView::build(root, landscape);
  saver_mock();
  saver.weather = false;
  saver.background = false;
  saver.cards = {{ScreensaverCardType::CALENDAR, 0}};
  saver_calendar(7);
  ScreensaverView::show(saver);
}
static void build_saver_datetime_calendar_bg(lv_obj_t *root, bool landscape) {
  build_saver_datetime_calendar(root, landscape);
  saver.background = true;
  ScreensaverView::show(saver);
}

// The to-do card. Lists as ScreensaverPage fills them: the first open items in HA's order, and the due line
// through todo_due_text. Shown after `turns` turns of the rotation (weather first, then each eligible list).
static ScreensaverTodoCard todo_card(const char *name, int open, std::vector<std::string> next, const char *due = "", ScreensaverTodoCard::Urgency urgency = ScreensaverTodoCard::Urgency::NONE) {
  ScreensaverTodoCard card;
  card.eligible = open > 0;
  card.name = name;
  card.open_count = open;
  card.next = std::move(next);
  card.due = due;
  card.urgency = urgency;
  return card;
}
static void saver_todo(lv_obj_t *root, bool landscape, std::vector<ScreensaverTodoCard> lists, int turns = 1, bool background = true) {
  ScreensaverView::build(root, landscape);
  saver_mock();
  saver.background = background;
  saver.base_seconds = 10;
  saver.cards = {{ScreensaverCardType::TODO, 15}};
  saver.todos = std::move(lists);
  ScreensaverView::show(saver);
  for (int i = 0; i < turns; i++) {
    ScreensaverView::next_card();
  }
}
using Urgency = ScreensaverTodoCard::Urgency;
static const std::vector<std::string> ROUTINE = {"Brush teeth", "Get dressed", "Shoes & bag", "Pack lunch"};
static void build_saver_todo_1(lv_obj_t *root, bool landscape) { saver_todo(root, landscape, {todo_card("Oliver's Routine", 1, {"Brush teeth"})}); }
static void build_saver_todo_5(lv_obj_t *root, bool landscape) { saver_todo(root, landscape, {todo_card("Oliver's Routine", 5, ROUTINE, "by 7:55 AM")}); }
static void build_saver_todo_3(lv_obj_t *root, bool landscape) { saver_todo(root, landscape, {todo_card("Oliver's Routine", 3, {"Brush teeth", "Get dressed", "Shoes & bag"})}); }
static void build_saver_todo_wrap(lv_obj_t *root, bool landscape) {
  saver_todo(root, landscape,
             {todo_card("Oliver's Routine", 3, {"Brush your teeth for two whole minutes and rinse the sink out properly afterwards", "Get dressed for school", "Shoes & bag"}, "in 12 min")});
}
static void build_saver_todo_due_12(lv_obj_t *root, bool landscape) { saver_todo(root, landscape, {todo_card("Oliver's Routine", 3, ROUTINE, "in 12 min")}); }
static void build_saver_todo_due_3(lv_obj_t *root, bool landscape) { saver_todo(root, landscape, {todo_card("Oliver's Routine", 3, ROUTINE, "in 3 min", Urgency::SOON)}); }
static void build_saver_todo_due_by(lv_obj_t *root, bool landscape) { saver_todo(root, landscape, {todo_card("Oliver's Routine", 3, ROUTINE, "by 7:55 AM")}); }
static void build_saver_todo_late(lv_obj_t *root, bool landscape) { saver_todo(root, landscape, {todo_card("Oliver's Routine", 3, ROUTINE, "5 min late", Urgency::LATE)}); }
static void build_saver_todo_plain(lv_obj_t *root, bool landscape) { saver_todo(root, landscape, {todo_card("Oliver's Routine", 5, ROUTINE, "in 3 min", Urgency::SOON)}, 1, false); }
// Two lists in the rotation: weather, list one, list two. Each card is rendered.
static std::vector<ScreensaverTodoCard> two_lists() {
  return {todo_card("Oliver's Routine", 3, {"Brush teeth", "Get dressed", "Shoes & bag"}, "in 12 min"),
          todo_card("Alex's Routine", 4, {"Wake up", "Breakfast", "Pack lunch", "Water bottle"}, "by 7:55 AM")};
}
static void build_saver_todo_two_a(lv_obj_t *root, bool landscape) { saver_todo(root, landscape, two_lists(), 1); }
static void build_saver_todo_two_b(lv_obj_t *root, bool landscape) { saver_todo(root, landscape, two_lists(), 2); }
// A list that is done drops out of the rotation: the update empties list one, so the card turns to the next.
static void update_saver_todo_done() {
  saver.todos[0] = todo_card("Oliver's Routine", 0, {});
  ScreensaverView::show(saver);
}
// The date-time screensaver with only a to-do card and no list open: the centred clock, then the header and card
// when a list opens.
static void build_saver_datetime_todo_none(lv_obj_t *root, bool landscape) {
  ScreensaverView::build(root, landscape);
  saver_mock();
  saver.weather = false;
  saver.background = false;
  saver.cards = {{ScreensaverCardType::TODO, 15}};
  saver.todos = {todo_card("Oliver's Routine", 0, {}), todo_card("Alex's Routine", 0, {})};
  ScreensaverView::show(saver);
}
static void update_saver_todo_opens() {
  saver.todos[1] = todo_card("Alex's Routine", 2, {"Wake up", "Breakfast"}, "in 12 min");
  ScreensaverView::show(saver);
}

// The energy card, through the page's formatting (EnergyFormat): $9.38 a day at 3.6 kW, 6 lights on.
static EnergyValues energy_values() {
  EnergyValues v;
  v.received = true;
  v.power = EnergyValues::AVAILABLE;
  v.power_watts = 3580;
  v.cost = EnergyValues::AVAILABLE;
  v.cost_per_day = 9.38;
  v.currency = "USD";
  v.currency_symbol = "$";
  v.lights = EnergyValues::AVAILABLE;
  v.lights_on = 6;
  return v;
}
// The weather card, then the energy card: shown on the energy card, as after the first turn.
static void saver_energy(lv_obj_t *root, bool landscape, const EnergyValues &values, bool background = true) {
  ScreensaverView::build(root, landscape);
  saver_mock();
  saver.background = background;
  saver.base_seconds = 10;
  saver.cards = {{ScreensaverCardType::ENERGY, 15}};
  saver.energy = EnergyFormat::format(values);
  ScreensaverView::show(saver);
  ScreensaverView::next_card();
}
static void build_saver_energy(lv_obj_t *root, bool landscape) { saver_energy(root, landscape, energy_values()); }
// More lights go on while the card is shown: over the threshold it turns to the alert colour.
static void update_saver_energy_alert() {
  EnergyValues v = energy_values();
  v.lights_on = 16;
  v.lights_alert = true;
  saver.energy = EnergyFormat::format(v);
  ScreensaverView::show(saver);
}
static void build_saver_energy_alert(lv_obj_t *root, bool landscape) {
  EnergyValues v = energy_values();
  v.lights_on = 16;
  v.lights_alert = true;
  saver_energy(root, landscape, v);
}
// No price: the power is the large figure, and there is no power line.
static void build_saver_energy_no_price(lv_obj_t *root, bool landscape) {
  EnergyValues v = energy_values();
  v.cost = EnergyValues::NOT_CONFIGURED;
  saver_energy(root, landscape, v);
}
static void build_saver_energy_exporting(lv_obj_t *root, bool landscape) {
  EnergyValues v = energy_values();
  v.power_watts = -400;
  v.cost_per_day = -1.05;
  v.lights_on = 0;
  saver_energy(root, landscape, v);
}
// Home Assistant is disconnected.
static void build_saver_energy_unavailable(lv_obj_t *root, bool landscape) {
  EnergyValues v = energy_values();
  v.power = v.cost = v.lights = EnergyValues::UNAVAILABLE;
  saver_energy(root, landscape, v);
}
// No update has arrived yet.
static void build_saver_energy_waiting(lv_obj_t *root, bool landscape) { saver_energy(root, landscape, EnergyValues{}); }
static void build_saver_energy_lights_only(lv_obj_t *root, bool landscape) {
  EnergyValues v = energy_values();
  v.power = v.cost = EnergyValues::NOT_CONFIGURED;
  saver_energy(root, landscape, v);
}
static void build_saver_energy_power_only(lv_obj_t *root, bool landscape) {
  EnergyValues v = energy_values();
  v.lights = EnergyValues::NOT_CONFIGURED;
  saver_energy(root, landscape, v);
}
static void build_saver_energy_euro(lv_obj_t *root, bool landscape) {
  EnergyValues v = energy_values();
  v.currency = "EUR";
  v.currency_symbol = "\xE2\x82\xAC"; // The euro sign
  v.cost_per_day = 12.44;
  v.power_watts = 1940;
  v.lights_on = 1;
  saver_energy(root, landscape, v);
}
static void build_saver_energy_plain(lv_obj_t *root, bool landscape) {
  EnergyValues v = energy_values();
  v.lights_on = 16;
  v.lights_alert = true;
  saver_energy(root, landscape, v, false);
}

static MenuState menu;
static void build_menu(lv_obj_t *root, bool landscape) {
  MenuView::build(root, landscape);
  DialogView::build(root, landscape);
  menu = MenuState();
  menu.items[0] = {NSPM_ICON_PALETTE, "Look", "", false};
  menu.items[1] = {NSPM_ICON_SPRAY_BOTTLE, "Clean screen", "", false};
  menu.items[2] = {NSPM_ICON_TIMER_OUTLINE, "Timers", "4:32", true, true};
  MenuView::show(menu);
}
static DialogState reboot_dialog() {
  DialogState dialog;
  dialog.visible = true;
  dialog.title = "Reboot the panel?";
  dialog.message = "It restarts and reconnects to the manager in about 30 seconds.";
  dialog.confirm = "Reboot";
  dialog.danger = true;
  return dialog;
}
static void update_menu_dialog() { DialogView::show(reboot_dialog()); }
static void build_menu_dialog(lv_obj_t *root, bool landscape) {
  build_menu(root, landscape);
  DialogView::show(reboot_dialog());
}
static void update_dialog_close() { DialogView::show(DialogState()); }

// The look picker, with the look the page is drawn in selected (none for a combination it does not
// offer, such as NSPM_THEME=grey over a background).
static LookState look;
static int drawn_look() {
  return Looks::find(Background::name(Background::current()), Theme::palette().name);
}
static void build_look(lv_obj_t *root, bool landscape) {
  LookView::build(root, landscape);
  look = LookState();
  look.selected = drawn_look();
  LookView::show(look);
}
static void update_look() {
  look.selected = (look.selected + 1) % Looks::COUNT;
  LookView::show(look);
}

// The timers pages (TimerView): the list, the set page and the alarm.
static TimersState timers_state(int count) {
  static const char *remaining[] = {"4:32", "12:05", "59:59", "1:02:03"};
  static const char *total[] = {"5:00", "15:00", "1:00:00", "1:30:00"};
  TimersState state;
  for (int i = 0; i < count; i++) {
    TimerRow row;
    row.id = i + 1;
    row.remaining = remaining[i];
    row.total = total[i];
    state.rows.push_back(row);
  }
  state.can_add = count < TimerView::MAX_ROWS;
  return state;
}
static void build_timers_2(lv_obj_t *root, bool landscape) {
  TimerView::build_timers(root, landscape);
  TimerView::show(timers_state(2));
}
static void update_timers_2() {
  TimersState state = timers_state(2);
  state.rows[0].remaining = "4:31";
  state.rows[1].remaining = "12:04";
  TimerView::show(state);
}
static void build_timers_4(lv_obj_t *root, bool landscape) {
  TimerView::build_timers(root, landscape);
  TimerView::show(timers_state(4));
}
static void build_timers_1(lv_obj_t *root, bool landscape) {
  TimerView::build_timers(root, landscape);
  TimerView::show(timers_state(1));
}
static void build_timer_set(lv_obj_t *root, bool landscape) {
  TimerView::build_set(root, landscape);
  TimerView::show(TimerSetState());
}
static void update_timer_set() {
  TimerSetState state;
  state.hours = 0;
  state.minutes = 0;
  state.seconds = 0;
  TimerView::show(state); // Start is disabled
}
static void build_timer_alarm(lv_obj_t *root, bool landscape) {
  TimerView::build_alarm(root, landscape);
  TimerAlarmState state;
  state.duration = "10:00";
  state.note = "timer";
  TimerView::show(state);
}
static void update_timer_alarm() {
  TimerAlarmState state;
  state.title = "2 timers done";
  state.duration = "10:00";
  state.note = "+1 more";
  TimerView::show(state);
}

static CleanScreenState clean;
static void build_clean(lv_obj_t *root, bool landscape) {
  CleanScreenView::build(root, landscape);
  clean = CleanScreenState();
  clean.remaining = 100;
  CleanScreenView::show(clean);
}
static void update_clean() {
  clean.remaining = 99;
  CleanScreenView::show(clean);
}


// --- Room pages (ROOM_PAGES_CONTRACT.md sections 1 and 7) --------------------------------------------
// The fixture rooms, as OverviewView and TilesView draw them. "room-overview-*" are the overviews;
// "room-tiles-*" the tile pages (density, then the page).

static const char *const ROOMS[] = {"Kitchen", "Lounge", "Master Bedroom", "Office", "Garage"};

// Set by the "-mic" cases: the header with the hold-to-talk button, as on a board with microphones.
static bool fixture_has_mic = false;

static RoomChromeState room_chrome(const char *room, int page_index, int page_count) {
  RoomChromeState chrome;
  chrome.has_mic = fixture_has_mic;
  chrome.room = room;
  chrome.time = "12:34 PM";
  chrome.temperature = "72\xC2\xB0";
  chrome.page_index = page_index;
  chrome.page_count = page_count;
  for (const char *name : ROOMS) {
    chrome.rooms.push_back(name);
  }
  chrome.room_index = 0;
  return chrome;
}

// Overflow of the sections above the chips, reported by the view (nothing scrolls: it clips).
static int overflow_content = 0, overflow_body = 0;
static void note_overflow(int content, int body) {
  overflow_content = content;
  overflow_body = body;
}
static void report_height(lv_obj_t *root, const char *name, bool landscape) {
  const char *size = landscape ? "eu" : "us";
  if (overflow_content > 0) {
    printf("room height  %-30s %-2s: sections %d px exceed the body's %d px (clipped)\n", name, size, overflow_content, overflow_body);
  } else {
    printf("room height  %-30s %-2s: sections fit\n", name, size);
  }
  overflow_content = overflow_body = 0;
}

static OverviewState overview;
static const char *overview_name = "";

// fixture "full": 6 lights (A "Ceiling" 3, B "Table" 2, 1 ungrouped), media playing, 3 covers (mixed), thermostat, 9 scenes.
static void overview_full() {
  overview = OverviewState();
  overview.chrome = room_chrome("Kitchen", 0, 5);
  overview.lights.shown = true;
  overview.lights.on = true;
  overview.lights.brightness = 70;
  overview.lights.has_color_temperature = true;
  overview.lights.color_temperature = 40;
  overview.lights.groups[0] = {true, "Ceiling", 80, true};
  overview.lights.groups[1] = {true, "Table", 0, false}; // Off: the two toggles side by side
  overview.media = {true, "Kitchen Sonos", "Harvest Moon", "Neil Young", true, true, true};
  overview.covers = {true, 3, OverviewCovers::State::MIXED};
  overview.climate = {true, "Kitchen", "71\xC2\xB0", "68\xC2\xB0", NSPM_ICON_FIRE};
  overview.scene_chips = {"Dinner", "Bright", "Off", "Movie", "Night", "Morning", "Cleaning", "Party"}; // 9 scenes: the first 8
}
// fixture "living": a realistic big room: group B lights only, media, covers and four scene chips, all of which fit.
static void overview_living() {
  overview = OverviewState();
  overview.chrome = room_chrome("Living Room", 0, 3);
  overview.lights.shown = true;
  overview.lights.on = true;
  overview.lights.brightness = 50;
  overview.lights.has_color_temperature = true;
  overview.lights.color_temperature = 30;
  overview.lights.groups[1] = {true, "Table", 50, true};
  overview.media = {true, "Living Room Sonos", "Harvest Moon", "Neil Young", true, true, true};
  overview.covers = {true, 2, OverviewCovers::State::OPEN};
  overview.scene_chips = {"Dinner", "Movie", "Relax", "Off"};
}
static void overview_lights_only() {
  overview = OverviewState();
  overview.chrome = room_chrome("Office", 0, 2);
  overview.lights.shown = true;
  overview.lights.on = true;
  overview.lights.brightness = 60;
}
static void overview_no_lights() {
  overview = OverviewState();
  overview.chrome = room_chrome("Den", 0, 3);
  overview.media = {true, "Den TV", "", "", false, true, false};
  overview.covers = {true, 2, OverviewCovers::State::CLOSED};
  overview.scene_chips = {"Movie", "Night", "Morning", "Off"};
}
static void overview_climate_only() {
  overview = OverviewState();
  overview.chrome = room_chrome("Hallway", 0, 2);
  overview.climate = {true, "Hallway", "68\xC2\xB0", "", NSPM_ICON_POWER};
}
static void overview_long_names() {
  overview = OverviewState();
  overview.chrome = room_chrome("Master Bedroom Ensuite", 0, 2);
  overview.lights.shown = true;
  overview.lights.has_color_temperature = true;
  overview.lights.color_temperature = 20;
  overview.lights.brightness = 0;
  overview.scene_chips = {"Late Evening Relax", "Wake Up Slowly"};
}


// To-do rows (KIDS_ROUTINE.md step 3). "todo_*" are small rooms (a bedroom, the kitchen's lists alone); "full_todo" is the
// Kitchen with all of its sections plus two rows (open item 1).
static OverviewTodoRow todo_row(const char *name, int open, const char *next) {
  OverviewTodoRow r;
  r.name = name;
  r.open_count = open;
  r.next = next;
  return r;
}
static void overview_todo_one() {
  overview = OverviewState();
  overview.chrome = room_chrome("Oliver", 0, 2);
  overview.lights.shown = true;
  overview.lights.on = true;
  overview.lights.brightness = 60;
  overview.todos = {todo_row("Oliver's Routine", 4, "Brush teeth")};
  overview.scene_chips = {"Night", "Morning", "Off"};
}
static void overview_todo_two() {
  overview_todo_one();
  overview.chrome = room_chrome("Kitchen", 0, 4);
  overview.todos = {todo_row("Alex's Routine", 2, "Eat breakfast"), todo_row("Oliver's Routine", 3, "Take meds")};
}
static void overview_todo_mixed() { // Oliver's list is all done: no row for it
  overview_todo_one();
  overview.chrome = room_chrome("Kitchen", 0, 4);
  overview.todos = {todo_row("Alex's Routine", 1, "Shoes & bag")};
}
static void overview_todo_long() {
  overview_todo_one();
  overview.chrome = room_chrome("Kitchen", 0, 4);
  overview.todos = {todo_row("Oliver's Morning Routine Before School", 12, "Put your lunchbox, water bottle and library book in your school bag")};
}
static void overview_full_todo() {
  overview_full();
  overview.todos = {todo_row("Alex's Routine", 2, "Eat breakfast"), todo_row("Oliver's Routine", 3, "Take meds")};
}

static void build_overview(lv_obj_t *root, bool landscape, const char *name, void (*fixture)()) {
  fixture();
  OverviewView::on_overflow = note_overflow;
  OverviewView::build(root, landscape);
  OverviewView::show(overview);
  report_height(root, name, landscape);
}
#define OVERVIEW_CASE(case_name, fixture, ...) \
  static void build_room_overview_##fixture(lv_obj_t *root, bool landscape) { build_overview(root, landscape, case_name, overview_##fixture); }
OVERVIEW_CASE("room-overview-full", full)
OVERVIEW_CASE("room-overview-lights_only", lights_only)
OVERVIEW_CASE("room-overview-no_lights", no_lights)
OVERVIEW_CASE("room-overview-climate_only", climate_only)
OVERVIEW_CASE("room-overview-long_names", long_names)
OVERVIEW_CASE("room-overview-living", living)
OVERVIEW_CASE("room-overview-todo_one", todo_one)
OVERVIEW_CASE("room-overview-todo_two", todo_two)
OVERVIEW_CASE("room-overview-todo_mixed", todo_mixed)
OVERVIEW_CASE("room-overview-todo_long", todo_long)
OVERVIEW_CASE("room-overview-full_todo", full_todo)

static void build_room_overview_full_mic(lv_obj_t *root, bool landscape) {
  fixture_has_mic = true;
  build_overview(root, landscape, "room-overview-full-mic", overview_full);
  fixture_has_mic = false;
}
// Held: the meter at 60%, the icon red, the header a recording strip counting down from 15 s, the screen's
// edges lit. Then released and sent: the toast under the header.
static void update_mic_recording() {
  RoomChrome::mic_limit_ms = 15000;
  RoomChrome::show_mic_recording(true);
  RoomChrome::show_mic_level(60);
}
static void update_mic_toast() {
  RoomChrome::show_mic_recording(false);
  RoomChrome::show_toast("Sent", RoomChrome::Toast::OK);
}

static void update_overview_brightness() {
  overview.lights.brightness = 35;
  OverviewView::show(overview);
}
static void open_overview_picker() { lv_dropdown_open(find_dropdown(lv_screen_active())); }

static TilesState tiles;

static TileState tile(TileState::Kind kind, const char *name, const char *icon, bool known, bool on, const char *detail = "") {
  TileState t;
  t.kind = kind;
  t.name = name;
  t.icon = icon;
  t.known = known || kind == TileState::Kind::BUTTON || kind == TileState::Kind::SCENE;
  t.on = on;
  t.detail = detail;
  return t;
}

// fixture "full": 23 tiles in automatic order. Island is off, to be turned on; Sink and Under Cabinet
// have no state yet (and so do the 8th tile, a cover, and the thermostat).
static std::vector<TileState> full_tiles() {
  using K = TileState::Kind;
  std::vector<TileState> t = {
      tile(K::LIGHT, "Island", NSPM_ICON_CEILING_LIGHT, true, false, "Off"),
      tile(K::LIGHT, "Pendant", NSPM_ICON_LAMP, true, true, "70%"),
      tile(K::LIGHT, "Sink", NSPM_ICON_LIGHTBULB, false, false),
      tile(K::LIGHT, "Ceiling Spots", NSPM_ICON_CEILING_LIGHT, true, true, "100%"),
      tile(K::LIGHT, "Table Lamp", NSPM_ICON_LAMP, true, false, "Off"),
      tile(K::LIGHT, "Under Cabinet", NSPM_ICON_LIGHTBULB, false, false),
      tile(K::MEDIA, "Kitchen Sonos", NSPM_ICON_SPEAKER, true, true, "Playing"),
      tile(K::COVER, "Blinds Left", NSPM_ICON_BLINDS, false, false),
      tile(K::COVER, "Blinds Right", NSPM_ICON_BLINDS, true, true, "Open 40%"),
      tile(K::COVER, "Garage Door", NSPM_ICON_GARAGE, true, false, "Closed"),
      tile(K::CLIMATE, "Thermostat", NSPM_ICON_THERMOSTAT, false, false),
      tile(K::SWITCH, "Coffee Maker", NSPM_ICON_COFFEE_MAKER, true, true, "On"),
      tile(K::SWITCH, "Fan", NSPM_ICON_FAN, true, false, "Off"),
      tile(K::BUTTON, "Doorbell", NSPM_ICON_GESTURE_TAP_BUTTON, true, false),
  };
  for (const char *scene : {"Dinner", "Bright", "Off", "Movie", "Night", "Morning", "Cleaning", "Party", "Reading"}) {
    t.push_back(tile(K::SCENE, scene, NSPM_ICON_PALETTE_SWATCH, true, false));
  }
  return t;
}

// fixture "big": 40 tiles, 20 lights, 4 media players, 6 covers, 10 scenes.
static std::vector<TileState> big_tiles() {
  using K = TileState::Kind;
  std::vector<TileState> t;
  static const char *const light_names[] = {"Hall", "Landing", "Stairs", "Porch", "Study", "Guest", "Nursery", "Bath", "Mirror", "Closet",
                                            "Garage", "Shed", "Patio", "Deck", "Pool", "Path", "Gate", "Driveway", "Cellar", "Attic"};
  for (int i = 0; i < 20; i++) {
    const bool known = i % 5 != 4;
    t.push_back(tile(K::LIGHT, light_names[i], i % 2 ? NSPM_ICON_LAMP : NSPM_ICON_CEILING_LIGHT, known, i % 3 == 0, i % 3 == 0 ? "70%" : "Off"));
  }
  for (const char *name : {"Kitchen Sonos", "Lounge Sonos", "Study Speaker", "Patio Speaker"}) {
    t.push_back(tile(K::MEDIA, name, NSPM_ICON_SPEAKER, true, false, "Paused"));
  }
  for (const char *name : {"Blinds 1", "Blinds 2", "Blinds 3", "Blinds 4", "Garage Door", "Gate"}) {
    t.push_back(tile(K::COVER, name, NSPM_ICON_BLINDS, true, false, "Closed"));
  }
  for (const char *name : {"Dinner", "Bright", "Off", "Movie", "Night", "Morning", "Cleaning", "Party", "Reading", "Away"}) {
    t.push_back(tile(K::SCENE, name, NSPM_ICON_PALETTE_SWATCH, true, false));
  }
  return t;
}

static std::vector<TileState> long_name_tiles() {
  using K = TileState::Kind;
  return {
      tile(K::LIGHT, "Downstairs Hallway Ceiling Spots", NSPM_ICON_CEILING_LIGHT, true, true, "70%"),
      tile(K::LIGHT, "K\xC3\xBC" "chenarbeitsplattenbeleuchtung", NSPM_ICON_LIGHTBULB, true, false, "Off"),
      tile(K::LIGHT, "Lamp", NSPM_ICON_LAMP, true, true, "40%"),
      tile(K::LIGHT, "Bedside Reading Light Left", NSPM_ICON_LAMP, false, false),
  };
}

// This page of `all`: `count` tiles from `first`, `density` to a page.
static void build_tiles(lv_obj_t *root, bool landscape, const char *room, const std::vector<TileState> &all, int first, int density, int page_index,
                        int page_count) {
  tiles = TilesState();
  tiles.chrome = room_chrome(room, page_index, page_count);
  tiles.density = density;
  tiles.count = std::min<int>(density, (int)all.size() - first);
  for (int i = 0; i < tiles.count; i++) {
    tiles.tiles[i] = all[first + i];
  }
  TilesView::build(root, landscape);
  TilesView::show(tiles);
}
static void build_room_tiles_full_4(lv_obj_t *root, bool landscape) { build_tiles(root, landscape, "Kitchen", full_tiles(), 0, 4, 1, 5); }
static void build_room_tiles_full_6(lv_obj_t *root, bool landscape) { build_tiles(root, landscape, "Kitchen", full_tiles(), 0, 6, 1, 5); }
static void build_room_tiles_full_8(lv_obj_t *root, bool landscape) { build_tiles(root, landscape, "Kitchen", full_tiles(), 0, 8, 1, 4); }
static void build_room_tiles_big_6_first(lv_obj_t *root, bool landscape) { build_tiles(root, landscape, "Barn", big_tiles(), 0, 6, 1, 8); }
static void build_room_tiles_big_6_last(lv_obj_t *root, bool landscape) { build_tiles(root, landscape, "Barn", big_tiles(), 36, 6, 7, 8); }
static void build_room_tiles_long_names_6(lv_obj_t *root, bool landscape) {
  build_tiles(root, landscape, "Master Bedroom Ensuite", long_name_tiles(), 0, 6, 1, 2);
}

// Scenes held to be saved: the third is at 40%, then 80% (show_save: that tile's bar only).
static void build_room_tiles_save_6(lv_obj_t *root, bool landscape) {
  tiles = TilesState();
  build_tiles(root, landscape, "Barn", big_tiles(), 30, 6, 6, 8);
  TilesView::show_save(2, 40);
}
static void build_room_tiles_full_6_mic(lv_obj_t *root, bool landscape) {
  fixture_has_mic = true;
  build_tiles(root, landscape, "Kitchen", full_tiles(), 0, 6, 1, 5);
  fixture_has_mic = false;
}
static void update_save() { TilesView::show_save(2, 80); }

// A light turning on: tile 0 only, as one per-tile topic message would redraw it.
static void update_tile() {
  TileState t = tiles.tiles[0];
  t.known = true;
  t.on = true;
  t.detail = "70%";
  tiles.tiles[0] = t;
  TilesView::show_tile(0, t);
}

// The to-do view: this page's rows from `items` (summary, completed), `open` open items in the whole list.
struct TodoRow {
  const char *summary;
  bool completed;
  bool pending;
};
static TodoState todo;
static void build_todo(lv_obj_t *root, bool landscape, const char *name, std::vector<TodoRow> rows, int open, int page, int page_count, bool available = true,
                       const char *empty_text = "Nothing to do") {
  todo = TodoState();
  todo.name = name;
  todo.available = available;
  todo.open_count = open;
  todo.page = page;
  todo.page_count = page_count;
  todo.empty_text = empty_text;
  todo.count = std::min<int>(rows.size(), std::min(TodoView::rows_per_page(landscape), (int)TodoState::MAX_ROWS));
  for (int i = 0; i < todo.count; i++) {
    todo.rows[i].uid = "uid" + std::to_string(i);
    todo.rows[i].summary = rows[i].summary;
    todo.rows[i].completed = rows[i].completed;
    todo.rows[i].pending = rows[i].pending;
  }
  TodoView::build(root, landscape);
  TodoView::show(todo);
}
static const std::vector<TodoRow> routine = {
    {"Get dressed", false, false}, {"Brush teeth", false, false}, {"Pack school bag", false, false}, {"Put shoes on", false, false}, {"Feed the cat", false, false}};
static void build_todo_open(lv_obj_t *root, bool landscape) { build_todo(root, landscape, "Oliver's Routine", routine, 5, 0, 1); }
static void build_todo_mixed(lv_obj_t *root, bool landscape) {
  build_todo(root, landscape, "Oliver's Routine",
             {{"Pack school bag", false, false}, {"Put shoes on", false, false}, {"Get dressed", true, false}, {"Brush teeth", true, false}, {"Feed the cat", true, false}}, 2, 0, 1);
}
static void build_todo_paged(lv_obj_t *root, bool landscape) {
  build_todo(root, landscape, "Chores", {{"Empty the dishwasher", false, false}, {"Tidy your room", false, false}, {"Water the plants", false, false}, {"Take out the bins", false, false}, {"Set the table", false, false}, {"Walk the dog", false, false}}, 8, 0, 2);
}
static void build_todo_done(lv_obj_t *root, bool landscape) {
  build_todo(root, landscape, "Oliver's Routine", {{"Get dressed", true, false}, {"Brush teeth", true, false}, {"Pack school bag", true, false}}, 0, 0, 1);
}
static void build_todo_unavailable(lv_obj_t *root, bool landscape) { build_todo(root, landscape, "Oliver's Routine", {}, 0, 0, 1, false); }
static void build_todo_empty(lv_obj_t *root, bool landscape) { build_todo(root, landscape, "Shopping", {}, 0, 0, 1, true, "Nothing to do"); }
static void build_todo_long(lv_obj_t *root, bool landscape) {
  build_todo(root, landscape, "Master Bedroom Ensuite Weekend Routine",
             {{"Pick up all of the dirty clothes from the bedroom floor and put them in the laundry basket", false, false},
              {"Brush teeth", false, false},
              {"Supercalifragilisticexpialidocious homework folder", false, false},
              {"Say goodbye to Grandma", true, false}},
             3, 0, 1);
}
static void build_todo_pending(lv_obj_t *root, bool landscape) {
  build_todo(root, landscape, "Oliver's Routine",
             {{"Brush teeth", false, false}, {"Put shoes on", false, false}, {"Get dressed", true, true}, {"Pack school bag", false, true}, {"Feed the cat", true, false}}, 3, 0, 1);
}
static void update_todo_done() {
  todo.rows[0].completed = true;
  todo.rows[0].pending = false;
  todo.open_count = todo.open_count > 0 ? todo.open_count - 1 : 0;
  TodoView::show(todo);
}
static void build_room_tiles_todo(lv_obj_t *root, bool landscape) {
  using K = TileState::Kind;
  std::vector<TileState> t = {
      tile(K::LIGHT, "Ceiling", NSPM_ICON_CEILING_LIGHT, true, true, "70%"),
      tile(K::TODO, "Oliver's Routine", NSPM_ICON_CALENDAR, true, true, "3 left"),
      tile(K::TODO, "Chores", NSPM_ICON_CALENDAR, true, false, "All done"),
      tile(K::TODO, "Shopping", NSPM_ICON_CALENDAR, false, false),
      tile(K::SWITCH, "Fan", NSPM_ICON_FAN, true, false, "Off"),
      tile(K::SCENE, "Movie", NSPM_ICON_TELEVISION, true, false),
  };
  build_tiles(root, landscape, "Kitchen", t, 0, 6, 1, 1);
}

const std::vector<PageCase> &page_cases() {
  static const std::vector<PageCase> cases = {
      {"boot", build_boot, "loading text changes", update_boot},
      {"media-sources", build_sources, "source chosen", update_sources},
      {"light-temperature", build_light_kelvin, "colour temperature", update_light_kelvin},
      {"light-colour", build_light_color, "hue 280 -> 120", update_light_color},
      {"thermostat", build_thermostat, "setpoint 68 -> 69", update_thermostat},
      {"cover", build_cover, "closing, 75% -> 40%", update_cover},
      {"media-photo-art", build_media_photo, "volume 40 -> 45", update_media_volume},
      {"media-graphic-art", build_media_graphic, "next track, photo art", update_media_track},
      {"media-no-art", build_media_noart, "play -> pause", update_media_pause},
      {"screensaver-weather", build_saver_weather, "clock 12:34 -> 12:35", update_saver_tick},
      {"screensaver-clock", build_saver_clock, "clock 12:34 -> 12:35", update_saver_tick},
      {"screensaver-weather-plain", build_saver_weather_plain, "clock 12:34 -> 12:35", update_saver_tick},
      {"screensaver-rotation", build_saver_rotation, "turn: weather -> calendar", update_saver_turn},
      {"screensaver-calendar-0", build_saver_calendar_0, "turn: calendar -> weather", update_saver_turn},
      {"screensaver-calendar-0-plain", build_saver_calendar_0_plain, nullptr, nullptr},
      {"screensaver-calendar-1", build_saver_calendar_1, nullptr, nullptr},
      {"screensaver-calendar-7", build_saver_calendar_7, "events 7 -> 4", update_saver_calendar},
      {"screensaver-calendar-12", build_saver_calendar_12, nullptr, nullptr},
      {"screensaver-calendar-long", build_saver_calendar_long, nullptr, nullptr},
      {"screensaver-calendar-plain", build_saver_calendar_plain, nullptr, nullptr},
      {"screensaver-datetime-calendar", build_saver_datetime_calendar, "clock 12:34 -> 12:35", update_saver_tick},
      {"screensaver-datetime-calendar-bg", build_saver_datetime_calendar_bg, nullptr, nullptr},
      {"screensaver-todo-1", build_saver_todo_1, nullptr, nullptr},
      {"screensaver-todo-3", build_saver_todo_3, nullptr, nullptr},
      {"screensaver-todo-5", build_saver_todo_5, nullptr, nullptr},
      {"screensaver-todo-wrap", build_saver_todo_wrap, nullptr, nullptr},
      {"screensaver-todo-due-in-12", build_saver_todo_due_12, nullptr, nullptr},
      {"screensaver-todo-due-in-3", build_saver_todo_due_3, nullptr, nullptr},
      {"screensaver-todo-due-by", build_saver_todo_due_by, nullptr, nullptr},
      {"screensaver-todo-late", build_saver_todo_late, nullptr, nullptr},
      {"screensaver-todo-plain", build_saver_todo_plain, nullptr, nullptr},
      {"screensaver-todo-two-first", build_saver_todo_two_a, "list one done: turns to list two", update_saver_todo_done},
      {"screensaver-todo-two-second", build_saver_todo_two_b, nullptr, nullptr},
      {"screensaver-datetime-todo-none", build_saver_datetime_todo_none, "list two opens: header and card", update_saver_todo_opens},
      {"screensaver-energy", build_saver_energy, "lights 6 -> 16, alert", update_saver_energy_alert},
      {"screensaver-energy-alert", build_saver_energy_alert, nullptr, nullptr},
      {"screensaver-energy-no-price", build_saver_energy_no_price, nullptr, nullptr},
      {"screensaver-energy-exporting", build_saver_energy_exporting, nullptr, nullptr},
      {"screensaver-energy-unavailable", build_saver_energy_unavailable, nullptr, nullptr},
      {"screensaver-energy-waiting", build_saver_energy_waiting, nullptr, nullptr},
      {"screensaver-energy-lights-only", build_saver_energy_lights_only, nullptr, nullptr},
      {"screensaver-energy-power-only", build_saver_energy_power_only, nullptr, nullptr},
      {"screensaver-energy-euro", build_saver_energy_euro, nullptr, nullptr},
      {"screensaver-energy-plain", build_saver_energy_plain, nullptr, nullptr},
      {"menu", build_menu, "reboot dialog opens", update_menu_dialog},
      {"menu-dialog", build_menu_dialog, "dialog closes", update_dialog_close},
      {"look", build_look, "another look selected", update_look},
      {"timers-1", build_timers_1, nullptr, nullptr},
      {"timers-2", build_timers_2, "a second passes", update_timers_2},
      {"timers-4", build_timers_4, nullptr, nullptr},
      {"timer-set", build_timer_set, "0:00:00, Start disabled", update_timer_set},
      {"timer-alarm", build_timer_alarm, "a second timer done", update_timer_alarm},
      {"clean-screen", build_clean, "countdown tick", update_clean},
      {"room-overview-full", build_room_overview_full, "master brightness 70 -> 35", update_overview_brightness},
      {"room-overview-full-mic", build_room_overview_full_mic, "mic held, level 60", update_mic_recording},
      {"room-overview-full-mic-sent", build_room_overview_full_mic, "released: Sent toast", update_mic_toast},
      {"room-overview-living", build_room_overview_living, nullptr, nullptr},
      {"room-overview-todo_one", build_room_overview_todo_one, nullptr, nullptr},
      {"room-overview-todo_two", build_room_overview_todo_two, nullptr, nullptr},
      {"room-overview-todo_mixed", build_room_overview_todo_mixed, nullptr, nullptr},
      {"room-overview-todo_long", build_room_overview_todo_long, nullptr, nullptr},
      {"room-overview-full_todo", build_room_overview_full_todo, nullptr, nullptr},
      {"room-overview-full-picker", build_room_overview_full, "room list opens", open_overview_picker},
      {"room-overview-lights_only", build_room_overview_lights_only, nullptr, nullptr},
      {"room-overview-no_lights", build_room_overview_no_lights, nullptr, nullptr},
      {"room-overview-climate_only", build_room_overview_climate_only, nullptr, nullptr},
      {"room-overview-long_names", build_room_overview_long_names, nullptr, nullptr},
      {"room-tiles-full-4", build_room_tiles_full_4, "light turns on (show_tile)", update_tile},
      {"room-tiles-full-6", build_room_tiles_full_6, "light turns on (show_tile)", update_tile},
      {"room-tiles-full-6-mic", build_room_tiles_full_6_mic, "mic held, level 60", update_mic_recording},
      {"room-tiles-full-8", build_room_tiles_full_8, "light turns on (show_tile)", update_tile},
      {"room-tiles-big-6-first", build_room_tiles_big_6_first, "light turns on (show_tile)", update_tile},
      {"room-tiles-save-6", build_room_tiles_save_6, "save bar 40% -> 80%", update_save},
      {"room-tiles-big-6-last", build_room_tiles_big_6_last, nullptr, nullptr},
      {"todo-open", build_todo_open, nullptr, nullptr},
      {"todo-mixed", build_todo_mixed, nullptr, nullptr},
      {"todo-paged", build_todo_paged, nullptr, nullptr},
      {"todo-done", build_todo_done, nullptr, nullptr},
      {"todo-unavailable", build_todo_unavailable, nullptr, nullptr},
      {"todo-empty", build_todo_empty, nullptr, nullptr},
      {"todo-long", build_todo_long, nullptr, nullptr},
      {"todo-pending", build_todo_pending, "pending row confirmed", update_todo_done},
      {"room-tiles-todo", build_room_tiles_todo, nullptr, nullptr},
      {"room-tiles-long_names-6", build_room_tiles_long_names_6, "light turns on (show_tile)", update_tile},
  };
  return cases;
}

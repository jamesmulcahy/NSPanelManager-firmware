#include <ConfigManager.hpp>
#include <InterfaceManager.hpp>
#include <LvglText.hpp>
#include <LvglUi.hpp>
#include <MenuPage.hpp>
#include <MqttManager.hpp>
#include <NSPM_ConfigManager.hpp>
#include <NSPM_ConfigManager_event.hpp>
#include <OverviewPage.hpp>
#include <PanelClock.hpp>
#include <RoomChrome.hpp>
#include <RoomManager.hpp>
#include <RoomPages.hpp>
#include <ScreensaverPage.hpp>
#include <TilesPage.hpp>
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <ctime>
#include <esp_log.h>
#include <vector>

static const char *TAG = "RoomPages";

int RoomPages::light_count(const NSPanelRoomStatus &status) {
  return std::max<int>(status.num_lights, status.num_group_a_lights + status.num_group_b_lights);
}

std::shared_ptr<NSPanelRoomStatus> RoomPages::status() {
  std::shared_ptr<NSPanelRoomStatus> status;
  if (RoomManager::get_home_page_status(&status) != ESP_OK || status == nullptr) {
    return nullptr;
  }
  // RoomManager keeps the last room's status until the new room's arrives.
  if ((uint32_t)status->id != RoomManager::get_current_room_id()) {
    return nullptr;
  }
  return status;
}

RoomPages::Sequence RoomPages::sequence() {
  std::shared_ptr<const RoomLayout> layout = RoomManager::get_layout();
  if (layout == nullptr) {
    return {true, 0}; // No layout (yet): the overview alone, from the room's status
  }
  const int tile_pages = layout->tile_pages();
  // Does the overview have anything to show? Until the room's status has arrived the lights are not known:
  // keep the overview, rather than open on the tiles and move the user when it does.
  // The rows it shows (media, covers, climate) count too.
  std::shared_ptr<NSPanelRoomStatus> room = RoomPages::status();
  bool content = room == nullptr || RoomPages::light_count(*room) > 0;
  for (const RoomTile &tile : layout->tiles) {
    content = content || tile.kind == RoomTileKind::SCENE || tile.kind == RoomTileKind::MEDIA_PLAYER || tile.kind == RoomTileKind::COVER ||
              tile.kind == RoomTileKind::THERMOSTAT;
  }
  return {content || tile_pages == 0, tile_pages};
}

int RoomPages::index() {
  if (RoomPages::_on_overview) {
    return 0;
  }
  return (RoomPages::sequence().overview ? 1 : 0) + RoomPages::_tile_page;
}

bool RoomPages::showing() {
  return InterfaceManager::is_current_page(OverviewPage::unshow) || InterfaceManager::is_current_page(TilesPage::unshow);
}

// The default room as of the config the page is shown with: handle_config_update() follows it when it moves.
static void note_default_room(std::atomic<int32_t> &last_default_room) {
  std::shared_ptr<NSPanelConfig> config;
  if (NSPM_ConfigManager::get_config(&config) == ESP_OK && config) {
    last_default_room = config->default_room;
  }
}

void RoomPages::note_overview() {
  note_default_room(RoomPages::_last_default_room);
  RoomPages::_on_overview = true;
  RoomPages::_page_room = RoomManager::get_current_room_id();
}

void RoomPages::note_tile_page(int tile_page) {
  note_default_room(RoomPages::_last_default_room);
  RoomPages::_tile_page = tile_page;
  RoomPages::_on_overview = false;
  RoomPages::_page_room = RoomManager::get_current_room_id();
}

void RoomPages::_show_current() {
  // Where the user is, fitted to what the room has now.
  const Sequence seq = RoomPages::sequence();
  if (RoomPages::_on_overview && !seq.overview) {
    RoomPages::_on_overview = false;
    RoomPages::_tile_page = 0;
  }
  if (!RoomPages::_on_overview) {
    if (seq.tile_pages == 0) {
      RoomPages::_on_overview = true;
    } else {
      RoomPages::_tile_page = std::clamp<int>(RoomPages::_tile_page, 0, seq.tile_pages - 1);
    }
  }
  if (RoomPages::_on_overview) {
    OverviewPage::show();
  } else {
    TilesPage::show(RoomPages::_tile_page);
  }
}

void RoomPages::show_home() {
  std::lock_guard<std::recursive_mutex> navigating(RoomPages::_navigation_mutex);
  RoomPages::_on_overview = true;
  RoomPages::_tile_page = 0;
  RoomPages::_page_room = RoomManager::get_current_room_id();
  RoomPages::_show_current();
}

void RoomPages::show_remembered() {
  std::lock_guard<std::recursive_mutex> navigating(RoomPages::_navigation_mutex);
  if (RoomPages::_page_room != RoomManager::get_current_room_id()) {
    RoomPages::show_home(); // The room changed while the detail page was up
    return;
  }
  RoomPages::_show_current();
}

void RoomPages::swipe(int direction) {
  std::lock_guard<std::recursive_mutex> navigating(RoomPages::_navigation_mutex);
  if (!RoomPages::showing()) {
    return; // Left for another page between the swipe and here
  }
  const Sequence seq = RoomPages::sequence();
  const int target = RoomPages::index() + direction;
  if (target < 0 || target >= seq.count()) {
    return; // No wrap: the ends stay where they are
  }
  if (seq.overview && target == 0) {
    RoomPages::_on_overview = true;
  } else {
    RoomPages::_on_overview = false;
    RoomPages::_tile_page = target - (seq.overview ? 1 : 0);
  }
  ESP_LOGD(TAG, "Swipe to page %d of %d.", target, seq.count());
  RoomPages::_show_current();
}

void RoomPages::_after_room_change() {
  RoomPages::show_home();
}

void RoomPages::previous_room() {
  std::lock_guard<std::recursive_mutex> navigating(RoomPages::_navigation_mutex);
  RoomManager::go_to_previous_room();
  RoomPages::_after_room_change();
}

void RoomPages::next_room() {
  std::lock_guard<std::recursive_mutex> navigating(RoomPages::_navigation_mutex);
  RoomManager::go_to_next_room();
  RoomPages::_after_room_change();
}

void RoomPages::select_room(int index) {
  std::lock_guard<std::recursive_mutex> navigating(RoomPages::_navigation_mutex);
  std::vector<RoomManager::RoomName> rooms = RoomManager::room_names();
  if (index < 0 || index >= (int)rooms.size() || rooms[index].id == RoomManager::get_current_room_id()) {
    return;
  }
  RoomManager::go_to_room_id(rooms[index].id);
  RoomPages::_after_room_change();
}

void RoomPages::open_menu() {
  MenuPage::show();
}

void RoomPages::request_reconcile() {
  if (!RoomPages::_reconcile_pending.exchange(true) && !LvglUi::defer([]() { RoomPages::reconcile(); })) {
    RoomPages::_reconcile_pending = false; // Not queued: the next event or the minute asks again
    RoomPages::note_dropped("a reconcile");
  }
}

void RoomPages::note_dropped(const char *what) {
  if (!RoomPages::_resync.exchange(true)) {
    ESP_LOGW(TAG, "Dropped %s: the screen may be stale until the next event or tick.", what);
  }
}

bool RoomPages::take_resync() {
  const bool dropped_here = RoomPages::_resync.exchange(false);
  const bool dropped_there = RoomManager::take_dropped_events();
  return dropped_here || dropped_there;
}

void RoomPages::reconcile() {
  RoomPages::_reconcile_pending = false;
  std::lock_guard<std::recursive_mutex> navigating(RoomPages::_navigation_mutex);
  if (!RoomPages::showing()) {
    return;
  }
  RoomManager::retry_holds(); // Any tile topic that failed to subscribe
  const uint32_t room = RoomManager::get_current_room_id();
  if (RoomPages::_page_room != room) {
    // The room changed under the page (the screensaver, the default room, a picker race): its first page.
    RoomPages::show_home();
    return;
  }
  // What the page should be now, and whether it is.
  const Sequence seq = RoomPages::sequence();
  bool overview = RoomPages::_on_overview;
  int tile_page = RoomPages::_tile_page;
  if (overview && !seq.overview) {
    overview = false;
    tile_page = 0;
  }
  if (!overview && seq.tile_pages == 0) {
    overview = true;
  }
  if (!overview) {
    tile_page = std::clamp(tile_page, 0, seq.tile_pages - 1);
  }
  const bool on_overview_page = InterfaceManager::is_current_page(OverviewPage::unshow);
  if (overview != on_overview_page || (!overview && tile_page != RoomPages::_tile_page)) {
    RoomPages::_on_overview = overview;
    RoomPages::_tile_page = tile_page;
    RoomPages::_show_current();
  } else if (overview) {
    OverviewPage::render();
  } else {
    TilesPage::render();
  }
}

void RoomPages::fill_chrome(RoomChromeState &chrome, int page_index, int page_count) {
  const uint32_t current = RoomManager::get_current_room_id();
  std::string name;
  for (const RoomManager::RoomName &room : RoomManager::room_names()) {
    if (room.id == current) {
      chrome.room_index = (int)chrome.rooms.size();
      name = room.name;
    }
    chrome.rooms.push_back(room.name.empty() ? "Room " + std::to_string(room.id) : LvglText::utf8(room.name.c_str()));
  }
  if (name.empty()) {
    std::shared_ptr<NSPanelRoomStatus> room = RoomPages::status();
    name = room != nullptr ? room->name : "";
  }
  chrome.room = name.empty() ? "Room " + std::to_string(current) : LvglText::utf8(name.c_str());
  chrome.can_prev_room = chrome.can_next_room = chrome.rooms.size() > 1;
  chrome.page_index = page_index;
  chrome.page_count = page_count;

  std::shared_ptr<NSPanelConfig> config;
  if (PanelClock::is_set() && NSPM_ConfigManager::get_config(&config) == ESP_OK && config) {
    time_t now = time(NULL);
    struct tm local;
    localtime_r(&now, &local);
    char text[16];
    strftime(text, sizeof(text), config->clock_us_style ? "%l:%M %p" : "%H:%M", &local);
    chrome.time = text[0] == ' ' ? text + 1 : text;
  }
  // The panel's own sensor, whole degrees (the manager's text is "21.5"); nothing until it has measured.
  const std::string measured = ScreensaverPage::inside_temperature();
  char *end = NULL;
  const float degrees = strtof(measured.c_str(), &end);
  if (!measured.empty() && end != measured.c_str() && *end == '\0') {
    chrome.temperature = std::to_string((int)lroundf(degrees)) + "\xC2\xB0";
  }
}

void RoomPages::send_tile_tap(int kind, int32_t id) {
  NSPanelMQTTManagerCommand__TileTap tap = NSPANEL_MQTTMANAGER_COMMAND__TILE_TAP__INIT;
  tap.kind = (NSPanelRoomLayout__Tile__Kind)kind;
  tap.id = id;
  NSPanelMQTTManagerCommand cmd = NSPANEL_MQTTMANAGER_COMMAND__INIT;
  cmd.command_data_case = NSPANEL_MQTTMANAGER_COMMAND__COMMAND_DATA_TILE_TAP;
  cmd.tile_tap = &tap;
  cmd.nspanel_id = NSPM_ConfigManager::get_nspanel_id();
  ESP_LOGD(TAG, "Tile tap: kind %d, id %ld.", kind, (long)id);

  const size_t packed_length = nspanel_mqttmanager_command__get_packed_size(&cmd);
  std::vector<uint8_t> buffer(packed_length);
  if (nspanel_mqttmanager_command__pack(&cmd, buffer.data()) != packed_length) {
    ESP_LOGE(TAG, "Failed to pack the tile tap.");
    return;
  }
  if (MqttManager::publish(NSPM_ConfigManager::get_manager_command_topic(), (const char *)buffer.data(), packed_length, false) != ESP_OK) {
    ESP_LOGE(TAG, "Failed to send the tile tap.");
  }
}

void RoomPages::handle_config_update(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data) {
  // The default room moved: a panel showing the old one follows. Default loop.
  std::shared_ptr<NSPanelConfig> config;
  if (NSPM_ConfigManager::get_config(&config) != ESP_OK || !config) {
    ESP_LOGW(TAG, "Failed to get the new config. Can not tell if the default room has changed.");
    return;
  }
  const int32_t last = RoomPages::_last_default_room.exchange(config->default_room);
  if (last >= 0 && config->default_room != last && RoomManager::get_current_room_id() == (uint32_t)last) {
    ESP_LOGD(TAG, "Default room page changed. Navigating to new default room.");
    RoomManager::go_to_room_id(config->default_room);
  }
}

void RoomPages::retry_dropped() {
  // Without this a dropped draw waited for the next event or the minute, up to a minute of a stale screen whose
  // buttons act for what the page now holds (a burst of screen_cmd and default room changes left the overview
  // drawn for the old room, and its taps were dropped as for a room no longer shown). By the next tick the burst
  // that filled the queue has usually drained; if it has not, the reconcile's draw is dropped and noted again.
  if (!RoomPages::showing() || (!RoomPages::_resync.load() && !RoomManager::dropped_events_pending())) {
    return; // Nothing owed; or not on a room page, whose next show draws it whole (the flags wait for it)
  }
  if (RoomPages::take_resync()) {
    RoomPages::reconcile();
  }
}

void RoomPages::on_minute() {
  // LvglUi's task, once a minute: the clock in the corner, and a full look at the page if something was dropped.
  if (RoomPages::take_resync() && RoomPages::showing()) {
    RoomPages::reconcile();
  } else if (InterfaceManager::is_current_page(OverviewPage::unshow)) {
    OverviewPage::render();
  } else if (InterfaceManager::is_current_page(TilesPage::unshow)) {
    TilesPage::render();
  }
}

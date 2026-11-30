#include <BuzzerManager.hpp>
#include <ConfigManager.hpp>
#include <InterfaceManager.hpp>
#include <LvglText.hpp>
#include <LvglUi.hpp>
#include <MqttManager.hpp>
#include <NSPM_ConfigManager.hpp>
#include <NSPM_ConfigManager_event.hpp>
#include <OverviewPage.hpp>
#include <OverviewView.hpp>
#include <RoomManager.hpp>
#include <RoomManager_event.hpp>
#include <RoomPages.hpp>
#include <algorithm>
#include <esp_log.h>
#include <memory>
#include <protobuf_nspanel.pb-c.h>
#include <vector>

static const char *TAG = "OverviewPage";

OverviewPage::Snapshot OverviewPage::_drawn;

void OverviewPage::show() {
  esp_log_level_set(TAG, ConfigManager::log_level);
  esp_log_level_set("RoomPages", ConfigManager::log_level);

  std::shared_ptr<PageHandlers> handlers = InterfaceManager::begin_page(OverviewPage::unshow);
  if (LvglUi::active()) {
    OverviewView::on_action = [](OverviewView::Action action, int32_t value) {
      // GUI task: what the page shows now is what the user touched, whatever the room is by the time LvglUi's task gets to it.
      Snapshot snapshot = OverviewPage::_drawn;
      if (action == OverviewView::Action::SCENE_CHIP) {
        snapshot.scene_id = value >= 0 && value < (int)OverviewPage::_drawn_chips.size() ? OverviewPage::_drawn_chips[value] : -1;
      }
      LvglUi::defer([action, value, snapshot]() { OverviewPage::_action((int)action, value, snapshot); });
    };
    OverviewView::is_swipe = []() { return LvglUi::swiping(); };
    OverviewView::on_overflow = [](int content_px, int body_px) {
      // GUI task. Once per room: show() runs on every state change.
      static uint32_t logged_room = 0;
      const uint32_t room = RoomManager::get_current_room_id();
      if (logged_room != room) {
        logged_room = room;
        ESP_LOGI("Overview", "room %u content %d px exceeds %d px", (unsigned)room, content_px, body_px);
      }
    };
    LvglUi::on_minute = []() { RoomPages::on_minute(); };
    // The room list needs every room's name; most arrive only once (ROOM_NAMES_UPDATED).
    RoomManager::request_room_names();
  }
  ESP_LOGD(TAG, "Showing the overview.");
  RoomPages::note_overview();
  RoomManager::set_visible_tiles(0, 0); // No tile is on screen (the overview shows no tile's state yet)

  handlers->add_to(RoomManager::event_loop(), ROOMMANAGER_EVENT, ESP_EVENT_ANY_ID, OverviewPage::_handle_roommanager_event);
  handlers->add(NSPM_CONFIGMANAGER_EVENT, nspm_configmanager_event::CONFIG_LOADED, RoomPages::handle_config_update);
  OverviewPage::render();
}

void OverviewPage::unshow() {
  // Event handlers stop with the page: InterfaceManager only dispatches to the current page.
}

void OverviewPage::_handle_roommanager_event(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data) {
  // RoomManager's loop: only draw, or ask LvglUi's task, which may change the page.
  if (RoomPages::take_resync()) {
    RoomPages::request_reconcile(); // Something was dropped: look at everything, which covers this event too
    return;
  }
  switch (event_id) {
  case roommanager_event_t::HOME_PAGE_UPDATED:
  case roommanager_event_t::ROOM_LAYOUT_UPDATED:
    RoomPages::request_reconcile(); // The status or the layout may add or remove the overview
    break;
  case roommanager_event_t::ROOM_NAMES_UPDATED:
    OverviewPage::render(); // The room list
    break;
  default:
    break; // Tile states: the overview shows none until F4
  }
}

void OverviewPage::render() {
  if (!LvglUi::active() || !InterfaceManager::is_current_page(OverviewPage::unshow)) {
    return;
  }
  OverviewState state;
  std::shared_ptr<const RoomLayout> layout = RoomManager::get_layout();
  std::shared_ptr<NSPanelRoomStatus> status = RoomPages::status();
  const RoomPages::Sequence sequence = RoomPages::sequence();
  RoomPages::fill_chrome(state.chrome, 0, sequence.count());

  if (status != nullptr) {
    OverviewLights &lights = state.lights;
    const bool grouped = status->num_lights > 0 || status->num_group_a_lights > 0 || status->num_group_b_lights > 0;
    lights.shown = RoomPages::light_count(*status) > 0;
    lights.on = (grouped ? status->num_lights_on : status->num_ceiling_lights_on + status->num_table_lights_on) > 0;
    lights.brightness = status->average_dim_level;
    // The colour-temperature count only counts if the manager says it sent one (an older manager doesn't: show the slider).
    lights.has_color_temperature = !status->color_temperature_lights_known || status->num_color_temperature_lights > 0;
    lights.color_temperature = status->average_color_temperature;
    lights.groups[0].shown = (grouped ? status->num_group_a_lights : status->num_ceiling_lights) > 0;
    lights.groups[0].name = layout != nullptr && !layout->group_a_name.empty() ? LvglText::utf8(layout->group_a_name) : "Ceiling";
    lights.groups[0].brightness = grouped ? status->group_a_dim_level : status->ceiling_lights_dim_level;
    lights.groups[1].shown = (grouped ? status->num_group_b_lights : status->num_table_lights) > 0;
    lights.groups[1].name = layout != nullptr && !layout->group_b_name.empty() ? LvglText::utf8(layout->group_b_name) : "Table";
    lights.groups[1].brightness = grouped ? status->group_b_dim_level : status->table_lights_dim_level;
  }
  std::vector<int32_t> chips;
  if (layout != nullptr) {
    for (const RoomTile &tile : layout->tiles) {
      if (tile.kind == RoomTileKind::SCENE && (int)state.scene_chips.size() < OVERVIEW_MAX_SCENE_CHIPS) {
        state.scene_chips.push_back(LvglText::utf8(tile.name));
        chips.push_back(tile.id);
      }
    }
  }
  const uint32_t room = RoomManager::get_current_room_id();
  LvglUi::show(LvglUi::View::OVERVIEW, OverviewView::build, [state, layout, chips, room]() {
    OverviewView::show(state);
    OverviewPage::_drawn.room = room;
    OverviewPage::_drawn.layout = layout;
    OverviewPage::_drawn_chips = chips;
  });
}

void OverviewPage::_send_lights_command(uint32_t room, int affect, bool has_brightness, int32_t brightness, bool has_kelvin, int32_t kelvin) {
  if (room != RoomManager::get_current_room_id()) {
    ESP_LOGD(TAG, "Room %u is no longer the room: light command dropped.", (unsigned)room);
    return;
  }
  NSPanelMQTTManagerCommand__FirstPageTurnLightOn turn_light_on = NSPANEL_MQTTMANAGER_COMMAND__FIRST_PAGE_TURN_LIGHT_ON__INIT;
  turn_light_on.has_brightness_value = has_brightness;
  turn_light_on.brightness_slider_value = has_brightness ? brightness : 0;
  turn_light_on.has_kelvin_value = has_kelvin;
  turn_light_on.kelvin_slider_value = has_kelvin ? kelvin : 0;
  turn_light_on.affect_lights = (NSPanelMQTTManagerCommand__AffectLightsOptions)affect;
  turn_light_on.global = false;
  turn_light_on.selected_room = room;

  NSPanelMQTTManagerCommand cmd = NSPANEL_MQTTMANAGER_COMMAND__INIT;
  cmd.command_data_case = NSPANEL_MQTTMANAGER_COMMAND__COMMAND_DATA_FIRST_PAGE_TURN_ON;
  cmd.first_page_turn_on = &turn_light_on;
  cmd.nspanel_id = NSPM_ConfigManager::get_nspanel_id();

  const size_t packed_length = nspanel_mqttmanager_command__get_packed_size(&cmd);
  std::vector<uint8_t> buffer(packed_length);
  if (nspanel_mqttmanager_command__pack(&cmd, buffer.data()) != packed_length) {
    ESP_LOGE(TAG, "Failed to pack the light command.");
    return;
  }
  if (MqttManager::publish(NSPM_ConfigManager::get_manager_command_topic(), (const char *)buffer.data(), packed_length, false) != ESP_OK) {
    ESP_LOGE(TAG, "Failed to send the light command.");
  }
}

void OverviewPage::_toggle_lights(uint32_t room) {
  std::shared_ptr<NSPanelRoomStatus> status = RoomPages::status();
  std::shared_ptr<NSPanelConfig> config;
  if (status == nullptr || (uint32_t)status->id != room || NSPM_ConfigManager::get_config(&config) != ESP_OK || !config) {
    return; // No status of the room that was touched (yet)
  }
  const bool grouped = status->num_lights > 0 || status->num_group_a_lights > 0 || status->num_group_b_lights > 0;
  const bool on = (grouped ? status->num_lights_on : status->num_ceiling_lights_on + status->num_table_lights_on) > 0;
  int32_t brightness = 0; // Off, if any is on
  if (!on) {
    brightness = OverviewPage::_last_brightness > 0 ? OverviewPage::_last_brightness.load() : config->default_light_brightess;
  }
  OverviewPage::_send_lights_command(room, NSPANEL_MQTTMANAGER_COMMAND__AFFECT_LIGHTS_OPTIONS__ALL, true, brightness, false, 0);
}

void OverviewPage::_action(int action, int32_t value, const Snapshot &snapshot) {
  if (!InterfaceManager::is_current_page(OverviewPage::unshow)) {
    return; // Left the page before the action got here.
  }
  const uint32_t room = snapshot.room;
  const bool touches_room = action != (int)OverviewView::Action::PREV_ROOM && action != (int)OverviewView::Action::NEXT_ROOM &&
                            action != (int)OverviewView::Action::SELECT_ROOM && action != (int)OverviewView::Action::MENU;
  if (touches_room && room != RoomManager::get_current_room_id()) {
    ESP_LOGD(TAG, "Action %d was for room %u, which is no longer the room: dropped.", action, (unsigned)room);
    return;
  }
  switch ((OverviewView::Action)action) {
  case OverviewView::Action::LIGHTS_TOGGLE:
    OverviewPage::_toggle_lights(room);
    break;
  case OverviewView::Action::BRIGHTNESS:
  case OverviewView::Action::GROUP_A_BRIGHTNESS:
  case OverviewView::Action::GROUP_B_BRIGHTNESS: {
    std::shared_ptr<NSPanelConfig> config;
    int32_t brightness = value;
    if (NSPM_ConfigManager::get_config(&config) == ESP_OK && config && brightness >= config->raise_light_level_to_100_above) {
      brightness = 100;
    }
    if (brightness > 0) {
      OverviewPage::_last_brightness = brightness;
    }
    const int affect = (OverviewView::Action)action == OverviewView::Action::BRIGHTNESS
                           ? NSPANEL_MQTTMANAGER_COMMAND__AFFECT_LIGHTS_OPTIONS__ALL
                       : (OverviewView::Action)action == OverviewView::Action::GROUP_A_BRIGHTNESS
                           ? NSPANEL_MQTTMANAGER_COMMAND__AFFECT_LIGHTS_OPTIONS__CEILING_LIGHTS  // Group A
                           : NSPANEL_MQTTMANAGER_COMMAND__AFFECT_LIGHTS_OPTIONS__TABLE_LIGHTS;   // Group B
    OverviewPage::_send_lights_command(room, affect, true, brightness, false, 0);
    break;
  }
  case OverviewView::Action::COLOR_TEMPERATURE:
    OverviewPage::_send_lights_command(room, NSPANEL_MQTTMANAGER_COMMAND__AFFECT_LIGHTS_OPTIONS__ALL, false, 0, true, value);
    break;
  case OverviewView::Action::SCENE_CHIP: {
    // The scene the chip stood for when it was touched; gone if the layout was republished since without it.
    std::shared_ptr<const RoomLayout> layout = RoomManager::get_layout();
    if (snapshot.scene_id < 0 || layout != snapshot.layout) {
      ESP_LOGD(TAG, "Scene chip %d was redrawn since it was touched: dropped.", (int)value);
      break;
    }
    // The chips raise their own sound (the touch sound is not played for them): the scene's, or the plain one if none is set.
    if (!BuzzerManager::raise_event(buzzer_event_t::SCENE_ACTIVATED) && LvglUi::touch_sound) {
      BuzzerManager::raise_event(buzzer_event_t::TOUCH);
    }
    RoomPages::send_tile_tap((int)RoomTileKind::SCENE, snapshot.scene_id);
    break;
  }
  case OverviewView::Action::PREV_ROOM:
    RoomPages::previous_room();
    break;
  case OverviewView::Action::NEXT_ROOM:
    RoomPages::next_room();
    break;
  case OverviewView::Action::SELECT_ROOM:
    RoomPages::select_room(value);
    break;
  case OverviewView::Action::MENU:
    RoomPages::open_menu();
    break;
  default:
    break; // The media, cover and climate rows are hidden until F4; the room list opening needs nothing
  }
}

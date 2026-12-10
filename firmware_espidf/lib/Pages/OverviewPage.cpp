#include <BuzzerManager.hpp>
#include <EntityPage.hpp>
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
#include <RoomRows.hpp>
#include <TodoPage.hpp>
#include <algorithm>
#include <cstdio>
#include <esp_log.h>
#include <esp_timer.h>
#include <memory>
#include <protobuf_nspanel.pb-c.h>
#include <vector>

// Defined here, not `static inline` in the header: see check_static_init.py.
std::vector<int32_t> OverviewPage::_drawn_chips;
std::mutex OverviewPage::_render_mutex;
std::mutex OverviewPage::_pending_mutex;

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
    LvglUi::on_tick = []() { RoomPages::retry_dropped(); };
    RoomPages::init_mic();
    // The room list needs every room's name; most arrive only once (ROOM_NAMES_UPDATED).
    RoomManager::request_room_names();
  }
  ESP_LOGD(TAG, "Showing the overview.");
  RoomPages::note_overview();
  RoomManager::set_visible_tiles(0, 0); // No tile page is on screen (the rows' tiles are held with the rest)

  handlers->add_to(RoomManager::event_loop(), ROOMMANAGER_EVENT, ESP_EVENT_ANY_ID, OverviewPage::_handle_roommanager_event);
  handlers->add(NSPM_CONFIGMANAGER_EVENT, nspm_configmanager_event::CONFIG_LOADED, RoomPages::handle_config_update);
  OverviewPage::render();
}

void OverviewPage::unshow() {
  RoomPages::cancel_mic();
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
  case roommanager_event_t::ROOM_TILE_UPDATED:
    if (event_data != NULL) {
      // Only the tiles the media, covers and climate rows read; render() redraws the rows without rebuilding the page.
      std::shared_ptr<const RoomLayout> layout = RoomManager::get_layout();
      const int32_t index = *static_cast<int32_t *>(event_data);
      if (layout != nullptr && index >= 0 && index < (int32_t)layout->tiles.size()) {
        const RoomTileKind kind = layout->tiles[index].kind;
        if (kind == RoomTileKind::MEDIA_PLAYER || kind == RoomTileKind::COVER || kind == RoomTileKind::THERMOSTAT) {
          OverviewPage::render();
        } else if (kind == RoomTileKind::TODO) {
          RoomPages::request_reconcile(); // A list with open items is overview content: the overview may appear or go
        }
      }
    }
    break;
  default:
    break;
  }
}

void OverviewPage::render() {
  if (!LvglUi::active() || !InterfaceManager::is_current_page(OverviewPage::unshow)) {
    return;
  }
  // One render at a time, reads and post together, so a slower render cannot land after a newer one.
  std::lock_guard<std::mutex> render_lock(OverviewPage::_render_mutex);
  OverviewState state;
  std::shared_ptr<const RoomLayout> layout;
  std::vector<RoomTileState> tile_states;
  RoomManager::get_row_states(&layout, &tile_states);
  Snapshot drawn;
  std::shared_ptr<NSPanelRoomStatus> status = RoomPages::status();
  const RoomPages::Sequence sequence = RoomPages::sequence();
  RoomPages::fill_chrome(state.chrome, 0, sequence.count());

  if (status != nullptr) {
    OverviewLights &lights = state.lights;
    lights.shown = RoomPages::light_count(*status) > 0;
    lights.on = status->num_lights_on > 0;
    lights.brightness = status->average_dim_level;
    // The colour-temperature count only counts if the manager says it sent one (an older manager doesn't: show the slider).
    lights.has_color_temperature = !status->color_temperature_lights_known || status->num_color_temperature_lights > 0;
    lights.color_temperature = status->average_color_temperature;
    lights.groups[0].shown = status->num_group_a_lights > 0;
    lights.groups[0].name = layout != nullptr && !layout->group_a_name.empty() ? LvglText::utf8(layout->group_a_name) : "Ceiling";
    lights.groups[0].brightness = status->group_a_dim_level;
    lights.groups[0].on = status->num_group_a_lights_on > 0;
    lights.groups[1].shown = status->num_group_b_lights > 0;
    lights.groups[1].name = layout != nullptr && !layout->group_b_name.empty() ? LvglText::utf8(layout->group_b_name) : "Table";
    lights.groups[1].brightness = status->group_b_dim_level;
    lights.groups[1].on = status->num_group_b_lights_on > 0;
  }
  std::vector<int32_t> chips;
  if (layout != nullptr) {
    for (const RoomTile &tile : layout->tiles) {
      if (tile.kind == RoomTileKind::SCENE && (int)state.scene_chips.size() < OVERVIEW_MAX_SCENE_CHIPS) {
        state.scene_chips.push_back(LvglText::utf8(tile.name));
        chips.push_back(tile.id);
      }
    }
    OverviewPage::_fill_rows(state, drawn, *layout, tile_states);
    OverviewPage::_log_rows(state);
  }
  drawn.room = RoomManager::get_current_room_id();
  drawn.layout = layout;
  LvglUi::show(LvglUi::View::OVERVIEW, OverviewView::build, [state, drawn, chips]() {
    OverviewView::show(state);
    OverviewPage::_drawn = drawn;
    OverviewPage::_drawn_chips = chips;
  });
}

void OverviewPage::_fill_rows(OverviewState &state, Snapshot &snapshot, const RoomLayout &layout, const std::vector<RoomTileState> &tile_states) {
  const int media = room_rows::pick_media(layout.tiles, tile_states);
  if (media >= 0) {
    const RoomTileState &tile_state = tile_states[media];
    state.media.shown = true;
    state.media.player = LvglText::utf8(layout.tiles[media].name);
    state.media.title = tile_state.known ? LvglText::utf8(tile_state.media_title) : "";
    state.media.artist = tile_state.known ? LvglText::utf8(tile_state.media_artist) : "";
    state.media.playing = tile_state.known && tile_state.on;
    state.media.can_play_pause = tile_state.known;
    state.media.can_next = tile_state.known;
    snapshot.media_id = layout.tiles[media].id;
    snapshot.media_topic = layout.tiles[media].state_topic;
    snapshot.media_playing = state.media.playing;
  }

  // One row per to-do list with open items, in room order. The page is a different one when none has (RoomPages::sequence()).
  for (size_t i = 0; i < layout.tiles.size() && i < tile_states.size(); i++) {
    const RoomTile &tile = layout.tiles[i];
    if (tile.kind != RoomTileKind::TODO || tile_states[i].todo_open <= 0 || tile.state_topic.empty()) {
      continue;
    }
    if ((int)state.todos.size() >= OVERVIEW_MAX_TODO_ROWS) {
      break;
    }
    OverviewTodoRow row;
    row.name = LvglText::utf8(tile.name);
    row.open_count = tile_states[i].todo_open;
    row.next = LvglText::utf8(tile_states[i].todo_next);
    state.todos.push_back(std::move(row));
    snapshot.todo_rows.emplace_back(tile.id, tile.state_topic);
  }

  const int covers = room_rows::count_covers(layout.tiles);
  if (covers > 0) {
    state.covers.shown = true;
    state.covers.count = covers;
    state.covers.state = (OverviewCovers::State)room_rows::aggregate_covers(layout.tiles, tile_states);
  }

  const int climate = room_rows::pick_climate(layout.tiles);
  if (climate >= 0) {
    const RoomTile &tile = layout.tiles[climate];
    const RoomTileState &tile_state = tile_states[climate];
    state.climate.shown = true;
    state.climate.name = LvglText::utf8(tile.name);
    snapshot.climate_id = tile.id;
    snapshot.climate_index = climate;
    snapshot.climate_topic = tile.state_topic;
    if (tile_state.known) {
      float setpoint = tile_state.set_temperature;
      {
        std::lock_guard<std::mutex> lock(OverviewPage::_pending_mutex);
        OverviewPendingSetpoint &pending = OverviewPage::_pending_setpoint;
        if (pending.thermostat_id == tile.id) {
          if (setpoint != pending.from || esp_timer_get_time() >= pending.until_us) {
            pending.thermostat_id = -1; // The state has moved (it answered, or someone else set it), or the window is over
          } else {
            setpoint = pending.value;
          }
        }
      }
      state.climate.current = tile_state.has_current_temperature ? room_rows::temperature_text(tile_state.current_temperature) : "";
      state.climate.setpoint = setpoint != 0 ? room_rows::temperature_text(setpoint) : "";
      const char glyph[2] = {tile_state.thermostat_mode_icon, 0};
      state.climate.mode_icon = tile_state.thermostat_mode_icon != 0 ? thermostat_icon(glyph) : NULL;
    }
  }
}

void OverviewPage::_log_rows(const OverviewState &state) {
  // The rows as drawn, once per change (the tile states arrive often).
  static const char *const covers_names[] = {"unknown", "open", "closed", "opening", "closing", "mixed"};
  std::string todos;
  for (const OverviewTodoRow &todo : state.todos) {
    todos += (todos.empty() ? "" : "; ") + todo.name + " " + std::to_string(todo.open_count) + " " + todo.next;
  }
  char line[320];
  snprintf(line, sizeof(line), "Rows: media %s [%s - %s] %s, covers %d %s, climate %s [%s > %s], todo [%s]",
           state.media.shown ? state.media.player.c_str() : "-", state.media.title.c_str(), state.media.artist.c_str(),
           state.media.playing ? "playing" : "not playing", state.covers.shown ? state.covers.count : 0,
           state.covers.shown ? covers_names[(int)state.covers.state] : "-", state.climate.shown ? state.climate.name.c_str() : "-",
           state.climate.current.c_str(), state.climate.setpoint.c_str(), todos.c_str());
  static std::mutex mutex;
  static std::string last;
  std::lock_guard<std::mutex> lock(mutex);
  if (last != line) {
    last = line;
    ESP_LOGD(TAG, "%s", line);
  }
}

void OverviewPage::_publish_command(NSPanelMQTTManagerCommand &cmd, const char *what) {
  cmd.nspanel_id = NSPM_ConfigManager::get_nspanel_id();
  const size_t packed_length = nspanel_mqttmanager_command__get_packed_size(&cmd);
  std::vector<uint8_t> buffer(packed_length);
  if (nspanel_mqttmanager_command__pack(&cmd, buffer.data()) != packed_length) {
    ESP_LOGE(TAG, "Failed to pack the %s command.", what);
    return;
  }
  if (!MqttManager::publish_async(NSPM_ConfigManager::get_manager_command_topic(), buffer.data(), packed_length, false, 0, 2000)) {
    ESP_LOGE(TAG, "Failed to send the %s command.", what);
  }
}

void OverviewPage::_media_action(int action, const Snapshot &snapshot) {
  if (snapshot.media_id < 0 || RoomManager::get_layout() != snapshot.layout) {
    ESP_LOGD(TAG, "Media row was redrawn since it was touched: dropped.");
    return;
  }
  if ((OverviewView::Action)action == OverviewView::Action::MEDIA_OPEN) {
    if (!snapshot.media_topic.empty()) {
      EntityPage::show(snapshot.media_topic);
    }
    return;
  }
  NSPanelMQTTManagerCommand__MediaPlayerCommand media = NSPANEL_MQTTMANAGER_COMMAND__MEDIA_PLAYER_COMMAND__INIT;
  media.media_player_id = snapshot.media_id;
  if ((OverviewView::Action)action == OverviewView::Action::MEDIA_NEXT) {
    media.playback_action = NSPANEL_MQTTMANAGER_COMMAND__MEDIA_PLAYER_COMMAND__PLAYBACK_ACTION__NEXT_TRACK;
  } else {
    media.playback_action = snapshot.media_playing ? NSPANEL_MQTTMANAGER_COMMAND__MEDIA_PLAYER_COMMAND__PLAYBACK_ACTION__PAUSE
                                                   : NSPANEL_MQTTMANAGER_COMMAND__MEDIA_PLAYER_COMMAND__PLAYBACK_ACTION__PLAY;
  }
  NSPanelMQTTManagerCommand cmd = NSPANEL_MQTTMANAGER_COMMAND__INIT;
  cmd.command_data_case = NSPANEL_MQTTMANAGER_COMMAND__COMMAND_DATA_MEDIA_PLAYER_COMMAND;
  cmd.media_player_command = &media;
  OverviewPage::_publish_command(cmd, "media player");
}

void OverviewPage::_covers_action(int action, const Snapshot &snapshot) {
  if (snapshot.layout == nullptr || RoomManager::get_layout() != snapshot.layout) {
    ESP_LOGD(TAG, "Covers row was redrawn since it was touched: dropped.");
    return;
  }
  NSPanelMQTTManagerCommand__RoomCoversCommand covers = NSPANEL_MQTTMANAGER_COMMAND__ROOM_COVERS_COMMAND__INIT;
  covers.room_id = snapshot.room;
  switch ((OverviewView::Action)action) {
  case OverviewView::Action::COVERS_OPEN: covers.action = NSPANEL_MQTTMANAGER_COMMAND__COVER_COMMAND__ACTION__OPEN; break;
  case OverviewView::Action::COVERS_STOP: covers.action = NSPANEL_MQTTMANAGER_COMMAND__COVER_COMMAND__ACTION__STOP; break;
  default: covers.action = NSPANEL_MQTTMANAGER_COMMAND__COVER_COMMAND__ACTION__CLOSE; break;
  }
  NSPanelMQTTManagerCommand cmd = NSPANEL_MQTTMANAGER_COMMAND__INIT;
  cmd.command_data_case = NSPANEL_MQTTMANAGER_COMMAND__COMMAND_DATA_ROOM_COVERS_COMMAND;
  cmd.room_covers_command = &covers;
  OverviewPage::_publish_command(cmd, "all covers");
}

void OverviewPage::_pending_expired(void *) {
  // Timer task: the row goes back to the state's setpoint, drawn from the GUI task.
  LvglUi::defer([]() { OverviewPage::render(); });
}

void OverviewPage::_climate_action(int action, const Snapshot &snapshot) {
  if (snapshot.climate_id < 0 || RoomManager::get_layout() != snapshot.layout) {
    ESP_LOGD(TAG, "Climate row was redrawn since it was touched: dropped.");
    return;
  }
  if ((OverviewView::Action)action == OverviewView::Action::CLIMATE_OPEN) {
    if (!snapshot.climate_topic.empty()) {
      EntityPage::show(snapshot.climate_topic);
    }
    return;
  }
  RoomTileState tile_state;
  if (!RoomManager::get_tile_state(snapshot.layout, snapshot.climate_index, RoomTileKind::THERMOSTAT, &tile_state) || !tile_state.known) {
    return;
  }
  static esp_timer_handle_t pending_timer = NULL;
  const float step = tile_state.step_size > 0 ? tile_state.step_size : 1;
  float setpoint = tile_state.set_temperature;
  {
    // Step from the setpoint asked for last while the state has not caught up, so quick taps compound.
    std::lock_guard<std::mutex> lock(OverviewPage::_pending_mutex);
    const OverviewPendingSetpoint &pending = OverviewPage::_pending_setpoint;
    float from = setpoint;
    if (pending.thermostat_id == snapshot.climate_id && esp_timer_get_time() < pending.until_us && setpoint == pending.from) {
      setpoint = pending.value;
    }
    setpoint += (OverviewView::Action)action == OverviewView::Action::CLIMATE_UP ? step : -step;
    OverviewPage::_pending_setpoint = {snapshot.climate_id, from, setpoint, esp_timer_get_time() + 5000000};
    if (pending_timer == NULL) {
      esp_timer_create_args_t args = {};
      args.callback = OverviewPage::_pending_expired;
      args.name = "overview_setpoint";
      if (esp_timer_create(&args, &pending_timer) != ESP_OK) {
        pending_timer = NULL;
      }
    }
    if (pending_timer != NULL) {
      esp_timer_stop(pending_timer);
      esp_timer_start_once(pending_timer, 5000000 + 50000); // One redraw when the window ends
    }
  }
  NSPanelMQTTManagerCommand__ThermostatTemperatureCommand thermostat = NSPANEL_MQTTMANAGER_COMMAND__THERMOSTAT_TEMPERATURE_COMMAND__INIT;
  thermostat.thermostat_id = snapshot.climate_id;
  thermostat.temperature = setpoint;
  NSPanelMQTTManagerCommand cmd = NSPANEL_MQTTMANAGER_COMMAND__INIT;
  cmd.command_data_case = NSPANEL_MQTTMANAGER_COMMAND__COMMAND_DATA_THERMOSTAT_TEMPERATURE_COMMAND;
  cmd.thermostat_temperature_command = &thermostat;
  OverviewPage::_publish_command(cmd, "thermostat setpoint");
  OverviewPage::render(); // Show it now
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
  if (!MqttManager::publish_async(NSPM_ConfigManager::get_manager_command_topic(), buffer.data(), packed_length, false, 0, 2000)) {
    ESP_LOGE(TAG, "Failed to send the light command.");
  }
}

void OverviewPage::_toggle_lights(uint32_t room, int affect) {
  std::shared_ptr<NSPanelRoomStatus> status = RoomPages::status();
  std::shared_ptr<NSPanelConfig> config;
  if (status == nullptr || (uint32_t)status->id != room || NSPM_ConfigManager::get_config(&config) != ESP_OK || !config) {
    return; // No status of the room that was touched (yet)
  }
  const int32_t lights_on = affect == NSPANEL_MQTTMANAGER_COMMAND__AFFECT_LIGHTS_OPTIONS__GROUP_A   ? status->num_group_a_lights_on
                            : affect == NSPANEL_MQTTMANAGER_COMMAND__AFFECT_LIGHTS_OPTIONS__GROUP_B ? status->num_group_b_lights_on
                                                                                                     : status->num_lights_on;
  int32_t brightness = 0; // Off, if any is on
  if (lights_on <= 0) {
    brightness = OverviewPage::_last_brightness > 0 ? OverviewPage::_last_brightness.load() : config->default_light_brightess;
  }
  OverviewPage::_send_lights_command(room, affect, true, brightness, false, 0);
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
    OverviewPage::_toggle_lights(room, NSPANEL_MQTTMANAGER_COMMAND__AFFECT_LIGHTS_OPTIONS__ALL);
    break;
  case OverviewView::Action::GROUP_A_TOGGLE:
    OverviewPage::_toggle_lights(room, NSPANEL_MQTTMANAGER_COMMAND__AFFECT_LIGHTS_OPTIONS__GROUP_A);
    break;
  case OverviewView::Action::GROUP_B_TOGGLE:
    OverviewPage::_toggle_lights(room, NSPANEL_MQTTMANAGER_COMMAND__AFFECT_LIGHTS_OPTIONS__GROUP_B);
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
                           ? NSPANEL_MQTTMANAGER_COMMAND__AFFECT_LIGHTS_OPTIONS__GROUP_A
                           : NSPANEL_MQTTMANAGER_COMMAND__AFFECT_LIGHTS_OPTIONS__GROUP_B;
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
  case OverviewView::Action::MEDIA_OPEN:
  case OverviewView::Action::MEDIA_PLAY_PAUSE:
  case OverviewView::Action::MEDIA_NEXT:
    OverviewPage::_media_action(action, snapshot);
    break;
  case OverviewView::Action::COVERS_OPEN:
  case OverviewView::Action::COVERS_STOP:
  case OverviewView::Action::COVERS_CLOSE:
    OverviewPage::_covers_action(action, snapshot);
    break;
  case OverviewView::Action::TODO_OPEN:
    if (value < 0 || value >= (int)snapshot.todo_rows.size() || RoomManager::get_layout() != snapshot.layout) {
      ESP_LOGD(TAG, "To-do row %d was redrawn since it was touched: dropped.", (int)value);
      break;
    }
    TodoPage::show(snapshot.todo_rows[value].second, snapshot.todo_rows[value].first); // BACK returns here (RoomPages::show_remembered)
    break;
  case OverviewView::Action::CLIMATE_OPEN:
  case OverviewView::Action::CLIMATE_DOWN:
  case OverviewView::Action::CLIMATE_UP:
    OverviewPage::_climate_action(action, snapshot);
    break;
  default:
    break; // The room list opening needs nothing
  }
}

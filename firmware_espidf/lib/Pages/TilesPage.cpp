#include <BuzzerManager.hpp>
#include <ConfigManager.hpp>
#include <EntitiesPage.hpp>
#include <EntityPage.hpp>
#include <InterfaceManager.hpp>
#include <LvglRenderer.hpp>
#include <LvglText.hpp>
#include <LvglUi.hpp>
#include <MqttManager.hpp>
#include <NSPM_ConfigManager.hpp>
#include <NSPM_ConfigManager_event.hpp>
#include <RoomManager.hpp>
#include <RoomManager_event.hpp>
#include <RoomPages.hpp>
#include <TilesPage.hpp>
#include <TilesView.hpp>
#include <algorithm>
#include <esp_log.h>
#include <memory>
#include <vector>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

static const char *TAG = "TilesPage";

// Which tile page is shown (also RoomPages'; kept here for the tile redraws).
static std::atomic<int> shown_page = 0;

static TileState::Kind view_kind(RoomTileKind kind) {
  switch (kind) {
  case RoomTileKind::SWITCH: return TileState::Kind::SWITCH;
  case RoomTileKind::BUTTON: return TileState::Kind::BUTTON;
  case RoomTileKind::MEDIA_PLAYER: return TileState::Kind::MEDIA;
  case RoomTileKind::COVER: return TileState::Kind::COVER;
  case RoomTileKind::THERMOSTAT: return TileState::Kind::CLIMATE;
  case RoomTileKind::SCENE: return TileState::Kind::SCENE;
  default: return TileState::Kind::LIGHT;
  }
}

// The glyph by kind and state: LvglText::slot_icon()'s type numbers (1 light, 2 switch, 3 button, 4 thermostat, 5 scene, 6 media, 7 cover).
static int icon_type(RoomTileKind kind) {
  switch (kind) {
  case RoomTileKind::SWITCH: return 2;
  case RoomTileKind::BUTTON: return 3;
  case RoomTileKind::THERMOSTAT: return 4;
  case RoomTileKind::SCENE: return 5;
  case RoomTileKind::MEDIA_PLAYER: return 6;
  case RoomTileKind::COVER: return 7;
  default: return 1;
  }
}

// A tile as the view draws it. Buttons and scenes have no state to wait for.
static TileState tile_state(const RoomTile &tile, const RoomTileState &state) {
  TileState out;
  out.kind = view_kind(tile.kind);
  out.name = LvglText::utf8(tile.name);
  out.known = tile.state_topic.empty() || state.known;
  out.on = out.known && state.on;
  out.detail = out.known ? LvglText::utf8(state.detail) : "";
  out.icon = LvglText::slot_icon(icon_type(tile.kind), out.on);
  return out;
}

void TilesPage::show(int tile_page) {
  esp_log_level_set(TAG, ConfigManager::log_level);
  esp_log_level_set("RoomPages", ConfigManager::log_level);

  std::shared_ptr<PageHandlers> handlers = InterfaceManager::begin_page(TilesPage::unshow);
  if (LvglUi::active()) {
    TilesView::on_action = [](TilesView::Action action, int32_t value) {
      LvglUi::defer([action, value]() { TilesPage::_action((int)action, value); });
    };
    TilesView::is_swipe = []() { return LvglUi::swiping(); };
    LvglUi::on_minute = []() { RoomPages::on_minute(); };
    RoomManager::request_room_names();
  }
  ESP_LOGD(TAG, "Showing tile page %d.", tile_page);
  shown_page = tile_page;
  RoomPages::note_tile_page(tile_page);
  std::shared_ptr<const RoomLayout> layout = RoomManager::get_layout();
  const int density = layout != nullptr ? layout->tiles_per_page() : 6;
  RoomManager::set_visible_tiles(tile_page * density, density);

  handlers->add_to(RoomManager::event_loop(), ROOMMANAGER_EVENT, ESP_EVENT_ANY_ID, TilesPage::_handle_roommanager_event);
  handlers->add(NSPM_CONFIGMANAGER_EVENT, nspm_configmanager_event::CONFIG_LOADED, RoomPages::handle_config_update);
  TilesPage::_dirty = 0;
  TilesPage::render();
}

void TilesPage::unshow() {
  TilesPage::_saving = false; // A save in progress stops: leaving the page cancels it
  // Event handlers stop with the page: InterfaceManager only dispatches to the current page.
}

void TilesPage::_handle_roommanager_event(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data) {
  // RoomManager's loop: only draw, or ask LvglUi's task, which may change the page.
  switch (event_id) {
  case roommanager_event_t::HOME_PAGE_UPDATED:
  case roommanager_event_t::ROOM_LAYOUT_UPDATED:
    RoomPages::request_reconcile(); // The layout (paging) or the status (the overview) may change what the page is
    break;
  case roommanager_event_t::ROOM_NAMES_UPDATED:
    TilesPage::render(); // The room list
    break;
  case roommanager_event_t::ROOM_TILE_UPDATED:
    if (event_data != NULL) {
      TilesPage::_tile_updated(*static_cast<int32_t *>(event_data));
    }
    break;
  default:
    break;
  }
}

void TilesPage::render() {
  if (!LvglUi::active() || !InterfaceManager::is_current_page(TilesPage::unshow)) {
    return;
  }
  std::lock_guard<std::mutex> lock(TilesPage::_post_mutex);
  std::shared_ptr<const RoomLayout> layout;
  std::vector<RoomTileState> states;
  RoomManager::get_tiles(&layout, &states);

  TilesState state;
  const int page = shown_page;
  const int pages = layout != nullptr ? layout->tile_pages() : 0;
  state.density = layout != nullptr ? layout->tiles_per_page() : 6;
  RoomPages::fill_chrome(state.chrome, RoomPages::index(), RoomPages::sequence().count());
  if (layout != nullptr && page < pages) {
    const int first = page * state.density;
    state.count = std::min<int>(state.density, (int)layout->tiles.size() - first);
    for (int i = 0; i < state.count; i++) {
      state.tiles[i] = tile_state(layout->tiles[first + i], states[first + i]);
    }
  }
  state.save_index = TilesPage::_save_slot;
  state.save_progress = TilesPage::_save_progress;
  TilesPage::_dirty = 0; // Everything on the page is in `state`
  LvglUi::show(LvglUi::View::TILES, TilesView::build, [state]() { TilesView::show(state); });
}

void TilesPage::_tile_updated(int32_t index) {
  if (!InterfaceManager::is_current_page(TilesPage::unshow)) {
    return;
  }
  std::shared_ptr<const RoomLayout> layout = RoomManager::get_layout();
  if (layout == nullptr) {
    return;
  }
  const int density = layout->tiles_per_page();
  if (index < 0 || index / density != shown_page) {
    return; // Not on this page: it will be read when the page is shown
  }
  std::lock_guard<std::mutex> lock(TilesPage::_post_mutex);
  TilesPage::_dirty |= 1u << (index % density);
  // One redraw for however many updates arrive before the GUI task gets to it, drawing each tile's latest state.
  if (!TilesPage::_flush_pending.exchange(true) && !LvglRenderer::post([]() { TilesPage::_flush_tiles(); })) {
    TilesPage::_flush_pending = false; // Dropped: the next update asks again
  }
}

void TilesPage::_flush_tiles() {
  // GUI task.
  TilesPage::_flush_pending = false;
  const uint32_t dirty = TilesPage::_dirty.exchange(0);
  if (dirty == 0 || !LvglUi::built(LvglUi::View::TILES)) {
    return;
  }
  std::shared_ptr<const RoomLayout> layout = RoomManager::get_layout();
  if (layout == nullptr) {
    return;
  }
  const int density = layout->tiles_per_page();
  for (int slot = 0; slot < density && slot < TilesState::MAX_TILES; slot++) {
    const size_t index = shown_page * density + slot;
    RoomTileState state;
    if ((dirty & (1u << slot)) && index < layout->tiles.size() && RoomManager::get_tile_state(index, &state)) {
      TilesView::show_tile(slot, tile_state(layout->tiles[index], state));
    }
  }
}

void TilesPage::_action(int action, int32_t value) {
  if (!InterfaceManager::is_current_page(TilesPage::unshow)) {
    return; // Left the page before the action got here.
  }
  switch ((TilesView::Action)action) {
  case TilesView::Action::PREV_ROOM:
    RoomPages::previous_room();
    return;
  case TilesView::Action::NEXT_ROOM:
    RoomPages::next_room();
    return;
  case TilesView::Action::SELECT_ROOM:
    RoomPages::select_room(value);
    return;
  case TilesView::Action::MENU:
    RoomPages::open_menu();
    return;
  case TilesView::Action::TILE_RELEASED:
    TilesPage::_saving = false; // Let go: a save in progress is cancelled (every press ends here, held or not)
    return;
  case TilesView::Action::TILE:
  case TilesView::Action::TILE_LONG:
    break;
  default:
    return;
  }

  std::shared_ptr<const RoomLayout> layout = RoomManager::get_layout();
  if (layout == nullptr) {
    return;
  }
  const size_t index = (size_t)shown_page * layout->tiles_per_page() + value;
  if (value < 0 || index >= layout->tiles.size()) {
    return;
  }
  const RoomTile &tile = layout->tiles[index];
  if ((TilesView::Action)action == TilesView::Action::TILE_LONG) {
    // A hold: save an NSPM scene (until let go, or the hold time), else the detail page, for what has one.
    // A switch has none; buttons and other scenes have no state.
    if (tile.kind == RoomTileKind::SCENE && tile.can_save) {
      if (!TilesPage::_save_running.exchange(true)) {
        TilesPage::_saving = true;
        TilesPage::_save_slot = (int)value;
        if (xTaskCreatePinnedToCore(TilesPage::_task_save_scene, "save_scene", 4096, (void *)(intptr_t)tile.id, 1, NULL, 1) != pdPASS) {
          TilesPage::_save_running = false;
          TilesPage::_saving = false;
        }
      }
      return;
    }
    if (!tile.state_topic.empty() && tile.kind != RoomTileKind::SWITCH) {
      EntityPage::show(tile.state_topic);
    }
    return;
  }
  // A tap.
  if (tile.kind == RoomTileKind::THERMOSTAT) {
    if (!tile.state_topic.empty()) {
      EntityPage::show(tile.state_topic); // The manager's thermostat toggle does nothing: the page is the action
    }
    return;
  }
  if (tile.kind == RoomTileKind::SCENE) {
    // Scene tiles raise their own sound (the touch sound is not played for them): the scene's, or the plain one if none is set.
    if (!BuzzerManager::raise_event(buzzer_event_t::SCENE_ACTIVATED) && LvglUi::touch_sound) {
      BuzzerManager::raise_event(buzzer_event_t::TOUCH);
    }
  }
  RoomPages::send_tile_tap((int)tile.kind, tile.id);
}

void TilesPage::_show_save(int slot, int progress) {
  std::lock_guard<std::mutex> lock(TilesPage::_post_mutex);
  TilesPage::_save_slot = slot;
  TilesPage::_save_progress = progress;
  LvglRenderer::post([slot, progress]() {
    if (LvglUi::built(LvglUi::View::TILES)) {
      TilesView::show_save(slot, progress);
    }
  });
}

void TilesPage::_send_save_scene(int32_t scene_id) {
  NSPanelMQTTManagerCommand__SaveScene save = NSPANEL_MQTTMANAGER_COMMAND__SAVE_SCENE__INIT;
  save.scene_id = scene_id;
  NSPanelMQTTManagerCommand cmd = NSPANEL_MQTTMANAGER_COMMAND__INIT;
  cmd.command_data_case = NSPANEL_MQTTMANAGER_COMMAND__COMMAND_DATA_SAVE_SCENE;
  cmd.save_scene = &save;
  cmd.nspanel_id = NSPM_ConfigManager::get_nspanel_id();
  ESP_LOGD(TAG, "Saving scene %ld.", (long)scene_id);

  const size_t packed_length = nspanel_mqttmanager_command__get_packed_size(&cmd);
  std::vector<uint8_t> buffer(packed_length);
  if (nspanel_mqttmanager_command__pack(&cmd, buffer.data()) != packed_length) {
    ESP_LOGE(TAG, "Failed to pack the save scene command.");
    return;
  }
  if (MqttManager::publish(NSPM_ConfigManager::get_manager_command_topic(), (const char *)buffer.data(), packed_length, false) != ESP_OK) {
    ESP_LOGE(TAG, "Failed to send the save scene command.");
    return;
  }
  BuzzerManager::raise_event(buzzer_event_t::SCENE_SAVED);
}

void TilesPage::_task_save_scene(void *scene_id) {
  const int32_t id = (int32_t)(intptr_t)scene_id;
  const int slot = TilesPage::_save_slot;
  ESP_LOGD(TAG, "Holding scene %ld to save it.", (long)id);
  int progress = 0;
  for (; progress < 100 && TilesPage::_saving; progress += EntitiesPage::SAVE_STEP) {
    TilesPage::_show_save(slot, progress);
    vTaskDelay(pdMS_TO_TICKS(EntitiesPage::SAVE_HOLD_MS / (100 / EntitiesPage::SAVE_STEP)));
  }
  TilesPage::_show_save(-1, -1);
  if (progress >= 100 && TilesPage::_saving && InterfaceManager::is_current_page(TilesPage::unshow)) {
    TilesPage::_send_save_scene(id);
  } else {
    ESP_LOGD(TAG, "Scene %ld not saved: let go or left the page.", (long)id);
  }
  TilesPage::_saving = false;
  TilesPage::_save_running = false;
  vTaskDelete(NULL);
}

#include <BuzzerManager.hpp>
#include <ConfigManager.hpp>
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
#include <TodoPage.hpp>
#include <algorithm>
#include <esp_log.h>
#include <memory>
#include <vector>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

// Defined here, not `static inline` in the header: see check_static_init.py.
std::mutex TilesPage::_post_mutex;
TileSlots TilesPage::_slots;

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
  case RoomTileKind::TODO: return TileState::Kind::TODO;
  default: return TileState::Kind::LIGHT;
  }
}

// The glyph by kind and state: LvglText::slot_icon()'s type numbers (1 light, 2 switch, 3 button, 4 thermostat, 5 scene, 6 media, 7 cover, 8 to-do).
static int icon_type(RoomTileKind kind) {
  switch (kind) {
  case RoomTileKind::SWITCH: return 2;
  case RoomTileKind::BUTTON: return 3;
  case RoomTileKind::THERMOSTAT: return 4;
  case RoomTileKind::SCENE: return 5;
  case RoomTileKind::MEDIA_PLAYER: return 6;
  case RoomTileKind::COVER: return 7;
  case RoomTileKind::TODO: return 8;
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
  if (tile.kind == RoomTileKind::TODO) {
    ESP_LOGD(TAG, "To-do tile '%s': '%s'.", tile.name.c_str(), out.detail.c_str());
  }
  out.icon = LvglText::slot_icon(icon_type(tile.kind), out.on);
  return out;
}

static SlotRef slot_ref(const RoomTile &tile) {
  return {tile.kind, tile.id, tile.state_topic, tile.can_save};
}

// What a save hold was started on (see _action).
struct SaveRequest {
  int32_t scene_id;
  int slot;
  uint32_t generation;
};

void TilesPage::show(int tile_page) {
  esp_log_level_set(TAG, ConfigManager::log_level);
  esp_log_level_set("RoomPages", ConfigManager::log_level);

  std::shared_ptr<PageHandlers> handlers = InterfaceManager::begin_page(TilesPage::unshow);
  if (LvglUi::active()) {
    TilesView::on_action = [](TilesView::Action action, int32_t value) {
      // GUI task: what the slot shows now is what the user tapped, whatever the page is by the time LvglUi's task gets to it.
      if (action == TilesView::Action::TILE_RELEASED) {
        // Let go or swiped away (every press ends here, held or not): a save in progress stops now, whatever the
        // task queue holds, and a hold still waiting in it must not start one.
        TilesPage::_held = false;
        TilesPage::_saving = false;
        return;
      }
      if (action == TilesView::Action::TILE_LONG) {
        TilesPage::_held = true;
      }
      const bool tile = action == TilesView::Action::TILE || action == TilesView::Action::TILE_LONG;
      const TileSlots::Snapshot snapshot = tile ? TilesPage::_slots.snapshot(value) : TileSlots::Snapshot();
      LvglUi::defer([action, value, snapshot]() { TilesPage::_action((int)action, value, snapshot); });
    };
    TilesView::is_swipe = []() { return LvglUi::swiping(); };
    LvglUi::on_minute = []() { RoomPages::on_minute(); };
    LvglUi::on_tick = []() { RoomPages::retry_dropped(); };
    RoomPages::init_mic();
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
  TilesPage::render();
}

void TilesPage::unshow() {
  RoomPages::cancel_mic();
  TilesPage::_saving = false; // A save in progress stops: leaving the page cancels it
  // Event handlers stop with the page: InterfaceManager only dispatches to the current page.
}

void TilesPage::_handle_roommanager_event(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data) {
  // RoomManager's loop: only draw, or ask LvglUi's task, which may change the page.
  if (RoomPages::take_resync()) {
    RoomPages::request_reconcile(); // Something was dropped: look at everything, which covers this event too
    return;
  }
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
      std::shared_ptr<const RoomLayout> layout = RoomManager::get_layout();
      const int32_t index = *static_cast<int32_t *>(event_data);
      if (layout != nullptr && index >= 0 && index < (int32_t)layout->tiles.size() && layout->tiles[index].kind == RoomTileKind::TODO) {
        RoomPages::request_reconcile(); // A list with open items is overview content: the overview may appear or go
      }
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
  const int page = shown_page;
  RoomManager::get_tile_page(page, &layout, &states); // Only this page's states

  TilesState state;
  std::vector<SlotRef> refs;
  const int pages = layout != nullptr ? layout->tile_pages() : 0;
  state.density = layout != nullptr ? layout->tiles_per_page() : 6;
  RoomPages::fill_chrome(state.chrome, RoomPages::index(), RoomPages::sequence().count());
  if (layout != nullptr && page < pages) {
    const int first = page * state.density;
    state.count = std::min<int>(std::min<int>(state.density, (int)states.size()), (int)layout->tiles.size() - first);
    for (int i = 0; i < state.count; i++) {
      const RoomTile &tile = layout->tiles[first + i];
      state.tiles[i] = tile_state(tile, states[i]);
      refs.push_back(slot_ref(tile));
    }
  }
  // Everything on the page is in `state`: a flush queued before this read is stale, and the next update queues its own.
  TilesPage::_gate.begin_render();
  const uint32_t room = RoomManager::get_current_room_id();
  LvglUi::show(LvglUi::View::TILES, TilesView::build, [state, refs, room, page]() {
    TilesView::show(state);
    TilesPage::_slots.set(room, page, refs);
    // A save in progress is drawn only on the page it was started on: the bar is not part of `state`, which was read
    // before this draw, so a render cannot bring back a bar for a page that is gone or wipe one that still belongs.
    const int slot = TilesPage::_save_slot;
    const int progress = TilesPage::_save_progress;
    if (slot >= 0 && progress >= 0 && TilesPage::_slots.current((uint32_t)TilesPage::_save_generation)) {
      TilesView::show_save(slot, progress);
    }
  });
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
  // One redraw for however many updates arrive before the GUI task gets to it, drawing each tile's latest state.
  if (!TilesPage::_gate.mark(index % density)) {
    return;
  }
  const uint32_t generation = TilesPage::_gate.generation();
  if (!LvglRenderer::post([generation]() { TilesPage::_flush_tiles(generation); })) {
    TilesPage::_gate.post_failed(); // Dropped: the next update asks again
    RoomPages::note_dropped("a tile redraw"); // ... and the next event or tick redraws the whole page
  }
}

void TilesPage::_flush_tiles(uint32_t generation) {
  // GUI task.
  uint32_t dirty;
  {
    std::lock_guard<std::mutex> lock(TilesPage::_post_mutex);
    dirty = TilesPage::_gate.take(generation);
  }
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
    if (!(dirty & (1u << slot)) || index >= layout->tiles.size() || !RoomManager::get_tile_state(index, &state)) {
      continue;
    }
    const RoomTile &tile = layout->tiles[index];
    if (!TilesPage::_slots.matches(slot, slot_ref(tile))) {
      continue; // The layout moved on: its render is on its way and draws this slot whole
    }
    TilesView::show_tile(slot, tile_state(tile, state));
  }
}

void TilesPage::_action(int action, int32_t value, const TileSlots::Snapshot &snapshot) {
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
  case TilesView::Action::TILE:
  case TilesView::Action::TILE_LONG:
    break;
  default:
    return;
  }

  // The tile the user touched, as it was drawn then. If the slots have been redrawn since (a swipe, a room arrow, a
  // layout that moved tiles), the same slot is another tile now: nothing to do.
  if (!TilesPage::_slots.current(snapshot)) {
    ESP_LOGD(TAG, "Tile %d was redrawn since it was touched: dropped.", (int)value);
    return;
  }
  const SlotRef &tile = snapshot.ref;
  if ((TilesView::Action)action == TilesView::Action::TILE_LONG) {
    // A hold: save an NSPM scene (until let go, or the hold time), else the detail page, for what has one.
    // A switch has none; buttons and other scenes have no state.
    if (tile.kind == RoomTileKind::SCENE && tile.can_save) {
      if (!TilesPage::_held) {
        return; // Let go (or swiped away) before the hold got here
      }
      if (!TilesPage::_save_running.exchange(true)) {
        // The scene and the page generation are the ones the user held, not whatever the slot is by the time the task runs.
        SaveRequest *request = new SaveRequest{tile.id, (int)value, snapshot.generation};
        TilesPage::_saving = true;
        if (xTaskCreatePinnedToCore(TilesPage::_task_save_scene, "save_scene", 4096, request, 1, NULL, 1) != pdPASS) {
          delete request;
          TilesPage::_save_running = false;
          TilesPage::_saving = false;
        }
      }
      return;
    }
    if (tile.kind == RoomTileKind::TODO) {
      if (!tile.state_topic.empty()) {
        TodoPage::show(tile.state_topic, tile.id);
      }
      return;
    }
    if (!tile.state_topic.empty() && tile.kind != RoomTileKind::SWITCH) {
      EntityPage::show(tile.state_topic);
    }
    return;
  }
  // A tap.
  if (tile.kind == RoomTileKind::TODO) {
    if (!tile.state_topic.empty()) {
      TodoPage::show(tile.state_topic, tile.id); // Opens the list; nothing is sent
    }
    return;
  }
  if (tile.kind == RoomTileKind::THERMOSTAT || tile.kind == RoomTileKind::MEDIA_PLAYER || tile.kind == RoomTileKind::COVER) {
    if (!tile.state_topic.empty()) {
      EntityPage::show(tile.state_topic); // As on the entities page: these open their page on a tap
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

void TilesPage::_show_save(int slot, int progress, uint32_t generation) {
  std::lock_guard<std::mutex> lock(TilesPage::_post_mutex);
  TilesPage::_save_slot = slot;
  TilesPage::_save_progress = progress;
  TilesPage::_save_generation = generation;
  // Drawn by the GUI task in order with the renders, and only if the page is still the one the save belongs to.
  LvglRenderer::post([slot, progress, generation]() {
    if (LvglUi::built(LvglUi::View::TILES) && (slot < 0 || TilesPage::_slots.current(generation))) {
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

void TilesPage::_task_save_scene(void *arg) {
  const SaveRequest request = *static_cast<SaveRequest *>(arg);
  delete static_cast<SaveRequest *>(arg);
  ESP_LOGD(TAG, "Holding scene %ld to save it.", (long)request.scene_id);
  // The save goes on while the finger is down, the page is this one and the slots still show what was held.
  auto holding = [&request]() {
    return TilesPage::_saving && TilesPage::_slots.current(request.generation) && InterfaceManager::is_current_page(TilesPage::unshow);
  };
  int progress = 0;
  for (; progress < 100 && holding(); progress += TilesPage::SAVE_STEP) {
    TilesPage::_show_save(request.slot, progress, request.generation);
    vTaskDelay(pdMS_TO_TICKS(TilesPage::SAVE_HOLD_MS / (100 / TilesPage::SAVE_STEP)));
  }
  TilesPage::_show_save(-1, -1, 0);
  if (progress >= 100 && holding()) {
    TilesPage::_send_save_scene(request.scene_id);
  } else {
    ESP_LOGD(TAG, "Scene %ld not saved: let go, left the page or the page changed.", (long)request.scene_id);
  }
  TilesPage::_saving = false;
  TilesPage::_save_running = false;
  vTaskDelete(NULL);
}

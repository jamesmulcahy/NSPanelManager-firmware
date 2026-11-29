#include <BuzzerManager.hpp>
#include <ConfigManager.hpp>
#include <EntityPage.hpp>
#include <InterfaceManager.hpp>
#include <LvglRenderer.hpp>
#include <LvglText.hpp>
#include <LvglUi.hpp>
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
      // GUI task: what the slot shows now is what the user tapped, whatever the page is by the time LvglUi's task gets to it.
      const bool tile = action == TilesView::Action::TILE || action == TilesView::Action::TILE_LONG;
      const TileSlots::Snapshot snapshot = tile ? TilesPage::_slots.snapshot(value) : TileSlots::Snapshot();
      LvglUi::defer([action, value, snapshot]() { TilesPage::_action((int)action, value, snapshot); });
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
  TilesPage::render();
}

void TilesPage::unshow() {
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
      refs.push_back({tile.kind, tile.id, tile.state_topic});
    }
  }
  // Everything on the page is in `state`: a flush queued before this read is stale, and the next update queues its own.
  TilesPage::_gate.begin_render();
  const uint32_t room = RoomManager::get_current_room_id();
  LvglUi::show(LvglUi::View::TILES, TilesView::build, [state, refs, room, page]() {
    TilesView::show(state);
    TilesPage::_slots.set(room, page, refs);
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
    RoomPages::note_dropped("a tile redraw"); // ... and the next event or minute redraws the whole page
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
    if (!TilesPage::_slots.matches(slot, {tile.kind, tile.id, tile.state_topic})) {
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
    // A hold: the detail page, for what has one. A switch has none; buttons and scenes have no state.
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

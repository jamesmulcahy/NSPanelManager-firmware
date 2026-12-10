#include <ConfigManager.hpp>
#include <PsramProtobuf.hpp>
#include <InterfaceManager.hpp>
#include <LvglArt.hpp>
#include <LvglRenderer.hpp>
#include <LvglText.hpp>
#include <LvglUi.hpp>
#include <ScreensaverView.hpp>
#include <PanelMetrics.hpp>
#include <NSPM_ConfigManager.hpp>
#include <NSPM_ConfigManager_event.hpp>
#include <Nextion.hpp>
#include <RoomManager.hpp>
#include <PanelClock.hpp>
#include <ScreensaverPage.hpp>
#include <protobuf_nspanel_entity.pb-c.h>
#include <StatusUpdateManager_events.hpp>
// #include <cJSON.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <TodoDue.hpp>
#include <iterator>
#include <ctime>
#include <esp_http_client.h>
#include <esp_log.h>

// Defined here, not `static inline` in the header: see check_static_init.py.
MutexWrapped<std::shared_ptr<NSPanelWeatherUpdate>> ScreensaverPage::_weather_update_data;
MutexWrapped<std::shared_ptr<NSPanelCalendarUpdate>> ScreensaverPage::_calendar;
MutexWrapped<std::shared_ptr<NSPanelEnergyUpdate>> ScreensaverPage::_energy;
MutexWrapped<std::string> ScreensaverPage::_cards_signature_seen;
std::mutex ScreensaverPage::_subscriptions_mutex;
mqtt::Subscription ScreensaverPage::_status_subscriptions[6];
mqtt::Subscription ScreensaverPage::_inside_temperature_subscription;
std::mutex ScreensaverPage::_media_mutex;
ScreensaverPage::_NowPlaying ScreensaverPage::_now_playing;
mqtt::Subscription ScreensaverPage::_media_subscription;
MutexWrapped<std::string> ScreensaverPage::_media_topic;
std::mutex ScreensaverPage::_todo_mutex;
std::vector<ScreensaverTodoList> ScreensaverPage::_todos;
mqtt::Subscription ScreensaverPage::_todo_subscriptions[_MAX_TODO];
std::vector<std::string> ScreensaverPage::_todo_topics;
std::mutex ScreensaverPage::_art_mutex;
std::string ScreensaverPage::_art_url;
std::shared_ptr<const LvglArt::Handle> ScreensaverPage::_art;
MutexWrapped<std::string> ScreensaverPage::_current_time;
MutexWrapped<std::string> ScreensaverPage::_current_date;
MutexWrapped<std::string> ScreensaverPage::_am_pm_string;
MutexWrapped<std::string> ScreensaverPage::_current_temperature;
MutexWrapped<std::string> ScreensaverPage::_inside_temperature_sensor_state_topic;
MutexWrapped<std::string> ScreensaverPage::_subscribed_manager_address;
MutexWrapped<NSPanelConfig__NSPanelScreensaverMode> ScreensaverPage::_current_screensaver_mode;

void ScreensaverPage::init() {
  // Only register handlers once. init() used to run on every CONFIG_LOADED,
  // re-registering every handler and re-subscribing every topic each time.
  if (ScreensaverPage::_initialised.exchange(true)) {
    return;
  }
  esp_log_level_set("ScreensaverPage", ConfigManager::log_level);
  // The body turned to another card (GUI task): what the QEMU test and a log reader see of the rotation.
  ScreensaverView::on_card = [](const char *card, uint32_t seconds) { ESP_LOGD("ScreensaverPage", "Screensaver card: %s (%u s)", card, (unsigned)seconds); };

  ScreensaverView::on_built = []() { ESP_LOGD("ScreensaverPage", "Screensaver page built"); };

  // The art's size comes with the card's layout, which is built when the screensaver first shows: fetch then.
  ScreensaverView::on_art_size = [](uint16_t) {
    if (ScreensaverPage::_update_art()) {
      ScreensaverPage::_request_lvgl_render();
    }
  };

  // No inside temperature until the sensor (or the room's temperature sensor topic) has produced one.
  ScreensaverPage::_current_temperature.set("--");

  esp_event_handler_register(NSPM_CONFIGMANAGER_EVENT, ESP_EVENT_ANY_ID, ScreensaverPage::_nspm_config_event_handler, NULL);
  esp_event_handler_register(STATUSUPDATEMANAGER_EVENT, statusupdatemanagerevent_t::AVERAGE_TEMP_UPDATE, ScreensaverPage::_new_temperature_event, NULL);
  esp_event_handler_register(STATUSUPDATEMANAGER_EVENT, statusupdatemanagerevent_t::TEMPERATURE_SENSOR_FAILED, ScreensaverPage::_new_temperature_event, NULL);

  ScreensaverPage::_subscribe_to_mqtt_topics();
  ScreensaverPage::_subscribe_media_player();
  ScreensaverPage::_subscribe_todo();
}

std::vector<uint8_t> _download_data_store;
esp_err_t HttpEventHandler(esp_http_client_event_t *event) {
  switch (event->event_id) {
  case HTTP_EVENT_ON_DATA: {
    if (!esp_http_client_is_chunked_response(event->client)) {
      _download_data_store.insert(_download_data_store.end(), (uint8_t *)event->data, (uint8_t *)event->data + event->data_len);
    } else {
      ESP_LOGE("ScreensaverPage", "Download data is chunked. Not supported!");
    }
    break;
  }

  default:
    break;
  }
  return ESP_OK;
}

void ScreensaverPage::show() {
  ESP_LOGD("ScreensaverPage", "Showing screensaver page. Currently shown? %s", ScreensaverPage::showing() ? "Yes" : "No");
  if (ScreensaverPage::showing()) {
    // Do not "show" page again when it's already showing.
    return;
  }

  // Page has not been initialized: do that first. init() does nothing the second time.
  ScreensaverPage::init();

  InterfaceManager::begin_page(ScreensaverPage::unshow);

  ScreensaverPage::_load_screensaver_mode();
  ScreensaverPage::_update_displayed_date();
  ScreensaverPage::_update_displayed_time();
  ScreensaverPage::_update_displayed_temperature();

  RoomManager::go_to_default_room(); // Go to default room so that it is the room that is shown when the screensaver is hidden.
}

void ScreensaverPage::unshow() {
  // Nothing to reset; InterfaceManager tracks whether this page is shown.
}

bool ScreensaverPage::showing() {
  return InterfaceManager::is_current_page(ScreensaverPage::unshow);
}

bool ScreensaverPage::can_turn_cards() {
  return LvglUi::active() && ScreensaverView::card_count() >= 2;
}

void ScreensaverPage::turn_card(int step) {
  ESP_LOGD("ScreensaverPage", "Swiped to the %s card.", step > 0 ? "next" : "previous");
  LvglRenderer::post([step]() { ScreensaverView::turn(step); });
}

void ScreensaverPage::pin_todo_card(const std::string &topic, uint32_t seconds) {
  if (seconds == 0) {
    return;
  }
  if (!LvglUi::active() || !ScreensaverPage::showing()) {
    ESP_LOGD("ScreensaverPage", "Not holding to-do card for '%s': the screensaver isn't showing.", topic.c_str());
    return;
  }
  size_t index = 0;
  std::string name;
  {
    std::lock_guard<std::mutex> lock(ScreensaverPage::_subscriptions_mutex);
    index = std::find(ScreensaverPage::_todo_topics.begin(), ScreensaverPage::_todo_topics.end(), topic) - ScreensaverPage::_todo_topics.begin();
    std::lock_guard<std::mutex> todo_lock(ScreensaverPage::_todo_mutex);
    if (index >= ScreensaverPage::_todo_topics.size() || index >= ScreensaverPage::_todos.size() || !ScreensaverPage::_todos[index].eligible) {
      ESP_LOGD("ScreensaverPage", "Not holding to-do card for '%s': its list isn't in the rotation.", topic.c_str());
      return;
    }
    name = ScreensaverPage::_todos[index].name;
  }
  ESP_LOGI("ScreensaverPage", "holding to-do card '%s' for %u s.", name.c_str(), (unsigned)seconds);
  // The list may leave the rotation before this runs; the view checks again.
  LvglRenderer::post([index, seconds]() { ScreensaverView::hold_todo(index, seconds); });
}

// A hold's context is the generation it was taken for.
static inline void *generation_context(uint32_t generation) { return reinterpret_cast<void *>(static_cast<uintptr_t>(generation)); }
static inline bool current(void *context, const std::atomic<uint32_t> &generation) { return static_cast<uint32_t>(reinterpret_cast<uintptr_t>(context)) == generation.load(); }
static inline std::string payload_string(const mqtt::Message &message) { return std::string(reinterpret_cast<const char *>(message.payload.data()), message.payload.size()); }

void ScreensaverPage::_handle_time(const mqtt::Message &message, void *context) {
  if (message.payload.empty() || !current(context, ScreensaverPage::_status_generation)) {
    return;
  }
  ScreensaverPage::_current_time.set(payload_string(message));
  ScreensaverPage::_update_displayed_time();
}

void ScreensaverPage::_handle_date(const mqtt::Message &message, void *context) {
  if (message.payload.empty() || !current(context, ScreensaverPage::_status_generation)) {
    return;
  }
  ScreensaverPage::_current_date.set(payload_string(message));
  ScreensaverPage::_update_displayed_date();
}

void ScreensaverPage::_handle_ampm(const mqtt::Message &message, void *context) {
  if (message.payload.empty() || !current(context, ScreensaverPage::_status_generation)) {
    return;
  }
  ScreensaverPage::_am_pm_string.set(payload_string(message));
  ScreensaverPage::_update_displayed_time();
}

void ScreensaverPage::_handle_inside_temperature(const mqtt::Message &message, void *context) {
  if (message.payload.empty() || !current(context, ScreensaverPage::_inside_temperature_generation)) {
    return;
  }
  // Up to the first NUL, as before.
  ScreensaverPage::_current_temperature.set(payload_string(message).c_str());
  ScreensaverPage::_update_displayed_temperature();
}

void ScreensaverPage::_handle_weather(const mqtt::Message &message, void *context) {
  if (message.payload.empty() || !current(context, ScreensaverPage::_status_generation)) {
    return;
  }
  NSPanelWeatherUpdate *update = nspanel_weather_update__unpack(psram_protobuf_allocator(), message.payload.size(), message.payload.data());
  if (update == NULL) [[unlikely]] {
    ESP_LOGE("ScreensaverPage", "Got new weather data but failed to decode it into protobuf object. Keeping the previous one.");
    return;
  }
  ScreensaverPage::_weather_update_data.set(std::shared_ptr<NSPanelWeatherUpdate>(update, &ScreensaverPage::_shared_ptr_weather_update_cleanup));
  // Update the display only if the screensaver is shown; otherwise show() renders it.
  ScreensaverPage::_request_lvgl_render();
}

void ScreensaverPage::_handle_calendar(const mqtt::Message &message, void *context) {
  if (message.payload.empty() || !current(context, ScreensaverPage::_status_generation)) {
    return;
  }
  NSPanelCalendarUpdate *update = nspanel_calendar_update__unpack(psram_protobuf_allocator(), message.payload.size(), message.payload.data());
  if (update == NULL) [[unlikely]] {
    ESP_LOGE("ScreensaverPage", "Got a calendar update but failed to decode it. Keeping the previous one.");
    return;
  }
  ESP_LOGI("ScreensaverPage", "Calendar update: %zu event(s), looking %d h ahead.", update->n_events, (int)update->lookahead_hours);
  ScreensaverPage::_calendar.set(std::shared_ptr<NSPanelCalendarUpdate>(update, [](NSPanelCalendarUpdate *data) { nspanel_calendar_update__free_unpacked(data, psram_protobuf_allocator()); }));
  ScreensaverPage::_request_lvgl_render();
}

void ScreensaverPage::_handle_energy(const mqtt::Message &message, void *context) {
  if (message.payload.empty() || !current(context, ScreensaverPage::_status_generation)) {
    return;
  }
  NSPanelEnergyUpdate *update = nspanel_energy_update__unpack(psram_protobuf_allocator(), message.payload.size(), message.payload.data());
  if (update == NULL) [[unlikely]] {
    ESP_LOGE("ScreensaverPage", "Got an energy update but failed to decode it. Keeping the previous one.");
    return;
  }
  // The cost in cents: no float formatting in the log.
  ESP_LOGD("ScreensaverPage", "Energy update: power %d (%ld W), cost %d (%ld cents %s/day), lights %d (%ld, alert: %s).", (int)update->power, (long)update->power_watts, (int)update->cost,
           std::lround(update->cost_per_day * 100), update->currency != NULL ? update->currency : "", (int)update->lights, (long)update->lights_on, update->lights_alert ? "yes" : "no");
  ScreensaverPage::_energy.set(std::shared_ptr<NSPanelEnergyUpdate>(update, [](NSPanelEnergyUpdate *data) { nspanel_energy_update__free_unpacked(data, psram_protobuf_allocator()); }));
  ScreensaverPage::_request_lvgl_render();
}

static bool plays(NSPanelEntityState__MediaPlayer__PlaybackState state) {
  // BUFFERING counts, so the card doesn't drop out between tracks.
  return state == NSPANEL_ENTITY_STATE__MEDIA_PLAYER__PLAYBACK_STATE__PLAYING || state == NSPANEL_ENTITY_STATE__MEDIA_PLAYER__PLAYBACK_STATE__BUFFERING;
}

void ScreensaverPage::_handle_media_player(const mqtt::Message &message, void *context) {
  if (!current(context, ScreensaverPage::_media_generation)) {
    return;
  }
  // An empty payload is a cleared retained state: nothing plays. Anything but a media player's state is
  // not a player either.
  _NowPlaying next;
  if (!message.payload.empty()) {
    NSPanelEntityState *state = nspanel_entity_state__unpack(psram_protobuf_allocator(), message.payload.size(), message.payload.data());
    if (state == NULL) [[unlikely]] {
      ESP_LOGE("ScreensaverPage", "Got a media player state but failed to decode it. Keeping the previous one.");
      return;
    }
    if (state->entity_case == NSPANEL_ENTITY_STATE__ENTITY_MEDIA_PLAYER && state->media_player != NULL) {
      const NSPanelEntityState__MediaPlayer *player = state->media_player;
      next.eligible = plays(player->state) && !player->is_muted; // Volume 0 still counts: only the player's mute does not
      next.player = LvglText::utf8(player->name != NULL ? player->name : "");
      next.title = LvglText::utf8(player->media_title != NULL ? player->media_title : "");
      next.artist = LvglText::utf8(player->media_artist != NULL ? player->media_artist : "");
      next.art_url = player->album_art_url != NULL ? player->album_art_url : "";
    }
    nspanel_entity_state__free_unpacked(state, psram_protobuf_allocator());
  }
  // Only what is drawn is kept while nothing plays, so a stopped player's art is not held.
  if (!next.eligible) {
    next.title.clear();
    next.artist.clear();
    next.art_url.clear();
  }
  bool eligibility_changed;
  {
    std::lock_guard<std::mutex> lock(ScreensaverPage::_media_mutex);
    if (next == ScreensaverPage::_now_playing) {
      return; // The same card (a volume or position update): nothing to do
    }
    eligibility_changed = next.eligible != ScreensaverPage::_now_playing.eligible;
    ScreensaverPage::_now_playing = next;
  }
  if (eligibility_changed || next.eligible) {
    ESP_LOGI("ScreensaverPage", "Now playing: %s ('%s' by '%s' on '%s').", next.eligible ? "eligible" : "not eligible", next.title.c_str(), next.artist.c_str(), next.player.c_str());
  }
  ScreensaverPage::_update_art(); // A new URL is fetched now, whichever card is showing
  ScreensaverPage::_request_lvgl_render();
}

void ScreensaverPage::_subscribe_media_player() {
  std::string topic;
  std::shared_ptr<NSPanelConfig> config;
  if (NSPM_ConfigManager::get_config(&config) == ESP_OK && config && config->screensaver_media_player_topic != NULL) {
    for (size_t i = 0; i < config->n_screensaver_cards; i++) {
      if (config->screensaver_cards[i] != NULL && config->screensaver_cards[i]->type == NSPANEL_CONFIG__NSPANEL_SCREENSAVER_CARD_TYPE__SCREENSAVER_CARD_NOW_PLAYING) {
        topic = config->screensaver_media_player_topic; // Empty: the room has no player, and the manager drops the card
        break;
      }
    }
  }
  std::lock_guard<std::mutex> lock(ScreensaverPage::_subscriptions_mutex);
  if (topic == ScreensaverPage::_media_topic.get() && (topic.empty() || ScreensaverPage::_media_subscription.active())) {
    return;
  }
  // Bumped first: the cached state is delivered as soon as the hold is taken.
  uint32_t generation = ++ScreensaverPage::_media_generation;
  ScreensaverPage::_media_topic.set(topic);
  {
    std::lock_guard<std::mutex> media_lock(ScreensaverPage::_media_mutex);
    ScreensaverPage::_now_playing = _NowPlaying();
  }
  if (topic.empty()) {
    ScreensaverPage::_media_subscription.reset();
    ScreensaverPage::_update_art(); // Lets go of the art
    return;
  }
  ESP_LOGI("ScreensaverPage", "Following the media player on %s for the now-playing card.", topic.c_str());
  ScreensaverPage::_media_subscription = mqtt::subscribe(topic, mqtt::Kind::STATE, &ScreensaverPage::_handle_media_player, generation_context(generation), PanelMetrics::HANDLER_SCREENSAVER_PAGE);
  if (!ScreensaverPage::_media_subscription.active()) [[unlikely]] {
    ESP_LOGE("ScreensaverPage", "Failed to subscribe to the media player state topic %s.", topic.c_str());
  }
}

// A to-do hold's context: the generation (24 bits) and the list's place (8 bits).
static inline void *todo_context(uint32_t generation, size_t index) { return reinterpret_cast<void *>(static_cast<uintptr_t>(((generation & 0xFFFFFF) << 8) | (index & 0xFF))); }

// `text` as UTF-8, cut to at most `max` bytes on a character boundary.
static std::string cut_utf8(const char *text, size_t max) {
  std::string out = LvglText::utf8(text != NULL ? text : "");
  if (out.size() <= max) {
    return out;
  }
  size_t end = max;
  while (end > 0 && (static_cast<uint8_t>(out[end]) & 0xC0) == 0x80) {
    end--; // Back to the start of the character the cut fell in
  }
  out.resize(end);
  return out;
}

void ScreensaverPage::_handle_todo(const mqtt::Message &message, void *context) {
  const uintptr_t value = reinterpret_cast<uintptr_t>(context);
  const size_t index = value & 0xFF;
  if (((value >> 8) & 0xFFFFFF) != (ScreensaverPage::_todo_generation.load() & 0xFFFFFF)) {
    return;
  }
  // An empty payload is a cleared retained state: the list is not eligible. Anything but a to-do list's
  // state is not a list either.
  ScreensaverTodoList next;
  if (!message.payload.empty()) {
    NSPanelEntityState *state = nspanel_entity_state__unpack(psram_protobuf_allocator(), message.payload.size(), message.payload.data());
    if (state == NULL) [[unlikely]] {
      ESP_LOGE("ScreensaverPage", "Got a to-do state but failed to decode it. Keeping the previous one.");
      return;
    }
    if (state->entity_case == NSPANEL_ENTITY_STATE__ENTITY_TODO && state->todo != NULL) {
      const NSPanelEntityState__Todo *todo = state->todo;
      next.eligible = todo->available && todo->open_count > 0;
      next.name = cut_utf8(todo->name, 64);
      next.open_count = todo->open_count;
      for (size_t i = 0; i < todo->n_items; i++) {
        const NSPanelEntityState__Todo__Item *item = todo->items[i];
        if (item == NULL || item->completed) {
          continue;
        }
        if (next.next.size() < (size_t)ScreensaverTodoCard::MAX_NEXT) {
          next.next.push_back(cut_utf8(item->summary, 64));
        }
        if (item->due != 0 && !item->due_is_date && (next.due == 0 || item->due < next.due)) {
          next.due = item->due;
        }
      }
    }
    nspanel_entity_state__free_unpacked(state, psram_protobuf_allocator());
  }
  if (!next.eligible) {
    next.next.clear();
    next.due = 0;
  }
  bool eligibility_changed;
  {
    std::lock_guard<std::mutex> lock(ScreensaverPage::_todo_mutex);
    if (index >= ScreensaverPage::_todos.size() || next == ScreensaverPage::_todos[index]) {
      return; // Nothing the card draws changed
    }
    eligibility_changed = next.eligible != ScreensaverPage::_todos[index].eligible;
    ScreensaverPage::_todos[index] = next;
  }
  if (eligibility_changed) {
    if (next.eligible) {
      ESP_LOGI("ScreensaverPage", "To-do card '%s': eligible (%d open).", next.name.c_str(), next.open_count);
    } else {
      ESP_LOGI("ScreensaverPage", "To-do card %u: not eligible.", (unsigned)(index + 1));
    }
  }
  ScreensaverPage::_request_lvgl_render();
}

void ScreensaverPage::_subscribe_todo() {
  std::vector<std::string> topics;
  std::shared_ptr<NSPanelConfig> config;
  if (NSPM_ConfigManager::get_config(&config) == ESP_OK && config) {
    bool card = false;
    for (size_t i = 0; i < config->n_screensaver_cards; i++) {
      if (config->screensaver_cards[i] != NULL && config->screensaver_cards[i]->type == NSPANEL_CONFIG__NSPANEL_SCREENSAVER_CARD_TYPE__SCREENSAVER_CARD_TODO) {
        card = true;
        break;
      }
    }
    for (size_t i = 0; card && i < config->n_screensaver_todo_topics && topics.size() < _MAX_TODO; i++) {
      if (config->screensaver_todo_topics[i] != NULL && config->screensaver_todo_topics[i][0] != 0) {
        topics.push_back(config->screensaver_todo_topics[i]);
      }
    }
  }
  std::lock_guard<std::mutex> lock(ScreensaverPage::_subscriptions_mutex);
  if (topics == ScreensaverPage::_todo_topics) {
    bool all_active = true;
    for (size_t i = 0; i < topics.size(); i++) {
      all_active = all_active && ScreensaverPage::_todo_subscriptions[i].active();
    }
    if (all_active) {
      return;
    }
  }
  // Bumped first: the cached states are delivered as soon as the holds are taken.
  uint32_t generation = ++ScreensaverPage::_todo_generation;
  for (mqtt::Subscription &subscription : ScreensaverPage::_todo_subscriptions) {
    subscription.reset();
  }
  {
    std::lock_guard<std::mutex> todo_lock(ScreensaverPage::_todo_mutex);
    ScreensaverPage::_todos.assign(topics.size(), ScreensaverTodoList());
  }
  ScreensaverPage::_todo_topics = topics;
  for (size_t i = 0; i < topics.size(); i++) {
    ESP_LOGI("ScreensaverPage", "Following the to-do list on %s for the to-do card.", topics[i].c_str());
    ScreensaverPage::_todo_subscriptions[i] = mqtt::subscribe(topics[i], mqtt::Kind::STATE, &ScreensaverPage::_handle_todo, todo_context(generation, i), PanelMetrics::HANDLER_SCREENSAVER_PAGE);
    if (!ScreensaverPage::_todo_subscriptions[i].active()) [[unlikely]] {
      ESP_LOGE("ScreensaverPage", "Failed to subscribe to the to-do state topic %s.", topics[i].c_str());
    }
  }
}

bool ScreensaverPage::_update_art() {
  std::string url;
  {
    std::lock_guard<std::mutex> lock(ScreensaverPage::_media_mutex);
    url = ScreensaverPage::_now_playing.eligible ? ScreensaverPage::_now_playing.art_url : "";
  }
  const uint16_t size = ScreensaverView::art_size();
  std::lock_guard<std::mutex> lock(ScreensaverPage::_art_mutex);
  bool changed = false;
  if (url != ScreensaverPage::_art_url || size != ScreensaverPage::_art_size) {
    ScreensaverPage::_art_url = url;
    ScreensaverPage::_art_size = size;
    changed = ScreensaverPage::_art != nullptr;
    ScreensaverPage::_art.reset();
  }
  if (ScreensaverPage::_art == nullptr && !url.empty() && size > 0) {
    LvglArt::Handle art = LvglArt::lookup(url, size);
    if (art) {
      ScreensaverPage::_art = std::make_shared<const LvglArt::Handle>(std::move(art));
      changed = true;
    } else {
      LvglArt::fetch(url, size, &ScreensaverPage::_art_done); // Joins one already on its way
    }
  }
  return changed;
}

void ScreensaverPage::_art_done(LvglArt::Handle image, const std::string &url) {
  if (!image) {
    return; // No art for this track, or it could not be had: the card keeps its placeholder. The next state tries again.
  }
  {
    std::lock_guard<std::mutex> lock(ScreensaverPage::_art_mutex);
    // The callback doesn't say which size this is: the card's size has changed since if the image isn't square at it.
    if (url != ScreensaverPage::_art_url || image.image() == NULL || image.image()->header.w != ScreensaverPage::_art_size) {
      return; // The track changed meanwhile; the cache keeps the art for later.
    }
    ScreensaverPage::_art = std::make_shared<const LvglArt::Handle>(std::move(image));
  }
  ScreensaverPage::_request_lvgl_render();
}

void ScreensaverPage::_request_lvgl_render() {
  if (!LvglUi::active() || !ScreensaverPage::showing()) {
    return; // show() renders everything held when the screensaver is shown next.
  }
  if (!ScreensaverPage::_lvgl_render_queued.exchange(true)) {
    LvglUi::defer([]() {
      ScreensaverPage::_lvgl_render_queued = false;
      ScreensaverPage::_lvgl_render();
    });
  }
}

void ScreensaverPage::_nspm_config_event_handler(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data) {
  switch (event_id) {
  case nspm_configmanager_event::CONFIG_LOADED: { // New config loaded while showing screensaver. Update screen
    // Only touches MQTT if the manager address or inside temperature topic changed.
    ScreensaverPage::_subscribe_to_mqtt_topics();
    ScreensaverPage::_subscribe_media_player();
    ScreensaverPage::_subscribe_todo();
    {
      // The rotation's cards or times changed: draw the screensaver again, on LvglUi's task. Cheap (a string
      // compare) and kept up to date while another page is shown, so the next load does not draw for nothing.
      std::shared_ptr<NSPanelConfig> cards_config;
      if (NSPM_ConfigManager::get_config(&cards_config) == ESP_OK && cards_config) {
        std::string signature = ScreensaverPage::_cards_signature(*cards_config);
        if (signature != ScreensaverPage::_cards_signature_seen.get()) {
          ScreensaverPage::_cards_signature_seen.set(signature);
          if (ScreensaverPage::showing() && LvglUi::active()) {
            ScreensaverPage::_request_lvgl_render();
          }
        }
      }
    }
    if (ScreensaverPage::showing()) {
      std::shared_ptr<NSPanelConfig> new_config;
      if (NSPM_ConfigManager::get_config(&new_config) == ESP_OK) [[likely]] {
        if (ScreensaverPage::_current_screensaver_mode.get() != new_config->screensaver_mode) {
          ScreensaverPage::_current_screensaver_mode.set(new_config->screensaver_mode);

          ScreensaverPage::_load_screensaver_mode();
          ScreensaverPage::_update_displayed_date();
          ScreensaverPage::_update_displayed_time();
        }

        if (ScreensaverPage::_screensaver_brightness != new_config->screensaver_dim_level) {
          ScreensaverPage::_update_display_brightness();
        }
      } else {
        ESP_LOGE("ScreensaverPage", "Failed to get config while processing 'new config event'. May become out of sync with manager until next config update.");
      }

      RoomManager::go_to_default_room(); // Go to default room so that it is the room that is shown when the screensaver is hidden.
    }
    break;
  }

  default:
    break;
  }
}

void ScreensaverPage::_new_temperature_event(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data) {
  switch (event_id) {
  case statusupdatemanagerevent_t::AVERAGE_TEMP_UPDATE: {
    // So that no inside temperature MQTT topic is configured. If it is it means that the panel is configured to get inside temperature from
    // a sensor via MQTTManger over MQTT. In that case, simply exit this function.
    if (!ScreensaverPage::_inside_temperature_sensor_state_topic.get().empty()) {
      return;
    }
    char temperature_str[16];
    snprintf(temperature_str, sizeof(temperature_str), "%.1f", *((double *)event_data));
    ScreensaverPage::_current_temperature.set(temperature_str);
    ScreensaverPage::_update_displayed_temperature();

    break;
  }
  case statusupdatemanagerevent_t::TEMPERATURE_SENSOR_FAILED: {
    if (!ScreensaverPage::_inside_temperature_sensor_state_topic.get().empty()) {
      return;
    }
    ScreensaverPage::_current_temperature.set("--"); // Better than a value that is no longer measured.
    ScreensaverPage::_update_displayed_temperature();
    break;
  }

  default:
    break;
  }
}

void ScreensaverPage::_shared_ptr_weather_update_cleanup(NSPanelWeatherUpdate *data) {
  nspanel_weather_update__free_unpacked(data, psram_protobuf_allocator());
}

void ScreensaverPage::_subscribe_to_mqtt_topics() {
  // The handles stay subscribed across reconnects, so they only need replacing when the manager
  // address or the inside temperature topic changes.
  std::string manager_address = NSPM_ConfigManager::get_manager_address();
  if (manager_address.empty()) {
    ESP_LOGE("ScreensaverPage", "Failed to subscribe to relevant MQTT topics as no manager address is set.");
    return;
  }

  std::string inside_temperature_sensor_mqtt_topic = ScreensaverPage::_inside_temperature_sensor_state_topic.get();
  std::shared_ptr<NSPanelConfig> config;
  if (NSPM_ConfigManager::get_config(&config) == ESP_OK) {
    inside_temperature_sensor_mqtt_topic = std::string(config->inside_temperature_sensor_mqtt_topic);
  }

  std::lock_guard<std::mutex> lock(ScreensaverPage::_subscriptions_mutex);
  if (manager_address != ScreensaverPage::_subscribed_manager_address.get()) {
    static constexpr struct {
      const char *suffix;
      mqtt::Callback callback;
    } STATUS_TOPICS[] = {
        {"/status/time", &ScreensaverPage::_handle_time},
        {"/status/date", &ScreensaverPage::_handle_date},
        {"/status/ampm", &ScreensaverPage::_handle_ampm},
        {"/status/weather", &ScreensaverPage::_handle_weather},
        {"/status/calendar", &ScreensaverPage::_handle_calendar},
        {"/status/energy", &ScreensaverPage::_handle_energy},
    };
    static_assert(std::size(STATUS_TOPICS) == std::size(ScreensaverPage::_status_subscriptions));
    // Bumped first: a cached value is delivered as soon as the new hold is taken.
    uint32_t generation = ++ScreensaverPage::_status_generation;
    for (size_t i = 0; i < std::size(STATUS_TOPICS); i++) {
      std::string topic = "nspanel/mqttmanager_" + manager_address + STATUS_TOPICS[i].suffix;
      ScreensaverPage::_status_subscriptions[i] = mqtt::subscribe(topic, mqtt::Kind::STATE, STATUS_TOPICS[i].callback, generation_context(generation), PanelMetrics::HANDLER_SCREENSAVER_PAGE);
      if (!ScreensaverPage::_status_subscriptions[i].active()) [[unlikely]] {
        ESP_LOGE("ScreensaverPage", "Failed to subscribe to %s for screensaver page.", topic.c_str());
      }
    }
    ScreensaverPage::_subscribed_manager_address.set(manager_address);
  }

  if (inside_temperature_sensor_mqtt_topic != ScreensaverPage::_inside_temperature_sensor_state_topic.get() || (!inside_temperature_sensor_mqtt_topic.empty() && !ScreensaverPage::_inside_temperature_subscription.active())) {
    uint32_t generation = ++ScreensaverPage::_inside_temperature_generation;
    ScreensaverPage::_inside_temperature_sensor_state_topic.set(inside_temperature_sensor_mqtt_topic);
    if (inside_temperature_sensor_mqtt_topic.empty()) {
      ScreensaverPage::_inside_temperature_subscription.reset(); // Back to the internal NTC thermistor.
    } else {
      ESP_LOGD("ScreensaverPage", "Subscribing to inside temperature sensor state topic: %s", inside_temperature_sensor_mqtt_topic.c_str());
      ScreensaverPage::_inside_temperature_subscription = mqtt::subscribe(inside_temperature_sensor_mqtt_topic, mqtt::Kind::STATE, &ScreensaverPage::_handle_inside_temperature,
                                                                          generation_context(generation), PanelMetrics::HANDLER_SCREENSAVER_PAGE);
      if (!ScreensaverPage::_inside_temperature_subscription.active()) [[unlikely]] {
        ESP_LOGE("ScreensaverPage", "Failed to subscribe to inside temperature sensor state topic.");
      }
    }
  }
}

void ScreensaverPage::_update_displayed_time() {
  ScreensaverPage::_request_lvgl_render();
}

void ScreensaverPage::_update_displayed_date() {
  ScreensaverPage::_request_lvgl_render();
}

void ScreensaverPage::_update_displayed_temperature() {
  ScreensaverPage::_request_lvgl_render();
}

void ScreensaverPage::_update_display_brightness() {
  std::shared_ptr<NSPanelConfig> config;
  if (NSPM_ConfigManager::get_config(&config) == ESP_OK) {
    if (ScreensaverPage::_current_screensaver_mode.get() == NSPANEL_CONFIG__NSPANEL_SCREENSAVER_MODE__NO_SCREENSAVER) {
      ESP_LOGD("ScreensaverPage", "Screensaver mode is 'no_screensaver'. Setting display brightness to 0.");
      Nextion::set_brightness_level(0, 1000); // No screensaver is to be shown, simply set brightness to 0
    } else {
      ESP_LOGD("ScreensaverPage", "Setting screensaver display brightness to 0.");
      Nextion::set_brightness_level(config->screensaver_dim_level, 1000);
    }
    ScreensaverPage::_screensaver_brightness = config->screensaver_dim_level;
  } else {
    ESP_LOGE("ScreensaverPage", "Failed to get NSPanel Config when showing screensaver page! Will cancel operation.");
    return;
  }
}

void ScreensaverPage::_load_screensaver_mode() {
  std::shared_ptr<NSPanelConfig> config;
  if (NSPM_ConfigManager::get_config(&config) != ESP_OK) [[unlikely]] {
    ESP_LOGE("ScreensaverPage", "Failed to get NSPanel Config when showing screensaver page! Will cancel operation.");
    return;
  }
  ScreensaverPage::_current_screensaver_mode = config->screensaver_mode;
  ESP_LOGD("ScreensaverPage", "Showing screensaver mode %d", (int)config->screensaver_mode);

  ScreensaverPage::_update_display_brightness();
  ScreensaverPage::_lvgl_render();
}

void ScreensaverPage::_lvgl_render() {
  if (!LvglUi::active() || !ScreensaverPage::showing()) {
    return;
  }
  std::shared_ptr<NSPanelConfig> config;
  if (NSPM_ConfigManager::get_config(&config) != ESP_OK || !config) [[unlikely]] {
    return;
  }
  NSPanelConfig__NSPanelScreensaverMode mode = ScreensaverPage::_current_screensaver_mode.get();
  ScreensaverState state;
  state.weather = mode == NSPANEL_CONFIG__NSPANEL_SCREENSAVER_MODE__WEATHER_WITH_BACKGROUND || mode == NSPANEL_CONFIG__NSPANEL_SCREENSAVER_MODE__WEATHER_WITHOUT_BACKGROUND;
  state.background = mode == NSPANEL_CONFIG__NSPANEL_SCREENSAVER_MODE__WEATHER_WITH_BACKGROUND || mode == NSPANEL_CONFIG__NSPANEL_SCREENSAVER_MODE__DATETIME_WITH_BACKGROUND;
  // "No screensaver" turns the backlight off (_update_display_brightness()); draw the plain clock behind it.
  state.time = LvglText::utf8(ScreensaverPage::_current_time.get());
  state.am_pm = config->clock_us_style ? LvglText::utf8(ScreensaverPage::_am_pm_string.get()) : "";
  state.date = LvglText::utf8(ScreensaverPage::_current_date.get());
  state.show_inside = config->show_screensaver_inside_temperature;
  // The weather screensaver always shows the outside temperature; the date-time one when asked.
  state.show_outside = state.weather || config->show_screensaver_outside_temperature;
  std::string inside = LvglText::utf8(ScreensaverPage::_current_temperature.get());
  if (!inside.empty() && inside != "--" && inside.find("\xC2\xB0") == std::string::npos) {
    inside += config->use_fahrenheit ? "\xC2\xB0" "F" : "\xC2\xB0" "C"; // The HMI drew the unit as an icon.
  }
  state.inside = inside;

  std::shared_ptr<NSPanelWeatherUpdate> weather = ScreensaverPage::_weather_update_data.get();
  if (weather) {
    state.outside_icon = LvglText::weather_icon(weather->current_weather_icon);
    state.outside = LvglText::utf8(weather->current_temperature_string);
    state.max_min = LvglText::utf8(weather->current_maxmin_temperature);
    state.rain = LvglText::utf8(weather->current_precipitation_string);
    state.wind = LvglText::utf8(weather->current_wind_string);
    state.sunrise = LvglText::utf8(weather->sunrise_string);
    state.sunset = LvglText::utf8(weather->sunset_string);
    for (size_t i = 0; i < weather->n_forecast_items && i < (size_t)ScreensaverState::FORECAST_DAYS; i++) {
      const NSPanelWeatherUpdate__ForecastItem *item = weather->forecast_items[i];
      state.forecast[i].day = LvglText::utf8(item->display_string);
      state.forecast[i].icon = LvglText::weather_icon(item->weather_icon);
      state.forecast[i].max_min = LvglText::utf8(item->temperature_maxmin_string);
      state.forecast[i].rain = LvglText::utf8(item->precipitation_string);
      state.forecast[i].wind = LvglText::utf8(item->wind_string);
    }
  }

  // The body's rotation (the clock header stays). Card types this firmware doesn't know are skipped.
  state.base_seconds = config->screensaver_base_card_seconds > 0 ? config->screensaver_base_card_seconds : 10;
  bool calendar_card = false;
  bool energy_card = false;
  bool now_playing_card = false;
  bool todo_card = false;
  // "No screensaver" shows no cards: the backlight is off and nothing rotates.
  for (size_t i = 0; mode != NSPANEL_CONFIG__NSPANEL_SCREENSAVER_MODE__NO_SCREENSAVER && i < config->n_screensaver_cards; i++) {
    const NSPanelConfig__ScreensaverCard *card = config->screensaver_cards[i];
    if (card == NULL) {
      continue;
    }
    uint16_t seconds = card->seconds > 0 ? (uint16_t)std::min<int32_t>(card->seconds, UINT16_MAX) : 10;
    switch (card->type) {
    case NSPANEL_CONFIG__NSPANEL_SCREENSAVER_CARD_TYPE__SCREENSAVER_CARD_CALENDAR:
      state.cards.push_back({ScreensaverCardType::CALENDAR, seconds});
      calendar_card = true;
      break;
    case NSPANEL_CONFIG__NSPANEL_SCREENSAVER_CARD_TYPE__SCREENSAVER_CARD_ENERGY:
      state.cards.push_back({ScreensaverCardType::ENERGY, seconds});
      energy_card = true;
      break;
    case NSPANEL_CONFIG__NSPANEL_SCREENSAVER_CARD_TYPE__SCREENSAVER_CARD_NOW_PLAYING:
      // Without a player to follow the manager drops the card, so a card here is one the panel can fill.
      state.cards.push_back({ScreensaverCardType::NOW_PLAYING, seconds});
      now_playing_card = true;
      break;
    case NSPANEL_CONFIG__NSPANEL_SCREENSAVER_CARD_TYPE__SCREENSAVER_CARD_TODO:
      // The manager drops the card when the room has no list; the view expands the first entry only.
      state.cards.push_back({ScreensaverCardType::TODO, seconds});
      todo_card = true;
      break;
    default:
      break;
    }
  }
  if (todo_card) {
    // One entry per held topic, eligible or not (the view builds a body for each).
    const bool wall_clock = PanelClock::is_set();
    const int64_t now = time(NULL);
    std::lock_guard<std::mutex> lock(ScreensaverPage::_todo_mutex);
    for (const ScreensaverTodoList &list : ScreensaverPage::_todos) {
      ScreensaverTodoCard entry;
      entry.eligible = list.eligible;
      if (list.eligible) {
        entry.name = list.name;
        entry.open_count = list.open_count;
        entry.next = list.next;
        if (wall_clock && list.due != 0) {
          TodoDueText due = todo_due_text(now, list.due, !config->clock_us_style);
          entry.due = due.text;
          entry.urgency = due.urgency;
        }
      }
      state.todos.push_back(std::move(entry));
    }
  }
  if (now_playing_card) {
    // In the rotation only while eligible; the view builds the card either way.
    std::lock_guard<std::mutex> lock(ScreensaverPage::_media_mutex);
    const _NowPlaying &playing = ScreensaverPage::_now_playing;
    state.now_playing_eligible = playing.eligible;
    if (playing.eligible) {
      state.now_playing.title = playing.title;
      state.now_playing.artist = playing.artist;
      state.now_playing.player = playing.player;
      std::lock_guard<std::mutex> art_lock(ScreensaverPage::_art_mutex);
      if (ScreensaverPage::_art != nullptr) {
        state.now_playing.art = ScreensaverPage::_art->image();
        state.now_playing.art_hold = ScreensaverPage::_art;
      }
    }
  }
  if (calendar_card) {
    // Decoded already, on mqtt_dispatch as it arrived: this only formats a copy.
    std::shared_ptr<NSPanelCalendarUpdate> calendar = ScreensaverPage::_calendar.get();
    ScreensaverPage::_format_calendar(calendar.get(), config->clock_us_style, state);
  }
  if (energy_card) {
    std::shared_ptr<NSPanelEnergyUpdate> energy = ScreensaverPage::_energy.get();
    state.energy = EnergyFormat::format(ScreensaverPage::_energy_values(energy.get()));
  }
  LvglUi::show(LvglUi::View::SCREENSAVER, ScreensaverView::build, [state]() { ScreensaverView::show(state); });
}

std::string ScreensaverPage::_cards_signature(const NSPanelConfig &config) {
  std::string signature = std::to_string(config.screensaver_base_card_seconds);
  for (size_t i = 0; i < config.n_screensaver_cards; i++) {
    if (config.screensaver_cards[i] != NULL) {
      signature += "," + std::to_string((int)config.screensaver_cards[i]->type) + ":" + std::to_string(config.screensaver_cards[i]->seconds);
    }
  }
  for (size_t i = 0; i < config.n_screensaver_todo_topics; i++) {
    signature += std::string("|") + (config.screensaver_todo_topics[i] != NULL ? config.screensaver_todo_topics[i] : "");
  }
  return signature;
}

EnergyValues ScreensaverPage::_energy_values(const NSPanelEnergyUpdate *update) {
  EnergyValues values;
  if (update == NULL) {
    return values; // Nothing has arrived yet
  }
  values.received = true;
  values.power = (EnergyValues::Availability)update->power;
  values.power_watts = update->power_watts;
  values.cost = (EnergyValues::Availability)update->cost;
  values.cost_per_day = update->cost_per_day;
  values.currency = LvglText::drawable(update->currency != NULL ? update->currency : "");
  std::string symbol = LvglText::utf8(update->currency_symbol != NULL ? update->currency_symbol : "");
  values.currency_symbol = LvglText::drawable(symbol) == symbol ? symbol : "";
  values.lights = (EnergyValues::Availability)update->lights;
  values.lights_on = update->lights_on;
  values.lights_alert = update->lights_alert;
  // A value from a newer manager this firmware doesn't know: treat the part as not set up.
  for (EnergyValues::Availability *availability : {&values.power, &values.cost, &values.lights}) {
    if (*availability > EnergyValues::AVAILABLE) {
      *availability = EnergyValues::NOT_CONFIGURED;
    }
  }
  return values;
}

static bool same_day(const struct tm &a, const struct tm &b) { return a.tm_year == b.tm_year && a.tm_yday == b.tm_yday; }

void ScreensaverPage::_format_calendar(const NSPanelCalendarUpdate *update, bool us_clock, ScreensaverState &state) {
  static const char *const DAYS[] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
  state.calendar.clear();
  state.empty_text = "No events";
  if (update == NULL) {
    return; // Nothing has arrived yet
  }
  if (update->lookahead_hours == 1) {
    state.empty_text = "No events in the next hour";
  } else if (update->lookahead_hours > 1) {
    state.empty_text = "No events in the next " + std::to_string(update->lookahead_hours) + " hours";
  }

  if (!PanelClock::is_set()) {
    // No wall clock: the manager's own wording, in one group with no heading.
    CalendarDay day;
    for (size_t i = 0; i < update->n_events; i++) {
      const NSPanelCalendarUpdate__Event *event = update->events[i];
      if (event != NULL) {
        day.rows.push_back({LvglText::drawable(event->when_string), LvglText::drawable(event->summary), false});
      }
    }
    if (!day.rows.empty()) {
      state.calendar.push_back(std::move(day));
    }
    return;
  }

  time_t now = time(NULL);
  struct tm today;
  localtime_r(&now, &today);
  struct tm midnight_tm = today;
  midnight_tm.tm_hour = midnight_tm.tm_min = midnight_tm.tm_sec = 0;
  midnight_tm.tm_isdst = -1;
  time_t midnight = mktime(&midnight_tm);
  struct tm tomorrow = midnight_tm;
  tomorrow.tm_mday += 1;
  tomorrow.tm_isdst = -1;
  mktime(&tomorrow); // Normalises the date

  struct tm group_tm = {};
  for (size_t i = 0; i < update->n_events; i++) {
    const NSPanelCalendarUpdate__Event *event = update->events[i];
    if (event == NULL || event->end <= (int64_t)now) {
      continue; // Over
    }
    time_t shown_on = (time_t)std::max<int64_t>(event->start, (int64_t)midnight);
    struct tm day_tm;
    localtime_r(&shown_on, &day_tm);

    CalendarRow row;
    row.summary = LvglText::drawable(event->summary);
    if (event->all_day) {
      row.time = "All day"; // Under way all day: not "Now"
    } else if (event->start <= (int64_t)now) {
      row.time = "Now";
      row.now = true;
    } else {
      struct tm start_tm;
      time_t start = (time_t)event->start;
      localtime_r(&start, &start_tm);
      char buffer[16];
      if (us_clock) {
        snprintf(buffer, sizeof(buffer), "%d:%02d %s", start_tm.tm_hour % 12 == 0 ? 12 : start_tm.tm_hour % 12, start_tm.tm_min, start_tm.tm_hour < 12 ? "AM" : "PM");
      } else {
        snprintf(buffer, sizeof(buffer), "%02d:%02d", start_tm.tm_hour, start_tm.tm_min);
      }
      row.time = buffer;
    }

    if (state.calendar.empty() || !same_day(group_tm, day_tm)) {
      CalendarDay day;
      if (same_day(day_tm, today)) {
        day.heading = "Today";
      } else if (same_day(day_tm, tomorrow)) {
        day.heading = "Tomorrow";
      } else {
        char buffer[16];
        snprintf(buffer, sizeof(buffer), "%s %d", DAYS[day_tm.tm_wday % 7], day_tm.tm_mday);
        day.heading = buffer;
      }
      state.calendar.push_back(std::move(day));
      group_tm = day_tm;
    }
    state.calendar.back().rows.push_back(std::move(row));
  }
}

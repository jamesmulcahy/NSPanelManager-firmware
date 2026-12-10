#include <TodoSounds.hpp>

#include <BuzzerManager.hpp>
#include <ConfigManager.hpp>
#include <NSPM_ConfigManager.hpp>
#include <NSPM_ConfigManager_event.hpp>
#include <PanelMetrics.hpp>
#include <PsramProtobuf.hpp>
#include <RtttlParser.hpp>
#include <ScreensaverPage.hpp>
#include <algorithm>
#include <esp_log.h>
#include <limits>
#include <memory>
#include <protobuf_nspanel_entity.pb-c.h>

// Defined here, not `static inline` in the header: see check_static_init.py.
std::mutex TodoSounds::_subscriptions_mutex;
mqtt::Subscription TodoSounds::_subscriptions[_MAX_LISTS];
std::vector<std::string> TodoSounds::_topic_set;
std::mutex TodoSounds::_mutex;
TodoSoundCore TodoSounds::_core;
std::vector<std::string> TodoSounds::_topics;
std::vector<std::string> TodoSounds::_names;

static const char *TAG = "TodoSound";

int64_t TodoSounds::_now_ms() { return esp_timer_get_time() / 1000; }

void TodoSounds::init() {
  if (TodoSounds::_initialised) {
    return;
  }
  esp_log_level_set(TAG, ConfigManager::log_level);

  esp_timer_create_args_t wake_args = {};
  wake_args.callback = &TodoSounds::_wake_timer_callback;
  wake_args.name = "todo_sound_wake";
  esp_timer_create_args_t finished_args = {};
  finished_args.callback = &TodoSounds::_finished_timer_callback;
  finished_args.name = "todo_sound_done";
  if (esp_timer_create(&wake_args, &TodoSounds::_wake_timer) != ESP_OK || esp_timer_create(&finished_args, &TodoSounds::_finished_timer) != ESP_OK) [[unlikely]] {
    ESP_LOGE(TAG, "Failed to create the to-do sound timers, no to-do sounds.");
    return;
  }
  TodoSounds::_initialised = true;
  esp_event_handler_register(NSPM_CONFIGMANAGER_EVENT, nspm_configmanager_event::CONFIG_LOADED, TodoSounds::_config_event_handler, NULL);
  TodoSounds::_subscribe(); // A config may already be loaded
}

void TodoSounds::_config_event_handler(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data) {
  TodoSounds::_subscribe();
}

// A subscription's context: the generation (24 bits) and the list's place (8 bits).
static inline void *list_context(uint32_t generation, size_t index) { return reinterpret_cast<void *>(static_cast<uintptr_t>(((generation & 0xFFFFFF) << 8) | (index & 0xFF))); }

void TodoSounds::_subscribe() {
  std::vector<std::string> topics;
  std::shared_ptr<NSPanelConfig> config;
  if (NSPM_ConfigManager::get_config(&config) == ESP_OK && config) {
    for (size_t i = 0; i < config->n_todo_sound_topics && topics.size() < _MAX_LISTS; i++) {
      if (config->todo_sound_topics[i] != NULL && config->todo_sound_topics[i][0] != 0) {
        topics.push_back(config->todo_sound_topics[i]);
      }
    }
  }
  std::lock_guard<std::mutex> lock(TodoSounds::_subscriptions_mutex);
  if (topics == TodoSounds::_topic_set) {
    bool all_active = true;
    for (size_t i = 0; i < topics.size(); i++) {
      all_active = all_active && TodoSounds::_subscriptions[i].active();
    }
    if (all_active) {
      return;
    }
  }
  for (mqtt::Subscription &subscription : TodoSounds::_subscriptions) {
    subscription.reset();
  }
  uint32_t generation;
  {
    // The generation is bumped under _mutex: a handler that passed its check before then sees it again, under _mutex.
    std::lock_guard<std::mutex> core_lock(TodoSounds::_mutex);
    generation = ++TodoSounds::_generation;
    TodoSounds::_core.reset(topics.size());
    TodoSounds::_topics = topics;
    TodoSounds::_names.assign(topics.size(), std::string());
  }
  TodoSounds::_topic_set = topics;
  for (size_t i = 0; i < topics.size(); i++) {
    ESP_LOGI(TAG, "Following the to-do list on %s for its sounds.", topics[i].c_str());
    TodoSounds::_subscriptions[i] = mqtt::subscribe(topics[i], mqtt::Kind::STATE, &TodoSounds::_handle_state, list_context(generation, i), PanelMetrics::HANDLER_SCREENSAVER_PAGE);
    if (!TodoSounds::_subscriptions[i].active()) [[unlikely]] {
      ESP_LOGE(TAG, "Failed to subscribe to the to-do state topic %s.", topics[i].c_str());
    }
  }
}

void TodoSounds::_handle_state(const mqtt::Message &message, void *context) {
  const uintptr_t value = reinterpret_cast<uintptr_t>(context);
  const size_t index = value & 0xFF;
  const uint32_t generation = (value >> 8) & 0xFFFFFF;
  if (generation != (TodoSounds::_generation.load() & 0xFFFFFF)) {
    return;
  }

  // An empty payload is a cleared retained state: the list is not present. Anything but a to-do list's state
  // is not a list either.
  TodoSoundList list;
  std::string name;
  if (!message.payload.empty()) {
    NSPanelEntityState *state = nspanel_entity_state__unpack(psram_protobuf_allocator(), message.payload.size(), message.payload.data());
    if (state == NULL) [[unlikely]] {
      ESP_LOGE(TAG, "Got a to-do state but failed to decode it. Keeping the previous one.");
      return;
    }
    if (state->entity_case == NSPANEL_ENTITY_STATE__ENTITY_TODO && state->todo != NULL) {
      const NSPanelEntityState__Todo *todo = state->todo;
      list.present = true;
      list.available = todo->available;
      name = todo->name != NULL ? todo->name : "";
      TodoSoundListBuilder builder;
      for (size_t i = 0; i < todo->n_items; i++) {
        const NSPanelEntityState__Todo__Item *item = todo->items[i];
        if (item != NULL) {
          builder.add_item(item->uid != NULL ? item->uid : "", item->completed);
        }
      }
      builder.finish(list);
      list.settings.added_sound = todo->added_sound != NULL ? todo->added_sound : "";
      list.settings.reminder_sound = todo->reminder_sound != NULL ? todo->reminder_sound : "";
      list.settings.reminder_interval_s = todo->reminder_interval_seconds;
      list.settings.pin_seconds = todo->pin_seconds;
    }
    nspanel_entity_state__free_unpacked(state, psram_protobuf_allocator());
  }

  std::lock_guard<std::mutex> lock(TodoSounds::_mutex);
  if (generation != (TodoSounds::_generation.load() & 0xFFFFFF) || index >= TodoSounds::_names.size()) {
    return;
  }
  if (!name.empty()) {
    TodoSounds::_names[index] = name;
  }
  const int64_t now = TodoSounds::_now_ms();
  TodoSounds::_core.on_state(index, list, now);
  TodoSounds::_service(now);
}

void TodoSounds::_service(int64_t now_ms) {
  // At most a few rounds: a muted or unparseable request ends at once and the next one waits out the gap.
  for (int round = 0; round < 8; round++) {
    const int64_t wake = TodoSounds::_core.next_wakeup_ms(now_ms);
    if (wake == std::numeric_limits<int64_t>::max()) {
      return; // Nothing until the next state or finished
    }
    if (wake > now_ms) {
      esp_timer_stop(TodoSounds::_wake_timer);
      esp_timer_start_once(TodoSounds::_wake_timer, static_cast<uint64_t>(wake - now_ms) * 1000);
      return;
    }
    if (!TodoSounds::_sound_ours && BuzzerManager::busy()) {
      // A timer alarm (or a raw sound) plays: a to-do sound would replace it. Ask again shortly.
      esp_timer_stop(TodoSounds::_wake_timer);
      esp_timer_start_once(TodoSounds::_wake_timer, static_cast<uint64_t>(TodoSounds::_BUSY_RETRY_MS) * 1000);
      return;
    }
    std::optional<TodoSoundRequest> request = TodoSounds::_core.poll(now_ms);
    if (!request) {
      if (TodoSounds::_sound_ours) {
        return; // Playing: its on_finished calls us again
      }
      esp_timer_stop(TodoSounds::_wake_timer);
      esp_timer_start_once(TodoSounds::_wake_timer, static_cast<uint64_t>(TodoSounds::_BUSY_RETRY_MS) * 1000);
      return;
    }
    TodoSounds::_start(*request, now_ms);
  }
  esp_timer_stop(TodoSounds::_wake_timer);
  esp_timer_start_once(TodoSounds::_wake_timer, static_cast<uint64_t>(TodoSounds::_BUSY_RETRY_MS) * 1000);
}

void TodoSounds::_start(const TodoSoundRequest &request, int64_t now_ms) {
  const std::string topic = request.list < TodoSounds::_topics.size() ? TodoSounds::_topics[request.list] : std::string();
  const std::string name = request.list < TodoSounds::_names.size() ? TodoSounds::_names[request.list] : std::string();
  const bool added = request.kind == TodoSoundKind::ADDED;
  if (added) {
    ESP_LOGI(TAG, "added '%s' (+%d)", name.c_str(), (int)request.added_count);
  } else {
    ESP_LOGI(TAG, "reminder '%s'", name.c_str());
  }

  bool playing = false;
  if (BuzzerManager::muted()) {
    ESP_LOGI(TAG, "muted, not playing '%s'", name.c_str());
  } else {
    auto steps = std::make_shared<std::vector<buzzer_tone_step_t>>();
    if (RtttlParser::parse(request.rtttl, steps.get()) != ESP_OK) {
      ESP_LOGI(TAG, "bad RTTTL for '%s'", name.c_str());
    } else {
      ESP_LOGI(TAG, "playing '%s' (%s)", name.c_str(), added ? "added" : "reminder");
      // _sound_ours first: the sound may end (and post) before play() returns.
      TodoSounds::_sound_ours = true;
      playing = BuzzerManager::play(std::move(steps), buzzer_priority_t::HIGH, &TodoSounds::_sound_finished, NULL);
      if (!playing) {
        TodoSounds::_sound_ours = false;
        ESP_LOGI(TAG, "could not play '%s'", name.c_str());
      }
    }
  }
  if (!playing) {
    TodoSounds::_core.on_finished(now_ms);
  }
  // A muted panel, or one without a buzzer, still shows the list.
  if (!topic.empty() && request.pin_seconds > 0) {
    ScreensaverPage::pin_todo_card(topic, static_cast<uint32_t>(request.pin_seconds));
  }
}

void TodoSounds::_sound_finished(bool completed, void *context) {
  TodoSounds::_finished_pending.fetch_add(1);
  esp_timer_start_once(TodoSounds::_finished_timer, 0); // Already pending: the callback drains the count
}

void TodoSounds::_finished_timer_callback(void *arg) {
  std::lock_guard<std::mutex> lock(TodoSounds::_mutex);
  const int64_t now = TodoSounds::_now_ms();
  int finished = TodoSounds::_finished_pending.exchange(0);
  for (; finished > 0; finished--) {
    TodoSounds::_core.on_finished(now);
  }
  TodoSounds::_sound_ours = false;
  TodoSounds::_service(now);
}

void TodoSounds::_wake_timer_callback(void *arg) {
  std::lock_guard<std::mutex> lock(TodoSounds::_mutex);
  TodoSounds::_service(TodoSounds::_now_ms());
}

// Plays the to-do lists' sounds (TODO_SOUNDS_PLAN.md section 4.5): follows the state topic of each of the home
// room's lists (the config's todo_sound_topics), feeds them to TodoSoundCore, and plays what it asks for through
// BuzzerManager, holding the list's screensaver card while it does.
#pragma once
#include <MqttSubscriptions.hpp>
#include <TodoSoundCore.hpp>
#include <atomic>
#include <cstdint>
#include <esp_event.h>
#include <esp_timer.h>
#include <mutex>
#include <string>
#include <vector>

class TodoSounds {
public:
  /**
   * @brief Create the timers and follow the config's todo_sound_topics. Call after BuzzerManager::init_mqtt().
   * Runs on boards without a buzzer too: the screensaver card is still held, play() just refuses.
   */
  static void init();

private:
  static constexpr size_t _MAX_LISTS = 3;

  static void _config_event_handler(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data);
  static void _subscribe();
  static void _handle_state(const mqtt::Message &message, void *context);

  // esp_timer callbacks (esp_timer task): only take the mutex and call _service().
  static void _wake_timer_callback(void *arg);
  static void _finished_timer_callback(void *arg);
  // BuzzerManager's on_finished (esp_timer task, or whoever replaced the sound): posts to _finished_timer.
  static void _sound_finished(bool completed, void *context);

  // Hand out what the core asks for and arm the wake timer. Holds _mutex.
  static void _service(int64_t now_ms);
  static void _start(const TodoSoundRequest &request, int64_t now_ms);

  static int64_t _now_ms();

  // Serialises replacing the subscriptions (as ScreensaverPage::_subscriptions_mutex).
  static inline std::mutex _subscriptions_mutex;
  static inline mqtt::Subscription _subscriptions[_MAX_LISTS];
  static inline std::atomic<uint32_t> _generation = 0;
  static inline std::vector<std::string> _topic_set; // _subscriptions_mutex

  // Guards the core and what follows.
  static inline std::mutex _mutex;
  static inline TodoSoundCore _core;
  static inline std::vector<std::string> _topics; // Per list, as in the core
  static inline std::vector<std::string> _names;  // Per list, from its last state
  static inline bool _sound_ours = false;         // A request was handed out and its on_finished has not come yet

  static inline esp_timer_handle_t _wake_timer = NULL;
  static inline esp_timer_handle_t _finished_timer = NULL;
  static inline std::atomic<int> _finished_pending = 0;
  static inline bool _initialised = false;

  // How long to wait before asking again while the buzzer is busy with something else (a timer alarm).
  static constexpr int64_t _BUSY_RETRY_MS = 500;
};

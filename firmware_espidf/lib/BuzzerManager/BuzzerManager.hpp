#pragma once
#include <array>
#include <atomic>
#include <cstddef>
#include <driver/gpio.h>
#include <driver/ledc.h>
#include <esp_event.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <MqttSubscriptions.hpp>
#include <memory>
#include <string>
#include <vector>

struct buzzer_tone_step_t {
  // Tone frequency, 0 for a pause
  uint32_t frequency_hz;

  // How long to play the tone or pause
  uint32_t duration_ms;
};

// Panel events that can have a sound attached to them. NSPanelManager configures the sound for each event,
// see NSPanelConfig.sounds. Keep COUNT last.
enum class buzzer_event_t {
  TOUCH,           // The screen was touched
  SCENE_ACTIVATED, // A scene was triggered from the panel
  SCENE_SAVED,     // A scene was saved from the panel
  TIMER_FIRED,     // A timer started on the panel finished (TimerManager). Repeated until dismissed
  COUNT,
};

// How a sound competes with others. A LOW sound is dropped while a HIGH one plays, a HIGH sound replaces whatever plays.
enum class buzzer_priority_t {
  LOW,  // Feedback for a touch, a scene activated or saved
  HIGH, // A timer fired, a sound published to the raw topic, to-do sounds
};

/**
 * Called once when a sequence started by play() ends: completed is true when it played to its end, false when it was
 * replaced by a HIGH sound, stopped or muted. Runs on the esp_timer task when the sequence ends, otherwise on the task
 * that replaced or stopped it (or that loaded the config, for mute). Never called with the playback mutex held, so it
 * may call play(), but it must not block: post any real work elsewhere.
 */
using buzzer_finished_cb_t = void (*)(bool completed, void *context);

class BuzzerManager {
public:
  /**
   * @brief Configure the buzzer output, register for config updates to load the sound for each event.
   */
  static void init();

  /**
   * @brief Subscribe to the raw buzzer command topic, nspanel/<mac>/buzzer_raw_command. Publishing an RTTTL
   * string to it plays that sound, an empty message stops playback. Retained messages are ignored so a
   * sound is not replayed on every reconnect. Call after MqttManager::start().
   */
  static void init_mqtt();

  /**
   * @brief Play a sequence of tones and pauses. Does not block, each step is advanced from an
   * esp_timer callback. A HIGH sound replaces a sequence that is playing (calling its on_finished(false)), a LOW sound
   * is dropped while a HIGH one plays and replaces another LOW one.
   * @param steps: The sequence to play. Playback keeps its own reference until it finishes.
   * @param priority: See buzzer_priority_t.
   * @param on_finished: Optional, see buzzer_finished_cb_t. Called exactly once if this returns true, never if false.
   * @param context: Passed to on_finished.
   * @return true if the sequence started. false (and on_finished is not called) if nothing was started: the buzzer is
   * muted, this board has no buzzer, steps is empty, or a LOW sound was dropped because a HIGH one plays.
   */
  static bool play(std::shared_ptr<const std::vector<buzzer_tone_step_t>> steps, buzzer_priority_t priority = buzzer_priority_t::HIGH,
                   buzzer_finished_cb_t on_finished = nullptr, void *context = nullptr);

  /**
   * @brief Stop any sound that is playing, calling its on_finished(false).
   */
  static void stop();

  /**
   * @brief Whether a sequence is playing. Safe to call from any task.
   */
  static bool busy();

  /**
   * @brief Whether the config's buzzer_muted is set. While muted every play() is refused and nothing is playing.
   * Safe to call from any task.
   */
  static bool muted();

  /**
   * @brief Raise an event that has a sound, ie. a scene being activated or saved. Safe to call from any task.
   * The generic TOUCH sound is not raised here: LvglUi plays it for a press, except on widgets marked as raising
   * their own sound (Ui::set_own_sound), which call this instead, so one tap plays one sound.
   * @return true if the event has a sound, which is now playing
   */
  static bool raise_event(buzzer_event_t event);

private:
  /**
   * @brief Handle RTTTL strings published to the raw buzzer command topic.
   */
  static void _mqtt_message_handler(const mqtt::Message &message, void *context);

  /**
   * @brief Load the sound for each event from the NSPanelConfig when a new config is loaded.
   */
  static void _config_event_handler(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data);

  /**
   * @brief Handle a panel event that may have a sound attached to it. Called from any task, see raise_event().
   * @return true if the event has a sound, which is now playing
   */
  static bool _handle_event(buzzer_event_t event);

  /**
   * @brief esp_timer callback that advances to the next step once the current one has finished.
   */
  static void _step_timer_callback(void *arg);

  /**
   * @brief What to tell a sequence's owner once _playback_mutex is released.
   */
  struct finished_t {
    buzzer_finished_cb_t cb = nullptr;
    void *context = nullptr;
    bool completed = false;
    void call() const {
      if (cb != nullptr) {
        cb(completed, context);
      }
    }
  };

  /**
   * @brief Start output for the step at _current_step and arm the timer for its end. When there are no steps left,
   * silences the buzzer, ends the sequence and fills in finished. Must hold _playback_mutex.
   */
  static void _start_current_step(finished_t &finished);

  /**
   * @brief End the sequence that is playing, if any, silencing the buzzer. Must hold _playback_mutex.
   * @param completed: Passed on to the sequence's on_finished, which the caller invokes after releasing the mutex.
   */
  static finished_t _end_playback(bool completed);

  /**
   * @brief Set the buzzer output. A frequency of 0 silences it. Must hold _playback_mutex.
   */
  static void _set_output(uint32_t frequency_hz);

  static inline bool _initialized = false;
  static inline esp_timer_handle_t _step_timer = NULL;

  // Playback state, only accessed while holding _playback_mutex
  static inline SemaphoreHandle_t _playback_mutex = NULL;
  static inline std::shared_ptr<const std::vector<buzzer_tone_step_t>> _steps;
  static inline size_t _current_step = 0;
  static inline int64_t _current_step_end_us = 0; // Lets a callback that raced with play() detect it is stale
  static inline buzzer_priority_t _priority = buzzer_priority_t::LOW;
  static inline buzzer_finished_cb_t _on_finished = nullptr;
  static inline void *_on_finished_context = nullptr;

  // Mirrors of playback state for busy() and muted(), written while holding _playback_mutex
  static inline std::atomic<bool> _playing = false;
  static inline std::atomic<bool> _muted = false;

  // Priority of each event's sound, indexed by buzzer_event_t
  static constexpr buzzer_priority_t _event_priority(buzzer_event_t event) {
    return event == buzzer_event_t::TIMER_FIRED ? buzzer_priority_t::HIGH : buzzer_priority_t::LOW;
  }

  // Sound for each event, indexed by buzzer_event_t. nullptr if the event has no sound. Replaced as a whole when a
  // new config is loaded, playback keeps its own reference to the steps. Only accessed while holding _sounds_mutex.
  static inline SemaphoreHandle_t _sounds_mutex = NULL;
  static inline std::array<std::shared_ptr<const std::vector<buzzer_tone_step_t>>, static_cast<size_t>(buzzer_event_t::COUNT)> _sounds;

  static inline std::string _raw_command_topic;
  static inline mqtt::Subscription _raw_command_subscription;

  static constexpr const ledc_mode_t _ledc_mode = LEDC_LOW_SPEED_MODE;
  static constexpr const ledc_timer_t _ledc_timer = LEDC_TIMER_1;
  static constexpr const ledc_channel_t _ledc_channel = LEDC_CHANNEL_1;
  static constexpr const ledc_timer_bit_t _ledc_resolution = LEDC_TIMER_10_BIT;
  static constexpr const uint32_t _ledc_initial_frequency_hz = 4000;
  static constexpr const uint32_t _ledc_duty_on = 1 << (BuzzerManager::_ledc_resolution - 1); // 50% duty

#if defined(BOARD_SONOFF)
  static constexpr const gpio_num_t _buzzer_pin = gpio_num_t::GPIO_NUM_21;
#endif
  // TODO: Open question: does the custom PCB (BOARD_CUSTOM) have a buzzer, and on which pin? Until that is known
  // the buzzer is only enabled for BOARD_SONOFF. On other boards init() leaves it disabled, so play() does nothing
  // and init_mqtt() does not subscribe to the raw command topic.
};

#ifndef BUTTON_MANAGER_HPP
#define BUTTON_MANAGER_HPP

#include <MqttSubscriptions.hpp>
#include <atomic>
#include <driver/gpio.h>
#include <esp_event.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/task.h>
#include <map>
#include <memory>
#include <protobuf_nspanel.pb-c.h>
#include <string>
#include <stdint.h>

class ButtonManager {
public:
  static void init();

  static void init_mqtt();

#if defined(NSPM_QEMU)
  /**
   * QEMU builds only (the rig has no buttons): the press of physical button 1 or 2. Enqueues a PRESS_DOWN and a PRESS_UP
   * on the queue the GPIO callbacks use, so the buttons task handles them as it does a real press. The UP carries a
   * timestamp hold_ms after the DOWN (both are queued at once, so the task handles them back to back). edge 'd' or 'u'
   * queues only the DOWN or only the UP, for a test that holds the button for real time between them.
   */
  static void press_for_test(uint8_t button, uint32_t hold_ms = 100, char edge = 0);
#endif

private:
  /** What the queue carries from the iot_button callbacks (esp_timer) to the buttons task. */
  enum ButtonEventKind : uint8_t { BUTTON_EVENT_DOWN,
                                   BUTTON_EVENT_UP };
  struct ButtonEvent {
    uint8_t button;    // 1 or 2
    uint8_t kind;      // ButtonEventKind
    int64_t t_us;      // esp_timer_get_time() at the edge; UP minus DOWN is how long the press lasted
  };

  /** Queue an event for the buttons task without waiting. Counts and logs (rate limited) if the queue is full. */
  static void _enqueue_event(uint8_t button, ButtonEventKind kind, int64_t t_us);

#if defined(BOARD_SONOFF)
  static uint16_t _clamp_ms(uint32_t ms);
  static void _iot_button_down_cb(void *button_handle, void *number);
  static void _iot_button_up_cb(void *button_handle, void *number);
#endif

  /** The task that handles queued events; blocks until one arrives. */
  static void _buttons_task(void *arg);

  /** Whether the press ending with this UP lasted at least min_button_push_time (and forgets its DOWN). */
  static bool _press_long_enough(uint8_t button, int64_t up_us);

  /** Handle one event: DOWN -> key_down; UP -> key_up, then press unless it was shorter than min_button_push_time. */
  static void _handle_event(const ButtonEvent &event);

  /**
   * Handle key down event. This is only used for "Follow mode".
   */
  static void _button1_key_down(void);

  /**
   * Handle key down event. This is only used for "Follow mode".
   */
  static void _button1_key_up(void);

  /**
   * Handle key down event. This is only used for "Follow mode".
   */
  static void _button2_key_down(void);

  /**
   * Handle key down event. This is only used for "Follow mode".
   */
  static void _button2_key_up(void);

  /**
   * Handle press event of button1. This is triggered on release of button.
   */
  static void _button1_press(void);

  /**
   * Handle press event of button2. This is triggered on release of button.
   */
  static void _button2_press(void);

  /**
   * Open the entity page that the config gives for a button in OPEN_ENTITY_PAGE mode.
   */
  static void _open_entity_page(uint8_t button);

  /**
   * Set the state of a relay and send state update to MQTT
   */
  static void _set_relay_state(uint8_t relay, bool state, bool send_mqtt_update);

  /**
   * Get the current output state of a relay
   */
  static bool _get_relay_state(uint8_t relay);

  /**
   * Subscribe/Unsubscribe from relay groups for relays
   */
  static void _handle_mqtt_relay_group_topics();

  /**
   * @brief Handle any event trigger from the NSPM_ConfigManager
   */
  static void _nspm_configmanager_event_handler(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data);

  /**
   * @brief Handle new temperature and if in thermostat mode check for any changes and set relay state accordingly.
   */
  static void _new_temperature_event(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data);
  static void _temperature_sensor_failed_event(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data);

  /**
   * @brief A command on relayN_cmd ("0", "1", or "2" to toggle); the context is the relay's number.
   * Runs on mqtt_dispatch.
   */
  static void _mqtt_relay_command_handler(const mqtt::Message &message, void *context);

  /**
   * @brief The state another panel published for a relay group this panel's relays are bound to.
   * Runs on mqtt_dispatch.
   */
  static void _mqtt_relay_group_handler(const mqtt::Message &message, void *context);

  /**
   * @brief MQTT connect: publish the relays' state. Runs on the MQTT client task, see MqttManager::add_connection_listener().
   */
  static void _mqtt_connection_listener(bool connected);

  // COMMAND holds for relay1_cmd and relay2_cmd, and a STATE hold per relay group topic (by topic).
  // _relay_group_subscriptions is only touched from the default event loop task and init_mqtt().
  static inline mqtt::Subscription _relay1_cmd_subscription;
  static inline mqtt::Subscription _relay2_cmd_subscription;
  static inline std::map<std::string, mqtt::Subscription> _relay_group_subscriptions;

  // Settings
  static inline std::atomic<bool> _reverse_relays = false;      // Should relays be reversed/flipped?
  static inline std::atomic<bool> _relay1_default_mode = false; // Relay 1 on by default?
  static inline std::atomic<bool> _relay2_default_mode = false; // Relay 2 on by default?
  static inline std::atomic<bool> _relay1_current_state = false;
  static inline std::atomic<bool> _relay2_current_state = false;
  static inline NSPanelConfig__NSPanelButtonMode _button1_mode = NSPanelConfig__NSPanelButtonMode::NSPANEL_CONFIG__NSPANEL_BUTTON_MODE__DIRECT; // Start by using default direct mode
  static inline NSPanelConfig__NSPanelButtonMode _button2_mode = NSPanelConfig__NSPanelButtonMode::NSPANEL_CONFIG__NSPANEL_BUTTON_MODE__DIRECT; // Start by using default direct mode;

  // Queue of ButtonEvent from the iot_button callbacks (and the QEMU hook) to the buttons task.
  static constexpr size_t _event_queue_length = 16;
  static inline QueueHandle_t _event_queue = nullptr;
  static inline std::atomic<int64_t> _last_drop_log_us = 0;

  // Button data
  static inline std::atomic<uint32_t> _min_button_push_time;
  static inline std::atomic<uint32_t> _min_button_long_push_time;
  // Whether the board has the buttons and relays. The custom PCB (Waveshare ESP32-P4-WIFI6-Touch-LCD-4B) has
  // neither: its relays are only state, kept and reported over MQTT like the Sonoff's, with no GPIO behind
  // them. (Its GPIO 14-19 are the ESP32-C6's SDIO bus.)
#if defined(BOARD_SONOFF)
  static constexpr bool _has_buttons_and_relays = true;
  static constexpr const gpio_num_t _button1_pin = gpio_num_t::GPIO_NUM_14;
  static constexpr const gpio_num_t _button2_pin = gpio_num_t::GPIO_NUM_27;
#elif defined(BOARD_CUSTOM)
  static constexpr bool _has_buttons_and_relays = false;
  static constexpr const gpio_num_t _button1_pin = gpio_num_t::GPIO_NUM_NC;
  static constexpr const gpio_num_t _button2_pin = gpio_num_t::GPIO_NUM_NC;
#endif

  // iot_button handles (button_handle_t), index 0 for button 1. Null on a board without buttons.
  static inline void *_buttons[2] = {nullptr, nullptr};

  // Relay data
  static inline gpio_config_t _relay_io_config;
#if defined(BOARD_SONOFF)
  static constexpr const gpio_num_t _relay1_pin = gpio_num_t::GPIO_NUM_22;
  static constexpr const gpio_num_t _relay2_pin = gpio_num_t::GPIO_NUM_19;
#elif defined(BOARD_CUSTOM)
  static constexpr const gpio_num_t _relay1_pin = gpio_num_t::GPIO_NUM_NC;
  static constexpr const gpio_num_t _relay2_pin = gpio_num_t::GPIO_NUM_NC;
#endif
  static constexpr const uint64_t _relay_pin_mask = _has_buttons_and_relays ? ((1ULL << _relay1_pin) | (1ULL << _relay2_pin)) : 0;
  // Drive a relay's pin; nothing on a board without relays.
  static void _write_relay_pin(gpio_num_t pin, bool state);

  static inline uint64_t _last_relay1_change = 0;
  static inline uint64_t _last_relay2_change = 0;

  // MQTT topics for relay commands and state. Built once in init().
  static inline std::string _relay1_cmd_topic;
  static inline std::string _relay2_cmd_topic;
  static inline std::string _relay1_state_topic;
  static inline std::string _relay2_state_topic;

  // The current/previous config. Used to compare and check for changes.
  static inline std::shared_ptr<NSPanelConfig> _current_config = nullptr;
};

#endif
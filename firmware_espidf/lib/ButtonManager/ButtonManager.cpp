
#include <NetworkManager.hpp>
#include <ButtonManager.hpp>
#include <ConfigManager.hpp>
#include <InterfaceManager.hpp>
#include <MqttManager.hpp>
#include <MqttSubscriptions.hpp>
#include <PanelMetrics.hpp>
#include <NSPM_ConfigManager.hpp>
#include <NSPM_ConfigManager_event.hpp>
#include <StatusUpdateManager_events.hpp>
#include <WiFiManager.hpp>
#include <algorithm>
#include <driver/gpio.h>
#include <esp_log.h>
#include <esp_timer.h>
#if defined(BOARD_SONOFF)
#include <button_gpio.h>
#include <iot_button.h>
#endif
#include <vector>

// Defined here, not `static inline` in the header: see check_static_init.py.
mqtt::Subscription ButtonManager::_relay1_cmd_subscription;
mqtt::Subscription ButtonManager::_relay2_cmd_subscription;
std::map<std::string, mqtt::Subscription> ButtonManager::_relay_group_subscriptions;
std::string ButtonManager::_relay1_cmd_topic;
std::string ButtonManager::_relay2_cmd_topic;
std::string ButtonManager::_relay1_state_topic;
std::string ButtonManager::_relay2_state_topic;
std::shared_ptr<NSPanelConfig> ButtonManager::_current_config = nullptr;

void ButtonManager::init() {
  esp_log_level_set("ButtonManager", ConfigManager::log_level);

  std::string topic_base = std::string("nspanel/") + NetworkManager::mac_string();
  ButtonManager::_relay1_cmd_topic = topic_base + "/relay1_cmd";
  ButtonManager::_relay2_cmd_topic = topic_base + "/relay2_cmd";
  ButtonManager::_relay1_state_topic = topic_base + "/relay1_state";
  ButtonManager::_relay2_state_topic = topic_base + "/relay2_state";

  ButtonManager::_event_queue = xQueueCreate(ButtonManager::_event_queue_length, sizeof(ButtonEvent));

  ButtonManager::_reverse_relays = ConfigManager::reverse_relays;
  ButtonManager::_relay1_default_mode = ConfigManager::relay1_default_mode;
  ButtonManager::_relay2_default_mode = ConfigManager::relay2_default_mode;
  ButtonManager::_min_button_push_time = ConfigManager::min_button_push_time;
  ButtonManager::_min_button_long_push_time = ConfigManager::min_button_long_push_time;
  ESP_LOGI("ButtonManager", "Button timings: minimum push %lu ms, long press %lu ms.", static_cast<unsigned long>(ConfigManager::min_button_push_time), static_cast<unsigned long>(ConfigManager::min_button_long_push_time));

  esp_event_handler_register(NSPM_CONFIGMANAGER_EVENT, nspm_configmanager_event::CONFIG_LOADED, ButtonManager::_nspm_configmanager_event_handler, NULL);
  esp_event_handler_register(STATUSUPDATEMANAGER_EVENT, statusupdatemanagerevent_t::AVERAGE_TEMP_UPDATE, ButtonManager::_new_temperature_event, NULL);
  esp_event_handler_register(STATUSUPDATEMANAGER_EVENT, statusupdatemanagerevent_t::TEMPERATURE_SENSOR_FAILED, ButtonManager::_temperature_sensor_failed_event, NULL);

  if constexpr (!ButtonManager::_has_buttons_and_relays) {
    // Only the relays' state (MQTT), no GPIO and no buttons.
    ESP_LOGI("ButtonManager", "This board has no buttons or relays; the relays are state only.");
    ButtonManager::_set_relay_state(1, ButtonManager::_relay1_default_mode, false);
    ButtonManager::_set_relay_state(2, ButtonManager::_relay2_default_mode, false);
    return;
  }

  ButtonManager::_relay_io_config = {};
  ButtonManager::_relay_io_config.intr_type = GPIO_INTR_DISABLE;
  ButtonManager::_relay_io_config.pin_bit_mask = ButtonManager::_relay_pin_mask;
  ButtonManager::_relay_io_config.mode = GPIO_MODE_OUTPUT;
  ButtonManager::_relay_io_config.pull_up_en = gpio_pullup_t::GPIO_PULLUP_DISABLE;
  if (gpio_config(&ButtonManager::_relay_io_config) != ESP_OK) [[unlikely]] {
    ESP_LOGE("ButtonManager", "Failed to configure IO for relays.");
  }

  ButtonManager::_set_relay_state(1, ButtonManager::_relay1_default_mode, false); // Do not set MQTT update as MQTT is not connected or initialized when this is called
  ButtonManager::_set_relay_state(2, ButtonManager::_relay2_default_mode, false); // Do not set MQTT update as MQTT is not connected or initialized when this is called

#if defined(BOARD_SONOFF)
  // One iot_button GPIO device per button, active low. enable_power_save stops espressif/button's 5 ms timer while both
  // buttons are idle (a GPIO interrupt restarts it). Its callbacks run on esp_timer, so they only queue an event.
  const gpio_num_t pins[2] = {ButtonManager::_button1_pin, ButtonManager::_button2_pin};
  for (int i = 0; i < 2; i++) {
    button_config_t button_config = {};
    button_config.long_press_time = ButtonManager::_clamp_ms(ButtonManager::_min_button_long_push_time);
    button_gpio_config_t gpio_config = {};
    gpio_config.gpio_num = pins[i];
    gpio_config.active_level = 0;
    gpio_config.enable_power_save = true;
    button_handle_t handle = nullptr;
    if (iot_button_new_gpio_device(&button_config, &gpio_config, &handle) != ESP_OK) [[unlikely]] {
      ESP_LOGE("ButtonManager", "Failed to create button %d.", i + 1);
      continue;
    }
    ButtonManager::_buttons[i] = handle;
    void *number = reinterpret_cast<void *>(static_cast<uintptr_t>(i + 1));
    iot_button_register_cb(handle, BUTTON_PRESS_DOWN, nullptr, &ButtonManager::_iot_button_down_cb, number);
    iot_button_register_cb(handle, BUTTON_PRESS_UP, nullptr, &ButtonManager::_iot_button_up_cb, number);
  }

  if (xTaskCreatePinnedToCore(&ButtonManager::_buttons_task, "buttons", 4096, nullptr, 2, nullptr, 1) != pdPASS) [[unlikely]] {
    ESP_LOGE("ButtonManager", "Failed to create the buttons task.");
  }
#endif
}

#if defined(BOARD_SONOFF)
uint16_t ButtonManager::_clamp_ms(uint32_t ms) {
  return ms > UINT16_MAX ? UINT16_MAX : static_cast<uint16_t>(ms);
}

// iot_button callbacks, on esp_timer (2 ms budget): queue the event and nothing else.
void ButtonManager::_iot_button_down_cb(void *, void *number) {
  const int64_t start = esp_timer_get_time();
  ButtonManager::_enqueue_event(static_cast<uint8_t>(reinterpret_cast<uintptr_t>(number)), BUTTON_EVENT_DOWN, start);
  PanelMetrics::esp_timer_callback_duration[PanelMetrics::TIMER_BUTTON].observe_us(esp_timer_get_time() - start);
}

void ButtonManager::_iot_button_up_cb(void *, void *number) {
  const int64_t start = esp_timer_get_time();
  ButtonManager::_enqueue_event(static_cast<uint8_t>(reinterpret_cast<uintptr_t>(number)), BUTTON_EVENT_UP, start);
  PanelMetrics::esp_timer_callback_duration[PanelMetrics::TIMER_BUTTON].observe_us(esp_timer_get_time() - start);
}
#endif

void ButtonManager::_enqueue_event(uint8_t button, ButtonEventKind kind, int64_t t_us) {
  const ButtonEvent event = {button, kind, t_us};
  if (ButtonManager::_event_queue != nullptr && xQueueSend(ButtonManager::_event_queue, &event, 0) == pdTRUE) [[likely]] {
    return;
  }
  PanelMetrics::button_events_dropped.add();
  const int64_t now = esp_timer_get_time();
  int64_t last = ButtonManager::_last_drop_log_us.load();
  if (now - last > 10'000'000 && ButtonManager::_last_drop_log_us.compare_exchange_strong(last, now)) {
    ESP_LOGW("ButtonManager", "Button event queue full; dropped an event for button %u.", button);
  }
}

void ButtonManager::_buttons_task(void *) {
  ButtonEvent event;
  while (true) {
    if (xQueueReceive(ButtonManager::_event_queue, &event, portMAX_DELAY) == pdTRUE) {
      ButtonManager::_handle_event(event);
    }
  }
}

namespace {
// When each button went down (esp_timer µs), or -1 if no DOWN is pending. Only touched by the buttons task.
int64_t button_down_us[2] = {-1, -1};
} // namespace

// True if the press that ends with `up_us` was at least min_button_push_time long. An UP with no DOWN before it (the
// very first event after boot, or a DOWN that was dropped from a full queue) has no length to measure; it counts as
// long enough, so a press is never swallowed for lack of information.
bool ButtonManager::_press_long_enough(uint8_t button, int64_t up_us) {
  const int64_t down_us = button_down_us[button - 1];
  button_down_us[button - 1] = -1;
  if (down_us < 0) {
    return true;
  }
  const int64_t held_ms = (up_us - down_us) / 1000;
  if (held_ms < static_cast<int64_t>(ButtonManager::_min_button_push_time.load())) {
    ESP_LOGD("ButtonManager", "Button %u released after %lld ms, shorter than the minimum push time of %lu ms. Ignoring the press.", button, static_cast<long long>(held_ms), static_cast<unsigned long>(ButtonManager::_min_button_push_time.load()));
    return false;
  }
  return true;
}

void ButtonManager::_handle_event(const ButtonEvent &event) {
  if (event.button != 1 && event.button != 2) {
    return;
  }
  // FOLLOW's key_down/key_up are never filtered: the relay follows the button, however briefly it is held.
  if (event.kind == BUTTON_EVENT_DOWN) {
    button_down_us[event.button - 1] = event.t_us;
    if (event.button == 1) {
      ButtonManager::_button1_key_down();
    } else {
      ButtonManager::_button2_key_down();
    }
    return;
  }
  if (event.button == 1) {
    ButtonManager::_button1_key_up();
    if (ButtonManager::_press_long_enough(1, event.t_us)) {
      ButtonManager::_button1_press(); // On release, as InterruptButton's KeyPress was
    }
  } else {
    ButtonManager::_button2_key_up();
    if (ButtonManager::_press_long_enough(2, event.t_us)) {
      ButtonManager::_button2_press();
    }
  }
}

#if defined(NSPM_QEMU)
void ButtonManager::press_for_test(uint8_t button, uint32_t hold_ms, char edge) {
  if (button != 1 && button != 2) {
    return;
  }
  const int64_t now = esp_timer_get_time();
  if (edge != 'u') {
    ButtonManager::_enqueue_event(button, BUTTON_EVENT_DOWN, now);
  }
  if (edge != 'd') {
    ButtonManager::_enqueue_event(button, BUTTON_EVENT_UP, edge == 'u' ? now : now + static_cast<int64_t>(hold_ms) * 1000);
  }
}
#endif

void ButtonManager::init_mqtt() {
  // Setup and subscribe to MQTT
  MqttManager::add_connection_listener(&ButtonManager::_mqtt_connection_listener, PanelMetrics::HANDLER_BUTTON_MANAGER);

  // COMMAND: every message is delivered once, in order, and never replayed from the cache. "2" is a toggle, so
  // two of them must both count. The context is the relay's number.
  ButtonManager::_relay1_cmd_subscription = mqtt::subscribe(ButtonManager::_relay1_cmd_topic, mqtt::Kind::COMMAND, &ButtonManager::_mqtt_relay_command_handler, reinterpret_cast<void *>(1), PanelMetrics::HANDLER_BUTTON_MANAGER);
  ButtonManager::_relay2_cmd_subscription = mqtt::subscribe(ButtonManager::_relay2_cmd_topic, mqtt::Kind::COMMAND, &ButtonManager::_mqtt_relay_command_handler, reinterpret_cast<void *>(2), PanelMetrics::HANDLER_BUTTON_MANAGER);
}

void ButtonManager::_button1_key_down(void) {
  if (ButtonManager::_button1_mode == NSPanelConfig__NSPanelButtonMode::NSPANEL_CONFIG__NSPANEL_BUTTON_MODE__FOLLOW) {
    ButtonManager::_set_relay_state(1, !ButtonManager::_get_relay_state(1), true); // When button is pressed, activate relay
  }
}

void ButtonManager::_button1_key_up(void) {
  if (ButtonManager::_button1_mode == NSPanelConfig__NSPanelButtonMode::NSPANEL_CONFIG__NSPANEL_BUTTON_MODE__FOLLOW) {
    ButtonManager::_set_relay_state(1, !ButtonManager::_get_relay_state(1), true); // When button is pressed, activate relay
  }
}

void ButtonManager::_button2_key_down(void) {
  if (ButtonManager::_button2_mode == NSPanelConfig__NSPanelButtonMode::NSPANEL_CONFIG__NSPANEL_BUTTON_MODE__FOLLOW) {
    ButtonManager::_set_relay_state(2, !ButtonManager::_get_relay_state(2), true); // When button is pressed, activate relay
  }
}

void ButtonManager::_button2_key_up(void) {
  if (ButtonManager::_button2_mode == NSPanelConfig__NSPanelButtonMode::NSPANEL_CONFIG__NSPANEL_BUTTON_MODE__FOLLOW) {
    ButtonManager::_set_relay_state(2, !ButtonManager::_get_relay_state(2), true); // When button is pressed, activate relay
  }
}

void ButtonManager::_button1_press(void) {
  ESP_LOGD("ButtonManager", "Button 1 pressed.");

  switch (ButtonManager::_button1_mode) {
  case NSPanelConfig__NSPanelButtonMode::NSPANEL_CONFIG__NSPANEL_BUTTON_MODE__DIRECT: {
    ButtonManager::_set_relay_state(1, !ButtonManager::_get_relay_state(1), true); // Toggle output
    break;
  }

  case NSPanelConfig__NSPanelButtonMode::NSPANEL_CONFIG__NSPANEL_BUTTON_MODE__NOTIFY_MANAGER: {
    std::shared_ptr<NSPanelConfig> config;
    if (NSPM_ConfigManager::get_config(&config) == ESP_OK) [[likely]] {
      NSPanelMQTTManagerCommand command = NSPANEL_MQTTMANAGER_COMMAND__INIT;
      NSPanelMQTTManagerCommand__ButtonPressed pressed_command = NSPANEL_MQTTMANAGER_COMMAND__BUTTON_PRESSED__INIT;
      pressed_command.button_id = 1;
      command.button_pressed = &pressed_command;
      command.nspanel_id = config->nspanel_id;
      command.command_data_case = NSPANEL_MQTTMANAGER_COMMAND__COMMAND_DATA_BUTTON_PRESSED;

      uint32_t packed_length = nspanel_mqttmanager_command__get_packed_size(&command);
      std::vector<uint8_t> buffer(packed_length); // Use vector for automatic cleanup of data when going out of scope
      size_t packed_data_size = nspanel_mqttmanager_command__pack(&command, buffer.data());
      if (packed_data_size == packed_length) [[likely]] {
        // A press replayed seconds late is worse than a lost one, so it expires after 2 s.
        if (!MqttManager::publish_async(NSPM_ConfigManager::get_manager_command_topic(), buffer.data(), packed_length, false, 0, 2000)) [[unlikely]] {
          ESP_LOGE("ButtonManager", "Failed to publish command that button was pressed.");
        }
      }
    } else {
      ESP_LOGE("ButtonManager", "Failed to get config while trying to process button press event and as such could not sent event to manager for further handling.");
    }
    break;
  }

  case NSPanelConfig__NSPanelButtonMode::NSPANEL_CONFIG__NSPANEL_BUTTON_MODE__FOLLOW:
    break; // Simply do nothing, this is handled in "key down" and "key up" events.

  case NSPanelConfig__NSPanelButtonMode::NSPANEL_CONFIG__NSPANEL_BUTTON_MODE__OPEN_ENTITY_PAGE:
    ButtonManager::_open_entity_page(1);
    break;

  default:
    ESP_LOGE("ButtonManager", "Unknown button action. Will not perform any action.");
    break;
  }
}

void ButtonManager::_button2_press(void) {
  ESP_LOGD("ButtonManager", "Button 2 pressed.");

  switch (ButtonManager::_button2_mode) {
  case NSPanelConfig__NSPanelButtonMode::NSPANEL_CONFIG__NSPANEL_BUTTON_MODE__DIRECT: {
    ButtonManager::_set_relay_state(2, !ButtonManager::_get_relay_state(2), true); // Toggle output
    break;
  }

  case NSPanelConfig__NSPanelButtonMode::NSPANEL_CONFIG__NSPANEL_BUTTON_MODE__NOTIFY_MANAGER: {
    std::shared_ptr<NSPanelConfig> config;
    if (NSPM_ConfigManager::get_config(&config) == ESP_OK) [[likely]] {
      NSPanelMQTTManagerCommand command = NSPANEL_MQTTMANAGER_COMMAND__INIT;
      NSPanelMQTTManagerCommand__ButtonPressed pressed_command = NSPANEL_MQTTMANAGER_COMMAND__BUTTON_PRESSED__INIT;
      pressed_command.button_id = 2;
      command.button_pressed = &pressed_command;
      command.nspanel_id = config->nspanel_id;
      command.command_data_case = NSPANEL_MQTTMANAGER_COMMAND__COMMAND_DATA_BUTTON_PRESSED;

      uint32_t packed_length = nspanel_mqttmanager_command__get_packed_size(&command);
      std::vector<uint8_t> buffer(packed_length); // Use vector for automatic cleanup of data when going out of scope
      size_t packed_data_size = nspanel_mqttmanager_command__pack(&command, buffer.data());
      if (packed_data_size == packed_length) [[likely]] {
        // A press replayed seconds late is worse than a lost one, so it expires after 2 s.
        if (!MqttManager::publish_async(NSPM_ConfigManager::get_manager_command_topic(), buffer.data(), packed_length, false, 0, 2000)) [[unlikely]] {
          ESP_LOGE("ButtonManager", "Failed to publish command that button was pressed.");
        }
      }
    } else {
      ESP_LOGE("ButtonManager", "Failed to get config while trying to process button press event and as such could not sent event to manager for further handling.");
    }

    break;
  }

  case NSPanelConfig__NSPanelButtonMode::NSPANEL_CONFIG__NSPANEL_BUTTON_MODE__FOLLOW:
    break; // Simply do nothing, this is handled in "key down" and "key up" events.

  case NSPanelConfig__NSPanelButtonMode::NSPANEL_CONFIG__NSPANEL_BUTTON_MODE__OPEN_ENTITY_PAGE:
    ButtonManager::_open_entity_page(2);
    break;

  default:
    ESP_LOGE("ButtonManager", "Unknown button action. Will not perform any action.");
    break;
  }
}

void ButtonManager::_open_entity_page(uint8_t button) {
  // Copy the topic out of the config at press time, as a new config may replace it at any moment.
  std::shared_ptr<NSPanelConfig> config;
  if (NSPM_ConfigManager::get_config(&config) != ESP_OK) [[unlikely]] {
    ESP_LOGE("ButtonManager", "Failed to get config while trying to open the entity page for button %d.", button);
    return;
  }
  const char *topic = button == 1 ? config->button1_entity_page_topic : config->button2_entity_page_topic;
  if (topic == NULL || topic[0] == '\0') [[unlikely]] {
    ESP_LOGE("ButtonManager", "Button %d opens an entity page, but the config gives no entity for it.", button);
    return;
  }
  ESP_LOGI("ButtonManager", "Button %d opens the entity page for %s", button, topic);
  InterfaceManager::request_show_entity_page(topic);
}

void ButtonManager::_write_relay_pin(gpio_num_t pin, bool state) {
  if constexpr (ButtonManager::_has_buttons_and_relays) {
    gpio_set_level(pin, state ? 1 : 0);
  }
}

void ButtonManager::_set_relay_state(uint8_t relay, bool state, bool send_mqtt_update) {
  if (relay == 1) {
    // Only allow relay state to be changed once every 250ms if we have actually been running for more than 250ms.  This will not allow default relay mode to be set otherwise.
    if (esp_timer_get_time() >= 250000 && esp_timer_get_time() - ButtonManager::_last_relay1_change < 250000) {
      return;
    }

    if (!ButtonManager::_reverse_relays) {
      ESP_LOGD("ButtonManager", "Setting output of relay 1 (left) relay to %s", state ? "ON" : " OFF");
      ButtonManager::_relay1_current_state = state;
      ButtonManager::_write_relay_pin(ButtonManager::_relay1_pin, state);
    } else {
      ESP_LOGD("ButtonManager", "Setting output of relay 2 (right|reversed) relay to %s", state ? "ON" : " OFF");
      ButtonManager::_relay2_current_state = state;
      ButtonManager::_write_relay_pin(ButtonManager::_relay2_pin, state);
    }

    if (send_mqtt_update) {
      // The pin is already switched. The publish is async because callers include the default event loop, mqtt_dispatch and the buttons task.
      MqttManager::publish_async(ButtonManager::_relay1_state_topic, state ? "1" : "0", strlen(state ? "1" : "0"), true, 0, 0);

      std::shared_ptr<NSPanelConfig> config;
      if (NSPM_ConfigManager::get_config(&config) == ESP_OK) [[likely]] {
        std::string relay_group_base_topic = "nspanel/mqttmanager_";
        relay_group_base_topic.append(NSPM_ConfigManager::get_manager_address());
        relay_group_base_topic.append("/relay_groups/");
        std::string relay_group_topic;
        for (int i = 0; i < config->n_relay1_relay_group; i++) {
          relay_group_topic = relay_group_base_topic;
          relay_group_topic.append(std::to_string(config->relay1_relay_group[i]));
          relay_group_topic.append("/state");

          MqttManager::publish_async(relay_group_topic, state ? "1" : "0", strlen(state ? "1" : "0"), true, 0, 0);
        }
      }
    }
    ButtonManager::_last_relay1_change = esp_timer_get_time();
  } else if (relay == 2) {
    // Only allow relay state to be changed once every 250ms if we have actually been running for more than 250ms. This will not allow default relay mode to be set otherwise.
    if (esp_timer_get_time() >= 250000 && esp_timer_get_time() - ButtonManager::_last_relay2_change < 250000) {
      return;
    }

    if (!ButtonManager::_reverse_relays) {
      ESP_LOGD("ButtonManager", "Setting output of relay 2 (right) relay to %s", state ? "ON" : " OFF");
      ButtonManager::_relay2_current_state = state;
      ButtonManager::_write_relay_pin(ButtonManager::_relay2_pin, state);
    } else {
      ESP_LOGD("ButtonManager", "Setting output of relay 1 (left|reversed) relay to %s", state ? "ON" : " OFF");
      ButtonManager::_relay1_current_state = state;
      ButtonManager::_write_relay_pin(ButtonManager::_relay1_pin, state);
    }

    if (send_mqtt_update) {
      MqttManager::publish_async(ButtonManager::_relay2_state_topic, state ? "1" : "0", strlen(state ? "1" : "0"), true, 0, 0);

      std::shared_ptr<NSPanelConfig> config;
      if (NSPM_ConfigManager::get_config(&config) == ESP_OK) [[likely]] {
        std::string relay_group_base_topic = "nspanel/mqttmanager_";
        relay_group_base_topic.append(NSPM_ConfigManager::get_manager_address());
        relay_group_base_topic.append("/relay_groups/");
        std::string relay_group_topic;
        for (int i = 0; i < config->n_relay2_relay_group; i++) {
          relay_group_topic = relay_group_base_topic;
          relay_group_topic.append(std::to_string(config->relay2_relay_group[i]));
          relay_group_topic.append("/state");

          MqttManager::publish_async(relay_group_topic, state ? "1" : "0", strlen(state ? "1" : "0"), true, 0, 0);
        }
      }
    }

    ButtonManager::_last_relay2_change = esp_timer_get_time();
  }
}

bool ButtonManager::_get_relay_state(uint8_t relay) {
  if (relay == 1) {
    if (!ButtonManager::_reverse_relays) {
      return ButtonManager::_relay1_current_state;
    } else {
      return ButtonManager::_relay2_current_state;
    }
  } else if (relay == 2) {
    if (!ButtonManager::_reverse_relays) {
      return ButtonManager::_relay2_current_state;
    } else {
      return ButtonManager::_relay1_current_state;
    }
  }
  return false; // Should never be reached
}

void ButtonManager::_handle_mqtt_relay_group_topics() {
  std::vector<int32_t> current_relay1_group_ids;
  std::vector<int32_t> current_relay2_group_ids;
  if (ButtonManager::_current_config != nullptr) {
    for (int i = 0; i < ButtonManager::_current_config->n_relay1_relay_group; i++) {
      current_relay1_group_ids.push_back(ButtonManager::_current_config->relay1_relay_group[i]);
    }
    for (int i = 0; i < ButtonManager::_current_config->n_relay2_relay_group; i++) {
      current_relay2_group_ids.push_back(ButtonManager::_current_config->relay2_relay_group[i]);
    }
  }

  std::vector<int32_t> new_relay1_group_ids;
  std::vector<int32_t> new_relay2_group_ids;
  std::shared_ptr<NSPanelConfig> config;
  if (NSPM_ConfigManager::get_config(&config) == ESP_OK) [[likely]] {
    for (int i = 0; i < config->n_relay1_relay_group; i++) {
      new_relay1_group_ids.push_back(config->relay1_relay_group[i]);
    }
    for (int i = 0; i < config->n_relay2_relay_group; i++) {
      new_relay2_group_ids.push_back(config->relay2_relay_group[i]);
    }
  } else {
    ESP_LOGE("ButtonManager", "Failed to get current config while trying to subscribe/unsubscribe from relay group topics.");
    return;
  }

  auto group_topic = [](int32_t group_id) {
    std::string relay_group_topic = "nspanel/mqttmanager_";
    relay_group_topic.append(NSPM_ConfigManager::get_manager_address());
    relay_group_topic.append("/relay_groups/");
    relay_group_topic.append(std::to_string(group_id));
    relay_group_topic.append("/state");
    return relay_group_topic;
  };

  for (int32_t group_id : current_relay1_group_ids) {
    if (std::find(new_relay1_group_ids.begin(), new_relay1_group_ids.end(), group_id) == new_relay1_group_ids.end()) {
      ESP_LOGI("ButtonManager", "Removing relay group %ld from relay1 binding.", group_id);
    }
  }
  for (int32_t group_id : current_relay2_group_ids) {
    if (std::find(new_relay2_group_ids.begin(), new_relay2_group_ids.end(), group_id) == new_relay2_group_ids.end()) {
      ESP_LOGI("ButtonManager", "Removing relay group %ld from relay2 binding.", group_id);
    }
  }

  // The topics the groups need now. A group in both lists is one topic, held once.
  std::vector<std::string> wanted;
  for (int32_t group_id : new_relay1_group_ids) {
    ESP_LOGI("ButtonManager", "Adding relay1 to relay group ID %ld.", group_id);
    wanted.push_back(group_topic(group_id));
  }
  for (int32_t group_id : new_relay2_group_ids) {
    ESP_LOGI("ButtonManager", "Adding relay2 to relay group ID %ld.", group_id);
    wanted.push_back(group_topic(group_id));
  }

  // Release the holds that are no longer wanted. The others are kept as they are: replacing a hold would only get
  // its cached value delivered again.
  for (auto it = ButtonManager::_relay_group_subscriptions.begin(); it != ButtonManager::_relay_group_subscriptions.end();) {
    if (std::find(wanted.begin(), wanted.end(), it->first) == wanted.end()) {
      it = ButtonManager::_relay_group_subscriptions.erase(it); // Releases the hold.
    } else {
      ++it;
    }
  }
  // STATE: a group's state is absolute, and only the newest one matters.
  for (const std::string &topic : wanted) {
    mqtt::Subscription &subscription = ButtonManager::_relay_group_subscriptions[topic];
    if (!subscription.active()) {
      subscription = mqtt::subscribe(topic, mqtt::Kind::STATE, &ButtonManager::_mqtt_relay_group_handler, NULL, PanelMetrics::HANDLER_BUTTON_MANAGER);
    }
  }
}

void ButtonManager::_nspm_configmanager_event_handler(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data) {
  ESP_LOGD("ButtonManager", "Received new config. Updating internal values.");
  ButtonManager::_handle_mqtt_relay_group_topics();

  std::shared_ptr<NSPanelConfig> config;
  if (NSPM_ConfigManager::get_config(&config) == ESP_OK) [[likely]] {
    ButtonManager::_reverse_relays = config->reverse_relays;
    ButtonManager::_button1_mode = config->button1_mode;
    ButtonManager::_button2_mode = config->button2_mode;

    bool save = false;
    if (config->button1_mode == NSPANEL_CONFIG__NSPANEL_BUTTON_MODE__THERMOSTAT_HEAT || config->button1_mode == NSPANEL_CONFIG__NSPANEL_BUTTON_MODE__THERMOSTAT_COOL) {
      if (config->button1_mode == NSPANEL_CONFIG__NSPANEL_BUTTON_MODE__THERMOSTAT_HEAT) {
        ConfigManager::relay1_thermostat_cool_mode = false;
        ConfigManager::relay1_thermostat_heat_mode = true;
        ESP_LOGI("ButtonManager", "Relay1 is set to thermostat (heating) mode.");
      } else if (config->button1_mode == NSPANEL_CONFIG__NSPANEL_BUTTON_MODE__THERMOSTAT_COOL) {
        ConfigManager::relay1_thermostat_heat_mode = false;
        ConfigManager::relay1_thermostat_cool_mode = true;
        ESP_LOGI("ButtonManager", "Relay1 is set to thermostat (cooling) mode.");
      }
      ConfigManager::relay1_lower_temperature = config->button1_lower_temperature;
      ConfigManager::relay1_upper_temperature = config->button1_upper_temperature;

      // If we are running in thermostat mode. Always set default to relay is off.
      ConfigManager::relay1_default_mode = false;
      ButtonManager::_relay1_default_mode = false;
      ButtonManager::_set_relay_state(1, false, true);
      save = true;
    } else {
      ConfigManager::relay1_thermostat_heat_mode = false;
      ConfigManager::relay1_thermostat_cool_mode = false;

      if (config->relay1_default_mode != ButtonManager::_relay1_default_mode) {
        ESP_LOGI("ButtonManager", "Relay1 default state changed. Setting new state %s -> %s.", ButtonManager::_relay1_default_mode ? "ON" : "OFF", config->relay1_default_mode ? "ON" : "OFF");
        ConfigManager::relay1_default_mode = config->relay1_default_mode;
        ButtonManager::_relay1_default_mode = config->relay1_default_mode;
        ButtonManager::_set_relay_state(1, config->relay1_default_mode, true);
        save = true;
      }
    }

    if (config->button2_mode == NSPANEL_CONFIG__NSPANEL_BUTTON_MODE__THERMOSTAT_HEAT || config->button2_mode == NSPANEL_CONFIG__NSPANEL_BUTTON_MODE__THERMOSTAT_COOL) {
      if (config->button2_mode == NSPANEL_CONFIG__NSPANEL_BUTTON_MODE__THERMOSTAT_HEAT) {
        ConfigManager::relay2_thermostat_cool_mode = false;
        ConfigManager::relay2_thermostat_heat_mode = true;
        ESP_LOGI("ButtonManager", "Relay2 is set to thermostat (heating) mode.");
      } else if (config->button2_mode == NSPANEL_CONFIG__NSPANEL_BUTTON_MODE__THERMOSTAT_COOL) {
        ConfigManager::relay2_thermostat_heat_mode = false;
        ConfigManager::relay2_thermostat_cool_mode = true;
        ESP_LOGI("ButtonManager", "Relay2 is set to thermostat (cooling) mode.");
      }
      ConfigManager::relay2_lower_temperature = config->button2_lower_temperature;
      ConfigManager::relay2_upper_temperature = config->button2_upper_temperature;

      // If we are running in thermostat mode. Always set default to relay is off.
      ConfigManager::relay2_default_mode = false;
      ButtonManager::_relay2_default_mode = false;
      ButtonManager::_set_relay_state(2, false, true);
      save = true;
    } else {
      ConfigManager::relay2_thermostat_cool_mode = false;
      ConfigManager::relay2_thermostat_heat_mode = false;

      if (config->relay2_default_mode != ButtonManager::_relay2_default_mode) {
        ESP_LOGI("ButtonManager", "Relay2 default state changed. Setting new state %s -> %s.", ButtonManager::_relay2_default_mode ? "ON" : "OFF", config->relay2_default_mode ? "ON" : "OFF");
        ConfigManager::relay2_default_mode = config->relay2_default_mode;
        ButtonManager::_relay2_default_mode = config->relay2_default_mode;
        ButtonManager::_set_relay_state(2, config->relay2_default_mode, true);
        save = true;
      }
    }

    if (config->min_button_push_time != ButtonManager::_min_button_push_time) {
      ButtonManager::_min_button_push_time = config->min_button_push_time;
      ConfigManager::min_button_push_time = ButtonManager::_min_button_push_time;
      // The buttons task reads _min_button_push_time on every release.
      save = true;
    }

    if (config->button_long_press_time != ButtonManager::_min_button_long_push_time) {
      ButtonManager::_min_button_long_push_time = config->button_long_press_time;
      ConfigManager::min_button_long_push_time = ButtonManager::_min_button_long_push_time;

#if defined(BOARD_SONOFF)
      for (void *handle : ButtonManager::_buttons) { // Null on a board without buttons
        if (handle != nullptr) {
          iot_button_set_param(static_cast<button_handle_t>(handle), BUTTON_LONG_PRESS_TIME_MS, reinterpret_cast<void *>(static_cast<uintptr_t>(ButtonManager::_clamp_ms(ButtonManager::_min_button_long_push_time))));
        }
      }
#endif
      save = true;
    }

    if (save) {
      ConfigManager::save_config(CONFIG_SAVE_BY_BUTTONS);
    } else {
      // The QEMU rig waits for either this or a finished save (rig.py CONFIG_SAVE_DONE).
      ESP_LOGD("ButtonManager", "Config handled; nothing to save.");
    }

    ButtonManager::_current_config = config;
  } else {
    ESP_LOGE("ButtonManager", "Got new config update but ButtonManager failed to read config. Cannot update internal values.");
  }
}

void ButtonManager::_temperature_sensor_failed_event(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data) {
  // Without a temperature a thermostat cannot decide anything, and a relay left on would heat or cool for good. Fail safe: off.
  if ((ConfigManager::relay1_thermostat_heat_mode || ConfigManager::relay1_thermostat_cool_mode) && _get_relay_state(1)) {
    ESP_LOGW("ButtonManager", "Temperature sensor failed. Switching off relay1, which is in thermostat mode.");
    _set_relay_state(1, false, true);
  }
  if ((ConfigManager::relay2_thermostat_heat_mode || ConfigManager::relay2_thermostat_cool_mode) && _get_relay_state(2)) {
    ESP_LOGW("ButtonManager", "Temperature sensor failed. Switching off relay2, which is in thermostat mode.");
    _set_relay_state(2, false, true);
  }
}

void ButtonManager::_new_temperature_event(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data) {
  if (event_id != statusupdatemanagerevent_t::AVERAGE_TEMP_UPDATE) [[unlikely]] {
    return;
  }
  double *new_avg_temp = ((double *)event_data);

  if (ConfigManager::relay1_thermostat_heat_mode) {
    if (*new_avg_temp >= ConfigManager::relay1_upper_temperature) {
      if (_get_relay_state(1)) {
        ESP_LOGI("ButtonManager", "Relay1 is set to heat mode and new temperature %f has gone above (>=) set threshold (%d). Stop heating.", *new_avg_temp, ConfigManager::relay1_upper_temperature);
        _set_relay_state(1, false, true); // We are in heat mode and the temperature has risen above set threshold. Stop heating.
      }
    } else if (*new_avg_temp <= ConfigManager::relay1_lower_temperature) {
      if (!_get_relay_state(1)) {
        ESP_LOGI("ButtonManager", "Relay1 is set to heat mode and new temperature %f has gone below (<=) set threshold (%d). Start heating.", *new_avg_temp, ConfigManager::relay1_lower_temperature);
        _set_relay_state(1, true, true); // We are in heat mode and the temperature has gone below set threshold. Start heating.
      }
    }
  } else if (ConfigManager::relay1_thermostat_cool_mode) {
    if (*new_avg_temp >= ConfigManager::relay1_upper_temperature) {
      if (!_get_relay_state(1)) {
        ESP_LOGI("ButtonManager", "Relay1 is set to cool mode and new temperature %f has gone above (>=) set threshold (%d). Start cooling.", *new_avg_temp, ConfigManager::relay1_upper_temperature);
        _set_relay_state(1, true, true); // We are in cool mode and the temperature has risen above set threshold. Start cooling.
      }
    } else if (*new_avg_temp <= ConfigManager::relay1_lower_temperature) {
      if (_get_relay_state(1)) {
        ESP_LOGI("ButtonManager", "Relay1 is set to cool mode and new temperature %f has gone below (<=) set threshold (%d). Stop cooling.", *new_avg_temp, ConfigManager::relay1_upper_temperature);
        _set_relay_state(1, false, true); // We are in cool mode and the temperature has gone below set threshold. Stop cooling.
      }
    }
  }

  if (ConfigManager::relay2_thermostat_heat_mode) {
    if (*new_avg_temp >= ConfigManager::relay2_upper_temperature) {
      if (_get_relay_state(2)) {
        ESP_LOGI("ButtonManager", "Relay2 is set to heat mode and new temperature %f has gone above (>=) set threshold (%d). Stop heating.", *new_avg_temp, ConfigManager::relay2_upper_temperature);
        _set_relay_state(2, false, true); // We are in heat mode and the temperature has risen above set threshold. Stop heating.
      }
    } else if (*new_avg_temp <= ConfigManager::relay2_lower_temperature) {
      if (!_get_relay_state(2)) {
        ESP_LOGI("ButtonManager", "Relay2 is set to heat mode and new temperature %f has gone below (<=) set threshold (%d). Start heating.", *new_avg_temp, ConfigManager::relay2_lower_temperature);
        _set_relay_state(2, true, true); // We are in heat mode and the temperature has gone below set threshold. Start heating.
      }
    }
  } else if (ConfigManager::relay2_thermostat_cool_mode) {
    if (*new_avg_temp >= ConfigManager::relay2_upper_temperature) {
      if (!_get_relay_state(2)) {
        ESP_LOGI("ButtonManager", "Relay2 is set to cool mode and new temperature %f has gone above (>=) set threshold (%d). Start cooling.", *new_avg_temp, ConfigManager::relay2_upper_temperature);
        _set_relay_state(2, true, true); // We are in cool mode and the temperature has risen above set threshold. Start cooling.
      }
    } else if (*new_avg_temp <= ConfigManager::relay2_lower_temperature) {
      if (_get_relay_state(2)) {
        ESP_LOGI("ButtonManager", "Relay2 is set to heat mode and new temperature %f has gone below (<=) set threshold (%d). Start heating.", *new_avg_temp, ConfigManager::relay2_lower_temperature);
        _set_relay_state(2, false, true); // We are in cool mode and the temperature has gone below set threshold. Stop cooling.
      }
    }
  }
}

void ButtonManager::_mqtt_relay_command_handler(const mqtt::Message &message, void *context) {
  if (message.payload.empty()) {
    return;
  }

  int relay = static_cast<int>(reinterpret_cast<uintptr_t>(context));
  std::string data(reinterpret_cast<const char *>(message.payload.data()), message.payload.size());

  if (relay == 1) {
    if (data.compare("0") == 0) {
      if (ButtonManager::_get_relay_state(1) == true) {
        ButtonManager::_set_relay_state(1, false, true);
      }
    } else if (data.compare("1") == 0) {
      if (ButtonManager::_get_relay_state(1) == false) {
        ButtonManager::_set_relay_state(1, true, true);
      }
    } else if (data.compare("2") == 0) {
      ButtonManager::_set_relay_state(1, !ButtonManager::_get_relay_state(1), true);
    } else {
      ESP_LOGE("ButtonManager", "Got command to set relay1 state but command data was not recognized.");
    }
  } else if (relay == 2) {
    if (data.compare("0") == 0) {
      if (ButtonManager::_get_relay_state(2) == true) {
        ButtonManager::_set_relay_state(2, false, true);
      }
    } else if (data.compare("1") == 0) {
      if (ButtonManager::_get_relay_state(2) == false) {
        ButtonManager::_set_relay_state(2, true, true);
      }
    } else if (data.compare("2") == 0) {
      ButtonManager::_set_relay_state(2, !ButtonManager::_relay2_current_state, true);
    } else {
      ESP_LOGE("ButtonManager", "Got command to set relay2 state but command data was not recognized.");
    }
  }
}

void ButtonManager::_mqtt_relay_group_handler(const mqtt::Message &message, void *context) {
  if (message.payload.empty()) {
    return;
  }

  std::string topic_string(message.topic);
  std::string data(reinterpret_cast<const char *>(message.payload.data()), message.payload.size());

  // Check if it is a relay1 bound group
  std::shared_ptr<NSPanelConfig> config = ButtonManager::_current_config;
  if (config != nullptr) [[likely]] {
    std::string relay_group_base_topic = "nspanel/mqttmanager_";
    relay_group_base_topic.append(NSPM_ConfigManager::get_manager_address());
    relay_group_base_topic.append("/relay_groups/");
    std::string relay_group_topic;

    for (int i = 0; i < config->n_relay1_relay_group; i++) {
      relay_group_topic = relay_group_base_topic;
      relay_group_topic.append(std::to_string(config->relay1_relay_group[i]));
      relay_group_topic.append("/state");

      if (topic_string.compare(relay_group_topic) == 0) {
        if (data.compare("0") == 0) {
          if (ButtonManager::_get_relay_state(1)) { // Relay 1 is on, turn off.
            ESP_LOGD("ButtonManager", "Received update from relay group %ld, new state OFF.", config->relay1_relay_group[i]);
            if (ButtonManager::_get_relay_state(1) == true) {
              ButtonManager::_set_relay_state(1, false, true);
            }
          }
        } else if (data.compare("1") == 0) {
          if (!ButtonManager::_get_relay_state(1)) { // Relay 1 is off, turn off.
            ESP_LOGD("ButtonManager", "Received update from relay group %ld, new state ON.", config->relay1_relay_group[i]);
            if (ButtonManager::_get_relay_state(1) == false) {
              ButtonManager::_set_relay_state(1, true, true);
            }
          }
        } else {
          ESP_LOGE("ButtonManager", "Found matching relay group topic but failed to determine state.");
        }
      }
      break;
    }

    // Check if it is a relay2 bound group
    for (int i = 0; i < config->n_relay2_relay_group; i++) {
      relay_group_topic = relay_group_base_topic;
      relay_group_topic.append(std::to_string(config->relay2_relay_group[i]));
      relay_group_topic.append("/state");

      if (topic_string.compare(relay_group_topic) == 0) {
        if (data.compare("0") == 0) {
          if (ButtonManager::_get_relay_state(2)) { // Relay 2 is on, turn off.
            ESP_LOGD("ButtonManager", "Received update from relay group %ld, new state OFF.", config->relay2_relay_group[i]);
            if (ButtonManager::_get_relay_state(2) == true) {
              ButtonManager::_set_relay_state(2, false, true);
            }
          }
        } else if (data.compare("1") == 0) {
          if (!ButtonManager::_get_relay_state(2)) { // Relay 2 is off, turn off.
            ESP_LOGD("ButtonManager", "Received update from relay group %ld, new state ON.", config->relay2_relay_group[i]);
            if (ButtonManager::_get_relay_state(2) == false) {
              ButtonManager::_set_relay_state(2, true, true);
            }
          }
        } else {
          ESP_LOGE("ButtonManager", "Found matching relay group topic but failed to determine state.");
        }
      }
      break;
    }
  } else {
    ESP_LOGW("ButtonManager", "No config currently loaded/set. Unable to determine if received message was from a relay group. Will not change any relay state.");
  }
}

void ButtonManager::_mqtt_connection_listener(bool connected) {
  if (!connected) {
    return;
  }
  // Runs on the MQTT client task. MqttManager re-subscribes the relay and relay group topics after a reconnect.
  // Publish current state to relay state topics. These stay publish(): this is the MQTT client task, which
  // already holds esp-mqtt's lock, so there is nothing to be held up and nothing for the sender task to add.
  bool state = ButtonManager::_get_relay_state(1);
  MqttManager::publish(ButtonManager::_relay1_state_topic, state ? "1" : "0", strlen(state ? "1" : "0"), true);

  state = ButtonManager::_get_relay_state(2);
  MqttManager::publish(ButtonManager::_relay2_state_topic, state ? "1" : "0", strlen(state ? "1" : "0"), true);
}

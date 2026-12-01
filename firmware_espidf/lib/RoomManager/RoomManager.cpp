#include "RoomManager.hpp"
#include <ConfigManager.hpp>
#include <PsramProtobuf.hpp>
#include <MqttManager.hpp>
#include <PanelMetrics.hpp>
#include <NSPM_ConfigManager.hpp>
#include <NSPM_ConfigManager_event.hpp>
#include <RoomManager_event.hpp>
#include <UpdateManager_event.hpp>
#include <WiFiManager.hpp>
#include <esp_event.h>
#include <esp_log.h>
#include <algorithm>
#include <set>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <protobuf_nspanel_entity.pb-c.h>
#include <vector>

ESP_EVENT_DEFINE_BASE(ROOMMANAGER_EVENT);

void RoomManager::init() {
  ESP_LOGI("RoomManager", "Initializing RoomManager.");
  esp_log_level_set("RoomManager", ConfigManager::log_level);
  RoomManager::_home_page_mutex = xSemaphoreCreateMutex();
  RoomManager::_entities_page_mutex = xSemaphoreCreateMutex();
  RoomManager::_load_all_rooms_task_handle = NULL;

  // Initialize local event loop
  RoomManager::_local_event_loop_args = {
      .queue_size = 128,
      .task_name = "roommanager_event_loop",
      .task_priority = 4,
      .task_stack_size = 8192,
      .task_core_id = 1};
  esp_event_loop_create(&RoomManager::_local_event_loop_args, &RoomManager::_local_event_loop);

  // The MQTT topics are held, with their callbacks, from CONFIG_LOADED on.
  esp_event_handler_register(NSPM_CONFIGMANAGER_EVENT, nspm_configmanager_event::CONFIG_LOADED, &RoomManager::_event_handler, NULL);
}

esp_err_t RoomManager::get_home_page_status(std::shared_ptr<NSPanelRoomStatus> *status) {
  if (xSemaphoreTake(RoomManager::_home_page_mutex, pdMS_TO_TICKS(250)) == pdPASS) {
    if (RoomManager::_home_page == nullptr) [[unlikely]] {
      xSemaphoreGive(RoomManager::_home_page_mutex);
      ESP_LOGE("RoomManager", "Failed to get home page status, is NULL.");
      return ESP_ERR_NOT_FINISHED;
    }

    *status = RoomManager::_home_page;
    xSemaphoreGive(RoomManager::_home_page_mutex);
    return ESP_OK;
  } else {
    ESP_LOGE("RoomManager", "Failed to get _home_page_mutex while trying to get NSPanelRoomStatus!");
  }
  return ESP_ERR_NOT_FINISHED;
}

esp_err_t RoomManager::get_home_page_status_all_rooms(std::shared_ptr<NSPanelRoomStatus> *status) {
  if (xSemaphoreTake(RoomManager::_home_page_mutex, pdMS_TO_TICKS(250)) == pdPASS) {
    if (RoomManager::_home_page_all_rooms == nullptr) [[unlikely]] {
      xSemaphoreGive(RoomManager::_home_page_mutex);
      ESP_LOGE("RoomManager", "Failed to get home page status (all rooms), is NULL.");
      return ESP_ERR_NOT_FINISHED;
    }

    *status = RoomManager::_home_page_all_rooms;
    xSemaphoreGive(RoomManager::_home_page_mutex);
    return ESP_OK;
  } else {
    ESP_LOGE("RoomManager", "Failed to get _home_page_mutex while trying to get NSPanelRoomStatus for all rooms!");
  }
  return ESP_ERR_NOT_FINISHED;
}

esp_err_t RoomManager::get_home_page_status_mutable(std::shared_ptr<NSPanelRoomStatus> *status) {
  if (xSemaphoreTake(RoomManager::_home_page_mutex, pdMS_TO_TICKS(250)) == pdPASS) {
    if (RoomManager::_home_page == nullptr) [[unlikely]] {
      xSemaphoreGive(RoomManager::_home_page_mutex);
      return ESP_ERR_NOT_FINISHED;
    }

    size_t status_pack_size = nspanel_room_status__get_packed_size(RoomManager::_home_page.get());
    std::vector<uint8_t> buffer(status_pack_size);
    nspanel_room_status__pack(RoomManager::_home_page.get(), buffer.data());
    NSPanelRoomStatus *temp_status;

    temp_status = nspanel_room_status__unpack(psram_protobuf_allocator(), status_pack_size, buffer.data());
    if (temp_status != NULL) [[likely]] {
      xSemaphoreGive(RoomManager::_home_page_mutex);
      (*status) = std::shared_ptr<NSPanelRoomStatus>(temp_status, &RoomManager::_nspanel_room_status_shared_ptr_deleter);
      return ESP_OK;
    } else {
      xSemaphoreGive(RoomManager::_home_page_mutex);
      return ESP_ERR_NOT_FINISHED;
    }
  } else {
    ESP_LOGE("RoomManager", "Failed to get _home_page_mutex while trying to get NSPanelRoomStatus!");
  }
  return ESP_ERR_NOT_FINISHED;
}

esp_err_t RoomManager::get_home_page_status_mutable_all_rooms(std::shared_ptr<NSPanelRoomStatus> *status) {
  if (xSemaphoreTake(RoomManager::_home_page_mutex, pdMS_TO_TICKS(250)) == pdPASS) {
    if (RoomManager::_home_page_all_rooms == nullptr) [[unlikely]] {
      xSemaphoreGive(RoomManager::_home_page_mutex);
      return ESP_ERR_NOT_FINISHED;
    }

    size_t status_pack_size = nspanel_room_status__get_packed_size(RoomManager::_home_page_all_rooms.get());
    std::vector<uint8_t> buffer(status_pack_size);
    nspanel_room_status__pack(RoomManager::_home_page_all_rooms.get(), buffer.data());
    NSPanelRoomStatus *temp_status;

    temp_status = nspanel_room_status__unpack(psram_protobuf_allocator(), status_pack_size, buffer.data());
    if (temp_status != NULL) [[likely]] {
      xSemaphoreGive(RoomManager::_home_page_mutex);
      (*status) = std::shared_ptr<NSPanelRoomStatus>(temp_status, &RoomManager::_nspanel_room_status_shared_ptr_deleter);
      return ESP_OK;
    } else {
      xSemaphoreGive(RoomManager::_home_page_mutex);
      return ESP_ERR_NOT_FINISHED;
    }
  } else {
    ESP_LOGE("RoomManager", "Failed to get _home_page_mutex while trying to get NSPanelRoomStatus for all rooms!");
  }
  return ESP_ERR_NOT_FINISHED;
}

esp_err_t RoomManager::go_to_room_id(uint32_t room_id) {
  ESP_LOGD("RoomManager", "Request to navigate to room page ID %lu", room_id);
  // LvglUi's task, the default loop (the default room moving) and the page-transition task (the screensaver) all come
  // here: without this the room id could end up Y while X's topics are held. No events are posted and nothing calls
  // into LVGL while it is held.
  std::unique_lock<std::mutex> navigation(RoomManager::_navigation_mutex);

  std::shared_ptr<NSPanelConfig> config;
  if (NSPM_ConfigManager::get_config(&config) == ESP_OK) {
    if (config->n_room_infos <= 0) [[unlikely]] {
      ESP_LOGE("RoomManager", "Tried going to room %lu but no rooms exist in current config.", room_id);
      return ESP_ERR_NOT_FINISHED;
    }

    bool valid_room = false;
    for (int i = 0; i < config->n_room_infos; i++) {
      if (config->room_infos[i]->room_id == room_id) {
        valid_room = true;
        break;
      }
    }

    if (!valid_room) [[unlikely]] {
      ESP_LOGW("RoomManager", "Requested to go to room id %lu but not such ID was found in config. Will go to default room instead.", room_id);
      room_id = config->default_room;
    }

    std::string new_mqtt_room_topic = "nspanel/mqttmanager_";
    new_mqtt_room_topic.append(NSPM_ConfigManager::get_manager_address());
    new_mqtt_room_topic.append("/room/");
    new_mqtt_room_topic.append(std::to_string(room_id));
    new_mqtt_room_topic.append("/state");
    // Set the room before holding its topic: the callback drops states for any other room. Holding
    // the current room's topic again delivers its cached state, so HOME_PAGE_UPDATED follows either way.
    const bool moved = RoomManager::_current_room_id.exchange(room_id) != room_id;
    if (moved) {
      RoomManager::_enter_room(room_id); // After the id above: the layout and tile callbacks drop other rooms'
    }
    ESP_LOGD("RoomManager", "Holding room topic %s.", new_mqtt_room_topic.c_str());
    RoomManager::_hold(&RoomManager::_current_home_page_status_topic, &RoomManager::_home_page_subscription, new_mqtt_room_topic,
                       &RoomManager::_handle_room_state, room_id, false);
    // Then its layout, whose tiles' state topics are held when it arrives (_handle_room_layout).
    std::string layout_topic = "nspanel/mqttmanager_" + NSPM_ConfigManager::get_manager_address() + "/room/" + std::to_string(room_id) + "/layout";
    RoomManager::_hold(&RoomManager::_current_layout_topic, &RoomManager::_layout_subscription, layout_topic,
                       &RoomManager::_handle_room_layout, room_id, false);
    navigation.unlock();
    if (moved) {
      RoomManager::_post_event(roommanager_event_t::ROOM_LAYOUT_UPDATED, 0); // The layout is gone: pages redraw without it
    }
    return ESP_OK;
  }
  return ESP_ERR_NOT_FINISHED;
}

esp_err_t RoomManager::go_to_previous_room() {
  std::shared_ptr<NSPanelConfig> config;
  if (NSPM_ConfigManager::get_config(&config) == ESP_OK) {
    if (config->n_room_infos <= 0) [[unlikely]] {
      ESP_LOGE("RoomManager", "Tried going to another room but no rooms exist in current config.");
      return ESP_ERR_NOT_FINISHED;
    }

    int32_t current_room_index = -1;
    for (int i = 0; i < config->n_room_infos; i++) {
      if (config->room_infos[i]->room_id == RoomManager::_current_room_id) {
        current_room_index = i;
        break;
      }
    }

    if (current_room_index < 0) [[unlikely]] {
      ESP_LOGW("RoomManager", "Did not find currently selected room in room IDs. Will go to default room.");
      return RoomManager::go_to_room_id(config->default_room);
    } else [[likely]] {
      if (current_room_index == 0) {
        // We are at first room in list, wrap around to end of list.
        return RoomManager::go_to_room_id(config->room_infos[config->n_room_infos - 1]->room_id);
      } else [[likely]] {
        return RoomManager::go_to_room_id(config->room_infos[--current_room_index]->room_id);
      }
    }
  } else {
    ESP_LOGE("RoomManager", "Failed to get config while trying to go to previous room.");
  }
  return ESP_ERR_NOT_FINISHED;
}

esp_err_t RoomManager::go_to_next_room() {
  std::shared_ptr<NSPanelConfig> config;
  if (NSPM_ConfigManager::get_config(&config) == ESP_OK) {
    if (config->n_room_infos <= 0) [[unlikely]] {
      ESP_LOGE("RoomManager", "Tried going to another room but no rooms exist in current config.");
      return ESP_ERR_NOT_FINISHED;
    }

    int32_t current_room_index = -1;
    for (int i = 0; i < config->n_room_infos; i++) {
      if (config->room_infos[i]->room_id == RoomManager::_current_room_id) {
        current_room_index = i;
        break;
      }
    }

    if (current_room_index < 0) [[unlikely]] {
      ESP_LOGW("RoomManager", "Did not find currently selected room in room IDs. Will go to default room.");
      return RoomManager::go_to_room_id(config->default_room);
    } else [[likely]] {
      if (current_room_index != config->n_room_infos - 1) [[likely]] {
        return RoomManager::go_to_room_id(config->room_infos[++current_room_index]->room_id);
      } else {
        // We have reached end of list of rooms, wrap around to first room.
        return RoomManager::go_to_room_id(config->room_infos[0]->room_id);
      }
    }
  } else {
    ESP_LOGE("RoomManager", "Failed to get config while trying to go to next room.");
  }
  return ESP_ERR_NOT_FINISHED;
}

esp_err_t RoomManager::go_to_default_room() {
  std::shared_ptr<NSPanelConfig> config;
  if (NSPM_ConfigManager::get_config(&config) == ESP_OK) {
    return RoomManager::go_to_room_id(config->default_room);
  } else {
    ESP_LOGE("RoomManager", "Failed to get config while trying to go to next room.");
  }
  return ESP_ERR_NOT_FINISHED;
}

uint32_t RoomManager::get_current_room_id() {
  return RoomManager::_current_room_id;
}

esp_err_t RoomManager::replace_home_page_status(std::shared_ptr<NSPanelRoomStatus> status) {
  if (xSemaphoreTake(RoomManager::_home_page_mutex, pdMS_TO_TICKS(250)) == pdPASS) {
    RoomManager::_home_page = status;
    xSemaphoreGive(RoomManager::_home_page_mutex);

    esp_event_post(ROOMMANAGER_EVENT, roommanager_event_t::HOME_PAGE_UPDATED, NULL, 0, pdMS_TO_TICKS(250));
    return ESP_OK;
  }
  return ESP_ERR_NOT_FINISHED;
}

esp_err_t RoomManager::replace_home_page_status_all_rooms(std::shared_ptr<NSPanelRoomStatus> status) {
  if (xSemaphoreTake(RoomManager::_home_page_mutex, pdMS_TO_TICKS(250)) == pdPASS) {
    RoomManager::_home_page_all_rooms = status;
    xSemaphoreGive(RoomManager::_home_page_mutex);

    esp_event_post(ROOMMANAGER_EVENT, roommanager_event_t::HOME_PAGE_UPDATED, NULL, 0, pdMS_TO_TICKS(250));
    return ESP_OK;
  }
  return ESP_ERR_NOT_FINISHED;
}

esp_err_t RoomManager::get_current_room_entities_page_status(std::shared_ptr<NSPanelRoomEntitiesPage> *status) {
  if (xSemaphoreTake(RoomManager::_entities_page_mutex, pdMS_TO_TICKS(500)) == pdPASS) {
    if (RoomManager::_entities_page == nullptr) [[unlikely]] {
      xSemaphoreGive(RoomManager::_entities_page_mutex);
      ESP_LOGE("RoomManager", "Failed to get current room entities page. Current page is NULL.");
      return ESP_ERR_NOT_FINISHED;
    }

    *status = RoomManager::_entities_page;
    xSemaphoreGive(RoomManager::_entities_page_mutex);
    return ESP_OK;
  }
  ESP_LOGE("RoomManager", "Failed to get current room entities page mutex.");

  TaskHandle_t holder_task = xSemaphoreGetMutexHolder(RoomManager::_entities_page_mutex);
  if (holder_task != NULL) {
    ESP_LOGE("RoomManager", "Holding task Name: %s", pcTaskGetName(holder_task));
  }
  return ESP_ERR_NOT_FINISHED;
}

esp_err_t RoomManager::go_to_entities_page_id(uint32_t page_id) {
  std::shared_ptr<NSPanelConfig> config;
  if (NSPM_ConfigManager::get_config(&config) == ESP_OK) {
    bool valid_page_id = false;
    for (int i = 0; i < config->n_room_infos && !valid_page_id; i++) {
      for (int j = 0; j < config->room_infos[i]->n_entity_page_ids && !valid_page_id; j++) {
        if (config->room_infos[i]->entity_page_ids[j] == page_id) {
          valid_page_id = true;
        }
      }
      for (int j = 0; j < config->room_infos[i]->n_scene_page_ids && !valid_page_id; j++) {
        if (config->room_infos[i]->scene_page_ids[j] == page_id) {
          valid_page_id = true;
        }
      }
    }
    for (int i = 0; i < config->n_global_scene_entity_page_ids && !valid_page_id; i++) {
      if (config->global_scene_entity_page_ids[i] == page_id) {
        valid_page_id = true;
      }
    }

    if (!valid_page_id) [[unlikely]] {
      ESP_LOGW("RoomManager", "Requested to go to entities page id %lu but not such ID was found in config. Will abort.", page_id);
      return ESP_ERR_NOT_FINISHED;
    }

    std::string new_mqtt_entities_page_status_topic = "nspanel/mqttmanager_";
    new_mqtt_entities_page_status_topic.append(NSPM_ConfigManager::get_manager_address());
    new_mqtt_entities_page_status_topic.append("/entity_pages/");
    new_mqtt_entities_page_status_topic.append(std::to_string(page_id));
    new_mqtt_entities_page_status_topic.append("/state");
    // Set the page before holding its topic: the callback drops states for any other page. Holding
    // the current page's topic again delivers its cached state (or, if none has arrived yet, the
    // broker's when it does), so ROOM_ENTITIES_PAGE_UPDATED follows either way.
    ESP_LOGD("RoomManager", "Request to navigate to entities page ID %lu", page_id);
    RoomManager::_current_entities_page_id = page_id;
    RoomManager::_hold(&RoomManager::_current_entities_page_status_topic, &RoomManager::_entities_page_subscription, new_mqtt_entities_page_status_topic,
                       &RoomManager::_handle_entities_page_state, page_id, false);
    return ESP_OK;
  }
  return ESP_ERR_NOT_FINISHED;
}

esp_err_t RoomManager::go_to_first_entities_page() {
  std::shared_ptr<NSPanelConfig> config;
  if (NSPM_ConfigManager::get_config(&config) == ESP_OK) [[likely]] {
    for (int i = 0; i < config->n_room_infos; i++) {
      if (config->room_infos[i]->room_id == RoomManager::_current_room_id) {
        if (config->room_infos[i]->n_entity_page_ids > 0) [[likely]] {
          return RoomManager::go_to_entities_page_id(config->room_infos[i]->entity_page_ids[0]);
          break;
        } else {
          ESP_LOGE("RoomManager", "Requested to go to first entity page in room but room has not entity pages. Will abort.");
          return ESP_ERR_NOT_FINISHED;
        }
      }
    }
    ESP_LOGE("RoomManager", "Failed to find currently selected room while trying to go to first entities page.");
  } else {
    ESP_LOGE("RoomManager", "Failed to get config while trying to go to first entities page for room.");
  }
  return ESP_ERR_NOT_FINISHED;
}

esp_err_t RoomManager::go_to_previous_entities_page() {
  std::shared_ptr<NSPanelConfig> config;
  if (NSPM_ConfigManager::get_config(&config) == ESP_OK) {
    bool select_next_entity_page = false;
    for (size_t i = config->n_room_infos; i-- > 0;) {
      for (size_t j = config->room_infos[i]->n_entity_page_ids; j-- > 0;) {
        if (config->room_infos[i]->entity_page_ids[j] == RoomManager::_current_entities_page_id) {
          select_next_entity_page = true;
        } else if (select_next_entity_page) {
          // We need to go to another room for this page, switch.
          if (config->room_infos[i]->room_id != RoomManager::_current_room_id) {
            RoomManager::go_to_room_id(config->room_infos[i]->room_id); //
          }
          return RoomManager::go_to_entities_page_id(config->room_infos[i]->entity_page_ids[j]);
        }
      }
    }

    if (select_next_entity_page) {
      // Did not find any entity page after currently selected, try from beginning ie. "wrap" around
      for (size_t i = config->n_room_infos; i-- > 0;) {
        for (size_t j = config->room_infos[i]->n_entity_page_ids; j-- > 0;) {
          // We need to go to another room for this page, switch.
          if (config->room_infos[i]->room_id != RoomManager::_current_room_id) {
            RoomManager::go_to_room_id(config->room_infos[i]->room_id); //
          }
          return RoomManager::go_to_entities_page_id(config->room_infos[i]->entity_page_ids[j]);
        }
      }
    } else {
      ESP_LOGE("RoomManager", "Did not find currently selected page within config. Aborting.");
    }
  } else {
    ESP_LOGE("RoomManager", "Failed to get config while trying to go to previous entities page.");
  }

  return ESP_ERR_NOT_FINISHED;
}

esp_err_t RoomManager::go_to_next_entities_page() {
  std::shared_ptr<NSPanelConfig> config;
  if (NSPM_ConfigManager::get_config(&config) == ESP_OK) {
    bool select_next_entity_page = false;
    for (int i = 0; i < config->n_room_infos; i++) {
      for (int j = 0; j < config->room_infos[i]->n_entity_page_ids; j++) {
        if (config->room_infos[i]->entity_page_ids[j] == RoomManager::_current_entities_page_id) {
          select_next_entity_page = true;
        } else if (select_next_entity_page) {
          // We need to go to another room for this page, switch.
          if (config->room_infos[i]->room_id != RoomManager::_current_room_id) {
            RoomManager::go_to_room_id(config->room_infos[i]->room_id); //
          }
          return RoomManager::go_to_entities_page_id(config->room_infos[i]->entity_page_ids[j]);
        }
      }
    }

    if (select_next_entity_page) {
      // Did not find any entity page after currently selected, try from beginning ie. "wrap" around
      for (int i = 0; i < config->n_room_infos; i++) {
        for (int j = 0; j < config->room_infos[i]->n_entity_page_ids; j++) {
          // We need to go to another room for this page, switch.
          if (config->room_infos[i]->room_id != RoomManager::_current_room_id) {
            RoomManager::go_to_room_id(config->room_infos[i]->room_id); //
          }
          return RoomManager::go_to_entities_page_id(config->room_infos[i]->entity_page_ids[j]);
        }
      }
    } else {
      ESP_LOGE("RoomManager", "Did not find currently selected page within config. Aborting.");
    }
  } else {
    ESP_LOGE("RoomManager", "Failed to get config while trying to go to next entities page.");
  }

  return ESP_ERR_NOT_FINISHED;
}

esp_err_t RoomManager::go_to_first_scenes_page() {
  std::shared_ptr<NSPanelConfig> config;
  if (NSPM_ConfigManager::get_config(&config) == ESP_OK) [[likely]] {
    for (int i = 0; i < config->n_room_infos; i++) {
      if (config->room_infos[i]->room_id == RoomManager::_current_room_id) {
        if (config->room_infos[i]->n_scene_page_ids > 0) [[likely]] {
          return RoomManager::go_to_entities_page_id(config->room_infos[i]->scene_page_ids[0]);
          break;
        } else {
          ESP_LOGE("RoomManager", "Requested to go to first entity page in room but room has not entity pages. Will abort.");
          return ESP_ERR_NOT_FINISHED;
        }
      }
    }
    ESP_LOGE("RoomManager", "Failed to find currently selected room while trying to go to first entities page.");
  } else {
    ESP_LOGE("RoomManager", "Failed to get config while trying to go to first entities page for room.");
  }
  return ESP_ERR_NOT_FINISHED;
}

esp_err_t RoomManager::go_to_previous_scenes_page() {
  std::shared_ptr<NSPanelConfig> config;
  if (NSPM_ConfigManager::get_config(&config) == ESP_OK) {
    bool select_next_entity_page = false;
    for (size_t i = config->n_room_infos; i-- > 0;) {
      for (size_t j = config->room_infos[i]->n_scene_page_ids; j-- > 0;) {
        if (config->room_infos[i]->scene_page_ids[j] == RoomManager::_current_entities_page_id) {
          select_next_entity_page = true;
        } else if (select_next_entity_page) {
          // We need to go to another room for this page, switch.
          if (config->room_infos[i]->room_id != RoomManager::_current_room_id) {
            RoomManager::go_to_room_id(config->room_infos[i]->room_id); //
          }
          return RoomManager::go_to_entities_page_id(config->room_infos[i]->scene_page_ids[j]);
        }
      }
    }

    if (select_next_entity_page) {
      // Did not find any entity page after currently selected, try from beginning ie. "wrap" around
      for (size_t i = config->n_room_infos; i-- > 0;) {
        for (size_t j = config->room_infos[i]->n_scene_page_ids; j-- > 0;) {
          // We need to go to another room for this page, switch.
          if (config->room_infos[i]->room_id != RoomManager::_current_room_id) {
            RoomManager::go_to_room_id(config->room_infos[i]->room_id); //
          }
          return RoomManager::go_to_entities_page_id(config->room_infos[i]->scene_page_ids[j]);
        }
      }
    } else {
      ESP_LOGE("RoomManager", "Did not find currently selected page within config. Aborting.");
    }
  } else {
    ESP_LOGE("RoomManager", "Failed to get config while trying to go to previous entities page.");
  }

  return ESP_ERR_NOT_FINISHED;
}

esp_err_t RoomManager::go_to_next_scenes_page() {
  std::shared_ptr<NSPanelConfig> config;
  if (NSPM_ConfigManager::get_config(&config) == ESP_OK) {
    bool select_next_entity_page = false;
    for (int i = 0; i < config->n_room_infos; i++) {
      for (int j = 0; j < config->room_infos[i]->n_scene_page_ids; j++) {
        if (config->room_infos[i]->scene_page_ids[j] == RoomManager::_current_entities_page_id) {
          select_next_entity_page = true;
        } else if (select_next_entity_page) {
          // We need to go to another room for this page, switch.
          if (config->room_infos[i]->room_id != RoomManager::_current_room_id) {
            RoomManager::go_to_room_id(config->room_infos[i]->room_id); //
          }
          return RoomManager::go_to_entities_page_id(config->room_infos[i]->scene_page_ids[j]);
        }
      }
    }

    if (select_next_entity_page) {
      // Did not find any entity page after currently selected, try from beginning ie. "wrap" around
      for (int i = 0; i < config->n_room_infos; i++) {
        for (int j = 0; j < config->room_infos[i]->n_scene_page_ids; j++) {
          // We need to go to another room for this page, switch.
          if (config->room_infos[i]->room_id != RoomManager::_current_room_id) {
            RoomManager::go_to_room_id(config->room_infos[i]->room_id); //
          }
          return RoomManager::go_to_entities_page_id(config->room_infos[i]->scene_page_ids[j]);
        }
      }
    } else {
      ESP_LOGE("RoomManager", "Did not find currently selected page within config. Aborting.");
    }
  } else {
    ESP_LOGE("RoomManager", "Failed to get config while trying to go to next entities page.");
  }

  return ESP_ERR_NOT_FINISHED;
}

esp_err_t RoomManager::go_to_first_global_scenes_page() {
  std::shared_ptr<NSPanelConfig> config;
  if (NSPM_ConfigManager::get_config(&config) == ESP_OK) [[likely]] {
    if (config->n_global_scene_entity_page_ids > 0) {
      return RoomManager::go_to_entities_page_id(config->global_scene_entity_page_ids[0]);
    } else {
      ESP_LOGE("RoomManager", "Failed to navigate to first global scenes page, no global scenes pages loaded.");
    }
  } else {
    ESP_LOGE("RoomManager", "Failed to get config while trying to go to first entities page for room.");
  }
  return ESP_ERR_NOT_FINISHED;
}

esp_err_t RoomManager::go_to_previous_global_scenes_page() {
  std::shared_ptr<NSPanelConfig> config;
  if (NSPM_ConfigManager::get_config(&config) == ESP_OK) {
    bool select_next_entity_page = false;
    for (size_t i = config->n_global_scene_entity_page_ids; i-- > 0;) {
      if (config->global_scene_entity_page_ids[i] == RoomManager::_current_entities_page_id) {
        select_next_entity_page = true;
      } else if (select_next_entity_page) {
        return RoomManager::go_to_entities_page_id(config->global_scene_entity_page_ids[i]);
      }
    }

    if (select_next_entity_page) {
      // Did not find any entity page after currently selected, try from end ie. "wrap" around
      if (config->n_global_scene_entity_page_ids > 0) {
        return RoomManager::go_to_entities_page_id(config->global_scene_entity_page_ids[config->n_global_scene_entity_page_ids - 1]);
      } else {
        ESP_LOGE("RoomManager", "No global entity pages loaded. Aborting.");
      }
    } else {
      ESP_LOGE("RoomManager", "Did not find currently selected page within config. Aborting.");
    }
  } else {
    ESP_LOGE("RoomManager", "Failed to get config while trying to go to previous entities page.");
  }

  return ESP_ERR_NOT_FINISHED;
}

esp_err_t RoomManager::go_to_next_global_scenes_page() {
  std::shared_ptr<NSPanelConfig> config;
  if (NSPM_ConfigManager::get_config(&config) == ESP_OK) {
    bool select_next_entity_page = false;
    for (int i = 0; i < config->n_global_scene_entity_page_ids; i++) {
      if (config->global_scene_entity_page_ids[i] == RoomManager::_current_entities_page_id) {
        select_next_entity_page = true;
      } else if (select_next_entity_page) {
        return RoomManager::go_to_entities_page_id(config->global_scene_entity_page_ids[i]);
      }
    }

    ESP_LOGD("RoomManager", "Num loaded global scenes: %zu", config->n_global_scene_entity_page_ids);

    if (select_next_entity_page) {
      // Did not find any entity page after currently selected, try from beginning ie. "wrap" around
      if (config->n_global_scene_entity_page_ids > 0) {
        return RoomManager::go_to_entities_page_id(config->global_scene_entity_page_ids[0]);
      } else {
        ESP_LOGE("RoomManager", "No global entity pages loaded. Aborting.");
      }
    } else {
      ESP_LOGE("RoomManager", "Did not find currently selected page within config. Aborting.");
    }
  } else {
    ESP_LOGE("RoomManager", "Failed to get config while trying to go to next entities page.");
  }

  return ESP_ERR_NOT_FINISHED;
}

std::shared_ptr<const RoomLayout> RoomManager::get_layout() {
  std::lock_guard<std::mutex> lock(RoomManager::_tiles_mutex);
  return RoomManager::_layout;
}

void RoomManager::get_tile_page(int page, std::shared_ptr<const RoomLayout> *layout, std::vector<RoomTileState> *states) {
  std::lock_guard<std::mutex> lock(RoomManager::_tiles_mutex);
  *layout = RoomManager::_layout;
  states->clear();
  if (RoomManager::_layout == nullptr || page < 0) {
    return;
  }
  const size_t density = RoomManager::_layout->tiles_per_page();
  const size_t first = std::min(RoomManager::_tile_states.size(), (size_t)page * density);
  const size_t last = std::min(RoomManager::_tile_states.size(), first + density);
  states->assign(RoomManager::_tile_states.begin() + first, RoomManager::_tile_states.begin() + last);
}

void RoomManager::get_row_states(std::shared_ptr<const RoomLayout> *layout, std::vector<RoomTileState> *states) {
  std::lock_guard<std::mutex> lock(RoomManager::_tiles_mutex);
  *layout = RoomManager::_layout;
  states->clear();
  if (RoomManager::_layout == nullptr) {
    return;
  }
  const std::vector<RoomTile> &tiles = RoomManager::_layout->tiles;
  states->resize(tiles.size());
  bool have_thermostat = false;
  for (size_t i = 0; i < tiles.size() && i < RoomManager::_tile_states.size(); i++) {
    const RoomTileKind kind = tiles[i].kind;
    if (kind == RoomTileKind::THERMOSTAT) {
      if (have_thermostat) {
        continue;
      }
      have_thermostat = true;
    } else if (kind != RoomTileKind::MEDIA_PLAYER && kind != RoomTileKind::COVER) {
      continue;
    }
    (*states)[i] = RoomManager::_tile_states[i];
  }
}

bool RoomManager::get_tile_state(size_t index, RoomTileState *state) {
  std::lock_guard<std::mutex> lock(RoomManager::_tiles_mutex);
  if (index >= RoomManager::_tile_states.size()) {
    return false;
  }
  *state = RoomManager::_tile_states[index];
  return true;
}

bool RoomManager::get_tile_state(const std::shared_ptr<const RoomLayout> &layout, size_t index, RoomTileKind kind, RoomTileState *state) {
  std::lock_guard<std::mutex> lock(RoomManager::_tiles_mutex);
  if (layout == nullptr || RoomManager::_layout != layout || index >= layout->tiles.size() || layout->tiles[index].kind != kind ||
      index >= RoomManager::_tile_states.size()) {
    return false;
  }
  *state = RoomManager::_tile_states[index];
  return true;
}

void RoomManager::set_visible_tiles(int first, int count) {
  RoomManager::_visible_first = first;
  RoomManager::_visible_count = count;
}

void RoomManager::_post_event(roommanager_event_t event, int32_t index) {
  // 100 ms at most: this runs on mqtt_dispatch, which must not wait on a full queue for long. A tile update
  // lost here is replaced by the next one; the layout and the room's own events are posted the same way.
  if (esp_event_post_to(RoomManager::_local_event_loop, ROOMMANAGER_EVENT, event, event == roommanager_event_t::ROOM_TILE_UPDATED ? &index : NULL,
                        event == roommanager_event_t::ROOM_TILE_UPDATED ? sizeof(index) : 0, pdMS_TO_TICKS(100)) != ESP_OK) {
    // Not replaced by a later one if it was the last: the pages are told to look at everything again on the next event or minute.
    if (!RoomManager::_events_dropped.exchange(true)) {
      ESP_LOGW("RoomManager", "Failed to post event %d (room layout or tile state); the pages will resync.", (int)event);
    }
  }
}

esp_err_t RoomManager::register_handler(int32_t event_id, esp_event_handler_t event_handler, void *event_handler_arg) {
  if (RoomManager::_local_event_loop != NULL) {
    return esp_event_handler_register_with(RoomManager::_local_event_loop, ROOMMANAGER_EVENT, event_id, event_handler, event_handler_arg);
  } else {
    return ESP_ERR_NOT_FINISHED;
  }
}

esp_err_t RoomManager::unregister_handler(int32_t event_id, esp_event_handler_t event_handler) {
  if (RoomManager::_local_event_loop != NULL) {
    return esp_event_handler_unregister_with(RoomManager::_local_event_loop, ROOMMANAGER_EVENT, event_id, event_handler);
  } else {
    return ESP_ERR_NOT_FINISHED;
  }
}

void RoomManager::_handle_room_state(const mqtt::Message &message, void *context) {
  uint32_t room_id = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(context));
  if (message.payload.empty() || room_id != RoomManager::_current_room_id) {
    return; // A cleared retained state, or a room no longer shown.
  }
  NSPanelRoomStatus *room_status = nspanel_room_status__unpack(psram_protobuf_allocator(), message.payload.size(), message.payload.data());
  if (room_status == NULL) {
    ESP_LOGE("RoomManager", "Got new status for home page but failed to unpack it.");
    return;
  }
  RoomManager::_note_room_name(room_id, room_status->name, true);
  if (xSemaphoreTake(RoomManager::_home_page_mutex, pdMS_TO_TICKS(250)) == pdPASS) {
    ESP_LOGD("RoomManager", "Received new home page state update%s.", message.cached ? " (cached)" : "");
    RoomManager::_home_page = std::shared_ptr<NSPanelRoomStatus>(room_status, &RoomManager::_nspanel_room_status_shared_ptr_deleter);
    xSemaphoreGive(RoomManager::_home_page_mutex);

    if (esp_event_post_to(RoomManager::_local_event_loop, ROOMMANAGER_EVENT, roommanager_event_t::HOME_PAGE_UPDATED, NULL, 0, pdMS_TO_TICKS(250)) != ESP_OK) {
      ESP_LOGW("RoomManager", "Failed to publish event that new home page data is available.");
    }
  } else {
    ESP_LOGE("RoomManager", "Got new status for home page but couldn't take mutex to update it! Will free new state.");
    nspanel_room_status__free_unpacked(room_status, psram_protobuf_allocator());
  }
}

void RoomManager::_handle_entities_page_state(const mqtt::Message &message, void *context) {
  uint32_t page_id = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(context));
  if (message.payload.empty() || page_id != RoomManager::_current_entities_page_id) {
    return; // A cleared retained state, or a page no longer shown.
  }
  NSPanelRoomEntitiesPage *entities_page = nspanel_room_entities_page__unpack(psram_protobuf_allocator(), message.payload.size(), message.payload.data());
  if (entities_page == NULL) {
    ESP_LOGE("RoomManager", "Got new status for entities page but failed to unpack it.");
    return;
  }
  if (xSemaphoreTake(RoomManager::_entities_page_mutex, pdMS_TO_TICKS(250)) == pdTRUE) {
    ESP_LOGD("RoomManager", "Received new entities page state update%s.", message.cached ? " (cached)" : "");
    RoomManager::_entities_page = std::shared_ptr<NSPanelRoomEntitiesPage>(entities_page, &RoomManager::_nspanel_room_entities_page_shared_ptr_deleter);
    if (xSemaphoreGive(RoomManager::_entities_page_mutex) != pdTRUE) [[unlikely]] {
      ESP_LOGE("RoomManager", "Failed to give back _entities_page_mutex after updating shared_ptr to new NSPanelRoomEntitiesPage object.");
    }

    if (esp_event_post_to(RoomManager::_local_event_loop, ROOMMANAGER_EVENT, roommanager_event_t::ROOM_ENTITIES_PAGE_UPDATED, NULL, 0, pdMS_TO_TICKS(250)) != ESP_OK) {
      ESP_LOGW("RoomManager", "Failed to publish event that new entities page is available.");
    }
  } else {
    ESP_LOGE("RoomManager", "Got new status for entities page but couldn't take mutex to update it! Will free unpacked data.");
    nspanel_room_entities_page__free_unpacked(entities_page, psram_protobuf_allocator());
  }
}

// Fields of a tile's state, from a decoded NSPanelEntityState of the kind the tile is. False if it is another
// kind (the layout and the topic disagree): the state is dropped. Only integers are formatted: mqtt_dispatch's
// stack is small and printf's floating point formatting needs several KB.
static bool decode_tile_state(const NSPanelEntityState *state, RoomTileKind kind, RoomTileState *out) {
  RoomTileState decoded;
  decoded.known = true;
  switch (kind) {
  case RoomTileKind::LIGHT:
    if (state->entity_case != NSPANEL_ENTITY_STATE__ENTITY_LIGHT) {
      return false;
    }
    decoded.on = state->light->state;
    decoded.detail = decoded.on && state->light->brightness > 0 ? std::to_string(state->light->brightness) + "%" : decoded.on ? "On" : "Off";
    break;
  case RoomTileKind::SWITCH:
    if (state->entity_case != NSPANEL_ENTITY_STATE__ENTITY_SWITCH) {
      return false;
    }
    decoded.on = state->switch_->state;
    decoded.detail = decoded.on ? "On" : "Off";
    break;
  case RoomTileKind::MEDIA_PLAYER: {
    if (state->entity_case != NSPANEL_ENTITY_STATE__ENTITY_MEDIA_PLAYER) {
      return false;
    }
    const NSPanelEntityState__MediaPlayer *media = state->media_player;
    decoded.media_state = (int)media->state;
    decoded.media_title = media->media_title != NULL ? media->media_title : "";
    decoded.media_artist = media->media_artist != NULL ? media->media_artist : "";
    decoded.on = media->state == NSPANEL_ENTITY_STATE__MEDIA_PLAYER__PLAYBACK_STATE__PLAYING ||
                 media->state == NSPANEL_ENTITY_STATE__MEDIA_PLAYER__PLAYBACK_STATE__BUFFERING;
    decoded.detail = decoded.on ? "Playing" : media->state == NSPANEL_ENTITY_STATE__MEDIA_PLAYER__PLAYBACK_STATE__PAUSED ? "Paused" : "Off";
    break;
  }
  case RoomTileKind::COVER: {
    if (state->entity_case != NSPANEL_ENTITY_STATE__ENTITY_COVER) {
      return false;
    }
    const NSPanelEntityState__Cover *cover = state->cover;
    decoded.cover_state = (int)cover->state;
    decoded.cover_position = cover->has_position ? cover->position : -1;
    decoded.on = cover->state == NSPANEL_ENTITY_STATE__COVER__COVER_STATE__OPEN || cover->state == NSPANEL_ENTITY_STATE__COVER__COVER_STATE__OPENING;
    switch (cover->state) {
    case NSPANEL_ENTITY_STATE__COVER__COVER_STATE__OPEN:
      decoded.detail = decoded.cover_position > 0 && decoded.cover_position < 100 ? "Open " + std::to_string(decoded.cover_position) + "%" : "Open";
      break;
    case NSPANEL_ENTITY_STATE__COVER__COVER_STATE__OPENING: decoded.detail = "Opening"; break;
    case NSPANEL_ENTITY_STATE__COVER__COVER_STATE__CLOSING: decoded.detail = "Closing"; break;
    case NSPANEL_ENTITY_STATE__COVER__COVER_STATE__CLOSED: decoded.detail = "Closed"; break;
    default: break; // Unknown or unavailable: no detail
    }
    break;
  }
  case RoomTileKind::THERMOSTAT: {
    if (state->entity_case != NSPANEL_ENTITY_STATE__ENTITY_THERMOSTAT) {
      return false;
    }
    const NSPanelEntityState__Thermostat *thermostat = state->thermostat;
    decoded.has_current_temperature = thermostat->has_current_temperature;
    decoded.current_temperature = thermostat->current_temperature;
    decoded.set_temperature = thermostat->set_temperature;
    decoded.step_size = thermostat->step_size;
    if (thermostat->set_temperature != 0) {
      decoded.detail = std::to_string((int)lroundf(thermostat->set_temperature)) + "\xC2\xB0";
    }
    for (size_t i = 0; i < thermostat->n_options; i++) {
      const NSPanelEntityState__Thermostat__ThermostatOption *option = thermostat->options[i];
      if (option == NULL || option->current_value == NULL) {
        continue;
      }
      const bool named_mode = option->name != NULL && strcasecmp(option->name, "mode") == 0;
      if (named_mode || decoded.thermostat_mode.empty()) {
        decoded.thermostat_mode = option->current_value;
        decoded.thermostat_mode_icon = option->current_icon != NULL ? option->current_icon[0] : 0;
      }
      if (named_mode) {
        break;
      }
    }
    break;
  }
  default:
    return false; // Buttons and scenes have no state topic
  }
  *out = std::move(decoded);
  return true;
}

void RoomManager::_handle_room_layout(const mqtt::Message &message, void *context) {
  const uint32_t room_id = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(context));
  if (message.payload.empty() || room_id != RoomManager::_current_room_id) {
    return; // A cleared retained layout, or a room no longer shown.
  }
  NSPanelRoomLayout *decoded = nspanel_room_layout__unpack(psram_protobuf_allocator(), message.payload.size(), message.payload.data());
  if (decoded == NULL) {
    ESP_LOGE("RoomManager", "Got a room layout but failed to unpack it.");
    return;
  }
  auto layout = std::make_shared<RoomLayout>();
  layout->room_id = decoded->room_id;
  layout->density = decoded->tile_density;
  layout->group_a_name = decoded->light_group_a_name != NULL ? decoded->light_group_a_name : "";
  layout->group_b_name = decoded->light_group_b_name != NULL ? decoded->light_group_b_name : "";
  layout->tiles.reserve(decoded->n_tiles);
  for (size_t i = 0; i < decoded->n_tiles; i++) {
    const NSPanelRoomLayout__Tile *tile = decoded->tiles[i];
    if (tile == NULL) {
      continue;
    }
    layout->tiles.push_back({(RoomTileKind)tile->kind, tile->id, tile->name != NULL ? tile->name : "", tile->mqtt_state_topic != NULL ? tile->mqtt_state_topic : "",
                              (bool)tile->can_save});
  }
  nspanel_room_layout__free_unpacked(decoded, psram_protobuf_allocator());
  if (layout->room_id != (int32_t)room_id) {
    ESP_LOGW("RoomManager", "Dropping a layout for room %d on room %u's topic.", (int)layout->room_id, (unsigned)room_id);
    return;
  }

  std::string line;
  {
    std::lock_guard<std::mutex> lock(RoomManager::_tiles_mutex);
    if (room_id != RoomManager::_current_room_id) {
      return; // The room changed while this was decoded
    }
    if (RoomManager::_layout != nullptr && *RoomManager::_layout == *layout) {
      return; // The same again (a re-hold's cached copy): nothing changes
    }
    // States already known stay for tiles that keep their topic, so a republished layout does not blank them.
    std::vector<RoomTileState> states(layout->tiles.size());
    if (RoomManager::_layout != nullptr) {
      for (size_t i = 0; i < layout->tiles.size(); i++) {
        const std::string &topic = layout->tiles[i].state_topic;
        if (topic.empty()) {
          continue;
        }
        for (size_t j = 0; j < RoomManager::_layout->tiles.size(); j++) {
          if (RoomManager::_layout->tiles[j].state_topic == topic && RoomManager::_layout->tiles[j].kind == layout->tiles[i].kind) {
            states[i] = RoomManager::_tile_states[j];
            break;
          }
        }
      }
    }
    RoomManager::_layout = layout;
    RoomManager::_tile_states = std::move(states);
    line = RoomManager::_entry_progress_locked();
  }
  RoomManager::_hold_tiles(layout);
  RoomManager::_post_event(roommanager_event_t::ROOM_LAYOUT_UPDATED, 0);
  if (!line.empty()) {
    ESP_LOGI("RoomPages", "%s", line.c_str());
  }
}

void RoomManager::_hold_tiles(const std::shared_ptr<const RoomLayout> &layout) {
  // The visible tiles first, then the rest in order; a tile with no topic (a button, a scene) has none to hold.
  {
    std::lock_guard<std::mutex> lock(RoomManager::_tiles_mutex);
    if (layout != RoomManager::_layout) {
      return; // Superseded (a newer layout, or another room): its own _hold_tiles() holds what is current
    }
  }
  const int count = (int)layout->tiles.size();
  const int first = std::clamp(RoomManager::_visible_first.load(), 0, count);
  const int last = std::clamp(first + std::max(RoomManager::_visible_count.load(), 0), first, count);
  std::vector<std::string> topics;
  topics.reserve(layout->tiles.size());
  auto add = [&](int i) {
    const std::string &topic = layout->tiles[i].state_topic;
    if (!topic.empty() && std::find(topics.begin(), topics.end(), topic) == topics.end()) {
      topics.push_back(topic);
    }
  };
  for (int i = first; i < last; i++) {
    add(i);
  }
  for (int i = 0; i < count; i++) {
    if (i < first || i >= last) {
      add(i);
    }
  }

  std::lock_guard<std::mutex> lock(RoomManager::_subscriptions_mutex);
  // The same topics in another order (the visible page moved) are the same holds: only the first fill needs the order.
  auto same_set = [](std::vector<std::string> a, std::vector<std::string> b) {
    std::sort(a.begin(), a.end());
    std::sort(b.begin(), b.end());
    return a == b;
  };
  if ((uint32_t)layout->room_id != RoomManager::_current_room_id || same_set(topics, RoomManager::_held_tile_topics)) {
    return; // Another room by now (its _enter_room() already ran), or the same topics held
  }
  // Every new hold is taken before the old ones go, so a topic that stays is never unsubscribed.
  std::vector<mqtt::Subscription> holds;
  std::vector<std::string> held;
  holds.reserve(topics.size());
  held.reserve(topics.size());
  for (const std::string &topic : topics) {
    holds.push_back(mqtt::subscribe(topic, mqtt::Kind::STATE, &RoomManager::_handle_tile_state, reinterpret_cast<void *>(static_cast<uintptr_t>(layout->room_id)),
                                    PanelMetrics::HANDLER_ROOM_MANAGER));
    if (holds.back().active()) {
      held.push_back(topic);
    } else {
      // Not recorded as held, so the next layout (or RoomManager::retry_holds()) tries it again; the flag makes
      // RoomPages' minute tick call that.
      RoomManager::_events_dropped = true;
      ESP_LOGE("RoomManager", "Failed to subscribe to tile state topic %s.", topic.c_str());
    }
  }
  RoomManager::_tile_subscriptions = std::move(holds);
  RoomManager::_held_tile_topics = std::move(held);
}

void RoomManager::retry_holds() {
  std::shared_ptr<const RoomLayout> layout = RoomManager::get_layout();
  if (layout != nullptr) {
    RoomManager::_hold_tiles(layout); // Does nothing when every topic is held
  }
}

void RoomManager::_handle_tile_state(const mqtt::Message &message, void *context) {
  const uint32_t room_id = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(context));
  if (message.payload.empty() || room_id != RoomManager::_current_room_id) {
    return; // A cleared retained state, or a room no longer shown.
  }
  // Which tiles it is, and of what kinds: a room may show one entity twice.
  std::shared_ptr<const RoomLayout> layout;
  {
    std::lock_guard<std::mutex> lock(RoomManager::_tiles_mutex);
    layout = RoomManager::_layout;
  }
  if (layout == nullptr) {
    return; // Cannot happen before a layout: its topics are the ones held. A state from the layout before this one.
  }
  std::vector<size_t> indexes;
  for (size_t i = 0; i < layout->tiles.size(); i++) {
    if (layout->tiles[i].state_topic == message.topic) {
      indexes.push_back(i);
    }
  }
  if (indexes.empty()) {
    return;
  }
  NSPanelEntityState *state = nspanel_entity_state__unpack(psram_protobuf_allocator(), message.payload.size(), message.payload.data());
  if (state == NULL) {
    ESP_LOGE("RoomManager", "Got a tile state but failed to unpack it.");
    return;
  }
  std::vector<std::pair<size_t, RoomTileState>> decoded;
  for (size_t index : indexes) {
    RoomTileState one;
    if (decode_tile_state(state, layout->tiles[index].kind, &one)) {
      decoded.emplace_back(index, std::move(one));
    } else {
      ESP_LOGW("RoomManager", "State on %.*s is not a %d's: dropped.", (int)message.topic.size(), message.topic.data(), (int)layout->tiles[index].kind);
    }
  }
  nspanel_entity_state__free_unpacked(state, psram_protobuf_allocator());

  std::string line;
  std::vector<int32_t> changed;
  {
    std::lock_guard<std::mutex> lock(RoomManager::_tiles_mutex);
    if (RoomManager::_layout != layout) {
      return; // A newer layout, or another room: its own states will come
    }
    for (auto &[index, one] : decoded) {
      if (index >= RoomManager::_tile_states.size()) {
        continue;
      }
      // When the playback state changes, for the overview's media row (the first state seen has no time: 0).
      const RoomTileState &previous = RoomManager::_tile_states[index];
      one.media_changed_us = previous.known && previous.media_state != one.media_state ? esp_timer_get_time() : previous.media_changed_us;
      if (previous == one) {
        continue; // An identical state (a retained replay): nothing to redraw
      }
      RoomManager::_tile_states[index] = std::move(one);
      changed.push_back((int32_t)index);
    }
    if (!changed.empty()) {
      line = RoomManager::_entry_progress_locked();
    }
  }
  for (int32_t index : changed) {
    RoomManager::_post_event(roommanager_event_t::ROOM_TILE_UPDATED, index);
  }
  if (!line.empty()) {
    ESP_LOGI("RoomPages", "%s", line.c_str());
  }
}

std::string RoomManager::_entry_progress_locked() {
  if (RoomManager::_entry_logged || RoomManager::_layout == nullptr) {
    return "";
  }
  // Topics, not tiles: an entity shown twice has one state to wait for.
  std::set<std::string> held;
  for (size_t i = 0; i < RoomManager::_layout->tiles.size(); i++) {
    if (RoomManager::_layout->tiles[i].state_topic.empty()) {
      continue;
    }
    if (!RoomManager::_tile_states[i].known) {
      return ""; // Still waiting for this one
    }
    held.insert(RoomManager::_layout->tiles[i].state_topic);
  }
  RoomManager::_entry_logged = true;
  const long long elapsed_ms = (esp_timer_get_time() - RoomManager::_room_entered_us) / 1000;
  return "room " + std::to_string(RoomManager::_layout->room_id) + " tiles=" + std::to_string(held.size()) + " held->last state " + std::to_string(elapsed_ms) + " ms";
}

void RoomManager::_enter_room(uint32_t room_id) {
  {
    std::lock_guard<std::mutex> lock(RoomManager::_tiles_mutex);
    RoomManager::_layout = nullptr;
    RoomManager::_tile_states.clear();
    RoomManager::_room_entered_us = esp_timer_get_time();
    RoomManager::_entry_logged = false;
  }
  {
    // The holds lapse into their linger: coming back to the room within it finds the states in the cache.
    std::lock_guard<std::mutex> lock(RoomManager::_subscriptions_mutex);
    RoomManager::_tile_subscriptions.clear();
    RoomManager::_held_tile_topics.clear();
  }
}

void RoomManager::_handle_all_rooms_state(const mqtt::Message &message, void *context) {
  if (message.payload.empty()) {
    return; // A cleared retained state.
  }
  NSPanelRoomStatus *all_room_status = nspanel_room_status__unpack(psram_protobuf_allocator(), message.payload.size(), message.payload.data());
  if (all_room_status == NULL) {
    ESP_LOGE("RoomManager", "Got new status for 'All rooms' for home page but failed to unpack it.");
    return;
  }
  if (xSemaphoreTake(RoomManager::_home_page_mutex, pdMS_TO_TICKS(250)) == pdPASS) {
    ESP_LOGD("RoomManager", "Received new home page state update for 'All rooms' mode.");
    RoomManager::_home_page_all_rooms = std::shared_ptr<NSPanelRoomStatus>(all_room_status, &RoomManager::_nspanel_room_status_shared_ptr_deleter);
    xSemaphoreGive(RoomManager::_home_page_mutex);

    if (esp_event_post_to(RoomManager::_local_event_loop, ROOMMANAGER_EVENT, roommanager_event_t::HOME_PAGE_ALL_ROOMS_UPDATED, NULL, 0, pdMS_TO_TICKS(250)) != ESP_OK) {
      ESP_LOGW("RoomManager", "Failed to publish event that new home page data is available when receiving 'All rooms' data.");
    }
  } else {
    ESP_LOGE("RoomManager", "Got new status for 'All rooms' for home page but couldn't take mutex to update it! Will free new state.");
    nspanel_room_status__free_unpacked(all_room_status, psram_protobuf_allocator());
  }
}

void RoomManager::_handle_room_names_scan(const mqtt::Message &message, void *context) {
  // A room's state while learning the names: .../room/<id>/state.
  static constexpr std::string_view marker = "/room/";
  std::string_view topic = message.topic;
  size_t at = topic.rfind(marker);
  if (message.payload.empty() || at == std::string_view::npos || topic.size() <= at + marker.size() || !topic.ends_with("/state")) {
    return;
  }
  int32_t room_id = atoi(std::string(topic.substr(at + marker.size())).c_str());
  NSPanelRoomStatus *room_status = nspanel_room_status__unpack(psram_protobuf_allocator(), message.payload.size(), message.payload.data());
  if (room_status != NULL) {
    RoomManager::_note_room_name(room_id, room_status->name, false);
    nspanel_room_status__free_unpacked(room_status, psram_protobuf_allocator());
  }
}

std::vector<RoomManager::RoomName> RoomManager::room_names() {
  std::vector<RoomName> rooms;
  std::shared_ptr<NSPanelConfig> config;
  if (NSPM_ConfigManager::get_config(&config) != ESP_OK || !config) {
    return rooms;
  }
  std::lock_guard<std::mutex> lock(RoomManager::_room_names_mutex);
  for (size_t i = 0; i < config->n_room_infos; i++) {
    int32_t id = config->room_infos[i]->room_id;
    auto known = RoomManager::_room_names.find(id);
    rooms.push_back({(uint32_t)id, known != RoomManager::_room_names.end() ? known->second : std::string()});
  }
  return rooms;
}

void RoomManager::request_room_names() {
  bool missing = false;
  for (const RoomName &room : RoomManager::room_names()) {
    missing = missing || room.name.empty();
  }
  std::string manager_address = NSPM_ConfigManager::get_manager_address();
  if (!missing || manager_address.empty() || !RoomManager::_room_names_scan_topic.get().empty()) {
    return; // Nothing to learn, nowhere to learn it, or already learning.
  }
  if (RoomManager::_room_names_scan_timer == NULL) {
    esp_timer_create_args_t args = {};
    args.callback = &RoomManager::_room_names_scan_done;
    args.name = "room_names_scan";
    if (esp_timer_create(&args, &RoomManager::_room_names_scan_timer) != ESP_OK) {
      ESP_LOGE("RoomManager", "Failed to create the room names timer.");
      return;
    }
  }
  std::string topic = "nspanel/mqttmanager_" + manager_address + "/room/+/state";
  ESP_LOGD("RoomManager", "Learning room names from %s.", topic.c_str());
  {
    std::lock_guard<std::mutex> lock(RoomManager::_subscriptions_mutex);
    RoomManager::_room_names_subscription = mqtt::subscribe(topic, mqtt::Kind::STATE, &RoomManager::_handle_room_names_scan, NULL, PanelMetrics::HANDLER_ROOM_MANAGER);
    if (!RoomManager::_room_names_subscription.active()) {
      ESP_LOGE("RoomManager", "Failed to subscribe to %s.", topic.c_str());
      return;
    }
    RoomManager::_room_names_scan_topic.set(topic);
  }
  // The broker sends the retained states right after the subscription (or, within the linger of an
  // earlier scan, they come from the cache at once); a few seconds is plenty.
  esp_timer_start_once(RoomManager::_room_names_scan_timer, 4 * 1000 * 1000);
}

void RoomManager::_room_names_scan_done(void *arg) {
  {
    std::lock_guard<std::mutex> lock(RoomManager::_subscriptions_mutex);
    RoomManager::_room_names_subscription.reset();
    RoomManager::_room_names_scan_topic.set("");
  }
  size_t known = 0, total = 0;
  for (const RoomName &room : RoomManager::room_names()) {
    total++;
    known += room.name.empty() ? 0 : 1;
  }
  ESP_LOGI("RoomManager", "Room names: %u of %u known.", (unsigned)known, (unsigned)total);
  esp_event_post_to(RoomManager::_local_event_loop, ROOMMANAGER_EVENT, roommanager_event_t::ROOM_NAMES_UPDATED, NULL, 0, pdMS_TO_TICKS(250));
}

void RoomManager::_note_room_name(int32_t room_id, const char *name, bool notify) {
  if (name == NULL || name[0] == '\0') {
    return;
  }
  {
    std::lock_guard<std::mutex> lock(RoomManager::_room_names_mutex);
    std::string &known = RoomManager::_room_names[room_id];
    if (known == name) {
      return;
    }
    known = name;
  }
  if (notify) {
    esp_event_post_to(RoomManager::_local_event_loop, ROOMMANAGER_EVENT, roommanager_event_t::ROOM_NAMES_UPDATED, NULL, 0, pdMS_TO_TICKS(250));
  }
}

bool RoomManager::_hold(MutexWrapped<std::string> *current_topic, mqtt::Subscription *subscription, std::string topic,
                        mqtt::Callback callback, uint32_t id, bool only_if_moved) {
  std::lock_guard<std::mutex> lock(RoomManager::_subscriptions_mutex);
  if (only_if_moved && topic.compare(current_topic->get()) == 0) {
    return false;
  }
  current_topic->set(topic);
  *subscription = mqtt::subscribe(topic, mqtt::Kind::STATE, callback, reinterpret_cast<void *>(static_cast<uintptr_t>(id)), PanelMetrics::HANDLER_ROOM_MANAGER);
  if (!subscription->active()) [[unlikely]] {
    ESP_LOGE("RoomManager", "Failed to subscribe to state topic %s.", topic.c_str());
  }
  return true;
}

void RoomManager::_event_handler(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data) {
  if (event_base != NSPM_CONFIGMANAGER_EVENT || event_id != nspm_configmanager_event::CONFIG_LOADED) {
    return;
  }

  std::string manager_address = NSPM_ConfigManager::get_manager_address();
  if (manager_address.empty()) [[unlikely]] {
    ESP_LOGE("RoomManager", "Handled CONFIG_LOADED with no manager address set.");
    return;
  }
  std::string topic_prefix = "nspanel/mqttmanager_";
  topic_prefix.append(manager_address);

  // Every topic below embeds the manager address, so a manager that has moved leaves them
  // all pointing at somewhere that will never publish again. MqttManager keeps resubscribing
  // whatever it was last told, so nothing else notices; the topics have to be moved here.
  RoomManager::_hold(&RoomManager::_all_rooms_state_topic, &RoomManager::_all_rooms_subscription, topic_prefix + "/all_rooms_status",
                     &RoomManager::_handle_all_rooms_state, 0, true);

  // First config: we have not picked a room yet, so go to the default one. go_to_room_id()
  // builds the room topic from the current manager address itself.
  if (RoomManager::_current_home_page_status_topic.get().empty()) {
    std::shared_ptr<NSPanelConfig> config;
    if (NSPM_ConfigManager::get_config(&config) != ESP_OK) {
      ESP_LOGE("RoomManager", "Failed to get current config while handling CONFIG_LOADED.");
      return;
    }
    RoomManager::go_to_default_room();
    return;
  }

  // The room id and the holds that follow are one step: a go_to_room_id(Y) in between would leave Y's id holding X's topics.
  std::lock_guard<std::mutex> navigation(RoomManager::_navigation_mutex);
  uint32_t room_id = RoomManager::_current_room_id;
  RoomManager::_hold(&RoomManager::_current_home_page_status_topic, &RoomManager::_home_page_subscription, topic_prefix + "/room/" + std::to_string(room_id) + "/state",
                     &RoomManager::_handle_room_state, room_id, true);
  RoomManager::_hold(&RoomManager::_current_layout_topic, &RoomManager::_layout_subscription, topic_prefix + "/room/" + std::to_string(room_id) + "/layout",
                     &RoomManager::_handle_room_layout, room_id, true);

  if (!RoomManager::_current_entities_page_status_topic.get().empty()) {
    uint32_t page_id = RoomManager::_current_entities_page_id;
    RoomManager::_hold(&RoomManager::_current_entities_page_status_topic, &RoomManager::_entities_page_subscription, topic_prefix + "/entity_pages/" + std::to_string(page_id) + "/state",
                       &RoomManager::_handle_entities_page_state, page_id, true);
  }
}

void RoomManager::_nspanel_room_status_shared_ptr_deleter(NSPanelRoomStatus *status) {
  nspanel_room_status__free_unpacked(status, psram_protobuf_allocator());
}

void RoomManager::_nspanel_room_entities_page_shared_ptr_deleter(NSPanelRoomEntitiesPage *status) {
  nspanel_room_entities_page__free_unpacked(status, psram_protobuf_allocator());
}
#include <NetworkManager.hpp>
#include <AllocFailMonitor.hpp>
#include <PanelRestart.hpp>
#include <ButtonManager.hpp>
#include <ConfigManager.hpp>
#include <algorithm>
#include <InterfaceManager.hpp>
#include <EventLoopWatchdog.hpp>
#include <LvglLook.hpp>
#include <LvglUi.hpp>
#include <NextionTerminal.hpp>
#include <LvglRenderer.hpp>
#include <LoadingPage.hpp>
#include <MqttSubscriptions.hpp>
#include <PanelMetrics.hpp>
#include <NSPM_ConfigManager.hpp>
#include <Nextion.hpp>
#include <Nextion_event.hpp>
#include <StatusUpdateManager.hpp>
#include <UpdateManager.hpp>
#include <UpdateManager_event.hpp>
#include <WiFiManager.hpp>
#ifdef NSPM_REPARTITION
#include <Converter.hpp>
#endif
#include <cmath>
#include <esp_heap_caps.h>
#include <esp_http_client.h>
#include <esp_log.h>
#include <esp_ota_ops.h>
#include <esp_timer.h>
#include <nvs.h>
#include <JsonParse.hpp>
#include <nlohmann/json.hpp>
#if defined(BOARD_CUSTOM)
#include <Speaker.hpp>
#include <VoiceRecorder.hpp>
#endif

// Defined here, not `static inline` in the header: see check_static_init.py.
mqtt::Subscription UpdateManager::_command_subscription;

ESP_EVENT_DEFINE_BASE(UPDATEMANAGER_EVENT);

// How often a GUI update asks the manager for something before giving up. Before the display is
// put into upload mode, giving up costs nothing (the panel carries on as it was), so the size
// probe gives up sooner. After that, giving up means a reboot with a display that has no GUI, so
// the download and the checksum are retried for longer, to ride out a manager restart.
static constexpr int GUI_UPDATE_PROBE_ATTEMPTS = 10;
static constexpr int GUI_UPDATE_DOWNLOAD_ATTEMPTS = 20;
static constexpr TickType_t GUI_UPDATE_RETRY_DELAY = pdMS_TO_TICKS(2000);

// The phase timings of the last successful firmware update, kept in NVS because the update ends in a
// reboot. Read back at boot into PanelMetrics (nspanel_firmware_update_last_phase_milliseconds).
static constexpr const char *FIRMWARE_TIMING_NVS_NAMESPACE = "update_mgr";
static constexpr const char *FIRMWARE_TIMING_NVS_KEY = "fw_timing";
struct FirmwareUpdateTiming {
  uint32_t phase_ms[PanelMetrics::FIRMWARE_PHASE_COUNT];
  uint32_t image_bytes;
};

static void store_firmware_update_timing(const FirmwareUpdateTiming &timing) {
  nvs_handle_t handle;
  esp_err_t err = nvs_open(FIRMWARE_TIMING_NVS_NAMESPACE, NVS_READWRITE, &handle);
  if (err == ESP_OK) {
    err = nvs_set_blob(handle, FIRMWARE_TIMING_NVS_KEY, &timing, sizeof(timing));
    if (err == ESP_OK) {
      err = nvs_commit(handle);
    }
    nvs_close(handle);
  }
  if (err != ESP_OK) {
    ESP_LOGW("UpdateManager", "Could not store the firmware update timing: %s", esp_err_to_name(err));
  }
}

static void load_firmware_update_timing() {
  nvs_handle_t handle;
  if (nvs_open(FIRMWARE_TIMING_NVS_NAMESPACE, NVS_READONLY, &handle) != ESP_OK) {
    return; // Nothing stored yet.
  }
  FirmwareUpdateTiming timing;
  size_t length = sizeof(timing);
  if (nvs_get_blob(handle, FIRMWARE_TIMING_NVS_KEY, &timing, &length) == ESP_OK && length == sizeof(timing)) {
    PanelMetrics::firmware_update_timed(timing.phase_ms, timing.image_bytes);
  }
  nvs_close(handle);
}

// Firmware OTA: erase in 64 KB blocks (the flash's fastest erase), and download into an internal RAM
// buffer this size.
static constexpr size_t FIRMWARE_ERASE_STEP = 64 * 1024;
static constexpr size_t FIRMWARE_DOWNLOAD_BUFFER_SIZE = 4096;

static uint32_t ms_since(int64_t start_us) {
  return (uint32_t)((esp_timer_get_time() - start_us) / 1000);
}

void UpdateManager::init() {
  esp_log_level_set("UpdateManager", ConfigManager::log_level);
  UpdateManager::_download_data_store_mutex = xSemaphoreCreateMutex();
  load_firmware_update_timing();

  std::string command_topic = "nspanel/";
  command_topic.append(NetworkManager::mac_string());
  command_topic.append("/command");
  UpdateManager::_command_subscription = mqtt::subscribe(command_topic, mqtt::Kind::COMMAND, &UpdateManager::_mqtt_message_handler, NULL, PanelMetrics::HANDLER_UPDATE_MANAGER);
}

void UpdateManager::update_gui(void *param) {
  // Keep the radio awake for the whole update, even if a reconnect brings the screensaver back.
  WiFiManager::set_update_in_progress(true);
  // vTaskDelete(NULL) does not return, so anything still in scope when it is called is never
  // destroyed. The update's locals live in _run_gui_update(), which has returned by then.
  const char *gave_up = UpdateManager::_run_gui_update();
  UpdateManager::_end_update_without_reboot();
  if (gave_up != nullptr) {
    // Only now: whoever reads this may ask for the update again at once.
    ESP_LOGE("UpdateManager", "Giving up on GUI update: %s.", gave_up);
  }
  vTaskDelete(NULL);
}

const char *UpdateManager::_run_gui_update() {
  std::shared_ptr<NSPanelConfig> config;
  if (NSPM_ConfigManager::get_config(&config) == ESP_OK) {
    esp_event_handler_register(NEXTION_EVENT, ESP_EVENT_ANY_ID, UpdateManager::_nextion_event_handler, NULL);

    std::string tft_file_url = "http://";
    tft_file_url.append(NSPM_ConfigManager::get_manager_address());
    tft_file_url.append(":");
    tft_file_url.append(std::to_string(NSPM_ConfigManager::get_manager_port()));
    tft_file_url.append("/download_tft/");
    tft_file_url.append(std::to_string(config->nspanel_id));

    std::string gui_md5_checksum_url = "http://";
    gui_md5_checksum_url.append(NSPM_ConfigManager::get_manager_address());
    gui_md5_checksum_url.append(":");
    gui_md5_checksum_url.append(std::to_string(NSPM_ConfigManager::get_manager_port()));
    gui_md5_checksum_url.append("/checksum_tft_file/");
    gui_md5_checksum_url.append(std::to_string(config->nspanel_id));

    size_t remote_tft_file_size = 0;
    esp_err_t probe_result = ESP_FAIL;
    for (int attempt = 1; attempt <= GUI_UPDATE_PROBE_ATTEMPTS; attempt++) {
      probe_result = UpdateManager::_get_remote_file_size(tft_file_url, &remote_tft_file_size);
      if (probe_result == ESP_OK) {
        break;
      }
      ESP_LOGW("UpdateManager", "Failed to get remote TFT file size (attempt %d/%d).", attempt, GUI_UPDATE_PROBE_ATTEMPTS);
      vTaskDelay(GUI_UPDATE_RETRY_DELAY);
    }
    // The md5 of the file being uploaded, taken now and compared again when the upload is done. If
    // the manager's file changes in between, the display may have parts of both, and neither md5
    // describes what it holds.
    std::string md5_before;
    if (probe_result == ESP_OK) {
      probe_result = UpdateManager::_get_gui_md5(gui_md5_checksum_url, GUI_UPDATE_PROBE_ATTEMPTS, &md5_before);
    }
    if (probe_result != ESP_OK) {
      // Nothing has been sent to the display yet, so there is nothing to recover from: stay up and
      // let the manager ask again.
      esp_event_handler_unregister(NEXTION_EVENT, ESP_EVENT_ANY_ID, UpdateManager::_nextion_event_handler);
      return "could not get the TFT file's size and checksum from the manager";
    }
    UpdateManager::_nextion_update_file_size = remote_tft_file_size;
    UpdateManager::_reset_nextion_update_position();

    ESP_LOGI("UpdateManager", "Will start updating GUI. Remote file size: %zu bytes", remote_tft_file_size);
    // With LVGL as the UI the terminal holds the display's UART for good: end it first. The panel
    // reboots after the update, so it is never resumed.
    if (!LvglUi::suspend(10000)) {
      ESP_LOGW("UpdateManager", "The terminal still holds the display; the update will wait for it.");
    }
    while (Nextion::start_update(ConfigManager::nextion_upload_baudrate, ConfigManager::use_latest_nextion_upload_protocol, remote_tft_file_size) != ESP_OK) {
      ESP_LOGW("UpdateManager", "Failed to init update process with Nextion display. Will try again in 5000ms");
      vTaskDelay(pdMS_TO_TICKS(5000));
    }

    esp_event_post(UPDATEMANAGER_EVENT, updatemanager_event_t::NEXTION_UPDATE_STARTED, NULL, 0, pdMS_TO_TICKS(500));

    std::vector<uint8_t> tft_data_buffer;
    // Upload restarts after the display stopped acknowledging. Only a whole update finishing resets
    // this: an ack after a restart says the display is alive, not that the upload will get through.
    uint8_t restarts = 0;
    esp_http_client_handle_t http_client;
    if (UpdateManager::_open_tft_stream_with_retries(tft_file_url, UpdateManager::_nextion_update_current_offset, remote_tft_file_size, &http_client) != ESP_OK) {
      UpdateManager::_abandon_gui_update("could not start the TFT download");
    }

    // Update started. Wait for notifications and when they arrive, download data from offset into buffer and write to display.
    float progress;
    for (;;) {
      if (ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(20000)) == pdPASS) {
        if (UpdateManager::_nextion_update_bad_jump) {
          esp_http_client_cleanup(http_client);
          UpdateManager::_abandon_gui_update("the display asked to continue from past the end of the file");
        }
        if (UpdateManager::_nextion_update_reset_http_client) {
          esp_http_client_cleanup(http_client);
          UpdateManager::_nextion_update_reset_http_client = false;

          ESP_LOGI("UpdateManager", "Will reset HTTP client. Waiting 2 seconds for cleanup before establishing a new HTTP client.");
          vTaskDelay(pdMS_TO_TICKS(2000));

          if (UpdateManager::_open_tft_stream_with_retries(tft_file_url, UpdateManager::_nextion_update_current_offset, remote_tft_file_size, &http_client) != ESP_OK) {
            UpdateManager::_abandon_gui_update("could not continue the TFT download after the display jumped");
          }
        }

        // Got event to send new data. Calculate next chunk size but a max of 4096 bytes:
        UpdateManager::_nextion_update_next_chunk_size = remote_tft_file_size - UpdateManager::_nextion_update_current_offset;
        if (UpdateManager::_nextion_update_next_chunk_size > 4096) {
          UpdateManager::_nextion_update_next_chunk_size = 4096;
        }

        UpdateManager::_download_data_max_bytes = UpdateManager::_nextion_update_next_chunk_size;
        tft_data_buffer.resize(UpdateManager::_download_data_max_bytes);
        size_t downloaded_bytes = 0;
        while (downloaded_bytes < UpdateManager::_nextion_update_next_chunk_size) {
          // esp_http_client_read() returns -1 on error, so this must stay signed for the check below to catch it.
          int chunk_size = esp_http_client_read(http_client, (char *)tft_data_buffer.data() + downloaded_bytes, UpdateManager::_nextion_update_next_chunk_size - downloaded_bytes);
          if (chunk_size > 0) {
            downloaded_bytes += chunk_size;
            if (downloaded_bytes < UpdateManager::_nextion_update_next_chunk_size) {
              ESP_LOGD("UpdateManager", "Read %d bytes. Expected %llu bytes. Will try again.", chunk_size, UpdateManager::_nextion_update_next_chunk_size - downloaded_bytes);
            }
          } else {
            ESP_LOGE("UpdateManager", "Failed to download data via HTTP client. Will cleanup old client and create new. Will try again in 5 seconds.");
            esp_http_client_cleanup(http_client);
            vTaskDelay(pdMS_TO_TICKS(5000));

            if (UpdateManager::_open_tft_stream_with_retries(tft_file_url, UpdateManager::_nextion_update_current_offset + downloaded_bytes, remote_tft_file_size, &http_client) != ESP_OK) {
              UpdateManager::_abandon_gui_update("could not resume the TFT download");
            }
          }
        }

        // Before writing: the display can answer as soon as the last byte is out.
        UpdateManager::_nextion_update_awaiting_ack = true;
        while (Nextion::write_update_bytes(tft_data_buffer.data(), tft_data_buffer.size()) != ESP_OK) {
          ESP_LOGE("UpdateManager", "Failed to write TFT chunk to UART while updating GUI. Will try again in 5 seconds.");
          vTaskDelay(pdMS_TO_TICKS(5000));
        }
        // ESP_LOGD("UpdateManager", "Wrote %zu bytes to Nextion display. Total bytes written: %llu", tft_data_buffer.size(), UpdateManager::_nextion_update_current_offset + tft_data_buffer.size());

        progress = (std::round((((double)UpdateManager::_nextion_update_current_offset + (double)UpdateManager::_nextion_update_next_chunk_size) / (double)remote_tft_file_size) * 100) / 100) * 100;
        esp_event_post(UPDATEMANAGER_EVENT, updatemanager_event_t::NEXTION_UPDATE_PROGRESS, &progress, sizeof(progress), pdMS_TO_TICKS(250));

        if (UpdateManager::_nextion_update_current_offset + UpdateManager::_nextion_update_next_chunk_size >= remote_tft_file_size) {
          break; // Update complete
        }
      } else {
        restarts++;
        ESP_LOGE("UpdateManager", "No Nextion update event in 20s (%u/3). Will restart the upload from the beginning.", restarts);
        if (restarts >= 3) {
          esp_http_client_cleanup(http_client);
          UpdateManager::_abandon_gui_update("the display stopped acknowledging the upload");
        }

        // start_update() power-cycles the display, which then expects the file from byte 0, so the
        // offset and the HTTP stream start over too. Reset before start_update(): an ack from the
        // old upload landing late then advances the offset by 0.
        esp_http_client_cleanup(http_client);
        UpdateManager::_reset_nextion_update_position();
        while (Nextion::start_update(ConfigManager::nextion_upload_baudrate, ConfigManager::use_latest_nextion_upload_protocol, remote_tft_file_size) != ESP_OK) {
          ESP_LOGW("UpdateManager", "Failed to init update process with Nextion display. Will try again in 5000ms");
          vTaskDelay(pdMS_TO_TICKS(5000));
        }
        if (UpdateManager::_open_tft_stream_with_retries(tft_file_url, 0, remote_tft_file_size, &http_client) != ESP_OK) {
          UpdateManager::_abandon_gui_update("could not restart the TFT download");
        }
      }
    }

    // Cleanup HTTP client used in transfering TFT file.
    esp_http_client_close(http_client);
    esp_http_client_cleanup(http_client);

    esp_event_post(UPDATEMANAGER_EVENT, updatemanager_event_t::NEXTION_UPDATE_FINISHED, NULL, 0, pdMS_TO_TICKS(500));
    ESP_LOGI("UpdateManager", "Nextion GUI upload finished. Checking the TFT file did not change meanwhile.");

    ESP_LOGD("UpdateManager", "Will download md5 checksum from URL: %s", gui_md5_checksum_url.c_str());
    std::string gui_md5;
    if (UpdateManager::_get_gui_md5(gui_md5_checksum_url, GUI_UPDATE_DOWNLOAD_ATTEMPTS, &gui_md5) != ESP_OK) {
      // The display has the new GUI, but without its checksum the panel cannot say so. Leaving the
      // old checksum in place only means the manager offers the update again.
      UpdateManager::_abandon_gui_update("could not get the new GUI's checksum from the manager");
    }
    if (gui_md5 != md5_before) {
      ESP_LOGE("UpdateManager", "TFT file changed during the update (md5 %s, now %s).", md5_before.c_str(), gui_md5.c_str());
      UpdateManager::_abandon_gui_update("the TFT file on the manager changed during the update");
    }

    ESP_LOGI("UpdateManager", "Nextion GUI update complete. Storing GUI md5 checksum %s.", gui_md5.c_str());
    ConfigManager::md5_gui = gui_md5;
    ConfigManager::save_config(CONFIG_SAVE_BY_GUI_UPDATE);

    ESP_LOGI("UpdateManager", "GUI file successfully updated and new md5 checksum stored. Will reboot in 5 seconds.");
    vTaskDelay(pdMS_TO_TICKS(5000));

    StatusUpdateManager::reboot(); // Does not return.
  } else {
    ESP_LOGE("UpdateManager", "Failed to get NSPanelConfig when trying to update GUI.");
  }
  return nullptr;
}

void UpdateManager::_end_update_without_reboot() {
  WiFiManager::set_update_in_progress(false);
  // Give the screen back. Timeout 0 and back off here: never wait on the default loop's queue.
  while (esp_event_post(UPDATEMANAGER_EVENT, updatemanager_event_t::UPDATE_ENDED_WITHOUT_REBOOT, NULL, 0, 0) != ESP_OK) {
    vTaskDelay(pdMS_TO_TICKS(500));
  }
  // Last: the next update may start from here on.
  UpdateManager::_current_update_task = NULL;
}

void UpdateManager::update_firmware(void *param) {
  // Keep the radio awake for the whole update, even if a reconnect brings the screensaver back.
  WiFiManager::set_update_in_progress(true);
  // As in update_gui(): the update's locals live in _run_firmware_update(), which returns before
  // the task deletes itself, so they are destroyed.
  UpdateManager::_run_firmware_update();
  UpdateManager::_end_update_without_reboot();
  vTaskDelete(NULL);
}

void UpdateManager::_run_firmware_update() {
  std::string firmware_md5_string = "http://";
  firmware_md5_string.append(NSPM_ConfigManager::get_manager_address());
  firmware_md5_string.append(":");
  firmware_md5_string.append(std::to_string(NSPM_ConfigManager::get_manager_port()));
  firmware_md5_string.append("/checksum_firmware?model=");
  firmware_md5_string.append(NSPM_ConfigManager::BOARD_MODEL);

  std::vector<uint8_t> data;
  // Always fetch the checksum, also for forced updates, so that it can be stored as the pending checksum for the firmware about to be flashed.
  if (UpdateManager::_download_data(&data, firmware_md5_string.c_str(), -1, -1) == ESP_OK) {
    std::string md5_string = std::string((char *)data.data(), data.size());
    ESP_LOGD("UpdateManager", "Got new MD5 sum from manager: %s", md5_string.c_str());

    if (UpdateManager::_force_update || md5_string.compare(ConfigManager::md5_firmware) != 0) {
      if (UpdateManager::_force_update) {
        ESP_LOGI("UpdateManager", "This is a force update, clearing stored checksum for firmware.");
        ConfigManager::md5_firmware = "";
        ConfigManager::save_config(CONFIG_SAVE_BY_FIRMWARE_UPDATE);
      }
      ESP_LOGI("UpdateManager", "New firmware available. Will update OTA.");
      if (UpdateManager::_update_firmware_ota() == ESP_OK) {
        ConfigManager::has_updated = true;
        ConfigManager::md5_firmware_pending = md5_string;
        ConfigManager::save_config(CONFIG_SAVE_BY_FIRMWARE_UPDATE);

        ESP_LOGI("UpdateManager", "Firmware update complete. Stored firmware checksum will be updated on next successful boot.");

        ESP_LOGI("UpdateManager", "Update complete. Will restart in 2 seconds");
        vTaskDelay(pdMS_TO_TICKS(2000));
        StatusUpdateManager::reboot();
      }
    } else {
      ESP_LOGI("UpdateManager", "Firmware already up to date.");
    }
  } else {
    ESP_LOGE("UpdateManager", "Failed to new firmware MD5 checksum.");
  }
}

void UpdateManager::mark_boot_successful() {
  esp_ota_mark_app_valid_cancel_rollback();
  ESP_LOGI("UpdateManager", "Current boot marked as successful, will not rollback on reboot.");
}

void UpdateManager::promote_pending_firmware_checksum() {
  if (!ConfigManager::has_updated || ConfigManager::md5_firmware_pending.empty()) {
    return;
  }

  // Before anything reads md5_firmware: StatusUpdateManager keeps a pointer to its characters, so
  // changing it later would leave that pointer dangling.
  ConfigManager::md5_firmware = ConfigManager::md5_firmware_pending;
  ConfigManager::md5_firmware_pending = "";
  ConfigManager::has_updated = false;
  if (ConfigManager::save_config(CONFIG_SAVE_BY_FIRMWARE_UPDATE) == ESP_OK) {
    ESP_LOGI("UpdateManager", "First boot after a firmware update: stored firmware checksum %s.", ConfigManager::md5_firmware.c_str());
  } else {
    // Still reported from memory for this boot; the next update compares against config.json's.
    ESP_LOGE("UpdateManager", "First boot after a firmware update: failed to store firmware checksum %s.", ConfigManager::md5_firmware.c_str());
  }
}

void UpdateManager::update_internal_firmware_checksum() {
  if (!ConfigManager::has_updated) {
    return;
  }

  // promote_pending_firmware_checksum() has already stored a checksum recorded when the firmware was
  // flashed, so has_updated is only still set when the firmware that installed this one recorded none.
  // Ask the manager, which may be serving a different firmware by now, but has nothing better.
  std::string md5_string;
  {
    std::string firmware_md5_string = "http://";
    firmware_md5_string.append(NSPM_ConfigManager::get_manager_address());
    firmware_md5_string.append(":");
    firmware_md5_string.append(std::to_string(NSPM_ConfigManager::get_manager_port()));
    firmware_md5_string.append("/checksum_firmware?model=");
    firmware_md5_string.append(NSPM_ConfigManager::BOARD_MODEL);

    std::vector<uint8_t> data;
    if (UpdateManager::_download_data(&data, firmware_md5_string.c_str(), -1, -1) != ESP_OK) {
      ESP_LOGE("UpdateManager", "Failed to get firmware checksum from manager.");
      return;
    }
    md5_string = std::string((char *)data.data(), data.size());
  }

  ConfigManager::md5_firmware = md5_string;
  ConfigManager::md5_firmware_pending = "";
  ConfigManager::has_updated = false;
  if (ConfigManager::save_config(CONFIG_SAVE_BY_FIRMWARE_UPDATE) == ESP_OK) {
    ESP_LOGI("UpdateManager", "Updated stored firmware checksum to %s. Will reboot.", md5_string.c_str());
  } else {
    ESP_LOGE("UpdateManager", "Failed to save config!");
  }

  // Reboot: InterfaceManager stays on the "Updated checksums, rebooting." page while has_updated was set,
  // and StatusUpdateManager's pointer to md5_firmware's characters may be stale now.
  vTaskDelay(pdMS_TO_TICKS(10));
  StatusUpdateManager::reboot();
}

esp_err_t UpdateManager::_setup_http_client(esp_http_client_handle_t *client, std::vector<uint8_t> *return_data, const char *download_url, int64_t offset, int64_t length) {
  UpdateManager::_download_data_store = return_data;

  esp_http_client_config_t config = {};
  config.url = download_url;
  config.event_handler = UpdateManager::_http_event_handler;

  *client = esp_http_client_init(&config);
  if (*client == NULL) {
    ESP_LOGE("UpdateManager", "Failed to init HTTP client for %s.", download_url);
    return ESP_ERR_NOT_FINISHED;
  }

  if (offset >= 0 && length > 0) {
    std::string range_header = "bytes=";
    range_header.append(std::to_string(offset));
    range_header.append("-");
    // See comment in update_gui(): end is intentionally non-RFC-compliant to match server.
    range_header.append(std::to_string(offset + length));
    esp_err_t err = esp_http_client_set_header(*client, "Range", range_header.c_str());
    if (err != ESP_OK) {
      ESP_LOGE("UpdateManager", "Failed to set range header will trying to download chunk of data! Error: %s", esp_err_to_name(err));
      esp_http_client_cleanup(*client);
      return ESP_ERR_NOT_FINISHED;
    }
  }
  return ESP_OK;
}

esp_err_t UpdateManager::_download_data(std::vector<uint8_t> *return_data, const char *download_url, int64_t offset, int64_t length) {
  if (xSemaphoreTake(UpdateManager::_download_data_store_mutex, portMAX_DELAY) == pdPASS) {
    esp_http_client_handle_t client;
    UpdateManager::_download_data_max_bytes = 0;
    return_data->clear(); // Callers retry with the same vector; a failed attempt must not leave its body in it.
    if (UpdateManager::_setup_http_client(&client, return_data, download_url, offset, length) == ESP_OK) {
      // Perform the actual HTTP request to get data
      esp_err_t err = esp_http_client_perform(client);
      // perform() succeeds for any complete response, an error page included, and the caller stores
      // what it gets (a checksum, for instance), so only a 200 counts.
      if (err == ESP_OK && esp_http_client_get_status_code(client) != 200) {
        err = ESP_ERR_INVALID_RESPONSE;
      }

      if (err == ESP_OK) {
        esp_http_client_cleanup(client);
        UpdateManager::_download_data_store = nullptr;
        xSemaphoreGive(UpdateManager::_download_data_store_mutex);
        return ESP_OK;
      } else {
        ESP_LOGE("UpdateManager", "Failed to download data from %s. Got error: %s. HTTP Status code: %d.", download_url, esp_err_to_name(err), esp_http_client_get_status_code(client));
        esp_http_client_cleanup(client);
        UpdateManager::_download_data_store = nullptr;
        xSemaphoreGive(UpdateManager::_download_data_store_mutex);
        return ESP_ERR_NOT_FINISHED;
      }
    } else {
      UpdateManager::_download_data_store = nullptr;
      xSemaphoreGive(UpdateManager::_download_data_store_mutex);
    }
  }
  return ESP_ERR_NOT_FINISHED;
}

esp_err_t UpdateManager::_get_remote_file_size(std::string url, size_t *file_size) {
  esp_http_client_config_t http_config = {};
  http_config.url = url.c_str();
  http_config.cert_pem = NULL;
  http_config.keep_alive_enable = true;

  esp_http_client_handle_t client = esp_http_client_init(&http_config);
  if (client == NULL) {
    ESP_LOGE("UpdateManager", "Failed to initialise HTTP connection");
    return ESP_ERR_NOT_FINISHED;
  }
  esp_err_t err = esp_http_client_open(client, 0);
  if (err != ESP_OK) {
    ESP_LOGE("UpdateManager", "Failed to open HTTP connection: %s", esp_err_to_name(err));
    esp_http_client_cleanup(client);
    return ESP_ERR_NOT_FINISHED;
  }

  // Only the headers are read; the size is the Content-Length of a successful response. An error
  // page has a length too, and a response without one (chunked, or a failed fetch) reports -1.
  int64_t length = esp_http_client_fetch_headers(client);
  int status = esp_http_client_get_status_code(client);
  esp_http_client_cleanup(client);
  if (status != 200 || length <= 0) {
    ESP_LOGE("UpdateManager", "Manager answered %s with status %d and Content-Length %lld.", url.c_str(), status, length);
    return ESP_ERR_INVALID_RESPONSE;
  }

  *file_size = length;
  return ESP_OK;
}

esp_err_t UpdateManager::_open_tft_stream_with_retries(const std::string &url, uint64_t offset, uint64_t file_size, esp_http_client_handle_t *client) {
  for (int attempt = 1; attempt <= GUI_UPDATE_DOWNLOAD_ATTEMPTS; attempt++) {
    if (UpdateManager::_open_tft_stream(url, offset, file_size, client) == ESP_OK) {
      return ESP_OK;
    }
    ESP_LOGW("UpdateManager", "Could not open the TFT download (attempt %d/%d).", attempt, GUI_UPDATE_DOWNLOAD_ATTEMPTS);
    vTaskDelay(GUI_UPDATE_RETRY_DELAY);
  }
  return ESP_ERR_TIMEOUT;
}

esp_err_t UpdateManager::_get_gui_md5(const std::string &url, int attempts, std::string *md5) {
  std::vector<uint8_t> data;
  for (int attempt = 1; attempt <= attempts; attempt++) {
    if (UpdateManager::_download_data(&data, url.c_str(), -1, -1) == ESP_OK) {
      std::string text((char *)data.data(), data.size());
      // A checksum is 32 hex digits; anything else is not one, whatever the status code said.
      if (text.size() == 32 && text.find_first_not_of("0123456789abcdefABCDEF") == std::string::npos) {
        *md5 = text;
        return ESP_OK;
      }
      ESP_LOGE("UpdateManager", "Manager sent %zu bytes that are not an md5 checksum.", text.size());
    }
    ESP_LOGE("UpdateManager", "Failed to get the GUI md5 checksum from the manager (attempt %d/%d).", attempt, attempts);
    vTaskDelay(GUI_UPDATE_RETRY_DELAY);
  }
  return ESP_ERR_TIMEOUT;
}

void UpdateManager::_reset_nextion_update_position() {
  UpdateManager::_nextion_update_current_offset = 0;
  UpdateManager::_nextion_update_next_chunk_size = 0;
  UpdateManager::_nextion_update_reset_http_client = false;
  UpdateManager::_nextion_update_bad_jump = false;
  UpdateManager::_nextion_update_awaiting_ack = true; // The display acknowledges the upload command first.
}

void UpdateManager::_abandon_gui_update(const char *reason) {
  // The display is in upload mode and will not show a GUI until it is power-cycled, and the stored
  // checksum is still the old one, so the manager will offer the update again.
  ESP_LOGE("UpdateManager", "Giving up on GUI update: %s. Rebooting without storing a new GUI checksum.", reason);
  vTaskDelay(pdMS_TO_TICKS(2000));
  StatusUpdateManager::reboot();
  vTaskDelete(NULL);
}

esp_err_t UpdateManager::_open_tft_stream(const std::string &url, uint64_t offset, uint64_t file_size, esp_http_client_handle_t *client) {
  esp_http_client_config_t config = {};
  config.url = url.c_str();
  config.cert_pem = NULL;
  config.keep_alive_enable = true;

  *client = esp_http_client_init(&config);
  if (*client == NULL) {
    ESP_LOGE("UpdateManager", "Failed to init HTTP client for %s.", url.c_str());
    return ESP_ERR_NOT_FINISHED;
  }

  // NOTE: RFC 7233 byte ranges are inclusive, so the correct end would be
  // (file_size - 1). However, the server-side implementation uses Python slice
  // notation data[start:end] (exclusive end), so it interprets the range end as
  // exclusive too. Both sides use the same non-standard convention and the
  // protocol works correctly as a result. Do not change this without a
  // coordinated fix to the server. See PR #12 for context.
  std::string range_header = "bytes=" + std::to_string(offset) + "-" + std::to_string(file_size);
  esp_err_t err = esp_http_client_set_header(*client, "Range", range_header.c_str());
  if (err == ESP_OK) {
    err = esp_http_client_open(*client, 0);
  }
  if (err != ESP_OK) {
    ESP_LOGE("UpdateManager", "Failed to request TFT %s: %s.", range_header.c_str(), esp_err_to_name(err));
    esp_http_client_cleanup(*client);
    return ESP_ERR_NOT_FINISHED;
  }

  // Whatever comes back is written to the display as TFT data from `offset` on, so it must be
  // exactly the rest of the file. The manager answers a range with 200 and just those bytes; a
  // standard server would send 206. Anything else (an error page, or the whole file from a
  // server that ignored Range) has the wrong status or length.
  int64_t length = esp_http_client_fetch_headers(*client);
  int status = esp_http_client_get_status_code(*client);
  if ((status != 200 && status != 206) || length != (int64_t)(file_size - offset)) {
    ESP_LOGE("UpdateManager", "Manager answered TFT %s with status %d and %lld bytes, expected %llu bytes.", range_header.c_str(), status, length, file_size - offset);
    esp_http_client_cleanup(*client);
    return ESP_ERR_INVALID_RESPONSE;
  }

  ESP_LOGI("UpdateManager", "Downloading TFT from offset %llu, %lld bytes.", offset, length);
  return ESP_OK;
}

esp_err_t UpdateManager::_http_event_handler(esp_http_client_event_t *event) {
  switch (event->event_id) {
  case HTTP_EVENT_ON_DATA: {
    if (!esp_http_client_is_chunked_response(event->client) && UpdateManager::_download_data_store != nullptr) {
      if (UpdateManager::_download_data_max_bytes != 0) {
        UpdateManager::_download_data_store->reserve(UpdateManager::_download_data_max_bytes);
        uint64_t bytes_left = UpdateManager::_download_data_max_bytes - UpdateManager::_download_data_store->size();
        UpdateManager::_download_data_store->insert(UpdateManager::_download_data_store->end(), (uint8_t *)event->data, (uint8_t *)event->data + (event->data_len > bytes_left ? bytes_left : event->data_len));
        if (UpdateManager::_download_data_store->size() >= UpdateManager::_download_data_max_bytes) {
          return ESP_OK;
        }
      } else {
        UpdateManager::_download_data_store->insert(UpdateManager::_download_data_store->end(), (uint8_t *)event->data, (uint8_t *)event->data + event->data_len);
      }
    } else {
      ESP_LOGE("UpdateManager", "Download data is chunked. Not supported!");
    }
    break;
  }

  default:
    break;
  }
  return ESP_OK;
}

bool UpdateManager::_start_update_task(TaskFunction_t task, const char *name) {
  constexpr uint32_t stack_size = 8192;
  if (xTaskCreatePinnedToCore(task, name, stack_size, NULL, 2, &UpdateManager::_current_update_task, 1) != pdPASS) [[unlikely]] {
    UpdateManager::_current_update_task = NULL;
    ESP_LOGE("UpdateManager", "Failed to create the %s task (%lu-byte stack): %u bytes of internal RAM free, largest free block %u bytes.", name,
             (unsigned long)stack_size, (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL), (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    return false;
  }
  return true;
}

void UpdateManager::_mqtt_message_handler(const mqtt::Message &message, void *context) {
  // TODO: Move all "command topic listening" to a separate "CommandManager" or something like that.
  if (message.payload.empty()) {
    return;
  }

  const char *text = reinterpret_cast<const char *>(message.payload.data());
  nlohmann::json json = parse_json(text, text + message.payload.size());
  if (json.is_discarded()) {
    ESP_LOGW("UpdateManager", "Failed to parse payload as JSON.");
    // Failed to parse as JSON
    return;
  }

  if (json.contains("command") && json["command"].is_string()) {
    std::string command_string = json["command"];

#ifdef NSPM_REPARTITION
    // No partition table verifies: the panel would not boot again. PanelRestart::restart() waits in that case, which
    // must not happen on this task, or the command that retries the table write could not arrive.
    if (PanelRestart::hold && (command_string == "reboot" || command_string == "firmware_update" || command_string == "firmware_update_force")) {
      ESP_LOGE("UpdateManager", "Ignoring %s: the partition table does not verify, so the panel must not restart.", command_string.c_str());
      return;
    }
#endif
    if (command_string.compare("reboot") == 0) { // TODO: Move to some place more fitting.
      ESP_LOGI("UpdateManager", "Received command to reboot. Will reboot NSPanel.");
      if (xTaskCreatePinnedToCore(UpdateManager::_task_reboot, "reboot", 4096, NULL, 2, NULL, 1) != pdPASS) [[unlikely]] {
        ESP_LOGE("UpdateManager", "Failed to create the reboot task. Restarting without the status report.");
        PanelRestart::restart();
      }
    } else if (command_string.compare("firmware_update") == 0 || command_string.compare("firmware_update_force") == 0) {
      // Subscribed before registering, so this can come before a register_accept says where the manager is.
      if (UpdateManager::_current_update_task != NULL) {
        ESP_LOGW("UpdateManager", "Ignoring %s: an update is already in progress.", command_string.c_str());
      } else if (NSPM_ConfigManager::get_manager_address().empty()) {
        ESP_LOGE("UpdateManager", "Cannot start firmware update: manager address not yet known.");
      } else {
        UpdateManager::_force_update = command_string.compare("firmware_update_force") == 0;
        if (!UpdateManager::_start_update_task(UpdateManager::update_firmware, "update_firmware")) {
          // The next firmware_update must not inherit a force it did not ask for.
          UpdateManager::_force_update = false;
        }
      }
    } else if (command_string.compare("tft_update") == 0) {
      if (UpdateManager::_current_update_task != NULL) {
        ESP_LOGW("UpdateManager", "Ignoring tft_update: an update is already in progress.");
      } else if (!Nextion::present()) {
        ESP_LOGW("UpdateManager", "Ignoring TFT update: this board has no Nextion display.");
      } else if (NSPM_ConfigManager::get_manager_address().empty()) {
        ESP_LOGE("UpdateManager", "Cannot start TFT update: manager address not yet known.");
      } else {
        UpdateManager::_start_update_task(UpdateManager::update_gui, "update_gui");
      }
    } else if (command_string.compare("lvgl_tap") == 0) {
      // {"command": "lvgl_tap", "x": 160, "y": 20, "hold_ms": 100}: a tap at x,y (screen coordinates)
      // through the LVGL touch path, as if the display reported it. For testing without a finger.
      int x = json.contains("x") && json["x"].is_number_integer() ? json["x"].get<int>() : -1;
      int y = json.contains("y") && json["y"].is_number_integer() ? json["y"].get<int>() : -1;
      int hold = json.contains("hold_ms") && json["hold_ms"].is_number_integer() ? json["hold_ms"].get<int>() : 100;
      if (!LvglRenderer::is_active()) {
        ESP_LOGW("UpdateManager", "lvgl_tap ignored: LVGL is not the active UI.");
      } else if (x >= 0 && y >= 0 && x < LvglRenderer::width() && y < LvglRenderer::height()) {
        ESP_LOGI("UpdateManager", "Tap at %d,%d for %d ms.", x, y, hold);
        // "x2", "y2": a swipe to there instead, in ten moves over hold_ms.
        int x2 = json.contains("x2") && json["x2"].is_number_integer() ? json["x2"].get<int>() : x;
        int y2 = json.contains("y2") && json["y2"].is_number_integer() ? json["y2"].get<int>() : y;
        x2 = std::clamp(x2, 0, LvglRenderer::width() - 1);
        y2 = std::clamp(y2, 0, LvglRenderer::height() - 1);
        hold = std::clamp(hold, 20, 5000);
        LvglRenderer::inject_touch(true, x, y);
        for (int step = 1; step <= 10; step++) {
          vTaskDelay(pdMS_TO_TICKS(hold / 10));
          if (x2 != x || y2 != y) {
            LvglRenderer::inject_touch(true, x + (x2 - x) * step / 10, y + (y2 - y) * step / 10);
          }
        }
        LvglRenderer::inject_touch(false, x2, y2);
      } else {
        ESP_LOGW("UpdateManager", "lvgl_tap needs x and y on the screen.");
      }
#if defined(NSPM_QEMU)
    } else if (command_string.compare("lvgl_stall") == 0) {
      // {"command": "lvgl_stall", "ms": 1500}: the GUI task sleeps that long, as if it were busy drawing (QEMU builds
      // only: the race tests stall it to get touches and page changes in front of it in a known order). Returns at once.
      const int ms = json.contains("ms") && json["ms"].is_number_integer() ? std::clamp(json["ms"].get<int>(), 0, 10000) : 0;
      if (LvglRenderer::is_active() && !LvglRenderer::post([ms]() { vTaskDelay(pdMS_TO_TICKS(ms)); })) {
        ESP_LOGW("UpdateManager", "lvgl_stall dropped: the GUI task's queue is full.");
      }
    } else if (command_string.compare("alloc_fail") == 0) {
      // {"command": "alloc_fail", "size": 4194304}: one internal allocation of that size, which fails (QEMU builds only:
      // the alloc failure test checks the counters). The caps are MALLOC_CAP_INTERNAL, or MALLOC_CAP_SPIRAM with "psram": true.
      const size_t size = json.contains("size") && json["size"].is_number_unsigned() ? json["size"].get<size_t>() : 0;
      const bool psram = json.contains("psram") && json["psram"].is_boolean() && json["psram"].get<bool>();
      AllocFailMonitor::force_failure_for_test(size, psram ? MALLOC_CAP_SPIRAM : MALLOC_CAP_INTERNAL);
    } else if (command_string.compare("button_press") == 0) {
      // {"command": "button_press", "button": 1|2, "hold_ms": 100, "edge": "down"|"up"}: the press of that physical button,
      // queued as a PRESS_DOWN and a PRESS_UP stamped hold_ms later, or just one edge (QEMU builds only: the rig has none).
      ButtonManager::press_for_test(json.contains("button") && json["button"].is_number_integer() ? (uint8_t)json["button"].get<int>() : 0,
                                    json.contains("hold_ms") && json["hold_ms"].is_number_unsigned() ? json["hold_ms"].get<uint32_t>() : 100,
                                    json.contains("edge") && json["edge"].is_string() && !json["edge"].get<std::string>().empty() ? json["edge"].get<std::string>()[0] : 0);
#endif
#if defined(BOARD_CUSTOM)
    } else if (command_string.compare("voice_record") == 0) {
      // {"command": "voice_record", "action": "start"|"stop"|"cancel", "seconds": 5}: the voice recorder's test
      // trigger (see docs/VOICE_RECORDER.md). "start" with "seconds" records that long and sends.
      const std::string action = json.contains("action") && json["action"].is_string() ? json["action"].get<std::string>() : "";
      const int seconds = json.contains("seconds") && json["seconds"].is_number_integer() ? json["seconds"].get<int>() : 0;
      VoiceRecorder::handle_command(action.c_str(), seconds);
    } else if (command_string.compare("speaker") == 0) {
      // {"command": "speaker", "earcon": "started"|"sent"|"failed"}, {"command": "speaker", "hz": 1000, "ms": 300,
      // "level": 50} or {"command": "speaker", "action": "stop"}, each with an optional "volume" (0-100): the
      // speaker's test trigger (docs/CUSTOM_PCB.md, "Speaker").
      auto text = [&json](const char *key) { return json.contains(key) && json[key].is_string() ? json[key].get<std::string>() : std::string(); };
      auto number = [&json](const char *key, int otherwise) { return json.contains(key) && json[key].is_number_integer() ? json[key].get<int>() : otherwise; };
      Speaker::handle_command(text("earcon").c_str(), number("hz", 0), number("ms", 0), number("level", 0), number("volume", -1), text("action").c_str());
#endif
    } else if (command_string.compare("lvgl_repaint") == 0) {
      // {"command": "lvgl_repaint"}: send the whole screen to the display again, rebuilding nothing.
      // Pixels the display got wrong go away; pixels LVGL draws wrong come back (see the LVGL
      // screenshot too). Logs "Repainted the whole screen" when done.
      if (!LvglRenderer::is_active()) {
        ESP_LOGW("UpdateManager", "lvgl_repaint ignored: LVGL is not the active UI.");
      } else {
        ESP_LOGI("UpdateManager", "Repainting the whole screen.");
        LvglRenderer::repaint();
      }
    } else if (command_string.compare("lvgl_background") == 0) {
      // {"command": "lvgl_background", "preset": "ocean"}: the page background with LVGL as the UI
      // ("none" for the plain look). Saved, applied at once and reported (LvglLook); a repeat does nothing.
      if (json.contains("preset") && json["preset"].is_string()) {
        LvglLook::command_background(json["preset"].get<std::string>());
      }
    } else if (command_string.compare("lvgl_theme") == 0) {
      // {"command": "lvgl_theme", "theme": "grey"}: the colours with LVGL as the UI: "auto" (the
      // background preset's own, dark without one), "dark", "grey" ("light" too), "ocean", "dusk", "aurora",
      // "peaks", "vesuvius" or "parthenon". Saved, applied at once and reported (LvglLook); a repeat does nothing.
      if (json.contains("theme") && json["theme"].is_string()) {
        LvglLook::command_theme(json["theme"].get<std::string>());
      }
    } else if (command_string.compare("lvgl_ui") == 0) {
      // {"command": "lvgl_ui", "enable": false} switched older firmware to the HMI pages. There are none any
      // more, so it would only blank the screen: the TFT alone decides the UI (LvglUi::init()).
      ESP_LOGW("UpdateManager", "The lvgl_ui command is no longer supported; ignored.");
    } else if (command_string.compare("loop_watchdog") == 0) {
      // {"command": "loop_watchdog", "enable": true}: log every task's backtrace if the default event loop
      // stops dispatching (EventLoopWatchdog). Off by default. Saved and applied at once, no reboot; a repeat
      // of the current state does nothing. Without "enable" it logs the current state.
      if (json.contains("enable") && json["enable"].is_boolean()) {
        bool enable = json["enable"].get<bool>();
        if (enable != ConfigManager::loop_watchdog) {
          ConfigManager::loop_watchdog = enable;
          ESP_LOGI("UpdateManager", "loop_watchdog set to %s.", enable ? "true" : "false");
          ConfigManager::save_config(CONFIG_SAVE_BY_COMMAND);
          EventLoopWatchdog::set_enabled(enable);
        } else {
          ESP_LOGI("UpdateManager", "loop_watchdog is already %s.", enable ? "true" : "false");
        }
      } else {
        ESP_LOGI("UpdateManager", "loop_watchdog is %s.", ConfigManager::loop_watchdog ? "true" : "false");
      }
#ifdef NSPM_REPARTITION
    } else if (command_string.compare("repartition") == 0) {
      // {"command": "repartition", "layout": "v2"}: arms the partition converter for the next boot ("none" disarms). Only
      // here, on the MAC command topic: nothing subscribes the name topic any more. Repartition builds only.
      std::string layout = json.contains("layout") && json["layout"].is_string() ? json["layout"].get<std::string>() : "";
      Converter::arm_command(layout.c_str());
#endif
    } else if (command_string.compare("register_accept") == 0) {
      // Handled by NSPM_ConfigManager, which also listens on this topic.
    } else {
      ESP_LOGW("UpdateManager", "Unknown command: %s", command_string.c_str());
    }
  }
}

void UpdateManager::_task_reboot(void *param) {
  InterfaceManager::hold_screen_for_reboot();
  LoadingPage::show();
  LoadingPage::set_loading_text("Rebooting");
  LoadingPage::set_secondary_text("");
  StatusUpdateManager::reboot(); // Does not return.
}

void UpdateManager::_nextion_event_handler(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data) {
  if ((event_id == nextion_event_t::UPDATE_READY_FOR_NEXT_CHUNK || event_id == nextion_event_t::UPDATE_JUMP_TO_OFFSET) &&
      !UpdateManager::_nextion_update_awaiting_ack.exchange(false)) {
    // One reply per chunk written (and one for the upload command). A second one would move the
    // offset past a chunk the display never got.
    ESP_LOGW("UpdateManager", "Ignoring an extra acknowledgement from the Nextion display.");
    return;
  }
  switch (event_id) {
  case nextion_event_t::UPDATE_READY_FOR_NEXT_CHUNK: {
    UpdateManager::_nextion_update_current_offset += UpdateManager::_nextion_update_next_chunk_size;
    xTaskNotifyGive(UpdateManager::_current_update_task);
    break;
  }

  case nextion_event_t::UPDATE_JUMP_TO_OFFSET: {
    size_t *jump_offset = (size_t *)event_data;
    if (*jump_offset >= UpdateManager::_nextion_update_file_size) {
      // Nothing to send from there. update_gui() gives up when it wakes.
      ESP_LOGE("UpdateManager", "Nextion display asked to jump to %zu, past the end of the %llu-byte TFT file.", *jump_offset, UpdateManager::_nextion_update_file_size);
      UpdateManager::_nextion_update_bad_jump = true;
    } else if (*jump_offset > 0) { // If set to zero, continue and treat it as a 0x05 as 0 means "continue and do not jump"
      UpdateManager::_nextion_update_current_offset = *jump_offset;
      UpdateManager::_nextion_update_reset_http_client = true; // We jumped in file. Reset HTTP client and reconnect with correct "Range"-header set.
    } else {
      UpdateManager::_nextion_update_current_offset += UpdateManager::_nextion_update_next_chunk_size;
    }
    ESP_LOGI("UpdateManager", "Received instruction from Nextion display to jump to %zu TFT file offset.", *jump_offset);
    xTaskNotifyGive(UpdateManager::_current_update_task);
    break;
  }

  default:
    break;
  }
}

esp_err_t UpdateManager::_update_firmware_ota() {
  // Firmware download URL
  std::string firmware_download_url = "http://";
  firmware_download_url.append(NSPM_ConfigManager::get_manager_address());
  firmware_download_url.append(":");
  firmware_download_url.append(std::to_string(NSPM_ConfigManager::get_manager_port()));
  firmware_download_url.append("/download_firmware?model=");
  firmware_download_url.append(NSPM_ConfigManager::BOARD_MODEL);

  // Send event that we actually started with firmware update
  esp_event_post(UPDATEMANAGER_EVENT, updatemanager_event_t::FIRMWARE_UPDATE_STARTED, NULL, 0, pdMS_TO_TICKS(500));

  FirmwareUpdateTiming timing = {};
  int64_t phase_start_us = esp_timer_get_time();
  const esp_partition_t *partition = esp_ota_get_next_update_partition(NULL);
  size_t firmware_size = 0;
  if (partition == NULL) {
    ESP_LOGE("UpdateManager", "No OTA partition to write the new firmware to.");
    return UpdateManager::_firmware_ota_failed(NULL, NULL, NULL);
  }
  if (UpdateManager::_get_remote_file_size(firmware_download_url, &firmware_size) != ESP_OK) {
    return UpdateManager::_firmware_ota_failed(NULL, NULL, NULL);
  }
  if (firmware_size > partition->size) {
    ESP_LOGE("UpdateManager", "The new firmware (%zu bytes) does not fit in %s (%lu bytes).", firmware_size, partition->label, (unsigned long)partition->size);
    return UpdateManager::_firmware_ota_failed(NULL, NULL, NULL);
  }
  ESP_LOGI("UpdateManager", "Will update firmware from %s. Remote file size: %zu bytes.", firmware_download_url.c_str(), firmware_size);

  // Erase before opening the download: erasing stalls everything else (both cores wait while the
  // flash erases), and a download left idle that long can be dropped by the manager. Erasing as the
  // data arrives, as esp_https_ota does by default, stalls the download once per 4 KB sector instead.
  // 64 KB block erases are the fastest per byte. Each stalls both cores for ~250 ms, but needs no pause
  // after it: this task runs at priority 2, so anything above it runs as soon as the erase returns, and
  // esp_flash yields a tick before the next erase (CONFIG_SPI_FLASH_YIELD_DURING_ERASE), so the idle
  // task runs too.
  // It only touches the inactive slot, which is unusable as soon as its first sector is erased anyway.
  const size_t erase_size = (firmware_size + partition->erase_size - 1) / partition->erase_size * partition->erase_size;
  for (size_t offset = 0; offset < erase_size; offset += FIRMWARE_ERASE_STEP) {
    esp_err_t err = esp_partition_erase_range(partition, offset, std::min(FIRMWARE_ERASE_STEP, erase_size - offset));
    if (err != ESP_OK) {
      ESP_LOGE("UpdateManager", "Failed to erase %s at offset %zu: %s", partition->label, offset, esp_err_to_name(err));
      return UpdateManager::_firmware_ota_failed(NULL, NULL, NULL);
    }
  }
  timing.phase_ms[PanelMetrics::FIRMWARE_PHASE_ERASE] = ms_since(phase_start_us);
  ESP_LOGI("UpdateManager", "Erased %zu bytes of %s for the new firmware in %lu ms.", erase_size, partition->label, (unsigned long)timing.phase_ms[PanelMetrics::FIRMWARE_PHASE_ERASE]);

  // Resuming at offset 0 of an erased range is a begin that does not erase again. (esp_ota_begin()
  // differs only by the erase and, with rollback enabled, which it is not, an otadata reset.)
  esp_ota_handle_t ota_handle = 0;
  esp_err_t err = esp_ota_resume(partition, erase_size, 0, &ota_handle);
  if (err != ESP_OK) {
    ESP_LOGE("UpdateManager", "esp_ota_resume failed: %s", esp_err_to_name(err));
    return UpdateManager::_firmware_ota_failed(NULL, NULL, NULL);
  }

  // Internal RAM: esp_flash_write() copies a PSRAM source 32 bytes at a time instead of programming whole pages.
  uint8_t *buffer = (uint8_t *)heap_caps_malloc(FIRMWARE_DOWNLOAD_BUFFER_SIZE, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  if (buffer == NULL) {
    ESP_LOGE("UpdateManager", "No memory for a %zu-byte firmware download buffer.", FIRMWARE_DOWNLOAD_BUFFER_SIZE);
    return UpdateManager::_firmware_ota_failed(&ota_handle, NULL, NULL);
  }

  phase_start_us = esp_timer_get_time();
  esp_http_client_config_t http_config = {};
  http_config.url = firmware_download_url.c_str();
  http_config.cert_pem = NULL;
  http_config.keep_alive_enable = true;
  esp_http_client_handle_t client = esp_http_client_init(&http_config);
  if (client == NULL) {
    ESP_LOGE("UpdateManager", "Failed to init HTTP client for %s.", firmware_download_url.c_str());
    return UpdateManager::_firmware_ota_failed(&ota_handle, NULL, buffer);
  }
  err = esp_http_client_open(client, 0);
  if (err != ESP_OK) {
    ESP_LOGE("UpdateManager", "Failed to open %s: %s", firmware_download_url.c_str(), esp_err_to_name(err));
    return UpdateManager::_firmware_ota_failed(&ota_handle, client, buffer);
  }
  int64_t length = esp_http_client_fetch_headers(client);
  int status = esp_http_client_get_status_code(client);
  if (status != 200 || length != (int64_t)firmware_size) {
    // A different length means the manager's file changed since the size was asked for.
    ESP_LOGE("UpdateManager", "Manager answered the firmware download with status %d and %lld bytes, expected %zu bytes.", status, length, firmware_size);
    return UpdateManager::_firmware_ota_failed(&ota_handle, client, buffer);
  }
  timing.phase_ms[PanelMetrics::FIRMWARE_PHASE_CONNECT] = ms_since(phase_start_us);

  phase_start_us = esp_timer_get_time();
  size_t written = 0;
  int64_t last_progress_update_ms = 0;
  while (written < firmware_size) {
    int read = esp_http_client_read(client, (char *)buffer, std::min(FIRMWARE_DOWNLOAD_BUFFER_SIZE, firmware_size - written));
    if (read <= 0) {
      // 0 is the connection closing early, negative an error (a timeout included: esp_http_client
      // already waited timeout_ms for data).
      ESP_LOGE("UpdateManager", "Firmware download stopped after %zu of %zu bytes (read returned %d, errno %d).", written, firmware_size, read, esp_http_client_get_errno(client));
      return UpdateManager::_firmware_ota_failed(&ota_handle, client, buffer);
    }
    err = esp_ota_write(ota_handle, buffer, read);
    if (err != ESP_OK) {
      ESP_LOGE("UpdateManager", "Failed to write firmware at offset %zu: %s", written, esp_err_to_name(err));
      return UpdateManager::_firmware_ota_failed(&ota_handle, client, buffer);
    }
    written += read;

    int64_t now_ms = esp_timer_get_time() / 1000;
    if (now_ms - last_progress_update_ms > 250) {
      float progress = std::round((double)written * 100 / firmware_size);
      // A helper task: never wait on the default loop's queue (CLAUDE.md, section 3). A dropped
      // progress event is harmless, the next one comes 250 ms later.
      esp_event_post(UPDATEMANAGER_EVENT, updatemanager_event_t::FIRMWARE_UPDATE_PROGRESS, &progress, sizeof(progress), 0);
      last_progress_update_ms = now_ms;
    }
  }
  timing.phase_ms[PanelMetrics::FIRMWARE_PHASE_TRANSFER] = ms_since(phase_start_us);
  esp_http_client_cleanup(client);
  heap_caps_free(buffer);

  phase_start_us = esp_timer_get_time();
  err = esp_ota_end(ota_handle); // Verifies the image (header, chip, hash) and frees the handle, also on failure.
  if (err == ESP_OK) {
    err = esp_ota_set_boot_partition(partition);
  }
  timing.phase_ms[PanelMetrics::FIRMWARE_PHASE_FINISH] = ms_since(phase_start_us);
  if (err != ESP_OK) {
    ESP_LOGE("UpdateManager", "Firmware OTA update failed: %s", esp_err_to_name(err));
    return UpdateManager::_firmware_ota_failed(NULL, NULL, NULL);
  }

  timing.image_bytes = firmware_size;
  ESP_LOGI("UpdateManager", "Firmware update timing: erase %lu ms, connect %lu ms, transfer %lu ms, finish %lu ms, %lu bytes.",
           (unsigned long)timing.phase_ms[PanelMetrics::FIRMWARE_PHASE_ERASE], (unsigned long)timing.phase_ms[PanelMetrics::FIRMWARE_PHASE_CONNECT],
           (unsigned long)timing.phase_ms[PanelMetrics::FIRMWARE_PHASE_TRANSFER], (unsigned long)timing.phase_ms[PanelMetrics::FIRMWARE_PHASE_FINISH],
           (unsigned long)timing.image_bytes);
  store_firmware_update_timing(timing);
  PanelMetrics::firmware_update_timed(timing.phase_ms, timing.image_bytes);
  esp_event_post(UPDATEMANAGER_EVENT, updatemanager_event_t::FIRMWARE_UPDATE_FINISHED, NULL, 0, pdMS_TO_TICKS(500));
  ESP_LOGI("UpdateManager", "Firmware OTA update successful.");
  return ESP_OK;
}

esp_err_t UpdateManager::_firmware_ota_failed(esp_ota_handle_t *ota_handle, esp_http_client_handle_t client, uint8_t *buffer) {
  if (client != NULL) {
    esp_http_client_cleanup(client);
  }
  if (buffer != NULL) {
    heap_caps_free(buffer);
  }
  if (ota_handle != NULL) {
    esp_ota_abort(*ota_handle);
  }
  esp_event_post(UPDATEMANAGER_EVENT, updatemanager_event_t::FIRMWARE_UPDATE_FAILED, NULL, 0, pdMS_TO_TICKS(500));
  return ESP_ERR_NOT_FINISHED;
}

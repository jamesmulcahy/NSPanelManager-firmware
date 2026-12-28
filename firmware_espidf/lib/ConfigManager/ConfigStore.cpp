#include "ConfigStore.hpp"
#include <esp_log.h>
#include <esp_partition.h>
#include <nvs.h>
#include <nvs_flash.h>
#include <stdlib.h>
#include <string.h>

// Never log the config: it holds the Wi-Fi and MQTT credentials.
static const char *TAG = "ConfigStore";
static const char *PARTITION = "nvs_cfg";
static const char *NAMESPACE = "nspm";
static const char *KEY_CONFIG = "config";
static const char *KEY_ADOPT = "adopt";

static bool s_nvs = false;
static esp_err_t s_cfg_init = ESP_ERR_INVALID_STATE; // nvs_flash_init_partition("nvs_cfg"), once nvs_cfg is the store

using Status = ConfigStorePlan::ReadStatus;

static esp_err_t open_cfg(nvs_open_mode_t mode, nvs_handle_t *handle) {
  if (s_cfg_init != ESP_OK) {
    return s_cfg_init;
  }
  return nvs_open_from_partition(PARTITION, NAMESPACE, mode, handle);
}

// The main NVS. READONLY on a namespace that does not exist is ESP_ERR_NVS_NOT_FOUND.
static esp_err_t open_main(nvs_open_mode_t mode, nvs_handle_t *handle) {
  return nvs_open(NAMESPACE, mode, handle);
}

static Status read_blob(nvs_handle_t handle, char **buffer, size_t *length) {
  size_t size = 0;
  esp_err_t err = nvs_get_blob(handle, KEY_CONFIG, NULL, &size);
  if (err == ESP_ERR_NVS_NOT_FOUND) {
    return Status::MISSING;
  }
  if (err != ESP_OK || size == 0) {
    return Status::UNREADABLE;
  }
  char *data = (char *)malloc(size + 1);
  if (data == NULL) {
    return Status::UNREADABLE;
  }
  if (nvs_get_blob(handle, KEY_CONFIG, data, &size) != ESP_OK) {
    free(data);
    return Status::UNREADABLE;
  }
  data[size] = '\0';
  *buffer = data;
  *length = size;
  return Status::OK;
}

static bool marker_set() {
  nvs_handle_t handle;
  if (open_main(NVS_READONLY, &handle) != ESP_OK) {
    return false;
  }
  uint8_t value = 0;
  bool set = nvs_get_u8(handle, KEY_ADOPT, &value) == ESP_OK && value == 1;
  nvs_close(handle);
  return set;
}

static esp_err_t clear_marker() {
  nvs_handle_t handle;
  esp_err_t err = open_main(NVS_READWRITE, &handle);
  if (err != ESP_OK) {
    return err;
  }
  err = nvs_erase_key(handle, KEY_ADOPT);
  if (err == ESP_OK) {
    err = nvs_commit(handle);
  } else if (err == ESP_ERR_NVS_NOT_FOUND) {
    err = ESP_OK;
  }
  nvs_close(handle);
  return err;
}

static esp_err_t put_config(nvs_handle_t handle, const std::string &content) {
  esp_err_t err = nvs_set_blob(handle, KEY_CONFIG, content.data(), content.size());
  return err == ESP_OK ? nvs_commit(handle) : err;
}

// Step 9. Any power cut leaves the marker set, so the next boot does all of it again.
static void adopt(const esp_partition_t *partition) {
  char *staged = NULL;
  size_t staged_length = 0;
  nvs_handle_t main_handle;
  Status staged_status = Status::UNREADABLE;
  if (open_main(NVS_READONLY, &main_handle) == ESP_OK) {
    staged_status = read_blob(main_handle, &staged, &staged_length);
    nvs_close(main_handle);
  }
  if (!ConfigStorePlan::adopt_has_source(staged_status == Status::OK)) {
    if (staged_status == Status::MISSING) {
      // Nothing to copy (a factory reset took the fallback away): the marker means nothing now.
      ESP_LOGW(TAG, "Adoption: nothing staged. Clearing the marker.");
      clear_marker();
    } else {
      ESP_LOGE(TAG, "Adoption: staged config unreadable.");
    }
    s_cfg_init = nvs_flash_init_partition(PARTITION);
    return;
  }

  ESP_LOGI(TAG, "Adopting the config into nvs_cfg.");
  nvs_flash_deinit_partition(PARTITION);
  esp_err_t err = esp_partition_erase_range(partition, 0, partition->size);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "Adoption: erase failed: %s.", esp_err_to_name(err));
  }
  s_cfg_init = nvs_flash_init_partition(PARTITION);

  bool written = false;
  bool matches = false;
  nvs_handle_t cfg;
  if (err == ESP_OK && open_cfg(NVS_READWRITE, &cfg) == ESP_OK) {
    written = nvs_set_blob(cfg, KEY_CONFIG, staged, staged_length) == ESP_OK && nvs_commit(cfg) == ESP_OK;
    char *back = NULL;
    size_t back_length = 0;
    if (written && read_blob(cfg, &back, &back_length) == Status::OK) {
      matches = back_length == staged_length && memcmp(back, staged, staged_length) == 0;
    }
    free(back);
    nvs_close(cfg);
  }
  free(staged);

  if (ConfigStorePlan::adopt_complete(written, matches)) {
    if (clear_marker() == ESP_OK) {
      ESP_LOGI(TAG, "Adopted the config into nvs_cfg.");
    } else {
      ESP_LOGE(TAG, "Adoption: marker not cleared.");
    }
  } else {
    ESP_LOGE(TAG, "Adoption did not verify (%d, %d).", written, matches);
  }
}

void ConfigStore::init() {
  const esp_partition_t *partition = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_NVS, PARTITION);
  s_nvs = ConfigStorePlan::backend(partition != NULL) == ConfigStorePlan::Backend::NVS;
  if (!s_nvs) {
    return;
  }
  ESP_LOGI(TAG, "Config in the %s partition.", PARTITION);
  if (ConfigStorePlan::adopt(ConfigStorePlan::Backend::NVS, marker_set())) {
    adopt(partition);
    return;
  }
  s_cfg_init = nvs_flash_init_partition(PARTITION);
  if (s_cfg_init != ESP_OK) {
    ESP_LOGE(TAG, "nvs_cfg init failed: %s.", esp_err_to_name(s_cfg_init));
  }
}

bool ConfigStore::uses_nvs() {
  return s_nvs;
}

Status ConfigStore::read(ConfigStorePlan::Source source, char **buffer, size_t *length) {
  nvs_handle_t handle;
  esp_err_t err = source == ConfigStorePlan::Source::PRIMARY ? open_cfg(NVS_READONLY, &handle) : open_main(NVS_READONLY, &handle);
  if (err == ESP_ERR_NVS_NOT_FOUND) {
    return Status::MISSING; // the namespace does not exist yet
  }
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "Failed to open the config store: %s.", esp_err_to_name(err));
    return Status::UNREADABLE;
  }
  Status status = read_blob(handle, buffer, length);
  nvs_close(handle);
  return status;
}

esp_err_t ConfigStore::write(const std::string &content, bool user_asked) {
  if (s_cfg_init != ESP_OK && user_asked) {
    // The user is replacing a config nvs_cfg cannot hold: the only erase outside adoption.
    ESP_LOGW(TAG, "Erasing nvs_cfg on request.");
    const esp_partition_t *partition = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_NVS, PARTITION);
    nvs_flash_deinit_partition(PARTITION);
    if (partition != NULL && esp_partition_erase_range(partition, 0, partition->size) == ESP_OK) {
      s_cfg_init = nvs_flash_init_partition(PARTITION);
    }
  }
  nvs_handle_t handle;
  esp_err_t err = open_cfg(NVS_READWRITE, &handle);
  if (err != ESP_OK) {
    return err;
  }
  err = put_config(handle, content);
  nvs_close(handle);
  if (err != ESP_OK) {
    return err;
  }
  // Keep the fallback copy current. One read of nvs_cfg that fails at boot (no memory, say) makes the panel run on
  // the fallback, and the next save then writes that over nvs_cfg: an old copy would undo every change since.
  if (open_main(NVS_READWRITE, &handle) == ESP_OK) {
    err = put_config(handle, content);
    nvs_close(handle);
  } else {
    err = ESP_FAIL;
  }
  if (err != ESP_OK) {
    ESP_LOGW(TAG, "Fallback copy not updated."); // The config itself is saved.
  }
  if (marker_set()) {
    // nvs_cfg holds the newest config now: an adoption that is still pending would copy the older one over it.
    clear_marker();
  }
  return ESP_OK;
}

esp_err_t ConfigStore::discard_fallback() {
  if (!s_nvs) {
    return ESP_OK;
  }
  nvs_handle_t handle;
  esp_err_t err = open_main(NVS_READWRITE, &handle);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "Main nvs open failed: %s.", esp_err_to_name(err));
    return err;
  }
  // The marker first: with the copy gone, a marker left behind means nothing, but the other order could not.
  esp_err_t first = nvs_erase_key(handle, KEY_ADOPT);
  esp_err_t second = nvs_erase_key(handle, KEY_CONFIG);
  err = nvs_commit(handle);
  nvs_close(handle);
  if ((first != ESP_OK && first != ESP_ERR_NVS_NOT_FOUND) || (second != ESP_OK && second != ESP_ERR_NVS_NOT_FOUND) || err != ESP_OK) {
    ESP_LOGE(TAG, "Config copy not removed.");
    return ESP_FAIL;
  }
  return ESP_OK;
}

esp_err_t ConfigStore::stage_for_adoption(const std::string &json) {
  nvs_handle_t handle;
  esp_err_t err = open_main(NVS_READWRITE, &handle);
  if (err != ESP_OK) {
    return err;
  }
  err = put_config(handle, json);
  if (err == ESP_OK) {
    char *back = NULL;
    size_t back_length = 0;
    if (read_blob(handle, &back, &back_length) != Status::OK || back_length != json.size() || memcmp(back, json.data(), json.size()) != 0) {
      err = ESP_ERR_INVALID_CRC;
    }
    free(back);
  }
  if (err == ESP_OK) {
    err = nvs_set_u8(handle, KEY_ADOPT, 1);
  }
  if (err == ESP_OK) {
    err = nvs_commit(handle);
  }
  nvs_close(handle);
  return err;
}

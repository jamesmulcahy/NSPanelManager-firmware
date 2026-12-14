#pragma once
#include <ConfigStorePlan.hpp>
#include <esp_err.h>
#include <string>

// Where the config lives. Which store is used is decided once, in init(), by the partition table in flash:
//
//   * a partition labelled "nvs_cfg" (the v2 table): NVS, namespace "nspm", key "config" in that partition: one blob
//     holding the same serialised JSON that config.json holds. Every save also updates a fallback copy in the main NVS.
//   * none (the v1 table, today's panels, and custom_pcb): /littlefs/config.json, exactly as before. ConfigStore
//     then touches nothing: no NVS call, no partition write.
//
// The LittleFS file I/O stays in ConfigManager (its in-place rewrite relies on fclose() as the commit).
class ConfigStore {
public:
  // After nvs_flash_init(). Selects the store. On v2 it also runs the adoption (REPARTITION_PLAN.md step 9) if the main
  // NVS says so, and opens nvs_cfg. Never mounts LittleFS: app_main() does that when uses_nvs() is false.
  static void init();

  static bool uses_nvs();

  // Read one copy of the config. `*buffer` is malloc()ed, null-terminated, and the caller frees it.
  // OK: read. MISSING: no such blob. UNREADABLE: could not open, read or allocate.
  static ConfigStorePlan::ReadStatus read(ConfigStorePlan::Source source, char **buffer, size_t *length);

  // Replace the blob in nvs_cfg, then the fallback copy (failing to update only that is logged, not returned).
  // `user_asked`: the user is saving from the setup page, so if nvs_cfg could not be
  // initialised at boot, it is erased and set up again here (the only erase outside adoption). Clears a stale adoption
  // marker. Returns an ESP error, ESP_OK once the blob is committed.
  static esp_err_t write(const std::string &content, bool user_asked);

  // Factory reset: removes the fallback copy (and the marker) from the main NVS, so that old credentials cannot come back
  // if nvs_cfg is later unreadable. Does nothing when uses_nvs() is false. Never erases a partition.
  static esp_err_t discard_fallback();

  // For the converter (REPARTITION_PLAN.md phase D): copies `json` into the main NVS (namespace "nspm", key "config"),
  // reads it back and compares, and only then sets "adopt" = 1. The next boot on a v2 table adopts it. Normal builds do not
  // call it, so the linker drops it.
  static esp_err_t stage_for_adoption(const std::string &json);
};

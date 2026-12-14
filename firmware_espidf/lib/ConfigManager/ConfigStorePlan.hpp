#pragma once
#include <ConfigFileState.hpp>

// Where the panel keeps its config, and the decisions that depend on it, kept free of ESP-IDF headers so they can be
// built and tested on a host (test/host/config_store). ConfigStore does the flash I/O.
//
// v1 partition table (today's): /littlefs/config.json. v2 (REPARTITION_PLAN.md): no LittleFS, a 16 KB NVS partition
// labelled "nvs_cfg" holding one blob, and a read-only fallback copy of it in the main NVS.
class ConfigStorePlan {
public:
  enum class Backend {
    LITTLEFS, // config.json on the "spiffs" partition: exactly the behaviour of every build before v2.
    NVS,      // namespace "nspm", key "config" in the "nvs_cfg" partition.
  };

  // Chosen once at boot, by whether a partition labelled "nvs_cfg" exists.
  static Backend backend(bool nvs_cfg_partition_exists) { return nvs_cfg_partition_exists ? Backend::NVS : Backend::LITTLEFS; }

  // How reading one copy of the config went.
  enum class ReadStatus {
    OK,         // Read, and it parsed.
    MISSING,    // Not there (no key, or no file).
    UNREADABLE, // There, or the store could not be opened or read, or it did not parse.
  };

  enum class Source {
    NONE,     // Nothing was usable.
    PRIMARY,  // nvs_cfg.
    FALLBACK, // The copy in the main NVS.
  };

  struct LoadPlan {
    Source source;
    ConfigFileState::LoadOutcome outcome; // What ConfigFileState and app_main() make of the load.
    // The copy in nvs_cfg is not what the panel runs on: the next save must write it, even if the content is the
    // same as what was loaded.
    bool primary_is_stale;
  };

  // `fallback` is only read when the primary was not OK; pass UNREADABLE-free MISSING if it was not read.
  // A usable copy anywhere wins. With none: both missing is a new panel; anything unreadable leaves the panel in
  // setup mode without overwriting, as for config.json.
  static LoadPlan nvs_load_plan(ReadStatus primary, ReadStatus fallback);

  // Step 9: erase nvs_cfg and copy the config in from the main NVS. Only on v2 (a marker on v1 is ignored), and
  // only while the marker says so.
  static bool adopt(Backend backend, bool marker_set) { return backend == Backend::NVS && marker_set; }

  // The marker is set, but there is nothing staged to copy: clear the marker and carry on, without erasing nvs_cfg.
  static bool adopt_has_source(bool staged_config_present) { return staged_config_present; }

  // Whether the marker may be cleared: the copy was written, and reading it back gave exactly the staged bytes.
  static bool adopt_complete(bool copy_written, bool read_back_matches) { return copy_written && read_back_matches; }
};

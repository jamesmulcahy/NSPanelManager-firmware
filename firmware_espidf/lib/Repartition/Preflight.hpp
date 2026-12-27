#pragma once
#include "PartitionTable.hpp"
#include <cstddef>
#include <cstdint>

namespace repartition {

enum class RunningSlot : uint8_t { kOta0, kOta1, kOther };

// What the firmware observed about the panel. The firmware gathers these; preflight() only decides.
struct PreflightFacts {
  // Check 1: a sonoff board with exactly 4 MB of flash (esp_flash_get_physical_size()).
  bool board_is_sonoff;
  uint32_t physical_flash_bytes;

  // Check 2: the whole 4 KB sector read from 0x8000.
  const uint8_t* table_sector;
  size_t table_sector_bytes;

  // Check 3: the flash size nibble of the bootloader image header (byte 3, high four bits: 2 is 4 MB, 3 is 8 MB).
  bool bootloader_header_read;
  uint8_t bootloader_flash_size_code;

  // Check 4.
  bool flash_encryption_enabled;
  bool secure_boot_enabled;

  // Check 5: the image that is running now must be good and fit every slot of both layouts.
  RunningSlot running_slot;
  bool running_image_valid;
  uint32_t running_image_bytes;

  // Check 6: the config must have come from config.json this boot (not defaults), and the main nvs must have room
  // for it. The caller works out how many bytes of nvs the copy needs, overheads included.
  bool config_loaded_from_file;
  uint32_t nvs_free_bytes;
  uint32_t config_nvs_bytes_needed;
};

enum class PreflightVerdict : uint8_t {
  kGo,             // Convert now.
  kHopToOta0First, // All checks pass but the panel runs from ota_1: copy to ota_0 and reboot, then convert.
  kRefused,        // See the reason. Nothing has been changed.
};

enum class RefusalReason : uint8_t {
  kNone,
  kBoardNotSonoff,             // Check 1
  kFlashNot4MB,                // Check 1
  kTableNotKnownV1,            // Check 2: not byte for byte the v1 sector (includes a missing MD5 entry)
  kBootloaderFlashSizeTooSmall, // Check 3 (also an unread or unknown header)
  kFlashEncryption,            // Check 4
  kSecureBoot,                 // Check 4
  kRunningSlotUnknown,         // Check 5: neither ota_0 nor ota_1
  kRunningImageInvalid,        // Check 5
  kRunningImageTooLarge,       // Check 5
  kConfigNotFromFile,          // Check 6
  kNvsNoRoom,                  // Check 6
};

struct PreflightResult {
  PreflightVerdict verdict;
  RefusalReason reason; // kNone unless refused
};

// Runs checks 1 to 6 in order and stops at the first that fails. `md5` is only used to build the known v1 sector.
PreflightResult preflight(const PreflightFacts& facts, Md5Fn md5);

// A short stable name for a log line, for example "table_not_known_v1".
const char* refusal_name(RefusalReason reason);

// The largest image that fits every app slot of v1 and v2: the smaller of the smallest slot in each.
uint32_t smallest_app_slot_bytes();

} // namespace repartition

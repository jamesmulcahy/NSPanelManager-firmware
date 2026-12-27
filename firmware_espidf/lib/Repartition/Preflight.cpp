#include "Preflight.hpp"
#include <cstring>

namespace repartition {

namespace {

constexpr uint32_t kFourMB = 0x400000;
constexpr uint8_t kHeaderCode4MB = 2;
constexpr uint8_t kHeaderCodeMax = 7; // 128 MB; anything above is not a size we know.

uint32_t smallest_app_slot_in(const Layout& layout) {
  uint32_t smallest = 0xFFFFFFFFu;
  for (size_t i = 0; i < layout.count; i++) {
    if (layout.entries[i].type == kTypeApp && layout.entries[i].size < smallest) {
      smallest = layout.entries[i].size;
    }
  }
  return smallest;
}

// True only if the sector is the v1 table, its MD5 entry, and then nothing but erased flash. Byte for byte, so a
// table that merely has the same partitions, or lacks the MD5 entry, does not pass.
bool sector_is_v1(const PreflightFacts& facts, Md5Fn md5) {
  if (facts.table_sector == nullptr || facts.table_sector_bytes != kSectorBytes) {
    return false;
  }
  uint8_t expected[kMaxTableBytes];
  const size_t used = encode_table(layout_v1(), md5, expected, sizeof(expected));
  if (used == 0 || memcmp(facts.table_sector, expected, used) != 0) {
    return false;
  }
  for (size_t i = used; i < kSectorBytes; i++) {
    if (facts.table_sector[i] != 0xFF) {
      return false;
    }
  }
  return true;
}

PreflightResult refuse(RefusalReason reason) {
  return PreflightResult{PreflightVerdict::kRefused, reason};
}

} // namespace

uint32_t smallest_app_slot_bytes() {
  const uint32_t a = smallest_app_slot_in(layout_v1());
  const uint32_t b = smallest_app_slot_in(layout_v2());
  return a < b ? a : b;
}

PreflightResult preflight(const PreflightFacts& facts, Md5Fn md5) {
  // 1
  if (!facts.board_is_sonoff) {
    return refuse(RefusalReason::kBoardNotSonoff);
  }
  if (facts.physical_flash_bytes != kFourMB) {
    return refuse(RefusalReason::kFlashNot4MB);
  }
  // 2
  if (!sector_is_v1(facts, md5)) {
    return refuse(RefusalReason::kTableNotKnownV1);
  }
  // 3
  if (!facts.bootloader_header_read || facts.bootloader_flash_size_code < kHeaderCode4MB ||
      facts.bootloader_flash_size_code > kHeaderCodeMax) {
    return refuse(RefusalReason::kBootloaderFlashSizeTooSmall);
  }
  // 4
  if (facts.flash_encryption_enabled) {
    return refuse(RefusalReason::kFlashEncryption);
  }
  if (facts.secure_boot_enabled) {
    return refuse(RefusalReason::kSecureBoot);
  }
  // 5
  if (facts.running_slot != RunningSlot::kOta0 && facts.running_slot != RunningSlot::kOta1) {
    return refuse(RefusalReason::kRunningSlotUnknown);
  }
  if (!facts.running_image_valid) {
    return refuse(RefusalReason::kRunningImageInvalid);
  }
  if (facts.running_image_bytes == 0 || facts.running_image_bytes > smallest_app_slot_bytes()) {
    return refuse(RefusalReason::kRunningImageTooLarge);
  }
  // 6
  if (!facts.config_loaded_from_file) {
    return refuse(RefusalReason::kConfigNotFromFile);
  }
  if (facts.nvs_free_bytes < facts.config_nvs_bytes_needed) {
    return refuse(RefusalReason::kNvsNoRoom);
  }

  return PreflightResult{facts.running_slot == RunningSlot::kOta1 ? PreflightVerdict::kHopToOta0First
                                                                 : PreflightVerdict::kGo,
                         RefusalReason::kNone};
}

const char* refusal_name(RefusalReason reason) {
  switch (reason) {
  case RefusalReason::kNone: return "none";
  case RefusalReason::kBoardNotSonoff: return "board_not_sonoff";
  case RefusalReason::kFlashNot4MB: return "flash_not_4mb";
  case RefusalReason::kTableNotKnownV1: return "table_not_known_v1";
  case RefusalReason::kBootloaderFlashSizeTooSmall: return "bootloader_flash_size_too_small";
  case RefusalReason::kFlashEncryption: return "flash_encryption";
  case RefusalReason::kSecureBoot: return "secure_boot";
  case RefusalReason::kRunningSlotUnknown: return "running_slot_unknown";
  case RefusalReason::kRunningImageInvalid: return "running_image_invalid";
  case RefusalReason::kRunningImageTooLarge: return "running_image_too_large";
  case RefusalReason::kConfigNotFromFile: return "config_not_from_file";
  case RefusalReason::kNvsNoRoom: return "nvs_no_room";
  }
  return "unknown";
}

} // namespace repartition

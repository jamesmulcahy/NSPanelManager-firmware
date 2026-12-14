#pragma once
#include "FlashOps.hpp"
#include "PartitionTable.hpp"

namespace repartition {

// A whole table sector, ready to write: kSectorBytes bytes (the table at the start, then 0xFF) of which only the
// first `used_bytes` are programmed. Build it with build_sector_image() before the write, while allocating is fine.
struct SectorImage {
  const uint8_t* sector;
  size_t used_bytes;
};

enum class WriteOutcome : uint8_t {
  kV2VerifiedReboot,  // The v2 sector reads back exactly. Reboot at once.
  kV1Restored,        // v2 never verified, but v1 does (written back, or never erased). Reboot is safe.
  kNeitherVerifies,   // Neither table reads back. DO NOT REBOOT: the running app does not need the table.
  kNotAttempted,      // An image failed its checks. Nothing was erased or written.
};

struct WriteResult {
  WriteOutcome outcome;
  int v2_attempts; // Erase-program-read cycles tried with v2.
  int v1_attempts; // Likewise with v1 (0 unless v2 failed every time; also 0 if v1 turned out to be intact).
};

constexpr int kV2Attempts = 3;
constexpr int kV1Attempts = 3;

// Plan steps 5 to 7, the one part that can leave a panel unbootable. For each attempt: erase 0x8000, program only
// the image's used bytes, read the WHOLE 4 KB sector back and compare it with the image. After kV2Attempts failed
// tries it writes `v1` back, up to kV1Attempts times. A failed attempt is followed by one more read before the
// next erase, so a glitch in a read, or an erase that was refused, never costs a good table.
//
// Touches only 0x8000-0x8FFF. Allocates nothing: `readback` is the caller's kSectorBytes buffer, and no
// ESP-IDF or heap calls are made between the first erase and the end of the last read-back.
//
// Before anything is erased both images must be complete tables (entries, then a matching MD5 entry, then 0xFF to
// the end of the sector): the bootloader accepts a table without its MD5 entry but the app then aborts.
WriteResult write_table(FlashOps& flash, Md5Fn md5, const SectorImage& v2, const SectorImage& v1,
                        uint8_t readback[kSectorBytes]);

} // namespace repartition

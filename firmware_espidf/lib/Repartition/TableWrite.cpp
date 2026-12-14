#include "TableWrite.hpp"
#include <cstring>

namespace repartition {

namespace {

// An image is only worth writing if it is a complete, valid table with erased flash after it.
bool image_ok(const SectorImage& image, Md5Fn md5) {
  if (image.sector == nullptr || image.used_bytes == 0 || image.used_bytes >= kSectorBytes) {
    return false;
  }
  for (size_t i = image.used_bytes; i < kSectorBytes; i++) {
    if (image.sector[i] != 0xFF) {
      return false;
    }
  }
  DecodedTable decoded;
  return decode_table(image.sector, kSectorBytes, md5, &decoded) == DecodeStatus::kOk;
}

// True only if the whole sector reads back as exactly the image.
bool holds(FlashOps& flash, const SectorImage& image, uint8_t* readback) {
  // Fill the buffer with something that is not the image, so a read that "succeeds" without filling it fails.
  memset(readback, 0, kSectorBytes);
  return flash.read(kTableAddress, readback, kSectorBytes) && memcmp(readback, image.sector, kSectorBytes) == 0;
}

// One erase, program, read-back cycle. True only if the sector now holds exactly the image.
bool attempt(FlashOps& flash, const SectorImage& image, uint8_t* readback) {
  if (!flash.erase_sector(kTableAddress)) {
    return false;
  }
  // The rest of the sector stays erased: fewer bytes programmed is a shorter window.
  if (!flash.program(kTableAddress, image.sector, image.used_bytes)) {
    return false;
  }
  return holds(flash, image, readback);
}

} // namespace

WriteResult write_table(FlashOps& flash, Md5Fn md5, const SectorImage& v2, const SectorImage& v1,
                        uint8_t readback[kSectorBytes]) {
  WriteResult result{WriteOutcome::kNotAttempted, 0, 0};
  if (readback == nullptr || md5 == nullptr || !image_ok(v2, md5) || !image_ok(v1, md5)) {
    return result;
  }

  // Every erase opens a window in which a power cut leaves no table. So after a failed attempt, read once more
  // before erasing again: if only the read went wrong, the table is already good.
  for (int i = 0; i < kV2Attempts; i++) {
    result.v2_attempts++;
    if (attempt(flash, v2, readback) || holds(flash, v2, readback)) {
      result.outcome = WriteOutcome::kV2VerifiedReboot;
      return result;
    }
  }
  // If no erase ever took effect (the flash driver refused them, say), v1 is still there. Leave it alone.
  if (holds(flash, v1, readback)) {
    result.outcome = WriteOutcome::kV1Restored;
    return result;
  }
  for (int i = 0; i < kV1Attempts; i++) {
    result.v1_attempts++;
    if (attempt(flash, v1, readback) || holds(flash, v1, readback)) {
      result.outcome = WriteOutcome::kV1Restored;
      return result;
    }
  }
  result.outcome = WriteOutcome::kNeitherVerifies;
  return result;
}

} // namespace repartition

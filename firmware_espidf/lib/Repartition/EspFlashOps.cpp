#include "EspFlashOps.hpp"

#if defined(NSPM_REPARTITION) && defined(BOARD_SONOFF)

#include "PartitionTable.hpp"
#include <esp_flash.h>
#include <esp_memory_utils.h>

namespace repartition {

namespace {
constexpr uint32_t kFlashBytes = 0x400000; // The 4 MB the preflight insists on.
} // namespace

bool EspFlashOps::read(uint32_t address, uint8_t* out, size_t length) {
  if (out == nullptr || length == 0 || !esp_ptr_in_dram(out) || address >= kFlashBytes || length > kFlashBytes - address) {
    return false;
  }
  return esp_flash_read(esp_flash_default_chip, out, address, length) == ESP_OK;
}

bool EspFlashOps::erase_sector(uint32_t address) {
  if (address != kTableAddress) {
    return false;
  }
  return esp_flash_erase_region(esp_flash_default_chip, kTableAddress, kSectorBytes) == ESP_OK;
}

bool EspFlashOps::program(uint32_t address, const uint8_t* data, size_t length) {
  if (data == nullptr || address != kTableAddress || length == 0 || length > kSectorBytes || !esp_ptr_in_dram(data)) {
    return false;
  }
  return esp_flash_write(esp_flash_default_chip, data, kTableAddress, length) == ESP_OK;
}

} // namespace repartition

#endif

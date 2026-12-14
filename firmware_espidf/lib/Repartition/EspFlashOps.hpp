#pragma once

// The engine's FlashOps (FlashOps.hpp) on esp_flash, for the converter. Compiled only into the repartition builds.
#if defined(NSPM_REPARTITION) && defined(BOARD_SONOFF)

#include "FlashOps.hpp"

namespace repartition {

// Reads, erases and programs the main flash chip with esp_flash, and only ever in the way the table write needs:
//   * erase_sector() refuses every address except the table sector (0x8000);
//   * program() refuses every address but 0x8000 and anything that would leave that sector;
//   * every buffer must be in internal RAM (read: a destination, program: a source). esp_flash would otherwise
//     allocate a bounce buffer, and nothing may allocate between the erase and the end of the read-back.
// It logs nothing and allocates nothing: it is called inside the window in which a power cut leaves no table.
class EspFlashOps : public FlashOps {
public:
  bool read(uint32_t address, uint8_t* out, size_t length) override;
  bool erase_sector(uint32_t address) override;
  bool program(uint32_t address, const uint8_t* data, size_t length) override;
};

} // namespace repartition

#endif

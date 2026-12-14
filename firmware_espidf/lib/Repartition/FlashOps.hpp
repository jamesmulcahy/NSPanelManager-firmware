#pragma once
#include <cstddef>
#include <cstdint>

namespace repartition {

// The only way the engine touches flash. The firmware will back it with esp_flash; the host tests back it with a
// fake NOR chip that can lose power or misbehave at any point. Every call says whether it worked. "Worked" is
// still checked by reading back: a flash that returns true and stores something else is a case we plan for.
//
// Addresses are absolute flash offsets (the table lives at 0x8000).
class FlashOps {
public:
  virtual ~FlashOps() {}

  virtual bool read(uint32_t address, uint8_t* out, size_t length) = 0;

  // Erases the 4 KB sector that starts at `address` (which must be sector aligned): every byte becomes 0xFF.
  virtual bool erase_sector(uint32_t address) = 0;

  // Programs `length` bytes. Programming can only clear bits, so the target must have been erased first.
  virtual bool program(uint32_t address, const uint8_t* data, size_t length) = 0;
};

} // namespace repartition

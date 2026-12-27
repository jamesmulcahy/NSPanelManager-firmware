#pragma once
#include <cstddef>
#include <cstdint>

// Partition layouts and ESP-IDF's binary partition table format, in plain C++ with no ESP-IDF headers so the host
// tests can build it. test/host/repartition checks the bytes against gen_esp32part.py's output.
namespace repartition {

constexpr uint32_t kTableAddress = 0x8000; // Where the bootloader looks for the table.
constexpr uint32_t kSectorBytes = 0x1000;  // The flash erase unit: the table sector is 0x8000-0x8FFF.
constexpr size_t kEntryBytes = 32;
constexpr size_t kMaxEntries = 16;                                 // More than any layout here needs.
constexpr size_t kMaxTableBytes = (kMaxEntries + 1) * kEntryBytes; // Entries plus the MD5 entry.

constexpr uint8_t kTypeApp = 0x00;
constexpr uint8_t kTypeData = 0x01;
constexpr uint8_t kSubtypeOta0 = 0x10; // app
constexpr uint8_t kSubtypeOta1 = 0x11; // app
constexpr uint8_t kSubtypeOtaData = 0x00;
constexpr uint8_t kSubtypeNvs = 0x02;
constexpr uint8_t kSubtypeCoredump = 0x03;
constexpr uint8_t kSubtypeSpiffs = 0x82;

struct PartitionEntry {
  char name[17]; // At most 15 characters and a NUL: the table stores 16 bytes.
  uint8_t type;
  uint8_t subtype;
  uint32_t offset;
  uint32_t size;
  uint32_t flags;
};

struct Layout {
  const PartitionEntry* entries;
  size_t count;
};

// "v1": what every panel has today. Must equal partitions.csv (the host test reads the csv and checks).
Layout layout_v1();
// "v2": bigger app slots, no LittleFS partition, nvs_cfg for the config. Must equal partitions_v2.csv.
Layout layout_v2();

// The MD5 the table carries over its entries. The firmware will pass the ROM's; the host tests their own.
using Md5Fn = void (*)(const uint8_t* data, size_t length, uint8_t out[16]);

// Writes `layout` as the binary table (32 bytes per entry, then the MD5 entry) into `out` and returns the number of
// bytes used, or 0 if it does not fit in `capacity` or an entry is malformed. Only those bytes are written: a
// sector image is the caller's 0xFF-filled buffer with this at the start.
size_t encode_table(const Layout& layout, Md5Fn md5, uint8_t* out, size_t capacity);

// Builds a whole 4 KB sector image: the table, then 0xFF. Returns the table's used bytes (0 on failure).
size_t build_sector_image(const Layout& layout, Md5Fn md5, uint8_t sector[kSectorBytes]);

enum class DecodeStatus : uint8_t {
  kOk,
  kBadMagic,       // Something that is neither an entry, the MD5 entry nor erased flash.
  kNoMd5Entry,     // Entries, then erased flash. The bootloader accepts this and the app then aborts, so it is refused.
  kMd5Mismatch,    // The MD5 entry does not match the entries before it.
  kTooManyEntries, // More than kMaxEntries.
  kTruncated,      // The buffer ended before an MD5 entry.
};

struct DecodedTable {
  PartitionEntry entries[kMaxEntries];
  size_t count;
};

// Reads a table from the start of `data`. kOk only when entries are followed by an MD5 entry that matches them.
DecodeStatus decode_table(const uint8_t* data, size_t length, Md5Fn md5, DecodedTable* out);

// The same entry, field for field.
bool entries_equal(const PartitionEntry& a, const PartitionEntry& b);

} // namespace repartition

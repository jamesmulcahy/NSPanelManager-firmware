#include "PartitionTable.hpp"
#include <cstring>

namespace repartition {

namespace {

constexpr PartitionEntry kV1Entries[] = {
    {"nvs", kTypeData, kSubtypeNvs, 0x9000, 0x5000, 0},
    {"otadata", kTypeData, kSubtypeOtaData, 0xE000, 0x2000, 0},
    {"ota_0", kTypeApp, kSubtypeOta0, 0x10000, 0x1B0000, 0},
    {"ota_1", kTypeApp, kSubtypeOta1, 0x1C0000, 0x1B0000, 0},
    {"spiffs", kTypeData, kSubtypeSpiffs, 0x370000, 0x8F000, 0},
    {"coredump", kTypeData, kSubtypeCoredump, 0x3FF000, 0x1000, 0},
};

constexpr PartitionEntry kV2Entries[] = {
    {"nvs", kTypeData, kSubtypeNvs, 0x9000, 0x5000, 0},
    {"otadata", kTypeData, kSubtypeOtaData, 0xE000, 0x2000, 0},
    {"ota_0", kTypeApp, kSubtypeOta0, 0x10000, 0x1F0000, 0},
    {"ota_1", kTypeApp, kSubtypeOta1, 0x200000, 0x1EC000, 0},
    {"nvs_cfg", kTypeData, kSubtypeNvs, 0x3EC000, 0x4000, 0},
    {"coredump", kTypeData, kSubtypeCoredump, 0x3F0000, 0x10000, 0},
};

constexpr uint8_t kMagic0 = 0xAA; // An entry starts AA 50.
constexpr uint8_t kMagic1 = 0x50;
constexpr uint8_t kMd5Magic0 = 0xEB; // The MD5 entry starts EB EB, then 14 bytes of FF, then the 16 byte digest.
constexpr uint8_t kMd5Magic1 = 0xEB;

void put_u32(uint8_t* p, uint32_t v) {
  p[0] = (uint8_t)(v & 0xFF);
  p[1] = (uint8_t)((v >> 8) & 0xFF);
  p[2] = (uint8_t)((v >> 16) & 0xFF);
  p[3] = (uint8_t)((v >> 24) & 0xFF);
}

uint32_t get_u32(const uint8_t* p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

} // namespace

Layout layout_v1() {
  return Layout{kV1Entries, sizeof(kV1Entries) / sizeof(kV1Entries[0])};
}

Layout layout_v2() {
  return Layout{kV2Entries, sizeof(kV2Entries) / sizeof(kV2Entries[0])};
}

size_t encode_table(const Layout& layout, Md5Fn md5, uint8_t* out, size_t capacity) {
  if (out == nullptr || md5 == nullptr || layout.entries == nullptr || layout.count == 0 || layout.count > kMaxEntries) {
    return 0;
  }
  const size_t entries_bytes = layout.count * kEntryBytes;
  const size_t used = entries_bytes + kEntryBytes;
  if (used > capacity) {
    return 0;
  }
  for (size_t i = 0; i < layout.count; i++) {
    const PartitionEntry& e = layout.entries[i];
    // The name needs its terminating NUL inside the 16 bytes, and an unterminated one would be read past.
    if (memchr(e.name, '\0', sizeof(e.name)) == nullptr || strlen(e.name) > 15) {
      return 0;
    }
    uint8_t* p = out + i * kEntryBytes;
    memset(p, 0, kEntryBytes);
    p[0] = kMagic0;
    p[1] = kMagic1;
    p[2] = e.type;
    p[3] = e.subtype;
    put_u32(p + 4, e.offset);
    put_u32(p + 8, e.size);
    memcpy(p + 12, e.name, strlen(e.name)); // The rest of the 16 bytes stays zero.
    put_u32(p + 28, e.flags);
  }
  uint8_t* m = out + entries_bytes;
  memset(m, 0xFF, kEntryBytes);
  m[0] = kMd5Magic0;
  m[1] = kMd5Magic1;
  md5(out, entries_bytes, m + 16);
  return used;
}

size_t build_sector_image(const Layout& layout, Md5Fn md5, uint8_t sector[kSectorBytes]) {
  if (sector == nullptr) {
    return 0;
  }
  memset(sector, 0xFF, kSectorBytes);
  const size_t used = encode_table(layout, md5, sector, kSectorBytes);
  if (used == 0) {
    memset(sector, 0xFF, kSectorBytes);
  }
  return used;
}

DecodeStatus decode_table(const uint8_t* data, size_t length, Md5Fn md5, DecodedTable* out) {
  if (data == nullptr || md5 == nullptr || out == nullptr) {
    return DecodeStatus::kTruncated;
  }
  out->count = 0;
  for (size_t at = 0; at + kEntryBytes <= length; at += kEntryBytes) {
    const uint8_t* p = data + at;
    if (p[0] == kMagic0 && p[1] == kMagic1) {
      if (out->count >= kMaxEntries) {
        return DecodeStatus::kTooManyEntries;
      }
      PartitionEntry& e = out->entries[out->count++];
      e.type = p[2];
      e.subtype = p[3];
      e.offset = get_u32(p + 4);
      e.size = get_u32(p + 8);
      memcpy(e.name, p + 12, 16);
      e.name[16] = '\0';
      e.flags = get_u32(p + 28);
    } else if (p[0] == kMd5Magic0 && p[1] == kMd5Magic1) {
      uint8_t digest[16];
      md5(data, at, digest);
      return memcmp(digest, p + 16, 16) == 0 ? DecodeStatus::kOk : DecodeStatus::kMd5Mismatch;
    } else if (p[0] == 0xFF && p[1] == 0xFF) {
      return DecodeStatus::kNoMd5Entry;
    } else {
      return DecodeStatus::kBadMagic;
    }
  }
  return DecodeStatus::kTruncated;
}

bool entries_equal(const PartitionEntry& a, const PartitionEntry& b) {
  return strncmp(a.name, b.name, sizeof(a.name)) == 0 && a.type == b.type && a.subtype == b.subtype &&
         a.offset == b.offset && a.size == b.size && a.flags == b.flags;
}

} // namespace repartition

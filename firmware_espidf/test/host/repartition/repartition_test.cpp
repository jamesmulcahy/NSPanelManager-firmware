// Tests for lib/Repartition: the table codec, the preflight decision and the table write, against a fake NOR flash
// that can lose power at every point of the write and misbehave on any operation.
//
// Fixtures (fixtures/v1.bin, fixtures/v2.bin) are the raw output of ESP-IDF's partition table tool, run from
// firmware_espidf/ with the IDF that PlatformIO fetches (the tool is plain Python, nothing else is needed):
//
//   G=<pio core dir>/packages/framework-espidf/components/partition_table/gen_esp32part.py
//   python3 $G --flash-size 4MB partitions.csv    test/host/repartition/fixtures/v1.bin
//   python3 $G --flash-size 4MB partitions_v2.csv test/host/repartition/fixtures/v2.bin
//
// (Made 2026-12-13 with ESP-IDF 6.1.1.) Each file is the tool's 3072 bytes: the table, its MD5 entry, then 0xFF.
// CI has no ESP-IDF, so the test reads these. Regenerate them if either csv changes.
//
// Run with: repartition_test <fixtures dir> <partitions.csv> <partitions_v2.csv>
#include "FlashOps.hpp"
#include "PartitionTable.hpp"
#include "Preflight.hpp"
#include "TableWrite.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <new>
#include <string>
#include <vector>

using namespace repartition;

// ---------------------------------------------------------------------------------------------------------------
// Counting allocations, to prove the write step makes none once it starts erasing.
static long g_allocs = 0;
void* operator new(size_t n) {
  g_allocs++;
  void* p = malloc(n ? n : 1);
  if (p == nullptr) {
    abort();
  }
  return p;
}
void operator delete(void* p) noexcept { free(p); }
void operator delete(void* p, size_t) noexcept { free(p); }

// ---------------------------------------------------------------------------------------------------------------
static int g_failures = 0;
static long g_checks = 0;
#define CHECK(cond)                                                                                                    \
  do {                                                                                                                 \
    g_checks++;                                                                                                        \
    if (!(cond)) {                                                                                                     \
      g_failures++;                                                                                                    \
      if (g_failures < 40) {                                                                                           \
        printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                                                         \
      }                                                                                                                \
    }                                                                                                                  \
  } while (0)

// ---------------------------------------------------------------------------------------------------------------
// MD5 (RFC 1321), small and slow, only for the tests: the firmware will pass the ROM's.
static void md5_host(const uint8_t* data, size_t length, uint8_t out[16]) {
  static const uint32_t K[64] = {
      0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501,
      0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be, 0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821,
      0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8,
      0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a,
      0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70,
      0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665,
      0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1,
      0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1, 0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391};
  static const int S[64] = {7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 5, 9,  14, 20, 5, 9,
                            14, 20, 5, 9,  14, 20, 5, 9,  14, 20, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
                            4, 11, 16, 23, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21};
  uint32_t a0 = 0x67452301, b0 = 0xefcdab89, c0 = 0x98badcfe, d0 = 0x10325476;
  std::vector<uint8_t> msg(data, data + length);
  msg.push_back(0x80);
  while (msg.size() % 64 != 56) {
    msg.push_back(0);
  }
  uint64_t bits = (uint64_t)length * 8;
  for (int i = 0; i < 8; i++) {
    msg.push_back((uint8_t)(bits >> (8 * i)));
  }
  for (size_t off = 0; off < msg.size(); off += 64) {
    uint32_t M[16];
    for (int i = 0; i < 16; i++) {
      const uint8_t* p = &msg[off + i * 4];
      M[i] = (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
    }
    uint32_t A = a0, B = b0, C = c0, D = d0;
    for (int i = 0; i < 64; i++) {
      uint32_t F;
      int g;
      if (i < 16) {
        F = (B & C) | (~B & D);
        g = i;
      } else if (i < 32) {
        F = (D & B) | (~D & C);
        g = (5 * i + 1) % 16;
      } else if (i < 48) {
        F = B ^ C ^ D;
        g = (3 * i + 5) % 16;
      } else {
        F = C ^ (B | ~D);
        g = (7 * i) % 16;
      }
      F = F + A + K[i] + M[g];
      A = D;
      D = C;
      C = B;
      B = B + ((F << S[i]) | (F >> (32 - S[i])));
    }
    a0 += A;
    b0 += B;
    c0 += C;
    d0 += D;
  }
  uint32_t r[4] = {a0, b0, c0, d0};
  for (int i = 0; i < 4; i++) {
    for (int j = 0; j < 4; j++) {
      out[i * 4 + j] = (uint8_t)(r[i] >> (8 * j));
    }
  }
}

static std::string hex(const uint8_t* p, size_t n) {
  std::string s;
  char b[3];
  for (size_t i = 0; i < n; i++) {
    snprintf(b, sizeof(b), "%02x", p[i]);
    s += b;
  }
  return s;
}

// ---------------------------------------------------------------------------------------------------------------
// The fake NOR flash.
//
// Programming only clears bits. Erasing sets a whole sector to 0xFF, 512 bytes at a time, so power can be lost
// part-way through (the chunk in progress is left half erased: old bits plus some random ones set). Every erase
// chunk, every programmed byte and every read is a "tick"; power dies at tick number `cut_at` (before that tick's
// work, and a byte being programmed is left half programmed). After that every call fails and changes nothing.
//
// Any call can also be told to fail or silently corrupt, by kind and by how many calls of that kind came before.
class FakeFlash : public FlashOps {
public:
  enum class Op { kRead = 0, kErase = 1, kProgram = 2 };
  enum class Fault { kNone, kFail, kCorrupt };

  explicit FakeFlash(size_t size) : mem(size, 0xFF) {}

  std::vector<uint8_t> mem;
  long cut_at = -1;    // Tick at which power dies; -1 never.
  long ticks = 0;      // Ticks so far.
  bool dead = false;   // Power is off.
  bool window_open = false; // The table sector has been erased, and a full program has not finished since.
  int violations = 0;  // Calls that went outside 0x8000-0x8FFF or were misaligned.
  int calls = 0;       // Calls of any kind.
  int kind_calls[3] = {0, 0, 0};
  std::function<Fault(Op, int)> fault; // Empty: no faults.
  uint32_t rng = 12345;
  long alloc_mark = -1; // g_allocs when the first erase began.

  uint8_t next_random() {
    rng = rng * 1664525u + 1013904223u;
    return (uint8_t)(rng >> 24);
  }

  bool tick() {
    if (dead) {
      return false;
    }
    if (cut_at >= 0 && ticks == cut_at) {
      dead = true;
      return false;
    }
    ticks++;
    return true;
  }

  Fault fault_for(Op op) {
    int idx = kind_calls[(int)op]++;
    calls++;
    return fault ? fault(op, idx) : Fault::kNone;
  }

  bool in_table_sector(uint32_t address, size_t length) const {
    return address >= kTableAddress && (uint64_t)address + length <= (uint64_t)kTableAddress + kSectorBytes;
  }

  bool read(uint32_t address, uint8_t* out, size_t length) override {
    Fault f = fault_for(Op::kRead);
    if (!in_table_sector(address, length)) {
      violations++;
      return false;
    }
    if (!tick() || f == Fault::kFail) {
      return false;
    }
    memcpy(out, &mem[address], length);
    if (f == Fault::kCorrupt && length > 100) {
      out[100] ^= 0x01;
    }
    return true;
  }

  bool erase_sector(uint32_t address) override {
    Fault f = fault_for(Op::kErase);
    if (alloc_mark < 0) {
      alloc_mark = g_allocs;
    }
    if (address != kTableAddress) {
      violations++;
      return false;
    }
    if (dead) {
      return false;
    }
    window_open = true;
    if (f == Fault::kFail) {
      return false; // Nothing changed.
    }
    const size_t chunk = 512;
    for (size_t c = 0; c < kSectorBytes / chunk; c++) {
      if (!tick()) {
        // Power died as this chunk began: it is half erased.
        for (size_t i = 0; i < chunk; i++) {
          mem[address + c * chunk + i] |= next_random();
        }
        return false;
      }
      memset(&mem[address + c * chunk], 0xFF, chunk);
    }
    if (f == Fault::kCorrupt) {
      mem[address + 3000] = 0xFE; // Silently left one bit clear.
    }
    return tick(); // Power can die right after the erase.
  }

  bool program(uint32_t address, const uint8_t* data, size_t length) override {
    Fault f = fault_for(Op::kProgram);
    if (!in_table_sector(address, length)) {
      violations++;
      return false;
    }
    if (dead) {
      return false;
    }
    size_t limit = length;
    if (f == Fault::kFail) {
      limit = length / 2; // Fails half way.
    }
    for (size_t i = 0; i < limit; i++) {
      if (!tick()) {
        mem[address + i] &= (uint8_t)(data[i] | next_random()); // The byte in progress: between old and new.
        return false;
      }
      mem[address + i] &= data[i];
    }
    if (f == Fault::kFail) {
      return false;
    }
    if (address == kTableAddress && length > 0) {
      window_open = false; // Programming completed. (The caller's read-back decides if it is right.)
    }
    if (f == Fault::kCorrupt) {
      for (size_t i = 0; i < length; i++) {
        if (mem[address + i] != 0) {
          mem[address + i] &= (uint8_t)(mem[address + i] - 1); // Clears the lowest set bit.
          break;
        }
      }
    }
    return tick(); // Power can die right after the last byte.
  }
};

static const size_t kFakeSize = 0xA000; // The table sector plus a margin either side, filled with random bytes to catch strays.

struct Images {
  uint8_t v1[kSectorBytes];
  uint8_t v2[kSectorBytes];
  size_t v1_used;
  size_t v2_used;
  Images() {
    v1_used = build_sector_image(layout_v1(), md5_host, v1);
    v2_used = build_sector_image(layout_v2(), md5_host, v2);
  }
};

static void fill_random_with_v1(FakeFlash& f, const Images& im) {
  uint32_t s = 99;
  for (auto& b : f.mem) {
    s = s * 1103515245u + 12345u;
    b = (uint8_t)(s >> 16);
  }
  memcpy(&f.mem[kTableAddress], im.v1, kSectorBytes);
}

static bool sector_is(const FakeFlash& f, const uint8_t* image) {
  return memcmp(&f.mem[kTableAddress], image, kSectorBytes) == 0;
}

static bool outside_unchanged(const FakeFlash& f, const std::vector<uint8_t>& before) {
  for (size_t i = 0; i < before.size(); i++) {
    if ((i < kTableAddress || i >= kTableAddress + kSectorBytes) && f.mem[i] != before[i]) {
      return false;
    }
  }
  return true;
}

struct WriteRun {
  WriteResult result;
  long allocations;
};

static WriteRun run_write(FakeFlash& f, const Images& im) {
  static uint8_t readback[kSectorBytes]; // Static: the engine must not need the heap, and neither does the test.
  SectorImage v2{im.v2, im.v2_used};
  SectorImage v1{im.v1, im.v1_used};
  WriteResult r = write_table(f, md5_host, v2, v1, readback);
  // Counted from the first erase to the end: checking the images beforehand may use the heap (the test's MD5 does).
  return WriteRun{r, f.alloc_mark < 0 ? 0 : g_allocs - f.alloc_mark};
}

// ---------------------------------------------------------------------------------------------------------------
static std::vector<uint8_t> read_file(const std::string& path) {
  std::vector<uint8_t> v;
  FILE* fp = fopen(path.c_str(), "rb");
  if (fp == nullptr) {
    printf("cannot open %s\n", path.c_str());
    g_failures++;
    return v;
  }
  uint8_t buf[4096];
  size_t n;
  while ((n = fread(buf, 1, sizeof(buf), fp)) > 0) {
    v.insert(v.end(), buf, buf + n);
  }
  fclose(fp);
  return v;
}

static std::vector<PartitionEntry> parse_csv(const std::string& path) {
  std::vector<PartitionEntry> out;
  std::vector<uint8_t> bytes = read_file(path);
  std::string text(bytes.begin(), bytes.end());
  size_t pos = 0;
  while (pos < text.size()) {
    size_t eol = text.find('\n', pos);
    if (eol == std::string::npos) {
      eol = text.size();
    }
    std::string line = text.substr(pos, eol - pos);
    pos = eol + 1;
    std::vector<std::string> f;
    size_t s = 0;
    if (line.empty() || line[0] == '#') {
      continue;
    }
    while (true) {
      size_t c = line.find(',', s);
      std::string tok = line.substr(s, c == std::string::npos ? std::string::npos : c - s);
      size_t a = tok.find_first_not_of(" \t\r");
      size_t b = tok.find_last_not_of(" \t\r");
      f.push_back(a == std::string::npos ? "" : tok.substr(a, b - a + 1));
      if (c == std::string::npos) {
        break;
      }
      s = c + 1;
    }
    if (f.size() < 5) {
      continue;
    }
    PartitionEntry e;
    memset(&e, 0, sizeof(e));
    strncpy(e.name, f[0].c_str(), 16);
    e.type = f[1] == "app" ? kTypeApp : kTypeData;
    if (f[2] == "ota_0") e.subtype = kSubtypeOta0;
    else if (f[2] == "ota_1") e.subtype = kSubtypeOta1;
    else if (f[2] == "ota") e.subtype = kSubtypeOtaData;
    else if (f[2] == "nvs") e.subtype = kSubtypeNvs;
    else if (f[2] == "coredump") e.subtype = kSubtypeCoredump;
    else if (f[2] == "spiffs") e.subtype = kSubtypeSpiffs;
    else {
      printf("unknown subtype %s\n", f[2].c_str());
      g_failures++;
    }
    e.offset = (uint32_t)strtoul(f[3].c_str(), nullptr, 0);
    e.size = (uint32_t)strtoul(f[4].c_str(), nullptr, 0);
    e.flags = 0;
    out.push_back(e);
  }
  return out;
}

static void check_layout_matches_csv(const Layout& layout, const std::string& csv) {
  std::vector<PartitionEntry> rows = parse_csv(csv);
  CHECK(rows.size() == layout.count);
  for (size_t i = 0; i < rows.size() && i < layout.count; i++) {
    CHECK(entries_equal(rows[i], layout.entries[i]));
  }
}

// ---------------------------------------------------------------------------------------------------------------
static void test_md5() {
  uint8_t d[16];
  md5_host(nullptr, 0, d);
  CHECK(hex(d, 16) == "d41d8cd98f00b204e9800998ecf8427e");
  md5_host((const uint8_t*)"abc", 3, d);
  CHECK(hex(d, 16) == "900150983cd24fb0d6963f7d28e17f72");
}

static void test_layouts_and_fixtures(const std::string& fixtures, const std::string& csv1, const std::string& csv2) {
  check_layout_matches_csv(layout_v1(), csv1);
  check_layout_matches_csv(layout_v2(), csv2);

  Images im;
  CHECK(im.v1_used == 224);
  CHECK(im.v2_used == 224); // One page, with room to spare.

  struct {
    const char* file;
    const uint8_t* image;
    size_t used;
  } cases[] = {{"v1.bin", im.v1, im.v1_used}, {"v2.bin", im.v2, im.v2_used}};
  for (auto& c : cases) {
    std::vector<uint8_t> fx = read_file(fixtures + "/" + c.file);
    CHECK(fx.size() == 3072);
    CHECK(fx.size() >= c.used && memcmp(fx.data(), c.image, c.used) == 0);
    for (size_t i = c.used; i < fx.size(); i++) {
      CHECK(fx[i] == 0xFF);
    }
    // The whole sector: the tool's output, then erased flash.
    CHECK(fx.size() <= kSectorBytes && memcmp(fx.data(), c.image, fx.size()) == 0);
    for (size_t i = fx.size(); i < kSectorBytes; i++) {
      CHECK(c.image[i] == 0xFF);
    }
  }
}

static void test_decode() {
  Images im;
  DecodedTable t;
  CHECK(decode_table(im.v1, kSectorBytes, md5_host, &t) == DecodeStatus::kOk);
  CHECK(t.count == layout_v1().count);
  for (size_t i = 0; i < t.count; i++) {
    CHECK(entries_equal(t.entries[i], layout_v1().entries[i]));
  }
  CHECK(decode_table(im.v2, kSectorBytes, md5_host, &t) == DecodeStatus::kOk);
  CHECK(t.count == layout_v2().count);
  for (size_t i = 0; i < t.count; i++) {
    CHECK(entries_equal(t.entries[i], layout_v2().entries[i]));
  }

  // Complete except for the MD5 entry: the bootloader takes it, the app aborts, so we refuse it.
  uint8_t no_md5[kSectorBytes];
  memcpy(no_md5, im.v2, kSectorBytes);
  memset(no_md5 + im.v2_used - kEntryBytes, 0xFF, kEntryBytes);
  CHECK(decode_table(no_md5, kSectorBytes, md5_host, &t) == DecodeStatus::kNoMd5Entry);

  // Every changed byte of the entries and the digest is noticed.
  for (size_t i = 0; i < im.v2_used; i++) {
    if (i >= im.v2_used - kEntryBytes + 2 && i < im.v2_used - 16) {
      continue; // The 14 filler bytes of the MD5 entry are not part of what ESP-IDF checks.
    }
    uint8_t copy[kSectorBytes];
    memcpy(copy, im.v2, kSectorBytes);
    copy[i] ^= 0x01;
    CHECK(decode_table(copy, kSectorBytes, md5_host, &t) != DecodeStatus::kOk);
  }

  // Other failures.
  uint8_t junk[kSectorBytes];
  memcpy(junk, im.v2, kSectorBytes);
  junk[0] = 0x12;
  CHECK(decode_table(junk, kSectorBytes, md5_host, &t) == DecodeStatus::kBadMagic);
  CHECK(decode_table(im.v2, 100, md5_host, &t) == DecodeStatus::kTruncated);
  CHECK(decode_table(im.v2, im.v2_used - kEntryBytes, md5_host, &t) == DecodeStatus::kTruncated);
  uint8_t erased[kSectorBytes];
  memset(erased, 0xFF, sizeof(erased));
  CHECK(decode_table(erased, kSectorBytes, md5_host, &t) == DecodeStatus::kNoMd5Entry);
  uint8_t many[(kMaxEntries + 2) * kEntryBytes];
  memset(many, 0xFF, sizeof(many));
  for (size_t i = 0; i < kMaxEntries + 1; i++) {
    memcpy(many + i * kEntryBytes, im.v2, kEntryBytes);
  }
  CHECK(decode_table(many, sizeof(many), md5_host, &t) == DecodeStatus::kTooManyEntries);

  // Encoding limits.
  uint8_t small[100];
  CHECK(encode_table(layout_v1(), md5_host, small, sizeof(small)) == 0);
  CHECK(encode_table(Layout{nullptr, 0}, md5_host, small, sizeof(small)) == 0);
  PartitionEntry long_name = {"0123456789abcdef", kTypeData, kSubtypeNvs, 0, 0, 0}; // 16 chars: no room for NUL
  uint8_t buf[kMaxTableBytes];
  CHECK(encode_table(Layout{&long_name, 1}, md5_host, buf, sizeof(buf)) == 0);
}

// ---------------------------------------------------------------------------------------------------------------
// Preflight.
struct GoodFacts {
  uint8_t sector[kSectorBytes];
  PreflightFacts facts;
  GoodFacts() {
    build_sector_image(layout_v1(), md5_host, sector);
    reset();
  }
  void reset() {
    memset(&facts, 0, sizeof(facts));
    facts.board_is_sonoff = true;
    facts.physical_flash_bytes = 0x400000;
    facts.table_sector = sector;
    facts.table_sector_bytes = kSectorBytes;
    facts.bootloader_header_read = true;
    facts.bootloader_flash_size_code = 2;
    facts.running_slot = RunningSlot::kOta0;
    facts.running_image_valid = true;
    facts.running_image_bytes = 1586703;
    facts.config_loaded_from_file = true;
    facts.nvs_free_bytes = 10000;
    facts.config_nvs_bytes_needed = 6000;
  }
};

static void expect_refusal(const PreflightFacts& f, RefusalReason why) {
  PreflightResult r = preflight(f, md5_host);
  CHECK(r.verdict == PreflightVerdict::kRefused);
  CHECK(r.reason == why);
  if (r.reason != why) {
    printf("  wanted %s, got %s\n", refusal_name(why), refusal_name(r.reason));
  }
}

static void test_preflight() {
  GoodFacts g;
  PreflightResult r = preflight(g.facts, md5_host);
  CHECK(r.verdict == PreflightVerdict::kGo && r.reason == RefusalReason::kNone);

  g.facts.running_slot = RunningSlot::kOta1;
  r = preflight(g.facts, md5_host);
  CHECK(r.verdict == PreflightVerdict::kHopToOta0First && r.reason == RefusalReason::kNone);

  // Exactly at the limit still goes, one byte over refuses.
  g.reset();
  g.facts.running_image_bytes = smallest_app_slot_bytes();
  CHECK(smallest_app_slot_bytes() == 0x1B0000);
  CHECK(preflight(g.facts, md5_host).verdict == PreflightVerdict::kGo);
  g.facts.running_image_bytes += 1;
  expect_refusal(g.facts, RefusalReason::kRunningImageTooLarge);

  // Check 1
  g.reset();
  g.facts.board_is_sonoff = false;
  expect_refusal(g.facts, RefusalReason::kBoardNotSonoff);
  g.reset();
  g.facts.physical_flash_bytes = 0x800000;
  expect_refusal(g.facts, RefusalReason::kFlashNot4MB);
  g.facts.physical_flash_bytes = 0x200000;
  expect_refusal(g.facts, RefusalReason::kFlashNot4MB);
  g.facts.physical_flash_bytes = 0;
  expect_refusal(g.facts, RefusalReason::kFlashNot4MB);

  // Check 2: a v1 table that differs by one byte, wherever it is in the sector.
  for (size_t i = 0; i < kSectorBytes; i++) {
    g.reset();
    g.sector[i] ^= 0x01;
    expect_refusal(g.facts, RefusalReason::kTableNotKnownV1);
    g.sector[i] ^= 0x01;
  }
  g.reset();
  CHECK(preflight(g.facts, md5_host).verdict == PreflightVerdict::kGo);
  // v1 without its MD5 entry.
  {
    GoodFacts n;
    size_t used = layout_v1().count * kEntryBytes;
    memset(n.sector + used, 0xFF, kEntryBytes);
    expect_refusal(n.facts, RefusalReason::kTableNotKnownV1);
  }
  // Other tables, no table, no data.
  {
    GoodFacts n;
    build_sector_image(layout_v2(), md5_host, n.sector);
    expect_refusal(n.facts, RefusalReason::kTableNotKnownV1); // Already v2: nothing to do.
    memset(n.sector, 0xFF, kSectorBytes);
    expect_refusal(n.facts, RefusalReason::kTableNotKnownV1);
    GoodFacts m;
    m.facts.table_sector = nullptr;
    expect_refusal(m.facts, RefusalReason::kTableNotKnownV1);
    GoodFacts s;
    s.facts.table_sector_bytes = 224; // Only part of the sector was read.
    expect_refusal(s.facts, RefusalReason::kTableNotKnownV1);
  }

  // Check 3
  g.reset();
  g.facts.bootloader_flash_size_code = 1; // 2 MB
  expect_refusal(g.facts, RefusalReason::kBootloaderFlashSizeTooSmall);
  g.facts.bootloader_flash_size_code = 0;
  expect_refusal(g.facts, RefusalReason::kBootloaderFlashSizeTooSmall);
  g.facts.bootloader_flash_size_code = 0x0F; // Not a size we know.
  expect_refusal(g.facts, RefusalReason::kBootloaderFlashSizeTooSmall);
  g.reset();
  g.facts.bootloader_header_read = false;
  expect_refusal(g.facts, RefusalReason::kBootloaderFlashSizeTooSmall);
  g.reset();
  g.facts.bootloader_flash_size_code = 3; // Covers 4 MB.
  CHECK(preflight(g.facts, md5_host).verdict == PreflightVerdict::kGo);

  // Check 4
  g.reset();
  g.facts.flash_encryption_enabled = true;
  expect_refusal(g.facts, RefusalReason::kFlashEncryption);
  g.reset();
  g.facts.secure_boot_enabled = true;
  expect_refusal(g.facts, RefusalReason::kSecureBoot);

  // Check 5
  g.reset();
  g.facts.running_slot = RunningSlot::kOther;
  expect_refusal(g.facts, RefusalReason::kRunningSlotUnknown);
  g.reset();
  g.facts.running_image_valid = false;
  expect_refusal(g.facts, RefusalReason::kRunningImageInvalid);
  g.reset();
  g.facts.running_image_bytes = 0;
  expect_refusal(g.facts, RefusalReason::kRunningImageTooLarge);
  g.facts.running_image_bytes = 0x1EC000; // Fits v2's smallest slot but not v1's.
  expect_refusal(g.facts, RefusalReason::kRunningImageTooLarge);

  // Check 6
  g.reset();
  g.facts.config_loaded_from_file = false;
  expect_refusal(g.facts, RefusalReason::kConfigNotFromFile);
  g.reset();
  g.facts.nvs_free_bytes = 5999;
  expect_refusal(g.facts, RefusalReason::kNvsNoRoom);
  g.facts.nvs_free_bytes = 6000;
  CHECK(preflight(g.facts, md5_host).verdict == PreflightVerdict::kGo);

  // Checks run in order: with everything wrong, check 1 is what is named.
  PreflightFacts bad;
  memset(&bad, 0, sizeof(bad));
  expect_refusal(bad, RefusalReason::kBoardNotSonoff);

  // Every reason has its own name.
  const RefusalReason all[] = {RefusalReason::kNone,
                               RefusalReason::kBoardNotSonoff,
                               RefusalReason::kFlashNot4MB,
                               RefusalReason::kTableNotKnownV1,
                               RefusalReason::kBootloaderFlashSizeTooSmall,
                               RefusalReason::kFlashEncryption,
                               RefusalReason::kSecureBoot,
                               RefusalReason::kRunningSlotUnknown,
                               RefusalReason::kRunningImageInvalid,
                               RefusalReason::kRunningImageTooLarge,
                               RefusalReason::kConfigNotFromFile,
                               RefusalReason::kNvsNoRoom};
  for (size_t i = 0; i < sizeof(all) / sizeof(all[0]); i++) {
    CHECK(strcmp(refusal_name(all[i]), "unknown") != 0);
    for (size_t j = i + 1; j < sizeof(all) / sizeof(all[0]); j++) {
      CHECK(strcmp(refusal_name(all[i]), refusal_name(all[j])) != 0);
    }
  }
}

// ---------------------------------------------------------------------------------------------------------------
// The table write.

static void test_write_clean() {
  Images im;
  FakeFlash f(kFakeSize);
  fill_random_with_v1(f, im);
  std::vector<uint8_t> before = f.mem;
  WriteRun run = run_write(f, im);
  CHECK(run.result.outcome == WriteOutcome::kV2VerifiedReboot);
  CHECK(run.result.v2_attempts == 1 && run.result.v1_attempts == 0);
  CHECK(sector_is(f, im.v2));
  CHECK(outside_unchanged(f, before));
  CHECK(f.violations == 0);
  CHECK(run.allocations == 0);
  CHECK(f.calls == 3); // One erase, one program, one read.
  // Only the used bytes were programmed: ticks = 9 for the erase, 224 for the program (+1), 1 for the read.
  CHECK(f.ticks == 8 + 1 + (long)im.v2_used + 1 + 1);
}

// Power is cut at every tick of a write, with `fault` (possibly empty) deciding which calls misbehave.
// Returns the number of ticks of the uncut run.
static long cut_everywhere(const Images& im, std::function<FakeFlash::Fault(FakeFlash::Op, int)> fault,
                           const char* what) {
  long total;
  {
    FakeFlash f(kFakeSize);
    fill_random_with_v1(f, im);
    f.fault = fault;
    run_write(f, im);
    total = f.ticks;
  }
  int in_window = 0, as_v1 = 0, as_v2 = 0;
  for (long cut = 0; cut <= total; cut++) {
    FakeFlash f(kFakeSize);
    fill_random_with_v1(f, im);
    std::vector<uint8_t> before = f.mem;
    f.fault = fault;
    f.cut_at = cut;
    WriteRun run = run_write(f, im);

    bool is_v1 = sector_is(f, im.v1);
    bool is_v2 = sector_is(f, im.v2);
    // The invariant: the table is exactly v1 or exactly v2, unless power died in the erase/program window.
    bool ok = is_v1 || is_v2 || f.window_open;
    if (!ok) {
      printf("  %s: cut at tick %ld left a broken table outside the window\n", what, cut);
    }
    CHECK(ok);
    if (is_v1) as_v1++;
    else if (is_v2) as_v2++;
    else in_window++;
    CHECK(outside_unchanged(f, before));
    CHECK(f.violations == 0);
    CHECK(run.allocations == 0);
    if (cut < total) {
      CHECK(f.dead);
      // With power gone the engine must never claim success it did not see... except right at the end of the
      // last read, where the data was already read back and compared.
      if (run.result.outcome == WriteOutcome::kV2VerifiedReboot) {
        CHECK(is_v2);
      }
      if (run.result.outcome == WriteOutcome::kV1Restored) {
        CHECK(is_v1);
      }
    } else {
      CHECK(!f.dead);
    }
  }
  printf("  %s: %ld cuts: %d left v1, %d left v2, %d inside the window\n", what, total + 1, as_v1, as_v2, in_window);
  return total;
}

static void test_write_power_cuts() {
  Images im;
  using Fault = FakeFlash::Fault;
  using Op = FakeFlash::Op;

  // The ordinary write.
  cut_everywhere(im, nullptr, "plain write");

  // v2 never verifies (every program fails for the first three attempts), so v1 is written back.
  cut_everywhere(
      im, [](Op op, int idx) { return (op == Op::kProgram && idx < kV2Attempts) ? Fault::kFail : Fault::kNone; },
      "v2 fails, v1 written back");

  // The first erase fails, then the rest is fine.
  cut_everywhere(
      im, [](Op op, int idx) { return (op == Op::kErase && idx == 0) ? Fault::kFail : Fault::kNone; },
      "first erase fails");

  // A silent corruption of the first read-back, then a retry.
  cut_everywhere(
      im, [](Op op, int idx) { return (op == Op::kRead && idx == 0) ? Fault::kCorrupt : Fault::kNone; },
      "first read-back corrupt");
}

// Every combination of one fault (or none) per call of each kind, per attempt, over all 6 attempts.
static void test_write_fault_combinations() {
  Images im;
  using Fault = FakeFlash::Fault;
  using Op = FakeFlash::Op;
  // Per attempt: 0 = no fault, 1..6 = fail or corrupt of erase, program or read.
  const int kChoices = 7;
  int total_attempts = kV2Attempts + kV1Attempts;
  long combos = 1;
  for (int i = 0; i < total_attempts; i++) {
    combos *= kChoices;
  }
  int n_v2 = 0, n_v1 = 0, n_neither = 0;
  for (long c = 0; c < combos; c++) {
    int choice[kV2Attempts + kV1Attempts];
    long rest = c;
    for (int i = 0; i < total_attempts; i++) {
      choice[i] = (int)(rest % kChoices);
      rest /= kChoices;
    }
    FakeFlash f(kFakeSize);
    fill_random_with_v1(f, im);
    std::vector<uint8_t> before = f.mem;
    // Every attempt starts with an erase, so the attempt a call belongs to is the number of erases so far, minus
    // one (the fake counts a call before asking for its fault).
    f.fault = [&f, &choice](Op op, int) {
      int attempt = f.kind_calls[(int)Op::kErase] - 1;
      if (attempt < 0 || attempt >= kV2Attempts + kV1Attempts) {
        return Fault::kNone;
      }
      int ch = choice[attempt];
      if (ch == 0) {
        return Fault::kNone;
      }
      Op target = ch <= 2 ? Op::kErase : (ch <= 4 ? Op::kProgram : Op::kRead);
      if (target != op) {
        return Fault::kNone;
      }
      return (ch % 2 == 1) ? Fault::kFail : Fault::kCorrupt;
    };
    WriteRun run = run_write(f, im);
    CHECK(outside_unchanged(f, before));
    CHECK(f.violations == 0);
    CHECK(run.allocations == 0);

    // Expected, from what each fault leaves in the sector. An attempt succeeds if the sector holds its table and
    // reads work: written by this attempt, or by an earlier one whose read-back failed. A failed erase (choice 1)
    // changes nothing, choices 2 to 4 leave a broken table, and 5 and 6 a good table that cannot be read.
    enum { kHoldsV1, kHoldsV2, kBroken } state = kHoldsV1;
    int expect_attempt = -1;
    bool v1_never_erased = false;
    for (int i = 0; i < total_attempts && expect_attempt < 0; i++) {
      const auto wanted = i < kV2Attempts ? kHoldsV2 : kHoldsV1;
      if (i == kV2Attempts && state == kHoldsV1) {
        v1_never_erased = true; // Every v2 erase failed, so reads worked too.
        break;
      }
      if (choice[i] == 0 || choice[i] >= 5) {
        state = wanted;
      } else if (choice[i] != 1) {
        state = kBroken;
      }
      if (state == wanted && choice[i] < 5) {
        expect_attempt = i;
      }
    }
    if (v1_never_erased) {
      n_v1++;
      CHECK(run.result.outcome == WriteOutcome::kV1Restored);
      CHECK(run.result.v2_attempts == kV2Attempts && run.result.v1_attempts == 0);
      CHECK(sector_is(f, im.v1));
    } else if (expect_attempt >= 0 && expect_attempt < kV2Attempts) {
      n_v2++;
      CHECK(run.result.outcome == WriteOutcome::kV2VerifiedReboot);
      CHECK(run.result.v2_attempts == expect_attempt + 1 && run.result.v1_attempts == 0);
      CHECK(sector_is(f, im.v2));
    } else if (expect_attempt >= kV2Attempts) {
      n_v1++;
      CHECK(run.result.outcome == WriteOutcome::kV1Restored);
      CHECK(run.result.v2_attempts == kV2Attempts && run.result.v1_attempts == expect_attempt - kV2Attempts + 1);
      CHECK(sector_is(f, im.v1));
    } else {
      n_neither++;
      CHECK(run.result.outcome == WriteOutcome::kNeitherVerifies);
      CHECK(run.result.v2_attempts == kV2Attempts && run.result.v1_attempts == kV1Attempts);
    }
  }
  printf("  fault combinations: %ld runs: %d ended v2 verified, %d v1 restored, %d neither\n", combos, n_v2, n_v1,
         n_neither);
  CHECK(n_v2 > 0 && n_v1 > 0 && n_neither > 0);
}

// A good table is never erased: not v2 because one read went wrong, not v1 because erasing is refused.
static void test_write_keeps_good_tables() {
  Images im;
  using Fault = FakeFlash::Fault;
  using Op = FakeFlash::Op;
  for (Fault kind : {Fault::kFail, Fault::kCorrupt}) {
    FakeFlash f(kFakeSize);
    fill_random_with_v1(f, im);
    f.fault = [kind](Op op, int idx) { return op == Op::kRead && idx == 0 ? kind : Fault::kNone; };
    WriteRun run = run_write(f, im);
    CHECK(run.result.outcome == WriteOutcome::kV2VerifiedReboot);
    CHECK(run.result.v2_attempts == 1);
    CHECK(f.kind_calls[(int)Op::kErase] == 1);
    CHECK(sector_is(f, im.v2));
  }
  FakeFlash f(kFakeSize);
  fill_random_with_v1(f, im);
  f.fault = [](Op op, int) { return op == Op::kErase ? Fault::kFail : Fault::kNone; };
  WriteRun run = run_write(f, im);
  CHECK(run.result.outcome == WriteOutcome::kV1Restored);
  CHECK(run.result.v2_attempts == kV2Attempts && run.result.v1_attempts == 0);
  CHECK(f.kind_calls[(int)Op::kErase] == kV2Attempts);
  CHECK(sector_is(f, im.v1));
}

static void test_write_every_attempt_fails() {
  Images im;
  using Fault = FakeFlash::Fault;
  using Op = FakeFlash::Op;
  struct {
    Op op;
    Fault kind;
  } cases[] = {{Op::kErase, Fault::kCorrupt}, {Op::kProgram, Fault::kFail},
               {Op::kProgram, Fault::kCorrupt}, {Op::kRead, Fault::kFail},  {Op::kRead, Fault::kCorrupt}};
  for (auto& c : cases) {
    FakeFlash f(kFakeSize);
    fill_random_with_v1(f, im);
    std::vector<uint8_t> before = f.mem;
    Op op = c.op;
    Fault kind = c.kind;
    f.fault = [op, kind](Op o, int) { return o == op ? kind : Fault::kNone; };
    WriteRun run = run_write(f, im);
    CHECK(run.result.outcome == WriteOutcome::kNeitherVerifies);
    CHECK(run.result.v2_attempts == 3 && run.result.v1_attempts == 3);
    CHECK(outside_unchanged(f, before));
    CHECK(f.violations == 0);
    CHECK(run.allocations == 0);
  }

  // A flash that returns true from read() but fills nothing is not mistaken for a good read-back.
  class SilentRead : public FakeFlash {
  public:
    using FakeFlash::FakeFlash;
    bool read(uint32_t, uint8_t*, size_t) override { return true; }
  };
  SilentRead s(kFakeSize);
  fill_random_with_v1(s, im);
  WriteRun run = run_write(s, im);
  CHECK(run.result.outcome == WriteOutcome::kNeitherVerifies);
}

static void test_write_refuses_bad_images() {
  Images im;
  static uint8_t rb[kSectorBytes];

  struct Case {
    const char* what;
    uint8_t sector[kSectorBytes];
    size_t used;
  };
  auto run = [&](const char* what, const SectorImage& v2, const SectorImage& v1, uint8_t* readback) {
    FakeFlash f(kFakeSize);
    fill_random_with_v1(f, im);
    std::vector<uint8_t> before = f.mem;
    WriteResult r = write_table(f, md5_host, v2, v1, readback);
    if (r.outcome != WriteOutcome::kNotAttempted) {
      printf("  %s: not refused\n", what);
    }
    CHECK(r.outcome == WriteOutcome::kNotAttempted);
    CHECK(f.calls == 0); // Nothing erased, written or even read.
    CHECK(f.mem == before);
  };
  SectorImage good2{im.v2, im.v2_used};
  SectorImage good1{im.v1, im.v1_used};

  // A table with every entry but no MD5 entry.
  uint8_t no_md5[kSectorBytes];
  memcpy(no_md5, im.v2, kSectorBytes);
  memset(no_md5 + im.v2_used - kEntryBytes, 0xFF, kEntryBytes);
  run("v2 without md5 entry", SectorImage{no_md5, im.v2_used - kEntryBytes}, good1, rb);
  run("v2 without md5 entry, claiming it is used", SectorImage{no_md5, im.v2_used}, good1, rb);
  run("v1 without md5 entry", good2, SectorImage{no_md5, im.v2_used - kEntryBytes}, rb);

  // A table with the wrong MD5.
  uint8_t bad_md5[kSectorBytes];
  memcpy(bad_md5, im.v2, kSectorBytes);
  bad_md5[im.v2_used - 1] ^= 0x01;
  run("v2 with wrong md5", SectorImage{bad_md5, im.v2_used}, good1, rb);

  // Stray bytes after the table, an empty image, a null image, no read-back buffer.
  uint8_t dirty[kSectorBytes];
  memcpy(dirty, im.v2, kSectorBytes);
  dirty[kSectorBytes - 1] = 0x00;
  run("dirty tail", SectorImage{dirty, im.v2_used}, good1, rb);
  run("zero used", SectorImage{im.v2, 0}, good1, rb);
  run("null image", SectorImage{nullptr, 10}, good1, rb);
  run("used = whole sector", SectorImage{im.v2, kSectorBytes}, good1, rb);
  run("no readback buffer", good2, good1, nullptr);

  // Control: the same call with good images goes through.
  FakeFlash f(kFakeSize);
  fill_random_with_v1(f, im);
  CHECK(write_table(f, md5_host, good2, good1, rb).outcome == WriteOutcome::kV2VerifiedReboot);
}

// A flash that goes outside the table sector would be caught; make sure the fake does catch it.
static void test_fake_catches_strays() {
  FakeFlash f(kFakeSize);
  uint8_t b[16] = {0};
  CHECK(!f.erase_sector(0x9000));
  CHECK(!f.program(0x8FF8, b, 16));
  CHECK(!f.read(0x7FF0, b, 16));
  CHECK(f.violations == 3);
}

// ---------------------------------------------------------------------------------------------------------------
int main(int argc, char** argv) {
  if (argc != 4) {
    printf("usage: %s <fixtures dir> <partitions.csv> <partitions_v2.csv>\n", argv[0]);
    return 2;
  }
  test_md5();
  test_layouts_and_fixtures(argv[1], argv[2], argv[3]);
  test_decode();
  test_preflight();
  test_fake_catches_strays();
  test_write_clean();
  test_write_power_cuts();
  test_write_fault_combinations();
  test_write_keeps_good_tables();
  test_write_every_attempt_fails();
  test_write_refuses_bad_images();
  printf("%ld checks, %d failures\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}

#include <AllocFailRecord.hpp>
#include <cstdio>
#include <cstdlib>
#include <cstring>

using namespace AllocFailRecord;

static int failures = 0;
#define CHECK(cond)                                                            \
  do {                                                                         \
    if (!(cond)) {                                                             \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);              \
      failures++;                                                              \
    }                                                                          \
  } while (0)

static Record sample() {
  Record r;
  clear(r);
  r.count = 3;
  r.size = 4096;
  r.caps = CAP_INTERNAL | CAP_8BIT;
  r.uptime_ms = 123456;
  copy_text(r.function, sizeof(r.function), "heap_caps_malloc");
  copy_text(r.task, sizeof(r.task), "mqtt_dispatch");
  seal(r);
  return r;
}

int main() {
  // A cleared record (or RTC garbage that is all zeros) is not valid.
  Record zero;
  clear(zero);
  CHECK(!valid(zero));

  // A sealed record round-trips.
  Record r = sample();
  CHECK(valid(r));
  CHECK(r.count == 3 && r.size == 4096 && r.uptime_ms == 123456);
  CHECK(std::strcmp(r.function, "heap_caps_malloc") == 0);
  CHECK(std::strcmp(r.task, "mqtt_dispatch") == 0);

  // Flipping any single bit of any covered byte invalidates it.
  const size_t covered = offsetof(Record, checksum);
  for (size_t i = 0; i < covered; i++) {
    for (int bit = 0; bit < 8; bit++) {
      Record bad = sample();
      reinterpret_cast<uint8_t *>(&bad)[i] ^= static_cast<uint8_t>(1u << bit);
      CHECK(!valid(bad));
    }
  }
  Record wrong_sum = sample();
  wrong_sum.checksum ^= 1;
  CHECK(!valid(wrong_sum));

  // Garbage, as after a cold power-on, is not trusted (seeded, so it is the same on every run).
  std::srand(1234);
  int accepted = 0;
  for (int n = 0; n < 100000; n++) {
    Record junk;
    uint8_t *bytes = reinterpret_cast<uint8_t *>(&junk);
    for (size_t i = 0; i < sizeof(junk); i++) {
      bytes[i] = static_cast<uint8_t>(std::rand());
    }
    accepted += valid(junk) ? 1 : 0;
  }
  CHECK(accepted == 0);

  // Text copies truncate and always terminate.
  char small[8];
  copy_text(small, sizeof(small), "mqtt_dispatch");
  CHECK(std::strcmp(small, "mqtt_di") == 0);
  copy_text(small, sizeof(small), nullptr);
  CHECK(small[0] == '\0');
  copy_text(small, sizeof(small), "abc");
  CHECK(std::strcmp(small, "abc") == 0 && small[7] == '\0');

  // A request that does not fit 32 bits saturates.
  CHECK(saturate(0) == 0);
  CHECK(saturate(4096) == 4096);
  CHECK(saturate(SIZE_MAX) == UINT32_MAX);

  // Pools from caps.
  CHECK(pool_of(CAP_SPIRAM) == Pool::PSRAM);
  CHECK(pool_of(CAP_SPIRAM | CAP_8BIT) == Pool::PSRAM);
  CHECK(pool_of(CAP_INTERNAL) == Pool::INTERNAL);
  CHECK(pool_of(CAP_INTERNAL | CAP_8BIT) == Pool::INTERNAL);
  CHECK(pool_of(CAP_DMA) == Pool::INTERNAL);
  CHECK(pool_of(CAP_DEFAULT) == Pool::INTERNAL);
  CHECK(pool_of(CAP_8BIT) == Pool::INTERNAL);
  CHECK(pool_of(1u << 0) == Pool::OTHER); // MALLOC_CAP_EXEC alone

  // Clearing invalidates.
  clear(r);
  CHECK(!valid(r));

  if (failures != 0) {
    std::printf("%d check(s) failed\n", failures);
    return 1;
  }
  std::printf("alloc_fail_record: all checks passed\n");
  return 0;
}

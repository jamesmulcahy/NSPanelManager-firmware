#include <AllocFailRecord.hpp>
#include <AllocFailReport.hpp>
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
  r.depth = 3;
  r.backtrace[0] = 0x4008a1b2;
  r.backtrace[1] = 0x400d1234;
  r.backtrace[2] = 0x400e5678;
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

  // A record from older firmware (magic "NSFL", no backtrace) is not trusted.
  Record old = sample();
  old.magic = 0x4e53464c;
  CHECK(!valid(old));

  // The call site: size, caps, task and backtrace; not the count, uptime or function.
  {
    Record a = sample(), b = sample();
    b.count = 99;
    b.uptime_ms = 1;
    copy_text(b.function, sizeof(b.function), "heap_caps_calloc");
    CHECK(site_of(a) == site_of(b));
    b = sample();
    b.size = 4097;
    CHECK(site_of(a) != site_of(b));
    b = sample();
    copy_text(b.task, sizeof(b.task), "lvgl_art");
    CHECK(site_of(a) != site_of(b));
    b = sample();
    b.backtrace[2] = 0x400e567c;
    CHECK(site_of(a) != site_of(b));
    b = sample();
    b.backtrace[5] = 0x400e0000; // Beyond depth: not part of the site.
    CHECK(site_of(a) == site_of(b));
    b.depth = 1000; // Garbage depth is clamped, not read past the array.
    (void)site_of(b);
  }

  // Backtrace text.
  {
    char text[256];
    Record a = sample();
    CHECK(std::strcmp(AllocFailReport::format_backtrace(text, sizeof(text), a), " 0x4008a1b2 0x400d1234 0x400e5678") == 0);
    a.depth = 0;
    CHECK(std::strcmp(AllocFailReport::format_backtrace(text, sizeof(text), a), " none") == 0);
    a.depth = BACKTRACE_LEN;
    char small_text[30];
    AllocFailReport::format_backtrace(small_text, sizeof(small_text), a); // Truncates whole entries, terminated.
    CHECK(std::strcmp(small_text, " 0x4008a1b2 0x400d1234") == 0);
  }

  // The coalescer: a site's first failure is logged at once, repeats at most once a minute with their count.
  {
    using AllocFailReport::Coalescer;
    using AllocFailReport::REPEAT_INTERVAL_MS;
    Coalescer c;
    char line[AllocFailReport::LINE_LEN];
    CHECK(!c.next_line(line, sizeof(line), 0));

    Record a = sample();
    c.add(a, 1000);
    CHECK(c.next_line(line, sizeof(line), 1000));
    CHECK(std::strstr(line, "4096 bytes of internal memory (caps 0x804)") != nullptr);
    CHECK(std::strstr(line, "task \"mqtt_dispatch\" in heap_caps_malloc") != nullptr);
    CHECK(std::strstr(line, "1 time(s) since the last line about this site, 1 this boot") != nullptr);
    CHECK(std::strstr(line, "Backtrace: 0x4008a1b2 0x400d1234 0x400e5678") != nullptr);
    CHECK(!c.next_line(line, sizeof(line), 1000));

    // 50 more from the same site within the minute: no line until it has passed.
    for (int i = 0; i < 50; i++) {
      c.add(a, 2000 + i);
    }
    CHECK(!c.next_line(line, sizeof(line), 30000));
    CHECK(c.next_line(line, sizeof(line), 1000 + REPEAT_INTERVAL_MS));
    CHECK(std::strstr(line, "50 time(s) since the last line about this site, 51 this boot") != nullptr);
    CHECK(!c.next_line(line, sizeof(line), 1000 + 2 * REPEAT_INTERVAL_MS)); // Quiet since: nothing to say.

    // A new site is not held back by the busy one.
    Record b = sample();
    copy_text(b.task, sizeof(b.task), "lvgl_art");
    c.add(a, 70000);
    c.add(b, 70000);
    CHECK(c.next_line(line, sizeof(line), 70001));
    CHECK(std::strstr(line, "\"lvgl_art\"") != nullptr);
    CHECK(!c.next_line(line, sizeof(line), 70001));

    // Missed failures come first, once.
    c.add_missed(7);
    CHECK(c.next_line(line, sizeof(line), 70002));
    CHECK(std::strstr(line, "7 more came too fast") != nullptr);
    CHECK(!c.next_line(line, sizeof(line), 70002));

    // More sites than slots: the one quiet longest makes room, and its unlogged failures go unreported.
    Coalescer d;
    for (uint32_t i = 0; i < AllocFailReport::SITES + 3; i++) {
      Record x = sample();
      x.size = 100 + i;
      d.add(x, 1000 + i);
    }
    int lines = 0;
    while (d.next_line(line, sizeof(line), 5000)) {
      lines++;
    }
    CHECK(lines == static_cast<int>(AllocFailReport::SITES));

    // A record with no task or function still formats.
    Coalescer e;
    Record blank;
    clear(blank);
    e.add(blank, 0);
    CHECK(e.next_line(line, sizeof(line), 0));
    CHECK(std::strstr(line, "by task \"?\" in ?") != nullptr && std::strstr(line, "Backtrace: none") != nullptr);
  }

  // A failure is only blamed for a crash that came soon after it.
  {
    Record f = sample(); // At 123456 ms.
    CHECK(may_have_ended_boot(f, true, 125000));
    CHECK(may_have_ended_boot(f, true, 120000)); // The crash came before the next tick.
    CHECK(may_have_ended_boot(f, true, 0));      // It came before the first tick.
    CHECK(may_have_ended_boot(f, true, 123456 + BLAME_WINDOW_MS));
    CHECK(!may_have_ended_boot(f, true, 123456 + BLAME_WINDOW_MS + 1));
    CHECK(!may_have_ended_boot(f, false, 125000)); // An update or a reboot command, even right after.
    CHECK(!may_have_ended_boot(f, false, 64108611));
    f.uptime_ms = 0; // Unknown.
    CHECK(may_have_ended_boot(f, true, 64108611));
    CHECK(!may_have_ended_boot(f, false, 64108611));
    f.uptime_ms = UINT32_MAX - 1000; // Uptime wrapped between the failure and the last tick.
    CHECK(may_have_ended_boot(f, true, 2000));
    CHECK(!may_have_ended_boot(f, true, 60000));
  }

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

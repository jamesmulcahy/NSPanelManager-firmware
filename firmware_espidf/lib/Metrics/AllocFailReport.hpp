#pragma once
#include <AllocFailRecord.hpp>
#include <cinttypes>
#include <cstdio>

// The live report of failed allocations: AllocFailMonitor's reporter feeds every failure it takes off the
// ring to a Coalescer, which says which lines to log. Plain C++ with no ESP-IDF includes, so
// test/host/alloc_fail_record can run it.
//
// A call site (AllocFailRecord::site_of) is logged the first time it fails, then at most once a minute with
// the number of failures since its last line, so a storm of one failure costs a line a minute and a new
// site is never hidden behind it.
namespace AllocFailReport {

using AllocFailRecord::Record;

constexpr size_t SITES = 8;                    // Call sites tracked at once; the one quiet longest makes room.
constexpr uint32_t REPEAT_INTERVAL_MS = 60000; // A site's next line comes at least this long after its last.
constexpr size_t LINE_LEN = 320;

struct Site {
  uint32_t id;           // site_of() of `last`.
  bool used;
  bool logged;           // Has had a line (its first failure).
  uint32_t pending;      // Failures since its last line.
  uint32_t logged_ms;    // Uptime of its last line.
  uint32_t touched_ms;   // Uptime of its last failure, for eviction.
  uint32_t total;        // Failures this boot (while tracked).
  Record last;           // The latest failure, for the line.
};

// "internal", "psram" or "other", as the pool label of nspanel_heap_alloc_failures_total.
inline const char *pool_name(uint32_t caps) {
  switch (AllocFailRecord::pool_of(caps)) {
  case AllocFailRecord::Pool::INTERNAL:
    return "internal";
  case AllocFailRecord::Pool::PSRAM:
    return "psram";
  default:
    return "other";
  }
}

// " 0x400d1234 0x400d5678 ..." (or " none" with no frames) into @param out; returns @param out.
inline char *format_backtrace(char *out, size_t capacity, const Record &r) {
  size_t used = 0;
  out[0] = '\0';
  const uint32_t depth = r.depth < AllocFailRecord::BACKTRACE_LEN ? r.depth : AllocFailRecord::BACKTRACE_LEN;
  if (depth == 0) {
    std::snprintf(out, capacity, " none");
    return out;
  }
  for (uint32_t i = 0; i < depth && used + 12 < capacity; i++) {
    used += std::snprintf(out + used, capacity - used, " 0x%08" PRIx32, r.backtrace[i]);
  }
  return out;
}

// The line for a site: what was asked for, by whom, how often, and the backtrace.
inline void format_site(char *out, size_t capacity, const Site &site) {
  const Record &r = site.last;
  char backtrace[AllocFailRecord::BACKTRACE_LEN * 11 + 8];
  format_backtrace(backtrace, sizeof(backtrace), r);
  std::snprintf(out, capacity,
                "Failed allocation: %" PRIu32 " bytes of %s memory (caps 0x%" PRIx32 ") by task \"%s\" in %s, at %" PRIu32 " ms; "
                "%" PRIu32 " time(s) since the last line about this site, %" PRIu32 " this boot. Backtrace:%s",
                r.size, pool_name(r.caps), r.caps, r.task[0] != '\0' ? r.task : "?", r.function[0] != '\0' ? r.function : "?",
                r.uptime_ms, site.pending, site.total, backtrace);
}

class Coalescer {
public:
  /** Count one failure, taken off the ring at uptime @param now_ms. */
  void add(const Record &r, uint32_t now_ms) {
    const uint32_t id = AllocFailRecord::site_of(r);
    Site *site = find(id);
    if (site == nullptr) {
      site = evict();
      *site = Site{};
      site->id = id;
      site->used = true;
    }
    site->last = r;
    site->pending++;
    site->total++;
    site->touched_ms = now_ms;
  }

  /** Failures the ring overwrote before the reporter got to them: they are counted in the next line. */
  void add_missed(uint32_t count) { missed_ += count; }

  /**
   * Write the next line that is due at @param now_ms into @param out and return true, or return false when
   * none is. Call until it returns false. A site's first line is due at once; later ones once
   * REPEAT_INTERVAL_MS has passed since its last, if it has failed since.
   */
  bool next_line(char *out, size_t capacity, uint32_t now_ms) {
    if (missed_ != 0) {
      std::snprintf(out, capacity, "Failed allocations: %" PRIu32 " more came too fast to record (no task or backtrace for them).", missed_);
      missed_ = 0;
      return true;
    }
    for (Site &site : sites_) {
      if (site.used && site.pending != 0 && (!site.logged || now_ms - site.logged_ms >= REPEAT_INTERVAL_MS)) {
        format_site(out, capacity, site);
        site.logged = true;
        site.logged_ms = now_ms;
        site.pending = 0;
        return true;
      }
    }
    return false;
  }

  const Site *sites() const { return sites_; }

private:
  Site *find(uint32_t id) {
    for (Site &site : sites_) {
      if (site.used && site.id == id) {
        return &site;
      }
    }
    return nullptr;
  }

  // An unused slot, else the one that failed longest ago: its pending failures, if any, go unreported.
  Site *evict() {
    Site *oldest = &sites_[0];
    for (Site &site : sites_) {
      if (!site.used) {
        return &site;
      }
      if (site.touched_ms < oldest->touched_ms) {
        oldest = &site;
      }
    }
    return oldest;
  }

  Site sites_[SITES] = {};
  uint32_t missed_ = 0;
};

} // namespace AllocFailReport

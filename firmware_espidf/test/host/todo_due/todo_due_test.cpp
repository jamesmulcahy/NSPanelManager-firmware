// The to-do card's due line (lib/LvglRenderer/TodoDue). Plain C++: test/host/todo_due/build.sh compiles and runs it.

#include "TodoDue.hpp"

#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <string>

static int failures = 0;

static const char *urgency_name(TodoDueUrgency u) { return u == TodoDueUrgency::NONE ? "NONE" : u == TodoDueUrgency::SOON ? "SOON" : "LATE"; }

// `due` is `ahead` seconds after a fixed now (2026-12-07 06:00:00 UTC, a Monday).
static constexpr int64_t NOW = 1796623200;

static void check(const char *what, int64_t ahead, bool h24, const char *text, TodoDueUrgency urgency) {
  TodoDueText got = todo_due_text(NOW, NOW + ahead, h24);
  if (got.text != text || got.urgency != urgency) {
    std::printf("%s: got \"%s\" %s, expected \"%s\" %s\n", what, got.text.c_str(), urgency_name(got.urgency), text, urgency_name(urgency));
    failures++;
  }
}

int main() {
  setenv("TZ", "UTC", 1);
  tzset();
  // The fixed time really is 06:00 UTC.
  time_t t = (time_t)NOW;
  struct tm tm;
  localtime_r(&t, &tm);
  if (tm.tm_hour != 6 || tm.tm_min != 0) {
    std::printf("NOW is %02d:%02d, not 06:00\n", tm.tm_hour, tm.tm_min);
    failures++;
  }

  using U = TodoDueUrgency;
  if (todo_due_text(NOW, 0, false).text != "" || todo_due_text(NOW, 0, false).urgency != U::NONE) {
    std::printf("no due: expected empty\n");
    failures++;
  }
  // The 60 / 61 minute boundary: "in 60 min" at an hour, the clock time after it.
  check("60 min", 60 * 60, false, "in 60 min", U::NONE);
  check("60 min 1 s", 60 * 60 + 1, false, "by 7:00 AM", U::NONE);
  check("61 min", 61 * 60, false, "by 7:01 AM", U::NONE);
  check("61 min 24h", 61 * 60, true, "by 07:01", U::NONE);
  // 5 / 6 minutes: SOON up to and including 5.
  check("6 min", 6 * 60, false, "in 6 min", U::NONE);
  check("5 min 1 s", 5 * 60 + 1, false, "in 6 min", U::NONE);
  check("5 min", 5 * 60, false, "in 5 min", U::SOON);
  check("3 min", 3 * 60, false, "in 3 min", U::SOON);
  check("12 min", 12 * 60, false, "in 12 min", U::NONE);
  // Rounded up: never "in 0 min" before the deadline.
  check("1 s", 1, false, "in 1 min", U::SOON);
  check("59 s", 59, false, "in 1 min", U::SOON);
  check("60 s", 60, false, "in 1 min", U::SOON);
  check("61 s", 61, false, "in 2 min", U::SOON);
  // Exactly due, and late.
  check("exactly due", 0, false, "late", U::LATE);
  check("59 s late", -59, false, "late", U::LATE);
  check("60 s late", -60, false, "1 min late", U::LATE);
  check("5 min late", -5 * 60, false, "5 min late", U::LATE);
  check("59 min late", -59 * 60, false, "59 min late", U::LATE);
  check("60 min late", -60 * 60, false, "1 h late", U::LATE);
  check("2 h 30 late", -150 * 60, false, "2 h late", U::LATE);
  // A day away: the clock time.
  check("24 h", 24 * 60 * 60, false, "by 6:00 AM", U::NONE);
  check("24 h 24h", 24 * 60 * 60, true, "by 06:00", U::NONE);
  // 12-hour clock: noon, midnight, afternoon.
  check("noon", 6 * 3600, false, "by 12:00 PM", U::NONE);
  check("midnight", 18 * 3600, false, "by 12:00 AM", U::NONE);
  check("7:55 AM", 115 * 60, false, "by 7:55 AM", U::NONE);
  check("1:05 PM", 7 * 3600 + 5 * 60, false, "by 1:05 PM", U::NONE);
  check("13:05", 7 * 3600 + 5 * 60, true, "by 13:05", U::NONE);

  if (failures == 0) {
    std::printf("todo_due: all passed\n");
  }
  return failures == 0 ? 0 : 1;
}

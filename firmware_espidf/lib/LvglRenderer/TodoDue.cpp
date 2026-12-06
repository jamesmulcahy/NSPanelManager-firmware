#include "TodoDue.hpp"

#include <cstdio>
#include <ctime>

static std::string clock_time(int64_t due, bool clock_24h) {
  time_t t = (time_t)due;
  struct tm local;
  localtime_r(&t, &local);
  char buffer[24];
  if (clock_24h) {
    snprintf(buffer, sizeof(buffer), "%02d:%02d", local.tm_hour, local.tm_min);
  } else {
    snprintf(buffer, sizeof(buffer), "%d:%02d %s", local.tm_hour % 12 == 0 ? 12 : local.tm_hour % 12, local.tm_min, local.tm_hour < 12 ? "AM" : "PM");
  }
  return buffer;
}

TodoDueText todo_due_text(int64_t now, int64_t due, bool clock_24h) {
  if (due == 0) {
    return {"", TodoDueUrgency::NONE};
  }
  const int64_t ahead = due - now;
  if (ahead > 60 * 60) {
    return {"by " + clock_time(due, clock_24h), TodoDueUrgency::NONE};
  }
  if (ahead > 0) {
    const int64_t minutes = (ahead + 59) / 60; // 1 to 60
    return {"in " + std::to_string(minutes) + " min", minutes <= 5 ? TodoDueUrgency::SOON : TodoDueUrgency::NONE};
  }
  const int64_t late = -ahead;
  if (late < 60) {
    return {"late", TodoDueUrgency::LATE};
  }
  if (late < 60 * 60) {
    return {std::to_string(late / 60) + " min late", TodoDueUrgency::LATE};
  }
  return {std::to_string(late / 3600) + " h late", TodoDueUrgency::LATE};
}

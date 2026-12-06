#pragma once
#include <cstdint>
#include <string>

// How a to-do list's due time reads: "by 7:55 AM", "in 12 min", "5 min late". Plain C++, no LVGL or
// protobuf, so the host tests (test/host/todo_due) run it as it is, and the screensaver's to-do card and
// the to-do page share it.

// How pressing the deadline is: the card draws SOON in the warning colour and LATE in the alert colour.
enum class TodoDueUrgency : uint8_t { NONE, SOON, LATE };

struct TodoDueText {
  std::string text; // "" when there is nothing to say
  TodoDueUrgency urgency = TodoDueUrgency::NONE;
};

/**
 * The due line for a deadline `due` (unix seconds) as seen at `now` (unix seconds).
 *   due == 0                    "" (no deadline)
 *   more than 60 min away       "by 7:55 AM" (or "by 07:55" with clock_24h), in the panel's local time
 *   1 to 60 min away            "in 12 min", rounded up so it never reads "in 0 min" before the deadline;
 *                               5 min or less is SOON
 *   due or past                 "late" under a minute, then "5 min late", and "2 h late" from an hour; LATE
 */
TodoDueText todo_due_text(int64_t now, int64_t due, bool clock_24h);

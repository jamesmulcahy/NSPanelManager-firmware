// The to-do sounds' core (lib/TodoSounds/TodoSoundCore). Plain C++: test/host/todo_sounds/build.sh compiles and runs it.

#include "TodoSoundCore.hpp"

#include <cstdio>
#include <string>
#include <utility>
#include <vector>

static int failures = 0;

#define CHECK(cond, what)                                              \
  do {                                                                 \
    if (!(cond)) {                                                     \
      std::printf("FAIL line %d: %s (%s)\n", __LINE__, what, #cond);   \
      failures++;                                                      \
    }                                                                  \
  } while (0)

using Items = std::vector<std::pair<std::string, bool>>;  // (uid, completed)

static TodoSoundList make(const Items &items, const char *added = "added:d=4,o=5,b=100:c", const char *reminder = "rem:d=4,o=5,b=100:e",
                          int32_t interval_s = 60, int32_t pin = 45) {
  TodoSoundListBuilder b;
  for (const auto &it : items)
    b.add_item(it.first, it.second);
  TodoSoundList l;
  b.finish(l);
  l.present = true;
  l.available = true;
  l.settings.added_sound = added;
  l.settings.reminder_sound = reminder;
  l.settings.reminder_interval_s = interval_s;
  l.settings.pin_seconds = pin;
  return l;
}

static TodoSoundList absent() { return TodoSoundList(); }

static TodoSoundList unavailable(const Items &items) {
  TodoSoundList l = make(items);
  l.available = false;
  return l;
}

int main() {
  // Hashing: FNV-1a 32 reference values.
  CHECK(todo_sound_fnv1a("") == 2166136261u, "fnv empty");
  CHECK(todo_sound_fnv1a("a") == 0xE40C292Cu, "fnv a");
  CHECK(todo_sound_fnv1a("foobar") == 0xBF9CF968u, "fnv foobar");
  {
    TodoSoundList a = make({{"b", false}, {"a", true}});
    CHECK(a.open_count == 1 && a.open_uids.size() == 1 && a.all_uids.size() == 2, "builder counts");
    CHECK(a.all_uids[0] < a.all_uids[1], "builder sorts");
    CHECK(a.signature != make({{"a", true}, {"b", false}}).signature, "signature is order sensitive");
    CHECK(a.signature != make({{"b", false}, {"a", false}}).signature, "signature sees completion");
    CHECK(a.signature == make({{"b", false}, {"a", true}}).signature, "signature is stable");
  }

  // Baseline is silent, and nothing is pending.
  {
    TodoSoundCore c;
    c.reset(1);
    c.on_state(0, make({{"a", false}, {"b", false}}), 1000);
    CHECK(!c.poll(1000), "baseline: no request");
    CHECK(!c.poll(10000), "baseline: no request later");
    CHECK(c.next_wakeup_ms(1000) == 1000 + 60000, "baseline: wakeup is the reminder");
  }

  // One add: ADDED after 2 s, not before; the request carries the rtttl, pin and count.
  {
    TodoSoundCore c;
    c.reset(1);
    c.on_state(0, make({{"a", false}}), 0);
    c.on_state(0, make({{"a", false}, {"b", false}}), 5000);
    CHECK(c.next_wakeup_ms(5000) == 7000, "add: wakeup at settle");
    CHECK(!c.poll(5000), "add: not yet");
    CHECK(!c.poll(6999), "add: not at 1999 ms");
    auto r = c.poll(7000);
    CHECK(r && r->kind == TodoSoundKind::ADDED && r->list == 0, "add: ADDED at 2 s");
    CHECK(r && r->added_count == 1 && r->pin_seconds == 45 && r->rtttl == "added:d=4,o=5,b=100:c", "add: payload");
    CHECK(!c.poll(7000), "add: only one");
    CHECK(c.next_wakeup_ms(7001) == 5000 + 60000, "add: only the reminder is pending while playing");
    c.on_finished(8000);
    CHECK(!c.poll(20000), "add: nothing after");
  }

  // Five adds 300 ms apart: one ADDED, count 5, 2 s after the last.
  {
    TodoSoundCore c;
    c.reset(1);
    Items items;
    c.on_state(0, make(items), 0);
    for (int i = 0; i < 5; i++) {
      items.push_back({"i" + std::to_string(i), false});
      c.on_state(0, make(items), 1000 + i * 300);
    }
    CHECK(!c.poll(2200 + 1999), "burst: not before last+2s");
    auto r = c.poll(2200 + 2000);
    CHECK(r && r->added_count == 5, "burst: count 5");
    c.on_finished(9000);
    CHECK(!c.poll(100000 - 90000), "burst: a single sound");
  }

  // Reopen is silent; so are completing and renaming-free changes.
  {
    TodoSoundCore c;
    c.reset(1);
    c.on_state(0, make({{"a", true}, {"b", false}}), 0);
    c.on_state(0, make({{"a", false}, {"b", false}}), 1000);
    CHECK(!c.poll(10000), "reopen: silent");
    c.on_state(0, make({{"a", false}, {"b", true}}), 11000);
    CHECK(!c.poll(20000), "complete: silent");
  }

  // Two lists added together: two requests, the second GAP after the first's on_finished.
  {
    TodoSoundCore c;
    c.reset(2);
    c.on_state(0, make({{"a", false}}), 0);
    c.on_state(1, make({{"x", false}}), 0);
    c.on_state(0, make({{"a", false}, {"b", false}}), 1000);
    c.on_state(1, make({{"x", false}, {"y", false}}), 1000);
    auto r1 = c.poll(3000);
    CHECK(r1 && r1->list == 0, "two lists: first is list 0");
    CHECK(!c.poll(3500), "two lists: second waits while the first plays");
    c.on_finished(5000);
    CHECK(!c.poll(5000), "two lists: gap, at finish");
    CHECK(!c.poll(7999), "two lists: gap, just before");
    CHECK(c.next_wakeup_ms(5000) == 8000, "two lists: wakeup at finish + gap");
    auto r2 = c.poll(8000);
    CHECK(r2 && r2->list == 1, "two lists: second after gap");
  }

  // Reminder exactly at the interval, not before; restarts after firing; stops once there is nothing open.
  {
    TodoSoundCore c;
    c.reset(1);
    c.on_state(0, make({{"a", false}}), 1000);
    CHECK(!c.poll(60999), "reminder: not before");
    auto r = c.poll(61000);
    CHECK(r && r->kind == TodoSoundKind::REMINDER && r->rtttl == "rem:d=4,o=5,b=100:e" && r->added_count == 0, "reminder: at interval");
    c.on_finished(62000);
    CHECK(!c.poll(120999), "reminder: clock restarted at the first one");
    CHECK(c.poll(121000).has_value(), "reminder: second one");
    c.on_finished(122000);
    c.on_state(0, make({{"a", true}}), 123000);  // Everything done
    CHECK(!c.poll(1000000), "reminder: none at open_count 0");
    CHECK(c.next_wakeup_ms(123000) == INT64_MAX, "reminder: no wakeup at open_count 0");
  }

  // A tick (signature change) restarts the reminder clock.
  {
    TodoSoundCore c;
    c.reset(1);
    c.on_state(0, make({{"a", false}, {"b", false}}), 0);
    c.on_state(0, make({{"a", true}, {"b", false}}), 50000);
    CHECK(!c.poll(60000), "tick: original deadline passed silently");
    CHECK(!c.poll(109999), "tick: restarted");
    CHECK(c.poll(110000).has_value(), "tick: reminder at tick + interval");
  }

  // An unchanged state (same signature) does not restart the clock.
  {
    TodoSoundCore c;
    c.reset(1);
    c.on_state(0, make({{"a", false}}), 0);
    c.on_state(0, make({{"a", false}}), 50000);
    CHECK(c.poll(60000).has_value(), "repeat state: clock not restarted");
  }

  // Empty sounds: no requests at all.
  {
    TodoSoundCore c;
    c.reset(1);
    c.on_state(0, make({{"a", false}}, "", ""), 0);
    c.on_state(0, make({{"a", false}, {"b", false}}, "", ""), 1000);
    CHECK(!c.poll(5000), "no added sound: none");
    CHECK(!c.poll(10000000), "no reminder sound: none");
    CHECK(c.next_wakeup_ms(5000) == INT64_MAX, "no sounds: no wakeup");
  }

  // Unavailable (or cleared) then available again is a baseline: silent, even with new items.
  {
    TodoSoundCore c;
    c.reset(1);
    c.on_state(0, make({{"a", false}}), 0);
    c.on_state(0, unavailable({{"a", false}}), 1000);
    c.on_state(0, make({{"a", false}, {"b", false}}), 2000);
    CHECK(!c.poll(10000), "unavailable then back: silent");
    c.on_state(0, absent(), 11000);
    c.on_state(0, make({{"a", false}, {"b", false}, {"c", false}}), 12000);
    CHECK(!c.poll(20000), "absent then back: silent");
    // ...but the next add is heard.
    c.on_state(0, make({{"a", false}, {"b", false}, {"c", false}, {"d", false}}), 21000);
    CHECK(c.poll(23000).has_value(), "add after re-baseline: heard");
  }

  // Gone drops a queued entry and a pending settle.
  {
    TodoSoundCore c;
    c.reset(2);
    c.on_state(0, make({{"a", false}}), 0);
    c.on_state(1, make({{"x", false}}), 0);
    c.on_state(0, make({{"a", false}, {"b", false}}), 1000);
    c.on_state(1, make({{"x", false}, {"y", false}}), 1000);
    auto r = c.poll(3000);  // List 0 plays; list 1 is queued
    CHECK(r && r->list == 0, "gone: list 0 first");
    c.on_state(1, absent(), 3500);
    c.on_finished(4000);
    CHECK(!c.poll(20000), "gone: queued entry dropped");

    c.on_state(0, make({{"a", false}}), 30000);      c.on_state(0, make({{"a", false}, {"n", false}}), 31000);
    c.on_state(0, make({{"a", true}, {"n", true}}), 31500);  // All done inside the settle window
    CHECK(!c.poll(40000), "gone: pending settle dropped at open_count 0");
  }

  // A queued reminder is replaced by an ADDED for the same list; a second reminder isn't queued while queued.
  {
    TodoSoundCore c;
    c.reset(2);
    c.on_state(0, make({{"a", false}}), 0);
    c.on_state(1, make({{"x", false}}), 0);
    auto r = c.poll(60000);  // Both reminders come due; list 0 starts, list 1 queued
    CHECK(r && r->list == 0 && r->kind == TodoSoundKind::REMINDER, "replace: list 0 reminder");
    c.on_state(1, make({{"x", false}, {"y", false}}), 61000);
    auto none = c.poll(63000);  // ADDED for list 1 replaces its queued reminder; list 0 still playing
    CHECK(!none, "replace: still playing");
    c.on_finished(64000);
    auto r2 = c.poll(67000);
    CHECK(r2 && r2->list == 1 && r2->kind == TodoSoundKind::ADDED && r2->added_count == 1, "replace: ADDED not REMINDER");
    c.on_finished(68000);
    CHECK(!c.poll(70000), "replace: only one for list 1");
  }

  // reset() clears the queue and makes every list unknown (baseline again).
  {
    TodoSoundCore c;
    c.reset(1);
    c.on_state(0, make({{"a", false}}), 0);
    c.on_state(0, make({{"a", false}, {"b", false}}), 1000);
    c.reset(1);
    CHECK(!c.poll(10000), "reset: pending add dropped");
    c.on_state(0, make({{"a", false}, {"b", false}, {"c", false}}), 11000);
    CHECK(!c.poll(20000), "reset: next state is a baseline");
    c.on_state(0, make({{"a", false}, {"b", false}, {"c", false}, {"d", false}}), 21000);
    c.reset(1);
    CHECK(!c.poll(30000), "reset: queue cleared");
    CHECK(c.next_wakeup_ms(30000) == INT64_MAX, "reset: no wakeup");
  }

  // Out of range list index is ignored; settings changes apply to the next sound.
  {
    TodoSoundCore c;
    c.reset(1);
    c.on_state(5, make({{"a", false}}), 0);
    c.on_state(0, make({{"a", false}}), 0);
    c.on_state(0, make({{"a", false}, {"b", false}}, "new:d=4,o=5,b=100:g"), 1000);
    auto r = c.poll(3000);
    CHECK(r && r->rtttl == "new:d=4,o=5,b=100:g", "settings: latest sound used");
  }

  // Interval <= 0 means 900 s.
  {
    TodoSoundCore c;
    c.reset(1);
    c.on_state(0, make({{"a", false}}, "x", "r", 0), 0);
    CHECK(!c.poll(899999), "interval 0: not before 900 s");
    CHECK(c.poll(900000).has_value(), "interval 0: at 900 s");
  }

  // The first sound is not delayed by the gap (nothing has finished yet), and a finish before any request is harmless.
  {
    TodoSoundCore c;
    c.reset(1);
    c.on_finished(500);
    c.on_state(0, make({{"a", false}}), 1000);
    c.on_state(0, make({{"a", false}, {"b", false}}), 1100);
    CHECK(!c.poll(3099), "gap: settle still applies");
    CHECK(!c.poll(3100), "gap: settled but only 2.6 s since the last finish");
    CHECK(c.next_wakeup_ms(3100) == 3500, "gap: wakeup at finish + gap");
    CHECK(c.poll(3500).has_value(), "gap: plays once settled and the gap has passed");
  }

  if (failures) {
    std::printf("%d failure(s)\n", failures);
    return 1;
  }
  std::printf("todo_sounds: all passed\n");
  return 0;
}

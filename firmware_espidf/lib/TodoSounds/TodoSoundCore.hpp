// The to-do sounds' decision logic (TODO_SOUNDS_PLAN.md §4.3): which list's sound plays when. Plain C++17, no
// ESP-IDF, LVGL or logging, so test/host/todo_sounds/build.sh can run it on the host. The caller (the wiring)
// owns the clock, the MQTT subscriptions and the buzzer; it feeds states in, asks what to play, and says when
// a sound ended. Not thread-safe: the caller serializes access.
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

// How long after the last add the ADDED sound is queued (a burst of adds makes one sound).
constexpr int64_t TODO_SOUND_SETTLE_MS = 2000;
// Minimum quiet time between one sound ending and the next starting.
constexpr int64_t TODO_SOUND_GAP_MS = 3000;
// Reminder interval used when the settings carry <= 0.
constexpr int32_t TODO_SOUND_DEFAULT_REMINDER_S = 900;

// FNV-1a, 32 bit.
uint32_t todo_sound_fnv1a(std::string_view s);

struct TodoSoundSettings {
  std::string added_sound, reminder_sound;  // RTTTL; empty = none
  int32_t reminder_interval_s = 900;        // <= 0 -> 900
  int32_t pin_seconds = 60;
};

// What the core keeps of one list state.
struct TodoSoundList {
  bool present = false;               // false: empty payload (cleared) or not received
  bool available = false;
  int32_t open_count = 0;
  std::vector<uint32_t> open_uids;    // FNV-1a 32 of each open item's uid, sorted
  std::vector<uint32_t> all_uids;     // The same for every item, open or completed, sorted
  uint32_t signature = 0;             // FNV-1a over every item's (uid, completed), in order: "the list changed"
  TodoSoundSettings settings;
};

// Fills a TodoSoundList's hash fields item by item, in the state's order:
//   TodoSoundListBuilder b;  for each item: b.add_item(uid, completed);  b.finish(list);
// finish() sets open_count, open_uids, all_uids (sorted) and signature; the caller sets present, available, settings.
class TodoSoundListBuilder {
public:
  void add_item(std::string_view uid, bool completed);
  void finish(TodoSoundList &out);

private:
  std::vector<uint32_t> _open, _all;
  uint32_t _signature = 2166136261u;
};

enum class TodoSoundKind { ADDED, REMINDER };

// A sound for the caller to play now. Stays "playing" until on_finished().
struct TodoSoundRequest {
  size_t list;                // Index into the topic set given to reset()
  TodoSoundKind kind;
  std::string rtttl;
  int32_t pin_seconds;        // The list's settings at the time it was queued
  int32_t added_count = 0;    // ADDED: items added in the settled burst (for the "(+N)" log); REMINDER: 0
};

class TodoSoundCore {
public:
  // New topic set: every list unknown, queue and pending adds empty. A sound already handed out stays "playing"
  // until its on_finished(), which the caller must still send.
  void reset(size_t lists);
  // A list's latest state. now_ms: any monotonic clock, the same one for every call.
  void on_state(size_t list, const TodoSoundList &state, int64_t now_ms);
  // The sound to start now, if any. Call after on_state, on_finished, and when the next_wakeup_ms() time arrives.
  std::optional<TodoSoundRequest> poll(int64_t now_ms);
  // The sound poll() returned ended, or couldn't start (muted, unparseable, play() refused).
  void on_finished(int64_t now_ms);
  // When poll() may next have work (<= now_ms: now); INT64_MAX: nothing until the next on_state/on_finished.
  int64_t next_wakeup_ms(int64_t now_ms) const;

private:
  struct Entry {  // One queued sound
    size_t list;
    TodoSoundKind kind;
    int32_t added_count;
  };
  struct List {
    bool known = false;  // A baseline has been recorded since reset() or the last absence
    bool queued = false;
    int32_t open_count = 0;
    uint32_t signature = 0;
    std::vector<uint32_t> all_uids;     // The previous state's, to tell new items from reopened ones
    int64_t clock_ms = 0;               // Reminder clock: last progress (or last reminder)
    int64_t settle_deadline_ms = -1;    // -1: no add pending
    int32_t pending_adds = 0;
    TodoSoundSettings settings;
  };

  static int64_t interval_ms(const List &l);
  static bool reminder_possible(const List &l);
  void drop_list(size_t list);
  void queue(size_t list, TodoSoundKind kind, int32_t added_count);

  std::vector<List> _lists;
  std::vector<Entry> _queue;
  bool _playing = false;
  bool _have_finished = false;
  int64_t _last_finished_ms = 0;
};

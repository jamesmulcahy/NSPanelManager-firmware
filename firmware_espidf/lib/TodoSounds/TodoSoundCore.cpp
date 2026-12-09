#include "TodoSoundCore.hpp"

#include <algorithm>
#include <limits>

static constexpr uint32_t FNV_OFFSET = 2166136261u;
static constexpr uint32_t FNV_PRIME = 16777619u;

static uint32_t fnv_step(uint32_t h, uint8_t b) { return (h ^ b) * FNV_PRIME; }

uint32_t todo_sound_fnv1a(std::string_view s) {
  uint32_t h = FNV_OFFSET;
  for (unsigned char c : s)
    h = fnv_step(h, c);
  return h;
}

void TodoSoundListBuilder::add_item(std::string_view uid, bool completed) {
  uint32_t h = todo_sound_fnv1a(uid);
  _all.push_back(h);
  if (!completed)
    _open.push_back(h);
  // Signature: each item's uid bytes, a separator, then its completed flag, so ("ab", x) and ("a", "b"...) differ.
  for (unsigned char c : uid)
    _signature = fnv_step(_signature, c);
  _signature = fnv_step(_signature, 0);
  _signature = fnv_step(_signature, completed ? 1 : 0);
}

void TodoSoundListBuilder::finish(TodoSoundList &out) {
  std::sort(_open.begin(), _open.end());
  std::sort(_all.begin(), _all.end());
  out.open_count = (int32_t)_open.size();
  out.open_uids = std::move(_open);
  out.all_uids = std::move(_all);
  out.signature = _signature;
  _open.clear();
  _all.clear();
  _signature = FNV_OFFSET;
}

int64_t TodoSoundCore::interval_ms(const List &l) {
  int32_t s = l.settings.reminder_interval_s > 0 ? l.settings.reminder_interval_s : TODO_SOUND_DEFAULT_REMINDER_S;
  return (int64_t)s * 1000;
}

// A reminder may be queued for this list when it is tracked, has open items and a reminder sound, and isn't queued.
bool TodoSoundCore::reminder_possible(const List &l) {
  return l.known && !l.queued && l.open_count > 0 && !l.settings.reminder_sound.empty();
}

void TodoSoundCore::reset(size_t lists) {
  _lists.assign(lists, List());
  _queue.clear();
}

void TodoSoundCore::drop_list(size_t list) {
  List &l = _lists[list];
  l.settle_deadline_ms = -1;
  l.pending_adds = 0;
  if (l.queued) {
    _queue.erase(std::remove_if(_queue.begin(), _queue.end(), [list](const Entry &e) { return e.list == list; }), _queue.end());
    l.queued = false;
  }
}

void TodoSoundCore::queue(size_t list, TodoSoundKind kind, int32_t added_count) {
  List &l = _lists[list];
  if (l.queued) {
    for (Entry &e : _queue) {
      if (e.list != list)
        continue;
      // An ADDED replaces a queued REMINDER in place; a second ADDED just adds to the count.
      if (kind == TodoSoundKind::ADDED) {
        e.added_count = (e.kind == TodoSoundKind::ADDED ? e.added_count : 0) + added_count;
        e.kind = TodoSoundKind::ADDED;
      }
      return;
    }
    return;
  }
  _queue.push_back({list, kind, added_count});
  l.queued = true;
}

void TodoSoundCore::on_state(size_t list, const TodoSoundList &state, int64_t now_ms) {
  if (list >= _lists.size())
    return;
  List &l = _lists[list];
  l.settings = state.settings;

  if (!state.present || !state.available) {
    // Gone: forget the baseline, so coming back is a baseline again (silent).
    drop_list(list);
    l.known = false;
    l.open_count = 0;
    l.all_uids.clear();
    return;
  }

  if (!l.known) {
    // Baseline: record, start the reminder clock, no sound.
    l.known = true;
    l.clock_ms = now_ms;
  } else {
    int32_t added = 0;
    for (uint32_t uid : state.open_uids)
      if (!std::binary_search(l.all_uids.begin(), l.all_uids.end(), uid))
        added++;
    if (added > 0) {
      l.pending_adds += added;
      l.settle_deadline_ms = now_ms + TODO_SOUND_SETTLE_MS;
    }
    if (state.signature != l.signature)
      l.clock_ms = now_ms;
  }
  l.signature = state.signature;
  l.open_count = state.open_count;
  l.all_uids = state.all_uids;

  if (state.open_count <= 0)
    drop_list(list);  // Nothing open: no pending add, no queued sound (a reminder would be pointless)
}

std::optional<TodoSoundRequest> TodoSoundCore::poll(int64_t now_ms) {
  for (size_t i = 0; i < _lists.size(); i++) {
    List &l = _lists[i];
    if (l.settle_deadline_ms >= 0 && now_ms >= l.settle_deadline_ms) {
      int32_t count = l.pending_adds;
      l.settle_deadline_ms = -1;
      l.pending_adds = 0;
      if (l.known && !l.settings.added_sound.empty())
        queue(i, TodoSoundKind::ADDED, count);
    }
    if (reminder_possible(l) && now_ms - l.clock_ms >= interval_ms(l)) {
      queue(i, TodoSoundKind::REMINDER, 0);
      l.clock_ms = now_ms;
    }
  }

  if (_playing || _queue.empty())
    return std::nullopt;
  if (_have_finished && now_ms - _last_finished_ms < TODO_SOUND_GAP_MS)
    return std::nullopt;

  Entry e = _queue.front();
  _queue.erase(_queue.begin());
  List &l = _lists[e.list];
  l.queued = false;
  TodoSoundRequest req;
  req.list = e.list;
  req.kind = e.kind;
  req.rtttl = e.kind == TodoSoundKind::ADDED ? l.settings.added_sound : l.settings.reminder_sound;
  req.pin_seconds = l.settings.pin_seconds;
  req.added_count = e.added_count;
  _playing = true;
  return req;
}

void TodoSoundCore::on_finished(int64_t now_ms) {
  _playing = false;
  _have_finished = true;
  _last_finished_ms = now_ms;
}

int64_t TodoSoundCore::next_wakeup_ms(int64_t now_ms) const {
  int64_t next = std::numeric_limits<int64_t>::max();
  for (const List &l : _lists) {
    if (l.settle_deadline_ms >= 0)
      next = std::min(next, l.settle_deadline_ms);
    if (reminder_possible(l))
      next = std::min(next, l.clock_ms + interval_ms(l));
  }
  if (!_queue.empty() && !_playing) {
    int64_t ready = _have_finished ? _last_finished_ms + TODO_SOUND_GAP_MS : now_ms;
    next = std::min(next, ready);
  }
  if (next != std::numeric_limits<int64_t>::max() && next < now_ms)
    next = now_ms;
  return next;
}

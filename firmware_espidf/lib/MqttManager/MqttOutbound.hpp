#pragma once
// MqttManager::publish_async()'s message handling: one allocation per message, the deadline, the drop
// reasons and their counts. Plain C++ with no ESP-IDF calls: the clock, the allocator, the queue and
// the connection state are passed in, so it is tested on the host (test/host/mqtt_outbound). The
// queue and the sender task (mqtt_out) live in MqttManager.cpp. Design: PUBLISH_ASYNC_PLAN.md, issue #121.
//
// Contexts, on the panel:
//   - publish_async(): any task. Never blocks (the queue send has no timeout).
//   - next()/finish(): the sender task (mqtt_out), and nowhere else.
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace mqtt {

enum class DropReason : uint8_t {
  FULL,         // The queue had no room.
  DISCONNECTED, // MQTT was not connected when the message was queued or when it came up for sending.
  NOMEM,        // Neither PSRAM nor internal RAM had room for the copy.
  STALE,        // It waited longer than its max_age_ms.
  COUNT,
};

/**
 * A queued publish. The topic (NUL-terminated) and then the payload (also NUL-terminated, so esp-mqtt's
 * "length 0 means strlen" rule sees an empty payload) follow the header in the same allocation.
 */
struct OutboundMessage {
  int64_t enqueued_us;
  uint32_t max_age_ms; // 0 = never expires.
  uint32_t topic_len;
  uint32_t payload_len;
  int8_t qos;
  bool retain;

  const char *topic() const { return reinterpret_cast<const char *>(this + 1); }
  const uint8_t *payload() const { return reinterpret_cast<const uint8_t *>(this + 1) + topic_len + 1; }
  /** True if the message has waited longer than its deadline by now_us. */
  bool expired(int64_t now_us) const { return max_age_ms != 0 && now_us - enqueued_us > static_cast<int64_t>(max_age_ms) * 1000; }
  /** Bytes to allocate for a message with this topic and payload. */
  static size_t size_for(size_t topic_len, size_t payload_len) { return sizeof(OutboundMessage) + topic_len + 1 + payload_len + 1; }
};

struct OutboundHooks {
  int64_t (*now_us)() = nullptr;               // Monotonic clock. Required.
  void *(*alloc)(size_t size) = nullptr;       // Preferred allocator (PSRAM on the panel). Required.
  void *(*alloc_fallback)(size_t size) = nullptr; // Tried when alloc fails (internal RAM on the panel). Optional.
  void (*free)(void *pointer) = nullptr;       // Required.
  bool (*connected)() = nullptr;               // Is MQTT connected? Required.
  bool (*queue_send)(OutboundMessage *message) = nullptr; // Never blocks. False when full. Required.
  OutboundMessage *(*queue_receive)() = nullptr; // Never blocks. Null when empty. Required.
  size_t (*queue_depth)() = nullptr;           // Messages queued, for the high-water mark. Optional.
  void (*wake)() = nullptr;                    // The queue has a message for next(). Must not block. Optional.
  // A message was dropped (any task, no lock held; must not block). topic is the message's, not NUL-terminated.
  void (*on_drop)(DropReason reason, std::string_view topic) = nullptr;
};

struct OutboundStats {
  uint32_t dropped[static_cast<size_t>(DropReason::COUNT)] = {};
  uint32_t high_water = 0; // Most messages ever queued at once.
};

class Outbound {
public:
  explicit Outbound(const OutboundHooks &hooks) : _hooks(hooks) {}

  /**
   * Copy the message and queue it for the sender. Never blocks.
   * @param max_age_ms drop it, as stale, if it is still queued after this long. 0 = no deadline.
   * @return false if it was dropped (the reason is counted and reported to Hooks::on_drop).
   */
  bool publish_async(std::string_view topic, const void *data, size_t length, bool retain, int qos, uint32_t max_age_ms);

  /**
   * The next message to publish, or null if the queue is empty. Messages that went stale, or that
   * come up while MQTT is down, are dropped (and counted) on the way. The caller publishes it, then
   * calls finish().
   */
  OutboundMessage *next();

  /** Free a message from next() once it was published (or failed to). Returns how long it was queued, from enqueue to now, in us. */
  int64_t finish(OutboundMessage *message);

  OutboundStats stats() const;

private:
  void _drop(DropReason reason, std::string_view topic);

  OutboundHooks _hooks;
  std::atomic<uint32_t> _dropped[static_cast<size_t>(DropReason::COUNT)] = {};
  std::atomic<uint32_t> _high_water{0};
};

} // namespace mqtt

#include "MqttOutbound.hpp"

#include <cstring>

namespace mqtt {

void Outbound::_drop(DropReason reason, std::string_view topic) {
  _dropped[static_cast<size_t>(reason)].fetch_add(1, std::memory_order_relaxed);
  if (_hooks.on_drop != nullptr) {
    _hooks.on_drop(reason, topic);
  }
}

bool Outbound::publish_async(std::string_view topic, const void *data, size_t length, bool retain, int qos, uint32_t max_age_ms) {
  if (!_hooks.connected()) {
    _drop(DropReason::DISCONNECTED, topic);
    return false;
  }
  size_t size = OutboundMessage::size_for(topic.size(), length);
  void *memory = _hooks.alloc(size);
  if (memory == nullptr && _hooks.alloc_fallback != nullptr) {
    memory = _hooks.alloc_fallback(size);
  }
  if (memory == nullptr) {
    _drop(DropReason::NOMEM, topic);
    return false;
  }
  auto *message = static_cast<OutboundMessage *>(memory);
  message->enqueued_us = _hooks.now_us();
  message->max_age_ms = max_age_ms;
  message->topic_len = static_cast<uint32_t>(topic.size());
  message->payload_len = static_cast<uint32_t>(length);
  message->qos = static_cast<int8_t>(qos);
  message->retain = retain;
  char *topic_at = reinterpret_cast<char *>(message + 1);
  if (!topic.empty()) {
    memcpy(topic_at, topic.data(), topic.size());
  }
  topic_at[topic.size()] = '\0';
  uint8_t *payload_at = reinterpret_cast<uint8_t *>(topic_at) + topic.size() + 1;
  if (length > 0) {
    memcpy(payload_at, data, length);
  }
  payload_at[length] = 0;

  if (!_hooks.queue_send(message)) {
    _hooks.free(message);
    _drop(DropReason::FULL, topic);
    return false;
  }
  if (_hooks.queue_depth != nullptr) {
    uint32_t depth = static_cast<uint32_t>(_hooks.queue_depth());
    uint32_t seen = _high_water.load(std::memory_order_relaxed);
    while (depth > seen && !_high_water.compare_exchange_weak(seen, depth, std::memory_order_relaxed)) {
    }
  }
  if (_hooks.wake != nullptr) {
    _hooks.wake();
  }
  return true;
}

OutboundMessage *Outbound::next() {
  while (OutboundMessage *message = _hooks.queue_receive()) {
    std::string_view topic(message->topic(), message->topic_len);
    DropReason reason;
    if (message->expired(_hooks.now_us())) {
      reason = DropReason::STALE;
    } else if (!_hooks.connected()) {
      reason = DropReason::DISCONNECTED;
    } else {
      return message;
    }
    _drop(reason, topic); // Before the free: topic points into the message.
    _hooks.free(message);
  }
  return nullptr;
}

int64_t Outbound::finish(OutboundMessage *message) {
  int64_t waited_us = _hooks.now_us() - message->enqueued_us;
  _hooks.free(message);
  return waited_us;
}

OutboundStats Outbound::stats() const {
  OutboundStats out;
  for (size_t i = 0; i < static_cast<size_t>(DropReason::COUNT); i++) {
    out.dropped[i] = _dropped[i].load(std::memory_order_relaxed);
  }
  out.high_water = _high_water.load(std::memory_order_relaxed);
  return out;
}

} // namespace mqtt

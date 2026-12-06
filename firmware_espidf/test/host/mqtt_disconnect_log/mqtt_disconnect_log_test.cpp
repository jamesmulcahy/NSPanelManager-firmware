#include <MqttDisconnectLog.hpp>
#include <cstdio>
#include <cstring>
#include <vector>

using namespace mqtt;
using namespace mqtt::disconnect_codes;

static int failures = 0;
#define CHECK(cond)                                                            \
  do {                                                                         \
    if (!(cond)) {                                                             \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);              \
      failures++;                                                              \
    }                                                                          \
  } while (0)

static DisconnectInputs transport_error(int tls_err, int sock_errno) {
  DisconnectInputs in;
  in.error.seen = true;
  in.error.error_type = ERROR_TYPE_TCP_TRANSPORT;
  in.error.esp_tls_last_esp_err = tls_err;
  in.error.esp_transport_sock_errno = sock_errno;
  return in;
}

static void test_classify() {
  // No error before the drop: esp-mqtt's keepalive (no PINGRESP) and write timeouts.
  CHECK(classify_disconnect(DisconnectInputs{}) == DisconnectReason::TIMEOUT);

  // A reset, or a connect that failed.
  CHECK(classify_disconnect(transport_error(0, 104)) == DisconnectReason::TRANSPORT);
  CHECK(classify_disconnect(transport_error(0x8004, 113)) == DisconnectReason::TRANSPORT);

  // EOF: the broker closed the connection.
  CHECK(classify_disconnect(transport_error(TLS_TCP_CLOSED_FIN, 0)) == DisconnectReason::CLOSED_BY_BROKER);

  // Out of memory, from esp-tls or the socket; it wins over EOF in the same report.
  CHECK(classify_disconnect(transport_error(ESP_ERR_NO_MEM_CODE, 0)) == DisconnectReason::NO_MEM);
  CHECK(classify_disconnect(transport_error(0, ERRNO_ENOMEM)) == DisconnectReason::NO_MEM);
  CHECK(classify_disconnect(transport_error(TLS_TCP_CLOSED_FIN, ERRNO_ENOBUFS)) == DisconnectReason::NO_MEM);

  DisconnectInputs refused;
  refused.error.seen = true;
  refused.error.error_type = ERROR_TYPE_CONNECTION_REFUSED;
  refused.error.connect_return_code = 5;
  CHECK(classify_disconnect(refused) == DisconnectReason::CONNECTION_REFUSED);

  DisconnectInputs odd;
  odd.error.seen = true;
  odd.error.error_type = 42;
  CHECK(classify_disconnect(odd) == DisconnectReason::UNKNOWN);

  // A requested drop beats whatever esp-mqtt reports while closing; a lost network beats both.
  DisconnectInputs requested = transport_error(TLS_TCP_CLOSED_FIN, 0);
  requested.requested = true;
  CHECK(classify_disconnect(requested) == DisconnectReason::REQUESTED);
  requested.network_lost = true;
  CHECK(classify_disconnect(requested) == DisconnectReason::NETWORK_DOWN);
  DisconnectInputs down = transport_error(0, 113);
  down.network_lost = true;
  CHECK(classify_disconnect(down) == DisconnectReason::NETWORK_DOWN);

  // Every reason has its own label.
  for (size_t a = 0; a < static_cast<size_t>(DisconnectReason::COUNT); a++) {
    for (size_t b = a + 1; b < static_cast<size_t>(DisconnectReason::COUNT); b++) {
      CHECK(std::strcmp(disconnect_reason_name(static_cast<DisconnectReason>(a)), disconnect_reason_name(static_cast<DisconnectReason>(b))) != 0);
    }
  }
}

struct Taken {
  DisconnectRecord record;
  uint32_t lost;
};

template <size_t N> static std::vector<Taken> take(DisconnectLog<N> &log) {
  std::vector<Taken> out;
  log.take_unreported([&](const DisconnectRecord &r, uint32_t lost) { out.push_back({r, lost}); });
  return out;
}

static DisconnectRecord dropped(uint32_t uptime_ms, DisconnectReason reason) {
  DisconnectRecord r;
  r.uptime_ms = uptime_ms;
  r.connected_ms = 1000;
  r.reason = reason;
  return r;
}

static DisconnectRecord failed_attempt(uint32_t uptime_ms, int sock_errno) {
  DisconnectRecord r;
  r.uptime_ms = uptime_ms;
  r.connected_ms = 0;
  r.reason = DisconnectReason::TRANSPORT;
  r.error_type = ERROR_TYPE_TCP_TRANSPORT;
  r.sock_errno = sock_errno;
  return r;
}

static void test_ring() {
  DisconnectLog<4> log;
  CHECK(take(log).empty());

  // Records come out once, oldest first.
  log.push(dropped(1, DisconnectReason::TIMEOUT));
  log.push(dropped(2, DisconnectReason::TRANSPORT));
  auto got = take(log);
  CHECK(got.size() == 2);
  CHECK(got[0].record.uptime_ms == 1 && got[1].record.uptime_ms == 2);
  CHECK(got[0].lost == 0);
  CHECK(take(log).empty());

  // Overflow: the newest N are kept, and the first one says how many were lost.
  for (uint32_t i = 10; i < 16; i++) {
    log.push(dropped(i, DisconnectReason::TIMEOUT));
  }
  got = take(log);
  CHECK(got.size() == 4);
  CHECK(got[0].record.uptime_ms == 12 && got[3].record.uptime_ms == 15);
  CHECK(got[0].lost == 2 && got[1].lost == 0);

  // Identical failed attempts fold into one record that keeps the latest time.
  log.push(dropped(20, DisconnectReason::NETWORK_DOWN));
  log.push(failed_attempt(21, 113));
  log.push(failed_attempt(24, 113));
  log.push(failed_attempt(27, 113));
  log.push(failed_attempt(30, 104)); // A different error starts a new record.
  got = take(log);
  CHECK(got.size() == 3);
  CHECK(got[1].record.repeats == 3 && got[1].record.uptime_ms == 27);
  CHECK(got[2].record.repeats == 1 && got[2].record.sock_errno == 104);

  // A reported record is never folded into: the next attempt is news.
  log.push(failed_attempt(33, 104));
  got = take(log);
  CHECK(got.size() == 1 && got[0].record.repeats == 1);

  // A dropped connection is never folded, even after an identical failure.
  log.push(failed_attempt(40, 104));
  DisconnectRecord up = failed_attempt(41, 104);
  up.connected_ms = 5000;
  log.push(up);
  CHECK(take(log).size() == 2);
}

int main() {
  test_classify();
  test_ring();
  if (failures != 0) {
    std::printf("%d failure(s)\n", failures);
    return 1;
  }
  std::printf("mqtt_disconnect_log: all tests passed\n");
  return 0;
}

#if defined(BOARD_CUSTOM)
#include "ScreenRecorder.hpp"
#include "ScreenRecorderPure.hpp"

// ConfigManager first: PlatformIO finds a library by its includes, and PanelMetrics.hpp needs its ConfigSaveCaller.hpp.
#include <ConfigManager.hpp>
#include <DsiDisplay.hpp>
#include <PanelMetrics.hpp>
#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <driver/jpeg_encode.h>
#include <esp_cache.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <sys/socket.h>

static const char *TAG = "ScreenRecorder";

using namespace ScreenRecorderPure;

namespace {

constexpr uint32_t FRAME_BYTES = DsiDisplay::PANEL_SIZE * DsiDisplay::PANEL_SIZE * sizeof(uint16_t);
// A frame that takes longer than this to send, over all its pieces, ends the stream: half a frame on the wire
// cannot be skipped. (A client that is merely slow loses frames instead: the slots overwrite each other.)
constexpr int64_t FRAME_SEND_BUDGET_US = 5000000;
constexpr size_t SEND_PIECE = 16 * 1024;
// A send that took this long counts as a stall (nspanel_screencast_send_stalls_total).
constexpr int64_t STALL_US = 200000;
constexpr int64_t LOG_INTERVAL_US = 5000000;
constexpr int64_t PEER_CHECK_INTERVAL_US = 1000000;
constexpr size_t TOUCH_BATCH = 12;

struct Slot {
  uint8_t *data = nullptr; // Never freed once allocated
  size_t capacity = 0;
  size_t size = 0; // READY and SENDING: the JPEG's bytes, then "\r\n"
  int64_t t_us = 0;
};

struct Pending {
  const void *frame = nullptr;
  int64_t t_us = 0;
  uint32_t seq = 0;
  bool valid = false;
};

struct Session {
  httpd_req_t *req = nullptr;
  Params params;
};

// Guards everything below up to the next blank line. Sections are a few copies long, never a call.
portMUX_TYPE state_lock = portMUX_INITIALIZER_UNLOCKED;
Pending pending;
const void *encoding_frame = nullptr; // The buffer the encoder is reading now
bool encoding_torn = false;           // show() gave up waiting while it was
std::array<SlotInfo, ScreenRecorder::SLOTS> slot_info;
uint32_t config_generation = 0; // Bumped by every start, so the encoder re-reads fps and quality
int config_fps = DEFAULT_FPS;
int config_quality = DEFAULT_QUALITY;
uint32_t frame_seq = 0;      // Frames shown since the start
uint32_t dropped_total = 0;  // Since the start: torn, failed and overwritten frames (X-Dropped)
StatsWindow window;
int64_t window_start_us = 0; // The streamer task only: when `window` was last taken

std::array<Slot, ScreenRecorder::SLOTS> slots;
jpeg_encoder_handle_t engine = nullptr;
SemaphoreHandle_t done = nullptr; // Given when the encoder lets go of a buffer
TaskHandle_t encoder_task = nullptr;
TaskHandle_t streamer_task = nullptr;
bool resources_ready = false; // handle_request() only: on the web server's one task

std::atomic<bool> recording_flag{false};
std::atomic<bool> touches_flag{false};
std::atomic<bool> busy{false}; // A client has the stream (or is about to)
std::atomic<bool> session_pending{false};
Session session;
SpscRing<TouchEvent, 64> touch_ring;

uint32_t ticks_for_us(int64_t us) { return delay_ticks(us, 1000000 / configTICK_RATE_HZ); }

// ---- The encoder task ----

void encoder_main(void *) {
  FpsGate gate;
  uint32_t generation = 0;
  uint32_t last_taken_seq = 0;
  TickType_t timeout = portMAX_DELAY;
  for (;;) {
    // One notification slot: this task is only ever woken for "a frame is pending", and it re-reads the
    // state whatever woke it. The JPEG driver waits on its own queue, not on a notification.
    ulTaskNotifyTake(pdTRUE, timeout);
    timeout = portMAX_DELAY;
    while (recording_flag.load()) {
      portENTER_CRITICAL(&state_lock);
      const bool has_pending = pending.valid;
      const uint32_t wanted_generation = config_generation;
      const int fps = config_fps;
      portEXIT_CRITICAL(&state_lock);
      if (!has_pending) {
        break;
      }
      if (wanted_generation != generation) {
        generation = wanted_generation;
        gate.set_fps(fps);
        gate.reset();
        last_taken_seq = 0;
      }
      const int64_t delay = gate.delay_us(esp_timer_get_time());
      if (delay > 0) {
        timeout = ticks_for_us(delay);
        break; // A newer frame may replace this one meanwhile: the newest goes when it is due
      }

      // Claim the newest frame and a slot to write it to.
      Pending frame;
      int slot_index = -1;
      bool overwrote = false;
      int quality = DEFAULT_QUALITY;
      uint32_t skipped = 0;
      portENTER_CRITICAL(&state_lock);
      if (pending.valid) {
        frame = pending;
        pending.valid = false;
        encoding_frame = frame.frame;
        encoding_torn = false;
        quality = config_quality;
        skipped = skipped_between(last_taken_seq, frame.seq);
        last_taken_seq = frame.seq;
        slot_index = slot_for_encoding(slot_info);
        if (slot_index >= 0) {
          overwrote = slot_info[slot_index].state == SlotState::READY;
          slot_info[slot_index].state = SlotState::ENCODING;
          if (overwrote) {
            dropped_total++;
            window.dropped++;
          }
        }
        window.skipped += skipped;
      }
      portEXIT_CRITICAL(&state_lock);
      if (!frame.valid) {
        break;
      }
      if (skipped > 0) {
        PanelMetrics::screencast_frames[PanelMetrics::SCREENCAST_SKIPPED].add(skipped);
      }
      if (overwrote) {
        PanelMetrics::screencast_frames[PanelMetrics::SCREENCAST_DROPPED].add();
      }

      uint32_t jpeg_bytes = 0;
      esp_err_t err = ESP_ERR_NOT_FOUND;
      const int64_t start_us = esp_timer_get_time();
      if (slot_index >= 0) {
        jpeg_encode_cfg_t config = {};
        config.height = DsiDisplay::PANEL_SIZE;
        config.width = DsiDisplay::PANEL_SIZE;
        config.src_type = JPEG_ENCODE_IN_FORMAT_RGB565;
        config.sub_sample = JPEG_DOWN_SAMPLING_YUV444;
        config.image_quality = static_cast<uint32_t>(quality);
        config.pixel_reverse = false;
        // Room kept for the "\r\n" that ends the part.
        err = jpeg_encoder_process(engine, &config, static_cast<const uint8_t *>(frame.frame), FRAME_BYTES, slots[slot_index].data,
                                   static_cast<uint32_t>(slots[slot_index].capacity - 2), &jpeg_bytes);
      }
      const int64_t end_us = esp_timer_get_time();
      gate.mark(start_us);

      // Let go of the buffer first: show() may be waiting.
      portENTER_CRITICAL(&state_lock);
      const bool torn = encoding_torn;
      encoding_frame = nullptr;
      encoding_torn = false;
      portEXIT_CRITICAL(&state_lock);
      xSemaphoreGive(done);

      const uint32_t encode_us = static_cast<uint32_t>(end_us - start_us);
      const bool failed = err != ESP_OK || jpeg_bytes == 0;
      if (slot_index >= 0 && !failed && !torn) {
        // The part ends with "\r\n", written after the JPEG in the same buffer, and then written back, so that
        // no dirty cache line is left to be evicted over the next encode's DMA.
        uint8_t *end = slots[slot_index].data + jpeg_bytes;
        end[0] = '\r';
        end[1] = '\n';
        esp_cache_msync(end, 2, ESP_CACHE_MSYNC_FLAG_DIR_C2M | ESP_CACHE_MSYNC_FLAG_UNALIGNED);
      }
      portENTER_CRITICAL(&state_lock);
      if (slot_index >= 0) {
        if (failed || torn) {
          slot_info[slot_index].state = SlotState::FREE;
        } else {
          slot_info[slot_index].state = SlotState::READY;
          slot_info[slot_index].seq = frame.seq;
          slots[slot_index].size = jpeg_bytes + 2;
          slots[slot_index].t_us = frame.t_us;
        }
      }
      if (failed || slot_index < 0) {
        window.failed++;
        dropped_total++;
      } else if (torn) {
        window.torn++;
        dropped_total++;
      } else {
        window.encoded++;
        window.add_encode_us(encode_us);
      }
      portEXIT_CRITICAL(&state_lock);

      if (failed || slot_index < 0) {
        PanelMetrics::screencast_frames[PanelMetrics::SCREENCAST_FAILED].add();
        ESP_LOGW(TAG, "Encoding a frame failed: %s (%u bytes).", esp_err_to_name(err), (unsigned)jpeg_bytes);
      } else if (torn) {
        PanelMetrics::screencast_frames[PanelMetrics::SCREENCAST_TORN].add();
      } else {
        PanelMetrics::screencast_frames[PanelMetrics::SCREENCAST_ENCODED].add();
        PanelMetrics::screencast_encode_duration.observe_us(encode_us);
        if (streamer_task != nullptr) {
          xTaskNotifyGive(streamer_task);
        }
      }
    }
  }
}

// ---- Recording on and off ----

// Start encoding: the frame on screen first (complete, and stable until the next show() returns), then every
// frame show() hands over.
void begin_recording(const Params &params) {
  portENTER_CRITICAL(&state_lock);
  pending.valid = false;
  encoding_frame = nullptr;
  encoding_torn = false;
  for (SlotInfo &info : slot_info) {
    info = SlotInfo{};
  }
  config_fps = params.fps;
  config_quality = params.quality;
  config_generation++;
  frame_seq = 0;
  dropped_total = 0;
  window = StatsWindow{};
  portEXIT_CRITICAL(&state_lock);
  touch_ring.clear();
  window_start_us = esp_timer_get_time();
  touches_flag.store(params.touches);
  // Only after the state above is ready: show() starts handing frames over from here on.
  recording_flag.store(true);
  // A frame that show() has already replaced is not worth the encode: read the front buffer only now, so that
  // either this sees the new front, or show() saw recording on and hands over the new one itself.
  if (const void *front = DsiDisplay::front_buffer()) {
    ScreenRecorder::on_frame_shown(front, esp_timer_get_time());
  }
  PanelMetrics::screencast_active.set(1);
}

void end_recording() {
  recording_flag.store(false);
  touches_flag.store(false);
  // Wait (bounded) for an encode in flight, so that the slots are quiet and show() has nothing to wait for.
  for (int i = 0; i < 20; i++) {
    portENTER_CRITICAL(&state_lock);
    const bool encoding = encoding_frame != nullptr;
    pending.valid = false;
    portEXIT_CRITICAL(&state_lock);
    if (!encoding) {
      break;
    }
    xSemaphoreTake(done, pdMS_TO_TICKS(20));
  }
  PanelMetrics::screencast_active.set(0);
}

// ---- Sending ----

// All of `data`, in pieces, within what is left of `deadline_us`. False when the client is gone or too slow.
bool send_all(httpd_req_t *req, const void *data, size_t length, int64_t deadline_us) {
  const char *p = static_cast<const char *>(data);
  size_t sent = 0;
  while (sent < length) {
    if (esp_timer_get_time() >= deadline_us) {
      return false;
    }
    const size_t piece = std::min(length - sent, SEND_PIECE);
    const int64_t t0 = esp_timer_get_time();
    const int n = httpd_send(req, p + sent, piece);
    if (esp_timer_get_time() - t0 > STALL_US) {
      PanelMetrics::screencast_send_stalls.add();
      portENTER_CRITICAL(&state_lock);
      window.send_stalls++;
      portEXIT_CRITICAL(&state_lock);
    }
    if (n <= 0) {
      return false;
    }
    sent += static_cast<size_t>(n);
  }
  return true;
}

bool send_touches(httpd_req_t *req) {
  char buffer[TOUCH_BATCH * 192];
  size_t used = 0;
  TouchEvent event;
  size_t count = 0;
  while (count < TOUCH_BATCH && touch_ring.pop(&event)) {
    const size_t n = format_touch_part(buffer + used, sizeof(buffer) - used, event.t_us, event.down, event.x, event.y);
    if (n == 0) {
      break;
    }
    used += n;
    count++;
  }
  return used == 0 || send_all(req, buffer, used, esp_timer_get_time() + FRAME_SEND_BUDGET_US);
}

// Send the newest READY slot, if there is one; the older ones are dropped. Sets *sent_one.
bool send_frame(httpd_req_t *req, bool *sent_one) {
  *sent_one = false;
  int index = -1;
  size_t size = 0;
  int64_t t_us = 0;
  uint32_t seq = 0;
  uint32_t dropped = 0;
  uint32_t overtaken = 0;
  portENTER_CRITICAL(&state_lock);
  index = slot_for_sending(slot_info);
  if (index >= 0) {
    for (size_t i = 0; i < slot_info.size(); i++) {
      if (static_cast<int>(i) != index && slot_info[i].state == SlotState::READY) {
        slot_info[i].state = SlotState::FREE; // A newer frame is ready: this one is stale
        overtaken++;
      }
    }
    slot_info[index].state = SlotState::SENDING;
    dropped_total += overtaken;
    window.dropped += overtaken;
    size = slots[index].size;
    t_us = slots[index].t_us;
    seq = slot_info[index].seq;
    dropped = dropped_total;
  }
  portEXIT_CRITICAL(&state_lock);
  if (index < 0) {
    return true;
  }
  if (overtaken > 0) {
    PanelMetrics::screencast_frames[PanelMetrics::SCREENCAST_DROPPED].add(overtaken);
  }
  char header[256];
  const size_t header_length = format_frame_header(header, sizeof(header), size - 2, t_us, seq, dropped);
  const int64_t deadline = esp_timer_get_time() + FRAME_SEND_BUDGET_US;
  const bool ok = header_length > 0 && send_all(req, header, header_length, deadline) && send_all(req, slots[index].data, size, deadline);
  portENTER_CRITICAL(&state_lock);
  slot_info[index].state = SlotState::FREE;
  if (ok) {
    window.sent++;
    window.bytes += size;
  }
  portEXIT_CRITICAL(&state_lock);
  if (ok) {
    PanelMetrics::screencast_frames[PanelMetrics::SCREENCAST_SENT].add();
    PanelMetrics::screencast_bytes.add(static_cast<uint32_t>(size));
    *sent_one = true;
  }
  return ok;
}

// False if the client has closed its end (or the socket has failed): with a still screen nothing is sent, so
// nothing else would notice. Anything the client sends is read and ignored.
bool peer_alive(int fd) {
  char byte[16];
  const int n = recv(fd, byte, sizeof(byte), MSG_DONTWAIT);
  if (n == 0) {
    return false;
  }
  return n > 0 || errno == EWOULDBLOCK || errno == EAGAIN;
}

void log_window(bool final_line) {
  StatsWindow copy;
  portENTER_CRITICAL(&state_lock);
  copy = window;
  window = StatsWindow{};
  portEXIT_CRITICAL(&state_lock);
  const int64_t now = esp_timer_get_time();
  const uint32_t interval_ms = static_cast<uint32_t>(std::max<int64_t>(1, (now - window_start_us) / 1000));
  window_start_us = now;
  const uint32_t p50 = copy.encode_p50_us(), max = copy.encode_max_us(), swap = copy.swap_wait_max_us();
  ESP_LOGI(TAG, "%s%u ms: %u encoded, %u skipped, %u torn, %u dropped, %u failed, %u sent; encode p50 %u.%u ms max %u.%u ms; swap wait max %u.%u ms; %u KB/s; %u send stalls",
           final_line ? "Stopped, last " : "", (unsigned)interval_ms, (unsigned)copy.encoded, (unsigned)copy.skipped, (unsigned)copy.torn,
           (unsigned)copy.dropped, (unsigned)copy.failed, (unsigned)copy.sent, (unsigned)(p50 / 1000), (unsigned)(p50 % 1000 / 100),
           (unsigned)(max / 1000), (unsigned)(max % 1000 / 100), (unsigned)(swap / 1000), (unsigned)(swap % 1000 / 100),
           (unsigned)(copy.bytes * 1000 / interval_ms / 1024), (unsigned)copy.send_stalls);
}

void run_session() {
  httpd_req_t *req = session.req;
  const int fd = httpd_req_to_sockfd(req);
  httpd_handle_t handle = req->handle;
  // Raw, not chunked: one send per part header and one per piece of JPEG. The body runs until the socket closes.
  char head[200];
  const int head_length = snprintf(head, sizeof(head),
                                   "HTTP/1.1 200 OK\r\nContent-Type: multipart/x-mixed-replace;boundary=%s\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n",
                                   BOUNDARY);
  bool ok = head_length > 0 && head_length < (int)sizeof(head) && send_all(req, head, head_length, esp_timer_get_time() + FRAME_SEND_BUDGET_US);
  if (ok) {
    ESP_LOGI(TAG, "Recording: %d fps cap, q%d, 4:4:4, touches %s.", session.params.fps, session.params.quality, session.params.touches ? "on" : "off");
    begin_recording(session.params);
    int64_t next_log = esp_timer_get_time() + LOG_INTERVAL_US;
    int64_t next_peer_check = esp_timer_get_time() + PEER_CHECK_INTERVAL_US;
    while (ok) {
      // Woken by a finished frame or a touch; the timeout is for the checks below. This task is woken for
      // nothing else, and nothing it calls waits on a notification (lwIP uses semaphores).
      ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(250));
      if (session.params.touches) {
        ok = send_touches(req);
      }
      bool sent_one = true;
      while (ok && sent_one) {
        ok = send_frame(req, &sent_one);
        if (ok && session.params.touches) {
          ok = send_touches(req);
        }
      }
      const int64_t now = esp_timer_get_time();
      if (ok && now >= next_peer_check) {
        next_peer_check = now + PEER_CHECK_INTERVAL_US;
        ok = peer_alive(fd);
      }
      if (now >= next_log) {
        next_log = now + LOG_INTERVAL_US;
        log_window(false);
      }
    }
    end_recording();
    log_window(true);
  } else {
    ESP_LOGW(TAG, "The client went away before the stream started.");
  }
  httpd_req_async_handler_complete(req);
  httpd_sess_trigger_close(handle, fd); // The body had no length: this connection is done
}

void streamer_main(void *) {
  for (;;) {
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    if (session_pending.exchange(false)) {
      run_session();
      busy.store(false);
    }
  }
}

esp_err_t ensure_resources() {
  if (resources_ready) {
    return ESP_OK;
  }
  if (engine == nullptr) {
    jpeg_encode_engine_cfg_t engine_config = {};
    engine_config.timeout_ms = 100; // An encode is a few ms; this only bounds a stuck one
    esp_err_t err = jpeg_new_encoder_engine(&engine_config, &engine);
    if (err != ESP_OK) {
      ESP_LOGE(TAG, "JPEG engine: %s", esp_err_to_name(err));
      engine = nullptr;
      return err;
    }
  }
  for (Slot &slot : slots) {
    if (slot.data == nullptr) {
      jpeg_encode_memory_alloc_cfg_t alloc_config = {};
      alloc_config.buffer_direction = JPEG_ENC_ALLOC_OUTPUT_BUFFER;
      size_t allocated = 0;
      slot.data = static_cast<uint8_t *>(jpeg_alloc_encoder_mem(ScreenRecorder::SLOT_BYTES, &alloc_config, &allocated));
      if (slot.data == nullptr) {
        ESP_LOGE(TAG, "No PSRAM for the output slots (%u bytes each).", (unsigned)ScreenRecorder::SLOT_BYTES);
        return ESP_ERR_NO_MEM;
      }
      slot.capacity = allocated;
    }
  }
  if (done == nullptr) {
    done = xSemaphoreCreateBinary();
    if (done == nullptr) {
      return ESP_ERR_NO_MEM;
    }
  }
  // Both at 2, on core 0: they should not compete with LVGL (core 1) or the web server, and the encode runs on
  // the JPEG engine, not the CPU.
  if (streamer_task == nullptr && xTaskCreatePinnedToCore(streamer_main, "screencast", 6144, nullptr, 2, &streamer_task, 0) != pdPASS) {
    streamer_task = nullptr;
    return ESP_ERR_NO_MEM;
  }
  if (encoder_task == nullptr && xTaskCreatePinnedToCore(encoder_main, "screenrec", 4096, nullptr, 2, &encoder_task, 0) != pdPASS) {
    encoder_task = nullptr;
    return ESP_ERR_NO_MEM;
  }
  resources_ready = true;
  ESP_LOGI(TAG, "Ready: JPEG engine, %d x %u KB output slots.", ScreenRecorder::SLOTS, (unsigned)(ScreenRecorder::SLOT_BYTES / 1024));
  return ESP_OK;
}

esp_err_t reply(httpd_req_t *req, const char *status, const char *body) {
  httpd_resp_set_status(req, status);
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  return httpd_resp_send(req, body, HTTPD_RESP_USE_STRLEN);
}

} // namespace

bool ScreenRecorder::recording() { return recording_flag.load(); }

esp_err_t ScreenRecorder::handle_request(httpd_req_t *req) {
  char query[96] = "";
  httpd_req_get_url_query_str(req, query, sizeof(query)); // Too long or none: the defaults
  const Params params = parse_query(query);
  if (busy.exchange(true)) {
    return reply(req, "409 Conflict", "Another client is already streaming the screen.\n");
  }
  esp_err_t err = ensure_resources();
  if (err != ESP_OK) {
    busy.store(false);
    return reply(req, "503 Service Unavailable", "The screen recorder could not start.\n");
  }
  httpd_req_t *async = nullptr;
  if (httpd_req_async_handler_begin(req, &async) != ESP_OK) {
    busy.store(false);
    return reply(req, "503 Service Unavailable", "Could not hand the request over.\n");
  }
  session.req = async;
  session.params = params;
  session_pending.store(true);
  xTaskNotifyGive(streamer_task);
  return ESP_OK; // The web server's task is free again; the stream goes on from "screencast"
}

void ScreenRecorder::on_frame_shown(const void *frame, int64_t t_us) {
  if (!recording_flag.load()) {
    return;
  }
  portENTER_CRITICAL(&state_lock);
  pending.frame = frame;
  pending.t_us = t_us;
  pending.seq = ++frame_seq;
  pending.valid = true;
  portEXIT_CRITICAL(&state_lock);
  if (encoder_task != nullptr) {
    xTaskNotifyGive(encoder_task);
  }
}

void ScreenRecorder::release(const void *old_frame) {
  if (!recording_flag.load()) {
    return;
  }
  const int64_t start_us = esp_timer_get_time();
  const int64_t deadline_us = start_us + (int64_t)SWAP_WAIT_MS * 1000;
  bool waited = false;
  for (;;) {
    portENTER_CRITICAL(&state_lock);
    const bool busy_with_it = encoding_frame == old_frame;
    portEXIT_CRITICAL(&state_lock);
    if (!busy_with_it) {
      break;
    }
    waited = true;
    const int64_t left_us = deadline_us - esp_timer_get_time();
    if (left_us <= 0) {
      // Out of time: the GUI task goes on and writes the buffer, so what the encoder produces is not a frame.
      portENTER_CRITICAL(&state_lock);
      if (encoding_frame == old_frame) {
        encoding_torn = true;
      }
      portEXIT_CRITICAL(&state_lock);
      break;
    }
    xSemaphoreTake(done, std::max<TickType_t>(1, pdMS_TO_TICKS((left_us + 999) / 1000)));
  }
  if (waited) {
    const int64_t waited_us = esp_timer_get_time() - start_us;
    PanelMetrics::screencast_swap_wait.observe_us(waited_us);
    portENTER_CRITICAL(&state_lock);
    window.add_swap_wait_us(static_cast<uint32_t>(waited_us));
    portEXIT_CRITICAL(&state_lock);
  }
}

void ScreenRecorder::on_touch(bool down, uint16_t x, uint16_t y) {
  if (!touches_flag.load()) {
    return;
  }
  touch_ring.push({esp_timer_get_time(), x, y, down});
  if (streamer_task != nullptr) {
    xTaskNotifyGive(streamer_task);
  }
}
#endif

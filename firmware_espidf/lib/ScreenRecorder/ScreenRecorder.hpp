#pragma once
#if defined(BOARD_CUSTOM)
#include <cstdint>
#include <esp_err.h>
#include <esp_http_server.h>

/**
 * Screen recording on the custom PCB: GET /screencast streams what the panel shows as a multipart MJPEG, with
 * the touches as JSON parts. docs/CUSTOM_PCB.md ("Screen recording") has the endpoint and its parameters.
 *
 * How it works. DsiDisplay::show() hands over a finished frame to the DPI scan-out, and nothing writes that
 * frame buffer again until the *next* show() returns. So the hardware JPEG engine encodes the shown buffer in
 * place, with no copy, and show() waits (bounded, SWAP_WAIT_MS) for the encoder to let go of the old buffer
 * before it returns. A wait that runs out marks the frame torn and drops it: the screen never waits longer.
 *
 *   lvgl task:    show() -> on_frame_shown(fb)  stores the newest frame, wakes the encoder
 *                          release(old_fb)      waits for the encoder to be done with the old buffer
 *   screenrec:    (prio 2, core 0) frame-rate gate -> JPEG engine -> one of SLOTS output slots (PSRAM)
 *   screencast:   (prio 2, core 0) sends the newest slot and the touches, bounded; ends the recording when
 *                 the client is gone
 *   any task:     on_touch() (from LvglRenderer::inject_touch: the touch task and lvgl_tap) pushes into a
 *                 lock-free multi-producer ring while recording
 *
 * One client at a time. Nothing here runs, and nothing is allocated, until the first /screencast.
 */
class ScreenRecorder {
public:
  static constexpr int SLOTS = 3;
  static constexpr size_t SLOT_BYTES = 256 * 1024;
  // The longest show() waits for the encoder to let go of the buffer that has just been replaced.
  static constexpr uint32_t SWAP_WAIT_MS = 30;

  // GET /screencast (WebManager). Answers 409 while another client streams.
  static esp_err_t handle_request(httpd_req_t *req);

  // GUI task, from DsiDisplay::show(), once `frame` is the one on screen. One atomic load when not recording.
  static void on_frame_shown(const void *frame, int64_t t_us);
  // GUI task, from DsiDisplay::show(), after on_frame_shown(): `old_frame` is the buffer just replaced, which
  // the GUI task may write once show() returns. Waits up to SWAP_WAIT_MS for the encoder to be done with it.
  static void release(const void *old_frame);
  // Touch task: every poll that reports a press, move or release. Never waits.
  static void on_touch(bool down, uint16_t x, uint16_t y);

  static bool recording();
};
#endif

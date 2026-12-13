#pragma once
#include <CancelRing.hpp>
#include <Theme.hpp>
#include <atomic>
#include <cstdint>
#include <esp_err.h>
#include <esp_event.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <functional>
#include <lvgl.h>
#include <memory>
#include <string>

/**
 * LVGL on the ESP32, drawn on the display through NextionTerminal (the nspanel-terminal receiver
 * in a patched TFT, at 4 Mbaud). LvglUi starts it when the display runs such a TFT.
 *
 * On the custom PCB (BOARD_CUSTOM) the display is DsiDisplay's instead: LVGL draws the 720x720 screen,
 * laid out portrait at 1.5x the NSPanel's sizes (Theme::set_hd()), straight into the panel's two frame
 * buffers (direct mode). Touches come from DsiDisplay.
 *
 * LVGL runs on one task of its own, and nothing else calls LVGL: other tasks post() work to it, or
 * hand over state (set_loading_text()) that it applies before each refresh. LVGL draws into a band
 * of internal RAM; its heap is in PSRAM (lv_mem_core_psram.c).
 *
 * Two screens: the boot screen (BootScreen, LoadingPage's), and the pages screen that LvglUi builds
 * the page views on. Touches come from the receiver, through touch_filter, into LVGL's pointer.
 */
class LvglRenderer {
public:
  /**
   * Allocate the buffers, start LVGL and its task, and build the screens. Nothing is drawn until
   * activate(), and nothing reaches the display until NextionTerminal streams. Once only.
   */
  static esp_err_t start();

  // What activate() draws.
  enum class Screen : uint8_t { BOOT, PAGES };

  // True once the LVGL UI owns the screen (touches reach it).
  static bool is_active() { return LvglRenderer::_active; }

  /**
   * Whether start() succeeded.
   */
  static bool enabled() { return LvglRenderer::_enabled; }

  /**
   * From any task: draw `screen`. Switching repaints the whole display.
   */
  static void activate(Screen screen);

  /**
   * From any task: run `work` on the GUI task, before its next refresh, in the order posted. The
   * only way other tasks touch LVGL objects. False if the queue was full (work dropped).
   */
  static bool post(std::function<void()> work);

  /**
   * GUI task only: the screen Screen::PAGES shows, and whether screens are laid out landscape.
   */
  static lv_obj_t *pages_screen() { return LvglRenderer::_pages_screen; }
#if defined(BOARD_CUSTOM)
  static bool landscape() { return false; } // Square: the portrait layout suits it (test/host/lvgl_sim, "hd")
#else
  static bool landscape() { return !LvglRenderer::_us_layout; }
#endif

  /**
   * GUI task: called after the screens were rebuilt for another region, so whatever builds on
   * pages_screen() builds again.
   */
  static inline void (*on_pages_rebuilt)() = nullptr;

  /**
   * GUI task: build the boot screen again, then call on_pages_rebuilt, as a region change does.
   * For a new palette (Theme.hpp), which every screen takes when it is built.
   */
  static void rebuild_screens() { LvglRenderer::_build_screens(); }

  /**
   * Terminal task: sees every touch edge and move (screen coordinates) before LVGL does; returning
   * true keeps it from LVGL (e.g. the touch that wakes the screen).
   */
  static inline bool (*touch_filter)(bool down, uint16_t x, uint16_t y) = nullptr;

  /**
   * GUI task: a press reached LVGL. `target` is the widget it landed on (NULL if none).
   */
  static inline void (*on_press)(lv_obj_t *target) = nullptr;

  /**
   * The host's number for the touches going through touch_filter: set it (touch_tag) in the filter, before it
   * lets a press through, and every touch queued afterwards carries it. The GUI task publishes the number of the
   * touch LVGL last read (reading_tag), so what LVGL does with a press (on_press, a click, cancel_press_tag) can be
   * tied to the press the host numbered, however far behind the host's task the GUI task is. 0 is none.
   */
  static inline std::atomic<uint32_t> touch_tag = 0;
  static inline std::atomic<uint32_t> reading_tag = 0;

  /**
   * Any task: cancel_presses.add(tag): the press numbered this (touch_tag) is the host's (a swipe), not the widget's under the finger.
   * The GUI task then sends that widget PRESS_LOST and ignores the touch until the release, so a header button the
   * swipe started on is not clicked and a slider is not set. It waits for LVGL to reach that press, and lapses if
   * LVGL has gone past it. Several may wait at once (CancelRing), so a second swipe's request keeps the first's.
   */
  static inline CancelRing cancel_presses;

  /**
   * From any task: a touch edge or move in screen coordinates, as if the terminal reported it (it
   * goes through touch_filter too). The terminal's touches arrive here; also for testing over MQTT
   * (the "lvgl_tap" command).
   */
  static void inject_touch(bool down, uint16_t x, uint16_t y);

  /**
   * The boot screen's texts, from any task (LoadingPage's).
   */
  static void set_loading_text(const std::string &text);
  static void set_secondary_text(const std::string &text);

  /**
   * Wake the GUI task to apply new state now rather than at its next tick.
   */
  static void notify();

  /**
   * From any task: send the whole screen to the display again, as it is, without rebuilding
   * anything (the "lvgl_repaint" command). For telling pixels the display got wrong from pixels
   * LVGL draws wrong: a repaint fixes the first and repeats the second. Logs "Repainted the
   * whole screen" once the display has it.
   */
  static void repaint();

  /**
   * Screen size: 320x480 on a US panel; 454x320 on an EU one, whose controller has 480 columns but whose
   * bezel hides the last 26 (the EU terminal TFT draws only the first 454); 720x720 on the custom PCB,
   * whatever the region.
   */
#if defined(BOARD_CUSTOM)
  static uint16_t width() { return 720; }
  static uint16_t height() { return 720; }
#else
  static uint16_t width() { return LvglRenderer::_us_layout ? 320 : Theme::EU_WIDTH; }
  static uint16_t height() { return LvglRenderer::_us_layout ? 480 : 320; }
#endif
  // The most pixels a screen has, in either layout.
#if defined(BOARD_CUSTOM)
  static constexpr size_t MAX_PIXELS = 720 * 720;
#else
  static constexpr size_t MAX_PIXELS = 480 * 320;
#endif

  /**
   * The screen as LVGL draws it, from capture(): upright, in screen coordinates, before the
   * terminal turns or crops it for the receiver.
   */
  struct Screenshot {
    // width x height RGB565 pixels (little-endian), row by row, in PSRAM.
    uint16_t *pixels = nullptr;
    uint16_t width = 0;
    uint16_t height = 0;
    // The receiver was streaming and nothing was left to repaint, so the display shows this.
    // False while the terminal (re)starts, or after a band failed: the display may differ.
    bool in_sync = false;
    // How long the GUI task spent on it (both refreshes), in ms.
    uint32_t capture_ms = 0;

    ~Screenshot();

  private:
    friend class LvglRenderer;
    SemaphoreHandle_t _done = NULL;
    bool _ok = false;
  };

  /**
   * From any task but the GUI task: render the active screen once more, into a new PSRAM buffer, and
   * hand it over. The GUI task first sends whatever is still due to the display, then renders the
   * whole screen into the buffer instead of the display; nothing runs in between, so the copy is
   * what the display shows (see Screenshot::in_sync). The GUI task stalls for about one full render.
   * One capture at a time. Waits up to `timeout_ms`; a capture that times out is still finished by
   * the GUI task, which frees it then.
   * ESP_ERR_INVALID_STATE: LVGL is not running. ESP_ERR_NOT_FINISHED: another capture is under
   * way. ESP_ERR_NO_MEM: no PSRAM for it. ESP_FAIL: the GUI queue was full. ESP_ERR_TIMEOUT.
   */
  static esp_err_t capture(uint32_t timeout_ms, std::shared_ptr<const Screenshot> *out);

private:
  static void _run_capture(Screenshot &shot);
  static void _task(void *param);
  static void _flush(lv_display_t *display, const lv_area_t *area, uint8_t *px_map);
  static void _read_pointer(lv_indev_t *indev, lv_indev_data_t *data);
  static void _config_event_handler(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data);
  static void _build_screens();
  static void _show_status();
  static uint32_t _tick();
  // Whether what LVGL draws reaches the display: the terminal streams, or DsiDisplay is up.
  static bool _display_streaming();

  // Touches waiting for the GUI task. Moves may use all but the last TOUCH_EDGE_RESERVE slots, which are
  // kept for presses and releases (inject_touch()).
  static constexpr UBaseType_t TOUCH_QUEUE_LENGTH = 16;
  static constexpr UBaseType_t TOUCH_EDGE_RESERVE = 4;
  // How long a press or release waits for a free slot before it counts as dropped.
  static constexpr TickType_t TOUCH_EDGE_WAIT = pdMS_TO_TICKS(100);
  struct Touch {
    uint16_t x, y;
    bool pressed;
    uint32_t tag; // touch_tag when the touch was queued
  };

  static inline TaskHandle_t _task_handle = NULL;
  static inline lv_display_t *_display = NULL;
  static inline std::atomic<bool> _enabled = false;
  static inline std::atomic<bool> _active = false;
  // The screen activate() asked for, and the one LVGL shows (GUI task only).
  static inline std::atomic<Screen> _wanted_screen = Screen::BOOT;
  static inline Screen _loaded_screen = Screen::BOOT;
  static inline lv_obj_t *_boot_screen = NULL;
  static inline lv_obj_t *_pages_screen = NULL;
  // Repaint everything on the next refresh: a new screen, or the receiver (re)started.
  static inline std::atomic<bool> _repaint = false;
  // repaint() asked for one, still to be done and logged (cleared by the GUI task).
  static inline std::atomic<bool> _repaint_requested = false;
  // The region the screens are laid out for (GUI task only, after start()).
  static inline bool _us_layout = true;
  // The region the manager's config asks for: -1 nothing new, 0 EU, 1 US.
  static inline std::atomic<int> _wanted_region = -1;
  // post()'s work, as heap-allocated std::function pointers.
  static inline QueueHandle_t _work = NULL;

  // The boot screen's texts, handed over from other tasks.
  static inline SemaphoreHandle_t _text_mutex = NULL;
  static std::string _loading_text;
  static std::string _secondary_text;

  // Presses, moves and releases, in order, for LVGL's pointer. Queued, as LVGL reads the pointer only
  // between refreshes: a tap must still arrive as a press and a release.
  static inline QueueHandle_t _touches = NULL;
  // The pointer as LVGL last read it (GUI task only).
  static inline lv_point_t _point = {0, 0};
  static inline bool _pressed = false;

  // A capture: one at a time (any task); the one the GUI task runs next, after its refresh; and,
  // while it renders, where _flush copies the bands to instead of the display (GUI task only).
  static inline std::atomic<bool> _capture_busy = false;
  static std::shared_ptr<Screenshot> _capture_pending;
  static inline uint16_t *_capture = nullptr;
  static inline uint16_t _capture_width = 0;
  static inline uint16_t _capture_height = 0;
};

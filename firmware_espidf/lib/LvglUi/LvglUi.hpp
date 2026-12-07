#pragma once
#include <atomic>
#include <cstdint>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/task.h>
#include <functional>
#include <PressTracker.hpp>
#include <lvgl.h>
#include <string>
#include <vector>

/**
 * LVGL as the panel's whole UI, on a display running an nspanel-terminal TFT (docs/LVGL.md).
 *
 * Such a TFT has no Nextion pages, so on it every page is drawn by LVGL and streamed through
 * NextionTerminal. NSPM's page classes (lib/Pages) stay in charge of what is shown and of talking
 * to the manager; where they would drive the Nextion they hand a view's state to show() instead.
 * A page with no LVGL version yet shows PlaceholderView (show_placeholder()). Pages do not go through
 * Nextion::go_to_page() in this mode: InterfaceManager::go_to_hmi_page() is a no-op while LVGL is active.
 *
 * The mode follows the TFT, and LVGL is the only UI: init() turns LVGL on only when the display
 * identifies as a terminal TFT and did not send NSPM's startup flag. Otherwise there is no UI at all:
 * InterfaceManager shows no pages, and on NSPM's legacy TFT LoadingPage writes "Display update
 * needed" on the TFT's boot screen until the manager installs the terminal TFT. The panel's relays,
 * buttons, sensor, MQTT and updates work in every mode.
 *
 * Also moves into the firmware what NSPM's HMI did by itself: the screensaver timeout (a SLEEP_EVENT
 * after the manager's screensaver_activation_timeout without a touch), waking on a touch (a
 * WAKE_EVENT; that touch reaches nothing else; with cards to turn between, on the release, so a swipe
 * sideways can turn them instead), and the backlight (Nextion::set_brightness_level()
 * goes to the receiver).
 */
class LvglUi {
public:
  /**
   * After Nextion::init(), before the first page: decide the mode, and in LVGL mode start LVGL and
   * the terminal. Returns active().
   */
  static bool init();

  /**
   * Whether LVGL is the panel's UI (init() decided so).
   */
  static bool active() { return LvglUi::_active; }

  /**
   * What the display shows, as init() found it, for the status report (the values of
   * NSPanelStatusReport.NSPanelDisplayMode). UNKNOWN until init() has run.
   */
  enum class DisplayMode : uint8_t {
    UNKNOWN = 0,
    NEXTION = 1,       // NSPM's legacy TFT: no UI, only "Display update needed" on its boot screen
    LVGL = 2,          // LVGL draws through a terminal TFT
    TERMINAL_IDLE = 3, // No UI and nothing to write on: no terminal TFT and no NSPM flag, or LVGL did not start
  };
  static DisplayMode display_mode() { return LvglUi::_display_mode; }

  // The views show() can host; one is built on the pages screen at a time.
  enum class View : uint8_t { NONE, PLACEHOLDER, SCREENSAVER, ENTITIES, MEDIA_PLAYER, LIGHT, THERMOSTAT, COVER, MENU, CLEAN_SCREEN, LOOK, TIMERS, TIMER_SET, TIMER_ALARM, OVERVIEW, TILES, TODO };

  /**
   * From any task: show `view`, built with `build` if another view is shown, then run `apply` (which
   * sets the view's state) on the GUI task. Capture state by value: `apply` runs later.
   */
  static void show(View view, void (*build)(lv_obj_t *parent, bool landscape), std::function<void()> apply);

  /**
   * GUI task only: whether `view` is what is built on the pages screen now (for work posted with
   * LvglRenderer::post() that changes one widget of a page and must not outlive it).
   */
  static bool built(View view) { return LvglUi::_view == view; }

  /**
   * From any task (views' actions run on the GUI task, which must not publish or switch pages):
   * run `work` on LvglUi's own task, in order. False if it was dropped (no task, or its queue is full).
   */
  static bool defer(std::function<void()> work);

  /**
   * Before a TFT update: end the terminal session (the update needs the UART) and keep it ended.
   * Waits up to `timeout_ms` for the display to be free; false if it was not.
   */
  static bool suspend(uint32_t timeout_ms);

  /**
   * A page with no LVGL version: PlaceholderView titled `page`.
   */
  static void show_placeholder(const char *page);

  /**
   * From any task: draw the pages over background preset `background` ("none", "ocean", "dusk",
   * "aurora", "peaks"; Background.hpp) in palette `theme` ("dark", "grey", "ocean", "dusk", "aurora",
   * "peaks"; Theme.hpp; anything else is "auto", the background's own), rebuilding the screens.
   */
  static void set_look(const std::string &background, const std::string &theme);

  /**
   * Called on LvglUi's task when the wall clock's minute changes (pages showing the time redraw).
   */
  static inline void (*on_minute)() = nullptr;

  /**
   * Called on LvglUi's task about once a second, after on_minute (pages retry a draw a full queue dropped).
   */
  static inline void (*on_tick)() = nullptr;

  /**
   * Whether a press plays the touch sound (off on the clean screen).
   */
  static inline std::atomic<bool> touch_sound = true;

  /**
   * Whether the press LVGL is working on (the one a click it is sending belongs to) moved far enough to be a
   * swipe rather than a tap. Per press: the GUI task may be behind the touches, and a newer press's swipe or tap
   * says nothing about this one. Any task, but only meaningful on the GUI task, in a click handler.
   */
  static bool swiping();

private:
  static void _task(void *param);
  static void _tick();
  static bool _touch(bool down, uint16_t x, uint16_t y);
  static void _pressed(lv_obj_t *target);
  // LvglUi's task: the room pages turn by `direction` (1 next, -1 previous) if the press `seq` that swiped did not start on
  // a slider or a scrolling body. That is known once the GUI task has seen the press: until then the swipe is kept in
  // _swipes, and _settle_swipes() looks again between the task's other work (it never sleeps).
  static void _side_swipe(int direction, uint32_t seq);
  static void _settle_swipes();
  static bool _screensaver_touch(bool down, uint16_t x, uint16_t y);
  static void _start_terminal();
  static void _rebuild(); // GUI task: build the last view again and apply its last state

  static inline std::atomic<bool> _active = false;
  static inline std::atomic<DisplayMode> _display_mode = DisplayMode::UNKNOWN;
  static inline std::atomic<bool> _suspended = false;
  static inline QueueHandle_t _work = NULL;
  // The last touch, or the last time the screen woke (esp_timer microseconds).
  static inline std::atomic<int64_t> _last_activity_us = 0;
  // A SLEEP_EVENT was posted and the screensaver has not been left since.
  static inline std::atomic<bool> _sleep_posted = false;
  static inline std::atomic<int64_t> _sleep_posted_us = 0;
  // Between the press that woke the screen and its release: touches go nowhere.
  static inline std::atomic<bool> _swallowing = false;
  // The press being tracked, for swipes: where and when it started (terminal task only).
  static inline int _press_x = 0, _press_y = 0;
  static inline int64_t _press_us = 0;
  // Per press, by the number the terminal task gives it (and LvglRenderer::touch_tag carries to the GUI task): whether
  // it became a swipe, and what the GUI task saw it land on. See PressTracker.
  static inline PressTracker _press;
  // Sideways swipes waiting for the GUI task to have seen their press (LvglUi's task only).
  struct PendingSwipe {
    int direction;
    uint32_t seq;
    int64_t deadline_us;
  };
  static inline std::vector<PendingSwipe> _swipes;
  // A press on the screensaver that may still become a swipe between its cards (terminal task only).
  static inline bool _screensaver_press = false;
  static inline bool _was_screensaver = false; // _tick() only
  static inline int64_t _last_start_us = 0;    // _tick() only
  static inline View _last_view = View::NONE;  // GUI task only
  static inline int64_t _last_minute = -1;     // _tick() only

  // GUI task only: what is built on the pages screen, and the last show(), to rebuild it.
  static inline View _view = View::NONE;
  static inline void (*_build)(lv_obj_t *, bool) = nullptr;
  static inline std::function<void()> _apply;
};

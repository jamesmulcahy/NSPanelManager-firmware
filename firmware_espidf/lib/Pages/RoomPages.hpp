#pragma once
#include <atomic>
#include <cstdint>
#include <esp_event.h>
#include <memory>
#include <mutex>
#include <protobuf_nspanel.pb-c.h>
#include <string>

struct RoomChromeState; // LvglRenderer/RoomChrome.hpp

/**
 * A room's pages as one sequence (ROOM_PAGES_PLAN.md, "Target UX"): the overview (OverviewPage), then the tile
 * pages (TilesPage), swiped through sideways. This is the panel's home: show_home() is what every "go home"
 * shows, the detail pages' "back" returns to the page they were opened from (show_remembered()), and the room
 * arrows and picker in the header come here too. The two page classes only draw and handle their own taps.
 *
 * The overview is page 0, unless the room has nothing for it (no main-page lights and no scene chips): then
 * the room opens on its first tile page. A room with no layout yet (not arrived, or never published) has the
 * overview alone, drawn from the room's status.
 *
 * Threads: show_*(), swipe(), reconcile() and the room switching functions run on LvglUi's task, the page
 * transition task or the default event loop (they call begin_page(), which never blocks); never on the
 * RoomManager loop, which asks for them with request_reconcile(). The page and room it is on are atomics, and
 * every navigation (a show_*(), the pages' show() it ends in, swipe(), reconcile(), the room switches) runs
 * under one mutex, so two tasks never interleave the page state with begin_page(). The page transition task
 * could not defer show_home() to LvglUi's task instead: the requests it handles after it (the screensaver, an
 * entity page) would then be shown first and replaced by the deferred home.
 */
class RoomPages {
public:
  struct Sequence {
    bool overview;  // Page 0 is the overview
    int tile_pages;
    int count() const { return (overview ? 1 : 0) + tile_pages; }
  };

  /**
   * The current room's page sequence, from its layout and status as they are now. Any task.
   */
  static Sequence sequence();

  /**
   * The room's first page: the overview, or its first tile page when the overview would be empty. What
   * InterfaceManager::show_default_page() and every "back to home" show.
   */
  static void show_home();

  /**
   * The page the user was on before a detail page (or the menu) took the screen, in the room they were in:
   * the same tile page, or the overview. The room's first page if the room has changed since.
   */
  static void show_remembered();

  /**
   * Turn the page by `direction` (+1 next, -1 previous). Does nothing at an end (no wrap), or when a room
   * page is not showing. LvglUi's task.
   */
  static void swipe(int direction);

  /**
   * Is a room page (overview or tile page) the current page? Any task.
   */
  static bool showing();

  /**
   * The header's room arrows, room picker (an index into RoomManager::room_names()) and "..." button. The new
   * room opens on its first page. LvglUi's task.
   */
  static void previous_room();
  static void next_room();
  static void select_room(int index);
  static void open_menu();

  /**
   * Called from RoomManager's loop (a handler of the page showing) when the layout, status or room changed:
   * has LvglUi's task check that the page shown is still the right one, and draw it. Coalesces.
   */
  static void request_reconcile();

  /**
   * A draw or an event was dropped (a full queue): the screen may be stale. The next RoomManager event or
   * LvglUi's next tick (retry_dropped(), within a second) turns it into a full reconcile. Logs once at WARN until
   * that happens. Any task.
   */
  static void note_dropped(const char *what);

  /**
   * Whether something was dropped since the last call (this or RoomManager's events), and clears it. Any task.
   */
  static bool take_resync();

  /**
   * The lock every navigation runs under. A page shown by another task (the screensaver, an entity page, from the
   * page-transition task or the display's sleep and wake events) takes it around its begin_page(): a swipe or reconcile
   * that decided "a room page is showing" a moment ago then cannot replace it. Nothing under the lock waits for
   * those tasks (begin_page() never blocks), so they may wait for it.
   */
  static std::unique_lock<std::recursive_mutex> navigation_lock() { return std::unique_lock<std::recursive_mutex>(RoomPages::_navigation_mutex); }

  /**
   * LvglUi's task: make the page that is up match the sequence (the layout arrived, the lights went, the room
   * changed under the page), then draw it.
   */
  static void reconcile();

  /**
   * The current room's status as RoomManager last got it, or nullptr until it has arrived for this room (the
   * status held may still be the last room's).
   */
  static std::shared_ptr<NSPanelRoomStatus> status();

  /**
   * How many main-page lights the room has, from the group counts (num_lights, 16-25).
   */
  static int light_count(const NSPanelRoomStatus &status);

  /**
   * Fill the header and footer of a room page: the room, the clock, the panel's temperature, the room list and
   * the dots for `page_index` of `page_count`.
   */
  static void fill_chrome(RoomChromeState &chrome, int page_index, int page_count);

  /**
   * The header's hold-to-talk button (boards with microphones only; a no-op elsewhere). init_mic() is for a page's
   * show() when LvglUi is active: it hooks the button to VoiceRecorder (the actions then run on LvglUi's task, one
   * after another, so a press's start() is finished before its release is looked at). cancel_mic() is for a page's
   * unshow(): a hold still on the button when the page is left (or the screen turns off) would never see its
   * release, so it is cancelled. Any task.
   */
  static void init_mic();
  static void cancel_mic();

  /**
   * A tap on a tile or a scene chip: TileTap{kind, id} to the manager (kind is NSPanelRoomLayout.Tile.Kind).
   */
  static void send_tile_tap(int kind, int32_t id);

  /**
   * For a page's show(): which page of the room it is, and the room (so a room change under it is noticed).
   */
  static void note_overview();
  static void note_tile_page(int tile_page);

  /**
   * Handlers a room page adds to its PageHandlers.
   */
  static void handle_config_update(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data);
  static void on_minute();
  // LvglUi's task, about once a second: a reconcile if a draw or event was dropped and a room page is showing.
  static void retry_dropped();

  /**
   * The flat index of the page shown (0 is the first page of the room), for the dots.
   */
  static int index();

private:
  static void _show_current();
  static void _after_room_change();

  // Held by every navigation, from the page state it reads to the begin_page() it ends in. Recursive: show_home()
  // is called from the room switches, and shows through _show_current().
  static inline std::recursive_mutex _navigation_mutex;
  static inline std::atomic<bool> _on_overview = true;
  static inline std::atomic<int> _tile_page = 0;
  static inline std::atomic<uint32_t> _page_room = 0; // The room _on_overview and _tile_page are of
  static inline std::atomic<bool> _reconcile_pending = false;
  static inline std::atomic<bool> _resync = false;
  static inline std::atomic<int32_t> _last_default_room = -1;
};

# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

## Git / PR conventions

- All work goes to our fork: PRs target the `fork` branch on `origin`
  (`git@github.com:jamesmulcahy/NSPanelManager-firmware.git`). We no longer push or open PRs upstream
  (`NSPManager/NSPanelManager-firmware`); `upstream` is read-only. "Upstream #N" below means a historical
  upstream PR from before the move; a bare "#N" is a fork PR.
- **The panels run builds of `fork`.** Fixes land there by PR. There is no combined build branch any more.
- Stage files explicitly and check `git show --stat` before pushing. Builds can leave unrelated files dirty.
- Several notes in this file point to `FIXES_PENDING.md` and `FIXED.md` at the repo root. They are local
  working notes, not in git; where they are missing, the git history and the fork's PRs say the same.

## Build system

PlatformIO project under `firmware_espidf/`. **All `pio` commands must be run from `firmware_espidf/`.** The
`pio` binary is at `/home/james/.platformio/penv/bin/pio`.

Board environments:
- `original_sonoff`: the Sonoff NSPanel (ESP32, `BOARD_SONOFF`). The fleet runs this, and it is the only one
  to build locally.
- `custom_pcb`: the Waveshare ESP32-P4-86-Panel-ETH-2RO (ESP32-P4, `BOARD_CUSTOM`, 720x720 MIPI-DSI LCD). See
  `docs/CUSTOM_PCB.md`. **Don't build or test it locally**, and don't report its status in PR descriptions.
  The fork's CI builds both boards, so it catches `custom_pcb` breakage.
- `qemu`: `original_sonoff` with `-DNSPM_QEMU`, for the emulated-panel tests (below).
- `original_sonoff_repartition`, `qemu_repartition`: the same with `-DNSPM_REPARTITION`, which adds the partition
  converter (`lib/Repartition/Converter.*`, `REPARTITION_PLAN.md`): a panel armed with
  `{"command": "repartition", "layout": "v2"}` on its MAC command topic converts its table to v2 on the next boot.
  No other env has that code; `check_no_converter.py` (run in CI) fails the build if it finds any. Never put a
  repartition build on a fleet panel without the plan's gates.

```bash
cd firmware_espidf

# Build firmware
/home/james/.platformio/penv/bin/pio run --environment original_sonoff

# Build the LittleFS image (it only holds config.json; the web UI is built into the firmware)
/home/james/.platformio/penv/bin/pio run --target buildfs --environment original_sonoff

# Serial monitor (115200 baud, with ESP32 exception decoder)
/home/james/.platformio/penv/bin/pio device monitor --environment original_sonoff
```

Output artifacts: `.pio/build/<env>/firmware.bin`, `.pio/build/<env>/littlefs.bin`.

Each target has its own component lockfile (`dependencies.lock.esp32`, `dependencies.lock.esp32p4`). LVGL
is fetched by the component manager at build time (pinned there), not committed.

Two pre-build scripts run on every build: `gen_web_assets.py` (embeds the setup web UI from `web/`) and
`check_no_std_format.py`, which fails the build if `<iostream>`, `<sstream>` or `std::format` code is linked
in. They cost too much flash.

A post-link script, `check_static_init.py`, fails the build if any `static inline` member (or other
inline variable) needs dynamic initialisation: every file that includes the header would construct it again
(46 KB of flash in 259482c). Declare such members `static` in the header and define them in the `.cpp`.

## Tests

| Suite | Where | Run | CI workflow |
|---|---|---|---|
| Host unit tests (plain C++, no ESP-IDF) | `firmware_espidf/test/host/<name>/build.sh` | Each `build.sh` builds and runs its tests | `host-tests.yml` |
| Emulated panel (QEMU + a fake manager, broker and display) | `firmware_espidf/qemu/tests/` | `firmware_espidf/qemu/run_tests.sh [-k ...]` | `qemu-tests.yml` |
| Stack tests (QEMU panel against a real manager) | `qemu/tests/test_stack.py` | see `qemu/README.md` | `stack-tests.yml` |

Code that can be written without ESP-IDF (for example `MqttSubscriptions`, `TilesLogic`, the LVGL views)
is kept that way so the host tests and the LVGL simulator (`test/host/lvgl_sim`) can build it.

`run_tests.sh` needs no environment variables. It defaults to the LVGL UI (`NSPM_QEMU_TERMINAL=us`, what the
fleet runs) and the pinned fork schema (`qemu/protobuf.ref`). It aborts at collection, before booting, if a
selected test would skip for either reason. **A skip caused by the environment is a failure to fix, not a
footnote.** The legacy Nextion leg (`NSPM_QEMU_TERMINAL=nextion`) runs in CI only. `NSPM_QEMU_ALLOW_SKIPS=1`
turns the abort off.

Once a fix has basic confidence, push it and open the PR: CI runs every suite and both boards.

## Repository layout

```
firmware_espidf/
  src/main.cpp          # app_main entry point
  include/              # shared headers (global scope, available without lib/ path)
  lib/                  # application libraries (one dir per component)
  components/           # ESP-IDF components (bmx280 sensor driver)
  web/                  # setup web UI sources, embedded into the firmware at build time
  docs/                 # LVGL.md (the UI), CUSTOM_PCB.md, voice docs
  qemu/                 # emulated-panel test harness and tests
  test/host/            # host unit tests
  partitions.csv        # partition table (sonoff); partitions_p4.csv for custom_pcb
  sdkconfig.*           # per-board IDF sdkconfig snapshots
  lib/ProtoBuf/         # protobuf-c generated sources (copied from the manager's schema)
```

## Architecture overview

Every subsystem is a static class (singleton pattern). `main.cpp` calls `init()` / `start()` on each manager in
dependency order.

### The UI is LVGL

The firmware draws every page itself with LVGL 9 and streams the pixels to the display. On the Sonoff panel
the display runs an [nspanel-terminal](https://github.com/ptaru/nspanel-terminal) TFT, and
`lib/NextionTerminal` streams RGB565 rectangles to it at 4 Mbaud; touches come back in its replies. On the
custom PCB, `lib/DsiDisplay` draws on the LCD. **The Nextion HMI pages are gone.** On NSPanel Manager's own
(legacy) TFT the firmware shows only "Display update needed" until a GUI update installs the terminal TFT.
`docs/LVGL.md` is the full description.

| Part | Where |
|---|---|
| Page controllers: page state, timers, manager commands | `lib/Pages/*` (`OverviewPage`, `TilesPage`, `RoomPages`, `EntityPage`, `MediaPlayerPage`, `CoverPage`, `ScreensaverPage`, `MenuPage`, `TimerPage`, …) |
| Host: screensaver timeout and wake, gestures, touch sound, album art (`LvglArt`), look (`LvglLook`) | `lib/LvglUi/` |
| Views (no ESP-IDF; the host simulator builds them) and the renderer (LVGL's task, touch input) | `lib/LvglRenderer/` |
| Transport to the display | `lib/NextionTerminal/` (Sonoff), `lib/DsiDisplay/` (custom PCB) |
| Nextion serial driver: the UART link, the legacy boot screen and the TFT upload | `lib/Nextion/` |
| Navigation and page lifetime | `lib/InterfaceManager/` (`begin_page`, `PageHandlers`, the `page_transitions` task) |

**LVGL threading.** Only the GUI task (`lvgl`) touches LVGL objects. Other tasks hand it work with
`LvglRenderer::post()`. View actions run on the GUI task, so anything that publishes or changes pages is passed
on with `LvglUi::defer()` to the `lvgl_ui` task. A controller gives a view its state through `LvglUi::show()`.

### Boot sequence (`app_main`)
1. `EventLoopWatchdog::init()`, NVS, `ConfigStore::init()` (then LittleFS, unless the partition table has an `nvs_cfg` partition: the v2 layout keeps the config there, see `lib/ConfigManager/ConfigStore.hpp` and `REPARTITION_PLAN.md`), `WiFiManager::init()`, `ConfigManager::load_config()`
2. Wi-Fi: STA if `config.json` loaded (after storing a pending firmware checksum and starting SNTP); the setup AP
   if the file is missing (defaults are saved first) or unreadable (left untouched until a save from the setup
   page). There is no failed-boot counter.
3. `InterfaceManager::start_display()`: powers up the display on its own task, so the TFT boots while the rest is
   set up
4. `ButtonManager`, `BuzzerManager`; then, if MQTT is configured, `MqttManager::start()`, the MQTT parts of the
   button and buzzer managers, `PanelClock`, `RoomManager`, `StatusUpdateManager`
5. `WebManager` (setup UI and `/metrics` on port 80)
6. `InterfaceManager::init()`: waits for the display, starts the UI (LVGL or the legacy screen) and
   `UpdateManager::init()`, so update commands are subscribed before registering; then `NSPM_ConfigManager`
   registers with the manager
7. `LvglLook::init()`, `TimerManager::init()`

A firmware update costs one reboot: the new image's md5 is stored early in the first boot (fork #57).

### Inter-component communication

Components post events on the **ESP-IDF default event loop**, except where noted. Each declares its own event
base and enum:

| Event base | Events | Publisher |
|---|---|---|
| `NSPM_CONFIGMANAGER_EVENT` | `CONFIG_LOADED`, `MANAGER_STATE_CHANGE` | `NSPM_ConfigManager` |
| `ROOMMANAGER_EVENT` (RoomManager's own loop) | `HOME_PAGE_UPDATED`, `HOME_PAGE_ALL_ROOMS_UPDATED`, `ROOM_NAMES_UPDATED`, `ROOM_LAYOUT_UPDATED`, `ROOM_TILE_UPDATED` | `RoomManager` |
| `UPDATEMANAGER_EVENT` | `NEXTION_UPDATE_STARTED/FINISHED/PROGRESS`, `FIRMWARE_UPDATE_STARTED/FINISHED/PROGRESS/FAILED`, `UPDATE_ENDED_WITHOUT_REBOOT` | `UpdateManager` |
| `NEXTION_EVENT` | display link and TFT upload events (`CONNECTED`, `DISPLAY_RESTARTED`, `UPDATE_*`, …) | `Nextion` |
| `PANEL_CLOCK_EVENT`, `STATUSUPDATEMANAGER_EVENT`, `EVENTLOOPWATCHDOG_EVENT` | | their components |

`InterfaceManager` is the hub: it registers one dispatcher per (loop, event base) and drives page navigation.

**MQTT goes through the subscriptions core** (`lib/MqttManager/MqttSubscriptions.*`, plain C++ with host tests;
design in `../MQTT_SUBSCRIPTIONS_PLAN.md`). `mqtt::subscribe(topic, mqtt::Kind::STATE | COMMAND, callback, context,
PanelMetrics::HANDLER_…)` returns a move-only `mqtt::Subscription` handle; destroying or `reset()`ting it releases
the hold. `STATE` topics are cached, so a new holder gets the current retained value at once; `COMMAND` topics
deliver every message in order. Messages larger than the 4 KB MQTT buffer are reassembled up to 16 KB. Callbacks
run on the `mqtt_dispatch` task, **not** the MQTT client task. `MqttManager::add_connection_listener()` callbacks
are the exception: they run on the MQTT client task.

### Tasks, priorities, locks and latency

Most of the panel's worst bugs have been a task waiting on something it should not: a deadlock that froze the
panel until a power cycle, Wi-Fi that never reconnected, taps that queued for seconds. The rules below come from
those incidents, written up in `FIXED.md` and `FIXES_PENDING.md`. When adding work anywhere, decide in this
order: **which context it runs in, how long it may take there, what it may wait on, and at what priority.**

#### 1. Know which context you are in, and its budget

Every callback runs in one of these. The budget is the most a single call should take; anything that may take
longer, or waits on the display, the network or another task, moves to a task (section 2).

| Context | Task (priority, core) | Shared with | Budget | Why |
|---|---|---|---|---|
| `esp_timer` callback | `esp_timer` (22, core 0) | Every timer: the Wi-Fi driver's (`ets_timer_*` is built on `esp_timer`), `espressif/button`'s debounce poll (5 ms, only while a button is down; its callbacks only queue an event), `BuzzerManager`'s tone steps, the status report | **2 ms** | One callback that waits holds up all of them, Wi-Fi housekeeping included |
| Default event loop handler | `sys_evt` (20) | Wi-Fi, IP, `esp_http_server`, `NSPM_CONFIGMANAGER_EVENT`, `NEXTION_EVENT` | **20 ms** | It delivers `WIFI_EVENT_STA_DISCONNECTED`, whose handler reconnects. A stalled loop means no reconnect, and its 32-slot queue (`CONFIG_ESP_SYSTEM_EVENT_QUEUE_SIZE`) fills |
| MQTT callback (`mqtt::subscribe`) | `mqtt_dispatch` (7, core 1) | Every MQTT callback | **20 ms** | Deliveries queue behind a slow callback. It holds no esp-mqtt lock, but a publish from it waits for one |
| MQTT connection listener | MQTT client (10) | esp-mqtt's receive, keepalive and every publish/subscribe from any task | **a few ms** | esp-mqtt holds `MQTT_API_LOCK` while it runs: no task can publish, and receive stops |
| RoomManager loop handler | `roommanager_event_loop` (4, core 1) | `ROOMMANAGER_EVENT` | **20 ms** | Room layout and tile updates queue behind it (queue 128) |
| LVGL view action | `lvgl` (2, core 1) | All drawing | **a few ms** | The screen does not refresh while it runs. Hand off with `LvglUi::defer()` |
| `LvglUi::defer()` work | `lvgl_ui` (5, core 1) | Every deferred action: taps, swipes, page changes | **20 ms** | Its queue holds 16; further taps are dropped |
| Nextion UART event loop | `uart_handle_data` (8, core 1) | Frames from the display | **a few ms** | Display replies queue behind it, and `NextionWindow` waits on them |

These budgets are not enforced yet (see "Warn when a handler overruns its time budget" in `FIXES_PENDING.md`).
Measure instead: the panel's `/metrics` has a histogram per MQTT callback
(`nspanel_mqtt_handler_duration_seconds`) and per `esp_timer` callback
(`nspanel_esp_timer_callback_duration_seconds`). New MQTT callbacks pass a `PanelMetrics::HANDLER_…` id to
`mqtt::subscribe`, and new timers are created with `timed_esp_timer_create<…>` (`lib/Metrics/TimedEspTimer.hpp`),
so they are measured too.

Publishing: `MqttManager::publish()` blocks its caller for up to `network.timeout_ms` (10 s) on a stalled link,
so it is only for a dedicated task that may wait on the network (`mqtt_subs`, `save_scene`). Every other
context uses `MqttManager::publish_async()`, which copies the message into a queue and returns at once; the
`mqtt_out` task sends it. Pass `max_age_ms = 0` for state that must still go out (screen, brightness, relay,
the look report) and about 2000 for UI commands (taps, light, cover and media commands), which are dropped
rather than replayed late. A `false` return means the message was dropped (queue full, not connected, no
memory).

Known breaker, still open (`FIXES_PENDING.md`): `StatusUpdateManager::_send_status_update` publishes from an
`esp_timer` callback (blocked 7.2 s once).

#### 2. Hand work to a task: store the newest state, then notify

The standard pattern, which never blocks the caller and merges bursts for free:

```cpp
// In the callback: store the newest state under a short lock, then wake the task.
Thing::_state = new_state;                 // under its mutex, or MutexWrapped::set()
xTaskNotifyGive(Thing::_task_handle);

// In the task: wake, read the newest state, do the slow work.
for (;;) {
  ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
  auto state = Thing::_get_state();        // a locked copy, see the shared_ptr rule
  Thing::_do_slow_work(state);
}
```

A notification is pending at most once, so ten updates during one slow redraw cost one more redraw, not ten.
Prefer it to a queue whenever only the newest state matters, which is nearly always for display state. Built this
way: `MqttManager::_task_manage_subscriptions`, `MqttManager::_task_dispatch`,
`NSPM_ConfigManager::_task_post_events`. On the UI side the same
idea is `LvglUi::defer()` / `LvglRenderer::post()`: `EntityPage`'s MQTT callback stores the state and defers
the render.

Create long-lived tasks once, at init, rather than per event. `xTaskCreate` allocates from internal RAM, which
is the scarce pool (`nspanel_heap_free_bytes{pool="internal"}`). Tasks that never touch flash can take a PSRAM
stack with `create_task_psram_stack()`; read its comment first.

**Task notifications have one slot.** `CONFIG_FREERTOS_TASK_NOTIFICATION_ARRAY_ENTRIES=1`, so there is no
index 1. A task that is both notified for work and waits on a notification for something else (as `Nextion`'s
`get` round trips do) can have one eaten by the other.

#### 3. Never post to an event loop with a timeout from a helper task

The default loop's queue is shared by Wi-Fi, IP and every `esp_event_post()`. A task that posts with a non-zero
timeout parks itself as a *waiter* on that queue. When a slot frees, FreeRTOS may wake it instead of the Wi-Fi
task's own post, so `WIFI_EVENT_STA_DISCONNECTED` is dropped and the panel never reconnects. That is starvation
rather than deadlock, but it ends the same way, and it bites hardest when the queue is congested. Post with a
timeout of `0` and back off in the task's own `vTaskDelay()`, so the task only ever takes a slot that is already
free:

```cpp
while (esp_event_post(SOME_EVENT, some_id, NULL, 0, 0) != ESP_OK) {
  vTaskDelay(pdMS_TO_TICKS(500));
}
```

The same applies to a blocking post from the MQTT client task or `mqtt_dispatch`. Context: upstream #26 (retry
loops on the default loop, the original deadlock) and upstream #31 (a dropped `CONFIG_LOADED` was
unrecoverable).

**Coalesce events that carry no payload.** `CONFIG_LOADED` means "re-read the config", and
`NSPM_ConfigManager::_config` already holds the newest one, so collapsing a burst into one post is correct, not
lossy. `MANAGER_STATE_CHANGE` is the same: its handler reads `_manager_online`. `_task_post_events` posts both,
one notification bit each. Prefer that to byte-comparing payloads to suppress duplicates: a dedup check that
decides *not* to post is a single point of failure, because nothing redelivers (see "Nothing redelivers an MQTT
message" below).

**Give high-traffic events their own loop.** `esp_event_loop_create()` + `esp_event_post_to()` gives an event
base its own queue and task, sharing nothing with Wi-Fi: see `RoomManager::_local_event_loop` (queue 128) and
`Nextion::_handle_uart_data_event_loop`. Every subscriber must then register on that loop.

#### 4. Lock order: never wait for a lock another context holds while it waits for yours

These locks are held for a long time, or across calls into other components:

| Lock | Held by | Held while |
|---|---|---|
| esp-mqtt `MQTT_API_LOCK` (recursive) | MQTT client task | Receiving, and running connection listeners. Every `esp_mqtt_client_publish/subscribe/unsubscribe` from any task takes it, and a publish holds it for the whole socket write (up to `MQTT_WRITE_TIMEOUT_MS`, 10 s) |
| Default event loop mutex | `sys_evt` | Every default-loop handler's whole run. `esp_event_handler_(un)register` on the default loop from another task takes it |
| RoomManager loop mutex | `roommanager_event_loop` | Every RoomManager-loop handler's whole run |
| The subscriptions core's lock (`MqttSubscriptions::_mutex`) | Any task | Bookkeeping only; **never held across an esp-mqtt call or a callback**. Keep it that way |
| `RoomPages::_navigation_mutex` (recursive), `RoomManager::_navigation_mutex` | Navigations; `go_to_room_id()` | From the page state a navigation reads to the `begin_page()` it ends in; a room switch and its holds |
| `Nextion::_uart_write_mutex` | Any Nextion writer | One command's write (short). Waiting for room in `NextionWindow` happens *before* taking it |

The rules that follow, each from a real deadlock:

- **No page switch from an MQTT callback, a RoomManager-loop handler or an LVGL view action.** A page switch
  draws and waits; request it from `InterfaceManager::_task_page_transitions` (`request_show_home_page()`,
  `request_show_entity_page()`, …) or `LvglUi::defer()` it. History: before `PageHandlers` a page switch registered
  handlers on the default loop while the MQTT task held `MQTT_API_LOCK`, an ABBA against default-loop handlers that
  publish, which froze panels for good (upstream #50).
- **Never decide "is this page shown?" from a flag cleared in `unshow()`.** `unshow()` runs later, on
  `unshow_task`. Use `InterfaceManager::is_current_page()`, which `begin_page()` updates synchronously.
- **Don't register or unregister esp_event handlers on the default loop after boot.** Unregistering while the
  loop is dispatching takes the loop's mutex and then posts a cleanup event to the loop's own queue with
  `portMAX_DELAY`, while `esp_event_loop_run` dequeues *before* taking the mutex. With the queue full, neither side
  proceeds; Kitchen froze this way on 2026-11-06 (`unshow_task` ↔ `sys_evt`). `InterfaceManager::init()` registers
  one dispatcher per (loop, event base), and `PageHandlers::add()` only records the page's handler. Add new page
  event sources there (`InterfaceManager::is_dispatched()`), not with `esp_event_handler_register`.
- **Never post to an event loop, or take a mutex, with a timeout while holding a lock that loop's handlers
  need.**
- **Bound every wait.** `portMAX_DELAY` only on locks that are never held across another wait (the subscriptions
  core's lock, spinlock-guarded state). Everything else gets a timeout and a logged failure path. If a timeout
  would leave the panel broken, make it recoverable rather than infinite: upstream #65 gives `esp_restart()` a
  backstop, because `esp_wifi_stop()` posts with `portMAX_DELAY` and hung on a stuck loop.

#### 5. Priorities

Current map (2026-12-04, Sonoff build; `configMAX_PRIORITIES` = 25, `CONFIG_FREERTOS_HZ=100`):

| Priority | Task | Core | Notes |
|---|---|---|---|
| 23 | Wi-Fi driver | 0 | ESP-IDF |
| 22 | `esp_timer` | 0 | ESP-IDF; all timer callbacks (section 1) |
| 20 | `sys_evt` (default event loop) | — | ESP-IDF |
| 18 | `tiT` (lwIP) | any | ESP-IDF |
| 12 | `uart_event_task` (`Nextion::_task_uart_event`) | 1 | Reads the display's serial port |
| 10 | MQTT client | any | `task.priority = 10` in `MqttManager.cpp` |
| 8 | `uart_handle_data` (Nextion UART event loop) | 1 | Dispatches frames from the display |
| 7 | `mqtt_dispatch` | 1 | Runs MQTT callbacks: below the client, above the page tasks |
| 6 | `page_transitions`, `unshow_task`, `display_init` | 1 | `InterfaceManager` |
| 5 | `lvgl_ui`, `httpd` | 1, — | `LvglUi::defer()` work; the web UI and `/metrics` |
| 4 | `terminal`, `roommanager_event_loop`, `mqtt_subs` | 0, 1, 1 | `terminal` encodes and sends frames while LVGL renders the next band |
| 3 | `nextion_window`, `mqtt_out` | 1 | Write-window monitor; MQTT outbound sender (`publish_async` messages, then log lines) |
| 2 | `lvgl`, `lvgl_art`, `bg_art`, `register_request_task`, `nspm_cfg_events`, `update_firmware`/`update_gui`, `reboot`, `loop_watchdog`, `buttons` (ButtonManager's event queue, blocked when idle), `screenrec` (JPEG encoder) and `screencast` (sender), both custom_pcb only, started by the first `GET /screencast` | 1 (`bg_art`, `screenrec`, `screencast` 0) | Drawing and background work |
| 1 | `save_scene`, `measure_temp`, `start_ap_fallback` | 1 | |

Rules:

- **A helper task runs below the context that hands it work**, so the handler returns first and the helper
  never preempts the loop it serves. Background work goes at 2.
- **Work the user is waiting for runs above background work.** A tap's handling (`lvgl_ui`, 5) must never queue
  behind art fetches, the position bar or a download.
- **A task that only waits on another must not outrank it for no reason.** Priority doesn't help a waiter; it
  only lets it preempt the task it is waiting for.
- **A semaphore give wakes only the highest-priority waiter.** Others wake on their own timeout, and with a
  100 Hz tick every 1-tick wait is 10 ms.
- Pin UI and display tasks to core 1. Core 0 belongs to Wi-Fi and `esp_timer` (`terminal` and `bg_art` are there
  on purpose, to run alongside LVGL).

#### 6. Latency the user sees

A tap on the Sonoff panel: display → `uart_event_task` → `terminal` (touch in the receiver's replies) → LVGL's
input read on `lvgl` → `LvglUi::_touch()` (gestures) → the view's action → `LvglUi::defer()` → the controller on
`lvgl_ui`, which updates the view and publishes. Keep it short:

- **Nothing on the touch path waits on the network.** A controller publishes with `publish_async()`
  (`max_age_ms` about 2000), never `publish()`: a blocking publish waits for `MQTT_API_LOCK` and the socket,
  up to 10 s on weak Wi-Fi, during which `lvgl_ui` handles nothing else. Update the view first, then publish.
- **Don't block the GUI task.** View actions and `post()`ed work run between refreshes. A full repaint over the
  terminal takes about 100 ms; anything that waits there delays every frame.
- **Draw what the user looks at first, and drop stale work.** A burst of state updates should cost one redraw
  (section 2), and a render that a newer one supersedes should stop.
- **Background work stops when its page is left.** Check `InterfaceManager::is_current_page()` before acting, and
  cancel long work (art fetches, timers) in `unshow()`.

#### 7. How to check a change

- `/metrics` on the panel: per-callback and per-timer duration histograms, MQTT publish duration, heap per pool
  (`nspanel_heap_free_bytes`, `nspanel_heap_min_free_bytes`), task stack headroom
  (`nspanel_task_stack_unused_bytes`), log lines dropped. Scrape before and after one action to see what it cost.
- Out-of-memory: `nspanel_heap_alloc_failures_total{pool}` and `nspanel_heap_alloc_failure_last_size_bytes` count allocations
  the heap refused (C callers get NULL quietly). A failed C++ `new` panics, so `nspanel_reset_reason{reason}` and
  `nspanel_boot_after_alloc_failure` show it on the next boot, which also logs a WARNING with the size, caps, task and
  function (an RTC record; `lib/Metrics/AllocFailMonitor.hpp`).
- LoopWatchdog (`lib/EventLoopWatchdog`; **off by default**): logs every task's backtrace if the default loop
  stops dispatching for 15 s. Turn it on with `{"command": "loop_watchdog", "enable": true}` on
  `nspanel/<MAC>/command` (saved in `config.json`, applied without a reboot; `false` turns it off). Symbolize
  against the matching ELF.
- Button timings (`lib/ButtonManager`): `min_button_push_time` (default 50 ms) is the shortest press that counts: the `buttons`
  task measures DOWN to UP, and a shorter press skips DIRECT/NOTIFY_MANAGER/OPEN_ENTITY_PAGE work (FOLLOW is never filtered).
  `button_long_press_time` (300 ms) is applied to `iot_button`. Both are saved in `config.json` and read at boot.
- The QEMU tests (section "Tests"), including the race tests driven by the `lvgl_stall` hook and the room page
  and gesture tests.
- `-DNSPM_HEAP_DIAG` builds `lib/Metrics/HeapDiag.cpp`: a live allocation record at `/debug/heap`. Its dumps
  contain the Wi-Fi password and RAM, so use it only temporarily.
- Logs: a stall shows as a gap, then `log lines dropped (log queue full)` on reconnect.

### Key design constraints

- **Nothing redelivers an MQTT message the panel mishandles.** There is no application-level ack for config, and
  esp-mqtt sends PUBACK/PUBREC *after* dispatching `MQTT_EVENT_DATA`, regardless of what the callback did. The
  manager's `NSPanel::send_config()` publishes once (retained); repeated deliveries in the wild are just
  `send_config()` being called from several triggers, not a retry. So a message is redelivered only when the panel
  re-subscribes, i.e. on an MQTT reconnect, which can be days apart. (A `STATE` holder that subscribes later gets
  the cached value, but that is the same message, not a retry.)
- **`cJSON_Delete()` frees a parsed/created tree; `cJSON_free()` frees only a raw `char*` returned by
  `cJSON_Print()`.** Both must be called when printing: `cJSON_free(str)` then `cJSON_Delete(json)`. cJSON is
  left only in `ConfigManager`; the rest uses nlohmann `json`.
- **HTTP Range headers** in `UpdateManager` use exclusive end offsets (matching the manager's Python
  `data[start:end]` slice), not RFC 7233 inclusive ones. This is intentional and documented in comments; do not
  "fix" it without a coordinated manager change.
- **Thread safety:** use `MutexWrapped<T>` (`lib/MutexWrapper/`) for shared state; use `xSemaphoreTake`/`Give`
  with an explicit timeout outside the comparison operand: `xSemaphoreTake(mutex, pdMS_TO_TICKS(250)) == pdPASS`,
  not `xSemaphoreTake(mutex, pdMS_TO_TICKS(250) == pdPASS)`.
- **A static `shared_ptr` touched by more than one task must be read via a locked copy, never dereferenced in
  place.** `Static->field` calls `operator->`, which returns a raw pointer and holds no reference. If another task
  reassigns or clears the static mid-read, and the static was the last owner, the object is freed under the reader.
  Take one local copy per entry point, through `MutexWrapped::get()` or a mutex-guarded getter such as
  `RoomManager::get_layout()` or `NSPM_ConfigManager::get_config()`, and pass that copy down by `const&`. The copy
  itself must be taken under the lock: only the refcount inside a `shared_ptr` is atomic, so copying one while
  another task assigns it is a data race. A static touched by a single task needs neither.

  This is not special to `shared_ptr`, and it does not mean every `shared_ptr` needs a lock. `shared_ptr` is
  thread-safe in the same way `int` or `std::string` is: separate *instances* can be used freely from different
  tasks, and the atomic refcount is what makes that true even when they point at the same object. But *one
  instance* that is read on one task while another task writes it is an ordinary data race. Locals, by-value
  parameters and single-task members are separate instances and need nothing. Only an instance that several tasks
  can reach needs a lock, and in this codebase that means the statics. The atomic refcount does not cover this
  case, because copying is two steps: load the control-block pointer, then increment its count. A writer that
  drops the last reference between those two steps frees the control block, and the reader then increments freed
  memory. Taking the copy under the lock makes the two steps one. After that, the reader's own reference keeps
  the object alive however the static is reassigned, so the lock is needed only for the copy, not for the whole
  use.

  Static `shared_ptr`s shared between tasks (checked 2026-12-04):

  | Static | Status |
  |---|---|
  | `NSPM_ConfigManager::_config` | Safe: copied/assigned under `_config_mutex`. The early `_config != NULL` check runs without the lock, which is harmless: it never dereferences the pointer, and the static is never reset to null. |
  | `RoomManager::_home_page`, `_home_page_all_rooms` | Safe: under `_home_page_mutex`. |
  | `RoomManager::_layout` | Safe: under `_tiles_mutex` (`get_layout()`). |
  | `EntityPage::_current_state` | Safe: under `_current_state_mutex` (`_get_current_state()`). |
  | `BuzzerManager::_steps` | Safe: under `_playback_mutex`. |
  | `InterfaceManager::_nspm_cur_config` | Safe: single task (the `CONFIG_LOADED` handler). |
  | `LvglRenderer`'s and the views' statics (`_capture_pending`, `_art_hold`, …) | GUI task, or the mutex named next to them. |
  | `ButtonManager::_current_config` | **Racy**: written by the config handler (default loop), copied without a lock in `_mqtt_relay_command_handler` (`mqtt_dispatch`) and dereferenced in place when the relay groups change. |

### Remote management model

Panels do not have static config; they receive it from a central **NSPanelManager** server:
1. Panel subscribes to its command topic (`nspanel/<MAC>/command`), waits for the SUBACK, then publishes
   `register_request` (with its build identity) to `nspanel/mqttmanager/command`. It does this on every MQTT
   connect.
2. Manager replies with `register_accept` (address, port, `config_topic`) on the MAC command topic
3. Panel holds its `config_topic` and receives a protobuf `NSPanelConfig`
4. Panel monitors `nspanel/mqttmanager_<addr>/status/status` for manager online/offline

The manager also publishes every command on `nspanel/<panel name>/command` for firmware from before fork #51; the
firmware no longer listens there.

### OTA updates

`UpdateManager` handles two update paths:
- **Firmware**: downloaded over HTTP into the next OTA slot (`esp_ota_*`), which is erased before the download
  starts. Bootloader rollback is **off** (`CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE` unset), so a build that boots and
  then crash-loops does not fall back.
- **GUI (TFT)**: downloaded in chunks over HTTP and streamed to the display over UART (`Nextion` state machine:
  `INITIALIZING_UPDATE` / `UPDATING`). Now used to install the terminal TFT. The GUI md5 is checked before and after
  the upload and stored only if it did not change.

Builds are identified by md5 (`md5_firmware`, `md5_tft_gui` in the status report) and, since #87, by the build
identity in `register_request` and the status report's `BuildInfo` (version, image SHA-256, ELF SHA-256).

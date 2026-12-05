"""A stalled MQTT uplink must not take the UI with it (issue #121).

On a weak link the panel's TCP send can block for seconds: its send buffer (5760 bytes) fills with data the
host does not acknowledge, and esp-mqtt's publish waits (up to network.timeout_ms, 10 s) for room in it.
Anything that publishes from the UI or the default event loop then waits too. QemuPanel.stall_uplink() makes
that happen: QEMU holds back every packet the panel sends until resume_uplink() lets them go, in order.

- test_stall_blocks_publishes proves the harness: with the uplink stalled, publishes take seconds. It is not
  an xfail, so a stall that does nothing fails here instead of hiding behind the strict xfails below.
- The UI and event-loop cases fail until the UI's publishes go through publish_async (#121). They are strict
  xfails until then, and the marks come off in that change.

While stalled, /metrics cannot be read (its reply is a packet the panel sends), so tests read it before and
after. Packets to the panel still arrive, so the manager can still send config and commands for a short
while: its acks are held, and a sender that gets none slows down.

Needs the LVGL UI and the US layout (see shared_behaviour.py).
"""

import contextlib
import time

import pytest

from shared_behaviour import (HOME, SCREENSAVER, TILE_PAGE, US_MASTER_TOGGLE, awake, lvgl_only, lvgl_us_only, settle,  # noqa: F401 (awake: a fixture)
                              wake_to_home)
from test_heap_metrics import scrape

pytestmark = [lvgl_only, lvgl_us_only]

LEFT = (270, 415, 50, 415)
RIGHT = (50, 415, 270, 415)
# The overview's media row play/pause button: a tap publishes a command that is not a master toggle, and stays on the page.
US_MEDIA_PLAY = (232, 257)
UI_PUBLISH_BLOCKS = pytest.mark.xfail(strict=True, reason="#121: UI publishes block until publish_async call sites move")


@contextlib.contextmanager
def stalled(rig):
    """The panel's uplink is stalled inside the block, and let go after it."""
    rig.panel.stall_uplink()
    try:
        yield
    finally:
        rig.panel.resume_uplink()


def publish_durations(rig):
    """(publishes, publishes slower than 100 ms, seconds in all) from nspanel_mqtt_publish_duration_seconds.
    The histogram's top bound is 100 ms, so how long the slow ones took is only in the sum."""
    _, v = scrape(rig)
    count = v[("nspanel_mqtt_publish_duration_seconds_count", "")]
    fast = v[("nspanel_mqtt_publish_duration_seconds_bucket", '{le="0.1"}')]
    return count, count - fast, v[("nspanel_mqtt_publish_duration_seconds_sum", "")]


def tap_toggle(rig):
    rig.nextion.tap_screen(*US_MASTER_TOGGLE)


def fill_uplink(rig, taps=12):
    """Taps the media play/pause button until the panel's send buffer is full, so the next publish waits for the socket
    (up to then a publish succeeds: the stalled packets are only held in the buffer). Each tap publishes
    a command and logs a few lines, which go out on the same connection."""
    for _ in range(taps):
        rig.nextion.tap_screen(*US_MEDIA_PLAY)
        time.sleep(0.15)


def is_toggle(command):
    return command.WhichOneof("CommandData") == "first_page_turn_on"


def test_stall_blocks_publishes(awake):
    """The harness works: with the uplink stalled, a publish waits seconds for the socket."""
    rig = awake
    settle(rig.nextion)
    before = publish_durations(rig)
    with stalled(rig):
        fill_uplink(rig)
        time.sleep(4)
    # What was waiting finishes once the uplink is back (and /metrics can be read again).
    rig.panel.wait_until(lambda: publish_durations(rig)[1] > before[1], timeout=30, what="a slow publish")
    after = publish_durations(rig)
    slow, seconds = after[1] - before[1], after[2] - before[2]
    print("publish_duration: %d publishes slower than 100 ms, %.2f s in total" % (slow, seconds))
    # A healthy publish takes milliseconds. These waited for most of the stall (the UI's, and the log
    # publisher's, which are two tasks).
    assert seconds / slow > 1.0, "%d slow publishes took %.2f s in total: the stall is not blocking the panel" % (slow, seconds)
    assert seconds >= 3, "the longest wait was shorter than the stall: the stall is not blocking the panel (%.2f s)" % seconds


def drag_screen(rig, x, y, x2, y2):
    """A finger from x,y to x2,y2 on the screen as shown, through the display (not an MQTT command: while
    the uplink is stalled the panel hears the manager only for a moment, see the module docstring)."""
    rig.nextion.drag(rig.nextion.unrotate(x, y), rig.nextion.unrotate(x2, y2), duration=1.0, steps=20)


def ui_still_works(rig):
    """What a person does at the panel: a tap that publishes, a swipe to another page and back, and the panel
    going to its screensaver and being woken. Each step has to happen at once, with a few seconds' leeway."""
    tap_toggle(rig)  # waits for the socket if it publishes synchronously

    # The UI answers now, not when the uplink is back: a swipe turns the page and a swipe back returns.
    mark = rig.panel.mark()
    drag_screen(rig, *LEFT)
    rig.panel.wait_for_log(TILE_PAGE % 0, since=mark, timeout=3)
    drag_screen(rig, *RIGHT)
    rig.panel.wait_for_log(HOME, since=mark, timeout=3)

    # The default event loop dispatches: left alone, the panel goes to its screensaver (a SLEEP_EVENT, whose
    # handler publishes the screen's state, and so does the WAKE_EVENT of the tap that wakes it).
    mark = rig.panel.mark()
    rig.panel.wait_for_log(SCREENSAVER, since=mark, timeout=6)
    rig.nextion.tap_screen(160, 240)
    rig.panel.wait_for_log(HOME, since=mark, timeout=3)


@pytest.fixture
def quick_sleep(rig):
    """A booted, awake panel that goes to its screensaver after 3 s."""
    rig.manager.config.screensaver_activation_timeout = 3000
    rig.boot()
    wake_to_home(rig)
    settle(rig.nextion)
    return rig


def test_ui_sequence_works_when_the_link_is_fine(quick_sleep):
    """The control for the next test: what it asks of the UI is what the UI does."""
    fill_uplink(quick_sleep, taps=8)
    ui_still_works(quick_sleep)


@UI_PUBLISH_BLOCKS
def test_ui_and_default_loop_keep_working_while_stalled(quick_sleep):
    with stalled(quick_sleep):
        fill_uplink(quick_sleep, taps=8)
        ui_still_works(quick_sleep)


@UI_PUBLISH_BLOCKS
def test_taps_made_during_a_stall_are_not_delivered_afterwards(awake):
    rig = awake
    settle(rig.nextion)
    stale_before = scrape(rig)[1].get(("nspanel_mqtt_publish_async_dropped_total", '{reason="stale"}'), 0)
    mark = rig.manager.command_mark()
    with stalled(rig):
        fill_uplink(rig)
        for _ in range(2):
            tap_toggle(rig)
            time.sleep(0.4)
        time.sleep(2.5)  # past the 2 s a tap is worth waiting for
    time.sleep(4)  # long enough for anything that is going to be delivered
    toggles = [c for c in rig.manager.commands[mark:] if is_toggle(c)]
    assert not toggles, "%d taps made while the uplink was stalled reached the manager afterwards" % len(toggles)
    stale_after = scrape(rig)[1][("nspanel_mqtt_publish_async_dropped_total", '{reason="stale"}')]
    assert stale_after > stale_before


def test_a_tap_reaches_the_manager_quickly_when_the_link_is_fine(awake):
    rig = awake
    settle(rig.nextion)
    slow_before = publish_durations(rig)[1]
    mark = rig.broker.mark()
    tap_toggle(rig)
    released = time.monotonic()
    msg = rig.broker.wait_for_message(rig.manager.command_topic, since=mark, timeout=10)
    latency = msg.time - released
    print("tap to manager: %.0f ms after the release" % (latency * 1000))
    assert latency < 0.1
    # Nothing waited on the socket meanwhile.
    assert publish_durations(rig)[1] == slow_before

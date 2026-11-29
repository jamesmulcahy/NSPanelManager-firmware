"""Page switches that race each other across event loops."""

import time

import pytest

from nspm_qemu.proto import nspanel as pb
from nspm_qemu.rig import BOOT_TIMEOUT
from shared_behaviour import HOME, TILE_PAGE, US_HOME_GAP, lvgl_only, lvgl_us_only, settle, swipe, tap_lights, tile_xy


# ---- The LVGL UI -------------------------------------------------------------------------------


@lvgl_us_only
@lvgl_only
def test_tapping_screensaver_during_first_load_does_not_deadlock_on_lvgl(rig):
    """A race between the pages' event loops, with taps on the LVGL screensaver.

    Right after the screensaver first appears, RoomManager reports the home page status and the panel
    switches to the home page from the RoomManager loop, while a tap on the screensaver switches
    pages from the default loop. Tap across that window, at a pace a person tapping a blank screen
    could manage. The taps land on the strip between the home page's tiles and sliders, so those
    that arrive once the home page is up touch nothing; the taps do not stop at the home page here
    (an LVGL tap is a touch whatever is under it).
    """
    rig.start()
    rig.manager.wait_for_registration(timeout=BOOT_TIMEOUT)
    rig.panel.wait_for_log(r"Showing screensaver page", timeout=60)
    log = rig.panel.mark()

    # A terminal session may restart under the first taps (the boot-time config save stalls the
    # guest), which drops them: keep tapping until the home page shows, 10 taps at least.
    taps = 0
    while taps < 10 or not rig.panel.log_lines(HOME, since=log):
        assert taps < 150, "the home page never showed"
        rig.nextion.wait_for_terminal(60)
        rig.nextion.tap_screen(*US_HOME_GAP)
        taps += 1
        time.sleep(0.1)
        rig.panel.check_alive()
    time.sleep(1)  # let the last switches settle
    settle(rig.nextion)

    # A frozen panel still takes touch samples but never handles them. The panel is idle, so a tap
    # reaches the manager (the taps before it were all on empty space).
    tap_lights(rig)
    assert not rig.nextion.terminal.faults


@lvgl_us_only
@lvgl_only
@pytest.mark.parametrize("gap", [0.1, 1.1])
def test_waking_twice_to_the_overview_keeps_the_room_pages_working_on_lvgl(rig, gap):
    """Showing the overview again before its last unshow has run must not leave it dead.

    The second request for the page is a screen-on over MQTT: it reaches the same show() as the
    display's second wake report did (a real panel reported two wakes 1.1 s apart), and on the LVGL UI
    a second touch is not an equivalent, since the first one has put the overview under the finger by then.
    (This replaces the entities-page version: the default_page setting no longer picks the page a panel wakes to.)
    """
    rig.boot()
    log = rig.panel.mark()

    rig.nextion.wake()
    time.sleep(gap)
    rig.broker.publish("nspanel/%s/screen_cmd" % rig.mac, "1")

    rig.panel.wait_for_log(HOME, since=log, timeout=30)
    time.sleep(1)  # let both unshows run
    settle(rig.nextion)

    # Still working: a swipe turns to the tile page, and a tap on its first tile reaches the manager.
    mark = rig.panel.mark()
    swipe(rig, 270, 390, 50, 390)
    rig.panel.wait_for_log(TILE_PAGE % 0, since=mark, timeout=30)
    settle(rig.nextion)
    rig.nextion.screenshot("tiles")
    mark = rig.manager.command_mark()
    rig.nextion.tap_screen(*tile_xy(0))  # Desk lamp
    tap = rig.manager.wait_for_tile_tap(since=mark)
    assert tap.kind == pb.NSPanelRoomLayout.Tile.LIGHT and tap.id == 101
    assert not rig.nextion.terminal.faults

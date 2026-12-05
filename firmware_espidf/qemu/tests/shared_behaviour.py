"""What the shared-behaviour tests (boot, touch, default room, reconnects, page switches, weather)
share: they assert the behaviour through what the LVGL UI shows (log lines, the screen's pixels, and
the commands a tap sends the manager). NSPM's own Nextion TFT is covered by tests/test_legacy_tft.py
only: the firmware has no HMI pages. Not a test module itself: the tests import from it.

Where things are on the US overview page, as the screen shows it (tests/.../screens/*-overview.png), for
the fake manager's Office (lights in groups A and B, colour temperature, five scenes):

    header      room arrows (30,31) and (221,31) (with no clock yet), the menu "..." (291,31)
    lights      the master toggle (46,86); sliders: brightness y 86, colour temperature y 129,
                group A y 166, group B y 203 (all x 114..260)
    rows        media (y 257: play/pause x 232, next x 284; the row opens the player), all covers (y 317: open x 180,
                stop x 232, close x 284), climate (y 375: minus x 198, plus x 250; the row opens the thermostat);
                shown when the room has the tiles, and then the scene chips have no room left
    footer      the room list (280,449; it opens upwards)
    tile pages  a 2 x 3 grid at density 6: columns x 82 and 238, rows y 115, 238 and 361
"""

import json
import time

import pytest

from nspm_qemu.fake_nextion import TERMINAL
from test_lvgl_terminal import region, settle, wake_to_home  # noqa: F401 (re-exported)

lvgl_only = pytest.mark.skipif(TERMINAL is None, reason="needs the LVGL UI: NSPM_QEMU_TERMINAL=us|eu-on-us (the default)")
# Touch coordinates below are for the US layout.
lvgl_us_only = pytest.mark.skipif(TERMINAL not in (None, "us"), reason="touch coordinates are for the US layout")

HOME = r"OverviewPage: Showing the overview"
TILE_PAGE = r"TilesPage: Showing tile page %d"
SCREENSAVER = r"ScreensaverPage: Showing screensaver page"

US_MASTER_TOGGLE = (49, 86)
US_MASTER_X0, US_MASTER_X1, US_MASTER_Y = 114, 260, 86
US_GROUP_A_Y, US_GROUP_B_Y, US_CT_Y = 168, 208, 129  # The groups' rows; their names are toggles at US_MASTER_TOGGLE's x
US_HEADER_PREV, US_HEADER_NEXT, US_HEADER_MENU = (30, 31), (221, 31), (291, 31)
US_ROOM_LIST = (280, 449)
US_ROOM_NAME_BOX = (60, 12, 200, 50)  # x0, y0, x1, y1: the room's name in the header
US_ROW_HEIGHT = 42  # of the room list that opened upwards
US_LIST_LAST_ROW_Y = 401
US_TOGGLE_BOX = (8, 62, 90, 110)
# An empty strip between the overview's last section and the page dots (media, covers and climate rows included).
# A tap there touches nothing.
US_HOME_GAP = (160, 415)
US_TILE_COLUMNS, US_TILE_ROWS = (82, 238), (115, 238, 361)


def tile_xy(slot):
    """Where tile `slot` of a density-6 page is on the US screen."""
    return US_TILE_COLUMNS[slot % 2], US_TILE_ROWS[slot // 2]


def tile_box(slot):
    x, y = tile_xy(slot)
    return (x - 70, y - 50, x + 70, y + 50)


def wait_for_room_names(rig, count=2):
    """The room list is filled once RoomManager knows every room's name (it logs when it does)."""
    rig.panel.wait_for_log(r"RoomManager: Room names: %d of %d known" % (count, count), timeout=60)


def pick_room(rig, index, count=2):
    """Opens the home page's room list and taps the room at `index` of `count` rooms."""
    wait_for_room_names(rig, count)
    settle(rig.nextion)
    rig.nextion.tap_screen(*US_ROOM_LIST)
    settle(rig.nextion)
    rig.nextion.tap_screen(200, US_LIST_LAST_ROW_Y - (count - 1 - index) * US_ROW_HEIGHT)
    settle(rig.nextion)


def tap_lights(rig):
    """Taps the overview's master toggle and returns the first_page_turn_on command it sends the manager."""
    settle(rig.nextion)
    mark = rig.manager.command_mark()
    rig.nextion.tap_screen(*US_MASTER_TOGGLE)
    return rig.manager.wait_for_command(lambda c: c.WhichOneof("CommandData") == "first_page_turn_on",
                                        since=mark, timeout=30).first_page_turn_on


def selected_room(rig):
    """The room the overview is on, as the manager is told it: the room a master toggle tap controls."""
    return tap_lights(rig).selected_room


def swipe(rig, x, y, x2, y2, hold_ms=300):
    """A finger from x,y to x2,y2 over hold_ms, through the firmware's own touch path (lvgl_tap)."""
    rig.broker.publish("nspanel/%s/command" % rig.mac,
                       json.dumps({"command": "lvgl_tap", "x": x, "y": y, "x2": x2, "y2": y2, "hold_ms": hold_ms}))


def wait_until_quiet(rig, quiet=2.0, timeout=60):
    """Waits until the panel has logged nothing for `quiet` seconds.

    After a burst the default event loop works through a backlog, and a touch posted while its
    queue is full is dropped. A person would tap again; a test should wait instead."""
    deadline = time.monotonic() + timeout
    last = rig.panel.mark()
    since = time.monotonic()
    while time.monotonic() < deadline:
        time.sleep(0.25)
        rig.panel.check_alive()
        now = rig.panel.mark()
        if now != last:
            last, since = now, time.monotonic()
        elif time.monotonic() - since >= quiet:
            return
    raise TimeoutError("panel still busy after %.0fs" % timeout)


@pytest.fixture
def awake(booted):
    """A booted panel woken from its screensaver to the home page."""
    wake_to_home(booted)
    return booted

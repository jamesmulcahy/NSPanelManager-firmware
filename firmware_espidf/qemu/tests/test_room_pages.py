"""The room pages: the overview, then tile pages, swiped through sideways (ROOM_PAGES_PLAN.md).

The fake manager's Office has 15 tiles (three pages at density 6, see fake_manager.office_tiles()) and five
scenes, which are also the overview's chips. Touch coordinates are for the US layout (shared_behaviour.py).
"""

import json
import re
import time

import pytest

from nspm_qemu.fake_manager import Room, TileKind, button_tile, media_tile, switch_tile
from nspm_qemu.proto import nspanel as pb
from shared_behaviour import (HOME, SCREENSAVER, TILE_PAGE, US_GROUP_A_Y, US_GROUP_B_Y, US_HEADER_NEXT, US_HOME_GAP, US_MASTER_TOGGLE,  # noqa: F401
                              US_MASTER_X0, US_MASTER_X1, US_MASTER_Y, awake,
                              lvgl_only, lvgl_us_only, region, settle, swipe, tile_box, tile_xy, wait_until_quiet)

Cmd = pb.NSPanelMQTTManagerCommand
pytestmark = [lvgl_only, lvgl_us_only]

# A sideways swipe, across the empty strip below the overview's sections (and over tiles on a tile page).
LEFT = (270, 415, 50, 415)
RIGHT = (50, 415, 270, 415)
# The first scene chip on the overview (Dinner).
US_FIRST_CHIP = (45, 247)


def shown_pages(rig, since):
    """What the room pages showed since `since`, in order: "overview" or the tile page's number."""
    pages = []
    for line in rig.panel.log_lines(r"(OverviewPage: Showing the overview|TilesPage: Showing tile page \d+)", since=since):
        m = re.search(r"tile page (\d+)", line)
        pages.append(int(m.group(1)) if m else "overview")
    return pages


def turn(rig, direction):
    """Swipes left (next page) or right (previous) and waits for the panel to settle."""
    swipe(rig, *(LEFT if direction > 0 else RIGHT))
    time.sleep(2)
    settle(rig.nextion)


def stall_gui(rig, ms):
    """Parks the GUI task for `ms` (the firmware's QEMU-only lvgl_stall command, queued on it like a draw), so what
    the next commands do happens in front of a GUI task that has drawn nothing yet. The command returns at once;
    the touch commands that follow are injected while it sleeps, and everything is then handled in order.

    No wait after it: the touch commands go on the same topic, and the panel's MQTT task handles them in order, so
    the stall is queued on the GUI task before the first press. The stall then starts about when the first touch
    does. Waiting here only uses up the stall before the touches arrive."""
    rig.broker.publish("nspanel/%s/command" % rig.mac, json.dumps({"command": "lvgl_stall", "ms": ms}))


def go_to_tile_page(rig, page):
    """Swipes to tile page `page` and waits until the screen shows it (a page change redraws the whole screen,
    which takes a while over the emulated display link)."""
    for n in range(page + 1):
        before = region(rig.nextion, tile_box(5))
        mark = rig.panel.mark()
        swipe(rig, *LEFT)
        rig.panel.wait_for_log(TILE_PAGE % n, since=mark, timeout=30)
        if n == 0:
            rig.nextion.wait_for(lambda d: (region(d, tile_box(5)) != before).any(), timeout=90, what="the tile page drawn")
        settle(rig.nextion)


def test_the_panel_wakes_onto_the_overview(awake):
    awake.nextion.screenshot("overview")
    assert awake.panel.log_lines(HOME)
    assert not awake.panel.log_lines(TILE_PAGE % 0)


def test_the_room_pages_log_hold_to_last_state_time(awake):
    # Office has nine tiles with state topics (lights 3, media 1, covers 2, thermostat 1, switches 2).
    line = awake.panel.wait_for_log(r"RoomPages: room 1 tiles=9 held->last state \d+ ms", timeout=60)
    assert line
    base = awake.manager.base
    subscribed = awake.broker.subscriptions(awake.panel.client_id)
    for topic in (base + "/room/1/state", base + "/room/1/layout", base + "/entities/lights/101/state",
                  base + "/entities/switches/102/state", base + "/entities/thermostats/101/state"):
        assert topic in subscribed, topic


def test_sideways_swipes_turn_the_pages_and_stop_at_the_ends(awake):
    rig = awake
    mark = rig.panel.mark()
    turn(rig, -1)  # before the first page: stays
    assert shown_pages(rig, mark) == []
    for _ in range(4):  # overview, then three tile pages
        turn(rig, 1)
    turn(rig, 1)  # after the last: stays
    assert shown_pages(rig, mark) == [0, 1, 2]
    for _ in range(3):
        turn(rig, -1)
    assert shown_pages(rig, mark) == [0, 1, 2, 1, 0, "overview"]
    turn(rig, -1)
    assert shown_pages(rig, mark) == [0, 1, 2, 1, 0, "overview"]
    assert not rig.nextion.terminal.faults


def test_a_swipe_that_starts_on_a_slider_moves_the_slider_not_the_page(awake):
    rig = awake
    settle(rig.nextion)
    log, mark = rig.panel.mark(), rig.manager.command_mark()
    # From the middle of the brightness slider to the right: 100 px, a swipe anywhere else.
    x0 = (US_MASTER_X0 + US_MASTER_X1) // 2 - 50
    swipe(rig, x0, US_MASTER_Y, x0 + 100, US_MASTER_Y)
    cmd = rig.manager.wait_for_command(lambda c: c.WhichOneof("CommandData") == "first_page_turn_on", since=mark, timeout=30)
    assert cmd.first_page_turn_on.affect_lights == Cmd.ALL
    assert cmd.first_page_turn_on.brightness_slider_value > 50
    time.sleep(3)
    assert shown_pages(rig, log) == []


def test_a_group_name_toggles_that_group(rig):
    """Ceiling and Table are toggles, as the master: a group with a light on goes off, one with none on comes on."""
    room = rig.manager.rooms[1]
    room.num_ceiling_lights_on, room.ceiling_lights_dim_level = 1, 80
    rig.boot()
    mark = rig.panel.mark()
    rig.nextion.wake()
    rig.panel.wait_for_log(HOME, since=mark, timeout=60)
    settle(rig.nextion)
    rig.nextion.screenshot("group_toggles")
    for y, group, expect_on in ((US_GROUP_A_Y, Cmd.GROUP_A, False), (US_GROUP_B_Y, Cmd.GROUP_B, True)):
        cmd_mark = rig.manager.command_mark()
        rig.nextion.tap_screen(US_MASTER_TOGGLE[0], y)
        cmd = rig.manager.wait_for_command(lambda c: c.WhichOneof("CommandData") == "first_page_turn_on", since=cmd_mark, timeout=30)
        assert cmd.first_page_turn_on.affect_lights == group
        assert (cmd.first_page_turn_on.brightness_slider_value > 0) == expect_on
        settle(rig.nextion)


def test_a_swipe_over_a_tile_turns_the_page_and_taps_nothing(awake):
    rig = awake
    go_to_tile_page(rig, 0)
    mark, log = rig.manager.command_mark(), rig.panel.mark()
    swipe(rig, 270, 115, 50, 115)  # starts on the Floor lamp tile
    rig.panel.wait_for_log(TILE_PAGE % 1, since=log, timeout=30)
    settle(rig.nextion)
    assert rig.manager.tile_taps(since=mark) == []


@pytest.mark.parametrize("density,pages", [(4, 4), (6, 3), (8, 2)])
def test_density_sets_the_number_of_tile_pages(awake, density, pages):
    rig = awake
    room = rig.manager.rooms[1]
    room.tile_density = density
    rig.manager.publish_layout(1)
    time.sleep(3)
    settle(rig.nextion)
    mark = rig.panel.mark()
    for _ in range(pages + 2):
        turn(rig, 1)
    assert shown_pages(rig, mark) == list(range(pages))


@pytest.mark.parametrize("slot,kind,tile_id", [(0, TileKind.LIGHT, 101)])
def test_a_tile_tap_sends_the_tile_tap(awake, slot, kind, tile_id):
    go_to_tile_page(awake, 0)
    mark = awake.manager.command_mark()
    awake.nextion.tap_screen(*tile_xy(slot))
    tap = awake.manager.wait_for_tile_tap(since=mark)
    assert (tap.kind, tap.id) == (kind, tile_id)
    assert len(awake.manager.tile_taps(since=mark)) == 1


@pytest.mark.parametrize("slot,opened", [(3, r"MediaPlayerPage: Media player 101 'Office Sonos'"), (4, r"EntityPage: Updating displayed value")])
def test_a_media_or_cover_tile_tap_opens_its_page_and_sends_nothing(awake, slot, opened):
    go_to_tile_page(awake, 0)
    mark, log = awake.manager.command_mark(), awake.panel.mark()
    awake.nextion.tap_screen(*tile_xy(slot))
    awake.panel.wait_for_log(opened, since=log, timeout=30)
    settle(awake.nextion)
    assert awake.manager.tile_taps(since=mark) == []


def test_scene_and_button_tiles_send_their_taps(awake):
    go_to_tile_page(awake, 1)
    mark = awake.manager.command_mark()
    awake.nextion.tap_screen(*tile_xy(3))  # the doorbell button: tile 9 of 15
    assert awake.manager.wait_for_tile_tap(since=mark).kind == TileKind.BUTTON
    awake.nextion.tap_screen(*tile_xy(4))  # Dinner
    tap = awake.manager.wait_for_tile_tap(TileKind.SCENE, since=mark)
    assert tap.id == 101


def test_a_thermostat_tile_tap_opens_its_page_and_sends_nothing(awake):
    rig = awake
    go_to_tile_page(rig, 1)
    mark, log = rig.manager.command_mark(), rig.panel.mark()
    rig.nextion.tap_screen(*tile_xy(0))  # Office Heat
    rig.panel.wait_for_log(r"EntityPage: Updating displayed value", since=log, timeout=30)
    settle(rig.nextion)
    rig.nextion.screenshot("thermostat")
    assert rig.manager.tile_taps(since=mark) == []
    assert not rig.panel.log_lines(TILE_PAGE % 0, since=log)


def test_a_hold_opens_the_detail_page_and_back_returns_to_the_same_tile_page(awake):
    rig = awake
    # Lights come first in the automatic order; here the first one is moved to the second page.
    room = rig.manager.rooms[1]
    light = room.tiles.pop(0)
    room.tiles.insert(7, light)
    rig.manager.publish_layout(1)
    time.sleep(3)
    go_to_tile_page(rig, 1)
    mark, log = rig.manager.command_mark(), rig.panel.mark()
    rig.nextion.tap_screen(*tile_xy(1), hold=0.9)  # tile 7: the light
    rig.panel.wait_for_log(r"EntityPage: Updating displayed value", since=log, timeout=30)
    settle(rig.nextion)
    rig.nextion.screenshot("light-detail")
    assert rig.manager.tile_taps(since=mark) == []

    # The page's back button (top left).
    log = rig.panel.mark()
    rig.nextion.tap_screen(24, 28)
    rig.panel.wait_for_log(TILE_PAGE % 1, since=log, timeout=30)
    assert not rig.panel.log_lines(HOME, since=log)


def test_a_hold_on_a_switch_does_nothing(awake):
    rig = awake
    go_to_tile_page(rig, 1)
    mark, log = rig.manager.command_mark(), rig.panel.mark()
    rig.nextion.tap_screen(*tile_xy(1), hold=0.9)  # Fan
    time.sleep(2)
    assert not rig.panel.log_lines(r"EntityPage: Updating displayed value", since=log)
    assert rig.manager.tile_taps(since=mark) == []


def test_holding_a_saveable_scene_tile_to_the_end_sends_save_scene(awake):
    rig = awake
    go_to_tile_page(rig, 2)
    mark, log = rig.manager.command_mark(), rig.panel.mark()
    rig.nextion.tap_screen(*tile_xy(2), hold=5)  # Night (scene 105): the save takes 3 s after the hold registers
    assert rig.manager.wait_for_save_scene(since=mark, timeout=30).scene_id == 105
    assert len(rig.manager.save_scenes(since=mark)) == 1
    assert rig.manager.tile_taps(since=mark) == []
    assert rig.panel.log_lines(r"TilesPage: Saving scene 105", since=log)


def test_letting_go_of_a_saveable_scene_early_saves_nothing(awake):
    rig = awake
    go_to_tile_page(rig, 2)
    mark, log = rig.manager.command_mark(), rig.panel.mark()
    rig.nextion.tap_screen(*tile_xy(2), hold=1.5)  # Past the hold (about 0.4 s), well short of 3 s more
    rig.panel.wait_for_log(r"TilesPage: Scene 105 not saved", since=log, timeout=30)
    time.sleep(4)
    assert rig.manager.save_scenes(since=mark) == []
    assert not rig.panel.log_lines(r"TilesPage: Saving scene", since=log)


def test_a_save_hold_that_turns_into_a_swipe_saves_nothing(awake):
    """The press is lost to the swipe and never released: the save must still stop (PRESS_LOST)."""
    rig = awake
    go_to_tile_page(rig, 2)
    mark, log = rig.manager.command_mark(), rig.panel.mark()
    x, y = tile_xy(2)
    swipe(rig, x, y, 319, y, hold_ms=1500)  # Down 400 ms to hold; 80 px sideways at 600 ms, inside the 1 s a swipe may take
    rig.panel.wait_for_log(r"TilesPage: Holding scene 105", since=log, timeout=30)
    rig.panel.wait_for_log(r"TilesPage: Scene 105 not saved", since=log, timeout=30)
    time.sleep(6)
    assert rig.manager.save_scenes(since=mark) == []
    assert not rig.nextion.terminal.faults


def test_a_layout_that_moves_the_tiles_during_a_save_hold_cancels_the_save(awake):
    """The hold is on the tile the user touched: if the slots are redrawn with other tiles under the finger, the
    save is cancelled and nothing is sent (not even for the scene that is now in the slot)."""
    import threading
    rig = awake
    go_to_tile_page(rig, 2)
    mark, log = rig.manager.command_mark(), rig.panel.mark()
    holder = threading.Thread(target=lambda: rig.nextion.tap_screen(*tile_xy(2), hold=7))
    holder.start()
    try:
        rig.panel.wait_for_log(r"TilesPage: Holding scene 105", since=log, timeout=30)
        tiles = rig.manager.rooms[1].tiles
        tiles[12], tiles[14] = tiles[14], tiles[12]  # Night leaves its slot
        rig.manager.publish_layout(1)
        rig.panel.wait_for_log(r"TilesPage: Scene 105 not saved", since=log, timeout=30)
    finally:
        holder.join()
    time.sleep(2)
    assert rig.manager.save_scenes(since=mark) == []
    assert not rig.nextion.terminal.faults


def test_holding_a_scene_that_cannot_be_saved_does_nothing(awake):
    rig = awake
    go_to_tile_page(rig, 2)
    mark, log = rig.manager.command_mark(), rig.panel.mark()
    rig.nextion.tap_screen(*tile_xy(1), hold=5)  # Movie (scene 104)
    time.sleep(2)
    assert rig.manager.save_scenes(since=mark) == []
    assert rig.manager.tile_taps(since=mark) == []
    assert not rig.panel.log_lines(r"TilesPage: (Saving|Holding) scene", since=log)


def test_a_scene_chip_sends_the_scene_tap(rig):
    # A room of lights and scenes: with media, covers and a thermostat the rows leave no room for the chips.
    room = rig.manager.rooms[1]
    room.tiles = [t for t in room.tiles if t.kind in (TileKind.LIGHT, TileKind.SCENE)]
    rig.boot()
    mark = rig.panel.mark()
    rig.nextion.wake()
    rig.panel.wait_for_log(HOME, since=mark, timeout=60)
    settle(rig.nextion)
    rig.nextion.screenshot("chips")
    cmd_mark = rig.manager.command_mark()
    rig.nextion.tap_screen(*US_FIRST_CHIP)
    tap = rig.manager.wait_for_tile_tap(since=cmd_mark)
    assert (tap.kind, tap.id) == (TileKind.SCENE, 101)


def test_the_header_arrow_goes_to_the_next_rooms_first_page(awake):
    rig = awake
    go_to_tile_page(rig, 1)
    mark = rig.panel.mark()
    rig.nextion.tap_screen(*US_HEADER_NEXT)
    rig.panel.wait_for_log(r"RoomManager: Holding room topic nspanel/mqttmanager_10\.0\.2\.2/room/2/state", since=mark, timeout=30)
    rig.panel.wait_for_log(HOME, since=mark, timeout=30)
    settle(rig.nextion)
    rig.broker.wait_for_subscription(rig.panel.client_id, rig.manager.base + "/room/2/layout")
    # The tiles of the room left are released (they linger) and the new room's held.
    rig.broker.wait_for_subscription(rig.panel.client_id, rig.manager.base + "/entities/lights/201/state")
    from shared_behaviour import selected_room
    assert selected_room(rig) == 2


def test_a_room_with_no_lights_and_no_scenes_opens_on_its_tiles(rig):
    rig.manager.rooms[3] = Room(3, "Utility", num_ceiling_lights=0, num_table_lights=0,
                                tiles=[switch_tile(301, "Pump"), button_tile(301, "Gate")])
    rig.manager.config = rig.manager.default_config()
    rig.manager.config.default_room = 3
    rig.manager.config.is_us_panel = True
    rig.boot()
    mark = rig.panel.mark()
    rig.nextion.wake()
    rig.panel.wait_for_log(TILE_PAGE % 0, since=mark, timeout=60)
    settle(rig.nextion)
    rig.nextion.screenshot("tiles-only")
    assert not rig.panel.log_lines(HOME, since=mark)
    cmd_mark = rig.manager.command_mark()
    rig.nextion.tap_screen(*tile_xy(1))
    assert rig.manager.wait_for_tile_tap(since=cmd_mark).kind == TileKind.BUTTON


def test_a_tile_state_change_redraws_that_tile_only(awake):
    rig = awake
    go_to_tile_page(rig, 0)
    first, second = tile_box(0), tile_box(1)
    before_first, before_second = region(rig.nextion, first), region(rig.nextion, second)
    rig.manager.set_tile_state(1, TileKind.LIGHT, 101, state=True, brightness=70)
    rig.nextion.wait_for(lambda n: (region(n, first) != before_first).any(), timeout=30, what="the Desk lamp tile redrawn")
    settle(rig.nextion)
    rig.nextion.screenshot("desk-lamp-on")
    assert (region(rig.nextion, second) == before_second).all()


def test_without_a_layout_the_overview_stands_alone_until_one_arrives(rig):
    rig.manager.rooms[1].tiles = None
    rig.boot()
    mark = rig.panel.mark()
    rig.nextion.wake()
    rig.panel.wait_for_log(HOME, since=mark, timeout=60)
    settle(rig.nextion)
    rig.nextion.screenshot("no-layout")
    turn(rig, 1)
    assert shown_pages(rig, mark) == ["overview"]
    rig.panel.check_alive()

    from nspm_qemu.fake_manager import office_tiles
    rig.manager.rooms[1].tiles = office_tiles()
    rig.manager.publish_layout(1)
    time.sleep(3)
    turn(rig, 1)
    assert shown_pages(rig, mark)[-1] == 0
    assert not rig.nextion.terminal.faults


def test_a_layout_that_shrinks_under_the_page_clamps_the_page_index(awake):
    rig = awake
    go_to_tile_page(rig, 2)  # the third and last page at density 6
    log = rig.panel.mark()
    rig.manager.rooms[1].tile_density = 8  # two pages now
    rig.manager.publish_layout(1)
    rig.panel.wait_for_log(TILE_PAGE % 1, since=log, timeout=30)
    # A change that keeps the page valid leaves it where it is.
    log = rig.panel.mark()
    rig.manager.rooms[1].tiles[0].name = "Desk"
    rig.manager.publish_layout(1)
    time.sleep(3)
    assert shown_pages(rig, log) == []
    assert not rig.nextion.terminal.faults


def test_waking_from_the_screensaver_returns_to_the_first_page(awake):
    rig = awake
    go_to_tile_page(rig, 1)
    log = rig.panel.mark()
    rig.broker.publish("nspanel/%s/screen_cmd" % rig.mac, "0")
    rig.panel.wait_for_log(r"ScreensaverPage: Showing screensaver page", since=log, timeout=30)
    log = rig.panel.mark()
    rig.broker.publish("nspanel/%s/screen_cmd" % rig.mac, "1")
    rig.panel.wait_for_log(HOME, since=log, timeout=30)


# ---- races between the touch task, the GUI task and the manager's events ----

def test_two_quick_flicks_turn_two_pages(awake):
    # The panel takes the commands one after the other, so the second finger goes down the moment the first is up,
    # while the GUI task is still drawing the first swipe's page: each swipe keeps its own press.
    rig = awake
    settle(rig.nextion)
    mark, log = rig.manager.command_mark(), rig.panel.mark()
    swipe(rig, *LEFT, hold_ms=100)
    swipe(rig, *LEFT, hold_ms=100)
    rig.panel.wait_for_log(TILE_PAGE % 1, since=log, timeout=90)
    settle(rig.nextion)
    assert shown_pages(rig, log) == [0, 1]
    assert rig.manager.tile_taps(since=mark) == []
    assert not rig.nextion.terminal.faults


def test_a_slider_drag_straight_after_a_tap_moves_the_slider_not_the_page(awake):
    rig = awake
    settle(rig.nextion)
    log, mark = rig.panel.mark(), rig.manager.command_mark()
    x0 = (US_MASTER_X0 + US_MASTER_X1) // 2 - 50
    stall_gui(rig, 2500)  # The tap and the drag are both over before the GUI task has seen either
    swipe(rig, *US_HOME_GAP, *US_HOME_GAP, hold_ms=20)  # A tap on nothing
    swipe(rig, x0, US_MASTER_Y, x0 + 100, US_MASTER_Y)  # then the drag
    cmd = rig.manager.wait_for_command(lambda c: c.WhichOneof("CommandData") == "first_page_turn_on", since=mark, timeout=30)
    assert cmd.first_page_turn_on.brightness_slider_value > 50
    time.sleep(3)
    assert shown_pages(rig, log) == []


def test_a_tap_straight_after_a_swipe_goes_to_the_tile_that_was_drawn_or_nowhere(awake):
    # Slot 3 is the Office Sonos (media 101) on the first tile page and the Doorbell (button 101) on the second. The GUI
    # task is parked, so the swipe's page is not drawn when the finger taps the slot: the finger was on the first
    # page's tile. The tap may be dropped (the page changed under it); it must never act on the second page's tile.
    rig = awake
    go_to_tile_page(rig, 0)
    mark, log = rig.manager.command_mark(), rig.panel.mark()
    # Starting at the swipe's press, the stall must outlast the 100 ms swipe and reach the tap's press, and end
    # within 500 ms of the swipe's release (how long a swipe waits for the GUI task to see its press).
    stall_gui(rig, 400)
    swipe(rig, 270, 115, 50, 115, hold_ms=100)
    swipe(rig, *tile_xy(3), *tile_xy(3), hold_ms=20)
    rig.panel.wait_for_log(TILE_PAGE % 1, since=log, timeout=60)
    time.sleep(5)
    taps = rig.manager.tile_taps(since=mark)
    assert [(t.kind, t.id) for t in taps if (t.kind, t.id) == (TileKind.BUTTON, 101)] == []
    assert len(taps) <= 1
    assert all((t.kind, t.id) == (TileKind.MEDIA_PLAYER, 101) for t in taps)
    assert not rig.nextion.terminal.faults


def test_tile_updates_racing_renders_end_on_the_latest_state(awake):
    # Light state and room status in the same burst: each status makes a full render of the page, each tile state a
    # single-tile redraw. Whatever order the GUI task gets them in, the tile ends on the last state sent.
    rig = awake
    go_to_tile_page(rig, 0)
    box = tile_box(0)
    rig.manager.set_tile_state(1, TileKind.LIGHT, 101, state=True, brightness=70)
    time.sleep(3)
    settle(rig.nextion)
    wanted = region(rig.nextion, box).copy()
    rig.manager.set_tile_state(1, TileKind.LIGHT, 101, state=False, brightness=0)
    time.sleep(3)
    settle(rig.nextion)
    assert (region(rig.nextion, box) != wanted).any()

    room = rig.manager.rooms[1]
    for n in range(12):
        room.num_ceiling_lights_on = n % 2  # Another status each time: a render
        rig.manager.publish_room(1)
        rig.manager.set_tile_state(1, TileKind.LIGHT, 101, state=(n % 2 == 0), brightness=(70 if n % 2 == 0 else 0))
    room.num_ceiling_lights_on = 0
    rig.manager.publish_room(1)
    rig.manager.set_tile_state(1, TileKind.LIGHT, 101, state=True, brightness=70)  # The last word
    time.sleep(5)
    settle(rig.nextion)
    assert (region(rig.nextion, box) == wanted).all()
    assert not rig.nextion.terminal.faults


# ---- physical buttons -------------------------------------------------------------------------------------------

BUTTON_OPENS = r"ButtonManager: Button 2 opens the entity page for (\S+)"


def configure_button2(rig, topic):
    config = pb.NSPanelConfig()
    config.CopyFrom(rig.manager.config)
    config.button2_mode = pb.NSPanelConfig.OPEN_ENTITY_PAGE
    config.button2_entity_page_topic = topic
    rig.manager.publish_config(config)
    time.sleep(3)


def media_topic(rig):
    return rig.manager.rooms[1].tiles[next(i for i, t in enumerate(rig.manager.rooms[1].tiles) if t.kind == TileKind.MEDIA_PLAYER)].topic(rig.manager.base)


def press_button(rig, button):
    rig.broker.publish("nspanel/%s/command" % rig.mac, json.dumps({"command": "button_press", "button": button}))


def assert_button_opens_the_media_page(rig, player=r"101 'Office Sonos'"):
    log = rig.panel.mark()
    press_button(rig, 2)
    rig.panel.wait_for_log(BUTTON_OPENS, since=log, timeout=30)
    rig.panel.wait_for_log(r"MediaPlayerPage: Media player " + player, since=log, timeout=30)


@pytest.mark.parametrize("start", ["overview", "tiles"])
def test_button_2_opens_its_entity_page_from_the_room_pages(awake, start):
    rig = awake
    configure_button2(rig, media_topic(rig))
    if start == "tiles":
        go_to_tile_page(rig, 0)
    settle(rig.nextion)
    assert_button_opens_the_media_page(rig)


def test_button_2_opens_its_entity_page_from_the_screensaver(booted):
    rig = booted
    configure_button2(rig, media_topic(rig))
    rig.panel.wait_for_log(SCREENSAVER, timeout=60)
    assert_button_opens_the_media_page(rig)


def test_button_2_opens_the_page_of_a_player_that_is_not_in_the_room(awake):
    rig = awake
    other = media_tile(31, "Oliver Sonos", "PAUSED")
    rig.manager.publish_tile(1, other)
    configure_button2(rig, other.topic(rig.manager.base))
    settle(rig.nextion)
    assert_button_opens_the_media_page(rig, r"31 'Oliver Sonos'")

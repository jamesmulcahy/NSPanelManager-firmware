"""The to-do page (TODO_CONTRACT.md section 5, F2): a to-do tile on a room's tile page opens the list; a tap on a row
sends todo_item_command; the manager's next state redraws the rows.

The Utility room has a to-do list and nothing else, so it opens on its tile page. TodoPage logs each draw
("TodoPage: Drawing 'name' (N left) page P/Q: [ ] open; [x] done; [x]* pending" - a * marks a row waiting for the
manager's state), which the tests read; the taps are the US layout's (see shared_behaviour.py).
"""

import re
import time

import pytest

from nspm_qemu.fake_manager import Room, TileKind, todo_tile
from nspm_qemu.proto import nspanel as pb
from shared_behaviour import TILE_PAGE, lvgl_only, lvgl_us_only, settle, tile_xy  # noqa: F401

pytestmark = [lvgl_only, lvgl_us_only]

ROUTINE = 301
BACK = (30, 30)
# The row on a US page: 5 rows of about 67 px under the header, 6 px apart (TodoView).
ROW_X = 160
ROW_Y = [94, 167, 240, 314, 387]
NEXT_PAGE = (285, 450)

ITEMS = [("u1", "Brush teeth", False), ("u2", "Get dressed", False), ("u3", "Pack bag", False), ("u4", "Make bed", True)]


def draw(rig, pattern, since, timeout=30):
    return rig.panel.wait_for_log(r"TodoPage: Drawing " + pattern, since=since, timeout=timeout)


def boot_into_utility(rig, items=ITEMS):
    rig.manager.rooms[3] = Room(3, "Utility", num_ceiling_lights=0, num_table_lights=0, tiles=[todo_tile(ROUTINE, "Routine", items)])
    rig.manager.config = rig.manager.default_config()
    rig.manager.config.default_room = 3
    rig.manager.config.is_us_panel = True
    rig.boot()
    mark = rig.panel.mark()
    rig.nextion.wake()
    rig.panel.wait_for_log(TILE_PAGE % 0, since=mark, timeout=60)
    settle(rig.nextion)
    return rig


def open_list(rig):
    mark, cmd = rig.panel.mark(), rig.manager.command_mark()
    rig.nextion.tap_screen(*tile_xy(0))
    draw(rig, r"'Routine' \(3 left\) page 1/1", mark)
    settle(rig.nextion)
    assert rig.manager.tile_taps(since=cmd) == []  # Opening a list sends nothing


def todo_command(rig, since):
    return rig.manager.wait_for_command(lambda c: c.WhichOneof("CommandData") == "todo_item_command", since=since, timeout=30).todo_item_command


def test_the_tile_counts_what_is_left_and_a_tap_opens_the_list(rig):
    boot_into_utility(rig)
    mark = rig.panel.mark()
    rig.panel.wait_for_log(r"TilesPage: To-do tile 'Routine': '3 left'", timeout=30)
    rig.nextion.screenshot("todo-tile")
    open_list(rig)
    line = rig.panel.log_lines(r"TodoPage: Drawing", since=mark)[-1]
    # Open items first, then the completed one.
    assert line.endswith("[ ] Brush teeth; [ ] Get dressed; [ ] Pack bag; [x] Make bed"), line
    rig.nextion.screenshot("todo-page")
    assert not rig.nextion.terminal.faults


def test_a_row_tap_sends_the_item_command_and_the_next_state_redraws(rig):
    boot_into_utility(rig)
    open_list(rig)

    # Tick the second item: the row shows ticked and pending at once.
    cmd, log = rig.manager.command_mark(), rig.panel.mark()
    rig.nextion.tap_screen(ROW_X, ROW_Y[1])
    item = todo_command(rig, cmd)
    assert (item.todo_id, item.uid, item.completed) == (ROUTINE, "u2", True)
    draw(rig, r".*\[x\]\* Get dressed", log)

    # The manager's state has it ticked: it moves below the open items and is no longer pending.
    log = rig.panel.mark()
    rig.manager.set_tile_state(3, TileKind.TODO, ROUTINE, items=[
        {"uid": "u1", "summary": "Brush teeth", "completed": False}, {"uid": "u2", "summary": "Get dressed", "completed": True},
        {"uid": "u3", "summary": "Pack bag", "completed": False}, {"uid": "u4", "summary": "Make bed", "completed": True}])
    line = draw(rig, r"'Routine' \(2 left\) page 1/1: \[ \] Brush teeth; \[ \] Pack bag; \[x\] Get dressed; \[x\] Make bed$", log)
    assert "*" not in line

    # A completed row (now the third) reopens.
    cmd = rig.manager.command_mark()
    rig.nextion.tap_screen(ROW_X, ROW_Y[2])
    item = todo_command(rig, cmd)
    assert (item.todo_id, item.uid, item.completed) == (ROUTINE, "u2", False)
    assert not rig.nextion.terminal.faults


def test_a_tick_the_manager_never_confirms_reverts_after_five_seconds(rig):
    boot_into_utility(rig)
    open_list(rig)
    cmd, log = rig.manager.command_mark(), rig.panel.mark()
    rig.nextion.tap_screen(ROW_X, ROW_Y[0])
    assert todo_command(rig, cmd).uid == "u1"
    draw(rig, r".*\[x\]\* Brush teeth", log)
    line = draw(rig, r"'Routine' \(3 left\) page 1/1: \[ \] Brush teeth; ", log, timeout=15)
    assert "*" not in line


def test_back_returns_to_the_tile_page(rig):
    boot_into_utility(rig)
    open_list(rig)
    log = rig.panel.mark()
    rig.nextion.tap_screen(*BACK)
    rig.panel.wait_for_log(TILE_PAGE % 0, since=log, timeout=30)
    settle(rig.nextion)
    cmd = rig.manager.command_mark()
    assert rig.manager.tile_taps(since=cmd) == []


def test_a_long_list_is_paged_and_the_page_is_kept_on_updates(rig):
    items = [("u%d" % n, "Task %d" % n, False) for n in range(1, 8)]
    boot_into_utility(rig, items)
    mark = rig.panel.mark()
    rig.nextion.tap_screen(*tile_xy(0))
    draw(rig, r"'Routine' \(7 left\) page 1/2: .*Task 5$", mark)
    settle(rig.nextion)
    rig.nextion.screenshot("todo-paged")

    log = rig.panel.mark()
    rig.nextion.tap_screen(*NEXT_PAGE)
    draw(rig, r"'Routine' \(7 left\) page 2/2: \[ \] Task 6; \[ \] Task 7$", log)

    # An update (Task 7 ticked elsewhere) leaves the list on its second page.
    log = rig.panel.mark()
    rig.manager.set_tile_state(3, TileKind.TODO, ROUTINE, items=[{"uid": u, "summary": s, "completed": u == "u7"} for u, s, _ in items])
    draw(rig, r"'Routine' \(6 left\) page 2/2: \[ \] Task 6; \[x\] Task 7$", log)

    # A row on page 2 is the right item.
    cmd = rig.manager.command_mark()
    rig.nextion.tap_screen(ROW_X, ROW_Y[0])
    assert todo_command(rig, cmd).uid == "u6"

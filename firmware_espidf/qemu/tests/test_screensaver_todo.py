"""The screensaver's to-do card (one card per to-do list of the home room), on the LVGL UI.

The manager's config names the lists' state topics (screensaver_todo_topics, at most three, in room order);
the panel holds them for as long as a to-do card is configured and decodes each NSPanelEntityState as it
arrives. A list's card is in the rotation only while the list is available and has open items
("Screensaver card: todo_1 (4 s)", by the list's place in the config); a list filling or emptying changes the
rotation and never rebuilds the page ("Screensaver page built" is logged on a build). The pixels of a card
are checked on the host (test/host/lvgl_sim): here the name and count are read from the log line that
announces a list ("To-do card 'Oliver's Routine': eligible (3 open)"), and the screen is captured with the
card shown.

Needs the LVGL UI (NSPM_QEMU_TERMINAL=us|eu-on-us; us is the default), and a schema that has the to-do card:
qemu/protobuf.ref pins a fork commit that has it; NSPM_PROTO_DIR points at another checkout.
"""

import time

import numpy as np
import pytest

from nspm_qemu.fake_nextion import TERMINAL
from nspm_qemu.fake_manager import todo_tile
from nspm_qemu.proto import nspanel as pb

from test_lvgl_terminal import settle
from test_screensaver_cards import configure, turns, wait_for_turns

pytestmark = [
    pytest.mark.skipif(TERMINAL is None, reason="needs the LVGL UI: NSPM_QEMU_TERMINAL=us|eu-on-us (the default)"),
    pytest.mark.skipif(not hasattr(pb.NSPanelConfig, "SCREENSAVER_CARD_TODO"),
                       reason="the schema has no SCREENSAVER_CARD_TODO (see protobuf.ref, NSPM_PROTO_DIR)"),
]

CARD_SECONDS = 4
OLIVER, ALEX = 301, 302
OPEN = [("u1", "Brush teeth", False), ("u2", "Get dressed", False), ("u3", "Shoes & bag", False)]
DONE = [("u1", "Brush teeth", True), ("u2", "Get dressed", True)]
BUILT = r"ScreensaverPage: Screensaver page built"


def topic(rig, list_id):
    return "%s/entities/todos/%d/state" % (rig.manager.base, list_id)


def publish_list(rig, list_id, name, items, **fields):
    state = todo_tile(list_id, name)
    state.state["items"] = [i if isinstance(i, dict) else dict(uid=i[0], summary=i[1], completed=i[2]) for i in items]
    state.state.update(fields)
    rig.broker.publish(topic(rig, list_id), state.entity_state().SerializeToString(), retain=True)


def configure_card(rig, mode=None, lists=(OLIVER, ALEX), **kwargs):
    configure(rig, mode=mode if mode is not None else pb.NSPanelConfig.WEATHER_WITH_BACKGROUND,
              cards=((pb.NSPanelConfig.SCREENSAVER_CARD_TODO, CARD_SECONDS),), **kwargs)
    rig.manager.config.screensaver_todo_topics.extend(topic(rig, list_id) for list_id in lists)


def todo_turns(rig, since):
    return [t for t in turns(rig, since) if t[0].startswith("todo_")]


def wait_for_todo(rig, name, since, count=1, timeout=120):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        seen = [t for t in todo_turns(rig, since) if t[0] == name]
        if len(seen) >= count:
            return seen
        rig.panel.check_alive()
        time.sleep(0.5)
    raise TimeoutError("%s did not turn %d time(s) in %d s: %r" % (name, count, timeout, turns(rig, since)))


def test_the_rotation_follows_the_lists_with_open_items(rig):
    configure_card(rig)
    now = int(time.time())
    items = [dict(uid=u, summary=s, completed=c) for u, s, c in OPEN]
    items[1].update(due=now + 12 * 60)
    items[2].update(due=now + 3 * 3600)
    publish_list(rig, OLIVER, "Oliver's Routine", items)
    publish_list(rig, ALEX, "Alex's Routine", DONE)  # nothing left to do: no turn
    rig.boot()
    rig.panel.wait_for_log(r"To-do card 'Oliver's Routine': eligible \(3 open\)", timeout=60)

    # 1. Only the first list is in the rotation, and the screen shows it.
    seen = wait_for_turns(rig, 4, since=0)
    assert "todo_2" not in {card for card, _ in seen}, seen
    assert ("todo_1", CARD_SECONDS) in seen, seen
    wait_for_todo(rig, "todo_1", since=0)
    mark = rig.panel.mark()
    wait_for_todo(rig, "todo_1", since=mark)
    settle(rig.nextion)
    card_pixels = rig.nextion.terminal_snapshot().copy()
    rig.nextion.screenshot("todo-card-oliver")
    wait_for_todo(rig, "weather", since=mark)
    settle(rig.nextion)
    weather_pixels = rig.nextion.terminal_snapshot().copy()
    assert not np.array_equal(card_pixels, weather_pixels), "the to-do card looks like the weather card"
    assert len(np.unique(card_pixels.reshape(-1, card_pixels.shape[-1]), axis=0)) > 8, "the to-do card is blank"

    # 2. Alex's list gets open items: it joins the rotation, after Oliver's.
    mark = rig.panel.mark()
    built = len(rig.panel.log_lines(BUILT))
    publish_list(rig, ALEX, "Alex's Routine", [("a1", "Make bed", False)] + DONE)
    rig.panel.wait_for_log(r"To-do card 'Alex's Routine': eligible \(1 open\)", timeout=60, since=mark)
    seen = wait_for_todo(rig, "todo_2", since=mark)
    assert seen[0] == ("todo_2", CARD_SECONDS), seen
    wait_for_todo(rig, "todo_1", since=mark)

    # 3. Oliver's list is all done: its card leaves, and the page is not built again.
    mark = rig.panel.mark()
    publish_list(rig, OLIVER, "Oliver's Routine", [(u, s, True) for u, s, _ in OPEN])
    rig.panel.wait_for_log(r"To-do card 1: not eligible", timeout=60, since=mark)
    time.sleep(2 * CARD_SECONDS)  # a turn under way
    mark = rig.panel.mark()
    wait_for_todo(rig, "todo_2", since=mark, count=2)
    assert [t for t in todo_turns(rig, mark) if t[0] == "todo_1"] == [], "a finished list's card was shown"
    assert len(rig.panel.log_lines(BUILT)) == built, "the page was built again when a list changed"
    assert not rig.nextion.terminal.faults
    rig.panel.check_alive()


def test_a_config_without_to_do_topics_has_no_to_do_card(rig):
    configure_card(rig)
    publish_list(rig, OLIVER, "Oliver's Routine", OPEN)
    publish_list(rig, ALEX, "Alex's Routine", OPEN)
    rig.boot()
    wait_for_todo(rig, "todo_2", since=0)
    assert topic(rig, OLIVER) in rig.broker.subscriptions(rig.panel.client_id)

    # The room has no lists any more (or the card was removed): the manager sends the card without topics.
    mark = rig.panel.mark()
    del rig.manager.config.screensaver_todo_topics[:]
    rig.manager.publish_config()
    time.sleep(2 * (3 + CARD_SECONDS) + 2)  # a turn under way
    mark = rig.panel.mark()
    time.sleep(3 * (3 + CARD_SECONDS))  # with no other card the weather alone does not rotate: no turns at all
    assert todo_turns(rig, mark) == [], todo_turns(rig, mark)
    deadline = time.monotonic() + 30
    while topic(rig, OLIVER) in rig.broker.subscriptions(rig.panel.client_id) and time.monotonic() < deadline:
        time.sleep(0.5)
    assert topic(rig, OLIVER) not in rig.broker.subscriptions(rig.panel.client_id), "the lists are still held"
    assert not rig.nextion.terminal.faults
    rig.panel.check_alive()


def test_datetime_mode_with_only_the_card_shows_the_clock_until_a_list_has_open_items(rig):
    configure_card(rig, mode=pb.NSPanelConfig.DATETIME_WITH_BACKGROUND)
    publish_list(rig, OLIVER, "Oliver's Routine", DONE)
    publish_list(rig, ALEX, "Alex's Routine", DONE, available=False)
    rig.boot()
    time.sleep(8)
    assert turns(rig, 0) == [], "nothing is open: the centred clock, no rotation"

    mark = rig.panel.mark()
    publish_list(rig, ALEX, "Alex's Routine", OPEN)
    rig.panel.wait_for_log(r"To-do card 'Alex's Routine': eligible \(3 open\)", timeout=60, since=mark)
    wait_for_todo(rig, "todo_2", since=mark)
    rig.panel.wait_for_log(BUILT, timeout=30, since=mark)  # the clock moved up under the card: a new page

    mark = rig.panel.mark()
    publish_list(rig, ALEX, "Alex's Routine", DONE)
    rig.panel.wait_for_log(r"To-do card 2: not eligible", timeout=60, since=mark)
    settle(rig.nextion)
    assert not rig.nextion.terminal.faults
    rig.panel.check_alive()

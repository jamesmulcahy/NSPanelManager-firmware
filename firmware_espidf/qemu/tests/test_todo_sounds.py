"""The to-do lists' sounds (TODO_SOUNDS_PLAN.md section 4.5): TodoSounds follows the state topic of each list in the
config's todo_sound_topics, plays a list's "added" sound when items appear and its reminder after a quiet time, one
sound at a time, and holds the list's screensaver card while it does. QEMU has no speaker: what plays is read from
the "TodoSound:" log lines (BuzzerManager's own log shows the sequence).

Needs the LVGL UI (NSPM_QEMU_TERMINAL=us|eu-on-us; us is the default), and a schema that has todo_sound_topics:
qemu/protobuf.ref pins a fork commit that has it; NSPM_PROTO_DIR points at another checkout.
"""

import re
import time

import pytest

from nspm_qemu.fake_nextion import TERMINAL
from nspm_qemu.proto import nspanel as pb

from test_screensaver_todo import ALEX, OLIVER, OPEN, configure_card, publish_list, topic

pytestmark = [
    pytest.mark.skipif(TERMINAL is None, reason="needs the LVGL UI: NSPM_QEMU_TERMINAL=us|eu-on-us (the default)"),
    pytest.mark.skipif(not hasattr(pb.NSPanelConfig(), "todo_sound_topics"),
                       reason="the schema has no todo_sound_topics (see protobuf.ref, NSPM_PROTO_DIR)"),
]

ADDED_TUNE = "add:d=16,o=6,b=200:c,e,g"
REMINDER_TUNE = "rem:d=16,o=6,b=200:g,e,c"
PIN_SECONDS = 7
NAMES = {OLIVER: "Oliver's Routine", ALEX: "Alex's Routine"}
MORE = OPEN + [("u4", "Pack lunch", False)]


def sounds(interval=600, silent=False, **fields):
    """The sound settings a list's state carries."""
    if silent:
        return dict(added_sound="", reminder_sound="", reminder_interval_seconds=interval, pin_seconds=PIN_SECONDS)
    return dict(added_sound=ADDED_TUNE, reminder_sound=REMINDER_TUNE, reminder_interval_seconds=interval, pin_seconds=PIN_SECONDS, **fields)


def publish(rig, list_id, items=OPEN, **kwargs):
    publish_list(rig, list_id, NAMES[list_id], items, **sounds(**kwargs))


def boot_following(rig, interval=600, silent=(), muted=False):
    """Boot with both lists retained (three open items each) and wait until the panel follows them."""
    configure_card(rig)
    rig.manager.config.todo_sound_topics.extend(topic(rig, list_id) for list_id in (OLIVER, ALEX))
    rig.manager.config.buzzer_muted = muted
    for list_id in (OLIVER, ALEX):
        publish(rig, list_id, interval=interval, silent=list_id in silent)
    rig.boot()
    for list_id in (OLIVER, ALEX):
        rig.panel.wait_for_log(r"To-do card '%s': eligible \(3 open\)" % re.escape(NAMES[list_id]), timeout=60)
        rig.broker.wait_for_subscription(rig.panel.client_id, topic(rig, list_id))
    time.sleep(1.5)  # The retained states have been delivered to the sounds too: they are the baseline


def log(name):
    return r"TodoSound: %s" % name


def quoted(list_id):
    return re.escape("'%s'" % NAMES[list_id])


def wait_for_held_turn(rig, card, since):
    """The turn that holds the card. Its ordinary turn may have come up just before, so any turn of it will not do."""
    rig.panel.wait_for_log(r"Screensaver card: %s \(%d s\)" % (card, PIN_SECONDS), timeout=60, since=since)


def guest_ms(match):
    return int(re.search(r"\((\d+)\) ", match.string).group(1))


def test_the_lists_at_boot_are_a_baseline_and_make_no_sound(rig):
    boot_following(rig)
    time.sleep(5)
    assert rig.panel.log_lines(log(r"(added|reminder|playing)")) == []
    assert rig.panel.log_lines(log(r"Following the to-do list")) != []
    rig.panel.check_alive()


def test_a_new_item_plays_the_added_sound_after_it_settles(rig):
    boot_following(rig)
    mark = rig.panel.mark()
    publish(rig, OLIVER, MORE)
    added = rig.panel.wait_for_log(log(r"added %s \(\+1\)" % quoted(OLIVER)), timeout=30, since=mark)
    playing = rig.panel.wait_for_log(log(r"playing %s \(added\)" % quoted(OLIVER)), timeout=30, since=mark)
    assert guest_ms(playing) >= guest_ms(added)
    assert not rig.panel.log_lines(log(r"(muted|bad RTTTL)"), since=mark)
    assert not rig.panel.log_lines(log(r"added %s" % quoted(ALEX)), since=mark)
    rig.panel.check_alive()


def test_two_lists_added_together_play_one_after_the_other_three_seconds_apart(rig):
    boot_following(rig)
    mark = rig.panel.mark()
    publish(rig, OLIVER, MORE)
    publish(rig, ALEX, MORE)
    rig.panel.wait_for_log(log(r"playing .* \(added\)"), timeout=30, since=mark)
    deadline = time.monotonic() + 30
    while len(rig.panel.log_lines(log(r"playing .* \(added\)"), since=mark)) < 2 and time.monotonic() < deadline:
        rig.panel.check_alive()
        time.sleep(0.5)
    lines = rig.panel.log_lines(log(r"playing .* \(added\)"), since=mark)
    assert len(lines) == 2, lines
    first, second = (guest_ms(re.search("playing", line)) for line in lines)
    assert second - first >= 3000, lines
    assert {"'%s'" % NAMES[OLIVER], "'%s'" % NAMES[ALEX]} == {re.search(r"playing ('.*') \(added\)", line).group(1) for line in lines}, lines
    rig.panel.check_alive()


def test_a_quiet_list_reminds_and_progress_restarts_the_wait(rig):
    boot_following(rig, interval=6, silent=(ALEX,))
    first = rig.panel.wait_for_log(log(r"reminder %s" % quoted(OLIVER)), timeout=60)
    rig.panel.wait_for_log(log(r"playing %s \(reminder\)" % quoted(OLIVER)), timeout=30)
    time.sleep(3.5)  # Part-way into the next wait: a tick (an item done) starts it again
    mark = rig.panel.mark()
    publish(rig, OLIVER, [(u, s, u == "u1") for u, s, _ in OPEN], interval=6)
    second = rig.panel.wait_for_log(log(r"reminder %s" % quoted(OLIVER)), timeout=60, since=mark)
    assert guest_ms(second) - guest_ms(first) >= 8000, (first.string, second.string)
    assert not rig.panel.log_lines(log(r"(added|reminder) %s" % quoted(ALEX)))  # No sounds set: never a noise
    rig.panel.check_alive()


def test_a_sound_holds_the_lists_card_on_the_screensaver(rig):
    boot_following(rig)
    mark = rig.panel.mark()
    publish(rig, OLIVER, MORE)
    rig.panel.wait_for_log(log(r"playing %s \(added\)" % quoted(OLIVER)), timeout=30, since=mark)
    rig.panel.wait_for_log(r"ScreensaverPage: holding to-do card %s for %d s" % (quoted(OLIVER), PIN_SECONDS), timeout=30, since=mark)
    wait_for_held_turn(rig, "todo_1", since=mark)
    assert not rig.nextion.terminal.faults
    rig.panel.check_alive()


def test_a_muted_panel_makes_no_sound_and_still_holds_the_card(rig):
    boot_following(rig, muted=True)
    mark = rig.panel.mark()
    publish(rig, OLIVER, MORE)
    rig.panel.wait_for_log(log(r"added %s \(\+1\)" % quoted(OLIVER)), timeout=30, since=mark)
    rig.panel.wait_for_log(log(r"muted, not playing %s" % quoted(OLIVER)), timeout=30, since=mark)
    rig.panel.wait_for_log(r"ScreensaverPage: holding to-do card %s for %d s" % (quoted(OLIVER), PIN_SECONDS), timeout=30, since=mark)
    wait_for_held_turn(rig, "todo_1", since=mark)
    assert not rig.panel.log_lines(log(r"playing"), since=mark)
    rig.panel.check_alive()

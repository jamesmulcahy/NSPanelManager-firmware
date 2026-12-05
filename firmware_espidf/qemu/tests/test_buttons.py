"""The two physical buttons: espressif/button's callbacks queue PRESS_DOWN / PRESS_UP events and the `buttons` task
handles them (ButtonManager). The rig has no buttons, so the `button_press` command queues the same two events on the
same queue (QEMU builds only), UP `hold_ms` after DOWN.

Relay changes are rate limited to one per 250 ms by ButtonManager::_set_relay_state(), so these tests space presses
(and FOLLOW's down/up) further apart than that."""
import json
import time

import pytest

from nspm_qemu.broker import HARNESS
from nspm_qemu.proto import nspanel as pb

SPACING = 0.6  # seconds between presses: above the relay's 250 ms limit


def set_modes(rig, mode):
    config = pb.NSPanelConfig()
    config.CopyFrom(rig.manager.config)
    config.button1_mode = mode
    config.button2_mode = mode
    rig.manager.publish_config(config)
    time.sleep(3)


def press(rig, button=1, hold_ms=100, edge=None):
    command = {"command": "button_press", "button": button, "hold_ms": hold_ms}
    if edge:
        command["edge"] = edge
    rig.broker.publish("nspanel/%s/command" % rig.mac, json.dumps(command))


def relay_states(rig, since, settle=3.0):
    """The payloads of every relay1_state the panel published after `since`, once it has been quiet for `settle` s."""
    time.sleep(settle)
    topic = "nspanel/%s/relay1_state" % rig.mac
    return [m.payload for m in rig.broker.messages[since:] if m.topic == topic and m.sender != HARNESS]


def alternates(states):
    return all(a != b for a, b in zip(states, states[1:]))


@pytest.fixture
def panel(booted):
    time.sleep(3)  # the relay's own 250 ms limit after any default-mode change at boot
    return booted


def test_direct_mode_toggles_the_relay_on_release(panel):
    rig = panel
    set_modes(rig, pb.NSPanelConfig.DIRECT)
    mark = rig.broker.mark()
    press(rig)
    states = relay_states(rig, mark)
    assert len(states) == 1, states
    mark = rig.broker.mark()
    press(rig)
    again = relay_states(rig, mark)
    assert len(again) == 1 and again[0] != states[0], (states, again)


def test_follow_mode_toggles_on_down_and_back_on_up(panel):
    rig = panel
    set_modes(rig, pb.NSPanelConfig.FOLLOW)
    mark = rig.broker.mark()
    press(rig, edge="down")
    time.sleep(SPACING)  # held: FOLLOW's relay change has to be 250 ms apart
    press(rig, edge="up")
    states = relay_states(rig, mark)
    assert len(states) == 2 and states[0] != states[1], states


def test_notify_manager_mode_reaches_the_manager(panel):
    rig = panel
    set_modes(rig, pb.NSPanelConfig.NOTIFY_MANAGER)
    mark = rig.manager.command_mark()
    relay_mark = rig.broker.mark()
    for button in (1, 2):
        press(rig, button)
        rig.manager.wait_for_command(lambda c, b=button: c.WhichOneof("CommandData") == "button_pressed" and c.button_pressed.button_id == b,
                                     since=mark, timeout=30)
    assert relay_states(rig, relay_mark, settle=1) == []


def set_timings(rig, mode, min_push_ms, long_press_ms=None):
    config = pb.NSPanelConfig()
    config.CopyFrom(rig.manager.config)
    config.button1_mode = mode
    config.button2_mode = mode
    config.min_button_push_time = min_push_ms
    if long_press_ms is not None:
        config.button_long_press_time = long_press_ms
    rig.manager.publish_config(config)
    time.sleep(3)


def test_direct_mode_ignores_a_press_shorter_than_the_minimum_push_time(panel):
    rig = panel
    set_timings(rig, pb.NSPanelConfig.DIRECT, 200)
    mark = rig.broker.mark()
    press(rig, hold_ms=50)
    assert relay_states(rig, mark) == []
    rig.panel.wait_for_log(r"ButtonManager: Button 1 released after \d+ ms, shorter than the minimum push time of 200 ms", timeout=10)

    time.sleep(SPACING)
    mark = rig.broker.mark()
    press(rig, hold_ms=300)
    assert len(relay_states(rig, mark)) == 1


def test_follow_mode_ignores_the_minimum_push_time(panel):
    rig = panel
    set_timings(rig, pb.NSPanelConfig.FOLLOW, 200)
    mark = rig.broker.mark()
    press(rig, hold_ms=50)  # DOWN, then UP 50 ms later: the relay's 250 ms limit swallows the second change
    states = relay_states(rig, mark)
    assert len(states) >= 1, states
    mark = rig.broker.mark()
    press(rig, edge="down")
    time.sleep(SPACING)
    press(rig, edge="up")
    assert len(relay_states(rig, mark)) == 2


def test_an_up_with_no_down_counts_as_long_enough(panel):
    rig = panel
    set_timings(rig, pb.NSPanelConfig.DIRECT, 200)
    mark = rig.broker.mark()
    press(rig, edge="up")
    assert len(relay_states(rig, mark)) == 1


@pytest.mark.parametrize("presses", [8])
def test_n_rapid_presses_toggle_the_relay_exactly_n_times(panel, presses):
    rig = panel
    set_modes(rig, pb.NSPanelConfig.DIRECT)
    mark = rig.broker.mark()
    for _ in range(presses):
        press(rig, hold_ms=100)
        time.sleep(SPACING)
    states = relay_states(rig, mark)
    assert len(states) == presses and alternates(states), states
    rig.panel.check_alive()

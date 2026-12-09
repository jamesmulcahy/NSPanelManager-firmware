"""The buzzer's mute switch and sound priorities, seen through BuzzerManager's logs (QEMU has no speaker).

The config's buzzer_muted silences every sound, the raw topic (nspanel/<mac>/buzzer_raw_command) included, and a
touch sound (LOW priority) is dropped while a raw sound (HIGH) plays.
"""

import pytest

from nspm_qemu.proto import nspanel as pb
from shared_behaviour import lvgl_only, lvgl_us_only, settle, tap_lights, wake_to_home

SHORT = "short:d=16,o=6,b=200:c,e,g"
LONG = "long:d=1,o=5,b=60:c,e,g,c"  # four whole notes of 4 s: plays for the whole test


def raw_topic(rig) -> str:
    return "nspanel/%s/buzzer_raw_command" % rig.mac


def play_raw(rig, rtttl: str = SHORT) -> int:
    rig.broker.wait_for_subscription(rig.panel.client_id, raw_topic(rig))
    mark = rig.panel.mark()
    rig.broker.publish(raw_topic(rig), rtttl)
    return mark


def set_muted(rig, muted: bool) -> None:
    rig.manager.config.buzzer_muted = muted
    rig.manager.publish_config()


def test_a_raw_sound_plays_while_the_buzzer_is_not_muted(booted):
    mark = play_raw(booted)
    booted.panel.wait_for_log(r"BuzzerManager: Playing \d+ steps from raw buzzer command", since=mark, timeout=30)
    assert not booted.panel.log_lines(r"BuzzerManager: Muted, not playing", since=mark)


def test_a_muted_buzzer_refuses_a_raw_sound(rig):
    rig.manager.config.buzzer_muted = True
    rig.boot()
    rig.panel.wait_for_log(r"BuzzerManager: Buzzer muted\.", timeout=30)
    mark = play_raw(rig)
    rig.panel.wait_for_log(r"BuzzerManager: Muted, not playing", since=mark, timeout=30)
    assert not rig.panel.log_lines(r"BuzzerManager: Playing \d+ steps", since=mark)


def test_the_mute_switch_toggles_with_the_config(booted):
    # Not muted at boot: nothing is logged for a state that did not change.
    assert not booted.panel.log_lines(r"BuzzerManager: Buzzer (un)?muted")

    mark = booted.panel.mark()
    set_muted(booted, True)
    booted.panel.wait_for_log(r"BuzzerManager: Buzzer muted\.", since=mark, timeout=30)
    mark = play_raw(booted)
    booted.panel.wait_for_log(r"BuzzerManager: Muted, not playing", since=mark, timeout=30)

    mark = booted.panel.mark()
    set_muted(booted, False)
    booted.panel.wait_for_log(r"BuzzerManager: Buzzer unmuted\.", since=mark, timeout=30)
    mark = play_raw(booted)
    booted.panel.wait_for_log(r"BuzzerManager: Playing \d+ steps from raw buzzer command", since=mark, timeout=30)


def test_muting_stops_a_playing_sound(booted):
    mark = play_raw(booted, LONG)
    booted.panel.wait_for_log(r"BuzzerManager: Playing \d+ steps from raw buzzer command", since=mark, timeout=30)
    mark = booted.panel.mark()
    set_muted(booted, True)
    booted.panel.wait_for_log(r"BuzzerManager: Buzzer muted\.", since=mark, timeout=30)
    booted.panel.check_alive()


@lvgl_us_only
@lvgl_only
def test_a_touch_sound_is_dropped_while_a_raw_sound_plays(rig):
    sound = rig.manager.config.sounds.add()
    sound.event = pb.NSPanelConfig.TOUCH
    sound.rtttl = SHORT
    rig.boot()
    wake_to_home(rig)
    settle(rig.nextion)

    # Without a raw sound the tap's sound plays.
    mark = rig.panel.mark()
    tap_lights(rig)
    rig.panel.wait_for_log(r"BuzzerManager: Got TOUCH event", since=mark, timeout=30)
    assert not rig.panel.log_lines(r"BuzzerManager: A higher priority sound is playing", since=mark)
    settle(rig.nextion)

    play_raw(rig, LONG)
    rig.panel.wait_for_log(r"BuzzerManager: Playing \d+ steps from raw buzzer command", timeout=30)
    mark = rig.panel.mark()
    tap_lights(rig)
    rig.panel.wait_for_log(r"BuzzerManager: A higher priority sound is playing, dropping", since=mark, timeout=30)
    rig.panel.check_alive()

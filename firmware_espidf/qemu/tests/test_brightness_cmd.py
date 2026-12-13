"""brightness_cmd and brightness_screensaver_cmd with a payload that is not a number (issue #176).

The handler used std::stoi on the raw text; the firmware builds without exceptions, so "unavailable" aborted
the panel (and a retained one would on every boot). Now the payload is parsed without throwing: bad text is
logged and changes nothing, a number is clamped to 0-100. The parser's cases are in test/host/brightness_payload.
"""

import time

import pytest


@pytest.mark.parametrize("command, state", [("brightness_cmd", "brightness_state"),
                                            ("brightness_screensaver_cmd", "brightness_screensaver_state")])
def test_bad_brightness_payload_is_ignored_and_the_next_one_applies(booted, command, state):
    rig = booted
    base = "nspanel/%s/" % rig.mac
    boots = rig.panel.boots
    mark, bmark = rig.panel.mark(), rig.broker.mark()

    for bad in ("unavailable", "99999999999999999999", "50%"):
        rig.broker.publish(base + command, bad)
    rig.panel.wait_until(lambda: len(rig.panel.log_lines(r"Ignoring brightness command with invalid payload", since=mark)) == 3,
                         timeout=30, what="all three bad payloads rejected")
    rig.panel.check_alive()
    assert rig.panel.boots == boots, "a bad brightness payload rebooted the panel"

    # Nothing was applied: no state was published for the bad ones
    time.sleep(1)
    with pytest.raises(TimeoutError):
        rig.broker.wait_for_message(base + state, since=bmark, timeout=1)

    # A decimal as Home Assistant sends it, then an out-of-range number (clamped, not wrapped to 44)
    for payload, applied in (("40.0", b"40"), ("300", b"100")):
        mark = rig.broker.mark()
        rig.broker.publish(base + command, payload)
        assert rig.broker.wait_for_message(base + state, since=mark, timeout=30).payload == applied
    rig.panel.check_alive()
    assert rig.panel.boots == boots

"""The panel keeps the manager's timezone (NSPanelConfig.tz_posix) in config.json and applies it at boot
(lib/PanelClock), so local time is right as soon as SNTP sets the clock, without waiting for the manager."""

import json

from nspm_qemu.ota_update import read_littlefs
from nspm_qemu.proto import nspanel as pb

CET = "CET-1CEST,M3.5.0,M10.5.0/3"
EST = "EST5EDT,M3.2.0,M11.1.0"


def test_timezone_is_saved_and_applied_at_the_next_boot(rig):
    rig.manager.config.tz_posix = CET
    rig.boot()
    rig.panel.wait_for_log(r"PanelClock: Timezone set from manager to '%s'" % CET, timeout=60)
    rig.panel.wait_for_log(r"PanelClock: Saved timezone '%s'" % CET, timeout=120)

    boots, registrations, mark = rig.panel.boots, len(rig.manager.register_requests), rig.panel.mark()
    rig.manager.send_command("reboot")
    rig.panel.wait_for_reboot(boots)
    config = json.loads(read_littlefs(rig)["config.json"])
    assert config["tz_posix"] == CET, config

    # Applied from config.json at boot; the manager's config then carries the same rule, so it neither
    # changes the timezone nor saves it again.
    rig.panel.wait_for_log(r"PanelClock: Timezone set from config\.json to '%s'" % CET, since=mark, timeout=120)
    rig.manager.wait_for_registration(timeout=180, since=registrations)
    rig.panel.wait_for_log(r"Manager is online!", since=mark, timeout=60)
    rig.panel.wait_for_log(r"ScreensaverPage: Showing screensaver", since=mark, timeout=60)
    assert not rig.panel.log_lines(r"PanelClock: Timezone set from manager", since=mark)
    assert not rig.panel.log_lines(r"PanelClock: Saved timezone", since=mark)

    # A new timezone from the manager replaces the saved one.
    config = pb.NSPanelConfig()
    config.CopyFrom(rig.manager.config)
    config.tz_posix = EST
    mark = rig.panel.mark()
    rig.manager.publish_config(config)
    rig.panel.wait_for_log(r"PanelClock: Timezone set from manager to '%s'" % EST, since=mark, timeout=60)
    rig.panel.wait_for_log(r"PanelClock: Saved timezone '%s'" % EST, since=mark, timeout=120)
    rig.panel.check_alive()

"""How the panel loads and saves its own /littlefs/config.json (lib/ConfigManager).

Only a missing file is replaced by the defaults at boot. A file that is there but cannot be used
(empty, bad JSON) is left exactly as it is while the panel serves its setup page, until the user
saves from that page. And a save that would write what the file already holds touches no flash,
so a config delivered again and again is written once.
"""

import json
import socket
import time
import urllib.error
import urllib.parse
import urllib.request

import pytest

from nspm_qemu.fake_nextion import TERMINAL
from nspm_qemu.ota_update import read_littlefs
from nspm_qemu.proto import nspanel as pb

SAVED = r"ConfigManager: Saved \d+ bytes to /littlefs/config\.json"
BOOT_WAIT = 180
UNCHANGED = r"ConfigManager: config\.json unchanged, not written"


def wait_for_setup_page(rig, timeout: float = 120) -> None:
    """The panel's web UI answers, as it does once start_ap() has brought the link up."""
    deadline = time.monotonic() + timeout
    while True:
        rig.panel.check_alive()
        try:
            status, _ = rig.http_get("/", timeout=10)
            assert status == 200
            return
        except OSError:
            if time.monotonic() > deadline:
                raise
            time.sleep(1)


def reboot_from_web_ui(rig) -> None:
    """GET /reboot and wait for the next boot. QEMU is started afresh on every reset, so the flash
    image read afterwards holds everything the panel wrote before it."""
    boots = rig.panel.boots
    try:
        rig.http_get("/reboot", timeout=10)
    except OSError:
        pass  # the panel may reset before the reply is read
    rig.panel.wait_for_reboot(boots)


UNREADABLE = [
    pytest.param(b"", id="empty"),
    pytest.param(b'{"wifi_ssid": "qemu", "wifi_psk": "qemu", "mqtt_ser', id="corrupt"),
]


@pytest.mark.parametrize("content", UNREADABLE)
def test_unreadable_config_is_left_alone_and_the_setup_page_is_served(rig, content):
    rig.panel.raw_config_json = content
    rig.start()

    rig.panel.wait_for_log(r"Main: config\.json could not be loaded", timeout=120)
    wait_for_setup_page(rig)
    assert not rig.panel.log_lines(r"Main: Default config values has been applied")
    assert not rig.panel.log_lines(SAVED)
    if rig.nextion.terminal_profile is not None:
        # The display comes up in setup mode too (on its own task, while Wi-Fi starts), and LVGL
        # draws the loading page with the access point's name on it.
        rig.nextion.wait_for_rectangles(1, timeout=60)

    # A second boot finds the same file and does the same.
    mark = rig.panel.mark()
    reboot_from_web_ui(rig)
    rig.panel.wait_for_log(r"Main: config\.json could not be loaded", since=mark, timeout=120)
    wait_for_setup_page(rig)
    assert not rig.panel.log_lines(SAVED)

    files = read_littlefs(rig)
    assert files is not None, "LittleFS does not mount"
    assert files.get("config.json") == content, "config.json was changed: %r" % files.get("config.json")


def test_saving_from_the_setup_page_replaces_an_unreadable_config(rig):
    rig.panel.raw_config_json = b"{not json"
    rig.start()
    rig.panel.wait_for_log(r"Main: config\.json could not be loaded", timeout=120)
    wait_for_setup_page(rig)

    form = {
        "wifi_hostname": "qemu-panel",
        "log_level": "4",
        "serial_log": "1",
        "wifi_ssid": "saved-from-setup",
        "wifi_psk": "qemu-test-psk",
        "mqtt_server": "",
        "mqtt_port": "1883",
        "mqtt_username": "",
        "mqtt_psk": "",
        "upload_protocol": "latest",
        "upload_baud_rate": "115200",
        "communication_baud_rate": "115200",
        "operating_baud_rate": "0",
    }
    boots = rig.panel.boots
    request = urllib.request.Request("http://127.0.0.1:%d/save_config" % rig.panel.web_port,
                                     data=urllib.parse.urlencode(form).encode(), method="POST")
    try:
        urllib.request.urlopen(request, timeout=30).read()
    except OSError:
        pass  # the panel restarts right after answering
    rig.panel.wait_for_reboot(boots)

    files = read_littlefs(rig)
    assert files is not None, "LittleFS does not mount"
    config = json.loads(files["config.json"])
    assert config["wifi_ssid"] == "saved-from-setup", config


def post_save_config(rig, body: bytes):
    """POST /save_config without following a redirect: (status, body). None if the panel reset first."""
    class NoRedirect(urllib.request.HTTPRedirectHandler):
        def redirect_request(self, *args, **kwargs):
            return None

    request = urllib.request.Request("http://127.0.0.1:%d/save_config" % rig.panel.web_port, data=body, method="POST")
    try:
        with urllib.request.build_opener(NoRedirect).open(request, timeout=30) as r:
            return r.status, r.read()
    except urllib.error.HTTPError as e:
        return e.code, e.read()


def assert_no_reboot(rig, boots: int, mark: int, seconds: float = 5) -> None:
    deadline = time.monotonic() + seconds
    while time.monotonic() < deadline:
        rig.panel.check_alive()
        assert rig.panel.boots == boots, "the panel rebooted"
        time.sleep(0.5)
    assert not rig.panel.log_lines(SAVED, since=mark), "config.json was written"


def test_empty_save_is_refused_and_an_unreadable_config_kept(rig):
    """An empty post (not the setup page's form) used to save the defaults the panel runs on over an
    unreadable config.json, and reboot. Now it is a 400, and nothing is saved."""
    content = b"{not json"
    rig.panel.raw_config_json = content
    rig.start()
    rig.panel.wait_for_log(r"Main: config\.json could not be loaded", timeout=120)
    wait_for_setup_page(rig)

    boots, mark = rig.panel.boots, rig.panel.mark()
    status, _ = post_save_config(rig, b"")
    assert status == 400
    rig.panel.wait_for_log(r"WebManager: Ignoring a save_config post without 'wifi_hostname'", since=mark, timeout=30)
    assert_no_reboot(rig, boots, mark)

    reboot_from_web_ui(rig)
    files = read_littlefs(rig)
    assert files is not None, "LittleFS does not mount"
    assert files.get("config.json") == content, "config.json was changed: %r" % files.get("config.json")


def test_oversized_save_is_refused(booted):
    """A Content-Length over the cap gets a 413 before anything is allocated or read. Some of the body
    is sent: esp_http_server only calls the handler once the first body bytes have arrived."""
    rig = booted
    boots, mark = rig.panel.boots, rig.panel.mark()
    with socket.create_connection(("127.0.0.1", rig.panel.web_port), timeout=30) as s:
        s.sendall(b"POST /save_config HTTP/1.1\r\nHost: panel\r\n"
                  b"Content-Type: application/x-www-form-urlencoded\r\nContent-Length: 1000000\r\n\r\n"
                  b"wifi_ssid=x")
        reply = s.recv(1024)
    assert reply.startswith(b"HTTP/1.1 413"), reply
    assert_no_reboot(rig, boots, mark)
    status, _ = rig.http_get("/config_data")
    assert status == 200


def test_unchanged_save_neither_saves_nor_reboots(booted):
    """The setup page's form posted back as it was loaded (passwords left empty) changes nothing."""
    rig = booted
    _, current = rig.http_get("/config_data")
    form = {
        "wifi_hostname": current["wifi_hostname"],
        "log_level": str(current["log_level"]),
        "serial_log": str(current["serial_log"]),
        "wifi_ssid": current["wifi_ssid"],
        "wifi_psk": "",
        "mqtt_server": current["mqtt_server"],
        "mqtt_port": str(current["mqtt_port"]),
        "mqtt_username": current["mqtt_username"],
        "mqtt_psk": "",
        "upload_protocol": "latest" if current["use_latest_nextion_upload_protocol"] else "",
        "upload_baud_rate": str(current["nextion_upload_baudrate"]),
        "communication_baud_rate": str(current["communication_baud_rate"]),
        "operating_baud_rate": str(current["operating_baud_rate"]),
    }
    boots, mark = rig.panel.boots, rig.panel.mark()
    status, _ = post_save_config(rig, urllib.parse.urlencode(form).encode())
    assert status == 302
    rig.panel.wait_for_log(r"WebManager: Config from the web UI is unchanged", since=mark, timeout=30)
    assert_no_reboot(rig, boots, mark)


@pytest.mark.parametrize("field,value", [
    ("wifi_ssid", "s" * 33),
    ("wifi_ssid", "\u00e9" * 17),  # 17 characters, 34 bytes
    ("wifi_psk", "short"),
    ("wifi_psk", "p" * 65),
    ("wifi_psk", "z" * 64),  # 64 characters must be hex digits
])
def test_unusable_wifi_settings_are_refused(booted, field, value):
    """An SSID over 32 bytes or a password the driver cannot take used to be saved, and the panel then
    booted with no Wi-Fi and no setup AP. It is a 400 now, and nothing is saved."""
    rig = booted
    _, current = rig.http_get("/config_data")
    form = {
        "wifi_hostname": current["wifi_hostname"],
        "log_level": str(current["log_level"]),
        "serial_log": str(current["serial_log"]),
        "wifi_ssid": current["wifi_ssid"],
        "wifi_psk": "",
        "mqtt_server": current["mqtt_server"],
        "mqtt_port": str(current["mqtt_port"]),
    }
    form[field] = value
    form["wifi_ssid"] = form["wifi_ssid"] or "home"  # a password is only checked beside an SSID
    boots, mark = rig.panel.boots, rig.panel.mark()
    status, _ = post_save_config(rig, urllib.parse.urlencode(form).encode())
    assert status == 400
    rig.panel.wait_for_log(r"WebManager: Ignoring a save_config post with unusable Wi-Fi settings", since=mark, timeout=30)
    assert_no_reboot(rig, boots, mark)


def test_log_level_change_is_applied_without_a_reboot(booted):
    """A save that changes only the log level writes config.json and applies the level at once. The
    "unchanged" line of a later save is INFO: it is filtered at WARN and shows again at DEBUG."""
    rig = booted
    _, current = rig.http_get("/config_data")
    assert current["log_level"] == 4, current  # rig.py boots the panel at DEBUG
    form = {
        "wifi_hostname": current["wifi_hostname"],
        "serial_log": str(current["serial_log"]),
        "wifi_ssid": current["wifi_ssid"],
        "wifi_psk": "",
        "mqtt_server": current["mqtt_server"],
        "mqtt_port": str(current["mqtt_port"]),
        "mqtt_username": current["mqtt_username"],
        "mqtt_psk": "",
    }

    def post(level: int) -> int:
        status, _ = post_save_config(rig, urllib.parse.urlencode(dict(form, log_level=str(level))).encode())
        return status

    boots, mark = rig.panel.boots, rig.panel.mark()
    assert post(2) == 302  # ESP_LOG_WARN
    rig.panel.wait_for_log(r"WebManager: Log level from the web UI: 2\. Applied without a reboot", since=mark, timeout=30)
    rig.panel.wait_for_log(SAVED, since=mark, timeout=30)
    _, after = rig.http_get("/config_data")
    assert after["log_level"] == 2, after

    mark = rig.panel.mark()
    assert post(2) == 302
    time.sleep(5)
    assert not rig.panel.log_lines(r"WebManager: Config from the web UI is unchanged", since=mark), \
        "an INFO line was logged at WARN"

    # Its "Saved" line is INFO, written while the level is still WARN.
    mark = rig.panel.mark()
    assert post(4) == 302
    rig.panel.wait_for_log(r"WebManager: Log level from the web UI: 4\. Applied without a reboot", since=mark, timeout=30)
    _, after = rig.http_get("/config_data")
    assert after["log_level"] == 4, after
    mark = rig.panel.mark()
    assert post(4) == 302
    rig.panel.wait_for_log(r"WebManager: Config from the web UI is unchanged", since=mark, timeout=30)
    assert rig.panel.boots == boots, "the panel rebooted"
    rig.panel.check_alive()


def test_identical_config_deliveries_write_config_json_once(booted):
    """Thermostat mode stores the mode and temperatures on every config delivery. The first one
    that changes them is written; deliveries of the same config again are not."""
    rig = booted
    config = pb.NSPanelConfig()
    config.CopyFrom(rig.manager.config)
    config.button1_mode = pb.NSPanelConfig.THERMOSTAT_HEAT
    config.button1_lower_temperature = 19
    config.button1_upper_temperature = 22

    mark = rig.panel.mark()
    rig.manager.publish_config(config)
    rig.panel.wait_for_log(r"ButtonManager: Relay1 is set to thermostat \(heating\) mode", since=mark, timeout=60)
    rig.panel.wait_for_log(SAVED, since=mark, timeout=120)

    for _ in range(2):
        mark = rig.panel.mark()
        rig.manager.publish_config()
        rig.panel.wait_for_log(r"ButtonManager: Relay1 is set to thermostat \(heating\) mode", since=mark, timeout=60)
        rig.panel.wait_for_log(UNCHANGED, since=mark, timeout=60)
        assert not rig.panel.log_lines(SAVED, since=mark), "an identical config was written again"
    rig.panel.check_alive()


def test_button_timings_are_saved_and_loaded_at_boot(booted):
    """The manager's button timings go into config.json, and the next boot starts with them (ButtonManager logs
    what it starts with, before any config arrives), so a config that already matches saves nothing."""
    rig = booted
    config = pb.NSPanelConfig()
    config.CopyFrom(rig.manager.config)
    config.min_button_push_time = 123
    config.button_long_press_time = 777
    mark = rig.panel.mark()
    rig.manager.publish_config(config)
    rig.panel.wait_for_log(SAVED, since=mark, timeout=120)

    mark = rig.panel.mark()
    reboot_from_web_ui(rig)
    rig.panel.wait_for_log(r"ButtonManager: Button timings: minimum push 123 ms, long press 777 ms\.", since=mark, timeout=120)
    rig.panel.wait_for_log(r"ButtonManager: Config handled; nothing to save\.", since=mark, timeout=BOOT_WAIT)
    assert not rig.panel.log_lines(SAVED, since=mark), "the persisted timings were written again"

    files = read_littlefs(rig)
    saved = json.loads(files["config.json"])
    assert saved["min_button_push_time"] == 123 and saved["button_long_press_time"] == 777


def test_a_config_json_without_button_timings_still_loads(rig):
    """Files written before the timings were persisted have none: the defaults (50 / 300 ms) apply."""
    rig.start()
    rig.panel.wait_for_log(r"ButtonManager: Button timings: minimum push 50 ms, long press 300 ms\.", timeout=120)


NEXTION_FIELDS = ["use_latest_nextion_upload_protocol", "nextion_upload_baudrate", "communication_baud_rate", "operating_baud_rate"]


def test_config_data_reports_the_display_and_a_save_may_omit_the_nextion_fields(booted):
    """/config_data says which board and display the page is for. A page that hides the Nextion settings
    posts without them: the stored values stay, and nothing is logged as an error."""
    rig = booted
    status, current = rig.http_get("/config_data")
    assert status == 200
    assert current["board"] == "original_sonoff"
    if TERMINAL is None:  # NSPM_QEMU_TERMINAL=nextion: NSPM's own TFT
        assert current["display"] == "nextion_legacy"
        assert current["link_baud"] == current["nextion_link_baud"]
    else:
        assert current["display"] == "nextion_terminal"
        assert current["link_baud"] == 4000000
    for field in NEXTION_FIELDS:
        assert field in current

    form = {
        "wifi_hostname": current["wifi_hostname"],
        "log_level": str(current["log_level"]),
        "serial_log": str(current["serial_log"]),
        "wifi_ssid": current["wifi_ssid"],
        "wifi_psk": "",
        "mqtt_server": current["mqtt_server"],
        "mqtt_port": str(current["mqtt_port"]),
        "mqtt_username": current["mqtt_username"],
        "mqtt_psk": "",
    }
    boots, mark = rig.panel.boots, rig.panel.mark()
    status, _ = post_save_config(rig, urllib.parse.urlencode(form).encode())
    assert status == 302
    rig.panel.wait_for_log(r"WebManager: Config from the web UI is unchanged", since=mark, timeout=30)
    assert_no_reboot(rig, boots, mark)
    assert not rig.panel.log_lines(r"Could not find field name", since=mark)

    _, after = rig.http_get("/config_data")
    for field in NEXTION_FIELDS:
        assert after[field] == current[field], field

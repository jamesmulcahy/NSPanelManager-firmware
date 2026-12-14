"""Boot, registration and the steady state a configured panel settles into."""

import json

import pytest

from nspm_qemu.fake_manager import QEMU_HOST_ADDRESS
from nspm_qemu.proto import nspanel as pb
from nspm_qemu.rig import BOOT_TIMEOUT
from shared_behaviour import lvgl_only
from test_config_nvs import v2_rig


def test_registers_with_manager(rig):
    rig.start()
    request = rig.manager.wait_for_registration(timeout=BOOT_TIMEOUT)

    assert request["mac_origin"] == rig.mac
    assert request["friendly_name"] == rig.hostname
    assert request["model"] == "sonoff"
    assert request["address"] == "10.0.2.15"  # QEMU user-mode DHCP lease, via the Ethernet path


@lvgl_only
def test_receives_config_and_shows_screensaver_on_lvgl(booted):
    # The same boot as above, seen through the LVGL UI: the screensaver page is "shown" (the log) on a
    # terminal session that has drawn it, and with NO_SCREENSAVER the display is dimmed to 0.
    booted.panel.wait_for_log(r"Received new config data from MQTT, will trigger event")
    booted.broker.wait_for_subscription(booted.panel.client_id, booted.manager.config_topic())
    booted.broker.wait_for_subscription(booted.panel.client_id, "nspanel/mqttmanager_%s/room/1/state" % QEMU_HOST_ADDRESS)
    booted.panel.wait_for_log(r"ScreensaverPage: Screensaver mode is 'no_screensaver'")
    assert booted.nextion.showing_terminal
    booted.nextion.wait_for(lambda n: n.system.get("dim") == 0, what="display dimmed to 0")
    assert not booted.nextion.terminal.faults


def test_announces_online_with_retained_state(booted):
    msg = booted.broker.wait_for_message("nspanel/%s/status" % booted.mac,
                                         lambda m: json.loads(m.payload).get("state") == "online")
    assert msg.retain


def test_forwards_log_lines_to_mqtt(booted):
    # The panel's log reaches the manager (and the MCP) only through mqtt_out. The other tests read the serial
    # console, so without this one a sender that never started would go unnoticed.
    msg = booted.broker.wait_for_message("nspanel/%s/log" % booted.mac, timeout=60)
    assert msg.payload


def test_publishes_status_report(booted):
    msg = booted.broker.wait_for_message("nspanel/%s/status_report" % booted.mac, timeout=60)
    report = pb.NSPanelStatusReport()
    report.ParseFromString(msg.payload)

    assert report.mac_address == booted.mac
    assert report.ip_address == "10.0.2.15"
    # QEMU has no Wi-Fi radio: the network is the emulated Ethernet, and Wi-Fi honestly reports not configured, rssi 0.
    assert report.active_interface == pb.NSPanelStatusReport.NETWORK_INTERFACE_ETHERNET
    assert report.wifi_state == pb.NSPanelStatusReport.WIFI_STATE_NOT_CONFIGURED
    assert report.rssi == 0


def test_web_ui_is_served(booted):
    status, body = booted.http_get("/")
    assert status == 200 and b"<html" in body.lower()

    status, data = booted.http_get("/status_data")
    assert status == 200
    assert data.get("wifi_status")  # esp_wifi_get_mode() must not crash a panel that never initialised Wi-Fi


@lvgl_only
def test_screenshot_is_served_on_lvgl(booted):
    # What the 409 above is not: the LVGL UI renders the screen itself, so there is a picture to capture.
    # (test_lvgl_terminal.py checks the pixels; this is the same endpoint's answer on the booted panel.)
    from test_lvgl_terminal import get_screenshot, png_chunks
    status, headers, body = get_screenshot(booted, "png")
    assert status == 200 and headers["Content-Type"] == "image/png"
    png_chunks(body)


def test_boots_when_its_web_port_is_taken(rig):
    # QEMU binds the ports _free_port() picked; on a busy CI runner something can take one first
    # ("Address already in use"), and QEMU exits at once. The panel must start on fresh ports instead.
    import socket

    taken = rig.panel.web_port
    with socket.socket() as squatter:
        squatter.bind(("127.0.0.1", taken))
        squatter.listen()
        rig.boot()
    assert rig.panel.web_port != taken
    status, body = rig.http_get("/")
    assert status == 200 and b"<html" in body.lower()


def test_command_sent_right_after_register_accept_is_acted_on(rig):
    # The manager can send a command (here a reboot) as soon as it has accepted the panel. The panel
    # listens for commands before it registers, so even one sent straight after the accept is handled.
    rig.manager.commands_after_accept = ["reboot"]
    rig.start()
    rig.manager.wait_for_registration(timeout=BOOT_TIMEOUT)
    # Every boot under QEMU is a POWERON_RESET (the rig restarts QEMU), so the panel's own line says why.
    rig.panel.wait_for_log(r"UpdateManager: Received command to reboot", timeout=60)
    rig.panel.wait_for_reboot(1, timeout=60)
    # And comes back: registers again after the reboot.
    rig.manager.wait_for_registration(timeout=BOOT_TIMEOUT, since=rig.manager.registration_mark())


def test_undecodable_config_is_ignored_and_a_valid_one_still_applies(booted):
    """A config payload that does not decode keeps the previous config, and the panel does not crash.

    The config topic is retained, so a crash here would repeat on every boot.
    """
    boots = booted.panel.boots
    mark = booted.panel.mark()
    # A string field (1) claiming 255 bytes with none following: protobuf-c rejects it.
    booted.broker.publish(booted.manager.config_topic(), b"\x0a\xff\x01", retain=True)
    booted.panel.wait_for_log(r"failed to parse into protobuf object", since=mark, timeout=30)

    # The next config is still applied, so the panel is alive and the mutex was released.
    booted.manager.config.name = "After Bad Config"
    booted.manager.publish_config()
    booted.panel.wait_for_log(r"Updating internal WiFi hostname to match manager provided friendly name", since=mark, timeout=30)
    assert booted.panel.boots == boots, "the panel rebooted"


# The slot the next update goes to, as the manager's size gate sees it: the running image is in ota_0, so the next
# update goes to ota_1 (partitions.csv, partitions_v2.csv).
@pytest.mark.parametrize("layout,slot_size", [("v1", 0x1B0000), ("v2", 0x1EC000)])
def test_status_report_carries_the_update_slot_size(make_rig, layout, slot_size):
    rig = v2_rig(make_rig, layout=layout)
    rig.boot()
    report = rig.status_report(since=0, timeout=120)
    assert report.build.ota_partition == "ota_0"
    assert report.build.update_slot_size == slot_size

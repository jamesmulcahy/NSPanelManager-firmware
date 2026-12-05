"""A wired panel needs no Wi-Fi: with no SSID configured, an Ethernet lease is a network, so the panel
boots normally instead of waiting in setup mode. (QEMU's only network is the emulated Ethernet.)"""

from shared_behaviour import lvgl_only


def test_boots_over_ethernet_without_a_wifi_ssid(rig):
    rig.panel.panel_config["wifi_ssid"] = ""
    rig.panel.panel_config["wifi_psk"] = ""
    rig.boot()
    rig.panel.wait_for_log(r"InterfaceManager: No Wi-Fi SSID configured, but the network is up over ETHERNET")
    assert not rig.panel.log_lines(r"InterfaceManager: No MQTT server configured")


@lvgl_only
def test_wired_panel_without_mqtt_settings_points_at_its_web_page(rig):
    rig.panel.panel_config["wifi_ssid"] = ""
    rig.panel.panel_config["wifi_psk"] = ""
    rig.panel.panel_config["mqtt_server"] = ""
    rig.start()
    match = rig.panel.wait_for_log(r"InterfaceManager: No MQTT server configured\. Open http://(\d+\.\d+\.\d+\.\d+) to configure", timeout=120)
    assert match.group(1) != "0.0.0.0"
    # The web UI answers on that address (here through QEMU's port forward).
    status, _ = rig.http_get("/", timeout=10)
    assert status == 200

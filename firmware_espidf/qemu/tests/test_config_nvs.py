"""Where the panel keeps its config follows the partition table (lib/ConfigManager/ConfigStore).

On the v1 table (today's) it is /littlefs/config.json: tests/test_config_file.py. On the v2 table (no LittleFS, a
16 KB NVS partition "nvs_cfg"; REPARTITION_PLAN.md) it is one blob in nvs_cfg, with a read fallback copy in the main
nvs and an adoption step that copies a staged copy into a freshly erased nvs_cfg. These tests boot panels on the v2
layout, with the flash image built by nspm_qemu/image.py, and show that the v1 layout ignores all of it.
"""

import json
import os
import tempfile
import time
import urllib.parse

import pytest

from nspm_qemu.image import build_littlefs, nvs_image
from test_config_file import post_save_config, reboot_from_web_ui, wait_for_setup_page

SAVED_NVS = r"ConfigManager: Saved \d+ bytes to nvs_cfg"
ADOPTING = r"ConfigStore: Adopting the config into nvs_cfg"
ADOPTED = r"ConfigStore: Adopted the config into nvs_cfg"
FALLBACK = r"ConfigManager: nvs_cfg unusable; using the main nvs copy"
BOOT_WAIT = 180
NVS_CFG_SIZE = 0x4000
MAIN_NVS_SIZE = 0x5000


def blob(config: dict) -> bytes:
    return json.dumps(config, indent=2).encode()


def v2_rig(make_rig, *, staged=None, adopt=False, nvs_cfg=None, no_config=False, layout="v2"):
    """A panel not started yet, on the v2 table. Its config is the rig's default, plus the changes `staged` names for the
    copy in the main nvs (with the adoption marker if `adopt`). It goes in nvs_cfg, unless `no_config` (a blank
    nvs_cfg, as after a serial flash) or `nvs_cfg` gives the whole partition: bytes, or a function of the config
    that would have been stored."""
    rig = make_rig(layout=layout)
    config = rig.default_panel_config()
    rig.panel.panel_config = None if no_config else config
    if nvs_cfg is not None:
        rig.panel.nvs_cfg_image = nvs_cfg(dict(config, **(staged or {}))) if callable(nvs_cfg) else nvs_cfg
    if staged is not None:
        entries = {"config": blob(dict(config, **staged))}
        if adopt:
            entries["adopt"] = 1
        rig.panel.main_nvs_image = nvs_image(entries, MAIN_NVS_SIZE)
    return rig


def config_data(rig) -> dict:
    deadline = time.monotonic() + 120
    while True:
        rig.panel.check_alive()
        try:
            status, data = rig.http_get("/config_data", timeout=10)
            assert status == 200
            return data
        except OSError:
            if time.monotonic() > deadline:
                raise
            time.sleep(1)


def form_for(current: dict, **changes) -> bytes:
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
        "upload_protocol": "latest" if current.get("use_latest_nextion_upload_protocol") else "",
        "upload_baud_rate": str(current.get("nextion_upload_baudrate", 115200)),
        "communication_baud_rate": str(current.get("communication_baud_rate", 115200)),
        "operating_baud_rate": str(current.get("operating_baud_rate", 0)),
    }
    form.update(changes)
    return urllib.parse.urlencode(form).encode()


def save_from_setup_page(rig, current: dict, **changes) -> None:
    boots = rig.panel.boots
    status, _ = post_save_config(rig, form_for(current, **changes))
    assert status == 302
    rig.panel.wait_for_reboot(boots)


def test_v2_panel_boots_with_its_config_in_nvs_cfg_and_registers(make_rig):
    rig = v2_rig(make_rig)
    rig.boot()
    assert rig.panel.log_lines(r"ConfigStore: Config in the nvs_cfg partition")
    assert not rig.panel.log_lines(r"LittleFS: "), "LittleFS was touched on the v2 table"
    assert not rig.panel.log_lines(r"ConfigManager: No /littlefs/config\.json")
    current = config_data(rig)
    assert current["mqtt_port"] == rig.broker.panel_port
    assert current["wifi_hostname"] == rig.hostname
    assert not rig.panel.log_lines(r"Main: config\.json could not be loaded")


def test_v2_save_survives_a_reboot(make_rig):
    rig = v2_rig(make_rig)
    rig.boot()
    current = config_data(rig)
    mark = rig.panel.mark()
    save_from_setup_page(rig, current, wifi_ssid="saved-in-nvs")
    assert rig.panel.log_lines(SAVED_NVS, since=mark)
    rig.panel.wait_for_log(ADOPTED + "|ConfigStore: Config in the nvs_cfg partition", since=mark, timeout=120)
    assert config_data(rig)["wifi_ssid"] == "saved-in-nvs"
    assert not rig.panel.log_lines(r"LittleFS: ")

    # And again: an unchanged save writes nothing, a changed one replaces the blob.
    mark = rig.panel.mark()
    save_from_setup_page(rig, config_data(rig), wifi_ssid="saved-twice")
    assert config_data(rig)["wifi_ssid"] == "saved-twice"
    assert not rig.panel.log_lines(r"ConfigManager: Failed to", since=mark)


def test_v2_factory_reset_replaces_the_stored_config(make_rig):
    rig = v2_rig(make_rig)
    rig.boot()
    assert config_data(rig)["wifi_ssid"] == "qemu"
    boots = rig.panel.boots
    try:
        rig.http_get("/factory_reset", timeout=10)
    except OSError:
        pass
    rig.panel.wait_for_reboot(boots)
    wait_for_setup_page(rig)
    defaults = config_data(rig)
    assert defaults["wifi_ssid"] == "" and defaults["mqtt_server"] == "", defaults

    # The defaults were written, not just applied: the next boot loads them from nvs_cfg.
    mark = rig.panel.mark()
    reboot_from_web_ui(rig)
    wait_for_setup_page(rig)
    assert config_data(rig)["wifi_ssid"] == ""
    assert not rig.panel.log_lines(r"Main: Default config values has been applied", since=mark)


def test_v2_factory_reset_replaces_the_main_nvs_copy(make_rig):
    """Old credentials must not come back from the fallback if nvs_cfg is lost after a factory reset."""
    rig = v2_rig(make_rig, staged={"wifi_ssid": "old-credentials"}, adopt=True, no_config=True)
    rig.start()
    rig.panel.wait_for_log(ADOPTED, timeout=BOOT_WAIT)
    assert config_data(rig)["wifi_ssid"] == "old-credentials"

    # nvs_cfg is wrecked by the time the panel restarts after the reset.
    rig.panel.before_relaunch = lambda: rig.panel.write_partition("nvs_cfg", b"\x5a" * NVS_CFG_SIZE)
    boots = rig.panel.boots
    try:
        rig.http_get("/factory_reset", timeout=10)
    except OSError:
        pass
    rig.panel.wait_for_reboot(boots)
    wait_for_setup_page(rig)
    # The fallback is used, and it holds the defaults the reset saved: nothing from before it.
    assert rig.panel.log_lines(FALLBACK)
    defaults = config_data(rig)
    assert defaults["wifi_ssid"] == "" and defaults["mqtt_server"] == "", defaults


@pytest.mark.parametrize("cfg_state", ["leftover-littlefs", "blank"])
def test_v2_adoption_gives_the_same_config(make_rig, cfg_state):
    # What nvs_cfg holds after a conversion: the old LittleFS partition's bytes.
    rig = v2_rig(make_rig, staged={"wifi_ssid": "adopted-ssid", "mqtt_username": "adopted-user"}, adopt=True, no_config=True,
                 nvs_cfg=None if cfg_state == "blank" else littlefs_leftover())
    rig.start()
    rig.panel.wait_for_log(ADOPTING, timeout=BOOT_WAIT)
    rig.panel.wait_for_log(ADOPTED, timeout=BOOT_WAIT)
    current = config_data(rig)
    assert current["wifi_ssid"] == "adopted-ssid" and current["mqtt_username"] == "adopted-user"
    assert current["mqtt_port"] == rig.broker.panel_port
    rig.manager.wait_for_registration(timeout=BOOT_WAIT)
    assert not rig.panel.log_lines(r"Main: Default config values has been applied")

    # Done once: the marker is gone, and the next boot reads nvs_cfg as it is.
    mark = rig.panel.mark()
    reboot_from_web_ui(rig)
    rig.panel.wait_for_log(r"ConfigStore: Config in the nvs_cfg partition", since=mark, timeout=BOOT_WAIT)
    assert config_data(rig)["wifi_ssid"] == "adopted-ssid"
    assert not rig.panel.log_lines(ADOPTING, since=mark)


def littlefs_leftover() -> bytes:
    with tempfile.TemporaryDirectory() as tmp:
        path = os.path.join(tmp, "fs.bin")
        build_littlefs({"config.json": blob({"wifi_ssid": "leftover"})}, NVS_CFG_SIZE * 8, path)
        with open(path, "rb") as f:
            return f.read()[:NVS_CFG_SIZE]


def torn_nvs_cfg(config: dict) -> bytes:
    """A copy cut short by a power failure: the start of a valid image, the rest still erased."""
    image = nvs_image({"config": blob(config)}, NVS_CFG_SIZE)
    return image[:0x100] + b"\xff" * (NVS_CFG_SIZE - 0x100)


@pytest.mark.parametrize("interrupted", ["after-erase", "torn-copy", "copied-marker-not-cleared"])
def test_v2_adoption_interrupted_half_way_is_repeated(make_rig, interrupted):
    cfg = {"after-erase": b"\xff" * NVS_CFG_SIZE,
           "torn-copy": torn_nvs_cfg,
           "copied-marker-not-cleared": lambda staged: nvs_image({"config": blob(staged)}, NVS_CFG_SIZE)}[interrupted]
    rig = v2_rig(make_rig, staged={"wifi_ssid": "adopted-ssid"}, adopt=True, no_config=True, nvs_cfg=cfg)
    rig.start()
    rig.panel.wait_for_log(ADOPTED, timeout=BOOT_WAIT)
    assert config_data(rig)["wifi_ssid"] == "adopted-ssid"
    rig.manager.wait_for_registration(timeout=BOOT_WAIT)
    mark = rig.panel.mark()
    reboot_from_web_ui(rig)
    rig.panel.wait_for_log(r"ConfigStore: Config in the nvs_cfg partition", since=mark, timeout=BOOT_WAIT)
    assert not rig.panel.log_lines(ADOPTING, since=mark)
    assert config_data(rig)["wifi_ssid"] == "adopted-ssid"


@pytest.mark.parametrize("damage", ["garbage", "flipped-blob"])
def test_v2_corrupt_nvs_cfg_falls_back_to_the_main_nvs_copy(make_rig, damage):
    def flipped(config: dict) -> bytes:
        image = bytearray(nvs_image({"config": blob(config)}, NVS_CFG_SIZE))
        for i in range(0x100, 0x300):  # inside the blob's data entries: their CRC no longer matches
            image[i] ^= 0xFF
        return bytes(image)

    cfg = b"\x5a" * NVS_CFG_SIZE if damage == "garbage" else flipped
    rig = v2_rig(make_rig, staged={"wifi_ssid": "fallback-ssid"}, no_config=True, nvs_cfg=cfg)
    rig.start()
    rig.panel.wait_for_log(FALLBACK, timeout=BOOT_WAIT)
    current = config_data(rig)
    assert current["wifi_ssid"] == "fallback-ssid"
    rig.manager.wait_for_registration(timeout=BOOT_WAIT)
    assert not rig.panel.log_lines(r"Main: config\.json could not be loaded")
    assert not rig.panel.log_lines(r"Main: Default config values has been applied")

    # The next save, even of the same values, heals nvs_cfg: after it the fallback is no longer needed.
    save_from_setup_page(rig, current, wifi_ssid="healed")
    mark = rig.panel.mark()
    reboot_from_web_ui(rig)
    assert config_data(rig)["wifi_ssid"] == "healed"
    assert not rig.panel.log_lines(FALLBACK, since=mark)


def test_v2_fallback_copy_follows_every_save(make_rig):
    """Losing nvs_cfg must bring back the latest settings, not the ones from the day the panel was converted."""
    rig = v2_rig(make_rig, staged={"wifi_ssid": "conversion-day"}, adopt=True, no_config=True)
    rig.start()
    rig.panel.wait_for_log(ADOPTED, timeout=BOOT_WAIT)
    rig.panel.before_relaunch = lambda: rig.panel.write_partition("nvs_cfg", b"\x5a" * NVS_CFG_SIZE)
    mark = rig.panel.mark()
    save_from_setup_page(rig, config_data(rig), wifi_ssid="changed-since")
    rig.panel.wait_for_log(FALLBACK, since=mark, timeout=BOOT_WAIT)
    assert config_data(rig)["wifi_ssid"] == "changed-since"
    assert not rig.panel.log_lines(r"ConfigStore: Fallback copy not updated")


def test_v2_blank_nvs_cfg_without_a_marker_starts_setup_mode(make_rig):
    """A panel flashed over serial with the v2 table: nothing anywhere. Defaults, and the setup AP."""
    rig = v2_rig(make_rig, no_config=True)
    rig.start()
    rig.panel.wait_for_log(r"Main: Default config values has been applied", timeout=BOOT_WAIT)
    rig.panel.wait_for_log(SAVED_NVS, timeout=BOOT_WAIT)
    wait_for_setup_page(rig)
    assert not rig.panel.log_lines(ADOPTING)
    assert not rig.panel.log_lines(FALLBACK)
    assert config_data(rig)["wifi_ssid"] == ""

    # Set up from the page, and the settings are kept.
    save_from_setup_page(rig, config_data(rig), wifi_hostname="set-up", wifi_ssid="from-setup")
    assert config_data(rig)["wifi_ssid"] == "from-setup"


def test_v1_ignores_the_adoption_marker_and_never_touches_nvs_for_config(make_rig):
    """On the v1 table the config stays in config.json, whatever the main nvs holds."""
    rig = v2_rig(make_rig, staged={"wifi_ssid": "staged-ssid"}, adopt=True, layout="v1")
    rig.panel.panel_config = rig.default_panel_config()  # config.json, as on every v1 panel
    rig.boot()
    assert not rig.panel.log_lines(r"ConfigStore"), rig.panel.log_lines(r"ConfigStore")
    assert not rig.panel.log_lines(r"nvs_cfg")
    assert rig.panel.log_lines(r"LittleFS: Mounted LittleFS successfully")
    assert config_data(rig)["wifi_ssid"] == "qemu"

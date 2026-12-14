"""The partition converter (lib/Repartition/Converter.*, REPARTITION_PLAN.md steps 1 to 8), on the qemu_repartition build.

A panel on the v1 table, armed over MQTT (or from a pre-seeded nvs record), is converted to v2 on its next boot and comes up
on v2 with its config intact: that also runs ConfigStore::stage_for_adoption() and the adoption on a target for the first
time. One test starts from ota_0, one from ota_1 (where the image is first copied to ota_0). An unarmed panel changes nothing.
The exhaustive power-cut tests are phase E's; the steps are separate non-inlined functions (Converter::step1_preflight ...
step8_reboot) so that they can put breakpoints on them.
"""

import json
import os

import pytest

from nspm_qemu.image import nvs_image, partition_table_image, read_partitions
from nspm_qemu.rig import PROJECT_DIR
from test_config_file import reboot_from_web_ui
from test_config_nvs import ADOPTED, config_data

BUILD = os.environ.get("NSPM_QEMU_REPARTITION_BUILD_DIR", os.path.join(PROJECT_DIR, ".pio", "build", "qemu_repartition"))
SECTOR = 0x1000
WROTE = r"Repartition: .*The v2 partition table is written and reads back exactly"
BOOT_WAIT = 300


@pytest.fixture
def make(make_rig):
    if not os.path.exists(os.path.join(BUILD, "firmware.bin")):
        pytest.fail("no qemu_repartition build in %s: pio run -e qemu_repartition (or NSPM_QEMU_REPARTITION_BUILD_DIR)" % BUILD)

    def make_panel(**kwargs):
        return make_rig(build_dir=BUILD, layout="v1", **kwargs)

    return make_panel


def flash(rig, offset, length):
    with open(rig.panel._flash, "rb") as f:
        f.seek(offset)
        return f.read(length)


def firmware():
    with open(os.path.join(BUILD, "firmware.bin"), "rb") as f:
        return f.read()


def v1_sector():
    with open(os.path.join(BUILD, "partitions.bin"), "rb") as f:
        return f.read().ljust(SECTOR, b"\xff")


def v2_sector():
    return partition_table_image(os.path.join(PROJECT_DIR, "partitions_v2.csv")).ljust(SECTOR, b"\xff")


def armed_nvs():
    return nvs_image({"target": 2, "hops": 0}, 0x5000, namespace="nspm_rp")


def command(rig, **payload):
    rig.broker.publish("nspanel/%s/command" % rig.mac, json.dumps({"command": "repartition", **payload}))


def assert_converted(rig, mark):
    """On v2, running ota_0 with the image intact, and the config adopted from the staged copy."""
    rig.panel.wait_for_log(ADOPTED, since=mark, timeout=BOOT_WAIT)
    rig.panel.wait_for_log(r"Main: Task setup OK\. Exiting main\.", since=mark, timeout=BOOT_WAIT)
    assert not rig.panel.log_lines(r"LittleFS: ", since=mark), "LittleFS was touched on the v2 table"
    assert not rig.panel.log_lines(r"Main: Default config values has been applied", since=mark)
    current = config_data(rig)
    assert current["wifi_ssid"] == "qemu" and current["mqtt_port"] == rig.broker.panel_port
    # One more boot, so that the flash file is complete: on v2, not armed again, the same config.
    mark = rig.panel.mark()
    reboot_from_web_ui(rig)
    rig.panel.wait_for_log(r"Repartition: Not armed", since=mark, timeout=BOOT_WAIT)
    rig.panel.wait_for_log(r"ConfigStore: Config in the nvs_cfg partition", since=mark, timeout=BOOT_WAIT)
    assert not rig.panel.log_lines(r"Repartition: .*(Armed|Refusing)", since=mark)
    assert flash(rig, 0x8000, SECTOR) == v2_sector()
    image = firmware()
    assert flash(rig, 0x10000, len(image)) == image
    parts = read_partitions(os.path.join(PROJECT_DIR, "partitions_v2.csv"))
    assert parts["ota_0"]["offset"] == 0x10000


def test_unarmed_boot_changes_nothing(make):
    rig = make()
    rig.boot()
    assert rig.panel.log_lines(r"Repartition: Not armed")
    assert not rig.panel.log_lines(r"Repartition: .*(Armed|Refusing|written)")
    reboot_from_web_ui(rig)
    image = firmware()
    assert flash(rig, 0x8000, SECTOR) == v1_sector()
    assert flash(rig, 0x10000, len(image)) == image
    assert flash(rig, 0x10000 + len(image), 0x1B0000 - len(image)) == b"\xff" * (0x1B0000 - len(image))
    assert flash(rig, 0x1C0000, 0x1B0000) == b"\xff" * 0x1B0000  # ota_1 never written
    assert rig.panel.log_lines(r"LittleFS: Mounted LittleFS successfully")


def test_refused_arming_changes_nothing_and_is_cleared(make):
    """An arming that names a layout this build does not know is refused, by name. The table, the image and the arming
    record are left as a boot with no arming would leave them (the record is cleared), and the next boot is not armed."""
    rig = make()
    rig.panel.main_nvs_image = nvs_image({"target": 3, "hops": 0}, 0x5000, namespace="nspm_rp")
    rig.start()
    rig.panel.wait_for_log(r"Repartition: Refusing to convert: check 'unknown_target_layout' failed\. The partition table was not changed\.", timeout=BOOT_WAIT)
    rig.wait_until_booted()
    mark = rig.panel.mark()
    reboot_from_web_ui(rig)
    rig.panel.wait_for_log(r"Repartition: Not armed", since=mark, timeout=BOOT_WAIT)
    image = firmware()
    assert flash(rig, 0x8000, SECTOR) == v1_sector()
    assert flash(rig, 0x10000, len(image)) == image
    assert flash(rig, 0x1C0000, 0x1B0000) == b"\xff" * 0x1B0000


def test_conversion_from_ota_0_armed_over_mqtt(make):
    rig = make()
    rig.boot()
    mark = rig.panel.mark()
    # Only the MAC command topic arms: the name topic is not subscribed. An unknown layout is ignored.
    rig.broker.publish("nspanel/%s/command" % rig.hostname, json.dumps({"command": "repartition", "layout": "v2"}))
    command(rig, layout="v3")
    rig.panel.wait_for_log(r"Repartition: Unknown layout 'v3'", since=mark, timeout=60)
    command(rig, layout="v2")
    rig.panel.wait_for_log(r"Repartition: Armed for v2\. The next boot", since=mark, timeout=60)
    assert len(rig.panel.log_lines(r"Repartition: Armed for v2\. The next boot", since=mark)) == 1

    boots = rig.panel.boots
    mark = rig.panel.mark()
    reboot_from_web_ui(rig)
    rig.panel.wait_for_log(r"Repartition: Armed for v2 \(step 2 tries so far: 0\)", since=mark, timeout=BOOT_WAIT)
    assert not rig.panel.log_lines(r"copying the .* image to ota_0")  # running from ota_0: no step 2
    rig.panel.wait_for_log(WROTE, since=mark, timeout=BOOT_WAIT)
    mark = rig.panel.mark()
    rig.panel.wait_for_reboot(boots + 1)
    assert_converted(rig, mark)


def test_conversion_from_ota_1_copies_the_image_first(make):
    rig = make()
    rig.panel.app_slot = "ota_1"
    rig.panel.main_nvs_image = armed_nvs()
    rig.start()
    rig.panel.wait_for_log(r"Repartition: Armed for v2 \(step 2 tries so far: 0\)", timeout=BOOT_WAIT)
    rig.panel.wait_for_log(r"Repartition: Running from ota_1: copying the \d+-byte image to ota_0", timeout=BOOT_WAIT)
    mark = rig.panel.mark()
    rig.panel.wait_for_reboot(1)  # the first boot is 1; step 2 ends in the second
    assert flash(rig, 0x8000, SECTOR) == v1_sector()  # step 2 never touches the table
    image = firmware()
    assert flash(rig, 0x10000, len(image)) == image
    # The second boot runs from ota_0, with the arming and the hop record still there, then converts.
    rig.panel.wait_for_log(r"Repartition: Armed for v2 \(step 2 tries so far: 1\)", since=mark, timeout=BOOT_WAIT)
    assert not rig.panel.log_lines(r"copying the .* image to ota_0", since=mark)
    rig.panel.wait_for_log(WROTE, since=mark, timeout=BOOT_WAIT)
    mark = rig.panel.mark()
    rig.panel.wait_for_reboot(2)
    assert_converted(rig, mark)

"""The flash survey (lib/PartitionSurvey): the log lines a panel sends once it has registered, and
GET /flash_head.bin, the bootloader and partition table for a fleet check. Read-only both."""

import hashlib
import re

FLASH_HEAD_OFFSET = 0x1000
FLASH_HEAD_LENGTH = 0x8000  # 0x1000-0x8FFF. 0x9000 is NVS, which holds the Wi-Fi password.


def flash_bytes(booted, offset, length):
    with open(booted.panel._flash, "rb") as f:
        f.seek(offset)
        return f.read(length)


def survey_lines(booted):
    # Once registered the log goes to the manager over MQTT, not the serial console.
    def is_survey(message):
        return b"PartitionSurvey:" in message.payload
    first = booted.broker.wait_for_message("nspanel/%s/log" % booted.mac, is_survey, timeout=120)
    second = booted.broker.wait_for_message("nspanel/%s/log" % booted.mac,
                                            lambda m: b"PartitionSurvey: Bootloader" in m.payload, timeout=60)
    return first.payload.decode(errors="replace"), second.payload.decode(errors="replace")


def test_survey_is_logged_after_registration(booted):
    table_line, boot_line = survey_lines(booted)

    table = flash_bytes(booted, 0x8000, 0x1000)
    m = re.search(r"Partition table at 0x8000: sha256 ([0-9a-f]{64}), layout (\w+); running slot (\w+); flash (\d+) bytes; config\.json (\d+) bytes",
                  table_line)
    assert m, table_line
    assert m.group(1) == hashlib.sha256(table).hexdigest()
    assert m.group(2) == "v1"
    assert m.group(3) == "ota_0"
    assert int(m.group(4)) == 4 * 1024 * 1024
    assert int(m.group(5)) > 0

    m = re.search(r"Bootloader at 0x1000: sha256 ([0-9a-f]{64}), (\d+) bytes, ESP-IDF (\S+), header flash size (\d+) MB; nvs (\d+) of (\d+) entries used, (\d+) namespaces",
                  boot_line)
    assert m, boot_line
    length = int(m.group(2))
    assert 0 < length < 0x7000
    assert m.group(1) == hashlib.sha256(flash_bytes(booted, 0x1000, length)).hexdigest()
    assert m.group(3) != "unknown"
    assert int(m.group(4)) == 4
    assert 0 <= int(m.group(5)) <= int(m.group(6)) and int(m.group(6)) > 0  # QEMU's main NVS is still empty


def test_flash_head_is_the_bootloader_and_the_partition_table(booted):
    status, body = booted.http_get("/flash_head.bin")
    assert status == 200
    assert len(body) == FLASH_HEAD_LENGTH == 32768  # exactly: nothing from 0x9000, where NVS starts
    assert body == flash_bytes(booted, FLASH_HEAD_OFFSET, FLASH_HEAD_LENGTH)

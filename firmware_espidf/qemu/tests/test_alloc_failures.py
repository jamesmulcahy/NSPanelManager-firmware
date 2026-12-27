"""Failed heap allocations and the reset reason on /metrics (lib/Metrics/AllocFailMonitor.cpp).

The firmware's QEMU-only `alloc_fail` command makes one allocation fail on purpose.
"""

import json
import os
import re
import subprocess
import time

from nspm_qemu.panel import find_gdb

SERIES = re.compile(r"^([a-z_0-9]+)(\{[^}]*\})? (-?[0-9.e+-]+)$", re.M)


def scrape(rig):
    status, body = rig.http_get("/metrics")
    assert status == 200
    values = {}
    for name, labels, value in SERIES.findall(body.decode()):
        values[(name, labels)] = float(value)
    return values


def alloc_fail(rig, size, psram=False):
    rig.broker.publish("nspanel/%s/command" % rig.mac, json.dumps({"command": "alloc_fail", "size": size, "psram": psram}))


def test_reset_reason_and_clean_boot(booted):
    values = scrape(booted)
    reasons = [labels for (name, labels) in values if name == "nspanel_reset_reason"]
    assert len(reasons) == 1 and re.fullmatch(r'\{reason="[a-z_]+"\}', reasons[0]), reasons
    assert values[("nspanel_reset_reason", reasons[0])] == 1
    assert values[("nspanel_boot_after_alloc_failure", "")] == 0
    assert values[("nspanel_heap_alloc_failures_total", '{pool="internal"}')] == 0


def test_a_failed_allocation_is_counted(booted):
    before = scrape(booted)
    internal = ("nspanel_heap_alloc_failures_total", '{pool="internal"}')
    assert internal in before and ("nspanel_heap_alloc_failures_total", '{pool="psram"}') in before

    size = 64 * 1024 * 1024  # More than the board has, in any pool.
    alloc_fail(booted, size)
    deadline_values = before
    deadline = time.monotonic() + 15
    while time.monotonic() < deadline:
        deadline_values = scrape(booted)
        if deadline_values[internal] > before[internal]:
            break
        time.sleep(0.5)
    after = deadline_values
    assert after[internal] == before[internal] + 1
    assert after[("nspanel_heap_alloc_failure_last_size_bytes", "")] == size
    assert after[("nspanel_heap_alloc_failures_total", '{pool="psram"}')] == before[("nspanel_heap_alloc_failures_total", '{pool="psram"}')]


LIVE_LINE = (r"AllocFailMonitor: Failed allocation: (\d+) bytes of (\w+) memory \(caps 0x([0-9a-f]+)\) by task \"([^\"]+)\" "
             r"in (\w+), at \d+ ms; (\d+) time\(s\) since the last line about this site, (\d+) this boot\. Backtrace:((?: 0x[0-9a-f]{8})+)")


def symbols(rig, pcs):
    """The function each PC is in, from the build's ELF (gdb, which the rig already uses for CPU dumps)."""
    command, env = find_gdb()
    elf = os.path.join(rig.panel.build_dir, "firmware.elf")
    args = command + ["-batch", "-nx", elf] + [arg for pc in pcs for arg in ("-ex", "info symbol 0x%x" % pc)]
    out = subprocess.run(args, env=env, capture_output=True, text=True, timeout=120).stdout
    return [line.split(" + ")[0].split(" in section")[0].strip() for line in out.splitlines() if " in section " in line]


def test_a_failed_allocation_is_logged_with_its_task_and_backtrace(booted):
    size = 48 * 1024 * 1024 + 4  # A size no other test uses, so the site is new.
    mark = booted.panel.mark()
    alloc_fail(booted, size)
    m = booted.panel.wait_for_log(LIVE_LINE.replace(r"(\d+) bytes", r"(%d) bytes" % size), since=mark, timeout=20)
    assert m.group(2) == "internal" and int(m.group(3), 16) & 0x800, m.group(0)
    # The `alloc_fail` command is handled by an MQTT callback, so on mqtt_dispatch.
    assert m.group(4) == "mqtt_dispatch", m.group(0)
    assert m.group(5) == "heap_caps_malloc", m.group(0)
    assert (m.group(6), m.group(7)) == ("1", "1"), m.group(0)

    # The backtrace leads from the heap to the code that asked.
    pcs = [int(pc, 16) for pc in m.group(8).split()]
    assert len(pcs) >= 4, m.group(0)
    names = symbols(booted, pcs)
    assert names and names[0] == "heap_caps_alloc_failed", names
    assert any("force_failure_for_test" in name for name in names), names
    assert any("UpdateManager" in name for name in names), names

    # The same site again within the minute is counted, not logged.
    mark = booted.panel.mark()
    alloc_fail(booted, size)
    alloc_fail(booted, size)
    time.sleep(12)  # Two reporter ticks.
    assert booted.panel.log_lines(r"Failed allocation: %d bytes" % size, since=mark) == []


def test_a_restart_on_command_is_not_blamed_on_an_earlier_failure(booted):
    size = 32 * 1024 * 1024 + 8
    mark = booted.panel.mark()
    alloc_fail(booted, size)
    booted.panel.wait_for_log(r"Failed allocation: %d bytes" % size, since=mark, timeout=20)

    boots, mark = booted.panel.boots, booted.panel.mark()
    booted.manager.send_command("reboot")
    booted.panel.wait_for_reboot(boots)
    # The failure is still reported, but not as the reason the boot ended.
    booted.panel.wait_for_log(r"AllocFailMonitor: The previous boot had failed heap allocations, but did not end because of them "
                              r"\(1 in all; .*reset reason sw, requested %d bytes" % size, since=mark, timeout=180)
    assert not booted.panel.log_lines(r"The previous boot crashed", since=mark)
    assert scrape(booted)[("nspanel_boot_after_alloc_failure", "")] == 0

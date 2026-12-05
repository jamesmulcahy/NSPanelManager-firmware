"""Failed heap allocations and the reset reason on /metrics (lib/Metrics/AllocFailMonitor.cpp).

The firmware's QEMU-only `alloc_fail` command makes one allocation fail on purpose.
"""

import json
import re
import time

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

#!/usr/bin/env python3
"""Checks whether a firmware build contains the partition converter (lib/Repartition/Converter.*).

    check_no_converter.py absent  .pio/build/original_sonoff     # exit 1 if any converter code is in the ELF
    check_no_converter.py present .pio/build/original_sonoff_repartition   # exit 1 if none is: proves the check can fail

Only the envs original_sonoff_repartition and qemu_repartition (-DNSPM_REPARTITION) may contain it. The check reads the
linked firmware.elf two ways: its symbols (the converter's, the engine's, EspFlashOps, ConfigStore::stage_for_adoption,
which only the converter calls) and the converter's log strings in the binary. Either one is enough to fail.
"""
import glob
import os
import re
import subprocess
import sys

SYMBOLS = re.compile(r"Converter::|repartition::|EspFlashOps|ConfigStore::stage_for_adoption")
STRINGS = [b"NEITHER partition table verifies", b"Armed for v2", b"hop_already_tried", b"table_changed_before_write"]


def find_nm():
    candidates = glob.glob(os.path.expanduser("~/.platformio/packages/toolchain-xtensa-esp-elf/bin/xtensa-esp32-elf-nm"))
    candidates += glob.glob("/home/*/builds/pio-pioarduino/packages/toolchain-xtensa-esp-elf/bin/xtensa-esp32-elf-nm")
    for env_dir in (os.environ.get("PLATFORMIO_CORE_DIR"),):
        if env_dir:
            candidates += glob.glob(os.path.join(env_dir, "packages/toolchain-xtensa-esp-elf/bin/xtensa-esp32-elf-nm"))
    if not candidates:
        sys.exit("check_no_converter: xtensa-esp32-elf-nm not found")
    return candidates[0]


def main():
    if len(sys.argv) != 3 or sys.argv[1] not in ("absent", "present"):
        sys.exit(__doc__)
    mode, build_dir = sys.argv[1:]
    elf = os.path.join(build_dir, "firmware.elf")
    if not os.path.exists(elf):
        sys.exit("check_no_converter: no %s" % elf)
    out = subprocess.run([find_nm(), "-C", elf], capture_output=True, text=True, check=True).stdout
    symbols = sorted({line.split(" ", 2)[2] for line in out.splitlines() if len(line.split(" ", 2)) == 3 and SYMBOLS.search(line)})
    with open(elf, "rb") as f:
        data = f.read()
    strings = [s.decode() for s in STRINGS if s in data]
    found = bool(symbols or strings)
    print("%s: %d converter symbol(s), %d converter string(s)" % (build_dir, len(symbols), len(strings)))
    for item in symbols[:10] + strings:
        print("  " + item)
    if mode == "absent" and found:
        sys.exit("FAIL: converter code is in a build that must not have it")
    if mode == "present" and not found:
        sys.exit("FAIL: no converter code in the repartition build: this check cannot see it")
    print("OK")


if __name__ == "__main__":
    main()

"""Library: builds the flash and eFuse images QEMU boots from.

The flash image is what flashing a 4 MB part would leave: bootloader, partition table, OTA
data, app, and a LittleFS partition holding only a config.json, so the panel boots already
configured. The setup web UI is in the app, so every boot test also proves it is served from
flash. The image is merged by `esptool merge-bin`, as build_image.sh merges merged-flash.bin.
That script is not reused because it has no config.json partition and reads the original_sonoff
build directory rather than the qemu one; QEMU also needs the image padded to the full flash
size and the OTA data partition written.
"""

import csv
import hashlib
import json
import os
import shutil
import struct
import zlib
import subprocess
import sys
import tempfile
from typing import Dict, Optional

BOOTLOADER_OFFSET = 0x1000
PARTITION_TABLE_OFFSET = 0x8000

# idf.py qemu's default ESP32 eFuse block (tools/idf_py_actions/qemu_ext.py):
# chip revision 3, everything else zero. 124 bytes: BLK0 (7 words) + BLK1-3.
_DEFAULT_EFUSE = bytes.fromhex(
    "00000000000000000000000000800000000000000000100000000000000000000000000000000000"
    "00000000000000000000000000000000000000000000000000000000000000000000000000000000"
    "00000000000000000000000000000000000000000000000000000000000000000000000000000000"
    "00000000"
)


def _parse_int(text: str) -> int:
    text = text.strip()
    if text.upper().endswith("K"):
        return int(text[:-1], 0) * 1024
    if text.upper().endswith("M"):
        return int(text[:-1], 0) * 1024 * 1024
    return int(text, 0)


# The partition table layouts a panel can boot on (REPARTITION_PLAN.md). "v1" is today's: config.json on
# LittleFS ("spiffs"). "v2" has no LittleFS and keeps the config in the NVS partition "nvs_cfg".
LAYOUT_CSV = {"v1": "partitions.csv", "v2": "partitions_v2.csv"}
DEFAULT_LAYOUT = "v1"


def layout_csv_path(project_dir: str, layout: str = DEFAULT_LAYOUT) -> str:
    if layout not in LAYOUT_CSV:
        raise ValueError("layout must be one of %s, not %r" % (sorted(LAYOUT_CSV), layout))
    return os.path.join(project_dir, LAYOUT_CSV[layout])


def read_partitions(csv_path: str) -> Dict[str, Dict[str, int]]:
    parts = {}
    with open(csv_path) as f:
        for row in csv.reader(line for line in f if line.strip() and not line.lstrip().startswith("#")):
            name, _type, _subtype, offset, size = (c.strip() for c in row[:5])
            parts[name] = {"offset": _parse_int(offset), "size": _parse_int(size)}
    return parts


_TYPES = {"app": 0x00, "data": 0x01}
_SUBTYPES = {"factory": 0x00, "ota_0": 0x10, "ota_1": 0x11, "ota": 0x00, "nvs": 0x02, "coredump": 0x03, "spiffs": 0x82}


def partition_table_image(csv_path: str) -> bytes:
    """The binary partition table for a CSV with symbolic types and numeric offsets and sizes, as gen_esp32part.py
    writes it: 32-byte entries, then the MD5 entry, padded with 0xFF to 0xC00. Used for layouts the firmware
    build does not produce a partitions.bin for (v2)."""
    entries = b""
    with open(csv_path) as f:
        for row in csv.reader(line for line in f if line.strip() and not line.lstrip().startswith("#")):
            name, ptype, subtype, offset, size = (c.strip() for c in row[:5])
            flags = row[5].strip() if len(row) > 5 else ""
            entries += struct.pack("<2sBBLL16sL", b"\xaa\x50", _TYPES[ptype], _SUBTYPES[subtype], _parse_int(offset),
                                   _parse_int(size), name.encode(), 2 if flags == "encrypted" else 0)
    md5_entry = b"\xeb\xeb" + b"\xff" * 14 + hashlib.md5(entries).digest()
    return (entries + md5_entry).ljust(0xC00, b"\xff")


def nvs_image(entries: Dict[str, bytes], size: int, namespace: str = "nspm") -> bytes:
    """An NVS partition image holding `entries` in `namespace`: bytes as blobs, ints as u8 (ESP-IDF's
    nvs_partition_generator, the esp-idf-nvs-partition-gen package pinned in requirements.txt)."""
    with tempfile.TemporaryDirectory() as tmp:
        rows = ["key,type,encoding,value", "%s,namespace,," % namespace]
        for key, value in entries.items():
            if isinstance(value, int):
                rows.append("%s,data,u8,%d" % (key, value))
            else:
                path = os.path.join(tmp, key + ".bin")
                with open(path, "wb") as f:
                    f.write(value)
                rows.append("%s,file,binary,%s" % (key, path))
        csv_path = os.path.join(tmp, "nvs.csv")
        with open(csv_path, "w") as f:
            f.write("\n".join(rows) + "\n")
        out = os.path.join(tmp, "nvs.bin")
        subprocess.run([sys.executable, "-m", "esp_idf_nvs_partition_gen", "generate", csv_path, out, str(size)],
                       check=True, stdout=subprocess.DEVNULL)
        with open(out, "rb") as f:
            return f.read()


def otadata_image(slot: str) -> bytes:
    """The two otadata sectors (0x2000 bytes) that make the bootloader run `slot`: one valid esp_ota_select_entry_t
    with ota_seq 1 (ota_0) or 2 (ota_1), as esp_ota_set_boot_partition() writes it, and an erased second sector."""
    seq = {"ota_0": 1, "ota_1": 2}[slot]
    crc = zlib.crc32(struct.pack("<I", seq), 0xFFFFFFFF)  # esp_rom_crc32_le(UINT32_MAX, &ota_seq, 4)
    entry = struct.pack("<I20sII", seq, b"\xff" * 20, 0xFFFFFFFF, crc)
    return entry.ljust(0x1000, b"\xff") + b"\xff" * 0x1000


def find_mklittlefs() -> str:
    candidates = [
        os.environ.get("MKLITTLEFS"),
        shutil.which("mklittlefs"),
        os.path.expanduser("~/.platformio/packages/tool-mklittlefs/mklittlefs"),
    ]
    for c in candidates:
        if c and os.path.exists(c):
            return c
    raise FileNotFoundError("mklittlefs not found; set MKLITTLEFS or run `pio pkg install --global --tool platformio/tool-mklittlefs@~1.203.0`")


def build_littlefs(files: Dict[str, bytes], size: int, out_path: str) -> None:
    with tempfile.TemporaryDirectory() as tmp:
        root = os.path.join(tmp, "fs")
        os.makedirs(root)
        for name, content in files.items():
            dest = os.path.join(root, name)
            os.makedirs(os.path.dirname(dest), exist_ok=True)
            with open(dest, "wb") as f:
                f.write(content)
        # The page and block size the firmware mounts with (sdkconfig: CONFIG_LITTLEFS_PAGE_SIZE=256).
        subprocess.run([find_mklittlefs(), "-c", root, "-s", str(size), "-p", "256", "-b", "4096", out_path],
                       check=True, stdout=subprocess.DEVNULL)


def build_flash_image(build_dir: str, project_dir: str, panel_config: Optional[dict], out_path: str,
                      blank_littlefs: bool = False, raw_config_json: Optional[bytes] = None,
                      layout: str = DEFAULT_LAYOUT, nvs_cfg_image: Optional[bytes] = None,
                      main_nvs_image: Optional[bytes] = None, app_slot: str = "ota_0") -> None:
    """With `blank_littlefs` the partition is left erased (all 0xFF), as after a flash that wrote
    no filesystem image. `raw_config_json` is written as config.json in place of `panel_config`,
    byte for byte (an empty or corrupt file).

    On the "v2" layout there is no LittleFS: the config goes into the NVS partition "nvs_cfg" as the one blob
    firmware's ConfigStore reads (the same JSON as config.json, or `raw_config_json`), unless `nvs_cfg_image` gives
    the whole partition (all 0xFF if the config is None and no image is given: a blank nvs_cfg, as after a serial
    flash). `app_slot` is the slot the firmware is flashed to and otadata selects ("ota_1": a panel that was last updated
    over the air from ota_0, REPARTITION_PLAN.md step 2; the other slot stays erased). `main_nvs_image` is written into the main "nvs" partition (empty otherwise, as on every layout)."""
    parts = read_partitions(layout_csv_path(project_dir, layout))
    files = {}
    if raw_config_json is not None:
        files["config.json"] = raw_config_json
    elif panel_config is not None:
        files["config.json"] = json.dumps(panel_config, indent=2).encode()
    with tempfile.TemporaryDirectory() as tmp:
        regions = [(BOOTLOADER_OFFSET, os.path.join(build_dir, "bootloader.bin"))]
        if layout == DEFAULT_LAYOUT:
            regions.append((PARTITION_TABLE_OFFSET, os.path.join(build_dir, "partitions.bin")))
        else:
            table_path = os.path.join(tmp, "partitions.bin")
            with open(table_path, "wb") as f:
                f.write(partition_table_image(layout_csv_path(project_dir, layout)))
            regions.append((PARTITION_TABLE_OFFSET, table_path))
        ota_data = os.path.join(build_dir, "ota_data_initial.bin")
        if app_slot != "ota_0":
            ota_data = os.path.join(tmp, "otadata.bin")
            with open(ota_data, "wb") as f:
                f.write(otadata_image(app_slot))
        if os.path.exists(ota_data):
            regions.append((parts["otadata"]["offset"], ota_data))
        regions.append((parts[app_slot]["offset"], os.path.join(build_dir, "firmware.bin")))
        if layout == DEFAULT_LAYOUT:
            fs = parts["spiffs"]  # LittleFS lives in the partition named "spiffs" (lib/LittleFSManager)
            fs_path = os.path.join(tmp, "littlefs.bin")
            if blank_littlefs:
                with open(fs_path, "wb") as f:
                    f.write(b"\xff" * fs["size"])
            else:
                build_littlefs(files, fs["size"], fs_path)
            regions.append((fs["offset"], fs_path))
        else:
            if nvs_cfg_image is None and "config.json" in files:
                nvs_cfg_image = nvs_image({"config": files["config.json"]}, parts["nvs_cfg"]["size"])
            if nvs_cfg_image is not None:
                cfg_path = os.path.join(tmp, "nvs_cfg.bin")
                with open(cfg_path, "wb") as f:
                    f.write(nvs_cfg_image.ljust(parts["nvs_cfg"]["size"], b"\xff"))
                regions.append((parts["nvs_cfg"]["offset"], cfg_path))
        if main_nvs_image is not None:
            main_path = os.path.join(tmp, "nvs.bin")
            with open(main_path, "wb") as f:
                f.write(main_nvs_image.ljust(parts["nvs"]["size"], b"\xff"))
            regions.append((parts["nvs"]["offset"], main_path))
        regions.sort()
        args = [sys.executable, "-m", "esptool", "--chip", "esp32", "merge-bin", "-o", out_path,
                "--pad-to-size", "4MB"]
        for offset, path in regions:
            args += ["0x%x" % offset, path]
        subprocess.run(args, check=True, stdout=subprocess.DEVNULL)


def _crc8_mac(data: bytes) -> int:
    """esp_rom_efuse_mac_address_crc8: CRC-8/MAXIM (reflected poly 0x8C, init 0)."""
    crc = 0
    for byte in data:
        crc ^= byte
        for _ in range(8):
            crc = (crc >> 1) ^ 0x8C if crc & 1 else crc >> 1
    return crc


def build_efuse_image(mac: str, out_path: str) -> None:
    """Default eFuses with MAC_FACTORY and its CRC burned in.

    MAC_FACTORY is BLK0 bits 32..79 with mac[0] in the highest byte
    (esp_efuse_table.c), and MAC_FACTORY_CRC is bits 80..87.
    """
    octets = bytes(int(x, 16) for x in mac.split(":"))
    if len(octets) != 6:
        raise ValueError("bad MAC %r" % mac)
    efuse = bytearray(_DEFAULT_EFUSE)
    efuse[4:10] = octets[::-1]
    efuse[10] = _crc8_mac(octets)
    with open(out_path, "wb") as f:
        f.write(efuse)

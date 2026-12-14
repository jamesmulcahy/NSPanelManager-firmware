# Repartitioning an original_sonoff panel over the air

The Sonoff NSPanel (ESP32, 4 MB flash) ships with two 1728 KB firmware slots. The image is at about 90 % of a slot, so
the table has to change before it outgrows it. This page describes the layouts, how a panel moves from one to the
other, what cannot be undone, and how to recover a panel over serial. The full plan, with the reasoning and the test
matrix, is `REPARTITION_PLAN.md` in the working notes; fw #167 tracks it.

**Status.** The layouts, the config storage that follows the table, the slot-size report and the manager's size gate
are in the firmware. The converter itself (the code that rewrites the table) is a separate, opt-in build that is
still being written: it is described below as designed, not as shipped. **No fleet panel has been converted.**

## The two layouts

| Name | v1 (every panel today) | v2 |
|---|---|---|
| `nvs` | 0x9000, 0x5000 | unchanged |
| `otadata` | 0xE000, 0x2000 | unchanged |
| `ota_0` | 0x10000, 0x1B0000 (1728 KB) | 0x10000, 0x1F0000 (1984 KB) |
| `ota_1` | 0x1C0000, 0x1B0000 | 0x200000, 0x1EC000 (1968 KB) |
| `spiffs` (LittleFS) | 0x370000, 0x8F000 | gone |
| `nvs_cfg` | none | 0x3EC000, 0x4000 |
| `coredump` | 0x3FF000, 0x1000 | 0x3F0000, 0x10000 |

`partitions.csv` is v1 and `partitions_v2.csv` is v2. The usable image size is the smaller slot: 1728 KB on v1,
1968 KB on v2. Only `original_sonoff` has these tables; the ESP32-P4 board uses `partitions_p4.csv` (4 MB slots) and
is never repartitioned.

One binary runs on both layouts: the app reads its table from flash, it is not compiled for one. An image above
1728 KB needs v2, and a panel on v1 refuses it before it erases anything.

## Where the config lives

The config location follows the table (`lib/ConfigManager/ConfigStore.hpp`):

- **v1:** `/littlefs/config.json`, as it always was.
- **v2:** no LittleFS. The same JSON is one blob in NVS, namespace `nspm`, key `config`, in the `nvs_cfg` partition.
  A copy in the main `nvs` is a read fallback and follows every save. A panel that starts on v2 with `adopt=1` in the
  main `nvs` erases `nvs_cfg`, copies the config in, reads it back and then clears the marker; that step repeats if it
  is cut short. `nvs_cfg` is never erased otherwise, except by a save the user asks for when it cannot be initialised.
  Factory reset removes the stored config, not the partition.

## The update slot size and the manager

A panel reports the size in bytes of the slot its next firmware update is written to
(`BuildInfo.update_slot_size`, from `esp_ota_get_next_update_partition()`; see `lib/BuildIdentity`). It is in the
status report and in the `build` object of `register_request`. The slot is the one that is *not* running, so on v2 it
is 1968 KB when the panel runs `ota_0` and 1984 KB when it runs `ota_1`.

The manager compares the staged `firmware.bin` with it before it sends `firmware_update` or `firmware_update_force`.
An image that is larger is not sent; the manager log and the web UI name the panel, the image size and the slot size.
The panel's own check (`UpdateManager::_update_firmware_ota`) is unchanged and still refuses an image that does not
fit, before it erases anything, so the gate only makes the reason visible.

Older and newer pieces work together:

- Firmware without the field reports 0. The manager then assumes 1728 KB for an `original_sonoff` panel and does not
  check any other model (their tables differ).
- A manager without the gate ignores the unknown field.

## The converter (design)

Built only with `-DNSPM_REPARTITION` (environments `original_sonoff_repartition` and `qemu_repartition`), so the
normal `original_sonoff` binary contains none of it, and only for a panel that has been armed by an MQTT command
naming the layout on its MAC topic. The arming is stored in NVS and cleared before the table is written, so it cannot
loop.

It runs early in `app_main()`, after NVS and config load and before Wi-Fi and the display:

1. Preflight, all of which must pass or nothing changes: sonoff board with 4 MB physical flash; the 4 KB sector at
   0x8000 equal to the known v1 sector byte for byte; the bootloader header covers 4 MB; no flash encryption or secure
   boot; the running image is valid and fits both layouts' slots; the config was loaded from `config.json` (not
   defaults) and the main `nvs` has room for it.
2. On `ota_1`, first copy the image to `ota_0`, verify it, switch `otadata` and reboot.
3. Store the config in the main `nvs` with `adopt=1`; read it back and compare.
4. Build the v2 sector in RAM and repeat the checks.
5. Erase 0x8000, program one 256-byte page, read back the 4 KB and compare. This is the only unrecoverable moment.
6. On a mismatch, retry v2 up to three times, then write v1 back up to three times. If neither verifies, do not
   reboot: the running app does not need the table. Keep running and log an error.
7. Reboot into v2. The first boot adopts the config (above).

## Point of no return

- **The table write.** The bootloader reads a single copy of the table and nobody can fix it over the air. A power cut
  between the erase and the verified write leaves a panel that does not boot, and only a serial flash recovers it.
  The window is typically about 45 ms and at worst about 400 ms.
- **Firmware from before the config-follows-the-table change cannot find its config on v2.** It looks for
  `config.json` in a LittleFS partition that no longer exists, so it comes up in the setup access point with default
  settings. Never put such a build on a v2 panel; rolling a v2 panel back to old firmware is not a recovery path.
- Bootloader rollback is off, so right after a conversion `ota_1` is empty until the next OTA.

## Recovery over serial

Attach a USB-to-serial adapter to the panel's programming header (3V3, GND, TX, RX, and IO0 to ground while
resetting to enter the bootloader). Before any risky experiment, back up the whole flash:

```bash
esptool.py --chip esp32 --port /dev/ttyUSB0 read_flash 0x0 0x400000 backup.bin
```

- **A table that was cut mid-write (the panel does not boot; the console says `load partition table error!`).** Write
  a table back. The slots and the config were not touched. For v1, from the build directory:

  ```bash
  esptool.py --chip esp32 --port /dev/ttyUSB0 write_flash 0x8000 .pio/build/original_sonoff/partitions.bin
  ```

  If the panel was meant to end on v2, write the v2 table made from `partitions_v2.csv` with ESP-IDF's
  `gen_esp32part.py` instead.
- **A panel that is on v2 but lost its config, or runs a build that cannot read it (setup access point).** Reflash a
  complete image with `build_provisioned_image.sh` (below), or restore your backup.
- **Anything else.** Restore the backup: `esptool.py write_flash 0x0 backup.bin`.

## Building a complete image: `build_provisioned_image.sh --layout v2`

`build_provisioned_image.sh` makes a merged flash image with Wi-Fi and MQTT settings in it, for a first flash or a
serial recovery. `--layout v1` (the default) writes today's table and `config.json` in LittleFS. `--layout v2`
(sonoff only) writes the v2 table, `firmware.bin` at 0x10000, and the config as a blob in `nvs_cfg`:

```bash
cd firmware_espidf
pio run -e original_sonoff
./build_provisioned_image.sh --layout v2 sonoff provisioned-flash-sonoff-v2.bin
esptool.py write_flash 0x0 provisioned-flash-sonoff-v2.bin
```

It uses `gen_esp32part.py` from the ESP-IDF package that PlatformIO installs and the `esp-idf-nvs-partition-gen` Python package (`pip install esp-idf-nvs-partition-gen==0.4.0`). The image
contains the Wi-Fi and MQTT passwords; do not upload it to the manager. After flashing a v2 image the panel's
`update_slot_size` is 1968 KB (running `ota_0`), which the manager's gate uses.

#include "Converter.hpp"

#if defined(NSPM_REPARTITION) && defined(BOARD_SONOFF)

#include "EspFlashOps.hpp"
#include "PartitionTable.hpp"
#include "Preflight.hpp"
#include "TableWrite.hpp"
#include <ConfigStore.hpp>
#include <PanelRestart.hpp>
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <esp_flash.h>
#include <esp_efuse.h>
#include <esp_flash_partitions.h>
#include <esp_heap_caps.h>
#include <esp_image_format.h>
#include <esp_log.h>
#include <esp_ota_ops.h>
#include <esp_partition.h>
#include <esp_private/esp_flash_internal.h>
#include <esp_rom_md5.h>
#include <esp_secure_boot.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <nvs.h>
#include <nvs_flash.h>
#include <sdkconfig.h>
#include <string>

// REPARTITION_PLAN.md section 3. The sequence is split into named, non-inlined functions (step1_preflight ...
// step8_reboot) so that the end-to-end tests can put a gdb breakpoint on each.
//
// Where the table sector (0x8000) can be erased: only step5_write_table(), which only convert() calls, and convert()
// only after step1_preflight() (or the retry's equivalent) passed and step4_prepare_and_recheck() repeated checks 2
// and 5 immediately before. Nothing else in this file calls esp_flash_erase_region(), and EspFlashOps refuses to
// erase any address but 0x8000.

using namespace repartition;

namespace Converter {

namespace {

const char *TAG = "Repartition";

// The arming record, in the main nvs. Its own namespace, so ConfigStore never sees it.
const char *ARM_NAMESPACE = "nspm_rp";
const char *KEY_TARGET = "target"; // u8, 2 = v2
const char *KEY_HOPS = "hops";     // u8, step 2 reboots already spent on this arming
constexpr uint8_t TARGET_V2 = 2;
constexpr uint8_t MAX_HOPS = 1; // One copy to ota_0 and one reboot per arming, however it ends.

// The config copy ConfigStore::stage_for_adoption() writes (its namespace and keys), for removing it again.
const char *CONFIG_NAMESPACE = "nspm";
const char *KEY_CONFIG = "config";
const char *KEY_ADOPT = "adopt";

constexpr size_t MAX_CONFIG_BYTES = 16 * 1024;
constexpr size_t COPY_ERASE_STEP = 64 * 1024;
constexpr TickType_t ALARM_PERIOD = pdMS_TO_TICKS(30000);

// The MD5 entry's digest of the v2 table, from the fixture gen_esp32part.py made (test/host/repartition/fixtures/v2.bin).
// The table's MD5 is made with the ROM's MD5 here. Preflight check 2 proves it right on the v1 entries; this proves it on
// the v2 ones, from a source that is not the same code: a wrong digest would make the bootloader reject the table.
const uint8_t V2_TABLE_MD5[16] = {0x38, 0xeb, 0x87, 0xa9, 0xc4, 0x58, 0x1f, 0x5e, 0xd3, 0x76, 0xbe, 0x26, 0x0a, 0xf3, 0xf7, 0xb2};

// PanelRestart::hold is this file's "the write left no table that verifies": while it is set nothing restarts the panel.
std::atomic<bool> g_job_running{false};
std::atomic<bool> g_alarm_started{false};

void rom_md5(const uint8_t *data, size_t length, uint8_t out[16]) {
  md5_context_t context;
  esp_rom_md5_init(&context);
  esp_rom_md5_update(&context, data, (uint32_t)length);
  esp_rom_md5_final(out, &context);
}

void refuse(const char *check) {
  ESP_LOGE(TAG, "Refusing to convert: check '%s' failed. The partition table was not changed.", check);
}

// ---- the arming record ---------------------------------------------------------------------------------------------

bool arm_read(uint8_t *target, uint8_t *hops) {
  nvs_handle_t handle;
  if (nvs_open(ARM_NAMESPACE, NVS_READONLY, &handle) != ESP_OK) {
    return false;
  }
  bool armed = nvs_get_u8(handle, KEY_TARGET, target) == ESP_OK;
  if (nvs_get_u8(handle, KEY_HOPS, hops) != ESP_OK) {
    *hops = 0;
  }
  nvs_close(handle);
  return armed;
}

bool arm_write(uint8_t target, uint8_t hops) {
  nvs_handle_t handle;
  if (nvs_open(ARM_NAMESPACE, NVS_READWRITE, &handle) != ESP_OK) {
    return false;
  }
  bool ok = nvs_set_u8(handle, KEY_TARGET, target) == ESP_OK && nvs_set_u8(handle, KEY_HOPS, hops) == ESP_OK && nvs_commit(handle) == ESP_OK;
  nvs_close(handle);
  uint8_t read_target = 0, read_hops = 0;
  return ok && arm_read(&read_target, &read_hops) && read_target == target && read_hops == hops;
}

// Removes the arming and reads it back: true only if it is gone.
bool arm_clear_verified() {
  nvs_handle_t handle;
  esp_err_t err = nvs_open(ARM_NAMESPACE, NVS_READWRITE, &handle);
  if (err != ESP_OK) {
    return false;
  }
  bool ok = nvs_erase_all(handle) == ESP_OK && nvs_commit(handle) == ESP_OK;
  nvs_close(handle);
  uint8_t target = 0, hops = 0;
  return ok && !arm_read(&target, &hops);
}

// Takes the staged config copy away again after a conversion that did not happen: on v1 nothing reads it, but a later
// serial flash of the v2 table would adopt it, and by then it would be old.
void unstage_config() {
  nvs_handle_t handle;
  if (nvs_open(CONFIG_NAMESPACE, NVS_READWRITE, &handle) != ESP_OK) {
    return;
  }
  esp_err_t first = nvs_erase_key(handle, KEY_ADOPT); // The marker first, as ConfigStore::discard_fallback() does.
  esp_err_t second = nvs_erase_key(handle, KEY_CONFIG);
  if ((first == ESP_OK || second == ESP_OK) && nvs_commit(handle) != ESP_OK) {
    ESP_LOGW(TAG, "Could not remove the staged config copy.");
  }
  nvs_close(handle);
}

// ---- what the panel looks like ---------------------------------------------------------------------------------------

struct Run {
  uint8_t *base = nullptr; // One internal-RAM allocation, cut into four sectors.
  uint8_t *sector = nullptr;   // The table sector as last read.
  uint8_t *v2 = nullptr;       // The v2 sector image.
  uint8_t *v1 = nullptr;       // The v1 sector image.
  uint8_t *readback = nullptr; // write_table()'s read-back buffer.
  size_t v2_used = 0;
  size_t v1_used = 0;
  PreflightFacts facts{};
  const esp_partition_t *running = nullptr;
  bool config_ok = false;
  std::string json;

  bool allocate() {
    // Internal RAM, so that esp_flash reads and writes it directly (no bounce buffer is allocated).
    base = (uint8_t *)heap_caps_malloc(4 * kSectorBytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (base == nullptr) {
      return false;
    }
    sector = base;
    v2 = base + kSectorBytes;
    v1 = base + 2 * kSectorBytes;
    readback = base + 3 * kSectorBytes;
    return true;
  }
  ~Run() { heap_caps_free(base); }
};

bool entry_matches(const esp_partition_t *partition, const char *name) {
  const Layout v1 = layout_v1();
  for (size_t i = 0; i < v1.count; i++) {
    if (strcmp(v1.entries[i].name, name) == 0) {
      return partition->address == v1.entries[i].offset && partition->size == v1.entries[i].size;
    }
  }
  return false;
}

// Check 2's fact: the table sector, read now.
void gather_table(Run &run, EspFlashOps &ops) {
  bool read_ok = ops.read(kTableAddress, run.sector, kSectorBytes);
  run.facts.table_sector = read_ok ? run.sector : nullptr;
  run.facts.table_sector_bytes = read_ok ? kSectorBytes : 0;
}

// Check 5's facts: the running image is good, fits, and which slot it runs from. Verifies the whole image (SHA-256 and checksum).
void gather_image(Run &run) {
  run.running = esp_ota_get_running_partition();
  run.facts.running_slot = RunningSlot::kOther;
  run.facts.running_image_valid = false;
  run.facts.running_image_bytes = 0;
  if (run.running == nullptr || run.running->type != ESP_PARTITION_TYPE_APP) {
    return;
  }
  if (run.running->subtype == ESP_PARTITION_SUBTYPE_APP_OTA_0 && entry_matches(run.running, "ota_0")) {
    run.facts.running_slot = RunningSlot::kOta0;
  } else if (run.running->subtype == ESP_PARTITION_SUBTYPE_APP_OTA_1 && entry_matches(run.running, "ota_1")) {
    run.facts.running_slot = RunningSlot::kOta1;
  }
  esp_partition_pos_t position = {run.running->address, run.running->size};
  esp_image_metadata_t metadata;
  memset(&metadata, 0, sizeof(metadata));
  if (esp_image_verify(ESP_IMAGE_VERIFY, &position, &metadata) == ESP_OK) {
    run.facts.running_image_valid = true;
    run.facts.running_image_bytes = metadata.image_len;
  }
}

// How many bytes of the main nvs a copy of the config needs. Room for the old blob and the new one together (a replace
// writes the new one before it drops the old), each as its index entry, one header entry per chunk and the data in
// 32-byte entries, then the marker, the namespace entry and some slack for page boundaries.
uint32_t nvs_bytes_needed(size_t config_bytes) {
  const uint32_t chunks = config_bytes / 3500 + 2;
  const uint32_t per_blob = 1 + chunks + (uint32_t)((config_bytes + 31) / 32);
  return (2 * per_blob + 2 + 64) * 32;
}

// The blob ConfigManager loaded this boot, byte for byte.
bool read_config_json(std::string *json) {
  FILE *file = fopen("/littlefs/config.json", "r");
  if (file == nullptr) {
    return false;
  }
  long size = fseek(file, 0, SEEK_END) == 0 ? ftell(file) : -1;
  bool ok = size > 0 && (size_t)size <= MAX_CONFIG_BYTES && fseek(file, 0, SEEK_SET) == 0;
  if (ok) {
    json->assign((size_t)size, '\0');
    ok = fread(&(*json)[0], 1, (size_t)size, file) == (size_t)size;
  }
  fclose(file);
  return ok;
}

// Checks 1, 3, 4 and 6's facts, which cannot change between the first preflight and the write.
void gather_static(Run &run, EspFlashOps &ops) {
  run.facts.board_is_sonoff = true; // Compiled only for BOARD_SONOFF.
  uint32_t physical = 0;
  run.facts.physical_flash_bytes = esp_flash_get_physical_size(esp_flash_default_chip, &physical) == ESP_OK ? physical : 0;

  uint8_t header[4] = {0, 0, 0, 0};
  // The bootloader image header: byte 3's high nibble is the flash size.
  uint8_t *scratch = run.readback; // Internal RAM; free at this point.
  run.facts.bootloader_header_read = ops.read(CONFIG_BOOTLOADER_OFFSET_IN_FLASH, scratch, 16);
  if (run.facts.bootloader_header_read) {
    memcpy(header, scratch, 4);
  }
  run.facts.bootloader_flash_size_code = header[3] >> 4;

  run.facts.flash_encryption_enabled = esp_efuse_is_flash_encryption_enabled();
  run.facts.secure_boot_enabled = esp_secure_boot_enabled();

  // Counted here, so that a panel without the room is refused before step 2 copies anything.
  run.facts.config_loaded_from_file = run.config_ok && read_config_json(&run.json);
  run.facts.config_nvs_bytes_needed = nvs_bytes_needed(run.json.size());
  nvs_stats_t stats;
  run.facts.nvs_free_bytes = nvs_get_stats(NULL, &stats) == ESP_OK ? (uint32_t)(stats.available_entries * 32) : 0;
}

// ---- the steps ---------------------------------------------------------------------------------------------------------

// Step 1: every check of REPARTITION_PLAN.md section 3. kRefused names the first that failed.
__attribute__((noinline, used)) PreflightResult step1_preflight(Run &run, EspFlashOps &ops, bool retry) {
  gather_static(run, ops);
  gather_table(run, ops);
  gather_image(run);
  if (!retry) {
    return preflight(run.facts, rom_md5);
  }
  // A retry starts from a table that is, by definition, not v1, so check 2 cannot pass. The caller has verified that the
  // sector read back and is neither v1 nor v2; the other checks run as always, with a v1 sector standing in for check 2.
  run.v1_used = build_sector_image(layout_v1(), rom_md5, run.v1);
  PreflightFacts facts = run.facts;
  facts.table_sector = run.v1;
  facts.table_sector_bytes = kSectorBytes;
  PreflightResult result = preflight(facts, rom_md5);
  if (result.verdict == PreflightVerdict::kHopToOta0First) {
    return PreflightResult{PreflightVerdict::kRefused, RefusalReason::kRunningSlotUnknown}; // Only ever retried from ota_0.
  }
  return result;
}

[[noreturn]] __attribute__((noinline, used)) void step8_reboot(const char *why) {
  // No esp_partition call from here on: it still caches the v1 table. The shutdown handlers registered at this point
  // are esp_wifi_stop (wifi_default.c) and the RTC time sync (esp_timer system_time.c): neither writes flash. Nothing in
  // lib/, src/ or the managed components registers one.
  ESP_LOGW(TAG, "%s Rebooting now.", why);
  PanelRestart::restart();
}

// Step 2: running from ota_1. Copy the image to ota_0, check it, make ota_0 the boot slot and reboot. Returns only if
// it did not reboot; the table has not been touched. Bounded: a record of the attempt is stored before anything is
// copied, and a second attempt on the same arming is refused, so a boot slot that does not change cannot loop.
__attribute__((noinline, used)) void step2_hop_to_ota0(Run &run, uint8_t hops) {
  if (hops >= MAX_HOPS) {
    refuse("hop_already_tried");
    return;
  }
  if (!arm_write(TARGET_V2, hops + 1)) {
    refuse("hop_record_not_stored");
    return;
  }
  const esp_partition_t *dst = esp_partition_find_first(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_OTA_0, NULL);
  const esp_partition_t *src = run.running;
  if (dst == nullptr || !entry_matches(dst, "ota_0") || src == nullptr || src == dst) {
    refuse("ota_0_partition");
    return;
  }
  const uint32_t length = run.facts.running_image_bytes;
  const uint32_t padded = (length + kSectorBytes - 1) / kSectorBytes * kSectorBytes;
  if (length == 0 || padded > dst->size) {
    refuse("image_fits_ota_0");
    return;
  }
  ESP_LOGW(TAG, "Running from ota_1: copying the %lu-byte image to ota_0.", (unsigned long)length);
  for (uint32_t offset = 0; offset < padded; offset += COPY_ERASE_STEP) {
    if (esp_partition_erase_range(dst, offset, std::min<uint32_t>(COPY_ERASE_STEP, padded - offset)) != ESP_OK) {
      refuse("erase_ota_0");
      return;
    }
    vTaskDelay(1);
  }
  for (uint32_t offset = 0; offset < length; offset += kSectorBytes) {
    const size_t n = std::min<uint32_t>(kSectorBytes, length - offset);
    if (esp_partition_read(src, offset, run.sector, n) != ESP_OK || esp_partition_write(dst, offset, run.sector, n) != ESP_OK) {
      refuse("copy_to_ota_0");
      return;
    }
  }
  // Verified before otadata is touched: every byte against the running image, then the image's own checksum and hash.
  for (uint32_t offset = 0; offset < length; offset += kSectorBytes) {
    const size_t n = std::min<uint32_t>(kSectorBytes, length - offset);
    if (esp_partition_read(src, offset, run.sector, n) != ESP_OK || esp_partition_read(dst, offset, run.readback, n) != ESP_OK ||
        memcmp(run.sector, run.readback, n) != 0) {
      refuse("ota_0_copy_differs");
      return;
    }
  }
  esp_partition_pos_t position = {dst->address, dst->size};
  esp_image_metadata_t metadata;
  memset(&metadata, 0, sizeof(metadata));
  if (esp_image_verify(ESP_IMAGE_VERIFY, &position, &metadata) != ESP_OK || metadata.image_len != length) {
    refuse("ota_0_image_invalid");
    return;
  }
  if (esp_ota_set_boot_partition(dst) != ESP_OK) {
    refuse("switch_boot_slot");
    return;
  }
  const esp_partition_t *boot = esp_ota_get_boot_partition();
  if (boot == nullptr || boot->address != dst->address) {
    refuse("boot_slot_not_switched");
    return;
  }
  step8_reboot("Copied the image to ota_0 and made it the boot slot.");
}

// Step 3: the config into the main nvs, read back and compared, with the adoption marker last.
__attribute__((noinline, used)) bool step3_stage_config(Run &run) {
  if (!read_config_json(&run.json)) {
    refuse("config_json_readable");
    return false;
  }
  if (nvs_bytes_needed(run.json.size()) > run.facts.nvs_free_bytes) {
    refuse("nvs_room_for_config");
    return false;
  }
  if (ConfigStore::stage_for_adoption(run.json) != ESP_OK) {
    refuse("stage_config");
    return false;
  }
  return true;
}

// Step 4: build both sector images in internal RAM, and repeat checks 2 and 5 right before the erase.
__attribute__((noinline, used)) bool step4_prepare_and_recheck(Run &run, EspFlashOps &ops, bool retry) {
  run.v2_used = build_sector_image(layout_v2(), rom_md5, run.v2);
  run.v1_used = build_sector_image(layout_v1(), rom_md5, run.v1);
  if (run.v2_used < 32 || run.v1_used < 32 || memcmp(run.v2 + run.v2_used - 16, V2_TABLE_MD5, 16) != 0) {
    refuse("v2_image_md5");
    return false;
  }
  // Check 2 again, on a fresh read: still the known v1 sector, byte for byte (a retry: still neither v1 nor v2).
  gather_table(run, ops);
  if (run.facts.table_sector == nullptr) {
    refuse("table_sector_read");
    return false;
  }
  const bool is_v1 = memcmp(run.sector, run.v1, kSectorBytes) == 0;
  const bool is_v2 = memcmp(run.sector, run.v2, kSectorBytes) == 0;
  if (retry ? (is_v1 || is_v2) : !is_v1) {
    refuse("table_changed_before_write");
    return false;
  }
  // Check 5 again, on a fresh verify of the running image. In normal mode the whole preflight is run once more, and
  // must say go: that includes check 2 on the sector just read.
  gather_image(run);
  PreflightResult again;
  if (retry) {
    PreflightFacts facts = run.facts;
    facts.table_sector = run.v1;
    facts.table_sector_bytes = kSectorBytes;
    again = preflight(facts, rom_md5);
  } else {
    again = preflight(run.facts, rom_md5);
  }
  if (again.verdict != PreflightVerdict::kGo) {
    refuse(again.verdict == PreflightVerdict::kRefused ? refusal_name(again.reason) : "running_slot_changed");
    return false;
  }
  return true;
}

// Puts the flash chip's protection against writes to the table back, on every way out of the table write.
class ProtectionOff {
public:
  esp_err_t off() {
    touched_ = true;
    return esp_flash_set_dangerous_write_protection(esp_flash_default_chip, false);
  }
  esp_err_t restore() {
    if (!touched_) {
      return ESP_OK;
    }
    const esp_err_t err = esp_flash_set_dangerous_write_protection(esp_flash_default_chip, true);
    touched_ = err != ESP_OK; // A failed restore is tried again by the destructor.
    return err;
  }
  ~ProtectionOff() { restore(); }

private:
  bool touched_ = false;
};

// Steps 5 to 7: the erase, the program, the read-back, the retries. The only code that erases 0x8000. The protection is
// off for exactly this call. `protection_failed` is set if it could not be switched off: then nothing was written.
__attribute__((noinline, used)) WriteResult step5_write_table(Run &run, EspFlashOps &ops, bool *protection_failed, bool *protection_restored) {
  ProtectionOff guard;
  *protection_failed = false;
  *protection_restored = true;
  if (guard.off() != ESP_OK) {
    *protection_failed = true;
    return WriteResult{WriteOutcome::kNotAttempted, 0, 0}; // guard's destructor restores it
  }
  WriteResult result = write_table(ops, rom_md5, SectorImage{run.v2, run.v2_used}, SectorImage{run.v1, run.v1_used}, run.readback);
  *protection_restored = guard.restore() == ESP_OK;
  return result;
}

void alarm_task(void *) {
  while (PanelRestart::hold) {
    ESP_LOGE(TAG, "The partition table at 0x8000 does not verify, and this panel must not be restarted: it would not boot. "
                  "Send {\"command\": \"repartition\", \"layout\": \"v2\"} to try the write again, or reflash over serial.");
    vTaskDelay(ALARM_PERIOD);
  }
  g_alarm_started = false;
  vTaskDelete(NULL);
}

void start_alarm() {
  if (!g_alarm_started.exchange(true)) {
    if (xTaskCreate(alarm_task, "repart_alarm", 3072, NULL, 2, NULL) != pdPASS) {
      g_alarm_started = false;
    }
  }
}

// Steps 3 to 8 after a preflight that said go (or, `retry`, the equivalent). Returns only if the panel did not reboot.
void convert(Run &run, EspFlashOps &ops, bool retry) {
  if (!retry) {
    // The arming survived step 2's reboot. It goes now, and is read back gone, before anything can erase the table.
    if (!arm_clear_verified()) {
      refuse("arming_not_cleared");
      return;
    }
  }
  if (!step3_stage_config(run)) {
    unstage_config();
    return;
  }
  if (!step4_prepare_and_recheck(run, ops, retry)) {
    unstage_config();
    return;
  }
  bool protection_failed = false, protection_restored = true;
  const WriteResult result = step5_write_table(run, ops, &protection_failed, &protection_restored);
  if (!protection_restored) {
    ESP_LOGE(TAG, "Could not switch the flash write protection back on.");
  }
  switch (result.outcome) {
  case WriteOutcome::kV2VerifiedReboot:
    PanelRestart::hold = false;
    step8_reboot("The v2 partition table is written and reads back exactly."); // No flash access in between.
  case WriteOutcome::kV1Restored:
    PanelRestart::hold = false;
    ESP_LOGE(TAG, "The v2 table did not verify (%d tries); the v1 table does. Not converted.", result.v2_attempts);
    unstage_config();
    return;
  case WriteOutcome::kNotAttempted:
    refuse(protection_failed ? "write_protection_switch" : "table_images_valid");
    unstage_config();
    return;
  case WriteOutcome::kNeitherVerifies:
    break;
  }
  // Step 7: no table verifies. The running app does not need it, so keep running; a restart would not boot.
  PanelRestart::hold = true;
  ESP_LOGE(TAG, "NEITHER partition table verifies after %d v2 and %d v1 tries. DO NOT RESTART THE PANEL.", result.v2_attempts, result.v1_attempts);
  start_alarm();
}

// What the table sector holds: exactly v2, exactly v1, or something else (or unreadable).
enum class Sector { kV1, kV2, kOther };

Sector classify_sector(Run &run, EspFlashOps &ops) {
  run.v2_used = build_sector_image(layout_v2(), rom_md5, run.v2);
  run.v1_used = build_sector_image(layout_v1(), rom_md5, run.v1);
  if (run.v2_used == 0 || run.v1_used == 0 || !ops.read(kTableAddress, run.sector, kSectorBytes)) {
    return Sector::kOther;
  }
  if (memcmp(run.sector, run.v2, kSectorBytes) == 0) {
    return Sector::kV2;
  }
  return memcmp(run.sector, run.v1, kSectorBytes) == 0 ? Sector::kV1 : Sector::kOther;
}

void job(bool retry, esp_err_t config_load_result) {
  Run run;
  EspFlashOps ops;
  if (!run.allocate()) {
    refuse("memory");
    if (!retry) {
      arm_clear_verified();
    }
    return;
  }
  run.config_ok = config_load_result == ESP_OK && !ConfigStore::uses_nvs();

  uint8_t target = 0, hops = 0;
  if (retry) {
    switch (classify_sector(run, ops)) {
    case Sector::kV2:
      PanelRestart::hold = false;
      step8_reboot("The table now reads as v2.");
    case Sector::kV1:
      ESP_LOGW(TAG, "The partition table reads as v1 again. Nothing to retry.");
      PanelRestart::hold = false;
      return;
    case Sector::kOther:
      // Step 3 stages the config again. The copy from the failed try would only count against the room in the nvs.
      unstage_config();
      break;
    }
  } else {
    if (!arm_read(&target, &hops)) {
      ESP_LOGI(TAG, "Not armed. Booting normally.");
      return;
    }
    if (target != TARGET_V2) {
      refuse("unknown_target_layout");
      arm_clear_verified();
      return;
    }
    ESP_LOGW(TAG, "Armed for v2 (step 2 tries so far: %u).", hops);
  }

  const PreflightResult verdict = step1_preflight(run, ops, retry);
  if (verdict.verdict == PreflightVerdict::kRefused) {
    refuse(refusal_name(verdict.reason));
    if (!retry) {
      arm_clear_verified(); // Otherwise every boot would run the preflight again.
    }
    return;
  }
  if (verdict.verdict == PreflightVerdict::kHopToOta0First) {
    step2_hop_to_ota0(run, hops); // Returns only if it did not reboot.
    arm_clear_verified();
    return;
  }
  convert(run, ops, retry);
}

struct JobArgs {
  bool retry;
  esp_err_t config_load_result;
};
std::atomic<bool> g_boot_job_done{false};
std::atomic<int> g_boot_config_result{ESP_FAIL}; // What the boot's config load returned, for a retry.

void job_task(void *argument) {
  const JobArgs args = *static_cast<JobArgs *>(argument);
  job(args.retry, args.config_load_result);
  if (args.retry) {
    g_job_running = false;
  } else {
    g_boot_job_done = true;
  }
  vTaskDelete(NULL);
}

} // namespace

void run_at_boot(esp_err_t config_load_result) {
  // On a task of its own: esp_image_verify() and the copy need more stack than app_main has.
  static JobArgs args;
  g_boot_config_result = config_load_result;
  args = JobArgs{false, config_load_result};
  if (xTaskCreate(job_task, "repartition", 10240, &args, 5, NULL) != pdPASS) {
    ESP_LOGE(TAG, "No task for the converter. Booting normally.");
    return;
  }
  while (!g_boot_job_done) {
    vTaskDelay(pdMS_TO_TICKS(100));
  }
}

void arm_command(const char *layout) {
  if (strcmp(layout, "v2") == 0) {
    if (PanelRestart::hold) {
      if (g_job_running.exchange(true)) {
        ESP_LOGW(TAG, "A retry is already running.");
        return;
      }
      static JobArgs args;
      args = JobArgs{true, (esp_err_t)g_boot_config_result.load()};
      if (xTaskCreate(job_task, "repartition", 10240, &args, 2, NULL) != pdPASS) {
        g_job_running = false;
        ESP_LOGE(TAG, "No task for the retry.");
      }
      return;
    }
    if (arm_write(TARGET_V2, 0)) {
      ESP_LOGW(TAG, "Armed for v2. The next boot converts the partition table if every check passes.");
    } else {
      ESP_LOGE(TAG, "Could not store the arming.");
    }
  } else if (strcmp(layout, "none") == 0) {
    ESP_LOGW(TAG, "%s", arm_clear_verified() ? "Disarmed." : "Could not clear the arming.");
  } else {
    ESP_LOGW(TAG, "Unknown layout '%s'. Ignored.", layout);
  }
}

} // namespace Converter

#endif

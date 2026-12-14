#include "PartitionSurvey.hpp"
#include <cstdio>
#include <cstring>
#include <esp_flash.h>
#include <esp_log.h>
#include <esp_ota_ops.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <nvs.h>
#include <psa/crypto.h>

static const char *TAG = "PartitionSurvey";

static constexpr uint32_t BOOTLOADER_OFFSET = CONFIG_BOOTLOADER_OFFSET_IN_FLASH;
static constexpr uint32_t TABLE_OFFSET = CONFIG_PARTITION_TABLE_OFFSET;
static constexpr uint32_t TABLE_SIZE = 0x1000;
static constexpr size_t CHUNK = 1024; // a multiple of the 32-byte table entry

// The one place that knows where the config lives. Phase C moves it from /littlefs/config.json: change this and nothing else.
static long config_size() {
  FILE *file = fopen("/littlefs/config.json", "r");
  if (file == nullptr) {
    return 0;
  }
  long size = fseek(file, 0, SEEK_END) == 0 ? ftell(file) : 0;
  fclose(file);
  return size > 0 ? size : 0;
}

struct Sha256 {
  psa_hash_operation_t op = PSA_HASH_OPERATION_INIT;
  bool ok = false;
  Sha256() { ok = psa_crypto_init() == PSA_SUCCESS && psa_hash_setup(&op, PSA_ALG_SHA_256) == PSA_SUCCESS; }
  void update(const uint8_t *data, size_t length) { ok = ok && psa_hash_update(&op, data, length) == PSA_SUCCESS; }
  // 64 hex characters and a NUL, or "unreadable".
  void finish(char *out) {
    uint8_t digest[32];
    size_t length = 0;
    if (!ok || psa_hash_finish(&op, digest, sizeof(digest), &length) != PSA_SUCCESS || length != sizeof(digest)) {
      strcpy(out, "unreadable");
      return;
    }
    for (int i = 0; i < 32; i++) {
      snprintf(out + 2 * i, 3, "%02x", digest[i]);
    }
  }
};

namespace {
struct Entry {
  const char *name;
  uint32_t offset;
  uint32_t size;
};
// REPARTITION_PLAN.md section 1, in table order. Compared by offsets and sizes, not by hash: it needs no
// knowledge of the table's byte encoding, and a table that differs in any partition reads "other".
const Entry V1[] = {{"nvs", 0x9000, 0x5000}, {"otadata", 0xE000, 0x2000}, {"ota_0", 0x10000, 0x1B0000},
                    {"ota_1", 0x1C0000, 0x1B0000}, {"spiffs", 0x370000, 0x8F000}, {"coredump", 0x3FF000, 0x1000}};
const Entry V2[] = {{"nvs", 0x9000, 0x5000}, {"otadata", 0xE000, 0x2000}, {"ota_0", 0x10000, 0x1F0000},
                    {"ota_1", 0x200000, 0x1EC000}, {"nvs_cfg", 0x3EC000, 0x4000}, {"coredump", 0x3F0000, 0x10000}};
constexpr int LAYOUT_ENTRIES = 6;

void le32(const uint8_t *p, uint32_t *out) {
  *out = p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t)p[3] << 24);
}
} // namespace

// Reads the table sector, returning its hash and layout ("v1", "v2", "other") in the arguments.
static void survey_table(char *hash, const char **layout) {
  uint8_t *buffer = (uint8_t *)malloc(CHUNK);
  Sha256 sha;
  int entries = 0, match_v1 = 0, match_v2 = 0;
  bool ended = false;
  bool read_ok = buffer != nullptr;
  for (uint32_t at = 0; read_ok && at < TABLE_SIZE; at += CHUNK) {
    read_ok = esp_flash_read(esp_flash_default_chip, buffer, TABLE_OFFSET + at, CHUNK) == ESP_OK;
    if (!read_ok) {
      break;
    }
    sha.update(buffer, CHUNK);
    for (size_t i = 0; i < CHUNK && !ended; i += 32) {
      const uint8_t *e = buffer + i;
      if (e[0] != 0xAA || e[1] != 0x50) { // 0xEBEB (MD5 entry) or 0xFFFF (end): the partitions are over
        ended = true;
        break;
      }
      uint32_t offset, size;
      le32(e + 4, &offset);
      le32(e + 8, &size);
      char name[17] = {};
      memcpy(name, e + 12, 16);
      if (entries < LAYOUT_ENTRIES) {
        match_v1 += !strcmp(name, V1[entries].name) && offset == V1[entries].offset && size == V1[entries].size;
        match_v2 += !strcmp(name, V2[entries].name) && offset == V2[entries].offset && size == V2[entries].size;
      }
      entries++;
    }
    vTaskDelay(1);
  }
  free(buffer);
  if (!read_ok) {
    strcpy(hash, "unreadable");
    *layout = "unknown";
    return;
  }
  sha.finish(hash);
  *layout = entries != LAYOUT_ENTRIES ? "other" : match_v1 == LAYOUT_ENTRIES ? "v1" : match_v2 == LAYOUT_ENTRIES ? "v2" : "other";
}

// The bootloader image: header, segments, checksum, and the digest when one is appended. Returns its length (0 if
// it does not parse), fills the hash, the flash size from its header, and the IDF version from its description.
static uint32_t survey_bootloader(char *hash, int *header_flash_mb, char *idf_version) {
  const uint32_t room = TABLE_OFFSET - BOOTLOADER_OFFSET;
  uint8_t head[24];
  strcpy(hash, "unreadable");
  *header_flash_mb = 0;
  strcpy(idf_version, "unknown");
  if (esp_flash_read(esp_flash_default_chip, head, BOOTLOADER_OFFSET, sizeof(head)) != ESP_OK || head[0] != 0xE9 || head[1] > 16) {
    return 0;
  }
  *header_flash_mb = (head[3] >> 4) <= 4 ? 1 << (head[3] >> 4) : 0; // 0 = 1 MB ... 4 = 16 MB
  uint32_t end = sizeof(head);
  for (int i = 0; i < head[1]; i++) {
    uint8_t segment[8];
    uint32_t length;
    if (esp_flash_read(esp_flash_default_chip, segment, BOOTLOADER_OFFSET + end, sizeof(segment)) != ESP_OK) {
      return 0;
    }
    le32(segment + 4, &length);
    end += sizeof(segment) + length;
    if (end > room) {
      return 0;
    }
  }
  end = (end + 1 + 15) & ~15u; // the checksum byte ends a 16-byte block
  if (head[23] == 1) {
    end += 32; // the appended SHA-256
  }
  if (end > room) {
    return 0;
  }
  // The description (IDF 5.4 and later) starts the first segment's data. Older bootloaders have none: "unknown".
  uint8_t desc[40];
  if (esp_flash_read(esp_flash_default_chip, desc, BOOTLOADER_OFFSET + 32, sizeof(desc)) == ESP_OK && desc[0] == 80 && desc[8] != 0) {
    desc[39] = 0;
    bool printable = true;
    for (int i = 8; desc[i]; i++) {
      printable = printable && desc[i] >= 0x20 && desc[i] <= 0x7e;
    }
    if (printable) {
      strcpy(idf_version, (const char *)desc + 8);
    }
  }
  uint8_t *buffer = (uint8_t *)malloc(CHUNK);
  if (buffer == nullptr) {
    return 0;
  }
  Sha256 sha;
  for (uint32_t at = 0; at < end; at += CHUNK) {
    size_t n = end - at < CHUNK ? end - at : CHUNK;
    if (esp_flash_read(esp_flash_default_chip, buffer, BOOTLOADER_OFFSET + at, n) != ESP_OK) {
      free(buffer);
      return 0;
    }
    sha.update(buffer, n);
    vTaskDelay(1);
  }
  free(buffer);
  sha.finish(hash);
  return end;
}

void PartitionSurvey::log_survey() {
  char table_hash[65], boot_hash[65], idf[40];
  const char *layout;
  int header_mb;
  survey_table(table_hash, &layout);
  uint32_t boot_length = survey_bootloader(boot_hash, &header_mb, idf);
  // The log queue holds 16 lines and the boot burst can still be filling it: a line that finds it full is dropped.
  // Read first (above), then wait for the queue to drain, and space the two lines out.
  vTaskDelay(pdMS_TO_TICKS(5000));
  uint32_t physical = 0;
  esp_flash_get_physical_size(esp_flash_default_chip, &physical);
  const esp_partition_t *running = esp_ota_get_running_partition();
  nvs_stats_t nvs = {};
  bool have_nvs = nvs_get_stats(nullptr, &nvs) == ESP_OK;
  ESP_LOGI(TAG, "Partition table at 0x%lx: sha256 %s, layout %s; running slot %s; flash %lu bytes; config.json %ld bytes.", (unsigned long)TABLE_OFFSET,
           table_hash, layout, running ? running->label : "?", (unsigned long)physical, config_size());
  vTaskDelay(pdMS_TO_TICKS(500));
  ESP_LOGI(TAG, "Bootloader at 0x%lx: sha256 %s, %lu bytes, ESP-IDF %s, header flash size %d MB; nvs %lu of %lu entries used, %lu namespaces.",
           (unsigned long)BOOTLOADER_OFFSET, boot_hash, (unsigned long)boot_length, idf, header_mb, have_nvs ? (unsigned long)nvs.used_entries : 0UL,
           have_nvs ? (unsigned long)nvs.total_entries : 0UL, have_nvs ? (unsigned long)nvs.namespace_count : 0UL);
}

esp_err_t PartitionSurvey::handle_flash_head(httpd_req_t *req) {
  static_assert(HEAD_OFFSET + HEAD_LENGTH == 0x9000, "/flash_head.bin must stop before NVS, which holds the Wi-Fi password");
  uint8_t *buffer = (uint8_t *)malloc(CHUNK);
  if (buffer == nullptr) {
    return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no memory");
  }
  httpd_resp_set_type(req, "application/octet-stream");
  esp_err_t result = ESP_OK;
  for (uint32_t at = 0; at < HEAD_LENGTH && result == ESP_OK; at += CHUNK) {
    if (esp_flash_read(esp_flash_default_chip, buffer, HEAD_OFFSET + at, CHUNK) != ESP_OK) {
      result = ESP_FAIL;
    } else {
      result = httpd_resp_send_chunk(req, (const char *)buffer, CHUNK);
    }
  }
  free(buffer);
  if (result != ESP_OK) {
    return ESP_FAIL; // closes the socket: a short body is never mistaken for the whole range
  }
  return httpd_resp_send_chunk(req, NULL, 0);
}

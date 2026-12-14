#pragma once
#include <esp_http_server.h>
#include <sdkconfig.h>

/**
 * Read-only survey of what the panel's flash holds before the partition table: the bootloader and the table
 * itself. It exists so a fleet can be checked, over MQTT logs and HTTP, before anything ever rewrites a table
 * (REPARTITION_PLAN.md, phase B). Nothing here writes flash.
 */
namespace PartitionSurvey {

/** Flash offset where /flash_head.bin starts: the bootloader. */
constexpr uint32_t HEAD_OFFSET = 0x1000;
/** Its length: 0x1000-0x8FFF, the bootloader and the table sector. 0x9000 onwards is NVS, which holds the Wi-Fi password. */
constexpr uint32_t HEAD_LENGTH = 0x8000;

/**
 * Hash and read the bootloader and the partition table sector, and log what they are, as two INFO lines.
 * Reads flash in small pieces and yields between them; call it from a task that is not time-critical, once
 * the panel has registered (the lines then reach the manager).
 */
void log_survey();

/** GET /flash_head.bin: HEAD_LENGTH bytes at HEAD_OFFSET, as application/octet-stream, in chunks. */
esp_err_t handle_flash_head(httpd_req_t *req);

} // namespace PartitionSurvey

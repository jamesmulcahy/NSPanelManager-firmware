#pragma once

// The partition converter (REPARTITION_PLAN.md, steps 1 to 8): rewrites the panel's partition table from the v1 layout
// to v2 over the air. It exists only in the repartition builds (-DNSPM_REPARTITION, envs original_sonoff_repartition
// and qemu_repartition); every other build has none of this code, and CI checks that.
#if defined(NSPM_REPARTITION) && defined(BOARD_SONOFF)

#include <esp_err.h>

namespace Converter {

// Early in app_main(), after the config load and before Wi-Fi starts, the display or any other task. Does nothing
// unless the panel was armed (arm_command()). Refuses, changes nothing and returns if any preflight check fails.
// Returns only when it did not reboot. `config_load_result` is ConfigManager::load_config()'s result.
void run_at_boot(esp_err_t config_load_result);

// The MQTT command {"command": "repartition", "layout": "v2"}, from the panel's own MAC command topic only (that is
// the only topic UpdateManager subscribes). "v2" arms the next boot; "none" disarms. Anything else is ignored.
// If the table write failed earlier this boot and left no table that verifies, "v2" retries it instead.
void arm_command(const char *layout);

} // namespace Converter

#endif

// Which config store is used, which copy is loaded and when the main NVS copy is adopted
// (lib/ConfigManager/ConfigStorePlan). Plain C++: test/host/config_store/build.sh compiles and runs it.

#include "ConfigStorePlan.hpp"

#include <cstdio>

static int failures = 0;
static int checks = 0;

#define CHECK(cond)                                                    \
  do {                                                                 \
    checks++;                                                          \
    if (!(cond)) {                                                     \
      std::printf("%s:%d: check failed: %s\n", __FILE__, __LINE__, #cond); \
      failures++;                                                      \
    }                                                                  \
  } while (0)

using Plan = ConfigStorePlan;
using RS = ConfigStorePlan::ReadStatus;
using Src = ConfigStorePlan::Source;
using Load = ConfigFileState::LoadOutcome;

// The partition table decides, nothing else: no nvs_cfg is today's config.json, whatever the marker says.
static void backend_follows_the_table() {
  CHECK(Plan::backend(false) == Plan::Backend::LITTLEFS);
  CHECK(Plan::backend(true) == Plan::Backend::NVS);
}

static void primary_wins() {
  for (RS fallback : {RS::OK, RS::MISSING, RS::UNREADABLE}) {
    Plan::LoadPlan p = Plan::nvs_load_plan(RS::OK, fallback);
    CHECK(p.source == Src::PRIMARY);
    CHECK(p.outcome == Load::LOADED);
    CHECK(!p.primary_is_stale);
  }
}

static void fallback_replaces_a_bad_primary() {
  for (RS primary : {RS::MISSING, RS::UNREADABLE}) {
    Plan::LoadPlan p = Plan::nvs_load_plan(primary, RS::OK);
    CHECK(p.source == Src::FALLBACK);
    CHECK(p.outcome == Load::LOADED);
    CHECK(p.primary_is_stale); // the next save writes nvs_cfg even if nothing changed
  }
}

// A new v2 panel: nothing anywhere is defaults and the setup AP.
static void blank_is_missing() {
  Plan::LoadPlan p = Plan::nvs_load_plan(RS::MISSING, RS::MISSING);
  CHECK(p.source == Src::NONE);
  CHECK(p.outcome == Load::MISSING);
  CHECK(ConfigFileState::boot_action(p.outcome) == ConfigFileState::BootAction::SAVE_DEFAULTS_AND_START_AP);
}

// Any unreadable copy with no usable one: the setup AP, nothing overwritten.
static void unreadable_is_left_alone() {
  const RS pairs[][2] = {{RS::UNREADABLE, RS::MISSING}, {RS::UNREADABLE, RS::UNREADABLE}, {RS::MISSING, RS::UNREADABLE}};
  for (const auto &pair : pairs) {
    Plan::LoadPlan p = Plan::nvs_load_plan(pair[0], pair[1]);
    CHECK(p.source == Src::NONE);
    CHECK(p.outcome == Load::UNREADABLE);
    CHECK(ConfigFileState::boot_action(p.outcome) == ConfigFileState::BootAction::START_AP_WITHOUT_SAVING);
  }
}

// Adoption: only on v2, only with the marker.
static void adoption_decision() {
  CHECK(Plan::adopt(Plan::Backend::NVS, true));
  CHECK(!Plan::adopt(Plan::Backend::NVS, false));
  CHECK(!Plan::adopt(Plan::Backend::LITTLEFS, true)); // v1 ignores the marker
  CHECK(!Plan::adopt(Plan::Backend::LITTLEFS, false));
  CHECK(Plan::adopt_has_source(true));
  CHECK(!Plan::adopt_has_source(false));
}

// The marker is cleared only after a verified copy.
static void marker_cleared_only_after_a_verified_copy() {
  CHECK(Plan::adopt_complete(true, true));
  CHECK(!Plan::adopt_complete(true, false));
  CHECK(!Plan::adopt_complete(false, true));
  CHECK(!Plan::adopt_complete(false, false));
}

// A config loaded from the fallback leaves the file state writable, not refusing: saving it to nvs_cfg heals it.
static void fallback_load_state_writes_next_save() {
  ConfigFileState s;
  s.missing(); // what ConfigManager does when primary_is_stale
  CHECK(s.save_action("x", false) == ConfigFileState::SaveAction::WRITE);
}

int main() {
  backend_follows_the_table();
  primary_wins();
  fallback_replaces_a_bad_primary();
  blank_is_missing();
  unreadable_is_left_alone();
  adoption_decision();
  marker_cleared_only_after_a_verified_copy();
  fallback_load_state_writes_next_save();
  std::printf("%d checks, %d failures\n", checks, failures);
  return failures == 0 ? 0 : 1;
}

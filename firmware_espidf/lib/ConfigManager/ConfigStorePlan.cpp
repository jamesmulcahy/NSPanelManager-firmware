#include "ConfigStorePlan.hpp"

ConfigStorePlan::LoadPlan ConfigStorePlan::nvs_load_plan(ReadStatus primary, ReadStatus fallback) {
  using Load = ConfigFileState::LoadOutcome;
  if (primary == ReadStatus::OK) {
    return {Source::PRIMARY, Load::LOADED, false};
  }
  if (fallback == ReadStatus::OK) {
    return {Source::FALLBACK, Load::LOADED, true};
  }
  if (primary == ReadStatus::MISSING && fallback == ReadStatus::MISSING) {
    return {Source::NONE, Load::MISSING, false};
  }
  return {Source::NONE, Load::UNREADABLE, false};
}

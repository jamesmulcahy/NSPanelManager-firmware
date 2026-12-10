#include <JsonParse.hpp>

nlohmann::json parse_json(const char *begin, const char *end) {
  return nlohmann::json::parse(begin, end, nullptr, false);
}

#include <JsonParse.hpp>

nlohmann::json parse_json(const char *begin, const char *end) {
  return nlohmann::json::parse(begin, end, nullptr, false);
}

std::string dump_json(const nlohmann::json &json) {
  return json.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

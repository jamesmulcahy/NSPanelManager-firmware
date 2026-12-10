#pragma once
#include <nlohmann/json.hpp>

// Parses [begin, end) as JSON without exceptions: invalid input gives a discarded value (check
// is_discarded()). Every parse in the firmware goes through here, because nlohmann::json::parse() is a
// template on its input type and each type links its own ~10 KB copy of the parser
// (check_single_json_parser.py fails the build on a second copy).
nlohmann::json parse_json(const char *begin, const char *end);

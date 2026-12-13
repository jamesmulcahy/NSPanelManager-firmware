#pragma once
#include <nlohmann/json.hpp>

// Parses [begin, end) as JSON without exceptions: invalid input gives a discarded value (check
// is_discarded()). Every parse in the firmware goes through here, because nlohmann::json::parse() is a
// template on its input type and each type links its own ~10 KB copy of the parser
// (check_single_json_parser.py fails the build on a second copy).
nlohmann::json parse_json(const char *begin, const char *end);

// Serializes `json` compactly, replacing any byte sequence that is not valid UTF-8 with U+FFFD. Every dump in
// the firmware goes through here: the firmware has no C++ exceptions, so a plain json.dump() ABORTS the panel
// on a string that is not UTF-8 (a neighbour's Latin-1 SSID in a scan, a panel name from the manager).
// check_json_dump.py fails the build on a bare .dump( in the application code.
std::string dump_json(const nlohmann::json &json);

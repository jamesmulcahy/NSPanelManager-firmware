#include <JsonParse.hpp>

#include <cstdio>
#include <cstdlib>
#include <string>

static int failures = 0;
#define CHECK(cond)                                                      \
  do {                                                                   \
    if (!(cond)) {                                                       \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);        \
      failures++;                                                        \
    }                                                                    \
  } while (0)

int main() {
  // Valid UTF-8 (ASCII, 2-, 3- and 4-byte sequences, escapes) is byte-identical to the plain dump.
  nlohmann::json ok = {{"ssid", "Caf\xC3\xA9 \xE2\x82\xAC \xF0\x9F\x93\xB6"}, {"n", 3}, {"b", true}, {"q", "a\"b\n"},
                       {"list", {1, 2, "x"}}};
  CHECK(dump_json(ok) == ok.dump());
  CHECK(dump_json(nlohmann::json::object()) == "{}");

  // Invalid UTF-8: a Latin-1 SSID, a lone continuation byte, a truncated sequence. The plain dump() aborts here
  // (no exceptions); dump_json() must return, with U+FFFD for each bad byte.
  nlohmann::json bad = {{"ssid", "Caf\xE9"}};
  CHECK(dump_json(bad) == "{\"ssid\":\"Caf\xEF\xBF\xBD\"}");
  CHECK(dump_json(nlohmann::json("\x80")) == "\"\xEF\xBF\xBD\"");
  CHECK(dump_json(nlohmann::json("end\xE2\x82")) == "\"end\xEF\xBF\xBD\"");
  // The invalid text is also a key.
  nlohmann::json bad_key = nlohmann::json::object();
  bad_key[std::string("k\xFF")] = 1;
  CHECK(dump_json(bad_key) == "{\"k\xEF\xBF\xBD\":1}");

  if (failures == 0) std::printf("json_dump: all tests passed\n");
  return failures == 0 ? 0 : 1;
}

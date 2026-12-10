# Fail the build if the linked firmware holds more than one copy of nlohmann-json's parser.
#
# nlohmann::json::parse() is a template on its input: every distinct input type (char *, const char *,
# std::string, an iterator, a stream...) instantiates its own lexer and parser, about 10 KB of flash
# each. All parsing goes through parse_json() (lib/JsonParse) so the image holds a single copy. This
# runs after linking, on firmware.elf, so it catches a second copy whatever its source.
import re
import subprocess

Import("env")

_LEXER = "detail::lexer<"


def _lexer_types(symbols):
    """The distinct template arguments of nlohmann's detail::lexer<...> in demangled symbol names."""
    types = set()
    for symbol in symbols:
        start = symbol.find(_LEXER)
        while start != -1:
            depth = 0
            i = start + len(_LEXER) - 1
            for i in range(i, len(symbol)):
                if symbol[i] == "<":
                    depth += 1
                elif symbol[i] == ">":
                    depth -= 1
                    if depth == 0:
                        break
            types.add(symbol[start + len(_LEXER):i].strip())
            start = symbol.find(_LEXER, i)
    return types


def _check_single_json_parser(target, source, env):
    elf = str(target[0])
    nm = re.sub(r"g(cc|\+\+)$", "nm", env.subst("$CC"))
    output = subprocess.run([nm, "-C", elf], env=env["ENV"], check=True, capture_output=True, text=True).stdout
    types = _lexer_types(line for line in output.splitlines() if "nlohmann" in line)
    if len(types) > 1:
        print("Error: %s holds %d copies of nlohmann-json's parser, one per input type (about 10 KB of flash"
              " each). Parse through parse_json() (lib/JsonParse/JsonParse.hpp). Input types:" % (elf, len(types)))
        for t in sorted(types):
            # The input adapter (the last template argument) names the input type; the json type is the same.
            print("  " + t[t.rfind("detail::") + len("detail::"):] if "_adapter" in t else "  " + t)
        return 1
    print("nlohmann-json parser instantiations: %d" % len(types))
    return 0


env.AddPostAction(
    "$BUILD_DIR/${PROGNAME}.elf",
    env.VerboseAction(_check_single_json_parser, "Checking for a second copy of nlohmann-json's parser"),
)

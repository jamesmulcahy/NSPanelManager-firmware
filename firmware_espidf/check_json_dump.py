# Fail the build if the application code serializes JSON with a bare json.dump().
#
# The firmware has no C++ exceptions, so nlohmann's default (strict) dump() ABORTS the panel on a string that is
# not valid UTF-8: a neighbour's Latin-1 SSID in a scan, a name from the manager. dump_json() (lib/JsonParse)
# replaces bad bytes instead. Every dump goes through it.
import os
import re

Import("env")

_pattern = re.compile(r"\.dump\s*\(")
_project_dir = env.subst("$PROJECT_DIR")
_offenders = []
for _subdir in ("src", "lib", "include"):
    for _root, _dirs, _files in os.walk(os.path.join(_project_dir, _subdir)):
        # The generated protobuf sources are not ours; JsonParse is where the one allowed call lives.
        _dirs[:] = [d for d in _dirs if d not in ("ProtoBuf", "JsonParse")]
        for _name in _files:
            if not _name.endswith((".c", ".cpp", ".h", ".hpp")):
                continue
            _path = os.path.join(_root, _name)
            with open(_path, encoding="utf-8", errors="ignore") as _f:
                for _lineno, _line in enumerate(_f, 1):
                    if _pattern.search(_line.split("//")[0]):
                        _offenders.append("%s:%d: %s" % (os.path.relpath(_path, _project_dir), _lineno, _line.strip()))

if _offenders:
    print("\n".join(["Error: a bare .dump() aborts on invalid UTF-8; use dump_json() (lib/JsonParse/JsonParse.hpp):"]
                    + _offenders))
    env.Exit(1)

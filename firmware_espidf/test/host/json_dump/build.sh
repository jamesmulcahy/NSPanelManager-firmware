#!/bin/sh
# Builds and runs the dump_json() test (lib/JsonParse): invalid UTF-8 must not abort, valid output must equal
# the plain dump. Built with -fno-exceptions, as the firmware is, so the abort the helper prevents is real here.
# Needs nlohmann-json: NLOHMANN_INCLUDE (the directory that holds nlohmann/json.hpp), else the system's
# (apt install nlohmann-json3-dev), else a pio build's managed component.
#
#   test/host/json_dump/build.sh
set -e
here=$(cd "$(dirname "$0")" && pwd)
root="$here/../../.."
lib="$root/lib/JsonParse"
inc="${NLOHMANN_INCLUDE:-}"
if [ -z "$inc" ] && [ ! -f /usr/include/nlohmann/json.hpp ]; then
  inc="$root/managed_components/mittelab__nlohmann-json"
fi
build="${TMPDIR:-/tmp}/nspm-json-dump"
mkdir -p "$build"
c++ -std=c++17 -fno-exceptions -Wall -Wextra -Werror ${inc:+-I"$inc"} -I"$lib" \
  "$here/json_dump_test.cpp" "$lib/JsonParse.cpp" -o "$build/json_dump_test"
"$build/json_dump_test"

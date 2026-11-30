#!/bin/sh
# Builds and runs the tile page's race bookkeeping tests (lib/Pages/TilesLogic.hpp): plain C++, no LVGL or ESP-IDF.
#
#   test/host/tiles_logic/build.sh
set -e
here=$(cd "$(dirname "$0")" && pwd)
lib="$here/../../../lib"
build="${TMPDIR:-/tmp}/nspm-tiles-logic"
mkdir -p "$build"
c++ -std=c++20 -Wall -Wextra -Werror -I"$lib/Pages" -I"$lib/RoomManager" "$here/tiles_logic_test.cpp" -o "$build/tiles_logic_test"
"$build/tiles_logic_test"

#!/bin/sh
# Builds and runs the overview rows' rules (lib/RoomManager/RoomRows.hpp): plain C++, no LVGL or ESP-IDF.
#
#   test/host/room_rows/build.sh
set -e
here=$(cd "$(dirname "$0")" && pwd)
lib="$here/../../../lib/RoomManager"
build="${TMPDIR:-/tmp}/nspm-room-rows"
mkdir -p "$build"
c++ -std=c++20 -Wall -Wextra -Werror -I"$lib" "$here/room_rows_test.cpp" -o "$build/room_rows_test"
"$build/room_rows_test"

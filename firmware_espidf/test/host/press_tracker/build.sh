#!/bin/sh
# Builds and runs the touch press bookkeeping tests (lib/LvglUi/PressTracker.hpp): plain C++, no LVGL or ESP-IDF.
#
#   test/host/press_tracker/build.sh
set -e
here=$(cd "$(dirname "$0")" && pwd)
lib="$here/../../../lib"
build="${TMPDIR:-/tmp}/nspm-press-tracker"
mkdir -p "$build"
c++ -std=c++20 -Wall -Wextra -Werror -I"$lib/LvglUi" -I"$lib/LvglRenderer" "$here/press_tracker_test.cpp" -o "$build/press_tracker_test"
"$build/press_tracker_test"

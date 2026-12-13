#!/bin/sh
# Builds and runs the Wi-Fi limits' tests (lib/WiFiManager/WifiLimits.hpp): plain C++, no ESP-IDF.
#
#   test/host/wifi_limits/build.sh
set -e
here=$(cd "$(dirname "$0")" && pwd)
lib="$here/../../../lib/WiFiManager"
build="${TMPDIR:-/tmp}/nspm-wifi-limits"
mkdir -p "$build"
c++ -std=c++17 -Wall -Wextra -Werror -I"$lib" "$here/wifi_limits_test.cpp" -o "$build/wifi_limits_test"
"$build/wifi_limits_test"

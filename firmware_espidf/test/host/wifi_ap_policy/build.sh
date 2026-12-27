#!/bin/sh
# Builds and runs the access point policy's tests (lib/WiFiManager/WifiApPolicy.hpp): plain C++, no ESP-IDF.
#
#   test/host/wifi_ap_policy/build.sh
set -e
here=$(cd "$(dirname "$0")" && pwd)
lib="$here/../../../lib/WiFiManager"
build="${TMPDIR:-/tmp}/nspm-wifi-ap-policy"
mkdir -p "$build"
c++ -std=c++17 -Wall -Wextra -Werror -I"$lib" "$here/wifi_ap_policy_test.cpp" -o "$build/wifi_ap_policy_test"
"$build/wifi_ap_policy_test"

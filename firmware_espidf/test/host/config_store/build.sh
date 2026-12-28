#!/bin/sh
# Builds and runs the config store's decisions' tests (lib/ConfigManager/ConfigStorePlan): plain C++, no ESP-IDF.
#
#   test/host/config_store/build.sh
set -e
here=$(cd "$(dirname "$0")" && pwd)
lib="$here/../../../lib/ConfigManager"
build="${TMPDIR:-/tmp}/nspm-config-store"
mkdir -p "$build"
c++ -std=c++17 -Wall -Wextra -Werror -I"$lib" "$here/config_store_test.cpp" "$lib/ConfigStorePlan.cpp" "$lib/ConfigFileState.cpp" -o "$build/config_store_test"
"$build/config_store_test"

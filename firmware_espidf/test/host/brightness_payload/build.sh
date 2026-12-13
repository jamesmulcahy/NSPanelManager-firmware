#!/bin/sh
# Builds and runs the brightness payload parser's tests (lib/InterfaceManager/BrightnessPayload.hpp): plain C++, no ESP-IDF.
#
#   test/host/brightness_payload/build.sh
set -e
here=$(cd "$(dirname "$0")" && pwd)
lib="$here/../../../lib/InterfaceManager"
build="${TMPDIR:-/tmp}/nspm-brightness-payload"
mkdir -p "$build"
c++ -std=c++17 -Wall -Wextra -Werror -I"$lib" "$here/brightness_payload_test.cpp" -o "$build/brightness_payload_test"
"$build/brightness_payload_test"

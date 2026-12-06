#!/bin/sh
# Builds and runs the screen recorder's pure-logic tests (lib/ScreenRecorder/ScreenRecorderPure.hpp): the
# /screencast query, the multipart framing, the frame-rate gate, the slot choice, the touch ring and the
# statistics window. Plain C++, no ESP-IDF.
#
#   test/host/screen_recorder/build.sh
set -e
here=$(cd "$(dirname "$0")" && pwd)
lib="$here/../../../lib/ScreenRecorder"
build="${TMPDIR:-/tmp}/nspm-screen-recorder"
mkdir -p "$build"
c++ -std=c++17 -Wall -Wextra -Werror -pthread -I"$lib" "$here/screen_recorder_test.cpp" -o "$build/screen_recorder_test"
"$build/screen_recorder_test"

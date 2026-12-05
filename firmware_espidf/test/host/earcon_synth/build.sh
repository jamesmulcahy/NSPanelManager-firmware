#!/bin/sh
# Builds and runs the speaker's tone renderer tests (lib/Speaker/EarconSynth.hpp): plain C++, no ESP-IDF.
#
#   test/host/earcon_synth/build.sh
set -e
here=$(cd "$(dirname "$0")" && pwd)
lib="$here/../../../lib/Speaker"
build="${TMPDIR:-/tmp}/nspm-earcon-synth"
mkdir -p "$build"
c++ -std=c++17 -Wall -Wextra -Werror -I"$lib" "$here/earcon_synth_test.cpp" -o "$build/earcon_synth_test"
"$build/earcon_synth_test"

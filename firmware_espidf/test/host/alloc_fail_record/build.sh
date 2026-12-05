#!/bin/sh
# Builds and runs the failed-allocation record tests (lib/Metrics/AllocFailRecord.hpp): plain C++, no ESP-IDF.
#
#   test/host/alloc_fail_record/build.sh
set -e
here=$(cd "$(dirname "$0")" && pwd)
lib="$here/../../../lib"
build="${TMPDIR:-/tmp}/nspm-alloc-fail-record"
mkdir -p "$build"
c++ -std=c++20 -Wall -Wextra -Werror -I"$lib/Metrics" "$here/alloc_fail_record_test.cpp" -o "$build/alloc_fail_record_test"
"$build/alloc_fail_record_test"

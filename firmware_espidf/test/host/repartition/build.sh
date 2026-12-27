#!/bin/sh
# Builds and runs the repartition engine's tests (lib/Repartition): plain C++, no ESP-IDF, no ESP-IDF tools. The
# table bytes are checked against fixtures made by ESP-IDF's gen_esp32part.py (see the comment in
# repartition_test.cpp), and the layouts against partitions.csv and partitions_v2.csv.
#
#   test/host/repartition/build.sh
set -e
here=$(cd "$(dirname "$0")" && pwd)
root="$here/../../.."
lib="$root/lib/Repartition"
build="${TMPDIR:-/tmp}/nspm-repartition"
mkdir -p "$build"
c++ -std=c++17 -O2 -Wall -Wextra -Werror -I"$lib" "$here/repartition_test.cpp" "$lib/PartitionTable.cpp" \
  "$lib/Preflight.cpp" "$lib/TableWrite.cpp" -o "$build/repartition_test"
"$build/repartition_test" "$here/fixtures" "$root/partitions.csv" "$root/partitions_v2.csv"

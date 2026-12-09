#!/bin/sh
# Builds and runs the to-do sounds core's tests (lib/TodoSounds/TodoSoundCore): plain C++, no LVGL or ESP-IDF.
#
#   test/host/todo_sounds/build.sh
set -e
here=$(cd "$(dirname "$0")" && pwd)
lib="$here/../../../lib/TodoSounds"
build="${TMPDIR:-/tmp}/nspm-todo-sounds"
mkdir -p "$build"
c++ -std=c++17 -Wall -Wextra -Werror -I"$lib" "$here/todo_sounds_test.cpp" "$lib/TodoSoundCore.cpp" -o "$build/todo_sounds_test"
"$build/todo_sounds_test"

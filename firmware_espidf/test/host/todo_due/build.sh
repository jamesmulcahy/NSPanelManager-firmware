#!/bin/sh
# Builds and runs the to-do due line's tests (lib/LvglRenderer/TodoDue): plain C++, no LVGL or ESP-IDF.
#
#   test/host/todo_due/build.sh
set -e
here=$(cd "$(dirname "$0")" && pwd)
lib="$here/../../../lib/LvglRenderer"
build="${TMPDIR:-/tmp}/nspm-todo-due"
mkdir -p "$build"
c++ -std=c++17 -Wall -Wextra -Werror -I"$lib" "$here/todo_due_test.cpp" "$lib/TodoDue.cpp" -o "$build/todo_due_test"
"$build/todo_due_test"

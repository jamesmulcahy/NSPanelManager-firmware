#!/bin/sh
# Builds and runs the MQTT disconnect classification and history tests (lib/MqttManager/MqttDisconnectLog.hpp):
# plain C++, no ESP-IDF.
#
#   test/host/mqtt_disconnect_log/build.sh
set -e
here=$(cd "$(dirname "$0")" && pwd)
lib="$here/../../../lib"
build="${TMPDIR:-/tmp}/nspm-mqtt-disconnect-log"
mkdir -p "$build"
c++ -std=c++20 -Wall -Wextra -Werror -g -fsanitize=address,undefined -I"$lib/MqttManager" \
  "$here/mqtt_disconnect_log_test.cpp" -o "$build/mqtt_disconnect_log_test"
"$build/mqtt_disconnect_log_test"

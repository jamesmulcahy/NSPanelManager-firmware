#!/bin/sh
# Builds and runs the MQTT outbound core's tests (lib/MqttManager/MqttOutbound, publish_async's message
# handling) against a fake queue and allocator: plain C++, no ESP-IDF.
#
#   test/host/mqtt_outbound/build.sh
set -e
here=$(cd "$(dirname "$0")" && pwd)
lib="$here/../../../lib/MqttManager"
build="${TMPDIR:-/tmp}/nspm-mqtt-outbound"
mkdir -p "$build"
c++ -std=c++20 -Wall -Wextra -Werror -g -fsanitize=address,undefined -I"$lib" \
  "$here/mqtt_outbound_test.cpp" "$lib/MqttOutbound.cpp" -o "$build/mqtt_outbound_test"
"$build/mqtt_outbound_test"

#!/bin/sh
# Runs the web UI minifier's tests (web_minify.py, used by gen_web_assets.py): plain Python, no ESP-IDF.
#
#   test/host/web_minify/build.sh
set -e
here=$(cd "$(dirname "$0")" && pwd)

python3 "$here/test_web_minify.py" -v

#!/usr/bin/env bash
# Build the SSH terminal for the WHY2025 badge: ./build.sh  (output: build/why2025/application.bin)
set -e
cd "$(dirname "$0")"
# ESP-IDF v6.0.x: $IDF_PATH, or esp-idf/ in the root of this repository
export IDF_TOOLS_PATH=${IDF_TOOLS_PATH:-$HOME/.espressif}
source "${IDF_PATH:-$(pwd)/../../esp-idf}/export.sh" > /dev/null
idf.py -B build/why2025 -DSDKCONFIG=sdkconfig_why2025 -DSDKCONFIG_DEFAULTS="sdkconfigs/general;sdkconfigs/why2025" -DIDF_TARGET=esp32p4 build "$@"

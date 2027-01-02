#!/usr/bin/env bash
# Build Logbook:  ./build.sh [why2025|tanmatsu] [idf.py arguments]   (default: why2025)
# LOGBOOK_TEST=1: with keys and screenshots over the serial console (tools/logbook_test.py), in build/<device>-test
# Output: build/<device>/application.bin
set -e
cd "$(dirname "$0")"
DEVICE=why2025
case "$1" in why2025|tanmatsu) DEVICE=$1; shift ;; esac
# ESP-IDF v6.0.x: $IDF_PATH, or esp-idf/ in the root of the why2025-tanmatsu repository
export IDF_TOOLS_PATH=${IDF_TOOLS_PATH:-$HOME/.espressif}
source "${IDF_PATH:-$(pwd)/../../esp-idf}/export.sh" > /dev/null
OUT=build/$DEVICE${LOGBOOK_TEST:+-test}
idf.py -B $OUT -DSDKCONFIG=sdkconfig_$DEVICE -DSDKCONFIG_DEFAULTS="sdkconfigs/general;sdkconfigs/$DEVICE" \
  -DIDF_TARGET=esp32p4 -DLOGBOOK_TEST=${LOGBOOK_TEST:-0} build "$@"
# The AppFS bootloader maps at most 50 x 64 KB of an app: keep it below that.
size=$(stat -c %s $OUT/application.bin)
if [ "$size" -ge $((50 * 65536)) ]; then
  echo "application.bin is $size bytes: too big for the AppFS bootloader (max $((50 * 65536)))." >&2
  exit 1
fi

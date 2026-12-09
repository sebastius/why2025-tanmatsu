#!/usr/bin/env bash
# Build Comic Chat:  ./build.sh [why2025|tanmatsu] [idf.py arguments]   (default: why2025)
# Output: build/<device>/application.bin and build/<device>/art.bin (the comic art, next to the app).
set -e
cd "$(dirname "$0")"
DEVICE=why2025
case "$1" in why2025|tanmatsu) DEVICE=$1; shift ;; esac
# ESP-IDF v6.0.x: $IDF_PATH, or esp-idf/ in the root of the why2025-tanmatsu repository
export IDF_TOOLS_PATH=${IDF_TOOLS_PATH:-$HOME/.espressif}
source "${IDF_PATH:-$(pwd)/../../esp-idf}/export.sh" > /dev/null
mkdir -p build/$DEVICE
python3 tools/split_art.py build/$DEVICE/art.bin
idf.py -B build/$DEVICE -DSDKCONFIG=sdkconfig_$DEVICE -DSDKCONFIG_DEFAULTS="sdkconfigs/general;sdkconfigs/$DEVICE" \
  -DIDF_TARGET=esp32p4 build "$@"
# The AppFS bootloader maps at most 50 x 64 KB of an app: keep it below that.
size=$(stat -c %s build/$DEVICE/application.bin)
if [ "$size" -ge $((50 * 65536)) ]; then
  echo "application.bin is $size bytes: too big for the AppFS bootloader (max $((50 * 65536)))." >&2
  exit 1
fi

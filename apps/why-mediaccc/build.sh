#!/usr/bin/env bash
# Build media.ccc.de:  ./build.sh [why2025|tanmatsu] [idf.py arguments]   (default: why2025)
# Output: build/<device>/application.bin
set -e
cd "$(dirname "$0")"
DEVICE=why2025
case "$1" in why2025) DEVICE=$1; shift ;; esac
# ESP-IDF v6.0.x: $IDF_PATH, or esp-idf/ in the root of the why2025-tanmatsu repository
export IDF_TOOLS_PATH=${IDF_TOOLS_PATH:-$HOME/.espressif}
source "${IDF_PATH:-$(pwd)/../../esp-idf}/export.sh" > /dev/null
ARGS=(-B build/$DEVICE -DSDKCONFIG=sdkconfig_$DEVICE -DSDKCONFIG_DEFAULTS="sdkconfigs/general;sdkconfigs/$DEVICE" -DIDF_TARGET=esp32p4)
# The WiFi driver (esp-hosted) needs changes (patches/esp-hosted-*.patch): download it first, then patch it
HOSTED=managed_components/nicolaielectronics__esp-hosted-tanmatsu
[ -d $HOSTED ] || idf.py "${ARGS[@]}" reconfigure > /dev/null
for p in patches/esp-hosted-rx-buffer.patch patches/esp-hosted-core0.patch; do
  if ! patch -d $HOSTED -p1 -R -f -s --dry-run < $p > /dev/null 2>&1; then
    patch -d $HOSTED -p1 -N -s < $p
    echo "patched $HOSTED: $p"
  fi
done
idf.py "${ARGS[@]}" build "$@"
# The AppFS bootloader maps at most 50 x 64 KB of an app: keep it below that.
size=$(stat -c %s build/$DEVICE/application.bin)
if [ "$size" -ge $((50 * 65536)) ]; then
  echo "application.bin is $size bytes: too big for the AppFS bootloader (max $((50 * 65536)))." >&2
  exit 1
fi

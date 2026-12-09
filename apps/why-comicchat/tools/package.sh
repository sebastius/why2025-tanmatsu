#!/usr/bin/env bash
# Put the built app together as an app folder: build/package/com.github.sebastius.comicchat/
# Copy that folder to apps/ on the SD card (/sd/apps/com.github.sebastius.comicchat), or into an app repository.
# The comic art (art.bin) must lie next to the app: the binary loads it at start.
set -e
cd "$(dirname "$0")/.."
OUT=build/package/com.github.sebastius.comicchat
rm -rf "$OUT"
mkdir -p "$OUT"
cp metadata/metadata.json metadata/icon16.png metadata/icon32.png metadata/icon64.png LICENSE THIRD_PARTY_NOTICES.md "$OUT"/
found=0
for dev in why2025 tanmatsu; do
  if [ -f build/$dev/application.bin ]; then
    cp build/$dev/application.bin "$OUT/comicchat-$dev.bin"
    cp build/$dev/art.bin "$OUT/art.bin"
    found=1
  fi
done
[ $found = 1 ] || { echo "Nothing built yet: ./build.sh why2025 and/or ./build.sh tanmatsu" >&2; exit 1; }
ls -l "$OUT"

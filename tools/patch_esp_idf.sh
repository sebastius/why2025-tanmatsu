#!/usr/bin/env bash
# Applies our ESP-IDF patches (idempotent): patches/esp-idf-6.1/*.patch to ESP-IDF 6.1,
# patches/esp-idf/*.patch to ESP-IDF 6.0.2.
# Usage: tools/patch_esp_idf.sh [path to esp-idf]   (default: ./esp-idf)
# WHY2025 builds need it: they use CONFIG_SPIRAM_SPEED_WHY_SELECT (6.1: 120 or 200 MHz, picked at boot from
# a marker in flash) or CONFIG_SPIRAM_SPEED_120M, which stock ESP-IDF does not have (the BSP stops the
# build when the PSRAM would run faster than 120 MHz without the marker check).
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
IDF=${1:-$ROOT/esp-idf}
MINOR=$(sed -n 's/^set(IDF_VERSION_MINOR \([0-9]*\))/\1/p' "$IDF/tools/cmake/version.cmake")
MAJOR=$(sed -n 's/^set(IDF_VERSION_MAJOR \([0-9]*\))/\1/p' "$IDF/tools/cmake/version.cmake")
if [ "$MAJOR.$MINOR" = 6.1 ]; then PATCHES="$ROOT/patches/esp-idf-6.1"; else PATCHES="$ROOT/patches/esp-idf"; fi
for p in "$PATCHES"/*.patch; do
  if git -C "$IDF" apply --reverse --check "$p" 2>/dev/null; then
    echo "already applied: $(basename "$p")"
  else
    if ! git -C "$IDF" apply --check "$p" 2>/dev/null; then
      # An older version of this patch: start from the original files.
      grep '^+++ b/' "$p" | cut -c7- | xargs git -C "$IDF" checkout --
    fi
    git -C "$IDF" apply "$p"
    echo "applied: $(basename "$p")"
  fi
done

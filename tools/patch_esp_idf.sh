#!/usr/bin/env bash
# Applies patches/esp-idf/*.patch to an ESP-IDF v6.0.2 checkout (idempotent).
# Usage: tools/patch_esp_idf.sh [path to esp-idf]   (default: ./esp-idf)
# WHY2025 builds need it: they use CONFIG_SPIRAM_SPEED_120M, which stock ESP-IDF does not have
# (the BSP stops the build when the PSRAM would run faster than that).
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
IDF=${1:-$ROOT/esp-idf}
for p in "$ROOT"/patches/esp-idf/*.patch; do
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

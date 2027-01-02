#!/usr/bin/env bash
# Builds ESPARGOS esp-sdr (GPLv3, https://github.com/ESPARGOS/esp-sdr) for the WHY2025 badge's C6, with
# why2025.patch: 1 Mbaud on UART0 (the P4's GPIO15/16), 4 MB flash, and back to ESP-Hosted after one run
# from ota_1. Output: build/esp-sdr/build-c6/esp_sdr.bin, for the C6's ota_1 at 0x1F0000.
set -euo pipefail
cd "$(dirname "$0")"
COMMIT=1e8715f04a7776cadf5767db8613c9cd23200b75
if [ ! -d build/esp-sdr ]; then
  git clone -q https://github.com/ESPARGOS/esp-sdr.git build/esp-sdr
  git -C build/esp-sdr checkout -q $COMMIT
  git -C build/esp-sdr submodule update -q --init --depth 1
  git -C build/esp-sdr apply ../../why2025.patch
fi
export IDF_TOOLS_PATH=${IDF_TOOLS_PATH:-$HOME/.espressif/tools}
source "${IDF_PATH:-$(pwd)/../../esp-idf-6.1}/export.sh" > /dev/null
cd build/esp-sdr
idf.py -B build-c6 -DIDF_TARGET=esp32c6 -DSDKCONFIG=build-c6/sdkconfig -DSDKCONFIG_DEFAULTS=sdkconfig.defaults.esp32c6 build

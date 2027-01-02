#!/usr/bin/env bash
# Set up esp-matter for apps/why-matter:  tools/matter/setup.sh [dir]   (default ~/esp-matter, several GB)
# Pins esp-matter, uses a Python 3.12 from uv (Python 3.14 breaks some Matter requirements)
# and lets connectedhomeip use the Tanmatsu ESP-Hosted from the app instead of Espressif's.
set -e
DIR=${1:-$HOME/esp-matter}
HERE=$(cd "$(dirname "$0")" && pwd)
COMMIT=74bf02b4e0ae00280268134930f2ca9deb8e2be5
[ -d "$DIR" ] || git clone https://github.com/espressif/esp-matter.git "$DIR"
cd "$DIR" && git checkout $COMMIT
git submodule update --init --depth 1
cd connectedhomeip/connectedhomeip
./scripts/checkout_submodules.py --platform esp32 linux --shallow
git apply --check "$HERE/connectedhomeip-why2025.patch" 2>/dev/null && git apply "$HERE/connectedhomeip-why2025.patch"
command -v uv >/dev/null || { echo "Needs uv (https://docs.astral.sh/uv/) for Python 3.12" >&2; exit 1; }
uv python install 3.12
export PATH=$(dirname "$(uv python find 3.12)"):$PATH
source scripts/bootstrap.sh -p all,esp32
# chip-tool for the PC (a Matter controller for tests); Thread MeshCoP off, it needs libevent
gn gen out/host --args='chip_inet_config_enable_ipv4=false chip_support_thread_meshcop=false'
ninja -C out/host chip-tool
deactivate
echo "Also run once, in the ESP-IDF environment: python3 -m pip install -r $DIR/requirements.txt"
echo "Done. Build the app with apps/why-matter/build.sh (ESP_MATTER_PATH=$DIR)"

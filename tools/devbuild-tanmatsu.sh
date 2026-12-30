#!/usr/bin/env bash
# Test build of one of our apps for the Tanmatsu with components/devlink, and install + start it over BadgeLink.
#   tools/devbuild-tanmatsu.sh apps/why-teletekst [--no-start]
set -e
ROOT=$(cd "$(dirname "$0")/.." && pwd)
APP=$(cd "$1" && pwd); shift
cd "$APP"
export IDF_TOOLS_PATH=${IDF_TOOLS_PATH:-$HOME/.espressif}
source "${IDF_PATH:-$ROOT/esp-idf}/export.sh" > /dev/null
[ -x tools/split_art.py ] || [ -f tools/split_art.py ] && { mkdir -p build/tanmatsu-dev; python3 tools/split_art.py build/tanmatsu-dev/art.bin; }
idf.py -B build/tanmatsu-dev -DSDKCONFIG=build/tanmatsu-dev/sdkconfig -DSDKCONFIG_DEFAULTS="sdkconfigs/general;sdkconfigs/tanmatsu" \
  -DEXTRA_COMPONENT_DIRS="$ROOT/components/devlink" -DIDF_TARGET=esp32p4 build > build/tanmatsu-dev.log 2>&1 || { grep -E "error|Error" build/tanmatsu-dev.log | head -10; exit 1; }
BIN=build/tanmatsu-dev/application.bin
SLUG=$(python3 -c "import json,sys;d=json.load(open('metadata/metadata.json'));print(d.get('slug') or d.get('id') or '')" 2>/dev/null)
NAME=$(python3 -c "import json;d=json.load(open('metadata/metadata.json'));print(d.get('name','app'))")
VER=$(python3 -c "import json;d=json.load(open('metadata/metadata.json'));print(d.get('version','0'))")
echo "built $(stat -c %s $BIN) bytes, slug=$SLUG"

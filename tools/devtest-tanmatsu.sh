#!/usr/bin/env bash
# Build an app with devlink, install it on the Tanmatsu over BadgeLink and start it, then take a screenshot.
#   tools/devtest-tanmatsu.sh apps/why-weather com.github.sebastius.weather Weather [seconds-before-shot]
ROOT=$(cd "$(dirname "$0")/.." && pwd); cd "$ROOT"
APP=$1 SLUG=$2 TITLE=$3 WAIT=${4:-15}
OUT=${DEVTEST_OUT:-/tmp/devtest}; mkdir -p $OUT
P4=$(ls /dev/serial/by-id/*E8:F6:0A:E0:66:C3*)
B="timeout 600 .venv/bin/python tools/badgelink/badgelink.py --port $P4"
tools/devbuild-tanmatsu.sh "$APP" | tail -1 || exit 1
[ -f "$APP/build/tanmatsu-dev/application.bin" ] || { echo "no binary"; exit 1; }
# back to the launcher: devlink's @@Q, else clear AppFS's boot choice and reset. The choice is kept in the
# bootloader's retained LP RAM (0x50108000 + 12: APPFS_BOOTSEL_MAGIC), so a plain reset starts the app again.
if ! timeout 15 .venv/bin/python tools/badgelink/badgelink.py --port $P4 appfs list >/dev/null 2>&1; then
  timeout 10 .venv/bin/python tools/devlink.py launcher >/dev/null 2>&1; sleep 10
  if ! timeout 15 .venv/bin/python tools/badgelink/badgelink.py --port $P4 appfs list >/dev/null 2>&1; then
    timeout 30 .venv/bin/esptool --chip esp32p4 -p $P4 --before default-reset --after no-reset --no-stub \
      write-mem 0x5010800C 0 >/dev/null 2>&1
    timeout 30 .venv/bin/esptool --chip esp32p4 -p $P4 --before no-reset --after hard-reset --no-stub \
      read-mem 0x5010800C >/dev/null 2>&1
    sleep 25
    P4=$(ls /dev/serial/by-id/*E8:F6:0A:E0:66:C3*)
    B="timeout 600 .venv/bin/python tools/badgelink/badgelink.py --port $P4"
  fi
fi
if ! $B appfs upload "$SLUG" "$TITLE" 1 "$APP/build/tanmatsu-dev/application.bin" 2>&1 | tail -c 300 | grep -q "Done"; then
  echo "upload failed (AppFS full? see appfs usage)"; exit 1
fi
$B start "$SLUG" 2>&1 | tail -1
sleep "$WAIT"
timeout 90 .venv/bin/python tools/devlink.py shot "$OUT/$(basename $APP)-1.png"

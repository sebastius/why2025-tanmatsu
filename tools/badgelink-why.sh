#!/usr/bin/env bash
# BadgeLink for the WHY2025 badge over the side USB-C port (CH340 / UART0).
# Usage: tools/badgelink-why.sh <badgelink.py arguments>, e.g.
#   tools/badgelink-why.sh fs list /sd
#   tools/badgelink-why.sh fs upload /sd/foo.txt foo.txt
# The first call switches the launcher into BadgeLink mode (logs off, 921600 baud);
# it stays in that mode until the badge is reset. Set BADGELINK_ACTIVE=1 to skip the switch.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
PORT=${PORT:-/dev/ttyUSB0}
PY=$ROOT/.venv/bin/python

if [ "${BADGELINK_ACTIVE:-0}" != 1 ]; then
  "$PY" -I "$ROOT/tools/badgelink_switch.py" "$PORT"
fi


BADGELINK_BAUD=921600 exec "$PY" "$ROOT/tools/badgelink/badgelink.py" --port "$PORT" "$@"

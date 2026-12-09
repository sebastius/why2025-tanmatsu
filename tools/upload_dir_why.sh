#!/usr/bin/env bash
# Upload a local directory (recursively) to a NEW directory on the WHY2025 badge via BadgeLink.
# Refuses to write into a remote directory that already exists, so nothing on the card is overwritten.
# RESUME=1 continues an interrupted upload into a directory this script created earlier
# (files that already exist with the same size are skipped).
# Usage: [RESUME=1] tools/upload_dir_why.sh <local dir> <remote dir, e.g. /sd/supaplex>
set -euo pipefail
LOCAL=$(realpath "$1"); REMOTE=$2
BL="$(cd "$(dirname "$0")" && pwd)/badgelink-why.sh"
"$BL" fs list /sd > /dev/null   # switch the badge into BadgeLink mode
export BADGELINK_ACTIVE=1

retry() {  # retry a badgelink command a few times (FAT on a large card can be slow)
  for i in 1 2 3 4 5; do
    if "$BL" "$@" > /dev/null 2>&1; then return 0; fi
    sleep 1
  done
  echo "FAILED: $*" >&2
  return 1
}

if [ "${RESUME:-0}" != 1 ] && "$BL" fs stat "$REMOTE" > /dev/null 2>&1; then
  echo "Remote directory $REMOTE already exists; refusing to overwrite (use RESUME=1 to continue an earlier upload)." >&2
  exit 1
fi
cd "$LOCAL"
find . -type d | sort | while read -r d; do
  r="$REMOTE/${d#./}"; r=${r%/.}; r=${r%/}
  "$BL" fs stat "$r" > /dev/null 2>&1 || retry fs mkdir "$r"
done
find . -type f | sort | while read -r f; do
  r="$REMOTE/${f#./}"
  size=$(stat -c %s "$f")
  if "$BL" fs stat "$r" 2>/dev/null | grep -qx "Size: *$size"; then
    echo "skip ${f#./}"; continue
  fi
  retry fs upload "$r" "$f"
  echo "uploaded ${f#./}"
done
echo "done: $LOCAL -> $REMOTE"

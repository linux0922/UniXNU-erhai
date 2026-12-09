#!/bin/bash
# Pull the working Wi-Fi state off the tablet's Android side and unpack it into F:/erhai-sync/dump.
#
# The point is a reference: the same silicon, board and firmware, driven by a driver that works.
# Whatever the UniXNU port has to program can be read here instead of inferred.
set -u
# Git Bash rewrites /data/... into a Windows path before adb sees it.
export MSYS_NO_PATHCONV=1
export MSYS2_ARG_CONV_EXCL="*"
ADB="F:/erhai-sync/tools/platform-tools/adb.exe"
HERE="F:/erhai-sync/tools"
OUT="F:/erhai-sync/dump"

DEV=$("$ADB" devices | awk 'NR>1 && $2=="device" {print $1; exit}')
if [ -z "$DEV" ]; then
  echo "no device in adb; boot Android first" >&2
  exit 1
fi
echo "device $DEV"

"$ADB" -s "$DEV" push "$HERE/wifi-dump-device.sh" /data/local/tmp/wifi-dump-device.sh >/dev/null || exit 1
# Magisk's su takes the command as one argument; `sh` keeps the quoting simple.
"$ADB" -s "$DEV" shell su -c "sh /data/local/tmp/wifi-dump-device.sh" 2>&1 | tail -5

rm -rf "$OUT"
mkdir -p "$OUT"
"$ADB" -s "$DEV" pull /data/local/tmp/wifidump "$OUT" >/dev/null 2>&1
echo "pulled to $OUT/wifidump"
ls -l "$OUT/wifidump" | tail -20

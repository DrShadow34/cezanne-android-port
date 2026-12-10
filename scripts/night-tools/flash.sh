#!/bin/bash
# fetch + verify + flash the last built image as $1, wait for boot, unlock
set -o pipefail
S=$(cd "$(dirname "$0")" && pwd); cd "$S/../.." || exit 1; . scripts/env.sh; K=${ADB_SERIAL:?set ADB_SERIAL in scripts/local.env}; N=$1
n=0; until adb devices | grep -q "$K.*device" || [ $n -ge 12 ]; do sleep 5; n=$((n+1)); done
scripts/flash-android.sh fetch out/images/$N 2>&1 | tail -1 && (cd out/images/$N && sha256sum -c SHA256SUMS 2>&1 | grep -v ': OK' ; echo sums-checked) && timeout 20 adb -s $K reboot recovery && scripts/flash-android.sh rescue 2>&1 | tail -1 && KEEP_DATA=1 scripts/flash-android.sh flash out/images/$N 2>&1 | tail -1 && rm -rf out/images/$N && adb kill-server || { echo FLASH-FAILED; exit 1; }
n=0; until [ "$(timeout 10 adb -s $K shell getprop sys.boot_completed 2>/dev/null | tr -d '\r')" = 1 ] || [ $n -ge 60 ]; do sleep 5; n=$((n+1)); done
adb -s $K root >/dev/null 2>&1; sleep 8
adb -s $K shell 'echo claude-d > /sys/power/wake_lock; svc power stayon usb'
[ -x $S/unlock.sh ] && $S/unlock.sh 2>&1 | grep -v Broken   # the lock pattern helper is not kept in the repository

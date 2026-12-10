#!/usr/bin/env bash
# Copy the pstore of the previous boot out of the rescue system (or any
# system with ssh over arch-ssh.sh) into out/logs/<date>/ and show the lines
# that usually explain a failed Android boot.
#   console-ramoops-0  kernel log of the previous boot (+ the shim's markers
#                      of this boot at its end)
#   pmsg-ramoops-0     Android's log records (logd / liblog write them):
#                      decoded into pmsg.txt by pmsg-decode.py
#   dmesg-ramoops-*    panic / oops dumps
# usage: rescue-logs.sh
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
. "$HERE/env.sh"   # PHONE_SSH
PHONE=${PHONE_SSH:?set PHONE_SSH in scripts/local.env}
d=$HERE/../out/logs/$(date +%Y%m%d-%H%M%S)
mkdir -p "$d"
timeout 60 bash "$PHONE" 'grep -q " /sys/fs/pstore " /proc/mounts || mount -t pstore pstore /sys/fs/pstore; cd /sys/fs/pstore && tar c .' | tar x -C "$d"
ls -l "$d"
[[ -f $d/pmsg-ramoops-0 ]] && python3 -I "$HERE/pmsg-decode.py" "$d/pmsg-ramoops-0" > "$d/pmsg.txt" || true
echo "== shim"
grep -a 'SHIM:' "$d"/console-ramoops-0 2>/dev/null | tail -12 || true
echo "== kernel: panics, init"
grep -aE 'Kernel panic|not syncing|init: .*(fatal|Fatal|failed|Failed|abort)|Unable to|reboot' "$d"/console-ramoops-0 2>/dev/null | tail -30 || true
if [[ -s $d/pmsg.txt ]]; then
	echo "== android: errors (pmsg)"
	grep -E ' [EF] ' "$d/pmsg.txt" | tail -40 || true
fi
echo "logs in $d"

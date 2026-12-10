#!/usr/bin/env bash
# Build the Android kernel on the build PC (buildpc-kernel.sh) from
# cezanne-linux-port at a pinned commit, detached; prints the log path.
# Output on the build PC: $P/kernel/<rev>/out (see buildpc-kernel.sh).
# usage: build-kernel.sh [cezanne-linux-port rev] [blob]
#   blob: only redo the DTB and the blobs of an earlier build of that rev
#   (after changes to android-bootargs, shim/ or the DTB overlay)
# $P/rescue/ramdisk on the build PC (the rescue system's ramdisk, private) goes
# into kernel-dev as the fallback (buildpc-kernel.sh).
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
BUILDPC=$HERE/../scripts/buildpc.sh
. "$HERE/../scripts/env.sh"   # P (build PC), PORT (kernel port checkout)
REV=$(git -C "$PORT" rev-parse --short=12 "${1:-f6c3dfc}^{commit}")
W=$P/kernel/$REV
# stock-boot.img: only its dtb section is used (stock/boot.img = the MIUI
# fastboot ROM's boot.img, extracted on the build PC)
MODE=${2:-}
if [[ $MODE == blob ]]; then
	"$BUILDPC" "rm -rf $W/android && mkdir -p $W/android"
else
	"$BUILDPC" "rm -rf $W && mkdir -p $W/port $W/android && cp $P/stock/boot.img $W/stock-boot.img"
	git -C "$PORT" archive "$REV" linux software-patches/packaging/makepkg-host.conf | "$BUILDPC" "tar x -C $W/port"
fi
"$BUILDPC" "rm -f $W/fallback.rd; [ -f $P/rescue/ramdisk ] && cp $P/rescue/ramdisk $W/fallback.rd || true"
tar c -C "$HERE" android.config android-bootargs check-config.py buildpc-kernel.sh shim patches driver-patches | "$BUILDPC" "tar x -C $W/android"
log=$P/logs/kernel-$REV-$(date +%Y%m%d-%H%M)${MODE:+-$MODE}.log
# lowest CPU / IO priority: the build PC is also a desktop in use
"$BUILDPC" "setsid nohup nice -n 19 ionice -c 3 bash $W/android/buildpc-kernel.sh $W $MODE > $log 2>&1 < /dev/null & echo $log"

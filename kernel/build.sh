#!/usr/bin/env bash
# The Android kernel: cezanne-linux-port's linux-cezanne package (kernel
# 7.3.1 + the port's patches and drivers) with patches/, driver-patches/
# and android.config on top, built by make.sh in <work dir>/kernel/<commit>;
# then the DTB with android-bootargs and the blob lk boots (shim/). Run by
# ../build.sh.
# usage: kernel/build.sh <work dir> <cezanne-linux-port checkout> <its commit> <stock boot.img> [blob]
#   stock boot.img: the MIUI fastboot ROM's (its DTB section is kept)
#   blob: only redo the DTB and the blobs of an earlier build of that commit
#   (after changes to android-bootargs, shim/ or the DTB overlay)
#   RESCUE_RAMDISK (environment, optional): a rescue system's ramdisk; the
#   shim boots it after 3 failed boots (out/kernel-dev, bring-up only)
# Output: <work dir>/kernel/<commit>/out/{kernel,modules/,config,...}
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
WORK=$1 PORT=$2 REV=$3 STOCK_BOOT=$4 MODE=${5:-}
W=$WORK/kernel/$REV
if [[ $MODE == blob ]]; then
	rm -rf "$W/android" && mkdir -p "$W/android"
else
	rm -rf "$W" && mkdir -p "$W/port" "$W/android"
	cp "$STOCK_BOOT" "$W/stock-boot.img"
	git -C "$PORT" archive "$REV" linux software-patches/packaging/makepkg-host.conf | tar x -C "$W/port"
fi
rm -f "$W/fallback.rd"
[[ -n ${RESCUE_RAMDISK:-} ]] && cp "$RESCUE_RAMDISK" "$W/fallback.rd"
cp -r "$HERE/android.config" "$HERE/android-bootargs" "$HERE/check-config.py" "$HERE/make.sh" \
	"$HERE/shim" "$HERE/patches" "$HERE/driver-patches" "$W/android/"
nice bash "$W/android/make.sh" "$W" $MODE

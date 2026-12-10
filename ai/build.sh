#!/usr/bin/env bash
# The APU runtime for Android, run by ../build.sh (after mesa):
#   steps/build-python.sh   CPython 3.14 for Android (its Android/android.py)
#   steps/build-numpy.sh    numpy, cross-built against it
#   steps/build-models.sh   the int16 networks from the upstream releases
#   steps/build-install.sh  the vendor tree (runtime + patches/ + runtime/,
#                           models)
# The runtime and the calibration data are cezanne-linux-port's
# gnome-apps/cezanne-upscale. Steps already done are kept (FORCE=1: all
# again).
# usage: ai/build.sh <work dir> <cezanne-linux-port checkout> <its commit>
# Output: <work dir>/ai/install-android/vendor (scripts/sync-tree.sh puts it
# into the checkout as device/xiaomi/cezanne-ai).
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
W=$1 PORT=$2 REV=$3
D=$W/ai
mkdir -p "$D" && rm -rf "$D/patches" "$D/runtime" "$D/runtime-extra"
cp -r "$HERE/steps/." "$HERE/patches" "$D/"
# our own runtime modules (portrait.py)
cp -r "$HERE/runtime" "$D/runtime-extra"
mkdir -p "$D/runtime"
git -C "$PORT" archive "$REV" gnome-apps/cezanne-upscale | tar x -C "$D/runtime" --strip-components=2
cd "$D"
step() {	# name marker script
	if [[ ${FORCE:-0} == 1 || ! -e $2 ]]; then
		echo "== $1"
		nice ./$3 > $1.log 2>&1 || { tail -20 $1.log; exit 1; }
	else
		echo "== $1: kept"
	fi
}
step python Python-3.14.10/cross-build/aarch64-linux-android/prefix/bin/python3.14 build-python.sh
step numpy numpy-android/numpy build-numpy.sh
step models models/x4plus-int16.npz build-models.sh
nice ./build-install.sh > install.log 2>&1 || { tail -20 install.log; exit 1; }
echo "$REV cezanne-upscale, $(ls patches | wc -l) patches" > install-android/vendor/etc/cezanne-ai/source.txt
tail -3 install.log

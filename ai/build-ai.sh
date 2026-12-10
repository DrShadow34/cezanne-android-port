#!/usr/bin/env bash
# The APU runtime for Android on the build PC (output: $P/ai/install-android/vendor,
# put into the checkout as device/xiaomi/cezanne-ai by sync-tree.sh):
#   buildpc/build-python.sh   CPython 3.14 for Android (its Android/android.py)
#   buildpc/build-numpy.sh    numpy, cross-built against it
#   buildpc/build-models.sh   the int16 networks from the upstream releases
#   buildpc/build-install.sh  the vendor tree (runtime + patches/ + runtime/,
#                            models)
# The runtime and the calibration data are cezanne-linux-port's
# gnome-apps/cezanne-upscale at the pinned revision. Steps already done are
# kept (FORCE=1: all again).
# usage: build-ai.sh [cezanne-linux-port rev]
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
BUILDPC=$HERE/../scripts/buildpc.sh
. "$HERE/../scripts/env.sh"   # P (build PC), PORT (kernel port checkout)
REV=$(git -C "$PORT" rev-parse --short=12 "${1:-f6c3dfc}^{commit}")
D=$P/ai
"$BUILDPC" "mkdir -p $D && rm -rf $D/patches $D/runtime"
tar c -C "$HERE/buildpc" . | "$BUILDPC" "tar x -C $D"
tar c -C "$HERE" patches | "$BUILDPC" "tar x -C $D"
# our own runtime modules (portrait.py)
tar c -C "$HERE" runtime | "$BUILDPC" "rm -rf $D/runtime-extra && mkdir -p $D/runtime-extra && tar x -C $D/runtime-extra --strip-components=1"
git -C "$PORT" archive "$REV" gnome-apps/cezanne-upscale |
	"$BUILDPC" "mkdir -p $D/runtime && tar x -C $D/runtime --strip-components=2"
"$BUILDPC" FORCE=${FORCE:-0} bash -s -- "$D" "$REV" <<'REMOTE'
set -euo pipefail
D=$1; cd "$D"
step() {	# name marker script
	if [[ $FORCE == 1 || ! -e $2 ]]; then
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
echo "$2 cezanne-upscale, $(ls patches | wc -l) patches" > install-android/vendor/etc/cezanne-ai/source.txt
tail -7 install.log
REMOTE

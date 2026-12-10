#!/usr/bin/env bash
# Mesa for Android on the build PC: 26.2.5 + the Mali-G77 patches of
# cezanne-linux-port (software-patches/mesa, pinned commit), NDK r28c,
# panfrost (GLES) + PanVK. The host compilers (mesa_clc, vtn_bindgen2,
# panfrost_compile) come from a native build of the same patched source.
# Output on the build PC: $P/mesa/install-android/vendor/lib64 (sync-tree.sh
# puts it into the checkout with Android.bp).
# usage: build-mesa.sh [cezanne-linux-port rev]
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
BUILDPC=$HERE/../scripts/buildpc.sh
. "$HERE/../scripts/env.sh"   # P (build PC), PORT (kernel port checkout)
REV=$(git -C "$PORT" rev-parse --short=12 "${1:-f6c3dfc}^{commit}")
D=$P/mesa
"$BUILDPC" "mkdir -p $D && rm -rf $D/patches $D/mesa-26.2.5"
tar c -C "$HERE/buildpc" . | "$BUILDPC" "tar x -C $D"
git -C "$PORT" archive "$REV" software-patches/mesa | "$BUILDPC" "mkdir -p $D/patches && tar x -C $D/patches --strip-components=2 --wildcards 'software-patches/mesa/00*.patch'"
"$BUILDPC" bash -s -- "$D" "$REV" <<'REMOTE'
set -euo pipefail
D=$1; cd "$D"
./fetch.sh > fetch.log 2>&1
sed "s|@NDK@|$D/android-ndk-r28c|g" android-aarch64.cross.in > android-aarch64.cross
tar xf mesa-26.2.5.tar.xz
for p in patches/00*.patch; do patch -d mesa-26.2.5 -Np1 -s -i "../$p"; done
echo "$2 $(ls patches | wc -l) patches" > patches.txt
nice ./host-tools.sh > host-tools.log 2>&1
./configure.sh > configure.log 2>&1
nice ninja -C build-android > build.log 2>&1
rm -rf install-android
DESTDIR=$D/install-android ninja -C build-android install > install.log 2>&1
cp patches.txt install-android/vendor/
ls -l install-android/vendor/lib64
REMOTE

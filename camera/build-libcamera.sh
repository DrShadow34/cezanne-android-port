#!/usr/bin/env bash
# libcamera for Android on the build PC: v0.7.2 + cezanne-linux-port's camera
# patch (software-patches/libcamera, pinned commit) + patches/*.patch, NDK
# r28c (Mesa's), then the camera engine (engine/) on top. Output on the build PC:
# $P/camera/install-android/vendor (sync-tree.sh puts it into the checkout
# with Android.bp).
# usage: build-libcamera.sh [cezanne-linux-port rev]
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
BUILDPC=$HERE/../scripts/buildpc.sh
. "$HERE/../scripts/env.sh"   # P (build PC), PORT (kernel port checkout)
REV=$(git -C "$PORT" rev-parse --short=12 "${1:-f6c3dfc}^{commit}")
D=$P/camera
"$BUILDPC" "mkdir -p $D && rm -rf $D/patches $D/engine $D/pkgconfig"
tar c -C "$HERE/buildpc" . | "$BUILDPC" "tar x -C $D"
tar c -C "$HERE" engine | "$BUILDPC" "tar x -C $D"
{
	git -C "$PORT" archive "$REV" software-patches/libcamera/0001-cezanne.patch |
		tar x -O
} | "$BUILDPC" "mkdir -p $D/patches && cat > $D/patches/0000-cezanne.patch"
tar c -C "$HERE/patches" . | "$BUILDPC" "tar x -C $D/patches"
# the cezanne libcamera configuration and tuning files (simple IPA)
git -C "$PORT" archive "$REV" linux/system/cezanne-base/etc/libcamera |
	"$BUILDPC" "rm -rf $D/port-etc && mkdir -p $D/port-etc && tar x -C $D/port-etc --strip-components=4"
"$BUILDPC" bash -s -- "$D" "$REV" "$P" <<'REMOTE'
set -euo pipefail
D=$1; P=$3; cd "$D"
# the code generators run python3 from PATH: the venv's (ply, jinja2, yaml)
export PATH=$D/venv/bin:$PATH
./fetch.sh > fetch.log 2>&1
NDK=$P/mesa/android-ndk-r28c
sed -e "s|@NDK@|$NDK|g" -e "s|@PC@|$D/pkgconfig|g" android-aarch64.cross.in > android-aarch64.cross
rm -rf libcamera
git -c advice.detachedHead=false clone -q libcamera-0.7.2.git libcamera
git -C libcamera checkout -q v0.7.2
for p in patches/*.patch; do patch -d libcamera -Np1 -s -i "../$p"; done
echo "$2 $(ls patches | wc -l) patches" > patches.txt
./configure.sh > configure.log 2>&1 || { tail -30 configure.log; exit 1; }
nice ninja -C build-android > build.log 2>&1 || { grep -A14 -m4 'FAILED' build.log | cut -c1-400 | head -90; exit 1; }
rm -rf install-android
DESTDIR=$D/install-android ninja -C build-android install > install.log 2>&1
cp "$NDK/toolchains/llvm/prebuilt/linux-x86_64/sysroot/usr/lib/aarch64-linux-android/libc++_shared.so" install-android/vendor/lib64/
if [ -f engine/meson.build ]; then
	rm -rf build-engine
	meson setup build-engine engine \
		--cross-file android-aarch64.cross --prefix=/vendor --libdir=lib64 \
		--buildtype=release -Dlibcamera_root=$D/install-android -Dzstd_root=$P/lineage/external/zstd > engine-configure.log 2>&1 ||
		{ tail -30 engine-configure.log; exit 1; }
	nice ninja -C build-engine > engine-build.log 2>&1 || { grep -A14 -m4 'FAILED' engine-build.log | cut -c1-400 | head -90; exit 1; }
	DESTDIR=$D/install-android ninja -C build-engine install > engine-install.log 2>&1
fi
cp -r port-etc/libcamera/. install-android/vendor/etc/libcamera/
cp patches.txt install-android/vendor/
find install-android/vendor -type f | sort | head -60
echo BUILD-DONE
REMOTE

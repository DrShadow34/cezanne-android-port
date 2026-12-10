#!/usr/bin/env bash
# libcamera for Android: v0.7.2 + cezanne-linux-port's camera patch
# (software-patches/libcamera) + patches/*.patch, the NDK of ../mesa, then
# the camera engine (engine/) on top. Run by ../build.sh (after mesa).
# usage: camera/build.sh <work dir> <cezanne-linux-port checkout> <its commit> <LineageOS checkout>
# Output: <work dir>/camera/install-android/vendor (scripts/sync-tree.sh
# puts it into the checkout with Android.bp).
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
W=$1 PORT=$2 REV=$3 LINEAGE=$4
D=$W/camera
mkdir -p "$D" && rm -rf "$D/patches" "$D/engine" "$D/pkgconfig" "$D/port-etc"
cp -r "$HERE/steps/." "$D/"
cp -r "$HERE/engine" "$D/"
mkdir -p "$D/patches" "$D/port-etc"
git -C "$PORT" archive "$REV" software-patches/libcamera/0001-cezanne.patch | tar x -O > "$D/patches/0000-cezanne.patch"
cp "$HERE"/patches/*.patch "$D/patches/"
# the cezanne libcamera configuration and tuning files (simple IPA)
git -C "$PORT" archive "$REV" linux/system/cezanne-base/etc/libcamera | tar x -C "$D/port-etc" --strip-components=4
cd "$D"
# the code generators run python3 from PATH: the venv's (ply, jinja2, yaml)
export PATH=$D/venv/bin:$PATH
./fetch.sh > fetch.log 2>&1 || { tail -20 fetch.log; exit 1; }
NDK=$W/mesa/android-ndk-r28c
[[ -d $NDK ]] || { echo "no NDK in $NDK: build mesa first" >&2; exit 1; }
sed -e "s|@NDK@|$NDK|g" -e "s|@PC@|$D/pkgconfig|g" android-aarch64.cross.in > android-aarch64.cross
rm -rf libcamera
git -c advice.detachedHead=false clone -q libcamera-0.7.2.git libcamera
git -C libcamera checkout -q v0.7.2
for p in patches/*.patch; do patch -d libcamera -Np1 -s -i "../$p"; done
echo "$REV $(ls patches | wc -l) patches" > patches.txt
./configure.sh > configure.log 2>&1 || { tail -30 configure.log; exit 1; }
nice ninja -C build-android > build.log 2>&1 || { grep -A14 -m4 'FAILED' build.log | cut -c1-400 | head -90; exit 1; }
rm -rf install-android
DESTDIR=$D/install-android ninja -C build-android install > install.log 2>&1
cp "$NDK/toolchains/llvm/prebuilt/linux-x86_64/sysroot/usr/lib/aarch64-linux-android/libc++_shared.so" install-android/vendor/lib64/
rm -rf build-engine
meson setup build-engine engine \
	--cross-file android-aarch64.cross --prefix=/vendor --libdir=lib64 \
	--buildtype=release -Dlibcamera_root=$D/install-android -Dzstd_root=$LINEAGE/external/zstd > engine-configure.log 2>&1 ||
	{ tail -30 engine-configure.log; exit 1; }
nice ninja -C build-engine > engine-build.log 2>&1 || { grep -A14 -m4 'FAILED' engine-build.log | cut -c1-400 | head -90; exit 1; }
DESTDIR=$D/install-android ninja -C build-engine install > engine-install.log 2>&1
cp -r port-etc/libcamera/. install-android/vendor/etc/libcamera/
cp patches.txt install-android/vendor/
echo "camera: $(find install-android/vendor -type f | wc -l) files"

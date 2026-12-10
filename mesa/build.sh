#!/usr/bin/env bash
# Mesa for Android: 26.2.5 + the Mali-G77 patches of cezanne-linux-port
# (software-patches/mesa), NDK r28c, panfrost (GLES) + PanVK. The host
# compilers (mesa_clc, vtn_bindgen2, panfrost_compile) come from a native
# build of the same patched source. Run by ../build.sh.
# usage: mesa/build.sh <work dir> <cezanne-linux-port checkout> <its commit>
# Output: <work dir>/mesa/install-android/vendor/lib64 (scripts/sync-tree.sh
# puts it into the checkout with Android.bp); the NDK stays in
# <work dir>/mesa/android-ndk-r28c for the other parts.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
D=$1/mesa PORT=$2 REV=$3
mkdir -p "$D" && rm -rf "$D/patches" "$D/mesa-26.2.5"
cp -r "$HERE/steps/." "$D/"
mkdir -p "$D/patches"
git -C "$PORT" archive "$REV" software-patches/mesa |
	tar x -C "$D/patches" --strip-components=2 --wildcards 'software-patches/mesa/00*.patch'
cd "$D"
./fetch.sh > fetch.log 2>&1 || { tail -20 fetch.log; exit 1; }
sed "s|@NDK@|$D/android-ndk-r28c|g" android-aarch64.cross.in > android-aarch64.cross
tar xf mesa-26.2.5.tar.xz
for p in patches/00*.patch; do patch -d mesa-26.2.5 -Np1 -s -i "../$p"; done
echo "$REV $(ls patches | wc -l) patches" > patches.txt
nice ./host-tools.sh > host-tools.log 2>&1 || { tail -30 host-tools.log; exit 1; }
./configure.sh > configure.log 2>&1 || { tail -30 configure.log; exit 1; }
nice ninja -C build-android > build.log 2>&1 || { grep -A14 -m4 'FAILED' build.log | head -60; exit 1; }
rm -rf install-android
DESTDIR=$D/install-android ninja -C build-android install > install.log 2>&1
cp patches.txt install-android/vendor/
ls install-android/vendor/lib64

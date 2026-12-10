#!/usr/bin/env bash
# Hardware video decoding for Android: libdrm and libva 2.24 (both static,
# libva with its DRM backend), cezanne-linux-port's VA-API driver
# (software-patches/libva-v4l2-request: cezanne-vdec requests, MM21
# detiling) with patches/, and FFmpeg 9.0.2 (static: H.264, HEVC, VP8,
# VP9, AV1 with the VA-API hwaccel) under engine/'s C API (libczvd.so), the
# NDK of ../mesa, API 35. Run by ../build.sh (after mesa).
# usage: video/build.sh <work dir> <cezanne-linux-port checkout> <its commit>
# Output: <work dir>/video/install-android/vendor (scripts/sync-tree.sh puts
# it into the checkout as device/xiaomi/cezanne-video).
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
W=$1 PORT=$2 REV=$3
D=$W/video
mkdir -p "$D" && rm -rf "$D/engine" "$D/cezanne-va" "$D/patches"
cp -r "$HERE/steps/." "$D/"
cp -r "$HERE/engine" "$HERE/patches" "$D/"
mkdir -p "$D/cezanne-va"
git -C "$PORT" archive "$REV" software-patches/libva-v4l2-request/meson.build \
	software-patches/libva-v4l2-request/src | tar x -C "$D/cezanne-va" --strip-components=2
cd "$D"
export PATH=$D/venv/bin:$PATH
for p in patches/*-va-*.patch; do patch -d cezanne-va -p1 -s < "$p"; done
./fetch.sh > fetch.log 2>&1 || { tail -20 fetch.log; exit 1; }
NDK=$W/mesa/android-ndk-r28c
[[ -d $NDK ]] || { echo "no NDK in $NDK: build mesa first" >&2; exit 1; }
./build.sh "$NDK" > build.log 2>&1 || { tail -40 build.log; exit 1; }
echo "$REV cezanne-va" > install-android/vendor/source.txt
echo "video: $(find install-android/vendor -type f | wc -l) files"

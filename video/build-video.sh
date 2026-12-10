#!/usr/bin/env bash
# Hardware video decoding for Android on the build PC: libdrm and libva 2.24 (both
# static, libva with its DRM backend), cezanne-linux-port's VA-API driver
# (software-patches/libva-v4l2-request at the pinned revision: cezanne-vdec
# requests, MM21 detiling) and FFmpeg 9.0.2 (static: H.264, HEVC, VP8, VP9,
# AV1 with the VA-API hwaccel) under engine/'s C API (libczvd.so), NDK r28c
# API 35, with patches/. Output on the build PC: $P/video/install-android/vendor (sync-tree.sh
# puts it into the checkout as device/xiaomi/cezanne-video).
# usage: build-video.sh [cezanne-linux-port rev]
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
BUILDPC=$HERE/../scripts/buildpc.sh
. "$HERE/../scripts/env.sh"   # P (build PC), PORT (kernel port checkout)
REV=$(git -C "$PORT" rev-parse --short=12 "${1:-f6c3dfc}^{commit}")
D=$P/video
"$BUILDPC" "mkdir -p $D && rm -rf $D/engine $D/cezanne-va $D/patches"
tar c -C "$HERE/buildpc" . | "$BUILDPC" "tar x -C $D"
tar c -C "$HERE" engine patches | "$BUILDPC" "tar x -C $D"
# the VA-API driver of the Arch port
git -C "$PORT" archive "$REV" software-patches/libva-v4l2-request/meson.build \
	software-patches/libva-v4l2-request/src |
	"$BUILDPC" "mkdir -p $D/cezanne-va && tar x -C $D/cezanne-va --strip-components=2"
"$BUILDPC" bash -s -- "$D" "$REV" "$P" <<'REMOTE'
set -euo pipefail
D=$1; P=$3; cd "$D"
export PATH=$D/venv/bin:$PATH
# our patches to the driver (patches/*-va-*.patch)
for p in patches/*-va-*.patch; do patch -d cezanne-va -p1 -s < "$p"; done
./fetch.sh > fetch.log 2>&1 || { tail -20 fetch.log; exit 1; }
NDK=$P/mesa/android-ndk-r28c
./build.sh "$NDK" > build.log 2>&1 || { tail -40 build.log; exit 1; }
echo "$2 cezanne-va" > install-android/vendor/source.txt
find install-android/vendor -type f | sort
echo BUILD-DONE
REMOTE

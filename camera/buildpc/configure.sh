#!/usr/bin/env bash
# libcamera 0.7.2 + cezanne-linux-port's camera work + our Android patches,
# NDK r28c API 35: simple pipeline + software ISP (GPU debayer through
# Android's EGL), the simple IPA in process. Installs under /vendor.
set -euo pipefail
cd "$(dirname "$0")"
PATH=$PWD/venv/bin:$PATH
rm -rf build-android
meson setup build-android libcamera --cross-file android-aarch64.cross \
	--prefix=/vendor --libdir=lib64 --sysconfdir=etc --datadir=etc \
	--libexecdir=libexec --buildtype=release -Db_ndebug=true \
	-Dandroid=disabled -Dcam=disabled -Dqcam=disabled -Dgstreamer=disabled \
	-Dv4l2=disabled -Dlc-compliance=disabled -Dpycamera=disabled \
	-Ddocumentation=disabled -Dtest=false -Dtracing=disabled -Dudev=disabled \
	-Dlibdw=disabled -Dlibunwind=disabled -Drpi-awb-nn=disabled \
	-Dpipelines=simple -Dipas=simple -Dsoftisp-gpu=enabled \
	--wrap-mode=default -Dwerror=false

#!/usr/bin/env bash
# Mesa 26.2.5 + arch-port's G77 patches for Android (NDK r28c, API 35):
# panfrost (GLES) + PanVK, EGL/GLES libraries with the _mesa suffix Android
# loads through ro.hardware.egl=mesa.
set -euo pipefail
cd "$(dirname "$0")"
PATH=$PWD/venv/bin:$PWD/host-tools/bin:$PATH
rm -rf build-android
meson setup build-android mesa-26.2.5 --cross-file android-aarch64.cross \
	--prefix=/vendor --libdir=lib64 --buildtype=release -Db_ndebug=true \
	-Dplatforms=android -Dplatform-sdk-version=35 -Dandroid-stub=true \
	-Dandroid-libbacktrace=disabled -Dandroid-libperfetto=disabled \
	-Dgallium-drivers=panfrost -Dvulkan-drivers=panfrost \
	-Degl=enabled -Dgles1=enabled -Dgles2=enabled -Dopengl=false \
	-Degl-lib-suffix=_mesa -Dgles-lib-suffix=_mesa \
	-Dgbm=disabled -Dglx=disabled -Dllvm=disabled -Dxmlconfig=disabled \
	-Dmesa-clc=system -Dprecomp-compiler=system \
	-Dzstd=disabled -Dvalgrind=disabled -Dlibunwind=disabled -Dlmsensors=disabled \
	-Dbuild-tests=false -Dtools=[] -Dvulkan-layers=[] -Dvideo-codecs=[] \
	-Dallow-fallback-for=libdrm --wrap-mode=default \
	-Dlibdrm:default_library=static -Dexpat:default_library=static

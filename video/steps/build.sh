#!/usr/bin/env bash
# The static dependencies under prefix/, then the VA driver, FFmpeg and the
# engine; the device files under install-android/vendor.
# usage: build.sh NDK
set -euo pipefail
cd "$(dirname "$0")"
D=$PWD
NDK=$1
TC=$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin
PREFIX=$D/prefix
PC=$PREFIX/lib/pkgconfig
export PKG_CONFIG_LIBDIR=$PC PKG_CONFIG_SYSROOT_DIR=
rm -rf "$PREFIX" install-android build-libdrm build-libva build-va build-ffmpeg build-engine
sed -e "s|@NDK@|$NDK|g" -e "s|@PC@|$PC|g" android-aarch64.cross.in > android-aarch64.cross
DEPS="--cross-file $D/android-aarch64.cross --prefix=$PREFIX --libdir=lib --buildtype=release
	-Ddefault_library=static -Db_staticpic=true"
DEVICE="--cross-file $D/android-aarch64.cross --prefix=/vendor --libdir=lib64 --buildtype=release"

echo "== libdrm"
meson setup build-libdrm libdrm-2.4.125 $DEPS -Dintel=disabled -Dradeon=disabled \
	-Damdgpu=disabled -Dnouveau=disabled -Dvmwgfx=disabled -Domap=disabled \
	-Dexynos=disabled -Dfreedreno=disabled -Dtegra=disabled -Dvc4=disabled \
	-Detnaviv=disabled -Dcairo-tests=disabled -Dman-pages=disabled \
	-Dvalgrind=disabled -Dtests=false
ninja -C build-libdrm install

echo "== libva (static; drivers in /vendor/lib64/dri)"
sed -i 's/\bshared_library(/library(/' libva-2.24.1/va/meson.build
meson setup build-libva libva-2.24.1 $DEPS -Ddriverdir=/vendor/lib64/dri -Dwith_x11=no \
	-Dwith_glx=no -Dwith_wayland=no -Denable_docs=false
ninja -C build-libva install

echo "== cezanne VA driver"
meson setup build-va cezanne-va $DEVICE
DESTDIR=$D/install-android ninja -C build-va install

echo "== FFmpeg"
mkdir build-ffmpeg
(cd build-ffmpeg && ../ffmpeg-9.0.2/configure --prefix="$PREFIX" \
	--target-os=android --arch=aarch64 --cpu=armv8-a --enable-cross-compile \
	--cc="$TC/aarch64-linux-android35-clang" --ar="$TC/llvm-ar" --ranlib="$TC/llvm-ranlib" \
	--nm="$TC/llvm-nm" --strip="$TC/llvm-strip" \
	--pkg-config=pkg-config --pkg-config-flags=--static \
	--enable-static --disable-shared --enable-pic --disable-programs --disable-doc \
	--disable-autodetect --disable-everything --enable-vaapi \
	--disable-avdevice --disable-avfilter --disable-swscale --disable-swresample \
	--enable-decoder=h264,hevc,vp8,vp9,av1 --enable-parser=h264,hevc,vp8,vp9,av1 \
	--enable-hwaccel=h264_vaapi,hevc_vaapi,vp8_vaapi,vp9_vaapi,av1_vaapi \
	--enable-demuxer=mov,matroska,ivf,h264,hevc --enable-protocol=file \
	--enable-bsf=h264_mp4toannexb,hevc_mp4toannexb,vp9_superframe_split &&
	nice make -j"$(nproc)" && make install)

echo "== engine"
meson setup build-engine engine $DEVICE
DESTDIR=$D/install-android ninja -C build-engine install
"$TC/llvm-strip" install-android/vendor/lib64/libczvd.so install-android/vendor/lib64/dri/*.so \
	install-android/vendor/bin/*
echo BUILD-OK

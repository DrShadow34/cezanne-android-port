#!/usr/bin/env bash
# Host (x86_64) build of the same patched Mesa, only for the compilers the
# Android cross build needs: mesa_clc, vtn_bindgen2, panfrost's precompiler.
set -euo pipefail
cd "$(dirname "$0")"
PATH=$PWD/venv/bin:$PATH
rm -rf build-host host-tools
meson setup build-host mesa-26.2.5 --prefix=$PWD/host-tools --buildtype=release \
	-Dplatforms=[] -Dgallium-drivers=panfrost -Dvulkan-drivers=panfrost \
	-Degl=disabled -Dgles1=disabled -Dgles2=disabled -Dopengl=false -Dgbm=disabled -Dglx=disabled \
	-Dllvm=enabled -Dmesa-clc=enabled -Dinstall-mesa-clc=true \
	-Dprecomp-compiler=enabled -Dinstall-precomp-compiler=true \
	-Dbuild-tests=false -Dtools=[] -Dvalgrind=disabled -Dlibunwind=disabled -Dzstd=disabled -Dxmlconfig=disabled
ninja -C build-host install
ls -l host-tools/bin

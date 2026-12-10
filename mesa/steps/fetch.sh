#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")"
[ -d venv ] || { python3 -m venv venv && venv/bin/pip -q install meson==1.9.1 mako pyyaml packaging; }
venv/bin/meson --version
[ -f android-ndk-r28c-linux.zip ] || curl -fsSLO https://dl.google.com/android/repository/android-ndk-r28c-linux.zip
[ -d android-ndk-r28c ] || unzip -q android-ndk-r28c-linux.zip
[ -f mesa-26.2.5.tar.xz ] || curl -fsSLO https://archive.mesa3d.org/mesa-26.2.5.tar.xz
ls -la
echo FETCH-DONE

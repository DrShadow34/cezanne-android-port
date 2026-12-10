#!/usr/bin/env bash
# libcamera v0.7.2 source + build tools (meson, the code generators' Python
# modules). The NDK is Mesa's (../mesa/android-ndk-r28c).
set -euo pipefail
cd "$(dirname "$0")"
[ -d venv ] || { python3 -m venv venv && venv/bin/pip -q install meson==1.9.1 pyyaml jinja2 ply; }
venv/bin/meson --version
[ -d libcamera-0.7.2.git ] || git clone -q --bare https://git.libcamera.org/libcamera/libcamera.git libcamera-0.7.2.git
git -C libcamera-0.7.2.git rev-parse v0.7.2
echo FETCH-DONE

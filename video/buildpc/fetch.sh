#!/usr/bin/env bash
# libdrm, libva, FFmpeg sources and meson (a venv)
set -euo pipefail
cd "$(dirname "$0")"
[ -d venv ] || { python3 -m venv venv && venv/bin/pip -q install meson==1.9.1; }
get() {	# url dir
	local f=${1##*/}
	[ -f "$f" ] || curl -sSfL -o "$f.part" "$1" && { [ -f "$f" ] || mv "$f.part" "$f"; }
	[ -d "$2" ] || tar xf "$f"
}
get https://dri.freedesktop.org/libdrm/libdrm-2.4.125.tar.xz libdrm-2.4.125
get https://github.com/intel/libva/releases/download/2.24.1/libva-2.24.1.tar.bz2 libva-2.24.1
get https://ffmpeg.org/releases/ffmpeg-9.0.2.tar.xz ffmpeg-9.0.2
echo FETCH-DONE

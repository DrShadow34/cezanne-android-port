#!/usr/bin/env bash
# CPython for Android (aarch64, API 35) with its own Android/android.py: a
# build Python, then the host one in cross-build/aarch64-linux-android.
# NDK r27d as the script pins it, in a private ANDROID_HOME; the script's
# dependency tarballs (bzip2, libffi, openssl, sqlite, xz) come from
# beeware/cpython-android-source-deps.
set -euo pipefail
cd "$(dirname "$0")"
D=$PWD
V=${PYV:-3.14.10}
export ANDROID_HOME=$D/android-home ANDROID_API_LEVEL=35
NDKV=27.3.13750724
if [ ! -e "$ANDROID_HOME/ndk/$NDKV/package.xml" ]; then
	mkdir -p "$ANDROID_HOME/ndk"
	[ -f android-ndk-r27d-linux.zip ] || curl -fsSLO https://dl.google.com/android/repository/android-ndk-r27d-linux.zip
	rm -rf android-ndk-r27d && unzip -q android-ndk-r27d-linux.zip
	rm -rf "$ANDROID_HOME/ndk/$NDKV" && mv android-ndk-r27d "$ANDROID_HOME/ndk/$NDKV"
	# android.py checks for package.xml (an sdkmanager install has one)
	[ -e "$ANDROID_HOME/ndk/$NDKV/package.xml" ] || echo '<sdk/>' > "$ANDROID_HOME/ndk/$NDKV/package.xml"
fi
[ -d Python-$V ] || { curl -fsSLO https://www.python.org/ftp/python/$V/Python-$V.tgz; tar xzf Python-$V.tgz; }
cd Python-$V/Android
nice ./android.py configure-build
nice ./android.py make-build
nice ./android.py configure-host aarch64-linux-android
nice ./android.py make-host aarch64-linux-android
ls -la ../cross-build/aarch64-linux-android/prefix/bin ../cross-build/aarch64-linux-android/prefix/lib | head -30
echo PYTHON-DONE

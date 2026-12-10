#!/usr/bin/env bash
# numpy for the Android CPython (build-python.sh): meson-python with an NDK
# cross file and the Android Python's PEP 739 build-details.json
# (python.build_config; its /usr/local paths resolve in a sysroot that maps
# /usr/local onto the build's prefix). No BLAS (numpy's fallback): the
# runtime reshapes and does small elementwise ops.
set -euo pipefail
cd "$(dirname "$0")"
D=$PWD
V=${PYV:-3.14.10}
NUMPY=${NUMPY:-2.3.5}
PREFIX=$D/Python-$V/cross-build/aarch64-linux-android/prefix
NDK=$D/android-home/ndk/27.3.13750724/toolchains/llvm/prebuilt/linux-x86_64
mkdir -p py-sysroot/usr && ln -sfn "$PREFIX" py-sysroot/usr/local
[ -d venv-np ] || python3 -m venv venv-np
venv-np/bin/pip -q install meson meson-python ninja cython build patchelf
cat > android-np.cross <<CROSS
[binaries]
c = '$NDK/bin/aarch64-linux-android35-clang'
cpp = '$NDK/bin/aarch64-linux-android35-clang++'
ar = '$NDK/bin/llvm-ar'
strip = '$NDK/bin/llvm-strip'

[properties]
sys_root = '$D/py-sysroot'
needs_exe_wrapper = true
# bionic aarch64: 128-bit IEEE long double (numpy would run a test program)
longdouble_format = 'IEEE_QUAD_LE'

[built-in options]
# numpy's C++ parts: libc++ inside each module, no libc++_shared.so to ship
cpp_link_args = ['-static-libstdc++', '-L$PREFIX/lib']
c_link_args = ['-L$PREFIX/lib']

[host_machine]
system = 'android'
cpu_family = 'aarch64'
cpu = 'armv8'
endian = 'little'
CROSS
rm -rf numpy-src && mkdir numpy-src
venv-np/bin/pip -q download --no-binary :all: --no-deps -d numpy-src "numpy==$NUMPY"
tar xzf numpy-src/numpy-$NUMPY.tar.gz -C numpy-src
# numpy builds with its vendored meson (no python.build_config): the build
# Python reads the Android sysconfig instead (extension suffix, LIBPYTHON,
# headers; /usr/local -> the build's prefix)
rm -rf sysconfig-android && mkdir sysconfig-android
sed "s|/usr/local|$PREFIX|g" "$PREFIX/lib/python3.14/_sysconfigdata__android_aarch64-linux-android.py" \
	> sysconfig-android/_sysconfigdata__android_aarch64-linux-android.py
rm -rf wheels
_PYTHON_SYSCONFIGDATA_NAME=_sysconfigdata__android_aarch64-linux-android \
PYTHONPATH=$D/sysconfig-android \
_PYTHON_HOST_PLATFORM=linux-aarch64 venv-np/bin/python -m build --wheel --no-isolation \
	-o wheels numpy-src/numpy-$NUMPY \
	-Csetup-args=--cross-file=$D/android-np.cross \
	-Csetup-args=-Dallow-noblas=true -Csetup-args=-Dblas=none -Csetup-args=-Dlapack=none
ls -la wheels
# meson-python names the modules for the running (build) Python
W=$(ls wheels/numpy-*.whl)
rm -rf numpy-android && mkdir numpy-android && (cd numpy-android && unzip -q "../$W")
find numpy-android -name '*.cpython-314-x86_64-linux-gnu.so' | while read -r f; do
	mv "$f" "${f%.cpython-314-x86_64-linux-gnu.so}.cpython-314-aarch64-linux-android.so"
done
$NDK/bin/llvm-readelf -d numpy-android/numpy/_core/_multiarray_umath.*.so | grep NEEDED
echo NUMPY-DONE

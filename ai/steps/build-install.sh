#!/usr/bin/env bash
# install-android/vendor: the APU runtime as the cezanne-ai service runs it.
#   bin/cezanne-ai-python               CPython 3.14 for Android
#   lib64/libpython3.14.so
#   lib64/cezanne-ai/python/lib/python3.14   stdlib (trimmed), lib-dynload,
#                                       site-packages/numpy (PYTHONHOME =
#                                       /vendor/lib64/cezanne-ai/python)
#   lib64/cezanne-ai/runtime            cezanne-upscale's runtime modules and
#                                       the worker cezanne-aid.py (patched)
#   etc/cezanne-ai                      the int16 models
# Bytecode is compiled here by the build host's Python of the same version
# (unchecked-hash: the read-only partition's times do not matter). ELF files
# are stripped. ssl / sqlite modules are left out (the worker uses neither).
set -euo pipefail
cd "$(dirname "$0")"
D=$PWD
V=${PYV:-3.14.10}
PREFIX=$D/Python-$V/cross-build/aarch64-linux-android/prefix
NDK=$D/android-home/ndk/27.3.13750724/toolchains/llvm/prebuilt/linux-x86_64
O=$D/install-android/vendor
rm -rf install-android && mkdir -p $O/bin $O/lib64/cezanne-ai/python/lib $O/lib64/cezanne-ai/runtime $O/etc/cezanne-ai
cp $PREFIX/bin/python3.14 $O/bin/cezanne-ai-python
cp $PREFIX/lib/libpython3.14.so $O/lib64/
L=$O/lib64/cezanne-ai/python/lib/python3.14
rsync -a --exclude __pycache__ --exclude test --exclude tests --exclude idlelib --exclude tkinter \
	--exclude turtledemo --exclude ensurepip --exclude pydoc_data --exclude venv --exclude config-3.14-aarch64-linux-android \
	--exclude 'lib-dynload/_ssl.*' --exclude 'lib-dynload/_hashlib.*' --exclude 'lib-dynload/_sqlite3.*' \
	--exclude 'lib-dynload/_tkinter.*' --exclude 'lib-dynload/*test*' --exclude site-packages \
	$PREFIX/lib/python3.14/ $L/
mkdir -p $L/site-packages
rsync -a --exclude __pycache__ --exclude tests --exclude 'numpy/_core/tests' --exclude 'numpy/*/tests' \
	numpy-android/numpy $L/site-packages/
# the runtime (cezanne-linux-port gnome-apps/cezanne-upscale) and the worker
RT=$O/lib64/cezanne-ai/runtime
cp runtime/{mdlacmd,x4plus_mdla,u2net_mdla,seg16,onnx2ops,midas,depth_mdla,compact,compact_mdla}.py $RT/
cp runtime/cezanne-upscaled $RT/
for p in patches/0*.patch; do patch -d $RT -p1 -s --no-backup-if-mismatch < "$p"; done
mv $RT/cezanne-upscaled $RT/cezanne-aid.py
# android17-cezanne's own modules (ai/runtime)
cp runtime-extra/*.py $RT/
cp models/*.npz $O/etc/cezanne-ai/
find $O -name '*.so*' -o -name cezanne-ai-python | while read -r f; do
	file -b "$f" | grep -q ELF && $NDK/bin/llvm-strip --strip-unneeded "$f"
done
python3 -m compileall -q -j 8 --invalidation-mode unchecked-hash -s $O -p /vendor $L $RT
du -sh $O/bin $O/lib64/libpython3.14.so $L $RT $O/etc/cezanne-ai
find $O -type f | wc -l
echo INSTALL-DONE

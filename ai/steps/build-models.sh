#!/usr/bin/env bash
# The int16 networks for the APU, as cezanne-linux-port's cezanne-upscale
# PKGBUILD builds them: from the upstream releases with the checked-in
# activation ranges (cal-*.json) and the port's export scripts (runtime/ =
# gnome-apps/cezanne-upscale at the pinned revision), on the build host.
set -euo pipefail
cd "$(dirname "$0")"
D=$PWD
R=$D/runtime
mkdir -p src models
[ -d venv-models ] || python3 -m venv venv-models
venv-models/bin/pip -q install numpy onnx pillow
fetch() {	# url sha256 [name]
	local f=src/${3:-$(basename "$1")}
	[ -f "$f" ] || curl -fsSL -o "$f" "$1"
	echo "$2  $f" | sha256sum -c --quiet
}
fetch https://github.com/danielgatis/rembg/releases/download/v0.0.0/u2netp.onnx 309c8469258dda742793dce0ebea8e6dd393174f89934733ecc8b14c76f4ddd8
fetch https://github.com/danielgatis/rembg/releases/download/v0.0.0/u2net.onnx 8d10d2f3bb75ae3b6d527c77944fc5e7dcd94b29809d47a739a7a728a912b491
fetch https://github.com/danielgatis/rembg/releases/download/v0.0.0/u2net_human_seg.onnx 01eb6a29a5c4d8edb30b56adad9bb3a2a0535338e480724a213e0acfd2d1c73c
fetch https://github.com/isl-org/MiDaS/releases/download/v2_1/model-small.onnx 2d8c6cb8f415229daf1eb041024208e2608c9f98e17c81cc7c6ecb449c56fd58
fetch https://raw.githubusercontent.com/upscayl/upscayl/main/resources/models/upscayl-lite-4x.param 22174924330297357434ad21ed0af7f4b820008d2a502b492754d130d4142714
fetch https://raw.githubusercontent.com/upscayl/upscayl/main/resources/models/upscayl-lite-4x.bin 85ee266b632a765a725425ba6a5620c088c8aa2939a03063b2d83b3462724cc1
Z=realesrgan-ncnn-vulkan-20220424-ubuntu.zip
fetch https://github.com/xinntao/Real-ESRGAN/releases/download/v0.2.5.0/$Z e5aa6eb131234b87c0c51f82b89390f5e3e642b7b70f2b9bbe95b6a285a40c96
[ -f src/realesrgan-x4plus.bin ] || unzip -q -j -o src/$Z 'models/realesrgan-x4plus.*' -d src
cd models
P=$D/venv-models/bin/python
export PYTHONPATH=$R
$P $R/export16.py $D/src/realesrgan-x4plus $R/cal-x4plus.json x4plus-int16.npz
$P $R/onnx2ops.py convert $D/src/u2netp.onnx u2netp-f32.npz
$P $R/seg16.py export u2netp-f32.npz $R/cal-u2netp.json u2netp-int16.npz
$P $R/onnx2ops.py convert $D/src/u2net.onnx u2net-f32.npz
$P $R/seg16.py export u2net-f32.npz $R/cal-u2net.json u2net-int16.npz
$P $R/onnx2ops.py convert $D/src/u2net_human_seg.onnx u2net-human-f32.npz
$P $R/seg16.py export u2net-human-f32.npz $R/cal-u2net-human.json u2net-human-int16.npz
$P $R/midas.py export $D/src/model-small.onnx $R/cal-midas.json midas-int16.npz
$P $R/compact.py export $D/src/upscayl-lite-4x $R/cal-compact.json compact.npz
rm -f *-f32.npz
ls -la
echo MODELS-DONE

#!/usr/bin/env bash
# Face unlock's prebuilts on the build PC: ONNX Runtime for Android (MIT; the
# arm64 library and the C headers out of the Maven AAR) and the two models
# from the OpenCV model zoo (YuNet face detection, MIT; SFace recognition,
# Apache 2.0), hashes pinned. Output: $P/face/install/{lib64,include,etc};
# sync-tree.sh puts it into the checkout with Android.bp.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
"$HERE/../scripts/buildpc.sh" bash -s <<'REMOTE'
set -euo pipefail
D=$P/face
mkdir -p $D/dl && cd $D/dl
get() { # file url sha256
	[ -s "$1" ] || curl -sfL -o "$1" "$2"
	echo "$3  $1" | sha256sum -c --quiet
}
get ort.aar https://repo1.maven.org/maven2/com/microsoft/onnxruntime/onnxruntime-android/1.20.0/onnxruntime-android-1.20.0.aar \
	07a8f71ef890afed8c6087a56220e6d558a492804276ee2dd7cb7f6262242027
get yunet.onnx https://github.com/opencv/opencv_zoo/raw/main/models/face_detection_yunet/face_detection_yunet_2023mar.onnx \
	8f2383e4dd3cfbb4553ea8718107fc0423210dc964f9f4280604804ed2552fa4
get sface.onnx https://github.com/opencv/opencv_zoo/raw/main/models/face_recognition_sface/face_recognition_sface_2021dec.onnx \
	0ba9fbfa01b5270c96627c4ef784da859931e02f04419c829e83484087c34e79
# Silent-Face-Anti-Spoofing's MiniFASNetV2 (2.7 x the face box) and V1SE (4 x),
# minivision-ai, Apache 2.0, converted to ONNX in yakhyo/face-anti-spoofing
get MiniFASNetV2.onnx https://github.com/yakhyo/face-anti-spoofing/releases/download/weights/MiniFASNetV2.onnx \
	b32929adc2d9c34b9486f8c4c7bc97c1b69bc0ea9befefc380e4faae4e463907
get MiniFASNetV1SE.onnx https://github.com/yakhyo/face-anti-spoofing/releases/download/weights/MiniFASNetV1SE.onnx \
	ebab7f90c7833fbccd46d3a555410e78d969db5438e169b6524be444862b3676
rm -rf $D/install $D/ort && mkdir -p $D/install/lib64 $D/install/include $D/install/etc $D/ort
unzip -q -d $D/ort ort.aar 'jni/arm64-v8a/libonnxruntime.so' 'headers/*'
cp $D/ort/jni/arm64-v8a/libonnxruntime.so $D/install/lib64/
cp $D/ort/headers/*.h $D/install/include/
cp yunet.onnx $D/install/etc/face_detection_yunet.onnx
cp sface.onnx $D/install/etc/face_recognition_sface.onnx
cp MiniFASNetV2.onnx $D/install/etc/face_liveness_v2.onnx
cp MiniFASNetV1SE.onnx $D/install/etc/face_liveness_v1se.onnx
echo "onnxruntime-android 1.20.0, yunet 2023mar, sface 2021dec, minifasnet v2 + v1se (yakhyo weights)" > $D/install/source.txt
find $D/install -type f | sort
REMOTE

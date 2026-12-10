#!/usr/bin/env bash
# Put this repo's device tree and a kernel build into the LineageOS checkout
# on the build PC: device/xiaomi/cezanne (copy of device/xiaomi/cezanne here),
# device/xiaomi/cezanne-kernel (kernel blob, modules, stock dtb section) and
# device/xiaomi/cezanne-mesa (mesa/build-mesa.sh's output + mesa/Android.bp)
# and device/xiaomi/cezanne-camera (camera/build-libcamera.sh's output +
# camera/Android.bp), device/xiaomi/cezanne-video (video/build-video.sh's
# output + video/Android.bp) and device/xiaomi/cezanne-ai (ai/build-ai.sh's
# output, installed by a generated ai.mk), device/xiaomi/cezanne-voice
# (voice/: the call noise suppression, RNNoise's source from
# voice/fetch-voice.sh).
# usage: sync-tree.sh [kernel build dir name under $P/kernel, default: newest]
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
TOP=$(cd "$HERE/.." && pwd)
. "$HERE/env.sh"   # P: the project directory on the build PC
L=$P/lineage
KREV=${1:-}
tar c -C "$TOP/device/xiaomi" cezanne | "$HERE/buildpc.sh" "rm -rf $L/device/xiaomi/cezanne && mkdir -p $L/device/xiaomi && tar x -C $L/device/xiaomi"
# patches to LineageOS projects: patches/lineage/<project path>/*.patch, a
# series per project, applied once: the longest prefix of the series whose
# patches, reversed one after another (last first) in a scratch index made
# from the work tree (tracked changes plus the files the series creates),
# give back exactly HEAD is already in; the rest is applied on top. One by one because later patches may touch the lines next
# to earlier ones (git apply checks several patch files each against the
# unchanged tree).
if [[ -d $TOP/patches/lineage ]]; then
	tar c -C "$TOP/patches" lineage | "$HERE/buildpc.sh" "rm -rf $P/patches && mkdir -p $P/patches && tar x -C $P/patches"
	"$HERE/buildpc.sh" bash -s -- "$L" "$P/patches" <<'APPLY'
set -euo pipefail
L=$1 T=$2
cd "$T/lineage"
for proj in $(find . -name '*.patch' -printf '%h\n' | sed 's|^\./||' | sort -u); do
	mapfile -t series < <(ls "$T/lineage/$proj"/*.patch | sort)
	n=${#series[@]} k=$n
	# files the series adds: untracked in the work tree, so added by hand
	mapfile -t added < <(awk '/^diff --git /{f=$4; sub(/^b\//, "", f)} /^new file mode/{print f}' "${series[@]}" | sort -u)
	idx=$(mktemp)
	while (( k >= 0 )); do
		# a copy of the real index (its stat data spares hashing the whole
		# project), then the tracked changes and the added files present
		cp "$(git -C "$L/$proj" rev-parse --absolute-git-dir)/index" "$idx"
		ok=1
		GIT_INDEX_FILE=$idx git -C "$L/$proj" add -u . || ok=0
		for f in "${added[@]}"; do
			[[ -e $L/$proj/$f ]] && { GIT_INDEX_FILE=$idx git -C "$L/$proj" add -f -- "$f" || ok=0; }
		done
		for (( i = k - 1; i >= 0 && ok; i-- )); do
			GIT_INDEX_FILE=$idx git -C "$L/$proj" apply --cached --reverse "${series[i]}" 2>/dev/null || ok=0
		done
		(( ok )) && GIT_INDEX_FILE=$idx git -C "$L/$proj" diff --cached --quiet HEAD && break
		k=$((k - 1))
	done
	rm -f "$idx"
	(( k >= 0 )) || { echo "$proj: work tree matches no prefix of the patch series" >&2; exit 1; }
	for (( i = 0; i < n; i++ )); do
		if (( i < k )); then
			echo "patch in: $proj $(basename "${series[i]}")"
		else
			git -C "$L/$proj" apply "${series[i]}"
			echo "patch applied: $proj $(basename "${series[i]}")"
		fi
	done
done
APPLY
fi
# extra projects (MindTheGapps' vendor/gapps): local manifests, synced once
tar c -C "$HERE/buildpc" local_manifests | "$HERE/buildpc.sh" "mkdir -p $L/.repo && tar x -C $L/.repo"
"$HERE/buildpc.sh" "[ -d $L/vendor/gapps/arm64 ] || (cd $L && PATH=$P/bin:\$PATH repo sync -c --no-tags vendor/gapps > $P/logs/gapps-sync.log 2>&1) || { echo 'vendor/gapps sync failed' >&2; exit 1; }"
# bring-up: adb on the phone trusts this machine's key (ADB_KEY=none: no key)
ADB_KEY=${ADB_KEY:-$HOME/.android/adbkey.pub}
if [[ -f $ADB_KEY ]]; then
	"$HERE/buildpc.sh" "mkdir -p $L/device/xiaomi/cezanne-local && cat > $L/device/xiaomi/cezanne-local/adb_keys" < "$ADB_KEY"
else
	"$HERE/buildpc.sh" "rm -rf $L/device/xiaomi/cezanne-local"
fi
# tester builds (TESTER=1): the debug collector and Magisk's app
# (device/xiaomi/cezanne/tester); the APK from Magisk's GitHub release,
# kept on the build PC ($P/magisk)
if [[ ${TESTER:-0} == 1 ]]; then
	"$HERE/buildpc.sh" "mkdir -p $L/device/xiaomi/cezanne-local && rm -f $L/device/xiaomi/cezanne-local/Magisk.apk && cp $P/magisk/${MAGISK_APK:-Magisk-v31.1.apk} $L/device/xiaomi/cezanne-local/Magisk.bin && touch $L/device/xiaomi/cezanne-local/tester"
	echo "tester build: debug collector + Magisk's app"
else
	"$HERE/buildpc.sh" "rm -f $L/device/xiaomi/cezanne-local/tester $L/device/xiaomi/cezanne-local/Magisk.bin $L/device/xiaomi/cezanne-local/Magisk.apk"
fi
tar c -C "$TOP/mesa" Android.bp | "$HERE/buildpc.sh" "rm -rf $L/device/xiaomi/cezanne-mesa && mkdir -p $L/device/xiaomi/cezanne-mesa && tar x -C $L/device/xiaomi/cezanne-mesa"
tar c -C "$TOP/camera" Android.bp | "$HERE/buildpc.sh" "rm -rf $L/device/xiaomi/cezanne-camera && mkdir -p $L/device/xiaomi/cezanne-camera && tar x -C $L/device/xiaomi/cezanne-camera"
tar c -C "$TOP/face" Android.bp | "$HERE/buildpc.sh" "rm -rf $L/device/xiaomi/cezanne-face && mkdir -p $L/device/xiaomi/cezanne-face && tar x -C $L/device/xiaomi/cezanne-face"
tar c -C "$TOP/voice" Android.bp speech_filter.cpp speech_filter.map os_support.h | "$HERE/buildpc.sh" "rm -rf $L/device/xiaomi/cezanne-voice && mkdir -p $L/device/xiaomi/cezanne-voice && tar x -C $L/device/xiaomi/cezanne-voice"
tar c -C "$TOP/video" Android.bp | "$HERE/buildpc.sh" "rm -rf $L/device/xiaomi/cezanne-video && mkdir -p $L/device/xiaomi/cezanne-video && tar x -C $L/device/xiaomi/cezanne-video"
"$HERE/buildpc.sh" RELEASE=${RELEASE:-0} bash -s -- "$P" "$KREV" <<'REMOTE'
set -euo pipefail
# ssh drops an empty argument: no $2 = newest kernel build
P=$1 KREV=${2:-} L=$1/lineage
if [[ -z $KREV ]]; then
	KREV=$(ls -t "$P/kernel" | grep -v srcdest | while read -r d; do [[ -f $P/kernel/$d/out/kernel ]] && { echo "$d"; break; }; done)
fi
O=$P/kernel/$KREV/out
[[ -f $O/kernel ]] || { echo "no kernel in $O" >&2; exit 1; }
K=$L/device/xiaomi/cezanne-kernel
rm -rf "$K" && mkdir -p "$K/modules" "$K/dtb"
cp --reflink=auto "$O/kernel.release" "$O/config" "$K/"
# bring-up: the blob with the rescue ramdisk as fallback (RELEASE=1: without)
if [[ -f $O/kernel-dev && ${RELEASE:-0} != 1 ]]; then
	cp --reflink=auto "$O/kernel-dev" "$K/kernel"; echo "kernel: dev blob (rescue fallback)"
else
	cp --reflink=auto "$O/kernel" "$K/kernel"
fi
cp --reflink=auto "$O"/modules/*.ko "$K/modules/"
# lk needs the stock dtb section in boot.img (MIUI fastboot ROM's boot.img)
cp "$P/stock/boot-unpacked/dtb" "$K/dtb/stock.dtb"
# vendor firmware (the files of Arch's cezanne-firmware package, from the
# stock MIUI partitions; private, never published): /vendor/firmware
FW=$L/device/xiaomi/cezanne-firmware
rm -rf "$FW" && mkdir -p "$FW"
if [[ -d $P/firmware/vendor-firmware ]]; then
	cp -r --reflink=auto "$P/firmware/vendor-firmware" "$FW/firmware"
	(cd "$FW/firmware" && find . -type f | sed 's|^\./||' | sort |
		awk 'BEGIN { print "PRODUCT_COPY_FILES += \\" } { printf "    device/xiaomi/cezanne-firmware/firmware/%s:$(TARGET_COPY_OUT_VENDOR)/firmware/%s \\\n", $0, $0 } END { print "" }') > "$FW/firmware.mk"
fi
# the Microtrust TEE's trusted apps / drivers (stock vendor /thh, loaded by
# the TEE through teei_daemon; private as well): /vendor/thh
if [[ -d $P/firmware/vendor-thh/thh ]]; then
	cp -r --reflink=auto "$P/firmware/vendor-thh/thh" "$FW/thh"
	(cd "$FW/thh" && find . -type f | sed 's|^\./||' | sort |
		awk 'BEGIN { print "PRODUCT_COPY_FILES += \\" } { printf "    device/xiaomi/cezanne-firmware/thh/%s:$(TARGET_COPY_OUT_VENDOR)/thh/%s \\\n", $0, $0 } END { print "" }') >> "$FW/firmware.mk"
fi
G=$L/device/xiaomi/cezanne-mesa
mkdir -p "$G/lib64" && cp --reflink=auto "$P/mesa/install-android/vendor/lib64"/*.so "$G/lib64/"
C=$L/device/xiaomi/cezanne-camera CI=$P/camera/install-android/vendor
mkdir -p "$C/lib64/libcamera/ipa" "$C/include" "$C/etc"
cp --reflink=auto "$CI/lib64"/*.so "$C/lib64/"
cp --reflink=auto "$CI/lib64/libcamera/ipa/ipa_soft_simple.so" "$C/lib64/libcamera/ipa/"
cp --reflink=auto "$CI/include/czcam.h" "$C/include/"
cp -r --reflink=auto "$CI/etc/libcamera" "$C/etc/"
V=$L/device/xiaomi/cezanne-video VI=$P/video/install-android/vendor
mkdir -p "$V/lib64/dri" "$V/include"
cp --reflink=auto "$VI/lib64/libczvd.so" "$V/lib64/"
cp --reflink=auto "$VI/lib64/dri/cezanne_drv_video.so" "$V/lib64/dri/"
cp --reflink=auto "$VI/include/czvd.h" "$V/include/"
# face unlock: ONNX Runtime + models (face/fetch-face.sh)
F=$L/device/xiaomi/cezanne-face FI=$P/face/install
[[ -f $FI/lib64/libonnxruntime.so ]] || { echo "no face prebuilts: run face/fetch-face.sh" >&2; exit 1; }
cp -r --reflink=auto "$FI/lib64" "$FI/include" "$FI/etc" "$F/"
# call noise suppression: RNNoise's source (voice/fetch-voice.sh)
[[ -f $P/voice/rnnoise/src/denoise.c ]] || { echo "no RNNoise source: run voice/fetch-voice.sh" >&2; exit 1; }
cp -r --reflink=auto "$P/voice/rnnoise" "$L/device/xiaomi/cezanne-voice/"
A=$L/device/xiaomi/cezanne-ai AI=$P/ai/install-android/vendor
rm -rf "$A"
if [[ -d $AI ]]; then
	mkdir -p "$A" && cp -r --reflink=auto "$AI" "$A/vendor"
	(cd "$A/vendor" && find . -type f | sed 's|^\./||' | sort |
		awk 'BEGIN { print "PRODUCT_COPY_FILES += \\" } { printf "    device/xiaomi/cezanne-ai/vendor/%s:$(TARGET_COPY_OUT_VENDOR)/%s \\\n", $0, $0 } END { print "" }') > "$A/ai.mk"
fi
echo "synced: device tree + kernel $KREV ($(cat "$K/kernel.release"), $(ls "$K/modules" | wc -l) modules) + mesa ($(cat "$P/mesa/install-android/vendor/patches.txt" 2>/dev/null || echo "patches: local")) + libcamera ($(cat "$CI/patches.txt" 2>/dev/null || echo "patches: local")) + video ($(cat "$VI/source.txt" 2>/dev/null || echo none)) + ai ($(cat "$AI/etc/cezanne-ai/source.txt" 2>/dev/null || echo none))"
REMOTE

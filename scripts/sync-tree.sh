#!/usr/bin/env bash
# Puts this repository's device tree, its LineageOS patches and the parts
# built by ../build.sh into the LineageOS checkout:
#   device/xiaomi/cezanne          copy of device/xiaomi/cezanne here
#   device/xiaomi/cezanne-kernel   kernel blob, modules, stock DTB section
#   device/xiaomi/cezanne-firmware the vendor firmware and the TEE's apps
#   device/xiaomi/cezanne-mesa, -camera, -video, -face, -voice, -ai
#                                  the parts with their Android.bp / .mk
#   device/xiaomi/cezanne-local    an adb key the build trusts (ADB_KEY)
#   vendor/gapps                   MindTheGapps (local_manifests/gapps.xml)
# and applies patches/lineage (each project's series once).
# usage: scripts/sync-tree.sh <work dir> <LineageOS checkout> <stock boot.img> <firmware dir> [kernel commit]
#   firmware dir: vendor-firmware/ and vendor-thh/thh/ (see the README)
#   RELEASE=1: the plain kernel blob even if a bring-up one exists
#   ADB_KEY=<adbkey.pub>: adb trusts that key (bring-up); unset: none
#   TESTER_APK=<Magisk.apk>: a tester build (device/xiaomi/cezanne/tester)
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
TOP=$(cd "$HERE/.." && pwd)
P=$1 L=$2 STOCK_BOOT=$3 FIRMWARE=$4 KREV=${5:-}
[[ -f $L/build/envsetup.sh ]] || { echo "no LineageOS checkout in $L" >&2; exit 1; }
rm -rf "$L/device/xiaomi/cezanne" && mkdir -p "$L/device/xiaomi"
cp -r "$TOP/device/xiaomi/cezanne" "$L/device/xiaomi/"
# patches to LineageOS projects: patches/lineage/<project path>/*.patch, a
# series per project, applied once: the longest prefix of the series whose
# patches, reversed one after another (last first) in a scratch index made
# from the work tree (tracked changes plus the files the series creates),
# give back exactly HEAD is already in; the rest is applied on top. One by
# one because later patches may touch the lines next to earlier ones (git
# apply checks several patch files each against the unchanged tree).
T=$TOP/patches/lineage
(
cd "$T"
for proj in $(find . -name '*.patch' -printf '%h\n' | sed 's|^\./||' | sort -u); do
	mapfile -t series < <(ls "$T/$proj"/*.patch | sort)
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
)
# extra projects (MindTheGapps' vendor/gapps): local manifests, synced once
mkdir -p "$L/.repo/local_manifests"
cp "$HERE"/local_manifests/*.xml "$L/.repo/local_manifests/"
if [[ ! -d $L/vendor/gapps/arm64 ]]; then
	REPO=$(command -v repo || echo "$P/bin/repo")
	mkdir -p "$P/logs"
	(cd "$L" && "$REPO" sync -c --no-tags vendor/gapps > "$P/logs/gapps-sync.log" 2>&1) || { echo "vendor/gapps sync failed ($P/logs/gapps-sync.log)" >&2; exit 1; }
fi
LOCAL=$L/device/xiaomi/cezanne-local
rm -rf "$LOCAL"
if [[ -n ${ADB_KEY:-} ]]; then
	mkdir -p "$LOCAL" && cp "$ADB_KEY" "$LOCAL/adb_keys"
fi
if [[ -n ${TESTER_APK:-} ]]; then
	[[ -d $TOP/device/xiaomi/cezanne/tester ]] || { echo "no tester files in this tree" >&2; exit 1; }
	mkdir -p "$LOCAL" && cp "$TESTER_APK" "$LOCAL/Magisk.bin" && touch "$LOCAL/tester"
	echo "tester build: debug collector + Magisk's app"
fi
for part in mesa camera face video; do
	rm -rf "$L/device/xiaomi/cezanne-$part" && mkdir -p "$L/device/xiaomi/cezanne-$part"
	cp "$TOP/$part/Android.bp" "$L/device/xiaomi/cezanne-$part/"
done
rm -rf "$L/device/xiaomi/cezanne-voice" && mkdir -p "$L/device/xiaomi/cezanne-voice"
cp "$TOP"/voice/{Android.bp,speech_filter.cpp,speech_filter.map,os_support.h} "$L/device/xiaomi/cezanne-voice/"
# the kernel: that commit's build, or the newest one
if [[ -z $KREV ]]; then
	KREV=$(ls -t "$P/kernel" | grep -v srcdest | while read -r d; do [[ -f $P/kernel/$d/out/kernel ]] && { echo "$d"; break; }; done)
fi
O=$P/kernel/$KREV/out
[[ -f $O/kernel ]] || { echo "no kernel in $O" >&2; exit 1; }
K=$L/device/xiaomi/cezanne-kernel
rm -rf "$K" && mkdir -p "$K/modules" "$K/dtb"
cp --reflink=auto "$O/kernel.release" "$O/config" "$K/"
# bring-up: the blob with a rescue ramdisk as fallback, if the kernel
# build had one (RELEASE=1: never)
if [[ -f $O/kernel-dev && ${RELEASE:-0} != 1 ]]; then
	cp --reflink=auto "$O/kernel-dev" "$K/kernel"; echo "kernel: dev blob (rescue fallback)"
else
	cp --reflink=auto "$O/kernel" "$K/kernel"
fi
cp --reflink=auto "$O"/modules/*.ko "$K/modules/"
# lk needs the stock dtb section in boot.img (MIUI fastboot ROM's boot.img)
python3 -I "$L/system/tools/mkbootimg/unpack_bootimg.py" --boot_img "$STOCK_BOOT" --out "$K/dtb/unpacked" > /dev/null
mv "$K/dtb/unpacked/dtb" "$K/dtb/stock.dtb" && rm -rf "$K/dtb/unpacked"
# vendor firmware (the files of the Linux port's cezanne-firmware package,
# from the phone's stock partitions; never published): /vendor/firmware
FW=$L/device/xiaomi/cezanne-firmware
rm -rf "$FW" && mkdir -p "$FW"
if [[ -d $FIRMWARE/vendor-firmware ]]; then
	cp -r --reflink=auto "$FIRMWARE/vendor-firmware" "$FW/firmware"
	(cd "$FW/firmware" && find . -type f | sed 's|^\./||' | sort |
		awk 'BEGIN { print "PRODUCT_COPY_FILES += \\" } { printf "    device/xiaomi/cezanne-firmware/firmware/%s:$(TARGET_COPY_OUT_VENDOR)/firmware/%s \\\n", $0, $0 } END { print "" }') > "$FW/firmware.mk"
fi
# the Microtrust TEE's trusted apps / drivers (stock vendor /thh, loaded by
# the TEE through teei_daemon; private as well): /vendor/thh
if [[ -d $FIRMWARE/vendor-thh/thh ]]; then
	cp -r --reflink=auto "$FIRMWARE/vendor-thh/thh" "$FW/thh"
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
# face unlock: ONNX Runtime + models (face/fetch.sh)
F=$L/device/xiaomi/cezanne-face FI=$P/face/install
[[ -f $FI/lib64/libonnxruntime.so ]] || { echo "no face prebuilts: run face/fetch.sh" >&2; exit 1; }
cp -r --reflink=auto "$FI/lib64" "$FI/include" "$FI/etc" "$F/"
# call noise suppression: RNNoise's source (voice/fetch.sh)
[[ -f $P/voice/rnnoise/src/denoise.c ]] || { echo "no RNNoise source: run voice/fetch.sh" >&2; exit 1; }
cp -r --reflink=auto "$P/voice/rnnoise" "$L/device/xiaomi/cezanne-voice/"
A=$L/device/xiaomi/cezanne-ai AI=$P/ai/install-android/vendor
rm -rf "$A"
if [[ -d $AI ]]; then
	mkdir -p "$A" && cp -r --reflink=auto "$AI" "$A/vendor"
	(cd "$A/vendor" && find . -type f | sed 's|^\./||' | sort |
		awk 'BEGIN { print "PRODUCT_COPY_FILES += \\" } { printf "    device/xiaomi/cezanne-ai/vendor/%s:$(TARGET_COPY_OUT_VENDOR)/%s \\\n", $0, $0 } END { print "" }') > "$A/ai.mk"
fi
echo "synced: device tree + kernel $KREV ($(cat "$K/kernel.release"), $(ls "$K/modules" | wc -l) modules) + mesa ($(cat "$P/mesa/install-android/vendor/patches.txt" 2>/dev/null || echo "patches: local")) + libcamera ($(cat "$CI/patches.txt" 2>/dev/null || echo "patches: local")) + video ($(cat "$VI/source.txt" 2>/dev/null || echo none)) + ai ($(cat "$AI/etc/cezanne-ai/source.txt" 2>/dev/null || echo none))"

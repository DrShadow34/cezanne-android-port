#!/usr/bin/env bash
# Runs on the build PC: Magisk-patch a boot image on the PC, the steps of Magisk's
# own boot_patch.sh (its app does the same on a phone): magiskinit as /init,
# magisk and init-ld into overlay.d, the stock ramdisk backed up inside, the
# config (keep verity and forced encryption: our FBE /data stays), the kernel
# untouched (its hexpatches are for Samsung kernels). Then the AVB hash
# footer again, full partition size, as the build makes it.
# usage: magisk-patch-boot.sh <Magisk.apk> <boot.img in> <boot.img out> <avbtool>
set -euo pipefail
APK=$1 IN=$2 OUT=$3 AVBTOOL=$4
W=$(mktemp -d)
trap 'rm -rf "$W"' EXIT
cd "$W"
unzip -q -o "$APK" lib/x86_64/libmagiskboot.so lib/arm64-v8a/libmagiskinit.so lib/arm64-v8a/libmagisk.so lib/arm64-v8a/libinit-ld.so
mv lib/x86_64/libmagiskboot.so magiskboot
mv lib/arm64-v8a/libmagiskinit.so magiskinit
mv lib/arm64-v8a/libmagisk.so magisk
mv lib/arm64-v8a/libinit-ld.so init-ld
chmod 755 magiskboot
PART_SIZE=$("$AVBTOOL" info_image --image "$IN" | awk '/^Image size:/ { print $3 }')
[ -n "$PART_SIZE" ] || { echo "no AVB footer in $IN" >&2; exit 1; }
cp "$IN" boot.img
./magiskboot unpack boot.img
[ -f ramdisk.cpio ] || { echo "no ramdisk in the boot image" >&2; exit 1; }
set +e
./magiskboot cpio ramdisk.cpio test
STATUS=$?
set -e
[ $STATUS = 0 ] || { echo "the boot image is not a stock one (cpio test $STATUS)" >&2; exit 1; }
SHA1=$(./magiskboot sha1 boot.img)
cp ramdisk.cpio ramdisk.cpio.orig
./magiskboot compress=xz magisk magisk.xz
./magiskboot compress=xz init-ld init-ld.xz
export KEEPVERITY=true KEEPFORCEENCRYPT=true
# PREINITDEVICE: the partition Magisk keeps modules' early SELinux rules on
# (the app picks it on a phone, "magisk --preinit-device"; without it the
# app asks for a full reinstall). metadata: ext4, ours, mounted rw; never
# persist (calibration) nor cache (zeroed by our installers, no filesystem).
printf 'KEEPVERITY=true\nKEEPFORCEENCRYPT=true\nRECOVERYMODE=false\nVENDORBOOT=false\nPREINITDEVICE=metadata\nSHA1=%s\n' "$SHA1" > config
./magiskboot cpio ramdisk.cpio \
	"add 0750 init magiskinit" \
	"mkdir 0750 overlay.d" \
	"mkdir 0750 overlay.d/sbin" \
	"add 0644 overlay.d/sbin/magisk.xz magisk.xz" \
	"add 0644 overlay.d/sbin/init-ld.xz init-ld.xz" \
	"patch" \
	"backup ramdisk.cpio.orig" \
	"mkdir 000 .backup" \
	"add 000 .backup/.magisk config"
if [ -f dtb ]; then
	./magiskboot dtb dtb test
	./magiskboot dtb dtb patch || true
fi
rm -f kernel   # repack takes the original kernel
./magiskboot repack boot.img new-boot.img
# the build's footer: hash, no key, the whole partition
"$AVBTOOL" erase_footer --image new-boot.img 2>/dev/null || true
"$AVBTOOL" add_hash_footer --image new-boot.img --partition_name boot --partition_size "$PART_SIZE"
set +e
./magiskboot cpio ramdisk.cpio test   # 1: Magisk-patched
STATUS=$?
set -e
[ $STATUS = 1 ] || { echo "the patched ramdisk doesn't test as Magisk's ($STATUS)" >&2; exit 1; }
cp new-boot.img "$OUT"
echo "patched: $OUT ($(stat -c %s "$OUT") bytes, Magisk $(unzip -p "$APK" assets/util_functions.sh | sed -n 's/^MAGISK_VER=.\(.*\).$/\1/p' | head -1))"

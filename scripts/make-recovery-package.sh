#!/usr/bin/env bash
# A package of the last release build (../build.sh with VARIANT=user) for
# a custom recovery (TWRP, OrangeFox): $WORK/release/lineage-<version>-recovery.zip
# with boot.img, the raw super image gzipped (stored in the zip: below 4 GB
# a member, no zip64 for the recovery's unzip), SHA256SUMS, and
# release/recovery/update-binary, a shell script that checks device /
# sizes / sums, writes both, reads them back and clears metadata and cache
# (userdata: Format Data, by hand). The vendor image inside carries the
# phone's proprietary firmware: don't redistribute it.
# usage: scripts/make-recovery-package.sh      (WORK / LINEAGE as build.sh)
# For a tester package: BOOT (another boot image), SUFFIX (in the name),
# README_TOP (a part of release/ put before the README), TESTER=1 (the
# build must have the debug collector; without it, it must not).
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
TOP=$(cd "$HERE/.." && pwd)
WORK=${WORK:-$TOP/out/work}
L=${LINEAGE:-$WORK/lineage}
O=$L/out/target/product/cezanne
R=$WORK/release
mkdir -p "$R"
BOOT=${BOOT:-} SUFFIX=${SUFFIX:-} README_TOP=${README_TOP:-} TESTER=${TESTER:-0}
prop() { awk -F= -v k="$1" '$1 == k { print substr($0, length(k) + 2); exit }' $O/system/build.prop $O/vendor/build.prop $O/product/etc/build.prop $O/system_ext/etc/build.prop 2>/dev/null || true; }
[ "$(prop ro.adb.secure)" = 1 ] && [ "$(prop ro.debuggable)" = 0 ] || { echo "not a release build (adb secure / debuggable)" >&2; exit 1; }
[ -z "$(find $O/system $O/product $O/vendor $O/system_ext -name adb_keys 2>/dev/null)" ] || { echo "an adb key is in the image" >&2; exit 1; }
if [ "$TESTER" = 1 ]; then
	[ -f $O/system_ext/bin/cezanne-debug.sh ] || { echo "not a tester build (no debug collector)" >&2; exit 1; }
else
	[ ! -e $O/system_ext/bin/cezanne-debug.sh ] || { echo "a tester build (debug collector inside): not a release" >&2; exit 1; }
fi
V=$(prop ro.lineage.version)
D=$R/lineage-$V$SUFFIX-recovery
rm -rf "$D" "$D.zip" && mkdir -p "$D/META-INF/com/google/android"
SIMG=$L/out/host/linux-x86/bin/simg2img
cp --reflink=auto "${BOOT:-$O/boot.img}" "$D/boot.img"
$SIMG $O/super.img "$D/super.img"
SUPER_BYTES=$(stat -c %s "$D/super.img"); BOOT_BYTES=$(stat -c %s "$D/boot.img")
(cd "$D" && sha256sum super.img > SHA256SUMS && { pigz -6 super.img 2>/dev/null || gzip -6 super.img; } && sha256sum boot.img super.img.gz >> SHA256SUMS)
RF=$HERE/release/recovery
sed -e "s|@VERSION@|$V|g; s|@SUPER_BYTES@|$SUPER_BYTES|g; s|@BOOT_BYTES@|$BOOT_BYTES|g" $RF/update-binary > "$D/META-INF/com/google/android/update-binary"
cp $RF/updater-script "$D/META-INF/com/google/android/"
{ [ -n "$README_TOP" ] && { cat "$HERE/release/$README_TOP"; echo; }; cat $RF/README.txt; echo; cat "$HERE/release/COMMON.txt"; } |
	sed "s|@VERSION@|$V|g; s|@DATE@|$(prop ro.build.date)|g; s|@KERNEL@|$(cat $L/device/xiaomi/cezanne-kernel/kernel.release)|g" > "$D/README.txt"
sh -n "$D/META-INF/com/google/android/update-binary"
# stored members: what is large is compressed already
(cd "$D" && zip -q -0 -X "$D.zip" META-INF/com/google/android/update-binary META-INF/com/google/android/updater-script README.txt SHA256SUMS boot.img super.img.gz)
rm -rf "$D"
ls -la "$D.zip" | awk '{print $5, $9}'; sha256sum "$D.zip"

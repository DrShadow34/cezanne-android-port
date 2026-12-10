#!/usr/bin/env bash
# A package of the last RELEASE build on the build PC for a custom recovery
# (OrangeFox, TWRP):
#   RELEASE=1 ADB_KEY=none scripts/night-tools/build.sh
#   scripts/make-recovery-package.sh
# -> $P/release/lineage-<version>-recovery.zip: boot.img, the raw super
# image gzipped (stored in the zip: below 4 GB a member, no zip64 for the
# recovery's unzip), SHA256SUMS, and release/recovery/update-binary, a shell
# script that checks device / sizes / sums, writes both, reads them back
# and clears metadata and cache (userdata: Format Data, by hand).
# NOT run on a phone yet. The vendor image inside carries the phone's
# proprietary firmware files: for testers, not for publishing.
# make-tester-package.sh sets BOOT (another boot image on the build PC), SUFFIX
# (in the name), README_TOP (a part of release/ put before the README) and
# TESTER=1 (the build must have the debug collector; without it, it must not).
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
. "$HERE/env.sh"   # P: the project directory on the build PC
tar c -C "$HERE/release" . | "$HERE/buildpc.sh" "rm -rf $P/release/files && mkdir -p $P/release/files && tar x -C $P/release/files"
"$HERE/buildpc.sh" bash -s -- "$P" "${BOOT:-}" "${SUFFIX:-}" "${README_TOP:-}" "${TESTER:-0}" <<'REMOTE'
set -euo pipefail
P=$1 BOOT=$2 SUFFIX=$3 README_TOP=$4 TESTER=$5
O=$P/lineage/out/target/product/cezanne
prop() { awk -F= -v k="$1" '$1 == k { print substr($0, length(k) + 2); exit }' $O/system/build.prop $O/vendor/build.prop $O/product/etc/build.prop $O/system_ext/etc/build.prop 2>/dev/null || true; }
[ "$(prop ro.adb.secure)" = 1 ] && [ "$(prop ro.debuggable)" = 0 ] || { echo "not a release build (adb secure / debuggable)" >&2; exit 1; }
[ -z "$(find $O/system $O/product $O/vendor $O/system_ext -name adb_keys 2>/dev/null)" ] || { echo "an adb key is in the image" >&2; exit 1; }
if [ "$TESTER" = 1 ]; then
	[ -f $O/system_ext/bin/cezanne-debug.sh ] || { echo "not a tester build (no debug collector)" >&2; exit 1; }
else
	[ ! -e $O/system_ext/bin/cezanne-debug.sh ] || { echo "a tester build (debug collector inside): use make-tester-package.sh" >&2; exit 1; }
fi
V=$(prop ro.lineage.version)
D=$P/release/lineage-$V$SUFFIX-recovery
rm -rf "$D" "$D.zip" && mkdir -p "$D/META-INF/com/google/android"
SIMG=$(ls $P/lineage/out/host/linux-x86/bin/simg2img)
cp --reflink=auto "${BOOT:-$O/boot.img}" "$D/boot.img"
$SIMG $O/super.img "$D/super.img"
SUPER_BYTES=$(stat -c %s "$D/super.img"); BOOT_BYTES=$(stat -c %s "$D/boot.img")
(cd "$D" && sha256sum super.img > SHA256SUMS && { pigz -6 super.img 2>/dev/null || gzip -6 super.img; } && sha256sum boot.img super.img.gz >> SHA256SUMS)
R=$P/release/files/recovery
sed -e "s|@VERSION@|$V|g; s|@SUPER_BYTES@|$SUPER_BYTES|g; s|@BOOT_BYTES@|$BOOT_BYTES|g" $R/update-binary > "$D/META-INF/com/google/android/update-binary"
cp $R/updater-script "$D/META-INF/com/google/android/"
{ [ -n "$README_TOP" ] && { cat "$P/release/files/$README_TOP"; echo; }; cat $R/README.txt; echo; cat $P/release/files/COMMON.txt; } |
	sed "s|@VERSION@|$V|g; s|@DATE@|$(prop ro.build.date)|g; s|@KERNEL@|$(cat $P/lineage/device/xiaomi/cezanne-kernel/kernel.release)|g" > "$D/README.txt"
rm -rf $P/release/files
sh -n "$D/META-INF/com/google/android/update-binary"
# stored members: what is large is compressed already
(cd "$D" && zip -q -0 -X "$D.zip" META-INF/com/google/android/update-binary META-INF/com/google/android/updater-script README.txt SHA256SUMS boot.img super.img.gz)
rm -rf "$D"
ls -la "$D.zip" | awk '{print $5, $9}'; sha256sum "$D.zip"
REMOTE

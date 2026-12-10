#!/usr/bin/env bash
# A fastboot-flashable package of the last RELEASE build on the build PC:
#   RELEASE=1 ADB_KEY=none scripts/night-tools/build.sh
#   scripts/make-fastboot-package.sh
# -> $P/release/lineage-<version>-fastboot.zip (boot, sparse super, zero
# images that clear userdata / metadata / cache as flash-android.sh does,
# flash-all.sh / .bat, README.txt). The vendor image inside carries the
# phone's proprietary firmware files: for testers, not for publishing.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
. "$HERE/env.sh"   # P: the project directory on the build PC
tar c -C "$HERE/release" . | "$HERE/buildpc.sh" "rm -rf $P/release/files && mkdir -p $P/release/files && tar x -C $P/release/files"
"$HERE/buildpc.sh" bash -s -- "$P" <<'REMOTE'
set -euo pipefail
P=$1
O=$P/lineage/out/target/product/cezanne
prop() { awk -F= -v k="$1" '$1 == k { print substr($0, length(k) + 2); exit }' $O/system/build.prop $O/vendor/build.prop $O/product/etc/build.prop $O/system_ext/etc/build.prop 2>/dev/null || true; }
[ "$(prop ro.adb.secure)" = 1 ] && [ "$(prop ro.debuggable)" = 0 ] || { echo "not a release build (adb secure / debuggable)" >&2; exit 1; }
[ -z "$(find $O/system $O/product $O/vendor $O/system_ext -name adb_keys 2>/dev/null)" ] || { echo "an adb key is in the image" >&2; exit 1; }
[ ! -e $O/system_ext/bin/cezanne-debug.sh ] || { echo "a tester build (debug collector inside): not a release" >&2; exit 1; }
V=$(prop ro.lineage.version)
D=$P/release/lineage-$V-fastboot
rm -rf "$D" "$D.zip" && mkdir -p "$D"
cp $P/release/files/flash-all.sh $P/release/files/flash-all.bat "$D/"
{ cat $P/release/files/README.txt; echo; cat $P/release/files/COMMON.txt; } > "$D/README.txt"
rm -rf $P/release/files
cp --reflink=auto $O/boot.img $O/super.img "$D/"
# what flash-android.sh does in the rescue system: no file system left
head -c $((128 << 20)) /dev/zero > "$D/zero-userdata.img"
head -c $((32 << 20)) /dev/zero > "$D/zero-metadata.img"
head -c $((16 << 20)) /dev/zero > "$D/zero-cache.img"
sed -i "s|@VERSION@|$V|g; s|@DATE@|$(prop ro.build.date)|g; s|@KERNEL@|$(cat $P/lineage/device/xiaomi/cezanne-kernel/kernel.release)|g" "$D/README.txt"
chmod +x "$D/flash-all.sh"
(cd "$D" && sha256sum boot.img super.img > SHA256SUMS)
(cd "$P/release" && zip -q -r "$(basename "$D").zip" "$(basename "$D")")
rm -rf "$D"
ls -la "$D.zip" | awk '{print $5, $9}'; sha256sum "$D.zip"
REMOTE

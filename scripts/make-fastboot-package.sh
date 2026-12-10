#!/usr/bin/env bash
# A fastboot package of the last release build (../build.sh with
# VARIANT=user): $WORK/release/lineage-<version>-fastboot.zip with boot,
# sparse super, zero images that clear userdata / metadata / cache,
# flash-all.sh / .bat and README.txt (release/). The vendor image inside
# carries the phone's proprietary firmware: don't redistribute it.
# usage: scripts/make-fastboot-package.sh      (WORK / LINEAGE as build.sh)
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
TOP=$(cd "$HERE/.." && pwd)
WORK=${WORK:-$TOP/out/work}
L=${LINEAGE:-$WORK/lineage}
O=$L/out/target/product/cezanne
R=$WORK/release
mkdir -p "$R"
prop() { awk -F= -v k="$1" '$1 == k { print substr($0, length(k) + 2); exit }' $O/system/build.prop $O/vendor/build.prop $O/product/etc/build.prop $O/system_ext/etc/build.prop 2>/dev/null || true; }
[ "$(prop ro.adb.secure)" = 1 ] && [ "$(prop ro.debuggable)" = 0 ] || { echo "not a release build (adb secure / debuggable)" >&2; exit 1; }
[ -z "$(find $O/system $O/product $O/vendor $O/system_ext -name adb_keys 2>/dev/null)" ] || { echo "an adb key is in the image" >&2; exit 1; }
[ ! -e $O/system_ext/bin/cezanne-debug.sh ] || { echo "a tester build (debug collector inside): not a release" >&2; exit 1; }
V=$(prop ro.lineage.version)
D=$R/lineage-$V-fastboot
rm -rf "$D" "$D.zip" && mkdir -p "$D"
cp "$HERE/release/flash-all.sh" "$HERE/release/flash-all.bat" "$D/"
{ cat "$HERE/release/README.txt"; echo; cat "$HERE/release/COMMON.txt"; } > "$D/README.txt"
cp --reflink=auto $O/boot.img $O/super.img "$D/"
# no file system left on userdata / metadata / cache (as ../flash.sh)
head -c $((128 << 20)) /dev/zero > "$D/zero-userdata.img"
head -c $((32 << 20)) /dev/zero > "$D/zero-metadata.img"
head -c $((16 << 20)) /dev/zero > "$D/zero-cache.img"
sed -i "s|@VERSION@|$V|g; s|@DATE@|$(prop ro.build.date)|g; s|@KERNEL@|$(cat $L/device/xiaomi/cezanne-kernel/kernel.release)|g" "$D/README.txt"
chmod +x "$D/flash-all.sh"
(cd "$D" && sha256sum boot.img super.img > SHA256SUMS)
(cd "$R" && zip -q -r "$(basename "$D").zip" "$(basename "$D")")
rm -rf "$D"
ls -la "$D.zip" | awk '{print $5, $9}'; sha256sum "$D.zip"

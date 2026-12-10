#!/usr/bin/env bash
# The tester package of the last tester build on the build PC: the recovery
# package (make-recovery-package.sh) with a Magisk-patched boot image and
# the tester README (release/tester/README.txt), copied to the build PC's
# ~/Downloads. The build:
#   TESTER=1 RELEASE=1 ADB_KEY=none VARIANT=userdebug scripts/night-tools/build.sh
# (userdebug: the debug collector's SELinux domain is permissive there;
# RELEASE=1: adb off and authorised, no key of ours; tester/tester.mk).
# For testers only: it carries the phone's proprietary firmware files.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
. "$HERE/env.sh"   # P: the project directory on the build PC
O=$P/lineage/out/target/product/cezanne
APK=$P/magisk/${MAGISK_APK:-Magisk-v31.1.apk}
"$HERE/buildpc.sh" "cat > $P/magisk/magisk-patch-boot.sh && chmod +x $P/magisk/magisk-patch-boot.sh" < "$HERE/buildpc/magisk-patch-boot.sh"
"$HERE/buildpc.sh" "$P/magisk/magisk-patch-boot.sh $APK $O/boot.img $P/release/boot-magisk.img $P/lineage/out/host/linux-x86/bin/avbtool 2>&1 | tail -1"
BOOT=$P/release/boot-magisk.img SUFFIX=-tester-root README_TOP=tester/README.txt TESTER=1 "$HERE/make-recovery-package.sh"
"$HERE/buildpc.sh" bash -s -- "$P" <<'REMOTE'
set -euo pipefail
P=$1
rm -f $P/release/boot-magisk.img
Z=$(ls -t $P/release/lineage-*-tester-root-recovery.zip | head -1)
mkdir -p ~/Downloads
cp --reflink=auto "$Z" ~/Downloads/
echo "in Downloads: $HOME/Downloads/$(basename "$Z")"
REMOTE

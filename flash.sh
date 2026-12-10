#!/usr/bin/env bash
# Installs the build of ./build.sh on the phone over fastboot: boot and
# super, then clears userdata, metadata and cache (a first install: ALL
# DATA ON THE PHONE IS ERASED). --keep-data keeps them: only for an update
# of a build of this tree already on the phone.
# The phone: bootloader unlocked, in fastboot mode (Volume Down + Power
# while it starts, or adb reboot bootloader), on USB.
# usage: ./flash.sh [--keep-data] [image dir]
#   image dir: boot.img and super.img (default: the build's
#   out/target/product/cezanne; WORK / LINEAGE as for build.sh)
set -euo pipefail
TOP=$(cd "$(dirname "$0")" && pwd)
KEEP=0
if [[ ${1:-} == --keep-data ]]; then
	KEEP=1
	shift
fi
WORK=${WORK:-$TOP/out/work}
DIR=${1:-${LINEAGE:-$WORK/lineage}/out/target/product/cezanne}
for f in boot.img super.img; do
	[[ -f $DIR/$f ]] || { echo "no $f in $DIR" >&2; exit 1; }
done
command -v fastboot > /dev/null || { echo "fastboot is missing (Android SDK platform tools)" >&2; exit 1; }
product=$(fastboot getvar product 2>&1 | sed -n 's/^product: *//p')
case $product in
cezanne*) ;;
*) echo "no Redmi K30 Ultra in fastboot mode (product: '$product')" >&2; exit 1 ;;
esac
if (( ! KEEP )); then
	printf 'This erases everything on the phone. Type YES to go on: '
	read -r answer
	[[ $answer == YES ]] || { echo "Nothing was changed."; exit 1; }
fi
fastboot flash boot "$DIR/boot.img"
fastboot flash super "$DIR/super.img"
if (( ! KEEP )); then
	# no file system left on them: Android formats them at the first boot
	Z=$(mktemp -d)
	trap 'rm -rf "$Z"' EXIT
	head -c $((128 << 20)) /dev/zero > "$Z/userdata.img"
	head -c $((32 << 20)) /dev/zero > "$Z/metadata.img"
	head -c $((16 << 20)) /dev/zero > "$Z/cache.img"
	for p in userdata metadata cache; do
		fastboot erase $p || true
		fastboot flash $p "$Z/$p.img"
	done
fi
fastboot reboot
echo "Done. The first boot takes a few minutes."

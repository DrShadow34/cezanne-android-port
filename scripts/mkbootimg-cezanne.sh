#!/usr/bin/env bash
# Boot / recovery image in the phone's layout from a kernel blob (shim + DTB
# + Image, gzipped: kernel/buildpc-kernel.sh out/kernel) and a ramdisk:
# header v2, lk's load addresses, the stock dtb section, AVB hash footer at
# the end of the full partition (lk checks boot AND recovery every boot).
# usage: mkbootimg-cezanne.sh <kernel> <ramdisk> <stock dtb section> <out.img> [boot|recovery]
#   stock dtb section: unpack_bootimg's "dtb" of the MIUI boot.img
set -euo pipefail
kernel=$1 ramdisk=$2 dtb=$3 out=$4 part=${5:-boot}
case $part in
boot) size=67108864 ;;
recovery) size=134217728 ;;
*) echo "partition: boot or recovery" >&2; exit 1 ;;
esac
# lk takes the kernel bitness from bootopt; the rest of lk's command line
# goes to lk's FDT only (the shim imports its androidboot.* words)
mkbootimg --header_version 2 --os_version 12.0.0 --os_patch_level 2023-07 \
	--kernel "$kernel" --ramdisk "$ramdisk" --dtb "$dtb" \
	--pagesize 2048 --base 0 --kernel_offset 0x40080000 --ramdisk_offset 0x47c80000 \
	--tags_offset 0x4bc80000 --dtb_offset 0x4bc80000 \
	--cmdline "bootopt=64S3,32N2,64N2 buildvariant=user" -o "$out"
avbtool add_hash_footer --image "$out" --partition_size $size --partition_name "$part" --algorithm NONE
echo "$out: $(stat -c%s "$out") B, $part"

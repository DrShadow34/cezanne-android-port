#!/vendor/bin/sh
# lk starts fastboot mode from an RTC flag (the kernel sets it for "reboot
# bootloader", kernel patch 9023) and ignores the BCB command
# "bootonce-bootloader" that init writes to misc then. Left there, it keeps
# init from writing "boot-recovery" at the next "reboot recovery" (init
# leaves a present command alone) and that restart ends in Android.
# Cleared at every boot; any other command stays.
m=/dev/block/by-name/misc
[ "$(head -c 19 $m)" = bootonce-bootloader ] || exit 0
dd if=/dev/zero of=$m bs=32 count=1 conv=notrunc,fsync 2>/dev/null &&
	echo "cezanne-bcb: cleared a stale bootonce-bootloader in misc" > /dev/kmsg

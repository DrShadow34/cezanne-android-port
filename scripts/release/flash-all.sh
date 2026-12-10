#!/bin/sh
# LineageOS 24 (Android 17) test build for the Redmi K30 Ultra (cezanne).
# ERASES ALL USER DATA. Phone in fastboot mode (Volume Down + Power),
# bootloader unlocked. See README.txt first.
set -e
cd "$(dirname "$0")"
product=$(fastboot getvar product 2>&1 | sed -n 's/^product: *//p')
case "$product" in
    cezanne*) ;;
    *) echo "This is not a Redmi K30 Ultra (product: '$product'). Stopping."; exit 1 ;;
esac
printf 'This erases everything on the phone. Type YES to go on: '
read answer
[ "$answer" = YES ] || { echo "Nothing was changed."; exit 1; }
fastboot flash boot boot.img
fastboot flash super super.img
fastboot erase userdata || true
fastboot erase metadata || true
fastboot erase cache || true
fastboot flash userdata zero-userdata.img
fastboot flash metadata zero-metadata.img
fastboot flash cache zero-cache.img
fastboot reboot
echo "Done. The first boot takes a few minutes."

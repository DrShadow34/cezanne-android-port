#!/vendor/bin/sh
# MCUSYS-off idle (cpuidle state3, registered disabled: kernel/patches 9017),
# on a minute after the boot has completed. Its first entry hung the SoC
# before MCUPM was armed (Arch port); with port patch 0045 it holds, ~10 mA
# off a static screen (NOTES "Screen-on idle").
# A marker stands while it is on; a clean shutdown or reboot removes it
# (init.cezanne.rc "on shutdown"). A boot that finds it (the last session
# ended in a reset, a hang the watchdog caught among them) leaves the state
# off for good: persist.vendor.cezanne.mcusys_off=0 (1 to try again).
S=/data/vendor/cezanne-boot
M=$S/mcusys-trial
P=persist.vendor.cezanne.mcusys_off
say() { log -p i -t cezanne-idle "$*"; }

if [ -e $M ]; then
    rm -f $M
    setprop $P 0
    say "the last session with mcusys-off ended without a shutdown: off from now on"
    exit 0
fi
if [ "$(getprop $P)" = 0 ]; then
    say "mcusys-off stays off ($P=0)"
    exit 0
fi
sleep 60
mkdir -p $S
echo 1 > $M
sync  # a reset right after must still find it (f2fs)
# the writes need CAP_SYS_ADMIN: init's (init.cezanne.rc, vendor.cezanne.mcusys_on)
for d in /sys/devices/system/cpu/cpu[0-7]/cpuidle/state3; do
    [ "$(cat $d/name 2>/dev/null)" = mcusys-off ] || { say "$d is not mcusys-off"; exit 1; }
done
setprop vendor.cezanne.mcusys_on 1
sleep 1
n=0
for d in /sys/devices/system/cpu/cpu[0-7]/cpuidle/state3; do
    [ "$(cat $d/disable)" = 0 ] && n=$((n + 1))
done
say "mcusys-off on ($n CPUs)"

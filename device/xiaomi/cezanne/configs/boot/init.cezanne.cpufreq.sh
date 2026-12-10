#!/vendor/bin/sh
# One boot in ~15 came up without cpufreq (2026-11-17): the MT6315 buck
# regulators on the SPMI bus had not probed, 11bc00.cpufreq and cci waited
# for them for good, no cpufreq cooling devices, the thermal HAL aborted in
# a loop and system_server waited for it under the boot animation.
# Run before the HALs start (init.cezanne.rc, post-fs-data): binds what
# did not probe, and if cpufreq still is not there reboots, twice at most.
F=/sys/devices/system/cpu/cpu0/cpufreq/scaling_driver
S=/data/vendor/cezanne-boot
C=$S/cpufreq-reboots
say() { echo "cezanne-cpufreq: $*" > /dev/kmsg; }

if [ -e $F ]; then
    rm -f $C
    exit 0
fi
dmesg | grep -iE "spmi|pmif|6315|vbuck|cpufreq|mcupm|deferred" | tail -60 > $S/cpufreq-fail-dmesg.txt
say "no cpufreq driver, binding what did not probe"
n=0
while [ ! -e $F ] && [ $n -lt 5 ]; do
    [ -e /sys/bus/spmi/devices/spmi-0 ] ||
        echo 10027000.spmi > /sys/bus/platform/drivers/spmi-mtk/bind 2>/dev/null
    for d in /sys/bus/spmi/devices/0-0*; do
        [ -e "$d" ] || continue
        [ -e "$d/driver" ] && continue
        say "binding $(basename $d)"
        echo "$(basename $d)" > /sys/bus/spmi/drivers/mt6315-regulator/bind 2>/dev/null
    done
    [ -e /sys/bus/platform/devices/cci/driver ] ||
        echo cci > /sys/bus/platform/drivers/mediatek-cci-mcupm/bind 2>/dev/null
    [ -e /sys/bus/platform/devices/11bc00.cpufreq/driver ] ||
        echo 11bc00.cpufreq > /sys/bus/platform/drivers/mediatek-cpufreq-mcupm/bind 2>/dev/null
    sleep 1
    n=$((n + 1))
done
if [ -e $F ]; then
    say "cpufreq up after $n round(s)"
    rm -f $C
    exit 0
fi
k=$(cat $C 2>/dev/null)
k=${k:-0}
if [ "$k" -lt 2 ]; then
    echo $((k + 1)) > $C
    say "still no cpufreq: reboot $((k + 1)) of 2"
    sync
    /system/bin/reboot
else
    say "still no cpufreq after 2 reboots: going on without"
fi

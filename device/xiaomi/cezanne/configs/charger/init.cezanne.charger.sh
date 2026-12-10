#!/vendor/bin/sh
# Charging on the MT6360 (switching charger + Type-C / PD controller), as the
# Arch port's cezanne-tcpc-guard + mt6360-chg-setup, every 5 s:
#
# - TCPC guard: plugged into a PC at boot, the PD hard reset can leave the
#   MT6360 TCPC with every register at its default, ALERT_MASK 0 included:
#   no interrupt reaches tcpci any more, TCPM sees no partner, the charger
#   gets no current (USB data still works). Rebinding the driver
#   re-initialises it and renegotiates.
#   And the laptop's Type-C port can drop VBUS ~0.1 s after the PD contract
#   and keep Rp on CC without ever bringing VBUS back: TCPM waits in
#   SNK_DEBOUNCED for good (no power, no USB). Rebinding opens CC for a
#   moment; the port sees a new sink and turns VBUS on again.
# - charger limits: input from the USB PD contract (TCPM; 9 V: up to 2 A
#   input, 3 A charge), else the BC1.2 port type (xmusb350's when it answers)
#   or the Type-C / PD 5 V current; charge voltage / current from the vendor
#   software JEITA bands on the battery temperature (2 C hysteresis back
#   towards normal, 1 C below 15 C). lk leaves 4.35 V / 500 mA.
# - cezanne-dcharge (PPS / QC 3 charge pump, QC 9 V) owns the chargers while
#   its pid is in $RUN/cezanne-dcharge and runs "$0 once" when it hands back.
# Not here: the USB gadget off on dedicated chargers (Arch: D+ disturbs QC).
RUN=/dev/cezanne-charger
TCPC=mt6360-tcpc.8.auto
TCPC_DRV=/sys/bus/platform/drivers/mt6360-tcpc
PSY=/sys/class/power_supply

rebind() {
    log -t cezanne-charger "$1, re-initialising the TCPC"
    echo $TCPC > $TCPC_DRV/unbind
    sleep 1
    echo $TCPC > $TCPC_DRV/bind
}

novbus=0
guard() {
    [ -e "$TCPC_DRV/$TCPC" ] || return
    # i2c bus of the MT6360 (.../i2c-N/N-0034/mt6360-tcpc...), TCPC at 0x4e
    bus=$(readlink -f "$TCPC_DRV/$TCPC" | sed -n 's|.*/i2c-\([0-9]*\)/[0-9]*-0034/.*|\1|p')
    [ -n "$bus" ] || return
    mask=$(i2cget -f -y "$bus" 0x4e 0x12 2>/dev/null) || return
    if [ "$mask" = 0x00 ]; then
        rebind "TCPC alert mask lost (fault $(i2cget -f -y "$bus" 0x4e 0x1f))"
        novbus=0
        return
    fi
    # CC_STATUS: Rd presented, not toggling, Rp seen; POWER_STATUS: no VBUS
    cc=$(i2cget -f -y "$bus" 0x4e 0x1d 2>/dev/null) || return
    pwr=$(i2cget -f -y "$bus" 0x4e 0x1e 2>/dev/null) || return
    if [ $((cc & 0x30)) = 16 ] && [ $((cc & 0x0f)) != 0 ] && [ $((pwr & 0x04)) = 0 ]; then
        novbus=$((novbus + 1))
    else
        novbus=0
    fi
    # 10 s without VBUS (a source turns it on within 0.3 s, a PD hard reset
    # takes ~1 s), then once a minute
    if [ $novbus -ge 2 ] && [ $(((novbus - 2) % 12)) = 0 ]; then
        rebind "Rp on CC but no VBUS for $((novbus * 5)) s (cc $cc power $pwr)"
    fi
}

limits() {
    d=$(ls -d $PSY/mt6360-chg* 2>/dev/null | head -1)
    [ -d "$d" ] || return
    # direct charging owns the chargers while it runs
    pid=$(cat $RUN/cezanne-dcharge 2>/dev/null)
    [ -n "$pid" ] && kill -0 "$pid" 2>/dev/null && return
    echo 1 > "$d/online"

    qc=$(cat $PSY/xmusb350/qc_type 2>/dev/null || echo none)
    ichg=2000000
    pd_mv=0 pd_ma=0
    for p in $PSY/tcpm-source-psy-*; do
        [ "$(cat "$p/online" 2>/dev/null)" = 1 ] || continue
        pd_mv=$(( $(cat "$p/voltage_now") / 1000 ))
        pd_ma=$(( $(cat "$p/current_max") / 1000 ))
    done

    case $qc in
        dcp|hvdcp|ocp|float|qc*) dedicated=1 ;;
        *) dedicated= ;;
    esac
    vbus_mv=$(( $(cat $PSY/bq25970/voltage_now 2>/dev/null || echo 0) / 1000 ))
    if [ "$pd_mv" -ge 8500 ]; then
        aicr=$(( pd_ma < 2000 ? pd_ma : 2000 ))000
        ichg=3000000
    elif [ -n "$dedicated" ] && [ "$(cat $PSY/xmusb350/qc_voltage 2>/dev/null || echo 0)" -ge 8500 ] &&
         [ "$vbus_mv" -ge 7000 ]; then
        # QC 2.0 / 3.0 / 3+ at 9 V (set by cezanne-dcharge; VBUS sags ~0.5 V at 2 A)
        aicr=2000000
        ichg=3000000
    else
        usb_type=$(cat "$d/usb_type")
        case $qc in
            dcp|hvdcp|ocp|qc*) usb_type="[DCP]" ;;  # vendor: OCP = DCP
            float) usb_type="[FLOAT]" ;;
            cdp) usb_type="[CDP]" ;;
        esac
        case "$usb_type" in
            *"[DCP]"*) aicr=2000000 ;;
            *"[CDP]"*) aicr=1500000 ;;
            *"[FLOAT]"*) aicr=1000000 ;;
            *) aicr=500000 ;;
        esac
        # 5 V PD / Type-C current (e.g. 3 A) above the BC1.2 guess
        [ "$pd_ma" -gt 0 ] && [ "${pd_ma}000" -gt "$aicr" ] && aicr=$(( pd_ma < 3000 ? pd_ma : 3000 ))000
    fi

    # JEITA band from the battery temperature (0.1 C)
    t=$(cat $PSY/battery/temp 2>/dev/null || echo 250)
    prev=$(cat $RUN/jeita 2>/dev/null || echo normal)
    band=normal
    if [ "$t" -ge 480 ] || { [ "$prev" = hot ] && [ "$t" -ge 460 ]; }; then
        band=hot
    elif [ "$t" -lt 0 ] || { [ "$prev" = freezing ] && [ "$t" -lt 10 ]; }; then
        band=freezing
    elif [ "$t" -lt 50 ] || { [ "$prev" = cold ] && [ "$t" -lt 60 ]; }; then
        band=cold
    elif [ "$t" -lt 100 ] || { [ "$prev" = chilly ] && [ "$t" -lt 110 ]; }; then
        band=chilly
    elif [ "$t" -lt 150 ] || { [ "$prev" = cool ] && [ "$t" -lt 170 ]; }; then
        band=cool
    fi
    cv=4450000
    case $band in
        hot)      cv=4100000; fcc=2200000 ;;  # 48..60 C
        cool)     fcc=3520000 ;;              # 10..15 C
        chilly)   fcc=2200000 ;;              # 5..10 C
        cold)     fcc=900000 ;;               # 0..5 C
        freezing) fcc=440000 ;;               # < 0 C
        *)        fcc=6000000 ;;
    esac
    echo $band > $RUN/jeita
    [ "$fcc" -lt "$ichg" ] && ichg=$fcc

    # input cap in uA (tests: drain on a charger; gone after a reboot); keep
    # it >= ~100 mA: power banks switch their output off without a load
    cap=$(cat $RUN/cezanne-aicr-max 2>/dev/null)
    [ -n "$cap" ] && [ "$aicr" -gt "$cap" ] && aicr=$cap

    echo $cv > "$d/constant_charge_voltage"
    echo $ichg > "$d/constant_charge_current"
    echo $aicr > "$d/input_current_limit"
    # logged when something but the temperature / VBUS changes
    key="pd ${pd_mv}mV/${pd_ma}mA qc $qc type $(cat "$d/usb_type" | sed 's/.*\[\(.*\)\].*/\1/') $band -> aicr $aicr ichg $ichg cv $cv"
    if [ "$key" != "$(cat $RUN/last 2>/dev/null)" ]; then
        echo "$key" > $RUN/last
        log -t cezanne-charger "$key (VBUS ${vbus_mv} mV, T $t)"
    fi
}

# Sleep state: deep suspend (the SPM's, through the ATF) on battery, s2idle
# with something in the Type-C port (mtu3 refuses deep with a cable in, and
# on a charger the current does not matter). Asleep in s2idle the phone
# drew 80..100 mA whatever was switched off; the Arch port measured 16-17
# (panel off) / ~38 mA (AOD) in deep. persist.vendor.cezanne.deep_sleep=0:
# s2idle always.
sleepmode() {
    local want=deep
    [ -e /sys/class/typec/port0-partner ] && want=s2idle
    [ "$(getprop persist.vendor.cezanne.deep_sleep 1)" = 0 ] && want=s2idle
    case "$(cat /sys/power/mem_sleep)" in
        *"[$want]"*) ;;
        *) echo $want > /sys/power/mem_sleep && log -t cezanne-charger "sleep state: $want" ;;
    esac
}

# Awake while a USB host has the phone configured (a computer: adb, MTP,
# tethering): mtu3 drops off the bus in suspend, so the phone left and came
# back at every wake, each time with Android's "USB debugging connected"
# notification and its sound. Also for the first 20 s of anything in the
# port, so that a host gets to configure it before the next suspend.
USB_AGE=0
USB_HELD=0
usbhost() {
    local want=0
    if [ -e /sys/class/typec/port0-partner ]; then
        [ $USB_AGE -lt 4 ] && want=1
        USB_AGE=$((USB_AGE + 1))
        # only with something in the port: after an unplug the state stays
        # CONFIGURED (mtu3 reports the dead bus as suspended, not detached)
        [ "$(cat /sys/class/android_usb/android0/state 2>/dev/null)" = CONFIGURED ] && want=1
    else
        USB_AGE=0
    fi
    [ $want = $USB_HELD ] && return
    if [ $want = 1 ]; then
        echo cezanne-usb-host > /sys/power/wake_lock
    else
        echo cezanne-usb-host > /sys/power/wake_unlock
    fi
    USB_HELD=$want
    log -t cezanne-charger "USB host: $([ $want = 1 ] && echo awake || echo may sleep)"
}

mkdir -p $RUN
# "once": the limits only (cezanne-dcharge after a session)
if [ "$1" = once ]; then
    limits
    exit 0
fi
while :; do
    guard
    limits
    sleepmode
    usbhost
    sleep 5
done

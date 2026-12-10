#!/vendor/bin/sh
# Audio setup for the mt8192_mt6359 "cezanne" card, as the Arch port's
# cezanne-audio-init + UCM (cezanne-HiFi.conf):
#  - two CS35L41 amps: kept out of runtime suspend (the vendor CSPL v0.13
#    firmware fails to wake), DSP protection firmware preloaded, factory
#    calibration from persist (audio/cs35l41_cal.txt), MIUI's speaker gains
#  - the amps' fixed settings; the routes per device are the audio HAL's
#    (mixer_paths.xml)
# The DSPs start with the first clocked stream (kernel patch 0037).
M=/vendor/bin/tinymix
# ctl NAME VALUE...: one argument per value ("Left Preamplifier" is one enum
# value; a byte control takes one per byte). The old tinymix exits with 2 even
# after a good byte write, so byte controls are checked by reading back.
ctl() {
    name=$1
    shift
    $M -D 0 "$name" "$@" >/dev/null 2>&1 || log -t cezanne-audio "failed: $name = $*"
}
ctl_bytes() {
    name=$1
    shift
    $M -D 0 "$name" "$@" >/dev/null 2>&1
    want=$(printf ' %02x' "$@")
    got=$($M -D 0 "$name" | tail -1 | sed 's/^[^:]*://; s/  */ /g')
    [ "$got" = "$want" ] || log -t cezanne-audio "failed: $name = $* (reads$got)"
}
wait_ctl() {
    i=0
    while [ $i -lt 100 ]; do
        $M -D 0 "$1" >/dev/null 2>&1 && return 0
        sleep 0.1; i=$((i + 1))
    done
    log -t cezanne-audio "no control: $1"
    return 1
}
be32() { printf '0x%02x 0x%02x 0x%02x 0x%02x' $(($1 >> 24 & 255)) $(($1 >> 16 & 255)) $(($1 >> 8 & 255)) $(($1 & 255)); }

for d in /sys/bus/i2c/drivers/cs35l41/*-00*; do echo on > $d/power/control; done

wait_ctl "Bottom DSP1 Preload Switch" || exit 1
ctl "Bottom DSP1 Preload Switch" 1
ctl "Top DSP1 Preload Switch" 1
wait_ctl "Bottom DSP1 Protection cd CAL_R" && wait_ctl "Top DSP1 Protection cd CAL_R" || exit 1

# persist is a firmware partition: init mounts it read-only without journal
# replay (init.cezanne.rc). "status = 1, ..., cal_r = 8396, ambient = 23, ..." for
# the bottom amp, then the same for the top one.
CAL=$(cat /mnt/vendor/fw/persist/audio/cs35l41_cal.txt 2>/dev/null)
field() { echo "$CAL" | sed -n "s/.*$1 = \([0-9]*\).*/\1/p" | sed -n "${2}p"; }
n=1
for amp in Bottom Top; do
    r=$(field cal_r $n) amb=$(field ambient $n) st=$(field status $n)
    if [ -n "$r" ] && [ "$st" = 1 ]; then
        ctl_bytes "$amp DSP1 Protection cd CAL_R" $(be32 $r)
        ctl_bytes "$amp DSP1 Protection cd CAL_AMBIENT" $(be32 $amb)
        ctl_bytes "$amp DSP1 Protection cd CAL_STATUS" $(be32 1)
        ctl_bytes "$amp DSP1 Protection cd CAL_CHECKSUM" $(be32 $((r + 1)))
        log -t cezanne-audio "$amp amp: cal_r $r ambient $amb"
    else
        log -t cezanne-audio "$amp amp: no factory calibration, defaults"
    fi
    n=$((n + 1))
done

# fixed amp settings: each DSP takes its own slot (stereo), MIUI's gains. The
# routes (and the top amp's source / gain, which the earpiece changes) are the
# HAL's: mixer_paths.xml
ctl "Bottom PCM Source" DSP
for amp in Bottom Top; do
    ctl "$amp DSP RX1 Source" ASPRX1
    ctl "$amp DSP RX2 Source" ASPRX1
    ctl "$amp Digital PCM Volume" 817  # 0 dB
done
ctl "Bottom Analog PCM Volume" 18

setprop vendor.cezanne.audio.ready 1

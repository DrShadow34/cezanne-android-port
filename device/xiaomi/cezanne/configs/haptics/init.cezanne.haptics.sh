#!/vendor/bin/sh
# AW8697 LRA, as the Arch port's cezanne-haptics-trim: the library waves play
# at the motor's resonance only with the oscillator trimmed to its F0.
# Measured once (calibrate: ~110 ms buzz, sets f0 and trim), then restored
# from /data/vendor/haptics/trim on every boot.
S=/data/vendor/haptics/trim
D=
for n in /sys/class/input/input*/name; do
    [ "$(cat $n)" = aw8697-haptics ] && D=$(readlink -f ${n%/name}/device)
done
if [ -z "$D" ]; then
    log -t cezanne-haptics "no aw8697 input device"
    exit 0
fi
if [ -s $S ]; then
    cat $S > $D/trim
else
    echo 1 > $D/calibrate && cat $D/trim > $S
fi
log -t cezanne-haptics "f0 $(cat $D/f0) (0.1 Hz) trim $(cat $D/trim)"

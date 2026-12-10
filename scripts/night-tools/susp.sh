# suspend test: screen off, no wakelock for $1 s, then awake again; results in susp.log
D=${1:-90}; W=/data/local/tmp; L=$W/susp.log
T=$(( $(date +%s) + D ))
snap() { for w in /sys/class/wakeup/wakeup*; do echo "$(cat $w/name) $(cat $w/wakeup_count) $(cat $w/event_count) $(cat $w/active_time_ms)"; done > $W/ws.$1; cat /proc/interrupts > $W/irq.$1; echo "susp-mark-$1" > /dev/kmsg; date +%s > $W/t.$1; cat /sys/power/suspend_stats/success > $W/ok.$1; cat /sys/power/suspend_stats/fail > $W/fail.$1; }
snap a
svc power stayon false; input keyevent 223
echo claude-d > /sys/power/wake_unlock
while [ $(date +%s) -lt $T ]; do sleep 1; done
echo claude-d > /sys/power/wake_lock
svc power stayon usb; input keyevent 224
snap b
ka=$(dmesg | grep "susp-mark-a" | tail -1 | sed "s/^\[ *\([0-9]*\)\..*/\1/"); kb=$(dmesg | grep "susp-mark-b" | tail -1 | sed "s/^\[ *\([0-9]*\)\..*/\1/")
wall=$(( $(cat $W/t.b) - $(cat $W/t.a) )); awake=$(( kb - ka ))
echo "window ${wall}s awake ${awake}s asleep $(( wall - awake ))s; suspends ok $(( $(cat $W/ok.b) - $(cat $W/ok.a) )) failed $(( $(cat $W/fail.b) - $(cat $W/fail.a) ))" > $L
dmesg | grep -E "PM: suspend (entry|exit)|wakeup|Wakeup|abort" | tail -60 > $W/pm.log

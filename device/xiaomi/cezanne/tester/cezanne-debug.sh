#!/system/bin/sh
# Tester builds only (TESTER=1, see tester.mk): what we need to debug a
# phone we can't hold, the radio first. Runs from post-fs-data: the whole
# log (all buffers) and the kernel log from the start, then, 5 minutes
# after the boot completed and the phone was first unlocked, the radio /
# telephony state, the firmware check (is it MIUI V14.0.5.0's?) and the
# rest; packed as /sdcard/Download/cezanne-debug-<date>.tar.gz.
# Digit runs like IMEI / IMSI / ICCID keep only their first 6 digits,
# phone numbers and coordinates are cut.
# Also installs Magisk's app once (the boot image is Magisk-patched).
D=/data/local/tmp/cezanne-debug
W=$D/cur
T=/system_ext/etc/cezanne-debug
OUT=/storage/emulated/0/Download
SETTLE=${SETTLE:-300}

mkdir -p $D
# the last three boots' raw captures stay here
rm -rf $D/prev3
[ -d $D/prev2 ] && mv $D/prev2 $D/prev3
[ -d $D/prev1 ] && mv $D/prev1 $D/prev2
[ -d $W ] && mv $W $D/prev1
mkdir -p $W
exec > $W/collector.txt 2>&1
echo "start $(date '+%F %T') uptime $(cat /proc/uptime)"

# from here on nothing rotates away before it is packed
logcat -G 16M
logcat -b all -v threadtime -f $W/logcat.txt -r 16384 -n 4 &
LOGCAT=$!
dmesg -w > $W/kmsg.txt &
KMSG=$!
getprop > $W/props-early.txt
cat /sys/fs/pstore/* > /dev/null 2>&1 && { mkdir -p $W/pstore-previous-boot; cp /sys/fs/pstore/* $W/pstore-previous-boot/ 2>/dev/null; }

n=0
until [ "$(getprop sys.boot_completed)" = 1 ] && [ "$(getprop sys.user.0.ce_available)" = true ]; do
	sleep 5
	n=$((n + 5))
	[ $n -ge 3600 ] && break
done
echo "boot completed and unlocked after ${n} s: $(date '+%F %T')"

# (Magisk.bin: the build takes no .apk as a plain file; pm reads it from stdin)
if ! pm path com.topjohnwu.magisk > /dev/null 2>&1 && [ -f $T/Magisk.bin ]; then
	echo "installing Magisk's app"
	timeout 120 pm install -r -S $(stat -c %s $T/Magisk.bin) < $T/Magisk.bin
fi

echo "waiting ${SETTLE} s for the radio"
sleep $SETTLE
echo "collecting: $(date '+%F %T')"

run() {   # run <file> <command...> (services write into a pipe, not the file;
	# a command that hangs is stopped after 90 s)
	f=$1
	shift
	{ echo "# $*"; timeout 90 "$@" 2>&1 | cat; echo "# exit $?"; } > $W/$f 2>&1
}

run props.txt getprop
run cmdline.txt cat /proc/cmdline
run kernel.txt sh -c 'uname -a; cat /proc/version; cat /proc/meminfo | head -5'
run lsmod.txt lsmod
run ps.txt ps -A -o LABEL,USER,PID,PPID,STAT,ETIME,NAME,ARGS
run partitions.txt sh -c 'ls -l /dev/block/by-name; cat /proc/partitions; df -h; mount'
run modem-nodes.txt sh -c 'ls -l /dev/ccci* /dev/ttyC* /dev/wwan* 2>&1; for f in /sys/module/cezanne_ccci/parameters/*; do echo "$f: $(cat $f)"; done; ip -d link; ip addr'
# names and sizes only: the NVRAM copy holds the IMEI
run modem-state.txt ls -lR /data/vendor/modem /mnt/vendor
run services.txt service list
run selinux.txt sh -c 'getenforce; ls -Z /vendor/bin/hw | head -60'
run telephony-debug.txt dumpsys activity service com.android.phone/.TelephonyDebugService
run telephony-registry.txt dumpsys telephony.registry
run isub.txt dumpsys isub
run carrier-config.txt dumpsys carrier_config
run telecom.txt dumpsys telecom
run connectivity.txt dumpsys connectivity
run settings.txt sh -c 'settings list global; settings list secure | grep -iE "sim|radio|mobile|data|airplane"'
run packages.txt sh -c 'pm list packages -f -s; pm list packages -3'
run tombstones.txt sh -c 'ls -l /data/tombstones /data/anr; for f in $(ls -t /data/tombstones/tombstone_* 2>/dev/null | grep -v pb | head -3); do echo "== $f"; cat $f; done'

# is the firmware MIUI V14.0.5.0's? (the images' sha256 against the
# partitions' first bytes; table from the official fastboot ROM)
{
	echo "# partition, bytes compared, result (against MIUI V14.0.5.0.SJNCNXM)"
	while read -r part size sum file; do
		case $part in ''|\#*) continue;; esac
		off=0
		case $part in *@*) off=${part#*@}; dev=/dev/block/by-name/${part%@*};; *) dev=/dev/block/by-name/$part;; esac
		if [ ! -e $dev ]; then echo "$part $size missing"; continue; fi
		got=$(dd if=$dev bs=4096 skip=$((off / 4096)) count=$(((size + 4095) / 4096)) 2>/dev/null | head -c $size | sha256sum | cut -d' ' -f1)
		[ "$got" = "$sum" ] && r=SAME || r="DIFFERENT $got"
		echo "$part $size $r"
	done < $T/firmware-V14.0.5.0.txt
	echo
	echo "# version strings"
	echo "== md1img"; head -c 67108864 /dev/block/by-name/md1img | strings | grep -m 12 -E 'MOLY|NR15|MT6885|_V[0-9]+\.'
	echo "== lk"; head -c 4194304 /dev/block/by-name/lk | strings | grep -m 8 -iE 'build|version|20[12][0-9]'
	echo "== preloader"; dd if=/dev/block/by-name/sda bs=4096 skip=1 count=256 2>/dev/null | strings | grep -m 6 -iE 'build|version|20[12][0-9]'
} > $W/firmware.fw 2>&1

echo "stopping the capture: $(date '+%F %T')"
kill $LOGCAT $KMSG
sleep 1

# masking (all text but the firmware table)
for f in $(find $W -type f -name '*.txt'); do
	sed -i -E \
		-e 's/([0-9]{6})[0-9]{8,14}[Ff]?/\1<masked>/g' \
		-e 's/\+[0-9]{9,15}/+<masked>/g' \
		-e 's/(([Ll]at|[Ll]on|[Ll]atitude|[Ll]ongitude)[=:" ]{1,3}-?[0-9]{1,3}\.[0-9])[0-9]+/\1<masked>/g' \
		$f
done
mv $W/firmware.fw $W/firmware.txt

STAMP=$(date +%Y%m%d-%H%M%S)
NAME=cezanne-debug-$STAMP
mv $W $D/$NAME
if ! tar -czf $OUT/$NAME.tar.gz -C $D $NAME 2>/dev/null; then
	# no FUSE view here: the storage underneath, owned as Android's own files
	OUT=/data/media/0/Download
	tar -czf $OUT/$NAME.tar.gz -C $D $NAME && chown 1023:1023 $OUT/$NAME.tar.gz && chmod 664 $OUT/$NAME.tar.gz
fi
mv $D/$NAME $W
echo "saved $OUT/$NAME.tar.gz ($(ls -l $OUT/$NAME.tar.gz 2>&1 | awk '{print $5}') bytes)" >> $W/collector.txt

#!/usr/bin/env bash
# Flash a lineage_cezanne build onto the phone from the rescue system (the
# RAM-only Arch toolset in the recovery slot, ssh over USB 172.16.42.1).
#   flash-android.sh fetch [dir]   images from the build PC -> out/images/<date>
#                                  (super unsparsed, SHA256SUMS)
#   flash-android.sh rescue        from a running Arch: BCB boot-recovery,
#                                  reboot, wait for the rescue system
#   flash-android.sh flash <dir>   in the rescue: boot + super written and
#                                  read back; userdata, metadata and cache
#                                  cleared so Android formats them (this
#                                  removes Arch; KEEP_DATA=1: kept, for a
#                                  build of the same lineage); then reboot
# Never touches vbmeta*, recovery or any firmware partition.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
TOP=$(cd "$HERE/.." && pwd)
. "$HERE/env.sh"   # P: the project directory on the build PC, PHONE_SSH
PHONE=${PHONE_SSH:?set PHONE_SSH in scripts/local.env}
PRODUCT_OUT=$P/lineage/out/target/product/cezanne
phone() { timeout "${T:-60}" bash "$PHONE" "$@"; }
log() { printf '%s %s\n' "$(date +%T)" "$*"; }

fetch() {
	local d=${1:-$TOP/out/images/$(date +%Y%m%d-%H%M)} f
	mkdir -p "$d"
	for f in boot.img vbmeta.img recovery.img; do
		"$HERE/buildpc.sh" "test -f $PRODUCT_OUT/$f" || { log "no $f"; continue; }
		"$HERE/buildpc.sh" "cat $PRODUCT_OUT/$f" > "$d/$f"
	done
	# super: unsparsed on the build PC (8.5 GB raw, mostly empty) and fetched as
	# zstd; super.img.info holds the raw size and sha256 for the read-back
	"$HERE/buildpc.sh" "set -e; cd $PRODUCT_OUT; t=\$(mktemp -p . super.raw.XXXX)
		if [ \"\$(head -c 4 super.img | od -An -tx4 | tr -d ' ')\" = ed26ff3a ]; then $P/lineage/out/host/linux-x86/bin/simg2img super.img \$t; else cp super.img \$t; fi
		echo \$(stat -c%s \$t) \$(sha256sum < \$t | cut -d' ' -f1) > super.img.info
		zstd -q -T0 -3 -f -o super.img.zst \$t; rm -f \$t"
	"$HERE/buildpc.sh" "cat $PRODUCT_OUT/super.img.zst" > "$d/super.img.zst"
	"$HERE/buildpc.sh" "cat $PRODUCT_OUT/super.img.info" > "$d/super.img.info"
	"$HERE/buildpc.sh" "cat $PRODUCT_OUT/system/build.prop" | grep -E '^ro\.(build\.(fingerprint|date)=|lineage\.version=)' > "$d/build-info.txt" || true
	(cd "$d" && sha256sum ./*.img ./*.zst > SHA256SUMS)
	log "fetched to $d"; ls -l "$d"
}

in_rescue() {
	[[ $(phone 'findmnt -n -o FSTYPE /') == rootfs ]]
}

rescue() {
	in_rescue && { log "already in the rescue system"; return; }
	log "Arch: BCB boot-recovery + reboot"
	phone 'set -e; m=; for u in /sys/class/block/*/uevent; do grep -qx PARTNAME=misc $u && m=/dev/$(basename $(dirname $u)); done
		(printf boot-recovery; head -c 19 /dev/zero) | dd of=$m bs=32 count=1 conv=notrunc,fsync status=none
		systemd-run --on-active=2 systemctl reboot' || true
	local n=0
	until T=8 phone true 2>/dev/null && in_rescue; do
		(( ++n < 60 )) || { log "no rescue system after 3 min"; return 1; }
		sleep 3
	done
	log "rescue system up"
}

# write an image to a partition (by GPT name) and compare its sha256 with
# a read-back of the same length; X.zst comes with X.info (raw size, sha256)
write_part() {
	local part=$1 img=$2 size sum
	if [[ $img == *.zst ]]; then
		read -r size sum < "${img%.zst}.info"
	else
		size=$(stat -c%s "$img") sum=$(sha256sum < "$img" | cut -d' ' -f1)
	fi
	log "$part <- $(basename "$img") ($size B)"
	{ if [[ $img == *.zst ]]; then cat "$img"; else zstd -q -1 -T0 -c "$img"; fi; } |
		T=1800 phone ". /tmp/dev.sh; set -e; d=\$(dev $part); zstd -dc | dd of=\$d bs=4M conv=fsync status=none"
	[[ $(T=1800 phone ". /tmp/dev.sh; head -c $size \$(dev $part) | sha256sum | cut -d' ' -f1") == "$sum" ]] ||
		{ log "$part: read-back differs"; return 1; }
	log "$part verified"
}

flash() {
	local d=${1:?image dir}
	(cd "$d" && sha256sum -c --quiet SHA256SUMS)
	in_rescue || { log "not in the rescue system: run '$0 rescue' first"; return 1; }
	# dev <partname> -> /dev/sdXN (GPT name; the rescue system has no by-partlabel links)
	phone 'cat > /tmp/dev.sh <<"EOF"
dev() { local u; for u in /sys/class/block/*/uevent; do grep -qx "PARTNAME=$1" "$u" && { echo /dev/$(basename $(dirname $u)); return; }; done; return 1; }
EOF'
	# a rescue system on the Android kernel (shim fallback) is reset after
	# watchdog.open_timeout unless something feeds the watchdog: not in the
	# middle of a write (no setsid / nohup there: a disowned script)
	phone 'grep -q watchdog.open_timeout /proc/cmdline || exit 0
		grep -qs wdfeed /proc/[0-9]*/cmdline && exit 0
		printf "#!/usr/bin/bash\ntrap \"\" HUP\nexec 3>/dev/watchdog\nwhile :; do echo k >&3; sleep 5; done\n" > /tmp/wdfeed.sh
		chmod +x /tmp/wdfeed.sh; /tmp/wdfeed.sh </dev/null >/dev/null 2>&1 & disown; echo "watchdog feeder started"'
	phone '. /tmp/dev.sh; for p in boot super userdata metadata cache; do printf "%s=%s " $p $(dev $p); done; echo'
	write_part boot "$d/boot.img"
	write_part super "$d/super.img.zst"
	if [[ ${KEEP_DATA:-0} == 1 ]]; then
		log "KEEP_DATA=1: userdata, metadata, cache kept"
		log "rebooting into Android"
		phone 'sync; (sleep 1; echo b > /proc/sysrq-trigger) >/dev/null 2>&1 &' || true
		return
	fi
	log "clearing userdata, metadata, cache (Arch's root goes here)"
	T=600 phone '. /tmp/dev.sh; set -e
		blkdiscard -f $(dev userdata) || true
		dd if=/dev/zero of=$(dev userdata) bs=4M count=32 conv=fsync status=none
		dd if=/dev/zero of=$(dev metadata) bs=4M conv=fsync status=none 2>/dev/null || true
		dd if=/dev/zero of=$(dev cache) bs=4M count=4 conv=fsync status=none
		blkid $(dev userdata) $(dev metadata) $(dev cache) || echo "no file systems left"'
	log "rebooting into Android"
	phone 'sync; (sleep 1; echo b > /proc/sysrq-trigger) >/dev/null 2>&1 &' || true
}

case ${1:-} in
fetch) fetch "${2:-}" ;;
rescue) rescue ;;
flash) flash "${2:-}" ;;
*) sed -n '2,13p' "$0"; exit 1 ;;
esac

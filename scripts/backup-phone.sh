#!/usr/bin/env bash
# Full backup of the phone (running Arch) to the build PC's second drive.
#
#   partitions/  every partition except super (Arch swap) and userdata, as
#                zstd raw images; sda / sdb (UFS boot LUNs) whole; the first
#                and last MiB of sdc (primary / backup GPT)
#   btrfs/       btrfs send streams (protocol 2, compressed extents as is) of
#                read-only snapshots of the userdata subvolumes
#   info/        partition table, subvolumes, packages, checksums
#
# Data goes phone -> this laptop -> the build PC over ssh (no keys on the phone).
# Every phone command holds a logind sleep inhibitor: cezanne-aod suspends a
# locked phone mid-command otherwise. Finished files are renamed into place,
# so a re-run skips them; partial ones end in .part.
#
# The snapshots stay on the phone (/run/backup-top is only their mount) as
# parents for a quick incremental send right before the phone is wiped:
#   PARENT=<name of this backup> backup-phone.sh <new name>
#
# Usage: backup-phone.sh [name]     (default pre-android-YYYYMMDD)
set -euo pipefail

HERE=$(cd "$(dirname "$0")" && pwd)
. "$HERE/env.sh"   # PHONE_SSH, BACKUP_DIR, the build PC
NAME=${1:-pre-android-$(date +%Y%m%d)}
PARENT=${PARENT:-}
DEST=${BACKUP_DIR:?set BACKUP_DIR in scripts/local.env}/$NAME
SNAPDIR=/run/backup-top/backup-snapshots   # in the top-level subvolume of userdata

phone() { "${PHONE_SSH:?set PHONE_SSH in scripts/local.env}" "$@"; }
buildpc() { "$HERE/buildpc.sh" "$@"; }
INHIBIT='systemd-inhibit --what=sleep --mode=block --who=backup-phone --why=backup'

log() { printf '%s %s\n' "$(date +%H:%M:%S)" "$*"; }

# put stdin into $DEST/$1 on the build PC, atomically
store() { buildpc "cat > '$DEST/$1.part' && mv '$DEST/$1.part' '$DEST/$1'"; }
have() { buildpc "test -s '$DEST/$1'"; }

buildpc "mkdir -p '$DEST/partitions' '$DEST/btrfs' '$DEST/info'"

# ---- info
log "info"
phone "$INHIBIT bash -c 'set -x; uname -a; cat /proc/cmdline; lsblk -b -o NAME,PARTLABEL,PARTUUID,SIZE,FSTYPE,LABEL,MOUNTPOINT;
       sfdisk -d /dev/sdc; btrfs subvolume list -a /; btrfs filesystem usage -b /; cat /etc/fstab;
       /usr/local/lib/cezanne/cezanne-bootmode; pacman -Q' 2>&1" | store info/phone-info.txt
phone "lsblk -J -O" | store info/lsblk.json
phone "sfdisk -d /dev/sdc" | store info/sdc.sfdisk

# ---- partitions: name = <dev>-<partlabel>.img.zst (sdc1 has no label: recovery)
mapfile -t PARTS < <(phone "lsblk -lnbo NAME,PARTLABEL /dev/sda /dev/sdb /dev/sdc" | awk '
    $1 == "sdc" { next }                       # whole LUN: only its GPT copies below
    $2 == "super" || $2 == "userdata" { next }
    { lbl = $2; if (lbl == "") lbl = ($1 == "sdc1") ? "recovery" : "lun"; print $1 " " lbl }')

if ! have info/SHA256SUMS.phone; then
    log "checksums on the phone (${#PARTS[@]} devices)"
    devs=$(printf '/dev/%s ' $(printf '%s\n' "${PARTS[@]}" | cut -d' ' -f1))
    phone "$INHIBIT sha256sum $devs" | store info/SHA256SUMS.phone
fi

for p in "${PARTS[@]}"; do
    dev=${p% *}; lbl=${p#* }
    f=partitions/$dev-$lbl.img.zst
    have "$f" && continue
    log "partition $dev ($lbl)"
    phone "$INHIBIT bash -c 'dd if=/dev/$dev bs=4M status=none | zstd -q -3 -T2 -c'" | store "$f"
done

# GPT: primary (LBA 0-5 on 4 KiB sectors) and backup at the end of the LUN
if ! have partitions/sdc-gpt-head.img.zst; then
    log "GPT copies"
    phone "dd if=/dev/sdc bs=1M count=1 status=none | zstd -q -c" | store partitions/sdc-gpt-head.img.zst
    phone "dd if=/dev/sdc bs=1M skip=\$(( \$(blockdev --getsize64 /dev/sdc) / 1048576 - 1 )) status=none | zstd -q -c" \
        | store partitions/sdc-gpt-tail.img.zst
fi

# ---- userdata subvolumes
log "snapshots on the phone"
phone "$INHIBIT bash -c 'set -e
    mkdir -p /run/backup-top
    mountpoint -q /run/backup-top || mount -o subvolid=5 /dev/sdc60 /run/backup-top
    mkdir -p $SNAPDIR/$NAME
    cd $SNAPDIR/$NAME
    [ -e root ]         || btrfs subvolume snapshot -r /run/backup-top/@ root
    [ -e home ]         || btrfs subvolume snapshot -r /run/backup-top/@home home
    [ -e chroot-root ]  || btrfs subvolume snapshot -r /run/backup-top/@/var/lib/cezanne/chroot/root chroot-root
    [ -e chroot-alarm ] || btrfs subvolume snapshot -r /run/backup-top/@/var/lib/cezanne/chroot/alarm chroot-alarm
    sync'"

for s in root home chroot-root chroot-alarm; do
    f=btrfs/$s.send.zst
    have "$f" && continue
    par=
    [ -n "$PARENT" ] && par="-p $SNAPDIR/$PARENT/$s"
    log "btrfs send $s ${PARENT:+(incremental from $PARENT)}"
    phone "$INHIBIT bash -c 'nice -n 10 ionice -c3 btrfs send --compressed-data $par $SNAPDIR/$NAME/$s | zstd -q -3 -T3 -c'" \
        | store "$f"
done

# ---- verify on the build PC
log "verifying on the build PC"
buildpc "cd '$DEST' && bash -s" <<'EOF' | tee /dev/stderr | store info/VERIFY.txt
set -u
bad=0
while read -r sum dev; do
    d=${dev#/dev/}
    f=$(ls partitions/"$d"-*.img.zst 2>/dev/null | head -1)
    got=$(zstd -dc "$f" | sha256sum | cut -d' ' -f1)
    if [ "$got" = "$sum" ]; then echo "ok   $f"; else echo "BAD  $f"; bad=1; fi
done < info/SHA256SUMS.phone
for f in btrfs/*.send.zst; do
    if zstd -dc "$f" | btrfs receive --dump > /dev/null 2>"$f.dump-err"; then
        echo "ok   $f (stream parses, CRCs good)"; rm -f "$f.dump-err"
    else
        echo "BAD  $f (see $f.dump-err)"; bad=1
    fi
done
( cd partitions && sha256sum ./*.zst ) > SHA256SUMS.partitions-zst
( cd btrfs && sha256sum ./*.zst ) > SHA256SUMS.btrfs-zst
du -sh partitions btrfs
echo "result: $([ $bad = 0 ] && echo ALL OK || echo FAILURES)"
EOF
log "done: $DEST"

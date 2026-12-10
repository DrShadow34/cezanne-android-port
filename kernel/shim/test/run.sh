#!/usr/bin/env bash
# Host test of the shim's lk import (needs clang, gcc, dtc, python3).
# usage: run.sh <Arch DTB> <Image> <lk.dtb> [workdir]
#   Arch DTB / Image: from a linux-cezanne boot image (unpack_bootimg, then
#   split the gunzipped kernel with the shim descriptors); lk.dtb: lk's FDT
#   as the shim saved it (lk-fdt carve-out). Never commit lk.dtb: it carries
#   the phone's serial number and chip id.
# Case A: the Arch DTB unchanged -> the shim's output DTB must be identical
#   except for the initrd range (lk's).
# Case B: Android-style DTB (initrd 0, cezanne,lk-bootargs = "androidboot.")
#   -> initrd from lk, our bootargs + lk's androidboot.* words, valid FDT.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
SHIM=$HERE/..
DTB=$(realpath "$1") IMAGE=$(realpath "$2") LK=$(realpath "$3")
W=${4:-$(mktemp -d)}
mkdir -p "$W" && cd "$W"
DTC=${DTC:-dtc}

clang --target=aarch64-linux-gnu -nostdlib -ffreestanding -c "$SHIM/shim.S" -o shim.o
clang --target=aarch64-linux-gnu -nostdlib -ffreestanding -fno-builtin -O2 \
    -mstrict-align -mgeneral-regs-only -fno-pic -fno-stack-protector -Wall -Werror \
    -c "$SHIM/shim.c" -o shim-c.o
ld.lld -T "$SHIM/shim.lds" shim.o shim-c.o -o shim.elf
llvm-objcopy -O binary shim.elf shim.bin
gcc -O1 -g -Wall -Wno-unused-function -fno-builtin -fno-strict-aliasing -o host-test "$HERE/host-test.c"

chosen() {	# chosen <dtb> <prop>: value as dtc prints it
    "$DTC" -q -I dtb -O dts "$1" | sed -n "/^\t\(chosen: \)\?chosen {/,/^\t};/{s/^\t\t$2 = \(.*\);\$/\1/p}" | head -1
}
lk_start=$(chosen "$LK" linux,initrd-start) lk_end=$(chosen "$LK" linux,initrd-end)
lk_words=$(chosen "$LK" bootargs | tr -d '"' | tr ' ' '\n' | grep '^androidboot\.' | tr '\n' ' ' | sed 's/ $//')
fail=0
check() { if [[ $2 == "$3" ]]; then echo "ok   $1"; else echo "FAIL $1: got [$2] want [$3]"; fail=1; fi; }

# A: Arch DTB
cp "$DTB" a.dtb
python3 -I "$SHIM/mkshim.py" shim.bin a.dtb "$IMAGE" a.blob >/dev/null
./host-test a.blob "$LK" a.out.dtb a.Image a.log >/dev/null
cmp -s a.Image "$IMAGE"; check "A: Image at 0x40200000" $? 0
"$DTC" -q -I dts -O dtb -o a.want.dtb <("$DTC" -q -I dtb -O dts a.dtb |
    sed "s/^\(\t\tlinux,initrd-start = \).*/\1<0x00 ${lk_start//[<>]/}>;/; s/^\(\t\tlinux,initrd-end = \).*/\1<0x00 ${lk_end//[<>]/}>;/")
"$DTC" -q -I dtb -O dts a.out.dtb > a.out.dts
check "A: DTB = ours with lk's initrd" "$("$DTC" -q -I dtb -O dts a.want.dtb | diff - a.out.dts | wc -l)" 0
check "A: bootargs unchanged" "$(chosen a.out.dtb bootargs)" "$(chosen a.dtb bootargs)"
check "A: log" "$(grep -c 'initrd from lk' a.log)/$(grep -c 'bootargs' a.log)" "1/0"

# B: Android-style DTB
"$DTC" -q -I dtb -O dts a.dtb | sed \
    -e "s/^\(\t\tlinux,initrd-start = \).*/\1<0x00 0x00>;/" \
    -e "s/^\(\t\tlinux,initrd-end = \).*/\1<0x00 0x00>;/" \
    -e "s/^\(\t\tbootargs = .*\)/\1\n\t\tcezanne,lk-bootargs = \"androidboot.\";/" > b.dts
"$DTC" -q -I dts -O dtb -o b.dtb b.dts
python3 -I "$SHIM/mkshim.py" shim.bin b.dtb "$IMAGE" b.blob >/dev/null
./host-test b.blob "$LK" b.out.dtb b.Image b.log >/dev/null
"$DTC" -I dtb -O dts b.out.dtb > b.out.dts 2> b.out.warn
"$DTC" -I dtb -O dts b.dtb > /dev/null 2> b.warn
check "B: dtc reads the result, same warnings as the input" "$(diff b.warn b.out.warn | wc -l)" 0
want_args="$(chosen b.dtb bootargs | tr -d '"') $lk_words"
check "B: bootargs" "$(chosen b.out.dtb bootargs | tr -d '"')" "$want_args"
check "B: initrd" "$(chosen b.out.dtb linux,initrd-start) $(chosen b.out.dtb linux,initrd-end)" \
    "<0x00 ${lk_start//[<>]/}> <0x00 ${lk_end//[<>]/}>"
# everything else as in b.dts
"$DTC" -q -I dts -O dts b.dts | grep -vP '^\t\t(bootargs|linux,initrd-)' > b.rest
grep -vP '^\t\t(bootargs|linux,initrd-)' b.out.dts > b.out.rest
check "B: rest of the DTB unchanged" "$(diff b.rest b.out.rest | wc -l)" 0
check "B: log" "$(grep -c 'initrd from lk' b.log)/$(grep -c 'lk bootargs words' b.log)" "1/1"
cmp -s b.Image "$IMAGE"; check "B: Image at 0x40200000" $? 0
# C: Android-style DTB + a fallback ramdisk (no MIUI Image)
head -c 1000003 /dev/urandom > c.fallback.rd
python3 -I "$SHIM/mkshim.py" shim.bin b.dtb "$IMAGE" c.blob - c.fallback.rd >/dev/null
lk_rd_size=$(( ${lk_end//[<>]/} - ${lk_start//[<>]/} ))
head -c $lk_rd_size /dev/zero | tr '\0' '\132' > c.lk.rd	# 0x5a, as host-test fills it
for t in 0 2 3; do
	./host-test c.blob "$LK" c$t.out.dtb c$t.Image c$t.log $t c$t.rd > c$t.out
	cmp -s c$t.Image "$IMAGE"; check "C$t: Image at 0x40200000" $? 0
	if (( t < 3 )); then
		check "C$t: counter" "$(grep '^tries' c$t.out)" "tries $((t + 1))"
		cmp -s c$t.rd c.lk.rd; check "C$t: lk's ramdisk, lk's range" $? 0
		check "C$t: bootargs" "$(chosen c$t.out.dtb bootargs | tr -d '"')" "$want_args"
	else
		check "C$t: counter reset" "$(grep '^tries' c$t.out)" "tries 0"
		cmp -s c$t.rd c.fallback.rd; check "C$t: fallback ramdisk, its range" $? 0
		check "C$t: initrd" "$(grep '^initrd' c$t.out)" "initrd 0x47c80000 $(printf '%#x' $((0x47c80000 + 1000003)))"
		check "C$t: log" "$(grep -c 'fallback ramdisk' c$t.log)" 2
	fi
done
# A's blob has no ramdisk: the counter is left alone
./host-test a.blob "$LK" a2.out.dtb a2.Image a2.log 2 a2.rd > a2.out
check "A: counter untouched" "$(grep '^tries' a2.out)" "tries 2"

echo "work dir $W"; exit $fail

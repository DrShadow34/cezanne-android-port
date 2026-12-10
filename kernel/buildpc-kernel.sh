#!/usr/bin/env bash
# Runs on the build PC (started by build-kernel.sh): the Android kernel from
# cezanne-linux-port's linux-cezanne PKGBUILD, then the Android DTB and the
# kernel blob lk boots (shim + DTB + Image, gzip).
# usage: buildpc-kernel.sh <work dir> [blob]
#   work dir: port/ (git archive of cezanne-linux-port), android/ (this
#   directory of android17-cezanne), stock-boot.img, optionally
#   fallback.rd (the rescue system's ramdisk: never published, it carries
#   the phone's ssh host keys)
#   blob: only redo the DTB and the blobs from an earlier build in <work dir>
# Output: <work dir>/out/{kernel,kernel-dev,Image,board.dtb,board.dts,config,
#   kernel.release,modules/} and BUILD-OK / BUILD-FAILED as the last line.
#   kernel-dev (with fallback.rd): after 3 boots that never reach adbd the
#   shim boots this kernel with the rescue ramdisk instead (bring-up).
set -euo pipefail
W=$(realpath "$1")
# P: the project directory (exported by scripts/buildpc.sh)
SRCDEST=${P:?}/kernel/srcdest
trap 'echo "BUILD-FAILED $?"' ERR
cd "$W"

# the package dir with Android's config (same PKGBUILD, layout found from
# its location); "-android" in the kernel release keeps it apart from Arch's
PK=port/linux/packaging/linux-cezanne
S=$W/$PK/src
if [[ ${2:-} != blob ]]; then
cat "$PK/config" android/android.config > "$PK/config.merged"
mv "$PK/config.merged" "$PK/config"
sed -i 's/^_localver=-cezanne\$pkgrel$/_localver=-cezanne$pkgrel-android/' "$PK/PKGBUILD"
grep -q '^_localver=-cezanne\$pkgrel-android$' "$PK/PKGBUILD"
cp stock-boot.img "$PK/stock-boot.img"
# Android-only kernel patches (android/patches) go after the port's own
cp android/patches/*.patch port/linux/patches/
# Android-only fixes to the port's out-of-tree drivers (android/
# driver-patches, paths from port/linux: drivers/...), before the package
# copies them
for p in android/driver-patches/*.patch; do
	[[ -e $p ]] || continue
	patch -d port/linux -p1 --forward --no-backup-if-mismatch < "$p"
done

# sources: the kernel tarball and the MediaTek repositories, seeded once
# from an Arch package build next to $P if there is one (reflinks on
# btrfs); makepkg downloads what is missing
A=$(dirname "$P")/arch-port-pkg/packaging/linux-cezanne
if [[ ! -d $SRCDEST && -d $A ]]; then
	mkdir -p "$SRCDEST"
	cp -a --reflink=auto "$A"/linux-*.tar.xz "$SRCDEST"/
	for r in conninfra wlan-adaptor wlan-core-gen4m common connfem bt-mt66xx gps; do
		[[ -d $A/$r ]] && cp -a --reflink=auto "$A/$r" "$SRCDEST/$r"
	done
fi

mkdir -p tmp "$SRCDEST"
(cd "$PK" && TMPDIR=$W/tmp SRCDEST=$SRCDEST makepkg --config "$W/port/software-patches/packaging/makepkg-host.conf" \
	-d -f -C --noarchive --noconfirm)

REL=$(cat "$S/build/include/config/kernel.release")
rm -rf out && mkdir -p out/modules
cp "$S/build/arch/arm64/boot/Image" out/Image
cp "$S/build/.config" out/config
echo "$REL" > out/kernel.release
python3 -I android/check-config.py android/android.config out/config
# every module the package installs (in-tree + modules.map), flat
find "$W/$PK/pkg/linux-cezanne/usr/lib/modules/$REL" -name '*.ko' -exec cp {} out/modules/ \;
cp "$W/$PK/pkg/linux-cezanne/usr/lib/modules/$REL"/modules.{order,builtin} out/ 2>/dev/null || true
fi
REL=$(cat out/kernel.release)

# Android DTB: the board DTS, /chosen bootargs without Arch's (watchdog
# off for tests, splash, tty settings), plus Android's; initrd and
# androidboot.* come from lk through the shim
DTS=port/linux/dts
cpp -nostdinc -undef -x assembler-with-cpp -D__DTS__ -DCEZANNE_DRM \
	-I "$DTS" -I "$S/linux/include" -I "$S/linux/scripts/dtc/include-prefixes" \
	"$DTS/mt6885-xiaomi-cezanne.dts" > out/board.dts
ARGS=$(grep -m1 -oP '^\s*bootargs = "\K[^"]*' out/board.dts)
KEEP=$(for a in $ARGS; do
	case $a in
	watchdog.handle_boot_enabled=*|console=*|quiet|splash|loglevel=*|vt.*) ;;
	*) printf '%s ' "$a" ;;
	esac
done)
ANDROID_ARGS=$(grep -v '^#' android/android-bootargs | tr '\n' ' ' | sed 's/  */ /g; s/ $//')
cat >> out/board.dts <<EOF
&{/chosen} {
	bootargs = "${KEEP}${ANDROID_ARGS}";
	cezanne,lk-bootargs = "androidboot.";
	linux,initrd-start = <0x0 0x0>;
	linux,initrd-end = <0x0 0x0>;
};
/*
 * The shim's boot flag / failed-boot counter (BOOTSEL_ADDR 0x4d0eff00) sits
 * at the end of the pstore carve-out, in pmsg: Android's logd writes there.
 * ramoops lays out dump records, console, ftrace, pmsg in that order and
 * rounds console / ftrace / pmsg down to powers of two, so the carve-out
 * loses 32 KiB of pmsg at its end: dump 0x4f000 (console stays at
 * 0x4d05f000, where the shim logs), console 0x80000, ftrace 0x1000, pmsg
 * 0x8000 = 0xd8000; the rest is the flag's, reserved on its own.
 */
&{/reserved-memory/pstore@4d010000} {
	reg = <0x0 0x4d010000 0x0 0xd8000>;
	pmsg-size = <0x8000>;
};
&{/reserved-memory} {
	bootsel@4d0e8000 {
		reg = <0x0 0x4d0e8000 0x0 0x8000>;
		no-map;
	};
};
/*
 * CPU thermal limits for Android (user, 2026-11-17: the phone stays barely
 * warm, Geekbench 6 as the measure; the port's values are Arch's, tuned
 * for long game sessions):
 * - big cores: the port's map starts at state 5, so above the switch-on
 *   trip (55 C) the A77s never went over 1.93 GHz. No lower limit here:
 *   power_allocator alone decides (k_pu from init.cezanne.rc: full power to
 *   ~87 C, down to sustainable-power at the control trip).
 * - control trip 95 C instead of 80 C; little cores passive from 95 C
 *   instead of 85 C. Critical stays 115 C.
 * Geekbench 6.7.1 multi-core: 2820 (port's values), 2954 (no floor, 80 C),
 * 3159 (95 C), 3195 (100 C); single-core 1010 -> 1065.
 */
&{/thermal-zones/cpu-big0-thermal/cooling-maps/map0} {
	cooling-device = <&cpu4 0xffffffff 0xffffffff>;
};
&cpu_big0_hot {
	temperature = <95000>;
};
&cpu_little0_alert {
	temperature = <95000>;
};
&{/thermal-zones/cpu-big1-thermal/cooling-maps/map0} {
	cooling-device = <&cpu4 0xffffffff 0xffffffff>;
};
&cpu_big1_hot {
	temperature = <95000>;
};
&cpu_little1_alert {
	temperature = <95000>;
};
&{/thermal-zones/cpu-big2-thermal/cooling-maps/map0} {
	cooling-device = <&cpu4 0xffffffff 0xffffffff>;
};
&cpu_big2_hot {
	temperature = <95000>;
};
&cpu_little2_alert {
	temperature = <95000>;
};
&{/thermal-zones/cpu-big3-thermal/cooling-maps/map0} {
	cooling-device = <&cpu4 0xffffffff 0xffffffff>;
};
&cpu_big3_hot {
	temperature = <95000>;
};
&cpu_little3_alert {
	temperature = <95000>;
};
/*
 * MCUSYS-off idle (the SPM's, MIUI's screen-on idle): disabled in the port
 * since its first entry hung the SoC before MCUPM was armed (port 0045 does
 * that now). Registered off here (kernel/patches 9017) and enabled from
 * sysfs (cpuidle state3 disable = 0 on every CPU) while it is tested.
 */
&mcusys_off {
	status = "okay";
	cezanne,start-off;
};
/*
 * Bluetooth SCO data (kernel/patches 9005): the BSP's mtk-btcvsd-snd node
 * (PKV registers, shared RAM bank 2, SPI 373, the interrupt mask and the
 * register offsets) for /dev/btsco.
 */
&{/soc} {
	btsco@18830000 {
		compatible = "mediatek,mtk-btsco";
		reg = <0x0 0x18830000 0x0 0x2000>,
		      <0x0 0x18840000 0x0 0x20000>;
		interrupts = <0 373 4>;
		mediatek,infracfg = <&infracfg_ao>;
		mediatek,offset = <0xf00 0x800 0x140 0x144 0x148>;
	};
};
/*
 * NFC: the SN100U raw for Android's NXP HAL (kernel/patches 9006,
 * /dev/nxp-nci) instead of the kernel's NCI stack; GPIO11 is its interrupt.
 */
&i2c6 {
	nfc@28 {
		compatible = "nxp,nxpnfc-chardev";
		irq-gpios = <&pio 11 0>;
	};
};
/*
 * The left pop-up camera light (rgb:status) up to its IMAX range's full
 * scale: the lights HAL fades both lights in with the camera, and at the
 * notification light's 0.375 mA the left one looked off next to the right
 * (6.375 mA). The HAL keeps notifications at the vendor's level (30 / 255).
 */
&i2c9 {
	led-controller@64 {
		multi-led {
			led-max-microamp = <3187>;
		};
	};
};
EOF
"$S/build/scripts/dtc/dtc" -q -I dts -O dtb -o out/board.dtb out/board.dts

# shim + DTB + Image, gzip without FNAME (lk)
cd out
clang --target=aarch64-linux-gnu -nostdlib -ffreestanding -c ../android/shim/shim.S -o shim.o
clang --target=aarch64-linux-gnu -nostdlib -ffreestanding -fno-builtin -O2 \
	-mstrict-align -mgeneral-regs-only -fno-pic -fno-stack-protector -Wall -Werror \
	-c ../android/shim/shim.c -o shim-c.o
ld.lld -T ../android/shim/shim.lds shim.o shim-c.o -o shim.elf
llvm-objcopy -O binary shim.elf shim.bin
python3 -I ../android/shim/mkshim.py shim.bin board.dtb Image kernel.bin
gzip -n -9 -c kernel.bin > kernel
rm -f kernel-dev
if [[ -f ../fallback.rd ]]; then
	python3 -I ../android/shim/mkshim.py shim.bin board.dtb Image kernel-dev.bin - ../fallback.rd
	gzip -n -9 -c kernel-dev.bin > kernel-dev
fi
rm -f shim.o shim-c.o shim.elf kernel.bin kernel-dev.bin
echo "kernel $REL, $(ls modules | wc -l) modules"
echo BUILD-OK

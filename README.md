# cezanne-android-port

LineageOS 24 (Android 17) for the Redmi K30 Ultra (cezanne, MediaTek
MT6885 / Dimensity 1000+) on the mainline Linux kernel of
[cezanne-linux-port](https://github.com/DrShadow34/cezanne-linux-port).

Not the usual route of a vendor kernel with MIUI's vendor partition: the
kernel is mainline 7.3.1 with the Linux port's drivers, and the vendor side
(HALs and daemons for the modem, radio, camera, GNSS, fingerprint,
sensors, audio, charging and the rest) is written for that kernel. From
the stock system only the firmware the hardware itself loads is used
(taken from the phone's partitions at build time, not included here).

What works and what doesn't: [HARDWARE.md](HARDWARE.md).

### Caveats

1. Most of this repository (code, patches, documentation) was written by
   Claude, Anthropic's AI model, as was most of the Linux port. It was
   tested on one phone.
2. No support whatsoever. Flashing replaces MIUI; keep a backup of your
   partitions and know how to get back to the stock ROM (MIUI fastboot ROM
   with Xiaomi's tools, or the Windows flasher here).
3. Nothing here is meant for upstream as is: review before reusing.

## Layout

| Directory | What |
|---|---|
| `device/xiaomi/cezanne/` | the device tree: board / product config, sepolicy, init, overlays, and the vendor HALs and daemons (radio, modem, camera, GNSS, fingerprint, face, sensors, vibrator, lights, charger, Wi-Fi, NFC, codec2, AI service, CezanneParts settings app) |
| `patches/lineage/` | changes to LineageOS projects, one series per project path (applied by `scripts/sync-tree.sh`) |
| `kernel/` | the Android kernel on top of cezanne-linux-port: Android patches (`patches/9xxx`), driver changes (`driver-patches/`), the config fragment, boot arguments, the boot shim, build scripts |
| `mesa/` | Mesa 26.2.5 (Panfrost GLES, PanVK Vulkan) for Android with the port's Mali-G77 patches |
| `camera/` | libcamera for Android (software ISP on the GPU) and the camera engine the camera HAL uses |
| `video/` | hardware video decoding (VA-API driver cezanne-va + FFmpeg) for the codec2 HAL |
| `ai/` | the AI runtime on the APU (upscaling, segmentation, depth) for Android |
| `face/` | face unlock's model and runtime fetch |
| `voice/` | the call noise suppression filter (RNNoise) |
| `scripts/` | the steps behind `build.sh` (tree sync, release packages) and the LineageOS revisions the patches apply to; `release/` holds the packages' install scripts and texts |
| `windows-flasher/` | a Windows app that installs the build (fastboot / recovery packages) and goes back to MIUI |

## Building

On an x86-64 PC with Arch Linux (the kernel is built from the Linux
port's PKGBUILD with `makepkg`) and what a LineageOS build needs (see
LineageOS's build guides: a few hundred GB free, 32 GB of RAM or more),
plus clang / lld / llvm, `dtc`, `meson`, `ninja` and `python3`:

1. Put the files from your phone's stock system that this repository
   cannot include into the work directory (`out/work`, or `WORK=...`):
   - `stock/boot.img`: the boot image of the MIUI fastboot ROM (lk needs
     its DTB section);
   - `firmware/vendor-firmware/`: the files the drivers load from
     `/vendor/firmware`, from the phone's stock partitions (the set the
     Linux port's `collect-stock-firmware.sh` gathers);
   - `firmware/vendor-thh/thh/`: a copy of the stock vendor partition's
     `/thh` (the TEE's trusted apps).
2. `./build.sh` makes the LineageOS 24.0 checkout (`repo`), clones
   [cezanne-linux-port](https://github.com/DrShadow34/cezanne-linux-port)
   next to this repository, builds the kernel, Mesa, libcamera, the video
   decoder and the APU runtime, puts everything into the checkout and
   builds `boot.img` and `super.img`. Steps can be run on their own
   (`./build.sh kernel`, `./build.sh sync android`, ...); each logs to
   `out/work/logs/`. `VARIANT=user ./build.sh` builds a release.
   `scripts/lineage-revisions.txt` lists the revisions the LineageOS
   patches were made against.
3. `./flash.sh` installs the build over fastboot (bootloader unlocked,
   phone in fastboot mode). It erases all data on the phone; `./flash.sh
   --keep-data` updates an install of an earlier build of this tree.

`scripts/make-fastboot-package.sh` and `scripts/make-recovery-package.sh`
turn a release build into packages for `flash-all` / the Windows flasher
or for TWRP. They contain the phone's proprietary firmware: don't
redistribute them.

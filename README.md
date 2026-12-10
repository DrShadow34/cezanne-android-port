# cezanne-android-port

LineageOS 24 (Android 17) for the Redmi K30 Ultra (cezanne, MediaTek
MT6885 / Dimensity 1000+) on the mainline Linux kernel of
[cezanne-linux-port](https://github.com/DrShadow34/cezanne-linux-port).

Not the usual route of a vendor kernel with MIUI's vendor partition: the
kernel is mainline 7.3.1 with the Linux port's drivers, and the vendor side
is written for it — our own HALs and daemons for the modem, radio, camera,
GNSS, fingerprint, sensors, audio, charging and the rest. From the stock
system only the firmware the hardware itself loads is used (taken from
the phone's own partitions at build time, not included here).

What works and what doesn't: [HARDWARE.md](HARDWARE.md).

### Caveats

1. Like the Linux port, this was written with an AI assistant (Claude) and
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
| `scripts/` | build, sync and packaging scripts; `release/` holds the install packages' scripts and texts |
| `windows-flasher/` | a Windows app that installs the build (fastboot / recovery packages) and goes back to MIUI |

## Building

You need a Linux PC for the LineageOS build (the scripts drive it over
ssh from another machine, which may be the same one), a checkout of
[cezanne-linux-port](https://github.com/DrShadow34/cezanne-linux-port)
(the kernel, patches and drivers; built at commit `f6c3dfc`), and files
from the phone or its stock ROM that this repository does not include.

1. `cp scripts/local.env.example scripts/local.env` and fill it in: the
   build PC (`BUILD_HOST`, ssh options) and the project directory there
   (`P`). The checkout of cezanne-linux-port is looked for next to this
   repository (`PORT` otherwise).
2. On the build PC, under `$P`:
   - `lineage/`: LineageOS 24.0, `scripts/buildpc/sync.sh` (Google's
     `repo` in `$P/bin`). `scripts/buildpc/lineage-revisions.txt` lists
     the revisions the patches were made against.
   - `stock/boot.img` and `stock/boot-unpacked/dtb`: the boot image of the
     MIUI fastboot ROM and its DTB section (lk needs the stock DTB in the
     boot image).
   - `firmware/vendor-firmware/`: the files the drivers load from
     `/vendor/firmware`, from the phone's stock partitions (the set the
     Linux port's `collect-stock-firmware.sh` gathers), and
     `firmware/vendor-thh/thh/`: a copy of the stock vendor partition's
     `/thh` (the TEE's trusted apps).
3. Build the parts (each prints where its output goes; the kernel and
   LineageOS builds run detached and log to `$P/logs`):
   ```
   kernel/build-kernel.sh
   mesa/build-mesa.sh
   camera/build-libcamera.sh
   video/build-video.sh
   ai/build-ai.sh
   face/fetch-face.sh
   voice/fetch-voice.sh
   ```
4. `scripts/sync-tree.sh` puts the device tree, the patches and the parts
   into the checkout; `scripts/remote-build.sh lineage_cezanne-cp2a-userdebug`
   builds (`scripts/night-tools/build.sh` does both and waits).
   `RELEASE=1 ADB_KEY=none VARIANT=user scripts/night-tools/build.sh`
   builds a release.
5. `scripts/make-fastboot-package.sh` and `scripts/make-recovery-package.sh`
   make the install packages (fastboot images with `flash-all`, or a zip
   for TWRP). They contain the phone's proprietary firmware: don't
   redistribute them.

The phone needs an unlocked bootloader. Comments in the sources refer to
`NOTES.md` and `HANDOFF.md`, the development notes, which are not part of
this repository.

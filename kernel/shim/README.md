# Boot shim

From cezanne-linux-port `linux/boot/shim` at f6c3dfc (GPL-2.0), plus:

- `linux,initrd-start/end` of lk's `/chosen` are copied into our DTB, so the
  kernel blob (shim + DTB + Image) works with any ramdisk: the Android build
  takes it as a prebuilt kernel. Images whose DTB already has the right
  range (Arch) behave as before.
- `cezanne,lk-bootargs = "androidboot.";` in our `/chosen` appends lk's
  bootargs words with that prefix to ours (serialno, vbmeta state,
  verifiedbootstate, bootreason, boot_devices, ...). Ours come first, so
  Android's init keeps our values where both set one.

- Bring-up fallback: a blob packed with `mkshim.py ... - <ramdisk>` (a
  ramdisk but no MIUI Image; kernel-dev of kernel/buildpc-kernel.sh, with the
  rescue system's ramdisk) counts boots in the bootsel word (0x4d0eff00,
  tag "ARCH"); after 3 boots that never cleared it, the shim boots our kernel
  with that ramdisk instead of lk's (copied to 0x47c80000 before the Image
  moves over it in the blob) and resets the count. Android clears it through
  cezanne-bootsel once adbd runs (device/xiaomi/cezanne init.cezanne.rc).

`test/run.sh` runs the C path on the build host with the phone's boot
memory mapped at the same addresses (see the script for the inputs; needs
lk's FDT, which carries the phone's serial number: never commit it).
Both lk-import cases and the fallback were then booted on the phone
(2026-11-14, NOTES.md).

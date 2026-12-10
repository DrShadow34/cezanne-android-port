LineageOS 24 (Android 17) for the Redmi K30 Ultra (cezanne) - test build
=========================================================================
Version  @VERSION@
Built    @DATE@
Kernel   @KERNEL@ (mainline)

This is an early test build. It contains the phone's proprietary firmware
files and is meant for testers only: please do not pass it on or upload it.

Before you start
----------------
- Redmi K30 Ultra (cezanne) only. The script checks the product name.
- The bootloader must be unlocked.
- The phone must be on MIUI 14 V14.0.5.0.SJNCNXM (China stable). The build
  uses the modem, TEE and other firmware already on the phone and has only
  been run on that version.
- EVERYTHING ON THE PHONE IS ERASED (apps, photos, accounts). Back up first.
- Charge the battery above 50 %.
- A computer with fastboot (Android platform-tools) and a USB cable.

Installing
----------
1. Power the phone off. Hold Volume Down + Power until the fastboot screen.
2. Connect it to the computer.
3. Linux / macOS:  ./flash-all.sh        Windows:  flash-all.bat
   Type YES when asked. It writes boot and super and clears userdata,
   metadata and cache. Nothing else is touched (no firmware partition, no
   vbmeta, no recovery).
4. The phone reboots. The first boot takes a few minutes: the bootloader's
   "unlocked" warning, the Redmi logo, then the LineageOS animation and the
   setup wizard.

By hand, the same thing:
    fastboot flash boot boot.img
    fastboot flash super super.img
    fastboot erase userdata
    fastboot erase metadata
    fastboot erase cache
    fastboot flash userdata zero-userdata.img
    fastboot flash metadata zero-metadata.img
    fastboot flash cache zero-cache.img
    fastboot reboot

Going back to MIUI
------------------
Flash the official MIUI fastboot ROM for cezanne (V14.0.5.0.SJNCNXM) with
its flash_all script ("clean all", not "clean all and lock"). The phone's
recovery is still MIUI's.

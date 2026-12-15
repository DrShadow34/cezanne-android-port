LineageOS 24 (Android 17) for the Redmi K30 Ultra (cezanne) - test build
=========================================================================
Version  @VERSION@
Built    @DATE@
Kernel   @KERNEL@ (mainline)

This is the package for a custom recovery (OrangeFox, TWRP). There is a
second package of the same build for fastboot.

This is an early test build. It contains the phone's proprietary firmware
files and is meant for testers only: please do not pass it on or upload it.

THIS INSTALLER HAS NOT BEEN RUN ON A PHONE YET (it was not tried with
OrangeFox). It checks the device, the partition sizes and the package
before it writes anything, and reads back what it wrote. If it stops with
an error, please send the text it showed; the fastboot package is the way
out in any case.

Before you start
----------------
- Redmi K30 Ultra (cezanne) only. The installer checks the device name.
- The bootloader must be unlocked, OrangeFox (or TWRP) for cezanne
  installed.
- The phone must be on MIUI 14 V14.0.5.0.SJNCNXM (China stable). The build
  uses the modem, TEE and other firmware already on the phone and has only
  been run on that version.
- EVERYTHING ON THE PHONE IS ERASED (apps, photos, accounts), the internal
  storage too. Back up first, to a computer.
- Charge the battery above 50 %.

Installing
----------
1. Start the recovery (power off, then Volume Up + Power).
2. Get this zip onto the phone: "adb push <zip> /sdcard/" from a computer,
   or MTP, or a USB-OTG stick. (It may lie on the internal storage: that
   is only erased in step 4.)
3. Install the zip. Do not add other zips (Magisk, "disable encryption")
   to the same run. It writes boot and super and clears metadata and
   cache; no firmware partition, no vbmeta and not the recovery. It takes
   about ten minutes and ends with "Installed.".
4. Wipe > Format Data > type "yes". This is required: the new system
   cannot read the old data and will not start with it.
5. Reboot > System. If the recovery offers to install its app or to patch
   anything, decline. The first boot takes a few minutes: the bootloader's
   "unlocked" warning, the Redmi logo, then the LineageOS animation and the
   setup wizard.

Going back to MIUI
------------------
Flash the official MIUI fastboot ROM for cezanne (V14.0.5.0.SJNCNXM) with
its flash_all script ("clean all", not "clean all and lock"). That also
brings MIUI's recovery back if the ROM contains it; your custom recovery
is not changed by this package.

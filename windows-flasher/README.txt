Cezanne Flasher @VERSION@ - for Windows 10 and 11
=================================================
One window for the Redmi K30 Ultra (cezanne). It downloads Google's adb and
fastboot (platform-tools) and flashes one of:

  - a custom recovery (TWRP, OrangeFox) that you download yourself,
  - the LineageOS 24 (Android 17) test build: the fastboot package
    (lineage-...-fastboot.zip or the folder it was unpacked to), or the
    recovery package (lineage-...-recovery.zip, through TWRP / OrangeFox),
  - an official MIUI fastboot ROM for cezanne, to go back to MIUI: it can
    download it from Xiaomi (the newest, or any older stable version), or
    use a .tgz / folder you have.

Starting
--------
1. Unpack the whole zip into a folder of its own (right-click > Extract
   All), for example C:\CezanneFlasher. Don't start it from inside the zip.
2. Start CezanneFlasher.exe. Windows may warn "Windows protected your PC"
   (the program is not signed): More info > Run anyway.
   It needs .NET Framework 4.7.2, which is part of Windows 10 (version 1803
   or later) and Windows 11.
3. At the first start the yellow line at the top offers to download
   platform-tools (adb, fastboot, about 8 MB, from dl.google.com) into the
   platform-tools folder beside it. Tools > "Download / update
   platform-tools" fetches the newest again.
   Everything it writes stays in its folder: platform-tools, logs (one log
   file per start), the downloaded driver, recoveries taken out of zips.

The window
----------
Top: the phone, found by itself every few seconds: its name, the mode
(Android with LineageOS or MIUI and the version, recovery, sideload,
fastboot mode) and the bootloader: "Bootloader unlocked" in green or
"Bootloader LOCKED" in red. "Restart phone..." sends it into the system,
the recovery or fastboot mode.
Below it, one colored line says what to do next, with the button that does
it: download platform-tools, install the USB driver, turn on USB debugging
or allow this computer, unlock the bootloader, flash the right MIUI first.
Green: ready.
Middle: one tab per kind of flashing. Bottom: the log of everything the
tools printed, and Stop.
Menus: Tools (platform-tools, USB drivers, the log folder) and Help (USB
debugging, this file).

Before any write the app puts the phone into fastboot mode (from Android
by itself; otherwise power it off and hold Volume Down + Power) and checks
that it is a Redmi K30 Ultra (cezanne) with an unlocked bootloader. If not,
nothing is written. LineageOS builds before 2026-11-26 and MIUI can't be
sent to fastboot mode by command: the phone starts Android again, and the
app then asks you to use the keys and waits.

USB debugging, in short
-----------------------
Only needed while Android runs (fastboot mode and TWRP / OrangeFox work
without it).
1. Developer options: LineageOS: Settings > About phone > tap "Build
   number" 7 times. MIUI: Settings > About phone > tap "MIUI version" 7
   times.
2. USB debugging on: LineageOS: Settings > System > Developer options.
   MIUI: Settings > Additional settings > Developer options.
3. Connect the phone, unlock its screen. It asks "Allow USB debugging?":
   tick "Always allow from this computer", tap Allow.
No prompt: plug in again with the screen unlocked, pick "File transfer" in
the USB notification, or "Ask again" in the app. The app says Windows has
no driver for the phone: "Install driver" (see Drivers).

Before you flash
----------------
- The bootloader must be unlocked (Xiaomi's Mi Unlock tool). Nothing here
  can unlock it.
- Back up: LineageOS and "Clean all" for MIUI erase everything on the phone,
  photos and internal storage included.
- Battery above 50 %. A good cable, in a USB port of the computer itself
  (not a hub).
- Don't unplug the phone or close the app while it writes. Stop asks first:
  a partition stopped half-way leaves the phone unable to start until you
  flash again (fastboot mode still works then).

Recovery (TWRP / OrangeFox)
---------------------------
Pick the recovery's .img, or the zip it came in (the app takes recovery.img
out of it). It is written to the recovery partition; with the box ticked
the phone then starts it at once (if MIUI starts first it may put its own
recovery back). If the bootloader can't start the recovery by command, the
app asks you to hold Volume Up while the phone restarts.
"Also flash vbmeta with verification off": only if your recovery's own
instructions say so; pick the vbmeta.img they name.
There is no official TWRP or OrangeFox for cezanne, only community builds.
Some Chinese packs scramble the image for their own Windows flashing tool
(an .exe in the same zip): the app recognizes those and says so. Such an
image can't be flashed with fastboot; use a plain .img (it starts with an
Android boot header).

LineageOS
---------
The phone must have been on MIUI 14 V14.0.5.0.SJNCNXM (China stable) before:
LineageOS uses the firmware (modem, TEE, ...) that version left on the
phone. If it wasn't, flash that MIUI first (Stock MIUI tab).
- Fastboot package: the app unpacks the zip beside it (several GB), checks
  the images against SHA256SUMS and writes boot and super, then clears
  userdata, metadata and cache, as the package's flash-all script does.
  "Keep user data" skips the clearing: only for an update whose release
  notes say it can keep data.
- Recovery package: needs TWRP or OrangeFox on the phone. The app restarts
  the phone into the recovery; there start ADB sideload (OrangeFox: Menu >
  ADB & Sideload; TWRP: Advanced > ADB Sideload) and swipe. The app sends
  the package (about ten minutes). Afterwards, on the phone: Wipe > Format
  Data > yes (required), then Reboot > System.
The first start takes a few minutes.

Stock MIUI
----------
"Download from Xiaomi" fetches the official MIUI fastboot ROM for cezanne
from Xiaomi's own servers (cdnorg / hugeota / bigota.d.miui.com, tried in
turn): the button gets the newest, MIUI 14 V14.0.5.0.SJNCNXM (5.3 GB, the
one LineageOS needs); "Other versions" lists every stable fastboot ROM for
cezanne, MIUI 12 (Android 10) to MIUI 14 (Android 12). It saves into
C:\miui ("Save to..." picks another folder without spaces). Stop keeps
what has arrived: downloading the same version again continues from there.
The file is checked against Xiaomi's MD5 and then picked as the ROM.
Or pick a fastboot ROM you have (a .tgz named like
cezanne_images_V14.0.5.0.SJNCNXM_..._cn_....tgz; a "recovery ROM" .zip
does not work here), or the folder it was unpacked to. The app unpacks it
beside the archive with Windows' own tar (several minutes, about 2.5 times
its size free), and runs the ROM's own script:
- Clean all (flash_all): erases everything; needed coming from LineageOS.
- Keep data (flash_all_except_storage): only for MIUI over MIUI.
The "and lock" script is never used: relocking the bootloader on a phone
that ran other software can leave it unable to start.
Xiaomi's scripts fail on folder paths with spaces or non-English letters:
the app says so; move the ROM to e.g. C:\miui then.

Drivers
-------
Windows needs a driver for the phone's adb (Android with USB debugging,
recoveries) and for fastboot mode (the bootloader shows up as "Android",
USB ID 18D1:D00D). When Windows sees the phone without one, the colored
line says so: "Install driver" downloads Google's USB driver (from
dl.google.com) and installs it for the phone, after Windows' administrator
prompt. In fastboot mode the app offers the same while it waits for the
phone. The driver stays installed: next time the phone works at once.
Tools > USB drivers... lists the phone-like USB devices and has the same
button, plus Zadig as the fallback: in Zadig, Options > List All Devices,
pick the phone, driver WinUSB, Install Driver.

What it writes, and what never
------------------------------
Recovery tab: recovery (and vbmeta only if ticked). LineageOS tab: boot,
super, userdata, metadata, cache. MIUI tab: what the ROM's own flash script
writes. It never relocks the bootloader and never writes anything without
the fastboot checks above.

Problems
--------
Every run is in the logs folder ("Open log folder"). Send that file with a
description of what you did.

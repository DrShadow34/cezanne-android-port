TESTER BUILD: root and debug logs
=================================
The same LineageOS test build as below, plus two things for testing:

- Root: Magisk (v31.1, from Magisk's own GitHub release) is built into the
  boot image. Its app installs itself a few minutes after the first boot.
  Open it once; it asks for an "additional setup" and a reboot: accept.
  Do NOT flash a Magisk zip on top: it is already inside. Root works for
  apps (Magisk asks once per app); "su" from adb is refused on this build.
- Debug logs: from the very start of every boot the phone records its
  logs. 5 minutes after the boot has finished and the phone has been
  unlocked once, it packs them into the internal storage:
      Download/cezanne-debug-<date>-<time>.tar.gz
  Every boot makes a new file. Phone numbers and IMEI / IMSI / ICCID-like
  numbers are cut in it; it still shows things like the operator and the
  mobile cells the phone saw. It also checks which firmware (modem,
  bootloader...) is on the phone, against MIUI V14.0.5.0.SJNCNXM's.

What we ask (the SIM card problem)
----------------------------------
1. Put the SIM card into the phone (slot 1) before you start.
2. Install this zip from TWRP / OrangeFox as described below, including
   Wipe > Format Data (needed: the first boot's logs are the ones we want,
   from a clean start).
3. Boot and go through the setup (no account needed). Then leave the phone
   on for 10 minutes; the screen may turn off.
4. On the phone, Files > Download: send us the cezanne-debug-....tar.gz
   (Telegram can send it from there).
5. If you then try something (take the SIM out and in, reboot with the SIM
   in), reboot afterwards, wait 10 minutes and send the new file too, with
   a line saying what you did.
If no file shows up after 15 minutes, send a photo of Settings > About
phone and of Settings > Network & internet.


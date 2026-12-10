#!/vendor/bin/sh
# Kernel modules at early-init, in the background: Arch's modules-load.d set
# (modules.load; the rest comes by modalias through ueventd), then the video
# decoder and encoder. Arch loads those two late, after the session is up:
# one boot hung with the decoder probing in parallel with the SCP / sensor
# hub modules. Here they follow the set, before the media stack starts:
# the Codec2 service (vendor-cezanne-media-c2) waits for the property below,
# v4l2_codec2 scans /dev/video* once per process.
/vendor/bin/modprobe --all=/vendor/lib/modules/modules.load --dirname=/vendor/lib/modules
/vendor/bin/modprobe -a -d /vendor/lib/modules cezanne-vdec cezanne-venc
setprop vendor.cezanne.modules.ready 1

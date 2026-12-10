#!/vendor/bin/sh
# The Microtrust TEE (fingerprint TA): its driver, then teei_daemon, which
# boots the TEE (once per power-on: no restart) and serves its files and
# RPMB. The TEE's persist files (Goodix factory calibration) are a copy out
# of init's read-only mount of the persist partition (init.cezanne.rc).
T=/data/vendor/cezanne-tee
/vendor/bin/modprobe -d /vendor/lib/modules cezanne_teei || exit 1
if [ ! -d $T/persist ]; then
    P=/mnt/vendor/fw/persist
    if [ -d $P/lost+found ]; then
        rm -rf $T/persist.new
        mkdir -p $T/persist.new && cp -r --preserve=mode,timestamps $P/. $T/persist.new/ && mv $T/persist.new $T/persist
    fi
fi
# root's, whatever persist's files were: teei_daemon and cezanne-popupd (the
# hall calibration) read them as root without DAC override
chown -R root:root $T/persist 2>/dev/null
chmod -R u+rwX,go+rX $T/persist 2>/dev/null
exec /vendor/bin/teei_daemon

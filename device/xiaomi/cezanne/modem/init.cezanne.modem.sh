#!/vendor/bin/sh
# Modem preparation, as the Arch port's cezanne-modem.service +
# cezanne-modem-nvram-import: load cezanne_ccci (it probes only when lk
# loaded md1img this boot, i.e. not in recovery) and, once, copy the MD's
# NVRAM (IMEI, calibration, settings) from the stock partitions into
# /data/vendor/modem/root. The partitions are only read: each is copied to
# a file first, so a journal is replayed on the copy, never on the device.
R=/data/vendor/modem/root
SYS=/sys/devices/platform/cezanne-ccci
/vendor/bin/modprobe -d /vendor/lib/modules cezanne_ccci ||
    log -t cezanne-modem "modprobe cezanne_ccci failed"
# No MD image in a full Android boot: lk started the phone for power-off
# charging (a charger plugged into the phone while it was off; boot mode 8,
# no md1img loaded) and the kernel did not turn that into charger mode
# (kernel/patches 9013 does, from androidboot.bootreason=usb: then this
# script does not run at all). Android would stay up without a modem: as
# the Arch port's cezanne-kpoc, one reboot, which lk starts as a normal
# boot. The marker stops a loop (cleared by the next boot with the modem).
K=/data/vendor/modem/kpoc-rebooted
if [ ! -e $SYS/state ]; then
    if [ -e $K ]; then
        log -t cezanne-modem "no MD image from lk again after a reboot: staying up without the modem"
    else
        : > $K
        # what lk passed this time, for a charger mode of our own later
        cat /proc/cmdline > /data/vendor/modem/kpoc-cmdline
        sync
        log -t cezanne-modem "no MD image from lk (power-off charging boot): rebooting into a normal boot"
        /system/bin/reboot
    fi
    exit 0
fi
rm -f $K

# root's, whatever the partitions' files were: the daemon (root, without DAC
# override) serves them all
[ -d $R ] && chown -R root:root $R
if [ ! -d $R/mnt/vendor/nvdata/md ]; then
    # out of init's read-only mounts of the partitions (init.cezanne.rc; only
    # init may mount)
    N=$R.new
    F=/mnt/vendor/fw
    rm -rf $N
    mkdir -p $N/mnt/vendor
    ok=1
    for p in nvdata:nvdata nvcfg:nvcfg protect1:protect_f protect2:protect_s; do
        part=${p%%:*}
        dir=${p##*:}
        if [ -d $F/$part/lost+found ]; then
            mkdir -p $N/mnt/vendor/$dir
            cp -r --preserve=mode,timestamps $F/$part/. $N/mnt/vendor/$dir/ || ok=0
        else
            ok=0
        fi
    done
    rm -rf $N/mnt/vendor/*/lost+found
    chown -R root:root $N
    chmod -R u+rwX $N
    if [ $ok = 1 ] && [ -d $N/mnt/vendor/nvdata/md ]; then
        mv $N $R
        log -t cezanne-modem "NVRAM copied to $R"
    else
        rm -rf $N
        log -t cezanne-modem "NVRAM copy failed"
        exit 1
    fi
fi
# drives without content on this phone (W: modem DSP files, R: vendor md
# configuration) and the MD's own data directories
mkdir -p $R/fw/modem $R/fw/md $R/data/vendor/mdlpm \
    $R/data/vendor_de/md/cacerts/tls $R/data/vendor_de/md/cacerts/ikev2
chmod 700 $R
setprop vendor.cezanne.modem.prepared 1

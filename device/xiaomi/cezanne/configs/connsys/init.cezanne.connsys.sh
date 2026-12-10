#!/vendor/bin/sh
# Preparation of MediaTek's CONNSYS (Wi-Fi + Bluetooth), as the Arch port's
# cezanne-wifi-up + cezanne-bt-up: load the modules, hand the Wi-Fi NVRAM
# (calibration, MAC) from nvdata to the driver as "WR-BUF:NVRAM" + data
# (also registers its power callbacks), report screen on (starts the RF
# pre-calibration, which waits for both BT and Wi-Fi to be registered), give
# hci0 its address from nvdata. Switching Wi-Fi on and off is the Wi-Fi HAL's
# job ("1" / "0" to /dev/wmtWifi), Bluetooth the Bluetooth HAL's (HCI user
# channel on hci0).
M=/vendor/lib/modules
# GNSS (gps_drv_dl_v010) needs conninfra too: its DSP links for the GNSS HAL
for m in conninfra wmt_chrdev_wifi_connac2 wlan_drv_gen4m_6885 bt_drv_6885 gps_drv_dl_v010; do
    /vendor/bin/modprobe -d $M $m || log -t cezanne-connsys "modprobe $m failed"
done
i=0
while [ ! -c /dev/wmtWifi ] && [ $i -lt 50 ]; do sleep 0.1; i=$((i + 1)); done

# nvdata is a firmware partition: init mounts it read-only without journal
# replay (init.cezanne.rc; only init may mount)
D=/mnt/vendor/fw/nvdata
T=/dev/cezanne-wifi-nvram
if [ -f $D/APCFG/APRDEB/WIFI ]; then
    { printf 'WR-BUF:NVRAM'; cat $D/APCFG/APRDEB/WIFI; } > $T
    # first 6 bytes, most significant first: 34:1c:f0:...
    BTADDR=$(od -An -tx1 -N6 $D/APCFG/APRDEB/BT_Addr | tr -s ' ' |
        sed 's/^ //; s/ $//; s/ /:/g')
    dd if=$T of=/dev/wmtWifi bs=8192 count=1 2>/dev/null ||
        log -t cezanne-connsys "NVRAM write failed"
    rm -f $T
else
    log -t cezanne-connsys "no nvdata: no Wi-Fi calibration, no BT address"
fi

echo 1 > /sys/module/conninfra/parameters/screen_on
setprop vendor.cezanne.wifi.prepared 1

# hci0 stays unconfigured (invisible to the HAL) until it has an address
if [ -n "$BTADDR" ]; then
    /vendor/bin/cezanne-btaddr 0 "$BTADDR" 2>&1 | log -t cezanne-connsys
fi

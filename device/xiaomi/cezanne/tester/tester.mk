# Tester builds (TESTER=1 scripts/sync-tree.sh: device/xiaomi/cezanne-local/
# tester and Magisk's app there; scripts/make-tester-package.sh patches the
# boot image with Magisk). Userdebug with RELEASE=1: the collector's domain
# is permissive (system_ext sepolicy), adb stays authorised and off by
# default. The collector packs its logs into Download after the first boot
# (cezanne-debug.sh); Magisk's app is installed by it once.
PRODUCT_COPY_FILES += \
    device/xiaomi/cezanne/tester/cezanne-debug.sh:$(TARGET_COPY_OUT_SYSTEM_EXT)/bin/cezanne-debug.sh \
    device/xiaomi/cezanne/tester/cezanne-debug.rc:$(TARGET_COPY_OUT_SYSTEM_EXT)/etc/init/cezanne-debug.rc \
    device/xiaomi/cezanne/tester/firmware-V14.0.5.0.txt:$(TARGET_COPY_OUT_SYSTEM_EXT)/etc/cezanne-debug/firmware-V14.0.5.0.txt \
    device/xiaomi/cezanne-local/Magisk.bin:$(TARGET_COPY_OUT_SYSTEM_EXT)/etc/cezanne-debug/Magisk.bin

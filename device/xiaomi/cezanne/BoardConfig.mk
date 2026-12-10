#
# Redmi K30 Ultra (cezanne, MT6885): mainline kernel, own vendor
#

DEVICE_PATH := device/xiaomi/cezanne
# kernel blob, stock dtb section and modules (android17-cezanne
# scripts/sync-tree.sh copies kernel/buildpc-kernel.sh's output here)
KERNEL_PATH := device/xiaomi/cezanne-kernel

# Architecture: 4x Cortex-A77 + 4x Cortex-A55, arm64 userspace only
TARGET_ARCH := arm64
TARGET_ARCH_VARIANT := armv8-2a-dotprod
TARGET_CPU_ABI := arm64-v8a
TARGET_CPU_VARIANT := cortex-a76
TARGET_CPU_VARIANT_RUNTIME := cortex-a76

TARGET_BOARD_PLATFORM := mt6885
TARGET_BOOTLOADER_BOARD_NAME := cezanne
TARGET_NO_BOOTLOADER := true

# Kernel: lk loads boot image header v2 and enters the "kernel" (shim + our
# DTB + Image, gzip); lk always passes its own FDT, the shim replaces it with
# ours and takes the initrd range and androidboot.* from lk's. The dtb
# section must be the stock one. The command line here only reaches lk
# (bootopt gives the kernel bitness); ours is in the DTB.
TARGET_PREBUILT_KERNEL := $(KERNEL_PATH)/kernel
TARGET_FORCE_PREBUILT_KERNEL := true
BOARD_BOOT_HEADER_VERSION := 2
BOARD_KERNEL_PAGESIZE := 2048
BOARD_KERNEL_BASE := 0x00000000
BOARD_KERNEL_CMDLINE := bootopt=64S3,32N2,64N2 buildvariant=user
BOARD_MKBOOTIMG_ARGS += --header_version $(BOARD_BOOT_HEADER_VERSION)
BOARD_MKBOOTIMG_ARGS += --kernel_offset 0x40080000 --ramdisk_offset 0x47c80000
BOARD_MKBOOTIMG_ARGS += --tags_offset 0x4bc80000 --dtb_offset 0x4bc80000
BOARD_INCLUDE_DTB_IN_BOOTIMG := true
BOARD_PREBUILT_DTBIMAGE_DIR := $(KERNEL_PATH)/dtb

# Modules: everything the kernel package installs (in-tree =m and the
# out-of-tree drivers). ueventd loads by modalias like udev on Arch;
# modules.load is Arch's modules-load.d list; modules.blocklist keeps the
# ones that services load (codecs, GPS) away from modalias loading
# Not the mainline SCP driver (mtk_scp, its rpmsg) nor its users (mtk-vcodec,
# mtk-mdp3): scp-cezanne runs this SCP firmware, video goes through
# cezanne-vdec / venc, and mtk_scp_ipi's scp_ipi_send clashes with
# scp-cezanne's: depmod made nanohub depend on both, mtk_scp_ipi cannot load
# next to scp-cezanne, and the sensor hub never came up
CEZANNE_UNUSED_MODULES := mtk_rpmsg mtk_scp mtk_scp_ipi mtk-mdp3 mtk-vcodec-common \
    mtk-vcodec-dbgfs mtk-vcodec-dec mtk-vcodec-dec-hw mtk-vcodec-enc
BOARD_VENDOR_KERNEL_MODULES := $(filter-out $(patsubst %,$(KERNEL_PATH)/modules/%.ko,$(CEZANNE_UNUSED_MODULES)), \
    $(wildcard $(KERNEL_PATH)/modules/*.ko))
BOARD_VENDOR_KERNEL_MODULES_LOAD := $(strip $(shell grep -v '^\#' $(DEVICE_PATH)/modules.load))
BOARD_VENDOR_KERNEL_MODULES_BLOCKLIST_FILE := $(DEVICE_PATH)/modules.blocklist

# A-only: one boot, one recovery, no slots (Android 17 defaults to A/B)
AB_OTA_UPDATER := false

# Partitions (GPT of the phone; super was Arch's swap)
BOARD_FLASH_BLOCK_SIZE := 262144
BOARD_BOOTIMAGE_PARTITION_SIZE := 67108864
BOARD_RECOVERYIMAGE_PARTITION_SIZE := 134217728
BOARD_CACHEIMAGE_PARTITION_SIZE := 452984832
BOARD_CACHEIMAGE_FILE_SYSTEM_TYPE := ext4
BOARD_USERDATAIMAGE_PARTITION_SIZE := 115736526848
BOARD_USERDATAIMAGE_FILE_SYSTEM_TYPE := f2fs
BOARD_USES_METADATA_PARTITION := true

BOARD_SUPER_PARTITION_SIZE := 9126805504
BOARD_SUPER_PARTITION_GROUPS := cezanne_dynamic_partitions
# super minus 4 MiB for the metadata
BOARD_CEZANNE_DYNAMIC_PARTITIONS_SIZE := 9122611200
BOARD_CEZANNE_DYNAMIC_PARTITIONS_PARTITION_LIST := system system_ext product vendor odm
BOARD_BUILD_SUPER_IMAGE_BY_DEFAULT := true

BOARD_SYSTEMIMAGE_FILE_SYSTEM_TYPE := erofs
BOARD_SYSTEM_EXTIMAGE_FILE_SYSTEM_TYPE := erofs
BOARD_PRODUCTIMAGE_FILE_SYSTEM_TYPE := erofs
BOARD_VENDORIMAGE_FILE_SYSTEM_TYPE := erofs
BOARD_ODMIMAGE_FILE_SYSTEM_TYPE := erofs
TARGET_COPY_OUT_SYSTEM_EXT := system_ext
TARGET_COPY_OUT_PRODUCT := product
TARGET_COPY_OUT_VENDOR := vendor
TARGET_COPY_OUT_ODM := odm

TARGET_USERIMAGES_USE_F2FS := true
TARGET_USERIMAGES_USE_EXT4 := true

# AVB: lk verifies boot and recovery on every boot (unlocked: orange state),
# so both carry footers; verification off in vbmeta until we sign with our
# own keys (PLAN phase 4)
BOARD_AVB_ENABLE := true
BOARD_AVB_MAKE_VBMETA_IMAGE_ARGS += --flags 3
BOARD_AVB_RECOVERY_KEY_PATH := external/avb/test/data/testkey_rsa4096.pem
BOARD_AVB_RECOVERY_ALGORITHM := SHA256_RSA4096
BOARD_AVB_RECOVERY_ROLLBACK_INDEX := 1
BOARD_AVB_RECOVERY_ROLLBACK_INDEX_LOCATION := 1

# Recovery (Lineage recovery; the recovery partition still holds the
# rescue system during bring-up, PLAN phase 1)
TARGET_RECOVERY_FSTAB := $(DEVICE_PATH)/configs/fstab.cezanne
TARGET_RECOVERY_PIXEL_FORMAT := RGBX_8888

# Display 1080x2400
TARGET_SCREEN_DENSITY := 440

# Wi-Fi: MediaTek CONNSYS gen4m on plain nl80211. No vendor HAL extensions:
# Goldfish's generic nl80211 legacy HAL (BOARD_WLAN_DEVICE emulator; the
# fallback one cannot start the chip). Wi-Fi on / off = "1" / "0" to
# /dev/wmtWifi (the driver's power control).
BOARD_WLAN_DEVICE := emulator
WPA_SUPPLICANT_VERSION := VER_0_8_X
BOARD_WPA_SUPPLICANT_DRIVER := NL80211
BOARD_HOSTAPD_DRIVER := NL80211
# "DRIVER" commands to gen4m (suspend mode, RX filters, country code):
# wifi/driver_cmd
BOARD_WPA_SUPPLICANT_PRIVATE_LIB := lib_driver_cmd_cezanne
BOARD_HOSTAPD_PRIVATE_LIB := lib_driver_cmd_cezanne
$(call soong_config_set,wpa_supplicant_8,board_wpa_supplicant_private_lib,lib_driver_cmd_cezanne)
$(call soong_config_set,wpa_supplicant_8,board_hostapd_private_lib,lib_driver_cmd_cezanne)
# the call uplink's filter library (voice/) into the audio HAL's APEX
$(call soong_config_set,audio_primary,speech_filter,cezanne)
WIFI_DRIVER_STATE_CTRL_PARAM := "/dev/wmtWifi"
WIFI_DRIVER_STATE_ON := "1"
WIFI_DRIVER_STATE_OFF := "0"
WIFI_HAL_INTERFACE_COMBINATIONS := {{{STA}, 1}, {{AP, P2P}, 1}}

# Bluetooth: kernel driver bt_drv_6885 (BlueZ mode, hci0) + AOSP's default
# AIDL HAL on an HCI user channel
BOARD_HAVE_BLUETOOTH := true

# VINTF
DEVICE_MANIFEST_FILE := $(DEVICE_PATH)/configs/vintf/manifest.xml
DEVICE_FRAMEWORK_COMPATIBILITY_MATRIX_FILE += $(DEVICE_PATH)/configs/vintf/framework_compatibility_matrix.xml
# the APU runtime (device/xiaomi/cezanne-ai: CPython + numpy, NDK-built) is
# installed with PRODUCT_COPY_FILES, ELF files included
BUILD_BROKEN_ELF_PREBUILT_PRODUCT_COPY_FILES := true

# SELinux: enforcing from boot since 2026-11-17 (to go back: the word
# androidboot.selinux=permissive in kernel/android-bootargs + build-kernel.sh)
BOARD_VENDOR_SEPOLICY_DIRS += $(DEVICE_PATH)/sepolicy/vendor
SYSTEM_EXT_PRIVATE_SEPOLICY_DIRS += $(DEVICE_PATH)/sepolicy/system_ext/private
SYSTEM_EXT_PUBLIC_SEPOLICY_DIRS += $(DEVICE_PATH)/sepolicy/system_ext/public

# LiveDisplay: sunlight enhancement = the panel's sunlight HBM (j10 sysfs hbm
# 1, smooth; 2 is the fingerprint spot's), switched by Lineage's outdoor mode
# Charging control: a charge limit through the gauge's thresholds (the gauge
# inhibits the charger above the end threshold and lets it go below the
# start one); no separate on / off switch, bypass or deadline
$(call soong_config_set,lineage_health,charging_control_limit_start_path,/sys/class/power_supply/battery/charge_control_start_threshold)
$(call soong_config_set,lineage_health,charging_control_limit_stop_path,/sys/class/power_supply/battery/charge_control_end_threshold)
$(call soong_config_set_bool,lineage_health,charging_control_supports_limit,true)
$(call soong_config_set_bool,lineage_health,charging_control_supports_toggle,false)
$(call soong_config_set_bool,lineage_health,charging_control_supports_bypass,false)
$(call soong_config_set_bool,lineage_health,charging_control_supports_deadline,false)

# Fingerprint: SurfaceFlinger marks SystemUI's dim layer for drm_hwcomposer
# (udfps/), which switches the panel's FOD brightness with its frames
$(call soong_config_set,surfaceflinger,udfps_lib,//device/xiaomi/cezanne/udfps:libudfps_extension.cezanne)

$(call soong_config_set_bool,livedisplay_sysfs,enable_se,true)
$(call soong_config_set,livedisplay_sysfs,se_path,/sys/devices/platform/soc/1400e000.dsi/1400e000.dsi.0/hbm)

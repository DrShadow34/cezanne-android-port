#
# Redmi K30 Ultra (cezanne): mainline kernel, own vendor
#

DEVICE_PATH := device/xiaomi/cezanne

# The phone shipped with Android 10, but this vendor is new and built for
# Android 17: with 29, libprocessgroup loads cgroups_29.json / task profiles
# for Android's 4.14 kernels (schedtune: init's cgroup setup fails) and
# base_vendor.mk adds legacy HIDL services
PRODUCT_SHIPPING_API_LEVEL := 37

# Mainline 7.3 has no kernel matrix in Android's compatibility matrices
# (they stop at 6.18): the build cannot check the kernel against them. Our
# config is checked against the newest Android base list instead
# (kernel/check-config.py of android17-cezanne).
PRODUCT_OTA_ENFORCE_VINTF_KERNEL_REQUIREMENTS := false

# Dalvik heap for 8 GB phones (6144 is the largest profile AOSP ships);
# without one ART caps every process, system_server included, at 16 MB
$(call inherit-product, frameworks/native/build/phone-xhdpi-6144-dalvik-heap.mk)

PRODUCT_USE_DYNAMIC_PARTITIONS := true
PRODUCT_BUILD_SUPER_PARTITION := true
PRODUCT_CHARACTERISTICS := nosdcard
PRODUCT_AAPT_CONFIG := normal
PRODUCT_AAPT_PREF_CONFIG := xxhdpi
TARGET_SCREEN_HEIGHT := 2400
TARGET_SCREEN_WIDTH := 1080

# Boot: fstab (first stage mount reads it from the ramdisk), init, ueventd
PRODUCT_COPY_FILES += \
    $(DEVICE_PATH)/configs/fstab.cezanne:$(TARGET_COPY_OUT_RAMDISK)/fstab.cezanne \
    $(DEVICE_PATH)/configs/fstab.cezanne:$(TARGET_COPY_OUT_VENDOR)/etc/fstab.cezanne \
    $(DEVICE_PATH)/configs/init/init.cezanne.rc:$(TARGET_COPY_OUT_VENDOR)/etc/init/hw/init.cezanne.rc \
    $(DEVICE_PATH)/configs/init/init.cezanne.usb.rc:$(TARGET_COPY_OUT_VENDOR)/etc/init/hw/init.cezanne.usb.rc \
    $(DEVICE_PATH)/configs/init/ueventd.cezanne.rc:$(TARGET_COPY_OUT_VENDOR)/etc/ueventd.rc

# Vendor firmware (CONNSYS Wi-Fi / BT / FM, CS35L41 tunings, SCP, GNSS DSP,
# modem OTA configs): extracted from the stock partitions, kept out of the
# repository (scripts/sync-tree.sh generates firmware.mk); the kernel loads
# them from /vendor/firmware (firmware_class.path)
-include device/xiaomi/cezanne-firmware/firmware.mk

# Graphics: drm_hwcomposer on mediatek-drm (card0), minigbm (mediatek-drm
# dumb buffers; its gralloc0 module gives Mesa the buffer metadata), Mesa
# panfrost (GLES 3.1) / PanVK for the G77 (device/xiaomi/cezanne-mesa, mesa/
# of android17-cezanne). ANGLE on SwiftShader stays as the software
# fallback: `setprop persist.graphics.egl angle` + reboot.
PRODUCT_PACKAGES += \
    android.hardware.composer.hwc3-service.drm \
    android.hardware.graphics.allocator-service.minigbm \
    mapper.minigbm \
    gralloc.minigbm \
    libEGL_angle \
    libGLESv1_CM_angle \
    libGLESv2_angle \
    vulkan.pastel \
    libEGL_mesa \
    libGLESv1_CM_mesa \
    libGLESv2_mesa \
    vulkan.panfrost
PRODUCT_VENDOR_PROPERTIES += \
    ro.hardware.egl=mesa \
    ro.hardware.vulkan=panfrost \
    ro.hardware.gralloc=minigbm \
    ro.opengles.version=196609 \
    vendor.hwc.drm.device=/dev/dri/card0 \
    ro.sf.lcd_density=440
# No ro.vendor.hwc.drm.present_fence_not_reliable (bring-up had it): with
# it SurfaceFlinger ignores present fences and keeps hardware vsync, the
# panel TE interrupt and the display path on while the screen is on, even
# on a still screen (NOTES "Awake idle").
# Overlay planes (OVL0's four, each split over the two pipes). They were off
# from 2026-11-14 (vendor.hwc.backend_override=client: black flashes when
# the plane setup changed between frames) until 2026-11-21: with the frames
# going out as one GCE packet since, the user found no glitch. A layer the
# OVL cannot take scaled (the zoomed wallpaper) goes to the GPU alone;
# without this the test commit fails (-ERANGE) and every layer does.
PRODUCT_VENDOR_PROPERTIES += vendor.hwc.drm.scale_with_gpu=1
# brightness: DBV = backlight * 2047 (the panel is about linear in light;
# patch to drm_hwcomposer), range DBV 12 .. 2047 (the bottom must not be 0)
PRODUCT_VENDOR_PROPERTIES += ro.vendor.hwc.drm.backlight_linear=true
# AOD: DOZE / DOZE_SUSPEND as the panel's own doze (it keeps its frame
# memory lit through suspend), dim or bright by the doze brightness (patch
# to drm_hwcomposer; SystemUI's doze brightness sensor from the sensors HAL)
PRODUCT_VENDOR_PROPERTIES += \
    ro.vendor.hwc.drm.doze_path=/sys/bus/mipi-dsi/devices/1400e000.dsi.0/doze \
    ro.vendor.hwc.drm.doze_bright_above=0.05
# Fingerprint: the panel's FOD brightness for the frames with SystemUI's dim
# layer (patch to drm_hwcomposer; hbm_sync: with the frame, kernel patch)
PRODUCT_VENDOR_PROPERTIES += \
    ro.vendor.hwc.drm.fod_hbm_path=/sys/bus/mipi-dsi/devices/1400e000.dsi.0/hbm
# HDR (patch to drm_hwcomposer): the panel's HDR types reported with its
# high brightness peak, and that mode (j10 sysfs hbm 1, ~800 nits) as the top
# of the brightness range: display brightness 0 .. 0.8 = DBV 0 .. 2047
# (500 nits), above 0.9 the panel's HBM. display_port_0.xml has the nits and
# when Android goes there (HDR layers). Not vendor.hwc.drm.
# enable_color_pipeline: it wants per-plane COLOR_PIPELINE from the kernel.
PRODUCT_VENDOR_PROPERTIES += \
    ro.vendor.hwc.drm.hdr_caps_max_nits=1200 \
    ro.vendor.hwc.drm.hbm_path=/sys/bus/mipi-dsi/devices/1400e000.dsi.0/hbm \
    ro.vendor.hwc.drm.hbm_from=0.8
PRODUCT_COPY_FILES += \
    $(DEVICE_PATH)/configs/display/display_port_0.xml:$(TARGET_COPY_OUT_VENDOR)/etc/displayconfig/display_port_0.xml

# Audio, bring-up: AOSP's example AIDL audio + effects HALs as Cuttlefish
# runs them (audioserver waits for the effects HAL, AudioService for
# audioserver: without configs system_server's watchdog kills it)
# own speaker volume curves, under their own name (AOSP's file is a Soong
# module); audio_policy_configuration.xml includes them
PRODUCT_COPY_FILES += \
    $(DEVICE_PATH)/configs/audio/audio_policy_volumes_cezanne.xml:$(TARGET_COPY_OUT_VENDOR)/etc/audio_policy_volumes_cezanne.xml
$(call inherit-product, hardware/interfaces/audio/aidl/default/audio_effects.mk)
$(call inherit-product, frameworks/av/services/audiopolicy/audio_policy_config_vendor_1.mk)
PRODUCT_COPY_FILES += \
    $(DEVICE_PATH)/configs/audio/audio_policy_configuration.xml:$(TARGET_COPY_OUT_VENDOR)/etc/audio_policy_configuration.xml \
    $(DEVICE_PATH)/configs/audio/primary_audio_policy_configuration.xml:$(TARGET_COPY_OUT_VENDOR)/etc/primary_audio_policy_configuration.xml \
    $(DEVICE_PATH)/configs/audio/bluetooth_audio_policy_configuration.xml:$(TARGET_COPY_OUT_VENDOR)/etc/bluetooth_audio_policy_configuration.xml \
    frameworks/native/data/etc/android.hardware.usb.host.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.usb.host.xml \
    frameworks/native/data/etc/android.hardware.usb.accessory.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.usb.accessory.xml
# (usb_audio_policy_configuration.xml is installed by a Soong module already)
PRODUCT_PACKAGES += android.hardware.audio.parameter_parser.example_service

# The example HAL's primary module plays / records through tinyalsa on the
# card (device addresses CARD_0_DEV_n); amps, calibration and routing:
# init.cezanne.audio.sh (old tinymix: the vendor_available one)
PRODUCT_PACKAGES += tinymix.vendor
PRODUCT_VENDOR_PROPERTIES += \
    ro.vendor.audio.primary.card=0 \
    ro.vendor.audio.primary.out_device=0 \
    ro.vendor.audio.primary.in_device=10 \
    ro.vendor.audio.primary.hw_paced=true \
    ro.vendor.audio.primary.mixer_paths=/vendor/etc/mixer_paths_cezanne.xml \
    ro.vendor.audio.primary.speech_dev=/dev/ccci_aud \
    ro.vendor.audio.primary.speech_pcm=22 \
    ro.vendor.audio.primary.speech_filter=libcezanne_speechfilter.so \
    ro.vendor.audio.primary.speech_filter_capture=10 \
    ro.vendor.audio.primary.speech_filter_playback=2 \
    ro.vendor.audio.primary.speech_filter_reference=18 \
    ro.vendor.audio.primary.speech_filter_reference_channels=1
# Calls: the uplink of the phone's own microphones through an echo canceller
# (WebRTC AEC3) and RNNoise in the HAL (voice/ in android17-cezanne,
# hardware/interfaces 0011; the modem's own enhancement has no parameters
# here). Mixer paths voice-filter-*: Capture_1 (PCM 10) from the microphones,
# Capture_Mono_1 (PCM 18) from the modem's downlink as the canceller's
# reference, Playback_2 (PCM 2) to the modem.
# persist.vendor.audio.speech_filter=false: the microphones straight to the
# modem again, from the next call on.
# The library goes into the audio HAL's APEX (hardware/interfaces 0012,
# BoardConfig.mk's soong config).
# ALSA buffer = 2 x the HAL buffer (4 periods of 2048 frames): with the default
# (= the HAL buffer) the pipe's reader thread, which reads a whole HAL buffer at
# once, waited for a full ALSA buffer and overran it (a recording of 5.05 s held
# 4.35 s: choppy)
PRODUCT_VENDOR_PROPERTIES += \
    ro.hardware.audio.tinyalsa.period_count=4 \
    ro.hardware.audio.tinyalsa.period_size_multiplier=2
PRODUCT_COPY_FILES += \
    $(DEVICE_PATH)/configs/audio/init.cezanne.audio.sh:$(TARGET_COPY_OUT_VENDOR)/bin/init.cezanne.audio.sh \
    $(DEVICE_PATH)/configs/audio/mixer_paths.xml:$(TARGET_COPY_OUT_VENDOR)/etc/mixer_paths_cezanne.xml

# GPU features apps see: GLES 3.1 (ro.opengles.version above), Vulkan 1.3
# level 0 + compute (PanVK reports 1.4; conservative until dEQP on Android)
PRODUCT_COPY_FILES += \
    frameworks/native/data/etc/android.hardware.vulkan.level-0.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.vulkan.level.xml \
    frameworks/native/data/etc/android.hardware.vulkan.version-1_3.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.vulkan.version.xml \
    frameworks/native/data/etc/android.hardware.vulkan.compute-0.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.vulkan.compute.xml

# Power HAL: Pixel's libperfmgr (generic, config-driven). Touch / launch
# boosts lift top-app + foreground uclamp.min over the A55s' capacity (344 of
# 1024) and ADPF boosts HWUI's threads per frame: without it EAS keeps the UI
# and RenderThread on the A55s at 500 MHz (shade at ~20 ms per frame instead
# of 7 at 120 Hz)
PRODUCT_SOONG_NAMESPACES += \
    hardware/google/interfaces \
    hardware/google/pixel \
    hardware/google/pixel/power-libperfmgr \
    hardware/google/pixel/thermal \
    hardware/google/pixel/pixelstats
PRODUCT_COPY_FILES += \
    $(DEVICE_PATH)/configs/power/powerhint.json:$(TARGET_COPY_OUT_VENDOR)/etc/powerhint.json

# Wi-Fi: AIDL Wi-Fi HAL + wpa_supplicant on nl80211 (gen4m driver, see
# BoardConfig.mk), boot-time preparation script, regulatory database for
# cfg80211 (loaded from /vendor/firmware).
PRODUCT_PACKAGES += \
    android.hardware.wifi-service \
    wpa_supplicant \
    hostapd \
    libwpa_client
PRODUCT_COPY_FILES += \
    $(DEVICE_PATH)/configs/connsys/init.cezanne.connsys.sh:$(TARGET_COPY_OUT_VENDOR)/bin/init.cezanne.connsys.sh \
    $(DEVICE_PATH)/configs/init/init.cezanne.modules.sh:$(TARGET_COPY_OUT_VENDOR)/bin/init.cezanne.modules.sh \
    $(DEVICE_PATH)/configs/init/cezanne-bcb.sh:$(TARGET_COPY_OUT_VENDOR)/bin/cezanne-bcb.sh \
    $(DEVICE_PATH)/configs/wifi/wpa_supplicant.rc:$(TARGET_COPY_OUT_VENDOR)/etc/init/wpa_supplicant.rc \
    external/wpa_supplicant_8/wpa_supplicant/wpa_supplicant_template.conf:$(TARGET_COPY_OUT_VENDOR)/etc/wifi/wpa_supplicant.conf \
    $(DEVICE_PATH)/configs/wifi/wpa_supplicant_overlay.conf:$(TARGET_COPY_OUT_VENDOR)/etc/wifi/wpa_supplicant_overlay.conf \
    $(DEVICE_PATH)/configs/wifi/p2p_supplicant_overlay.conf:$(TARGET_COPY_OUT_VENDOR)/etc/wifi/p2p_supplicant_overlay.conf \
    frameworks/native/data/etc/android.hardware.wifi.direct.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.wifi.direct.xml \
    external/wireless-regdb/regulatory.db:$(TARGET_COPY_OUT_VENDOR)/firmware/regulatory.db \
    external/wireless-regdb/regulatory.db.p7s:$(TARGET_COPY_OUT_VENDOR)/firmware/regulatory.db.p7s \
    frameworks/native/data/etc/android.hardware.wifi.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.wifi.xml
PRODUCT_VENDOR_PROPERTIES += wifi.interface=wlan0
# Hotspot: the driver makes ap0 when "AP" is written to /dev/wmtWifi (patch
# to the Wi-Fi HAL, hardware/interfaces 0009)
# Wi-Fi Direct on the driver's own p2p0 (there unless the hotspot is on)
PRODUCT_VENDOR_PROPERTIES += wifi.direct.interface=p2p0
PRODUCT_VENDOR_PROPERTIES += \
    ro.vendor.wifi.sap.interface=ap0 \
    ro.vendor.wifi.ap_mode_ctrl=/dev/wmtWifi

# Charging policy (Arch's mt6360-chg-setup + cezanne-tcpc-guard) and fast
# charging (cezanne-dcharge: PPS / QC 3 charge pump, QC 9 V)
PRODUCT_PACKAGES += cezanne-dcharge
PRODUCT_COPY_FILES += \
    $(DEVICE_PATH)/configs/charger/init.cezanne.charger.sh:$(TARGET_COPY_OUT_VENDOR)/bin/init.cezanne.charger.sh
PRODUCT_COPY_FILES += \
    $(DEVICE_PATH)/configs/boot/init.cezanne.cpufreq.sh:$(TARGET_COPY_OUT_VENDOR)/bin/init.cezanne.cpufreq.sh
PRODUCT_COPY_FILES += \
    $(DEVICE_PATH)/configs/boot/init.cezanne.idle.sh:$(TARGET_COPY_OUT_VENDOR)/bin/init.cezanne.idle.sh

# Vibrator (AW8697, input force feedback) and notification LED (AW2015
# rgb:status): own HALs in vibrator/ and light/; the motor is calibrated on
# the first boot (init.cezanne.haptics.sh). Overlays: LED settings.
PRODUCT_PACKAGES += \
    android.hardware.vibrator-service.cezanne \
    android.hardware.light-service.cezanne

# LiveDisplay: outdoor mode -> the panel's sunlight HBM (Lineage's sysfs HAL,
# path in BoardConfig.mk; threshold in the lineage-sdk overlay)
PRODUCT_PACKAGES += vendor.lineage.livedisplay-service.sysfs
PRODUCT_COPY_FILES += \
    $(DEVICE_PATH)/configs/haptics/init.cezanne.haptics.sh:$(TARGET_COPY_OUT_VENDOR)/bin/init.cezanne.haptics.sh
DEVICE_PACKAGE_OVERLAYS += $(DEVICE_PATH)/overlay

# Bluetooth: AOSP's default AIDL HAL (HCI user channel on hci0, which the
# kernel driver bt_drv_6885 registers; init.cezanne.connsys.sh loads it and
# sets the address with cezanne-btaddr). Profiles as on Goldfish: classic
# profiles + GATT, no LE Audio yet; A2DP encodes in software.
PRODUCT_PACKAGES += \
    android.hardware.bluetooth-service.default \
    cezanne-btaddr
# (android.hardware.bluetooth itself comes with handheld_core_hardware.xml)
PRODUCT_COPY_FILES += \
    frameworks/native/data/etc/android.hardware.bluetooth_le.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.bluetooth_le.xml
# Device settings app: the pop-up camera's lights and screen effect
PRODUCT_PACKAGES += CezanneParts

# NFC: NXP SN100U through AOSP's NXP HAL (hardware/nxp/nfc/snxxx, INfc V2) on
# the kernel's /dev/nxp-nci (kernel/patches 9006); the NFC service comes with
# the system. Reader / writer and host card emulation; no secure element.
PRODUCT_PACKAGES += android.hardware.nfc2-service.nxp
PRODUCT_COPY_FILES += \
    $(DEVICE_PATH)/configs/nfc/libnfc-nxp.conf:$(TARGET_COPY_OUT_VENDOR)/etc/libnfc-nxp.conf \
    $(DEVICE_PATH)/configs/nfc/libnfc-nci.conf:$(TARGET_COPY_OUT_VENDOR)/etc/libnfc-nci.conf \
    frameworks/native/data/etc/android.hardware.nfc.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.nfc.xml \
    frameworks/native/data/etc/android.hardware.nfc.hce.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.nfc.hce.xml \
    frameworks/native/data/etc/android.hardware.nfc.hcef.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.nfc.hcef.xml

# HFP call audio: the controller hands SCO data to the host through its own
# block, not HCI (kernel /dev/btsco); the Bluetooth HAL makes HCI SCO packets
# of it for the stack's software datapath (patch to hardware/interfaces)
PRODUCT_VENDOR_PROPERTIES += ro.vendor.bluetooth.sco_dev=/dev/btsco
PRODUCT_PRODUCT_PROPERTIES += \
    bluetooth.device.class_of_device=90,2,12 \
    bluetooth.hfp.software_datapath.enabled=true \
    bluetooth.sco.managed_by_audio=true \
    bluetooth.profile.a2dp.source.enabled=true \
    bluetooth.profile.avrcp.target.enabled=true \
    bluetooth.profile.gatt.enabled=true \
    bluetooth.profile.hfp.ag.enabled=true \
    bluetooth.profile.hid.device.enabled=true \
    bluetooth.profile.hid.host.enabled=true \
    bluetooth.profile.map.server.enabled=true \
    bluetooth.profile.mcp.server.enabled=true \
    bluetooth.profile.opp.enabled=true \
    bluetooth.profile.pan.nap.enabled=true \
    bluetooth.profile.pan.panu.enabled=true \
    bluetooth.profile.pbap.server.enabled=true \
    bluetooth.profile.bap.broadcast.assist.enabled=false \
    bluetooth.profile.bap.unicast.client.enabled=false \
    bluetooth.profile.bas.client.enabled=false \
    bluetooth.profile.ccp.server.enabled=false \
    bluetooth.profile.csip.set_coordinator.enabled=false \
    bluetooth.profile.hap.client.enabled=false \
    bluetooth.profile.vcp.controller.enabled=false

# HALs, bring-up set: AOSP's example / software implementations
PRODUCT_PACKAGES += \
    android.hardware.health-service.example \
    android.hardware.health-service.example_recovery \
    com.android.hardware.keymint.rust_nonsecure \
    com.android.hardware.gatekeeper.nonsecure \
    android.hardware.power-service.pixel-libperfmgr \
    com.android.hardware.audio

# DRM: AOSP's ClearKey plugin (no Widevine: it needs Google's licensed
# libraries and, for L1, a trusted application)
PRODUCT_PACKAGES += android.hardware.drm-service.clearkey

# Thermal: Pixel's thermal HAL (hardware/google/pixel/thermal) on the kernel's
# thermal zones (found by type through /dev/thermal/tz-by-name, its symlinks
# service), configs/thermal/thermal_info_config.json: CPU / GPU / battery
# temperatures for Android, a skin temperature from the board thermistors
# with throttling of the CPU and GPU cooling devices by its severity. The
# kernel keeps its own trips (passive, critical) underneath.
PRODUCT_PACKAGES += \
    android.hardware.thermal-service.pixel \
    thermal_symlinks \
    pixelatoms-cpp
PRODUCT_COPY_FILES += \
    $(DEVICE_PATH)/configs/thermal/thermal_info_config.json:$(TARGET_COPY_OUT_VENDOR)/etc/thermal_info_config.json

# Charging control (Settings > Battery): LineageOS's health HAL on the gauge's
# charge_control_start / end_threshold (it stops and resumes the charge
# itself); BoardConfig.mk has its paths
PRODUCT_PACKAGES += vendor.lineage.health-service.default

# Feeds the hardware watchdog once adbd runs (init.cezanne.rc)
PRODUCT_PACKAGES += watchdogd

# ASHMEM is ACK only: memfd for everyone (SELinux memfd_class is there). A
# system property: out of the vendor's build.prop init may not set it
# (use_memfd_prop) once the policy is enforced.
PRODUCT_SYSTEM_PROPERTIES += sys.use_memfd=true

# Bring-up builds: adb from the first boot, authorised for the build host's
# key (scripts/sync-tree.sh puts it into device/xiaomi/cezanne-local; never
# in the repository). A release build (RELEASE=1 ADB_KEY=none: no key file,
# no WITH_ADB_INSECURE) has adb off until the user turns USB debugging on,
# with the usual authorisation dialog.
ifneq ($(wildcard device/xiaomi/cezanne-local/adb_keys),)
PRODUCT_SYSTEM_PROPERTIES += persist.sys.usb.config=adb
PRODUCT_ADB_KEYS := device/xiaomi/cezanne-local/adb_keys
endif

# Tester builds: debug collector + Magisk's app (tester/tester.mk)
ifneq ($(wildcard device/xiaomi/cezanne-local/tester),)
$(call inherit-product, device/xiaomi/cezanne/tester/tester.mk)
endif

# Sensors: own AIDL HAL on the SCP sensor hub (/dev/hf_manager; the kernel
# side is the Arch port's scp-cezanne + nanohub modules): accelerometer,
# gyroscope, magnetometer (+ uncalibrated), front light, proximity, step
# detector / counter, significant motion; the framework adds the fusion
# sensors. cezanne-sensor-cal sends the factory calibration (nvcfg).
PRODUCT_PACKAGES += \
    android.hardware.sensors-service.cezanne \
    cezanne-sensor-cal
PRODUCT_COPY_FILES += \
    frameworks/native/data/etc/android.hardware.sensor.accelerometer.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.sensor.accelerometer.xml \
    frameworks/native/data/etc/android.hardware.sensor.compass.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.sensor.compass.xml \
    frameworks/native/data/etc/android.hardware.sensor.gyroscope.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.sensor.gyroscope.xml \
    frameworks/native/data/etc/android.hardware.sensor.light.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.sensor.light.xml \
    frameworks/native/data/etc/android.hardware.sensor.proximity.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.sensor.proximity.xml \
    frameworks/native/data/etc/android.hardware.sensor.stepcounter.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.sensor.stepcounter.xml \
    frameworks/native/data/etc/android.hardware.sensor.stepdetector.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.sensor.stepdetector.xml

# Fingerprint (Goodix GF3658 under the panel, matched in the Microtrust TEE):
# the TEE's daemon and the TA client for debugging (fingerprint/); the TAs
# come with the private firmware (/vendor/thh, scripts/sync-tree.sh)
PRODUCT_PACKAGES += \
    teei_daemon \
    gfctl \
    android.hardware.biometrics.fingerprint-service.cezanne
PRODUCT_COPY_FILES += \
    frameworks/native/data/etc/android.hardware.fingerprint.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.fingerprint.xml
PRODUCT_COPY_FILES += \
    $(DEVICE_PATH)/fingerprint/init.cezanne.tee.sh:$(TARGET_COPY_OUT_VENDOR)/bin/init.cezanne.tee.sh

# Face unlock (face/): own face HAL on the pop-up front camera, YuNet + SFace
# on ONNX Runtime (prebuilts: face/fetch-face.sh in android17-cezanne); a
# convenience-class sensor. Settings draws the enrolment preview from the
# HAL's camera stream (overlay config_face_enroll_hal_owns_camera).
PRODUCT_PACKAGES += \
    android.hardware.biometrics.face-service.cezanne \
    camsv-test \
    cezanne-face-test
PRODUCT_COPY_FILES += \
    frameworks/native/data/etc/android.hardware.biometrics.face.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.biometrics.face.xml

# Cameras: our AIDL camera provider (camera/) on libcamera's simple pipeline +
# software ISP (device/xiaomi/cezanne-camera, NDK build), and the pop-up
# front camera's motor daemon
PRODUCT_PACKAGES += \
    android.hardware.camera.provider-service.cezanne \
    cezanne-popupd
# Codec2 over AIDL (the device has no hwservicemanager, the HIDL software
# codec store never registers: no video codecs at all) and encoder input
# surfaces from an in-process AIDL GraphicBufferSource (the default path asks
# the HIDL OMX service and crashes CCodec without it)
PRODUCT_SYSTEM_PROPERTIES += \
    media.c2.hal.selection=aidl \
    debug.stagefright.c2inputsurface=-1
PRODUCT_COPY_FILES += \
    frameworks/native/data/etc/android.hardware.camera.flash-autofocus.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.camera.flash-autofocus.xml \
    frameworks/native/data/etc/android.hardware.camera.front.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.camera.front.xml \
    $(DEVICE_PATH)/configs/media/media_profiles_V1_0.xml:$(TARGET_COPY_OUT_VENDOR)/etc/media_profiles_V1_0.xml \
    $(DEVICE_PATH)/configs/media/media_profiles_auto_low.xml:$(TARGET_COPY_OUT_VENDOR)/etc/media_profiles_auto_low.xml \
    $(DEVICE_PATH)/configs/media/media_profiles_auto_normal.xml:$(TARGET_COPY_OUT_VENDOR)/etc/media_profiles_auto_normal.xml \
    $(DEVICE_PATH)/configs/media/media_profiles_auto_high.xml:$(TARGET_COPY_OUT_VENDOR)/etc/media_profiles_auto_high.xml \
    $(DEVICE_PATH)/configs/media/media_profiles_hevc_low.xml:$(TARGET_COPY_OUT_VENDOR)/etc/media_profiles_hevc_low.xml \
    $(DEVICE_PATH)/configs/media/media_profiles_hevc_normal.xml:$(TARGET_COPY_OUT_VENDOR)/etc/media_profiles_hevc_normal.xml \
    $(DEVICE_PATH)/configs/media/media_profiles_hevc_high.xml:$(TARGET_COPY_OUT_VENDOR)/etc/media_profiles_hevc_high.xml

# Hardware video codecs, one Codec2 service (codec2/): the decoders on
# cezanne-vdec through FFmpeg + VA-API (device/xiaomi/cezanne-video, NDK
# build) and external/v4l2_codec2's H.264 and HEVC encoders on
# cezanne-venc; the kernel modules load after boot (init.cezanne.rc)
PRODUCT_SOONG_NAMESPACES += external/v4l2_codec2
PRODUCT_PACKAGES += \
    vendor.cezanne.media.c2-service \
    cezanne_media_codecs.xml
PRODUCT_VENDOR_PROPERTIES += \
    ro.vendor.v4l2_codec2.encoder.supported.h264=true \
    ro.vendor.v4l2_codec2.encoder.supported.hevc=true \
    ro.vendor.v4l2_codec2.encode_concurrent_instances=4

# Neural networks on the APU: the vendor.cezanne.ai service and its Python
# runtime + models (device/xiaomi/cezanne-ai, ai/build-ai.sh)
PRODUCT_PACKAGES += \
    vendor.cezanne.ai-service \
    CezanneAi \
    cezanne-camera-extensions
# CameraX only loads the extensions vendor library with this set
PRODUCT_VENDOR_PROPERTIES += ro.camerax.extensions.enabled=true
-include device/xiaomi/cezanne-ai/ai.mk

# IR blaster: gpio-ir-tx on GPIO135 (/dev/lirc0, the carrier bit-banged)
# through Lineage's LIRC ConsumerIr HAL (30-60 kHz)
PRODUCT_PACKAGES += android.hardware.ir-service.lineage
PRODUCT_COPY_FILES += \
    frameworks/native/data/etc/android.hardware.consumerir.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.consumerir.xml

# Google apps: MindTheGapps' build-time vendor/gapps (Android 17 branch
# cinnamonbun, scripts/buildpc/local_manifests/gapps.xml): Play Store, Play
# Services, Google app, setup wizard and the sync adapters
$(call inherit-product-if-exists, vendor/gapps/arm64/arm64-vendor.mk)

# GNSS: our receiver (the Arch port's cezanne-gnssd) under an AIDL IGnss
# HAL (gnss/); DSP images from libmnl.so in the private firmware set
# (/vendor/firmware/mediatek/cezanne/gnss-l1.bin, gnss-l5.bin)
PRODUCT_PACKAGES += android.hardware.gnss-service.cezanne
PRODUCT_COPY_FILES += \
    frameworks/native/data/etc/android.hardware.location.gps.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.location.gps.xml

# Modem (MT6885 MD1): the Arch port's cezanne-modemd on the cezanne_ccci
# driver (modem/): NVRAM file service, RPC, MD boot; the MD's OTA
# configuration (drive T) in the private firmware set
# (/vendor/firmware/mediatek/cezanne/mdota)
PRODUCT_PACKAGES += cezanne-modemd
PRODUCT_COPY_FILES += \
    $(DEVICE_PATH)/modem/init.cezanne.modem.sh:$(TARGET_COPY_OUT_VENDOR)/bin/init.cezanne.modem.sh

# Telephony: our radio HAL (radio/: IRadio* V5 over the modem's AT port in
# 27.010 mux mode), both SIM slots (DSDS)
PRODUCT_PACKAGES += android.hardware.radio-service.cezanne
PRODUCT_VENDOR_PROPERTIES += persist.radio.multisim.config=dsds
PRODUCT_COPY_FILES += \
    frameworks/native/data/etc/android.hardware.telephony.gsm.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.telephony.gsm.xml \
    frameworks/native/data/etc/android.hardware.telephony.calling.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.telephony.calling.xml \
    frameworks/native/data/etc/android.hardware.telephony.data.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.telephony.data.xml \
    frameworks/native/data/etc/android.hardware.telephony.messaging.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.telephony.messaging.xml \
    frameworks/native/data/etc/android.hardware.telephony.radio.access.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.telephony.radio.access.xml \
    frameworks/native/data/etc/android.hardware.telephony.subscription.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.telephony.subscription.xml

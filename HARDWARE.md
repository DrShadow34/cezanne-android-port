# Hardware support on Android

State of LineageOS 24 on the Redmi K30 Ultra with the mainline kernel
(cezanne-linux-port `f6c3dfc` + `kernel/`), late November 2026. "Tested"
means used by hand on the phone; "checked" means verified through adb and
logs only. Hardware support below the HALs (drivers, firmware) is
described in the Linux port's
[HARDWARE.md](https://github.com/DrShadow34/cezanne-linux-port/blob/main/HARDWARE.md).

## Works

| Area | State |
|---|---|
| Boot | lk -> boot shim -> mainline kernel; first-stage mount of super (EROFS), FBE `/data` (f2fs); install packages for fastboot and for TWRP |
| Display | 1080x2400 at 120 Hz (60 / 120 Hz choice, 60 Hz when idle), drm_hwcomposer, brightness 2.9-500 nits, adaptive brightness, sunlight HBM through LiveDisplay, HDR10 / HLG playback with brightness headroom, screen colour schemes, DC dimming |
| Always-on display | the panel's own doze mode, dim or bright by ambient light, minute updates while suspended, pocket pause; sleeps after a while untouched and wakes on a tap or when the phone is moved |
| GPU | Mesa Panfrost (GLES 3.1) and PanVK (Vulkan) |
| Touch, keys | touch, power / volume keys, double tap to wake |
| Telephony | a modem daemon and an AIDL radio HAL over AT: dual SIM (DSDS), LTE / EN-DC registration, mobile data, calls with the modem's speech path (earpiece, speaker, wired headset, call noise suppression), SMS, USSD, SIM contacts, SIM hot swap, airplane mode |
| Wi-Fi | 5 GHz station (~380 / 250 Mbit/s), link kept across suspend, hotspot, Wi-Fi Direct peer discovery |
| Bluetooth | A2DP (aptX), GATT, HFP SCO with mSBC both ways |
| Audio | stereo speakers, earpiece, two microphones, analog headphones (USB-C adapter), USB audio |
| Sensors | accelerometer, gyroscope, compass, light, proximity, step detector / counter, significant motion, pick-up / tilt detection; auto-rotate |
| Cameras | main, front (pop-up, with its motor and lights), ultrawide, macro, mono through libcamera's software ISP on the GPU and an AIDL camera HAL: preview, JPEG, video up to 2160p (4K at 60 fps as HEVC, 1080p up to 240 fps for slow motion), AF and tap to focus, flash, torch, manual exposure, concurrent cameras; CameraX extensions (Bokeh, Night, HDR) on the APU |
| Video | hardware decoding of H.264, HEVC, VP8, VP9 and AV1 (10-bit too) through VA-API; H.264 and HEVC encoding through v4l2_codec2; screen recording |
| Fingerprint | under-display sensor through the TEE's Goodix TA: enrol, unlock (strong class), also from the always-on display |
| Face unlock | a face HAL on the front camera (convenience class, ONNX Runtime models) |
| TEE | Microtrust TEE up with a reimplemented TEE daemon (trusted app loading, storage, RPMB) |
| Charging | USB / PD 9 V 2 A with the vendor JEITA bands, battery level and status, charge limit through LineageOS's charging control |
| Power | s2idle suspend (wakes on Wi-Fi, power key, sensor hub, modem), MCUSYS-off idle, ~16.5 mA overnight standby with the always-on display asleep; power HAL with touch / launch boosts and ADPF |
| Thermal | the kernel's thermal zones through the thermal HAL |
| USB | adb, MTP, RNDIS tethering, host mode |
| Vibrator, LED | haptic effects, RGB notification LED, pop-up camera lights |
| IR blaster | ConsumerIr HAL on the LIRC device (tested with a TV) |
| NFC | NXP controller through AOSP's NXP HAL: on, discovery, a card activated (checked) |
| GNSS | AIDL GNSS HAL around a software receiver on the DSP links (GPS + BeiDou L1, broadcast orbits); needs the modem registered |
| AI | APU service and SDK for apps: Real-ESRGAN upscaling, subject masks, depth |
| Google apps | MindTheGapps at build time (optional) |
| Security | SELinux enforcing in release builds, software KeyMint and Gatekeeper |

## Partly done or missing

| Area | Missing |
|---|---|
| Telephony | VoLTE / VoWiFi and MMS (the modem refuses the extra data contexts so far), 5G SA untested, SIM toolkit, cell broadcast, network type selection |
| Fast charging | the PPS / QC charge pump daemon is in but was never run with such a charger |
| Cameras | 64 MP mode, RAW / DNG, hardware JPEG, video stabilisation |
| Display | hardware overlay planes for video, 10-bit composition / colour management |
| Bluetooth | a phone call's audio over a headset untested, LE Audio, HID untested |
| Wi-Fi | a client on the hotspot, a Wi-Fi Direct group |
| GNSS | GLONASS / Galileo / L5, a fix without the modem registered |
| NFC | no secure element; reading / writing tags not seen by hand |
| DRM | ClearKey only, no Widevine |
| Security | hardware-backed KeyMint (TEE), verified boot with custom keys, Play Integrity certification |
| Recovery | no recovery built from this tree yet: the packages install from TWRP or fastboot |

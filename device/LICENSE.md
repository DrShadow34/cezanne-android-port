# Licence of device/

The device tree (`xiaomi/cezanne`) is written for this port and is **MIT**
([../LICENSES/MIT.txt](../LICENSES/MIT.txt)), the repository's licence,
except where a file's own `SPDX-License-Identifier` / copyright header or
the table below says otherwise.

| Path (under `xiaomi/cezanne/`) | Licence |
|---|---|
| `fingerprint/` | GPL-2.0-only, as its sources declare (the TEE daemon and the Goodix TA client, written for the kernel's GPL TEE / fingerprint drivers) |
| `camera/popup/cezanne-popupd.c`, `charger/cezanne-dcharge.c` | GPL-2.0-or-later |
| `wifi/driver_cmd/` | BSD-3-Clause (the supplicant's driver-command library interface) |
| `ai/extensions/src/java/androidx/camera/extensions/impl/` | Apache-2.0: the CameraX vendor extensions interface of the Android Open Source Project, implemented for this device |
| `configs/audio/audio_policy_volumes_cezanne.xml` | Apache-2.0 (from the Android Open Source Project) |

No firmware or proprietary files are included. The build expects the
vendor firmware and the TEE's trusted apps from the phone's stock MIUI
partitions in a separate directory on the build PC (see the README).

Licence texts: [../LICENSES/](../LICENSES/).

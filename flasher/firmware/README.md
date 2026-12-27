# Your firmware files go here

No built firmware is included. Build it from [`../../firmware/`](../../firmware/README.md) and put the files here, named:

| File | Used for |
|---|---|
| `sensor-<name>.bin` | Flashing a sensor. `<name>` is what the Firmware list shows, so `sensor-v2.2.bin` and `sensor-v3b.bin` for our two carrier boards |
| `hub-v3.bin` | `stick_yard_hub`, on a Heltec Wireless Stick Lite V3 |
| `hub-v4.bin` | `v4_yard_hub`, on a Heltec WiFi LoRa 32 V4 |
| `hub-tbeam.bin` | `tbeam_yard_hub` or `tbeam_receiver`, on a LilyGO T-Beam Supreme |
| `hub-v3gw.bin` | `wifi_hub_v3`, on a Heltec WiFi LoRa 32 V3 |
| `hub-v4gw.bin` | `wifi_hub_v4`, on a Heltec WiFi LoRa 32 V4 |
| `sensor-<name>.ota.bin` | Optional: update sent through a WiFi gateway. `<name>` must be the same `v2.2` or `v3b` |
| `sensor-version.txt` | Optional: the version of that update, the same as `CFG_FW_VERSION`, for example `3.0.1` |

The flashing files must be **merged** images (bootloader, partitions and app in one), because they are written at address 0. In the Arduino IDE use **Sketch › Export Compiled Binary** and take the file ending in `.merged.bin`. The `.ota.bin` is the plain `.ino.bin` beside it.

`.bin` files are ignored by git here. A build holds your sync password, so don't share one without checking.

# Your firmware files go here

No firmware is included. Put your own builds here, named:

| File | Used for |
|---|---|
| `sensor-<name>.bin` | Flashing a sensor. `<name>` is what the Firmware list shows, for example `sensor-v1.bin` |
| `hub-v3.bin` | Hub on a Heltec Wireless Stick Lite V3 |
| `hub-v4.bin` | Hub on a Heltec WiFi LoRa 32 V4 |
| `hub-tbeam.bin` | Hub on a LilyGO T-Beam Supreme |
| `hub-v3gw.bin` | WiFi gateway on a Heltec WiFi LoRa 32 V3 |
| `sensor-<name>.ota.bin` | Optional: update sent through a WiFi gateway |
| `sensor-version.txt` | Optional: the version of that update, for example `1.4` |

The flashing files must be **merged** images (bootloader, partitions and app in one), because they are written at address 0. In the Arduino IDE use **Sketch › Export Compiled Binary** and take the file ending in `.merged.bin`. The `.ota.bin` is the plain `.ino.bin` beside it.

`.bin` files are ignored by git here. A build can hold your WiFi name and password, so don't share one without checking.

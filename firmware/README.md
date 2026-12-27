# Sensor and hub firmware

Arduino sketches for the boards in the hives and yards. All of them use the same radio settings (915 MHz, 125 kHz, SF9) and understand each other.

| Folder | Board | What it does |
|---|---|---|
| `hive_sensor_fw` | Heltec Wireless Stick Lite V3, with SHT3x and INMP441 microphone | **Sensor**: temperature, humidity, hive sound and battery, then deep sleep |
| `wifi_hub_v3` | Heltec WiFi LoRa 32 V3 | **WiFi hub**: hears sensors and yard hubs, sends readings to the monitor over WiFi |
| `wifi_hub_v4` | Heltec WiFi LoRa 32 V4 | The same, for the V4 |
| `tbeam_receiver` | LilyGO T-Beam Supreme | **USB receiver** for the monitor. Hears yard hubs only, not sensors directly |
| `stick_yard_hub` | Heltec Wireless Stick Lite V3 | **Yard hub**: collects a yard's readings and passes them on, through other yard hubs if needed |
| `v4_yard_hub` | Heltec WiFi LoRa 32 V4 | Yard hub. Battery reading not checked on this board |
| `tbeam_yard_hub` | LilyGO T-Beam Supreme | Yard hub |
| `t114_yard_hub` | Heltec Mesh Node T114 | Yard hub, low power for solar |
| `rak_relay_hub` | RAK4631 | Yard hub, low power for solar |

**Smallest setup:** sensors and one WiFi hub in range of both the hives and your WiFi. For yards further away, add yard hubs. Without WiFi, use yard hubs and a `tbeam_receiver` on USB.

## Before you build

1. **Region.** 915 MHz is for the Americas. Elsewhere change the frequency in every sketch (`CFG_LORA_FREQ_MHZ` or `LORA_FREQUENCY_MHZ`), for example 868.0 in Europe, and check your local power limits.
2. **Password.** Sensors pick up the time, their schedule and new firmware from a WiFi hub around noon. Choose one password and set it in `hive_sensor_fw/config.h` (`CFG_HUB_AP_PASS`) and in your WiFi hub sketch (`SYNC_AP_PASS`). They won't build without it.
3. **Place and time zone.** Set `CFG_SITE_LAT`, `CFG_SITE_LON` and the time zone in `hive_sensor_fw/config.h`, and `TZ_POSIX` in the WiFi hub sketch.
4. **Wiring.** Sensor pins are in `hive_sensor_fw/pins.h`, for our own two carrier boards. Change them to match yours. The battery switch on `PIN_VBAT_CTRL` works the opposite way on a plain Heltec board; the comment there explains.

Don't publish a built file: it holds your password.

## Build

Libraries: RadioLib 7.7.1, Adafruit SHT31, arduinoFFT, Adafruit SSD1306, Adafruit SH110X, Adafruit GFX, XPowersLib.

| Sketch | `--fqbn` |
|---|---|
| `hive_sensor_fw`, `stick_yard_hub` | `Heltec-esp32:esp32:heltec_wireless_stick_lite_V3` |
| `wifi_hub_v3` | `Heltec-esp32:esp32:heltec_wifi_lora_32_V3` |
| `wifi_hub_v4`, `v4_yard_hub` | `Heltec-esp32:esp32:heltec_wifi_lora_32_V4:CDCOnBoot=cdc` |
| `tbeam_receiver`, `tbeam_yard_hub` | `esp32:esp32:esp32s3:PSRAM=opi,FlashSize=8M,CDCOnBoot=cdc` |
| `t114_yard_hub` | `Heltec_nRF52:Heltec_nRF52:HT-n5262` (needs a command named `python`) |
| `rak_relay_hub` | `rakwireless:nrf52:WisCoreRAK4631Board` |

```sh
arduino-cli compile --fqbn <fqbn> --output-dir build firmware/<sketch>
```

For the sensor add `--build-property "compiler.cpp.extra_flags=-DWireless_Stick_Lite_V3"`. For our second carrier board use `-DWireless_Stick_Lite_V3 -DPCB_V3B` there.

To use the [flasher](../flasher/README.md), copy the ESP32 builds into `flasher/firmware/` under the names listed in [its README](../flasher/firmware/README.md). Flash the T114 and RAK boards with `arduino-cli upload`.

## Set up a WiFi hub

Open its USB serial port at 115200 baud and send these lines:

```
WIFI,<network>,<password>
HOST,<address of the monitor computer>,9458
OTAPASS,<a password for updating this hub over WiFi>
STATUS
```

On the monitor computer run the [bridge](../monitor/README.md#with-a-wifi-hub). The hub's settings page and its connection to the monitor have no password, so keep it on a network you trust.

## Set up a sensor

Hold PRG while it starts, or send `bench` within 3 seconds, to test it over USB serial. `ver`, `time` and `sync` are the useful commands.

**Set the clock after every battery change:** send `time <seconds since 1970>`, or `sync` while the WiFi hub's network is up (11:00 to 13:30). Until the clock is set the sensor still reports every 30 minutes, but it doesn't use the day and night schedule or look for updates.

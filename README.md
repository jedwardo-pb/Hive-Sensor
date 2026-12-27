# Hive-Sensor

Wireless temperature and humidity monitoring for beehives, built on Heltec ESP32 LoRa boards with onboard OLED displays. Source-available, by Prime Bees LLC.

A sensor node reads temperature and humidity from a hive and transmits it over LoRa to a base station receiver, which displays the latest reading (and signal strength) on its own OLED.

## What's here

| Folder | What it is |
|---|---|
| [`monitor/`](monitor/README.md) | **Hive monitor**: stores every reading and shows hubs and sensors on a web page |
| [`flasher/`](flasher/README.md) | **Flasher**: puts firmware on sensor and hub boards, reads their ID, ties them to an RFID tag |
| `sht31_lcd_display/`, `sht31_lcd_receiver/` | Two example sketches: one sensor, one receiver, readings on their own screens |

The example sketches work by themselves. They don't yet send what the monitor reads: [monitor/README.md](monitor/README.md#what-the-receiver-must-send) lists the message format your firmware needs.

The monitor and flasher link to [Open Bee App](https://github.com/jedwardo-pb/open-bee-app), which knows which hive each sensor is on. That link is optional.

Tests: `python3 tests/run_tests.py`

## Example sketches: hardware

- 2x Heltec WiFi LoRa 32 (ESP32 + SX1262 LoRa + onboard SSD1306 OLED) — one for the sensor node, one for the receiver
- 1x Adafruit SHT31-D temperature/humidity sensor (I2C)

### Files

| File | Role | Description |
|---|---|---|
| `sht31_lcd_display/sht31_lcd_display.ino` | Sensor node | Reads temperature/humidity from the SHT31 over I2C, shows the reading on the onboard OLED, and transmits it over LoRa every 10 seconds |
| `sht31_lcd_receiver/sht31_lcd_receiver.ino` | Receiver / base station | Listens for LoRa packets from the sensor node and displays temperature, humidity, and signal strength (RSSI) on its OLED |

### Required libraries

Install these via the Arduino Library Manager before building:

- [Adafruit SSD1306](https://github.com/adafruit/Adafruit_SSD1306)
- [Adafruit GFX Library](https://github.com/adafruit/Adafruit-GFX-Library)
- [Adafruit SHT31 Library](https://github.com/adafruit/Adafruit_SHT31) (sensor node only)
- [RadioLib](https://github.com/jgromes/RadioLib)

### Setup

1. Install the Heltec ESP32 board package and the libraries above in the Arduino IDE.
2. Wire the SHT31 sensor to the sensor node board (default: `Wire1` on GPIO5/GPIO6 — adjust in `sht31_lcd_display.ino` if wired differently).
3. Flash `sht31_lcd_display.ino` to the board that will live at/near the hive.
4. Flash `sht31_lcd_receiver.ino` to the board that will act as the base station.
5. Both sketches default to 915 MHz — change `LORA_FREQUENCY_MHZ` in **both** sketches to match your region's LoRa band (e.g. 433/868 MHz) if needed. The two boards must use the same frequency.
6. Power on both boards. The receiver's OLED will show "Waiting for data..." until it gets its first packet from the sensor node.

## License

**Free to use, not to sell.** Use it, change it, and share it. You may not sell it, or charge for a product or service built mainly on it. The exact terms are the MIT license with the Commons Clause: [LICENSE](LICENSE).

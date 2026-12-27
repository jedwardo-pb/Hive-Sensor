# Hive-Sensor

Wireless monitoring for beehives: temperature, humidity, hive sound and battery, over LoRa radio. Source-available, by Prime Bees LLC.

A sensor in the hive sends a reading every half hour by day and every two hours at night. Hubs pick it up and pass it to the monitor, a web page on your own computer.

## What's here

| Folder | What it is |
|---|---|
| [`monitor/`](monitor/README.md) | **Hive monitor**: stores every reading and shows hubs and sensors on a web page |
| [`flasher/`](flasher/README.md) | **Flasher**: puts firmware on sensor and hub boards, reads their ID, ties them to an RFID tag |
| [`firmware/`](firmware/README.md) | **Firmware** for the sensor, yard hubs, WiFi hubs and USB receiver |
| `old/` | The first two example sketches: one sensor, one receiver with a screen. The monitor can't read them |

Start with [firmware/README.md](firmware/README.md). To see the monitor first, without hardware, follow [monitor/README.md](monitor/README.md#try-it-without-hardware).

The monitor and flasher link to [Open Bee App](https://github.com/jedwardo-pb/open-bee-app), which knows which hive each sensor is on. That link is optional.

Tests: `python3 tests/run_tests.py`

## License

**Free to use, not to sell.** Use it, change it, and share it. You may not sell it, or charge for a product or service built mainly on it. The exact terms are the MIT license with the Commons Clause: [LICENSE](LICENSE).

# Hive device flasher

A web page for setting up boards one after another: put firmware on it, read its ID, scan an RFID tag, name it. The tag then says which board it is, in the [hive monitor](../monitor/README.md) and in [Open Bee App](https://github.com/jedwardo-pb/open-bee-app).

![Flasher](../docs/images/flasher.png)

## Set up

```sh
python3 -m venv ~/hive-env
~/hive-env/bin/pip install "esptool>=5"
~/hive-env/bin/python flasher/hive_flasher.py
```

Open <http://localhost:8044>. Your user needs access to USB serial ports: `sudo usermod -aG dialout $USER`, then sign in again.

**No built firmware is included.** Build it from [`../firmware/`](../firmware/README.md) and put the files in [`firmware/`](firmware/README.md). Without any, you can still read a board's ID and tag it.

## Use it

1. Plug in **one** board. Flashing replaces everything on it.
2. On Sensors or Hubs, pick the firmware or board and type a name.
3. Press **Flash & format**, or **Read ID only** to keep what is on it.
4. Scan the tag. Any scanner that types like a keyboard works. The page must be the window in front.

Boards with a CP210x USB chip appear as `/dev/ttyUSB*`, boards using the ESP32-S3's own USB as `/dev/ttyACM*`. All supported boards are ESP32-S3. If the monitor's receiver is on this computer too, stop the logger and unplug the receiver first, so it isn't flashed by mistake.

## Settings

| Name | What it does | If you leave it out |
|---|---|---|
| `HIVE_DB`, `BEE_APP_URL`, `HIVE_KEY` | Same as the [monitor](../monitor/README.md#settings). Use the same values | |
| `FIRMWARE_DIR` | Folder with your firmware files | `flasher/firmware` |
| `PORT` | Port of the page | `8044` |

It listens on this computer only and has no password.

## Schedule & OTA (optional)

This tab talks to WiFi gateways (`firmware/wifi_hub_v3` and `wifi_hub_v4`), which answer these requests on port 80:

| Request | What it does |
|---|---|
| `GET /admin/status` | Words like `hub=HR-… epoch=… ap=… gday=30 gnight=120 fw_variant=… fw_version=…` |
| `POST /admin/config?day=30&night=120[&id=HS-…]` | Minutes between readings |
| `POST /admin/fw?variant=…&version=…` | A sensor update, as a file upload named `image` |
| `POST /admin/fw/clear` | Forget that update |

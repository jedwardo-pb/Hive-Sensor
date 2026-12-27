# Hive monitor

A web page with every hub and sensor: temperature, humidity, sound, battery, last heard. It needs Python 3.10 or newer on Linux and nothing else.

![Hive monitor with made-up data](../docs/images/monitor.png)

## Try it without hardware

```sh
python3 monitor/demo_data.py demo.db
python3 monitor/hive_dashboard.py --db demo.db
```

Open <http://localhost:8080>.

## Use it

Two programs share one database:

```sh
python3 monitor/hive_logger.py run          # reads the receiver on USB and stores what it hears
python3 monitor/hive_dashboard.py           # the web page
```

Your user needs access to USB serial ports: `sudo usermod -aG dialout $USER`, then sign in again. `hive_logger.py run` takes the first Espressif board it finds. Use `--port /dev/serial/by-id/…` to choose one, and `--backup-port` for a second receiver that fills gaps.

`hive_logger.py status` and `recent` show readings in the terminal.

On the page you can rename a device, comment on it, hide it (in this browser only) or remove it. **Remove deletes that device's stored readings.**

### With a WiFi hub

A WiFi hub sends its readings over the network. The bridge makes it look like a USB receiver to the logger:

```sh
python3 monitor/hub_bridge.py hub --listen 0.0.0.0:9458 --pty-link ~/hive-sensor-data/wifi-hub
python3 monitor/hive_logger.py run --port ~/hive-sensor-data/wifi-hub
```

One hub per port. The connection has no password: use it on a network you trust.

### Keep it running

Save as `~/.config/systemd/user/hive-logger.service`, then `systemctl --user enable --now hive-logger` and `loginctl enable-linger`. Do the same for `hive_dashboard.py`, and for `hub_bridge.py` if you use it.

```ini
[Service]
ExecStart=/usr/bin/python3 %h/Hive-Sensor/monitor/hive_logger.py run
Restart=always
RestartSec=5

[Install]
WantedBy=default.target
```

## Settings

Environment variables, shared with the [flasher](../flasher/README.md).

| Name | What it does | If you leave it out |
|---|---|---|
| `HIVE_DB` | The database file. Keep it on a local disk | `~/hive-sensor-data/hive.db` |
| `BEE_APP_URL` | Address of your [Open Bee App](https://github.com/jedwardo-pb/open-bee-app) | no link to the app |
| `HIVE_KEY` | The key that app was started with | none |
| `ALLOW_HOSTS` | Other names the page answers to, when you put a proxy in front | this computer only |

The page has **no password** and listens on this computer only. To see it from a phone, put something with a sign-in in front, such as `tailscale serve`, and add that name to `ALLOW_HOSTS`.

With the app linked, sensors and hubs are sent to it every 5 minutes, sensors take the nickname of the hive they are on, and each hub lists its yards.

## What the receiver must send

The [firmware](../firmware/README.md) here already does this. For your own receiver: lines of text over USB serial at 115200 baud.

```
PKT,<sensor id>,<count>,<temp °C>,<humidity %>,<rssi>,<snr>[,<receiver ms>[,<battery mV>[,<age s>[,<hub id>[,<audio>]]]]]
HUB,<hub id>,<count>,<battery mV>,<uptime s>,<collected>,<delivered>,<queued>,<dropped>,<hops>,<rssi>,<snr>,<receiver ms>
```

- Sensor ids look like `HS-` and the board's MAC, hub ids like `HR-` and the MAC.
- `<count>` goes up by one with each message, so repeats are dropped and gaps noticed.
- `<age s>` is how long a hub held the reading before passing it on.
- `<audio>` is `dB` or `dB|loudest Hz|six band levels`, for the bands 100, 200, 300, 400, 500, 700 and 1000 Hz.

Everything in brackets is optional. Example: `PKT,HS-A1B2C3D4E5F6,12,34.5,58.0,-92,6.5`

The logger also sends three commands. A receiver may ignore them:

| Command | Expected |
|---|---|
| `SYNC` | Answer `SYNC,<receiver ms>`, so held readings get their true time |
| `ROLE,PRIMARY` or `ROLE,BACKUP` | Answer `ROLE,PRIMARY` or `ROLE,BACKUP` |
| `PING,<hub id>,<number>` | Ask that hub to report now |

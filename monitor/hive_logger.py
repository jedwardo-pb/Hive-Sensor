#!/usr/bin/env python3
"""Hive-Sensor logger.

Reads "PKT,..." (sensor reading) and "HUB,..." (yard hub status) lines from the
receiver ("server hub") over USB serial and stores them in a single SQLite database.

  hive_logger.py run                     # log forever (what the systemd service runs)
  hive_logger.py status                  # latest reading per sensor + yard hub health
  hive_logger.py recent [SENSOR] [-n N]  # last N readings
  hive_logger.py name SENSOR "Yard 3 - Hive 12" [--location TEXT]
  hive_logger.py name HR-... "North yard hub"   # yard hubs are named the same way

Keep the database on a local disk: SQLite needs real file locking, which synced
and network folders often don't provide.
"""

import argparse
import json
import glob
import os
import select
import sqlite3
import sys
import termios
import time
from datetime import datetime, timezone

DEFAULT_DB = os.path.expanduser(os.environ.get("HIVE_DB") or "~/hive-sensor-data/hive.db")
DEFAULT_PORT_GLOB = "/dev/serial/by-id/usb-Espressif_*"
BAUD = termios.B115200
SYNC_EVERY_S = 600      # re-learn the receiver clock offset this often
SYNC_TIMEOUT_S = 5      # receiver firmware without SYNC support: fall back to arrival time
# Sensor audio bands (Hz), matching CFG_AUDIO_BAND_EDGES in firmware/hive_sensor_fw/config.h
AUDIO_BAND_EDGES = [100, 200, 300, 400, 500, 700, 1000]
BACKUP_HOLD_S = 10      # the backup server hub's copy of a reading waits this long for the primary's
DUPLICATE_WINDOW_S = 600  # same sensor+seq within this long = relayed copy of a reading already stored

SCHEMA = """
CREATE TABLE IF NOT EXISTS sensors (
    sensor_id   TEXT PRIMARY KEY,          -- e.g. HS-A1B2C3D4E5F6 (from chip MAC)
    name        TEXT,                      -- friendly name, set with `name`
    location    TEXT,
    first_seen  TEXT NOT NULL,             -- UTC ISO-8601
    last_seen   TEXT NOT NULL,
    hub_id      TEXT                       -- yard hub that collected its latest reading
);

CREATE TABLE IF NOT EXISTS readings (
    id           INTEGER PRIMARY KEY,
    received_at  TEXT NOT NULL,            -- UTC ISO-8601, when the receiver heard the packet
    sensor_id    TEXT NOT NULL REFERENCES sensors(sensor_id),
    seq          INTEGER NOT NULL,         -- per-sensor packet counter (resets on reboot)
    temp_c       REAL NOT NULL,
    humidity     REAL NOT NULL,
    rssi         REAL,                     -- dBm at the receiver
    snr          REAL,                     -- dB at the receiver
    logged_at    TEXT,                     -- UTC ISO-8601, when the logger got it (shows relay/buffer delay)
    battery_mv   INTEGER,                  -- sensor battery voltage; NULL if the sensor didn't report it
    hub_id       TEXT,                     -- yard hub that collected it (NULL before yard hubs)
    receiver     TEXT,                     -- server hub that delivered it: 'primary' or 'backup'
    sound_db     REAL,                     -- average sound level (approx. dB SPL) since the sensor's last reading; NULL without a mic
    sound_hz     REAL,                     -- loudest frequency between 100 and 1000 Hz over the same period
    sound_bands  TEXT                      -- JSON list of band levels (dB) for the AUDIO_BAND_EDGES bands
);

CREATE INDEX IF NOT EXISTS readings_sensor_time ON readings (sensor_id, received_at);
CREATE INDEX IF NOT EXISTS readings_time ON readings (received_at);

CREATE TABLE IF NOT EXISTS hubs (
    hub_id      TEXT PRIMARY KEY,          -- e.g. HR-0123456789ABCDEF (from nRF52 device id)
    name        TEXT,
    location    TEXT,
    first_seen  TEXT NOT NULL,
    last_seen   TEXT NOT NULL
);

CREATE TABLE IF NOT EXISTS hub_status (
    id           INTEGER PRIMARY KEY,
    received_at  TEXT NOT NULL,            -- UTC ISO-8601
    hub_id       TEXT NOT NULL REFERENCES hubs(hub_id),
    seq          INTEGER,                  -- per-hub report counter (resets on reboot)
    battery_mv   INTEGER,                  -- hub (solar) battery voltage
    uptime_s     INTEGER,
    collected    INTEGER,                  -- sensor readings collected since boot
    delivered    INTEGER,                  -- ... of which the server ACKed
    queued       INTEGER,                  -- still waiting for an ACK
    dropped      INTEGER,                  -- given up on (store full or >24 h old)
    hops         INTEGER,                  -- hubs the report passed through
    rssi         REAL,                     -- last hop into the server hub
    snr          REAL,
    logged_at    TEXT
);

CREATE INDEX IF NOT EXISTS hub_status_hub_time ON hub_status (hub_id, received_at);

CREATE TABLE IF NOT EXISTS receivers (
    role        TEXT PRIMARY KEY,          -- 'primary' or 'backup' server hub
    port        TEXT,
    connected   INTEGER NOT NULL DEFAULT 0,
    last_heard  TEXT                       -- UTC ISO-8601, last serial line from it (SYNC replies count)
);

CREATE TABLE IF NOT EXISTS ping_requests (
    id           INTEGER PRIMARY KEY,
    hub_id       TEXT NOT NULL,            -- yard hub to ping (HR-...)
    requested_at TEXT NOT NULL,            -- UTC ISO-8601, when the dashboard queued it
    sent_at      TEXT,                     -- UTC ISO-8601, when the logger put it on the air (NULL = pending)
    ping_id      INTEGER                   -- random id echoed on the air so the hub de-dups
);
"""


def log(msg):
    print(f"{datetime.now():%Y-%m-%d %H:%M:%S} {msg}", flush=True)


def open_db(path):
    os.makedirs(os.path.dirname(os.path.abspath(path)), exist_ok=True)
    db = sqlite3.connect(path, timeout=10)
    for tries_left in range(50, -1, -1):  # on a new file this fails at once if another program is doing the same
        try:
            db.execute("PRAGMA journal_mode=WAL")
            break
        except sqlite3.OperationalError:
            if not tries_left:
                raise
            time.sleep(0.1)
    db.executescript(SCHEMA)
    cols = {r[1] for r in db.execute("PRAGMA table_info(readings)")}
    if "logged_at" not in cols:
        db.execute("ALTER TABLE readings ADD COLUMN logged_at TEXT")
    if "battery_mv" not in cols:
        db.execute("ALTER TABLE readings ADD COLUMN battery_mv INTEGER")
    if "hub_id" not in cols:
        db.execute("ALTER TABLE readings ADD COLUMN hub_id TEXT")
    if "receiver" not in cols:
        db.execute("ALTER TABLE readings ADD COLUMN receiver TEXT")
    if "sound_db" not in cols:
        db.execute("ALTER TABLE readings ADD COLUMN sound_db REAL")
    if "sound_hz" not in cols:
        db.execute("ALTER TABLE readings ADD COLUMN sound_hz REAL")
    if "sound_bands" not in cols:
        db.execute("ALTER TABLE readings ADD COLUMN sound_bands TEXT")
    if "hub_id" not in {r[1] for r in db.execute("PRAGMA table_info(sensors)")}:
        db.execute("ALTER TABLE sensors ADD COLUMN hub_id TEXT")
    return db


# Single-cell LiPo, resting voltage -> rough state of charge (same range Heltec uses)
BATTERY_EMPTY_MV = 3200
BATTERY_FULL_MV = 4150


def battery_pct(mv):
    if not mv:
        return None
    pct = (mv - BATTERY_EMPTY_MV) * 100 / (BATTERY_FULL_MV - BATTERY_EMPTY_MV)
    return max(0, min(100, round(pct)))


def fmt_battery(mv):
    return f"{mv / 1000:.2f}V {battery_pct(mv)}%" if mv else "-"


def open_serial(path):
    fd = os.open(path, os.O_RDWR | os.O_NOCTTY)
    attrs = termios.tcgetattr(fd)
    attrs[0] = 0                                   # iflag
    attrs[1] = 0                                   # oflag
    attrs[2] = termios.CS8 | termios.CREAD | termios.CLOCAL
    attrs[3] = 0                                   # lflag: raw, no echo
    attrs[4] = attrs[5] = BAUD
    attrs[6][termios.VMIN] = 1                     # block until at least one byte arrives
    attrs[6][termios.VTIME] = 0
    termios.tcsetattr(fd, termios.TCSANOW, attrs)
    return fd


def find_port(port):
    if port:
        return port if os.path.exists(port) else None
    matches = sorted(glob.glob(DEFAULT_PORT_GLOB))
    return matches[0] if matches else None


def parse_pkt(line):
    """PKT,<sensor id>,<seq>,<temp C>,<humidity %>,<rssi dBm>,<snr dB>[,<receiver uptime ms>[,<battery mV>[,<age s>[,<collecting hub>[,<audio>]]]]]

    Returns (sensor_id, seq, temp_c, humidity, rssi, snr, rx_ms, battery_mv, age_s, hub_id, audio); rx_ms and
    battery_mv are None when older receiver/sensor firmware doesn't send them (the
    battery field may also be present but empty). age_s is how long before rx_ms the
    yard hub collected the reading (non-zero for retried deliveries), 0 if not sent.
    hub_id is the yard hub that collected it, None if not sent. audio is parse_audio()'s result.
    """
    parts = line.split(",")
    if len(parts) not in (7, 8, 9, 10, 11, 12) or parts[0] != "PKT":
        return None
    try:
        rx_ms = int(parts[7]) if len(parts) >= 8 else None
        battery_mv = int(parts[8]) if len(parts) >= 9 and parts[8] else None
        age_s = int(parts[9]) if len(parts) >= 10 and parts[9] else 0
        hub_id = parts[10] if len(parts) >= 11 and parts[10] else None
        audio = parse_audio(parts[11] if len(parts) == 12 else "")
        return (parts[1], int(parts[2]), float(parts[3]), float(parts[4]),
                float(parts[5]), float(parts[6]), rx_ms, battery_mv, age_s, hub_id, audio)
    except ValueError:
        return None


def parse_audio(field):
    """"<sound dB>[|<peak Hz>|<band dB> x len(AUDIO_BAND_EDGES)-1]" -> (sound_db, sound_hz, bands).

    Sensors with loudness-only firmware send just "<sound dB>"; missing parts are None.
    """
    parts = field.split("|") if field else []
    sound_db = float(parts[0]) if parts and parts[0] else None
    sound_hz = float(parts[1]) if len(parts) > 1 and parts[1] else None
    bands = [float(x) for x in parts[2:]] if len(parts) == 1 + len(AUDIO_BAND_EDGES) else None
    return sound_db, sound_hz, bands


def parse_hub(line):
    """HUB,<hub id>,<seq>,<battery mV>,<uptime s>,<collected>,<delivered>,<queued>,<dropped>,<hops>,<rssi>,<snr>,<receiver uptime ms>

    Returns the fields after "HUB" with numbers converted, or None.
    """
    parts = line.split(",")
    if len(parts) != 13 or parts[0] != "HUB":
        return None
    try:
        return (parts[1], *(int(x) for x in parts[2:10]), float(parts[10]), float(parts[11]), int(parts[12]))
    except ValueError:
        return None


def fmt_duration(s):
    if s < 3600:
        return f"{s // 60}m"
    if s < 86400:
        return f"{s // 3600}h{s % 3600 // 60:02d}m"
    return f"{s // 86400}d{s % 86400 // 3600:02d}h"


def iso(ts):
    return datetime.fromtimestamp(ts, timezone.utc).isoformat(timespec="seconds")


def store(db, pkt, received_ts, logged_ts, receiver="primary"):
    sensor_id, seq, temp_c, humidity, rssi, snr, _, battery_mv, age_s, hub_id, (sound_db, sound_hz, bands) = pkt
    now = iso(received_ts)
    logged = iso(logged_ts)
    # The same reading can arrive more than once (several hubs forwarding it, or a retry
    # whose ACK got lost). received_ts is the reading's own time, so copies line up.
    for (at,) in db.execute("SELECT received_at FROM readings WHERE sensor_id = ? AND seq = ? ORDER BY id DESC LIMIT 5",
                            (sensor_id, seq)):
        if abs(received_ts - datetime.fromisoformat(at).timestamp()) < DUPLICATE_WINDOW_S:
            if receiver == "primary":
                log(f"{sensor_id} #{seq} duplicate copy, ignored")
            return
    prev = db.execute("SELECT seq FROM readings WHERE sensor_id = ? ORDER BY id DESC LIMIT 1",
                      (sensor_id,)).fetchone()
    with db:
        db.execute("""INSERT INTO sensors (sensor_id, first_seen, last_seen, hub_id) VALUES (?, ?, ?, ?)
                      ON CONFLICT(sensor_id) DO UPDATE SET
                          hub_id = CASE WHEN excluded.last_seen >= last_seen THEN COALESCE(excluded.hub_id, hub_id)
                                        ELSE hub_id END,
                          last_seen = MAX(last_seen, excluded.last_seen)""",
                   (sensor_id, now, now, hub_id))
        db.execute("""INSERT INTO readings (received_at, sensor_id, seq, temp_c, humidity, rssi, snr, logged_at, battery_mv,
                                            hub_id, receiver, sound_db, sound_hz, sound_bands)
                      VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)""",
                   (now, sensor_id, seq, temp_c, humidity, rssi, snr, logged, battery_mv, hub_id, receiver, sound_db,
                    sound_hz, json.dumps(bands) if bands else None))

    note = ""
    if prev is None:
        note = " (new sensor)"
    elif age_s >= 60:
        note = f" (delivered {fmt_duration(age_s)} late)"   # out of order, so skip gap checks
    elif seq > prev[0] + 1:
        note = f" (missed {seq - prev[0] - 1})"
    elif seq <= prev[0]:
        note = " (sensor rebooted)"
    delay = logged_ts - received_ts - age_s          # time buffered at the server hub
    if delay >= 5:
        note += f" (heard {delay:.0f}s before logging)"
    batt = f" batt={fmt_battery(battery_mv)}" if battery_mv else ""
    if sound_db is not None:
        batt += f" sound={sound_db:.1f}dB"
    if sound_hz is not None:
        batt += f" peak={sound_hz:.0f}Hz"
    via = f" hub={hub_id}" if hub_id else ""
    if receiver != "primary":
        via += f" (from {receiver} server hub)"
    log(f"{sensor_id} #{seq} {temp_c:.2f}C {humidity:.2f}% rssi={rssi:.0f} snr={snr:.1f}{batt}{via}{note}")


def store_hub(db, rec, received_ts, logged_ts, receiver="primary"):
    hub_id, seq, battery_mv, uptime_s, collected, delivered, queued, dropped, hops, rssi, snr, _ = rec
    now = iso(received_ts)
    # Both server hubs (and several forwarding yard hubs) can deliver the same report
    for (at,) in db.execute("SELECT received_at FROM hub_status WHERE hub_id = ? AND seq = ? ORDER BY id DESC LIMIT 3",
                            (hub_id, seq)):
        if abs(received_ts - datetime.fromisoformat(at).timestamp()) < DUPLICATE_WINDOW_S:
            return
    with db:
        db.execute("""INSERT INTO hubs (hub_id, first_seen, last_seen) VALUES (?, ?, ?)
                      ON CONFLICT(hub_id) DO UPDATE SET last_seen = MAX(last_seen, excluded.last_seen)""",
                   (hub_id, now, now))
        db.execute("""INSERT INTO hub_status (received_at, hub_id, seq, battery_mv, uptime_s, collected, delivered,
                                              queued, dropped, hops, rssi, snr, logged_at)
                      VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)""",
                   (now, hub_id, seq, battery_mv, uptime_s, collected, delivered, queued, dropped, hops, rssi, snr,
                    iso(logged_ts)))
    log(f"hub {hub_id} batt={fmt_battery(battery_mv)} up {fmt_duration(uptime_s)} collected={collected} "
        f"delivered={delivered} queued={queued} dropped={dropped} hops={hops} rssi={rssi:.0f}")


class ClockSync:
    """Maps the receiver's uptime clock (ms since boot) to wall-clock time.

    Packets that arrive before the first SYNC reply (e.g. a backlog buffered while
    the logger was disconnected) are held, then stamped with their true receive time.
    """

    def __init__(self, fd, name="receiver"):
        self.fd = fd
        self.name = name
        self.offset = None          # wall seconds - receiver seconds
        self.last_rx_ms = None
        self.requested_at = None
        self.pending = []           # (store_fn, record, rx_ms, age_s, logged_ts) waiting for a SYNC reply

    def request(self):
        os.write(self.fd, b"SYNC\n")
        self.requested_at = time.time()

    def due(self):
        if self.requested_at is None:
            return False
        if self.offset is None:
            return time.time() - self.requested_at >= SYNC_TIMEOUT_S
        return time.time() - self.requested_at >= SYNC_EVERY_S

    def on_sync(self, rx_ms, db):
        self.offset = time.time() - rx_ms / 1000
        self.requested_at = time.time()
        self.flush(db)

    def on_timeout(self, db):
        if self.offset is None and self.pending:
            log(f"{self.name}: server hub didn't answer SYNC; using arrival time for held packets")
            self.flush(db)
        self.request()

    def received_ts(self, rx_ms, age_s, logged_ts):
        heard = logged_ts if self.offset is None or rx_ms is None else min(self.offset + rx_ms / 1000, logged_ts)
        return heard - age_s

    def on_packet(self, store_fn, rec, rx_ms, age_s, db):
        logged_ts = time.time()
        if rx_ms is None:                                   # old receiver firmware
            store_fn(db, rec, logged_ts - age_s, logged_ts)
            return
        if self.last_rx_ms is not None and rx_ms < self.last_rx_ms:
            log(f"{self.name}: server hub clock went backwards (it rebooted); re-syncing")
            self.offset = None
            self.request()
        self.last_rx_ms = rx_ms
        if self.offset is None:
            self.pending.append((store_fn, rec, rx_ms, age_s, logged_ts))
        else:
            store_fn(db, rec, self.received_ts(rx_ms, age_s, logged_ts), logged_ts)

    def flush(self, db):
        for store_fn, rec, rx_ms, age_s, logged_ts in self.pending:
            store_fn(db, rec, self.received_ts(rx_ms, age_s, logged_ts), logged_ts)
        self.pending = []


class Receiver:
    """One server hub on USB. The primary's readings are stored at once; the backup's are
    held for BACKUP_HOLD_S so the primary's copy wins, and only fill in what it missed."""

    held = []                   # (due_ts, store_fn, record, received_ts, logged_ts) from the backup

    def __init__(self, role, port):
        self.role = role
        self.port = port
        self.fd = None
        self.buf = b""
        self.clock = None
        self.waiting_logged = False
        self.heard_saved = 0

    def set_state(self, db, connected=None):
        now = time.time()
        with db:
            db.execute("INSERT INTO receivers (role, port) VALUES (?, ?) ON CONFLICT(role) DO UPDATE SET port = excluded.port",
                       (self.role, self.port))
            if connected is not None:
                db.execute("UPDATE receivers SET connected = ? WHERE role = ?", (int(connected), self.role))
            db.execute("UPDATE receivers SET last_heard = ? WHERE role = ?", (iso(now), self.role))
        self.heard_saved = now

    def try_open(self, db):
        path = find_port(self.port)
        if not path:
            if not self.waiting_logged:
                log(f"{self.role}: waiting for server hub to be plugged in...")
                self.waiting_logged = True
            return
        try:
            self.fd = open_serial(path)
        except OSError as e:
            log(f"{self.role}: can't open {path} ({e})")
            return
        self.waiting_logged = False
        log(f"{self.role}: listening on {path}")
        self.buf = b""
        self.clock = ClockSync(self.fd, self.role)
        os.write(self.fd, f"ROLE,{self.role.upper()}\n".encode())
        self.clock.request()
        self.set_state(db, connected=True)

    def close(self, db, why):
        log(f"{self.role}: server hub disconnected ({why}); retrying")
        try:
            os.close(self.fd)
        except OSError:
            pass
        self.fd = None
        with db:
            db.execute("UPDATE receivers SET connected = 0 WHERE role = ?", (self.role,))

    def sink(self, store_fn):
        if self.role == "primary":
            return lambda db, rec, received_ts, logged_ts: store_fn(db, rec, received_ts, logged_ts, receiver="primary")
        return lambda db, rec, received_ts, logged_ts: Receiver.held.append(
            (time.time() + BACKUP_HOLD_S, store_fn, rec, received_ts, logged_ts))

    @classmethod
    def flush_held(cls, db):
        now = time.time()
        due = [h for h in cls.held if h[0] <= now]
        cls.held = [h for h in cls.held if h[0] > now]
        for _, store_fn, rec, received_ts, logged_ts in due:
            store_fn(db, rec, received_ts, logged_ts, receiver="backup")

    def poll(self, db, readable, verbose):
        if self.clock.due():
            self.clock.on_timeout(db)
        if not readable:
            return
        chunk = os.read(self.fd, 256)
        if not chunk:
            raise OSError("serial port closed")
        self.buf += chunk
        while b"\n" in self.buf:
            raw, self.buf = self.buf.split(b"\n", 1)
            line = raw.decode(errors="replace").strip()
            if not line:
                continue
            if time.time() - self.heard_saved >= 30:
                self.set_state(db)
            if line.startswith("SYNC,"):
                try:
                    self.clock.on_sync(int(line[5:]), db)
                except ValueError:
                    pass
                continue
            if line.startswith("ROLE,"):
                if line[5:].lower() != self.role:
                    log(f"{self.role}: server hub reports {line}; resending role")
                    os.write(self.fd, f"ROLE,{self.role.upper()}\n".encode())
                continue
            pkt = parse_pkt(line)
            hub = None if pkt else parse_hub(line)
            if pkt:
                self.clock.on_packet(self.sink(store), pkt, pkt[6], pkt[8], db)
            elif hub:
                self.clock.on_packet(self.sink(store_hub), hub, hub[11], 0, db)
            elif verbose or line.startswith("#"):
                log(f"{self.role}: {line}")


def send_pending_pings(db, receivers):
    """The dashboard queues ping requests in the DB; the logger owns the serial port, so it
    sends each pending one to every connected server hub as 'PING,<hub>,<ping id>'. The hub
    reports in immediately; that fresh HUB status is the 'response' the dashboard watches for."""
    pending = db.execute("SELECT id, hub_id FROM ping_requests WHERE sent_at IS NULL ORDER BY id").fetchall()
    if not pending:
        return
    connected = [r for r in receivers if r.fd is not None]
    if not connected:
        return                                       # no server hub up; leave them pending for next pass
    for req_id, hub_id in pending:
        ping_id = int.from_bytes(os.urandom(3), "big")
        line = f"PING,{hub_id},{ping_id}\n".encode()
        for r in connected:
            try:
                os.write(r.fd, line)
            except OSError:
                pass
        with db:
            db.execute("UPDATE ping_requests SET sent_at = ?, ping_id = ? WHERE id = ?",
                       (iso(time.time()), ping_id, req_id))
        log(f"ping -> {hub_id} (id {ping_id}) via {', '.join(r.role for r in connected)}")
    with db:
        db.execute("DELETE FROM ping_requests WHERE sent_at IS NOT NULL AND requested_at < ?",
                   (iso(time.time() - 86400),))


def cmd_run(args):
    db = open_db(args.db)
    log(f"database: {args.db}")
    receivers = [Receiver("primary", args.port)]
    if args.backup_port:
        receivers.append(Receiver("backup", args.backup_port))
    with db:
        db.execute(f"DELETE FROM receivers WHERE role NOT IN ({','.join('?' * len(receivers))})",
                   [r.role for r in receivers])
    next_open = 0
    next_ping = 0
    while True:
        if time.time() >= next_open:
            for r in receivers:
                if r.fd is None:
                    r.try_open(db)
            next_open = time.time() + 2
        if time.time() >= next_ping:
            send_pending_pings(db, receivers)
            next_ping = time.time() + 1
        fds = [r.fd for r in receivers if r.fd is not None]
        if fds:
            ready, _, _ = select.select(fds, [], [], 1.0)
        else:
            ready = []
            time.sleep(1)
        for r in receivers:
            if r.fd is None:
                continue
            try:
                r.poll(db, r.fd in ready, args.verbose)
            except OSError as e:
                r.close(db, e)
        Receiver.flush_held(db)


def cmd_status(args):
    db = open_db(args.db)
    rows = db.execute("""
        SELECT s.sensor_id, COALESCE(s.name, ''), s.last_seen,
               r.temp_c, r.humidity, r.rssi, r.battery_mv,
               (SELECT COUNT(*) FROM readings WHERE sensor_id = s.sensor_id)
        FROM sensors s
        JOIN readings r ON r.id = (SELECT MAX(id) FROM readings WHERE sensor_id = s.sensor_id)
        ORDER BY s.sensor_id""").fetchall()
    if not rows:
        print("No readings yet.")
    else:
        print_sensor_rows(rows)
    print_hubs(db)


def print_sensor_rows(rows):
    print(f"{'SENSOR':<16} {'NAME':<20} {'LAST SEEN (local)':<20} {'TEMP':>7} {'HUM':>6} {'RSSI':>5} {'BATTERY':>11} {'PKTS':>6}")
    for sid, name, last, t, h, rssi, mv, count in rows:
        local = datetime.fromisoformat(last).astimezone().strftime("%Y-%m-%d %H:%M:%S")
        print(f"{sid:<16} {name[:20]:<20} {local:<20} {t:>6.2f}C {h:>5.1f}% {rssi:>5.0f} {fmt_battery(mv):>11} {count:>6}")


def print_hubs(db):
    rows = db.execute("""
        SELECT h.hub_id, COALESCE(h.name, ''), h.last_seen, s.battery_mv, s.uptime_s,
               s.collected, s.delivered, s.queued, s.dropped, s.hops, s.rssi
        FROM hubs h
        JOIN hub_status s ON s.id = (SELECT MAX(id) FROM hub_status WHERE hub_id = h.hub_id)
        ORDER BY h.hub_id""").fetchall()
    if not rows:
        return
    print()
    print(f"{'YARD HUB':<20} {'NAME':<20} {'LAST SEEN (local)':<20} {'BATTERY':>11} {'UPTIME':>7} "
          f"{'COLLECTED':>9} {'DELIVERED':>9} {'QUEUED':>6} {'DROPPED':>7} {'HOPS':>4} {'RSSI':>5}")
    for hid, name, last, mv, up, col, dlv, q, drop, hops, rssi in rows:
        local = datetime.fromisoformat(last).astimezone().strftime("%Y-%m-%d %H:%M:%S")
        print(f"{hid:<20} {name[:20]:<20} {local:<20} {fmt_battery(mv):>11} {fmt_duration(up):>7} "
              f"{col:>9} {dlv:>9} {q:>6} {drop:>7} {hops:>4} {rssi:>5.0f}")


def cmd_recent(args):
    db = open_db(args.db)
    q = "SELECT received_at, sensor_id, seq, temp_c, humidity, rssi, snr, battery_mv FROM readings"
    params = []
    if args.sensor:
        q += " WHERE sensor_id = ?"
        params.append(args.sensor)
    q += " ORDER BY id DESC LIMIT ?"
    params.append(args.n)
    for at, sid, seq, t, h, rssi, snr, mv in reversed(db.execute(q, params).fetchall()):
        local = datetime.fromisoformat(at).astimezone().strftime("%Y-%m-%d %H:%M:%S")
        print(f"{local}  {sid}  #{seq:<6} {t:6.2f}C {h:5.1f}%  rssi={rssi:.0f} snr={snr:.1f}  batt={fmt_battery(mv)}")


def cmd_name(args):
    db = open_db(args.db)
    table, key, kind = ("hubs", "hub_id", "yard hub") if args.sensor.startswith("HR-") else ("sensors", "sensor_id", "sensor")
    with db:
        cur = db.execute(f"UPDATE {table} SET name = ?, location = COALESCE(?, location) WHERE {key} = ?",
                         (args.name, args.location, args.sensor))
    if cur.rowcount == 0:
        sys.exit(f"Unknown {kind} {args.sensor} (it must send at least one packet first)")
    print(f"{args.sensor} -> {args.name}")


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--db", default=DEFAULT_DB)
    sub = p.add_subparsers(dest="cmd", required=True)

    r = sub.add_parser("run", help="log packets from the server hub(s) forever")
    r.add_argument("--port", help=f"primary server hub's serial port (default: first match of {DEFAULT_PORT_GLOB})")
    r.add_argument("--backup-port", help="backup server hub's serial port (optional)")
    r.add_argument("-v", "--verbose", action="store_true", help="also print non-packet serial lines")
    r.set_defaults(func=cmd_run)

    sub.add_parser("status", help="latest reading per sensor").set_defaults(func=cmd_status)

    rc = sub.add_parser("recent", help="most recent readings")
    rc.add_argument("sensor", nargs="?")
    rc.add_argument("-n", type=int, default=20)
    rc.set_defaults(func=cmd_recent)

    n = sub.add_parser("name", help="give a sensor or yard hub (HR-...) a friendly name")
    n.add_argument("sensor")
    n.add_argument("name")
    n.add_argument("--location")
    n.set_defaults(func=cmd_name)

    args = p.parse_args()
    args.func(args)


if __name__ == "__main__":
    main()

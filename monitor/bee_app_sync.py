"""Optional link to Open Bee App (github.com/jedwardo-pb/open-bee-app): sensors and hubs <-> its /api/hive_devices.

Set BEE_APP_URL (the app's address) and HIVE_KEY (the same key the app was started with). Without BEE_APP_URL nothing is sent.
RFID tags are assigned in the flasher. A sensor on a hive goes by that hive's nickname in the app; the answer carries the current name.
"""
import json
import os
import sqlite3
import threading
import time
import urllib.request

URL = os.environ.get("BEE_APP_URL", "").rstrip("/")
KEY = os.environ.get("HIVE_KEY", "")
ON = bool(URL)
TABLES = (("sensors", "sensor_id"), ("hubs", "hub_id"))
_lock = threading.Lock()


def _call(body=None):
    req = urllib.request.Request(URL + "/api/hive_devices", None if body is None else json.dumps(body).encode(),
                                 {"Content-Type": "application/json", "X-Hive-Key": KEY})
    with urllib.request.urlopen(req, timeout=15) as r:
        return json.load(r)


def _db(path):
    db = sqlite3.connect(path, timeout=10)
    db.execute("PRAGMA busy_timeout=10000")
    return db


def ensure_columns(path):
    """Add the tag / app columns to a database made before they existed."""
    db = _db(path)
    try:
        with db:
            db.execute("BEGIN IMMEDIATE")  # the monitor and the flasher may start at the same moment
            for t, extra in (("sensors", "pcb"), ("hubs", "board")):
                have = {r[1] for r in db.execute(f"PRAGMA table_info({t})")}
                for col, typ in (("comment", "TEXT"), ("rfid_uid", "TEXT"), ("rfid_at", "TEXT"), ("app_synced", "INTEGER"), ("app_note", "TEXT"), (extra, "TEXT")):
                    if have and col not in have:
                        db.execute(f"ALTER TABLE {t} ADD COLUMN {col} {typ}")
    finally:
        db.close()


def sync(path):
    """Send every sensor and hub, write back names and the ✓. Returns (number saved in the Bee App, note)."""
    if not ON:
        return 0, "BEE_APP_URL is not set"
    with _lock:
        ensure_columns(path)
        db = _db(path)
        try:
            rows = [(t, k, *r) for t, k in TABLES for r in db.execute(f"SELECT {k}, rfid_uid, name, comment FROM {t}")]
        finally:
            db.close()
        if not rows:
            return 0, "nothing to sync"
        try:
            ans = _call({"devices": [{"device_id": did, "rfid_uid": tag, "name": name, "comment": com} for _, _, did, tag, name, com in rows]})
            got = ans["devices"]
        except Exception as e:  # Bee App down or being updated: the next round catches up
            return 0, f"Bee App not reachable, will retry ({type(e).__name__})"
        n = 0
        db = _db(path)
        try:
            with db:
                for t, k, did, tag, name, com in rows:
                    a = got.get(did) or {"ok": False, "note": "no answer from the Bee App"}
                    ok, new = bool(a.get("ok")), a.get("name")
                    if new and new != name:  # only over the name we sent: one typed meanwhile goes up next round
                        db.execute(f"UPDATE {t} SET name = ? WHERE {k} = ? AND name IS ?", (new, did, name))
                    note = a.get("note") or (f"on {a['hive']}" + (f", {a['yard']}" if a.get("yard") else "") if a.get("hive") else "saved in the Bee App")
                    # a tag or comment changed meanwhile stays pending
                    db.execute(f"UPDATE {t} SET app_synced = ?, app_note = ? WHERE {k} = ? AND rfid_uid IS ? AND comment IS ?",
                               (1 if ok else 0, note, did, tag, com))
                    n += ok
        finally:
            db.close()
        return n, "synced"


def every(seconds, fn):
    """Run fn now and then every so many seconds, in the background."""
    def loop():
        while True:
            try:
                fn()
            except Exception as e:
                print(f"[!] Bee App sync: {type(e).__name__}: {e}", flush=True)
            time.sleep(seconds)
    threading.Thread(target=loop, daemon=True).start()


class HubYards:
    """The yards under each hub, for the hive monitor. Kept in a small file so they still show when the Bee App can't be reached."""
    def __init__(self, path):
        self.path, self.yards = path, {}
        try:
            with open(path) as f:
                self.yards = json.load(f)
        except (OSError, ValueError):
            pass

    def refresh(self):
        y = _call()["hub_yards"]
        if y != self.yards:
            self.yards = y
            with open(self.path + ".tmp", "w") as f:
                json.dump(y, f)
            os.replace(self.path + ".tmp", self.path)

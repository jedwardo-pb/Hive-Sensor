#!/usr/bin/env python3
"""Hive device flasher: put firmware on a sensor or yard hub, read its ID, tie it to an RFID tag.

  python3 flasher/hive_flasher.py        then open http://localhost:8044

  Sensors: any ESP32-S3 board on a CP210x USB chip, such as the Heltec Wireless Stick Lite V3. ID = HS-<MAC>.
  Hubs:    the boards in HUB_BOARDS below. ID = HR-<MAC>, read with esptool.

Your own firmware files go in flasher/firmware/ (see its README). Tags are read by any scanner that types like a keyboard.
Names, comments and tags are kept in the same database the hive monitor reads. Listens on 127.0.0.1 only.
"""
import glob, json, os, re, sqlite3, subprocess, sys, threading, time, urllib.parse, urllib.request
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import urlparse, parse_qs

try:
    import serial  # pyserial, installed with esptool
    HAVE_SERIAL = True
except ImportError:
    HAVE_SERIAL = False

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(os.path.dirname(HERE), "monitor"))
from hive_logger import DEFAULT_DB as HIVE_DB, open_db  # noqa: E402
import bee_app_sync as _app  # noqa: E402

FIRMWARE_DIR = os.path.expanduser(os.environ.get("FIRMWARE_DIR", os.path.join(HERE, "firmware")))
PORT = int(os.environ.get("PORT", "8044"))
HS_RE = re.compile(rb"HS-([0-9A-Fa-f]{12})")


def sensor_images():
    """{variant: file} for every firmware/sensor-<variant>.bin (full images, written at address 0)."""
    return {os.path.basename(p)[7:-4]: p for p in sorted(glob.glob(os.path.join(FIRMWARE_DIR, "sensor-*.bin"))) if not p.endswith(".ota.bin")}


# port_kind: "usb" = CP210x chip (/dev/ttyUSB*), "acm" = the ESP32-S3's own USB (/dev/ttyACM*)
HUB_BOARDS = {
    "v3": {"name": "Heltec Stick Lite V3", "port_kind": "usb"},
    "v4": {"name": "Heltec WiFi LoRa 32 V4", "port_kind": "acm"},
    "tbeam": {"name": "LilyGO T-Beam Supreme", "port_kind": "acm"},
    "v3gw": {"name": "Heltec WiFi LoRa 32 V3 (WiFi gateway)", "port_kind": "usb"},
    "v4gw": {"name": "Heltec WiFi LoRa 32 V4 (WiFi gateway)", "port_kind": "acm"},
}


def hub_image(board):
    return os.path.join(FIRMWARE_DIR, f"hub-{board}.bin")


DEFAULT_BOARD = "v3"
MAC_RE = re.compile(r"MAC:\s*([0-9A-Fa-f]{2}(?::[0-9A-Fa-f]{2}){5})")

# --- Schedule & OTA --------------------------------------------------------
# For WiFi gateways whose firmware runs an admin page on port 80 (flasher/README.md lists its addresses). The day / night
# schedule and a new sensor firmware are handed to the gateway, and it passes them on to its sensors.
HUB_TARGETS_SAVE = os.path.join(os.path.dirname(os.path.abspath(HIVE_DB)), "gateways.json")


def sensor_fw_version():
    """The text in firmware/sensor-version.txt, sent along with an over-the-air update."""
    try:
        with open(os.path.join(FIRMWARE_DIR, "sensor-version.txt")) as f:
            return f.read().strip()[:20] or "?"
    except OSError:
        return "?"

def sensor_ota_image(variant):
    """The app-only image for over-the-air updates: firmware/sensor-<variant>.ota.bin"""
    return os.path.join(FIRMWARE_DIR, f"sensor-{variant}.ota.bin") if variant in sensor_images() else ""

def load_targets():
    try:
        with open(HUB_TARGETS_SAVE) as f:
            return json.load(f)
    except Exception:
        return []

def save_targets(t):
    tmp = HUB_TARGETS_SAVE + ".tmp"
    with open(tmp, "w") as f:
        json.dump(t, f, indent=2)
    os.replace(tmp, HUB_TARGETS_SAVE)

def _hub_url(host, path):
    host = host.strip()
    if not host.startswith("http"):
        host = "http://" + host
    return host.rstrip("/") + path

def hub_admin_status(host, timeout=4):
    """GET /admin/status -> dict of the gateway's cadence/staged-fw/clock."""
    try:
        with urllib.request.urlopen(_hub_url(host, "/admin/status"), timeout=timeout) as r:
            body = r.read().decode("utf-8", "replace").strip()
        d = {}
        for tok in body.split():
            if "=" in tok:
                k, v = tok.split("=", 1); d[k] = v
        d["_ok"] = True
        return d
    except Exception as e:
        return {"_ok": False, "_err": str(e)}

def hub_push_config(host, day=None, night=None, sensor_id=None, timeout=5):
    q = []
    if sensor_id: q.append("id=" + urllib.parse.quote(sensor_id))
    if day:   q.append("day=" + str(int(day)))
    if night: q.append("night=" + str(int(night)))
    url = _hub_url(host, "/admin/config") + ("?" + "&".join(q) if q else "")
    req = urllib.request.Request(url, data=b"", method="POST")
    with urllib.request.urlopen(req, timeout=timeout) as r:
        return r.read().decode("utf-8", "replace").strip()

def hub_clear_fw(host, timeout=5):
    req = urllib.request.Request(_hub_url(host, "/admin/fw/clear"), data=b"", method="POST")
    with urllib.request.urlopen(req, timeout=timeout) as r:
        return r.read().decode("utf-8", "replace").strip()

def hub_push_firmware(host, variant, version, binpath, timeout=120):
    """Multipart-upload the sensor app image to the gateway's /admin/fw."""
    with open(binpath, "rb") as f:
        data = f.read()
    boundary = "----hivefw" + hex(int(time.time()))[2:]
    pre = (f"--{boundary}\r\n"
           f'Content-Disposition: form-data; name="image"; filename="fw.bin"\r\n'
           f"Content-Type: application/octet-stream\r\n\r\n").encode()
    post = f"\r\n--{boundary}--\r\n".encode()
    body = pre + data + post
    url = (_hub_url(host, "/admin/fw") +
           f"?variant={urllib.parse.quote(variant)}&version={urllib.parse.quote(version)}")
    req = urllib.request.Request(url, data=body, method="POST")
    req.add_header("Content-Type", f"multipart/form-data; boundary={boundary}")
    with urllib.request.urlopen(req, timeout=timeout) as r:
        return r.read().decode("utf-8", "replace").strip()

_OTA_CACHE = {}          # host -> (ts, status dict), so the UI poll doesn't hammer the hubs
def ota_snapshot():
    ver = sensor_fw_version()
    variants = {}
    for v in sensor_images():
        img = sensor_ota_image(v)
        variants[v] = {"ok": bool(img) and os.path.exists(img),
                       "size": os.path.getsize(img) if img and os.path.exists(img) else 0}
    out = []
    now = time.time()
    for t in load_targets():
        host = t.get("host", "")
        cached = _OTA_CACHE.get(host)
        if not cached or now - cached[0] > 4:
            cached = (now, hub_admin_status(host))
            _OTA_CACHE[host] = cached
        out.append({"host": host, "label": t.get("label", ""), "status": cached[1]})
    return {"version": ver, "variants": variants, "targets": out}


# ===========================================================================
# Hardware helpers
# ===========================================================================
def _realpath_first(patterns):
    for pat in patterns:
        for link in sorted(glob.glob(pat)):
            try:
                return os.path.realpath(link)
            except Exception:
                pass
    return None


def find_stick_port():
    """Heltec stick / CP2102 -> /dev/ttyUSB*."""
    p = _realpath_first(["/dev/serial/by-id/*CP2102*", "/dev/serial/by-id/*CP210*"])
    if p:
        return p
    cands = sorted(glob.glob("/dev/ttyUSB*"))
    return cands[0] if cands else None


def find_native_port():
    """Native-USB ESP32-S3 (V4 / T-Beam) -> /dev/ttyACM*."""
    p = _realpath_first(["/dev/serial/by-id/*USB_JTAG*",
                         "/dev/serial/by-id/*Espressif*"])
    if p:
        return p
    cands = sorted(glob.glob("/dev/ttyACM*"))
    return cands[0] if cands else None


def find_hub_port(board):
    return find_stick_port() if HUB_BOARDS[board]["port_kind"] == "usb" else find_native_port()


def _flash_cmd(port, img):
    return [sys.executable, "-m", "esptool", "--chip", "esp32s3",
            "--port", port, "--baud", "460800", "write-flash", "0x0", img]


def _run_flash(port, img):
    """Flash a merged image at 0x0. Returns (ok, log_text)."""
    if not img or not os.path.exists(img):
        return False, f"firmware file not found:\n  {img or FIRMWARE_DIR + '/sensor-<name>.bin'}"
    try:
        r = subprocess.run(_flash_cmd(port, img), capture_output=True,
                           text=True, timeout=240)
        ok = (r.returncode == 0)
        log = (r.stdout or "") + (r.stderr or "")
        tail = "\n".join([l for l in log.splitlines()
                          if any(k in l for k in ("MAC:", "Writing", "Wrote",
                                                  "Verifying", "Hash", "error",
                                                  "Error", "Fatal", "Compressed"))][-14:])
        return ok, tail or log[-800:]
    except subprocess.TimeoutExpired:
        return False, "flash timed out after 240 s"
    except Exception as e:
        return False, f"flash failed: {e}"


def read_banner_id(port, settle=9.0):
    """Reset the board and read HS-<MAC> from the sensor firmware's serial banner.
    Returns (sensor_id or None, raw_excerpt)."""
    if not HAVE_SERIAL:
        return None, "pyserial not available"
    try:
        p = serial.Serial(port, 115200, timeout=0.2)
    except Exception as e:
        return None, f"cannot open {port}: {e}"
    try:
        p.dtr = False
        p.rts = True; time.sleep(0.1); p.rts = False      # pulse EN -> reset
        time.sleep(0.2)
        t0 = time.time()
        while time.time() - t0 < 1.5:
            p.write(b"bench\r\n"); time.sleep(0.2)         # keep it awake + print id
        buf = b""
        end = time.time() + settle
        while time.time() < end:
            data = p.read(512)
            if data:
                buf += data
                m = HS_RE.search(buf)
                if m:
                    sid = "HS-" + m.group(1).decode().upper()
                    return sid, buf.decode("utf-8", "replace")[-600:]
        return None, buf.decode("utf-8", "replace")[-600:]
    finally:
        try: p.close()
        except Exception: pass


def read_sensor_id(port):
    """HS-<MAC> from the firmware's serial output, else from the chip itself."""
    sid, excerpt = read_banner_id(port)
    if sid:
        return sid, excerpt
    mac, log = read_hub_id(port)
    return ("HS-" + mac[3:] if mac else None), log or excerpt


def read_hub_id(port):
    """Read HR-<MAC> with `esptool read-mac` (works on every board type, and on
    the native-USB boards whose boot banner is eaten by USB-CDC). Also doubles
    as a liveness/connection check. Returns (hub_id or None, excerpt)."""
    cmd = [sys.executable, "-m", "esptool", "--chip", "esp32s3",
           "--port", port, "read-mac"]
    try:
        r = subprocess.run(cmd, capture_output=True, text=True, timeout=60)
    except subprocess.TimeoutExpired:
        return None, "read-mac timed out after 60 s"
    except Exception as e:
        return None, f"read-mac failed: {e}"
    log = (r.stdout or "") + (r.stderr or "")
    m = MAC_RE.search(log)
    excerpt = "\n".join([l for l in log.splitlines()
                         if any(k in l for k in ("MAC", "Chip", "error", "Error",
                                                 "Fatal", "Serial", "Connecting"))][-10:])
    if m:
        return "HR-" + m.group(1).replace(":", "").upper(), excerpt or log[-400:]
    return None, excerpt or log[-400:]


# ===========================================================================
# Open Bee App (optional, monitor/bee_app_sync.py)
# ===========================================================================
def app_sync():
    """Sync every sensor and hub with the Bee App now. Returns (saved, note)."""
    return _app.sync(HIVE_DB)

def app_status():
    """(reachable, note) for the light at the top of the page."""
    if not _app.ON:
        return False, "BEE_APP_URL is not set"
    try:
        _app._call()
        return True, "reachable"
    except Exception as e:
        return False, f"{type(e).__name__}: {e}"

def app_sync_soon():
    """After a tag or an edit: sync in the background, the page shows the check mark when it is saved."""
    if not _app.ON:
        return
    def work():
        try:
            app_sync()
        except Exception as e:
            print(f"[!] Bee App sync: {type(e).__name__}: {e}", flush=True)
    threading.Thread(target=work, daemon=True).start()


# ===========================================================================
# Provisioner base — the common flash -> read-id -> tag -> save flow
# ===========================================================================
class BaseProvisioner:
    kind = "device"          # "sensor" | "hub"
    id_prefix = ""           # "HS-" | "HR-"

    def __init__(self):
        self.lock = threading.Lock()
        self.state = "IDLE"      # IDLE -> FLASHING -> READING -> TAGGING -> IDLE
        self.port = None
        self.device_id = None
        self.label = ""
        self.comment = ""
        self.message = "Plug in a board, then Flash or Read ID."
        self.flash_log = ""
        self.detected = None
        self.busy = False
        self.records = {}        # uid -> record
        self.load()

    # --- persistence (shared SQLite store; the hive monitor reads the same rows) ---
    def _db(self):
        conn = sqlite3.connect(HIVE_DB, timeout=5)
        conn.execute("PRAGMA busy_timeout=5000")
        return conn

    def _extra_key(self):  return "pcb" if self.kind == "sensor" else "board"

    def load(self):
        """Rebuild the in-memory record cache from the shared DB (rows carrying an RFID tag)."""
        recs, tbl, idk, ex = {}, self._list_key(), self._id_key(), self._extra_key()
        try:
            db = self._db()
            try:
                for did, uid, name, comment, rat, pbs, pbn, exv in db.execute(
                        f"SELECT {idk}, rfid_uid, name, comment, rfid_at, app_synced, app_note, {ex} "
                        f"FROM {tbl} WHERE rfid_uid IS NOT NULL AND rfid_uid != ''"):
                    recs[uid] = self._row_to_record(did, uid, name, comment, rat, pbs, pbn, exv)
            finally:
                db.close()
        except Exception as e:
            print(f"[!] provisioning DB load failed: {e}", flush=True)
        self.records = recs

    def _row_to_record(self, did, uid, name, comment, rat, pbs, pbn, exv):
        rec = {"uid": uid, self._id_key(): did, "label": name or "", "comment": comment or "",
               "assigned_at": rat or "", "app_synced": bool(pbs), "app_note": pbn or "",
               self._extra_key(): exv or ""}
        if self.kind == "hub":
            rec["board_name"] = HUB_BOARDS.get(exv, {}).get("name", "") if exv else ""
        return rec

    def _list_key(self):   return self.kind + "s"      # "sensors" / "hubs"  (also the table names)
    def _id_key(self):     return self.kind + "_id"     # "sensor_id" / "hub_id"

    # --- async worker ---
    def _run_async(self, fn):
        if self.busy:
            return
        self.busy = True
        threading.Thread(target=fn, daemon=True).start()

    def _set(self, **kw):
        with self.lock:
            for k, v in kw.items():
                setattr(self, k, v)

    # --- subclasses implement the hardware specifics ---
    def _find_port(self):            raise NotImplementedError
    def _do_flash_image(self, port): raise NotImplementedError   # (ok, log)
    def _do_read_id(self, port):     raise NotImplementedError   # (id, excerpt)

    # --- flows ---
    def do_flash(self):
        def work():
            try:
                port = self._find_port()
                if not port:
                    self._set(message="No board found — plug one in over USB.", state="IDLE")
                    return
                self._set(port=port, state="FLASHING",
                          message=f"Flashing firmware to {port} …")
                ok, log = self._do_flash_image(port)
                self._set(flash_log=log)
                if not ok:
                    self._set(state="IDLE", message="Flash FAILED — see log below.")
                    return
                self._set(state="READING", message="Flashed. Reading ID …")
                self._read_id_into_state(port)
            finally:
                self.busy = False
        self._run_async(work)

    def do_read_only(self):
        def work():
            try:
                port = self._find_port()
                if not port:
                    self._set(message="No board found — plug one in over USB.", state="IDLE")
                    return
                self._set(port=port, state="READING", message="Reading ID (no reflash) …")
                self._read_id_into_state(port)
            finally:
                self.busy = False
        self._run_async(work)

    def _read_id_into_state(self, port):
        did, excerpt = self._do_read_id(port)
        if not did:
            self._set(state="IDLE",
                      message="Could not read an ID. Check the cable / board type / try again.",
                      flash_log=excerpt)
            return
        with self.lock:
            self.device_id = did
            self.state = "TAGGING"
            self.flash_log = excerpt or self.flash_log
            existing = next((r for r in self.records.values()
                             if r[self._id_key()] == did), None)
            if existing:
                self.message = (f"{did} is already tagged → {existing['uid']}. "
                                f"Scan a tag to RE-assign, or Skip.")
            else:
                self.message = f"{did} ready. Scan its RFID tag now."

    def _commit_tag(self, uid):
        """Assign uid to the current device_id. Call with self.lock held and
        state == TAGGING. Returns True if committed, False if the tag already
        belongs to a different device."""
        tbl, idk, ex = self._list_key(), self._id_key(), self._extra_key()
        extra_val = self.pcb if self.kind == "sensor" else self.board
        at = time.strftime("%Y-%m-%dT%H:%M:%S")
        try:
            db = self._db()
            try:
                row = db.execute(f"SELECT {idk} FROM {tbl} WHERE rfid_uid = ?", (uid,)).fetchone()
                if row and row[0] != self.device_id:
                    self.message = (f"⚠ Tag {uid} already belongs to {row[0]}. "
                                    f"Use another tag or Skip.")
                    return False
                with db:
                    # a board never heard yet has no row; both times are NOT NULL, '' shows as "never"
                    db.execute(f"INSERT OR IGNORE INTO {tbl} ({idk}, first_seen, last_seen) VALUES (?, ?, '')",
                               (self.device_id, time.strftime("%Y-%m-%dT%H:%M:%S+00:00", time.gmtime())))
                    if self.label:                      # only set the nickname if one was typed
                        db.execute(f"UPDATE {tbl} SET name = ? WHERE {idk} = ?", (self.label, self.device_id))
                    if self.comment:
                        db.execute(f"UPDATE {tbl} SET comment = ? WHERE {idk} = ?", (self.comment, self.device_id))
                    cur = db.execute(f"UPDATE {tbl} SET rfid_uid = ?, rfid_at = ?, app_synced = 0, app_note = ?, {ex} = ? "
                                     f"WHERE {idk} = ?",
                                     (uid, at, "waiting to sync", extra_val, self.device_id))
                    if cur.rowcount != 1:
                        raise RuntimeError("the tag was not stored")
            finally:
                db.close()
        except Exception as e:
            self.message = f"⚠ Could not save tag to the shared DB: {e}"
            return False
        self.load()
        self.message = f"✓ {self.device_id} ← tag {uid}. {'Sending to the Bee App.' if _app.ON else 'Saved.'}"
        app_sync_soon()
        return True

    def scan(self, uid):
        """A tag typed by a keyboard-style scanner."""
        uid = (uid or "").strip()
        with self.lock:
            if not uid:
                return
            self.detected = uid
            if self.state != "TAGGING":
                self.message = f"Scanned {uid} — flash or read a device ID first."
                return
            if not self._commit_tag(uid):
                return
            self.state = "IDLE"
            self.device_id = None
            self.label = ""
            self.comment = ""

    def skip(self):
        with self.lock:
            if self.state == "TAGGING":
                self.state = "IDLE"
                self.device_id = None
                self.message = "Skipped. Ready for the next board."

    def set_label(self, label):
        with self.lock:
            self.label = label.strip()[:80]

    def set_comment(self, comment):
        with self.lock:
            self.comment = comment.strip()[:200]

    def update_record(self, uid, field, value):
        """Edit a saved device's nickname/comment in the shared DB, keyed by RFID uid.
        'label' maps to the shared `name` (nickname) column so both dashboards agree."""
        if field not in ("label", "comment"):
            return
        col = "name" if field == "label" else "comment"
        cap = 80 if field == "label" else 200
        val = (value or "").strip()[:cap] or None
        tbl = self._list_key()
        with self.lock:
            try:
                db = self._db()
                try:
                    with db:
                        db.execute(f"UPDATE {tbl} SET {col} = ?, app_synced = 0, app_note = 'waiting to sync' WHERE rfid_uid = ?", (val, uid))
                finally:
                    db.close()
            except Exception as e:
                print(f"[!] update_record failed: {e}", flush=True)
            self.load()
        app_sync_soon()

    def sync_pending(self):
        def work():
            try:
                n, note = app_sync()
                self.load()
                self._set(message=f"{n} sensors and hubs saved in the Bee App." if n else f"Bee App: {note}")
            finally:
                self.busy = False
        self._run_async(work)

    def snapshot(self):
        with self.lock:
            self.load()                        # pull the latest shared state from the DB
            recs = sorted(self.records.values(),
                          key=lambda r: r.get("assigned_at", ""), reverse=True)
            return {
                "state": self.state, "port": self.port or self._find_port(),
                "device_id": self.device_id, "label": self.label,
                "comment": self.comment,
                "message": self.message, "detected": self.detected,
                "busy": self.busy, "flash_log": self.flash_log,
                "count": len(self.records),
                "pending": sum(1 for r in self.records.values() if not r.get("app_synced")),
                "records": recs[:50],
                "id_key": self._id_key(),
            }


# ===========================================================================
# Sensor provisioner  (Heltec Wireless Stick Lite V3, CP2102)
# ===========================================================================
class SensorProvisioner(BaseProvisioner):
    kind = "sensor"
    id_prefix = "HS-"

    def __init__(self):
        self.pcb = next(iter(sensor_images()), "")
        super().__init__()
        self.message = "Plug in a sensor board, choose its firmware, then Flash or Read ID."

    def _find_port(self):
        return find_stick_port()

    def _do_flash_image(self, port):
        return _run_flash(port, sensor_images().get(self.pcb))

    def _do_read_id(self, port):
        return read_sensor_id(port)

    def set_pcb(self, pcb):
        with self.lock:
            if pcb in sensor_images():
                self.pcb = pcb
                self.message = f"Firmware set to {pcb}."

    def snapshot(self):
        s = super().snapshot()
        s["pcbs"] = list(sensor_images())
        if self.pcb not in s["pcbs"]:
            self.pcb = s["pcbs"][0] if s["pcbs"] else ""
        s["pcb"] = self.pcb
        return s


# ===========================================================================
# Hub provisioner  (V3 stick / V4 / T-Beam yard hubs)
# ===========================================================================
class HubProvisioner(BaseProvisioner):
    kind = "hub"
    id_prefix = "HR-"

    def __init__(self):
        self.board = DEFAULT_BOARD
        super().__init__()
        self.message = "Pick the hub board type, plug it in, then Flash or Read ID."

    def _find_port(self):
        return find_hub_port(self.board)

    def _do_flash_image(self, port):
        return _run_flash(port, hub_image(self.board))

    def _do_read_id(self, port):
        return read_hub_id(port)

    def set_board(self, board):
        with self.lock:
            if board in HUB_BOARDS:
                self.board = board
                self.message = f"Board set to {HUB_BOARDS[board]['name']}."

    def snapshot(self):
        s = super().snapshot()
        s["board"] = self.board
        s["board_name"] = HUB_BOARDS[self.board]["name"]
        s["fw_ready"] = os.path.exists(hub_image(self.board))
        return s


open_db(HIVE_DB).close()     # makes the tables on a new computer
_app.ensure_columns(HIVE_DB)
SENSOR = SensorProvisioner()
HUB = HubProvisioner()
ACTIVE = "sensor"            # which tab a scanned tag goes to


# ===========================================================================
# Web UI
# ===========================================================================
PAGE = r"""<!doctype html><html><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>Format Hive Devices</title><style>
:root{--bg:#0f1115;--card:#1a1d24;--ink:#e8eaed;--mut:#9aa0aa;--ok:#39d98a;--warn:#ffcc55;--accent:#f0b429;--line:#2a2e37;--bad:#ff8080;--hub:#5aa9ff}
*{box-sizing:border-box}body{margin:0;font:16px/1.45 system-ui,Segoe UI,Roboto,sans-serif;background:var(--bg);color:var(--ink)}
.wrap{max-width:900px;margin:0 auto;padding:18px 16px 70px}
h1{font-size:19px;margin:2px 0}.sub{color:var(--mut);font-size:13px;margin-bottom:14px}
.tabs{display:flex;gap:8px;margin-bottom:14px}
.tab{flex:0 0 auto;padding:9px 18px;border:1px solid var(--line);border-radius:10px 10px 0 0;background:#15181e;color:var(--mut);cursor:pointer;font-weight:600}
.tab.active{color:#1a1200;background:var(--accent);border-color:var(--accent)}
.tab.hub.active{color:#001326;background:var(--hub);border-color:var(--hub)}
.tab.ota.active{color:#00210f;background:var(--ok);border-color:var(--ok)}
button.primary.ota{background:var(--ok);color:#00210f;border-color:var(--ok);font-weight:700}
.tgt{border:1px solid var(--line);border-radius:10px;padding:10px 12px;margin:8px 0}
.tgt h4{margin:0 0 4px}.kv{font-size:12px;color:var(--mut)}.kv b{color:var(--ink)}
.card{background:var(--card);border:1px solid var(--line);border-radius:14px;padding:18px;margin-bottom:14px}
.row{display:flex;gap:10px;flex-wrap:wrap;align-items:center}
.prompt{font-size:21px;font-weight:650;margin:4px 0}
.status{min-height:22px;font-size:15px;margin:6px 0}.ok{color:var(--ok)}.warn{color:var(--warn)}.bad{color:var(--bad)}
.sid{font-family:ui-monospace,Menlo,Consolas,monospace;font-size:22px;color:var(--accent);font-weight:700}
.sid.hub{color:var(--hub)}
.uid{font-family:ui-monospace,Menlo,Consolas,monospace;color:#9ecbff}
td.edit{cursor:text;border-bottom:1px dashed #30363d;min-width:90px}
td.edit:hover{background:#161b22}
td.edit:focus{outline:1px solid #58a6ff;background:#0d1117;border-radius:3px}
td.edit:empty::before{content:'+ add';color:var(--mut);font-size:12px}
.pill{font-size:12px;padding:3px 9px;border-radius:999px;border:1px solid var(--line);color:var(--mut)}
.pill.good{color:var(--ok);border-color:#2c5}.pill.bad{color:var(--bad);border-color:#633}
button{background:#232732;color:var(--ink);border:1px solid var(--line);border-radius:10px;padding:10px 15px;font-size:14px;cursor:pointer}
button:hover{border-color:var(--accent)}button.primary{background:var(--accent);color:#1a1200;border-color:var(--accent);font-weight:700}
button.primary.hub{background:var(--hub);color:#001326;border-color:var(--hub)}
button:disabled{opacity:.4;cursor:not-allowed}
input,select{background:#15181e;color:var(--ink);border:1px solid var(--line);border-radius:8px;padding:8px 10px;font-size:14px}
table{width:100%;border-collapse:collapse;font-size:13px}th,td{text-align:left;padding:6px 8px;border-bottom:1px solid var(--line)}
th{color:var(--mut);font-weight:600}.mono{font-family:ui-monospace,Menlo,Consolas,monospace}
pre{background:#0b0d11;border:1px solid var(--line);border-radius:8px;padding:10px;font-size:12px;overflow:auto;max-height:160px;color:#bcd}
.step{display:flex;align-items:center;gap:8px;margin:2px 0;color:var(--mut);font-size:13px}
.step b{color:var(--ink)}.step.active{color:var(--accent)}
.hide{display:none}
.note{font-size:12px;color:var(--mut);margin-top:8px}
</style></head><body><div class="wrap">
<h1>🐝 Format Hive Devices</h1>
<div class="sub">Flash firmware · read the device ID · tag it with RFID · name it</div>

<div class="tabs">
  <div class="tab active" id="tab-sensor" onclick="setTab('sensor')">Sensors</div>
  <div class="tab hub" id="tab-hub" onclick="setTab('hub')">Hubs</div>
  <div class="tab ota" id="tab-ota" onclick="setTab('ota')">Schedule &amp; OTA</div>
</div>

<!-- ============ SENSOR TAB ============ -->
<div id="pane-sensor">
  <div class="card">
    <div class="row" style="justify-content:space-between">
      <div class="row">
        <label>Firmware:
          <select id="pcb" onchange="setpcb(this.value)"></select></label>
        <span class="pill" id="s_portpill">port…</span>
      </div>
      <div class="row">
        <span class="pill app hide" id="apppill">Bee App…</span>
      </div>
    </div>
  </div>
  <div class="card">
    <div class="prompt" id="s_prompt">—</div>
    <div class="status" id="s_msg">&nbsp;</div>
    <div class="row"><div>Sensor: <span class="sid" id="s_sid">—</span></div></div>
    <div class="row" style="margin-top:10px">
      <label>Nickname: <input id="s_label" placeholder="e.g. Hive 3"
        oninput="setlabel('sensor',this.value)" style="width:220px"></label>
      <label>Comment: <input id="s_comment" placeholder="notes about this sensor"
        oninput="setcomment('sensor',this.value)" style="width:300px"></label>
    </div>
    <div class="row" style="margin-top:12px">
      <button class="primary" id="s_btnflash" onclick="act('sensor','flash')">⚡ Flash &amp; format</button>
      <button id="s_btnread" onclick="act('sensor','read')">Read ID only (skip flash)</button>
      <button id="s_btnskip" onclick="act('sensor','skip')">Skip / cancel</button>
    </div>
    <div class="row" style="margin-top:12px;color:var(--mut);font-size:13px">
      <div class="step" id="s_s1">1 · Flash firmware</div><span>→</span>
      <div class="step" id="s_s2">2 · Read HS-id</div><span>→</span>
      <div class="step" id="s_s3">3 · Scan RFID tag</div>
    </div>
    <div id="s_logwrap" style="margin-top:12px;display:none"><pre id="s_log"></pre></div>
  </div>
  <div class="card">
    <div class="row" style="justify-content:space-between">
      <b>Registered sensors (<span id="s_count">0</span>)</b>
      <button class="app hide" onclick="act('sensor','sync')">Send waiting ones to the Bee App (<span id="s_pending">0</span>)</button>
    </div>
    <table><thead><tr><th>Sensor ID</th><th>RFID UID</th><th>Nickname</th><th>Comment</th><th>Firmware</th><th class="app hide">Bee App</th><th>When</th></tr></thead>
    <tbody id="s_rows"></tbody></table>
  </div>
</div>

<!-- ============ HUB TAB ============ -->
<div id="pane-hub" class="hide">
  <div class="card">
    <div class="row" style="justify-content:space-between">
      <div class="row">
        <label>Hub board:
          <select id="board" onchange="setboard(this.value)">
            <option value="v3">Heltec Stick Lite V3</option>
            <option value="v4">Heltec WiFi LoRa 32 V4</option>
            <option value="tbeam">LilyGO T-Beam Supreme</option>
            <option value="v3gw">Heltec WiFi LoRa 32 V3 (WiFi gateway)</option>
            <option value="v4gw">Heltec WiFi LoRa 32 V4 (WiFi gateway)</option>
          </select></label>
        <span class="pill" id="h_portpill">port…</span>
        <span class="pill" id="h_fwpill">fw…</span>
      </div>
    </div>
  </div>
  <div class="card">
    <div class="prompt" id="h_prompt">—</div>
    <div class="status" id="h_msg">&nbsp;</div>
    <div class="row"><div>Hub: <span class="sid hub" id="h_sid">—</span></div></div>
    <div class="row" style="margin-top:10px">
      <label>Nickname: <input id="h_label" placeholder="e.g. North yard hub"
        oninput="setlabel('hub',this.value)" style="width:280px"></label>
      <label>Comment: <input id="h_comment" placeholder="notes about this hub"
        oninput="setcomment('hub',this.value)" style="width:300px"></label>
    </div>
    <div class="row" style="margin-top:12px">
      <button class="primary hub" id="h_btnflash" onclick="act('hub','flash')">⚡ Flash &amp; format</button>
      <button id="h_btnread" onclick="act('hub','read')">Read ID only (skip flash)</button>
      <button id="h_btnskip" onclick="act('hub','skip')">Skip / cancel</button>
    </div>
    <div class="row" style="margin-top:12px;color:var(--mut);font-size:13px">
      <div class="step" id="h_s1">1 · Flash firmware</div><span>→</span>
      <div class="step" id="h_s2">2 · Read HR-id</div><span>→</span>
      <div class="step" id="h_s3">3 · Scan RFID tag</div>
    </div>
    <div class="note" id="h_note"></div>
    <div id="h_logwrap" style="margin-top:12px;display:none"><pre id="h_log"></pre></div>
  </div>
  <div class="card">
    <div class="row" style="justify-content:space-between">
      <b>Registered hubs (<span id="h_count">0</span>)</b>
      <button class="app hide" onclick="act('hub','sync')">Send waiting ones to the Bee App (<span id="h_pending">0</span>)</button>
    </div>
    <table><thead><tr><th>Hub ID</th><th>RFID UID</th><th>Nickname</th><th>Comment</th><th>Board</th><th class="app hide">Bee App</th><th>When</th></tr></thead>
    <tbody id="h_rows"></tbody></table>
  </div>
</div>

<!-- ============ SCHEDULE & OTA TAB ============ -->
<div id="pane-ota" class="hide">
  <div class="card">
    <b>Collection schedule</b>
    <div class="note">For WiFi gateways and sensors whose firmware supports it. Changes wait on the gateway and
      reach its sensors when they next check in, not instantly.</div>
    <div class="row" style="margin-top:12px">
      <label>Day interval: <input id="o_day" type="number" min="1" value="30" style="width:80px"> min</label>
      <label>Night interval: <input id="o_night" type="number" min="1" value="120" style="width:80px"> min</label>
    </div>
    <div class="row" style="margin-top:8px">
      <label>Per-sensor override (optional): <input id="o_sid" placeholder="HS-xxxxxxxxxxxx" class="mono" style="width:220px"></label>
    </div>
    <div class="status" id="o_cfgmsg">&nbsp;</div>
    <div class="note">Apply with the buttons on each gateway below.</div>
  </div>

  <div class="card">
    <div class="row" style="justify-content:space-between">
      <b>Sensor firmware</b>
      <span class="pill" id="o_fwpill">fw…</span>
    </div>
    <div class="row" style="margin-top:10px">
      <label>Variant:
        <select id="o_variant" onchange="pollOta()"></select></label>
    </div>
    <div class="note">Sends the update file to the gateway, and its sensors pick it up from there.
      Yards without a WiFi gateway are updated over USB.</div>
  </div>

  <div class="card">
    <div class="row" style="justify-content:space-between">
      <b>Gateways (<span id="o_count">0</span>)</b>
    </div>
    <div class="row" style="margin-top:8px">
      <input id="o_host" placeholder="gateway IP or HR-xxxx.local" class="mono" style="width:240px">
      <input id="o_label" placeholder="label (e.g. Shop)" style="width:160px">
      <button onclick="otaAddTarget()">+ Add gateway</button>
    </div>
    <div id="o_targets" style="margin-top:10px"></div>
    <div class="note">The gateway must run the admin page described in flasher/README.md, on port 80 of your network.</div>
  </div>
</div>

</div>
<script>
let TAB='sensor',APP=false;
function fill(id,list,v){const e=document.getElementById(id),k=JSON.stringify(list);if(e.dataset.k===k)return;e.dataset.k=k;
  e.innerHTML=list.map(x=>`<option>${esc(x)}</option>`).join('')||'<option value="">none in the firmware folder</option>';if(v)e.value=v;}
const BOARD_NOTE={v3:'Flashes over USB (CP2102 / ttyUSB), hands-off.',
  v4:'Native USB (ttyACM).',
  tbeam:'Native USB (ttyACM). A full flash erases any stored WiFi/role (expected for a fresh format).',v3gw:'Set its WiFi over USB serial afterwards.',v4gw:'Set its WiFi over USB serial afterwards.'};

async function setTab(t){
  TAB=t;
  document.getElementById('tab-sensor').className='tab'+(t==='sensor'?' active':'');
  document.getElementById('tab-hub').className='tab hub'+(t==='hub'?' active':'');
  document.getElementById('tab-ota').className='tab ota'+(t==='ota'?' active':'');
  document.getElementById('pane-sensor').className=(t==='sensor'?'':'hide');
  document.getElementById('pane-hub').className=(t==='hub'?'':'hide');
  document.getElementById('pane-ota').className=(t==='ota'?'':'hide');
  await fetch('/active?v='+t,{method:'POST'});   // scans go to this tab (ota->sensor)
  poll();
}
async function act(tab,a){const pfx=(tab==='hub'?'/hub/':'/');await fetch(pfx+a,{method:'POST'});poll();}
async function setpcb(v){await fetch('/pcb?v='+encodeURIComponent(v),{method:'POST'});}
async function setboard(v){await fetch('/hub/board?v='+encodeURIComponent(v),{method:'POST'});
  document.getElementById('h_note').textContent=BOARD_NOTE[v]||'';poll();}
let lblT={};
function setlabel(tab,v){clearTimeout(lblT[tab]);const pfx=(tab==='hub'?'/hub/':'/');
  lblT[tab]=setTimeout(()=>fetch(pfx+'label?v='+encodeURIComponent(v),{method:'POST'}),300);}
let cmtT={};
function setcomment(tab,v){clearTimeout(cmtT[tab]);const pfx=(tab==='hub'?'/hub/':'/');
  cmtT[tab]=setTimeout(()=>fetch(pfx+'comment?v='+encodeURIComponent(v),{method:'POST'}),300);}
async function saveRecord(kind,uid,field,val){const pfx=(kind==='hub'?'/hub/':'/');
  await fetch(pfx+'record?uid='+encodeURIComponent(uid)+'&f='+encodeURIComponent(field)+'&v='+encodeURIComponent(val),{method:'POST'});poll();}
function esc(s){return String(s==null?'':s).replace(/[&<>"']/g,c=>({'&':'&amp;','<':'&lt;','>':'&gt;','"':'&quot;',"'":'&#39;'}[c]));}

function stepcls(prefix,s){
  const map={IDLE:0,FLASHING:1,READING:2,TAGGING:3};
  const n=map[s]||0;
  for(let i=1;i<=3;i++)document.getElementById(prefix+i).className='step'+(i===n?' active':'');
}
function paintMsg(el,msg){el.textContent=msg||' ';
  el.className='status'+(msg&&msg[0]==='✓'?' ok':(msg&&msg[0]==='⚠'?' warn':''));}
function paintRows(tbodyId,recs,idKey,extraKey,kind){
  const tb=document.getElementById(tbodyId);
  if(tb.contains(document.activeElement))return;   // don't clobber a cell being edited
  tb.innerHTML='';
  for(const r of recs){const tr=document.createElement('tr');const uid=r.uid;
    tr.innerHTML=`<td class="mono">${esc(r[idKey])}</td><td class="mono uid">${esc(r.uid)}</td>`+
      `<td class="edit" contenteditable="true" data-f="label">${esc(r.label)}</td>`+
      `<td class="edit" contenteditable="true" data-f="comment">${esc(r.comment)}</td>`+
      `<td>${esc(r[extraKey])}</td>`+
      `<td class="app${APP?'':' hide'}">${r.app_synced?'<span class="ok">✓</span>':'<span class="warn" title="'+esc(r.app_note)+'">pending</span>'}</td>`+
      `<td>${esc((r.assigned_at||'').replace('T',' '))}</td>`;
    tr.querySelectorAll('td.edit').forEach(td=>{
      td.addEventListener('blur',()=>saveRecord(kind,uid,td.dataset.f,td.textContent));
      td.addEventListener('keydown',e=>{if(e.key==='Enter'){e.preventDefault();td.blur();}});
    });
    tb.appendChild(tr);}
}

async function pollSensor(){
  let s;try{s=await(await fetch('/status')).json();}catch(e){return;}
  const prompt={IDLE:'Plug in a sensor, then Flash or Read ID',
    FLASHING:'Flashing firmware…',READING:'Reading sensor ID…',
    TAGGING:'Scan the RFID tag now'}[s.state]||'—';
  document.getElementById('s_prompt').textContent=prompt;
  paintMsg(document.getElementById('s_msg'),s.message);
  document.getElementById('s_sid').textContent=s.device_id||'—';
  document.getElementById('s_count').textContent=s.count;
  document.getElementById('s_pending').textContent=s.pending;
  const pp=document.getElementById('s_portpill');pp.textContent=s.port?('● '+s.port):'no board';
  pp.className='pill '+(s.port?'good':'bad');
  document.getElementById('s_btnflash').disabled=s.busy;
  document.getElementById('s_btnread').disabled=s.busy;
  stepcls('s_s',s.state);fill('pcb',s.pcbs,s.pcb);document.getElementById('s_btnflash').disabled=s.busy||!s.pcbs.length;
  const lw=document.getElementById('s_logwrap');
  if(s.flash_log){lw.style.display='block';document.getElementById('s_log').textContent=s.flash_log;}else{lw.style.display='none';}
  paintRows('s_rows',s.records,'sensor_id','pcb','sensor');
}
async function pollHub(){
  let s;try{s=await(await fetch('/hub/status')).json();}catch(e){return;}
  const prompt={IDLE:'Pick the board, plug it in, then Flash or Read ID',
    FLASHING:'Flashing firmware…',READING:'Reading hub ID (esptool read-mac)…',
    TAGGING:'Scan the RFID tag now'}[s.state]||'—';
  document.getElementById('h_prompt').textContent=prompt;
  paintMsg(document.getElementById('h_msg'),s.message);
  document.getElementById('h_sid').textContent=s.device_id||'—';
  document.getElementById('h_count').textContent=s.count;
  document.getElementById('h_pending').textContent=s.pending;
  const pp=document.getElementById('h_portpill');pp.textContent=s.port?('● '+s.port):'no board';
  pp.className='pill '+(s.port?'good':'bad');
  const fw=document.getElementById('h_fwpill');fw.textContent=s.fw_ready?'firmware ●':'firmware ✕';
  fw.className='pill '+(s.fw_ready?'good':'bad');
  fw.title=s.fw_ready?'':'no firmware file for '+s.board_name;
  document.getElementById('h_btnflash').disabled=s.busy||!s.fw_ready;
  document.getElementById('h_btnread').disabled=s.busy;
  stepcls('h_s',s.state);
  const lw=document.getElementById('h_logwrap');
  if(s.flash_log){lw.style.display='block';document.getElementById('h_log').textContent=s.flash_log;}else{lw.style.display='none';}
  paintRows('h_rows',s.records,'hub_id','board_name','hub');
}
let OTA_TICK=0;
function otaFlag(v){const d=document.getElementById(v);return d?d.value:'';}
async function otaAddTarget(){
  const host=document.getElementById('o_host').value.trim();if(!host)return;
  const label=document.getElementById('o_label').value.trim();
  await fetch('/ota/addtarget?host='+encodeURIComponent(host)+'&label='+encodeURIComponent(label),{method:'POST'});
  document.getElementById('o_host').value='';document.getElementById('o_label').value='';pollOta();
}
async function otaDelTarget(host){
  await fetch('/ota/deltarget?host='+encodeURIComponent(host),{method:'POST'});pollOta();
}
function otaMsg(m,ok){const e=document.getElementById('o_cfgmsg');e.textContent=m;
  e.className='status'+(ok?' ok':' bad');}
async function otaApplyConfig(host){
  const day=otaFlag('o_day'),night=otaFlag('o_night'),sid=document.getElementById('o_sid').value.trim();
  let u='/ota/config?host='+encodeURIComponent(host)+'&day='+day+'&night='+night;
  if(sid)u+='&id='+encodeURIComponent(sid);
  const r=await(await fetch(u,{method:'POST'})).json();
  otaMsg((r.ok?'✓ ':'⚠ ')+host+': '+(r.msg||''),r.ok);pollOta();
}
async function otaPushFw(host){
  const v=document.getElementById('o_variant').value;
  otaMsg('Uploading '+v+' image to '+host+'…',true);
  const r=await(await fetch('/ota/fw?host='+encodeURIComponent(host)+'&variant='+encodeURIComponent(v),{method:'POST'})).json();
  otaMsg((r.ok?'✓ ':'⚠ ')+host+': '+(r.msg||''),r.ok);pollOta();
}
async function otaClearFw(host){
  const r=await(await fetch('/ota/fwclear?host='+encodeURIComponent(host),{method:'POST'})).json();
  otaMsg((r.ok?'✓ ':'⚠ ')+host+': '+(r.msg||''),r.ok);pollOta();
}
async function pollOta(){
  let s;try{s=await(await fetch('/ota/targets')).json();}catch(e){return;}
  fill('o_variant',Object.keys(s.variants));
  const v=document.getElementById('o_variant').value;
  const vi=s.variants[v]||{};
  const fw=document.getElementById('o_fwpill');
  fw.textContent='version '+s.version+' · '+(v||'no file')+(vi.ok?' ●':' ✕');
  fw.className='pill '+(vi.ok?'good':'bad');
  fw.title=vi.ok?(vi.size+' bytes'):'no update file for '+v;
  document.getElementById('o_count').textContent=s.targets.length;
  const box=document.getElementById('o_targets');box.innerHTML='';
  for(const t of s.targets){
    const st=t.status||{};const ok=st._ok;
    const div=document.createElement('div');div.className='tgt';
    let kv;
    if(ok){kv=`<div class="kv">hub <b>${esc(st.hub||'?')}</b> · clock <b>${st.epoch&&st.epoch>1735689600?'ok':'NOT SET'}</b> · AP <b>${esc(st.ap||'?')}</b></div>`+
      `<div class="kv">schedule <b>${esc(st.gday||'?')}/${esc(st.gnight||'?')}</b> min · waiting firmware <b>${st.fw_version?esc(st.fw_variant+' v'+st.fw_version):'(none)'}</b></div>`;}
    else{kv=`<div class="kv bad">unreachable: ${esc(st._err||'')}</div>`;}
    div.innerHTML=`<h4>${esc(t.label||t.host)} <span class="kv">(${esc(t.host)})</span></h4>${kv}`+
      `<div class="row" style="margin-top:8px"><button class="primary ota">Apply schedule</button><button>Send firmware for sensors</button>`+
      `<button>Clear waiting firmware</button><button>Remove</button></div>`;
    [otaApplyConfig,otaPushFw,otaClearFw,otaDelTarget].forEach((f,i)=>div.querySelectorAll('button')[i].onclick=()=>f(t.host));
    box.appendChild(div);
  }
}
async function poll(){ if(TAB==='hub')pollHub(); else if(TAB==='ota'){ if(OTA_TICK++%10===0)pollOta(); } else pollSensor(); }
async function appprobe(){try{const r=await(await fetch('/appstatus')).json();
  APP=r.on;document.querySelectorAll('.app').forEach(x=>x.classList.toggle('hide',!APP));
  const e=document.getElementById('apppill');e.textContent='Bee App '+(r.ok?'●':'✕');
  e.className='pill app '+(APP?'':'hide ')+(r.ok?'good':'bad');e.title=r.note||'';}catch(e){}}
// --- keyboard-style scanner ------------------------------------------------
// A wedge scanner "types" the tag as a fast burst of keystrokes ending in Enter
// (or Tab). We buffer keystrokes and, on a fast burst of >=MINLEN chars, treat
// it as a scan: swallow the keys and POST the code to the active tab. Slow human
// typing never accumulates past one char, so the label fields keep working.
(function(){
  const MINLEN=6, GAP=60;   // ms: a longer pause between keys starts a new burst
  let buf='', last=0;
  async function sendScan(uid){try{await fetch('/scan?uid='+encodeURIComponent(uid),{method:'POST'});poll();}catch(e){}}
  document.addEventListener('keydown',function(e){
    if(e.ctrlKey||e.altKey||e.metaKey)return;
    const now=Date.now();
    if(now-last>GAP)buf='';                 // gap too long → human typing, reset
    last=now;
    if(e.key==='Enter'||e.key==='Tab'){
      if(buf.length>=MINLEN){e.preventDefault();sendScan(buf.trim());}
      buf='';
      return;
    }
    if(e.key.length===1)buf+=e.key;         // a single printable character
  },true);
})();
setInterval(poll,300);poll();appprobe();setInterval(appprobe,20000);
</script></body></html>"""


class H(BaseHTTPRequestHandler):
    def _send(self, code, body, ctype="application/json"):
        b = body.encode() if isinstance(body, str) else body
        self.send_response(code)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(b)))
        self.end_headers()
        self.wfile.write(b)

    def _refused(self):
        """Answer only this computer's own names, and never a page from another site: these buttons write to hardware."""
        host, origin = self.headers.get("Host") or "", self.headers.get("Origin")
        if host.rsplit(":", 1)[0] in ("localhost", "127.0.0.1", "[::1]") and (not origin or urlparse(origin).netloc == host):
            return False
        self._send(403, '{"ok": false, "msg": "forbidden"}')
        return True

    def do_GET(self):
        if self._refused():
            return
        p = urlparse(self.path)
        if p.path == "/":
            self._send(200, PAGE, "text/html; charset=utf-8")
        elif p.path == "/status":
            self._send(200, json.dumps(SENSOR.snapshot()))
        elif p.path == "/hub/status":
            self._send(200, json.dumps(HUB.snapshot()))
        elif p.path == "/appstatus":
            ok, note = app_status()
            self._send(200, json.dumps({"ok": ok, "note": note, "on": _app.ON}))
        elif p.path == "/ota/targets":
            self._send(200, json.dumps(ota_snapshot()))
        else:
            self._send(404, "{}")

    def do_POST(self):
        global ACTIVE
        if self._refused():
            return
        p = urlparse(self.path); q = parse_qs(p.query)
        # sensor routes
        if   p.path == "/flash": SENSOR.do_flash()
        elif p.path == "/read":  SENSOR.do_read_only()
        elif p.path == "/skip":  SENSOR.skip()
        elif p.path == "/sync":  SENSOR.sync_pending()
        elif p.path == "/pcb":   SENSOR.set_pcb(q.get("v", [""])[0])
        elif p.path == "/label": SENSOR.set_label(q.get("v", [""])[0])
        elif p.path == "/comment": SENSOR.set_comment(q.get("v", [""])[0])
        elif p.path == "/record":
            SENSOR.update_record(q.get("uid", [""])[0], q.get("f", [""])[0], q.get("v", [""])[0])
        # hub routes
        elif p.path == "/hub/flash": HUB.do_flash()
        elif p.path == "/hub/read":  HUB.do_read_only()
        elif p.path == "/hub/skip":  HUB.skip()
        elif p.path == "/hub/sync":  HUB.sync_pending()
        elif p.path == "/hub/board": HUB.set_board(q.get("v", [DEFAULT_BOARD])[0])
        elif p.path == "/hub/label": HUB.set_label(q.get("v", [""])[0])
        elif p.path == "/hub/comment": HUB.set_comment(q.get("v", [""])[0])
        elif p.path == "/hub/record":
            HUB.update_record(q.get("uid", [""])[0], q.get("f", [""])[0], q.get("v", [""])[0])
        # which tab scans go to
        elif p.path == "/active":
            ACTIVE = "hub" if q.get("v", ["sensor"])[0] == "hub" else "sensor"
        # a tag from the scanner → active tab
        elif p.path == "/scan":
            (HUB if ACTIVE == "hub" else SENSOR).scan(q.get("uid", [""])[0])
        # --- Schedule & OTA routes ---
        elif p.path == "/ota/addtarget":
            host = q.get("host", [""])[0].strip()
            if host:
                ts = load_targets()
                if not any(x.get("host") == host for x in ts):
                    ts.append({"host": host, "label": q.get("label", [""])[0].strip()})
                    save_targets(ts)
            self._send(200, json.dumps({"ok": True})); return
        elif p.path == "/ota/deltarget":
            host = q.get("host", [""])[0].strip()
            save_targets([x for x in load_targets() if x.get("host") != host])
            _OTA_CACHE.pop(host, None)
            self._send(200, json.dumps({"ok": True})); return
        elif p.path == "/ota/config":
            host = q.get("host", [""])[0].strip()
            day = q.get("day", [""])[0] or None
            night = q.get("night", [""])[0] or None
            sid = q.get("id", [""])[0].strip() or None
            try:
                msg = hub_push_config(host, day, night, sid)
                _OTA_CACHE.pop(host, None)
                self._send(200, json.dumps({"ok": True, "msg": msg}))
            except Exception as e:
                self._send(200, json.dumps({"ok": False, "msg": str(e)}))
            return
        elif p.path == "/ota/fw":
            host = q.get("host", [""])[0].strip()
            variant = q.get("variant", [""])[0]
            img = sensor_ota_image(variant)
            if not img or not os.path.exists(img):
                self._send(200, json.dumps({"ok": False, "msg": f"no update file for {variant}"})); return
            try:
                msg = hub_push_firmware(host, variant, sensor_fw_version(), img)
                _OTA_CACHE.pop(host, None)
                self._send(200, json.dumps({"ok": True, "msg": msg}))
            except Exception as e:
                self._send(200, json.dumps({"ok": False, "msg": str(e)}))
            return
        elif p.path == "/ota/fwclear":
            host = q.get("host", [""])[0].strip()
            try:
                msg = hub_clear_fw(host); _OTA_CACHE.pop(host, None)
                self._send(200, json.dumps({"ok": True, "msg": msg}))
            except Exception as e:
                self._send(200, json.dumps({"ok": False, "msg": str(e)}))
            return
        else:
            self._send(404, "{}"); return
        self._send(200, json.dumps({"ok": True}))

    def log_message(self, *a):
        pass


def main():
    app_sync_soon()
    srv = ThreadingHTTPServer(("127.0.0.1", PORT), H)
    print(f"Hive device flasher: http://localhost:{PORT}\n  firmware folder: {FIRMWARE_DIR}\n  database: {HIVE_DB}", flush=True)
    try:
        srv.serve_forever()
    except KeyboardInterrupt:
        pass


if __name__ == "__main__":
    main()

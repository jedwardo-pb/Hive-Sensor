#!/usr/bin/env python3
"""python3 tests/run_tests.py : checks on made-up data. No hardware and no packages needed."""
import json
import os
import pty
import select
import shutil
import socket
import sqlite3
import subprocess
import sys
import tempfile
import threading
import time
import urllib.error
import urllib.request
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
T = tempfile.mkdtemp(prefix="hive-test-")
DB, FW = T + "/hive.db", T + "/fw"
os.mkdir(FW)
KEY = "k" * 24
SENSOR, HUB = "HS-AAAAAAAAAA01", "HR-AAAAAAAAAA02"
bad, n = [], 0


def ok(name, cond, info=""):
    global n
    n += 1
    if not cond:
        bad.append(f"{name}  {str(info)[:300]}")


def req(port, path, body=None, **headers):
    r = urllib.request.Request(f"http://127.0.0.1:{port}{path}", None if body is None else json.dumps(body).encode(), {"Content-Type": "application/json", **headers})
    try:
        with urllib.request.urlopen(r, timeout=10) as x:
            return x.status, x.read().decode()
    except urllib.error.HTTPError as e:
        return e.code, e.read().decode()


def wait(fn, seconds=8):
    end = time.time() + seconds
    while time.time() < end:
        try:
            v = fn()
            if v:
                return v
        except (OSError, sqlite3.Error, ValueError):
            pass
        time.sleep(0.1)
    return None


def free_port():
    with socket.socket() as x:
        x.bind(("127.0.0.1", 0))
        return x.getsockname()[1]


def listen(fd, want, seconds=10):
    got, end = b"", time.time() + seconds
    while want not in got and time.time() < end:
        if select.select([fd], [], [], 0.2)[0]:
            got += os.read(fd, 100)
    return got


def q(sql):
    db = sqlite3.connect(DB, timeout=5)
    try:
        return db.execute(sql).fetchall()
    finally:
        db.close()


class App(BaseHTTPRequestHandler):
    """Stand-in for Open Bee App."""
    got, keys = [], set()

    def log_message(self, *a):
        pass

    def reply(self, d):
        App.keys.add(self.headers.get("X-Hive-Key"))
        b = json.dumps(d).encode()
        self.send_response(200)
        self.send_header("Content-Length", str(len(b)))
        self.end_headers()
        self.wfile.write(b)

    def do_GET(self):
        self.reply({"hub_yards": {HUB: ["North Field"]}})

    def do_POST(self):
        d = json.loads(self.rfile.read(int(self.headers["Content-Length"])))["devices"]
        App.got.append(d)
        self.reply({"devices": {x["device_id"]: {"ok": True, "name": "Queen Mary" if x["device_id"] == SENSOR else x["name"], "hive": "H-7" if x["device_id"] == SENSOR else None} for x in d}})


app = ThreadingHTTPServer(("127.0.0.1", 0), App)
threading.Thread(target=app.serve_forever, daemon=True).start()
os.environ.update(HIVE_DB=DB, FIRMWARE_DIR=FW, BEE_APP_URL=f"http://127.0.0.1:{app.server_port}/", HIVE_KEY=KEY, PYTHONDONTWRITEBYTECODE="1")
sys.dont_write_bytecode = True
procs = []
try:
    # logger: a pretend receiver on a serial line
    master, slave = pty.openpty()
    procs.append(subprocess.Popen([sys.executable, ROOT + "/monitor/hive_logger.py", "run", "--port", os.ttyname(slave)], stdout=open(T + "/logger.log", "w"), stderr=subprocess.STDOUT))
    heard = listen(master, b"SYNC\n")
    ok("logger greets the receiver", heard.startswith(b"ROLE,PRIMARY\n"), heard)
    os.write(master, b"SYNC,100000\n")
    pkt = f"PKT,{SENSOR},1,34.50,58.0,-90,7.5,100000,3900,60,{HUB},62.5|240|50|51|52|53|54|55\n"
    os.write(master, (pkt + pkt + f"PKT,{SENSOR},junk\nHUB,{HUB},1,4000,3600,5,5,0,0,1,-80,8.0,100000\n").encode())
    ok("hub stored", wait(lambda: q("SELECT battery_mv FROM hub_status") == [(4000,)]))
    ok("reading stored once", q("SELECT temp_c, battery_mv, hub_id, sound_db FROM readings") == [(34.5, 3900, HUB, 62.5)], q("SELECT * FROM readings"))

    # monitor
    P, P2 = free_port(), free_port()
    procs.append(subprocess.Popen([sys.executable, ROOT + "/monitor/hive_dashboard.py", "--port", str(P)], stdout=open(T + "/monitor.log", "w"), stderr=subprocess.STDOUT))
    ok("monitor opens", wait(lambda: req(P, "/")[0] == 200))
    data = lambda: json.loads(req(P, "/api/data")[1])
    ok("app names the sensor", wait(lambda: data()["hubs"][0]["sensors"][0]["name"] == "Queen Mary"), data())
    ok("yards under the hub", wait(lambda: data()["hubs"][0]["yards"] == ["North Field"]), data())
    ok("only our key was sent", App.keys == {KEY}, App.keys)
    ok("rename hub", req(P, "/api/name", {"id": HUB, "name": "North hub"})[0] == 200 and data()["hubs"][0]["name"] == "North hub")
    ok("comment", req(P, "/api/comment", {"id": SENSOR, "comment": "<b>x"})[0] == 200 and data()["hubs"][0]["sensors"][0]["comment"] == "<b>x")
    ok("ping is queued", req(P, "/api/ping", {"id": HUB})[0] == 200)
    heard = listen(master, b"PING")
    ok("ping reaches the receiver", f"PING,{HUB},".encode() in heard, heard)
    ok("monitor: wrong host", req(P, "/api/data", Host="evil.example")[0] == 403)
    ok("monitor: form post", req(P, "/api/remove", {"id": SENSOR}, **{"Content-Type": "text/plain"})[0] == 403)

    # flasher, with a stand-in board and flashing tool
    sys.path.insert(0, ROOT + "/flasher")
    import hive_flasher as F
    calls = []

    def tool(cmd, **kw):
        calls.append(cmd)
        return subprocess.CompletedProcess(cmd, 0, "Chip is ESP32-S3\nMAC: aa:aa:aa:aa:aa:03\nWrote 10 bytes\n", "")
    F.subprocess.run = tool
    F.find_stick_port = F.find_native_port = lambda: "/dev/pretend"
    F.read_banner_id = lambda port: (None, "")
    srv = F.ThreadingHTTPServer(("127.0.0.1", 0), F.H)
    threading.Thread(target=srv.serve_forever, daemon=True).start()
    p = srv.server_port
    st = lambda k="": json.loads(req(p, k + "/status")[1])
    ok("flasher page", "Format Hive Devices" in req(p, "/")[1])
    ok("no firmware yet", st()["pcbs"] == [] and st("/hub")["fw_ready"] is False)
    req(p, "/flash", {})
    ok("says the file is missing", wait(lambda: "FAILED" in st()["message"] and not calls), st())
    for f in ("sensor-v1.bin", "sensor-v1.ota.bin", "sensor-v2.bin", "hub-v4.bin"):
        open(f"{FW}/{f}", "wb").write(b"x")
    ok("finds firmware", st()["pcbs"] == ["v1", "v2"], st()["pcbs"])
    req(p, "/pcb?v=v2", {})
    req(p, "/label?v=Hive%203", {})
    req(p, "/flash", {})
    ok("flashed and read", wait(lambda: st()["device_id"] == "HS-AAAAAAAAAA03"), st())
    ok("wrote the chosen file at 0", calls[0][-3:] == ["write-flash", "0x0", FW + "/sensor-v2.bin"], calls)
    req(p, "/scan?uid=TAG00001", {})
    row = lambda: q("SELECT rfid_uid, name, pcb, app_synced FROM sensors WHERE sensor_id = 'HS-AAAAAAAAAA03'")
    ok("tag saved and sent to the app", wait(lambda: row() == [("TAG00001", "Hive 3", "v2", 1)]), row())
    req(p, "/active?v=hub", {})
    req(p, "/hub/board?v=v4", {})
    req(p, "/hub/read", {})
    ok("hub read", wait(lambda: st("/hub")["device_id"] == "HR-AAAAAAAAAA03"), st("/hub"))
    req(p, "/scan?uid=TAG00002", {})
    ok("hub tagged", wait(lambda: q("SELECT rfid_uid, board FROM hubs WHERE hub_id = 'HR-AAAAAAAAAA03'") == [("TAG00002", "v4")]))
    req(p, "/active?v=sensor", {})
    F.read_banner_id = lambda port: (SENSOR, "")
    req(p, "/read", {})
    wait(lambda: st()["state"] == "TAGGING")
    req(p, "/scan?uid=TAG00001", {})
    ok("one tag, one board", "already belongs" in st()["message"], st()["message"])
    k = len(calls)
    ok("flasher: other site", req(p, "/flash", {}, Origin="https://evil.example")[0] == 403 and req(p, "/hub/flash", {}, Host="evil.example")[0] == 403 and len(calls) == k)
    ok("flasher: other site can't read", req(p, "/status", Host="evil.example")[0] == 403)
    ok("flasher: own page", req(p, "/skip", {}, Origin=f"http://127.0.0.1:{p}")[0] == 200)
    req(p, "/ota/addtarget?host=127.0.0.1:9&label=Shop", {})
    ok("gateway list", [(t["label"], t["status"]["_ok"]) for t in json.loads(req(p, "/ota/targets")[1])["targets"]] == [("Shop", False)])

    # a WiFi hub reaching the logger through the bridge
    bp, bdb, link = free_port(), T + "/wifi.db", T + "/wifi-hub"
    procs.append(subprocess.Popen([sys.executable, ROOT + "/monitor/hub_bridge.py", "hub", "--listen", f"127.0.0.1:{bp}", "--pty-link", link], stdout=open(T + "/bridge.log", "w"), stderr=subprocess.STDOUT))
    procs.append(subprocess.Popen([sys.executable, ROOT + "/monitor/hive_logger.py", "--db", bdb, "run", "--port", link], stdout=open(T + "/logger2.log", "w"), stderr=subprocess.STDOUT))

    def rows():
        db = sqlite3.connect(bdb, timeout=5)
        try:
            return db.execute("SELECT seq, temp_c FROM readings ORDER BY seq").fetchall()
        finally:
            db.close()
    for i in (1, 2):    # the second time is after the hub lost its connection
        hub = wait(lambda: socket.create_connection(("127.0.0.1", bp), timeout=5))
        ok(f"bridge {i}: logger reaches the hub", b"SYNC\n" in listen(hub.fileno(), b"SYNC\n", 15))
        hub.sendall(f"SYNC,100000\nPKT,{SENSOR},{i},3{i}.5,58.0,-90,7.5,100000,3900,0,{HUB},\n".encode())
        ok(f"bridge {i}: reading stored", wait(lambda: rows()[-1:] == [(i, 30 + i + 0.5)]))
        hub.close()

    # everything started at once on a new database
    code = f"import sys; sys.path.insert(0, {ROOT + '/monitor'!r}); import hive_logger as L, bee_app_sync as A; L.open_db(sys.argv[1]).close(); A.ensure_columns(sys.argv[1])"
    race = [subprocess.Popen([sys.executable, "-c", code, f"{T}/new{i // 6}.db"], stderr=subprocess.PIPE) for i in range(24)]
    ok("starting together", all(x.wait() == 0 for x in race), [x.stderr.read().decode()[-200:] for x in race if x.returncode])

    # demo data, and the monitor with no app
    subprocess.Popen([sys.executable, ROOT + "/monitor/demo_data.py", T + "/demo.db"], stdout=subprocess.DEVNULL).wait()
    procs.append(subprocess.Popen([sys.executable, ROOT + "/monitor/hive_dashboard.py", "--port", str(P2), "--db", T + "/demo.db"], env={**os.environ, "BEE_APP_URL": ""}, stdout=open(T + "/demo.log", "w"), stderr=subprocess.STDOUT))
    ok("demo opens", wait(lambda: req(P2, "/")[0] == 200))
    d = json.loads(req(P2, "/api/data")[1])
    ok("demo data", [len(h["sensors"]) for h in d["hubs"]] == [3, 3] and d["app"] is False, d)
    req(P2, "/api/remove", {"id": "HS-DE0000000000"})
    ok("remove", sum(len(h["sensors"]) for h in json.loads(req(P2, "/api/data")[1])["hubs"]) == 5)
    logs = "".join(open(f"{T}/{f}.log").read() for f in ("logger", "monitor", "demo", "bridge", "logger2"))
    ok("no errors in the logs", "Traceback" not in logs and "[!]" not in logs, logs)
finally:
    for x in procs:
        x.terminate()
    for x in procs:
        x.wait()
    shutil.rmtree(T, ignore_errors=True)
print(f"{n} checks, {len(bad)} failed")
for b in bad:
    print("  FAIL", b)
sys.exit(1 if bad else 0)

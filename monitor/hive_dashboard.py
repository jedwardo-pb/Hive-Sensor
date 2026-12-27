#!/usr/bin/env python3
"""Hive-Sensor dashboard: a local web page over the logger's database.

  hive_dashboard.py [--port 8080] [--db ~/hive-sensor-data/hive.db]

Open http://localhost:8080 . Sensors are grouped under the yard hub that collected
their latest reading, each with its last three readings; every hub and sensor shows
its battery. Hubs and sensors can be renamed from the page (same as `hive_logger.py name`),
hidden (remembered per browser), or removed (deletes that device's rows from this database).

Listens on 127.0.0.1 only.
"""

import argparse
import json
import os
import sys
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from hive_logger import AUDIO_BAND_EDGES, DEFAULT_DB, battery_pct, open_db  # noqa: E402
import bee_app_sync  # noqa: E402  (yards under each hub, set in Open Bee App; optional)

READINGS_PER_SENSOR = 3
# Extra names this page answers to, for a proxy in front of it (comma-separated)
ALLOW_HOSTS = {h.strip().lower() for h in os.environ.get("ALLOW_HOSTS", "").split(",") if h.strip()}
HUB_YARDS = None  # bee_app_sync.HubYards, set in main()


def snapshot(db):
    hubs = {}
    for hub_id, name, location, comment, rfid, first_seen, last_seen in db.execute(
            "SELECT hub_id, name, location, comment, rfid_uid, first_seen, last_seen FROM hubs"):
        hubs[hub_id] = {"id": hub_id, "name": name, "location": location, "comment": comment,
                        "rfid": rfid, "last_seen": last_seen, "status": None, "sensors": [],
                        "yards": HUB_YARDS.yards.get(hub_id, []) if HUB_YARDS else []}
    for row in db.execute("""
            SELECT hub_id, received_at, battery_mv, uptime_s, collected, delivered, queued, dropped, hops, rssi
            FROM hub_status WHERE id IN (SELECT MAX(id) FROM hub_status GROUP BY hub_id)"""):
        hub_id, at, mv, up, collected, delivered, queued, dropped, hops, rssi = row
        if hub_id in hubs:
            hubs[hub_id]["status"] = {"at": at, "battery_mv": mv, "battery_pct": battery_pct(mv),
                                      "uptime_s": up, "collected": collected, "delivered": delivered,
                                      "queued": queued, "dropped": dropped, "hops": hops, "rssi": rssi}

    unassigned = []
    for sensor_id, name, location, comment, rfid, last_seen, hub_id in db.execute(
            "SELECT sensor_id, name, location, comment, rfid_uid, last_seen, hub_id FROM sensors ORDER BY COALESCE(name, sensor_id)"):
        readings = [{"at": at, "seq": seq, "temp_c": t, "humidity": h, "battery_mv": mv, "rssi": rssi,
                     "sound_db": snd, "sound_hz": hz, "sound_bands": json.loads(bands) if bands else None}
                    for at, seq, t, h, mv, rssi, snd, hz, bands in db.execute(
                        """SELECT received_at, seq, temp_c, humidity, battery_mv, rssi, sound_db, sound_hz, sound_bands
                           FROM readings
                           WHERE sensor_id = ? ORDER BY received_at DESC LIMIT ?""",
                        (sensor_id, READINGS_PER_SENSOR))]
        batt = db.execute("""SELECT battery_mv, received_at FROM readings
                             WHERE sensor_id = ? AND battery_mv IS NOT NULL
                             ORDER BY received_at DESC LIMIT 1""", (sensor_id,)).fetchone()
        sensor = {"id": sensor_id, "name": name, "location": location, "comment": comment,
                  "rfid": rfid, "last_seen": last_seen,
                  "battery_mv": batt[0] if batt else None, "battery_pct": battery_pct(batt[0]) if batt else None,
                  "readings": readings}
        if hub_id in hubs:
            hubs[hub_id]["sensors"].append(sensor)
        else:
            unassigned.append(sensor)

    ordered = sorted(hubs.values(), key=lambda h: (h["name"] or "~" + h["id"]).lower())
    servers = [{"role": role, "port": port, "connected": bool(connected), "last_heard": last_heard}
               for role, port, connected, last_heard in db.execute(
                   "SELECT role, port, connected, last_heard FROM receivers ORDER BY role DESC")]
    backup_filled = db.execute("""SELECT COUNT(*) FROM readings WHERE receiver = 'backup'
                                  AND received_at >= strftime('%Y-%m-%dT%H:%M:%S', 'now', '-1 day') || '+00:00'""").fetchone()[0]
    return {"hubs": ordered, "unassigned": unassigned, "servers": servers, "backup_filled_24h": backup_filled,
            "audio_band_edges": AUDIO_BAND_EDGES, "app": bee_app_sync.ON}


class Handler(BaseHTTPRequestHandler):
    db_path = DEFAULT_DB

    def log_message(self, fmt, *args):
        pass                                            # keep the journal quiet

    def send(self, code, body, ctype):
        data = body.encode() if isinstance(body, str) else body
        self.send_response(code)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(data)))
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        self.wfile.write(data)

    def local_host(self):
        # Refuse requests addressed to any other hostname (DNS-rebinding protection)
        host = (self.headers.get("Host") or "").rsplit(":", 1)[0]
        return host in ("localhost", "127.0.0.1", "[::1]") or host.lower() in ALLOW_HOSTS

    def do_GET(self):
        if not self.local_host():
            return self.send(403, "forbidden", "text/plain")
        if self.path in ("/", "/index.html"):
            return self.send(200, PAGE, "text/html; charset=utf-8")
        if self.path == "/api/data":
            db = open_db(self.db_path)
            try:
                return self.send(200, json.dumps(snapshot(db)), "application/json")
            finally:
                db.close()
        self.send(404, "not found", "text/plain")

    def do_POST(self):
        # JSON-only (a cross-site form can't send that without a CORS preflight we never answer)
        if (not self.local_host() or self.path not in ("/api/name", "/api/ping", "/api/remove", "/api/comment")
                or not (self.headers.get("Content-Type") or "").startswith("application/json")):
            return self.send(403, "forbidden", "text/plain")
        try:
            body = json.loads(self.rfile.read(int(self.headers.get("Content-Length") or 0)))
            dev_id = str(body["id"])
        except (ValueError, KeyError, TypeError):
            return self.send(400, "bad request", "text/plain")
        db = open_db(self.db_path)
        try:
            if self.path == "/api/ping":
                if not dev_id.startswith("HR-"):
                    return self.send(400, "ping is for hubs only", "text/plain")
                with db:
                    db.execute("INSERT INTO ping_requests (hub_id, requested_at) "
                               "VALUES (?, strftime('%Y-%m-%dT%H:%M:%S', 'now') || '+00:00')", (dev_id,))
                return self.send(200, json.dumps({"ok": True}), "application/json")
            if self.path == "/api/remove":
                # Delete the device's stored rows. Children first (foreign keys aren't
                # enforced, but keep it clean). A still-live device reappears on its next reading.
                with db:
                    if dev_id.startswith("HR-"):
                        db.execute("DELETE FROM ping_requests WHERE hub_id = ?", (dev_id,))
                        db.execute("DELETE FROM hub_status WHERE hub_id = ?", (dev_id,))
                        db.execute("UPDATE sensors SET hub_id = NULL WHERE hub_id = ?", (dev_id,))
                        db.execute("UPDATE readings SET hub_id = NULL WHERE hub_id = ?", (dev_id,))
                        cur = db.execute("DELETE FROM hubs WHERE hub_id = ?", (dev_id,))
                    else:
                        db.execute("DELETE FROM readings WHERE sensor_id = ?", (dev_id,))
                        cur = db.execute("DELETE FROM sensors WHERE sensor_id = ?", (dev_id,))
                if cur.rowcount == 0:
                    return self.send(404, "unknown device", "text/plain")
                return self.send(200, json.dumps({"ok": True}), "application/json")
            if self.path == "/api/comment":
                comment = str(body.get("comment") or "").strip()[:200] or None
                table, key = ("hubs", "hub_id") if dev_id.startswith("HR-") else ("sensors", "sensor_id")
                with db:
                    cur = db.execute(f"UPDATE {table} SET comment = ? WHERE {key} = ?", (comment, dev_id))
                if cur.rowcount == 0:
                    return self.send(404, "unknown device", "text/plain")
                return self.send(200, json.dumps({"ok": True}), "application/json")
            name = str(body.get("name") or "").strip()[:60] or None
            table, key = ("hubs", "hub_id") if dev_id.startswith("HR-") else ("sensors", "sensor_id")
            with db:
                cur = db.execute(f"UPDATE {table} SET name = ? WHERE {key} = ?", (name, dev_id))
            if cur.rowcount == 0:
                return self.send(404, "unknown device", "text/plain")
            self.send(200, json.dumps({"ok": True}), "application/json")
        finally:
            db.close()


PAGE = r"""<!doctype html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>Hive Monitor</title>
<style>
:root {
  --bg: #f6f5f1; --surface: #ffffff; --surface-2: #f1efe8; --border: #e2dfd5;
  --text: #22201b; --muted: #6f6a5e; --faint: #9a9588;
  --accent: #b7791f; --good: #2f855a; --warn: #b7791f; --bad: #c53030;
  --good-bg: #e6f4ec; --warn-bg: #fbf1dc; --bad-bg: #fbe5e5;
  --shadow: 0 1px 2px rgba(34,32,27,.06), 0 2px 8px rgba(34,32,27,.04);
}
@media (prefers-color-scheme: dark) {
  :root {
    --bg: #161512; --surface: #201e1a; --surface-2: #2a2823; --border: #36332c;
    --text: #ece9e1; --muted: #a8a293; --faint: #7a7568;
    --accent: #e0a43c; --good: #5cc28a; --warn: #e0a43c; --bad: #f07272;
    --good-bg: #1d3327; --warn-bg: #3a2f1a; --bad-bg: #3d2020;
    --shadow: none;
  }
}
* { box-sizing: border-box; }
body { margin: 0; background: var(--bg); color: var(--text);
  font: 15px/1.45 system-ui, -apple-system, "Segoe UI", Roboto, sans-serif; }
.wrap { max-width: 1180px; margin: 0 auto; padding: 24px 16px 48px; }
header { display: flex; align-items: center; justify-content: space-between; gap: 16px; flex-wrap: wrap; margin-bottom: 20px; }
h1 { font-size: 22px; margin: 0; letter-spacing: -.01em; display: flex; align-items: center; gap: 10px; }
h1 .hex { width: 22px; height: 22px; color: var(--accent); }
.updated { color: var(--muted); font-size: 13px; }
.controls { display: flex; align-items: center; gap: 12px; }
.seg { display: inline-flex; border: 1px solid var(--border); border-radius: 8px; overflow: hidden; background: var(--surface); }
.seg button { border: 0; background: none; color: var(--muted); padding: 5px 10px; font: inherit; font-size: 13px; cursor: pointer; }
.seg button.on { background: var(--surface-2); color: var(--text); font-weight: 600; }

.summary { display: grid; grid-template-columns: repeat(auto-fit, minmax(180px, 1fr)); gap: 12px; margin-bottom: 24px; }
.stat { background: var(--surface); border: 1px solid var(--border); border-radius: 12px; padding: 12px 14px; box-shadow: var(--shadow); }
.stat .k { color: var(--muted); font-size: 12px; text-transform: uppercase; letter-spacing: .05em; }
.stat .v { font-size: 20px; font-weight: 650; margin-top: 2px; font-variant-numeric: tabular-nums; }
.stat .s { color: var(--muted); font-size: 13px; }

.servers { display: flex; gap: 10px 24px; flex-wrap: wrap; align-items: center; margin: -8px 0 24px; font-size: 13px; color: var(--muted); }
.servers b { color: var(--text); font-weight: 600; }
.hub { background: var(--surface); border: 1px solid var(--border); border-radius: 14px; margin-bottom: 20px; box-shadow: var(--shadow); overflow: hidden; }
.hub-head { display: flex; justify-content: space-between; align-items: flex-start; gap: 16px 32px; flex-wrap: wrap; padding: 16px 18px; background: var(--surface-2); border-bottom: 1px solid var(--border); }
.kicker { font-size: 11px; font-weight: 600; text-transform: uppercase; letter-spacing: .06em; color: var(--faint); }
.hub-stats { display: flex; gap: 14px 28px; flex-wrap: wrap; align-items: flex-start; }
.hub-stat { display: grid; gap: 4px; }
.hub-stat .v { font-size: 14px; font-weight: 600; color: var(--text); font-variant-numeric: tabular-nums; }
.batt.big .bar { width: 56px; height: 16px; border-width: 2px; }
.batt.big .bar::after { top: 4px; height: 5px; right: -5px; width: 3px; }
.batt.big .txt { font-size: 20px; font-weight: 650; }
.batt.big .txt small { font-size: 12px; font-weight: 400; }
.group-label { padding: 12px 18px 0; font-size: 13px; color: var(--muted); }
.group-label b { color: var(--text); font-weight: 600; }
.hub-title { font-size: 18px; font-weight: 650; display: flex; align-items: center; gap: 8px; }
.id { font-family: ui-monospace, SFMono-Regular, Menlo, monospace; font-size: 12px; color: var(--faint); }
.hub-meta { display: flex; gap: 20px; flex-wrap: wrap; align-items: center; color: var(--muted); font-size: 13px; }
.hub-meta b { color: var(--text); font-weight: 600; }

.badge { display: inline-flex; align-items: center; gap: 5px; font-size: 12px; font-weight: 600; padding: 2px 8px; border-radius: 999px; white-space: nowrap; }
.badge.good { background: var(--good-bg); color: var(--good); }
.badge.warn { background: var(--warn-bg); color: var(--warn); }
.badge.bad { background: var(--bad-bg); color: var(--bad); }
.badge::before { content: ""; width: 6px; height: 6px; border-radius: 50%; background: currentColor; }

.batt { display: inline-flex; align-items: center; gap: 8px; font-variant-numeric: tabular-nums; }
.batt .bar { width: 44px; height: 10px; border-radius: 3px; border: 1.5px solid var(--faint); position: relative; padding: 1px; }
.batt .bar::after { content: ""; position: absolute; right: -4px; top: 2px; width: 2px; height: 4px; background: var(--faint); border-radius: 0 1px 1px 0; }
.batt .fill { display: block; height: 100%; border-radius: 1px; }
.batt .txt { font-size: 13px; }
.batt .txt small { color: var(--faint); }

.rows { width: 100%; border-collapse: collapse; }
.rows th { text-align: left; font-size: 11px; text-transform: uppercase; letter-spacing: .06em; color: var(--faint); font-weight: 600; padding: 10px 18px 6px; }
.rows td { padding: 12px 18px; border-top: 1px solid var(--border); vertical-align: top; }
.rows tr:first-child td { border-top: 0; }
.sname { font-weight: 600; display: flex; align-items: center; gap: 6px; }
.seen { font-size: 12px; color: var(--muted); margin-top: 2px; }
.rd .t { font-size: 17px; font-weight: 650; font-variant-numeric: tabular-nums; }
.rd .h { color: var(--muted); font-size: 13px; font-variant-numeric: tabular-nums; }
.rd .w { color: var(--faint); font-size: 12px; }
.rd .snd { color: var(--muted); font-size: 13px; font-variant-numeric: tabular-nums; }
.rd .snd b { font-weight: 600; color: var(--text); }
.rd.old .snd b { font-weight: 550; color: var(--muted); }
.bands { display: block; margin-top: 4px; width: 120px; max-width: 100%; height: auto; overflow: visible; }
.bands .bar { fill: var(--accent); }
.rd.old .bands .bar { fill: var(--faint); }
.bands .hit { fill: transparent; }
.bands .hit:hover + .bar, .bands g:hover .bar { opacity: .7; }
.bands .base { stroke: var(--border); stroke-width: 1; }
.bands text { font-size: 9px; fill: var(--faint); }
.label-row { display: flex; align-items: center; flex-wrap: wrap; gap: 6px 10px; }
.rd.old .t { color: var(--muted); font-weight: 550; }
.empty { padding: 18px; color: var(--muted); font-size: 14px; }
.hub-yards { margin-top: 10px; }
.hub-yards ul { margin: 4px 0 0; padding-left: 18px; font-size: 14px; }
.hint { color: var(--faint); font-size: 12px; margin-top: 4px; }

.collapsed > td { background: var(--surface-2); }
.collapsed-wrap { display: flex; align-items: center; justify-content: space-between; gap: 12px; flex-wrap: wrap; }
.collapsed-main { min-width: 0; }
.hidebtn { font: inherit; font-size: 13px; padding: 4px 12px; border-radius: 6px; border: 1px solid var(--border); background: var(--surface); color: var(--muted); cursor: pointer; white-space: nowrap; }
.hidebtn:hover { color: var(--text); background: var(--bg); }
.actions { display: flex; gap: 6px; flex-wrap: wrap; align-items: center; margin-top: 6px; }
.removebtn { font: inherit; font-size: 13px; padding: 4px 12px; border-radius: 6px; border: 1px solid var(--border); background: var(--surface); color: var(--bad); cursor: pointer; white-space: nowrap; }
.removebtn:hover { background: var(--bad-bg); }
.hidden-note { color: var(--muted); font-size: 13px; margin-top: 8px; }
.linkbtn { border: 0; background: none; color: var(--accent); cursor: pointer; font: inherit; font-size: 13px; padding: 0; text-decoration: underline; }
.ping-wrap { display: flex; align-items: center; gap: 8px; }
.pingbtn { font: inherit; font-size: 13px; padding: 3px 12px; border-radius: 6px; border: 1px solid var(--border); background: var(--surface); color: var(--text); cursor: pointer; }
.pingbtn:hover:not(:disabled) { background: var(--surface-2); }
.pingbtn:disabled { opacity: .6; cursor: default; }
.ping-wait { font-size: 12px; color: var(--warn); }
.ping-ok { font-size: 12px; color: var(--good); }

.edit { border: 0; background: none; color: var(--faint); cursor: pointer; padding: 2px; border-radius: 4px; line-height: 0; }
.edit:hover { color: var(--text); background: var(--surface-2); }
.edit svg { width: 14px; height: 14px; }
.rename { display: inline-flex; gap: 6px; align-items: center; }
.rename input { font: inherit; font-size: 14px; padding: 3px 8px; border: 1px solid var(--border); border-radius: 6px; background: var(--bg); color: var(--text); width: 200px; }
.rename button { font: inherit; font-size: 13px; padding: 3px 10px; border-radius: 6px; border: 1px solid var(--border); background: var(--surface-2); color: var(--text); cursor: pointer; }
.cmt-row { display: flex; align-items: center; gap: 6px; margin-top: 4px; }
.cmt { font-size: 13px; color: var(--muted); font-style: italic; overflow-wrap: anywhere; }
.cmt-add { font-size: 12px; }

.error { background: var(--bad-bg); color: var(--bad); border-radius: 10px; padding: 10px 14px; margin-bottom: 16px; display: none; }

@media (max-width: 760px) {
  .rows thead { display: none; }
  .rows, .rows tbody, .rows tr, .rows td { display: block; width: 100%; }
  .rows tr { border-top: 1px solid var(--border); padding: 10px 0; }
  .rows tr:first-child { border-top: 0; }
  .rows td { border: 0; padding: 4px 16px; }
  .rows td.rd { display: inline-block; width: 32%; vertical-align: top; }
  .rows td.rd::before { content: attr(data-label); display: block; font-size: 10px; text-transform: uppercase; letter-spacing: .06em; color: var(--faint); }
  .rename input { width: 150px; }
}
</style>
</head>
<body>
<div class="wrap">
  <header>
    <div>
      <h1><svg class="hex" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linejoin="round"><path d="M12 2.5 20.5 7.25v9.5L12 21.5 3.5 16.75v-9.5z"/></svg>Hive Monitor</h1>
      <div class="updated" id="updated">Loading…</div>
    </div>
    <div class="controls">
      <div class="seg" id="unit"><button data-u="F">°F</button><button data-u="C">°C</button></div>
    </div>
  </header>
  <div class="error" id="error"></div>
  <div class="summary" id="summary"></div>
  <div class="servers" id="servers"></div>
  <div id="hubs"></div>
  <div id="hiddenNote" class="hidden-note"></div>
</div>
<script>
const STALE_MIN = 75;             // "no reading" after this long: meant for boards that report about every 30 min
const LOW_BATTERY_PCT = 25;       // sensors and hubs below this get a warning on their label
const COLLAPSE_MIN = 48 * 60;     // sensors silent longer than this collapse to a one-line summary
let unit = 'F', data = null, editing = null, editingComment = null, showHidden = false, hidden = new Set(), hiddenHubs = new Set(), pinged = {};
try { unit = localStorage.getItem('hive-unit') || 'F'; } catch (e) {}
try { hidden = new Set(JSON.parse(localStorage.getItem('hive-hidden') || '[]')); } catch (e) {}
try { hiddenHubs = new Set(JSON.parse(localStorage.getItem('hive-hidden-hubs') || '[]')); } catch (e) {}
function saveHidden() { try { localStorage.setItem('hive-hidden', JSON.stringify([...hidden])); localStorage.setItem('hive-hidden-hubs', JSON.stringify([...hiddenHubs])); } catch (e) {} }

// Hide (remembered in this browser) + Remove (deletes the device's rows on the server) for one device.
function actions(id, isHub) {
  const set = isHub ? hiddenHubs : hidden;
  const hide = set.has(id)
    ? `<button class="hidebtn" data-unhide="${esc(id)}"${isHub ? ' data-hub="1"' : ''}>Unhide</button>`
    : `<button class="hidebtn" data-hide="${esc(id)}"${isHub ? ' data-hub="1"' : ''}>Hide</button>`;
  return `<div class="actions">${hide}<button class="removebtn" data-remove="${esc(id)}">Remove</button></div>`;
}

const $ = s => document.querySelector(s);
const esc = s => String(s ?? '').replace(/[&<>"']/g, c => ({'&':'&amp;','<':'&lt;','>':'&gt;','"':'&quot;',"'":'&#39;'}[c]));
const mins = iso => (Date.now() - new Date(iso).getTime()) / 60000;
function ago(iso) {
  if (!iso) return 'never';
  const m = mins(iso);
  if (m < 1) return 'just now';
  if (m < 60) return Math.round(m) + ' min ago';
  if (m < 48 * 60) return Math.floor(m / 60) + ' h ' + Math.round(m % 60) + ' min ago';
  return Math.round(m / 1440) + ' days ago';
}
function clock(iso) {
  const d = new Date(iso), today = new Date().toDateString() === d.toDateString();
  const t = d.toLocaleTimeString([], {hour: 'numeric', minute: '2-digit'});
  return today ? t : d.toLocaleDateString([], {month: 'short', day: 'numeric'}) + ', ' + t;
}
const temp = c => unit === 'F' ? (c * 9 / 5 + 32).toFixed(1) + '°F' : c.toFixed(1) + '°C';
function uptime(s) {
  if (s == null) return '–';
  if (s < 3600) return Math.round(s / 60) + ' min';
  if (s < 86400) return Math.floor(s / 3600) + ' h ' + Math.round(s % 3600 / 60) + ' min';
  return Math.floor(s / 86400) + ' d ' + Math.round(s % 86400 / 3600) + ' h';
}
function battery(mv, pct, big) {
  const cls = big ? 'batt big' : 'batt';
  if (mv == null) return `<span class="${cls}"><span class="txt"><small>no data</small></span></span>`;
  const color = pct >= 50 ? 'var(--good)' : pct >= 20 ? 'var(--warn)' : 'var(--bad)';
  return `<span class="${cls}" title="${(mv/1000).toFixed(2)} V"><span class="bar"><span class="fill" style="width:${Math.max(pct,4)}%;background:${color}"></span></span>` +
         `<span class="txt">${pct}% <small>${(mv/1000).toFixed(2)} V</small></span></span>`;
}
const pencil = '<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><path d="M12 20h9"/><path d="M16.5 3.5a2.1 2.1 0 0 1 3 3L7 19l-4 1 1-4z"/></svg>';

function nameEl(dev, cls) {
  if (editing === dev.id) {
    return `<form class="rename" data-id="${esc(dev.id)}"><input name="n" value="${esc(dev.name || '')}" placeholder="Name" maxlength="60" autofocus>` +
           `<button type="submit">Save</button><button type="button" data-cancel>Cancel</button></form>`;
  }
  return `<span class="${cls}">${esc(dev.name || dev.id)}<button class="edit" data-edit="${esc(dev.id)}" title="Rename">${pencil}</button></span>`;
}

// An editable free-text note per device, mirroring the rename flow.
function commentEl(dev) {
  if (editingComment === dev.id) {
    return `<form class="rename" data-id="${esc(dev.id)}" data-kind="comment"><input name="c" value="${esc(dev.comment || '')}" placeholder="Comment" maxlength="200" autofocus>` +
           `<button type="submit">Save</button><button type="button" data-cancel-cmt>Cancel</button></form>`;
  }
  if (dev.comment) {
    return `<div class="cmt-row"><span class="cmt">${esc(dev.comment)}</span><button class="edit" data-edit-cmt="${esc(dev.id)}" title="Edit comment">${pencil}</button></div>`;
  }
  return `<div class="cmt-row"><button class="linkbtn cmt-add" data-edit-cmt="${esc(dev.id)}">+ comment</button></div>`;
}

// The device's assigned RFID tag (set in the flasher; same database).
function rfidEl(dev) {
  return dev.rfid ? `<div class="id rfid">RFID ${esc(dev.rfid)}</div>` : '';
}

// Band levels for one reading: one bar per frequency band on a fixed 30-90 dB scale, so bars
// compare across readings and sensors. Hover a bar for its band and level.
const BAND_DB_MIN = 30, BAND_DB_MAX = 90;
function bandChart(bands) {
  const edges = data.audio_band_edges, W = 120, H = 36, gap = 2, n = bands.length;
  const bw = (W - gap * (n - 1)) / n;
  const hz = f => f >= 1000 ? (f / 1000) + 'k' : f;
  const bars = bands.map((db, i) => {
    const frac = Math.max(0, Math.min(1, (db - BAND_DB_MIN) / (BAND_DB_MAX - BAND_DB_MIN)));
    const h = Math.max(1.5, frac * H), x = i * (bw + gap);
    const label = `${hz(edges[i])}–${hz(edges[i + 1])} Hz: ${db.toFixed(1)} dB`;
    return `<g><title>${label}</title><rect class="hit" x="${x}" y="0" width="${bw}" height="${H}"/>` +
           `<path class="bar" d="M${x},${H} V${H - h + Math.min(2, h / 2)} q0,-${Math.min(2, h / 2)} ${Math.min(2, h / 2)},-${Math.min(2, h / 2)} ` +
           `H${x + bw - Math.min(2, h / 2)} q${Math.min(2, h / 2)},0 ${Math.min(2, h / 2)},${Math.min(2, h / 2)} V${H} Z"/></g>`;
  }).join('');
  return `<svg class="bands" viewBox="0 0 ${W} ${H + 11}" role="img" aria-label="Sound level by frequency band: ` +
         bands.map((db, i) => `${hz(edges[i])}–${hz(edges[i + 1])} Hz ${db.toFixed(0)} dB`).join(', ') + `">` +
         `${bars}<line class="base" x1="0" x2="${W}" y1="${H + .5}" y2="${H + .5}"/>` +
         `<text x="0" y="${H + 10}">${hz(edges[0])} Hz</text><text x="${W}" y="${H + 10}" text-anchor="end">${hz(edges[n])} Hz</text></svg>`;
}

// Sensors silent more than 48 h (or ones the viewer hid) shrink to a single line:
// name, last-read info, and a Hide/Unhide button. Hiding is remembered per browser.
function collapsedRow(s) {
  const r = s.readings[0];
  const info = r ? ` · ${temp(r.temp_c)} · ${r.humidity.toFixed(0)}% RH · ${clock(r.at)}` : '';
  return `<tr class="collapsed"><td colspan="5"><div class="collapsed-wrap"><div class="collapsed-main">` +
         `<div class="label-row">${nameEl(s, 'sname')}<span class="badge warn">No reading 48 h+</span></div>` +
         `<div class="seen">Last reading ${ago(s.last_seen)}${info}</div>${rfidEl(s)}${commentEl(s)}</div>${actions(s.id, false)}</div></td></tr>`;
}

function sensorRow(s) {
  if (!s.last_seen || mins(s.last_seen) > COLLAPSE_MIN || hidden.has(s.id)) return collapsedRow(s);
  const r = s.readings, stale = !s.last_seen || mins(s.last_seen) > STALE_MIN;
  const cells = ['Latest', 'Previous', 'Earlier'].map((label, i) => {
    const x = r[i];
    if (!x) return `<td class="rd" data-label="${label}"><span class="w">–</span></td>`;
    return `<td class="rd${i ? ' old' : ''}" data-label="${label}"><div class="t">${temp(x.temp_c)}</div>` +
           `<div class="h">${x.humidity.toFixed(0)}% RH</div>` +
           `<div class="snd" title="Average sound level since the sensor's previous reading, and its loudest frequency">Sound <b>${x.sound_db != null ? x.sound_db.toFixed(0) + ' dB' : '–'}</b>` +
           `${x.sound_hz != null ? ` · ${x.sound_hz.toFixed(0)} Hz` : ''}</div>` +
           (x.sound_bands ? bandChart(x.sound_bands) : '') +
           `<div class="w">${clock(x.at)}</div></td>`;
  }).join('');
  const low = s.battery_pct != null && s.battery_pct < LOW_BATTERY_PCT
    ? `<span class="badge bad" title="${(s.battery_mv / 1000).toFixed(2)} V">Low battery ${s.battery_pct}%</span>` : '';
  return `<tr><td><div class="label-row">${nameEl(s, 'sname')}${low}</div>` +
         (s.name ? `<div class="id">${esc(s.id)}</div>` : '') +
         `<div class="seen">${stale ? '<span class="badge warn">No reading</span> ' : ''}Last reading ${ago(s.last_seen)}</div>` +
         `${rfidEl(s)}${commentEl(s)}` +
         `${actions(s.id, false)}</td>` +
         `<td>${battery(s.battery_mv, s.battery_pct)}</td>${cells}</tr>`;
}

// The yards that report to this hub (set on the yard in Open Bee App)
function yardsEl(h) {
  const y = h.yards || [];
  if (!data.app && !y.length) return '';
  return `<div class="hub-yards"><span class="kicker">${y.length ? `${y.length} yard${y.length === 1 ? '' : 's'}` : 'Yards'}</span>` +
    (y.length ? `<ul>${y.map(n => `<li>${esc(n)}</li>`).join('')}</ul>` : '<div class="hint">None yet. Set “Sensor hub” on the yard in Bee App.</div>') + '</div>';
}

function hubCard(h, orphan) {
  const st = h.status, offline = !orphan && (!h.last_seen || mins(h.last_seen) > STALE_MIN);
  let head;
  if (orphan) {
    head = `<div><div class="hub-title">No yard hub</div><div class="hint">Readings logged before yard hubs were in use</div></div>`;
  } else {
    const q = st && st.queued ? `<span class="badge warn">${st.queued} waiting to send</span>` : '';
    const low = st?.battery_pct != null && st.battery_pct < LOW_BATTERY_PCT
      ? `<span class="badge bad">Low battery ${st.battery_pct}%</span>` : '';
    const p = pinged[h.id];
    if (p && !p.done) {
      if (h.last_seen && h.last_seen !== p.base) p.done = true;   // a fresh report landed (compares timestamps, not clocks)
      else if (Date.now() - p.at > 40000) p.timedOut = true;      // gave up; re-enable the button
    }
    const waiting = p && !p.done && !p.timedOut;
    const pingBtn = `<button class="pingbtn" data-ping="${esc(h.id)}"${waiting ? ' disabled' : ''}>Ping</button>`;
    const pingState = p ? (p.done ? '<span class="ping-ok">reported just now ✓</span>'
                                  : p.timedOut ? '<span class="ping-wait">no response — try again</span>'
                                               : '<span class="ping-wait">pinging…</span>') : '';
    head = `<div><div class="kicker">Yard hub</div>` +
           `<div class="label-row"><span class="hub-title">${nameEl(h, 'hub-name')}</span>${low}</div>` +
           `<div class="id">${esc(h.id)}</div>` +
           (h.name ? '' : '<div class="hint">Click the pencil to name this hub after its yard</div>') +
           rfidEl(h) + commentEl(h) + yardsEl(h) +
           actions(h.id, true) + `</div>` +
           `<div class="hub-stats">` +
           `<div class="hub-stat"><span class="kicker">Hub battery</span>${battery(st?.battery_mv, st?.battery_pct, true)}</div>` +
           `<div class="hub-stat"><span class="kicker">Status</span>${offline ? '<span class="badge bad">Offline</span>' : '<span class="badge good">Online</span>'}${q}</div>` +
           `<div class="hub-stat"><span class="kicker">Last heard</span><span class="v">${ago(h.last_seen)}</span></div>` +
           `<div class="hub-stat"><span class="kicker">Uptime</span><span class="v">${uptime(st?.uptime_s)}</span></div>` +
           `<div class="hub-stat"><span class="kicker">Check</span><div class="ping-wrap">${pingBtn}${pingState}</div></div>` +
           `</div>`;
  }
  const shown = showHidden ? h.sensors : h.sensors.filter(s => !hidden.has(s.id));
  const n = shown.length;
  const groupLabel = orphan ? '' : `<div class="group-label">${n ? `${n} sensor${n === 1 ? '' : 's'} collected by <b>${esc(h.name || h.id)}</b>` : ''}</div>`;
  const rows = shown.length
    ? `<table class="rows"><thead><tr><th>Sensor</th><th>Battery</th><th>Latest</th><th>Previous</th><th>Earlier</th></tr></thead>` +
      `<tbody>${shown.map(sensorRow).join('')}</tbody></table>`
    : '<div class="empty">No sensors reporting through this hub yet.</div>';
  return `<section class="hub"><div class="hub-head">${head}</div>${n ? groupLabel : ''}${rows}</section>`;
}

function render() {
  if (!data) return;
  const hubs = data.hubs, allSensors = hubs.flatMap(h => h.sensors).concat(data.unassigned);
  const sensors = showHidden ? allSensors : allSensors.filter(s => !hidden.has(s.id));
  const online = hubs.filter(h => h.last_seen && mins(h.last_seen) <= STALE_MIN).length;
  const devices = hubs.filter(h => h.status?.battery_pct != null)
                      .map(h => ({n: h.name || h.id, p: h.status.battery_pct}))
                      .concat(sensors.filter(s => s.battery_pct != null).map(s => ({n: s.name || s.id, p: s.battery_pct})));
  const low = devices.sort((a, b) => a.p - b.p)[0];
  const reporting = sensors.filter(s => s.last_seen && mins(s.last_seen) <= STALE_MIN).length;
  $('#summary').innerHTML =
    `<div class="stat"><div class="k">Yard hubs</div><div class="v">${online} / ${hubs.length}</div><div class="s">online</div></div>` +
    `<div class="stat"><div class="k">Sensors</div><div class="v">${reporting} / ${sensors.length}</div><div class="s">reporting</div></div>` +
    `<div class="stat"><div class="k">Lowest battery</div><div class="v">${low ? low.p + '%' : '–'}</div><div class="s">${low ? esc(low.n) : 'no data yet'}</div></div>`;
  $('#servers').innerHTML = (data.servers || []).map(sv => {
    const quiet = !sv.last_heard || mins(sv.last_heard) > 15;       // logger pings every 10 min
    const badge = !sv.connected ? '<span class="badge bad">Disconnected</span>'
                : quiet ? '<span class="badge warn">Not responding</span>' : '<span class="badge good">Running</span>';
    const label = sv.role === 'primary' ? 'Main receiver' : 'Backup receiver';
    return `<span><b>${label}</b> ${badge} <span title="${esc(sv.port)}">heard ${ago(sv.last_heard)}</span></span>`;
  }).join('') + ((data.servers || []).some(sv => sv.role === 'backup')
    ? `<span>Readings only the backup caught (24 h): <b>${data.backup_filled_24h}</b></span>` : '');
  const shownHubs = showHidden ? hubs : hubs.filter(h => !hiddenHubs.has(h.id));
  $('#hubs').innerHTML = shownHubs.map(h => hubCard(h, false)).join('') +
    (data.unassigned.length ? hubCard({sensors: data.unassigned}, true) : '') +
    (!shownHubs.length && !data.unassigned.length ? '<div class="empty">No data yet.</div>' : '');
  const hiddenSensors = allSensors.filter(s => hidden.has(s.id)).length;
  const hiddenHubCount = hubs.filter(h => hiddenHubs.has(h.id)).length;
  const notes = [];
  if (hiddenHubCount) notes.push(`${hiddenHubCount} hidden hub${hiddenHubCount === 1 ? '' : 's'}`);
  if (hiddenSensors) notes.push(`${hiddenSensors} hidden sensor${hiddenSensors === 1 ? '' : 's'}`);
  $('#hiddenNote').innerHTML = notes.length
    ? `${notes.join(' · ')} · <button class="linkbtn" data-toggle-hidden>${showHidden ? 'collapse again' : 'show'}</button>`
    : '';
  document.querySelectorAll('#unit button').forEach(b => b.classList.toggle('on', b.dataset.u === unit));
  const input = document.querySelector('.rename input');
  if (input) { input.focus(); input.select(); }
}

async function load() {
  if (editing || editingComment) return;     // don't wipe a half-typed name/comment
  try {
    const r = await fetch('/api/data', {cache: 'no-store'});
    if (!r.ok) throw new Error('HTTP ' + r.status);
    data = await r.json();
    $('#error').style.display = 'none';
    $('#updated').textContent = 'Updated ' + new Date().toLocaleTimeString([], {hour: 'numeric', minute: '2-digit', second: '2-digit'}) + ' · refreshes every 30 s';
    render();
  } catch (e) {
    $('#error').textContent = 'Could not load data (' + e.message + '). Is hive_dashboard.py running?';
    $('#error').style.display = 'block';
  }
}

document.addEventListener('click', e => {
  const u = e.target.closest('#unit button');
  if (u) { unit = u.dataset.u; try { localStorage.setItem('hive-unit', unit); } catch (_) {} render(); return; }
  const pb = e.target.closest('[data-ping]');
  if (pb) {
    const id = pb.dataset.ping;
    const hub = ((data && data.hubs) || []).find(h => h.id === id);
    pinged[id] = {at: Date.now(), base: hub ? hub.last_seen : null, done: false, timedOut: false};
    render();
    fetch('/api/ping', {method: 'POST', headers: {'Content-Type': 'application/json'}, body: JSON.stringify({id})})
      .then(r => { if (!r.ok) throw new Error('HTTP ' + r.status); })
      .catch(err => { $('#error').textContent = 'Ping failed (' + err.message + ')'; $('#error').style.display = 'block'; });
    const t = setInterval(() => {
      const p = pinged[id];
      if (!p || p.done || Date.now() - p.at > 40000) { clearInterval(t); render(); return; }
      load();
    }, 2000);
    return;
  }
  const hb = e.target.closest('[data-hide]');
  if (hb) { (hb.dataset.hub ? hiddenHubs : hidden).add(hb.dataset.hide); saveHidden(); render(); return; }
  const uh = e.target.closest('[data-unhide]');
  if (uh) { (uh.dataset.hub ? hiddenHubs : hidden).delete(uh.dataset.unhide); saveHidden(); render(); return; }
  const rm = e.target.closest('[data-remove]');
  if (rm) {
    const id = rm.dataset.remove, isHub = id.startsWith('HR-');
    if (!confirm(`Remove ${isHub ? 'hub' : 'sensor'} ${id}?\n\nThis deletes its stored history from this server's database. If the device is still active it will reappear on its next reading.`)) return;
    fetch('/api/remove', {method: 'POST', headers: {'Content-Type': 'application/json'}, body: JSON.stringify({id})})
      .then(r => { if (!r.ok) throw new Error('HTTP ' + r.status); hidden.delete(id); hiddenHubs.delete(id); saveHidden(); load(); })
      .catch(err => { $('#error').textContent = 'Remove failed (' + err.message + ')'; $('#error').style.display = 'block'; });
    return;
  }
  if (e.target.closest('[data-toggle-hidden]')) { showHidden = !showHidden; render(); return; }
  const edc = e.target.closest('[data-edit-cmt]');
  if (edc) { editingComment = edc.dataset.editCmt; editing = null; render(); return; }
  if (e.target.closest('[data-cancel-cmt]')) { editingComment = null; render(); return; }
  const ed = e.target.closest('[data-edit]');
  if (ed) { editing = ed.dataset.edit; editingComment = null; render(); return; }
  if (e.target.closest('[data-cancel]')) { editing = null; render(); }
});
document.addEventListener('keydown', e => { if (e.key === 'Escape' && (editing || editingComment)) { editing = null; editingComment = null; render(); } });
document.addEventListener('submit', async e => {
  e.preventDefault();
  const f = e.target, id = f.dataset.id, isComment = f.dataset.kind === 'comment';
  try {
    const r = isComment
      ? await fetch('/api/comment', {method: 'POST', headers: {'Content-Type': 'application/json'}, body: JSON.stringify({id, comment: f.c.value.trim()})})
      : await fetch('/api/name', {method: 'POST', headers: {'Content-Type': 'application/json'}, body: JSON.stringify({id, name: f.n.value.trim()})});
    if (!r.ok) throw new Error('HTTP ' + r.status);
  } catch (err) {
    $('#error').textContent = (isComment ? 'Comment save failed (' : 'Rename failed (') + err.message + ')';
    $('#error').style.display = 'block';
  }
  editing = null; editingComment = null;
  load();
});

load();
setInterval(load, 30000);
setInterval(render, 60000);                  // keep "x min ago" current between loads
</script>
</body>
</html>
"""


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--db", default=DEFAULT_DB)
    p.add_argument("--port", type=int, default=8080)
    args = p.parse_args()
    Handler.db_path = args.db
    open_db(args.db).close()
    bee_app_sync.ensure_columns(args.db)
    global HUB_YARDS
    HUB_YARDS = bee_app_sync.HubYards(os.path.join(os.path.dirname(os.path.abspath(args.db)), "hub-yards.json"))
    if bee_app_sync.ON:
        bee_app_sync.every(300, lambda: bee_app_sync.sync(args.db))
        bee_app_sync.every(60, HUB_YARDS.refresh)
    server = ThreadingHTTPServer(("127.0.0.1", args.port), Handler)
    print(f"Hive dashboard on http://localhost:{args.port}  (database {args.db})", flush=True)
    server.serve_forever()


if __name__ == "__main__":
    main()

#!/usr/bin/env python3
"""Fill a NEW database with made-up readings, to look at the monitor without any hardware.

  python3 monitor/demo_data.py demo.db
  python3 monitor/hive_dashboard.py --db demo.db
"""
import math
import os
import random
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import hive_logger  # noqa: E402

if len(sys.argv) != 2 or os.path.exists(sys.argv[1]):
    sys.exit("Give the name of a database file that doesn't exist yet: python3 monitor/demo_data.py demo.db")
hive_logger.log = lambda msg: None
db, R, now = hive_logger.open_db(sys.argv[1]), random.Random(4), time.time()
hubs = (("HR-DE0000000001", "South hub"), ("HR-DE0000000002", "North hub"))
for n, (hub, name) in enumerate(hubs):
    for k in range(4):
        hive_logger.store_hub(db, (hub, k, 3950 - 120 * n, 1800 * k + 90000, 40 + k, 40 + k, 0, 0, 1, -88.0, 7.5, 0), now - 1800 * (3 - k) - 120, now)
    for s in range(3):
        sid = f"HS-DE00000000{n}{s}"
        for k in range(4):
            bands = [round(58 - 4 * abs(b - 2) + R.uniform(-3, 3), 1) for b in range(6)]
            pkt = (sid, k, 33.5 + math.sin(k + s) + n, 57.0 + s * 3 + k, -92.0, 6.0, 0, 4050 - 230 * s - 60 * n, 0, hub, (61.0 + s, 245.0 + 10 * s, bands))
            hive_logger.store(db, pkt, now - 1800 * (3 - k) - 60 * s, now)
        db.execute("UPDATE sensors SET name = ? WHERE sensor_id = ?", (f"{name.split()[0]} hive {s + 1}", sid))
    db.execute("UPDATE hubs SET name = ? WHERE hub_id = ?", (name, hub))
db.commit()
print(f"Made-up readings are in {sys.argv[1]}")

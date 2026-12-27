#!/usr/bin/env python3
"""Hub bridge: lets hive_logger.py read a hub over the network instead of a USB cable.

On the computer that runs hive_logger.py:

  hub_bridge.py hub --listen 0.0.0.0:9458 --pty-link ~/hive-sensor-data/wifi-hub
  hive_logger.py run --port ~/hive-sensor-data/wifi-hub

A WiFi hub (firmware/wifi_hub_v3 or wifi_hub_v4) connects to that port by itself.
The bridge turns the connection into a virtual serial port at --pty-link.

To use a USB hub plugged into some other computer, run this there:

  hub_bridge.py send --connect <logger computer>:9458

There is no password on the connection: use it only on a network you trust, or a VPN.
One hub per port. Standard library only.
"""

import argparse
import errno
import glob
import os
import select
import socket
import sys
import termios
import time
from datetime import datetime

DEFAULT_SERIAL_GLOB = "/dev/serial/by-id/usb-Espressif_*"  # matches boards using the ESP32-S3's own USB
BAUD = termios.B115200
RECONNECT_S = 3          # wait this long before retrying a dropped link
CHUNK = 4096


def log(msg):
    print(f"{datetime.now():%Y-%m-%d %H:%M:%S} {msg}", flush=True)


# ----------------------------------------------------------------------------
# serial / pty helpers (raw 115200, same discipline the logger uses)
# ----------------------------------------------------------------------------

def set_raw(fd):
    attrs = termios.tcgetattr(fd)
    attrs[0] = 0                                             # iflag: no input translation
    attrs[1] = 0                                             # oflag: no output translation
    attrs[2] = termios.CS8 | termios.CREAD | termios.CLOCAL  # cflag: 8N1, ignore modem lines
    attrs[3] = 0                                             # lflag: raw, no echo
    attrs[4] = attrs[5] = BAUD
    attrs[6][termios.VMIN] = 0
    attrs[6][termios.VTIME] = 0
    termios.tcsetattr(fd, termios.TCSANOW, attrs)


def open_serial(path):
    fd = os.open(path, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
    set_raw(fd)
    return fd


def find_serial(explicit):
    if explicit:
        return explicit if os.path.exists(explicit) else None
    matches = sorted(glob.glob(DEFAULT_SERIAL_GLOB))
    return matches[0] if matches else None


def set_keepalive(sock):
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_KEEPALIVE, 1)
    for opt, val in (("TCP_KEEPIDLE", 30), ("TCP_KEEPINTVL", 10), ("TCP_KEEPCNT", 3)):
        if hasattr(socket, opt):
            sock.setsockopt(socket.IPPROTO_TCP, getattr(socket, opt), val)
    try:
        sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
    except OSError:
        pass


def split_host_port(s, default_port):
    if ":" in s:
        host, _, port = s.rpartition(":")
        return host, int(port)
    return s, default_port


# ----------------------------------------------------------------------------
# the pipe: shuttle bytes between a local fd and a TCP socket until one closes
# ----------------------------------------------------------------------------

def pump(local_fd, sock, local_is_pty_master=False, sniff=None):
    """Forward bytes both ways between local_fd and sock. Returns a reason string
    when the link ends. If local_is_pty_master, treat EIO on the pty (no slave /
    logger not attached yet) as transient rather than a disconnect."""
    sock.setblocking(False)
    sock_fd = sock.fileno()
    to_local = b""     # bytes from the socket waiting to be written to local_fd
    to_sock = b""      # bytes from local_fd waiting to be written to the socket

    while True:
        rlist = []
        if len(to_sock) < CHUNK * 8:
            rlist.append(local_fd)
        if len(to_local) < CHUNK * 8:
            rlist.append(sock_fd)
        wlist = []
        if to_local:
            wlist.append(local_fd)
        if to_sock:
            wlist.append(sock_fd)

        try:
            readable, writable, _ = select.select(rlist, wlist, [], 1.0)
        except InterruptedError:
            continue

        # ---- read side ----
        if local_fd in readable:
            try:
                data = os.read(local_fd, CHUNK)
                if data == b"" and not local_is_pty_master:
                    return "serial closed"
                if data:
                    to_sock += data
                    if sniff:
                        sniff(data)
            except BlockingIOError:
                pass
            except OSError as e:
                if local_is_pty_master and e.errno in (errno.EIO, errno.ENXIO, errno.EAGAIN):
                    time.sleep(0.1)          # no slave attached yet; not a disconnect
                else:
                    return f"serial error ({e})"

        if sock_fd in readable:
            try:
                data = sock.recv(CHUNK)
                if data == b"":
                    return "peer closed connection"
                to_local += data
            except BlockingIOError:
                pass
            except OSError as e:
                return f"socket error ({e})"

        # ---- write side ----
        if to_local and (local_fd in writable or not wlist):
            try:
                n = os.write(local_fd, to_local)
                to_local = to_local[n:]
            except BlockingIOError:
                pass
            except OSError as e:
                if local_is_pty_master and e.errno in (errno.EIO, errno.ENXIO, errno.EAGAIN):
                    time.sleep(0.1)          # no slave attached yet; keep the bytes buffered
                else:
                    return f"serial write error ({e})"

        if to_sock and sock_fd in writable:
            try:
                n = sock.send(to_sock)
                to_sock = to_sock[n:]
            except BlockingIOError:
                pass
            except OSError as e:
                return f"socket write error ({e})"


# ----------------------------------------------------------------------------
# far end: read the USB hub, dial out to the logger computer
# ----------------------------------------------------------------------------

class Sniffer:
    """Watch the hub->logger stream and report what the hub is hearing, so you
    can confirm reception there without the logger in front of you."""

    def __init__(self):
        self.buf = b""
        self.pkt = 0
        self.hub = 0
        self.last_report = time.time()

    def feed(self, data):
        self.buf += data
        while b"\n" in self.buf:
            raw, self.buf = self.buf.split(b"\n", 1)
            line = raw.decode(errors="replace").strip()
            if line.startswith("PKT,"):
                self.pkt += 1
                parts = line.split(",")
                sid = parts[1] if len(parts) > 1 else "?"
                log(f"  heard sensor {sid}  (PKT #{self.pkt} this session)")
            elif line.startswith("HUB,"):
                self.hub += 1
                parts = line.split(",")
                hid = parts[1] if len(parts) > 1 else "?"
                log(f"  heard yard hub {hid}  (HUB #{self.hub} this session)")
        if len(self.buf) > 8192:
            self.buf = self.buf[-8192:]


def run_send(args):
    host, port = split_host_port(args.connect, args.port)
    log(f"hub bridge: USB hub -> {host}:{port}")
    while True:
        path = find_serial(args.serial)
        if not path:
            log(f"waiting for the hub to be plugged in (looking for {args.serial or DEFAULT_SERIAL_GLOB}) ...")
            time.sleep(RECONNECT_S)
            continue
        try:
            serial_fd = open_serial(path)
        except OSError as e:
            log(f"can't open {path} ({e}); retrying")
            time.sleep(RECONNECT_S)
            continue
        log(f"hub open on {path}")

        try:
            sock = socket.create_connection((host, port), timeout=10)
        except OSError as e:
            log(f"can't reach the logger computer at {host}:{port} ({e}); retrying")
            os.close(serial_fd)
            time.sleep(RECONNECT_S)
            continue
        set_keepalive(sock)
        log(f"connected to the logger computer ({host}:{port}); relaying")

        sniffer = Sniffer()
        try:
            reason = pump(serial_fd, sock, sniff=sniffer.feed)
        finally:
            try:
                sock.close()
            except OSError:
                pass
            try:
                os.close(serial_fd)
            except OSError:
                pass
        log(f"link ended ({reason}); heard {sniffer.pkt} sensor + {sniffer.hub} hub lines this session; reconnecting")
        time.sleep(RECONNECT_S)


# ----------------------------------------------------------------------------
# logger end: accept the hub, expose a virtual serial port to the logger
# ----------------------------------------------------------------------------

def make_pty(link_path):
    master_fd, slave_fd = os.openpty()
    set_raw(slave_fd)                       # transparent discipline persists on the pty
    slave_name = os.ttyname(slave_fd)
    os.close(slave_fd)                      # the logger opens its own handle via the symlink
    os.set_blocking(master_fd, False)
    link_path = os.path.expanduser(link_path)
    try:
        if os.path.islink(link_path) or os.path.exists(link_path):
            os.unlink(link_path)
    except OSError:
        pass
    os.makedirs(os.path.dirname(link_path) or ".", exist_ok=True)
    os.symlink(slave_name, link_path)
    return master_fd, link_path, slave_name


def run_hub(args):
    host, port = split_host_port(args.listen, args.port)
    link_path = os.path.expanduser(args.pty_link)
    srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind((host, port))
    srv.listen(1)
    log(f"hub bridge listening on {host}:{port}; virtual serial port will appear at {link_path}")
    log("point hive_logger.py --port (or --backup-port) at that path")

    while True:
        conn, addr = srv.accept()
        set_keepalive(conn)
        log(f"hub connected from {addr[0]}:{addr[1]}")
        master_fd, _, slave_name = make_pty(link_path)
        log(f"virtual serial port ready: {link_path} -> {slave_name}")
        try:
            reason = pump(master_fd, conn, local_is_pty_master=True)
        finally:
            try:
                conn.close()
            except OSError:
                pass
            try:
                os.close(master_fd)
            except OSError:
                pass
            try:
                if os.path.islink(link_path):
                    os.unlink(link_path)
            except OSError:
                pass
        log(f"hub disconnected ({reason}); virtual serial port removed; waiting for reconnect")


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--port", type=int, default=9458, help="default TCP port if host:port omits one (default 9458)")
    sub = p.add_subparsers(dest="cmd", required=True)

    f = sub.add_parser("send", help="read the local USB hub and send to the logger computer")
    f.add_argument("--connect", required=True, metavar="HOST[:PORT]", help="the logger computer running 'hub'")
    f.add_argument("--serial", help=f"hub serial port (default: first match of {DEFAULT_SERIAL_GLOB})")
    f.set_defaults(func=run_send)

    h = sub.add_parser("hub", help="accept a hub and present a virtual serial port to the logger")
    h.add_argument("--listen", required=True, metavar="HOST[:PORT]", help="address to listen on")
    h.add_argument("--pty-link", default="~/hive-sensor-data/wifi-hub",
                   help="path for the virtual serial port the logger opens (default ~/hive-sensor-data/wifi-hub)")
    h.set_defaults(func=run_hub)

    args = p.parse_args()
    try:
        args.func(args)
    except KeyboardInterrupt:
        log("stopped")
        sys.exit(0)


if __name__ == "__main__":
    main()

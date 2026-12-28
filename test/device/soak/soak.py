#!/usr/bin/env python3
"""Soak / load harness for the SimStation firmware (PLAN 18 phase 13, PLAN 19 "Soak").

Runs every service of the device at once, at modest rates, for hours, and records errors,
latencies, heap and PSRAM over time, task stack high-water marks and reboots. At the end (or on
Ctrl-C / SIGTERM) it writes a report: report.md, CSV files and chart.svg.

Usage (on the build host, device on the network):

    python3 soak.py run --host 192.168.1.222 --hours 24
    python3 soak.py run --host 192.168.1.222 --quick 10m          # smoke run, every job at least once
    python3 soak.py run --host 192.168.1.222 --hours 4 --disable audio,live --set sd_size=4M
    python3 soak.py report soak-20261222-101500                   # rebuild the report from the CSVs
    python3 soak.py defaults                                      # list every --set key

Only the Python 3.8+ standard library is needed. SNMP walks use the net-snmp command line tools
(snmpbulkwalk) when the firmware has SNMP (GET /api/snmp answers 200); without them the SNMP job
is skipped.

Jobs (each in its own thread; intervals are --set keys, in seconds):
    mem      GET /api/sys/memory + /api/status every mem_interval: heaps, sockets, task stacks,
             uptime and reset reason (reboot detection)
    rest     one read-only REST endpoint per rest_interval, round robin
    mcp      tools/list, sensor_read, display_status, sd_list every mcp_interval
    sd       PUT / GET (sha256) / DELETE of a sd_size file under /soak every sd_interval
    ftp      STOR / RETR (sha256) / DELE of a ftp_size file under /soak every ftp_interval
    http     GET of a small file over HTTP and HTTPS (simulator, ports 80/443) every http_interval;
             a http_big_size file every http_big_interval, alternating HTTP and HTTPS
    snmp     v2c bulk walk of MIB-II, v3 authPriv walk (a temporary user "soak") of IF-MIB and the
             private branch, and a walk of one ready dataset, every snmp_interval
    image    alternate two soak images on the e-paper every image_interval (a refresh is ~21 s)
    audio    beep, record record_seconds, play the recording back, delete it, every audio_interval
    live     live-listen WebSocket for live_seconds every live_interval (16 kHz rate check)

"busy" answers (HTTP 503/409, MCP -32000, FTP 421, live {"error":"busy"}) are counted apart from
errors. audio and live share one lock (they exclude each other on the device). At most
max_8080 short requests run on port 8080 at once, so the harness never uses more than about
6 of the 7 web server connections and stays inside the 32-socket budget.

Everything the harness creates lives in /soak, /images/soak-*.bmp, the simulator profile's
www/soak/ and the SNMP user "soak"; teardown removes them and puts back the image that was on
the screen before.
"""
import argparse
import base64
import csv
import ftplib
import hashlib
import http.client
import io
import json
import math
import os
import random
import re
import shutil
import signal
import socket
import ssl
import struct
import subprocess
import sys
import tempfile
import threading
import time
import urllib.parse

# ----------------------------------------------------------------------------------------------
# configuration

# Default intervals (s), sizes (bytes) and report thresholds; every key can be overridden with
# --set KEY=VALUE (see `soak.py defaults`).
DEFAULTS = {
    "mem_interval": 30, "rest_interval": 10, "mcp_interval": 20,
    "sd_interval": 300, "sd_size": 1_000_000,
    "ftp_interval": 300, "ftp_size": 1_000_000,
    "http_interval": 60, "http_big_interval": 1800, "http_big_size": 8_000_000,
    "snmp_interval": 300,
    "image_interval": 1800,
    "audio_interval": 1200, "record_seconds": 10,
    "live_interval": 3600, "live_seconds": 120,
    "timeout": 30, "max_8080": 4,
    # report thresholds
    "warmup": 900,                 # s after start (and after each reboot) left out of the leak fit
    "leak_min_span": 900,          # s of post-warm-up samples a segment needs for a leak fit
    "leak_internal_bph": 2048,     # internal free falling faster than this (B/h) is a leak
    "leak_psram_bph": 65536,       # PSRAM free
    "leak_blocks_ph": 20,          # internal allocated blocks rising faster than this per hour
    "leak_sockets_ph": 0.5,        # open sockets rising
    "internal_min_target": 90000,  # PROGRESS.md: >= 90 KB internal under load
    "stack_warn": 1024, "stack_crit": 512,
    "max_error_pct": 1.0,          # per service
}
# Job names, as used by --disable and the thread names.
JOBS = ["mem", "rest", "mcp", "sd", "ftp", "http", "snmp", "image", "audio", "live"]
# first run of each job, in seconds after start (spreads the load)
FIRST = {"mem": 0, "rest": 3, "mcp": 6, "sd": 30, "ftp": 60, "http": 15, "snmp": 45,
         "image": 120, "audio": 240, "live": 420}


def parse_size(v):
    """Parse a size such as '4M', '256k' or '1000000' (decimal multiples) into bytes."""
    m = re.fullmatch(r"\s*([\d.]+)\s*([kKmMgG]?)[bB]?\s*", str(v))
    if not m:
        raise ValueError(f"bad size {v!r}")
    mult = {"": 1, "k": 1000, "m": 1_000_000, "g": 1_000_000_000}[m.group(2).lower()]
    return int(float(m.group(1)) * mult)


def parse_duration(v):
    """Parse a duration such as '10m', '2h' or '90' (seconds) into seconds."""
    m = re.fullmatch(r"\s*([\d.]+)\s*([smhd]?)\s*", str(v))
    if not m:
        raise ValueError(f"bad duration {v!r}")
    return float(m.group(1)) * {"": 1, "s": 1, "m": 60, "h": 3600, "d": 86400}[m.group(2)]


def quick_profile(dur):
    """Rates for a short smoke run: every job runs at least once inside `dur` seconds."""
    q = {"mem_interval": 10, "rest_interval": 3, "mcp_interval": 10, "sd_interval": 60,
         "sd_size": 256_000, "ftp_interval": 60, "ftp_size": 256_000, "http_interval": 20,
         "http_big_interval": max(120, dur / 2), "http_big_size": 2_000_000, "snmp_interval": 60,
         "image_interval": dur, "audio_interval": dur, "record_seconds": 5,
         "live_interval": dur, "live_seconds": 20, "warmup": max(60, dur * 0.15),
         "leak_min_span": max(60, dur * 0.3)}
    first = {"mem": 0, "rest": 2, "mcp": 4, "sd": 10, "ftp": 20, "http": 6, "snmp": 15,
             "image": 30, "audio": min(90, dur * 0.3), "live": min(150, dur * 0.5)}
    return q, first


# ----------------------------------------------------------------------------------------------
# results

class Busy(Exception):
    """The device refused for now (503, 409, -32000, 421, live busy): not an error."""


class Fail(Exception):
    """A check failed."""


class Skip(Exception):
    """The job cannot run (feature absent, no card ...)."""


def now_iso():
    """Local wall-clock time as an ISO 8601 string (seconds), for CSV rows and console lines."""
    return time.strftime("%Y-%m-%dT%H:%M:%S", time.localtime())


class Recorder:
    """Writes the CSV files incrementally (flushed per line) so a crash or kill keeps the data."""

    OPS_HDR = ["time", "elapsed_s", "service", "op", "result", "ms", "detail"]
    MEM_HDR = ["time", "elapsed_s", "uptime_s", "reset_reason", "int_free", "int_min", "int_largest",
               "int_blocks", "dma_free", "dma_min", "dma_largest", "psram_free", "psram_min",
               "psram_largest", "psram_blocks", "sock_open", "sock_tcp", "sock_udp"]
    TASK_HDR = ["time", "elapsed_s", "uptime_s", "task", "prio", "stack_in", "stack_free_min"]
    EVT_HDR = ["time", "elapsed_s", "kind", "detail"]

    def __init__(self, out, t0):
        self.out, self.t0 = out, t0
        self.lock = threading.Lock()
        self.files = {}
        for name, hdr in (("ops", self.OPS_HDR), ("memory", self.MEM_HDR), ("tasks", self.TASK_HDR),
                          ("events", self.EVT_HDR)):
            path = os.path.join(out, name + ".csv")
            new = not os.path.exists(path)
            f = open(path, "a", newline="", encoding="utf-8")
            w = csv.writer(f)
            if new:
                w.writerow(hdr)
            self.files[name] = (f, w)
        self.counts = {}

    def elapsed(self):
        """Seconds since the start of the run, rounded to 0.1 s."""
        return round(time.monotonic() - self.t0, 1)

    def _row(self, name, row):
        """Append one row to the named CSV file and flush it (thread safe)."""
        with self.lock:
            f, w = self.files[name]
            w.writerow(row)
            f.flush()

    def op(self, service, op, result, ms, detail=""):
        """Record one operation (result ok/busy/error/skip) with its latency; errors are also printed."""
        detail = str(detail).replace("\n", " ")[:300]
        self._row("ops", [now_iso(), self.elapsed(), service, op, result, round(ms, 1), detail])
        with self.lock:
            k = (service, result)
            self.counts[k] = self.counts.get(k, 0) + 1
        if result == "error":
            print(f"{now_iso()} ERROR {service}/{op}: {detail}", flush=True)

    def event(self, kind, detail=""):
        """Record and print a run event (start, reboot, unreachable, teardown ...)."""
        self._row("events", [now_iso(), self.elapsed(), kind, str(detail)[:500]])
        print(f"{now_iso()} EVENT {kind}: {detail}", flush=True)

    def mem(self, row):
        """Record one memory poll (columns after time/elapsed as in MEM_HDR)."""
        self._row("memory", [now_iso(), self.elapsed()] + row)

    def task(self, row):
        """Record one task stack high-water mark (columns after time/elapsed as in TASK_HDR)."""
        self._row("tasks", [now_iso(), self.elapsed()] + row)

    def close(self):
        with self.lock:
            for f, _ in self.files.values():
                f.close()


# ----------------------------------------------------------------------------------------------
# device access

class Device:
    """HTTP/MCP access to the device's web server (port 8080 by default).

    Short requests on that port go through a semaphore of max_8080 slots so the harness never
    holds too many of the web server's connections; big SD transfers bypass it (gate=False).
    TLS certificate checks are off (the simulator serves a self-signed certificate).
    """
    def __init__(self, a, cfg, rec):
        self.host, self.port, self.cfg, self.rec = a.host, a.port, cfg, rec
        self.sem8080 = threading.BoundedSemaphore(int(cfg["max_8080"]))
        self.ctx = ssl.create_default_context()
        self.ctx.check_hostname = False
        self.ctx.verify_mode = ssl.CERT_NONE

    def timeout(self):
        """Default per-request timeout in seconds (the `timeout` --set key)."""
        return float(self.cfg["timeout"])

    def request(self, method, path, body=None, headers=None, port=None, tls=False, timeout=None,
                sink=None, gate=True):
        """One request on a fresh connection (Connection: close). Returns (status, headers, body);
        with `sink` the body is streamed into sink(chunk) and body is the byte count."""
        port = port or self.port
        timeout = timeout or self.timeout()
        hdrs = {"Connection": "close"}
        if headers:
            hdrs.update(headers)
        if isinstance(body, (dict, list)):
            body = json.dumps(body).encode()
            hdrs.setdefault("Content-Type", "application/json")
        sem = self.sem8080 if (gate and port == self.port) else None
        if sem:
            sem.acquire()
        try:
            if tls:
                c = http.client.HTTPSConnection(self.host, port, timeout=timeout, context=self.ctx)
            else:
                c = http.client.HTTPConnection(self.host, port, timeout=timeout)
            try:
                c.request(method, path, body=body, headers=hdrs)
                r = c.getresponse()
                if sink is None:
                    data = r.read()
                else:
                    data = 0
                    while True:
                        chunk = r.read(65536)
                        if not chunk:
                            break
                        sink(chunk)
                        data += len(chunk)
                return r.status, dict(r.getheaders()), data
            finally:
                c.close()
        finally:
            if sem:
                sem.release()

    def json(self, method, path, body=None, ok=(200, 201), **kw):
        """Request and decode a JSON answer; raise Busy on 409/503 and Fail on other unexpected status."""
        st, _, data = self.request(method, path, body=body, **kw)
        try:
            j = json.loads(data) if data else {}
        except ValueError:
            j = {"raw": data[:200].decode(errors="replace")}
        if st in ok:
            return j
        msg = f"{method} {path} -> {st} {j.get('error', j) if isinstance(j, dict) else j}"
        if st in (409, 503):
            raise Busy(msg)
        raise Fail(msg)

    def get(self, path, **kw):
        """GET a JSON endpoint (see json())."""
        return self.json("GET", path, **kw)

    def mcp(self, method, params=None):
        """Send one MCP JSON-RPC 2.0 request to /mcp and return its result.

        HTTP 503 and JSON-RPC error -32000 are treated as busy, anything else as a failure.
        """
        body = {"jsonrpc": "2.0", "id": random.randint(1, 1 << 30), "method": method}
        if params is not None:
            body["params"] = params
        st, _, data = self.request("POST", "/mcp", body=body,
                                   headers={"Accept": "application/json, text/event-stream"})
        if st == 503:
            raise Busy(f"mcp {method}: HTTP 503")
        if st != 200:
            raise Fail(f"mcp {method}: HTTP {st} {data[:200]!r}")
        j = json.loads(data)
        if "error" in j:
            if j["error"].get("code") == -32000:
                raise Busy(f"mcp {method}: {j['error'].get('message')}")
            raise Fail(f"mcp {method}: {j['error']}")
        return j["result"]

    def tool(self, name, args=None):
        """Call an MCP tool; an isError result mentioning 'busy' raises Busy, otherwise Fail."""
        r = self.mcp("tools/call", {"name": name, "arguments": args or {}})
        if r.get("isError"):
            text = " ".join(c.get("text", "") for c in r.get("content", []))
            if "busy" in text.lower():
                raise Busy(f"{name}: {text[:200]}")
            raise Fail(f"{name}: {text[:200]}")
        return r

    def sd_put(self, path, data, timeout=None):
        """Upload a file to the SD card (PUT /api/sd/file); timeout scales with the size (~100 KB/s)."""
        q = urllib.parse.quote(path)
        st, _, b = self.request("PUT", f"/api/sd/file?path={q}", body=data, gate=False,
                                headers={"Content-Type": "application/octet-stream"},
                                timeout=timeout or max(self.timeout(), len(data) / 100_000))
        if st in (409, 503):
            raise Busy(f"PUT {path}: {st} {b[:120]!r}")
        if st not in (200, 201):
            raise Fail(f"PUT {path}: {st} {b[:200]!r}")

    def sd_get_sha(self, path, timeout=None):
        """Download a SD file, streaming it into sha256; returns (byte count, hex digest)."""
        h = hashlib.sha256()
        q = urllib.parse.quote(path)
        st, _, n = self.request("GET", f"/api/sd/file?path={q}", sink=h.update, gate=False,
                                timeout=timeout or self.timeout() * 4)
        if st in (409, 503):
            raise Busy(f"GET {path}: {st}")
        if st != 200:
            raise Fail(f"GET {path}: {st}")
        return n, h.hexdigest()

    def sd_delete(self, path, retry_busy_s=0):
        """Delete a SD file or empty directory; 404 counts as done.

        A 409 (file in use) is retried every 3 s for up to retry_busy_s seconds.
        """
        q = urllib.parse.quote(path)
        end = time.monotonic() + retry_busy_s
        while True:
            st, _, b = self.request("DELETE", f"/api/sd/file?path={q}")
            if st in (200, 204, 404):
                return st
            if st == 409 and time.monotonic() < end:
                time.sleep(3)
                continue
            if st in (409, 503):
                raise Busy(f"DELETE {path}: {st} {b[:120]!r}")
            raise Fail(f"DELETE {path}: {st} {b[:200]!r}")

    def mkdir(self, path):
        """Create a SD directory with parents; 409 (already exists) is accepted."""
        self.json("POST", "/api/sd/mkdir", {"path": path, "parents": True}, ok=(200, 201, 409))


# ----------------------------------------------------------------------------------------------
# minimal WebSocket client (RFC 6455), enough for the live-listen stream

WS_GUID = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"


class WebSocket:
    """Blocking WebSocket client: does the HTTP upgrade handshake in the constructor and checks
    Sec-WebSocket-Accept (RFC 6455 section 4). Client frames are masked as the RFC requires.
    """
    def __init__(self, host, port, path, timeout):
        self.s = socket.create_connection((host, port), timeout=timeout)
        key = base64.b64encode(os.urandom(16)).decode()
        self.s.sendall((f"GET {path} HTTP/1.1\r\nHost: {host}:{port}\r\nUpgrade: websocket\r\n"
                        f"Connection: Upgrade\r\nSec-WebSocket-Key: {key}\r\n"
                        f"Sec-WebSocket-Version: 13\r\n\r\n").encode())
        buf = b""
        while b"\r\n\r\n" not in buf:
            d = self.s.recv(4096)
            if not d:
                raise Fail("websocket: closed during the handshake")
            buf += d
            if len(buf) > 16384:
                raise Fail("websocket: handshake too long")
        head, self.buf = buf.split(b"\r\n\r\n", 1)
        lines = head.decode(errors="replace").split("\r\n")
        if " 101 " not in lines[0] + " ":
            raise Fail(f"websocket: {lines[0]}")
        want = base64.b64encode(hashlib.sha1((key + WS_GUID).encode()).digest()).decode()
        acc = [ln.split(":", 1)[1].strip() for ln in lines[1:] if ln.lower().startswith("sec-websocket-accept:")]
        if acc != [want]:
            raise Fail("websocket: bad Sec-WebSocket-Accept")

    def _exact(self, n):
        """Return exactly n bytes from the socket (buffered); EOFError if the peer closes."""
        while len(self.buf) < n:
            d = self.s.recv(65536)
            if not d:
                raise EOFError("websocket closed")
            self.buf += d
        out, self.buf = self.buf[:n], self.buf[n:]
        return out

    def recv(self):
        """Returns (opcode, payload) of the next complete message; answers pings."""
        msg, op0 = b"", None
        while True:
            b0, b1 = self._exact(2)
            fin, op, ln = b0 & 0x80, b0 & 0x0F, b1 & 0x7F
            if ln == 126:
                ln = struct.unpack(">H", self._exact(2))[0]
            elif ln == 127:
                ln = struct.unpack(">Q", self._exact(8))[0]
            if ln > 4 << 20:
                raise Fail(f"websocket: frame of {ln} B")
            mask = self._exact(4) if b1 & 0x80 else None
            data = self._exact(ln)
            if mask:
                data = bytes(c ^ mask[i & 3] for i, c in enumerate(data))
            if op == 0x9:
                self.send(0xA, data)
                continue
            if op == 0xA:
                continue
            if op == 0x8:
                return 0x8, data
            if op != 0:
                op0 = op
            msg += data
            if fin:
                return op0, msg

    def send(self, op, payload=b""):
        """Send one masked, unfragmented frame with the given opcode."""
        mask = os.urandom(4)
        n = len(payload)
        hdr = bytes([0x80 | op])
        if n < 126:
            hdr += bytes([0x80 | n])
        elif n < 65536:
            hdr += bytes([0x80 | 126]) + struct.pack(">H", n)
        else:
            hdr += bytes([0x80 | 127]) + struct.pack(">Q", n)
        self.s.sendall(hdr + mask + bytes(c ^ mask[i & 3] for i, c in enumerate(payload)))

    def close(self):
        try:
            self.send(0x8, struct.pack(">H", 1000))
        except OSError:
            pass
        try:
            self.s.close()
        except OSError:
            pass


# ----------------------------------------------------------------------------------------------
# test images (BMP, standard library only)

def make_bmp(w, h, seed):
    """24-bit BMP with bands of the panel colours; `seed` changes the pattern so the frame hash
    differs between the two images and every set really refreshes the panel."""
    cols = [(0, 0, 0), (255, 255, 255), (230, 200, 0), (190, 30, 30)]
    row_len = (w * 3 + 3) & ~3
    px = bytearray()
    for y in range(h - 1, -1, -1):
        row = bytearray()
        for x in range(w):
            k = ((x // 25) + (y // 25) + seed) % 4 if seed % 2 else ((x + y) // 20 + seed) % 4
            r, g, b = cols[k]
            row += bytes((b, g, r))
        row += b"\0" * (row_len - len(row))
        px += row
    hdr = b"BM" + struct.pack("<IHHI", 54 + len(px), 0, 0, 54)
    dib = struct.pack("<IiiHHIIiiII", 40, w, h, 1, 24, 0, len(px), 2835, 2835, 0, 0)
    return hdr + dib + bytes(px)


# ----------------------------------------------------------------------------------------------
# the harness

class Soak:
    """The harness: owns the device client, the recorder and one thread per enabled job."""
    def __init__(self, a, cfg, first, out):
        self.a, self.cfg, self.first, self.out = a, cfg, first, out
        self.t0 = time.monotonic()
        self.rec = Recorder(out, self.t0)
        self.dev = Device(a, cfg, self.rec)
        self.stop = threading.Event()
        self.audio_lock = threading.Lock()
        self.enabled = [j for j in JOBS if j not in a.disable]
        self.features = {}        # /api/status board.features (firmware with board profiles)
        self.last_uptime = None
        self.unreachable = 0
        self.rest_i = 0
        self.n = 0
        self.n_lock = threading.Lock()
        self.snmp = None          # {"community", "v3"} when the firmware has SNMP
        self.sim = None           # {"profile", "http_port", "https_port", "small_sha", ...}
        self.images = []
        self.image_i = 0
        self.orig_image = None
        self.datasets = []
        self.ds_i = 0
        self.big_i = 0
        self.snmp_dir = None

    def seq(self):
        """Next sequence number (thread safe), used to make unique file names."""
        with self.n_lock:
            self.n += 1
            return self.n

    def run_op(self, service, op, fn):
        """Run fn(), time it and record the outcome; returns 'ok', 'busy', 'skip' or 'error'.

        fn's return value is stored as the detail text. Network and parsing exceptions count as errors
        so one bad operation never kills the job thread.
        """
        t = time.monotonic()
        try:
            detail = fn()
            res = "ok"
        except Busy as e:
            res, detail = "busy", str(e)
        except Skip as e:
            res, detail = "skip", str(e)
        except Fail as e:
            res, detail = "error", str(e)
        except (OSError, http.client.HTTPException, ftplib.Error, EOFError, ValueError, KeyError,
                TypeError, json.JSONDecodeError, subprocess.SubprocessError) as e:
            res, detail = "error", f"{type(e).__name__}: {e}"
        ms = (time.monotonic() - t) * 1000
        self.rec.op(service, op, res, ms, detail if detail is not None else "")
        return res

    # ---------------- setup / teardown

    def setup(self):
        """Read the device state, write config.json and prepare what the enabled jobs need.

        Jobs whose prerequisites are missing (no card, no simulator profile, no SNMP, ...) are dropped
        from self.enabled.
        """
        st = self.dev.get("/api/status")
        info = {"host": self.a.host, "firmware": st.get("device", {}).get("firmware"),
                "idf": st.get("device", {}).get("idf"), "uptime_s": st.get("uptime_s"),
                "reset_reason": st.get("power", {}).get("reset_reason"), "start": now_iso(),
                "enabled": self.enabled, "config": self.cfg, "first": self.first}
        self.last_uptime = st.get("uptime_s")
        self.rec.event("start", f"firmware {info['firmware']} uptime {info['uptime_s']} s "
                                f"reset_reason {info['reset_reason']} jobs {','.join(self.enabled)}")
        # Boards without some hardware (ESP32-S3-GEEK: no audio, sensors, battery): skip the jobs
        # that need it; REST and MCP then check the "not available on this board" answers instead.
        board = st.get("board") or {}
        self.features = board.get("features") or {}
        if board:
            self.rec.event("setup", f"board {board.get('id')} ({board.get('model')}), features " +
                           ",".join(k for k, v in self.features.items() if v))
        if self.features.get("audio") is False:
            gone = [j for j in ("audio", "live") if j in self.enabled]
            self.enabled = [j for j in self.enabled if j not in ("audio", "live")]
            if gone:
                self.rec.event("setup", f"board has no audio: {','.join(gone)} skipped")
        need_sd = {"sd", "ftp", "image", "http", "audio"} & set(self.enabled)
        if need_sd:
            sd = self.dev.get("/api/sd")
            if not sd.get("mounted"):
                self.rec.event("setup", "no SD card mounted: sd, ftp, image, http, audio disabled")
                self.enabled = [j for j in self.enabled if j not in need_sd]
            else:
                self.dev.mkdir("/soak")
        if "http" in self.enabled:
            self.run_op("setup", "http_sim", self.setup_http)
            if not self.sim:
                self.enabled.remove("http")
        if "snmp" in self.enabled:
            self.run_op("setup", "snmp", self.setup_snmp)
            if not self.snmp:
                self.enabled.remove("snmp")
        if "image" in self.enabled:
            self.run_op("setup", "image", self.setup_image)
            if not self.images:
                self.enabled.remove("image")
        info["enabled"] = self.enabled
        with open(os.path.join(self.out, "config.json"), "w") as f:
            json.dump(info, f, indent=1)

    def setup_http(self):
        """Upload a small and a big test file into the active HTTP simulator profile's www/soak/."""
        s = self.dev.get("/api/sim/http")
        prof = s.get("profile")
        if not prof:
            raise Skip(f"HTTP simulator has no active profile (state {s.get('state')}); http job off")
        c = s.get("config", {})
        sim = {"profile": prof,
               "http_port": c.get("http_port", 80) if c.get("http_enabled", True) else 0,
               "https_port": c.get("https_port", 443) if c.get("https_enabled", True) else 0}
        base = f"/http/{prof}/www/soak"
        self.dev.mkdir(base)
        small = os.urandom(3000).hex().encode()          # 6 KB of text
        self.dev.sd_put(base + "/small.txt", small)
        sim["small_sha"] = hashlib.sha256(small).hexdigest()
        big = os.urandom(int(self.cfg["http_big_size"]))
        self.dev.sd_put(base + "/big.bin", big, timeout=max(120, len(big) / 200_000))
        sim["big_sha"], sim["big_len"] = hashlib.sha256(big).hexdigest(), len(big)
        sim["base"] = base
        self.sim = sim
        return f"profile {prof} ports {sim['http_port']}/{sim['https_port']}, big {len(big)} B"

    def setup_snmp(self):
        """Check that the firmware has SNMP and snmpbulkwalk exists; add the temporary v3 user 'soak'.

        The net-snmp tools get a private, empty config dir (snmp_dir) so local snmp.conf files do
        not change the walks.
        """
        st, _, data = self.dev.request("GET", "/api/snmp")
        if st != 200:
            raise Skip(f"no SNMP in this firmware (GET /api/snmp -> {st}); snmp job off")
        if not shutil.which("snmpbulkwalk"):
            raise Skip("snmpbulkwalk not installed (apt install snmp); snmp job off")
        j = json.loads(data)
        cfg = j.get("config", j)
        ver = cfg.get("versions", {})
        snmp = {"community": cfg.get("community", "public"), "v2c": ver.get("v2c", True),
                "v3": False}
        if ver.get("v3"):
            self.dev.request("DELETE", "/api/snmp/users?name=soak")
            self.dev.json("POST", "/api/snmp/users",
                          {"name": "soak", "auth": "sha", "auth_pass": "soakauth123", "priv": "aes",
                           "priv_pass": "soakpriv123", "access": "ro", "view": "device"},
                          timeout=60)
            snmp["v3"] = True
        self.snmp_dir = tempfile.mkdtemp(prefix="soak-snmp-")
        self.snmp = snmp
        return f"community {snmp['community']} v2c {snmp['v2c']} v3 {snmp['v3']}"

    def setup_image(self):
        """Remember the image on screen and upload the two soak test BMPs."""
        d = self.dev.get("/api/display")
        self.orig_image = d.get("image")
        for i, name in enumerate(("a", "b")):
            path = f"/images/soak-{name}.bmp"
            self.dev.sd_put(path, make_bmp(200, 190, i + 1))
            self.images.append(path)
        return f"screen had {json.dumps(self.orig_image)[:200]}"

    def teardown(self):
        """Remove everything the harness created and put the original image back."""
        self.rec.event("teardown", "restoring the device")
        if self.orig_image is not None and self.images:
            self.run_op("teardown", "restore_image", self.restore_image)
            for p in self.images:
                self.run_op("teardown", "delete_image", lambda p=p: self.dev.sd_delete(p, retry_busy_s=60))
        if self.sim:
            for f in ("small.txt", "big.bin"):
                self.run_op("teardown", "http_files",
                            lambda f=f: self.dev.sd_delete(f"{self.sim['base']}/{f}", retry_busy_s=10))
            self.run_op("teardown", "http_dir", lambda: self.dev.sd_delete(self.sim["base"]))
        if self.snmp and self.snmp.get("v3"):
            self.run_op("teardown", "snmp_user",
                        lambda: self.dev.request("DELETE", "/api/snmp/users?name=soak")[0])
        if self.snmp_dir:
            shutil.rmtree(self.snmp_dir, ignore_errors=True)
        if {"sd", "ftp", "audio"} & set(self.a_enabled_initial):
            self.run_op("teardown", "soak_dir", self.cleanup_soak_dir)

    def restore_image(self):
        """Show again what was on the screen before the run (image file or plain colour)."""
        o = self.orig_image or {}
        if o.get("kind") == "file" and o.get("path"):
            body = {"path": o["path"]}
            for k in ("rotate", "fit", "dither"):
                if k in o:
                    body[k] = o[k]
            self.dev.json("POST", "/api/display/image", body, timeout=120)
            return f"image {o['path']}"
        if o.get("kind") == "color":
            self.dev.json("POST", "/api/display/clear", {"color": o.get("color", "white")}, timeout=120)
            return f"colour {o.get('color')}"
        self.dev.json("POST", "/api/display/clear", {"color": "white"}, timeout=120)
        return "the screen had no image: cleared to white (the placeholder cannot be restored)"

    def cleanup_soak_dir(self):
        """Delete the files left in /soak and then the directory itself."""
        st, _, data = self.dev.request("GET", "/api/sd/list?path=/soak&limit=0")
        if st != 200:
            return f"list /soak: {st}"
        for e in json.loads(data).get("entries", []):
            if not e.get("dir"):
                self.dev.sd_delete("/soak/" + e["name"], retry_busy_s=10)
        self.dev.sd_delete("/soak")
        return "removed /soak"

    # ---------------- jobs

    def job_mem(self):
        """Poll /api/status and /api/sys/memory, record heaps, sockets and task stacks.

        Detects reboots (uptime going back by more than 5 s) and logs unreachable / reachable
        events; the unreachable event is logged after 1, 3, 10 and every 60 failed polls.
        """
        try:
            st = self.dev.get("/api/status")
            m = self.dev.get("/api/sys/memory")
        except (OSError, http.client.HTTPException, Fail, Busy) as e:
            self.unreachable += 1
            if self.unreachable in (1, 3, 10) or self.unreachable % 60 == 0:
                self.rec.event("unreachable", f"{self.unreachable} polls in a row: {e}")
            raise
        if self.unreachable:
            self.rec.event("reachable", f"after {self.unreachable} failed polls")
            self.unreachable = 0
        up = st.get("uptime_s", 0)
        rr = st.get("power", {}).get("reset_reason", "")
        if self.last_uptime is not None and up + 5 < self.last_uptime:
            self.rec.event("reboot", f"uptime {self.last_uptime} -> {up} s, reset_reason {rr}, "
                                     f"firmware {st.get('device', {}).get('firmware')}")
        self.last_uptime = up
        i, d, p, s = m.get("internal", {}), m.get("dma", {}), m.get("psram", {}), m.get("sockets", {})
        self.rec.mem([up, rr, i.get("free"), i.get("min_free"), i.get("largest"), i.get("blocks"),
                      d.get("free"), d.get("min_free"), d.get("largest"), p.get("free"),
                      p.get("min_free"), p.get("largest"), p.get("blocks"), s.get("open"),
                      s.get("tcp"), s.get("udp")])
        for t in m.get("tasks", []):
            key = f"{t.get('name')}/p{t.get('prio')}/{t.get('stack_in')}"
            self.rec.task([up, key, t.get("prio"), t.get("stack_in"), t.get("stack_free_min")])
        return f"int {i.get('free')} min {i.get('min_free')} big {i.get('largest')} psram {p.get('free')} sock {s.get('open')}"

    # Read-only endpoints job_rest cycles through (one per run).
    REST_PATHS = ["/api/status", "/api/sensors", "/api/sd", "/api/display", "/api/audio", "/api/ftp",
                  "/api/sim/http", "/api/wifi", "/api/time", "/api/sensors/history?minutes=60&points=60"]

    def job_rest(self):
        """GET the next read-only REST endpoint and check it answers valid JSON.

        A 404 from optional features (audio, HTTP simulator, SNMP) counts as a skip.
        """
        paths = list(self.REST_PATHS)
        if self.snmp:
            paths += ["/api/snmp", "/api/sim/snmp"]
        path = paths[self.rest_i % len(paths)]
        self.rest_i += 1

        feature = "sensors" if path.startswith("/api/sensors") else "audio" if path.startswith("/api/audio") else None
        missing = feature is not None and self.features.get(feature) is False

        def go():
            st, _, data = self.dev.request("GET", path)
            if st in (409, 503):
                raise Busy(f"{st}")
            if missing:
                if st != 501 or b"not available on this board" not in data:
                    raise Fail(f"wanted 501 not available, got {st} {data[:150]!r}")
                return "501 not available on this board (expected)"
            if st == 404 and path in ("/api/audio", "/api/sim/http", "/api/snmp", "/api/sim/snmp"):
                raise Skip("404")
            if st != 200:
                raise Fail(f"{st} {data[:150]!r}")
            json.loads(data)
            return f"{len(data)} B"
        self.run_op("rest", path.split("?")[0], go)

    def job_mcp(self):
        """MCP round: tools/list (expects at least 10 tools) and three read-only tool calls."""
        def tools_list():
            r = self.dev.mcp("tools/list", {})
            n = len(r.get("tools", []))
            if n < 10:
                raise Fail(f"only {n} tools")
            return f"{n} tools"
        self.run_op("mcp", "tools/list", tools_list)

        def call(name, args=None):
            def go():
                r = self.dev.tool(name, args)
                return f"{len(json.dumps(r))} B"
            return go
        if self.features.get("sensors") is False:
            def sensor_na():
                r = self.dev.mcp("tools/call", {"name": "sensor_read", "arguments": {}})
                text = " ".join(c.get("text", "") for c in r.get("content", []))
                if not r.get("isError") or "not available on this board" not in text:
                    raise Fail(f"sensor_read on a board without sensors: {text[:150]}")
                return "tool error: not available on this board (expected)"
            self.run_op("mcp", "sensor_read", sensor_na)
        else:
            self.run_op("mcp", "sensor_read", call("sensor_read"))
        self.run_op("mcp", "display_status", call("display_status"))
        self.run_op("mcp", "sd_list", call("sd_list", {"path": "/", "limit": 50}))

    def job_sd(self):
        """Upload a random sd_size file under /soak, read it back and compare sha256, then delete it."""
        n = self.seq()
        path = f"/soak/sd-{n}.bin"
        data = os.urandom(int(self.cfg["sd_size"]))
        sha = hashlib.sha256(data).hexdigest()
        put_ok = self.run_op("sd", "put", lambda: self.dev.sd_put(path, data) or f"{len(data)} B")
        if put_ok != "ok":
            return

        def get():
            ln, got = self.dev.sd_get_sha(path)
            if got != sha or ln != len(data):
                raise Fail(f"sha256/length mismatch ({ln} B)")
            return f"{ln} B sha ok"
        self.run_op("sd", "get", get)
        self.run_op("sd", "delete", lambda: self.dev.sd_delete(path, retry_busy_s=10))

    def ftp_connect(self):
        """Open an anonymous FTP session to port 21; a 421 greeting (too many sessions) is Busy."""
        f = ftplib.FTP(timeout=self.dev.timeout())
        try:
            f.connect(self.a.host, 21)
            f.login()
        except ftplib.error_temp as e:
            f.close()
            if str(e).startswith("421"):
                raise Busy(f"FTP {e}")
            raise
        except BaseException:
            f.close()
            raise
        return f

    def job_ftp(self):
        """FTP round on one session: STOR a random file, RETR it and compare sha256, then DELE."""
        n = self.seq()
        path = f"/soak/ftp-{n}.bin"
        data = os.urandom(int(self.cfg["ftp_size"]))
        sha = hashlib.sha256(data).hexdigest()
        holder = {}

        def put():
            holder["f"] = self.ftp_connect()
            holder["f"].storbinary(f"STOR {path}", io.BytesIO(data), blocksize=32768)
            return f"{len(data)} B"
        if self.run_op("ftp", "stor", put) != "ok":
            if "f" in holder:
                self._ftp_close(holder["f"])
            return
        f = holder["f"]

        def get():
            h = hashlib.sha256()
            cnt = [0]

            def cb(b):
                h.update(b)
                cnt[0] += len(b)
            f.retrbinary(f"RETR {path}", cb, blocksize=32768)
            if h.hexdigest() != sha or cnt[0] != len(data):
                raise Fail(f"sha256/length mismatch ({cnt[0]} B)")
            return f"{cnt[0]} B sha ok"
        self.run_op("ftp", "retr", get)

        def dele():
            try:
                f.delete(path)
            except ftplib.error_perm as e:
                if "busy" in str(e).lower():
                    raise Busy(str(e))
                raise
            return "ok"
        self.run_op("ftp", "dele", dele)
        self._ftp_close(f)

    @staticmethod
    def _ftp_close(f):
        """QUIT the FTP session, or just close the socket if that fails."""
        try:
            f.quit()
        except (OSError, ftplib.Error, EOFError):
            f.close()

    def http_get(self, tls, path, sha, length=None):
        """GET a file from the HTTP simulator (HTTP or HTTPS port) and check its sha256.

        Skips when that listener is disabled in the profile; large files report throughput.
        """
        port = self.sim["https_port"] if tls else self.sim["http_port"]
        if not port:
            raise Skip("listener disabled")
        h = hashlib.sha256()
        t = time.monotonic()
        st, _, n = self.dev.request("GET", path, port=port, tls=tls, sink=h.update,
                                    timeout=max(self.dev.timeout(), (length or 0) / 100_000))
        dt = time.monotonic() - t
        if st == 503:
            raise Busy("503")
        if st != 200:
            raise Fail(f"HTTP {st}")
        if h.hexdigest() != sha:
            raise Fail(f"sha256 mismatch ({n} B)")
        return f"{n} B {n / dt / 1e6:.2f} MB/s" if n > 100_000 else f"{n} B"

    def job_http(self):
        """Fetch the small test file over HTTP and over HTTPS."""
        self.run_op("http", "get_small", lambda: self.http_get(False, "/soak/small.txt", self.sim["small_sha"]))
        self.run_op("https", "get_small", lambda: self.http_get(True, "/soak/small.txt", self.sim["small_sha"]))

    def job_http_big(self):
        """Fetch the big test file, alternating HTTP and HTTPS between runs."""
        tls = self.big_i % 2 == 1
        self.big_i += 1
        self.run_op("https" if tls else "http", "get_big",
                    lambda: self.http_get(tls, "/soak/big.bin", self.sim["big_sha"], self.sim["big_len"]))

    def snmp_walk(self, args, oid, min_rows):
        """Run snmpbulkwalk (5 s timeout, 1 retry, 25 repetitions) and count the returned rows.

        Fails on a non-zero exit code or fewer than min_rows rows.
        """
        env = dict(os.environ, SNMPCONFPATH=self.snmp_dir, SNMP_PERSISTENT_DIR=self.snmp_dir, MIBS="")
        cmd = ["snmpbulkwalk"] + args + ["-On", "-t", "5", "-r", "1", "-Cr25", self.a.host, oid]
        p = subprocess.run(cmd, capture_output=True, text=True, env=env, timeout=300)
        rows = [ln for ln in p.stdout.splitlines() if ln.startswith(".")]
        if p.returncode != 0:
            err = (p.stderr.strip().splitlines() or ["?"])[-1]
            raise Fail(f"rc {p.returncode} after {len(rows)} rows: {err[:150]}")
        if len(rows) < min_rows:
            raise Fail(f"only {len(rows)} rows")
        return f"{len(rows)} rows"

    def job_snmp(self):
        """SNMP round: v2c walk of MIB-II, v3 authPriv walks of IF-MIB and the private (enterprises)
        branch, then a v2c walk of the next ready dataset (dataset name used as community).
        """
        s = self.snmp
        if s["v2c"]:
            self.run_op("snmp", "v2c_mib2", lambda: self.snmp_walk(["-v2c", "-c", s["community"]], "1.3.6.1.2.1", 50))
        if s["v3"]:
            v3 = ["-v3", "-l", "authPriv", "-u", "soak", "-a", "SHA", "-A", "soakauth123", "-x", "AES",
                  "-X", "soakpriv123"]
            self.run_op("snmp", "v3_ifmib", lambda: self.snmp_walk(v3, "1.3.6.1.2.1.2", 10))
            self.run_op("snmp", "v3_private", lambda: self.snmp_walk(v3, "1.3.6.1.4.1", 1))

        def dataset():
            st, _, data = self.dev.request("GET", "/api/sim/snmp")
            if st != 200:
                raise Skip(f"/api/sim/snmp {st}")
            ready = [d for d in json.loads(data).get("datasets", [])
                     if d.get("state") == "ready" and d.get("enabled", True) and not d.get("flagged")]
            if not ready:
                raise Skip("no ready dataset on the card")
            d = ready[self.ds_i % len(ready)]
            self.ds_i += 1
            return d["name"] + ": " + self.snmp_walk(["-v2c", "-c", d["name"]], "1", 1)
        if s["v2c"]:
            self.run_op("snmp", "v2c_dataset", dataset)

    def job_image(self):
        """Show the next soak image and wait (up to 120 s) for the display refresh to complete
        without error (e-paper: about 21 s; the GEEK LCD is much faster).
        """
        path = self.images[self.image_i % len(self.images)]
        self.image_i += 1
        before = {}

        def set_image():
            before.update(self.dev.get("/api/display"))
            self.dev.json("POST", "/api/display/image", {"path": path, "fit": "fit"}, timeout=120)
            return path
        if self.run_op("image", "set", set_image) != "ok":
            return

        def refresh():
            n0 = before.get("refresh_count", 0)
            end = time.monotonic() + 120
            while time.monotonic() < end and not self.stop.is_set():
                d = self.dev.get("/api/display")
                if d.get("refresh_count", 0) > n0 and not d.get("refreshing"):
                    err = d.get("last_error", "ESP_OK")
                    if err not in ("ESP_OK", None):
                        raise Fail(f"last_error {err}")
                    return f"refresh #{d.get('refresh_count')}"
                time.sleep(2)
            raise Fail("no completed refresh within 120 s")
        self.run_op("image", "refresh", refresh)

    def audio_wait(self, modes, timeout):
        """Poll /api/audio every 0.5 s until its mode is one of `modes`; Fail on timeout."""
        end = time.monotonic() + timeout
        s = {}
        while time.monotonic() < end and not self.stop.is_set():
            s = self.dev.get("/api/audio")
            if s.get("mode") in modes:
                return s
            time.sleep(0.5)
        raise Fail(f"audio mode {s.get('mode')} after {timeout:.0f} s, wanted {modes}")

    def job_audio(self):
        """Audio round under audio_lock: beep, record record_seconds, check the WAV header and length,
        play it back and delete it.
        """
        with self.audio_lock:
            def beep():
                self.dev.json("POST", "/api/audio/beep", {"pattern": "double"})
                return "double"
            if self.run_op("audio", "beep", beep) == "busy":
                return
            time.sleep(2)
            secs = int(self.cfg["record_seconds"])
            holder = {}

            def record():
                self.audio_wait(("idle",), 10)
                r = self.dev.json("POST", "/api/audio/record", {"max_seconds": secs})
                holder["path"] = r.get("path")
                if not holder["path"]:
                    raise Fail(f"no path in {r}")
                try:
                    self.audio_wait(("idle",), secs + 15)
                except Fail:
                    self.dev.json("POST", "/api/audio/record/stop", {})
                    raise
                return holder["path"]
            if self.run_op("audio", "record", record) != "ok":
                if holder.get("path"):
                    self.run_op("audio", "delete", lambda: self.dev.sd_delete(holder["path"], retry_busy_s=20))
                return
            path = holder["path"]

            def check_file():
                st, _, b = self.dev.request("GET", "/api/sd/file?path=" + urllib.parse.quote(path),
                                            timeout=60, gate=False)
                if st != 200:
                    raise Fail(f"GET {st}")
                if len(b) < 44 or b[:4] != b"RIFF" or b[8:12] != b"WAVE":
                    raise Fail("not a RIFF/WAVE file")
                rate = struct.unpack("<I", b[24:28])[0] if b[12:16] == b"fmt " else 16000
                secs_got = (len(b) - 44) / (2 * max(rate, 1))
                if secs_got < secs * 0.7:
                    raise Fail(f"{secs_got:.1f} s of audio, wanted ~{secs}")
                return f"{len(b)} B, {secs_got:.1f} s at {rate} Hz"
            self.run_op("audio", "check_wav", check_file)

            def play():
                self.dev.json("POST", "/api/audio/play", {"path": path})
                self.audio_wait(("idle",), secs + 20)
                return "played"
            self.run_op("audio", "play", play)
            self.run_op("audio", "delete", lambda: self.dev.sd_delete(path, retry_busy_s=20))

    def job_live(self):
        """Listen to the live audio WebSocket for live_seconds under audio_lock.

        Checks that the stream lasts (>= 90 %), the sample rate is 15000-16500 samples/s (16 kHz
        16-bit mono, 2 bytes per sample) and no gap between messages exceeds 1 s.
        """
        secs = float(self.cfg["live_seconds"])
        with self.audio_lock:
            def go():
                try:
                    before = self.dev.get("/api/audio").get("live_dropped", 0)
                except (Fail, Busy):
                    before = 0
                ws = WebSocket(self.a.host, self.a.port, "/api/audio/live", self.dev.timeout())
                ws.s.settimeout(5)
                samples, msgs, gap_max, texts = 0, 0, 0.0, []
                t0 = last = time.monotonic()
                try:
                    while time.monotonic() - t0 < secs and not self.stop.is_set():
                        op, data = ws.recv()
                        tnow = time.monotonic()
                        if op == 0x2:
                            samples += len(data) // 2
                            msgs += 1
                            gap_max = max(gap_max, tnow - last)
                            last = tnow
                        elif op == 0x1:
                            texts.append(data.decode(errors="replace")[:100])
                            if "busy" in texts[-1]:
                                raise Busy(f"live: {texts[-1]}")
                        elif op == 0x8:
                            break
                finally:
                    ws.close()
                dur = max(time.monotonic() - t0, 0.001)
                time.sleep(1)
                try:
                    after = self.dev.get("/api/audio").get("live_dropped", 0)
                except (Fail, Busy):
                    after = before
                sps = samples / dur
                detail = (f"{dur:.0f} s, {msgs} msgs, {sps:.0f} samples/s, max gap {gap_max * 1000:.0f} ms, "
                          f"live_dropped +{after - before}")
                if dur < secs * 0.9:
                    raise Fail("stream ended early: " + detail)
                if not 15000 <= sps <= 16500:
                    raise Fail("rate off: " + detail)
                if gap_max > 1.0:
                    raise Fail("gap: " + detail)
                return detail
            self.run_op("live", "listen", go)

    # ---------------- scheduling

    def loop(self, name, interval, first, fn):
        """Job thread body: run fn every `interval` s, first at `first` s after start, until stop.

        Exceptions are recorded, never raised. If a run overruns, the schedule restarts from now
        instead of trying to catch up.
        """
        nxt = self.t0 + first
        while not self.stop.is_set():
            delay = nxt - time.monotonic()
            if delay > 0 and self.stop.wait(delay):
                break
            try:
                fn()
            except (Busy, Fail, Skip, OSError, http.client.HTTPException, ValueError, KeyError) as e:
                if name != "mem":
                    self.rec.op(name, "job", "error", 0, f"{type(e).__name__}: {e}")
                else:
                    self.rec.op("mem", "poll", "error", 0, f"{type(e).__name__}: {e}")
            except Exception as e:      # keep the soak alive whatever happens
                self.rec.op(name, "job", "error", 0, f"unexpected {type(e).__name__}: {e}")
            nxt += interval
            if nxt < time.monotonic():
                nxt = time.monotonic() + interval

    def start_threads(self):
        """Start one daemon thread per enabled job (plus http_big, 60 s after the first http run)."""
        c, f = self.cfg, self.first
        spec = {"mem": (c["mem_interval"], self.job_mem), "rest": (c["rest_interval"], self.job_rest),
                "mcp": (c["mcp_interval"], self.job_mcp), "sd": (c["sd_interval"], self.job_sd),
                "ftp": (c["ftp_interval"], self.job_ftp), "http": (c["http_interval"], self.job_http),
                "snmp": (c["snmp_interval"], self.job_snmp), "image": (c["image_interval"], self.job_image),
                "audio": (c["audio_interval"], self.job_audio), "live": (c["live_interval"], self.job_live)}
        self.threads = []
        for name in self.enabled:
            iv, fn = spec[name]
            if name == "mem":
                fn = self.mem_wrapped
            self.threads.append(threading.Thread(target=self.loop, args=(name, float(iv), float(f[name]), fn),
                                                 name=name, daemon=True))
            if name == "http":
                self.threads.append(threading.Thread(
                    target=self.loop, args=("http_big", float(c["http_big_interval"]),
                                            float(f["http"]) + 60, self.job_http_big),
                    name="http_big", daemon=True))
        for t in self.threads:
            t.start()

    def mem_wrapped(self):
        """Memory job entry point: run job_mem through run_op so polls are recorded as ops."""
        self.run_op("mem", "poll", self.job_mem)


def load_cfg(a):
    """Build the run config from DEFAULTS, the --quick profile and --set overrides.

    Returns (cfg, first-run offsets, duration in s or None).
    """
    cfg = dict(DEFAULTS)
    first = dict(FIRST)
    dur = None
    if a.quick:
        dur = parse_duration(a.quick)
        q, qf = quick_profile(dur)
        cfg.update(q)
        first.update(qf)
    if a.hours:
        dur = a.hours * 3600
    for kv in a.set or []:
        k, _, v = kv.partition("=")
        if k not in DEFAULTS:
            sys.exit(f"unknown --set key {k!r}; see `soak.py defaults`")
        cfg[k] = parse_size(v) if k.endswith("_size") else float(v)
    return cfg, first, dur


def cmd_run(a):
    """`soak.py run`: set up, run the jobs for the duration (or until SIGINT/SIGTERM), tear down
    and write the report. Exit status 0 when the overall verdict is PASS.
    """
    a.disable = set(x for x in (a.disable or "").split(",") if x)
    bad = a.disable - set(JOBS)
    if bad:
        sys.exit(f"unknown job(s) in --disable: {','.join(sorted(bad))}")
    cfg, first, dur = load_cfg(a)
    if dur is None:
        sys.exit("give --hours N or --quick DURATION (for example --quick 10m)")
    out = a.out or time.strftime("soak-%Y%m%d-%H%M%S")
    os.makedirs(out, exist_ok=True)
    s = Soak(a, cfg, first, out)
    s.a_enabled_initial = list(s.enabled)
    print(f"soak: {a.host}:{a.port} for {dur / 3600:.2f} h, output in {out}/", flush=True)

    def on_signal(sig, _frm):
        if not s.stop.is_set():
            print(f"\nsignal {sig}: stopping, then teardown and report", flush=True)
            s.rec.event("stopped", f"signal {sig}")
            s.stop.set()
    signal.signal(signal.SIGINT, on_signal)
    signal.signal(signal.SIGTERM, on_signal)
    try:
        s.setup()
    except (OSError, http.client.HTTPException, Fail, Busy) as e:
        s.rec.event("setup_failed", f"{type(e).__name__}: {e}")
        s.rec.close()
        sys.exit(f"setup failed: {e}")
    s.start_threads()
    end = time.monotonic() + dur
    while not s.stop.is_set() and time.monotonic() < end:
        s.stop.wait(min(5, max(0.1, end - time.monotonic())))
        if a.progress and int(time.monotonic() - s.t0) % int(a.progress) < 5:
            errs = sum(v for (svc, r), v in s.rec.counts.items() if r == "error")
            print(f"{now_iso()} progress: {(time.monotonic() - s.t0) / 60:.0f} min, {errs} errors", flush=True)
    s.stop.set()
    for t in s.threads:
        t.join(timeout=180)
    s.rec.event("end", f"ran {(time.monotonic() - s.t0) / 3600:.2f} h")
    try:
        s.teardown()
    except Exception as e:              # report anyway
        s.rec.event("teardown_failed", f"{type(e).__name__}: {e}")
    s.rec.close()
    verdict = report(out)
    sys.exit(0 if verdict else 1)


# ----------------------------------------------------------------------------------------------
# report

def read_csv(path):
    """Read a CSV file into a list of dicts; empty list when the file is missing."""
    if not os.path.exists(path):
        return []
    with open(path, newline="", encoding="utf-8") as f:
        return list(csv.DictReader(f))


def num(v):
    """float(v), or None when v is empty or not a number."""
    try:
        return float(v)
    except (TypeError, ValueError):
        return None


def pct(vals, p):
    """p-th percentile of vals with linear interpolation; None for an empty list."""
    if not vals:
        return None
    v = sorted(vals)
    k = (len(v) - 1) * p / 100
    lo, hi = math.floor(k), math.ceil(k)
    return v[lo] + (v[hi] - v[lo]) * (k - lo)


def linfit(xs, ys):
    """Least squares y = a + b x; returns (slope, r2, residual stdev)."""
    n = len(xs)
    if n < 3:
        return None
    mx, my = sum(xs) / n, sum(ys) / n
    sxx = sum((x - mx) ** 2 for x in xs)
    if sxx == 0:
        return None
    sxy = sum((x - mx) * (y - my) for x, y in zip(xs, ys))
    b = sxy / sxx
    a = my - b * mx
    ss_res = sum((y - (a + b * x)) ** 2 for x, y in zip(xs, ys))
    ss_tot = sum((y - my) ** 2 for y in ys)
    r2 = 1 - ss_res / ss_tot if ss_tot else 0.0
    return b, r2, math.sqrt(ss_res / max(1, n - 2))


def segments(mem):
    """Splits the memory rows at reboots (uptime going down)."""
    segs, cur, last = [], [], None
    for r in mem:
        up = num(r["uptime_s"])
        if up is None:
            continue
        if last is not None and up + 5 < last and cur:
            segs.append(cur)
            cur = []
        cur.append(r)
        last = up
    if cur:
        segs.append(cur)
    return segs


# Characters of the text sparkline, from lowest to highest value.
SPARK = " .:-=+*#%@"


def spark(vals, width=72):
    """Render vals as a one-line text sparkline of at most `width` characters (slice minimum)."""
    vals = [v for v in vals if v is not None]
    if not vals:
        return ""
    if len(vals) > width:
        step = len(vals) / width
        vals = [min(vals[int(i * step):int((i + 1) * step)] or [vals[-1]]) for i in range(width)]
    lo, hi = min(vals), max(vals)
    if hi == lo:
        return SPARK[5] * len(vals)
    return "".join(SPARK[int((v - lo) / (hi - lo) * (len(SPARK) - 1))] for v in vals)


def svg_chart(mem, reboots_at, path):
    """Three stacked panels over the run: internal heap (free, min, largest), PSRAM free, sockets."""
    pts = [(num(r["elapsed_s"]), r) for r in mem if num(r["elapsed_s"]) is not None]
    if len(pts) < 2:
        return False
    W, H, L, R, T, PH, GAP = 900, 560, 70, 20, 30, 140, 40
    x0, x1 = pts[0][0], pts[-1][0]
    xs = lambda t: L + (t - x0) / max(x1 - x0, 1) * (W - L - R)
    panels = [("Internal heap (KB)", [("int_free", "#2a6fdb"), ("int_min", "#d9534f"), ("int_largest", "#5cb85c")], 1024),
              ("PSRAM free (MB)", [("psram_free", "#8e44ad")], 1048576),
              ("Open sockets", [("sock_open", "#e67e22")], 1)]
    out = [f'<svg xmlns="http://www.w3.org/2000/svg" width="{W}" height="{H}" viewBox="0 0 {W} {H}" '
           f'font-family="sans-serif" font-size="11">', f'<rect width="{W}" height="{H}" fill="#fff"/>']
    for pi, (title, series, div) in enumerate(panels):
        top = T + pi * (PH + GAP)
        vals = [num(r[k]) / div for _, r in pts for k, _ in series if num(r[k]) is not None]
        if not vals:
            continue
        lo, hi = min(vals), max(vals)
        if hi - lo < 1e-9:
            lo, hi = lo - 1, hi + 1
        pad = (hi - lo) * 0.08
        lo, hi = lo - pad, hi + pad
        ys = lambda v: top + PH - (v - lo) / (hi - lo) * PH
        out.append(f'<text x="{L}" y="{top - 8}" font-weight="bold">{title}</text>')
        out.append(f'<rect x="{L}" y="{top}" width="{W - L - R}" height="{PH}" fill="none" stroke="#999"/>')
        for k in range(5):
            v = lo + (hi - lo) * k / 4
            y = ys(v)
            out.append(f'<line x1="{L}" x2="{W - R}" y1="{y:.1f}" y2="{y:.1f}" stroke="#eee"/>')
            out.append(f'<text x="{L - 6}" y="{y + 4:.1f}" text-anchor="end">{v:.1f}</text>')
        for t in reboots_at:
            out.append(f'<line x1="{xs(t):.1f}" x2="{xs(t):.1f}" y1="{top}" y2="{top + PH}" stroke="#d9534f" '
                       f'stroke-dasharray="4 3"/>')
        lx = L + 160
        for key, col in series:
            line = " ".join(f"{xs(t):.1f},{ys(num(r[key]) / div):.1f}" for t, r in pts if num(r[key]) is not None)
            out.append(f'<polyline fill="none" stroke="{col}" stroke-width="1.5" points="{line}"/>')
            out.append(f'<rect x="{lx}" y="{top - 17}" width="10" height="10" fill="{col}"/>'
                       f'<text x="{lx + 14}" y="{top - 8}">{key}</text>')
            lx += 110
    yb = T + 3 * (PH + GAP) - GAP + 16
    for k in range(7):
        t = x0 + (x1 - x0) * k / 6
        out.append(f'<text x="{xs(t):.1f}" y="{yb}" text-anchor="middle">{t / 3600:.2f} h</text>')
    out.append(f'<text x="{W - R}" y="{yb + 16}" text-anchor="end" fill="#d9534f">dashed red = reboot</text>')
    out.append("</svg>")
    with open(path, "w", encoding="utf-8") as f:
        f.write("\n".join(out))
    return True


def report(out):
    """Build report.md (and chart.svg) from the CSV files in `out`; returns True on overall PASS.

    Checks: no reboot, per-service error rate, internal heap minimum, per-boot-segment leak fits
    (a slope beyond its limit that also drifts more than twice the noise counts as a leak) and
    critical task stacks.
    """
    cfgp = os.path.join(out, "config.json")
    info = json.load(open(cfgp)) if os.path.exists(cfgp) else {}
    cfg = dict(DEFAULTS)
    cfg.update(info.get("config", {}))
    ops = read_csv(os.path.join(out, "ops.csv"))
    mem = read_csv(os.path.join(out, "memory.csv"))
    tasks = read_csv(os.path.join(out, "tasks.csv"))
    events = read_csv(os.path.join(out, "events.csv"))
    L = []
    verdicts = []

    def verdict(ok, text):
        verdicts.append((ok, text))

    dur_h = (num(mem[-1]["elapsed_s"]) - num(mem[0]["elapsed_s"])) / 3600 if len(mem) > 1 else 0
    L.append(f"# Soak report: {info.get('host', '?')}, firmware {info.get('firmware', '?')}")
    L.append("")
    L.append(f"- Start {info.get('start', '?')}, {dur_h:.2f} h of memory samples ({len(mem)} polls), "
             f"{len(ops)} operations.")
    L.append(f"- Jobs: {', '.join(info.get('enabled', []))}.")
    L.append(f"- Device at start: uptime {info.get('uptime_s')} s, reset reason {info.get('reset_reason')}, "
             f"IDF {info.get('idf')}.")
    L.append("")

    # reboots
    reboots = [e for e in events if e["kind"] == "reboot"]
    unreach = [e for e in events if e["kind"] == "unreachable"]
    verdict(not reboots, f"no reboot ({len(reboots)} seen)")

    # ops
    by = {}
    for r in ops:
        if r["service"] in ("setup", "teardown"):
            continue
        by.setdefault((r["service"], r["op"]), []).append(r)
    svc_tot = {}
    rows = []
    for (svc, op), rs in sorted(by.items()):
        cnt = {k: sum(1 for r in rs if r["result"] == k) for k in ("ok", "busy", "error", "skip")}
        lat = [num(r["ms"]) for r in rs if r["result"] == "ok" and num(r["ms"]) is not None]
        t = svc_tot.setdefault(svc, [0, 0])
        t[0] += cnt["ok"] + cnt["error"]
        t[1] += cnt["error"]
        f = lambda v: "" if v is None else f"{v:.0f}"
        rows.append(f"| {svc} | {op} | {len(rs)} | {cnt['ok']} | {cnt['busy']} | {cnt['error']} | {cnt['skip']} | "
                    f"{f(pct(lat, 50))} | {f(pct(lat, 95))} | {f(max(lat) if lat else None)} |")
    for svc, (n, e) in sorted(svc_tot.items()):
        if n == 0:
            continue
        p = 100 * e / n
        verdict(p <= cfg["max_error_pct"], f"{svc}: {e} errors in {n} ops ({p:.2f} %, limit {cfg['max_error_pct']} %)")

    # memory
    segs = segments(mem)
    reboot_t = [num(s[0]["elapsed_s"]) for s in segs[1:]]
    col = lambda k: [num(r[k]) for r in mem if num(r[k]) is not None]
    leak_rows = []
    if mem:
        i_free, i_min, i_big = col("int_free"), col("int_min"), col("int_largest")
        p_free, socks = col("psram_free"), col("sock_open")
        last_min = i_min[-1] if i_min else None
        verdict(last_min is not None and last_min >= cfg["internal_min_target"],
                f"internal heap minimum since boot {last_min:.0f} B (target >= {cfg['internal_min_target']:.0f})"
                if last_min is not None else "internal minimum unknown")
        for si, seg in enumerate(segs):
            t0 = num(seg[0]["elapsed_s"])
            warm = [r for r in seg if num(r["elapsed_s"]) - t0 >= cfg["warmup"]]
            span_h = (num(warm[-1]["elapsed_s"]) - num(warm[0]["elapsed_s"])) / 3600 if len(warm) > 1 else 0
            for key, lim, sign, unit in (("int_free", cfg["leak_internal_bph"], -1, "B/h"),
                                         ("psram_free", cfg["leak_psram_bph"], -1, "B/h"),
                                         ("int_blocks", cfg["leak_blocks_ph"], 1, "blocks/h"),
                                         ("sock_open", cfg["leak_sockets_ph"], 1, "sockets/h")):
                xy = [(num(r["elapsed_s"]) / 3600, num(r[key])) for r in warm if num(r[key]) is not None]
                fit = linfit([x for x, _ in xy], [y for _, y in xy]) if span_h * 3600 >= cfg["leak_min_span"] else None
                if not fit:
                    leak_rows.append(f"| {si + 1} | {key} | {len(xy)} | - | - | - | too short after warm-up |")
                    continue
                slope, r2, sd = fit
                drift = slope * span_h
                leak = sign * slope > lim and abs(drift) > 2 * sd
                span = f"{span_h:.1f} h" if span_h >= 1 else f"{span_h * 60:.0f} min"
                leak_rows.append(f"| {si + 1} | {key} | {len(xy)} | {slope:+.1f} {unit} | {r2:.2f} | "
                                 f"{drift:+.0f} over {span} (noise {sd:.0f}) | {'**LEAK?**' if leak else 'ok'} |")
                verdict(not leak, f"segment {si + 1} {key}: slope {slope:+.1f} {unit} (limit {sign * lim:+.0f})")
        L.append("## Verdict")
        L.append("")
        for ok, text in verdicts:
            L.append(f"- {'PASS' if ok else '**FAIL**'} {text}")
        L.append("")
        L.append("## Memory")
        L.append("")
        L.append("| Metric | Start | End | Lowest | Highest |")
        L.append("|---|---|---|---|---|")
        for name, v in (("internal free (B)", i_free), ("internal min since boot (B)", i_min),
                        ("internal largest block (B)", i_big), ("DMA-capable free (B)", col("dma_free")),
                        ("PSRAM free (B)", p_free), ("PSRAM min since boot (B)", col("psram_min")),
                        ("PSRAM largest block (B)", col("psram_largest")),
                        ("internal allocated blocks", col("int_blocks")), ("open sockets", socks)):
            if v:
                L.append(f"| {name} | {v[0]:.0f} | {v[-1]:.0f} | {min(v):.0f} | {max(v):.0f} |")
        L.append("")
        L.append("Internal free over the run (each character is the lowest value of its slice):")
        L.append("")
        L.append("    " + spark(i_free))
        L.append("Largest internal block:")
        L.append("")
        L.append("    " + spark(i_big))
        L.append("")
        if svg_chart(mem, reboot_t, os.path.join(out, "chart.svg")):
            L.append("![memory over time](chart.svg)")
            L.append("")
        L.append(f"### Leak check (linear fit after a {cfg['warmup']:.0f} s warm-up, per boot segment)")
        L.append("")
        L.append("| Segment | Metric | Samples | Slope | R² | Drift | Verdict |")
        L.append("|---|---|---|---|---|---|---|")
        L += leak_rows
        L.append("")
    else:
        L.append("## Verdict")
        L.append("")
        L.append("- **FAIL** no memory samples")
        verdicts.append((False, "no memory samples"))
        L.append("")

    # tasks
    if tasks:
        mins, where = {}, {}
        for r in tasks:
            v = num(r["stack_free_min"])
            if v is None:
                continue
            k = r["task"]
            mins[k] = min(mins.get(k, v), v)
            where[k] = r["stack_in"]
        L.append("## Task stacks (lowest free stack seen, bytes)")
        L.append("")
        L.append("| Task (name/prio/stack) | Lowest free | Flag |")
        L.append("|---|---|---|")
        for k, v in sorted(mins.items(), key=lambda kv: kv[1]):
            flag = "**CRITICAL**" if v < cfg["stack_crit"] else ("low" if v < cfg["stack_warn"] else "")
            L.append(f"| {k} | {v:.0f} | {flag} |")
            if v < cfg["stack_crit"] and not k.startswith(("ipc", "IDLE")):
                verdicts.append((False, f"task {k} stack {v:.0f} B"))
        L.append("")
        L.append("(`ipcN` and `IDLEN` are ESP-IDF system tasks sized by sdkconfig; flagged but not failed.)")
        L.append("")

    L.append("## Operations")
    L.append("")
    L.append("| Service | Op | Count | OK | Busy | Error | Skip | p50 ms | p95 ms | max ms |")
    L.append("|---|---|---|---|---|---|---|---|---|---|")
    L += rows
    L.append("")
    errs = [r for r in ops if r["result"] == "error"]
    if errs:
        L.append(f"### Errors ({len(errs)}; first 40)")
        L.append("")
        for r in errs[:40]:
            L.append(f"- {r['time']} {r['service']}/{r['op']}: {r['detail']}")
        L.append("")
    st = [r for r in ops if r["service"] in ("setup", "teardown")]
    if st:
        L.append("## Setup and teardown")
        L.append("")
        for r in st:
            L.append(f"- {r['service']} {r['op']}: {r['result']} {r['detail']}")
        L.append("")
    L.append("## Events")
    L.append("")
    for e in events:
        L.append(f"- {e['time']} (+{float(e['elapsed_s']) / 3600:.2f} h) **{e['kind']}** {e['detail']}")
    if unreach:
        L.append("")
        L.append(f"The device stopped answering {len(unreach)} times (see `unreachable` events).")
    L.append("")
    L.append("## Configuration")
    L.append("")
    L.append("```json")
    L.append(json.dumps(cfg, indent=1, sort_keys=True))
    L.append("```")
    L.append("")
    L.append("Files: `ops.csv` (every operation), `memory.csv` (heaps and sockets per poll), "
             "`tasks.csv` (stack high-water marks per poll), `events.csv`, `config.json`, `chart.svg`.")
    ok = all(v for v, _ in verdicts)
    # put the overall verdict on top
    L.insert(2, f"**Overall: {'PASS' if ok else 'FAIL'}** "
                f"({sum(1 for v, _ in verdicts if not v)} failed checks)")
    L.insert(3, "")
    with open(os.path.join(out, "report.md"), "w", encoding="utf-8") as f:
        f.write("\n".join(L) + "\n")
    print(f"report: {os.path.join(out, 'report.md')} - overall {'PASS' if ok else 'FAIL'}")
    for v, text in verdicts:
        if not v:
            print(f"  FAIL {text}")
    return ok


def main():
    """Command line: run, report or defaults."""
    p = argparse.ArgumentParser(description=__doc__.split("\n\n")[0],
                                formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = p.add_subparsers(dest="cmd", required=True)
    r = sub.add_parser("run", help="run the soak")
    r.add_argument("--host", required=True)
    r.add_argument("--port", type=int, default=8080)
    g = r.add_mutually_exclusive_group()
    g.add_argument("--hours", type=float)
    g.add_argument("--quick", metavar="DURATION", help="smoke run, e.g. 10m: short intervals, every job once")
    r.add_argument("--disable", help=f"comma list of jobs to leave out: {','.join(JOBS)}")
    r.add_argument("--set", action="append", metavar="KEY=VALUE", help="override a rate/size/threshold")
    r.add_argument("--out", help="output folder (default soak-YYYYmmdd-HHMMSS)")
    r.add_argument("--progress", type=float, default=600, help="progress line every N s (0: off)")
    rp = sub.add_parser("report", help="rebuild report.md and chart.svg from a run folder")
    rp.add_argument("dir")
    sub.add_parser("defaults", help="print the --set keys and their defaults")
    a = p.parse_args()
    if a.cmd == "run":
        cmd_run(a)
    elif a.cmd == "report":
        sys.exit(0 if report(a.dir) else 1)
    else:
        for k, v in DEFAULTS.items():
            print(f"{k} = {v}")


if __name__ == "__main__":
    main()

#!/usr/bin/env python3
"""A small stand-in for the device, to check soak.py without a board (standard library only).

    python3 mock_device.py --port 18080 --sim-port 18081 --leak-bph 20000 --reboot-at 300 &
    python3 soak.py run --host 127.0.0.1 --port 18080 --quick 8m --disable ftp,snmp \
        --set warmup=30 ...

It answers the REST calls soak.py uses (status, sys/memory, sd file PUT/GET/DELETE/list/mkdir,
display, audio with a fake recorder and the live WebSocket, sim/http) and MCP tools/list and
tools/call. The simulated HTTP site is served on --sim-port from the in-memory card. It can
leak internal heap at --leak-bph bytes per hour (with noise) and "reboot" once after
--reboot-at seconds (uptime restarts, reset_reason "panic"), so the report's leak and reboot
detection can be tested. HTTPS, FTP and SNMP are not mocked (soak skips or --disable them).
"""
import argparse
import base64
import hashlib
import json
import math
import random
import struct
import threading
import time
import urllib.parse
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

# Global mock state. A holds the parsed command-line args; T_BOOT is the (possibly reset) boot
# time; FILES is the in-memory SD card (path -> bytes), guarded by LOCK; AUDIO and DISPLAY hold the
# fake recorder/player and e-paper state.
A = None
T_BOOT = time.monotonic()
REBOOTED = False
FILES = {}
LOCK = threading.Lock()
AUDIO = {"mode": "idle", "until": 0, "path": "", "live_dropped": 0}
DISPLAY = {"image": {"kind": "none"}, "refresh_count": 0, "refresh_until": 0}


def uptime():
    """Return seconds since the (simulated) boot; resets once after --reboot-at seconds."""
    global T_BOOT, REBOOTED
    if A.reboot_at and not REBOOTED and time.monotonic() - T_START > A.reboot_at:
        REBOOTED = True
        T_BOOT = time.monotonic()
    return time.monotonic() - T_BOOT


def memory():
    """Build a fake /api/sys/memory body: internal heap shrinks by --leak-bph with random noise."""
    up = uptime()
    leak = A.leak_bph * up / 3600
    free = int(160000 - leak + random.randint(-4000, 4000) - (16384 if random.random() < 0.2 else 0))
    blocks = int(600 + A.leak_bph / 200 * up / 3600 + random.randint(-5, 5))
    tasks = [{"name": n, "prio": p, "stack_free_min": s, "stack_in": w} for n, p, s, w in (
        ("httpd", 5, 3900, "internal"), ("httpd", 4, 9100, "psram"), ("httpd", 4, 3000, "psram"),
        ("audio", 6, 1196, "internal"), ("ipc1", 24, 500, "internal"), ("sys_info", 2, 1388, "psram"))]
    return {"internal": {"free": free, "allocated": 200000, "largest": 49152, "min_free": min(free, 89000),
                         "blocks": blocks},
            "dma": {"free": free - 8000, "allocated": 200000, "largest": 49152, "min_free": 82000, "blocks": blocks},
            "psram": {"free": 7600000 + random.randint(-50000, 50000), "allocated": 700000, "largest": 7500000,
                      "min_free": 7100000, "blocks": 1600},
            "sockets": {"open": 12 + random.randint(0, 3), "tcp": 6, "udp": 6, "max": 32},
            "tasks": tasks}


def status():
    """Fake /api/status body; reset_reason turns to 'panic' after the simulated reboot."""
    return {"device": {"firmware": "mock", "idf": "mock"}, "uptime_s": int(uptime()),
            "power": {"reset_reason": "panic" if REBOOTED else "poweron"}}


def wav(seconds, rate=16000):
    """Return a silent 16-bit mono PCM WAV file of the given length."""
    data = bytes(int(seconds * rate * 2))
    return (b"RIFF" + struct.pack("<I", 36 + len(data)) + b"WAVEfmt " +
            struct.pack("<IHHIIHH", 16, 1, 1, rate, rate * 2, 2, 16) + b"data" + struct.pack("<I", len(data)) + data)


def audio_state():
    """Advance the fake audio state machine and return the /api/audio body.

    A finished recording is stored as a silent WAV in FILES, like the device writing it to the card.
    """
    if AUDIO["mode"] != "idle" and time.monotonic() > AUDIO["until"]:
        if AUDIO["mode"] == "recording":
            with LOCK:
                FILES[AUDIO["path"]] = wav(AUDIO["secs"])
        AUDIO["mode"] = "idle"
    return {"mode": AUDIO["mode"], "live_dropped": AUDIO["live_dropped"], "path": AUDIO["path"]}


def display_state():
    """Return the /api/display body; 'refreshing' is true for 5 s after an image/clear request."""
    d = dict(DISPLAY)
    d["refreshing"] = time.monotonic() < DISPLAY["refresh_until"]
    d["last_error"] = "ESP_OK"
    return d


# MCP tool names advertised by tools/list; tools/call accepts only these.
TOOLS = ["device_info", "sensor_read", "display_status", "sd_list", "sd_read", "sd_write", "wifi_status",
         "ftp_status", "audio_status", "http_sim_status", "time_configure", "reboot"]


class H(BaseHTTPRequestHandler):
    """Request handler for both servers: the REST/MCP port and the simulated HTTP site port."""
    protocol_version = "HTTP/1.1"

    def log_message(self, *a):
        pass

    def send(self, code, obj=None, raw=None, ctype="application/json"):
        """Send a JSON object (or raw bytes) and close the connection."""
        body = raw if raw is not None else (json.dumps(obj).encode() if obj is not None else b"")
        self.send_response(code)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Connection", "close")
        self.end_headers()
        self.wfile.write(body)
        self.close_connection = True

    def body(self):
        """Read the request body by Content-Length."""
        n = int(self.headers.get("Content-Length", 0))
        return self.rfile.read(n) if n else b""

    def q(self):
        """Split the request target into (path, dict of first query values)."""
        u = urllib.parse.urlparse(self.path)
        return u.path, {k: v[0] for k, v in urllib.parse.parse_qs(u.query).items()}

    # ---- simulated HTTP site on --sim-port
    def sim(self):
        """Serve a file of the simulated site from the card's /http/default/www tree."""
        path, _ = self.q()
        with LOCK:
            data = FILES.get("/http/default/www" + path)
        if data is None:
            return self.send(404, {"error": "not found"})
        return self.send(200, raw=data, ctype="application/octet-stream")

    def do_GET(self):
        """Dispatch GET: simulated site on --sim-port, else the REST endpoints soak.py reads."""
        if self.server.server_port == A.sim_port:
            return self.sim()
        path, q = self.q()
        if path == "/api/status":
            return self.send(200, status())
        if path == "/api/sys/memory":
            return self.send(200, memory())
        if path == "/api/sd":
            return self.send(200, {"mounted": True})
        if path == "/api/sd/file":
            with LOCK:
                data = FILES.get(q.get("path"))
            return self.send(200, raw=data, ctype="application/octet-stream") if data is not None \
                else self.send(404, {"error": "no such file"})
        if path == "/api/sd/list":
            d = q.get("path", "/").rstrip("/") + "/"
            with LOCK:
                names = sorted({k[len(d):].split("/")[0] for k in FILES if k.startswith(d)})
            return self.send(200, {"entries": [{"name": n, "dir": False} for n in names]})
        if path == "/api/display":
            return self.send(200, display_state())
        if path == "/api/audio":
            return self.send(200, audio_state())
        if path == "/api/audio/live":
            return self.live()
        if path == "/api/sim/http":
            return self.send(200, {"profile": "default", "state": "ready",
                                   "config": {"http_enabled": True, "https_enabled": False,
                                              "http_port": A.sim_port, "https_port": 443}})
        if path in ("/api/snmp", "/api/sim/snmp"):
            return self.send(404, {"error": "no such path"})
        return self.send(200, {})

    def do_PUT(self):
        """SD file upload; answers 503 for a --busy-rate fraction of uploads, like a busy card."""
        path, q = self.q()
        if path == "/api/sd/file":
            data = self.body()
            if random.random() < A.busy_rate:
                return self.send(503, {"error": "busy"})
            with LOCK:
                FILES[q["path"]] = data
            return self.send(201, {"size": len(data)})
        return self.send(404, {"error": "no"})

    def do_DELETE(self):
        """SD file delete; any other DELETE just succeeds."""
        path, q = self.q()
        if path == "/api/sd/file":
            with LOCK:
                FILES.pop(q.get("path"), None)
            return self.send(200, {"ok": True})
        return self.send(200, {"ok": True})

    def do_POST(self):
        """Dispatch POST: MCP JSON-RPC, mkdir, display refresh and audio control.

        Display and audio answer 409 while a previous operation is still running, as the device does.
        """
        path, _ = self.q()
        try:
            b = json.loads(self.body() or b"{}")
        except ValueError:
            return self.send(400, {"error": "bad json"})
        if path == "/mcp":
            return self.mcp(b)
        if path == "/api/sd/mkdir":
            return self.send(200, {"ok": True})
        if path in ("/api/display/image", "/api/display/clear"):
            if time.monotonic() < DISPLAY["refresh_until"]:
                return self.send(409, {"error": "busy"})
            DISPLAY["image"] = {"kind": "file", "path": b["path"]} if "path" in b else \
                {"kind": "color", "color": b.get("color")}
            DISPLAY["refresh_count"] += 1
            DISPLAY["refresh_until"] = time.monotonic() + 5
            return self.send(200, {"ok": True})
        if path == "/api/audio/beep":
            return self.send(200, {"ok": True}) if audio_state()["mode"] == "idle" else self.send(409, {"error": "busy"})
        if path == "/api/audio/record":
            if audio_state()["mode"] != "idle":
                return self.send(409, {"error": "busy"})
            p = "/recordings/rec-%d.wav" % int(time.time())
            AUDIO.update(mode="recording", until=time.monotonic() + b.get("max_seconds", 5), path=p,
                         secs=b.get("max_seconds", 5))
            return self.send(200, {"ok": True, "path": p})
        if path in ("/api/audio/record/stop", "/api/audio/stop"):
            AUDIO["until"] = 0
            audio_state()
            return self.send(200, {"ok": True})
        if path == "/api/audio/play":
            if audio_state()["mode"] != "idle":
                return self.send(409, {"error": "busy"})
            if b.get("path") not in FILES:
                return self.send(404, {"error": "no such file"})
            AUDIO.update(mode="playing", until=time.monotonic() + 3)
            return self.send(200, {"ok": True})
        return self.send(200, {"ok": True})

    def mcp(self, b):
        """Answer an MCP JSON-RPC request (tools/list, tools/call); unknown tools get error -32602."""
        m = b.get("method")
        if m == "tools/list":
            r = {"tools": [{"name": n, "inputSchema": {"type": "object"}} for n in TOOLS]}
        elif m == "tools/call":
            name = b["params"]["name"]
            if name not in TOOLS:
                return self.send(200, {"jsonrpc": "2.0", "id": b.get("id"),
                                       "error": {"code": -32602, "message": "unknown tool"}})
            r = {"content": [{"type": "text", "text": json.dumps({"tool": name})}], "isError": False}
        else:
            r = {}
        return self.send(200, {"jsonrpc": "2.0", "id": b.get("id"), "result": r})

    def live(self):
        """Fake /api/audio/live WebSocket (RFC 6455).

        Completes the upgrade handshake, then streams zeroed binary PCM frames every 40 ms until the
        client sends a close frame or disconnects. While playback is running it sends a busy text message
        and a close frame instead, as the device does.
        """
        key = self.headers.get("Sec-WebSocket-Key", "")
        acc = base64.b64encode(hashlib.sha1((key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11").encode()).digest())
        if audio_state()["mode"] == "playing":
            busy = True
        else:
            busy = False
        self.send_response(101)
        self.send_header("Upgrade", "websocket")
        self.send_header("Connection", "Upgrade")
        self.send_header("Sec-WebSocket-Accept", acc.decode())
        self.end_headers()
        self.wfile.flush()
        self.close_connection = True
        s = self.connection
        if busy:
            msg = b'{"error":"busy"}'
            s.sendall(bytes([0x81, len(msg)]) + msg + bytes([0x88, 0]))
            return
        frame = bytes(1280)                      # 2 x 20 ms at 16 kHz, s16le
        hdr = bytes([0x82, 126]) + struct.pack(">H", len(frame))
        s.settimeout(0.001)
        # Poll briefly for a client frame (close / disconnect) between sends.
        nxt = time.monotonic()
        try:
            while True:
                try:
                    d = s.recv(64)
                    if not d or (d[0] & 0x0F) == 0x8:
                        return
                except (BlockingIOError, TimeoutError, OSError) as e:
                    if not isinstance(e, (BlockingIOError, TimeoutError)) and "timed out" not in str(e):
                        return
                nxt += 0.04
                s.settimeout(None)
                s.sendall(hdr + frame)
                s.settimeout(0.001)
                time.sleep(max(0, nxt - time.monotonic()))
        except OSError:
            return


def main():
    """Parse args and start the REST server and the simulated-site server."""
    global A, T_START
    p = argparse.ArgumentParser()
    p.add_argument("--port", type=int, default=18080)
    p.add_argument("--sim-port", type=int, default=18081)
    p.add_argument("--leak-bph", type=float, default=0, help="internal heap leak, bytes per hour")
    p.add_argument("--reboot-at", type=float, default=0, help="simulate one reboot after N s")
    p.add_argument("--busy-rate", type=float, default=0.0, help="fraction of SD uploads answered 503")
    A = p.parse_args()
    T_START = time.monotonic()
    srv = ThreadingHTTPServer(("127.0.0.1", A.port), H)
    sim = ThreadingHTTPServer(("127.0.0.1", A.sim_port), H)
    threading.Thread(target=sim.serve_forever, daemon=True).start()
    print(f"mock device on 127.0.0.1:{A.port}, simulated site on {A.sim_port}", flush=True)
    srv.serve_forever()


T_START = 0.0
if __name__ == "__main__":
    main()

#!/usr/bin/env python3
"""Reproduce the rare unanswered 8080 request (soak: MCP sensor_read right after a 30 KB tools/list,
both with Connection: close). Each request on a new socket; connect time and time to the first
byte are measured separately, so a lost SYN (connect slow) and a request that is accepted but
never answered (connect fast, no first byte) can be told apart.
usage: stallprobe.py <ip> <batches> [pause_s] [timeout_s]"""
import json, socket, sys, time, datetime

ip, n = sys.argv[1], int(sys.argv[2])
pause = float(sys.argv[3]) if len(sys.argv) > 3 else 0.2
tmo = float(sys.argv[4]) if len(sys.argv) > 4 else 10


def now():
    """Wall-clock time HH:MM:SS.mmm for log lines."""
    return datetime.datetime.now().strftime("%H:%M:%S.%f")[:-3]


def one(body):
    """POST one MCP request on a new socket (Connection: close).

    Returns (state, connect s, first-byte s, detail, local port); state is 'ok', 'empty',
    'connect' (connect failed) or 'read' (no or incomplete answer).
    """
    raw = json.dumps(body).encode()
    req = (f"POST /mcp HTTP/1.1\r\nHost: {ip}:8080\r\nContent-Type: application/json\r\n"
           f"Connection: close\r\nContent-Length: {len(raw)}\r\n\r\n").encode() + raw
    t0 = time.monotonic()
    try:
        s = socket.create_connection((ip, 8080), timeout=tmo)
    except Exception as e:
        return ("connect", time.monotonic() - t0, None, repr(e), None)
    t1 = time.monotonic()
    lport = s.getsockname()[1]
    try:
        s.sendall(req)
        s.settimeout(tmo)
        first = s.recv(4096)
        t2 = time.monotonic()
        total = len(first)
        while True:
            b = s.recv(65536)
            if not b:
                break
            total += len(b)
        t3 = time.monotonic()
        s.close()
        if not first:
            return ("empty", t1 - t0, t2 - t1, "closed without data", lport)
        return ("ok", t1 - t0, t2 - t1, f"{total} B in {t3 - t0:.3f} s", lport)
    except Exception as e:
        s.close()
        return ("read", t1 - t0, time.monotonic() - t1, repr(e), lport)


# Each batch is a tools/list followed by a sensor_read, the pair seen failing in the soak.
bad = 0
slow = 0
worst = 0.0
for i in range(n):
    for name, body in (("tools/list", {"jsonrpc": "2.0", "id": 1, "method": "tools/list"}),
                       ("sensor_read", {"jsonrpc": "2.0", "id": 2, "method": "tools/call",
                                        "params": {"name": "sensor_read", "arguments": {}}})):
        st, c, f, d, lp = one(body)
        tot = c + (f or 0)
        worst = max(worst, tot)
        if st != "ok":
            bad += 1
            print(f"{now()} #{i} {name} {st}: connect {c:.3f} s first-byte {f} port {lp} {d}", flush=True)
        elif tot > 1.0:
            slow += 1
            print(f"{now()} #{i} {name} slow: connect {c:.3f} s first-byte {f:.3f} s port {lp}", flush=True)
    time.sleep(pause)
print(f"{now()} done: {n} batches, {bad} failed, {slow} slow (>1 s), worst {worst:.3f} s", flush=True)

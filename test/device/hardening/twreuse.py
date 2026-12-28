#!/usr/bin/env python3
"""TIME_WAIT port-reuse check for port 8080 (the rare unanswered request in the soaks).
The device closes first on 'Connection: close', so it keeps the connection in TIME_WAIT for
2 x TCP_MSL. lwIP answers a new SYN from the same client port during TIME_WAIT with an ACK, not
a SYN-ACK (and ignores the client's RST, RFC 1337), so a client that happens to reuse that port
cannot connect until TIME_WAIT ends. This forces the reuse: one request from a fixed local port,
then a new connection from the same port right away, and reports how long that connect takes.
usage: twreuse.py <ip> [port] [tries] [connect_timeout_s]"""
import socket, sys, time

ip = sys.argv[1]
lport = int(sys.argv[2]) if len(sys.argv) > 2 else 45123
tries = int(sys.argv[3]) if len(sys.argv) > 3 else 3
ctmo = float(sys.argv[4]) if len(sys.argv) > 4 else 150


def conn():
    """Connect to port 8080 from the fixed local port `lport`; returns (socket, connect seconds)."""
    s = socket.socket()
    s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    s.bind(("", lport))
    s.settimeout(ctmo)
    t = time.monotonic()
    s.connect((ip, 8080))
    return s, time.monotonic() - t


def get(s):
    """Send GET /api/time with Connection: close, read until the device closes; returns bytes read."""
    s.sendall(f"GET /api/time HTTP/1.1\r\nHost: {ip}\r\nConnection: close\r\n\r\n".encode())
    n = 0
    while True:
        b = s.recv(4096)
        if not b:
            break
        n += len(b)
    s.close()  # after the device's FIN: the device side goes to TIME_WAIT
    return n


for k in range(tries):
    s, c = conn()
    n = get(s)
    time.sleep(0.2)
    try:
        s2, c2 = conn()
        n2 = get(s2)
        print(f"try {k}: first connect {c:.3f} s ({n} B); reuse of port {lport} connected after {c2:.2f} s ({n2} B)", flush=True)
    except Exception as e:
        print(f"try {k}: reuse of port {lport} failed: {e!r}", flush=True)
    lport += 1

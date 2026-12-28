#!/usr/bin/env python3
"""Connection: close on :8080 -> server closes after the response. usage: conn_close.py <ip>"""
import socket, sys, time
ip = sys.argv[1]

def raw(path, conn_hdr, read_s=8):
    """Send one GET with the given Connection header (None: none) on a raw socket and read until EOF
    or read_s of silence. Returns (status line, Connection headers, EOF seen, seconds, bytes).
    """
    s = socket.create_connection((ip, 8080), timeout=read_s)
    hdr = f"Connection: {conn_hdr}\r\n" if conn_hdr else ""
    s.sendall(f"GET {path} HTTP/1.1\r\nHost: x\r\n{hdr}\r\n".encode())
    t = time.time(); data = b""; eof = False
    try:
        while True:
            d = s.recv(65536)
            if not d:
                eof = True; break
            data += d
    except socket.timeout:
        pass
    s.close()
    head = data.split(b"\r\n\r\n", 1)[0].decode(errors="replace")
    status = head.split("\r\n", 1)[0]
    conn = [l for l in head.split("\r\n") if l.lower().startswith("connection:")]
    return status, conn, eof, time.time() - t, len(data)

# Each case prints whether the server closed (EOF) right after the response. Without a Connection
# header HTTP/1.1 defaults to keep-alive (RFC 9112 section 9.3), so that case waits only 3 s.
for path, h in (("/api/wifi", "close"), ("/api/wifi", "keep-alive, Close"), ("/api/wifi", None),
                ("/", "close"), ("/nope", "close"), ("/api/sd/file?path=/sdcard.txt", "close")):
    st, conn, eof, dt, n = raw(path, h, 3 if h is None else 8)
    print(f"{path:32} Connection={h!s:18} -> {st:24} {conn} EOF={eof} {dt:.2f}s {n} B")

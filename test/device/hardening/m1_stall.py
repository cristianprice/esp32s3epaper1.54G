#!/usr/bin/env python3
"""M1: stalled readers (HTTP and FTP) are dropped after ~30 s. usage: m1_stall.py <ip> (needs /m1big.bin on the card)"""
import ftplib, socket, sys, time, urllib.request, json, threading
ip = sys.argv[1]

def stalled_http():
    """Start a big SD download on a socket with a 4 KB receive buffer that is never read."""
    s = socket.socket()
    s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4096)
    s.connect((ip, 8080))
    s.send(b"GET /api/sd/file?path=/m1big.bin HTTP/1.1\r\nHost: x\r\n\r\n")
    return s

def code(url):
    """GET url and read a little; returns the HTTP status or the error text."""
    try:
        r = urllib.request.urlopen(url, timeout=15)
        r.read(1000); return r.status
    except urllib.error.HTTPError as e:
        return e.code
    except Exception as e:
        return str(e)

# HTTP: two stalled downloads; a third one should be refused at first, then accepted again once
# the device drops the stalled ones.
t0 = time.time()
a, b = stalled_http(), stalled_http()
time.sleep(3)
print("third download while 2 stalled:", code(f"http://{ip}:8080/api/sd/file?path=/m1big.bin"))
# wait until a third download is accepted again
for i in range(30):
    c = code(f"http://{ip}:8080/api/sd/file?path=/m1big.bin")
    if c == 200:
        print(f"third download 200 after {time.time()-t0:.0f} s"); break
    time.sleep(3)
else:
    print("third download still refused after 90 s")
# did the device close the stalled sockets?
for name, s in (("a", a), ("b", b)):
    s.settimeout(0.5); closed = False; n = 0
    s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 1 << 20)
    try:
        while True:
            d = s.recv(65536)
            if not d: closed = True; break
            n += len(d)
    except (socket.timeout, ConnectionResetError) as e:
        closed = isinstance(e, ConnectionResetError)
    print(f"stalled {name}: drained {n} B, closed by device: {closed}")
    s.close()

# FTP: RETR with a data socket nobody reads
ftp = ftplib.FTP(ip, timeout=120); ftp.login()
ftp.voidcmd("TYPE I")
ds = ftp.transfercmd("RETR /m1big.bin")
ds.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4096)
t1 = time.time()
try:
    resp = ftp.voidresp()
except ftplib.Error as e:
    resp = str(e)
print(f"FTP stalled RETR: control reply {resp!r} after {time.time()-t1:.0f} s")
ds.close()
try: ftp.quit()
except Exception: pass
m = json.load(urllib.request.urlopen(f"http://{ip}:8080/api/sys/memory", timeout=10))["internal"]
print("memory", m)

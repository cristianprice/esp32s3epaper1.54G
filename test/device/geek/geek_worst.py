#!/usr/bin/env python3
"""GEEK PSRAM worst cases: the largest accepted JPEG (8 MP, just under 384 KB), the largest MCP
requests (display_set_image with base64 data, sd_write chunks), a big MCP sd_read and parallel
REST/FTP transfers. Prints the global PSRAM minimum after each (reboot first for a clean one).
usage: geek_worst.py HOST"""
import base64, ftplib, io, json, math, os, sys, threading, time, urllib.request
from PIL import Image, ImageDraw

HOST = sys.argv[1]
BASE = f"http://{HOST}:8080"

def req(method, path, body=None, ctype="application/json", timeout=120):
    data = body if isinstance(body, (bytes, type(None))) else json.dumps(body).encode()
    r = urllib.request.Request(BASE + path, data=data, method=method)
    if data is not None:
        r.add_header("Content-Type", ctype)
    try:
        with urllib.request.urlopen(r, timeout=timeout) as resp:
            return resp.status, resp.read()
    except urllib.error.HTTPError as e:
        return e.code, e.read()

def mem(label):
    st, b = req("GET", "/api/sys/memory")
    d = json.loads(b)
    p, i = d["psram"], d["internal"]
    print(f"{label:58s} psram free {p['free']:8d} min {p['min_free']:8d} | internal free {i['free']} min {i['min_free']} largest {i['largest']}", flush=True)

def mcp(tool, args):
    msg = {"jsonrpc": "2.0", "id": 1, "method": "tools/call", "params": {"name": tool, "arguments": args}}
    st, b = req("POST", "/mcp", msg, timeout=120)
    try:
        r = json.loads(b)
    except ValueError:
        return st, b[:120]
    if "error" in r:
        return st, r["error"]
    res = r["result"]
    return st, ("isError " + res["content"][0]["text"][:100]) if res.get("isError") else "ok"

def noisy(w, h, q):
    # gradients plus mild noise: compresses to a few hundred KB at high quality
    base = Image.linear_gradient("L").resize((w, h))
    noise = Image.effect_noise((w, h), 12)
    im = Image.merge("RGB", (base, Image.blend(base.rotate(90).resize((w, h)), noise, 0.3), noise.point(lambda v: v // 2 + 64)))
    d = ImageDraw.Draw(im)
    for k in range(40):
        d.ellipse([k * 70, k * 50, k * 70 + 400, k * 50 + 300], outline=(k * 6, 255 - k * 6, 128), width=9)
    b = io.BytesIO()
    im.save(b, "JPEG", quality=q)
    return b.getvalue()

mem("start")
# 1. largest JPEG accepted: 8 MP, file just under 256 KB (GEEK)
best = None
for q in range(100, 10, -2):
    data = noisy(3264, 2448, q)
    if len(data) <= 256 * 1024:
        best = data
        break
print(f"8 MP JPEG at q{q}: {len(best)} B")
# a new name each run: the file on the screen is locked against overwriting
JPG = f"/images/worst-8mp-{int(time.time())}.jpg"
req("PUT", "/api/sd/file?path=" + JPG, best, "application/octet-stream")
st, b = req("POST", "/api/display/image", {"path": JPG, "fit": "fit"})
j = json.loads(b) if b[:1] == b"{" else {}
print("set largest 8 MP JPEG:", st, j.get("last_job") or b[:150])
mem("after largest JPEG (file on the card)")
st, b = req("POST", "/api/display/image?dry_run=1&name=x.jpg", best, "image/jpeg")
print("dry run of the same JPEG as a raw body:", st, len(b))
mem("after largest JPEG as a raw upload body (dry run)")
# 2. MCP: display_set_image with base64 data close to the 256 KB request limit
small = None
for q in range(90, 10, -5):
    d = noisy(1600, 1200, q)
    if len(base64.b64encode(d)) <= 185 * 1024:
        small = d
        break
st, r = mcp("display_set_image", {"data": base64.b64encode(small).decode(), "name": "worst-mcp.jpg", "dry_run": True})
print(f"MCP display_set_image dry run, {len(small)} B JPEG as base64:", st, r)
mem("after MCP display_set_image (~185 KB request)")
# 3. MCP sd_write 128 KB chunks x4 and sd_read 64 KB
blob = os.urandom(512 * 1024)
for i in range(0, len(blob), 128 * 1024):
    st, r = mcp("sd_write", {"path": "/worst.bin", "encoding": "base64", "data": base64.b64encode(blob[i:i + 128 * 1024]).decode(),
                             "mode": "overwrite" if i == 0 else "append"})
print("MCP sd_write 4 x 128 KB:", st, r)
st, r = mcp("sd_read", {"path": "/worst.bin", "length": 65536, "encoding": "base64"})
print("MCP sd_read 64 KB:", st, r)
mem("after MCP sd_write/sd_read")
# 4. two REST uploads + FTP download + previews at once
data = os.urandom(8 * 1024 * 1024)
def put(n):
    req("PUT", f"/api/sd/file?path=/worst-{n}.bin", data, "application/octet-stream", 300)
def ftpget():
    f = ftplib.FTP(); f.connect(HOST, 21, timeout=60); f.login()
    f.retrbinary("RETR /worst-0.bin", lambda b: None, blocksize=65536); f.quit()
put(0)
th = [threading.Thread(target=put, args=(1,)), threading.Thread(target=put, args=(2,)), threading.Thread(target=ftpget)]
for t in th:
    t.start()
for k in range(5):
    req("GET", "/api/display/preview")
    time.sleep(0.5)
for t in th:
    t.join()
mem("after 2 REST uploads + FTP download + previews in parallel")
# 5. combined: a large SNMP dataset indexed and walked, the largest JPEG set over REST and MCP
#    sd_write chunks, all at the same time
import subprocess
real = os.path.expanduser("~/epd_tools/snmp/realdata/linux-full-walk.snmprec")
if os.path.exists(real):
    f = ftplib.FTP(); f.connect(HOST, 21, timeout=60); f.login()
    with open(real, "rb") as fh:
        f.storbinary("STOR /snmp/linux-full-walk.snmprec", fh)
    f.quit()
    time.sleep(2)
    subprocess.run(["snmpwalk", "-v2c", "-c", "linux-full-walk", "-t", "5", "-r", "3", HOST, "1.3.6.1.2.1.1"],
                   capture_output=True, timeout=120)
    st, b = req("GET", "/api/sim/snmp/linux-full-walk")
    d = json.loads(b) if b[:1] == b"{" else {}
    print("linux-full-walk:", d.get("state"), d.get("oid_count"), "OIDs, index", d.get("index_mode"), d.get("index_bytes", ""))
    mem("after indexing linux-full-walk")
    def walk():
        subprocess.run(["snmpwalk", "-v2c", "-c", "linux-full-walk", "-t", "5", "-r", "2", HOST, "1.3.6.1.2.1.2"],
                       capture_output=True, timeout=300)
    def mcpw():
        for i in range(4):
            mcp("sd_write", {"path": "/worst2.bin", "encoding": "base64", "data": base64.b64encode(blob[:128 * 1024]).decode(),
                             "mode": "overwrite" if i == 0 else "append"})
    th = [threading.Thread(target=walk), threading.Thread(target=mcpw)]
    for t in th:
        t.start()
    st, b = req("POST", "/api/display/image", {"path": JPG, "fit": "fill"})
    j = json.loads(b) if b[:1] == b"{" else {}
    print("combined: set 8 MP JPEG during the walk and the MCP writes:", st, (j.get("last_job") or {}).get("psram_min_free"))
    for t in th:
        t.join()
    mem("after the combined case")
    req("DELETE", "/api/sd/file?path=/worst2.bin")
for n in range(3):
    req("DELETE", f"/api/sd/file?path=/worst-{n}.bin")
req("DELETE", "/api/sd/file?path=/worst.bin")
mem("end")

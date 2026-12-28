#!/usr/bin/env python3
"""Thorough TF card test for a SimStation board (written for the ESP32-S3-GEEK).
usage: geek_sd.py HOST [--size-mb 50] [--skip-big]
Prints one line per check: PASS/FAIL, with throughput for the big transfers."""
import base64, ftplib, hashlib, io, json, os, socket, subprocess, sys, time, urllib.parse, urllib.request

HOST = sys.argv[1]
SIZE = int(sys.argv[sys.argv.index("--size-mb") + 1]) if "--size-mb" in sys.argv else 50
BASE = f"http://{HOST}:8080"
fails = 0

def check(ok, what, extra=""):
    global fails
    if not ok:
        fails += 1
    print(("PASS " if ok else "FAIL ") + what + (f"  [{extra}]" if extra else ""), flush=True)

def req(method, path, body=None, ctype="application/json", timeout=120, stream_to=None):
    data = body if isinstance(body, (bytes, type(None))) else json.dumps(body).encode()
    r = urllib.request.Request(BASE + path, data=data, method=method)
    if data is not None:
        r.add_header("Content-Type", ctype)
    try:
        with urllib.request.urlopen(r, timeout=timeout) as resp:
            if stream_to is not None:
                h = hashlib.sha256()
                n = 0
                while True:
                    b = resp.read(65536)
                    if not b:
                        break
                    h.update(b)
                    n += len(b)
                return resp.status, (h.hexdigest(), n)
            return resp.status, resp.read()
    except urllib.error.HTTPError as e:
        return e.code, e.read()

def js(b):
    try:
        return json.loads(b)
    except Exception:
        return {}

mcp_id = 0
def mcp(tool, **args):
    global mcp_id
    mcp_id += 1
    msg = {"jsonrpc": "2.0", "id": mcp_id, "method": "tools/call", "params": {"name": tool, "arguments": args}}
    st, b = req("POST", "/mcp", msg, timeout=120)
    r = js(b).get("result", {})
    sc = r.get("structuredContent")
    return r.get("isError", False), sc if sc is not None else (r.get("content") or [{}])[0].get("text")

q = urllib.parse.quote

# 1. card info and standard folders
st, b = req("GET", "/api/sd")
info = js(b)
check(st == 200 and info.get("mounted"), "GET /api/sd: card mounted",
      f"{info.get('type')} {info.get('fs')} {info.get('capacity_bytes', 0) / 1e9:.1f} GB, free {info.get('free_bytes', 0) / 1e6:.0f} MB; "
      f"card {info.get('card')}")
st, b = req("GET", "/api/sd/list?path=/&limit=0")
names = {e["name"] for e in js(b).get("entries", []) if e.get("dir")}
check({"images", "recordings", "snmp", "http"} <= names, "standard folders /images /recordings /snmp /http exist", ", ".join(sorted(names)))

# 2. mkdir, list, move (rename), delete over REST
req("DELETE", "/api/sd/file?path=/sdtest/b/x.txt"); req("DELETE", "/api/sd/file?path=/sdtest/b"); req("DELETE", "/api/sd/file?path=/sdtest/a/x.txt")
req("DELETE", "/api/sd/file?path=/sdtest/a"); req("DELETE", "/api/sd/file?path=/sdtest")
st, b = req("POST", "/api/sd/mkdir", {"path": "/sdtest/a", "parents": True})
check(st in (200, 201), "mkdir /sdtest/a (parents)", f"{st} {b[:80]}")
st, b = req("PUT", "/api/sd/file?path=/sdtest/a/x.txt", b"hello GEEK\n", "text/plain")
check(st in (200, 201), "PUT small file", str(st))
st, b = req("GET", "/api/sd/list?path=/sdtest/a")
check(st == 200 and any(e["name"] == "x.txt" and e["size"] == 11 for e in js(b).get("entries", [])), "list shows x.txt (11 B)")
st, b = req("POST", "/api/sd/move", {"from": "/sdtest/a", "to": "/sdtest/b"})
check(st == 200, "move (rename) folder /sdtest/a -> /sdtest/b", f"{st} {b[:80]}")
st, b = req("GET", "/api/sd/file?path=/sdtest/b/x.txt")
check(st == 200 and b == b"hello GEEK\n", "file readable after the rename")
st, b = req("DELETE", "/api/sd/file?path=/sdtest/b")
check(st >= 400, "delete of a non-empty folder refused", f"{st} {b[:80]}")
st1, _ = req("DELETE", "/api/sd/file?path=/sdtest/b/x.txt")
st2, _ = req("DELETE", "/api/sd/file?path=/sdtest/b")
st3, _ = req("DELETE", "/api/sd/file?path=/sdtest")
check(st1 == 200 and st2 == 200 and st3 == 200, "delete file, then the empty folders", f"{st1} {st2} {st3}")

# 5. path traversal
bad = ["/../etc", "/%2e%2e/x", "/images/../../x", "\\images\\x", "/images/a%00b", "/images/a\r\nb", "../x"]
codes = []
for p in bad:
    st, b = req("GET", "/api/sd/file?path=" + q(p, safe="%"))
    codes.append(st)
check(all(400 <= c < 500 for c in codes), "path traversal / bad paths rejected (GET)", " ".join(map(str, codes)))
st, b = req("PUT", "/api/sd/file?path=" + q("/../evil.txt"), b"x", "text/plain")
check(400 <= st < 500, "path traversal rejected (PUT)", str(st))
err, r = mcp("sd_read", path="/../etc/passwd")
check(err, "path traversal rejected (MCP sd_read)", str(r)[:80])

# 3. big transfers: REST PUT/GET and FTP STOR/RETR, sha256
if "--skip-big" not in sys.argv:
    data = os.urandom(SIZE * 1024 * 1024)
    sha = hashlib.sha256(data).hexdigest()
    path = f"/sdtest-big.bin"
    t0 = time.time()
    st, b = req("PUT", "/api/sd/file?path=" + path, data, "application/octet-stream", timeout=900)
    dt = time.time() - t0
    check(st in (200, 201), f"REST PUT {SIZE} MB", f"{st} {SIZE * 1024 / dt:.0f} KB/s, {dt:.1f} s")
    t0 = time.time()
    st, (h, n) = req("GET", "/api/sd/file?path=" + path, timeout=900, stream_to=True)
    dt = time.time() - t0
    check(st == 200 and h == sha and n == len(data), f"REST GET {SIZE} MB, sha256 equal", f"{n / 1024 / dt:.0f} KB/s, {dt:.1f} s")
    ftp = ftplib.FTP()
    ftp.connect(HOST, 21, timeout=60)
    ftp.login()
    t0 = time.time()
    ftp.storbinary("STOR /sdtest-ftp.bin", io.BytesIO(data), blocksize=65536)
    dt = time.time() - t0
    check(True, f"FTP STOR {SIZE} MB", f"{SIZE * 1024 / dt:.0f} KB/s, {dt:.1f} s")
    h = hashlib.sha256()
    cnt = [0]
    def cb(blk):
        h.update(blk)
        cnt[0] += len(blk)
    t0 = time.time()
    ftp.retrbinary("RETR /sdtest-ftp.bin", cb, blocksize=65536)
    dt = time.time() - t0
    check(h.hexdigest() == sha and cnt[0] == len(data), f"FTP RETR {SIZE} MB, sha256 equal", f"{cnt[0] / 1024 / dt:.0f} KB/s, {dt:.1f} s")
    ftp.delete("/sdtest-ftp.bin")
    ftp.quit()
    st, _ = req("DELETE", "/api/sd/file?path=" + path)
    check(st == 200, "big files deleted")

# 4. MCP sd_* tools, chunked sd_write
err, r = mcp("sd_info")
check(not err and isinstance(r, dict) and r.get("mounted"), "MCP sd_info")
for p in ("/mcptest/sub/blob.bin", "/mcptest/sub/hello2.txt", "/mcptest/hello.txt", "/mcptest/sub", "/mcptest"):
    mcp("sd_delete", path=p)   # leftovers of an interrupted run
err, r = mcp("sd_mkdir", path="/mcptest/sub")
check(not err, "MCP sd_mkdir", str(r)[:80])
err, r = mcp("sd_write", path="/mcptest/hello.txt", data="Hello, GEEK!\n")
err2, r2 = mcp("sd_write", path="/mcptest/hello.txt", data="line 2\n", mode="append")
err3, r3 = mcp("sd_write", path="/mcptest/hello.txt", data="x", mode="create")
check(not err and not err2 and err3, "MCP sd_write overwrite / append / create-refused")
err, r = mcp("sd_read", path="/mcptest/hello.txt")
check(not err and r.get("data") == "Hello, GEEK!\nline 2\n", "MCP sd_read text", str(r)[:80])
blob = os.urandom(1024 * 1024)
CH = 128 * 1024   # base64 ~175 KB: under the GEEK's 256 KB MCP request limit
ok = True
for i in range(0, len(blob), CH):
    err, r = mcp("sd_write", path="/mcptest/sub/blob.bin", encoding="base64",
                 data=base64.b64encode(blob[i:i + CH]).decode(), mode="overwrite" if i == 0 else "append")
    ok = ok and not err
check(ok and r.get("size") == len(blob), "MCP chunked sd_write 1 MB (128 KB chunks)", str(r)[:80] if not ok else "")
back = b""
off = 0
while True:
    err, r = mcp("sd_read", path="/mcptest/sub/blob.bin", offset=off, length=65536, encoding="base64")
    if err:
        break
    back += base64.b64decode(r["data"])
    off += r.get("length", 0)
    if r.get("eof") or r.get("length", 0) == 0:
        break
check(back == blob, "MCP chunked sd_read, data equal", f"{len(back)} B")
err, r = mcp("sd_list", path="/mcptest")
check(not err, "MCP sd_list", str(r)[:100])
err, r = mcp("sd_move", **{"from": "/mcptest/hello.txt", "to": "/mcptest/sub/hello2.txt"})
check(not err, "MCP sd_move", str(r)[:80])
e1, _ = mcp("sd_delete", path="/mcptest/sub/hello2.txt")
e2, _ = mcp("sd_delete", path="/mcptest/sub/blob.bin")
e3, _ = mcp("sd_delete", path="/mcptest/sub")
e4, _ = mcp("sd_delete", path="/mcptest")
check(not (e1 or e2 or e3 or e4), "MCP sd_delete files and folders")

# 6. unmount / remount over REST
st, b = req("POST", "/api/sd/mount", {"mount": False})
st2, b2 = req("GET", "/api/sd")
check(st == 200 and not js(b2).get("mounted"), "POST /api/sd/mount {mount:false}: unmounted", f"{st} {b[:80]}")
st3, b3 = req("GET", "/api/sd/list?path=/")
check(st3 >= 400, "listing refused while unmounted", str(st3))
st, b = req("POST", "/api/sd/mount", {"mount": True})
time.sleep(1)
st2, b2 = req("GET", "/api/sd")
check(st == 200 and js(b2).get("mounted"), "POST /api/sd/mount {mount:true}: mounted again", f"{st} {b[:80]}")

print(f"\n{'ALL PASS' if fails == 0 else str(fails) + ' FAILED'}")
sys.exit(1 if fails else 0)

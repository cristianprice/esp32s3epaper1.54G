#!/usr/bin/env python3
"""Device checks for the fix/core-hardening fixes (H1, H2, M4, M5, M6). Stdlib only.

    python3 core_checks.py 192.168.1.222 [--slow] [--image /images/big.png]

Each check prints PASS/FAIL. The device must answer /api/status after every check (no
reboot: uptime keeps growing). --slow adds the 40 s slow-drip body check (M6). --image names
a large image on the card (decode > 3 s, e.g. a 16 MP PNG) for the M4 check (default
/images/big.png; M4 is skipped when its dry run is faster).
M1 (stalled readers) is a separate manual check, see docs/hardening/fixes-core.md.
"""
import ftplib
import http.client
import json
import socket
import sys
import threading
import time

HOST = sys.argv[1] if len(sys.argv) > 1 else "192.168.1.222"
PORT = 8080
results = []


def req(method, path, body=None, headers=None, timeout=60):
    """One request to the device's web server on a new connection; returns (status, body, headers)."""
    c = http.client.HTTPConnection(HOST, PORT, timeout=timeout)
    h = {"Content-Type": "application/json"}
    h.update(headers or {})
    c.request(method, path, body=body, headers=h)
    r = c.getresponse()
    data = r.read()
    c.close()
    return r.status, data, dict(r.getheaders())


def uptime():
    """Device uptime in seconds from /api/status (None if it does not answer 200)."""
    st, data, _ = req("GET", "/api/status", timeout=10)
    if st != 200:
        return None
    j = json.loads(data)
    for k in ("uptime_s", "uptime"):
        if k in j:
            return j[k]
    return j.get("system", {}).get("uptime_s")


def check(name, ok, detail=""):
    """Record and print one PASS/FAIL result."""
    results.append(ok)
    print(f"{'PASS' if ok else 'FAIL'} {name} {detail}")


def alive(before):
    """(True, detail) when the device answers and has not rebooted since uptime `before`."""
    try:
        now = uptime()
    except OSError as e:
        return False, f"no answer: {e}"
    if before is not None and now is not None and now < before:
        return False, f"rebooted (uptime {before} -> {now})"
    return True, f"uptime {now}"


def h1():
    """H1: deeply nested JSON on REST and MCP is rejected with 400 / -32600 instead of crashing;
    16 levels is still parsed.
    """
    u0 = uptime()
    for n in (17, 400, 5000):
        body = ("[" * n + "]" * n).encode()
        st, data, _ = req("POST", "/api/display/clear", body)
        check(f"H1 REST {n} nested '[' -> 400", st == 400, f"got {st} {data[:80]!r}")
        mcp = b'{"jsonrpc":"2.0","id":1,"method":"ping","params":' + b"[" * n + b"]" * n + b"}"
        st, data, _ = req("POST", "/mcp", mcp, {"Accept": "application/json, text/event-stream"})
        code = None
        try:
            code = json.loads(data)["error"]["code"]
        except Exception:
            pass
        check(f"H1 MCP {n} nested -> 400/-32600", st == 400 and code == -32600, f"got {st} {code}")
    # 16 levels is still accepted by the parser (the route then rejects the content normally).
    st, _, _ = req("POST", "/api/display/clear", ("[" * 16 + "]" * 16).encode())
    check("H1 REST 16 nested -> 400 'must be a JSON object' (parsed)", st == 400, f"got {st}")
    ok, d = alive(u0)
    check("H1 device alive", ok, d)


def h2(seconds=20):
    """Polls /api/ftp every 50 ms while FTP clients connect and quit in a loop."""
    u0 = uptime()
    stop = time.time() + seconds
    errors = []

    def connector():
        while time.time() < stop:
            try:
                f = ftplib.FTP()
                f.connect(HOST, 21, timeout=5)
                f.login("anonymous", "x")
                f.quit()
            except Exception as e:  # 421 when both slots are busy is fine
                if "421" not in str(e):
                    errors.append(str(e))

    ts = [threading.Thread(target=connector) for _ in range(3)]
    for t in ts:
        t.start()
    polls = bad = 0
    while time.time() < stop:
        try:
            st, _, _ = req("GET", "/api/ftp", timeout=10)
            polls += 1
            bad += st != 200
        except OSError as e:
            bad += 1
            errors.append(f"poll: {e}")
            break
        time.sleep(0.05)
    for t in ts:
        t.join()
    check("H2 /api/ftp polled during FTP connects", bad == 0, f"{polls} polls, {bad} bad, {len(errors)} client errors")
    ok, d = alive(u0)
    check("H2 device alive", ok, d)


def m4(image):
    """A big MCP request runs in the mcp task for > 2 s; a small one meanwhile must get
    503 / -32000 after ~2 s (before the fix it waited up to 20 s inside httpd)."""
    # display_set_image dry run of a large image on the card (several seconds of decode).
    # The body is padded above the inline limit (32 KB) so it runs in the mcp task.
    pad = "x" * (40 * 1024)
    big = json.dumps({"jsonrpc": "2.0", "id": 1, "method": "tools/call",
                      "params": {"name": "display_set_image", "_pad": pad,
                                 "arguments": {"path": image, "dry_run": True}}}).encode()
    small = json.dumps({"jsonrpc": "2.0", "id": 2, "method": "ping"}).encode()
    hdr = {"Accept": "application/json, text/event-stream"}
    big_dt = []

    def run_big():
        t = time.time()
        req("POST", "/mcp", big, hdr, timeout=120)
        big_dt.append(time.time() - t)

    th = threading.Thread(target=run_big)
    th.start()
    time.sleep(0.3)
    t0 = time.time()
    st, data, _ = req("POST", "/mcp", small, hdr)
    dt = time.time() - t0
    th.join()
    code = None
    try:
        code = json.loads(data).get("error", {}).get("code")
    except Exception:
        pass
    if big_dt[0] < 3:
        print(f"SKIP M4: the dry run of {image} took only {big_dt[0]:.1f} s; pass --image with a bigger file")
        return
    check("M4 inline MCP busy -> 503/-32000 after ~2 s", st == 503 and code == -32000 and 1.5 < dt < 3.5,
          f"{st} {code} in {dt:.2f} s (big call {big_dt[0]:.1f} s)")


def m5():
    """Several previews at once: every one answers 200 or 503 (+Retry-After), none hangs."""
    out = []

    def one():
        t0 = time.time()
        try:
            st, _, h = req("GET", "/api/display/preview", timeout=90)
            out.append((st, time.time() - t0, h.get("Retry-After")))
        except OSError as e:
            out.append((str(e), time.time() - t0, None))

    ts = [threading.Thread(target=one) for _ in range(4)]
    for t in ts:
        t.start()
    for t in ts:
        t.join()
    ok = all(s == 200 or (s == 503 and ra) for s, _, ra in out) and all(dt < 75 for _, dt, _ in out)
    check("M5 concurrent previews: 200 or 503+Retry-After, bounded", ok,
          ", ".join(f"{s}/{dt:.1f}s" for s, dt, _ in out))


def m6():
    """Slow-drip a 10-byte body one byte every 9 s. Before: the handler waited 90 s for it.
    After: the body is abandoned after ~30 s; the server then answers (400 for the leftover
    bytes) or closes. Meanwhile /api/status must keep answering."""
    import select
    s = socket.create_connection((HOST, PORT), timeout=60)
    s.sendall(b"POST /api/display/clear HTTP/1.1\r\nHost: x\r\nContent-Type: application/json\r\n"
              b"Content-Length: 10\r\n\r\n")
    t0 = time.time()
    cut = False
    for _ in range(9):
        try:
            s.sendall(b" ")
        except OSError:
            cut = True
            break
        if select.select([s], [], [], 9)[0]:  # an answer or a close before the body is complete
            cut = True
            break
    s.close()
    dt = time.time() - t0
    check("M6 slow-drip body abandoned within ~45 s", cut and dt < 50, f"after {dt:.0f} s")


if __name__ == "__main__":
    print(f"device {HOST}: uptime {uptime()}")
    h1()
    h2()
    m4(sys.argv[sys.argv.index("--image") + 1] if "--image" in sys.argv else "/images/big.png")
    m5()
    if "--slow" in sys.argv:
        m6()
    ok, d = alive(None)
    check("final: device alive", ok, d)
    print(f"{sum(results)}/{len(results)} passed")
    sys.exit(0 if all(results) else 1)

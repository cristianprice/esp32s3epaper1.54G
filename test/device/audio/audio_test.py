#!/usr/bin/env python3
"""Device test for the audio integration (PLAN section 9): REST, MCP and the live WebSocket.

Usage (on the build host, board on the network):
    sh gen_fixtures.sh /tmp/audio_fixtures          # once (ffmpeg)
    python3 audio_test.py --host 192.168.1.222 [tests...] [--fixtures DIR] [--power]

Tests (default: all but the power ones):
    status record fixtures mcp beep live stall busy pause      -- automatic checks
    reboot   record, then POST /api/reboot (no shutdown hooks): the next boot repairs the header
    poweroff record, then POST /api/power/off {wake_after_s}: the shutdown hook finalises it
             (on USB only: deep sleep, then the timer wakes it)
--power adds reboot and poweroff. Each check prints PASS/FAIL; the exit code is the number of
failures. Things only a person can judge are printed as LISTEN lines.

Needs Python 3.8+ and `websockets` (pip install --user websockets) for the live test.
"""
import argparse, array, asyncio, base64, json, math, os, socket, struct, sys, time, urllib.error, urllib.parse, urllib.request

# A: parsed args; FAILS: messages of failed checks (the exit code is their count); DIR: SD folder
# for uploaded fixtures.
A = None
FAILS = []
DIR = "/test-audio"


def log(kind, msg):
    """Print a tagged line (PASS/FAIL/INFO/LISTEN); FAIL lines are also collected in FAILS."""
    print(f"{kind:6} {msg}", flush=True)
    if kind == "FAIL":
        FAILS.append(msg)


def check(cond, msg):
    """Log PASS or FAIL for cond and return cond."""
    log("PASS" if cond else "FAIL", msg)
    return cond


def listen(msg):
    """Print something only a person listening to the board can judge."""
    log("LISTEN", msg)


def http(method, path, body=None, raw=None, timeout=30, ctype="application/json"):
    """Send a request to the device's web server; returns (status, body bytes), also for HTTP errors."""
    url = f"http://{A.host}:{A.port}{path}"
    data = raw if raw is not None else (json.dumps(body).encode() if body is not None else None)
    req = urllib.request.Request(url, data=data, method=method)
    if data is not None:
        req.add_header("Content-Type", ctype)
    try:
        with urllib.request.urlopen(req, timeout=timeout) as r:
            return r.status, r.read()
    except urllib.error.HTTPError as e:
        return e.code, e.read()


def jget(path):
    """GET a JSON endpoint; raises RuntimeError on a non-200 answer."""
    st, b = http("GET", path)
    if st != 200:
        raise RuntimeError(f"GET {path}: {st} {b[:200]!r}")
    return json.loads(b)


def jpost(path, body=None, expect=200):
    """POST JSON; logs a FAIL when the status is not `expect` (None: any). Returns (status, dict)."""
    st, b = http("POST", path, body if body is not None else {})
    try:
        d = json.loads(b) if b else {}
    except ValueError:
        d = {"raw": b[:200]}
    if expect is not None and st != expect:
        log("FAIL", f"POST {path} {body} -> {st} {d}")
    return st, d


def state():
    """Current audio state (GET /api/audio)."""
    return jget("/api/audio")


def wait_mode(modes, timeout):
    """Poll the audio state every 0.2 s until its mode is in `modes` or timeout; returns the last state."""
    t = time.time()
    while time.time() - t < timeout:
        s = state()
        if s["mode"] in modes:
            return s
        time.sleep(0.2)
    return state()


def mcp(tool, args):
    """Call an MCP tool; returns (result, joined text content), or (None, error text) on HTTP failure."""
    body = {"jsonrpc": "2.0", "id": int(time.time() * 1000) % 100000, "method": "tools/call",
            "params": {"name": tool, "arguments": args}}
    st, b = http("POST", "/mcp", body, timeout=60)
    if st != 200:
        return None, f"HTTP {st} {b[:200]!r}"
    r = json.loads(b)["result"]
    text = " ".join(c.get("text", "") for c in r.get("content", []))
    return r, text


def download(path):
    """Download a file from the SD card; raises RuntimeError on failure."""
    st, b = http("GET", "/api/sd/file?path=" + urllib.parse.quote(path), timeout=60)
    if st != 200:
        raise RuntimeError(f"download {path}: {st}")
    return b


def parse_wav(b):
    """Walk the RIFF chunks of a WAV file and return fmt fields, data offset/size and the RIFF size.

    Returns None if it is not RIFF/WAVE. Chunks are padded to an even size, as RIFF requires.
    """
    if len(b) < 44 or b[:4] != b"RIFF" or b[8:12] != b"WAVE":
        return None
    pos, info = 12, {}
    while pos + 8 <= len(b):
        cid, size = b[pos:pos + 4], struct.unpack("<I", b[pos + 4:pos + 8])[0]
        if cid == b"fmt ":
            fmt, ch, rate, _, _, bits = struct.unpack("<HHIIHH", b[pos + 8:pos + 24])
            info.update(fmt=fmt, ch=ch, rate=rate, bits=bits)
        elif cid == b"data":
            info.update(data_off=pos + 8, data_size=size)
            break
        pos += 8 + size + (size & 1)
    info["riff_size"] = struct.unpack("<I", b[4:8])[0]
    return info


def check_recording(b, rate, min_s, max_s, what):
    """Check a recorded WAV: PCM 16-bit mono at `rate`, consistent RIFF/data sizes, duration in
    [min_s, max_s] and real microphone data (not digital silence). Returns the parsed header.
    """
    w = parse_wav(b)
    if not check(w is not None and "data_off" in w, f"{what}: RIFF/WAVE header with fmt and data chunks"):
        return
    check(w["fmt"] == 1 and w["ch"] == 1 and w["bits"] == 16 and w["rate"] == rate,
          f"{what}: PCM 16-bit mono {rate} Hz (got fmt {w['fmt']} ch {w['ch']} bits {w['bits']} rate {w['rate']})")
    check(w["data_size"] == len(b) - w["data_off"], f"{what}: data size {w['data_size']} = file - header ({len(b) - w['data_off']})")
    check(w["riff_size"] == len(b) - 8, f"{what}: RIFF size {w['riff_size']} = file - 8 ({len(b) - 8})")
    dur = w["data_size"] / (rate * 2)
    check(min_s <= dur <= max_s, f"{what}: duration {dur:.2f} s in {min_s}..{max_s}")
    pcm = array.array("h", b[w["data_off"]:w["data_off"] + (w["data_size"] & ~1)])
    if sys.byteorder != "little":
        pcm.byteswap()
    n = max(1, len(pcm))
    rms = math.sqrt(sum(x * x for x in pcm) / n)
    db = 20 * math.log10(rms / 32768) if rms > 0 else -120
    nonzero = sum(1 for x in pcm if x) / n
    # Digital silence (all zeros, or a constant) means no data from the microphone slot. A
    # quiet room is still far above that: the ES8311 ADC noise floor alone moves the low bits.
    check(nonzero > 0.5 and rms > 1.0, f"{what}: not digital silence (RMS {db:.1f} dBFS, {nonzero * 100:.0f} % non-zero samples)")
    peak = max((abs(x) for x in pcm), default=0)
    log("INFO", f"{what}: peak {20 * math.log10(max(peak, 1) / 32768):.1f} dBFS, RMS {db:.1f} dBFS")
    return w


# ---------------------------------------------------------------- tests

def t_status():
    """GET /api/audio returns a valid mode and the alerts block."""
    s = state()
    check(s["mode"] in ("idle", "playing", "paused", "recording", "monitoring"), f"GET /api/audio mode={s['mode']}")
    check("alerts" in s and "events" in s["alerts"], "state includes alerts")
    log("INFO", f"volume {s['volume']}, mic gain {s['mic_gain_db']} dB, powered {s['powered']}, last_error '{s['last_error']}'")
    jpost("/api/audio/stop", {}, expect=None)


def t_record():
    """Record 5 s at 16 kHz (stopped by max_seconds) and ~3 s at 44.1 kHz (explicit stop); check the
    files, last_recording and the recordings list.
    """
    st, d = jpost("/api/audio/record", {"rate": 16000, "max_seconds": 5})
    if st != 200:
        return
    path = d["path"]
    check(path.startswith("/recordings/rec-") and path.endswith(".wav"), f"record path {path}")
    time.sleep(1.5)
    s = state()
    check(s["mode"] == "recording" and s["path"] == path, f"mode recording ({s['mode']})")
    log("INFO", f"level while recording: {s['level']} (rms {s['rms_db']} dBFS) -- speak near the board to see it move")
    s = wait_mode(("idle",), 10)
    check(s["mode"] == "idle", "recording stopped by max_seconds")
    lr = s.get("last_recording", {})
    check(lr.get("path") == path and 4800 <= lr.get("duration_ms", 0) <= 5300,
          f"last_recording {lr.get('path')} duration {lr.get('duration_ms')} ms (5000 expected)")
    b = download(path)
    local = os.path.join(A.out, os.path.basename(path))
    open(local, "wb").write(b)
    check_recording(b, 16000, 4.8, 5.3, "5 s recording")
    recs = jget("/api/audio/recordings")["recordings"]
    e = [r for r in recs if r["path"] == path]
    check(bool(e) and abs(e[0].get("duration_ms", 0) - 5000) < 300, "GET /api/audio/recordings lists it with its duration")
    # Explicit stop at 44.1 kHz.
    st, d = jpost("/api/audio/record", {"rate": 44100})
    if st == 200:
        time.sleep(3)
        st, r = jpost("/api/audio/stop", {})
        rec = r.get("recording", {})
        check(st == 200 and rec.get("path") == d["path"] and 2700 <= rec.get("duration_ms", 0) <= 3400,
              f"stop returns the recording ({rec})")
        check_recording(download(d["path"]), 44100, 2.7, 3.4, "44.1 kHz recording")
    listen(f"play {local} on a PC: your voice clear, not clipped, not too quiet (else mic_gain; silent -> MIC_SLOT 1)")


def upload(local, remote):
    """Upload a local file to the SD card; True on success."""
    st, _ = http("PUT", "/api/sd/file?path=" + urllib.parse.quote(remote), raw=open(local, "rb").read(), timeout=120,
                 ctype="application/octet-stream")
    return st in (200, 201)


def t_fixtures():
    """Play every generated fixture (WAV/MP3 at several rates and channel counts) and check duration,
    playback speed against the wall clock, underruns and errors.
    """
    files = sorted(f for f in os.listdir(A.fixtures) if f.endswith((".wav", ".mp3")) and not f.startswith(("mcp_", "long_")))
    if not check(bool(files), f"fixtures in {A.fixtures} (run gen_fixtures.sh)"):
        return
    http("POST", "/api/sd/mkdir", {"path": DIR})
    for f in files:
        if not check(upload(os.path.join(A.fixtures, f), f"{DIR}/{f}"), f"upload {f}"):
            continue
        st, _ = jpost("/api/audio/play", {"path": f"{DIR}/{f}", "force": True})
        if st != 200:
            continue
        t0 = time.time()
        time.sleep(1.0)
        s = state()
        ta, ea = time.time(), s["elapsed_ms"]
        dur = s["duration_ms"]
        log("INFO", f"{f}: {s['format']} {s['src_rate']} Hz x{s['src_channels']}, I2S {s['rate']} Hz, duration {dur} ms")
        time.sleep(4.0)
        s = state()
        slope = (s["elapsed_ms"] - ea) / max(1.0, (time.time() - ta) * 1000)
        s = wait_mode(("idle",), 15)
        wall = (time.time() - t0) * 1000
        check(s["mode"] == "idle", f"{f}: played to the end")
        check(abs(dur - 6000) <= 200, f"{f}: duration_ms {dur} (6000 expected)")
        # elapsed_ms against the wall clock over 4 s (HTTP polling over Wi-Fi jitters by up to
        # ~0.3 s): catches a wrong rate (e.g. 44.1 vs 48 kHz is 9 %, mono/stereo mix-up 100 %)
        check(0.9 <= slope <= 1.1, f"{f}: playback speed {slope:.3f} x real time")
        # start-up (codec power-up, 250 ms prefill) and 0.2 s polling come on top of the 6 s
        check(5500 <= wall <= 7200, f"{f}: wall time {wall:.0f} ms")
        check(s["underruns"] == 0, f"{f}: underruns {s['underruns']}")
        check(not s["last_error"], f"{f}: last_error '{s['last_error']}'")
    listen("each fixture: 440 Hz, 880 Hz (one octave up), 660 Hz, 2 s each, same pitch for every file, no crackles")


def t_mcp():
    """MCP audio tools: audio_play with base64 data (small and ~MB sized), save_as, status, recordings
    list, beep, bad data rejected, record start/stop.
    """
    f = os.path.join(A.fixtures, "mcp_16k_mono.wav")
    if not check(os.path.exists(f), "fixture mcp_16k_mono.wav"):
        return
    data = base64.b64encode(open(f, "rb").read()).decode()
    save = f"{DIR}/mcp_saved.wav"
    http("POST", "/api/sd/mkdir", {"path": DIR})
    r, text = mcp("audio_play", {"data": data, "save_as": save, "force": True})
    check(r is not None and not r.get("isError"), f"MCP audio_play data ({len(data)} B base64) -> {text[:120]}")
    s = state()
    check(s["source"] == "buffer" and s["mode"] == "playing", f"playing from buffer ({s['mode']}, {s['source']})")
    wait_mode(("idle",), 15)
    st, b = http("GET", "/api/sd/list?path=" + DIR)
    names = [e["name"] for e in json.loads(b).get("entries", [])] if st == 200 else []
    check("mcp_saved.wav" in names, "save_as wrote the file")
    big = os.path.join(A.fixtures, "mcp_big_44k_stereo.wav")
    if check(os.path.exists(big), "fixture mcp_big_44k_stereo.wav"):
        raw = open(big, "rb").read()
        data = base64.b64encode(raw).decode()
        t = time.time()
        r, text = mcp("audio_play", {"data": data, "force": True})
        check(r is not None and not r.get("isError"),
              f"MCP audio_play {len(raw) / 1e6:.2f} MB audio ({len(data) / 1e6:.2f} MB base64) in {time.time() - t:.1f} s -> {text[:80]}")
        time.sleep(1)
        s = state()
        check(s["source"] == "buffer" and s["mode"] == "playing" and abs(s["duration_ms"] - 8000) <= 100,
              f"big buffer playing ({s['mode']}, {s['source']}, {s['duration_ms']} ms)")
        s = wait_mode(("idle",), 15)
        check(s["mode"] == "idle" and s["underruns"] == 0 and not s["last_error"],
              f"big buffer played to the end (underruns {s['underruns']}, error '{s['last_error']}')")
    r, text = mcp("audio_status", {})
    check(r is not None and not r.get("isError") and '"mode"' in text, "MCP audio_status")
    r, text = mcp("audio_list_recordings", {})
    check(r is not None and not r.get("isError"), "MCP audio_list_recordings")
    r, text = mcp("audio_beep", {"pattern": "double"})
    check(r is not None and not r.get("isError"), f"MCP audio_beep: {text}")
    r, text = mcp("audio_play", {"data": "!!!notbase64", "force": True})
    check(r is not None and r.get("isError"), f"MCP audio_play bad data is a tool error: {text[:100]}")
    r, text = mcp("audio_record_start", {"max_seconds": 2})
    ok = r is not None and not r.get("isError")
    check(ok, f"MCP audio_record_start: {text[:100]}")
    if ok:
        time.sleep(1)
        r, text = mcp("audio_record_stop", {})
        check(r is not None and not r.get("isError") and "duration_ms" in text, f"MCP audio_record_stop: {text[:120]}")
    listen("MCP: the 6 s tone sequence, then 8 s of 440 Hz, then a double beep")


def t_beep():
    """Beep patterns and custom tones; a bad pattern gives 400; the codec powers down ~5 s after."""
    for p in ("single", "double", "rising", "falling"):
        st, _ = jpost("/api/audio/beep", {"pattern": p})
        check(st == 200, f"beep {p}")
        time.sleep(1.2)
    st, _ = jpost("/api/audio/beep", {"freq": 2000, "ms": 80, "count": 3})
    check(st == 200, "beep 2 kHz x3")
    st, _ = jpost("/api/audio/beep", {"pattern": "nope"}, expect=400)
    check(st == 400, "bad pattern -> 400")
    time.sleep(6)
    s = state()
    check(not s["powered"], f"codec rail off ~5 s after the last beep (powered={s['powered']})")
    listen("single: one 1 kHz beep; double: two; rising: three tones up; falling: three down; then three short 2 kHz. "
           "No clicks, no hum or hiss afterwards")


async def live_session(seconds, force=False):
    """Listen to /api/audio/live for `seconds` and collect stats: messages, samples, gaps, text
    frames, non-zero frames and the lag of received audio behind the wall clock (16 kHz s16 mono).
    """
    import websockets
    uri = f"ws://{A.host}:{A.port}/api/audio/live" + ("?force=1" if force else "")
    res = {"msgs": 0, "samples": 0, "gaps": 0, "max_gap_ms": 0, "text": [], "nonzero": 0, "lag": []}
    async with websockets.connect(uri, max_size=None, ping_interval=None) as ws:
        t0 = last = time.time()
        while time.time() - t0 < seconds:
            try:
                m = await asyncio.wait_for(ws.recv(), timeout=2)
            except asyncio.TimeoutError:
                res["gaps"] += 1
                continue
            except websockets.ConnectionClosed:
                res["closed"] = True
                break
            now = time.time()
            if isinstance(m, str):
                res["text"].append(m)
                continue
            gap = (now - last) * 1000
            last = now
            res["max_gap_ms"] = max(res["max_gap_ms"], gap)
            if res["msgs"] and gap > 200:
                res["gaps"] += 1
            res["msgs"] += 1
            res["samples"] += len(m) // 2
            res["nonzero"] += any(m)
            # lag: wall time minus audio received; it grows when frames are lost or queue up
            res["lag"].append((now - t0, now - t0 - res["samples"] / 16000))
        res["secs"] = time.time() - t0
    return res


def t_live():
    """Live listening: sample rate, gaps, device-side drops, latency growth, end of monitoring when
    the socket closes, and listening during a 44.1 kHz recording.
    """
    jpost("/api/audio/stop", {}, expect=None)
    before = state()
    secs = A.live_seconds
    r = asyncio.run(live_session(secs))
    after = state()
    sps = r["samples"] / max(r["secs"], 0.001)
    log("INFO", f"live {secs} s: {r['msgs']} messages, {r['samples']} samples, {sps:.0f} samples/s, "
               f"gaps>200ms {r['gaps']}, max gap {r['max_gap_ms']:.0f} ms, text {r['text']}")
    check(not r["text"], "no error text frame")
    check(15200 <= sps <= 16300, f"sample rate {sps:.0f}/s (16000 expected; below means drops)")
    # The device buffers 1 s and drops nothing below that; single gaps of ~0.4 s are Wi-Fi
    # jitter (both ends here are on Wi-Fi) and show up as one dropout in the page's 200 ms buffer.
    check(r["max_gap_ms"] < 1000, f"largest gap {r['max_gap_ms']:.0f} ms ({r['gaps']} over 200 ms)")
    dropped = after["live_dropped"] - before["live_dropped"] if after["live_dropped"] >= before["live_dropped"] else after["live_dropped"]
    check(dropped <= secs, f"frames dropped on the device: {dropped}")
    check(r["nonzero"] > r["msgs"] * 0.9, "frames carry audio (not all zero)")
    lag = r["lag"]
    if len(lag) > 100:
        w = max(5.0, min(30.0, secs / 6))
        head = min(l for t, l in lag if t <= w)
        tail = min(l for t, l in lag if t >= lag[-1][0] - w)
        log("INFO", f"live lag (wall - audio, min over {w:.0f} s): start {head * 1000:.0f} ms, end {tail * 1000:.0f} ms")
        check(tail - head < 0.3, f"live latency growth {(tail - head) * 1000:.0f} ms over {secs} s")
    time.sleep(1)
    s = state()
    check(s["mode"] == "idle" and not s["live"], f"monitoring ends when the socket closes ({s['mode']}, live={s['live']})")
    # Listening during a recording: both go on.
    st, d = jpost("/api/audio/record", {"rate": 44100, "max_seconds": 6})
    if st == 200:
        r = asyncio.run(live_session(4))
        sps = r["samples"] / max(r["secs"], 0.001)
        check(15000 <= sps <= 16500 and not r["text"], f"live during a 44.1 kHz recording: {sps:.0f} samples/s")
        wait_mode(("idle",), 10)
        check_recording(download(d["path"]), 44100, 5.8, 6.3, "recording while listening")
    listen("web Audio tab -> Listen: speech heard ~0.3 s late, no gaps, for several minutes; live_dropped stays ~0")


def t_stall():
    """A listener that stops reading (tiny receive window, never reads) must not hold the server."""
    jpost("/api/audio/stop", {}, expect=None)
    st, d = jpost("/api/audio/record", {"rate": 44100, "max_seconds": 25})
    sk = socket.socket()
    sk.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 2048)
    sk.connect((A.host, A.port))
    key = base64.b64encode(os.urandom(16)).decode()
    sk.sendall((f"GET /api/audio/live HTTP/1.1\r\nHost: {A.host}\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                f"Sec-WebSocket-Key: {key}\r\nSec-WebSocket-Version: 13\r\n\r\n").encode())
    check(b" 101 " in sk.recv(200), "stalled listener: handshake")
    t = time.time()
    while not state()["live"] and time.time() - t < 3:   # the session opens just after the 101
        time.sleep(0.05)
    t0, worst, ended = time.time(), 0.0, None
    while time.time() - t0 < 15:
        t = time.time()
        http("GET", "/api/status", timeout=15)
        worst = max(worst, time.time() - t)
        if ended is None and not state()["live"]:
            ended = time.time() - t0
        time.sleep(0.1)
    check(worst < 2.0, f"stalled listener: worst /api/status {worst:.2f} s while it stalls")
    check(ended is not None, f"stalled listener: session dropped after {ended if ended is None else round(ended, 1)} s")
    r = asyncio.run(live_session(3))
    check(r["msgs"] > 60 and not r["text"], f"a new listener works afterwards ({r['msgs']} messages in 3 s, 25/s expected)")
    sk.close()
    if st == 200:
        st, e = jpost("/api/audio/stop", {})
        s = state()
        check(s["overruns"] == 0, f"recording under the stalled listener: overruns {s['overruns']}")
        rec = e.get("recording", {})
        check(rec.get("path") == d["path"] and rec.get("duration_ms", 0) > 15000, f"recording kept going ({rec})")


def t_busy():
    """Exclusion rules: record/play/beep/live during playback or recording give 409 or busy, unless
    force is given (which stops or finalises the other operation).
    """
    long = os.path.join(A.fixtures, "long_60s.mp3")
    http("POST", "/api/sd/mkdir", {"path": DIR})
    if not check(os.path.exists(long) and upload(long, f"{DIR}/long_60s.mp3"), "upload long_60s.mp3"):
        return
    jpost("/api/audio/play", {"path": f"{DIR}/long_60s.mp3", "force": True})
    time.sleep(1)
    st, d = jpost("/api/audio/record", {}, expect=409)
    check(st == 409, f"record during playback -> 409 ({d.get('error')})")
    st, _ = jpost("/api/audio/beep", {"pattern": "double"})
    check(st == 200, "beep during playback is mixed in")
    listen("busy: the 523 Hz tone keeps playing with a double beep on top")
    async def ws_busy():
        r = await live_session(2)
        return r
    r = asyncio.run(ws_busy())
    check(any("busy" in t for t in r["text"]), f"live listen during playback -> {r['text']} then close")
    st, d = jpost("/api/audio/record", {"force": True})
    check(st == 200, "record with force stops the playback")
    time.sleep(2)
    st, e = jpost("/api/audio/play", {"path": f"{DIR}/long_60s.mp3"}, expect=409)
    check(st == 409, f"play during recording -> 409 ({e.get('error')})")
    st, _ = jpost("/api/audio/beep", {}, expect=409)
    check(st == 409, "beep during recording is refused")
    st, _ = jpost("/api/audio/play", {"path": f"{DIR}/long_60s.mp3", "force": True})
    check(st == 200, "play with force finalises the recording")
    s = state()
    lr = s.get("last_recording", {})
    check(lr.get("path") == d.get("path"), f"forced-off recording finalised ({lr})")
    if lr.get("path"):
        check_recording(download(lr["path"]), 16000, 1.5, 3.5, "forced-off recording")
    jpost("/api/audio/stop", {})


def t_pause():
    """Pause holds the position, resume continues, volume steps are applied; stop returns to idle."""
    vol0 = state()["volume"]
    http("POST", "/api/sd/mkdir", {"path": DIR})
    upload(os.path.join(A.fixtures, "long_60s.mp3"), f"{DIR}/long_60s.mp3")
    jpost("/api/audio/play", {"path": f"{DIR}/long_60s.mp3", "force": True})
    time.sleep(2)
    jpost("/api/audio/pause", {})
    e1 = state()["elapsed_ms"]
    time.sleep(2)
    s = state()
    check(s["mode"] == "paused" and abs(s["elapsed_ms"] - e1) < 100, f"paused holds the position ({e1} -> {s['elapsed_ms']})")
    jpost("/api/audio/resume", {})
    time.sleep(1.5)
    s = state()
    check(s["mode"] == "playing" and s["elapsed_ms"] > e1 + 1000, f"resume continues ({s['elapsed_ms']} ms)")
    for v in (100, 30, 0, vol0):
        st, d = jpost("/api/audio/volume", {"volume": v})
        check(st == 200 and d.get("volume") == v, f"volume {v}")
        time.sleep(2)
    jpost("/api/audio/stop", {})
    check(state()["mode"] == "idle", "stop")
    listen("pause: silent, no buzz; resume at the same place; volume 100 loud but not distorted, 30 quieter, 0 silent "
           "(else tune HW_OUT_VOL in audio_svc.c)")


def wait_back(timeout=60):
    """Wait for the device to answer /api/audio again after a reboot; returns its state or None."""
    t = time.time()
    time.sleep(3)
    while time.time() - t < timeout:
        try:
            return state()
        except Exception:
            time.sleep(1)
    return None


def t_reboot():
    """Reboot during a recording; after boot the WAV header must have been repaired."""
    st, d = jpost("/api/audio/record", {"rate": 16000})
    if st != 200:
        return
    time.sleep(5)
    st, _ = http("POST", "/api/reboot", {})
    check(st == 200, "reboot while recording (esp_restart: no shutdown hooks, the header keeps placeholder sizes)")
    if not check(wait_back(90) is not None, "device back after reboot"):
        return
    time.sleep(3)   # the repair runs in the audio task at start
    b = download(d["path"])
    check_recording(b, 16000, 3.0, 6.0, "recording cut by a reboot (header repaired at boot)")
    log("INFO", "serial log should show 'header repaired' for " + d["path"])


def t_poweroff():
    """Power off (timer wake) during a recording; the shutdown hook must have finalised the file."""
    st, d = jpost("/api/audio/record", {"rate": 16000})
    if st != 200:
        return
    time.sleep(5)
    st, _ = http("POST", "/api/power/off", {"wake_after_s": 10})
    check(st == 200, "power off while recording (wakes after 10 s on USB)")
    if not check(wait_back(120) is not None, "device back after power-off"):
        return
    check_recording(download(d["path"]), 16000, 4.0, 6.5, "recording ended by power-off (finalised by the shutdown hook)")
    listen("battery only, manual: start a recording, hold PWR 3 s (or pull USB and battery), boot again: the "
           "serial log shows the header finalised or repaired and the file plays to the cut point")


# Test name (command line) -> function.
TESTS = {"status": t_status, "record": t_record, "fixtures": t_fixtures, "mcp": t_mcp, "beep": t_beep,
         "live": t_live, "stall": t_stall, "busy": t_busy, "pause": t_pause, "reboot": t_reboot, "poweroff": t_poweroff}


def main():
    """Run the selected tests, then restore volume and alert settings; exit code = failure count."""
    global A
    p = argparse.ArgumentParser()
    p.add_argument("--host", default="192.168.1.222")
    p.add_argument("--port", type=int, default=8080)
    p.add_argument("--fixtures", default="/tmp/audio_fixtures")
    p.add_argument("--out", default="/tmp/audio_test_out")
    p.add_argument("--live-seconds", type=int, default=30)
    p.add_argument("--power", action="store_true", help="also run reboot and poweroff")
    p.add_argument("tests", nargs="*")
    A = p.parse_args()
    os.makedirs(A.out, exist_ok=True)
    names = A.tests or [n for n in TESTS if n not in ("reboot", "poweroff")] + (["reboot", "poweroff"] if A.power else [])
    alerts0 = jget("/api/audio/alerts")
    vol0 = state()["volume"]
    try:
        for n in names:
            print(f"==== {n}", flush=True)
            try:
                TESTS[n]()
            except Exception as e:   # keep going: one broken step should not hide the rest
                log("FAIL", f"{n}: {type(e).__name__}: {e}")
    finally:
        try:
            jpost("/api/audio/stop", {}, expect=None)
            jpost("/api/audio/volume", {"volume": vol0}, expect=None)
            jpost("/api/audio/alerts", alerts0, expect=None)
        except Exception:
            pass
    print(f"==== {len(FAILS)} failure(s)")
    for f in FAILS:
        print("  -", f)
    sys.exit(min(len(FAILS), 100))


if __name__ == "__main__":
    main()

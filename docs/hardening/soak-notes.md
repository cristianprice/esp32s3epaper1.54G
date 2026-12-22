# Soak harness: first runs on the device

Notes from running `test/device/soak/soak.py` against the real board. Add a section per run.

## 2026-12-22: 10-minute smoke run

Command (on the build host):

    cd test/device/soak && python3 soak.py run --host 192.168.1.222 --quick 10m --out /tmp/soak-quick

- Firmware 3712ae0 (main f9984c8 plus the `prep/hardening` merge, which changes no firmware).
  Device uptime 1789 s at the start, reset reason `usb`. No SNMP in this firmware.
- **Overall: PASS**, 0 failed checks. 642 operations, **0 errors, 0 busy**, no reboot, no
  unreachable poll.
- Jobs run: mem, rest, mcp, sd, ftp, http + https (small and 2 MB big), image (one set and
  panel refresh), audio (beep, 5 s record, WAV check, play, delete), live (20 s at 16 kHz).
  The SNMP job skipped itself (`GET /api/snmp` -> 404), as designed.
- Teardown left the device as before: the screen shows
  `/images/upload-20261221-205943.jpg` again, `/soak`, `/images/soak-*.bmp`,
  `/http/lab/www/soak/` and the test recording are gone.
- **Harness changes: none needed.** The MCP tool names (`sensor_read`, `display_status`,
  `sd_list`), the REST paths, the audio and live-listen calls, FTP, HTTPS and the
  SNMP-absent detection all worked against the real device on the first run.

### Latency (ms, successful operations)

| Service / op | Count | p50 | p95 | max |
|---|---|---|---|---|
| rest (all paths) | 201 | 65-105 | 113-940 | 944 |
| mcp tools/list | 60 | 126 | 1004 | 1143 |
| mcp sensor_read / display_status / sd_list | 60 each | 21-30 | 31-60 | 614 |
| mem poll (`/api/status` + `/api/sys/memory`) | 61 | 145 | 979 | 1448 |
| http get_small (6 KB) | 30 | 103 | 265 | 826 |
| https get_small (6 KB, new TLS session each) | 30 | 811 | 902 | 1024 |
| http / https get_big (2 MB) | 1 / 1 | 1451 / 3482 | | |
| sd put / get / delete (256 KB) | 10 each | 310 / 247 / 25 | 549 / 300 / 32 | 553 |
| ftp stor / retr / dele (256 KB) | 10 each | 317 / 266 / 17 | 337 / 306 / 19 | 342 |
| image refresh (set to panel done) | 1 | 22537 | | |

### Memory (61 polls, 10 s apart)

| Metric | Start | End | Lowest |
|---|---|---|---|
| internal free | 172723 | 172183 | 154483 |
| internal minimum since boot | 121228 | 110016 | 110016 |
| internal largest block | 96256 | 96256 | 79872 |
| PSRAM free | 7636680 | 7637580 | 7483020 |
| internal allocated blocks | 611 | 630 | 611 (highest 663) |
| open sockets | 14 | 13 | 13 (highest 16) |

No trend: internal free and blocks end where they started (the 8-minute leak fit is noise, as
expected for a short run). The minimum since boot dropped 11 KB to 110.0 KB, still above the
90 KB target; it fell during the audio record/play step (+90-110 s, to 110.6 KB) and the
live-listen step (+150-171 s, to 110.0 KB). The largest internal block dipped to 79.9 KB once
(+190 s) and was back to 96.3 KB at the next poll.

## Findings

1. **Wi-Fi modem sleep adds about 200 ms per round trip (not a bug; a trade-off).** About a
   third of all port-8080 requests take 520-630 ms (some 830-1000 ms), even on an idle
   device with one request a second. A raw-socket timing of `GET /api/wifi` shows connect,
   time to first byte and the rest of the body each taking either about 5-25 ms or about
   205 ms; three 205 ms steps make the 620 ms requests. The host saw no TCP
   retransmissions (`nstat`). This is the station in `WIFI_PS_MIN_MODEM`
   (`components/wifi_manager/wifi_manager.c`), waking at the AP's DTIM beacons (about
   205 ms apart here); `ping` from the host averages 75 ms, max 219 ms. Live listen already
   turns power save off. If snappier REST/MCP matters more than power, turn power save off
   while on USB, or while 8080 has open connections. Left as is.
2. **HTTPS small-file latency is about 0.8 s**, because every request is a new TLS handshake
   on top of the modem-sleep round trips. Expected; not a regression.
3. **The ~6 s status polls seen under the earlier 15-minute mixed load did not show up** at
   these rates: the slowest `/api/status` + `/api/sys/memory` poll was 1.45 s. A longer soak
   at default rates (with 8 MB HTTP downloads and 1 MB FTP/SD transfers) is still needed to
   see them.
4. The web server keeps the socket open after a response even when the request says
   `Connection: close` (a raw client that reads until EOF waits for its own timeout). Clients
   that honour `Content-Length` (browsers, `http.client`, curl) are not affected. Minor.

5. **Task stacks flagged "low" (< 1024 B free, none below the 512 B critical line):** `ftp`
   784 B (PSRAM stack), `sys_info` 992 B, plus the ESP-IDF `ipc0/1` (620/532 B) and `IDLE0/1`
   (772/780 B) system tasks. The `ftp` margin is the one to watch in a long soak; growing it
   by 1 KB costs PSRAM only.

No firmware errors and no reboots in the run. Next: a 4-24 h soak at the
default rates (`--hours 4`), then again once SNMP is merged.

## 2026-12-22: follow-up fixes and two more 10-minute runs

Fixes for findings 1, 4 and 5 (commits e457e9d, b429672, 387149b, 3ccf1f1), and the FTP stall
note in `fixes-core.md` M1:

- **Wi-Fi power save** is off on USB power and `WIFI_PS_MIN_MODEM` on battery; transfer and
  live-listen holds still turn it off on battery. `/api/status` shows
  `wifi.station.power_save`. On USB, 50 `GET /api/wifi` 1 s apart: p50 126 -> 17 ms, p95
  640 -> 23 ms, max 1036 -> 53 ms. The battery side is not verified on the device yet (the
  board stays on the build host's USB).
- **FTP stall**: `426` after 30.3 s with a 4 KB receive buffer set before connecting
  (`test/device/hardening/m1_ftp_stall.py`), 40.7 s and then 31 s with `m1_stall.py` (was
  60.7 s). The HTTP part of `m1_stall.py` is unchanged: a third download gets 200 after 42 s,
  and both stalled sockets are closed by the device.
- **`Connection: close`** is honoured on 8080 (`test/device/hardening/conn_close.py`).
  The soak harness sends it on every request, so the runs below exercise it.
- **Stacks** (lowest free in the run): `sys_info` 992 -> 2048 B, `ftp` 784 -> 2208 B,
  `ipc0/1` 620/532 -> 1132/1092 B. `IDLE0/1` (708/780 B) are left as they are.

Firmware for both runs: the tree of 3ccf1f1 (the device reports `387149b-dirty`, because it
was built before the commit). Same command and rates as above.

| | 3712ae0 (first run) | run 2 (`/tmp/soak-quick2`) | run 3 (`/tmp/soak-quick3`) |
|---|---|---|---|
| Result | PASS, 0 errors / 642 | **FAIL**: 1 error / 639 (one mem poll timed out at 30 s) | PASS, 0 errors / 642 |
| rest p50 / p95 / max (ms) | 65-105 / 113-940 / 944 | 16-35 / 18-232 / 233 | 16-54 / 21-70 / 138 |
| mcp tools/list p50 / p95 | 126 / 1004 | 66 / 78 | 64 / 79 |
| mcp small tools p95 | 31-60 | 24-32 | 24-32 |
| mem poll p50 / p95 / max | 145 / 979 / 1448 | 63 / 112 / 4154 (+1 timeout) | 64 / 112 / 133 |
| http get_small p50 / p95 | 103 / 265 | 44 / 56 | 45 / 55 |
| https get_small p50 / p95 | 811 / 902 | 444 / 684 | 458 / 718 |
| sd put / get p50 | 310 / 247 | 238 / 257 | 235 / 248 |
| ftp stor / retr p50 | 317 / 266 | 261 / 270 | 258 / 252 |
| internal free lowest | 154483 | 153547 | 153471 |
| internal min since boot (end) | 110016 | 109088 | 109000 |
| internal largest block lowest | 79872 | 79872 | 79872 |
| PSRAM free lowest | 7483020 | 7542884 | 7519480 |

The extra 1 KB of IPC stack costs about 1 KB of internal RAM (minimum since boot 109.0 KB, was
110.0 KB). No trend in either run.

**Open: the run 2 timeout.** One `/api/status` + `/api/sys/memory` poll at +470 s got no
answer for 30 s. Every other request in that window (REST, MCP, HTTP-sim, SD, FTP) answered
normally, and the next poll was fine. There is no serial log of that moment. It did not happen
again in 600 sequential polls (worst 0.24 s) or in run 3. The same run had one 4.15 s poll.
Slow polls (6.2 s) were also seen before these changes, under the 15-minute mixed load. One
new factor is that 8080 now closes first on `Connection: close`, so its sockets wait in
TIME_WAIT on the device (`LWIP_MAX_ACTIVE_TCP` 24, `TCP_MSL` 60 s; lwIP reuses the oldest
TIME_WAIT PCB when it runs out). Watch for this in the long soak, with serial capture.

## 2026-12-22: 1.89 h soak at default rates (stopped early on purpose)

Command: `soak.py run --host 192.168.1.222 --hours 4 --out ~/epd_tools/soak-4h` with a
timestamped serial capture (`sercap_ts.py`). Firmware e1a2cd0 (main 1c89fcf is the same
firmware). The user stopped it after 1.89 h (no more multi-hour runs).

- **Overall: PASS**, 0 failed checks, **no reboot**. 2769 operations, **1 error** (MCP
  `sensor_read`, 1 of 1352 MCP calls, 0.07 %). Every other job 0 errors: REST 679, MCP 1352,
  mem polls 227, HTTP 115, HTTPS 115, SD 69, FTP 69 (1 MB each), SNMP 69 (v2c MIB-II, v3
  IF-MIB, v3 private; the `v2c_dataset` step skipped itself 23 times: no dataset was mapped to
  the soak community), audio 30, image 8, live listen 2 (120 s each).
- **Leak fit** (after 900 s warm-up, 196 samples): internal free +231 B/h, PSRAM free
  +1873 B/h, internal blocks -0.2/h, open sockets +0.1/h, all R² 0.00 = no trend.
- **Memory**: internal free 164.6 KB at start, 163.6 KB at end, lowest 145.7 KB; minimum
  since boot 97.6 KB (target 90 KB; it fell during audio/live steps); largest internal block
  88 KB at start and end, lowest 71.7 KB (back at the next poll); PSRAM free about 7.2 MB; open
  sockets 12-17.
- **Stacks (lowest free)**: only the ESP-IDF `IDLE0/1` (772/780 B) are under 1 KB; then
  `ipc1` 1044, `sys_evt` 1072, `tiT` 1084, `ipc0` 1100, `audio` 1184, `audio_ws` 1208 B;
  everything else at least 1.4 KB. None near the 512 B critical line.
- **Latency p95 (ms)**: REST 21-45 (max 235), MCP small tools 25-32, `tools/list` (30 KB)
  106, mem poll 117, HTTP small 58, HTTPS small 682 (new TLS session each), SD put/get
  1572/898 and FTP stor/retr 1784/1023 for 1 MB, HTTP/HTTPS 8 MB 5.9/11.3 s, SNMP v2c MIB-II
  walk 354, v3 53-58, image set 355, panel refresh 22.2 s.

### The one error: 15:00:10 MCP `sensor_read` timed out (30 s)

- Client side (`ops.csv`): `tools/list` finished at 14:59:40; the next request of the same
  batch (`sensor_read`, new socket, `Connection: close`) got nothing for 30 s; the following
  `display_status` and `sd_list` answered in 24-26 ms right after.
- Device side (serial): `mcp_http #225` (the `tools/list`) at 14:59:40, then **no log line
  for the `sensor_read` at all**; the next is `#226 display_status` at 15:00:10. The request
  never reached the HTTP server: the connection was not established. No error, no reset,
  heap normal (`sys_info` at 14:59:38: internal free 164 KB).
- **Cause (reproduced after the soak, `twreuse.py`)**: on `Connection: close` the device
  closes first, so its side of each 8080 connection stays in TIME_WAIT for 2 x `TCP_MSL` =
  120 s. If the host happens to pick the same source port again in that window, lwIP answers
  the new SYN with an ACK (not a SYN-ACK) and ignores the client's RST (RFC 1337), so the
  connect cannot complete until TIME_WAIT ends. Forcing the reuse of one port 0.2 s after a
  request: the connect timed out (Linux gave up after about 127 s of SYN retries). It is rare
  because Linux normally walks the port range; the same signature explains the earlier single
  30 s `/api/status` poll (quick run 2) and the empty MCP answer in `08_traps`.
- **Not fixed in the soak firmware.** Fix options, smallest first: lower `CONFIG_LWIP_TCP_MSL`
  (for example 5000 ms = 10 s TIME_WAIT, so a colliding connect succeeds on the client's next
  SYN retry), or let a SYN with a higher sequence number recycle a TIME_WAIT PCB (what BSD and
  Linux do), which needs a patched `tcp_in.c`. Clients that retry on a connect timeout, or keep
  connections alive, are not affected.

## 2026-12-22: TIME_WAIT fix (built, pending device verification)

Status: **committed and built, not flashed.** The device still runs e1a2cd0 with the demo set
(the user asked not to change it now).

- **Re-check on e1a2cd0** (read-only, `twreuse.py 192.168.1.222 45123 1 150`): `reuse of port
  45123 failed: TimeoutError(110, 'Connection timed out')`, the same as after the soak (Linux
  gives up after about 127 s of SYN retries).
- **lwIP in ESP-IDF 5.5.6** (`tcp_in.c`, `tcp_timewait_input()`): in TIME_WAIT an RST is
  ignored (RFC 1337), and a SYN outside the receive window gets an ACK; there is no RFC 6191
  recycling of a TIME_WAIT PCB on a SYN with a higher ISN and no option that enables it. Not
  patched: a fork of `tcp_in.c` for this is not worth the risk when a shorter TIME_WAIT solves
  it.
- **Change:** `CONFIG_LWIP_TCP_MSL=2000` in `sdkconfig.defaults` (was the default 60000).
  TIME_WAIT is 2 x MSL = 4 s (lwIP checks it in the 500 ms slow timer, so 4-4.5 s), so a
  colliding connect completes on the client's next SYN retry (Linux retries at 1, 3, 7 s:
  worst case about 7 s instead of a timeout). Why 2000 ms: on a LAN/Wi-Fi a segment lives
  milliseconds, so old duplicates are no concern; 4 s still absorbs the peer's first FIN
  retransmissions (about 0.2-1.6 s apart), which is what TIME_WAIT is for; going lower would
  gain at most one SYN retry. Side effects: TIME_WAIT PCBs (24 active PCBs) are freed 30 times
  sooner; a PCB stuck in LAST-ACK is dropped after 4 s instead of 120 s (FIN-WAIT-2 keeps its
  own 20 s `TCP_FIN_WAIT_TIMEOUT`). `TCP_MSL` is stack-wide, so the HTTP simulator on 80/443
  and FTP (which also close first) get the same fix.
- **Close path left as it is:** no server sets `SO_LINGER` (httpd 8080 and the simulator use
  `enable_so_linger = false`, FTP sets none), so closes are graceful (FIN, the stack finishes
  sending). A linger of 0 (RST on close) can truncate a response and is not used. Letting the
  client close first on `Connection: close` would need a wait for the client's FIN in the
  single httpd task, and `Connection: close` must still close from the server; with a 4 s
  TIME_WAIT it is not needed.
- **Build:** `sdkconfig.esp32s3epaper154g` deleted, `pio run -t clean`, full build: SUCCESS,
  0 warnings; the regenerated sdkconfig has `CONFIG_LWIP_TCP_MSL=2000` and
  `sdkconfig.h` `#define CONFIG_LWIP_TCP_MSL 2000`.
- **To verify on the device (later):**
  1. flash (`pio run -t upload`) and check the boot log;
  2. `python3 test/device/hardening/twreuse.py 192.168.1.222 45123 3 30`: every try must
     connect the reused port at once or within about 7 s (before: timeout);
  3. `stallprobe.py 192.168.1.222 200`: no stalled connect;
  4. `core_checks.py` and `conn_close.py`: all pass;
  5. 1000 short `Connection: close` requests at about 50/s: 0 errors, open sockets and internal
     heap flat (`/api/sys/memory`);
  6. one `soak.py run --host 192.168.1.222 --quick 10m`: 0 errors, teardown restores the
     demo state.

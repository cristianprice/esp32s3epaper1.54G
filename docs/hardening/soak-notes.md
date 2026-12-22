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

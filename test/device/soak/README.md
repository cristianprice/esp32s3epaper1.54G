# Soak / load test (phase 13)

`soak.py` loads every service of the device at once, at modest rates, for hours, and writes a
report: errors and busy answers per operation, latencies, heap and PSRAM over time, task stack
high-water marks, reboots, and a leak check. It only needs Python 3.8+ (standard library) and,
for the SNMP job, the net-snmp tools (`snmpbulkwalk`).

## Run it

On the build host (192.168.1.247), with the device on the network:

```sh
cd test/device/soak
python3 soak.py run --host 192.168.1.222 --quick 10m        # smoke run first: every job runs once
python3 soak.py run --host 192.168.1.222 --hours 24         # the soak (PLAN 19)
nohup python3 soak.py run --host 192.168.1.222 --hours 24 --out soak-24h > soak-24h.log 2>&1 &
```

- Ctrl-C (or `kill -TERM`) stops it cleanly: teardown runs and the report is written.
- `python3 soak.py report <dir>` rebuilds `report.md` and `chart.svg` from the CSV files, so a
  run that was killed hard still gets its report.
- `--disable audio,live` leaves jobs out (jobs: `mem rest mcp sd ftp http snmp image audio
  live`). `--set key=value` changes a rate, size or threshold; `python3 soak.py defaults`
  lists them. Sizes take `k`/`M` suffixes (`--set sd_size=4M`).
- Exit code 0 when every verdict passed, 1 otherwise.

## What runs (defaults)

| Job | Every | What |
|---|---|---|
| mem | 30 s | `GET /api/sys/memory` and `/api/status`: heaps, sockets, every task's stack minimum, uptime and reset reason |
| rest | 10 s | one read-only REST endpoint, round robin (status, sensors, history, SD, display, audio, FTP, HTTP sim, Wi-Fi, time, SNMP) |
| mcp | 20 s | `tools/list`, `sensor_read`, `display_status`, `sd_list` |
| sd | 5 min | upload 1 MB to `/soak/`, download and compare sha256, delete |
| ftp | 5 min | `STOR`, `RETR` with sha256, `DELE` of 1 MB in `/soak/` (one session) |
| http | 1 min | 6 KB file over HTTP 80 and HTTPS 443 (simulator), sha256 checked |
| http big | 30 min | 8 MB file, HTTP and HTTPS alternately, sha256 and MB/s |
| snmp | 5 min | `snmpbulkwalk` v2c of MIB-II, v3 authPriv (SHA/AES user `soak`) of IF-MIB and the private branch, and one ready dataset. Only when `GET /api/snmp` answers |
| image | 30 min | alternate two generated BMPs on the e-paper (each is a real ~21 s refresh), wait for the refresh |
| audio | 20 min | double beep, record 10 s, check the WAV, play it back, delete it |
| live | 60 min | live-listen WebSocket for 2 min: rate 15-16.5 k samples/s, no gap over 1 s, `live_dropped` delta |

`--quick 10m` shortens every interval so each job runs at least once (smaller files, 5 s
recording, 20 s live listen).

Answers that mean "busy, retry" (HTTP 503 and 409, MCP `-32000`, FTP `421`, live
`{"error":"busy"}`) are counted as **busy**, not as errors. The audio and live jobs share one
lock (the device lets only one of them run). At most 4 short requests run on port 8080 at once
(`--set max_8080=`), so with an SD transfer and the live WebSocket the harness uses at most 6 of
the 7 web-server connections, 1 FTP session (2 sockets) and 1 connection each on 80 and 443.

## What it leaves on the device

Setup creates `/soak/`, `/images/soak-a.bmp` and `soak-b.bmp`, `<active http profile>/www/soak/`
(`small.txt`, `big.bin`) and, with SNMP v3, the user `soak`. Teardown removes them and puts
back the image (or colour) that was on the screen at the start (a screen that showed the
placeholder is cleared to white). If the HTTP simulator has no active profile, the http job is
skipped (the harness does not change the profile). Without an SD card the SD, FTP, image,
HTTP and audio jobs are skipped.

## Output (`soak-YYYYmmdd-HHMMSS/`)

| File | Contents |
|---|---|
| `report.md` | Overall PASS/FAIL, verdicts, memory table and sparklines, leak fits, task stacks, operation table (count, ok, busy, error, skip, p50/p95/max ms), errors, events |
| `chart.svg` | Internal heap (free, minimum, largest block), PSRAM free and open sockets over time; reboots as dashed red lines |
| `memory.csv` | One row per poll: uptime, reset reason, internal / DMA / PSRAM free, minimum, largest block, blocks, sockets |
| `tasks.csv` | Per poll and task (`name/prio/stack location`, so the three `httpd` tasks stay apart): stack minimum |
| `ops.csv` | Every operation: time, service, op, result, ms, detail |
| `events.csv` | start, reboot (uptime went down; with the reset reason), unreachable/reachable, end |
| `config.json` | The effective settings and the device at start |

**Verdicts:** no reboot; error rate per service at most 1 %; internal heap minimum since
boot at least 90 KB (`internal_min_target`); no task (other than `ipcN`/`IDLEN`) under
512 B of free stack; no leak. The leak check fits a line to internal free, PSRAM free,
internal allocated blocks and open sockets per boot segment, after a 15 min warm-up, and
flags a slope worse than 2 KB/h (internal), 64 KB/h (PSRAM), 20 blocks/h or 0.5 sockets/h
when the drift over the run is also more than twice the noise. `min_free` only goes down, so
it is reported, not fitted.

## Checking the harness without a board

`mock_device.py` is a small stand-in for the device (REST, MCP, the live WebSocket, a
simulated site), with an injectable leak and reboot:

```sh
python3 mock_device.py --port 18080 --sim-port 18081 --leak-bph 300000 --reboot-at 100 &
python3 soak.py run --host 127.0.0.1 --port 18080 --quick 4m --disable ftp,snmp \
    --set warmup=20 --set leak_min_span=40 --set timeout=10
```

The report must show one reboot, `LEAK?` on the internal blocks, and every other job passing.
FTP, HTTPS and SNMP are not mocked: those three jobs have not run yet, so expect to fix
small script bugs on the first `--quick` run against the board.

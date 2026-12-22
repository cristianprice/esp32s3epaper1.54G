# Phase 13 core hardening: fixes (branch `fix/core-hardening`)

The fixes are for the non-SNMP, non-audio findings of `docs/hardening/audit.md` (branch
`prep/hardening`). The base is `main` at b4612ce. Each fix is one commit. Every step builds
with `pio run` and has zero warnings. Checked on the device after the merge into `main` (see "Device results" at the end).

| Commit | Finding | What changed |
|---|---|---|
| 58311b7 | H1 | JSON nesting pre-scan (max 16) before cJSON parses a REST or MCP body |
| 9831159 | H2 | FTP slot reservation flag instead of the `(session_t *)1` placeholder |
| 3be1a0e | M1 | Send loops give up on a peer that stops reading (HTTP 30 s, FTP 30 s) |
| 83110a1 | M4 | Inline MCP waits at most 2 s for the run mutex, then 503 / -32000 |
| 4ff3557 | M5 | Display jobs wait at most 30 s for the image task, then 503 + `Retry-After` |
| fe8f0ca | M5 | The gate is a binary semaphore; the boot decode is skipped when a served job replaced the image |
| 3f26bab | M6 | Whole-body deadline for REST and MCP bodies (slow-drip clients) |
| 10b53d7 | H4 / sec. 3 | Static `.bss` to PSRAM (`EXT_RAM_BSS_ATTR`, `CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY`) |
| eced78d | L1 | Wi-Fi scan buffers come from PSRAM first |

Host tests:
- `make -C test/host/json_depth test` (new; ASan/UBSan) passes.
- `make -C test/host/http_sim test` still passes (649 checks) with the `hs_core.c` change.

Device script: `python3 test/device/hardening/core_checks.py <ip> [--slow]` runs the H1, H2,
M4 and M5 checks, plus M6 with `--slow`. M1 is checked by hand (below).

## H1: unbounded JSON nesting (58311b7)

The fix:
- `components/http_server/json_depth.c` and `include/json_depth.h`: `json_too_deep(text, len,
  max)`, with `JSON_DEPTH_MAX` = 16.
  - It is length-bounded and ignores brackets inside strings (`\"` escapes are handled).
  - Excess closers cannot "bank" depth.
  - It has no IDF dependencies, so it is host-tested.
- `http_server.c:213` (`http_recv_json`) checks the body before `cJSON_ParseWithLength`.
  Answer: **400** `{"error":"JSON nested deeper than 16 levels"}`.
- `mcp_http.c:227` (`serve()`) checks after receiving and before taking the run mutex, both
  inline and in a worker. Answer: **HTTP 400**, JSON-RPC error **-32600**, id null.
- Why not `CJSON_NESTING_LIMIT`: it would apply to every cJSON user (IDF included) and to
  printing. The pre-scan also gives a clean 400.

**Verify:**
```sh
python3 -c 'print("["*500 + "]"*500)' | curl -s -w ' %{http_code}\n' --data-binary @- http://<ip>:8080/api/display/clear
#  -> {"error":"JSON nested deeper than 16 levels"} 400
python3 -c 'print("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"ping\",\"params\":" + "["*500 + "]"*500 + "}")' \
  | curl -s -w ' %{http_code}\n' -H 'Content-Type: application/json' --data-binary @- http://<ip>:8080/mcp
#  -> {"jsonrpc":"2.0","id":null,"error":{"code":-32600,...}} 400
curl -s http://<ip>:8080/api/status | jq .uptime_s   # keeps growing: no reboot
```
Before the fix, the same requests with a few hundred `[` should overflow the httpd stack and
reboot the device.

## H2: FTP status read a placeholder pointer (9831159)

The fix, in `ftp_server.c`:
- `s_reserved[]` (`:60`) marks a slot taken by a connecting client. `s_sess[i]` stays NULL
  until the session struct is ready (`:1110-1112`, released at `:1131` and `:1155`).
- `ftp_server_get_status()` (`:149`) and the other readers only ever see NULL or a real
  session.

**Verify:** `core_checks.py` check "H2". It connects and quits 3 FTP clients in a loop for
20 s while polling `GET /api/ftp` every 50 ms:
- every poll must answer 200;
- the device must not reboot;
- `421 Too many connections` from the FTP clients is expected and fine.

Manual version:
```sh
( while :; do curl -s ftp://<ip>/ >/dev/null; done ) & ( while :; do curl -s ftp://<ip>/ >/dev/null; done ) &
for i in $(seq 400); do curl -s -o /dev/null -w '%{http_code} ' http://<ip>:8080/api/ftp; sleep 0.05; done; kill %1 %2
```

## M1: send loops retried forever (3be1a0e)

The fix:
- **HTTP**, `http_server.c:358` (`http_send_raw`, used by SD downloads):
  - It gives up after `HTTP_SEND_STALL_TIMEOUTS` (3, in `http_server.h`; overridable with
    `-D`) consecutive `send_wait_timeout`s of `HTTP_SEND_WAIT_S` (10 s), so after 30 s with
    no progress.
  - The counter resets on progress.
  - It returns `ESP_FAIL`. `get_file_async` passes that on, and the worker closes the socket.
  - Log: `peer stopped reading (30 s without progress), dropping it`.
- **FTP**, `ftp_server.c:184` (`send_all`):
  - (Superseded 2026-12-22, see the M1 note under "Verified on the device".) Now: the data
    and control sockets have `SO_SNDTIMEO` = 5 s, and `send_all` gives up when fewer than
    `FTP_STALL_MIN_BYTES` (4 KB) went out in `FTP_STALL_WINDOW_S` (30 s), measured across
    partial sends.
  - RETR/LIST end with `426`.
  - A failed control reply `shutdown()`s the control socket (`:221`), so the session ends at its
    next read.

**Verify (manual):**
1. Start a large download with a client that stops reading, for example
   `python3 -c 'import socket,time; s=socket.create_connection(("<ip>",8080)); s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4096); s.send(b"GET /api/sd/file?path=/big.bin HTTP/1.1\r\nHost: x\r\n\r\n"); time.sleep(120)'`.
   (`/api/sd/file?path=...` is the SD download route; use any file of a few MB.)
2. Expect within about 30-40 s:
   - the serial log shows `peer stopped reading`;
   - `GET /api/sys/memory` or the SD tab shows the worker free again;
   - a third download no longer gets 503.
3. FTP: `RETR` of a big file from a client that never reads the data socket. Expect `426` on
   the control connection after about 30 s.

## M4: inline MCP waited 20 s inside httpd (83110a1)

The fix, in `mcp_http.c`:
- `execute()` takes a wait argument.
- The inline path (bodies of 32 KB or less, run in httpd) waits `INLINE_LOCK_WAIT_MS` = 2 s
  (`:51`, `:252`). The `mcp` task path keeps `CONFIG_MCP_LOCK_WAIT_MS`.
- The busy answer is now **503**, `Retry-After: 2`, JSON-RPC **-32000** "device busy, retry
  (previous request still running)" (`:257`). It was -32603.

**Verify:** `core_checks.py <ip> --image /images/<large>.png`, check "M4":
1. It sends a `display_set_image` dry run of a large image (decode > 3 s), padded to 40 KB
   so that it runs in the `mcp` task.
2. 0.3 s later it sends a small `ping`.
3. The ping must get **503 / -32000 after about 2 s**. Before the fix it waited for the big
   call, up to 20 s inside httpd.
4. If the dry run is faster than 3 s the check prints SKIP: use a bigger file.

## M5: display routes waited forever for the image task (4ff3557, fe8f0ca)

The fix:
- `display_svc.c:83-89`: a job gate admits one job from `submit()` to its completion. It is
  a binary semaphore, so there is no priority inheritance that would boost a long decode in
  `disp_img`.
  - Callers wait at most `JOB_GATE_WAIT_MS` = 30 s (`:1109`).
  - Otherwise they get `ESP_ERR_TIMEOUT` and `res->msg` = "display busy: waited 30 s for other
    image jobs, retry".
- Once queued, a job is always waited for to the end. The job and its `res`/`ops` live on the
  caller's stack, so a timeout on `done` itself would be a use-after-free.
- The boot decode also holds the gate (`:1047-1063`):
  - it keeps serving queued jobs while it waits for the gate;
  - it skips the decode if one of those jobs chose a new image.
- `display_api.c:57`: `ESP_ERR_TIMEOUT` → **503**, with `Retry-After: 5` (`:438`).
- MCP display tools return the message as a tool error.
- This covers `GET /api/display/preview`, `POST /api/display/clear`, `POST /api/display/draw`,
  `POST /api/display/image` (async) and the MCP display tools.

**Verify:**
- `core_checks.py` check "M5": 4 concurrent previews each answer 200, or 503 with
  `Retry-After`, within 75 s.
- To force a 503: start the decode of a large PNG (`POST /api/display/image` with a
  16 MP PNG, about 14 s). Fire 3 previews at the same time. A preview that would wait more
  than 30 s gets 503.

## M6: slow-drip request bodies (3f26bab)

The fix:
- `http_recv_body` (`http_server.c:177-189`) and MCP `recv_body` (`mcp_http.c:159-170`) take
  a whole-body deadline: 30 s + 1 s per 2 KB.
- Past the deadline the socket is `shutdown()`. Otherwise httpd would drain the rest of the
  body in its own task after the handler returns (`httpd_req_delete`).
- Large image uploads stay possible: 10 MB gets about 85 minutes.

**Verify:** `core_checks.py --slow`. It sends a 10-byte body one byte every 9 s:
- the connection must be answered or closed within about 45 s;
- `/api/status` must keep answering meanwhile;
- log: `body too slow`.

## Static RAM to PSRAM (10b53d7) and Wi-Fi scan buffers (eced78d)

`sdkconfig.defaults:64` sets `CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY=y`. The `nm` check
of the built ELF confirms that these symbols are now at `0x3c18xxxx` (PSRAM):

| Symbol | Size | Where | Why it is safe |
|---|---|---|---|
| `s_pending` | 3,136 B | `http_server.c:29` | Written before start, read once at start (httpd copies routes) |
| `S` | 2,296 B | `http_sim/hs_core.c:14` (`HS_EXT_BSS` from `hs_port.h:30-36`; empty on the host) | Task context only. Its C11 atomics are safe in PSRAM: `CONFIG_STDATOMIC_S32C1I_SPIRAM_WORKAROUND=y` (IDF default with SPIRAM) routes them through lock-based library calls for external addresses |
| `s_locks` | 2,080 B | `sd_service.c:51` | Task context, under `s_lock_mux` (the mux stays internal) |
| `s_tools` | 1,024 B | `mcp_registry.c:28` | Written at boot, read-only afterwards |

None of these is touched from an ISR, with the cache disabled, or by DMA.

**The option also moves IDF's own `.bss`** (IDF linker fragments, documented in the Kconfig
help): lwIP (`sockets`, `dns_table`, the ND6 caches), net80211/pp (`g_cnxMgr`, `s_wifi_nvs`,
`g_ic`, ...) and wpa_supplicant. IDF supports this layout.

Static DIRAM (`esp_idf_size` on the map):

| | `.bss` | `.data` | DIRAM used |
|---|---|---|---|
| b4612ce (base) | 34,216 | 25,584 | 139,783 |
| this branch | 9,976 | 25,664 | 115,623 |
| saved | **24,240** | -80 | **24,160** |

Our four symbols account for 8,536 B; IDF's lwIP/Wi-Fi/wpa `.bss` for the remaining ~15.7 KB.

L1 (`wifi_manager.c:480-481`): the scan buffers (about 4.4 KB per scan) now use
`heap_caps_calloc_prefer(SPIRAM, DEFAULT)` instead of `calloc` (which goes internal below
4 KB).

**Verify:**
1. Boot and read `GET /api/sys/memory`. Internal free and minimum should be about 24 KB higher
   than on b4612ce, and the largest block possibly too.
2. **Measure throughput**, because lwIP/Wi-Fi state is now in PSRAM: HTTP and FTP up- and
   download of a few MB, the same way as the README's throughput figures, and compare.
3. Run the soak for Wi-Fi stability.
4. If throughput drops a lot or Wi-Fi misbehaves, the fallback is to remove the sdkconfig line
   (and delete `sdkconfig.esp32s3epaper154g`). `EXT_RAM_BSS_ATTR` then turns into a no-op and
   everything returns to internal RAM. No code change is needed.
5. Scan from the Wi-Fi tab: the network list still appears.

## Audit items taken and left

Taken: H1, H2, H4 (the section 3 static-RAM part), M1, M4, M5, M6, L1.

Left:

| Item | Why |
|---|---|
| H3, M7-M13, L7-L13 | SNMP: another agent |
| M2 | Already fixed on main (b4612ce); verify with the soak (audit) |
| M3, the audio parts of L14 | Audio: the board agent is working there |
| L2 (`http_sim` per-file `malloc`) | Low; `http_sim` is shared with the HTTP-sim work |
| L3 (2 ms heap sampler) | Low; a one-line change in `display_svc.c:980`, left out to keep this branch focused |
| L4 (PASV peer check) | Low |
| L5 (`http_sim` SD listener restart inline) | Low, `http_sim` |
| L6 (PSRAM-only for big allocations) | Low; changes failure behaviour under PSRAM pressure |
| L14 (IPC stacks) | Soak data needed first |
| M6, the rest | The SD upload loop (`sd_api.c:411-421`) and the MCP `refuse()` drain loop (`mcp_http.c`) still count only consecutive timeouts. Both run in async workers or drain at most 4 MB. A per-rate limit there would need tuning against real upload speeds |
| `s_scan` in `device_api.c:226` (1,304 B `.data`) | Not in the audit. It holds a `portMUX` (must stay internal); the lock would need splitting out first |

## Merge notes

- All edits are local to:
  - `http_server` (`http_server.c/.h`, `CMakeLists.txt`, new `json_depth.c/.h`);
  - `mcp_server/mcp_http.c`, `mcp_server/mcp_registry.c`;
  - `ftp_server.c`;
  - `display_svc.c`, `device_api/display_api.c`;
  - `sd_service.c`, `wifi_manager.c`;
  - `http_sim/hs_core.c` and `hs_port.h`;
  - `sdkconfig.defaults` (one line plus a comment after `CONFIG_SPIRAM_ALLOW_STACK_EXTERNAL_MEMORY`).

  No audio files, README, `main.c` or web UI.
- `http_server` now PRIV_REQUIRES `esp_timer`.
- **sdkconfig changed: delete `sdkconfig.esp32s3epaper154g` and do a full clean build.**
- The busy JSON-RPC code changed from -32603 to -32000 (the same code as the existing budget
  and worker-busy refusals). Clients that matched -32603 for "busy" should match -32000.
- README: not touched (it is shared with main). After the device checks pass, add a line per
  fix to the Changes section, and the memory numbers.

## Device results (after the merge into main, 2026-12-22)

- `core_checks.py 192.168.1.222 --slow --image /images/big15mp.png`: all pass. H1 (17, 400 and
  5000 levels, REST and MCP), H2 (269 polls during FTP connect storms, 0 bad), M4 (ping got
  503 / -32000 after 2.11 s while a 14.4 s dry run of a 3900x3900 PNG ran), M5 (4 previews,
  all 200), M6 (slow-drip body dropped after 36 s), no reboot. A 4096x4096 PNG is refused
  (over 16 MP), so the M4 image must stay below that.
- M1 by hand (`test/device/hardening/m1_stall.py`, 20 MB file `/m1big.bin` on the card): two stalled HTTP readers make a third
  download get 503; 42 s after the start a third download gets 200 again, and both stalled
  sockets were closed by the device. FTP `RETR` with an unread data socket: `426` after
  **61 s**, not 30 s: the first `send()` makes partial progress before its 30 s
  `SO_SNDTIMEO` expires, which resets the stall counter, and the next one times out with no
  progress. **Fixed 2026-12-22:** progress is now counted per 30 s window (under 4 KB sent in
  30 s ends the transfer; `SO_SNDTIMEO` 5 s so the check runs often). `426` after **30.3 s**
  for a client whose small receive buffer is set before connecting, and 40.7 s, then 31 s in
  a second run, for `m1_stall.py`, which sets `SO_RCVBUF` after connecting (inferred, not measured: the
  window already advertised lets the host keep accepting data for about 10 s, which counts as
  progress; the abort comes at most about 35 s after the last 4 KB). Was 60.7 s. The window
  restarts at each `send_all` call (one 32 KB chunk), so a peer that dribbles can get up to
  about two windows.
- Memory, idle after boot: internal free 174.7 KB (150.7 KB before), minimum since boot
  127.4 KB (103.5 KB), largest block 96.3 KB (73.7 KB).
- Throughput, 50 MB with sha256 check, before (f986343) / after: HTTP PUT 1359 / 1363 KB/s,
  GET 1407 / 1391 KB/s, FTP STOR 1389 / 1299 KB/s, RETR 1354 / 1394 KB/s. Within the link's
  spread, so `CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY` stays.
- 15-minute mixed load (HTTP downloads, FTP STOR+RETR, REST and MCP polling at once): no
  errors, no Wi-Fi disconnects in the serial log; internal minimum since boot 121.2 KB, largest block at least 79.9 KB, slowest status poll 6.2 s.

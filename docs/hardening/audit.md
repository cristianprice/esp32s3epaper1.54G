# Phase 13 audit: PSRAM first and robustness (static, read-only)

**What was read:**
- `main` at **db72f07** (everything under `components/` and `src/`);
- `components/snmp_agent`, `components/snmp_sim`, `device_api/snmp_api.c`,
  `device_api/sim_snmp_api.c`, `mcp_tools/mcp_snmp.c`, `sd_service/sd_hooks.c` and `src/main.c`
  from **int/snmp at 4510ead**.

Paths are relative to `components/` unless they start with `src/`; the ref is db72f07 unless a
line says *int/snmp*. No component code was changed. `origin/main` has since moved to b4612ce
(live-listen sends made non-blocking), which addresses finding M2 (see that entry).

**Method:**
- grep for allocations, task creations and NVS/flash calls; read each task's call graph by
  hand;
- the largest internal `.bss`/`.data` symbols from `nm -S --size-sort` on the db72f07 ELF
  (`.pio/build/esp32s3epaper154g/firmware.elf`; int/snmp has no ELF yet);
- the live task and heap numbers from one read-only `GET /api/sys/memory` of the device
  (db72f07, uptime 301 s, audio idle, another agent testing audio).

Severity:
- **High**: can crash, reboot or hang the device, or blocks the 8080 server for a long time,
  from ordinary use or one unauthenticated request.
- **Medium**: degrades service under load or misuse, or wastes flash or RAM without bound.
- **Low**: tidy-up or small RAM win.

"Confirmed" means the full path was read; "likely" means it follows from the code but has not
been triggered on the device.

## 1. PSRAM-stack tasks and flash/NVS (the "real bug" class)

In ESP-IDF 5.5 every SPI flash operation on the main chip, **reads included** (`nvs_open`,
`nvs_get_*` reaching flash, `esp_partition_read`), goes through `spi1_start()` →
`spi_flash_disable_interrupts_caches_and_other_cpu()`. That function asserts that the current
stack is in internal DRAM (`framework-espidf/components/spi_flash/cache_utils.c:57,141`,
`esp_task_stack_is_sane_cache_disabled()`). So any `nvs_*` call from a task with a PSRAM stack
aborts the firmware. Not only writes are dangerous: a PSRAM-stack task must not read NVS either.

**Result: no path from a PSRAM-stack task to NVS or flash was found** in db72f07 or in the
int/snmp code. These are the PSRAM-stack tasks and everything they call back into:

| PSRAM-stack task | Created at | What it reaches | Flash/NVS |
|---|---|---|---|
| `http_io0/1` (async HTTP workers) | `http_server/http_server.c:296` | SD up/downloads (`sd_api.c:237,336`), raw image upload (`display_api.c:457`), big MCP bodies (received only; executed in the internal `mcp` task, `mcp_server/mcp_http.c:216-225,338`), *int/snmp*: `POST /api/snmp/trap` (`device_api/snmp_api.c:399`), SD write hooks | none (`wifi_manager_perf_hold` → `esp_wifi_set_ps`, RAM storage) |
| `ftp`, `ftp_s0/1` | `ftp_server/ftp_server.c:1217,1222` | SD I/O; *int/snmp*: the `/snmp` write hook (`snmp_api.c:170` → `snmp_sim_file_begin/end_write`, `snmp_sim.c:699-740`) | none (settings are loaded in app_main, `ftp_server.c:71`, saved from httpd/mcp, `:97`) |
| `disp_img` | `display_svc/display_svc.c:1174` | decode, dither, PNG, SD writes | none (NVS is written by the internal `display` task, `display_svc.c:406-483`) |
| `audio_io` | `audio_svc/audio_svc.c:1771` | SD, MP3 decode | none (NVS from the internal `audio` task, `audio_svc.c:259,287,302`) |
| `audio_ws` | `device_api/audio_api.c:753` | live frames | none |
| `hs_wk0..2` and the HTTP/HTTPS listeners (`task_caps` SPIRAM) | `http_sim/hs_server_idf.c:277,605` | request handling, TLS handshakes | none (`hs_kv_*` only from `hs_init`/`hs_tls`, both internal, and from httpd/mcp) |
| `sd_probe` | `sd_service/sd_service.c:740` | SD event listeners: `main.c:49` (queues an alert), `audio_svc.c:1726` (queues `CMD_REPAIR`), `hs_server_idf.c:569` (inline restart, see L5), *int/snmp*: `snmp_api.c:162` (RAM flag), `snmp_agent/port_idf.c:481` (`sa_poll_sd_event`, RAM) | none |
| `sys_info` | `sys_info/sys_info.c:146` | low-battery callback `main.c:57` → `audio_svc_alert` (calloc + `xQueueSend(..., 0)`) | none |
| *int/snmp* `snmp_agent` | `snmp_agent/sa_lwip.c:661` | request handling, lwIP USM callbacks (`snmpv3_set_engine_boots` is RAM only), dataset lookups (SD), `sa_poll_once` getters | none (`snmpEngineBoots`, config, users and aliases are written by `snmp_agent_init` in app_main, `src/main.c:220` on int/snmp, and from httpd/mcp) |
| *int/snmp* `snmp_sim` worker | `snmp_sim/port_idf.c:44` (from `snmp_sim.c:625`) | indexing, SD | none |
| *int/snmp* `snmp_sim_init` | `device_api/snmp_api.c:235` | scan of `/snmp`, sidecars, `sd_service_on_event` | none |

**Keep it that way.** Every new callback that runs from `sd_probe`, `sys_info`, the HTTP
workers or the FTP sessions must only queue work or touch RAM and the card.

A cheap guard (suggested, not added):
- add `assert(!esp_ptr_external_ram(esp_cpu_get_sp()))` at the top of the small NVS wrappers
  (`sa_kv_get/set/erase` in `snmp_agent/port_idf.c:97-127`, `hs_kv_get/set` in
  `http_sim/port_idf.c:199-215`, `nvs_save_settings` in `audio_svc.c:287`, `save_config` in
  `ftp_server.c:94`, the display and sensors savers);
- a wrong caller then fails with a clear message on the first call, instead of an assert deep
  inside `cache_utils.c`.

## 2. Findings by severity

### High

| # | Where | Problem | Suggested fix |
|---|---|---|---|
| H1 | `http_server/http_server.c:197`, `mcp_server/mcp_rpc.c:217` | **Unbounded JSON nesting on unauthenticated bodies.** Every REST POST (up to 64 KB) and every MCP body up to 32 KB is parsed with `cJSON_ParseWithLength` in the 8080 httpd task (7 KB stack, about 3-4 KB used). cJSON recurses once per level, up to `CJSON_NESTING_LIMIT` = 1000, and `cJSON_Delete` recurses too. A few hundred `[` characters should overflow the stack and reboot the device. The `mcp` task (6 KB) has the same problem. *Likely; test with `python3 -c 'print("["*400)' \| curl --data-binary @- :8080/mcp`.* `http_sim` already guards against this (`http_sim/hs_routes.c:207-236`, `json_depth`, max 8) | Run the same depth pre-scan (max about 16) in `http_recv_json` and `mcp_rpc_handle` before parsing; or build cJSON with `CJSON_NESTING_LIMIT=16` (`idf_build_set_property(COMPILE_DEFINITIONS "CJSON_NESTING_LIMIT=16" APPEND)` in the root `CMakeLists.txt`) |
| H2 | `ftp_server/ftp_server.c:1097` and `:153-163` | **Crash in `ftp_server_get_status()`.** A connecting session reserves its slot with the placeholder `(session_t *)1` until `:1139` (calloc, `getsockname`, `setsockopt`). `ftp_server_get_status()` only skips NULL, so it reads `s->peer` at address 1 (LoadProhibited). It triggers when the web app (SD tab polls `/api/ftp`), MCP `ftp_status` or the soak's REST poll asks for the status while a client connects. *Confirmed by reading* | Skip `s == NULL \|\| s == (session_t *)1` in `get_status` and every other reader of `s_sess[]`, or keep a separate `reserved[]` flag |
| H3 | *int/snmp* `snmp_agent/sa_trap.c:936-953`; callers `mcp_tools/mcp_snmp.c:107`, `device_api/snmp_api.c:396-401` | **The trap lock is held across informs, and the send can run in the httpd task.** `sa_trap_lock()` covers the whole receiver loop: DNS, v3 discovery and `wait_reply` for every receiver. The limits allow 50 receivers × 6 tries × 10 s (about 50 min). MCP `snmp_send_trap` runs inline in httpd (bodies under 32 KB). REST falls back to running inline when both HTTP workers are busy (exactly the soak's situation: an SD transfer plus a display upload). The web app and MCP then freeze, and a second sender blocks forever on the lock. *Confirmed by reading* | Cap the total wait per call (for example 30 s, or refuse when receivers × (retries + 1) × timeout exceeds it). Return 503 instead of running inline when the workers are busy. Run MCP `snmp_send_trap` in a worker as well (the trap path never touches NVS, so a PSRAM stack is fine). Take the trap lock with a timeout and answer busy |
| H4 | measured, `GET /api/sys/memory` on db72f07 | **Internal RAM is already under the targets before SNMP is merged.** The device at 301 s uptime, audio idle: internal free 121,875 B, **minimum 89,828 B**, **largest block 49,152 B**. The targets are at least 100 KB idle and at least 90 KB under load (PROGRESS.md). int/snmp adds about 4 KB of static DIRAM plus mutexes, PCBs, a `FILE` buffer per open dataset and mbedTLS contexts (section 3). Under load the largest block was 61 KB before audio; a TLS handshake or an `esp_new_jpeg` internal request that needs a larger contiguous block will fail | Before or with the SNMP merge, take the section 3 wins: about 8 KB of `.bss` to `EXT_RAM_BSS_ATTR`, `s_pending` freed after start, and the Wi-Fi scan buffers to PSRAM. Then run the soak and compare `int_min` and `int_largest` |

### Medium

| # | Where | Problem | Suggested fix |
|---|---|---|---|
| M1 | `http_server/http_server.c:339-343` (`http_send_raw`), `ftp_server/ftp_server.c:179-183` (`send_all`) | **Send loops retry forever on timeout.** On `HTTPD_SOCK_ERR_TIMEOUT` / `EAGAIN` they loop again. A peer that stays connected but stops reading (zero window) holds an HTTP worker or an FTP session forever: the third SD transfer, MCP bodies and display uploads then get 503 until reboot. `hs_server_idf.c:166` (`sink_send`) already gives up | Give up after about 3 consecutive timeouts, or after a wall-clock deadline (for example 60 s without progress), and return failure |
| M2 | `device_api/audio_api.c:619-633,645` (db72f07) | **A stalled live-listen client blocks the whole 8080 server.** Frames are sent with `httpd_ws_send_frame_async` from `httpd_queue_work`, so they run in the httpd task, with `send_wait_timeout` 10 s (`http_server.c:377`); the close frame can add 10 s more. **b4612ce on main changes this** ("non-blocking live sends drop a stalled listener") | Verify b4612ce with the soak's live job plus a client that stops reading (for example `nc` that never reads), while polling `/api/status` |
| M3 | `audio_svc/audio_svc.c:34` (`CTRL_STACK` 4608, internal) | **Tight stack.** The `audio` task has **1,196 B** free before any recording, playback or MCP audio call has run on the device. It writes NVS and talks I2C, and its worst paths (repair, MP3 start, alerts) are not exercised yet | Check `audio` in the soak's `tasks.csv` after the audio jobs. Raise to 5632 if it falls under about 768 B. It must stay internal (NVS) |
| M4 | `mcp_server/mcp_http.c:289-290`, `:171` | **Inline MCP calls wait for the run mutex in the httpd task.** A small MCP request that arrives while a large one runs in the `mcp` task waits up to `CONFIG_MCP_LOCK_WAIT_MS` (20 s) inside httpd, and the whole web app waits with it | On the inline path take the mutex with timeout 0. If it is busy, answer 503 + `Retry-After` (the client retries) or hand the request to the `mcp` task |
| M5 | `device_api/display_api.c:590-592` → `display_svc/display_svc.c:1096-1097` | **Display routes wait on the image task in httpd.** `get_preview`, `post_clear` and `post_draw` call `submit()` with `portMAX_DELAY`, queued behind a multi-second decode in `disp_img` (up to about 14 s for a 16 MP PNG) | Register them with `http_run_async` like `post_image`, or use a bounded wait and answer 503 |
| M6 | `http_server/http_server.c:169-180`, `mcp_server/mcp_http.c:152-162`, `device_api/sd_api.c:411-421` | **Slow-drip bodies.** Body reads only count consecutive timeouts, so a client sending 1 B every 9 s is never cut off. For synchronous routes that holds httpd | Add an overall deadline or minimum rate, as `http_sim` does (`hs_server_idf.c:188`, `HS_REQ_BODY_TIME_MS`) |
| M7 | *int/snmp* `snmp_sim/snmp_sim.c:711-717` via `sd_service/sd_hooks.c`, `device_api/snmp_api.c:170` | **The `/snmp` write hook can wait 60 s in the caller's task.** `snmp_sim_file_begin_write()` polls up to 6000 × 10 ms for a running index build. The hook runs in the writer's task: FTP sessions and HTTP workers, but also httpd for synchronous REST deletes and moves, and MCP `sd_write`/`sd_delete`/`sd_move` (inline). A re-index of a big dataset then blocks the web app | Do not wait in the hook: mark the dataset `hold` and let the build notice it (it already re-checks `hold`), or wait at most about 1 s and let the 5 s watcher catch up |
| M8 | *int/snmp* `snmp_agent/sa_json.c:164-170`, `snmp_agent/sa_config.c:210,336,369,401` | **Flash wear from alias arrays.** `interfaces[]` and `entities[]` have no length cap. Each element rewrites the whole ~1.3 KB alias blob and commits, and `save_cfg` also rewrites the config when nothing changed. One 64 KB REST body means thousands of NVS writes | Reject arrays longer than the number of interfaces (2) or entities (18). Apply all aliases in RAM, then save once. Skip the write when the blob is unchanged |
| M9 | *int/snmp* `device_api/sim_snmp_api.c:14-15,184` | **Walk responses have no byte limit.** Up to 1000 rows of up to 3 KB of text (plus 16 KB `raw` each) means megabytes of cJSON, doubled when printed. The PSRAM allocators fall back to internal RAM when PSRAM runs short (`http_server.c:31`, `mcp_server/mcp_mem.c:21`) | Stop at a byte budget (for example 256 KB) with `more: true`; with `raw`, at most 200 rows |
| M10 | *int/snmp* `snmp_agent/port_idf.c:135-142`, `snmp_agent/sa_usm.c:31-60,86-89`, `sa_config.c:576,620` | **A key-derivation OOM gives a wrong key, which is cached and saved.** `sa_hash_begin` returns NULL on calloc failure, and the result of `mbedtls_md_setup` is ignored. `sa_usm_localize` then computes a zero or garbage key, caches it and `make_user` writes it to NVS: the user fails authentication until re-created | Return a status from the hash helpers, check `mbedtls_md_setup`, don't cache or save on failure, and answer `ESP_ERR_NO_MEM` |
| M11 | *int/snmp* `snmp_sim/snmp_sim.c:1135-1210,1232-1239` ← `device_api/sim_snmp_api.c:486` | **Dataset save runs in httpd.** It rewrites the file, syncs and re-indexes, and may wait up to 120 s in `snmp_sim_reindex(wait)` | Register `/save` (and `/reindex`) with `http_run_async`: SD only, so a PSRAM worker is fine |
| M12 | *int/snmp* `snmp_agent/sa_trap.c:853-876` | **`build_trap` holds `sa_req_lock` across dataset lookups.** Each lookup can wait up to 2 s for an index (`snmp_sim.c:806-808`); with 30 dataset varbinds the SNMP agent task stalls for about 60 s (`sa_lwip.c:542`) | Prepare the datasets before taking `sa_req_lock`, or use a no-wait lookup on the trap path |
| M13 | *int/snmp* `snmp_sim/snmp_sim.c:586`, `snmp_sim/sim_overlay.c:15,48` | **No global overlay budget** (suspected). 10,000 edits × 32 datasets × up to about 1 KB, all in PSRAM. SNMP SETs on writable datasets can grow values to 1024 B. When PSRAM runs out, `sa_malloc_big` (`snmp_agent/port_idf.c:81,87`) and the cJSON hooks fall back to internal RAM | Add a global overlay byte budget (for example 512 KB) checked in `sim_ov_set`. Make per-request big buffers PSRAM-only (fail instead of falling back) |

### Low

| # | Where | Problem | Suggested fix |
|---|---|---|---|
| L1 | `wifi_manager/wifi_manager.c:478-479` | Scan buffers (32 × `wifi_ap_record_t`, about 3 KB, plus about 1.4 KB) use plain `calloc`, which goes internal (< 4 KB) on every scan, right when Wi-Fi itself needs internal RAM | `heap_caps_calloc(..., MALLOC_CAP_SPIRAM)` |
| L2 | `http_sim/port_idf.c:112` | `malloc(sizeof(hs_file_t))` per served file: internal, plus heap overhead | `hs_malloc` (PSRAM) |
| L3 | `display_svc/display_svc.c:980` | The heap sampler fires every 2 ms during image jobs (`esp_timer_start_periodic(..., 2000)` µs) and takes the heap locks twice each time | 20-50 ms is enough for a minimum |
| L4 | `ftp_server/ftp_server.c:376` | PASV data connections are accepted from any host, not only the control client | `getpeername` and compare with the control peer; close mismatches |
| L5 | `http_sim/hs_server_idf.c:569-578`, `:314` | The SD listener restarts the listeners inline in `sd_probe` (`portMAX_DELAY` lock, `stop_listener` waits up to 10 s, `httpd_stop`/`httpd_start`). No flash access, but the card probe stalls meanwhile | Post an event to the http_sim init/worker path, or use an `esp_timer` |
| L6 | `http_server/http_server.c:31`, `mcp_server/mcp_mem.c:21` | `heap_caps_malloc_prefer(..., SPIRAM, DEFAULT)` falls back to internal RAM. Under PSRAM pressure big bodies and cJSON trees then eat the scarce heap | Allocations over about 512 B: PSRAM only, and fail cleanly |
| L7 | *int/snmp* `snmp_agent/sa_json.c:57,105,183`, `sa_config.c:196,241,259`, `snmp_sim/snmp_sim.c:1336` | Big stack locals on the httpd (7 KB) or app_main (4 KB) stacks: config copies of about 934 B, `cfg_blob_t` about 936 B, user arrays about 640 B, about 2 KB in `write_file_atomic`. The chain `post_snmp` → `save_cfg` → `nvs_set_blob` is about 2.4 KB plus NVS | Allocate them with `heap_caps_malloc(MALLOC_CAP_SPIRAM)` |
| L8 | *int/snmp* `snmp_agent/sa_mib_if.c:146,205`, `sa_mib_entity.c:244,350`, `sa_mib_private.c:67`, `sa_lwip.c:77-78` | About 1.9 KB of DRAM: 5 non-const MIB module structs (about 268 B each), `s_dev_oid` and `s_priv_base` | Make the 4 fixed modules `const` (flash); put the others in `EXT_RAM_BSS_ATTR` or a PSRAM block |
| L9 | *int/snmp* `device_api/sim_snmp_api.c:93,121,250,267`, `snmp_agent/sa_json.c:60,441` | Unchecked cJSON parents: if the parent allocation fails, its children (up to 1000 rows) leak | Check the parent first; delete the children on failure |
| L10 | *int/snmp* `snmp_sim/sim_index.c:405` | `ix->id = ++g_index_id` without a lock or an atomic. Two concurrent builds could get the same id and share block-cache entries (`sim_cache.c` keys on `file_id`). Suspected | `atomic_fetch_add`, or take `G->g` |
| L11 | *int/snmp* `snmp_agent/sa_trap.c:509-511`, `sa_lwip.c:602` | A receive error other than a timeout loops with no delay: a busy spin until the deadline (trap), or forever (agent) | Break on errors other than `EAGAIN`/timeout, or `vTaskDelay(1)` |
| L12 | *int/snmp* `device_api/snmp_api.c:74`, `snmp_agent/CMakeLists.txt` | GETBULK × `DS_SKIP_MAX` 256 can cost thousands of SD lookups per packet under `sa_req_lock` | Define `SNMP_LWIP_GETBULK_MAX_REPETITIONS` (for example 50); `DS_SKIP_MAX` 16 |
| L13 | *int/snmp* `snmp_agent/sa_config.c:333-337,367-370,394-402,604-625,654-683` | NVS writes (tens to hundreds of ms) happen while `sa_lock` is held, and the agent task blocks on it for every request | Copy the blob under the lock; write after unlocking |
| L14 | system tasks (live numbers) | `ipc1` has 500 B free, `ipc0` 620 B, `sys_evt` 1,368 B, `sys_info` 1,388 B, `ftp` listener 1,484 B, `tiT` (lwIP) 1,456 B. The IPC tasks run `esp_ipc` calls (cache, flash ops); 500 B is close | Watch them in the soak. If `ipc1` drops further, set `CONFIG_ESP_IPC_TASK_STACK_SIZE=1536` (internal, about 0.5 KB per core) |

## 3. Internal RAM that could move to PSRAM

Nothing in the tree uses `EXT_RAM_BSS_ATTR` yet. The largest internal `.bss` symbols of our
code (from `nm` on the db72f07 ELF; the rest is IDF, Wi-Fi and lwIP):

| Symbol | Size | Where | Safe in PSRAM? |
|---|---|---|---|
| `s_pending` | 2,688 B | `http_server/http_server.c:21` | Yes. It is written only before start (`:83-84`) and read once (`:392-395`); `httpd_register_uri_handler` copies it. **Better:** allocate it in PSRAM at the first registration and free it after start (saves the whole 2.7 KB) |
| `S` (http_sim state) | 2,296 B | `http_sim/hs_core.c:11-34` | Mostly. The C11 atomics at `:32-33` (`requests`, `classes[5]`, `tls_ok`, `tls_err`) are updated by the workers. Keep atomics on internal RAM (ESP-IDF avoids `S32C1I` on external RAM; verify for the S3). Move them to a small internal struct, then `EXT_RAM_BSS_ATTR` the rest |
| `s_locks` | 2,080 B | `sd_service/sd_service.c:50` | Yes. Task context only, under `s_lock_mux`; no ISR or IRAM code |
| `s_tools` | 1,024 B | `mcp_server/mcp_registry.c:27` | Yes. Written at boot, read-only afterwards |
| *int/snmp* MIB modules and OIDs | about 1,900 B | see L8 | `const` or `EXT_RAM_BSS_ATTR` |

To use `EXT_RAM_BSS_ATTR`, add `CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY=y` to
`sdkconfig.defaults` (a full clean build). Total: about 8 KB from our `.bss`, plus about 1.9 KB
from SNMP.

Other candidates:
- the Wi-Fi scan buffers (L1, about 4.4 KB transient);
- plain `malloc` under 4 KB on request paths (L2);
- `CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL` is 4096. Lowering it to 1024 would move every plain
  `malloc` of 1-4 KB to PSRAM. Measure first: lwIP and Wi-Fi allocate in that range too, but
  `SPIRAM_TRY_ALLOCATE_WIFI_LWIP` already covers them.

## 4. Task stacks (live, db72f07, audio idle, 301 s uptime)

Lowest free stack (bytes), the tightest first:

| Task | Free | Stack in | Note |
|---|---|---|---|
| ipc1 / ipc0 | 500 / 620 | internal | IDF, see L14 |
| IDLE0 / IDLE1 | 772 / 780 | internal | IDF default, fine |
| **audio** | **1,196** | internal | M3: not exercised yet |
| sys_evt | 1,368 | internal | raised to 3 KB earlier; watch |
| sys_info | 1,388 | PSRAM | fine for its loop |
| Tmr Svc | 1,396 | internal | |
| tiT | 1,456 | internal | lwIP; SNMP (`MIB2_STATS`) runs in it |
| ftp (listener) | 1,484 | PSRAM | |
| sd_probe | 1,748 | PSRAM | runs SD listeners (L5) |
| display | 1,912 | internal | |
| wifi_mgr / mdns | 1,968 / 1,980 | internal | |
| sensors | 2,156 | internal | |
| audio_io / audio_ws | 2,260 / 2,336 | PSRAM | not exercised yet |
| esp_timer | 2,396 | internal | |
| httpd (8080) | 3,900 | internal | H1 targets this one |
| hs/ftp/http_io workers, disp_img | 3,000-12,984 | PSRAM | comfortable |

Not on the device yet (int/snmp): `snmp_agent` (8-10 KB PSRAM), the `snmp_sim` worker (6 KB
PSRAM), `snmp_sim_init` (6 KB PSRAM, short-lived). Check them in the soak's `tasks.csv`.

## 5. Checked and fine

- WAV chunk walk (`audio_svc/au_wav.c:73-109`): sizes capped, 64-bit position.
- JPEG markers, BMP header and PNG dimensions are bounded before allocation
  (`image_codec/image_codec.c:449-494,691,816-821`).
- FTP command line bounded (`ftp_server.c:250-254`).
- `Content-Length` is checked before allocating in REST (`http_server.c:158`) and MCP
  (`mcp_http.c:276-288`).
- `http_sim` drains request bodies with size and time limits (`hs_server_idf.c:184-197`).
- *int/snmp*: the agent's own decoders (`sa_ber.c`, `sa_lwip.c` `peek()`, `sa_trap.c`
  `parse_reply`) check lengths against the buffer end, take at most 3 length bytes, and cap
  OIDs at 64 sub-ids with an overflow check. The `.snmprec`/`.walk` parsers bound records
  (16 KB), hex decoding, OIDs (128 sub-ids) and keys (`sim_index.c:310`).
- No `p = realloc(p, ...)` misuse (`ftp_server.c:438`, `sim_index.c:54,101,105`,
  `sim_overlay.c:43`). Error paths close their files (`sim_index_build`, `write_file_atomic`,
  `snmp_sim_save`).
- No 32-bit millisecond tick arithmetic: `esp_timer` int64 throughout.
- Not reviewed: lwIP's own SNMP message and USM parsing (`snmp_msg.c`, `snmpv3.c`, built from
  IDF), which handle the inbound BER, GETBULK and varbind counts.

## 6. What the soak should confirm

`test/device/soak/soak.py` records the evidence for H4, M2, M3 and L14:
- `memory.csv`: `int_min`, `int_largest`;
- `tasks.csv`: `audio`, `ipc1`, `snmp_agent`;
- the live job's `max gap`.

H1 and H2 need a targeted request; the soak does not send malformed input. Suggested one-off
checks after the fixes:
- `printf '[%.0s' {1..400} | curl --data-binary @- http://<ip>:8080/mcp`: the device must
  answer 400, not reboot;
- a loop of `curl ftp://<ip>/` connects while polling `GET /api/ftp` every 50 ms.

# Handoff: `int/snmp` (phase 10 SNMP agent + phase 11 SNMP simulation)

Branch `int/snmp`, cut from `main` at `d1609ea`. It contains:
- `--no-ff` merges of `feat/snmp-agent-core` (`131eab2`) and `feat/snmp-sim-core` (`1b23acc`);
- the wiring, as specified in both components' `INTEGRATION.md`.

It was built only, never flashed.

**Main is already merged in.** `origin/main` at `db72f07` (phases 0-9, http_sim, audio) was
merged into this branch (`505fa87`, conflicts resolved as listed in section 2a). While main stays
at `db72f07`, merging `int/snmp` into main is a **fast-forward** (`git merge --ff-only int/snmp`,
or `--no-ff` for a merge commit without conflicts). After the merge:
1. `rm -f sdkconfig.esp32s3epaper154g` and do a **full clean build** (`rm -rf .pio`): `MIB2_STATS`
   changes `struct netif`.
2. Flash, then run section 5 in order: **`07_sd_row.sh` before the dataset tests**, and
   **`06_ifindex_wifi.sh` part A only** (no `AP=1`).
3. Look at the SNMP and Simulation tabs at about 1280 px and 400 px: the SNMP card layout changed
   in the merge (main's `main[data-tab=snmp]` columns instead of the branch's `.masonry`) and has
   not been looked at since.

## 0. Hardening (audit `docs/hardening/audit.md`, commits after `bee09d0`)

Built only (`pio run`, 0 warnings), host tests green; **not flashed**. One commit per item:

| Item | Commit | What changed | Visible to clients |
|---|---|---|---|
| M10 | `ff65f8e` | v3 key derivation checks every hash step (`mbedtls_md_setup`/`starts`/`update`/`finish`, `mbedtls_md_hmac`); on failure nothing is cached or saved | add/update user answers `507` (`ESP_ERR_NO_MEM`, "out of memory while deriving the keys; nothing was changed"); a trap receiver reports "key derivation failed" |
| M8 | `18ac9ff` | `interfaces[]` at most 2 and `entities[]` at most 18 entries; a request is applied in RAM, then each NVS blob (`cfg`, `alias`) is written once and only if it changed | `400` for longer arrays |
| M7 | `09df21d` | the `/snmp` write hook never waits: a running index build stops within a few hundred records, drops what it read and is requeued; a save never renames over a file being uploaded (answers busy, keeps the edits) | none (uploads no longer stall httpd/FTP for up to 60 s) |
| H3 | `b04f0e6` | traps and informs run as **jobs** in a new `snmp_trap` task; REST/MCP wait at most 5 s; no lock across inform waits; 60 s wall-clock cap per call; at most 4 jobs queued or running; `trap_sent` beep from the job's completion hook | **new trap job API, see below** |
| M12 | `636e7aa` | trap varbind reads no longer hold `sa_req_lock` across dataset lookups | none |
| L11 | `269abf6` (agent task), in `b04f0e6` (trap waits) | no busy loop after a socket receive error | none |
| M9 | `e224467` | `GET /api/sim/snmp/<name>/walk` and MCP `snmp_sim_walk` stop at about 256 KB of JSON per page (`more: true`, continue from `next`); at most 200 rows with `raw` | pages can be shorter than `max` |
| M11 | `50aead9` | `POST /api/sim/snmp/<name>/save` runs in an HTTP async worker | `503` when both workers are busy (was: ran in httpd) |
| L10 | `1cd8779` | index ids taken atomically | none |

**Done later on branch `fix/snmp-leftovers`** (host tests and `pio run` only; see section 0b):
L7, L8, L9, L12, L13, M13, MCP `snmp_sim_save` in the simulator's worker, and the trap path's
internal-RAM allocations (fragmentation lead).
**Left:** H4 (internal RAM, board-wide: not SNMP code); the second half of M13 (`sa_malloc_big`
and the cJSON hooks still fall back to internal RAM when PSRAM is exhausted).

### 0b. Branch `fix/snmp-leftovers` (after `e8a1b4f`): what the board must verify

| Commit | What | Board check |
|---|---|---|
| `59eb43e` | Fragmentation lead. The `snmp_trap` worker (TCB, 9 signals, trap mutex, one UDP socket, PSRAM message buffers) is created at boot from `api_snmp_start()`; the worker drains the socket before and after each job; `sa_hash_begin` contexts in PSRAM; `snmp_sim` dataset files (block cache, index builder) and saves use 4 KB PSRAM stdio buffers (newlib's own was internal; the follow-up commit replaced a first `_IONBF` version). Host trace (`make -C test/host/snmp_agent alloc`): 0 internal allocations in 20 jobs after warm-up (before, by reading the code: 1 per job, the socket mailbox, plus about 12 at the first trap) | see the fragmentation steps below; `09_datasets.sh` `index_ms` and a full dataset walk time against f960a33 (should not be slower) |
| `aaa1864` | MCP `snmp_sim_save` runs in the `snmp_sim` worker (stack 6 to 8 KB, PSRAM); waits at most 1.5 s, then answers the info with `"saving": true`; `snmp_sim_info` has `saving` and `last_save` | `11_live_edit.sh` (MCP save), plus a save of the largest dataset over MCP while polling `GET /api/status` every 200 ms: no poll above 1 s; `snmp_sim` stack high-water mark in `/api/sys/memory` |
| `bcbdd9c` | L13 NVS writes after `sa_unlock` under a new save lock; L7 blobs and big locals in PSRAM; L8 const MIB modules, `s_dev_oid`/`s_priv_base` in PSRAM `.bss`; L9 checked cJSON parents; L12 GETBULK max 50, `DS_SKIP_MAX` 16; M13 512 KB overlay budget | `01_users.sh`, `04_readonly.sh`, `09_datasets.sh`, `11_live_edit.sh`, and `snmpbulkwalk -Cr200` on a dataset (answers, at most 50 rows per response) |
| `3a00f74` | The SNMP MCP tools never return an empty tool result; submit gives a message on every error | `08_traps.sh` |
| (follow-up) | PSRAM stdio buffers instead of `_IONBF`; no duplicate `state` key in the MCP save answer; saves are not left queued while the card is out; the save mutex is created at boot | as above |

**Fragmentation steps** (the open lead from PROGRESS: one trap job plus its beep left the idle
largest internal block at 80 KB instead of 90 KB):
1. After boot, idle: note `int_largest` and `int_free` from `GET /api/sys/memory`. The worker
   now exists from boot (`snmp_trap` in the task list).
2. Ten v2c traps to a receiver, with the `trap_sent` alert **off**
   (`POST /api/audio/alerts` `{"events":{"trap_sent":false}}`): `int_largest` must stay within a few hundred bytes of step 1.
3. The same with the alert **on**: any further drop is the audio path (codec power-up, I2S
   channel, alert record), which this branch does not touch.
4. A trap with dataset varbinds (opens a dataset file in the block cache): no drop either.

**Socket budget:** the `snmp_trap` worker keeps one UDP socket for its lifetime (it was
opened per job). The SNMP share of the budget stays 2 (161 netconn + the trap socket).

### 0a. Security fixes (esp32SnmpEmulator review `emu-review.md`, after `00ccf12`)

The agent was ported from esp32SnmpEmulator, and the lwIP SNMP sources come from the same IDF
5.5.6 tree. Each finding was checked against this code first. Built only (`pio run`, 0
warnings); host tests green; **not flashed**.

| Finding | Applies? | Commit | Fix | Visible to clients |
|---|---|---|---|---|
| C1 lwIP v3 msgAuthenticationParameters copied with the attacker's length into a 12-byte stack field (unauthenticated remote stack overflow) | yes: the component built the IDF `snmp_msg.c` unchanged | `9db6f20` | `components/snmp_agent/lwip_patched/snmp_msg.c` (IDF copy, license kept, hunks marked `SimStation PATCH`) is built instead: auth params > 12 bytes = parse error; msgUserName max 31 (32 had no NUL); contextName bounded by its own field. The other header decodes (engine IDs, priv params, community, varbinds) already pass their field size | oversize frames get no answer (`in_asn_parse_errs` +1) |
| H1 pre-parse fails open | yes, in a different shape: a failed pre-parse fell through to the device view (e.g. a `30 84 ...` frame that only lwIP could read gave a dataset-only v3 user the real MIBs); msgGlobalData was skipped by its declared length (decoy USM block → wrong user's rw); the v3 path used the on-wire-matchable community `"\x01v3"` | `ebb61e3` | new `sa_peek.c` (portable) reads the header exactly like lwIP (sequential, lwIP length rules incl. leading-zero long forms), stricter where they could differ (exact container ends, field sizes, no NUL in names), and fails closed: malformed, other versions, unknown v2c community, > 1500 bytes → dropped. lwIP calls `SNMP_MSG_REQUEST_CHECK` (= `sa_lwip_request_check`) with the version and community/user it decoded, before any compare or lookup; a mismatch is dropped. No placeholder communities; dataset rw flag and write community reset after each packet | unknown/malformed requests: no answer; counted in `in_bad_community_names` / `in_asn_parse_errs` / `in_bad_versions` and `dropped`. Communities with a NUL byte (e.g. `public\0x`, which lwIP's `strncmp` accepted as `public`) are refused |
| H6 usmUserTable walk overflows a 32-entry stack array when engine ID + name > 30; `strcpy` into lwIP's `username[32]` | yes: automatic engine ID is 11 bytes, names up to 32 were allowed (20+ characters overflowed on every walk of 1.3.6.1.6.3.15.1.2.2) | `64e9c5a` | engine ID + name ≤ 30 (`SNMP_AGENT_USM_INDEX_MAX`) enforced at one choke point, `sa_user_usable()`, which every lwIP USM callback uses; add/update and an engine ID change that leaves no room are refused; stored users that do not fit stay in NVS but are disabled and flagged; bounded copy | `name_too_long` in users JSON (REST/MCP) and a "name too long" badge in the web UI; add/update: `400` "name: at most 19 characters with this 11-byte engine ID"; config: `400` "engine_id: N bytes leaves room for ... rename or remove user 'x'" |
| H4 trap sysUpTime into an 8-byte buffer | no: uptime comes from the agent clock; every value read goes into a 1024-byte `sa_val_t` (static assert ≥ lwIP's max value) | `9456366` (hardening) | `snmp_agent_read_oid` checks the lwIP value length; the trap encoder clamps to the buffer | none |
| H5 old config freed after a failed MIB rebuild | no: agent config and users are plain structs copied under `sa_lock` (no tree, no pointers into it); snmp_sim's `install()` swaps a refcounted index under the dataset lock, a failed build installs `NULL` and keeps nothing pointing at freed data; lookups run with the dataset lock held, walks take a reference (`refs++`/`idx_unref`) | – | – | – |
| L9 `strtoul` saturates on 32-bit (`1.3.4294967296` accepted); first OID arcs unchecked | yes (inherited `ber.c`) | `9456366` | `strtoull` + `ERANGE`; full OIDs need arc 1 ≤ 2 and arc 2 ≤ 39 under 0/1 | `400` for such OIDs in trap requests |
| L1 v3 inform acks not authenticated, L4 authNoPriv refused for authPriv users | yes (not fixed) | – | documented: an on-path host can fake an inform ack; use the user's configured security level | – |
| (found while testing) a SET to the read-only agent got **no answer** | yes, upstream lwIP: with v3 compiled in, the notWritable set while parsing (empty write community) went into the USM report switch and was dropped | see the follow-up commit | `SimStation PATCH (interop)` in `lwip_patched/snmp_msg.c`: answered as a normal response with notWritable (host test `make lwip`) | v2c and v3 SETs to the device view now answer `notWritable` instead of timing out, as `04_readonly.sh` expects |
| (follow-up to H6) the user check used the configured engine ID, lwIP the applied copy | race only (engine ID changed by REST during a packet) | see the follow-up commit | the lwIP USM callbacks also check the name against lwIP's applied engine ID length | none |

Tests (`test/host/snmp_agent`, `commit 5191512`): `make test` (460 checks: `sa_peek` corpus,
user limits, OID limits, 50k fuzz frames under ASan), `make lwip` (lwIP parser under ASan with
the patched file: field limits, hook veto, differential fuzz of 200k mutated frames: every frame
`sa_peek` accepts reaches lwIP's hook with the same version and name, 0 disagreements),
`make lwip-unpatched` (the IDF file must make ASan report the stack-buffer-overflow).

**Board, after merging and flashing:** run `python3 test/device/snmp/13_malformed.py` (raw
UDP, needs community `public` and REST). It sends the C1 frames (×50), oversize v3 fields, a
datagram over 1500 bytes, the old placeholder communities, the 0x84 outer-length GET/SET
bypass, inflated msgGlobalData, v1 and invalid versions, a usmUserTable walk, a 20-character
user over REST and 600 mutated/random frames; after each group it asserts the agent still
answers, `engine.boots` is unchanged and sysUpTime only grew. Expected: all PASS, no reset on
serial. Then re-run `01_users.sh`, `02_v2c.sh`, `03_v3.sh`, `09_datasets.sh` and
`10_dataset_v3.sh`: discovery, every v3 level, dataset communities and dataset-view users must
behave exactly as before (the test users' names are ≤ 11 characters), and `04_readonly.sh` and
`11_live_edit.sh`: they exercise device SETs and dataset SETs with rw and ro users, the
write-rights path H1 rewrote.

**Never executed yet:** the device-only receive path (`handle()`, `receive_bound()`,
`sa_lwip_request_check()` in `sa_lwip.c`; the host tests use the same lwIP file with a test
hook) and `13_malformed.py` itself (it was only checked offline: its frames go through
`sa_peek` as intended). Firmware check done: `nm` on the patched `snmp_msg.c.o` shows the
undefined reference to `sa_lwip_request_check`, so the binding is compiled in.

### Trap job API (H3): what clients and the board tests must handle

- `POST /api/snmp/trap` (same body as before, plus optional `"wait_ms"` 0..5000, default 5000).
  It waits in an HTTP async worker (with both workers busy: in httpd, but with wait 0).
  - Finished within the wait: **200**, the old result plus `"job": <id>, "state": "done"`.
  - Not finished: **202 Accepted**, `{"job", "state": "queued"|"running", "trap_oid", "uptime": 0,
    "sent", "acked", "failed" (finished receivers only), "pending": <n>, "results": [...]}`;
    unfinished receivers have `"status": "pending"`.
  - `400` invalid request (also a live varbind that does not exist, when that is found within
    the wait); `503` when 4 jobs are queued or running ("busy ... retry later").
- `GET /api/snmp/trap?job=<id>`: the job in the same shape (`200`); a job that failed on a live
  varbind: `{"job","state":"error","error"}`; `404` for an unknown job (the last 8 are kept).
- MCP `snmp_send_trap`: same, `wait_ms` default **3000** (max 5000). New tool
  **`snmp_trap_status {job}`** (17 SNMP tools now).
- One call (all receivers) is capped at **60 s** (`SNMP_AGENT_TRAP_CALL_MAX_MS`); receivers left
  then report `"error"`/`"timeout"` with "call time limit (60 s) reached".
- Jobs run one after another in the `snmp_trap` task (10 KB PSRAM stack, priority 4, started on
  the first trap; `SNMP_AGENT_STACK_INTERNAL=1` puts it in internal RAM like `snmp_agent`).
- The web app's "Send" polls the job every second until it is done (`70_snmp.js`, a few lines).
- `trap_sent` beep: once per finished job with at least one receiver reached, from the job's
  completion hook (`snmp_agent_set_trap_done_hook`, set in `api_snmp_start`), so long jobs beep
  when they end, even if nobody polls.

`08_traps.sh` was updated for this: `send()` polls `snmp_trap_status` while a job runs; new checks
for MCP `wait_ms: 0` (pending results, then done), REST `202` within the 5 s wait plus polling
with `GET /api/snmp/trap?job=`, `404` for an unknown job, and `503` for a 5th queued job.

**Host tests:** `make -C test/host/snmp_agent test` (363 checks: key derivation OOM injection,
NVS write counts, jobs, queue limit, lock-free concurrent send, call cap), `make tools` against
snmptrapd (12 wire cases), `make -C test/host/snmp_sim test` (29,126 checks, real recordings,
plus an upload during a running index build with the worker).

## 1. What is wired

| Area | Where | Notes |
|---|---|---|
| Build options | root `CMakeLists.txt` (`MIB2_STATS=1`, build-wide), `sdkconfig.defaults` (`CONFIG_LWIP_STATS=y`, `CONFIG_MBEDTLS_DES_C=y`) | Changes `struct netif`, so a **full clean build** is required. Delete `sdkconfig.esp32s3epaper154g` |
| lwIP SNMP limits | `components/snmp_agent/CMakeLists.txt` | Already PRIVATE in the agent: `SNMP_MAX_OBJ_ID_LEN=64`, `SNMP_MAX_OCTET_STRING_LEN=1024`. Added `SNMP_AGENT_TASK_STACK=10240` (PSRAM, +2 KB for the snmp_sim lookup path) |
| Boot | `src/main.c` | `snmp_agent_init()` right after `net_services_init()`. `device_api_register_snmp_rest()` and `mcp_tools_register_snmp()` before `mcp_server_register_http()`. `api_snmp_start()` then `snmp_agent_start()` after `ftp_server_start()` |
| Simulator glue | `components/device_api/snmp_api.c` (`api_snmp_start`) | See the list after this table |
| Upload protocol | `components/sd_service/sd_hooks.c` (new) plus a few lines in `sd_service.c` | See the list after this table |
| REST | `device_api/snmp_api.c`, `device_api/sim_snmp_api.c`, header `device_api/include/snmp_api.h` | `/api/snmp`, `/api/snmp/users`, `/api/snmp/engine`, `/api/snmp/trap`; `/api/sim/snmp`, `/api/sim/snmp/{name}`, `/api/sim/snmp/{name}/walk`, `POST /api/sim/snmp/{name}/{set,delete,save,discard,reindex,configure}`, `GET /api/snmp/trap?job=`. `POST /api/snmp/trap` queues a trap job and waits up to 5 s in an `http_try_async` worker (section 0); `save` runs in a worker too |
| MCP | `mcp_tools/mcp_snmp.c`, header `mcp_tools/include/mcp_snmp.h` | 17 tools: `snmp_get_config`, `snmp_set_config`, `snmp_list_users`, `snmp_add_user`, `snmp_update_user`, `snmp_remove_user`, `snmp_get_engine`, `snmp_send_trap`, `snmp_trap_status`, `snmp_sim_list`, `snmp_sim_info`, `snmp_sim_walk`, `snmp_sim_set`, `snmp_sim_delete`, `snmp_sim_save`, `snmp_sim_discard`, `snmp_sim_configure` |
| Web | `web/js/64_snmp_common.js`, `web/js/70_snmp.js`, `web/js/65_sim_snmp.js`, `web/css/70_snmp.css`, `tools/build_web.py` | See section 2 |

**Simulator glue (`device_api/snmp_api.c`, `api_snmp_start`):**
- `snmp_sim_init()` on `/sdcard/snmp` (`snmp_sim.c` patched: rescans run in the worker, see section 6), with these settings:
  - default config: 3 MB index budget, 256 KB cache, 4 open files;
  - `uptime_cs` = `esp_timer` / 10 ms.

  `snmp_sim_init()` runs in a short-lived task with a 6 KB PSRAM stack. app_main's 4 KB stack
  is too small for the directory scan and sidecar reads.
- `snmp_agent_set_dataset_resolver()`:
  - `snmp_sim_value_t` and `snmp_agent_value_t` are cast, with `_Static_assert` on size and
    offsets, so the SNMP task and the trap path share no scratch buffer;
  - GETNEXT skips OIDs longer than 64 sub-ids.
- `snmp_sim_set_real_community()` runs at boot and after every successful config change
  (`api_snmp_set_config()`, used by REST and MCP).
- `sd_service_on_event()` maps SD insert/remove to `snmp_sim_set_storage_available()`.
- `snmp_agent_set_app_hooks()`:
  - `image_path` comes from `display_svc_get_image()`;
  - `audio_state` maps `audio_svc_get_state()` mode to ssAudioState (see "Audio" below).

**Upload protocol (`sd_service/sd_hooks.c` plus a few lines in `sd_service.c`):**
- `sd_service_set_write_hook("/snmp", ...)` makes these calls run the hooks:
  - `sd_open` in a write mode, until `sd_close`;
  - `sd_remove`, `sd_delete` and `sd_rmdir`;
  - `sd_rename`, for both paths.

  The hooks then call `snmp_sim_file_begin_write` and `snmp_sim_file_end_write`.
- Brackets nest per path, case-insensitively.
- The REST `PUT` does a remove followed by a rename. `sd_api.c` wraps the two in one
  `sd_write_begin()`/`sd_write_end()` bracket, so unsaved edits become `conflict` rather than
  being dropped.
- Hooks run outside the card mutex.
- FTP STOR/APPE/DELE/RNFR+RNTO, REST PUT/DELETE/move and MCP `sd_write`/`sd_delete`/`sd_move`
  are all covered with no change to their code.

### Audio (wired after merging main)

- `hook_audio_state()` in `device_api/snmp_api.c` calls `audio_svc_get_state()` and returns
  1 idle, 2 recording, 3 playing, 4 paused; the agent reports `ssAudioState` as that + 1
  (`idle(2) recording(3) playing(4) paused(5)`). Live listen without a recording (`monitoring`)
  reports idle. Only the mode is exposed: the hook returns an int and the private MIB has only
  `ssAudioState` (no file or elapsed time objects). The 0.6 KB state copy is a one-time PSRAM
  allocation, because the first poll runs on app_main's 4 KB stack. Before `audio_svc` has
  started, the state reads idle.
- **trap_sent alert** (`AUDIO_ALERT_TRAP_SENT`, audio INTEGRATION.md): the trap job completion
  hook in `snmp_api.c` (`on_trap_done`, runs in the `snmp_trap` task) calls `audio_svc_alert()`
  once per finished job when at least one receiver got the notification (`sent > 0`), for REST
  and MCP alike. It never blocks, and it
  is silent while recording or monitoring, or when the alert is disabled. The default mask `0xfe`
  enables it.
- **SD event listeners:** `sd_service` has 8 slots (main `74dce80`). After the merge 5 are used:
  `http_sim`, `audio_svc`, `main.c` (SD beeps), `snmp_agent` and the simulator glue.

## 2. Web UI and merging with main

- **SNMP tab:** `70_snmp.js`, built from the helpers in `64_snmp_common.js`.
  - Cards: Agent, System, SNMPv3 engine, Interfaces, v3 users, Entities, Send trap, Counters,
    appended straight to `main`. They flow in main's CSS columns: `main[data-tab=snmp]` is in
    the 3-column selector in `app.css` (2 below 900 px, 1 below 560 px), like Status and Audio.
    The last four cards are `.wide` (span all columns).
  - Labels sit above controls. A control and its button share one `.row`. Number inputs are
    96 px wide. Lists use grid columns with `px` widths, so header and rows line up.
- **Simulation tab, SNMP section:** `65_sim_snmp.js`.
  - It registers `App.simSection({id: "snmp", order: 10, title: "SNMP datasets"})`, the same
    contract as main's `60_sim.js`.
  - Its fallback frame (when `App.simSection` or the `sim` tab is missing) is now unused:
    main's `60_sim.js` defines both.
- **`90_later.js`:** resolved in the merge. Main's `App.simSection({id: "snmp"})` placeholder
  and the `laterTab("snmp")` line are gone, and so is the audio placeholder (main has
  `50_audio.js`). The file is now only its header comment.
- **CSS:** main's shared primitives in `app.css` won. `70_snmp.css` lost its copies of
  `--ctl-h`/`--gap`/`--gap-lg`, `[hidden]`, `h3.sect`, `.masonry`, `.stack`, `.actions` and the
  `.snmp .row` rules that duplicated main's `.row`. It keeps only its own classes (`.field`,
  `.list`/`.list-row`, `.badge`, `.sub`, `.mono`, `.ell`, `.wrap`, `.opt`, column templates);
  none of them exists in `app.css` or `50_audio.css`. `build_web.py` is main's version (same
  `web/css/*.css` bundling).
- **Checked against a mock of the REST API** in Chrome at 1280 px and 400 px (in an iframe), and
  at 800 px:
  - no horizontal scroll (only the scrollable tab bar overflows);
  - no console errors;
  - list columns aligned.

  That check was before the merge. **On the device, look again at both tabs at both widths:**
  the card flow now comes from main's columns.

## 2a. Shared files touched (lines vs `d1609ea`, from `git diff --stat`, before the merge of main)

| File | Change |
|---|---|
| `CMakeLists.txt` | +2 (MIB2_STATS) |
| `sdkconfig.defaults` | +4 at the end |
| `src/CMakeLists.txt` | 1 line (`snmp_agent` in REQUIRES) |
| `src/main.c` | +14 (3 includes, init, 2 registrations, start block) |
| `components/device_api/CMakeLists.txt` | +2/-1 (sources, PRIV_REQUIRES) |
| `components/device_api/sd_api.c` | +3 (one bracket around remove + rename) |
| `components/mcp_tools/CMakeLists.txt` | +3/-2 |
| `components/sd_service/CMakeLists.txt` | 1 line |
| `components/sd_service/include/sd_service.h` | +11 (hook API) |
| `components/sd_service/sd_service.c` | +25 (hook calls in open/close/unlink/rename, struct field) |
| `components/snmp_agent/CMakeLists.txt` | +3 (task stack) |
| `components/web_ui/web/js/90_later.js` | -4 |
| `tools/build_web.py` | +4/-1 |
| `README.md` | +97/-5: status/ports/web rows, new "SNMP agent" and "SNMP simulation" sections, components, Changes |

`device_api.h`, `mcp_tools.h`, `rest.c` and `mcp_tools.c` are untouched: the new functions
are in new headers, so they don't collide with main's http_sim edits.

**Merge of main (`505fa87`): conflicts and how they were resolved**

| File | Resolution |
|---|---|
| `components/web_ui/web/js/90_later.js` | Main's SNMP sim-section and SNMP tab placeholders removed (see section 2) |
| `components/web_ui/web/css/70_snmp.css`, `app.css`, `70_snmp.js` | Not textual conflicts. Duplicates dropped, `snmp` added to main's 3-column selector, `.masonry` wrapper removed |
| `tools/build_web.py` | Main's line (same logic, different comment) |
| `src/CMakeLists.txt`, `device_api/CMakeLists.txt`, `mcp_tools/CMakeLists.txt` | Union of SRCS and REQUIRES (`http_sim`, `audio_svc`, `lwip`, `snmp_agent`, `snmp_sim`) |
| `src/main.c` | Includes from both sides. Order: `audio_svc_start()` right after `sd_service_start()`, then `snmp_agent_init()` after `net_services_init()`; SNMP REST/MCP registration after `mcp_tools_register_http_sim()`; `api_snmp_start()` + `snmp_agent_start()` after `ftp_server_start()`, before buttons and `http_sim_start_when_online()`. Main's `on_wifi` first-boot-beep logic kept |
| `sdkconfig.defaults` | Union: `CONFIG_ESP_HTTPS_SERVER_ENABLE` (main), then `CONFIG_LWIP_STATS`, `CONFIG_MBEDTLS_DES_C` |
| `README.md` | Both sides: status rows, web-tab text (SNMP and Simulation sections), the SNMP and HTTP(S) simulator sections, components, Changes. Socket table: main's measured rows plus SNMP = 30 of 32 |
| `sd_service` | Auto-merged: main's `LISTENERS_MAX` 8 and the branch's write hooks |

## 3. Build

After the merge of main (`d07af16`; the later commits change only tests and docs). The baseline is
`db72f07` built from a `git archive` copy with the same toolchain.

| | `db72f07` (main) | `int/snmp` | Delta |
|---|---|---|---|
| Image (`esp_idf_size`) | 1,661,957 B | 1,822,353 B | +160,396 B |
| DIRAM static (`.data` + `.bss`) | 59,352 B | 63,408 B | +4,056 B (`.bss` +2,568, `.data` +1,488) |
| DIRAM total incl. `.text` | 139,335 B | 143,391 B | +4,056 B |
| IRAM | 16,384 (full) | 16,384 | 0 |
| Flash code / data | 1,225,174 / 314,728 B | 1,338,010 / 360,800 B | +112,836 / +46,072 B |

Before the merge, against `d1609ea`: image +165,212 B, DIRAM static +4,048 B.

- **Clean build:** `rm -rf .pio sdkconfig.esp32s3epaper154g; pio run`, with **0 warnings**
  in the whole log.
  Done again after the merge (`.pio` and `sdkconfig.esp32s3epaper154g` deleted): 0 warnings;
  the `db72f07` baseline build also has 0.

## 4. Memory, tasks, sockets (estimates; measure on the board)

**Tasks:**

| Task | Priority | Stack | Lifetime |
|---|---|---|---|
| `snmp_agent` | 5 | 10 KB PSRAM | always |
| `snmp_sim` worker | 3 | 8 KB PSRAM | always (also runs MCP dataset saves) |
| `snmp_sim_init` | 5 | 6 KB PSRAM | about 100 ms at boot |
| `snmp_trap` (trap jobs) | 4 | 10 KB PSRAM | always (created at boot by `api_snmp_start`) |

- Neither PSRAM-stack task writes flash or NVS:
  - `snmpEngineBoots` is written by `snmp_agent_init()` in app_main;
  - user and config saves happen in the httpd or mcp task, which have internal stacks.
- Trap sends run in the `snmp_trap` task (PSRAM stack, no flash or NVS). REST waits for them in
  an HTTP async worker, MCP in its caller's task, each at most 5 s.

**PSRAM:**

| Item | Size |
|---|---|
| Agent state | about 8 KB |
| `snmp_sim` block cache | 256 KB |
| `snmp_sim` scratch and registry | about 40 KB |
| Indexes | up to 3 MB; a re-index of the largest dataset peaks at about 2 × its size |
| Builder and save buffers, while running | about 85 KB |
| Each `send_trap` call | about 5 KB, plus 0.4 KB per receiver |
| Trap job table | 8 slots × about 0.2 KB, plus each kept job's request and results (up to about 30 KB for 50 receivers and 30 varbinds) |
| `sd_hooks` nesting table | 2 KB |

**Internal RAM:**
- +4 KB static;
- FreeRTOS objects: agent mutexes, 3 global `snmp_sim` mutexes plus 1 per dataset seen
  (about 100 B each; up to 32), 1 hook mutex, TCBs;
- lwIP UDP PCB and request pbufs;
- newlib `FILE` for each dataset file `snmp_sim` keeps open (4 by default); the files are
  unbuffered, so no stdio buffer. The FATFS `FIL` itself is in PSRAM.

Check `heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL)` and the stack high-water marks of
`snmp_agent`, `snmp_sim` and the HTTP workers in `GET /api/sys/memory`:
- after `03_v3.sh` (authPriv walks);
- after `08_traps.sh` (v3 informs from the PSRAM worker);
- after `09_datasets.sh`.

**Sockets:** SNMP uses one UDP netconn on 161 (a raw PCB, not a socket), plus one BSD UDP socket
that the `snmp_trap` task keeps from boot (jobs run one at a time there; direct
`snmp_agent_send_trap` callers open their own for the call). The README budget already has 2 for
SNMP: main's socket table after http_sim is 28 of 32 at most (measured 23), + 2 for SNMP =
**30 of 32**. It fits.

**SD file handles:** `snmp_sim` uses up to 4 dataset files, plus 1 for the builder and 1 for a
save. That is 6 of the 12 that `SD_MAX_FILES` allows in total. These handles are stdio
handles, which `sd_service` does not count.

## 5. Device test script

All scripts are in `test/device/snmp/` and run on the host (192.168.1.247). The device is
`D=192.168.1.222` (override with `D=...`). Each script prints PASS/FAIL/INFO lines and a summary,
and exits 1 on a FAIL. Run them in this order, after flashing a clean build:

```sh
cd ~/workspace/esp32s3epaper1.54G/test/device/snmp
./01_users.sh          # v3 users through REST; no password ever returned; bad input refused
./02_v2c.sh            # system, MIB-II walk, private MIB, v1/wrong community time out, ifTable/ifXTable,
                       # entPhysicalTable (18 rows), contains, alias mapping (radio -> ifIndex.1),
                       # entPhySensorTable, GETBULK of .1.3.6.1, ipAdEntIfIndex = 1
REBOOT=1 ./03_v3.sh    # noAuthNoPriv, MD5, SHA, SHA/DES, MD5/AES walks and tables; wrong digest,
                       # unsupportedSecLevel, unknown user; snmpEngineBoots +1 after reboot
REBOOT=1 ./04_readonly.sh  # snmpset -> notWritable (v2c, v3 ro and rw); snmp_set_config / REST values
                           # read back over SNMP; survive a reboot
./07_sd_row.sh         # run BEFORE the dataset tests (REST unmount/mount; MANUAL=1 for a real card pull):
                       # 18 -> 17 rows, entLastChangeTime moves, ssSdPresent false, row 7 back
./05_hc_counters.sh    # ~20 MB download: ifHCOutOctets.1 grows by >= that, ifInOctets.1 == HC mod 2^32
./06_ifindex_wifi.sh   # PART A ONLY (do not set AP=1): station re-join (persist=false, wifi.txt):
                       # ifIndex/ifDescr stable, ifLastChange moved, HC counters continuous.
                       # AP=1 (station -> soft-AP) does not come back without a USB reset (see risks)
./08_traps.sh          # snmptrapd on :16162 from ~/epd_tools/snmp/sa/x: v2c trap, v2c inform (acked), v3 trap with
                       # agent user, v3 inform SHA/AES (acked), timeout with 4 attempts, 25 receivers
                       # paced (traps_paced grows), trap jobs: MCP wait_ms 0 + snmp_trap_status, REST 202
                       # within 5 s + GET ?job= polling, 404 unknown job, 503 for a 5th queued job;
                       # varbinds decoded in the log
./09_datasets.sh       # FTP-copies ~/epd_tools/snmp/realdata/* to /sdcard/snmp, waits for "ready",
                       # snmpbulkwalk -c <name> each one and diffs it with the source (ds_compare.py);
                       # snmptable through a dataset; public = real agent; unknown community times out;
                       # public.snmprec flagged
./10_dataset_v3.sh     # v3 users with view = linux-full-walk: authPriv walk == v2c walk == source; ro SET
                       # -> notWritable
./11_live_edit.sh      # REST/MCP set/add/delete as overlay, visible over SNMP; SET refused until writable,
                       # then v2c and rw v3 SET work, wrongType/noCreation, ro v3 notWritable; save writes the
                       # file (FTP RETR check); discard; conflict after an FTP replace, save merges
./12_ftp_replace.sh    # FTP STOR over a dataset during a walk (walk ends; maybe a few timeouts); new file
                       # served; RNFR/RNTO away and back; REST PUT; MCP sd_write chunks + sd_move; DELE;
                       # no reboot (sysUpTime grows)
python3 13_malformed.py  # security (section 0a): crash and bypass frames as raw UDP; no reply, no
                       # access, no reboot (engine boots and sysUpTime checked after each group)
```

### Expected results and known noise

- **`09_datasets.sh` (`ds_compare.py`).** The tool was checked on the host against the snmpsim
  responder serving the same five files, and it reports:

  | File | Result |
  |---|---|
  | The three `.snmprec` files | identical |
  | `linux-netsnmp.walk` | identical, except 4 MAC strings that net-snmp printed through a DISPLAY-HINT and 1 leading blank (counted as "tolerated") |
  | `winxp-netsnmp.walk` | 1 extra and 4 differences |

  - The `winxp-netsnmp.walk` differences are U+FFFD bytes and escaped quotes in
    `hrSWRunParameters` and `hrSWInstalledName`. snmpsim handles those differently, and
    `snmp_sim` may too.
  - Judge these few OIDs by hand. Everything else must match.
  - `sysUpTime.0` is skipped, because it is the live board uptime.
- **`03_v3.sh` engine ID.** `snmpEngineID` must be `80 01 86 9F 03` followed by the station MAC.
- **`02_v2c.sh` sensor value.** `entPhySensorValue.12` must equal the temperature from
  `GET /api/sensors` × 10. The script prints both.
- **What the user must look at:**
  - The SNMP tab and the Simulation tab at about 1280 px and 400 px. Check alignment, that
    there is no horizontal scroll, and that the console shows no errors.
  - Upload a `.snmprec` from the Simulation tab, browse it, edit a value, and save.
- **What the user must listen to:** the `trap_sent` alert is on by default (`alerts 0xfe` in the
  boot log). During `08_traps.sh` the speaker gives one short 1.5 kHz beep per trap job with at
  least one receiver reached, when the job ends (an inform job can beep seconds after the HTTP
  answer). The all-timeout jobs (closed port 16999) must stay silent. No beep while a recording
  or live listen is running.
- **`ssAudioState`:** `snmpget -v2c -c public $D EPAPER154G-MIB::ssAudioState.0` gives `idle(2)`.
  It gives `playing(4)` while `POST /api/audio/play` plays a file and `recording(3)` while
  recording (it is sampled once a second).

### Host tools (in `~/epd_tools/snmp`, outside `/tmp`, so they survive reboots)

Installed on 192.168.1.247, and `env.sh` points there (`TOOLS=${TOOLS:-$HOME/epd_tools/snmp}`):

| Path | What |
|---|---|
| `~/epd_tools/snmp/sa/x/usr/sbin/snmptrapd` | net-snmp 5.9.4 snmptrapd, unpacked without root (`apt download snmptrapd libnetsnmptrapd40t64`, `dpkg -x`). `08_traps.sh` sets `LD_LIBRARY_PATH=$X/usr/lib/x86_64-linux-gnu` itself (`SAX=` or `SNMPTRAPD=` override) |
| `~/epd_tools/snmp/snmpvenv` | venv with `snmpsim-lextudio` (source of the recordings, and the snmpsim responder) |
| `~/epd_tools/snmp/realdata` | The five recordings: `linux-full-walk`, `winxp-full-walk`, `eaton-9PX-partial-walk` (`.snmprec`), `linux-netsnmp.walk`, `winxp-netsnmp.walk`. Used by `09`-`12` (`REAL=` override) and by `make -C test/host/snmp_sim test` |
| `~/epd_tools/snmp/setup.sh` | Recreates all three (not in git) |

- `08_traps.sh` needs UDP 16162 reachable on the host (`sudo ufw status`).
- Host trap tests: `cd test/host/snmp_agent && make test && SNMPTRAPD=~/epd_tools/snmp/sa/x/usr/sbin/snmptrapd LD_LIBRARY_PATH=~/epd_tools/snmp/sa/x/usr/lib/x86_64-linux-gnu make tools`.
- **MIBs:** `~/workspace/snmp_mibs_files/MIBS/*` plus the repo `docs/` (set by `env.sh`).
- **Wi-Fi password:** read from `~/epd_tools/wifi.txt` by `mcp.py` at run time. It is never
  printed.

## 6. Risks and fallback switches

- **v3 crypto on PSRAM stacks.** The `snmp_agent` task stack is in PSRAM, and so are the HTTP
  workers that send REST traps. mbedTLS AES and SHA on the S3 use DMA with stack buffers.
  - If authPriv walks or v3 informs fail on the board:
    - build with `-DSNMP_AGENT_STACK_INTERNAL=1` (in `snmp_agent/CMakeLists.txt`
      `target_compile_definitions`). It costs 10 KB of internal RAM.
    - The same switch moves the `snmp_trap` task (trap jobs, v3 informs) to internal RAM
      (10 KB).
- **STA → AP → STA cannot come back by itself.** A bogus SSID with `persist=false` drops the
  device into its soft-AP fallback. The fallback's retry uses the current (bogus) config, not
  the saved one, so it never rejoins. `wifi_manager` `probe_station()` copies `s_cfg`.
  - Recovery is a USB reset, which `06_ifindex_wifi.sh` with `AP=1` does through `sercap.py`.
    The reset restarts the counters.
  - Part A (a station re-join) checks counter continuity across the netif re-creation without
    that risk.
  - Consider making the probe use the NVS config, so a `persist=false` experiment falls back
    safely.
- **REST unmount while datasets are open.** `snmp_sim` reads its files with stdio, and
  `sd_service`'s "files open" check does not count stdio handles. So `POST /api/sd/mount
  {"mount":false}` unmounts FATFS under the simulator, and the `REMOVED` event comes after the
  unmount.
  - Expect at most failed reads until the remount. No crash is expected, but it was not tried.
  - That is why `07_sd_row.sh` runs before the dataset tests.
  - A clean fix is a pre-unmount event in `sd_service`, or a "close all" API in `snmp_sim`.
- **Path case.** The hooks pass the client's spelling (`/sdcard/snmp/Core.snmprec`).
  `snmp_sim` matches its own on-disk name with `strcmp`, so an upload whose name differs only
  in case from the existing file gets no hold. The 5 s watcher and the stale-offset check still
  catch it. The same applies to 8.3 aliases.
- **MCP `sd_write` in chunks to a dataset name.** Each chunk is one open/close, so it triggers a
  re-index, and partial last lines produce transient parse warnings. Upload to `<name>.part`,
  then `sd_move`, as the tool description says.
- **Hook stack use (fixed in `snmp_sim.c`).**
  - With the worker running, `snmp_sim_poll()` (called by `snmp_sim_file_end_write()`) and
    `snmp_sim_set_storage_available(true)` now only flag a rescan and wake the worker. The
    directory scan (about 3 KB of stack) no longer runs on the writer's task: httpd, mcp, FTP
    sessions, HTTP workers, or the SD probe.
  - New datasets therefore appear a moment after the upload ends, not synchronously.
  - A held dataset (upload in progress) is no longer dropped when its file is briefly missing,
    as between REST PUT's remove and rename.
  - Host tests re-run after the merge of main: `make -C test/host/snmp_sim test` with the real
    recordings, 29,111 checks and 0 failures (the 5 recordings walk back byte-identical).
- **Trap jobs** (H3): MCP `snmp_send_trap` still waits up to `wait_ms` (3 s) in its caller's task
  (httpd for small bodies). A client that needs the whole result polls `snmp_trap_status`; at
  most 4 jobs can be queued or running, and the last 8 finished ones are kept.
- **The FATFS overwrite window.** An FTP STOR over a dataset holds it for the whole upload: no
  answers until the upload ends and the re-index finishes. That is by design; `12` measures it.
- **The index budget peak** (3 MB, about 2 × at re-index) is in PSRAM. Lower `index_budget` in
  `sim_start()` if PSRAM gets tight once audio and TLS are in.

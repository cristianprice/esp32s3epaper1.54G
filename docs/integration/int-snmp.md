# Handoff: `int/snmp` (phase 10 SNMP agent + phase 11 SNMP simulation)

Branch `int/snmp`, cut from `main` at `d1609ea`. It contains:
- `--no-ff` merges of `feat/snmp-agent-core` (`131eab2`) and `feat/snmp-sim-core` (`1b23acc`);
- the wiring, as specified in both components' `INTEGRATION.md`.

It was built only, never flashed.

## 1. What is wired

| Area | Where | Notes |
|---|---|---|
| Build options | root `CMakeLists.txt` (`MIB2_STATS=1`, build-wide), `sdkconfig.defaults` (`CONFIG_LWIP_STATS=y`, `CONFIG_MBEDTLS_DES_C=y`) | Changes `struct netif`, so a **full clean build** is required. Delete `sdkconfig.esp32s3epaper154g` |
| lwIP SNMP limits | `components/snmp_agent/CMakeLists.txt` | Already PRIVATE in the agent: `SNMP_MAX_OBJ_ID_LEN=64`, `SNMP_MAX_OCTET_STRING_LEN=1024`. Added `SNMP_AGENT_TASK_STACK=10240` (PSRAM, +2 KB for the snmp_sim lookup path) |
| Boot | `src/main.c` | `snmp_agent_init()` right after `net_services_init()`. `device_api_register_snmp_rest()` and `mcp_tools_register_snmp()` before `mcp_server_register_http()`. `api_snmp_start()` then `snmp_agent_start()` after `ftp_server_start()` |
| Simulator glue | `components/device_api/snmp_api.c` (`api_snmp_start`) | See the list after this table |
| Upload protocol | `components/sd_service/sd_hooks.c` (new) plus a few lines in `sd_service.c` | See the list after this table |
| REST | `device_api/snmp_api.c`, `device_api/sim_snmp_api.c`, header `device_api/include/snmp_api.h` | `/api/snmp`, `/api/snmp/users`, `/api/snmp/engine`, `/api/snmp/trap`; `/api/sim/snmp`, `/api/sim/snmp/{name}`, `/api/sim/snmp/{name}/walk`, `POST /api/sim/snmp/{name}/{set,delete,save,discard,reindex,configure}`. `POST /api/snmp/trap` runs in an `http_try_async` worker (inline only if both workers are busy) |
| MCP | `mcp_tools/mcp_snmp.c`, header `mcp_tools/include/mcp_snmp.h` | 16 tools: `snmp_get_config`, `snmp_set_config`, `snmp_list_users`, `snmp_add_user`, `snmp_update_user`, `snmp_remove_user`, `snmp_get_engine`, `snmp_send_trap`, `snmp_sim_list`, `snmp_sim_info`, `snmp_sim_walk`, `snmp_sim_set`, `snmp_sim_delete`, `snmp_sim_save`, `snmp_sim_discard`, `snmp_sim_configure` |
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
  - `audio_state` returns 0, which ssAudioState reports as `unknown(1)`.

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

### Audio (for `int/audio`)

`hook_audio_state()` in `device_api/snmp_api.c` returns 0. When `audio_svc` is merged, make it
return the audio service state:

| Value | State |
|---|---|
| 1 | idle |
| 2 | recording |
| 3 | playing |
| 4 | paused |

That is one function body plus `audio_svc` in `device_api`'s `PRIV_REQUIRES`. Nothing else
changes.

The audio service may also want an SD event listener. `sd_service` has 4 slots, and 3 are
taken after this merge: `http_sim`, `snmp_agent` and the simulator glue. The glue logs a
warning if none is left.

## 2. Web UI and merging with main

- **SNMP tab:** `70_snmp.js`, built from the helpers in `64_snmp_common.js`.
  - Cards: Agent, System, SNMPv3 engine, Interfaces (in a `.masonry` block), v3 users, Entities, Send trap, Counters.
  - Labels sit above controls. A control and its button share one `.row`. Number inputs are
    96 px wide. Lists use grid columns with `px` widths, so header and rows line up.
- **Simulation tab, SNMP section:** `65_sim_snmp.js`.
  - It registers `App.simSection({id: "snmp", order: 10, title: "SNMP datasets"})`, the same
    contract as main's `60_sim.js`.
  - If `App.simSection` or the `sim` tab is missing (as on this branch), it defines the same
    frame itself. After the merge, main's `60_sim.js` wins and this file only adds its section.
- **`90_later.js`:** this branch removes the `sim` and `snmp` placeholders.
  - Main replaced the `sim` line with an `App.simSection({id: "snmp", ...})` placeholder.
  - **On merge, delete that placeholder and the `laterTab("snmp", ...)` line.** 90 sorts after
    65 and 70, so otherwise it replaces the real section and tab. The conflict is in this file
    only; keep just the audio line (or nothing, once `int/audio` is in).
- **CSS:** `build_web.py` now appends `web/css/*.css` to `app.css`. `70_snmp.css` defines the
  primitives this tree lacked, scoped under `.snmp` where possible:
  - `--ctl-h`, `--gap`, `--gap-lg`, `[hidden]`, `.stack`, `.actions`, `.masonry` (3/2/1
    columns at 900 and 560 px, `break-inside: avoid`), label-above-control, and
    `h3.sect` (copied from main).

  Once main's shared versions are in `app.css`, drop the duplicates. If main names the masonry
  container something other than `.masonry`, rename it in `70_snmp.js`.
- **Checked against a mock of the REST API** in Chrome at 1280 px and 400 px (in an iframe), and
  at 800 px:
  - no horizontal scroll (only the scrollable tab bar overflows);
  - no console errors;
  - list columns aligned.

  On the device, look again at both tabs at both widths.

## 2a. Shared files touched (lines vs `d1609ea`, from `git diff --stat`)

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

Expected conflicts:
- `src/main.c`: the include block and the registration block. Keep both sides. Main's
  `http_sim_start_when_online()` stays last; the SNMP start block is before it.
- `src/CMakeLists.txt`: the REQUIRES line (`http_sim` and `snmp_agent`).
- `sdkconfig.defaults`: both sides append at the end.
- `README.md`.
- `90_later.js`: see section 2.

## 3. Build

| | `d1609ea` | `int/snmp` | Delta |
|---|---|---|---|
| Image (`esp_idf_size`) | 1,389,909 B | 1,555,121 B | +165,212 B |
| DIRAM static (`.data` + `.bss`) | 53,800 B | 57,848 B | +4,048 B (`.bss` +2,560, `.data` +1,488) |
| DIRAM total incl. `.text` | 132,355 B | 136,403 B | +4,048 B |
| IRAM | 16,384 (full) | 16,384 | 0 |

- **Clean build:** `rm -rf .pio sdkconfig.esp32s3epaper154g; pio run`, with **0 warnings**
  in the whole log.
- **Flash:** 1,142,706 B code and 291,496 B data. Part of the flash growth is the web app,
  which went from 14.8 KB to 25.1 KB gzipped.

## 4. Memory, tasks, sockets (estimates; measure on the board)

**Tasks:**

| Task | Priority | Stack | Lifetime |
|---|---|---|---|
| `snmp_agent` | 5 | 10 KB PSRAM | always |
| `snmp_sim` worker | 3 | 6 KB PSRAM | always |
| `snmp_sim_init` | 5 | 6 KB PSRAM | about 100 ms at boot |

- Neither PSRAM-stack task writes flash or NVS:
  - `snmpEngineBoots` is written by `snmp_agent_init()` in app_main;
  - user and config saves happen in the httpd or mcp task, which have internal stacks.
- Trap sends from REST run in an HTTP async worker (6 KB PSRAM stack). Trap sends from MCP run
  in the httpd or mcp task (internal).

**PSRAM:**

| Item | Size |
|---|---|
| Agent state | about 8 KB |
| `snmp_sim` block cache | 256 KB |
| `snmp_sim` scratch and registry | about 40 KB |
| Indexes | up to 3 MB; a re-index of the largest dataset peaks at about 2 × its size |
| Builder and save buffers, while running | about 85 KB |
| Each `send_trap` call | about 5 KB, plus 0.4 KB per receiver |
| `sd_hooks` nesting table | 2 KB |

**Internal RAM:**
- +4 KB static;
- FreeRTOS objects: agent mutexes, 3 global `snmp_sim` mutexes plus 1 per dataset seen
  (about 100 B each; up to 32), 1 hook mutex, TCBs;
- lwIP UDP PCB and request pbufs;
- newlib `FILE` and its buffer for each dataset file `snmp_sim` keeps open (4 by default).
  The FATFS `FIL` itself is in PSRAM.

Check `heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL)` and the stack high-water marks of
`snmp_agent`, `snmp_sim` and the HTTP workers in `GET /api/sys/memory`:
- after `03_v3.sh` (authPriv walks);
- after `08_traps.sh` (v3 informs from the PSRAM worker);
- after `09_datasets.sh`.

**Sockets:** SNMP uses one UDP netconn on 161 (a raw PCB, not a socket), plus one BSD UDP socket
only during a `send_trap` call (calls are serialized). The README budget already has 2 for
SNMP: 16 in use + 10 for http_sim + 2 = **28 of 32**. It fits.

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
./06_ifindex_wifi.sh   # station re-join (persist=false, wifi.txt): ifIndex/ifDescr stable, ifLastChange
                       # moved, HC counters continuous. AP=1 adds station -> soft-AP -> USB reset (see risks)
./08_traps.sh          # snmptrapd on :16162 from /tmp/sa/x: v2c trap, v2c inform (acked), v3 trap with
                       # agent user, v3 inform SHA/AES (acked), timeout with 4 attempts, 25 receivers
                       # paced (traps_paced grows), REST trap in the worker, varbinds decoded in the log
./09_datasets.sh       # FTP-copies /tmp/snmp_sim_realdata/* to /sdcard/snmp, waits for "ready",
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

### Host tools (recreate if `/tmp` was cleared)

- **snmptrapd:**

  ```sh
  mkdir -p /tmp/sa && cd /tmp/sa
  apt download snmptrapd libnetsnmptrapd40t64
  for f in *.deb; do dpkg -x $f x; done
  ```

  `08_traps.sh` sets `LD_LIBRARY_PATH` itself. It needs UDP 16162 reachable on the host
  (`sudo ufw status`).
- **Recordings:** the venv and the copy commands are in the header of `09_datasets.sh`
  (`/tmp/snmpvenv` with `snmpsim-lextudio`, then `/tmp/snmp_sim_realdata`).
- **MIBs:** `~/workspace/snmp_mibs_files/MIBS/*` plus the repo `docs/` (set by `env.sh`).
- **Wi-Fi password:** read from `~/epd_tools/wifi.txt` by `mcp.py` at run time. It is never
  printed.

## 6. Risks and fallback switches

- **v3 crypto on PSRAM stacks.** The `snmp_agent` task stack is in PSRAM, and so are the HTTP
  workers that send REST traps. mbedTLS AES and SHA on the S3 use DMA with stack buffers.
  - If authPriv walks or v3 informs fail on the board:
    - build with `-DSNMP_AGENT_STACK_INTERNAL=1` (in `snmp_agent/CMakeLists.txt`
      `target_compile_definitions`). It costs 10 KB of internal RAM.
    - For REST traps, make `post_trap()` call `post_trap_run()` directly (the httpd task, which
      has an internal stack). The web app then blocks during informs.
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
  - Host tests (`test/host/snmp_sim`) were **not** re-run after this change, by instruction.
    Run `make test` there once.
- **MCP `snmp_send_trap` runs inline** in the httpd or mcp task and blocks the MCP lock for up
  to receivers × (retries + 1) × timeout. REST does not.
- **The FATFS overwrite window.** An FTP STOR over a dataset holds it for the whole upload: no
  answers until the upload ends and the re-index finishes. That is by design; `12` measures it.
- **The index budget peak** (3 MB, about 2 × at re-index) is in PSRAM. Lower `index_budget` in
  `sim_start()` if PSRAM gets tight once audio and TLS are in.

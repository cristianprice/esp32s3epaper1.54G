# Change history

One entry per phase or feature, oldest first. Moved here from README.md when the final README
replaced the per-phase one (phase 13).

- **Phase 0**: PlatformIO ESP-IDF scaffold, board pin map, e-paper driver, test pattern.
- **Phase 1a (foundation)**: NVS enlarged to 192 KB at the end of flash; e-paper driver split
  into one-time bus init and a per-refresh power-on/wake/refresh/sleep/power-off cycle
  (`epd_show`); frame buffers may live in PSRAM; sdkconfig prepared for later phases
  (24 sockets, httpd WebSocket, mbedTLS and Wi-Fi/lwIP buffers in PSRAM, FATFS long names).
- **Phase 1**: `gfx` with Waveshare fonts and glyphs; `sys_info` battery %; `display_svc`
  with toolbar, placeholder image area, status screen and redraw policy; PWR short press
  toggles the status screen.
- **Phase 2**: `sensors` with the SHTC3 on the shared I2C bus: 10 s sampling cache,
  unavailable after 3 misses, 1-minute averages for 24 h in PSRAM, calibration offsets in
  NVS, ID register. Display: the stored frame hash is cleared before each refresh, so an
  error or reset mid-refresh leads to a redraw instead of a stale "already shown".
- **Phase 3**: `wifi_manager` ported from `esp32_mcp` (P4/esp_hosted removed, open soft-AP
  `SimStation-154G-XXXX`, both netifs created at boot, retry from the fallback, fallback also
  after a lost link); `net_services` with hostname, mDNS, SNTP and the PCF85063 RTC; display
  holds automatic redraws while Wi-Fi settles and shows the status screen in soft-AP mode;
  BOOT held 5 s after power-on forgets Wi-Fi.
- **Phase 4**: `http_server` on 8080 with a route registration API; `web_ui` single-page app
  (Status and Wi-Fi tabs, placeholders for the rest), gzipped at build time; `device_api`
  with the status, Wi-Fi, sensor, display and reboot REST endpoints.
- **Phase 5**: `mcp_server` ported from `esp32_mcp` (own httpd and `cmd_queue` replaced by
  `/mcp` routes on the shared server and a mutex, 1 MB body cap); `mcp_tools` with 11 tools.
- **Time zone and NTP**: Europe/Bucharest local time (POSIX TZ in NVS, `/api/time`, MCP
  `time_configure`), RTC conversion made time-zone independent (UTC), SNTP resync on every
  station reconnect and hourly, RTC drift logged at each sync.
- **Phase 1: PWR long press powers off**: `power` component (shutdown hooks in `board`,
  power-off page, battery latch release, deep sleep with PWR wake on USB), REST
  `POST /api/power/off`, MCP `power_off`, web Power card button; long press is now 3 s; the
  display restores the previous screen after a power cycle.
- **Phase 6: SD card**: `sd_service` (mount at boot and on demand, CMD13 probe and auto-mount,
  card info, path normalisation, FATFS file I/O, busy locks, insert/remove events, standard
  folders, unmount in the shutdown hook); `/api/sd` REST with streamed up/downloads in two
  async workers (Range, 100-continue, atomic replace); SD card tab; MCP `sd_*` tools; Wi-Fi
  power save off during transfers; lwIP 32 sockets and 64 KB TCP windows, larger Wi-Fi A-MPDU
  windows.
- **Phase 7: FTP**: `ftp_server` (passive PASV/EPSV on 50000-50009, 2 sessions, Unix LIST,
  MLSD/MLST, REST resume for RETR and STOR, APPE, rename, mkdir/rmdir, ABOR, idle timeout,
  read-only mode, busy files, NVS settings); `GET/POST /api/ftp`; MCP `ftp_status`,
  `ftp_configure`; Services card on the SD card tab; socket budget raised to 32.
- **Memory: PSRAM-first buffers + internal RAM tuning**: PSRAM stacks for the HTTP transfer
  workers, FTP listener, SD probe and `sys_info`; the SD bounce buffer only while files are
  open; Wi-Fi RX block-ack window 16, Wi-Fi code in flash, `malloc` of 4 KB and more from
  PSRAM, httpd stack 7 KB; `GET /api/sys/memory` (heaps and task stacks).
- **Fixes**: power-off keeps the SD card unmounted (the probe used to remount it during the
  power-off page) and waits up to 5 s for open files, whose I/O then fails, to be closed and
  flushed; FTP idle timeout counted from the end of a transfer; sensors task 4 KB and system
  event task 3 KB (both had under 1 KB free); 16 Wi-Fi static RX buffers again.
- **Version label**: the firmware version is `git describe` of the tree it was built from,
  recomputed on every build (`tools/fw_version.py`); it used to stay at the last CMake
  configure.
- **MCP: 2 MB request limit, 3 MB in flight**: 413 with a JSON-RPC error naming the limit,
  503 "device memory busy, retry" when the 3 MB budget is used; requests over 32 KB are
  received in an HTTP worker and run in a new `mcp` task (web app stays responsive); refused
  bodies are drained so clients see the reply; 128 Wi-Fi dynamic RX buffers (two concurrent
  uploads no longer stall).
- **Phase 8: image_codec**: JPEG (`esp_new_jpeg`, baseline, decoder scaling 1/2-1/8), PNG
  (`libpng`, PSRAM), BMP; crop, box filter, bilinear, rotation, letterbox, Floyd-Steinberg /
  nearest colour to the 4-colour palette, 2bpp; PNG encoder; JPEG working buffers and code
  moved out of internal RAM.
- **Phase 8: display image + preview + busy lock**: `display_svc` image area (file, colour or
  placeholder, saved in NVS, decoded again at boot without a redraw if unchanged, "image
  missing" note), image task with PSRAM stack, dry-run and screen previews as PNG, drawing,
  clear, busy lock on the shown file; `sd_service` locks also match 8.3 aliases.
- **Phase 8: display MCP/REST tools**: `POST /api/display/image` (card path, or raw upload saved
  to `/images/`), `GET /api/display/preview`, `POST /api/display/clear`, `POST /api/display/draw`,
  richer `GET /api/display`; MCP `display_set_image`, `display_get_image`, `display_draw`,
  `display_clear`.
- **Phase 8: Screen tab**: upload (re-encoded to a baseline JPEG of at most 800 px in the
  browser) or pick from the card, rotate/fit/dither with a live device-rendered preview, apply,
  clear, status screen; screen thumbnail on the Status tab; "show on the e-paper" in the SD
  browser.
- **Phase 12: merge http_sim core**: the HTTP(S) simulator component and its host tests from
  `feat/http-sim-core`.
- **Phase 12: HTTP(S) simulator wired in (80/443, REST, MCP)**: `http_sim` started after the
  network is up; `/api/sim/http/...` REST and ten `http_sim_*` MCP tools; HTTPS with
  `CONFIG_ESP_HTTPS_SERVER_ENABLE`; the device certificate waits for an IP (SAN); LRU purge
  replaced by an idle-session reaper (no spinning, no resets while every session is busy);
  socket count in `/api/sys/memory`; SD bounce buffer allocated on the first PSRAM I/O; socket
  table corrected (esp_http_server uses 3 sockets of its own).
- **Phase 12: Simulation tab (HTTP)**: profile, listeners and counters, TLS details, route
  table editor (add, edit, move, delete, save, discard, conflict handling), test a request;
  a separate SNMP-datasets placeholder section for Phase 11.
- **Web UI: consistent flex/grid alignment**: layout primitives and control-height token in
  `app.css`, applied to every tab (calibration form, Wi-Fi forms and scan rows, SD file table and
  Services card, Screen options, Simulation tab); `[hidden]` now always hides (the Screen tab
  showed an empty preview box).
- **Web UI: Status cards in 3 columns, Simulation HTTP card alignment**: CSS-columns card
  layout on every tab (3 on Status), page width 1180 px; the Simulated site card has the
  profile label on its own line above select + Activate, HTTP/HTTPS port rows as a small grid
  with narrow inputs and Apply on its own row, listener URLs on their own line, warnings small
  and wrapped at `/`; label/value lists wrap long values only when they do not fit.
- **Phase 9: audio** (integration branch `int/audio`): `audio_svc` started after the SD
  service; REST `/api/audio/*` and the live-listen WebSocket; MCP audio tools; Audio tab;
  alert hooks (MCP call hook in `mcp_server`, low-battery callback in `sys_info`, SD and Wi-Fi
  listeners in `main.c`). Not yet run on the board.
- **Phase 9: SD event listeners 4 -> 8**: `http_sim`, `audio_svc` and `main.c` (SD beeps) use 3
  slots; room for `snmp_sim` and later listeners.
- **Phase 9: no Wi-Fi beep at boot**: the "Wi-Fi connected" alert skips the first connection
  after boot (it beeped at every power-up); reconnects and "Wi-Fi lost" still beep. README
  marks the audio features as implemented but not yet verified on the device.
- **Phase 9: live listen starts again**: ESP-IDF 5.5 no longer calls a WebSocket URI handler
  for the handshake, so the live session never opened (socket connected, no frames). It now
  starts in the post-handshake callback (`CONFIG_HTTPD_WS_POST_HANDSHAKE_CB_SUPPORT`). The
  live socket sends without blocking, with a 500 ms deadline per write; a failed send drops the
  session without a close frame, so a listener that stops reading holds the server task for
  about 1 s at most (it was up to 10 s: the server's send timeout).
- **Phase 9: audio file I/O through a 4 KB internal staging buffer** (`audio_svc/port_idf.c`):
  recording and playback no longer allocate sd_service's 16 KB bounce buffer. Internal RAM
  under audio load: minimum 100.3 KB (was 88.6 KB), largest block 61 KB (was 35 KB).
- **Phase 9: live-listen ring 240 ms -> 1 s (PSRAM)**: live frames are sent from the web
  server task, so a slow request (a long recordings listing) used to drop frames on the
  device (41 of 2011 in 20 s under web load). With the 32 KB ring: 0 dropped, 15,940
  samples/s; the page still trims its own buffer above 600 ms, so latency does not grow.
- **Phase 9: no start-up click in recordings; amplifier pins logged**: each microphone open
  began with a full-scale step (0 dBFS, 92 clipped samples) that decayed over about 250 ms
  into every recording and the live stream; the first 250 ms after an input open are now
  dropped (recordings start at the room's noise floor, about -60 dBFS RMS at 30 dB gain). The
  log shows the driven levels of PA_CTRL (GPIO46) and the codec rail (GPIO42) whenever the
  output or input opens and when the output closes.
- **Phase 9: recorder card-time log; no modem sleep while listening**: at the end of each
  recording the log gives the bytes written, the card time, the slowest write and the ring
  peak (44.1 kHz: 457 KB/s of card time against 88 KB/s needed, slowest write 19 ms, ring
  peak 2 of 256 KB, 0 overruns). A live-listen session holds Wi-Fi power save off
  (`wifi_manager_perf_hold()`), as transfers do.
- **Phase 9: audio device test fixed and extended** (`test/device/audio/`): playback speed
  from the `elapsed_ms` slope (the wall-time check counted codec power-up and polling), a
  1.41 MB (1.88 MB base64) MCP `audio_play`, live-listen latency growth, a `stall` test (a
  listener that stops reading, during a 44.1 kHz recording), and gap limits that fit the 1 s
  device ring.
- **Phase 9: recordings list columns line up; audio checklist**: each list row is its own
  grid, and the actions column was `max-content`, so the header (no buttons) and the rows had
  different column positions; it is now a fixed width. `docs/audio-checklist.md` lists what
  was verified on the device and what still needs listening, with the knobs to turn.
- **Phase 13: core hardening** (merge of `fix/core-hardening`, details in
  [docs/hardening/fixes-core.md](docs/hardening/fixes-core.md)), checked on the device with
  `test/device/hardening/core_checks.py --slow` (all pass) and by hand:
  - REST and MCP refuse JSON nested deeper than 16 levels (400; MCP -32600) instead of
    overflowing the server stack;
  - FTP status polling during connect storms no longer reads a placeholder session pointer;
  - a client that stops reading a download is dropped after about 30 s (HTTP; the transfer
    worker is free again) or about 60 s (FTP, `426`; about 30 s since the follow-up below),
    instead of holding the worker forever;
  - an inline MCP request waits at most 2 s for a running one, then gets 503 and JSON-RPC
    **-32000** "device busy" (was -32603 after up to 20 s);
  - display routes and tools wait at most 30 s for other image jobs (then 503 with
    `Retry-After`);
  - REST and MCP request bodies have a whole-body deadline (30 s + 1 s per 2 KB);
  - static `.bss` in PSRAM (about 24 KB more internal RAM, see Memory) and Wi-Fi scan
    buffers from PSRAM.
- **Phase 13: soak harness and hardening docs** (merge of `prep/hardening`, no firmware
  change): `test/device/soak/soak.py` runs every service at once for hours and writes a report
  (errors, p50/p95 latencies, heap and PSRAM trend with a leak fit, task stacks, reboots);
  `tools/cleanup_worktrees.sh`; `docs/hardening/audit.md`. A 10-minute smoke run on the device
  (`python3 soak.py run --host <ip> --quick 10m`) passed with 0 errors in 642 operations,
  internal heap minimum 110.0 KB and teardown restoring the screen and removing its files; see
  [docs/hardening/soak-notes.md](docs/hardening/soak-notes.md). Requests on 8080 often take
  about 0.6 s because of Wi-Fi modem sleep (about 200 ms per round trip), not load.
- **Phase 13: soak follow-ups**:
  - Wi-Fi power save is off on USB power and `WIFI_PS_MIN_MODEM` on battery, switched at
    runtime when the battery task's USB flag changes; transfer and live-listen holds still
    turn it off on battery.
    `/api/status` shows the mode (`wifi.station.power_save`). On USB, 8080 p95 latency for a
    small GET went from 640 ms to 23 ms;
  - FTP drops a peer that stops reading after about 30 s (under 4 KB sent in 30 s; it was
    about 61 s, because a partial send restarted the timer);
  - port 8080 honours `Connection: close` (header in the response, socket closed after it;
    the HTTP simulator on 80/443 is a separate server, unchanged);
  - more stack for `sys_info` and the FTP listener (+1 KB each, PSRAM) and the IPC tasks
    (+512 B each, internal).
- **Phases 10 and 11: SNMP agent and simulation wired in** (branch `int/snmp`): build-wide
  `MIB2_STATS=1`, `CONFIG_LWIP_STATS`, `CONFIG_MBEDTLS_DES_C`; `snmp_agent` started from
  `main.c` with the screen-image hook; `snmp_sim` on `/sdcard/snmp` as the agent's dataset
  resolver, SD insert/remove events; `sd_service` write hooks (FTP, REST and MCP writers of
  `/snmp` follow the simulator's upload protocol); REST `/api/snmp*` (trap sends in an async
  worker) and `/api/sim/snmp*`; 16 MCP tools; SNMP tab and the SNMP section of the Simulation
  tab; `build_web.py` bundles `web/css/*.css`.
- **Phases 10 and 11: merged with main (audio, HTTP(S) simulator)**: the SNMP tab uses the
  shared `app.css` card columns (3 like Status and Audio) and primitives; `ssAudioState` reports
  the audio service (idle, recording, playing, paused); a trap or inform that reached a receiver
  plays the `trap_sent` alert beep (REST and MCP). Host test tools moved to `~/epd_tools/snmp`.
- **Phases 10 and 11: hardening (audit)**: traps and informs run as jobs in the agent's
  `snmp_trap` task, REST and MCP wait at most 5 s and return the job (`GET /api/snmp/trap?job=`,
  MCP `snmp_trap_status`), no lock is held across inform waits, one call takes at most 60 s;
  uploads to `/snmp` never wait for an index build; `interfaces`/`entities` arrays capped and the
  config written to NVS once per request, only when changed; v3 key derivation checks every
  step (no wrong key is ever cached or saved); dataset walks stop at about 256 KB per page; REST
  dataset saves run in an HTTP worker.
- **Phases 10 and 11: security (esp32SnmpEmulator review)**: patched lwIP `snmp_msg.c` (v3
  msgAuthenticationParameters stack overflow, 32-byte user names), fail-closed request
  pre-parse bound to lwIP's own parse (no access through malformed frames, 0x84 lengths,
  decoy security parameters or placeholder communities), v3 engine ID + user name at most 30
  bytes (usmUserTable stack overflow), bounded value reads and strict OID parsing; host
  malformed-frame, ASan lwIP and differential tests; device test `13_malformed.py`.
- **Web UI: action buttons never squeeze (SNMP users and all tables)**: the shared `.acts` rule
  gave every action button a fixed 28 px width (meant for icon buttons), so text buttons
  (Edit, Password, Delete, Browse, Info, Remove) overflowed into each other. Action buttons now
  size to their label (min-width only, no wrap); one-glyph buttons are `.ico` (square, with a
  title); `.ph` is an invisible placeholder, so a noauth user's Edit and Delete line up with the
  other rows. The SNMP and Simulation lists are one grid with subgrid rows, so the action column
  is `max-content` and lines up across rows. New shared `.row-editor` grid for dynamic rows: the
  trap card's varbind rows (OID, live or literal, value, Remove) and receiver rows (host, port,
  version) no longer clip or overflow, and stack below 560 px with the button on its own line.
  Checked in Chrome at 1280 and 400 px on the SNMP, Simulation, SD card, Audio, Wi-Fi, Status and
  Screen tabs, also with the views opened by clicks (add user and password forms, a v3
  receiver, a trap result list, 100 OID browser rows, the HTTP route editor): no clipped or
  overlapping action cells, no page-wide horizontal scroll, no console errors (the HTTP routes table keeps its own horizontal scroll box below 700 px, as before).
- **Phases 10 and 11: merged into main and verified on the device** (`int/snmp` at `ac7e296`,
  with the audit and security fixes; patched lwIP `snmp_msg.c` built, `sa_lwip_request_check`
  linked): `13_malformed.py` and `01`-`12` all pass (see the SNMP sections). Fixes from the
  device run: interface counters counted by netif wrappers (they were always 0); v3 informs
  re-key on `unknownEngineID` from a restarted receiver; datasets index on FATFS (`stat()`
  instead of `fstat()`); patched lwIP `snmp_core.c` (GETNEXT past the end of a dataset hung the
  agent); the SNMP tab's cards flow in the shared columns; device test scripts fixed where they
  had only been run against mocks (MIB names, display hints, the 8-user limit, the eaton
  recording's system group, 201 for PUT, a `wait` that waited for snmptrapd).
- **Socket check (Connection: close on 8080)**: 1000 short requests at 45-56 per second (the
  device closes first, so each leaves a TIME_WAIT PCB for 2 x 60 s), during a dataset walk: 0
  errors, p99 155-350 ms, internal heap flat. Far more connections than the 24 TCP PCBs within
  one TIME_WAIT period still succeeded, so TIME_WAIT did not block new connections (the count
  of TIME_WAIT PCBs is not visible in `/api/sys/memory`); `TCP_MSL` stays at 60 s.
- **SNMP leftovers (branch `fix/snmp-leftovers`, merged in 38d2009, verified on the device)**:
  - trap jobs allocate nothing in internal RAM after boot (lead for the 90 to 80 KB largest
    block drop after one trap): the `snmp_trap` worker, its signals, the trap mutex and one
    UDP socket are created at boot; key derivation contexts and dataset-file stdio buffers
    (now 4 KB in PSRAM) moved out of internal RAM (`test/host/snmp_agent/test_alloc.c`: 0 internal allocations in
    20 jobs after warm-up);
  - MCP `snmp_sim_save` runs in the simulator's worker (answers `"saving": true` after 1.5 s);
  - audit L7, L8, L9, L12, L13, M13: NVS writes outside the agent lock, big locals and blobs in
    PSRAM, fixed MIB modules in flash, checked JSON parents, GETBULK max 50 repetitions, a
    512 KB budget for all dataset edits;
  - the SNMP MCP tools never return an empty tool result (the empty answer seen in an
    `08_traps` run was a TCP connect timeout: the request never reached the device).
- **Phase 13: unused lwIP statistics groups off (upload regression)**: `CONFIG_LWIP_STATS`
  (needed for MIB2_STATS) enabled every lwIP statistics group, each an increment in PSRAM per
  packet; only the `mib2` group is read by the SNMP MIBs, so the others are disabled build-wide
  (`LINK_STATS=0`, `TCP_STATS=0`, ... in the root `CMakeLists.txt`; clean build). Interleaved
  upload runs: 8 % below the pre-SNMP firmware before, about 5 % (PUT) and 2 % (STOR) below
  after, within the link's run-to-run spread; see Memory.
- **Phase 13: MCP never answers a request with a bare 202**: when the reply, or the error
  object built for it, cannot be allocated, `mcp_rpc_handle()` returns a static JSON-RPC error
  (`-32603` "out of memory", no allocation), and the transport-level error path sends the same
  static body instead of an empty one. Notifications and client responses still get an empty
  `202`; requests, invalid messages and parse errors always get a JSON body (checked with curl:
  notification 202/0 B, response 202/0 B, ping 200, bad JSON `-32700`, `42` `-32600`, mixed batch
  answers only the request). The out-of-memory branch itself was reviewed, not provoked.
- **Phase 13: `test/device/snmp/mcp.py` prints undecodable answers**: a body that is not JSON
  (for example an empty 202) is printed as `{"bad_json", "http_status", "body"}` instead of a
  Python traceback, so the callers' FAIL lines show what came back.
- **Phase 13: `fix/snmp-leftovers` verified on the device** (firmware e1a2cd0):
  - fragmentation: idle internal largest block 88064 B after boot; 10 v2c traps with the
    `trap_sent` alert off, 10 with it on, and one trap with dataset varbinds: still 88064 B
    (free memory within 0.4 KB, +9 blocks). Before the branch one trap job and its beep took it
    from 90 to 80 KB;
  - `13_malformed.py` 34/34, `01_users.sh` 11/11, `04_readonly.sh` 14/14 (without the
    optional reboot), `08_traps.sh` 21/21, `09_datasets.sh` 31/31, `11_live_edit.sh` 24/24;
    `02_v2c.sh` 18/18 and `05_hc_counters.sh` 3/3 with the statistics groups off (MIB-II
    `ipInReceives`, `tcpInSegs`, `udpInDatagrams` count);
  - MCP `snmp_sim_save` of the largest dataset (`linux-netsnmp`, 3710 OIDs, 242 KB) after an
    edit: answered in 0.93 s with the save done, `/api/status` polled every 200 ms meanwhile
    (slowest 0.81 s); stack minimum `snmp_sim` 4.2 KB free of 8 KB, `snmp_agent` 3.9 KB,
    `snmp_trap` 7.2 KB (all PSRAM);
  - GETBULK with max-repetitions 200 answers 50 rows;
  - dataset index time with the PSRAM stdio buffers against the f960a33 simulator, same card:
    `linux-netsnmp` 253 / 385 ms, `winxp-netsnmp` 125 / 202 ms, `linux-full-walk` 187 / 306 ms;
    full bulk walks 3.7 / 4.5 s, 2.2 / 2.1 s, 4.1 / 3.8 s (not slower within the link's spread).
- **Phase 13: soak and wrap-up**: 1.89 h soak at the default rates on e1a2cd0: PASS, 2769
  operations, 1 error (an MCP request that never connected: TIME_WAIT source-port reuse,
  reproduced with `test/device/hardening/twreuse.py`, documented as a limitation), no leak
  trend; demo set left on the card (test users, strings, big files and recordings removed);
  final README (merged from `docs/hardening/README.final.md`); all user checks (audio by ear,
  panel colours, FTP desktop clients, SD pull and reinsert, battery power save, PWR off on
  battery) passed on 2026-12-22.
- **Phase 13: TIME_WAIT shortened (built, pending device verification)**:
  `CONFIG_LWIP_TCP_MSL=2000` (was 60000), so a server-closed connection stays in TIME_WAIT
  4 s instead of 120 s on 8080, 80/443 and FTP. A client that reuses a source port in TIME_WAIT
  gets an ACK instead of a SYN-ACK and its RST is ignored (RFC 1337; this lwIP has no TIME_WAIT
  recycling on a new SYN), so its connect hung until TIME_WAIT ended (re-checked on e1a2cd0
  with `twreuse.py`: timeout); with 4 s it completes on the next SYN retry. No linger or
  close-path change (graceful close kept; no RST on close). Clean build, 0 warnings; not yet
  flashed: the verification steps are in
  [hardening/soak-notes.md](hardening/soak-notes.md).
- **Phase 14.1: board profiles**: board support split into self-contained profiles
  `boards/epaper154g/` and `boards/geek/` (`board.h` with pins, capabilities and budgets,
  `sdkconfig.defaults`, `partitions.csv`, notes), one PlatformIO env per profile
  (`-DSIMSTATION_BOARD=<profile>`, layered `SDKCONFIG_DEFAULTS`, by-id upload ports so an env
  can only flash its own board), `board_api.h` with `board_caps()`. Display split into a
  frame-format-neutral `gfx` (2bpp e-paper or RGB565) and two backends (`epd_1in54g`,
  new `lcd_st7789`); `image_codec` writes RGB565 without dithering on LCD boards and encodes
  RGB PNG previews; `audio_stub.c` for boards without audio; REST/MCP/web gating with one
  "not available on this board" text; ENTITY-MIB rows per board; `ssAudioState`
  `notAvailable(6)`. E-paper env: same sdkconfig (only the partition-file path changed),
  0 warnings.
- **Phase 14.2: GEEK verification and budgets**: http_sim frees the PEM pair when the TLS
  identity fails (PSRAM leak on every 5 s HTTPS retry; host test added). GEEK PSRAM budgets
  after a 97 KB low with a 12 MP JPEG:
  - JPEG input 384 KB and 8 MP, decoded to RGB565.
  - The preview frame exists only while a preview is encoded.
  - MCP requests 256 KB, `sd_read` 64 KB per call.
  - SNMP-sim index 384 KB, cache 64 KB, overlays 128 KB.
  - Worst case measured: 584 KB of PSRAM free.

  Device tests are board-aware (`soak.py` reads `board.features`; SNMP 02/03/09), and the GEEK
  scripts are in `test/device/geek/`. On the GEEK: SNMP 01-04 and 13 pass, core checks 12/12,
  the TF card passes (50 MB REST/FTP with sha256, MCP chunked, remount), images, HTTP(S) and a
  10-minute soak pass. The TIME_WAIT fix is verified on the GEEK (a reused port connects after
  4-6 s, 127 s before).
- **Phase 14.3: GEEK shared PSRAM budget**: a combined case (a large SNMP dataset walked, the
  largest JPEG and MCP writes at once) left 67 KB of PSRAM. Now:
  - The board has a shared budget of 820 KB: an image job reserves 680 KB (and waits for it),
    and an MCP request reserves 2 x its body (or gets 503).
  - JPEG input 256 KB; box filter to at most the target size.
  - MCP 192 KB per request; SNMP-sim index 192 KB.
  - Interlaced PNG 0.1 MP.
  - No RTC drift or RTC warning without an RTC; LCD wording in the web app.

  Worst case 502 KB free (combined), at least 768 KB free for single operations. E-paper: no
  budget (unlimited), 0 warnings.
- **Phase 14.4: review fixes**:
  - Audio resampler overflow: a WAV below about 2.4 kHz (au_wav accepts 1000 Hz) resampled to
    16 kHz wrote past the 6920-sample resample buffer. `au_rs_process()` now takes the output
    capacity and never writes past it, and `au_src_read()` resamples each decoded block in
    pieces that fit (`au_rs_max_in()`). Host test `source low rates` (1000, 2000, 6000 and
    8000 Hz WAVs; ASan reported the overflow before the fix).
  - MCP `sensor_set_calibration` with one offset read the other from the current calibration
    without checking it exists (NULL dereference when `calibration` or a field is missing, for
    example out of memory). It now answers a tool error asking for both offsets. On the GEEK the
    tool is the "not available on this board" wrapper, so the handler is not reached there.
  - Wi-Fi scan: a second scan request while one ran bumped the scan generation, so the first
    caller timed out (504 after 15 s); the semaphore was created lazily without a lock. Now the
    semaphores are created once in `device_api_init()` (from `device_api_register_rest()`), one
    scan runs at a time, and a caller that arrives while a scan runs waits for it and gets the
    same results (`"shared": true`). 409 only when the Wi-Fi manager itself is busy.
  - `wifi_manager_rssi()` took the manager mutex without checking that the manager had started
    (NULL mutex); it now returns 0 (not connected) until `wifi_manager_start()` has run.
  - SNMP: MCP `snmp_add_user` / `snmp_update_user` zero `auth_pass` / `priv_pass` in the parsed
    arguments after key derivation, like the REST path. snmpOutTraps (RFC 3418: Trap PDUs
    generated) counts once per notification and receiver: v3 engine discovery probes (Get
    PDUs), inform retransmissions and the resends after a notInTimeWindow / unknownEngineID
    report are no longer counted. snmpEngineTime comes from the 64-bit uptime (it wrapped with
    the 32-bit centisecond sysUpTime after 497 days); at 2^31-1 s snmpEngineBoots is incremented
    (RAM only) and the time restarts at 0 (RFC 3414 2.2.2), the same for traps and lwIP. The
    Wi-Fi RSSI sensor row reports entPhySensorType other(1) with units "dBm": RFC 3433 has no
    dBm(14) (only vendor MIBs do). `snmp_get_config` no longer claims 18 entity rows. Host
    tests: engine time past the 497-day wrap and at the RFC maximum, snmpOutTraps for a v2c
    inform with retries (1) and a v3 inform whose discovery fails (0), RSSI type other(1).
    Pending: build + test on the device.
  - Display wording on the GEEK: the MCP image results said "200x200 PNG ... 4 colours", the
    `display_set_image` error and description "up to about 1.5 MB", and the REST/MCP job note
    "refresh takes about 20 s". Sizes now come from board.h (`BOARD_DISP_W/H`,
    `BOARD_TOOLBAR_H`, new `BOARD_IMG_AREA_H` and `BOARD_REFRESH_S`) and `board_caps()`; the
    base64 limit is computed (`CONFIG_MCP_MAX_BODY_KB` x 3/4, capped by
    `BOARD_IMG_MAX_FILE_BYTES`: 144 KB on the GEEK, 1536 KB on the e-paper board). The board
    JSON has `display.refresh_s`; the web app's SD and Screen toasts use it instead of "~20 s".
    Pending: build + test on the device.
  - `lcd_init()` (ST7789, GEEK) releases everything it created on a failure (panel, panel IO,
    SPI bus, semaphores, DMA strip) and publishes the panel handle only on success, so a later
    call starts clean. Pending: build + test on the device.
  - `image_codec_render()` reported an out-of-range image area row as "rotate must be ...";
    it now says "image area row N out of range (0..M)". Pending: build + test.
  - `audio_stub.c` (boards without audio): `audio_svc_play_buffer()` now frees the buffer it
    takes ownership of, and `audio_svc_buffer_free()` frees what it is given, as in
    `audio_svc.c`. Pending: build + test.
  - `mcp_sd.c` includes `board.h` directly for `BOARD_PSRAM_SMALL` (it relied on indirect
    headers) and stops the build if the profile does not define it. Pending: build + test.
  - Docs: the audio live ring is 32 KB (about 1 s), not 8 KB (`components/audio_svc/INTEGRATION.md`,
    `docs/integration/int-audio.md`).
  - **Pending: build + test** for all of 14.4 after the resampler fix: build both envs
    (0 warnings), host tests, flash the GEEK, device checks and a 10-minute soak.

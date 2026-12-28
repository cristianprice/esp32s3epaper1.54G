# SimStation-154G

Firmware that turns a [Waveshare ESP32-S3-ePaper-1.54G](https://docs.waveshare.com/ESP32-S3-ePaper-1.54G)
board (and, from the same code, a [Waveshare ESP32-S3-GEEK](https://www.waveshare.com/wiki/ESP32-S3-GEEK);
see [Boards](#boards)) into a small lab device. It is a **network test station**: it answers SNMP v2c/v3 as a real
agent and can impersonate other SNMP agents and HTTP(S) devices from files on its SD card. It
also has a 4-colour e-paper screen for images, a temperature and humidity sensor, a microphone
and speaker, an FTP server for the card, and a web app, REST API and MCP server for remote control.

PlatformIO + ESP-IDF 5.5, C, one component per subsystem. Apache-2.0.

> **No authentication anywhere, by design.** The web app, REST, MCP, FTP and the soft-AP are
> open to anyone who can reach the device. Use it on a trusted network only.

## Contents

- [Boards](#boards)
- [Features and status](#features-and-status)
- [First boot](#first-boot)
- [Ports and URLs](#ports-and-urls)
- [Web app](#web-app)
- [REST API](#rest-api)
- [MCP server](#mcp-server)
- [SNMP agent](#snmp-agent)
- [SNMP simulation](#snmp-simulation)
- [HTTP(S) simulation](#https-simulation)
- [SD card](#sd-card) and [FTP](#ftp)
- [Audio](#audio)
- [Display and images](#display-and-images)
- [Power, Wi-Fi power save and buttons](#power-wi-fi-power-save-and-buttons)
- [Time, NTP and RTC](#time-ntp-and-rtc)
- [Sensors](#sensors)
- [Memory and socket budget](#memory-and-socket-budget)
- [Verification](#verification)
- [Demo set on the device](#demo-set-on-the-device)
- [Known limitations](#known-limitations)
- [Building and flashing](#building-and-flashing)
- [Project layout](#project-layout)
- [Troubleshooting](#troubleshooting)
- [Changes](#changes)
- [License](#license)

## Boards

One codebase builds for two boards. Each board is a profile in `boards/<profile>/` (pins and
capabilities in `board.h`, plus `sdkconfig.defaults`, `partitions.csv` and hardware notes), and
`platformio.ini` has one env per profile. [boards/README.md](boards/README.md) explains the
layout and how to add a board.

| Profile | Env | Board | Soft-AP / hostname |
|---|---|---|---|
| [`epaper154g`](boards/epaper154g/README.md) | `esp32s3epaper154g` | Waveshare ESP32-S3-ePaper-1.54G: 8 MB flash, 8 MB octal PSRAM | `SimStation-154G-XXXX` / `simstation-154g` |
| [`geek`](boards/geek/README.md) | `esp32s3geek` | Waveshare ESP32-S3-GEEK: 16 MB flash, 2 MB quad PSRAM | `SimStation-GEEK-XXXX` / `simstation-geek` |

Both boards have the same REST, MCP, web and SNMP surface. Hardware a board lacks is reported,
not hidden:
- `/api/status` and MCP `device_info` carry a `board` object, whose `board.features` map says
  what the board has.
- Missing features answer `501 {"error":"not available on this board"}` (REST), or a tool error
  with the same text (MCP; the tools stay listed, described as not available).
- The web app shows a "not available on this board" card in their place.
- ENTITY-MIB lists only the hardware that exists.

| Feature | ESP32-S3-ePaper-1.54G | ESP32-S3-GEEK |
|---|---|---|
| Display | 1.54" e-paper 200x200, 4 colours, dithered; refresh about 20 s, rate-limited | 1.14" ST7789 LCD 240x135, full RGB565 colour, no dithering, instant updates |
| Toolbar / status screen | Wi-Fi + IP, battery or USB; PWR toggles the status screen | Wi-Fi + IP, USB; BOOT (short press) toggles the status screen |
| Image area | 200x190 | 240x119 |
| TF card | SDMMC 1-bit (CLK 39, CMD 41, D0 40) | SDMMC 1-bit on the vendor's SPI lines (CLK 36, CMD 35, D0 37, D3 34 held high) |
| FTP, HTTP(S) simulation, SNMP agent and simulation, web, REST, MCP | yes | yes (HTTPS: 1 session; MCP requests up to 192 KB) |
| Audio (record, play, live listen, beeps) | yes | not available |
| Temperature / humidity (SHTC3) | yes | not available |
| RTC (PCF85063) | yes | not available: time from NTP only |
| Battery, power off | yes | not available (USB powered) |
| ENTITY-MIB rows | 18 (chassis ... battery, sensors) | chassis, ESP32-S3R2, CPU, Wi-Fi radio, LCD, TF slot, SD card, Wi-Fi RSSI sensor, USB-A port |
| ssAudioState | idle / recording / playing / paused | notAvailable(6) |
| PSRAM budgets | JPEG 4 MB in, 50 MP, 2 MB decoded; MCP 2 MB per request; SNMP-sim index 3 MB | JPEG 256 KB in, 8 MP, 256 KB decoded (RGB565); MCP 192 KB per request, `sd_read` 64 KB per call; SNMP-sim index 192 KB, cache 64 KB, overlays 128 KB; an 820 KB shared budget keeps an image decode and a large MCP request from running at once |

Build and flash one board: `pio run -e esp32s3geek -t upload` (or `-e esp32s3epaper154g`). Each
env's upload port is that board's by-id USB serial path, so an env never flashes the other board.

**GEEK verification (2026-12-28, firmware 150c053..82bf4ef).** The scripts are in `test/device/geek/`.

- **Boot:** LCD up in 17 ms per frame. TF card mounted: SDHC 4 GB, SDMMC 1-bit, 40 MHz.
- **Memory, idle:** internal free 184 KB (minimum 131 KB, largest block 104 KB); PSRAM free
  1.42 MB of 1.97 MB.
- **Feature gating:**
  - `/api/audio*`, `/api/sensors*` and `/api/power/off` answer 501.
  - The 15 MCP audio, sensor and power tools are listed as not available and answer tool errors.
  - `/api/audio/live` sends `{"error":"not available on this board"}` and closes.
  - ENTITY-MIB has 9 rows; ENTITY-SENSOR-MIB has the RSSI row only; `ssAudioState` reads 6.
- **SNMP:** 01 11/11, 02 18/18, 03 11/11, 04 14/14, 13_malformed 34/34 (no reboot), 09 with the
  eaton dataset (snmptable through a dataset: skipped, linux-full-walk not loaded).
- **Checks:**
  - `core_checks.py` 12/12, `conn_close.py` passed.
  - `twreuse.py`: a reused client port connects after 4-6 s. That is the TIME_WAIT fix
    (`CONFIG_LWIP_TCP_MSL=2000`) verified on this board; it was 127 s before the fix.
- **TF card** (`geek_sd.py`):
  - CID and the standard folders checked.
  - mkdir, list, rename and delete over REST; a non-empty folder is refused (409); traversal is
    refused (400).
  - 50 MB with sha256 equal: REST PUT 1.2 MB/s, GET 1.39 MB/s; FTP STOR 1.22 MB/s, RETR 1.47 MB/s.
  - MCP `sd_*`: chunked 1 MB `sd_write` and `sd_read`; unmount and remount over REST.
  - A physical pull and reinsert is a user check.
- **Images** (`geek_img.py`):
  - 1600x1200 JPEG 0.44 s; 8 MP JPEG 0.8 s (decoded at 1/8); PNG with alpha 0.5 s; BMP 0.2 s.
  - JPEGs over 256 KB or 8 MP are refused (413); colour drawing works.
  - Previews are 240x135 RGB PNGs.
- **HTTP(S) simulation** (`geek_http.sh`): 8/8, including a 300 KB static file over HTTP and
  HTTPS (TLS handshake 0.38 s).
- **PSRAM worst cases** (`geek_worst.py`):
  - Single operations (the largest JPEG from the card or as a raw body, about 185 KB MCP
    requests, parallel REST and FTP transfers) leave at least 768 KB free.
  - The combined case (linux-full-walk indexed and walked, the largest JPEG and MCP `sd_write`
    chunks at once) leaves 502 KB free. The shared budget refuses MCP requests that do not fit.
  - Before: 97 KB at 150c053 with a 12 MP JPEG; 67 KB in the combined case before the shared
    budget. Minimum internal free 131 KB.
- **Soak:** 10-minute quick soak on 82bf4ef (the final firmware): PASS.
  - 677 operations (REST, MCP, SD, FTP, HTTP and HTTPS, SNMP including a dataset, images),
    0 errors, no reboot.
  - Internal minimum 128 KB; PSRAM minimum since boot 1.26 MB.
  - The same soak on e55d306 also passed.

## Features and status

The table describes the e-paper board; [Boards](#boards) has what differs on the GEEK.

Every feature is verified on the device: by a script or a measurement (see
[Verification](#verification)), and the things only a person can judge (sound, panel colours,
desktop FTP clients, a pulled SD card, the battery side) were checked by the user on
2026-12-22, marked "(checked by user)".

| Area | What it does | Status |
|---|---|---|
| Wi-Fi | Station, or an open soft-AP `SimStation-154G-XXXX` for setup; 20 s fallback; BOOT resets it; mDNS `simstation-154g.local` | verified (lost-link fallback with a real router outage: not tried) |
| Web app | One page on port 8080: Status, Wi-Fi, SD card, Screen, Audio, SNMP and Simulation tabs; works at phone width | verified in Chrome at 1280 and 400 px |
| REST + MCP | Everything the web app does, as JSON REST and as 64 MCP tools for AI agents | verified |
| SNMP agent | v2c and v3 (USM: MD5/SHA, DES/AES), read-only MIB-II, IF-MIB, ENTITY-MIB, ENTITY-SENSOR-MIB and a private MIB; traps and informs on request | verified (`test/device/snmp/01`-`13`) |
| SNMP simulation | Every `.snmprec` / `.walk` file on the card is a simulated agent, selected by community (v2c) or user (v3); live edits | verified |
| HTTP(S) simulation | A simulated web device on ports 80 and 443 from `/sdcard/http/<profile>/`: routes, static files, gzip, TLS | verified |
| SD card | Browse, upload, download from web, REST, MCP and FTP; streamed, any size | verified; physical pull and reinsert (checked by user) |
| FTP | Passive FTP on 21, 2 sessions, resume, read-only mode | verified with `ftplib` and curl; desktop clients (checked by user) |
| E-paper | 200x200, 4 colours (black, white, yellow, red); toolbar with Wi-Fi, IP and battery; JPEG/PNG/BMP images, dithered; drawing; status screen | verified by the device's own preview; panel colours (checked by user) |
| Audio | WAV recorder, WAV/MP3 player, live listen in the browser, alert beeps | verified by measurement and by ear (checked by user), [docs/audio-checklist.md](docs/audio-checklist.md) |
| Sensors | SHTC3 temperature and humidity, 24 h history, calibration; also in SNMP (ENTITY-SENSOR-MIB) | verified |
| Power | Battery % and USB detection; PWR long press powers off (deep sleep on USB); Wi-Fi power save on battery only | verified on USB; battery power save and PWR off on battery (checked by user) |
| Time | Europe/Bucharest by default, PCF85063 RTC in UTC, NTP hourly | verified |

## First boot

1. Power the board (USB-C, or the battery and PWR).
2. With no saved network it starts an **open** soft-AP named `SimStation-154G-XXXX` (`XXXX` = the
   last 4 hex digits of the MAC, for example `SimStation-154G-7438`). The e-paper shows the status
   screen with the SSID and addresses about 15 s after boot.
3. Join that network and open `http://192.168.4.1:8080/`. On the **Wi-Fi** tab, scan, pick your
   network, enter the password and Connect (saved). Or:

       curl -X POST -d '{"ssid":"MyNet","password":"secret123"}' http://192.168.4.1:8080/api/wifi

4. The device joins your network about 1 s later; the e-paper shows the new IP. From then on use
   `http://simstation-154g.local:8080/` (or the IP).

**Station behaviour:** a saved network is joined at boot. Without an IP after 20 s the device falls
back to the open soft-AP for this boot (the saved network is kept). While in that fallback, and
only while nobody is connected to the soft-AP, the station is retried every 5 minutes (the AP is
down for up to 20 s each time). A station link that drops after it was up gets the same 20 s
fallback (not tried with a real router outage).

**Forget Wi-Fi with BOOT:** press and hold BOOT for 5 s within the first 30 s after power-on or
reset. BOOT is a strapping pin: hold it *after* the board has started, or the ROM download mode
starts instead.

**Hostname:** `simstation-154g` (DHCP and mDNS), stored in NVS, changeable on the Wi-Fi tab.
mDNS also advertises `_http._tcp` and `_mcp._tcp` on 8080.

**Interfaces:** the station (`ifIndex` 1, `wlan0`) and the soft-AP (`ifIndex` 2, `ap0`) are
created at boot and only one runs at a time. ESP-IDF re-creates the lwIP netif on every mode
switch, so lwIP's own interface number grows; SNMP never uses it.

## Ports and URLs

| Port | Service | URL |
|---|---|---|
| TCP 8080 | Web app, REST `/api/*`, MCP `/mcp` | `http://simstation-154g.local:8080/` |
| TCP 80 | Simulated HTTP device | `http://<ip>/` |
| TCP 443 | Simulated HTTPS device (self-signed or profile certificate) | `https://<ip>/` |
| TCP 21 (+ 50000-50009) | FTP, passive data ports | `ftp://<ip>/` |
| UDP 161 | SNMP v2c / v3 (real agent and simulated datasets) | `snmpwalk -v2c -c public <ip>` |
| UDP 5353 | mDNS | `simstation-154g.local` |

Outgoing: SNMP traps and informs to the receivers you name (UDP 162 by default), NTP
(`pool.ntp.org`).

## Web app

Open `http://simstation-154g.local:8080/`. One page (gzipped into the firmware) with tabs:

- **Status:** temperature and humidity with a 1 h / 6 h / 24 h chart and calibration; device,
  chip, firmware, uptime and time; network; power and battery; memory; display card with a
  thumbnail of the screen; reboot and power off.
- **Wi-Fi:** connection, scan (click a network to fill its name), connect (saved or until
  reboot), forget, hostname.
- **SD card:** card info, mount/unmount; Services card (FTP on/off, read-only, URL, sessions,
  counters); file browser with breadcrumbs, upload (button or drag and drop, with progress),
  download, open, rename/move, delete, new folder, "show on the e-paper" for images.
- **Screen:** what the panel shows (a PNG rendered by the device); new image from an upload or
  from `/images`, with rotate, fit/fill/stretch and dithering and a live device-rendered
  preview before **Apply**; clear to a colour; status screen on/off. Uploads are re-encoded in
  the browser to a baseline JPEG of at most 800 px first.
- **Audio:** recorder (rate, stop-after, mic gain, level meter), now-playing bar (pause, stop,
  volume), live listen, alert beep settings with a test button, and the recordings (play on
  the device or in the browser, download, rename, delete).
- **SNMP:** agent settings (versions, community, enterprise OID, engine ID), system strings,
  `ifAlias`, entity aliases and asset IDs, v3 users (passwords are never shown), engine, a
  send-trap form (varbinds, receivers, trap or inform, v2c or v3), counters.
- **Simulation:** *SNMP datasets*: list with upload, enable/writable, parse messages,
  re-index; OID browser with live edits, save and discard. *HTTP(S) device*: active profile,
  listeners and counters, TLS identity with "New device certificate", the route table editor
  (add, edit, move, delete, save, discard, conflict handling) and "Test a request".

Cards flow in CSS columns (3, 2 below about 900 px, 1 below about 560 px). Every tab was
checked in Chrome at 1280 and 400 px: no clipped or overlapping controls, no page-wide
horizontal scroll, no console errors. The HTTP route table scrolls inside its own card below
700 px.

## REST API

JSON in and out on port 8080; errors are `{"error": "..."}` with a 4xx/5xx status. Busy answers
are 409 (resource in use) or 503 with `Retry-After` (no worker free): retry them. The station
password and SNMP v3 passwords are never returned. Port 8080 honours `Connection: close`.

| Area | Endpoints |
|---|---|
| System | `GET /api/status`, `GET /api/sys/memory` (`?print=1` logs the heap map), `POST /api/reboot`, `POST /api/power/off` (`{"wake_after_s": n}` optional) |
| Time | `GET /api/time`, `POST /api/time {"tz": "..."}` |
| Wi-Fi | `GET /api/wifi`, `GET /api/wifi/scan`, `POST /api/wifi {"ssid","password","persist"}` or `{"hostname"}`, `DELETE /api/wifi` |
| Sensors | `GET /api/sensors`, `GET /api/sensors/history?minutes=60&points=240`, `POST /api/sensors/calibration {"temp_offset_c","rh_offset_pct"}` |
| Display | `GET /api/display`, `POST /api/display/status {"on"}`, `POST /api/display/image` (JSON `{"path","rotate","fit","dither","dry_run"}` or a raw image body, at most 4 MB), `GET /api/display/preview`, `POST /api/display/clear {"color"}`, `POST /api/display/draw {"ops","dry_run"}` |
| SD card | `GET /api/sd`, `GET /api/sd/list?path=&offset=&limit=`, `GET/PUT/DELETE /api/sd/file?path=` (streamed, any size, `Range`), `POST /api/sd/mkdir`, `POST /api/sd/move`, `POST /api/sd/mount {"mount"}` |
| FTP | `GET /api/ftp`, `POST /api/ftp {"enabled","read_only","pasv_min","pasv_max","idle_timeout_s"}` |
| HTTP sim | `GET /api/sim/http`, `POST /api/sim/http/profile`, `GET/POST/DELETE /api/sim/http/routes`, `POST /api/sim/http/save`, `.../discard`, `.../config`, `GET /api/sim/http/tls`, `POST /api/sim/http/tls/regenerate`, `POST /api/sim/http/test` |
| Audio | `GET /api/audio`, `POST /api/audio/record`, `.../record/stop`, `.../play`, `.../pause`, `.../resume`, `.../stop`, `.../volume`, `.../mic_gain`, `.../beep`, `GET/POST /api/audio/alerts`, `GET /api/audio/recordings`, WebSocket `GET /api/audio/live` |
| SNMP agent | `GET/POST /api/snmp`, `GET/POST/DELETE /api/snmp/users`, `GET /api/snmp/engine`, `POST /api/snmp/trap`, `GET /api/snmp/trap?job=` |
| SNMP sim | `GET /api/sim/snmp`, `GET /api/sim/snmp/{name}`, `GET /api/sim/snmp/{name}/walk`, `POST /api/sim/snmp/{name}/{set,delete,save,discard,reindex,configure}` |

The details of each area are in its section below. Examples:

    curl http://simstation-154g.local:8080/api/status
    curl -T photo.jpg "http://simstation-154g.local:8080/api/sd/file?path=/images/photo.jpg"
    curl -H 'Content-Type: application/json' -d '{"path":"/images/photo.jpg","fit":"fill"}' \
      http://simstation-154g.local:8080/api/display/image
    curl -o screen.png http://simstation-154g.local:8080/api/display/preview

REST and MCP refuse JSON nested deeper than 16 levels, and request bodies have a whole-body
deadline (30 s + 1 s per 2 KB).

## MCP server

`POST http://simstation-154g.local:8080/mcp`: MCP Streamable HTTP, JSON-RPC 2.0, plain JSON
replies (no SSE), stateless, tools only, no authentication. Protocol versions 2025-06-18,
2025-03-26 and 2024-11-05.

```json
{ "mcpServers": { "simstation": { "type": "http", "url": "http://simstation-154g.local:8080/mcp" } } }
```

or `claude mcp add --transport http simstation http://simstation-154g.local:8080/mcp`. Use the IP
if the client cannot resolve `.local` names.

**Limits:** a request may be up to 2 MB (about 1.5 MB of binary as base64); all requests in flight
together 3 MB. Over 2 MB: HTTP 413 with a JSON-RPC error naming the limit; budget in use: 503 +
`Retry-After: 2` and error `-32000` "device memory busy, retry". Larger files go through chunked
`sd_write` or FTP. Requests up to 32 KB run in the web server task; bigger ones in a separate
`mcp` task. Tool calls run one at a time; a call that waits more than 2 s for the one before it
gets 503 and `-32000` "device busy".

**Tools** (64):

| Group | Tools |
|---|---|
| System | `device_info`, `reboot`, `power_off` (`confirm: true`, optional `wake_after_s`), `time_configure` (`tz`) |
| Wi-Fi | `wifi_status`, `wifi_scan`, `wifi_configure` (`ssid`, `password`, `persist`, `hostname`), `wifi_forget` (`confirm: true`) |
| Sensors | `sensor_read`, `sensor_history` (`minutes` 1..1440, `points` 2..120), `sensor_set_calibration` |
| SD card | `sd_info`, `sd_list` (`path`, `offset`, `limit`), `sd_read` (`path`, `offset`, `length` up to 256 KB, `encoding`), `sd_write` (`path`, `data`, `encoding`, `mode` overwrite/create/append), `sd_delete`, `sd_mkdir`, `sd_move` |
| FTP | `ftp_status`, `ftp_configure` |
| Display | `display_status`, `display_set_image` (`path` or base64 `data`, `rotate`, `fit`, `dither`, `dry_run` returns the PNG), `display_get_image`, `display_draw` (`ops`: clear, text, rect, line), `display_clear`, `display_show_status` |
| HTTP sim | `http_sim_status`, `http_sim_select_profile`, `http_sim_list_routes`, `http_sim_set_route`, `http_sim_remove_route`, `http_sim_save`, `http_sim_discard`, `http_sim_configure`, `http_sim_tls_info` (`regenerate`), `http_sim_test` |
| Audio | `audio_status`, `audio_record_start`, `audio_record_stop`, `audio_play` (`path` or base64 `data`, `save_as`), `audio_pause`, `audio_resume`, `audio_stop`, `audio_set_volume` (and `mic_gain_db`), `audio_list_recordings`, `audio_beep`, `audio_set_alerts` |
| SNMP agent | `snmp_get_config`, `snmp_set_config`, `snmp_list_users`, `snmp_add_user`, `snmp_update_user`, `snmp_remove_user`, `snmp_get_engine`, `snmp_send_trap`, `snmp_trap_status` |
| SNMP sim | `snmp_sim_list`, `snmp_sim_info`, `snmp_sim_walk`, `snmp_sim_set`, `snmp_sim_delete`, `snmp_sim_save`, `snmp_sim_discard`, `snmp_sim_configure` |

Quick test:

    curl -s -X POST -H 'Content-Type: application/json' \
      -d '{"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"sensor_read"}}' \
      http://simstation-154g.local:8080/mcp

## SNMP agent

UDP 161. **v2c** with one read community (default `public`) and **v3** (USM, up to 8 users: auth
none/MD5/SHA-96, privacy none/DES/AES-128, access `ro` or `rw`, view `device` or a dataset name).
**v1 is off** (requests are dropped). The agent is **read-only**: every SET on a real object is
answered `notWritable`. Writable strings (`sysName`, `sysContact`, `sysLocation`, `ifAlias`,
`entPhysicalAlias`, `entPhysicalAssetID`) are changed from the web app, REST or MCP
(`snmp_set_config`).

**MIBs:**
- MIB-II: system, ip, icmp, tcp, udp, snmp groups.
- IF-MIB: `ifIndex` 1 = station `wlan0`, 2 = soft-AP `ap0` (stable across mode switches, never
  the lwIP number); `ifOperStatus` follows the connection; 64-bit `ifXTable` counters. ESP-IDF's
  Wi-Fi glue does not count, so the agent counts octets and packets in wrappers around the
  Wi-Fi netifs' receive and send functions.
- ENTITY-MIB: the board, its modules and sensors; the SD card row (index 7) only while a card is
  mounted (`entLastChangeTime` changes on insert/remove).
- ENTITY-SENSOR-MIB: temperature, humidity, battery voltage, RSSI (the same cached values as the
  web app and MCP).
- Private `EPAPER154G-MIB` ([`docs/EPAPER154G-MIB.txt`](docs/EPAPER154G-MIB.txt)), enterprise
  `1.3.6.1.4.1.99999` (a placeholder, configurable): Wi-Fi, storage, FTP, display, audio and
  memory objects.

**v3 details:** passwords are write-only: only keys localized to the engine ID are stored (NVS).
Changing the engine ID marks users `needs_password`. `snmpEngineBoots` counts boots. A user name
plus the engine ID may be at most 30 bytes, so with the automatic 11-byte engine ID a name has
at most 19 characters.

```sh
snmpwalk -v2c -c public simstation-154g.local system
snmptable -v2c -c public -Ci simstation-154g.local IF-MIB::ifXTable
snmptable -v2c -c public -Ci -m +ENTITY-MIB:ENTITY-SENSOR-MIB simstation-154g.local ENTITY-SENSOR-MIB::entPhySensorTable
snmpwalk -v3 -l authPriv -u ops -a SHA -A <auth pass> -x AES -X <priv pass> simstation-154g.local .1.3.6.1.4.1.99999
```

Add a v3 user:

    curl -d '{"name":"ops","auth":"sha","auth_pass":"authpass1","priv":"aes","priv_pass":"privpass1"}' \
      http://simstation-154g.local:8080/api/snmp/users

**Traps and informs** are sent only on request (`POST /api/snmp/trap` or MCP `snmp_send_trap`),
v2c or v3, trap or inform, to 1..50 receivers (paced to 10 notifications/s). `oid` is a
notification OID or `coldStart`, `warmStart`, `linkDown`, `linkUp`, `authenticationFailure`;
up to 30 varbinds by name (`sysName.0`, `ifOperStatus.1`, `entPhySensorValue.12`), from a
simulated `dataset`, or literal values. Informs retry 3 times with a 1 s timeout by default, and
re-key once when a v3 receiver restarted with a new engine ID.

Each request is a **trap job** in the agent's `snmp_trap` task. The call waits at most 5 s
(`wait_ms` 0..5000; MCP 3 s by default) and answers `200` with the result per receiver when the
job is done, else `202` with the job id to poll (`GET /api/snmp/trap?job=`, MCP
`snmp_trap_status`). At most 4 jobs are queued or running (a fifth gets `503`); one job takes at
most 60 s; the last 8 finished jobs are kept. The task, its job table and one UDP socket are
created at boot, so a job allocates nothing in internal RAM. A job that reached at least one receiver plays the
`trap_sent` beep (if that alert is on).

    curl -d '{"oid":"linkUp","varbinds":["ifOperStatus.1"],"receivers":[{"host":"192.168.1.10","version":"v2c","inform":true}]}' \
      http://simstation-154g.local:8080/api/snmp/trap
    curl 'http://simstation-154g.local:8080/api/snmp/trap?job=1'      # after a 202

| REST | Purpose |
|---|---|
| `GET /api/snmp` | `{"config", "counters", "engine"}` |
| `POST /api/snmp` | Partial config: `versions`, `community`, `enterprise_oid`, `engine_id` (hex, `""` = automatic), `sys_name`, `sys_contact`, `sys_location`, `interfaces[{if_index, alias}]`, `entities[{index, alias, asset_id}]`; saved to NVS only when something changed |
| `GET /api/snmp/users`, `POST`, `DELETE ?name=` | v3 users; `"update": true` changes one (omitted passwords keep the keys) |
| `GET /api/snmp/engine` | Engine ID, boots, engine time, max message size |
| `POST /api/snmp/trap`, `GET /api/snmp/trap?job=` | Send a trap or inform; poll a job |

**Hardened against hostile datagrams** (there is no authentication on the management plane,
but anyone can send UDP 161):
- lwIP's SNMP message parser is built from a patched copy
  (`components/snmp_agent/lwip_patched/`, changes marked `SimStation PATCH`): oversize v3 header
  fields (upstream copied msgAuthenticationParameters of any length into a 12-byte stack field)
  are parse errors; a SET to the read-only agent is answered `notWritable`; a GETNEXT past the
  end of a dataset no longer loops forever.
- Every request is pre-parsed to choose the view (device or dataset) and the write rights; the
  pre-parse fails closed (malformed frames, SNMPv1, unknown communities and frames over 1500
  bytes are dropped and counted), and lwIP must decode the same version and community/user.
- v3 users whose engine ID + name exceed 30 bytes are never handed to lwIP.

## SNMP simulation

Every file in `/sdcard/snmp/` is a simulated agent named after the file:

- `<name>.snmprec`: snmpsim format `OID|type|value`, types 2, 4, 4x, 5, 6, 64, 65, 66, 67, 68
  and 70 (variation modules are served as static values);
- `<name>.walk`: `snmpwalk -v2c -c public -On <host> .1 > <name>.walk`;
- optional `<name>.json`: `{"enabled": true, "writable": false, "live_uptime": true, "description": "..."}`.

Names are `[A-Za-z0-9._-]{1,32}`. Query a dataset with its name as the **community** (v2c), or
with a v3 user whose `view` is the dataset name. `sysUpTime.0` is the board's real uptime unless
`live_uptime` is false. A file named like the board's own community is ignored (flagged), so
`public` always reaches the real agent.

```sh
snmpwalk -v2c -c core-switch -On simstation-154g.local .1 > copy.walk    # diff with the original
snmptable -v2c -c core-switch simstation-154g.local IF-MIB::ifTable
```

**Changes are picked up without a reboot:** files written by FTP, the web app or MCP go through
the SD service, which holds the dataset during the write and re-indexes it afterwards (a walk in
progress finishes on the old index); the folder is also re-scanned every 5 s. With MCP, upload a
large file in chunks to `<name>.part`, then `sd_move` it to `<name>.snmprec`, so it is indexed
once.

**Live edits** (web, REST `.../set` and `.../delete`, MCP, or SNMP SET on a `writable` dataset)
stay in RAM (at most 512 KB of edits over all datasets) until **Save** writes them to the file;
**Discard** drops them; a file changed on the card meanwhile gives `conflict`. Saves run in the
simulator's worker task: MCP `snmp_sim_save` answers within about 1.5 s, with `"saving": true`
if it is still writing (poll `snmp_sim_info` until `saving` is false; `last_save` has the
result); REST saves run in an HTTP worker.

| REST | Purpose |
|---|---|
| `GET /api/sim/snmp` | Datasets: name, file, format, state, oid_count, index_mode, warnings/errors, overlay_count, enabled, writable, flagged |
| `GET /api/sim/snmp/{name}` | One dataset plus its first 50 parse messages |
| `GET /api/sim/snmp/{name}/walk?oid=&prefix=&max=&raw=` | A page of OIDs (`max` 1..1000, about 256 KB of JSON at most); page with `oid=<next>` while `more` |
| `POST /api/sim/snmp/{name}/set`, `.../delete` | Live edit `{"oid","type","value"}` / `{"oid"}` |
| `POST /api/sim/snmp/{name}/save`, `.../discard`, `.../reindex` | Write the edits, drop them, re-read the file |
| `POST /api/sim/snmp/{name}/configure` | `{"enabled","writable","live_uptime","description"}` (writes the sidecar) |

**Limits:** 3 MB of PSRAM for all indexes (about 27 B per OID, roughly 110k OIDs fully indexed;
above that the index is sparse, slower, and needs a file sorted by OID); values up to 1024 bytes;
OIDs up to 64 sub-identifiers over SNMP (longer ones are skipped); records up to 16 KB; up to
32 datasets; GETBULK answers at most 50 repetitions; only OIDs under `1.x`.

## HTTP(S) simulation

The device answers on **HTTP 80** and **HTTPS 443** as a simulated device whose site lives on the
card. One profile is active at a time (saved in NVS):

    /sdcard/http/<profile>/routes.json      ordered route list (optional)
    /sdcard/http/<profile>/www/              document root for GET/HEAD no route matches
    /sdcard/http/<profile>/tls/cert.pem      optional HTTPS identity (PEM, RSA or EC)
    /sdcard/http/<profile>/tls/key.pem

**routes.json** (`{"routes": [...]}` or a bare array):

```json
{"routes": [
  {"name": "status", "method": "GET", "path": "/api/status", "status": 200,
   "headers": {"Cache-Control": "no-store"}, "body": "{\"ok\":true}", "content_type": "application/json"},
  {"method": "*", "path": "/cgi-bin/*", "status": 503, "body": "busy", "delay_ms": 250},
  {"method": "GET", "path": "/firmware.bin", "body_file": "data/fw.bin"}
]}
```

| Field | Rule |
|---|---|
| `method` | `GET HEAD POST PUT PATCH DELETE OPTIONS` or `*` |
| `path` | Exact, or a prefix ending in `/*`; compared after `%`-decoding and normalising; `..` refused |
| `status` | 200..599 (default 200) |
| `headers` | Up to 16, 4 KB; framing headers refused |
| `body` / `body_file` | Inline (16 KB) or a file in the profile folder, streamed, any size |
| `content_type`, `delay_ms` (0..60000), `name` | Optional |

Limits: 128 routes, 256 KB file. Errors name the place (`routes[3].headers["X-A"]: ...`).

- Routes match in order; a `GET` route also answers `HEAD`. Unmatched `GET`/`HEAD` are served from
  `www/` (`index.html` for folders, `.gz` siblings with `Content-Encoding: gzip`). Otherwise
  `405` + `Allow`, `404`, or `501`.
- `routes.json` is re-checked at most once a second, so an FTP or web upload is live within about
  1 s; an invalid file keeps the last good table and reports the error.
- Live edits (web, REST, MCP) apply at once; Save writes `routes.json` atomically; Discard
  re-reads it; a file changed on the card meanwhile gives `conflict`.
- HTTP takes 3 connections, HTTPS 2 TLS sessions; idle keep-alive sessions are closed when all
  are in use. With no card every request gets 503.
- **HTTPS identity:** the profile's `tls/` pair if it is valid, else a device certificate (ECDSA
  P-256, self-signed, 10 years, SANs hostname, `.local` name and the IP at generation) kept in
  NVS. Regenerate it after an IP change (web button, `POST /api/sim/http/tls/regenerate` or MCP).
  Clients must trust it or skip verification (`curl -k`).

```sh
curl -i http://<ip>/api/status
curl -k https://<ip>/
curl --compressed http://<ip>/app.js
curl -T routes.json ftp://<ip>/http/lab/                    # replace the routes, live
curl -X POST -d '{"name":"lab"}' http://<ip>:8080/api/sim/http/profile
```

Measured: a 50 MB file at 1.26 MB/s over HTTP and 0.61 MB/s over HTTPS (host on the same Wi-Fi);
TLS handshake 0.38 s (ECDSA) / 0.68 s (RSA-2048).

## SD card

TF slot on SDMMC 1-bit at 40 MHz, FAT12/16/32 (no exFAT; the firmware never formats a card),
mounted at `/sdcard`. Folders created on every mount if missing:

| Folder | Used by |
|---|---|
| `/images` | screen images (uploads, `draw-<time>.png`) |
| `/recordings` | audio recordings `rec-YYYYMMDD-HHMMSS.wav` |
| `/snmp` | simulated SNMP datasets |
| `/http` | simulated HTTP(S) profiles |

- **Paths** (REST, MCP, FTP) are relative to the card root; `..`, backslash, `:` and control
  characters are refused, so nothing outside `/sdcard` is reachable.
- **Card in and out:** no card-detect pin; a mounted card is probed every 2 s and a missing card
  is looked for every 3 s. Unmount from the web app (or `POST /api/sd/mount {"mount":false}`)
  before pulling it.
- **Busy files** (the image on screen, a recording in progress) refuse delete, rename and
  overwrite (409, FTP `550 File busy`), also by their 8.3 alias.
- **Transfers** are streamed in two worker tasks, any size, with `Range`; a third at once gets
  503. Uploads go to `<path>.upload` and are renamed at the end. A client that stops reading a
  download is dropped after about 30 s.

## FTP

Plain FTP on TCP 21, rooted at the card, **any user and password accepted**, clear text.

- Passive only (`PASV`, `EPSV`), data ports 50000-50009; `PORT`/`EPRT` get `502`.
- At most 2 sessions (a third gets `421`), idle timeout 300 s; a peer that stops reading a
  download gets `426` after about 30 s.
- `LIST` (Unix format), `MLSD`/`MLST`, `REST` resume for `RETR` and `STOR`, `APPE`, rename,
  `MKD`/`RMD`, `ABOR`.
- Read-only mode refuses writes with `550`. Settings in the web app (SD card tab, Services),
  `POST /api/ftp` or MCP `ftp_configure`.

```sh
curl ftp://simstation-154g.local/
curl -T notes.txt ftp://simstation-154g.local/images/
curl -C - -o big.bin ftp://simstation-154g.local/big.bin
```

FileZilla, WinSCP and Windows Explorer: host, port 21, plain FTP, passive mode, any user
(checked by user, 2026-12-22).

Throughput (50 MB files, sha256 checked, host on the same Wi-Fi access point): FTP `STOR`
about 1.2-1.4 MB/s and `RETR` 1.2-1.45 MB/s; HTTP `PUT` (port 8080) 1.15-1.36 MB/s and `GET`
1.39-1.47 MB/s. The Wi-Fi link is the limit (runs of one firmware vary by about 10 %).

## Audio

ES8311 codec, on-board microphone and speaker.

- **Recorder:** `/sdcard/recordings/rec-YYYYMMDD-HHMMSS.wav`, 16-bit mono, 8 to 48 kHz, optional
  stop-after; survives a power cut (the header is repaired at the next boot).
- **Player:** WAV and MP3 (MPEG-1/2 Layer III) from the card, or base64 over MCP (`audio_play`
  `data`, about 1.45 MB at most, optional `save_as`); pause, resume, stop, volume (saved).
  Recording and playback exclude each other (`force` overrides).
- **Live listen:** WebSocket `/api/audio/live`, 16 kHz s16le mono, 2 x 20 ms per message; one
  listener (`?force=1` takes over); refused during playback. The web app plays it with WebAudio
  (about 0.3 s latency). A listener that stops reading is dropped.
- **Alert beeps**, each switchable: MCP command (off by default), battery 20 % and 10 %, SD card
  inserted or removed, Wi-Fi connected (not the first time after boot) or lost, `trap_sent`
  (a trap job reached a receiver).

**Verified by measurement and by ear (checked by user, 2026-12-22):** recordings at 16 and 44.1 kHz with exact WAV headers
and no overruns, playback of WAV 8/16-bit and MP3 CBR/VBR at 11-48 kHz at the right speed with
0 underruns, a 1.41 MB MCP `audio_play`, live listen at about 15,900 samples/s with 0 frames
dropped. The listening checklist (speaker level, microphone slot, amplifier polarity, beeps) is in [docs/audio-checklist.md](docs/audio-checklist.md), with the knobs to turn; the user went through it and the defaults stay.

```sh
curl -d '{"max_seconds":5}' -H 'Content-Type: application/json' http://simstation-154g.local:8080/api/audio/record
curl -d '{"path":"/music/song.mp3"}' -H 'Content-Type: application/json' http://simstation-154g.local:8080/api/audio/play
curl -d '{"pattern":"rising"}' -H 'Content-Type: application/json' http://simstation-154g.local:8080/api/audio/beep
```

Errors: 409 busy, 404 no such file, 415 unsupported audio, 503 no card, 507 card full.

## Display and images

The 1.54" panel has 4 colours and no partial refresh: every change is a full refresh of about
21 s; the panel keeps its picture without power.

- **Toolbar** (top 10 px): Wi-Fi glyph and IP (`AP <ip>` in soft-AP mode), battery glyph and %
  (or a plug and `USB`).
- **Image area** (200x190): the current image, a colour, or a placeholder with the device name and
  firmware.
- **Status screen** (PWR short press, web, REST, MCP): device name, Wi-Fi, IP, web, MCP, FTP and
  SNMP addresses, hostname, power, firmware.

**Images:** JPEG (baseline only; progressive JPEGs are refused with a hint), PNG (all colour types,
alpha over white) and BMP (24/32-bit, 1/4/8-bit palette). Pipeline: decode (big JPEGs at 1/2-1/8
by the decoder), crop/scale, rotate 0/90/180/270, fit (letterbox in white), fill (crop) or
stretch, then Floyd-Steinberg or nearest colour to black, white, yellow `(230,200,0)` and red
`(190,30,30)`. Limits: JPEG files and uploads up to 4 MB, JPEG up to 50 MP, PNG/BMP up to 16 MP
(a 4096x4096 PNG is refused). A 12 MP JPEG takes about 2 s.

**Preview:** `GET /api/display/preview` (MCP `display_get_image`) is a PNG of the whole screen in
panel colours; `dry_run` renders a candidate without touching the panel. The current image is
saved in NVS and the panel is only redrawn when the rendered frame changes (also across reboots).
The file on screen is locked against delete and overwrite.

**Redraw policy:** after boot and Wi-Fi changes the panel waits for a final Wi-Fi state (at most
25 s), so a boot costs one refresh. Toolbar changes (IP, Wi-Fi, battery 10 % steps, USB) redraw at
most once a minute; button presses redraw at once.

## Power, Wi-Fi power save and buttons

| Button | Action |
|---|---|
| PWR (GPIO18), short press | Toggle status screen / image screen |
| PWR, held 3 s | Power off |
| BOOT (GPIO0), held 5 s within 30 s of power-on | Forget Wi-Fi, start the soft-AP |

A button held while the board starts is ignored until it has been released once, so the press
that turns the board on never turns it off again.

**Power off** (PWR held 3 s, web Power card, `POST /api/power/off`, MCP `power_off`): stop the
recorder and flush the card, show "Powered off", wait for PWR to be released, then release the
battery latch (GPIO17). **On battery the board is off** and PWR turns it on again (checked by user).
On USB it goes to deep sleep instead, woken by PWR (verified, also the timer wake).
`GET /api/status` reports `power.reset_reason` and `power.wake_cause`.

**Battery:** VBAT on GPIO4, averaged every 5 s; 3.30 V = 0 %, 4.20 V = 100 %. External power is
assumed when the USB port sees a host, or VBAT stays at or above 4.15 V, or it rises (charging).
A USB charger without a host and a full battery that is not rising may read as battery.

**Wi-Fi power save policy:** on USB power the station runs without modem sleep
(`WIFI_PS_NONE`), so REST and MCP round trips do not wait for the access point's DTIM beacons
(50 small GETs 1 s apart: p95 23 ms, against 640 ms with modem sleep). On battery it uses
`WIFI_PS_MIN_MODEM`, except while a transfer or live listen holds it off. The switch follows
the battery task's `usb` flag (checked every 5 s), so after unplugging a full battery it can
take minutes to switch. `GET /api/status` shows `wifi.station.power_save` (`mode` `none` /
`min_modem`, `usb_override`, `holds`). The battery side switches as described (checked by user).

## Time, NTP and RTC

- Local time is **Europe/Bucharest** by default (`EET-2EEST,M3.5.0/3,M10.5.0/4`), stored in NVS;
  change it with `POST /api/time {"tz": "..."}` or MCP `time_configure`.
- The **PCF85063 RTC** keeps UTC and sets the clock at boot, so the time is right without
  network.
- **NTP** (`pool.ntp.org`) syncs on every station connect and then hourly, writes the RTC and
  logs the drift.
- APIs return UTC (`...Z`) and local time with its offset.

## Sensors

SHTC3 on the shared I2C bus (GPIO47/48), sampled every 10 s (CRC checked); `unavailable` after 3
failed reads. One average per minute for 24 h in PSRAM (lost on reboot). Calibration offsets
(±20 °C, ±30 %RH) in NVS. The sensor sits next to the ESP32-S3 and reads a few degrees high:
set the offset once against a reference thermometer. The same cached values feed the web app,
REST, MCP and ENTITY-SENSOR-MIB.

## Memory and socket budget

Internal RAM is the scarce resource; everything sizeable lives in the 8 MB PSRAM: HTTP and MCP
bodies and cJSON, transfer buffers, FATFS work areas, FTP sessions, image decoding, audio rings
and the MP3 decoder, TLS sessions, sensor history, the SNMP simulation index (3 MB budget) and
block cache (256 KB), Wi-Fi/lwIP buffers, `malloc()` of 4 KB or more, and large statics
(`CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY`, which also places lwIP and Wi-Fi `.bss` there).
Tasks that never write flash or NVS (HTTP transfer workers, FTP, the image task, the HTTP-sim
workers and listeners, the audio I/O task, the SNMP agent, trap and simulator tasks, `sys_info`)
have their stacks in PSRAM. Internal RAM keeps DMA bounce buffers (16 KB for the SD card, only
while needed; 4 KB for audio files), Wi-Fi static buffers, and the stacks of tasks that write
NVS.

`GET /api/sys/memory` lists the heaps (internal, DMA, PSRAM: free, minimum, largest block),
every task's stack high-water mark and where it lives, and the open sockets.

Measured on firmware e1a2cd0 (`GET /api/sys/memory`, internal heap):

| State | Internal free | Minimum since boot | Largest block |
|---|---|---|---|
| Idle after boot | 164.6 KB | 114.8 KB | 88 KB |
| 1.89 h soak, every job (lowest seen) | 145.7 KB | 97.6 KB | 71.7 KB (88 KB again at the next poll and at the end) |
| All transfers at once for 143 s (HTTP, HTTPS, FTP up and down, 8080 + MCP) | 135 KB | 103 KB | 61 KB |

PSRAM free stays about 7.2 MB. The minimum target is 90 KB. 21 SNMP trap jobs (with and without
the `trap_sent` beep) leave the idle largest block at 88 KB: trap jobs make no internal
allocations, and the SNMP simulator's stdio buffers live in PSRAM.

**Upload throughput after the SNMP merge:** with every lwIP statistics group on, uploads were
about 8 % slower than before SNMP. Only lwIP's `mib2` group is read by the MIBs, so the other
groups are off build-wide (root `CMakeLists.txt`); uploads are now within about 1-5 % of the
pre-SNMP firmware, inside the link's spread. Downloads were never affected.

**Sockets** (`CONFIG_LWIP_MAX_SOCKETS=32`, `CONFIG_LWIP_MAX_ACTIVE_TCP=24`; each esp_http_server
instance uses 3 of its own):

| User | Sockets |
|---|---|
| Web/REST/MCP on 8080: listener, 2 control, 7 connections | 10 |
| FTP: listener, 2 control, 2 passive listeners, 2 data | 7 |
| Simulated HTTP on 80: listener, 2 control, 3 connections | 6 |
| Simulated HTTPS on 443: listener, 2 control, 2 TLS sessions | 5 |
| SNMP agent (UDP 161 netconn) and trap sender (1 socket during a send) | 2 |
| **Most at once** | **30 of 32** |

Measured: 13 open at idle; 23 at most during an all-at-once test (8080 polling, MCP with 4 held
connections, FTP upload and download, HTTP and HTTPS downloads). 1000 short `Connection: close`
requests at about 50/s (each leaves a TIME_WAIT PCB on the device) all succeeded.

**Flash:** `phy_init` 4 KB at 0xF000, factory app 7.75 MB at 0x10000, `nvs` 192 KB at 0x7D0000.
No OTA.

## Verification

Everything below ran against the board from the build host on the same Wi-Fi (2026-12-21/22).
The scripts are in `test/device/`; the per-phase details are in [docs/CHANGES.md](docs/CHANGES.md).

**SNMP** (`test/device/snmp/`, run in the order of `docs/integration/int-snmp.md`; last full run
on firmware e1a2cd0 for the scripts marked *):

| Script | What | Result |
|---|---|---|
| `13_malformed.py` * | C1 frames x50, oversize v3 fields, > 1500 B, placeholder communities, 0x84 bypass frames, inflated msgGlobalData, v1 and bad versions, usmUserTable walk, 600 fuzzed frames | 34/34, no reset, `snmpEngineBoots` unchanged |
| `01_users.sh` * | REST users, no password returned, bad input refused | 11/11 |
| `02_v2c.sh` * | MIB-II, IF-MIB, ENTITY, sensors, GETBULK; v1 and a wrong community time out | 18/18 |
| `03_v3.sh` | noAuthNoPriv, MD5, SHA, SHA/DES, MD5/AES walks and tables, wrong digest, unsupportedSecLevel, unknown user, usmUserTable, boots + 1 after a reboot | 13/13 |
| `04_readonly.sh` * | v2c and v3 SET answer `notWritable`; config over MCP/REST visible over SNMP | 14/14 (15/15 with the reboot step) |
| `05_hc_counters.sh` * | 16 MB download: `ifHCOutOctets.1` grows, `ifInOctets` = HC mod 2^32 | 3/3 |
| `06_ifindex_wifi.sh` part A | Station re-join: `ifIndex`/`ifDescr` stable, `ifLastChange` moved, HC counters continuous | 6/6 |
| `07_sd_row.sh` | SD card entity row, `entLastChangeTime`, `ssSdPresent` | 7/7 |
| `08_traps.sh` * | v2c trap and inform, v3 trap, v3 authPriv inform, timeout and retries, 25 receivers paced, trap jobs (MCP `wait_ms` 0, REST 202 + polling, 404, 503 for a 5th job) | 21/21 |
| `09_datasets.sh` * | Five snmpsim recordings uploaded by FTP, indexed, bulk-walked and compared with the source; GETNEXT past the end | 31/31 (5 winxp OIDs longer than 64 sub-ids are skipped by design) |
| `10_dataset_v3.sh` | v3 authPriv user with a dataset view | 7/7 |
| `11_live_edit.sh` * | REST/MCP edits, SET on writable datasets over v2c and v3, wrongType, noCreation, save, discard, conflict | 24/24 |
| `12_ftp_replace.sh` | FTP STOR, RNFR/RNTO, REST PUT, MCP chunked write and move, DELE during and between walks | 10/10 |

Also on e1a2cd0: GETBULK with max-repetitions 200 answers 50 rows; an MCP `snmp_sim_save` of a
3710-OID dataset answers in 0.93 s while `/api/status` stays under 1 s; 21 trap jobs (with and
without the beep, one with dataset varbinds) leave the idle largest internal block at 88 KB.

**Core and hardening** (`test/device/hardening/`): `core_checks.py --slow` all pass (JSON
nesting limit, FTP status during connect storms, MCP busy answer, display wait, body
deadlines, a 4096x4096 PNG refused); `m1_stall.py` / `m1_ftp_stall.py`: stalled HTTP readers
dropped (worker free again), stalled FTP `RETR` gets `426` after about 30 s; `conn_close.py`:
8080 honours `Connection: close`.

**Audio** (`test/device/audio/audio_test.py`): see [Audio](#audio); by ear (checked by user).

**By the user (2026-12-22):** audio by ear, panel colours, FTP with desktop clients, SD card
pull and reinsert, battery-side Wi-Fi power save, PWR long press on battery: all as expected.

**Web app:** every tab at 1280 and 400 px in Chrome, with the views opened by clicks.

**Soak** (`test/device/soak/soak.py`, details in
[docs/hardening/soak-notes.md](docs/hardening/soak-notes.md)): 1.89 h at the default rates on
e1a2cd0, every job at once (REST, MCP, SD, FTP 1 MB, HTTP/HTTPS incl. 8 MB, SNMP v2c/v3, image,
audio, live listen): **PASS**, 2769 operations, 1 error, no reboot. Leak fit after warm-up: internal
free +231 B/h, PSRAM +1.9 KB/h, blocks and sockets flat (no trend). Lowest stack margins: the
ESP-IDF idle tasks 772/780 B, every other task at least 1 KB. p95: REST 21-45 ms, MCP 25-106 ms,
HTTPS small 0.68 s. The one error (an MCP call that never connected for 30 s) is the TIME_WAIT
port-reuse limitation below (fix built, not yet on the device). Three earlier 10-minute runs: PASS.

## Demo set on the device

The board was left with a small demo set on its SD card (everything else the tests created was
removed):

| What | Where | Try it |
|---|---|---|
| Screen | `/images/mcp-photo.jpg`, fill, Floyd-Steinberg | PWR short press toggles the status screen |
| Images to show | `/images/`: `mcp-photo.jpg`, `upload-20261221-205943.jpg`, `jpeg_portrait.jpg`, `png_rgba.png` | Screen tab, pick from the card |
| SNMP dataset | `/snmp/eaton-9PX-partial-walk.snmprec` (an Eaton 9PX UPS, 162 OIDs; the community is the file name) | `snmpwalk -v2c -c eaton-9PX-partial-walk <ip> .1` |
| SNMP agent | defaults: community `public`, v2c and v3 on, no v3 users, `sysName` `simstation-154g`, empty contact, location and aliases | `snmpwalk -v2c -c public <ip> system` |
| HTTP(S) profile | `/http/lab/` (active): `routes.json` with a few routes, `www/` with `index.html`, `app.js` (+ `.gz`) and `docs/`; no large files (one route points at a missing `data/nope.bin`, so the tab shows one warning) | `curl -i http://<ip>/`, `curl -k https://<ip>/`, Simulation tab |
| Audio fixtures | `/test-audio/` (WAV 11/22/48 kHz, MP3 22/44.1/48 kHz, a 60 s MP3) | [docs/audio-checklist.md](docs/audio-checklist.md) item 4 |

`/recordings` is empty. Wi-Fi stays joined to the lab network.

## Known limitations

- **No authentication** on the web app, REST, MCP, FTP and the soft-AP (by design). SNMP v3
  inform acknowledgements are not authenticated, so an on-path host can fake one.
- **E-paper:** every change is a full refresh of about 21 s; no partial refresh.
- **SNMP:** v1 is off; the agent is read-only (strings are set over REST/MCP); OIDs longer than
  64 sub-identifiers cannot be served (they are skipped in walks); GETBULK answers at most 50
  repetitions; a v3 user name has at most 19 characters with the automatic engine ID; at most
  8 users, 4 queued trap jobs, 50 receivers per job.
- **SNMP simulation:** variation modules of snmpsim are served as static values; at most 32
  datasets, 3 MB of index and 512 KB of unsaved edits in total; a file over about 110k OIDs is
  indexed sparsely and must be sorted by OID; an upload whose name differs from an existing
  dataset only in letter case is picked up by the 5 s folder scan, not at once.
- **HTTP simulation:** 3 HTTP connections and 2 TLS sessions at once; TLS handshakes run one
  at a time (0.4-0.7 s each); FAT keeps 2 s timestamps, so replacing `routes.json` with a
  file of exactly the same size within 2 s is not noticed.
- **Transfers:** about 1.2-1.4 MB/s over Wi-Fi in each direction (the link is the limit); two
  transfers at once on 8080, a third gets 503.
- **Audio:** recording and playback exclude each other; one live listener; MCP `audio_play`
  data is limited to about 1.45 MB by the 2 MB request limit.
- **SD card:** FAT only (no exFAT); no card-detect pin (a pulled card is noticed within 2 s).
- **Wi-Fi:** 2.4 GHz only; station or soft-AP, not both; on battery the station uses modem
  sleep, so round trips take up to about 200 ms more.
- **ESP32-S3-GEEK (2 MB PSRAM):**
  - MCP requests are capped at 192 KB (about 140 KB of base64 data) and `sd_read` at 64 KB per call.
  - A large MCP request can get 503 "device memory busy, retry" while an image is decoded.
  - JPEG images: at most 256 KB and 8 MP; the web app re-encodes uploads, so this only limits
    REST and MCP.
  - SNMP simulation: 192 KB of index (larger datasets are indexed sparsely) and 128 KB of unsaved edits.
  - Audio, sensors, RTC, battery and power off are not available (no hardware).
- **TIME_WAIT port reuse on 8080 (fix committed; verified on the GEEK, e-paper board pending):** the device
  closes first on `Connection: close`, so it keeps each connection in TIME_WAIT for 2 x
  `TCP_MSL`. A client that reuses the same source port within that time cannot connect until it
  ends (lwIP ignores the client's reset, RFC 1337); reproduced with
  `test/device/hardening/twreuse.py`. Rare (one request in the 1.89 h soak); a client retry or
  keep-alive avoids it. The device still runs e1a2cd0 (TIME_WAIT 120 s; re-checked 2026-12-22:
  the reused port's connect timed out). The fix, `CONFIG_LWIP_TCP_MSL=2000` (TIME_WAIT 4 s, a
  colliding connect completes on the client's next SYN retry), is **built (clean, 0 warnings)
  but not yet flashed or verified on the device**. To verify: flash; `python3
  test/device/hardening/twreuse.py <ip> 45123 3 30` must connect the reused port at once or
  within about 7 s (it timed out before); `stallprobe.py` clean; `core_checks.py` and
  `conn_close.py` pass; a burst of 1000 short `Connection: close` requests with sockets and heap
  flat; then one `soak.py run --host <ip> --quick 10m` with 0 errors.
- **Wi-Fi fallback after a real router outage** was not tried (the station re-join and the
  soft-AP fallback at boot were).
- **No OTA:** firmware updates go over USB.

## Building and flashing

Needs PlatformIO (pioarduino platform with ESP-IDF 5.5).

    pio run -e esp32s3epaper154g             # build the e-paper board (esp32s3geek: the GEEK)
    pio run -e esp32s3epaper154g -t upload   # flash over USB (the env's by-id port: only that board)
    pio device monitor -e esp32s3epaper154g  # serial log, 115200

- Board profiles live in `boards/<profile>/` ([boards/README.md](boards/README.md)). After
  editing `sdkconfig.defaults` or `boards/<profile>/sdkconfig.defaults`, delete
  `sdkconfig.<env>` so the defaults apply.
  A change that affects lwIP structures (`MIB2_STATS`, the `*_STATS` switches in the root
  `CMakeLists.txt`) needs a clean build.
- After a partition-table change, run `pio run -t erase` once before uploading.
- **Web app:** `components/web_ui/web/` (`index.html`, `app.css`, `css/*.css`, `js/*.js`, one
  file per tab). `tools/build_web.py` (a PlatformIO pre-script) bundles and gzips it into
  `components/web_ui/web_assets.c` (git-ignored). With plain ESP-IDF run it by hand.
- **Version label:** `tools/fw_version.py` writes `git describe --always --tags --dirty` as the app
  version on every build and forces a reconfigure when it changes.
- **Host tests:** `make -C test/host/http_sim test`, `make -C test/host/audio_svc test`,
  `make -C test/host/snmp_sim test`, `make -C test/host/snmp_agent test`.
- **Device tests:** `test/device/` (`snmp/01`-`13`, `audio/`, `hardening/`, and `soak/`:
  `python3 test/device/soak/soak.py run --host <ip> --hours 4`).

## Project layout

| Path | Contents |
|---|---|
| `src/main.c` | Start-up order: NVS, board, services, buttons |
| `boards/<profile>/` | Board profiles: `board.h` (pins, capabilities, budgets), sdkconfig defaults, partitions, notes |
| `components/board` | Board API (`board_api.h`: capabilities, power rails, battery latch, shutdown hooks, battery ADC, I2C bus, buttons) |
| `components/epd_1in54g`, `lcd_st7789`, `gfx` | E-paper driver, ST7789 LCD driver (GEEK), drawing on either frame format, fonts |
| `components/display_svc`, `image_codec` | Display task, toolbar, image area, status screen, redraw policy; JPEG/PNG/BMP decode, scaling, dithering, PNG preview |
| `components/sys_info`, `power` | Battery, heap log; power-off sequence, deep sleep, reset reason |
| `components/sensors` | SHTC3, cache, history, calibration |
| `components/wifi_manager`, `net_services` | Station / soft-AP, fallback, scan, power-save policy; hostname, mDNS, SNTP, PCF85063 RTC |
| `components/http_server`, `web_ui` | esp_http_server on 8080, routes, async workers, JSON helpers; the embedded web app |
| `components/device_api` | Service functions shared by REST and MCP, and the REST routes |
| `components/mcp_server`, `mcp_tools` | JSON-RPC MCP server; the tools |
| `components/sd_service`, `ftp_server` | SD card, paths, file I/O, busy locks, events, write hooks; FTP |
| `components/http_sim` | HTTP(S) simulator (portable core with host tests) |
| `components/snmp_agent`, `snmp_sim` | SNMP agent on lwIP (v2c/v3, MIBs, traps, patched lwIP files); SNMP simulation core |
| `components/audio_svc` | ES8311, I2S, WAV recorder, WAV/MP3 player, live frames, beeps (`audio_stub.c` on boards without audio) |
| `docs/EPAPER154G-MIB.txt` | The private MIB |
| `docs/audio-checklist.md` | The listening checklist |
| `docs/hardening/` | Audit, core fixes, soak notes |
| `docs/CHANGES.md` | Change history by phase |
| `test/host`, `test/device` | Host unit tests; device test scripts and the soak harness |
| `tools/` | Web bundler, version label, `cleanup_worktrees.sh` |

## Troubleshooting

| Symptom | What to do |
|---|---|
| No network, no soft-AP visible | Wait 20 s after boot (fallback time). Hold BOOT 5 s within 30 s of power-on to forget the network |
| `simstation-154g.local` does not resolve | Use the IP from the e-paper toolbar or status screen (PWR short press); Windows needs mDNS (Bonjour) |
| The screen did not change | A refresh takes about 21 s and only happens when the frame changes; `GET /api/display` shows `refreshing`, `last_refresh`, `last_error` |
| "progressive JPEG not supported" | Re-save as baseline JPEG, or upload through the web app (it re-encodes) |
| 409 on delete or overwrite | The file is on the screen or being recorded; choose another image or stop the recording |
| 503 with `Retry-After` | Two transfers are already running, or the MCP 3 MB budget is used; retry |
| HTTPS certificate warning | Expected (self-signed). After the IP changes, regenerate the device certificate |
| `snmpget -v1` times out | v1 is off by design; use `-v2c` or `-v3` |
| SNMP dataset not answering | `GET /api/sim/snmp`: state, parse errors, `flagged` (named like the real community), `enabled` |
| v3 `authorizationError` / unknown user after an engine ID change | Users are marked `needs_password`; set their passwords again |
| A trap call answered 202 | The job is still running (informs waiting for answers): poll `GET /api/snmp/trap?job=<id>` |
| SD card not seen | FAT only (no exFAT); check `GET /api/sd`; reinsert (a new card is mounted within 3 s) |
| Device rebooted by itself | `GET /api/status` `power.reset_reason` (`panic`, `int_wdt`, `task_wdt`, `brownout`); the serial log has the backtrace |
| Memory questions | `GET /api/sys/memory`; `?print=1` prints the internal heap map to the serial log |

## Changes

The full history, one entry per feature, is in [docs/CHANGES.md](docs/CHANGES.md). By phase:

- **0-1:** scaffold, pin map, e-paper driver, `gfx`, display service, PWR button, power off.
- **2-3:** SHTC3 sensor; Wi-Fi station/soft-AP with fallback, mDNS, SNTP, PCF85063 RTC.
- **4-5:** web server on 8080 and the web app; REST; MCP server and tools.
- **6-7:** SD card service (streamed transfers, busy locks); FTP server.
- **8:** image decoding and dithering, Screen tab, display REST/MCP.
- **9:** audio: recorder, player, live listen, alert beeps.
- **10-11:** SNMP agent (v2c/v3, MIBs, traps) and SNMP simulation, with security hardening
  (patched lwIP parser files).
- **12:** HTTP(S) simulator on 80/443.
- **13:** hardening: core fixes from the audit, soak harness and soak runs, Wi-Fi power save
  only on battery, trap jobs without internal allocations, unused lwIP statistics groups off,
  this README; all user checks passed (2026-12-22). TIME_WAIT shortened to 4 s
  (`CONFIG_LWIP_TCP_MSL=2000`): built, pending device verification (see Known limitations).
- **14 (boards):** board profiles (`boards/epaper154g`, `boards/geek`) and a second board,
  the Waveshare ESP32-S3-GEEK: ST7789 colour LCD backend, RGB565 image pipeline, SDMMC 1-bit
  TF card on its SPI lines, "not available on this board" gating of audio, sensors and power off
  in REST, MCP, web and SNMP, per-board PSRAM budgets and a shared PSRAM budget on the GEEK (worst case 502 KB free); http_sim
  PEM-pair leak on TLS identity errors fixed; board-aware device tests and `test/device/geek/`.
  Everything verified on the GEEK (see [Boards](#boards)); the e-paper env builds identically
  but still has to be reflashed and re-checked on its board.
- **14.4 (review fixes):** audio resampler bounded (low-rate WAVs overflowed the resample
  buffer); MCP `sensor_set_calibration` NULL dereference fixed; concurrent Wi-Fi scans share the running scan; wifi_manager_rssi safe before start; SNMP fixes (MCP password wipe, snmpOutTraps, 64-bit engine time, RSSI sensor type); display texts from the board profile (GEEK no longer shows e-paper wording); LCD init retry-safe; image y0 error message; audio stub frees the buffer it owns; mcp_sd includes board.h; audio docs: live ring is 32 KB.

## License

Apache License 2.0, see [LICENSE](LICENSE). The e-paper fonts come from Waveshare's examples
(ST BSD licence, header kept in the font files). The files in
`components/snmp_agent/lwip_patched/` are patched copies of lwIP sources (BSD licence, headers
kept).

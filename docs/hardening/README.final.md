# SimStation-154G

<!-- DRAFT for the end of phase 13 (prep/hardening). Built from README.md at db72f07,
     the SNMP sections of int/snmp (4510ead) and PLAN.md. Items marked [unverified] have not
     been checked on the device yet; the board agent checks them, removes the markers that
     pass, re-measures the numbers marked "re-measure", and then swaps this file in as
     README.md. The full list of open items is in "Not yet verified" at the end. -->

Firmware that turns a [Waveshare ESP32-S3-ePaper-1.54G](https://docs.waveshare.com/ESP32-S3-ePaper-1.54G)
board into a small lab device. It is a **network test station**: it answers SNMP v2c/v3 as a real
agent and can impersonate other SNMP agents and HTTP(S) devices from files on its SD card. It
also has a 4-colour e-paper screen for images, a temperature and humidity sensor, a microphone
and speaker, an FTP server for the card, and a web app, REST API and MCP server for remote control.

PlatformIO + ESP-IDF 5.5, C, one component per subsystem. Apache-2.0.

> **No authentication anywhere, by design.** The web app, REST, MCP, FTP and the soft-AP are
> open to anyone who can reach the device. Use it on a trusted network only.

## Contents

- [Features](#features)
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
- [Power and buttons](#power-and-buttons)
- [Time, NTP and RTC](#time-ntp-and-rtc)
- [Sensors](#sensors)
- [Memory and socket budget](#memory-and-socket-budget)
- [Building and flashing](#building-and-flashing)
- [Project layout](#project-layout)
- [Troubleshooting](#troubleshooting)
- [Not yet verified](#not-yet-verified)
- [License](#license)

## Features

| Area | What it does |
|---|---|
| Wi-Fi | Station, or an open soft-AP `SimStation-154G-XXXX` for setup; 20 s fallback; BOOT resets it; mDNS `simstation-154g.local` |
| Web app | One page on port 8080: Status, Wi-Fi, SD card, Screen, Audio, SNMP and Simulation tabs; works at phone width |
| REST + MCP | Everything the web app does, as JSON REST and as about 60 MCP tools for AI agents |
| SNMP agent | v2c and v3 (USM: MD5/SHA, DES/AES), read-only MIB-II, IF-MIB, ENTITY-MIB, ENTITY-SENSOR-MIB and a private MIB; traps and informs on request **[unverified]** |
| SNMP simulation | Every `.snmprec` / `.walk` file on the card is a simulated agent, selected by community (v2c) or user (v3); live edits **[unverified]** |
| HTTP(S) simulation | A simulated web device on ports 80 and 443 from `/sdcard/http/<profile>/`: routes, static files, gzip, TLS |
| SD card | Browse, upload, download from web, REST, MCP and FTP; streamed, any size |
| FTP | Passive FTP on 21, 2 sessions, resume, read-only mode |
| E-paper | 200x200, 4 colours (black, white, yellow, red); toolbar with Wi-Fi, IP and battery; JPEG/PNG/BMP images, dithered; drawing; status screen |
| Audio | WAV recorder, WAV/MP3 player, live listen in the browser, alert beeps **[unverified]** |
| Sensors | SHTC3 temperature and humidity, 24 h history, calibration; also in SNMP (ENTITY-SENSOR-MIB) |
| Power | Battery % and USB detection; PWR long press powers off (deep sleep on USB) |
| Time | Europe/Bucharest by default, PCF85063 RTC in UTC, NTP hourly |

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
fallback **[unverified with a real router outage]**.

**Forget Wi-Fi with BOOT:** press and hold BOOT for 5 s within the first 30 s after power-on or
reset. BOOT is a strapping pin: hold it *after* the board has started, or the ROM download mode
starts instead.

**Hostname:** `simstation-154g` (DHCP and mDNS), stored in NVS, changeable on the Wi-Fi tab.
mDNS also advertises `_http._tcp` and `_mcp._tcp` on 8080.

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
- **Audio** **[unverified]:** recorder (rate, stop-after, mic gain, level meter), now-playing
  bar (pause, stop, volume), live listen, alert beep settings with a test button, and the
  recordings (play on the device or in the browser, download, rename, delete).
- **SNMP** **[unverified]:** agent settings (versions, community, enterprise OID, engine ID),
  system strings, `ifAlias`, entity aliases and asset IDs, v3 users (passwords are never shown),
  engine, a send-trap form, counters.
- **Simulation:** *SNMP datasets* **[unverified]**: list with upload, enable/writable, parse
  messages, re-index; OID browser with live edits, save and discard. *HTTP(S) device*: active
  profile, listeners and counters, TLS identity with "New device certificate", the route table
  editor (add, edit, move, delete, save, discard, conflict handling) and "Test a request".

## REST API

JSON in and out on port 8080; errors are `{"error": "..."}` with a 4xx/5xx status. Busy answers
are 409 (resource in use) or 503 with `Retry-After` (no worker free): retry them. The station
password and SNMP v3 passwords are never returned.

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
| SNMP agent | `GET/POST /api/snmp`, `GET/POST/DELETE /api/snmp/users`, `GET /api/snmp/engine`, `POST /api/snmp/trap` |
| SNMP sim | `GET /api/sim/snmp`, `GET /api/sim/snmp/{name}`, `GET /api/sim/snmp/{name}/walk`, `POST /api/sim/snmp/{name}/{set,delete,save,discard,reindex,configure}` |

The details of each area are in its section below. Examples:

    curl http://simstation-154g.local:8080/api/status
    curl -T photo.jpg "http://simstation-154g.local:8080/api/sd/file?path=/images/photo.jpg"
    curl -H 'Content-Type: application/json' -d '{"path":"/images/photo.jpg","fit":"fill"}' \
      http://simstation-154g.local:8080/api/display/image
    curl -o screen.png http://simstation-154g.local:8080/api/display/preview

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
`mcp` task. Tool calls run one at a time.

**Tools** (63):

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
| SNMP agent | `snmp_get_config`, `snmp_set_config`, `snmp_list_users`, `snmp_add_user`, `snmp_update_user`, `snmp_remove_user`, `snmp_get_engine`, `snmp_send_trap` |
| SNMP sim | `snmp_sim_list`, `snmp_sim_info`, `snmp_sim_walk`, `snmp_sim_set`, `snmp_sim_delete`, `snmp_sim_save`, `snmp_sim_discard`, `snmp_sim_configure` |

Quick test:

    curl -s -X POST -H 'Content-Type: application/json' \
      -d '{"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"sensor_read"}}' \
      http://simstation-154g.local:8080/mcp

## SNMP agent

**[unverified: the whole SNMP agent has not run on the device yet]**

UDP 161. **v2c** with one read community (default `public`) and **v3** (USM, up to 8 users: auth
none/MD5/SHA-96, privacy none/DES/AES-128, access `ro` or `rw`, view `device` or a dataset name).
**v1 is off** (requests are dropped). The agent is **read-only**: every SET on a real object is
refused for every community and user. Writable strings (`sysName`, `sysContact`, `sysLocation`,
`ifAlias`, `entPhysicalAlias`, `entPhysicalAssetID`) are changed from the web app, REST or MCP
(`snmp_set_config`).

**MIBs:**
- MIB-II: system, ip, icmp, tcp, udp, snmp groups.
- IF-MIB: `ifIndex` 1 = station `wlan0`, 2 = soft-AP `ap0` (stable across mode switches, never
  the lwIP number); `ifOperStatus` follows the connection; 64-bit `ifXTable` counters.
- ENTITY-MIB: the board, its modules and sensors; the SD card row (index 7) only while a card is
  mounted (`entLastChangeTime` changes on insert/remove).
- ENTITY-SENSOR-MIB: temperature, humidity, battery voltage, RSSI (the same cached values as the
  web app and MCP).
- Private `EPAPER154G-MIB` ([`docs/EPAPER154G-MIB.txt`](docs/EPAPER154G-MIB.txt)), enterprise
  `1.3.6.1.4.1.99999` (a placeholder, configurable): Wi-Fi, storage, FTP, display, audio and
  memory objects.

**v3 details:** passwords are write-only: only keys localized to the engine ID are stored (NVS).
Changing the engine ID marks users `needs_password`. `snmpEngineBoots` counts boots.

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
simulated `dataset`, or literal values. Informs retry 3 times with a 1 s timeout by default; the
call returns a result per receiver.

    curl -d '{"oid":"linkUp","varbinds":["ifOperStatus.1"],"receivers":[{"host":"192.168.1.10","version":"v2c","inform":true}]}' \
      http://simstation-154g.local:8080/api/snmp/trap

| REST | Purpose |
|---|---|
| `GET /api/snmp` | `{"config", "counters", "engine"}` |
| `POST /api/snmp` | Partial config: `versions`, `community`, `enterprise_oid`, `engine_id` (hex, `""` = automatic), `sys_name`, `sys_contact`, `sys_location`, `interfaces[{if_index, alias}]`, `entities[{index, alias, asset_id}]` |
| `GET /api/snmp/users`, `POST`, `DELETE ?name=` | v3 users; `"update": true` changes one (omitted passwords keep the keys) |
| `GET /api/snmp/engine` | Engine ID, boots, engine time, max message size |
| `POST /api/snmp/trap` | Send a trap or inform |

## SNMP simulation

**[unverified on the device]**

Every file in `/sdcard/snmp/` is a simulated agent named after the file:

- `<name>.snmprec`: snmpsim format `OID|type|value`, types 2, 4, 4x, 5, 6, 64, 65, 66, 67, 68
  and 70 (variation modules are served as static values);
- `<name>.walk`: `snmpwalk -v2c -c public -On <host> .1 > <name>.walk`;
- optional `<name>.json`: `{"enabled": true, "writable": false, "live_uptime": true, "description": "..."}`.

Query a dataset with its name as the **community** (v2c), or with a v3 user whose `view` is the
dataset name. `sysUpTime.0` is the board's real uptime unless `live_uptime` is false. A file
named like the board's own community is ignored (flagged), so `public` always reaches the real
agent.

```sh
snmpwalk -v2c -c core-switch -On simstation-154g.local .1 > copy.walk    # diff with the original
snmptable -v2c -c core-switch simstation-154g.local IF-MIB::ifTable
```

**Changes are picked up without a reboot:** files written by FTP, the web app or MCP go through
the SD service, which holds the dataset during the write and re-indexes it afterwards (a walk in
progress finishes on the old index). With MCP, upload a large file in chunks to `<name>.part`,
then `sd_move` it to `<name>.snmprec`, so it is indexed once.

**Live edits** (web, REST `.../set` and `.../delete`, MCP, or SNMP SET on a `writable` dataset)
stay in RAM until **Save** writes them to the file; **Discard** drops them; a file changed on the
card meanwhile gives `conflict`.

**Limits:** 3 MB of PSRAM for all indexes (about 27 B per OID, roughly 110k OIDs fully indexed;
above that the index is sparse, slower, and needs a file sorted by OID); values up to 1024 bytes;
OIDs up to 64 sub-identifiers over SNMP; records up to 16 KB; up to 32 datasets; only OIDs under
`1.x`.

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
  before pulling it **[physical pull and reinsert unverified]**.
- **Busy files** (the image on screen, a recording in progress) refuse delete, rename and
  overwrite (409, FTP `550 File busy`), also by their 8.3 alias.
- **Transfers** are streamed in two worker tasks, any size, with `Range`; a third at once gets
  503. Uploads go to `<path>.upload` and are renamed at the end. Measured 1.0-1.8 MB/s up and
  1.0-1.4 MB/s down (Wi-Fi limited).

## FTP

Plain FTP on TCP 21, rooted at the card, **any user and password accepted**, clear text.

- Passive only (`PASV`, `EPSV`), data ports 50000-50009; `PORT`/`EPRT` get `502`.
- At most 2 sessions (a third gets `421`), idle timeout 300 s.
- `LIST` (Unix format), `MLSD`/`MLST`, `REST` resume for `RETR` and `STOR`, `APPE`, rename,
  `MKD`/`RMD`, `ABOR`.
- Read-only mode refuses writes with `550`. Settings in the web app (SD card tab, Services),
  `POST /api/ftp` or MCP `ftp_configure`.

```sh
curl ftp://simstation-154g.local/
curl -T notes.txt ftp://simstation-154g.local/images/
curl -C - -o big.bin ftp://simstation-154g.local/big.bin
```

FileZilla / WinSCP: host, port 21, plain FTP, passive mode, any user **[FileZilla, WinSCP and
Windows Explorer unverified]**. Measured with `ftplib` (100 MB, sha256 compared): `STOR` 1.2 MB/s,
`RETR` 1.35 MB/s.

## Audio

**[unverified: nothing has been recorded, played or heard on the device yet]**

ES8311 codec, on-board microphone and speaker.

- **Recorder:** `/sdcard/recordings/rec-YYYYMMDD-HHMMSS.wav`, 16-bit mono, 8 to 48 kHz, optional
  stop-after; survives a power cut (the header is repaired at the next boot).
- **Player:** WAV and MP3 (MPEG-1/2 Layer III) from the card, or base64 over MCP (`audio_play`
  `data`, about 1.45 MB at most, optional `save_as`); pause, resume, stop, volume (saved).
  Recording and playback exclude each other (`force` overrides).
- **Live listen:** WebSocket `/api/audio/live`, 16 kHz s16le mono, 2 x 20 ms per message; one
  listener (`?force=1` takes over); refused during playback. The web app plays it with WebAudio
  (about 0.3 s latency).
- **Alert beeps**, each switchable: MCP command (off by default), battery 20 % and 10 %, SD card
  inserted or removed, Wi-Fi connected (not the first time after boot) or lost.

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
`(190,30,30)` **[the palette against the real panel colours needs a human eye]**. Limits: JPEG
files and uploads up to 4 MB, JPEG up to 50 MP, PNG/BMP up to 16 MP. A 12 MP JPEG takes about 2 s.

**Preview:** `GET /api/display/preview` (MCP `display_get_image`) is a PNG of the whole screen in
panel colours; `dry_run` renders a candidate without touching the panel. The current image is
saved in NVS and the panel is only redrawn when the rendered frame changes (also across reboots).
The file on screen is locked against delete and overwrite.

**Redraw policy:** after boot and Wi-Fi changes the panel waits for a final Wi-Fi state (at most
25 s), so a boot costs one refresh. Toolbar changes (IP, Wi-Fi, battery 10 % steps, USB) redraw at
most once a minute; button presses redraw at once.

## Power and buttons

| Button | Action |
|---|---|
| PWR (GPIO18), short press | Toggle status screen / image screen |
| PWR, held 3 s | Power off |
| BOOT (GPIO0), held 5 s within 30 s of power-on | Forget Wi-Fi, start the soft-AP |

**Power off** (PWR held 3 s, web Power card, `POST /api/power/off`, MCP `power_off`): stop the
recorder and flush the card, show "Powered off", wait for PWR to be released, then release the
battery latch (GPIO17). **On battery the board is off** and PWR turns it on again
**[unverified on battery]**. On USB it goes to deep sleep instead, woken by PWR. `GET /api/status`
reports `power.reset_reason` and `power.wake_cause`.

**Battery:** VBAT on GPIO4, averaged every 5 s; 3.30 V = 0 %, 4.20 V = 100 %. External power is
assumed when the USB port sees a host, or VBAT stays at or above 4.15 V, or it rises (charging).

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
block cache (256 KB), and Wi-Fi/lwIP buffers. Tasks that never write flash or NVS (HTTP transfer
workers, FTP, the image task, the HTTP-sim workers and listeners, the audio I/O task, the SNMP
agent and simulator) have their stacks in PSRAM. Internal RAM keeps DMA bounce buffers (16 KB for
the SD card, only while needed), Wi-Fi static buffers, and the stacks of tasks that write NVS.

`GET /api/sys/memory` lists the heaps (internal, DMA, PSRAM: free, minimum, largest block),
every task's stack high-water mark and where it lives, and the open sockets.

**Measured** (re-measure in the soak with every service on): idle internal free about 120 KB,
minimum since boot about 90 KB, largest internal block about 49 KB, PSRAM free about 7.6 MB
(firmware db72f07 with audio, before SNMP).

**Sockets** (`CONFIG_LWIP_MAX_SOCKETS=32`; each esp_http_server instance uses 3 of its own):

| User | Sockets |
|---|---|
| Web/REST/MCP on 8080: listener, 2 control, 7 connections | 10 |
| FTP: listener, 2 control, 2 passive listeners, 2 data | 7 |
| Simulated HTTP on 80: listener, 2 control, 3 connections | 6 |
| Simulated HTTPS on 443: listener, 2 control, 2 TLS sessions | 5 |
| SNMP: trap sender during a send (the agent uses a raw lwIP PCB) | 1 |
| **Most at once** | **29 of 32** |

12 sockets are open at idle.

**Flash:** `phy_init` 4 KB at 0xF000, factory app 7.75 MB at 0x10000, `nvs` 192 KB at 0x7D0000.
No OTA.

## Building and flashing

Needs PlatformIO (pioarduino platform with ESP-IDF 5.5).

    pio run                      # build
    pio run -t upload            # flash over USB
    pio device monitor           # serial log, 115200

- After editing `sdkconfig.defaults`, delete `sdkconfig.esp32s3epaper154g` so the defaults apply.
  A change that affects lwIP structures (for example `MIB2_STATS`) needs a clean build.
- After a partition-table change, run `pio run -t erase` once before uploading.
- **Web app:** `components/web_ui/web/` (`index.html`, `app.css`, `js/*.js`, one file per tab).
  `tools/build_web.py` (a PlatformIO pre-script) bundles and gzips it into
  `components/web_ui/web_assets.c` (git-ignored). With plain ESP-IDF run it by hand.
- **Version label:** `tools/fw_version.py` writes `git describe --always --tags --dirty` as the app
  version on every build.
- **Host tests:** `make -C test/host/http_sim test`, `make -C test/host/audio_svc test`,
  `make -C test/host/snmp_sim test`.
- **Device tests:** `test/device/` (`audio`, `snmp`, and `soak`: `python3
  test/device/soak/soak.py run --host <ip> --hours 24`).

## Project layout

| Path | Contents |
|---|---|
| `src/main.c` | Start-up order: NVS, board, services, buttons |
| `components/board` | Pin map, power rails, battery latch, shutdown hooks, battery ADC, I2C bus, buttons |
| `components/epd_1in54g`, `gfx` | E-paper driver, drawing and fonts |
| `components/display_svc`, `image_codec` | Display task, toolbar, image area, status screen, redraw policy; JPEG/PNG/BMP decode, scaling, dithering, PNG preview |
| `components/sys_info`, `power` | Battery, heap log; power-off sequence, deep sleep, reset reason |
| `components/sensors` | SHTC3, cache, history, calibration |
| `components/wifi_manager`, `net_services` | Station / soft-AP, fallback, scan; hostname, mDNS, SNTP, PCF85063 RTC |
| `components/http_server`, `web_ui` | esp_http_server on 8080, routes, async workers, JSON helpers; the embedded web app |
| `components/device_api` | Service functions shared by REST and MCP, and the REST routes |
| `components/mcp_server`, `mcp_tools` | JSON-RPC MCP server; the tools |
| `components/sd_service`, `ftp_server` | SD card, paths, file I/O, busy locks, events; FTP |
| `components/http_sim` | HTTP(S) simulator (portable core with host tests) |
| `components/snmp_agent`, `snmp_sim` | SNMP agent on lwIP (v2c/v3, MIBs, traps); SNMP simulation core |
| `components/audio_svc` | ES8311, I2S, WAV recorder, WAV/MP3 player, live frames, beeps |
| `docs/EPAPER154G-MIB.txt` | The private MIB |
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
| SD card not seen | FAT only (no exFAT); check `GET /api/sd`; reinsert (a new card is mounted within 3 s) |
| Device rebooted by itself | `GET /api/status` `power.reset_reason` (`panic`, `int_wdt`, `task_wdt`, `brownout`); the serial log has the backtrace |
| Memory questions | `GET /api/sys/memory`; `?print=1` prints the internal heap map to the serial log |

## Not yet verified

To be checked on the device (and removed from this list) before this README is final:

- Audio: recording, WAV/MP3 playback, live listen (latency, gaps over 10 min), alert beeps,
  power-loss header repair; microphone slot and output level.
- SNMP agent: v2c and v3 at every security level, read-only SET refusal, `ifIndex` stability,
  HC counters, the SD entity row, traps and informs to `snmptrapd`.
- SNMP simulation: recorded walks walk back identical, 100k-OID file speed, FTP replacement
  within 2 s, live edits and save.
- Everything at once and the 24 h soak (`test/device/soak`): memory numbers above, socket peak.
- PWR power-off on battery and PWR wake; Wi-Fi lost-link fallback with a real outage.
- Physical SD card pull and reinsert while the web app is open.
- FTP with FileZilla, WinSCP and Windows Explorer.
- Interlaced PNG; panel colours against the dither palette.

## License

Apache License 2.0, see [LICENSE](LICENSE). The e-paper fonts come from Waveshare's examples
(ST BSD licence, header kept in the font files).

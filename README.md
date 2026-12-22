# esp32s3epaper1.54G

PlatformIO + ESP-IDF 5.5 firmware for the
[Waveshare ESP32-S3-ePaper-1.54G](https://docs.waveshare.com/ESP32-S3-ePaper-1.54G).
`PLAN.md` (kept out of git) is the full design; this file describes what works today.

## Status

| Feature | State |
|---|---|
| Board pins, power rails, battery voltage and % | works |
| E-paper driver (power on, refresh, deep sleep, power off per refresh) | works (~21 s per refresh) |
| `gfx`: text (Waveshare fonts), lines, rectangles, 7x7 glyphs | works |
| Display service: toolbar, image area, status screen, redraw policy | works |
| Screen images: JPEG (baseline) / PNG / BMP from the SD card, web upload or MCP base64; rotate, fit/fill/stretch, Floyd-Steinberg or nearest colour to the 4 colours; PNG preview and dry run; drawing; clear | works (preview checked against the panel frame; the look of the panel itself needs a human eye) |
| PWR button: short press toggles the status screen | works |
| PWR long press (3 s), REST and MCP: power off (page, battery latch; deep sleep on USB) | works on USB (deep sleep and timer wake tested); battery cut-off and PWR wake need a hand on the button |
| SHTC3 temperature/humidity: 10 s sampling, 24 h history, calibration offsets | works (log only; web/MCP/SNMP later) |
| Wi-Fi: station or open soft-AP, 20 s fallback, periodic retry, BOOT reset | works |
| mDNS `simstation-154g.local` (`_http._tcp`, `_mcp._tcp` on 8080) | works |
| Time: Europe/Bucharest local time, PCF85063 RTC (UTC) at boot, SNTP on every reconnect and hourly, RTC set from SNTP | works |
| HTTP server on 8080, embedded web app (Status, Wi-Fi, SD card, Screen, Simulation (HTTP part) tabs; others placeholders) | works |
| SD card: mount at boot and on demand, insert/remove detection, REST (streamed, any size, Range), web file browser, MCP tools | works (physical insert/remove not tried yet) |
| REST API: status, Wi-Fi, sensors (values, history, calibration), display and images, reboot | works |
| MCP server `POST /mcp` (Streamable HTTP, stateless, tools only): system, Wi-Fi, sensor, display tools | works |
| FTP server on 21 (passive, 2 sessions, resume, read-only mode), Services card, REST and MCP | works (python ftplib and curl; FileZilla/WinSCP/Explorer not tried yet) |
| HTTP(S) simulator on 80/443: profiles from `/sdcard/http`, routes, `www/` with gzip, live edits, TLS (profile pair or device certificate), REST and MCP | works |
| Audio (ES8311): WAV recorder, WAV/MP3 player (SD or MCP base64), live listen over WebSocket, alert beeps; Audio tab, REST, MCP | works by measurement (recording, playback of all formats, MCP base64, live listen, stalled listener, busy rules, memory); **not yet heard**: see [docs/audio-checklist.md](docs/audio-checklist.md) |
| SNMP agent (v2c/v3, read-only MIBs, traps on request), SNMP simulation from `/sdcard/snmp`, SNMP and Simulation tabs, REST, MCP | works (device tests `test/device/snmp/01`-`13` pass; see "Verified on the device" in both SNMP sections) |

## Build, flash, monitor

    pio run                      # build
    pio run -t upload            # flash over USB (/dev/ttyACM0)
    pio device monitor           # serial log, 115200

After editing `sdkconfig.defaults`, delete `sdkconfig.esp32s3epaper154g` so the defaults apply.

**Web app build:** the page lives in `components/web_ui/web/` (`index.html`, `app.css`,
`js/*.js`, one file per tab). `tools/build_web.py` inlines CSS and JS into one page, gzips it
and writes the byte array `components/web_ui/web_assets.c` (git-ignored). PlatformIO runs it
before every build (`extra_scripts = pre:tools/build_web.py`), rewriting the file only when
the content changes. With plain ESP-IDF run `python tools/build_web.py` after editing the web
files. A generated C source is used instead of `EMBED_FILES` by choice: PlatformIO's ESP-IDF
builder generates embedded-file sources only when they are missing, so a plain C file that
SCons tracks by content is the safer way to get web edits into every build.
After a partition-table change, run `pio run -t erase` once before uploading.

**Firmware version label:** `tools/fw_version.py` (also a pre-script) writes
`git describe --always --tags --dirty` to the git-ignored `version.txt`, which ESP-IDF uses as
the app version, and forces a CMake reconfigure when it changes (PlatformIO would otherwise
keep the version of the last configure). A build from a committed tree is labelled with the
commit hash; uncommitted changes to tracked files add `-dirty`. Untracked or ignored files
do not.

## Ports and URLs

| Port | Service | State |
|---|---|---|
| TCP 8080 | Web app `/`, REST `/api/*`, MCP `/mcp` | works |
| TCP 80 / 443 | Simulated HTTP / HTTPS device (`/sdcard/http/<profile>/`) | works |
| TCP 21 (+ 50000-50009 passive data) | FTP (SD card) | works |
| UDP 161 | SNMP v2c/v3: the board, and simulated agents selected by community / v3 user | works |
| UDP 5353 | mDNS: `simstation-154g.local` | works |

## Wi-Fi

**First boot:** with no saved network the device starts an **open** soft-AP (no password)
named `SimStation-154G-XXXX`, where `XXXX` is the last 4 hex digits of the station MAC
(for example `SimStation-154G-7438`). It is at `192.168.4.1`; the e-paper shows the status
screen with the SSID and addresses. Anyone in range can join it: use it on a trusted site.

**Station:** a saved network is joined at boot. Without an IP after 20 s the device falls back
to the open soft-AP for this boot (the saved network is kept). While in that fallback, and only
while nobody is connected to the soft-AP, the station is retried every 5 minutes (the AP is
down for up to 20 s during each try). A station link that drops after it was up gets the same
20 s fallback (tested on the device: fallback and the 5-minute retry; the lost-link case
has not been tested with a real router outage yet).

**Forget Wi-Fi with the BOOT button:** press and hold BOOT for 5 s within the first 30 s after
power-on (or reset). The saved network is erased and the soft-AP starts. BOOT is a strapping
pin, so it must be pressed *after* the board has started: held through a reset it starts the
ROM download mode instead.

**Power save:** on USB power the station runs without modem sleep (`WIFI_PS_NONE`), so REST
and MCP round trips do not wait for the AP's DTIM beacons (on USB, 50 `GET /api/wifi` 1 s
apart: p95 23 ms, was 640 ms). On battery it uses `WIFI_PS_MIN_MODEM`, except while a
transfer or live listen holds it off. The switch follows the battery task's `usb` flag,
checked every 5 s: USB host present, or a full or rising battery voltage, so after unplugging a
full battery it can take minutes to switch to `min_modem` (the battery side is not yet
verified on the device). `GET /api/status` and `/api/wifi` show it in
`wifi.station.power_save`: `mode` (`none` / `min_modem`), `usb_override`, `holds`.

**Hostname:** `simstation-154g` by default (DHCP hostname and mDNS `simstation-154g.local`),
stored in NVS. mDNS also advertises `_http._tcp` and `_mcp._tcp` on port 8080.

**Interfaces:** both network interfaces (station `WIFI_STA_DEF`, soft-AP `WIFI_AP_DEF`) are
created at boot and never destroyed, although only one runs at a time. ESP-IDF adds the lwIP
netif when an interface *starts* and removes it when it stops, so lwIP's `netif->num` grows
on every mode switch (seen on the device: soft-AP index 2, then station index 3). The SNMP
`ifIndex` will therefore be mapped by interface (1 = station `wlan0`, 2 = soft-AP `ap0`),
never by the lwIP number.

## Web app

Open `http://simstation-154g.local:8080/` (or `http://<ip>:8080/`; in soft-AP mode
`http://192.168.4.1:8080/`). A single page (about 8 KB gzipped) that works at phone width:

- **Status:** temperature and humidity with age, a 1 h / 6 h / 24 h chart (inline SVG, one
  point per minute, history starts at boot), calibration offsets; device, chip, firmware,
  uptime and UTC time; network; power; memory; display state, "toggle status screen" and
  reboot.
- **Wi-Fi:** current connection, scan (click a network to fill its name), connect (saved or
  until reboot), forget, hostname.
- **SD card:** card info (type, file system, free space, serial, bus) with mount/unmount;
  a Services card with the FTP switch, read-only switch, URL, sessions and counters;
  file browser with breadcrumbs, upload (button or drag and drop, one file at a time with a
  progress bar and rate), download, open in the browser, rename/move, delete, new folder,
  "show on the e-paper" (▣) on JPEG/PNG/BMP files.
- **Screen:** what the panel shows (a PNG rendered by the device, refreshed when the screen
  changes) with the current image, its options, the source size and the last refresh; status
  screen on/off; clear the image area to a colour. **New image:** upload a file (button or drag
  and drop) or pick one from `/images` on the card; rotate (0/90/180/270), fit (fit = whole
  image with white bars, fill = crop, stretch) and dithering (Floyd-Steinberg or nearest
  colour); every change shows a live preview rendered by the device (dry run, the panel is not
  touched); **Apply** saves an upload to `/images/` and shows it. Uploads are re-encoded in the
  browser first: drawn on a white canvas (transparency over white, as on the device), scaled to
  at most 800 px and saved as a baseline JPEG (`canvas.toBlob`), so progressive JPEGs and big
  photos work and travel fast.
- **Status:** the Display card has a thumbnail of the screen (click: Screen tab) and the current
  image.
- **Simulation:** two sections. *SNMP datasets*: dataset list with upload,
  enable/writable, parse messages, re-index; OID browser with live edits, save and discard. *HTTP(S) device*:
  active profile (select and activate; a profile with unsaved edits asks before switching),
  state, errors and warnings, listener links and counters, HTTP/HTTPS enable and ports;
  HTTPS identity (source, SHA-256 fingerprint, subject, SANs, validity, error) with "New device
  certificate"; the route table in match order with hits (edit, move up/down, test, delete,
  add) and an editor for method, path, status, delay, inline body or body file, content type,
  headers and label; Save / Discard with the dirty state, and on a conflict "Reload from card"
  or "Overwrite the card's file"; "Test a request" (method, URI, accept gzip) shows the status
  line, headers and the first 2 KB of the body, computed on the device without the network.
- **Audio:** recorder (rate, stop-after, mic gain, timer, level meter), now-playing bar (pause,
  stop, volume), live listen (WebSocket + WebAudio, ~200 ms buffer, level meter), alert beep
  settings with a test button, and the recordings in `/recordings` (play on the device or in the
  browser, download, rename, delete). See [Audio](#audio).
- **SNMP:** agent settings, system strings, ifAlias, entity aliases and asset IDs, v3 users
  (passwords never shown), engine, send-trap form, counters (see "SNMP agent").

**Layout:** cards flow in CSS columns (masonry, so a tall card leaves no gaps beside it): 3 on
the Status, Audio and SNMP tabs, 2 on the others, 2 below 900 px and 1 below 560 px; wide cards (charts, file
browser, route table) span all columns. `app.css` has a few shared primitives instead of per-element margins: `.row` (flex,
centred, wrapping; fields with a label above the control line up on the controls), `.stack`
(column), `.form-grid` (label | control, one column under 520 px), `.actions` (right-aligned
buttons), one control height (`--ctl-h`) for inputs, selects and buttons, cards as flex
columns with one gap, tables with fixed column widths (`<colgroup>`) so size, date and action
columns line up, and long names cut with an ellipsis (full name in the tooltip). No page
scrolls sideways at 400 px (the route table scrolls inside its card).

The server (`http_server`) listens on 8080 with control port 32780 (other httpd instances
will use other control ports), wildcard URI matching and room for 112 routes. Each service
registers its own routes with `http_server_register()`. Unknown paths get a JSON 404.

## REST API (port 8080)

JSON in and out; no authentication. Errors are `{"error": "..."}` with a 4xx/5xx status.

| Method and path | Purpose |
|---|---|
| `GET /api/status` | Device, chip, firmware, uptime, time, memory, battery, sensors, Wi-Fi, display |
| `GET /api/time` | UTC and local time, POSIX time zone, source, last NTP sync, RTC drift |
| `POST /api/time` | `{"tz": "EET-2EEST,M3.5.0/3,M10.5.0/4"}` sets and saves the time zone |
| `GET /api/wifi` | Mode, station (SSID, IP, RSSI, MAC), soft-AP, hostname, URLs |
| `GET /api/wifi/scan` | Nearby networks (takes ~3 s) |
| `POST /api/wifi` | `{"ssid","password","persist":true}` joins a network 1 s after the reply; `{"hostname"}` renames |
| `DELETE /api/wifi` | Forget the saved network, start the open soft-AP |
| `GET /api/sensors` | Temperature, humidity, age, read counters, calibration |
| `GET /api/sensors/history?minutes=60&points=240` | `[age_min, temperature_c, humidity_pct]`, oldest first, averaged to `points` |
| `POST /api/sensors/calibration` | `{"temp_offset_c": -3.5, "rh_offset_pct": 4}` (either may be omitted) |
| `GET /api/display` | Screen, current image (`kind` file/color/none, `path`, `rotate`, `fit`, `dither`, `source` format and size, `missing`), toolbar, refresh state and count, `last_refresh` (local time), `last_job` (kind, ms, PSRAM peak, internal minimum) |
| `POST /api/display/status` | `{"on": true}` / `{"on": false}`; empty body toggles |
| `POST /api/display/image` | JSON `{"path": "/images/a.jpg", "rotate": 90, "fit": "fill", "dither": "none", "dry_run": false}` shows a file from the card; any other body is the image itself (`?name=&rotate=&fit=&dither=&dry_run=1`, at most 4 MB), saved as `/images/<name>.<ext>` (or `upload-<time>`; `-1`, `-2` ... if taken) and shown. `dry_run` answers `image/png` (the whole screen as it would be, header `X-Image-Info`) and changes nothing. Errors: 404 no such file, 409 busy, 413 too large, 415 progressive JPEG / unsupported format |
| `GET /api/display/preview` | `image/png` 200x200 of the screen as it is now (or as it will be after the refresh in progress) |
| `POST /api/display/clear` | `{"color": "white"}` (white, black, yellow, red): the image area in one colour |
| `POST /api/display/draw` | `{"ops": [...], "dry_run": false}`: text and shapes on the image area (see `display_draw`), saved as `/images/draw-<time>.png`; `dry_run` answers `image/png` |
| `POST /api/reboot` | Reboot after 1 s |
| `GET /api/sys/memory` | Heaps (internal, DMA, PSRAM: free, minimum, largest block) and every task's stack high-water mark; `?print=1` also prints the internal heap map to the serial log |
| `GET /api/sd` | Card: mounted, type, file system, capacity, total/free/used bytes, CID (name, serial, date), bus |
| `GET /api/sd/list?path=/images&offset=&limit=` | Folder entries `{name, dir, size, mtime, modified}` (limit 0 = all) |
| `GET /api/sd/file?path=` | Download (streamed; `Content-Length`, `Range: bytes=` gives 206; `&download=1` adds `Content-Disposition`) |
| `PUT /api/sd/file?path=` | Upload the raw body (any size, `Content-Length` required; `&overwrite=0` refuses an existing file). Written to `<path>.upload`, then renamed, so a failed upload never leaves a partial file under the real name. 201 with size and time |
| `DELETE /api/sd/file?path=` | Delete a file or an empty folder |
| `POST /api/sd/mkdir` | `{"path": "/a/b", "parents": true}` |
| `POST /api/sd/move` | `{"from": "/a.txt", "to": "/b/a.txt"}` (fails if `to` exists) |
| `POST /api/sd/mount` | `{"mount": true}` mounts; `{"mount": false}` unmounts (409 while files are open) |
| `GET /api/ftp` | FTP state: enabled, running, read-only, passive ports, idle timeout, URL, sessions, counters |
| `POST /api/ftp` | Any of `{"enabled", "read_only", "pasv_min", "pasv_max", "idle_timeout_s"}` (saved, applied at once) |
| `GET /api/sim/http` | Simulator: profile, state (`ready`, `dirty`, `conflict`, `error`, `no_profile`, `no_card`), errors and warnings, listener config and state, TLS source, counters, `profiles` |
| `POST /api/sim/http/profile` | `{"name": "lab", "force": false}` makes a profile active (409 while the current one has unsaved edits, unless `force`) |
| `GET /api/sim/http/routes` | Routes in match order with `index` and `hits`, `dirty`, `conflict` |
| `POST /api/sim/http/routes` | `{"route": {...}, "index": n, "insert": false}`: replace `routes[n]`, insert before it (`insert`), or without `index` replace the route with the same method and path, else append. Answers the routes and `index` |
| `DELETE /api/sim/http/routes?index=n` | Remove a route (or `?method=GET&path=/x`) |
| `POST /api/sim/http/save`, `POST /api/sim/http/discard` | Write `routes.json` (`{"force": true}` overwrites a file changed on the card: 409 otherwise), or drop the edits |
| `POST /api/sim/http/config` | Any of `{"http_enabled", "https_enabled", "http_port", "https_port"}` (saved, applied at once; 8080 and 21 are refused) |
| `GET /api/sim/http/tls`, `POST /api/sim/http/tls/regenerate` | HTTPS identity (source, SHA-256 fingerprint, validity, subject, SANs, error); new device certificate |
| `POST /api/sim/http/test` | `{"method": "GET", "uri": "/x?y=1", "accept_encoding": "gzip", "max_body": 1024}`: runs a request through the simulator without the network; status, headers, matched route or file, first bytes of the body |
| `POST /api/power/off` | Power off (see Buttons). Optional `{"wake_after_s": n}`: on USB also wake after n s (for remote tests) |

Examples:

    curl http://simstation-154g.local:8080/api/status
    curl "http://simstation-154g.local:8080/api/sensors/history?minutes=1440&points=120"
    curl -X POST -d '{"ssid":"MyNet","password":"secret123"}' http://192.168.4.1:8080/api/wifi
    curl -X POST -d '{"temp_offset_c":-3.2}' http://simstation-154g.local:8080/api/sensors/calibration
    curl -T photo.jpg "http://simstation-154g.local:8080/api/sd/file?path=/images/photo.jpg"
    curl -o rec.wav "http://simstation-154g.local:8080/api/sd/file?path=/recordings/rec.wav"
    curl "http://simstation-154g.local:8080/api/sd/list?path=/images"
    curl -H 'Content-Type: application/json' -d '{"path":"/images/photo.jpg","fit":"fill"}' \
      http://simstation-154g.local:8080/api/display/image
    curl --data-binary @photo.jpg -o preview.png \
      "http://simstation-154g.local:8080/api/display/image?dry_run=1&rotate=90"
    curl -o screen.png http://simstation-154g.local:8080/api/display/preview

The station password is never returned by any endpoint.

## MCP server

`POST http://simstation-154g.local:8080/mcp` (or `http://<ip>:8080/mcp`): MCP Streamable
HTTP, JSON-RPC 2.0, plain JSON replies (no SSE), stateless, tools only, no authentication.
Protocol versions 2025-06-18, 2025-03-26 and 2024-11-05.

**Request size:** a request may be up to **2 MB** (about 1.5 MB of binary data as base64);
all MCP requests in flight together may use **3 MB**. Both limits are checked from
`Content-Length` before anything is allocated, and bodies live in PSRAM:

| Case | Reply |
|---|---|
| Body over 2 MB | HTTP 413 + JSON-RPC error `-32600` "Request body N B exceeds the 2048 KB limit; send large files in chunks (sd_write) or over FTP" |
| Body fits, but the 3 MB budget is used by requests still arriving or running | HTTP 503 + `Retry-After: 2` + JSON-RPC error `-32000` "device memory busy, retry (...)" |

A refused body of up to 4 MB is read and dropped so the client gets the reply (closing the
connection with unread data would reset it first); a bigger one gets the reply and a close.
Measured: 1.9 MB request 200 in 2.7 s; 2.1 MB 413; three 1.5 MB requests at once: two 200
(2.7 and 3.0 s), one 503; internal heap stayed at 172-175 KB free meanwhile (PSRAM went down
to 3.4 MB free and back).

**Where calls run:** requests up to 32 KB are received and executed in the web server task, so
a `wifi_scan` (about 3 s) briefly holds the web app. Bigger ones are received by one of the
two HTTP transfer workers and executed by the `mcp` task (6 KB internal stack, because tools
may write NVS), so the web app keeps answering while a megabyte arrives. Tool calls still run
one at a time (one mutex).

Client configuration (Claude Code, Claude Desktop and other MCP clients):

```json
{ "mcpServers": { "simstation": { "type": "http", "url": "http://simstation-154g.local:8080/mcp" } } }
```

or `claude mcp add --transport http simstation http://simstation-154g.local:8080/mcp`. If the
client host cannot resolve `.local` names, use the IP shown on the e-paper.

| Tool | Does |
|---|---|
| `device_info` | Same as `GET /api/status` |
| `reboot` | Reboot after 1 s |
| `power_off` | Power off like a 3 s PWR press (`confirm: true`; optional `wake_after_s` for tests on USB) |
| `time_configure` | Clock state; `tz` (POSIX string) changes the time zone |
| `wifi_status` | Same as `GET /api/wifi` |
| `wifi_scan` | Nearby networks |
| `wifi_configure` | `ssid`, `password`, `persist` (join a network) and/or `hostname` |
| `wifi_forget` | Forget the network, start the open soft-AP (`confirm: true` required) |
| `sensor_read` | Temperature, humidity, age |
| `sensor_history` | `minutes` (1..1440), `points` (2..120): `[age_min, temperature_c, humidity_pct]` |
| `sensor_set_calibration` | `temp_offset_c`, `rh_offset_pct` |
| `sd_info` | Card state, capacity, free space, CID |
| `sd_list` | `path`, `offset`, `limit` (1..1000, default 200) |
| `sd_read` | `path`, `offset`, `length` (at most 256 KB per call), `encoding` auto/text/base64; returns `data`, `size`, `eof` |
| `sd_write` | `path`, `data`, `encoding` text/base64, `mode` overwrite/create/append. Large files: chunks of up to ~512 KB of base64, first `overwrite`, then `append` (MCP requests are capped at 2 MB) |
| `sd_delete`, `sd_mkdir` (`parents`), `sd_move` (`from`, `to`) | As the REST calls |
| `ftp_status` | Same as `GET /api/ftp` |
| `ftp_configure` | `enabled`, `read_only`, `pasv_min`, `pasv_max`, `idle_timeout_s` |
| `display_status` | Same as `GET /api/display` |
| `display_set_image` | `path` (a file on the card) or `data` (base64 JPEG/PNG/BMP, up to about 1.5 MB; saved as `/images/<name or upload-time>.<ext>`), `rotate` 0/90/180/270, `fit` fit/fill/stretch, `dither` floyd-steinberg/none, `dry_run`: returns the PNG of the screen as it would be (image content) and changes nothing. Progressive JPEG: error "progressive JPEG not supported; re-encode as baseline". A call with `path` is a small request, so it runs in the web server task and the web app waits for the decode (2 s for a 12 MP JPEG, up to about 14 s for a 16 MP PNG) |
| `display_get_image` | PNG (image content, `image/png`) of the whole screen as it is now |
| `display_draw` | `ops` (1..64, in image-area coordinates 0..199 x 0..189): `{op:"clear",color}`, `{op:"text",x,y,text,size:8/12/16/20/24,color,bg}`, `{op:"rect",x,y,w,h,color,fill}`, `{op:"line",x,y,x1,y1,color}`; drawn on the current image and saved as `/images/draw-<time>.png` (shown 1:1, survives a reboot); `dry_run` returns the PNG only |
| `display_clear` | `color` (default white): the image area in one colour |
| `display_show_status` | `on` (default true): status page or back to the image |
| `http_sim_status` | Same as `GET /api/sim/http` (with the profiles) |
| `http_sim_select_profile` | `name`, `force` |
| `http_sim_list_routes` | Routes with index and hits |
| `http_sim_set_route` | `route` (a routes.json route), `index`, `insert` |
| `http_sim_remove_route` | `index`, or `method` and `path` |
| `http_sim_save`, `http_sim_discard` | `force` (save) |
| `http_sim_configure` | `http_enabled`, `https_enabled`, `http_port`, `https_port` (pass only what changes) |
| `http_sim_tls_info` | HTTPS identity; `regenerate: true` creates a new device certificate |
| `http_sim_test` | `method`, `uri`, `accept_encoding`, `max_body`: a request without the network |

Quick test with curl:

    curl -s -X POST -H 'Content-Type: application/json' \
      -d '{"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"sensor_read"}}' \
      http://simstation-154g.local:8080/mcp

Tools live with their service: a component builds a `mcp_tool_t` array and registers it with
`mcp_tools_register_array()` at boot; handlers call the same `device_api` functions as REST.

## SD card

TF slot on SDMMC 1-bit (CLK 39, CMD 41, D0 40) at 40 MHz, FATFS with long file names,
mounted at `/sdcard` (component `sd_service`). FAT12/16/32 cards only: exFAT is not enabled
in this ESP-IDF build, and the firmware never formats a card.

**Layout:** created on every mount if missing:

| Folder | Used by |
|---|---|
| `/images` | screen images: uploads from the web app and MCP, drawings (`draw-<time>.png`) |
| `/recordings` | audio recordings (Phase 9) |
| `/snmp` | simulated SNMP datasets (`.snmprec`, `.walk`) (Phase 11) |
| `/http` | simulated HTTP(S) profiles: `/http/<profile>/{routes.json, www/, tls/}` |

**Paths:** REST, MCP and FTP take paths relative to the card root (`/images/a.png`).
Repeated slashes and `.` are folded; `..`, backslash, `:`, control characters and `*?"<>|`
are rejected (400), so nothing outside `/sdcard` can be reached. Names ending in a dot or a
space are refused (FAT would silently strip them).

**Card in and out:** there is no card-detect pin. A mounted card is checked every 2 s
(CMD13); a card that stops answering is reported removed and unmounted once its open files
are closed. Without a card a mount is tried every 3 s, so a card inserted later is picked up.
`POST /api/sd/mount {"mount": false}` (or Unmount in the web app) unmounts and keeps the card
unmounted while it stays in the slot, so it can be pulled safely; the next card inserted is
mounted automatically. Listeners (`sd_service_on_event()`) get insert/remove events with a
timestamp, for ENTITY-MIB later. Free space is counted in the background after each mount
(about 3 s on a 32 GB card) and kept current by FATFS afterwards.

**Busy files:** `sd_file_lock()` marks a file in use (a recording, the image on screen):
delete, rename and overwrite (REST, MCP, FTP) are refused (409, FTP `550 File busy`) until it
is unlocked. Locks are also compared in 8.3 form, so a FAT short alias of the same file
(`/images/MISSIN~1.PNG` for `/images/missing_test_image.png`) is refused too; before this,
`DELE` of the alias deleted a locked file.

**Transfers:** up- and downloads run in two worker tasks (esp_http_server async requests)
with 32 KB transfer buffers in PSRAM, so they have no size limit and do not hold the web
server: `/api/status` kept answering in 0.05-0.5 s during a 50 MB transfer. A third
simultaneous transfer gets 503 with `Retry-After`. During a transfer Wi-Fi modem power save
is off (`wifi_manager_perf_hold()`), and back to the power-source default afterwards.

**Memory:** transfer buffers, `FIL` objects and listing work areas are in PSRAM
(`CONFIG_FATFS_ALLOC_PREFER_EXTRAM`). The SDMMC host cannot DMA from PSRAM, and the driver's
own bounce path writes in 8 KB commands, which halved the card's write speed in tests; so
`sd_service` copies PSRAM data through one shared 16 KB internal DMA buffer, one card
command per 16 KB. End-to-end rates with PSRAM buffers matched internal buffers within the
run-to-run spread of the Wi-Fi link (20 MB, two runs each: HTTP up 1.2-1.6 vs 1.3-1.5 MB/s,
HTTP down 1.3-1.4 vs 1.2-1.4, FTP up 1.0-1.2 vs 1.0-1.2, FTP down 1.3-1.5 vs 1.3-1.4).

**Measured** (device RSSI -50 dBm; the test host is itself on Wi-Fi through the same access
point, so every byte crosses the air twice; the sha256 of the 50 MB file matched):

| Transfer | Rate |
|---|---|
| `curl -T` upload (PUT), 20-50 MB | 1.0-1.8 MB/s (the card itself writes at 1.5-3 MB/s) |
| `curl` download (GET), 20-50 MB | 1.0-1.4 MB/s (the card reads about 3.7 MB/s; the network is the limit) |
| MCP `sd_write` 1.5 MB in 384 KB base64 chunks, read back with `sd_read` | identical |

## FTP

Plain FTP on TCP 21 (component `ftp_server`), rooted at the SD card, **no authentication**:
any user name and password are accepted (`anonymous` too). Everything is in clear text: use
it on a trusted network only.

- **Passive mode only** (`PASV`, `EPSV`), data ports 50000-50009 (configurable). The address
  in the `227` reply is the one the client reached (station or soft-AP). `PORT`/`EPRT` get
  `502`.
- **Sessions:** at most 2; a third client gets `421 Too many connections`. Idle sessions are
  closed after 300 s (configurable).
- **Commands:** `USER PASS SYST FEAT OPTS PWD CWD CDUP TYPE MODE STRU PASV EPSV LIST NLST
  MLSD MLST SIZE MDTM RETR STOR APPE REST DELE MKD RMD RNFR RNTO NOOP QUIT ABOR` (and `XPWD
  XCWD XCUP XMKD XRMD ALLO STAT HELP`). `LIST` uses the Unix `ls -l` format; `MLSD`/`MLST`
  and `MDTM` give UTC times. `REST` resumes both downloads and uploads.
- **Paths:** the same rules as REST/MCP (`sd_service`); `CWD ..` works inside the card, a path
  that would leave it gets `553 Invalid path`.
- **Read-only mode** refuses `STOR`, `APPE`, `DELE`, `MKD`, `RMD` and `RNFR` with `550`.
- **Busy files** (`sd_file_lock()`: the image on the screen, the recorder later) answer
  `550 File busy` to `DELE`, `RNFR`, `STOR` and `APPE`.
- **Settings** in NVS (namespace `ftp`): enabled (default on), read-only, passive range, idle
  timeout. Change them in the web app (SD card tab, Services), with `POST /api/ftp` or MCP
  `ftp_configure`. Disabling closes the listener and the open sessions.
- Memory: session state, listings and the 32 KB transfer buffers are in PSRAM (buffers only
  while a transfer runs); the two session tasks are created once at boot with their stacks in
  PSRAM (they never write flash or NVS). `TCP_NODELAY` on the control connection; Wi-Fi
  power save off during transfers.

Examples:

    curl ftp://simstation-154g.local/                       # list the root
    curl -T notes.txt ftp://simstation-154g.local/images/    # upload
    curl -o rec.wav ftp://simstation-154g.local/recordings/rec.wav
    curl -C - -o big.bin ftp://simstation-154g.local/big.bin # resume a download
    curl -Q "-DELE /images/old.png" ftp://simstation-154g.local/

In FileZilla or WinSCP use host `simstation-154g.local` (or the IP), port 21, plain FTP,
passive mode, any user. Windows Explorer: `ftp://<ip>/`.

**Measured** with python `ftplib` (100 MB file, sha256 compared; host on Wi-Fi through the
same access point): `STOR` 1.2 MB/s, `RETR` 1.35 MB/s (curl, 20 MB: 1.9 and 1.2 MB/s).
Two 100 MB downloads at once on two sessions (about 0.7 MB/s each) both completed with
matching checksums; `/api/status` answered within 3 s meanwhile. Also tested: `REST`
resume of `RETR` and `STOR`, `APPE`, rename, `MKD`/`RMD`, a third session refused, read-only
mode, `PORT` refused, `..` escapes refused, `curl -C -` resume both ways.

## SNMP agent (UDP 161)

v2c (read community, default `public`) and v3 (USM: MD5/SHA-96, DES/AES-128, up to 8 users);
v1 is off. The agent is read-only: `sysName`, `sysContact`, `sysLocation`, `ifAlias`,
`entPhysicalAlias` and `entPhysicalAssetID` are set from the web app (SNMP tab), REST or MCP
(`snmp_set_config`). MIBs: MIB-II (system, ip, icmp, tcp, udp, snmp), IF-MIB (`ifIndex` 1 =
station `wlan0`, 2 = soft-AP `ap0`, 64-bit counters), ENTITY-MIB (the board's hardware; the SD
card row only while a card is mounted), ENTITY-SENSOR-MIB (temperature, humidity, battery
voltage, RSSI), and the private `EPAPER154G-MIB` (`docs/EPAPER154G-MIB.txt`, enterprise 99999,
configurable). Traps and informs are sent only on request (`snmp_send_trap`,
`POST /api/snmp/trap`). Each request runs as a trap job in the agent's `snmp_trap` task: the
call waits at most 5 s (MCP: 3 s by default, `wait_ms` 0..5000) and then answers with the job,
which you poll; at most 4 jobs are queued or running, and one job takes at most 60 s. The
`snmp_trap` task, its job table and one UDP socket are created at boot and kept, so a job
allocates nothing in internal RAM. A job
that reached at least one receiver plays the `trap_sent` alert beep when it ends. v3 passwords are write-only: only keys localized to the engine ID are
stored; changing the engine ID flags users `needs_password`. `snmpEngineBoots` counts boots.
A v3 user name plus the engine ID may be at most 30 bytes, so with the automatic 11-byte engine
ID a name has at most 19 characters (lwIP's usmUserTable limit, see the security notes).

**Security notes (SNMP).** No authentication anywhere is a design choice for the management
plane (REST, MCP, web), but the SNMP agent itself is hardened against hostile datagrams:
- lwIP's SNMP message parser is built from a patched copy
  (`components/snmp_agent/lwip_patched/snmp_msg.c`, changes marked `SimStation PATCH`): the
  upstream code copied a v3 msgAuthenticationParameters of any length into a 12-byte stack
  field before any check, so one unauthenticated datagram could overwrite the agent task's
  stack. Oversize v3 header fields are now parse errors. The same copy also answers a SET to
  the read-only agent with `notWritable` (upstream dropped it when SNMPv3 is compiled in).
- Every request is pre-parsed (`sa_peek.c`) to choose the view (device or dataset) and the
  write rights, and the pre-parse fails closed: malformed frames, SNMPv1 and unknown
  communities are dropped (and counted). lwIP then checks that it decoded the same version and
  community/user (`SNMP_MSG_REQUEST_CHECK`), so the two parsers can never disagree about who
  sent a packet. Frames over 1500 bytes are dropped.
- v3 users whose engine ID + name exceed 30 bytes are never visible to lwIP (they overflowed
  its usmUserTable walk); older stored users like that are kept but flagged `name_too_long`.
- Host tests: `test/host/snmp_agent` (`make test`, `make lwip`, `make lwip-unpatched`);
  device regression: `test/device/snmp/13_malformed.py`.

```sh
snmpwalk -v2c -c public simstation-154g.local system
snmptable -v2c -c public -Ci simstation-154g.local IF-MIB::ifXTable
snmptable -v2c -c public -Ci simstation-154g.local ENTITY-SENSOR-MIB::entPhySensorTable
snmpwalk -v3 -l authPriv -u ops -a SHA -A <auth pass> -x AES -X <priv pass> simstation-154g.local .1.3.6.1.4.1.99999
```

| Method and path | Purpose |
|---|---|
| `GET /api/snmp` | `{"config", "counters", "engine"}` |
| `POST /api/snmp` | Partial config: `versions` (`v2c`, `v3`), `community`, `enterprise_oid`, `engine_id` (hex, `""` = automatic), `sys_name`, `sys_contact`, `sys_location`, `interfaces[{if_index, alias}]` (at most 2), `entities[{index, alias, asset_id}]` (at most 18). Saved to NVS only when something changed |
| `GET /api/snmp/users` | v3 users: name, auth, priv, level, access, view, needs_password, name_too_long (never passwords) |
| `POST /api/snmp/users` | Add `{"name","auth":"none\|md5\|sha","priv":"none\|des\|aes","auth_pass","priv_pass","access":"ro\|rw","view":"device\|<dataset>"}`; with `"update": true` change an existing user (omitted passwords keep the keys) |
| `DELETE /api/snmp/users?name=` | Remove a user |
| `GET /api/snmp/engine` | Engine ID, boots, engine time, max message size |
| `POST /api/snmp/trap` | Send a trap or inform (same object as MCP `snmp_send_trap`, plus optional `wait_ms` 0..5000, default 5000). `200` with the result and `"job", "state": "done"` when it finished within the wait; otherwise `202` with `{"job", "state": "queued\|running", "pending", "results"}` (unfinished receivers `"status": "pending"`); `503` when 4 jobs are queued or running |
| `GET /api/snmp/trap?job=` | Poll a trap job: same object, `state` `queued`, `running`, `done` or `error`; `404` once it is gone (the last 8 finished jobs are kept) |

MCP: `snmp_get_config`, `snmp_set_config`, `snmp_list_users`, `snmp_add_user`,
`snmp_update_user`, `snmp_remove_user`, `snmp_get_engine`, `snmp_send_trap`,
`snmp_trap_status` (`{"job": <id>}`, poll a trap job).

```sh
curl -d '{"name":"ops","auth":"sha","auth_pass":"authpass1","priv":"aes","priv_pass":"privpass1"}' \
  http://simstation-154g.local:8080/api/snmp/users
curl -d '{"oid":"linkUp","varbinds":["ifOperStatus.1"],"receivers":[{"host":"192.168.1.10","version":"v2c","inform":true}]}' \
  http://simstation-154g.local:8080/api/snmp/trap
# an answer with "state":"running" (HTTP 202): poll the job until "state" is "done"
curl 'http://simstation-154g.local:8080/api/snmp/trap?job=1'
```

**Verified on the device** (2026-12-22, `test/device/snmp/`, run in the order of
`docs/integration/int-snmp.md`):

| Script | Result |
|---|---|
| `13_malformed.py` (C1 frames x50, oversize v3 fields, > 1500 B, placeholder communities, 0x84 bypass frames, inflated msgGlobalData, v1 and bad versions, usmUserTable walk, 600 fuzzed frames) | 34/34, no reset on serial, `snmpEngineBoots` unchanged |
| `01_users.sh` (REST users, no password returned, bad input refused) | 11/11 |
| `02_v2c.sh` (MIB-II, IF-MIB, ENTITY, sensors, GETBULK, v1 and wrong community time out) | 18/18 |
| `03_v3.sh` (noAuthNoPriv, MD5, SHA, SHA/DES, MD5/AES walks and tables, wrong digest, unsupportedSecLevel, unknown user, usmUserTable, boots + 1 after a reboot) | 13/13 |
| `04_readonly.sh` (v2c and v3 SET answer notWritable; config over MCP/REST visible over SNMP; survives a reboot) | 15/15 |
| `07_sd_row.sh` (18 -> 17 entity rows, `entLastChangeTime`, `ssSdPresent`) | 7/7 |
| `05_hc_counters.sh` (16 MB download: `ifHCOutOctets.1` grew by more, `ifInOctets` = HC mod 2^32) | 3/3 |
| `06_ifindex_wifi.sh` part A (station re-join: ifIndex/ifDescr stable, ifLastChange moved, HC counters continuous) | 6/6 |
| `08_traps.sh` (v2c trap and inform, v3 trap, v3 authPriv inform, timeout and retries, 25 receivers paced, trap jobs: MCP `wait_ms` 0, REST 202 + polling, 404, 503 for a 5th job) | 21/21, also on a second run against a restarted snmptrapd |

v3 crypto (authPriv walks, v3 informs) works with the agent and `snmp_trap` stacks in PSRAM,
so `SNMP_AGENT_STACK_INTERNAL` is not needed. Fixed while testing: interface counters were
always 0 (ESP-IDF's Wi-Fi glue never updates lwIP's `mib2_counters`; the agent now counts in
wrappers of the Wi-Fi netifs' `input`/`linkoutput`), and a v3 inform to a receiver that
restarted with a new engine ID failed once (the agent now re-keys from the receiver's
`unknownEngineID` report and retries in the same call).

## SNMP simulation (`/sdcard/snmp`)

Each file in `/sdcard/snmp/` is a simulated agent, named after the file:
- `<name>.snmprec`: snmpsim format `OID|type|value`, with types 2, 4, 4x, 5, 6, 64, 65, 66, 67,
  68 and 70; variation modules are served as static values;
- `<name>.walk`: the output of `snmpwalk -v2c -c public -On <host> .1 > <name>.walk`;
- optional `<name>.json`: `{"enabled": true, "writable": false, "live_uptime": true,
  "description": "..."}`.

Names are `[A-Za-z0-9._-]{1,32}`. A file named like the board's community is ignored
(flagged). Query a dataset with its name as the community, or with a v3 user whose `view` is
the dataset name. `sysUpTime.0` is the board's real uptime unless `live_uptime` is false.
Files uploaded by FTP, the web (SD card tab or Simulation tab) or MCP `sd_write`/`sd_move` are
picked up without a reboot: every writer of `/snmp` goes through `sd_service`, whose write
hook holds the dataset during the write and re-indexes it after. With MCP, upload large files
in chunks to `<name>.part`, then `sd_move` it to `<name>.snmprec`, so the dataset is indexed
once.

```sh
snmpwalk -v2c -c core-switch -On simstation-154g.local .1
snmptable -v2c -c core-switch simstation-154g.local IF-MIB::ifTable
```

| Method and path | Purpose |
|---|---|
| `GET /api/sim/snmp` | Datasets: name, file, format, state, oid_count, index_mode, warnings/errors, overlay_count, enabled, writable, flagged |
| `GET /api/sim/snmp/{name}` | One dataset plus its first 50 parse messages (line, level, text) |
| `GET /api/sim/snmp/{name}/walk?oid=&prefix=&max=&raw=` | Up to `max` (1..1000, default 100; 200 with `raw`) OIDs after `oid`, limited to the `prefix` subtree, and about 256 KB of JSON per page; rows `{oid, type, value, edit_type, edited}`; page with `oid=<next>` while `more` |
| `POST /api/sim/snmp/{name}/set` | `{"oid","type","value"}` live edit (overlay), type `i s x n o a c u t C` or a name |
| `POST /api/sim/snmp/{name}/delete` | `{"oid"}` |
| `POST /api/sim/snmp/{name}/save`, `.../discard`, `.../reindex` | Write the edits to the file (in an HTTP worker; `503` when both are busy), drop them, re-read the file |
| `POST /api/sim/snmp/{name}/configure` | `{"enabled","writable","live_uptime","description"}` (writes the sidecar) |

MCP: `snmp_sim_list`, `snmp_sim_info`, `snmp_sim_walk`, `snmp_sim_set`, `snmp_sim_delete`,
`snmp_sim_save`, `snmp_sim_discard`, `snmp_sim_configure`. `snmp_sim_save` runs in the
simulator's worker task: it answers within about 1.5 s with the dataset; if that shows
`"saving": true`, poll `snmp_sim_info` until `saving` is false (`last_save` gives the result).

**Limits:** 3 MB of PSRAM for all indexes (about 27 B per OID, roughly 110k OIDs fully
indexed; above that the index is sparse, slower, and needs a file sorted by OID); values up to
1024 bytes, OIDs up to 64 sub-identifiers over SNMP (longer ones are skipped by GETNEXT);
records up to 16 KB; up to 32 datasets; edits (web, MCP, SNMP SET on `writable` datasets) are
kept in RAM until Save, at most 512 KB of edits over all datasets together (then "out of
memory"); GETBULK answers at most 50 repetitions; only OIDs under `1.x` are reachable.

**Verified on the device** (2026-12-22): `09_datasets.sh` 31/31 (the five recordings uploaded by
FTP, indexed, bulk-walked and compared with the source: identical, except 5 winxp OIDs longer
than 64 sub-ids, which lwIP cannot carry and the agent skips; GETNEXT past the end of each
dataset answers endOfMibView), `10_dataset_v3.sh` 7/7 (v3 authPriv user with a dataset view:
walk = v2c walk = source; ro SET notWritable), `11_live_edit.sh` 24/24 (REST/MCP overlay edits,
SET on a writable dataset over v2c and v3 rw, wrongType, noCreation, ro notWritable, save,
discard, conflict after an FTP replace and the merge), `12_ftp_replace.sh` 10/10 (FTP STOR,
RNFR/RNTO, REST PUT, MCP chunked write and move, DELE during and between walks; no reboot).
Fixed while testing: datasets never became ready on the card (FATFS `fstat()` reports no
mtime, so every index build ended in "file keeps changing"; size and mtime now come from
`stat()`), and a GETNEXT or GETBULK past a dataset's last OID hung the agent task for good (an
endless loop in lwIP's `snmp_core.c` for a MIB based at `.1`; a patched copy is built from
`components/snmp_agent/lwip_patched/`).

## HTTP(S) simulator (ports 80 / 443)

The device answers on **HTTP 80** and **HTTPS 443** as a simulated device whose site lives on
the SD card (component `http_sim`). The device's own web app, REST and MCP stay on 8080.

**SD layout:** one folder per profile; one profile is active at a time (saved in NVS; default:
the saved one, else `default`, else the first folder):

    /sdcard/http/<profile>/routes.json      ordered route list (optional)
    /sdcard/http/<profile>/www/              document root for GET/HEAD no route matches
    /sdcard/http/<profile>/tls/cert.pem      optional HTTPS identity for this profile
    /sdcard/http/<profile>/tls/key.pem       (PEM, RSA or EC)

Profile names: 1 to 32 of `A-Z a-z 0-9 . _ -`, not starting with a dot.

**routes.json** is `{"routes": [ ... ]}` or a bare array (a save keeps the form):

```json
{"routes": [
  {"name": "status", "method": "GET", "path": "/api/status", "status": 200,
   "headers": {"Cache-Control": "no-store"}, "body": "{\"ok\":true}",
   "content_type": "application/json"},
  {"method": "*", "path": "/cgi-bin/*", "status": 503, "body": "busy", "delay_ms": 250},
  {"method": "GET", "path": "/firmware.bin", "body_file": "data/fw.bin"},
  {"method": "DELETE", "path": "/api/item", "status": 204}
]}
```

| Field | Rule |
|---|---|
| `method` | Required: `GET HEAD POST PUT PATCH DELETE OPTIONS` or `*` (any) |
| `path` | Required: exact (`/a/b`) or a prefix ending in `/*` (`/api/*` matches `/api` and below). Compared after `%`-decoding and removing `//`, `.` and a trailing slash. `..`, backslash, `%2F`, control characters and `*` elsewhere are refused |
| `status` | 200..599, default 200 (204/205/304 without a body) |
| `headers` | Object name: string; at most 16 and 4 KB. `Content-Type` (use `content_type`) and framing headers (`Content-Length`, `Transfer-Encoding`, `Connection`, ...) are refused |
| `body` / `body_file` | Inline text (at most 16 KB), or a file relative to the profile folder (not under `tls/`), streamed from the card in 8 KB chunks and opened on every request (any size) |
| `content_type` | Default: from the `body_file` extension; `text/plain; charset=utf-8` for `body` |
| `delay_ms` | 0..60000: wait before answering (slow devices) |
| `name` | Optional label |

Limits: 128 routes, 256 KB file. Unknown or duplicate fields are errors, and the message names
the place (`routes.json: routes[3].headers["X-A"]: value contains a control character`).

**Request handling:**
- Routes are tried in order; the first match wins. A `GET` route also answers `HEAD`
  (without a body) unless a route for the path has `HEAD` or `*`.
- A `GET`/`HEAD` that no route matches is served from `www/`: `index.html` for folders (a folder
  without the trailing slash gets `301`), content type from the extension, and a `.gz` sibling
  with `Content-Encoding: gzip` and `Vary: Accept-Encoding` when the client accepts gzip (`406`
  if only the `.gz` exists and the client refuses gzip). Only `www/` is reachable this way.
- No match: `405` with `Allow` when a route or a `www/` file exists for the path, else `404`;
  `501` for other methods (TRACE ...); `400` for a malformed or traversing path. `OPTIONS` is
  answered only by a route.
- Request bodies are read and dropped (at most 64 KB in 10 s; more gives `413` and a close).
- **Files are watched:** `routes.json` is re-checked (mtime and size) at most once a second, so
  an FTP, web or `sd_write` upload is served within about 1 s; in-flight responses finish on
  the old table. An invalid new file keeps the last good table serving and reports the error.
  Body files and `www/` are read at request time. FAT keeps mtimes to 2 s: a replacement with
  exactly the same size within 2 s of the previous write is not noticed (Discard reloads it).
- **Live edits** (web, REST, MCP) apply at once in RAM and mark the profile `dirty`; **Save**
  writes `routes.json` atomically (`.tmp`, then replace) and **Discard** re-reads it. If the
  file changed on the card while edits were pending, the state is `conflict`: Discard loads
  the card's file, Save with `force` overwrites it.
- Card removed: every request gets `503` until it is back.

**Connections:** HTTP takes 3 connections at once, HTTPS 2 TLS sessions; 3 worker tasks answer
requests (so 3 slow responses at once). Further connections wait in the TCP backlog (about 8)
until a session is free; idle keep-alive sessions are closed after 2 s when all sessions are
in use (after 30 s otherwise), so idle browsers cannot block other clients. Measured with
3 `delay_ms: 5000` requests in flight: 5 more clients on HTTP and on HTTPS all got `200` once
the slow ones finished (HTTPS 6-9 s: handshakes are serial); a burst of 12 simultaneous
connections: 11 served within 1.2 s, 1 refused. The 8080 web app keeps answering (0.1 s).

**HTTPS identity:**
- The profile's `tls/cert.pem` + `tls/key.pem` if both are present and match.
- Otherwise a **device certificate** (ECDSA P-256, self-signed, 10 years) generated once and
  kept in NVS, with SANs `simstation-154g`, `simstation-154g.local` and the IP at generation
  time (HTTPS starts once the device has an address). After the IP changes, regenerate it
  (`POST /api/sim/http/tls/regenerate`, MCP `http_sim_tls_info {"regenerate":true}` or the
  web button): the fingerprint changes and clients must trust it again.
- A broken custom pair (missing half, unreadable, key not matching) falls back to the device
  certificate and reports why in `tls.error` / `https.error`.
- `tls/` is read when HTTPS starts: after changing it, select the profile again.
- Clients must trust the self-signed certificate or skip verification (`curl -k`; browsers show
  a warning). The private key of a custom pair is readable over FTP and the web, like every
  file on the card (no authentication by design).

Examples (`<ip>` = the device):

    curl -i http://<ip>/api/status
    curl -k https://<ip>/
    curl -i -X PUT http://<ip>/x                 # 405 + Allow when /x exists for other methods
    curl --compressed http://<ip>/app.js         # www/app.js.gz with Content-Encoding: gzip
    echo | openssl s_client -connect <ip>:443 2>/dev/null | openssl x509 -noout -fingerprint -sha256 -ext subjectAltName
    curl -T routes.json ftp://<ip>/http/lab/                    # replace the routes, live
    curl -X POST -d '{"name":"lab"}' http://<ip>:8080/api/sim/http/profile

**Measured** (host on Wi-Fi through the same access point, sha256 compared): a 50 MB `www/`
file at 1.26 MB/s over HTTP and 0.61 MB/s over HTTPS; TLS handshake 0.38 s with the ECDSA
device certificate, 0.68 s with an RSA-2048 profile certificate; `routes.json` replaced over
FTP three times during a request loop every 0.1 s: picked up after 0.1-1.0 s, 66 requests,
none failed. Every method, `HEAD`, `404`, `405` + `Allow`, `501`, `301`, `302`, `413`, gzip
negotiation and the traversal attempts (`/../`, `%2e%2e`, `..%2f`, `%5c`, `%00`) were checked
over both HTTP and HTTPS.

## Socket budget

`CONFIG_LWIP_MAX_SOCKETS=32`, `CONFIG_LWIP_MAX_ACTIVE_TCP=24`. mDNS, SNTP and DNS use lwIP
PCBs, not sockets. esp_http_server uses 3 sockets of its own per instance (listener, control
send and receive), so each row below is that plus its connections. `GET /api/sys/memory`
reports `sockets` (open, tcp, udp, max).

| User | Sockets |
|---|---|
| Web/REST/MCP on 8080: listener, 2 control, 7 connections | 10 |
| FTP: listener, 2 control, 2 passive listeners, 2 data | 7 |
| Simulated HTTP on 80: listener, 2 control, 3 connections | 6 |
| Simulated HTTPS on 443: listener, 2 control, 2 TLS sessions | 5 |
| **In use at most now** | **28 of 32** |
| SNMP agent (UDP 161 netconn) and trap sender (1 socket during a send) | 2 |
| **Total with SNMP** | **30 of 32** |

Measured: 12 open at idle (6 TCP, 6 UDP); 23 at most during the all-at-once test
(8080 polling, MCP and 4 held connections, FTP upload and download, HTTP and HTTPS downloads).

## Time

- **Time zone:** local time is **Europe/Bucharest** by default (POSIX TZ
  `EET-2EEST,M3.5.0/3,M10.5.0/4`: UTC+2, UTC+3 from the last Sunday of March to the last
  Sunday of October). The TZ string is stored in NVS and applied first thing at boot; change
  it with `POST /api/time {"tz": "..."}` or the MCP tool `time_configure`. The web app and
  logs show local time; the APIs return both UTC (`...Z`) and local time with its offset
  (`2026-12-21T15:40:00+02:00`).
- **RTC:** the PCF85063 (I2C 0x51) always keeps **UTC** (converted without the time zone).
  At boot the system clock is set from it when its oscillator-stop flag is clear, so the
  clock is right without network.
- **NTP:** SNTP (`pool.ntp.org`) syncs every time the station gets an IP (also after a
  reconnect) and then every hour (`CONFIG_LWIP_SNTP_UPDATE_DELAY=3600000`). Each sync logs
  the RTC drift against NTP, writes the RTC and reads it back.
- **Reported:** `GET /api/time`, `time` in `/api/status`, MCP `time_configure` (no
  arguments): `utc`, `local`, `tz`, `tz_abbrev`, `source` (`sntp`, `rtc` or `none`),
  `last_sync_utc` / `last_sync_local`, `rtc_drift_s`.

## The display

The 1.54" panel has 4 colours and no partial refresh: every change is a full ~21 s refresh.
The panel is powered only during a refresh and keeps its picture without power.

**Image screen** (normal view):

- **Toolbar** (top 10 px, 1 px rule below):
  - left: Wi-Fi glyph (arcs; crossed out when not connected) and the IP address,
    `AP <ip>` in soft-AP mode, or `no wifi`;
  - right: battery glyph (4-level fill) and the battery % in 10 % steps, or a plug glyph
    and `USB` on external power.
- **Image area** (200x190): the current image (below), or a placeholder with the device
  name, board name, firmware version and a yellow "no image set" box.

**Screen images** (components `image_codec` and `display_svc`):

- **Sources:** a file on the SD card; an upload from the web app; base64 data from MCP. Uploads
  and MCP data are decoded first and saved to `/images/` only if they decode.
- **Decoders:** JPEG with Espressif's `esp_new_jpeg` (baseline only; a progressive JPEG gets
  "progressive JPEG not supported; re-encode as baseline"); PNG with Espressif's `libpng`
  (`CONFIG_LIBPNG_PREFER_PSRAM`), row by row: palette, grey, 16-bit, and alpha composited
  over white; interlaced PNGs need the whole picture in memory and are limited to 1 MP (not
  tested); BMP with own code: 24/32-bit and 1/4/8-bit palette, uncompressed, bottom-up or
  top-down (RLE and OS/2 BMPs are refused).
- **Pipeline:** decode, then crop to the used part (fill), box-filter by whole factors, scale
  bilinearly to the target, rotate (0/90/180/270 clockwise), letterbox in white (fit), dither
  (Floyd-Steinberg or nearest colour) to black, white, yellow `(230,200,0)` and red
  `(190,30,30)` (`IMG_PAL_*` in `image_codec.h`; tune them to the panel), pack to 2 bits per
  pixel. A big JPEG is decoded at 1/2, 1/4 or 1/8 by the decoder itself, so a 12 MP photo is
  decoded at 504x376 and never needs full-size RGB in memory.
- **Limits:** JPEG files and uploaded bodies up to 4 MB (the JPEG decoder needs the whole
  file in PSRAM; some 12 MP camera files are bigger: re-save them smaller or upload through
  the web app, which scales them first); a JPEG of at most 50 MP, a PNG or BMP of at most 16 MP
  (every pixel is processed: an 8 MP PNG takes 6.9 s), 20,000 px per side; a decoded JPEG up
  to 2 MB of RGB. PNG and BMP files on the card stream from it, so their file size does not
  matter.
- **Preview:** the device renders the whole screen (toolbar + image) as a 2-bit palette PNG
  in the panel colours (`GET /api/display/preview`, MCP `display_get_image`); `dry_run` renders
  a candidate the same way without touching the panel. After the refresh, the preview of the
  shown image matched its dry run pixel for pixel (12 test images).
- **State:** the current image (path, rotate, fit, dither; or a colour) is saved in NVS. At
  boot it is decoded again from the card (8 s after start, after Wi-Fi's start-up; the panel
  waits) and the frame hash decides: an unchanged screen is not redrawn. A file missing at
  boot gives the placeholder with a red "image missing" note and the file name.
- **Busy lock:** the file on screen is locked: deleting, renaming or overwriting it over REST,
  MCP or FTP gets 409 / `550 File busy` until another image is chosen.
- **Where the work runs:** decoding, dithering, drawing, PNG encoding and the SD writes of
  uploads run in the `disp_img` task (16 KB stack in PSRAM: it never writes flash or NVS; the
  display task saves the settings), one job at a time; callers wait for it. Raw uploads
  arrive in an HTTP transfer worker; MCP requests over 32 KB in the `mcp` task.
- **Memory:** every buffer is in PSRAM (the file, the decoded picture, the intermediate image,
  rows, dither errors, PNG output). `esp_new_jpeg` asks for its working buffers in internal RAM
  first (`jpeg_calloc_inner`); the linker redirects those calls to PSRAM-first versions
  (`-Wl,--wrap`), and its colour conversion and IDCT (6 KB of IRAM, which on the S3 is taken
  from the internal heap) run from flash (`image_codec/linker.lf`). Neither changed the decode
  time measurably (12 MP: 2080 ms before, 2066 ms after; 320x240: 222 / 215 ms).

Measured (dry runs from the SD card, `GET /api/display` `last_job`; the internal minimum is
sampled every 2 ms during the job; the job includes the PNG preview encode, about 20 ms):

| Image | Decoded at | Decode + dither | Job | PSRAM peak | Internal free (lowest) |
|---|---|---|---|---|---|
| JPEG 4000x3000 (12 MP, 1.6 MB) | 504x376 (1/8) | 2066 ms | 2086 ms | 2.4 MB | 156 KB |
| JPEG 2400x1800 (1 MB, sent as 1.37 MB of MCP base64, fill) | 600x456 (1/4) | 1126 ms | 3.9 s for the whole MCP call | PSRAM free stayed above 3.4 MB during the call | 173 KB |
| JPEG 320x240 | 320x240 | 215 ms | 235 ms | 0.5 MB | 156 KB |
| PNG 3264x2448 (8 MP, streamed row by row) | full | 6872 ms | 6892 ms | 219 KB | 155 KB |
| PNG 400x300 RGB / RGBA 300x300 | full | 237 / 298 ms | 257 / 317 ms | 177 / 352 KB | 150 KB |
| BMP 400x300 24-bit / 8-bit | full | 274 / 241 ms | 293 / 260 ms | 128 KB | 150 KB |

The internal heap is not used by the pipeline itself; the dip during these jobs is
sd_service's 16 KB internal DMA buffer while the file is open. Global minimum since boot
after all the Phase 8 tests (uploads, 1.4 MB MCP requests, 12 applies with refreshes, FTP):
122,604 B (173 KB free at rest).

**Status screen** (full screen): device name, Wi-Fi state (station SSID, or `AP <ssid>`),
IP, the web (`http://<ip>:8080/`), MCP (`http://<ip>:8080/mcp`), FTP and SNMP addresses,
the mDNS hostname (`simstation-154g.local`), "Open network, no password" in soft-AP mode,
power source / battery, firmware version. Without Wi-Fi it says `Wi-Fi: not connected`.

**When it redraws:** only when the rendered screen differs from what the panel shows. A hash
of the shown frame is kept in NVS, so a reboot with nothing changed does not redraw.

- Wi-Fi settling: after boot, and whenever the station starts connecting, automatic redraws
  wait until Wi-Fi reaches a final state (station with an IP, or the soft-AP), at most 25 s.
  A boot or a reconnect therefore costs one refresh, not "no wifi" followed by the address.
- Entering soft-AP mode switches to the status screen (automatic, same timing rules).
- First boot (no hash in NVS): the status screen, 15 s after boot.
- Toolbar changes (IP, Wi-Fi up/down, battery crossing a 10 % step with 2 % hysteresis,
  checked every 5 min, USB plugged/unplugged): not sooner than 15 s after boot and 60 s after
  the previous refresh.
- Button presses: immediately (or right after a refresh in progress). Presses within 400 ms
  coalesce, so a double press that nets to no change costs nothing.

## Audio

Records the on-board microphone to `/sdcard/recordings/rec-YYYYMMDD-HHMMSS.wav` (16-bit mono,
8 to 48 kHz). Plays WAV and MP3 (MPEG-1/2 Layer III) from the SD card or sent over MCP
(`audio_play` with base64 `data`, optional `save_as`). Pause, resume, stop and volume (saved).
Live listen in the browser over the WebSocket `/api/audio/live` (16 kHz PCM). Alert beeps for
events, each switchable: MCP command (off by default), battery 20 % and 10 %, SD card inserted
or removed, Wi-Fi connected (not for the first connection after boot) or lost. Recording and
playback exclude each other (`force` overrides). Recordings survive a power cut: the header is
repaired at the next boot.

**Status: verified on the device by measurement, not yet by ear.** Checked with
`test/device/audio/audio_test.py`: 16 and 44.1 kHz recordings with exact WAV headers and no
overruns (card time 417-457 KB/s, slowest write 19 ms), playback of WAV 8/16-bit and MP3
CBR/VBR at 11-48 kHz at the right speed with 0 underruns, MCP `audio_play` of 1.41 MB, live
listen at ~15,900 samples/s with 0 frames dropped and no latency growth, a stalled listener
dropped without holding the server, the busy rules, pause/resume, and the PA_CTRL/rail levels
in the log. Not yet heard: speaker output level (`HW_OUT_VOL` 85), microphone slot
(`MIC_SLOT` 0), amplifier polarity (`pa_reverted`), beeps. Not yet run: power-loss repair
(`--power`) and a 10-minute live session. The listening checklist with the knobs is
[docs/audio-checklist.md](docs/audio-checklist.md).
`audio_play` with base64 `data` is limited by the 2 MB MCP request to about 1.45 MB of audio.

| Method and path | Body / result |
|---|---|
| `GET /api/audio` | state: mode, path, format, rate, elapsed_ms, duration_ms, level, volume, live, alerts, last_recording |
| `POST /api/audio/record` | `{rate?, max_seconds?, path?, gain?, force?}` -> `{ok, path}` |
| `POST /api/audio/record/stop` | -> `{ok, recording:{path, duration_ms, size}}` |
| `POST /api/audio/play` | `{path, force?}` |
| `POST /api/audio/pause`, `/resume`, `/stop` | stop also returns the recording when one was running |
| `POST /api/audio/volume`, `/mic_gain` | `{volume: 0..100}`, `{gain: 0..42}` (dB) |
| `POST /api/audio/beep` | `{pattern?: single/double/rising/falling, freq?, ms?, count?}` |
| `GET`, `POST /api/audio/alerts` | `{events:{sd_inserted:true, ...}, beep_level_db}` (partial updates) |
| `GET /api/audio/recordings` | `/recordings` with rate and duration |
| `GET /api/audio/live` | WebSocket: binary messages of 2 x 20 ms, 16 kHz mono s16le; `{"error":"busy"}` then close when playing or another listener is on (`?force=1` takes over) |

Errors: 409 busy, 404 no such file, 415 unsupported audio, 503 no SD card, 507 card full.

    curl -d '{"max_seconds":5}' -H 'Content-Type: application/json' http://simstation-154g.local:8080/api/audio/record
    curl -d '{"path":"/music/song.mp3"}' -H 'Content-Type: application/json' http://simstation-154g.local:8080/api/audio/play
    curl -d '{"pattern":"rising"}' -H 'Content-Type: application/json' http://simstation-154g.local:8080/api/audio/beep

MCP: `audio_status`, `audio_record_start`, `audio_record_stop`, `audio_play` (`path` or base64
`data`, `save_as`), `audio_pause`, `audio_resume`, `audio_stop`, `audio_set_volume` (and
`mic_gain_db`), `audio_list_recordings`, `audio_beep`, `audio_set_alerts`. `sd_read` fetches a
recording as base64.

## Buttons

| Button | Action |
|---|---|
| PWR (GPIO18), short press | Toggle status screen / image screen |
| PWR, held 3 s | Power off (below) |
| BOOT (GPIO0), held 5 s within 30 s of power-on | Forget the saved network, start the soft-AP |

A button held while the board starts (PWR used to power on, or to wake it) is ignored until
it has been released once, so the press that turns the board on can never turn it off again.

**Power off** (PWR held 3 s, `POST /api/power/off`, MCP `power_off`, or the Power card of the
web app), in the `power` component:

1. shutdown hooks run, newest first (`board_shutdown_register()`; the SD card service and
   the audio recorder register theirs as they are added);
2. the e-paper shows "Powered off / Press PWR to turn on" (waits for a refresh in progress;
   about 21 s);
3. it waits until PWR is released (the button powers the board by itself while pressed);
4. 200 ms later the battery latch GPIO17 goes low (as Waveshare's `08_BATT_PWR_Test`). **On
   battery the board is now off**; PWR turns it on again (normal boot);
5. still running 500 ms later means USB power: **deep sleep**, woken by PWR (GPIO18 low, ext0
   with the RTC pull-up). GPIO17 stays held low during the sleep, so unplugging USB while it
   sleeps removes all power: the board is then simply off. There is no VBUS-sense pin, so
   "wake on unplug" is not possible and is not needed.

A wake from deep sleep is a normal boot. The power-off page is not remembered as shown, so the
next boot redraws the screen that was shown before (image or status). `GET /api/status`
reports `power.reset_reason` (`poweron`, `usb`, `software`, `deepsleep`, `panic`, ...) and
`power.wake_cause` (`pwr-button`, `timer`, `none`).

## Battery

VBAT on GPIO4 (x2 divider), averaged over 16 samples every 5 s by `sys_info`. Percent from a
LiPo table (3.30 V = 0 %, 4.20 V = 100 %). External power is assumed when the USB
Serial/JTAG port sees a host, VBAT stays at or above 4.15 V without falling, or VBAT rises by
more than 20 mV in 5 min (charging). A USB charger without a host and a battery that is
already full and not rising may be shown as battery.

## Sensors (SHTC3)

- Shared I2C master bus on GPIO47/48 (`board_i2c_bus()`), also for the RTC (0x51) and the
  codec (0x18). At boot the log shows which of 0x70, 0x51 and 0x18 answer.
- Every 10 s: wake, normal-mode measurement with CRC check, sleep. The latest value is
  cached (0.01 °C, 0.01 %RH, timestamp, status); after 3 failed reads in a row it is
  `unavailable`. Readers (`sensors_get`) never touch I2C.
- One average per minute into a 24 h ring buffer (1440 points) in PSRAM, lost on reboot
  (`sensors_history`). The log prints each minute's average.
- Calibration offsets (`sensors_set_calibration`, ±20 °C / ±30 %RH) live in NVS and are
  applied on read, also to past history. Default 0. The sensor sits next to the ESP32-S3, so
  it reads a few degrees high (Waveshare's example subtracts a fixed 4 °C); set the offset
  once against a reference thermometer.
- The SHTC3 ID register is read at start (`sensors_shtc3_id()`, for ENTITY-MIB later).

## Memory

Internal RAM is the scarce resource (SSL, audio and MP3 still have to fit), so everything
sizeable lives in the 8 MB PSRAM:

- **PSRAM:** HTTP/MCP bodies and cJSON, SD and FTP transfer buffers (32 KB per transfer),
  FATFS work areas and `FIL` objects (`CONFIG_FATFS_ALLOC_PREFER_EXTRAM`), FTP session state
  and listings, the display frames, sensor history, Wi-Fi/lwIP buffers
  (`CONFIG_SPIRAM_TRY_ALLOCATE_WIFI_LWIP`, so the 64 KB TCP windows cost no internal RAM),
  and any `malloc()` of 4 KB or more (`CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL=4096`).
- **PSRAM task stacks** (`CONFIG_SPIRAM_ALLOW_STACK_EXTERNAL_MEMORY`) for tasks that never
  write flash or NVS: the two HTTP transfer workers, the FTP listener and its two session
  tasks (created once at boot), the SD probe, `sys_info` and the image task `disp_img`. Tasks that write NVS (display,
  Wi-Fi manager, the httpd task that saves settings) keep internal stacks.
- **Wi-Fi RX:** 128 dynamic RX buffers (PSRAM). With 64, two uploads at once (two 64 KB TCP
  windows) ran out of them: two 1.5 MB HTTP uploads took 25-35 s each instead of about 3 s.
- **Internal only when needed:** a 16 KB DMA bounce buffer for the SD card, allocated while a
  file is open and freed when the last one closes; 16 Wi-Fi static RX buffers with an RX
  block-ack window of 16 (ESP-IDF's minimum with PSRAM; it asks for static buffers >= the
  window); Wi-Fi code runs from flash (`CONFIG_ESP_WIFI_IRAM_OPT` and
  `CONFIG_ESP_WIFI_RX_IRAM_OPT` off: IRAM comes out of the same SRAM as the heap); the httpd
  stack is 7 KB (was 10 KB; about 3 KB stay free after MCP calls).
- **HTTP simulator:** listener and worker stacks in PSRAM (HTTP 4 KB, HTTPS 10 KB with the TLS
  handshakes, 3 workers 8 KB), TLS session buffers in PSRAM (`CONFIG_MBEDTLS_EXTERNAL_MEM_ALLOC`),
  route tables and 8 KB transfer chunks in PSRAM. Internal: about 4 KB permanently, a 6 KB
  one-shot task for the first `routes.json` load and an 8 KB one-shot task that sets up the
  HTTPS identity (it writes NVS). The simulator starts once Wi-Fi has an address, after the
  start-up peak.
- **SD bounce buffer:** the 16 KB internal DMA bounce buffer is now allocated by the first read
  or write of a PSRAM buffer (not by every open), and small reads (`routes.json`, PEM files)
  go through a short internal buffer, so loading a config file costs no 16 KB block.
- **With the simulator (Phase 12)**, measured with `/api/sys/memory`: idle 162 KB internal
  free, 113 KB minimum since boot, largest block 84 KB, 12 sockets open. All at once for 143 s
  (8080 polling and MCP calls with 4 more connections held open, an FTP 50 MB upload and a
  50 MB download, 50 MB over HTTP and over HTTPS, all checksums OK): internal free at least
  135 KB, minimum since boot 103 KB, largest block at least 61 KB, 23 sockets, PSRAM free at
  least 7.3 MB, no allocation failures in the log.
- **Audio (Phase 9):** codec and I2S (DMA 4 x 256 frames per direction) take about 9.5 KB of
  internal RAM while the codec is powered (it powers down 5 s after the last use). Audio file
  I/O stages PSRAM data through its own 4 KB internal DMA buffer while an audio file is open,
  instead of sd_service's 16 KB bounce buffer. Measured on the device: idle 150 KB free,
  minimum since boot 101.8 KB, largest block 65 KB; while recording at 44.1 kHz with live
  listen and a web client polling, 135 KB free and largest block 61 KB; during WAV 48 kHz
  stereo playback 136 KB free; minimum since boot after all of it 100.3 KB. With the shared
  16 KB bounce a recording cost 26 KB, the minimum fell to 88.6 KB and the largest block to
  35 KB.
- **Static `.bss` in PSRAM (Phase 13):** `CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY` with
  `EXT_RAM_BSS_ATTR` on four large statics (route table, http_sim state, SD lock table, MCP
  tool table) moves about 24 KB of `.bss` out of internal RAM; the option also places
  lwIP, Wi-Fi and wpa_supplicant `.bss` in PSRAM. Measured on the device: idle 174.7 KB free
  (was 150.7 KB), minimum since boot 127.4 KB (was 103.5 KB), largest block 96.3 KB (was
  73.7 KB). Throughput unchanged within the link's spread (50 MB, sha256 checked, before /
  after: HTTP PUT 1359 / 1363 KB/s, GET 1407 / 1391 KB/s, FTP STOR 1389 / 1299 KB/s, RETR
  1354 / 1394 KB/s). A 15-minute mixed load (HTTP downloads, FTP STOR+RETR, REST and MCP
  polling at once) had no errors and no Wi-Fi disconnects: internal minimum since boot 121.2 KB, largest block at least 79.9 KB, slowest status poll 6.2 s.
- **SNMP agent and simulation (Phases 10/11)**: after the merge, idle 167 KB internal free,
  minimum since boot 118.8 KB, largest block 90 KB, 13 sockets. After the whole SNMP device
  suite (v3 authPriv walks, v3 informs from the PSRAM `snmp_trap` stack, five datasets indexed
  and walked, live edits, FTP replaces): minimum 112.5 KB, largest block 88 KB, PSRAM free 6.9 MB.
  Stacks: `snmp_agent` (10 KB, PSRAM) 3.9 KB left at least, `snmp_sim` (6 KB, PSRAM) 2.1 KB.
  Throughput after the SNMP merge (50 MB, sha256, three runs): downloads unchanged (HTTP GET
  1431-1469, FTP RETR 1225-1457 KB/s), uploads about 10-13 % lower than before the merge (HTTP
  PUT 1150-1192 against 1359, FTP STOR 1199-1258 against 1299-1389 KB/s). Phase 13 bisected it
  with interleaved runs (each round flashes every build in turn; 30 MB HTTP PUT + FTP STOR, 2 runs
  per flash; the Wi-Fi link alone varies by +-10 % between runs, so only same-round comparisons
  count). With every lwIP statistics group on (`CONFIG_LWIP_STATS`), uploads were 8 % below the
  pre-SNMP firmware (mean 1194 against 1295 KB/s, 8 runs each); with the unused groups off and
  the counter wrapper removed 1 % below (1279); the SNMP tasks alone off, stats on: 5 % below
  (1231). The SNMP MIBs read only lwIP's `mib2` group, so the other groups (link, etharp, ip,
  icmp, igmp, udp, tcp, sys, ip6, nd6, mld6) are now off build-wide (root `CMakeLists.txt`;
  `lwip_stats` shrinks from 532 to 192 bytes of PSRAM `.bss`, MIB-II counters unchanged). The
  receive-path counter wrapper costs nothing measurable and stays (6 runs each, same rounds:
  pre-SNMP 1313, now 1251, now without the wrapper 1254 KB/s mean of PUT and STOR; PUT 1234
  against 1333, STOR 1268 against 1293).
  A trap job whose `trap_sent` beep powers the codec leaves small long-lived internal
  allocations behind: idle largest block 90 -> 80 KB after one trap (free memory returns). Quick soak with SNMP: 10 min, all jobs (REST, MCP, SD, FTP, HTTP/HTTPS, SNMP walks incl. v3 authPriv and a dataset, e-paper, audio, live listen) at once: 683 operations, 0 errors, no reboot, no leak trend; internal minimum since boot 95.5 KB, largest block down to 56 KB (it stays there after the run: fragmentation, open for phase 13).
- `GET /api/sys/memory` lists the heaps (internal, DMA, PSRAM: free, minimum, largest block)
  and every task with its stack high-water mark and where its stack lives;
  `?print=1` also prints `heap_caps_print_heap_info()` to the serial log.

Measured with `GET /api/status` / `/api/sys/memory` (internal heap, bytes) and 20 MB
transfers from a host on Wi-Fi through the same access point. "Before" is the Phase 7
firmware; both throughput columns come from the same evening, two runs each, and the
spread between runs of one firmware is larger than the difference between the firmwares.

| | Before (Phase 7) | After |
|---|---|---|
| Idle: internal free | 132,759 | 183,603 |
| Idle: internal minimum since boot | 96,736 | 147,120 |
| Idle: largest internal block | 55,296 | 106,496 |
| During an FTP upload and an HTTP download at once: minimum | 92,056 | 131,396 |
| During that transfer: largest block | 55,296 | 90,112 |
| HTTP upload / download (MB/s) | 0.92-1.63 / 0.94-1.32 | 0.81-1.32 / 0.97-1.34 |
| FTP upload / download (MB/s) | 1.23-1.33 / 1.10-1.13 | 1.38-1.43 / 1.15-1.17 |
| FTP up + HTTP down at once (MB/s) | 0.56 + 0.58 | 0.67 + 0.77 |

The minimum includes about 32 KB that is in use only during start-up, before `app_main`.
The biggest internal users at boot: Wi-Fi start (about 70 KB: driver, static RX buffers,
task), httpd (about 13 KB incl. its 7 KB stack), the e-paper and sensor tasks with their
buses (about 11 KB). The 8 static RX buffers tried first gave 15 KB more, but ESP-IDF asks
for at least as many as the RX block-ack window (16 with PSRAM), so 16 were kept.

PSRAM against internal transfer buffers, card time only (from the device log, 20 MB): writes
9.0-14.1 s with PSRAM and the bounce buffer (three runs) against 6.5-11.0 s with internal
buffers (two runs); reads 5.5 s against 5.0 s. End to end the Wi-Fi link is the limit and
the rates stayed within its spread, so the PSRAM layout was kept.

## Flash layout

| Partition | Offset | Size |
|---|---|---|
| phy_init | 0xF000 | 4 KB |
| factory app | 0x10000 | 7.75 MB |
| nvs | 0x7D0000 | 192 KB |

The app stays at 0x10000 because pioarduino's upload step always flashes `firmware.bin` there
when the table has no `ota_0` partition.

## Components

| Component | Contents |
|---|---|
| `board` | Pin map (`board.h`), power rails, battery latch, shutdown hooks, battery ADC, shared I2C bus, button polling |
| `epd_1in54g` | 200x200 4-colour e-paper driver (from Waveshare's IDF example), power cycle per refresh |
| `gfx` | Drawing on the 2bpp frame: pixels, lines, rectangles, text, 7x7 glyphs; fonts from Waveshare (ST BSD licence, header kept) |
| `sys_info` | Battery cache (mV, %, USB), periodic heap log |
| `sd_service` | SD card: mount, insert/remove probe, card info, path rules, file I/O, busy locks |
| `ftp_server` | Passive-mode FTP on 21 over `sd_service`, 2 sessions, NVS settings, read-only mode |
| `http_sim` | HTTP(S) device simulator on 80/443: profiles, `routes.json` parser and validator, immutable route snapshots, `www/` with gzip, live edits with save/discard/conflict, mbedTLS identity (profile pair or device ECDSA certificate), esp_http_server/esp_https_server listeners with 3 PSRAM-stack workers; portable core with host tests in `test/host/http_sim` (`make test`) |
| `power` | Power-off sequence, deep sleep and wake on PWR, reset reason and wake cause |
| `image_codec` | JPEG (`espressif/esp_new_jpeg`), PNG (`espressif/libpng`) and BMP decoding, crop/scale/rotate, Floyd-Steinberg or nearest colour to the 4-colour palette, 2bpp packing, PNG encoder for 2bpp frames |
| `display_svc` | Display task, toolbar, image area (current image from the card, colour or placeholder; NVS; busy lock), status screen, redraw policy, image task (decode, preview, draw, clear) |
| `audio_svc` | ES8311 codec and I2S task, WAV recorder (crash-safe header), WAV/MP3 player (libhelix), live-listen frames, beeps and alerts; REST in `device_api/audio_api.c`, MCP in `mcp_tools/mcp_audio.c` |
| `sensors` | SHTC3 driver, 10 s sampling cache, 24 h PSRAM history, NVS calibration |
| `wifi_manager` | Ported from `esp32_mcp`: station or open soft-AP (exclusive), NVS config, 20 s fallback, retry from the fallback, scan |
| `net_services` | Hostname (NVS), mDNS, SNTP, PCF85063 RTC driver, Wi-Fi state to the display |
| `http_server` | esp_http_server on 8080, route registration API, async workers for long transfers, JSON/body/query helpers, PSRAM cJSON |
| `web_ui` | The embedded web app (`web/`, bundled by `tools/build_web.py`) served at `/` |
| `device_api` | Service functions shared by REST and MCP (status, Wi-Fi, sensors, display and images, power, SD, FTP, HTTP simulator) and the REST routes |
| `mcp_server` | Ported from `esp32_mcp`: JSON-RPC core, tool registry, result builders, PSRAM memory; `/mcp` on the 8080 server |
| `mcp_tools` | Registration helper and the system, Wi-Fi, sensor, SD/FTP, display and HTTP simulator tools |
| `snmp_agent` | lwIP SNMP app on UDP 161 (v2c/v3 USM), IF-MIB, ENTITY-MIB, ENTITY-SENSOR-MIB, private MIB, traps and informs, dataset leaf; JSON front end for REST/MCP |
| `snmp_sim` | SNMP simulation core: `.snmprec`/`.walk` datasets on the card, PSRAM OID index, block cache, overlay edits, save/discard, change detection |
| `src/main.c` | Start-up: NVS, board, services, buttons |

## Changes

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

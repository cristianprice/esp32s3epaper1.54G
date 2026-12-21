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
| Display service: toolbar, placeholder image area, status screen, redraw policy | works |
| PWR button: short press toggles the status screen | works |
| PWR long press (3 s), REST and MCP: power off (page, battery latch; deep sleep on USB) | works on USB (deep sleep and timer wake tested); battery cut-off and PWR wake need a hand on the button |
| SHTC3 temperature/humidity: 10 s sampling, 24 h history, calibration offsets | works (log only; web/MCP/SNMP later) |
| Wi-Fi: station or open soft-AP, 20 s fallback, periodic retry, BOOT reset | works |
| mDNS `simstation-154g.local` (`_http._tcp`, `_mcp._tcp` on 8080) | works |
| Time: Europe/Bucharest local time, PCF85063 RTC (UTC) at boot, SNTP on every reconnect and hourly, RTC set from SNTP | works |
| HTTP server on 8080, embedded web app (Status, Wi-Fi tabs; others placeholders) | works |
| REST API: status, Wi-Fi, sensors (values, history, calibration), display, reboot | works |
| MCP server `POST /mcp` (Streamable HTTP, stateless, tools only): system, Wi-Fi, sensor, display tools | works |
| SD, FTP, image pipeline, audio, SNMP, simulation | not yet |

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
| TCP 80 / 443 | Simulated HTTP / HTTPS site | not yet |
| TCP 21 | FTP (SD card) | not yet |
| UDP 161 | SNMP v2c/v3 | not yet |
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
- **SD card, Screen, Audio, Simulation, SNMP:** placeholders; later phases add them.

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
| `GET /api/display` | Screen, toolbar contents, refresh state |
| `POST /api/display/status` | `{"on": true}` / `{"on": false}`; empty body toggles |
| `POST /api/reboot` | Reboot after 1 s |
| `POST /api/power/off` | Power off (see Buttons). Optional `{"wake_after_s": n}`: on USB also wake after n s (for remote tests) |

Examples:

    curl http://simstation-154g.local:8080/api/status
    curl "http://simstation-154g.local:8080/api/sensors/history?minutes=1440&points=120"
    curl -X POST -d '{"ssid":"MyNet","password":"secret123"}' http://192.168.4.1:8080/api/wifi
    curl -X POST -d '{"temp_offset_c":-3.2}' http://simstation-154g.local:8080/api/sensors/calibration

The station password is never returned by any endpoint.

## MCP server

`POST http://simstation-154g.local:8080/mcp` (or `http://<ip>:8080/mcp`): MCP Streamable
HTTP, JSON-RPC 2.0, plain JSON replies (no SSE), stateless, tools only, no authentication.
Protocol versions 2025-06-18, 2025-03-26 and 2024-11-05. Bodies up to 1 MB are received into
PSRAM (larger: HTTP 413). Calls run one at a time in the web server task, so a `wifi_scan`
(about 3 s) briefly holds the web app too.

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
| `display_status` | Screen, toolbar contents, refresh state |
| `display_show_status` | `on` (default true): status page or back to the image |

Quick test with curl:

    curl -s -X POST -H 'Content-Type: application/json' \
      -d '{"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"sensor_read"}}' \
      http://simstation-154g.local:8080/mcp

Tools live with their service: a component builds a `mcp_tool_t` array and registers it with
`mcp_tools_register_array()` at boot; handlers call the same `device_api` functions as REST.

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
- **Image area** (200x190): for now a placeholder with the device name, board name,
  firmware version and a yellow "no image set" box. The image pipeline comes later.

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
| `power` | Power-off sequence, deep sleep and wake on PWR, reset reason and wake cause |
| `display_svc` | Display task, toolbar, placeholder, status screen, redraw policy, preview render |
| `sensors` | SHTC3 driver, 10 s sampling cache, 24 h PSRAM history, NVS calibration |
| `wifi_manager` | Ported from `esp32_mcp`: station or open soft-AP (exclusive), NVS config, 20 s fallback, retry from the fallback, scan |
| `net_services` | Hostname (NVS), mDNS, SNTP, PCF85063 RTC driver, Wi-Fi state to the display |
| `http_server` | esp_http_server on 8080, route registration API, JSON/body/query helpers, PSRAM cJSON |
| `web_ui` | The embedded web app (`web/`, bundled by `tools/build_web.py`) served at `/` |
| `device_api` | Service functions shared by REST and MCP (status, Wi-Fi, sensors, display, reboot) and the REST routes |
| `mcp_server` | Ported from `esp32_mcp`: JSON-RPC core, tool registry, result builders, PSRAM memory; `/mcp` on the 8080 server |
| `mcp_tools` | Registration helper and the system, Wi-Fi, sensor and display tools |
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
- **Version label**: the firmware version is `git describe` of the tree it was built from,
  recomputed on every build (`tools/fw_version.py`); it used to stay at the last CMake
  configure.

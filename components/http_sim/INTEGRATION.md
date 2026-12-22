# http_sim: integration notes

`components/http_sim` is the HTTP(S) device simulator from PLAN §13.2. It serves a simulated
site from `/sdcard/http/<profile>/` on its own listeners: HTTP on port 80 and HTTPS on port 443.

It was built on the parallel host-only track (host-tested with ASan/UBSan in `test/host/http_sim`,
build-checked) and **integrated in Phase 12** on `main`: wired into `main.c`, REST, MCP and the
web app, and tested on the board (see README "HTTP(S) simulator"). Changes made during the
integration, which this file's sections below predate:
- `main.c` calls `http_sim_start()` once the station has an address or the soft-AP is up
  (at most 25 s), not right after the 8080 server: nobody can connect earlier, and the first
  `routes.json` load no longer lands on the Wi-Fi start-up peak of the internal heap.
- `http_sim_started()` tells REST/MCP whether the management API may be used (503 before).
- The HTTPS identity task is created only once there is an IP address (or after 30 s), so a
  new device certificate gets the IP SAN; at boot before this the AP's 192.168.4.1 was used.
- LRU purge is off. With it, esp_http_server spins on the listening socket while every
  session is busy, and may close a just-accepted connection before its request is read
  (resets). Now extra connections wait in the TCP backlog (`backlog_conn` 8) and a 1 s
  reaper closes idle keep-alive sessions (2 s idle when all sessions are used, 30 s otherwise).
- Small reads (`routes.json`, PEM) go through a short internal buffer (`port_idf.c`), and
  `sd_service` allocates its 16 KB bounce buffer on the first PSRAM I/O instead of every open.
- On the board: PSRAM listener/worker stacks work with mbedTLS (no fallback needed). Stack
  marks (free of total): `hs_init` 2.1 of 6 KB; `hs_tls` 2.0-2.1 of 8 KB (device certificate,
  RSA-2048 profile pair and broken-pair fallback, read from the serial log); HTTPS listener
  7.6 of 10 KB read right after RSA-2048 handshakes (6.9 KB with the ECDSA device
  certificate); HTTP listener 2.4 of 4 KB; workers about 7.4 of 8 KB; 8080 httpd 2.1-2.4 of
  7 KB after profile switches.

This file lists everything the integrating (board-owning) agent must add.

## Files

| File | Role |
|---|---|
| `include/http_sim.h` | Public API: start/stop and the management functions for REST, MCP and the web |
| `hs_core.h` | Internal portable API (path rules, routes, snapshots, serving, TLS); used by host tests |
| `hs_port.h` | Platform hooks |
| `hs_path.c` | Path normalisation and traversal rules, MIME table, `Accept-Encoding` negotiation |
| `hs_routes.c` | `routes.json` parser and validator (errors carry the JSON path), snapshot compiler |
| `hs_serve.c` | Matching, `www/` fallback, response head, 8 KB body streaming, "test a route" |
| `hs_core.c` | Active profile, atomic snapshot swap, change detection, live edits, save/discard/conflict, config, counters |
| `hs_tls.c` | mbedTLS: profile pair check, ECDSA P-256 device certificate, fingerprint, expiry |
| `port_idf.c` | Device port: `sd_service`, PSRAM, FreeRTOS mutex, NVS namespace `http_sim`, `esp_netif` |
| `hs_server_idf.c` | Device listeners: esp_http_server / esp_https_server, async worker pool, HTTPS identity task |
| `port_posix.c`, `hs_port_posix.h` | Host test port. Not built by IDF: `CMakeLists.txt` lists the device sources only |

## 1. Build integration

- **`src/CMakeLists.txt`:** add `http_sim` to `REQUIRES`.
- **`sdkconfig.defaults`:** add the line below, then delete `sdkconfig.esp32s3epaper154g`.

  ```
  # Simulated HTTPS on 443 (http_sim): esp_https_server + esp-tls server support
  CONFIG_ESP_HTTPS_SERVER_ENABLE=y
  ```

  - Without it, the component still builds and HTTP works. HTTPS then reports
    `"HTTPS is not built in (CONFIG_ESP_HTTPS_SERVER_ENABLE)"` in `status.https.error`.
  - Both variants were build-checked.
- **Already present and relied on:**
  - `CONFIG_MBEDTLS_EXTERNAL_MEM_ALLOC=y`: TLS session buffers in PSRAM.
  - `CONFIG_SPIRAM_ALLOW_STACK_EXTERNAL_MEMORY=y`: listener and worker stacks in PSRAM.
  - `CONFIG_LWIP_MAX_SOCKETS=32`.
  - `CONFIG_HTTPD_WS_SUPPORT` is irrelevant here.
- **Optional:**
  - `CONFIG_HTTPD_MAX_URI_LEN` (default 512). esp_http_server rejects longer request URIs with 414.
  - `CONFIG_HTTPD_MAX_REQ_HDR_LEN`: raise it if simulated clients send big cookies.

## 2. `main.c` start order

```c
#include "http_sim.h"
...
// after: nvs_flash_init, esp_event_loop_create_default, sd_service_start,
//        wifi_manager_start / net_services (hostname), http_server_start (8080)
http_sim_init_t hs = {.reserved_ports = {HTTP_SERVER_PORT, 21}};   // ports owned by others
err = http_sim_start(&hs);
if (err) ESP_LOGW(TAG, "http_sim: %d (see GET /api/sim/http)", err);
```

- **Calling task:** call it from the main task.
- **Stack:** `http_sim_start` needs no big stack.
  - The first profile load (parse and validate `routes.json`, about 3.5 KB of stack, measured
    with `xtensa-esp32s3-elf-gcc -fstack-usage`) runs in a one-shot `hs_init` task (6 KB,
    internal). The caller waits for it.
  - HTTPS identity runs in its own task.
- **Listener start:** listeners start when `/sdcard/http` exists and the listener is enabled.
  Both are enabled by default.
- **Card inserted later:** picked up through `sd_service_on_event`. `http_sim` uses 1 of its 4
  listener slots.
- **Card removed:** listeners stay up and answer 503.
- **Order with the hostname:** start after the hostname is set, so a newly generated certificate
  carries the configured hostname.
- **Time:** without a valid clock (NTP or RTC; before 2025 counts as invalid), HTTPS waits and
  retries every 5 s. `status.https.error` then says so.

## 3. Public API (`include/http_sim.h`)

The functions are thread safe:
- functions returning `int` return `HS_OK` (0) or `HS_ERR_*` (`hs_port.h`) and fill `err`;
- `http_sim_err_status(e)` maps the error to an HTTP status: 400 invalid, 404 not found,
  409 conflict or state, 503 no card, 500 otherwise;
- functions returning `cJSON *` return a new object, which the caller deletes.

| Function | What it does |
|---|---|
| `http_sim_status()` | `{profile, state: ready\|dirty\|conflict\|error\|no_profile\|no_card, dirty, conflict, error?, warnings[], routes, config{http_enabled,https_enabled,http_port,https_port}, tls_source, http{running,port,in_flight,error?}, https{running,port,in_flight,starting,error?}, counters{requests,1xx..5xx,bytes_sent,tls_handshakes,tls_errors}}` |
| `http_sim_list_profiles()` | `[{name, routes_json, www, tls, active}]` (folders under `/sdcard/http`) |
| `http_sim_select_profile(name, force, err, n)` | Switches the profile (saved in NVS) and restarts HTTPS (the identity may change). `HS_ERR_CONFLICT` if the current profile has unsaved edits, unless `force` |
| `http_sim_list_routes()` | `{profile, dirty, conflict, routes:[{...route fields..., index, hits}]}` |
| `http_sim_set_route(route, index, insert, err, n)` | `index<0`: replace the route with the same method and path, else append. `index>=0`: replace, or insert before with `insert`. Returns the index |
| `http_sim_remove_route(index, method, path, err, n)` | Removes by index, or (`index<0`) by method and path |
| `http_sim_save(force, err, n)` | Writes `routes.json`. `HS_ERR_CONFLICT` if the file changed on the card since it was loaded, unless `force` |
| `http_sim_discard(err, n)` | Re-reads `routes.json` and drops the edits |
| `http_sim_get_config(&c)` / `http_sim_configure(&c, err, n)` | Enable flags and ports. Rejects reserved ports and HTTP == HTTPS. Applies at once and saves to NVS |
| `http_sim_tls_info()` | `{source: profile\|device\|none, sha256_fingerprint, not_before, not_after, subject, sans, error?}`. Never returns the key |
| `http_sim_tls_regenerate(err, n)` | New device certificate, asynchronous: HTTPS restarts with it. Needs HTTPS enabled |
| `http_sim_test_request(method, uri, accept_encoding, max_body)` | Runs a request without a socket: `{status, reason, headers{}, route_index?, file?, delay_ms?, body_length, body \| body_base64, body_truncated}` |

**NVS on the request path:** none. The saved profile name is read once at init, and the
  request path (`hs_acquire` → change check → profile pick) never touches NVS. A host test
  aborts on any key/value access during requests.

**NVS writes:** `select_profile`, `configure`, and the first HTTPS start (certificate) write NVS.
- Call the first two from a task with an **internal** stack: the 8080 httpd task or the MCP
  handler.
- Never call them from `http_run_async()` workers, whose stacks are in PSRAM.
- Everything else only reads the SD card and is fine anywhere.

## 4. REST endpoints to add (`device_api`, port 8080), as in PLAN §13.3

| Endpoint | Calls |
|---|---|
| `GET /api/sim/http` | `http_sim_status()`, plus `profiles: http_sim_list_profiles()` |
| `POST /api/sim/http/profile` `{name, force?}` | `http_sim_select_profile` |
| `GET /api/sim/http/routes` | `http_sim_list_routes()` |
| `POST /api/sim/http/routes` `{route, index?, insert?}` | `http_sim_set_route`. Answers `{index}` |
| `DELETE /api/sim/http/routes?index=N` or `?method=&path=` | `http_sim_remove_route` |
| `POST /api/sim/http/save` `{force?}` | `http_sim_save`. 409 on conflict |
| `POST /api/sim/http/discard` | `http_sim_discard` |
| `POST /api/sim/http/config` `{http_enabled, https_enabled, http_port, https_port}` | `http_sim_configure`. Merge with `http_sim_get_config` for partial bodies |
| `GET /api/sim/http/tls` | `http_sim_tls_info()` |
| `POST /api/sim/http/tls/regenerate` | `http_sim_tls_regenerate` |
| `POST /api/sim/http/test` `{method, uri, accept_encoding?, max_body?}` | `http_sim_test_request` |

Errors: `{"error": err}` with `http_sim_err_status(e)`.

## 5. MCP tools to add (`mcp_tools`)

| Tool | Arguments | Calls |
|---|---|---|
| `http_sim_status` | none | status + profiles |
| `http_sim_select_profile` | `name`, `force?` | select_profile |
| `http_sim_list_routes` | none | list_routes |
| `http_sim_set_route` | `route` (object, routes.json schema), `index?`, `insert?` | set_route |
| `http_sim_remove_route` | `index?` or `method` + `path` | remove_route |
| `http_sim_save` | `force?` | save |
| `http_sim_discard` | none | discard |
| `http_sim_configure` | `http_enabled?`, `https_enabled?`, `http_port?`, `https_port?` | get_config, merge, configure |
| `http_sim_tls_info` | `regenerate?` | tls_info / tls_regenerate |
| `http_sim_test` | `method`, `uri`, `accept_encoding?`, `max_body?` | test_request |

Large files (`body_file`s, `www/`) arrive through `sd_write`, FTP or the web. The simulator
notices them on its own:
- body files are opened on every request;
- `routes.json` is re-checked at most once a second.

## 6. Web app (Simulation tab, HTTP part)

- **Profile:** select from `profiles`.
- **Route table:** method, path, status, `content_type`, body or `body_file`, headers and
  `delay_ms`, with the hit count.
- **Editing:** add, edit, delete, and move (remove, then insert at an index). Save and discard
  buttons with the dirty/conflict state. On conflict, offer "reload from card" (discard) and
  "overwrite" (save with force).
- **Test a route:** method + URI shows status, headers and the first bytes of the body.
- **Listeners:** enable or disable HTTP/HTTPS, set the ports, and show the errors.
- **TLS:** source, fingerprint, expiry, SANs and error, with a regenerate button.
- **Counters:** the `counters` from status.

## 7. README additions

- **Feature, "HTTP(S) simulator" (ports 80/443):**
  - SD layout `/sdcard/http/<profile>/{routes.json, www/, tls/cert.pem, tls/key.pem}`;
  - the schema below;
  - curl examples: `curl -i http://<ip>/api/status`, `curl -k https://<ip>/`,
    `curl -i -X PUT http://<ip>/x` (405 + Allow), `curl --compressed http://<ip>/app.js`.
- **Socket budget:** the planned rows become real:
  - HTTP 80: listener + 2 control sockets + 3 connections = **6**;
  - HTTPS 443: listener + 2 control sockets + 2 sessions = **5** (see section 8).

  The control ports are 32781 (HTTP) and 32782 (HTTPS); 8080 uses 32780.
- **MCP tool list and REST endpoints** (§4 and §5).
- **Trusting the certificate:**
  - the device certificate is self-signed (ECDSA P-256, 10 years);
  - clients must trust it explicitly or use `-k`;
  - the SANs are `simstation-154g`, `simstation-154g.local` and the IP at generation time.

### routes.json schema

The file is either `{"routes": [ ... ]}` or a bare array. Save keeps the form it was loaded in.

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
| `method` | Required. `GET HEAD POST PUT PATCH DELETE OPTIONS` or `*` (any) |
| `path` | Required. Exact (`/a/b`), or a prefix ending in `/*` (`/api/*` matches `/api` and everything under `/api/`; `/*` matches all). `*` anywhere else, `..`, `%2e%2e`, backslash, `%2F`, NUL or control characters are rejected. Paths are compared after `%`-decoding, `//` and `.` removal; a trailing slash is ignored |
| `status` | 200..599, default 200. 204/205/304 cannot have a body |
| `headers` | Object of name: string. At most 16, and at most 4096 bytes in total. Name: an RFC 7230 token of up to 64 characters. Value: up to 1024 characters, no control characters. `Content-Length`, `Transfer-Encoding`, `Connection`, `Keep-Alive`, `Upgrade`, `Trailer` and `TE` are refused: the simulator frames responses itself. `Content-Type` is refused: use `content_type`. No duplicates, ignoring case |
| `body` | Inline string, at most 16 KB. Exclusive with `body_file` |
| `body_file` | Relative to the profile folder. No `..`, no absolute path, not under `tls/`. Streamed from the SD card and opened on every request. Missing at request time: 500, and a load-time warning in `status.warnings` |
| `content_type` | Default: from the `body_file` extension; `text/plain; charset=utf-8` for `body`; none without a body |
| `delay_ms` | 0..60000. Waits before answering |
| `name` | Optional label, 1..64 characters |

- **Unknown or duplicate fields** are errors, so a save never drops anything.
- **Other limits:**
  - 128 routes;
  - 256 KB file;
  - JSON nesting of at most 8 levels (checked before cJSON recurses);
  - two routes with the same method and normalised path are refused.
- **Error format:** errors name the place, for example
  `routes.json: routes[3].headers["X-A"]: value contains a control character` or
  `routes.json: JSON syntax error at line 3, column 17`.

### Request handling rules (decisions)

1. **Matching:**
   - Routes are tried in order, and the first route whose path and method match wins.
   - A `GET` route also answers `HEAD`, without a body, but only when no route for the path
     has `HEAD` (or `*`) itself: an explicit `HEAD` route wins even when listed after the
     `GET`.
   - A `*` route answers every supported method.
2. **`www/` fallback:** a `GET` or `HEAD` that no route matches goes to `www/`.
   - **Precedence:** this applies even when a route for another method has the same path.
     So `GET /x` serves `www/x` when the only route for `/x` is `PUT`.
   - **Folders:** a folder serves its `index.html`. A folder without a trailing slash gets
     `301 Location: <path>/` (the query is kept).
   - **Content type** comes from the extension table in `hs_path.c`. Text types get
     `; charset=utf-8`.
   - **`x.gz` sibling:**
     - served with `Content-Encoding: gzip` when `Accept-Encoding` allows gzip (`gzip`,
       `x-gzip` or `*` with q > 0; `gzip;q=0` refuses it);
     - `Vary: Accept-Encoding` is sent whenever a `.gz` sibling exists;
     - if only `x.gz` exists and the client refuses gzip, the answer is 406.
   - Only `www/` is reachable: `routes.json`, `tls/` and body files are not served unless a
     route says so.
   - Segments that FAT would alias (ending in `.` or a space, `:*?"<>|`) give 404.
3. **No match:**
   - 405 with `Allow` (sorted `GET, HEAD, POST, PUT, PATCH, DELETE, OPTIONS`) when a route or a
     `www/` file exists for the path;
   - otherwise 404.
   - `OPTIONS` is not answered automatically: a route must define it.
   - An unsupported method (TRACE, ...) gives 501.
   - A malformed or traversing path gives 400.
4. **Errors and HEAD:**
   - error bodies are short `text/plain` (`404 Not Found\n`);
   - `HEAD` sends the same headers, including `Content-Length`, and no body.
5. **Request bodies:**
   - drained and dropped, up to 64 KB within 10 s;
   - a larger `Content-Length` gives 413 and the connection is closed;
   - a slower or broken upload closes the connection;
   - chunked request bodies are not supported by esp_http_server.
6. **Reloads and snapshots:**
   - **Change check:** `routes.json` mtime and size are checked at most once a second, on a
     request or an API call.
   - **Clean profile:** a change is reloaded and the new immutable snapshot is swapped in
     atomically.
   - **In-flight responses** keep their own snapshot reference (refcount), so they finish on
     the old table.
   - **Broken file:** if the changed file is invalid, the last good table keeps serving, with
     `state: error` and the message.
   - **Unsaved edits:** if the profile has unsaved edits, the change sets `conflict`. Then
     `discard` loads the file, or `save` with `force` overwrites it.
   - **Deleted file:** a deleted `routes.json` means no routes, and `www/` still serves.
7. **Save:**
   - If the file on the card is invalid (`state: error`, the old table still serving), save
     also needs `force`: it would replace the file the user may be fixing.
   - Written to `routes.json.tmp`, synced, then the old file is removed and the `.tmp` renamed.
     FAT cannot rename over an existing file.
   - If power fails between remove and rename, the next load renames the complete `.tmp` back.
   - After a save, the new mtime and size become the baseline, so a save never triggers its own
     reload.
8. **Card removed:** 503 on every request, and edits are refused (`HS_ERR_NO_CARD`). On the
   next check after the card returns, the profile reloads.
9. **Default profile:**
   - the NVS choice, else `default`, else the first folder name;
   - names are 1..32 characters of `A-Z a-z 0-9 . _ -`, not starting with `.`;
   - a profile whose `routes.json` is invalid is still selected (serving `www/`), with the error
     in status.

## 8. Tasks, memory and sockets

| Task | Stack | Caps | Notes |
|---|---|---|---|
| `hs_init` (one-shot) | 6 KB | **internal** | First profile load and NVS read in `http_sim_start`. Logs its high-water mark |
| HTTP listener (httpd) | 4 KB | PSRAM (`task_caps`) | Parses requests and queues them; no flash or NVS |
| HTTPS listener (httpd) | 10 KB | PSRAM | TLS handshakes run here |
| `hs_wk0..2` workers | 8 KB each | PSRAM | Drain, `delay_ms`, SD streaming, `httpd_send` (TLS encryption) |
| `hs_tls` (one-shot) | 8 KB | **internal** | Profile pair check or device certificate generation, NVS write, `httpd_ssl_start`. Exits when done and logs its stack high-water mark. Runs at start, profile switch and regenerate |

- **Internal RAM, permanent:**
  - two mutexes, the job queue (8 × 8 B), the listener structs, httpd's own small control
    blocks and the async request copies (aux + header scratch, about 1 KB per in-flight
    request);
  - roughly **under 4 KB** in all.
- **Internal RAM, transient:** the 8 KB `hs_tls` stack.
- **PSRAM:**
  - route snapshots and the working JSON: roughly 2 to 3× the `routes.json` size, at most a
    few hundred KB for a 256 KB file;
  - one 8 KB transfer buffer per active response (`sd_buf_alloc`);
  - mbedTLS session buffers, about 35 KB per TLS session with the default 16 KB IN/OUT
    content length, × 2;
  - the certificate and key (< 2 KB);
  - the listener and worker stacks (≈ 38 KB).
- **Sockets:** esp_http_server uses **3** sockets of its own per instance (listener, control
  send, control receive: `httpd_main.c`, "max_open_sockets + 3"), not 2 as the README budget
  assumes.
  - HTTP: `max_open_sockets = 3`, so **6** in all (budget 6). That is 3 simultaneous client
    connections.
  - HTTPS: `max_open_sockets = 2` (2 TLS sessions as required), so **5** in all. The budget
    said 4; 4 would allow only 1 TLS session. **Deviation:** I kept 2 sessions; lower
    `HS_HTTPS_SOCKETS` to 1 if the socket count matters more.
  - **The README's 8080 row has the same error:** listener, control and 7 connections is 10,
    not 9. Corrected total: 10 (8080) + 7 (FTP) + 6 (HTTP) + 5 (HTTPS) + 2 (SNMP) = 30 of 32.
    Please fix the table when integrating.
- **SD files:**
  - at most 3 body files open at once (one per worker), plus short-lived stats;
  - `SD_MAX_FILES` is 12, shared with FTP, recordings and display.
- **Concurrency:**
  - 3 slow responses (`delay_ms`, big downloads) at once;
  - further requests wait in the queue, up to 8, and get 503 when it is full;
  - other clients' connections are not blocked by the listener task.

## 9. Not verified / open questions

1. **Device runtime: nothing has run on the board.** Phase 12's "Done when" still needs:
   - `curl` of every method, HEAD, 404 and 405 on port 80;
   - a 50 MB file over HTTP and HTTPS with checksums;
   - the `.gz` sibling;
   - custom, generated and broken TLS identities;
   - `routes.json` edited over FTP during requests.
2. **PSRAM stacks with TLS:** the HTTPS listener and the workers run mbedTLS on PSRAM stacks.
   This is expected to work, since nothing writes flash and the AES/SHA DMA paths bounce
   external buffers, but it is not verified.
   - If it misbehaves, set `task_caps` to internal for HTTPS (`base_config` in
     `hs_server_idf.c`), at a cost of about 10 KB internal.
   - The workers could also move to internal stacks: 3 × 8 KB, or reduce them to 6 KB.
3. **FAT mtime has 2 s resolution:** an FTP replacement of `routes.json` with exactly the same
   size within 2 s of the previous write is not detected. Discard reloads it manually.
4. **Device certificate SAN IP:** the IP is fixed when the certificate is generated. After a
   DHCP change, call regenerate. A regenerated certificate changes the fingerprint, so clients
   must trust it again.
5. **Throughput:**
   - 8 KB chunks, one `sd_read` and `httpd_send` each;
   - TLS records are up to 16 KB with `MBEDTLS_SSL_OUT_CONTENT_LEN`;
   - measure a 50 MB transfer. If it is slow, raise `HS_CHUNK` to 32 KB (PSRAM).
6. **Private MIB counters:** PLAN §13.2 lists HTTP counters for the MIB. They are available in
   `http_sim_status().counters`; the SNMP side is not wired yet.
7. **`hs_tls` stack:** check the logged high-water mark once on the device. 8 KB is a guess
   from mbedTLS's x509write/pkwrite stack usage.
8. **Card insert:** the card-insert listener calls `apply()` (stat `/http`, `httpd_start`,
   create the `hs_tls` task) in the task that called `notify()`.
   - That task is either `sd_probe` (3.5 KB stack, PSRAM) or the caller of `sd_mount()`.
   - Nothing writes flash there. Check the probe task's high-water mark after a card insert.
   - If it is tight, defer the call (for example with a one-shot task).

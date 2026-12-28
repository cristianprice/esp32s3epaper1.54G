# snmp_agent: integration notes (PLAN 12, phase 10)

`snmp_agent` is the board's real SNMP agent: lwIP's SNMP app on UDP 161 with v2c and v3 (USM),
v1 always off, and a read-only device view. It adds IF-MIB, ENTITY-MIB, ENTITY-SENSOR-MIB and a
private MIB on top of lwIP's MIB-II groups, and it sends traps and informs on request. It also
holds the lwIP side of the phase-11 dataset dispatch, so `snmp_sim` plugs in through callbacks
and contains no lwIP code.

Branch `feat/snmp-agent-core`. The component is self-contained:

- `components/snmp_agent`: sources, `include/snmp_agent.h` (C API),
  `include/snmp_agent_json.h` (JSON front end for REST and MCP), and `CMakeLists.txt`.
- `docs/EPAPER154G-MIB.txt`: the private MIB.
- `test/host/snmp_agent`: host tests.
  - `make test`: 276 unit checks with ASan/UBSan.
  - `make tools`: traps and informs sent to net-snmp's `snmptrapd`. Set `SNMPTRAPD`; how to get
    it without root is in the header of `run_tools.sh`.

The device build check passed with the temporary hooks from section 2. They are reverted on
the branch.

## 1. Files

| File | Role |
|---|---|
| `include/snmp_agent.h` | Public C API: lifecycle, configuration, aliases, v3 users, engine, counters, traps, dataset resolver, application hooks |
| `include/snmp_agent_json.h` | JSON in and out for REST and MCP (config, users, engine, counters, send_trap) |
| `sa_lwip.c` | Device only. UDP 161 task, peeks at the community or user name, per-packet MIB and community switch, the mib-2 tree with our leaves, USM callbacks, dataset leaf at `.1`, `__wrap_netif_to_num` |
| `port_idf.c` | Device only. Mutexes, NVS (`snmp` namespace), mbedTLS, esp_timer, PSRAM, netif counters (tcpip thread plus a removal hook), service snapshots |
| `sa_config.c` | Configuration, engine ID and boots, users with localized keys, aliases, persistence |
| `sa_mib.c` | Generic MIB engine for scalars and tables, with get and get-next in OID order |
| `sa_mib_if.c` | `interfaces` group, `ifXTable`, 64-bit counter accumulators, ifIndex mapping, ifSpeed and status from Wi-Fi state |
| `sa_mib_entity.c` | `entPhysicalTable` (18 rows), contains, alias mapping, `entLastChangeTime`, `entPhySensorTable` |
| `sa_mib_private.c` | `<enterprise>.2.1` application state |
| `sa_poll.c` | 1 s poll: samples services and counters without holding the lock, then updates the state |
| `sa_trap.c` | v2c and v3 traps and informs (BER and USM), pacing, engine discovery cache |
| `sa_usm.c` | RFC 3414 key localization, HMAC-96, DES and AES encryption (from `esp32SnmpEmulator` `usm.c`) |
| `sa_ber.c` | BER and OID helpers (from the emulator `ber.c`) |
| `sa_json.c` | `snmp_agent_json.h` |
| `sa_names.c` | Symbolic names for varbind refs (`sysName.0`, `ifOperStatus.1`, ...) |
| `port_posix.c` | Host only. pthread, in-memory store, OpenSSL, fake board state |

## 2. Build changes (shared files)

1. **Root `CMakeLists.txt`.** Add this between `include(.../project.cmake)` and `project()`:

   ```cmake
   # lwIP SNMP MIB-II needs per-netif counters; this changes struct netif, so it must be build-wide.
   idf_build_set_property(COMPILE_DEFINITIONS "MIB2_STATS=1" APPEND)
   ```

2. **`sdkconfig.defaults`.** After editing it, delete `sdkconfig.esp32s3epaper154g`.

   ```
   # SNMP agent: per-netif MIB-II counters (MIB2_STATS needs LWIP_STATS), DES privacy
   CONFIG_LWIP_STATS=y
   CONFIG_MBEDTLS_DES_C=y
   ```

   - Already set and relied on:
     - `CONFIG_SPIRAM_ALLOW_STACK_EXTERNAL_MEMORY=y`, for the task stack;
     - `CONFIG_LWIP_DNS_SUPPORT_MDNS_QUERIES` (IDF default y), for `*.local` trap receivers.
   - `sa_lwip.c` and `port_idf.c` stop the build with `#error` if `MIB2_STATS` or `LWIP_STATS`
     is missing.

3. **`src/CMakeLists.txt`.** Add `snmp_agent` to `REQUIRES`. Add it to `PRIV_REQUIRES` in
   `device_api` and `mcp_tools` too.

4. **Component `CMakeLists.txt`.** This file is in the branch already.
   - It compiles lwIP's `src/apps/snmp/*.c` with `LWIP_SNMP=1`, `SNMP_USE_NETCONN=1`,
     `LWIP_SNMP_V3=1`, `SNMP_MAX_OCTET_STRING_LEN=1024`, `SNMP_MAX_OBJ_ID_LEN=64`,
     `SNMP_MAX_COMMUNITY_STR_LEN=32`. These are PRIVATE, because only this component includes
     the lwIP SNMP headers.
   - It leaves out `snmp_mib2_interfaces.c`, which our IF-MIB replaces.
   - It links with `-Wl,--wrap=netif_to_num`.

## 3. `main.c`

```c
#include "snmp_agent.h"
...
nvs_init();
net_services_tz_init();
...
ESP_ERROR_CHECK(net_services_init());     // hostname loaded: default sysName
snmp_agent_init();                        // NVS load, snmpEngineBoots++ (writes NVS: app_main stack)
...
wifi_manager_start(...); net_services_start(); http/ftp/... start
err = snmp_agent_start();                 // after wifi_manager, sd_service, sensors, sys_info,
if (err != ESP_OK) {                      // ftp_server and display_svc have started
    ESP_LOGE(TAG, "SNMP agent: %s", esp_err_to_name(err));
}
```

- `snmp_agent_init()` must run exactly once per boot. It increments the boots counter.
- Call the REST and MCP registrations from sections 4 and 5 before `http_server_start()`.
- Optional: `snmp_agent_set_app_hooks()` feeds `ssDisplayImagePath` and `ssAudioState` once
  `display_svc` and `audio_svc` expose them (section 7).

## 4. REST (`device_api`, new `snmp_api.c`)

Every handler is a thin wrapper around `snmp_agent_json.h`, the same way `ftp_api.c` uses
`api_ftp_json()`.

| Method and path | Body | Calls |
|---|---|---|
| `GET /api/snmp` | | `{"config": snmp_agent_json_config(), "counters": snmp_agent_json_counters()}` |
| `POST /api/snmp` | partial config: `versions`, `community`, `enterprise_oid`, `engine_id`, `sys_name`, `sys_contact`, `sys_location`, `interfaces[{if_index,alias}]`, `entities[{index,alias,asset_id}]` | `snmp_agent_json_set_config()`, 400 + msg on error |
| `GET /api/snmp/users` | | `snmp_agent_json_users()` |
| `POST /api/snmp/users` | `{name,auth,priv,auth_pass,priv_pass,access,view}` | `snmp_agent_json_add_user()`; with `"update":true` use `snmp_agent_json_update_user()` |
| `DELETE /api/snmp/users?name=` | | `snmp_agent_remove_user()` |
| `GET /api/snmp/engine` | | `snmp_agent_json_engine()` |
| `POST /api/snmp/trap` | same object as the MCP tool, plus `wait_ms` | `snmp_agent_json_trap_submit()` in an async worker: `ESP_OK` 200 (`state` done) or 202 (queued/running), `ESP_ERR_INVALID_ARG` 400, `ESP_ERR_INVALID_STATE` 503 |
| `GET /api/snmp/trap?job=` | | `snmp_agent_json_trap_status()`; `ESP_ERR_NOT_FOUND` 404 |

- A changed `engine_id`, or a changed `enterprise_oid` while the engine ID is automatic, flags
  every user with keys `needs_password`. The web UI should show that and ask for new passwords.
- Traps run as jobs in the agent's `snmp_trap` task (audit H3): `snmp_agent_json_trap_submit()`
  waits at most `wait_ms` (≤ 5 s), never longer, and the job is polled afterwards. One call is
  capped at 60 s (`SNMP_AGENT_TRAP_CALL_MAX_MS`); no lock is held across inform waits.
  `snmp_agent_json_send_trap()` stays as the synchronous form for host tools.
- `snmp_agent_set_trap_done_hook()`: called in the `snmp_trap` task when a job ends (the
  firmware plays the `trap_sent` beep from it).

## 5. MCP (`mcp_tools`, new `mcp_snmp.c` with `mcp_tools_register_snmp()`)

| Tool | Input | Handler |
|---|---|---|
| `snmp_get_config` | `{}` | `mcp_result_json(res, snmp_agent_json_config())` |
| `snmp_set_config` | the `POST /api/snmp` object | `snmp_agent_json_set_config()`, then the new config |
| `snmp_list_users` | `{}` | `snmp_agent_json_users()` |
| `snmp_add_user` | `{name, auth: none\|md5\|sha, priv: none\|des\|aes, auth_pass, priv_pass, access: ro\|rw, view: "device"\|dataset}` | `snmp_agent_json_add_user()` |
| `snmp_update_user` | `{name, ...}`; omitted fields are kept, omitted passwords keep the keys | `snmp_agent_json_update_user()` |
| `snmp_remove_user` | `{name}` | `snmp_agent_remove_user()` |
| `snmp_get_engine` | `{}` | `snmp_agent_json_engine()` plus `snmp_agent_json_counters()` |
| `snmp_send_trap` | see the schema below, plus `wait_ms` (default 3000) | `snmp_agent_json_trap_submit()`; an error means `mcp_result_error(res, "%s", err)` |
| `snmp_trap_status` | `{job}` | `snmp_agent_json_trap_status()` |

`snmp_send_trap` input schema (the full contract is documented in `snmp_agent_json.h`):

```json
{"type":"object","required":["oid","receivers"],"properties":{
 "oid":{"type":"string","description":"notification OID, or coldStart|warmStart|linkDown|linkUp|authenticationFailure"},
 "dataset":{"type":"string","description":"read varbind refs from this simulated dataset"},
 "varbinds":{"type":"array","maxItems":30,"items":{"oneOf":[{"type":"string"},{"type":"object","properties":{
   "ref":{"type":"string","description":"OID or name like sysName.0, ifOperStatus.1, entPhySensorValue.12"},
   "dataset":{"type":"string"},
   "type":{"type":"string","description":"literal: i u c C t s x o a n (omit for the live value)"},
   "value":{"type":["string","number"]}}}]}},
 "receivers":{"type":"array","minItems":1,"maxItems":50,"items":{"type":"object","required":["host"],"properties":{
   "host":{"type":"string"},"port":{"type":"integer","default":162},
   "version":{"type":"string","enum":["v2c","v3"]},"inform":{"type":"boolean"},
   "community":{"type":"string"},"user":{"type":"string"},
   "security_level":{"type":"string","enum":["noAuthNoPriv","authNoPriv","authPriv"]},
   "auth":{"type":"string","enum":["md5","sha"]},"auth_pass":{"type":"string"},
   "priv":{"type":"string","enum":["des","aes"]},"priv_pass":{"type":"string"}}}},
 "timeout_ms":{"type":"integer","minimum":100,"maximum":10000,"default":1000},
 "retries":{"type":"integer","minimum":0,"maximum":5,"default":3}}}
```

Tool description notes:

- A v3 **trap** can name an agent user and send no password. Its stored keys are already
  localized to this engine.
- A v3 **inform** needs `auth_pass` (and `priv_pass`) inline. The receiver is the
  authoritative engine, and agent passwords are not stored.
- Limits:
  - at most 50 receivers per call;
  - pacing to 10 notifications per second overall;
  - informs retry 3 times with a 1 s timeout by default.

## 6. Web UI (SNMP tab)

Use the REST calls from section 4:

- versions on and off (v1 shown, always off);
- read community;
- enterprise OID (shows the resulting `sys_object_id`);
- engine ID (empty means automatic), boots and time;
- system strings;
- `ifAlias` for wlan0 and ap0;
- `entities` table with alias and asset ID;
- users: add, edit and delete, a password reset form, a `needs_password` badge, and passwords
  never filled in;
- the counters (lwIP `snmp` group and usmStats, agent and trap counters);
- a send-trap form (OID or standard trap, varbind rows, receiver rows).

## 7. Getters missing from other components

Each of these is a callback registration, so nothing was modified and there are no weak
symbols:

- **Current screen image path** (`ssDisplayImagePath`). `display_svc` has no getter yet. When
  phase 8 adds one, register `snmp_agent_set_app_hooks(&(snmp_agent_app_hooks_t){ .image_path = ... })`.
- **Audio state** (`ssAudioState`). Use the same hook, `.audio_state`, from `audio_svc`. It
  returns 0 for unknown, 1 idle, 2 recording, 3 playing, 4 paused. Without a hook the object
  reads `unknown(1)`.

Everything else comes from existing headers:

| Source | Function |
|---|---|
| `wifi_manager` | `get_status`, `rssi`, `netif` |
| `sensors` | `get`, `shtc3_id` |
| `sys_info` | `battery` |
| `sd_service` | `get_info`, `on_event` (1 of the 4 listener slots) |
| `ftp_server` | `get_status` |
| `display_svc` | `get_state` |
| `net_services` | `hostname` |

## 8. Phase 11 (snmp_sim) hook-up

The lwIP dataset leaf is already in `sa_lwip.c`. `snmp_sim` only maps its API onto
`snmp_agent_dataset_ops_t`:

```c
static bool ds_exists(const char *n, void *c) { return snmp_sim_exists(n); }
static bool ds_prepare(const char *n, void *c) { return snmp_sim_prepare(n) == SNMP_SIM_OK; }
static snmp_agent_ds_result_t ds_get(const char *n, const uint32_t *o, size_t l, snmp_agent_value_t *v, void *c)
{ snmp_sim_value_t sv; return map(snmp_sim_get(n, o, l, &sv), &sv, v); }          /* same raw layout */
/* next -> snmp_sim_getnext, set_test -> snmp_sim_set_test, set -> snmp_sim_set */
static const snmp_agent_dataset_ops_t OPS = { ds_exists, ds_prepare, ds_get, ds_next, ds_set_test, ds_set, NULL };
snmp_agent_set_dataset_resolver(&OPS);
```

- Error mapping:
  - `NO_DATASET`, `DISABLED`, `NOT_READY` and `BUSY` mean `exists()` or `prepare()` returns
    false;
  - `NO_SUCH_OBJECT` and `END_OF_MIB` map to `SNMP_AGENT_DS_NO_SUCH`;
  - `NOT_WRITABLE`, `NO_CREATION` and `WRONG_TYPE` map to the result of the same name;
  - anything else maps to `SNMP_AGENT_DS_ERROR`.
- **Dispatch.** The agent already handles:
  - v2c community not equal to the read community, served when `exists()` is true;
  - v3 user `view` not equal to `device`;
  - the `prepare()` wait, and dropping the packet if it fails;
  - SET: v2c always reaches `set_test`; a v3 `ro` user gets `notWritable` before the
    callback runs;
  - restoring the device MIBs after each packet.
- When the community changes, call `snmp_sim_set_real_community(cfg.community)` from the
  REST/MCP config handler after a successful `snmp_agent_json_set_config()`. At boot, call it
  with `snmp_agent_get_config()`.
- Trap varbinds with `dataset` read through `ops->get`. `sysUpTime.0` in a trap is always the
  board's live uptime.
- The lwIP limits match what `snmp_sim` asks for: values up to 1024 bytes and OIDs up to 64
  sub-identifiers. OIDs outside `1.x` are not reachable, as in snmp_sim's note.

## 9. Memory, tasks and sockets

The size deltas below were measured against `9255ce3` with the hooks from section 2 and
`snmp_agent_init()` and `snmp_agent_start()` called from `main.c`:

| | Static internal RAM (`.data` + `.bss`) | Flash (image) |
|---|---|---|
| Baseline `9255ce3` | 53,112 B | 1,178,949 B |
| Build-wide options only (`LWIP_STATS`, `MIB2_STATS`, `DES_C`) | +584 B | +10,364 B |
| Plus the component (lwIP SNMP app, MIBs, USM, traps, JSON) | +2,872 B | +63,264 B |
| **Total** | **+3,456 B (56,568)** | **+73,628 B (1,252,577)** |

Runtime allocations, PSRAM first:

| What | Where | Size |
|---|---|---|
| `snmp_agent` task stack | PSRAM (`xTaskCreatePinnedToCoreWithCaps`, `MALLOC_CAP_SPIRAM`) | 8 KB |
| Agent state (config, 8 users with keys, aliases, live snapshot) | PSRAM | about 5 KB |
| lwIP system strings and current value buffer, packet copy for peeking | PSRAM | about 3.3 KB |
| Each `send_trap` call: 3 × 1472 B message buffers, request arrays | PSRAM, freed after the call | about 5 KB + 0.4 KB per receiver |
| TCB, 3 recursive mutexes, netconn/UDP PCB, request pbufs | internal (lwIP/FreeRTOS) | about 1 KB + pbufs |
| lwIP `snmp_receive()` request struct (1 KB value buffer) | on the PSRAM task stack | |

- **Task.** `snmp_agent`, priority 5, no affinity, 8 KB stack in PSRAM.
  - It never writes flash or NVS: the boots counter is written by `snmp_agent_init()` in
    app_main, and configuration changes are saved by the API caller (httpd or MCP task, which
    have internal stacks).
  - **Fallback:** build with `-DSNMP_AGENT_STACK_INTERNAL=1` for an internal stack. Use it if
    the board shows trouble with v3 authPriv: mbedTLS AES/SHA run on the S3 crypto DMA with
    stack buffers. `SNMP_AGENT_TASK_STACK` and `SNMP_AGENT_TASK_PRIO` can also be
    overridden.
- **Sockets: 2 for SNMP.**
  - One UDP netconn on 161. It is a raw PCB and does not count against
    `CONFIG_LWIP_MAX_SOCKETS`.
  - One BSD UDP socket, open only during a `send_trap` call. REST and MCP calls run one at a
    time in the `snmp_trap` task, so there is never more than one from them.
- **CPU.**
  - The 1 s poll runs one `tcpip_api_call`, plus service getters.
  - Requests are answered from cached state. MIB callbacks never touch I2C or ADC.
  - Key localization (about 2 × 1 MB of hashing) runs only when a user is added or changed, in
    the caller's task.
- **NVS (`snmp` namespace).**
  - `cfg` (about 900 B)
  - `alias` (about 1.3 KB)
  - `u0`..`u7` (about 130 B each)
  - `boots` (4 B)

## 10. Deviations from PLAN 12 and open questions

- **`entAliasMappingTable`: one row, radio (4) to `ifIndex.1`.** The PLAN asks for ifIndex 1
  and 2. The table index is (`entPhysicalIndex`, `entAliasLogicalIndexOrZero`), so a single
  physical entity has one mapping unless there are logical entities, and `entLogicalTable` is
  empty. Alternatives: map to the active interface (moves on mode switches), or add two port
  entities (changes the 18-row table).
- **`ifTableLastChange` is always 0.** Rows never appear or disappear, because both interfaces
  always exist. That is the RFC meaning. `ifLastChange` per row is maintained.
- **Multicast and broadcast counters.**
  - lwIP only counts NUcast, so `ifIn/OutMulticastPkts` and `ifHCIn/OutMulticastPkts` carry
    the NUcast count, and the broadcast columns are 0.
  - `ifInUcastPkts` and the other counters are lwIP's own.
- **ip group `ifIndex`.**
  - `ipAdEntIfIndex`, `ipRouteIfIndex` and `ipNetToMediaIfIndex` report our ifIndex (1/2)
    through `--wrap=netif_to_num`.
  - Loopback (127.0.0.1) reports `ifIndex` 0, because loopback is not in `ifTable`.
- **Not implemented:** `ifStackTable` and `ifRcvAddressTable` (optional); `entLogicalTable` and
  `entLPMappingTable` are empty, as the PLAN says.
- **Engine ID change.** `snmpEngineBoots` keeps counting; it is not reset to 0, which RFC 3414
  allows. Users with keys need new passwords (the `needs_password` flag); keys of the old
  engine ID are not deleted, so changing back revives them.
- **v3 informs need passwords inline**, because passwords are never stored. v3 traps can use an
  agent user.
- **`snmpEngineBoots` on engine time wrap** (after 68 years) is kept in RAM only. The SNMP task
  must not write NVS.

## 11. Board tests for phase 10

The device is at `D=192.168.1.222` and the host is 192.168.1.247.

### MIBs

The host's `/usr/share/snmp/mibs` lacks the IETF MIBs, so point net-snmp at the collection
and at `docs/`:

```sh
M=~/workspace/snmp_mibs_files/MIBS
export MIBDIRS=$(ls -d $M/* | tr '\n' ':')$HOME/workspace/esp32s3epaper1.54G/docs
export MIBS=+IF-MIB:ENTITY-MIB:ENTITY-SENSOR-MIB:EPAPER154G-MIB:SNMP-FRAMEWORK-MIB:SNMP-USM-MIB
D=192.168.1.222
```

### v2c, v1 rejected, tables

```sh
snmpwalk -v2c -c public $D system                      # sysDescr, sysObjectID = EPAPER154G-MIB::ssEpaper154G
snmpwalk -v2c -c public -On $D .1.3.6.1.2.1 | wc -l    # whole MIB-II, no errors, ends cleanly
snmpwalk -v2c -c public $D .1.3.6.1.4.1.99999          # private branch (ssWifiMode ... ssPsramTotal)
snmpget -v1 -c public -t 2 -r 0 $D sysUpTime.0         # must time out; snmpInBadVersions grows
snmpget -v2c -c wrong -t 2 -r 0 $D sysUpTime.0         # times out; snmpInBadCommunityNames grows
snmptable -v2c -c public -Ci $D IF-MIB::ifTable        # 2 rows: 1 "ESP32-S3 Wi-Fi station", 2 "...soft-AP", type 71
snmptable -v2c -c public -Ci $D IF-MIB::ifXTable       # wlan0/ap0, HC counters, ifHighSpeed 72 (HT20)
snmptable -v2c -c public -Ci $D ENTITY-MIB::entPhysicalTable          # 18 rows with the SD card
snmptable -v2c -c public -Ci $D ENTITY-MIB::entPhysicalContainsTable
snmpwalk  -v2c -c public $D ENTITY-MIB::entAliasMappingTable          # 4.0 -> ifIndex.1
snmptable -v2c -c public -Ci $D ENTITY-SENSOR-MIB::entPhySensorTable  # 12 celsius 235-style, 13 %RH, 16 3987 mV, 17 other(1) in dBm
snmpbulkwalk -v2c -c public -Cr50 $D .1.3.6.1          # GETBULK across all MIBs
snmpwalk -v2c -c public $D IP-MIB::ipAdEntIfIndex      # 1 for the station address (not lwIP's netif number)
```

Compare `entPhySensorValue.12` and `.13` with `GET /api/sensors`: they come from the same
cache, so they must be equal.

### v3 at every security level

Create the users with MCP `snmp_add_user` or `POST /api/snmp/users`:

```json
{"name":"noauth"}
{"name":"md5user","auth":"md5","auth_pass":"md5pass123"}
{"name":"shauser","auth":"sha","auth_pass":"shapass123"}
{"name":"shades","auth":"sha","priv":"des","auth_pass":"shapass123","priv_pass":"despass123"}
{"name":"md5aes","auth":"md5","priv":"aes","auth_pass":"md5pass123","priv_pass":"aespass123","access":"rw"}
```

```sh
snmpwalk  -v3 -l noAuthNoPriv -u noauth $D system
snmpwalk  -v3 -l authNoPriv -u md5user -a MD5 -A md5pass123 $D system
snmpwalk  -v3 -l authNoPriv -u shauser -a SHA -A shapass123 $D system
snmptable -v3 -l authPriv -u shades -a SHA -A shapass123 -x DES -X despass123 -Ci $D IF-MIB::ifTable
snmptable -v3 -l authPriv -u md5aes -a MD5 -A md5pass123 -x AES -X aespass123 -Ci $D ENTITY-MIB::entPhysicalTable
snmptable -v3 -l authPriv -u md5aes -a MD5 -A md5pass123 -x AES -X aespass123 -Ci $D ENTITY-SENSOR-MIB::entPhySensorTable
snmpwalk  -v3 -l authNoPriv -u md5user -a MD5 -A wrongpass1 $D system   # authentication failure (usmStatsWrongDigests)
snmpwalk  -v3 -l authNoPriv -u shades -a SHA -A shapass123 $D system    # unsupportedSecLevel (user is authPriv)
snmpwalk  -v3 -l noAuthNoPriv -u nobody $D system                       # unknownUserName
snmpget -v3 -l authNoPriv -u md5user -a MD5 -A md5pass123 $D SNMP-FRAMEWORK-MIB::snmpEngineBoots.0
#   reboot (POST /api/reboot), repeat: boots + 1; snmpEngineID = 80 01 86 9f 03 <STA MAC>
snmpwalk -v3 -l authNoPriv -u md5user -a MD5 -A md5pass123 $D SNMP-USM-MIB::usmUserTable   # read-only user list
```

### Read-only

Every one of these must answer notWritable, for every community and every v3 user. An `rw`
user only matters for datasets.

```sh
snmpset -v2c -c public $D sysLocation.0 s x
snmpset -v2c -c public $D IF-MIB::ifAlias.1 s x
snmpset -v2c -c public $D ENTITY-MIB::entPhysicalAlias.1 s x
snmpset -v2c -c public $D SNMPv2-MIB::snmpEnableAuthenTraps.0 i 1
snmpset -v3 -l authPriv -u md5aes -a MD5 -A md5pass123 -x AES -X aespass123 $D sysName.0 s x
```

Then change `sys_location`, `interfaces[1].alias` and `entities[0].alias` with
`snmp_set_config`. They show up in `snmpget` and survive a reboot.

### ifIndex stability across STA → AP → STA, and counters

1. Note `ifHCInOctets.1`, `ifInOctets.1` and `ifLastChange.1`/`.2`.
2. `wifi_configure` to AP mode with `persist:false`. Do not join the AP from the host: scan
   with `nmcli dev wifi list`, and watch the serial log for the agent.
3. Switch back to the station (`wifi_configure` with the test SSID, read from
   `~/epd_tools/wifi.txt`), or wait for the probe.
4. Then check:
   - the `ifTable` indices and descriptions are unchanged;
   - `ifLastChange.1` and `.2` moved;
   - `ifHCInOctets.1` is not lower than before (it is continuous across netif re-creation);
   - `ifInOctets.1` equals `ifHCInOctets.1` mod 2^32;
   - `ipAdEntIfIndex` is still 1.
5. The 32-bit wrap itself is covered by the host tests, because it would need 4 GB of traffic.

### SD card row

1. Remove the card. Within about 3 s, `entPhysicalTable` has 17 rows, row 7 and the `6.7`
   contains row are gone, `entLastChangeTime.0` moved, and `ssSdPresent.0` is false(2).
2. Insert the card. Row 7 is back, with the card model, serial, size and MfgDate, and
   `entLastChangeTime` moved again.

### Traps and informs

1. Run `snmptrapd` on the host as a normal user on port 16162. Unpack it as in the header of
   `test/host/snmp_agent/run_tools.sh`.
2. In its config, put `createUser -e 0x<engine_id from snmp_get_engine> shades SHA shapass123
   DES despass123`, plus `createUser infuser SHA infpass123 AES infpriv123` and
   `disableAuthorization yes`.
3. Send with MCP `snmp_send_trap`:
   - v2c trap and v2c inform (result `acked`);
   - v3 trap with `{"version":"v3","user":"shades"}`;
   - v3 inform with `{"version":"v3","inform":true,"user":"infuser","auth":"sha","auth_pass":"infpass123","priv":"aes","priv_pass":"infpriv123"}`
     (result `acked`, `engine_id` = snmptrapd's);
   - a receiver on a closed port with `inform:true` (result `timeout`, `attempts` 4);
   - 25 receivers in one call (takes about 1.5 s or more; `traps_paced` in counters grows).
4. Varbinds `["sysName.0","ifOperStatus.1","entPhySensorValue.12"]` show up decoded in the
   snmptrapd log.
5. Check `snmpOutTraps` in `snmpwalk SNMPv2-MIB::snmp`.

### Memory

Log `heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL)` and the `snmp_agent` stack high-water
mark (`GET /api/sys/memory`) after an `snmpbulkwalk` and a v3 authPriv walk.

## 12. README section (to add when integrated)

> ### SNMP agent (UDP 161)
> v2c (read community, default `public`) and v3 (USM: MD5/SHA-96, DES/AES-128, up to 8 users);
> v1 is off. The agent is read-only: `sysName`, `sysContact`, `sysLocation`, `ifAlias`,
> `entPhysicalAlias` and `entPhysicalAssetID` are set from the web app or MCP
> (`snmp_set_config`). MIBs: MIB-II (system, ip, icmp, tcp, udp, snmp), IF-MIB (`ifIndex` 1 =
> station `wlan0`, 2 = soft-AP `ap0`, 64-bit counters), ENTITY-MIB (the board's hardware; the
> SD card row only while a card is mounted), ENTITY-SENSOR-MIB (temperature, humidity, battery
> voltage, RSSI), and the private `EPAPER154G-MIB` (`docs/EPAPER154G-MIB.txt`, enterprise
> 99999, configurable). Traps and informs are sent only on request (`snmp_send_trap`,
> `POST /api/snmp/trap`).
>
> ```sh
> snmpwalk -v2c -c public simstation-154g.local system
> snmptable -v2c -c public -Ci simstation-154g.local IF-MIB::ifXTable
> snmptable -v2c -c public -Ci simstation-154g.local ENTITY-SENSOR-MIB::entPhySensorTable
> snmpwalk -v3 -l authPriv -u ops -a SHA -A <auth pass> -x AES -X <priv pass> simstation-154g.local .1.3.6.1.4.1.99999
> ```

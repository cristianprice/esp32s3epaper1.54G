# snmp_sim: integration notes (PLAN 13.1, phase 11)

`snmp_sim` is the SNMP simulation core. It serves datasets from `/sdcard/snmp`, keeps an OID index
in PSRAM, and reads the values from the SD card when a request comes in. It has no lwIP code.
Phase 11 connects it to the lwIP agent, REST, MCP and the web UI. This note lists everything that
step needs.

Branch `feat/snmp-sim-core`. The component is self-contained:

- `components/snmp_sim`: sources, `include/snmp_sim.h`, and `CMakeLists.txt` with
  `PRIV_REQUIRES esp_timer`.
- `test/host/snmp_sim`: host tests. Run `make test` there; it uses ASan/UBSan.

## 1. Files

| File | Role |
|---|---|
| `include/snmp_sim.h` | Public API (the only header other components include) |
| `snmp_sim.c` | Dataset registry, sidecar, lookups merged with the overlay, SET, save/discard, change detection, worker task |
| `sim_index.c` | Index build, full or sparse (one scan, sort, duplicates), lookups, ordered iteration |
| `sim_cache.c` | 256 KB block cache (4 KB blocks, LRU); owns the open `FILE*` handles (LRU, at most 4 by default) |
| `sim_reader.c` | Splits a file into records (snmprec lines; walk records with multi-line STRING and Hex-STRING) |
| `sim_value.c` | OID keys, `.snmprec` and `snmpwalk -On` parsers, formatters (net-snmp style, snmprec) |
| `sim_overlay.c` | Overlay of live edits (sorted array in PSRAM) |
| `snmp_sim_port.h`, `port_idf.c`, `port_posix.c` | Platform hooks: PSRAM allocation, mutex, event, task, clock, fsync, replace |

## 2. Public API

```c
/* lifecycle */
void snmp_sim_default_config(snmp_sim_config_t *cfg);
snmp_sim_err_t snmp_sim_init(const snmp_sim_config_t *cfg);   /* scans cfg->dir, starts the worker */
void snmp_sim_set_real_community(const char *community);      /* a dataset named like it is flagged, never served */
void snmp_sim_set_storage_available(bool available);          /* SD removed/back */
void snmp_sim_poll(void);                                     /* directory rescan + stat; worker does it every 5 s */
void snmp_sim_file_begin_write(const char *path);             /* uploader: before writing/deleting/renaming a file in the dir */
void snmp_sim_file_end_write(const char *path);               /* uploader: after; re-scans and re-indexes */

/* agent path (SNMP receive task) */
bool snmp_sim_exists(const char *name);                       /* dataset present, enabled, not flagged */
snmp_sim_err_t snmp_sim_prepare(const char *name);            /* first-index wait (<= 2 s); error = drop packet */
snmp_sim_err_t snmp_sim_get(name, oid, oid_len, &val);
snmp_sim_err_t snmp_sim_getnext(name, oid, oid_len, next, &next_len, &val);
snmp_sim_err_t snmp_sim_getbulk(name, oid, oid_len, max_rep, cb, ctx, &count);
snmp_sim_err_t snmp_sim_set_test(name, oid, oid_len, &val);   /* writable? exists? same type? */
snmp_sim_err_t snmp_sim_set(name, oid, oid_len, &val);        /* set_test + overlay */

/* management (REST/MCP/web) */
size_t snmp_sim_list(snmp_sim_info_t *out, size_t max);
snmp_sim_err_t snmp_sim_info(name, &info);
size_t snmp_sim_messages(name, msgs, max);                    /* first 50 parse warnings/errors with line numbers */
snmp_sim_err_t snmp_sim_walk(name, start, start_len, max, cb, ctx, &count);  /* pinned index */
snmp_sim_err_t snmp_sim_edit_set(name, oid, oid_len, &val);   /* allowed even if not writable */
snmp_sim_err_t snmp_sim_edit_delete(name, oid, oid_len);
snmp_sim_err_t snmp_sim_save(name);                           /* .tmp, fsync, rename, keeps the format */
snmp_sim_err_t snmp_sim_discard(name);
snmp_sim_err_t snmp_sim_reindex(name, wait);                  /* call after an upload */
snmp_sim_err_t snmp_sim_configure(name, enabled, writable, live_uptime, description); /* -1/NULL = keep; writes <name>.json */

/* conversions for REST/MCP text */
bool   snmp_sim_oid_parse(text, oid, &len);                   /* "1.3.6.1..." or ".1.3.6.1..." */
size_t snmp_sim_oid_format(oid, len, buf, n);
snmp_sim_err_t snmp_sim_value_from_text(type, text, &val);    /* snmpset letters i s x n o a c u t C, snmprec tags, names */
size_t snmp_sim_value_to_text(&val, buf, n);
size_t snmp_sim_format_walk(oid, len, &val, buf, n);          /* net-snmp `-On` line */
size_t snmp_sim_format_snmprec(oid, len, &val, buf, n);
const char *snmp_sim_type_name(type), *snmp_sim_err_str(err), *snmp_sim_state_str(st);
```

### Values

`snmp_sim_value_t.type` is the BER tag: 0x02, 0x04, 0x05, 0x06, 0x40 to 0x44, and 0x46. These are
the same numbers as lwIP's `SNMP_ASN1_TYPE_*`. The value bytes use lwIP's raw layout:

- INTEGER: `s32`;
- Counter32, Gauge32 and TimeTicks: `u32`;
- Counter64: `u64`;
- IpAddress: 4 bytes in network order;
- OID: an array of `u32`, with `len = 4 * n`;
- octets and Opaque: the bytes themselves.

`get_value` can therefore `memcpy(value, val.v.bytes, val.len)` and return `val.len`. Values hold at
most 1024 bytes; longer walk values are truncated and reported as a warning.

### Error mapping

| `snmp_sim_err_t` | Agent behaviour |
|---|---|
| `NO_DATASET`, `DISABLED`, `NOT_READY`, `BUSY` | Drop the packet (no response), as for an unknown community |
| `NO_SUCH_OBJECT` (get) | `SNMP_ERR_NOSUCHINSTANCE` (lwIP reports noSuchObject/Instance) |
| `END_OF_MIB` (getnext) | `SNMP_ERR_NOSUCHINSTANCE` from `get_next_instance` (lwIP emits endOfMibView) |
| `NOT_WRITABLE` | `SNMP_ERR_NOTWRITABLE` |
| `NO_CREATION` | `SNMP_ERR_NOCREATION` |
| `WRONG_TYPE` | `SNMP_ERR_WRONGTYPE` |
| `INVALID`, `NO_MEM`, `IO` | `SNMP_ERR_GENERROR` |

## 3. Wiring into the lwIP agent (`snmp_agent`, phase 11)

The receive loop is the `esp32SnmpEmulator` pattern: `peek_request()`, then `snmp_receive()`, one
packet at a time.

1. **Dispatch** in `peek_request()`. Reset `s_sim_ds[0] = 0` on every packet.
   - **v2c:** read the community.
     - If it equals the board's read community: use the real MIBs.
     - Else, if `snmp_sim_exists(community)`: copy the community into `s_sim_ds`, call
       `snmp_set_community(s_sim_ds)` and `snmp_set_community_write(s_sim_ds)`, and
       `snmp_set_mibs(&s_sim_mib_list, 1)`.
     - Else: leave both communities at the "no community" value, so lwIP counts
       `snmpInBadCommunityNames`.
   - **v3:** read the USM user name in the clear and look up the user.
     - If `view == "device"`: use the real MIBs.
     - Otherwise the view is a dataset name: same as v2c, with `s_sim_rw = user->rw`.
   - **Then:** for a dataset, call `snmp_sim_prepare(s_sim_ds)`. If it returns an error, don't
     call `snmp_receive()`; drop the packet. This gives the "first index waits up to 2 s, then no
     response" rule.
   - After `snmp_receive()`, restore the real MIB list.
2. **Dataset MIB:** one leaf node at `.1` that answers every OID under `1.x`. Datasets with OIDs
   under `0.x` or `2.x` are not reachable; see the open questions.

   ```c
   static const u32_t s_sim_base[] = {1};
   static snmp_sim_value_t s_sim_val;   /* one varbind at a time, SNMP task only */
   static u32_t s_sim_full[SNMP_SIM_OID_MAX];

   static snmp_err_t sim_fill(struct snmp_node_instance *ni) {
       ni->asn1_type = s_sim_val.type;
       ni->access = (s_sim_rw_allowed && dataset_writable) ? SNMP_NODE_INSTANCE_READ_WRITE
                                                           : SNMP_NODE_INSTANCE_READ_ONLY;
       ni->get_value = sim_get_value;      /* memcpy(value, s_sim_val.v.bytes, len); return len */
       ni->set_test  = sim_set_test;       /* -> snmp_sim_set_test(), map errors as above */
       ni->set_value = sim_set_value;      /* -> snmp_sim_set() */
       return SNMP_ERR_NOERROR;
   }
   static snmp_err_t sim_get_instance(const u32_t *root, u8_t root_len, struct snmp_node_instance *ni) {
       /* full OID = root (".1") + ni->instance_oid */
       ... build s_sim_full ...;
       if (snmp_sim_get(s_sim_ds, s_sim_full, n, &s_sim_val) != SNMP_SIM_OK) return SNMP_ERR_NOSUCHINSTANCE;
       return sim_fill(ni);
   }
   static snmp_err_t sim_get_next_instance(const u32_t *root, u8_t root_len, struct snmp_node_instance *ni) {
       u32_t next[SNMP_SIM_OID_MAX]; size_t nl;
       if (snmp_sim_getnext(s_sim_ds, s_sim_full, n, next, &nl, &s_sim_val) != SNMP_SIM_OK || next[0] != 1)
           return SNMP_ERR_NOSUCHINSTANCE;
       snmp_oid_assign(&ni->instance_oid, next + 1, nl - 1);   /* strip the ".1" root */
       return sim_fill(ni);
   }
   static const struct snmp_leaf_node s_sim_leaf = {
       .node = { .node_type = SNMP_NODE_LEAF, .oid = 1 },
       .get_instance = sim_get_instance, .get_next_instance = sim_get_next_instance };
   static const struct snmp_mib s_sim_mib = SNMP_MIB_CREATE(s_sim_base, &s_sim_leaf.node);
   ```

   This is a sketch: check the field names against the lwIP 2.2 headers in ESP-IDF 5.5. The
   emulator's `mib2_get_instance` and `mib2_get_next_instance` in `snmp_agent.c` show the same
   root-plus-instance handling.
3. **lwIP options** (`sdkconfig` or `lwipopts`):
   - `SNMP_MAX_OBJ_ID_LEN` defaults to 50. Real walks contain longer OIDs: the USM and VACM tables
     in the bundled Linux walk reach about 40 sub-ids. Raise it to at least 64; the core accepts
     128.
   - `SNMP_MAX_OCTET_STRING_LEN` and `SNMP_MAX_VALUE_SIZE` default to 127. Raise them to 1024, or
     the glue must truncate (`hrSWRunParameters` and `sysDescr` are often longer).
   - Counter64 must use `u64_t`, which needs `LWIP_HAVE_INT64`; ESP-IDF has it.
4. **GETBULK:** lwIP turns it into repeated `get_next_instance` calls, which is fine. The core's
   `snmp_sim_getbulk()` serves REST and tests.
5. **SET:**
   - lwIP checks the varbind type against `ni->asn1_type` itself, which yields `wrongType`.
   - `set_test` calls `snmp_sim_set_test()`; `set_value` calls `snmp_sim_set()`.
   - A v3 user with `ro` must get `notWritable`: check `s_sim_rw` in `set_test` before calling the
     core.
6. **Live uptime:** set `cfg.uptime_cs` to a function returning the board's uptime in
   centiseconds, for example `esp_timer_get_time() / 10000`. It applies to `1.3.6.1.2.1.1.3.0`
   when the sidecar keeps `live_uptime` (the default), on GET, GETNEXT and walks.

## 4. `main.c` and `sd_service`

```c
snmp_sim_config_t c;
snmp_sim_default_config(&c);            /* dir /sdcard/snmp, budget 3 MB, cache 256 KB, 4 files */
c.real_community = nvs_read_community;  /* default "public" */
c.uptime_cs = board_uptime_cs;
snmp_sim_init(&c);                      /* after sd_service_start(); safe with no card */
sd_service_on_event(sim_sd_event, NULL);
/* sim_sd_event: SD_EVENT_INSERTED -> snmp_sim_set_storage_available(true)
 *               SD_EVENT_REMOVED  -> snmp_sim_set_storage_available(false) */
```

- When the community is changed from the web or MCP, call `snmp_sim_set_real_community()`.
- **Open files:** `sd_service` allows `SD_MAX_FILES` = 12 open files for all users together.
  `snmp_sim` keeps at most `max_open_files` = 4 dataset files open, and reopens others on demand,
  checking size and mtime. The builder and `save` each hold one more while they run. So budget 6
  for `snmp_sim`, or lower `max_open_files`.
- Create `/sdcard/snmp` at mount time if it is missing (`sd_mkdir("/snmp", false)`).
- **Uploads (required).** `CONFIG_FATFS_FS_LOCK=0` in this project, so FatFs does not stop a
  write, unlink or rename of a file that `snmp_sim` holds open; it just corrupts the reads.
  Every writer of a file in `/sdcard/snmp` must bracket the write:
  - the writers are FTP `STOR`/`DELE`/`RNFR`+`RNTO`, the web upload, and MCP `sd_write` (every
    chunk sequence) and delete/rename;
  - before opening the file: `snmp_sim_file_begin_write("/sdcard/snmp/<file>")`. It closes
    `snmp_sim`'s handles on the file and holds the dataset; requests get no response meanwhile.
    It never waits: a running index build of the file stops within a few hundred records and
    is requeued, and a running save does not rename over the file (audit M7).
  - after closing it, also on error: `snmp_sim_file_end_write(path)`. It re-scans the directory,
    so new datasets appear at once, and re-indexes the dataset; with unsaved edits the dataset
    goes to `conflict`.
  - Paths outside datasets are ignored by `begin`, and `end` then only re-scans, so the hooks can
    be called for every path under `/sdcard/snmp` without checking.
  - The 5 s watcher still catches writers that don't use the hooks, but with the risk above.
  - `snmp_sim_save()` closes its own handles before the replace.

## 4a. Build system and sdkconfig

- **`src/CMakeLists.txt`:** add `snmp_sim` to `REQUIRES`. Do the same in the `CMakeLists.txt` of
  every component that calls the API (`snmp_agent`, `device_api`, `mcp_tools`).
- **`sdkconfig.defaults`:** nothing new is needed. These existing settings are required, and
  already set on `main` (checked in `sdkconfig.esp32s3epaper154g`):
  - `CONFIG_SPIRAM_ALLOW_STACK_EXTERNAL_MEMORY=y`, for the worker's PSRAM stack;
  - `CONFIG_FATFS_LFN_HEAP=y` and `CONFIG_FATFS_MAX_LFN=255`, because `*.snmprec` and dataset
    names longer than 8.3 need long file names;
  - `CONFIG_FATFS_FS_LOCK=0`. It is not required, but it is the reason for the upload protocol in
    section 4. With FS_LOCK > 0, writing a file `snmp_sim` holds open would fail with `FR_LOCKED`
    instead; the same hooks fix that too.
- **lwIP SNMP options:** see section 3, point 3.

## 4b. README section (to add when integrated)

> **SNMP simulation.** Each file in `/sdcard/snmp/` is a simulated agent, named after the file:
> - `<name>.snmprec`: snmpsim format `OID|type|value`, with types 2, 4, 4x, 5, 6, 64, 65, 66, 67,
>   68 and 70; variation modules are served as static values;
> - `<name>.walk`: the output of `snmpwalk -v2c -c public -On <host> .1 > <name>.walk`;
> - optional `<name>.json`: `{"enabled": true, "writable": false, "live_uptime": true,
>   "description": "..."}`.
>
> Names are `[A-Za-z0-9._-]{1,32}`. A file named like the board's community is ignored. Query
> a dataset with its name as the community: `snmpwalk -v2c -c core-switch -On <board> .1`,
> `snmptable -v2c -c core-switch <board> IF-MIB::ifTable`. For v3, set a user's view to the
> dataset name. `sysUpTime.0` is the board's real uptime unless `live_uptime` is false.
> Uploaded files are picked up without a reboot.
>
> **Limits:**
> - 3 MB of PSRAM for all indexes, about 27 B per OID: roughly 110k OIDs fully indexed.
>   Above that the index is sparse, which is slower and needs a file sorted by OID.
> - Values up to 1024 bytes; records up to 16 KB.
> - Up to 32 datasets.
> - Edits (web, MCP, SNMP SET on `writable` datasets) are kept in RAM until Save.

## 5. REST (`device_api`) and MCP (`mcp_tools`)

| REST | MCP | Core call |
|---|---|---|
| `GET /api/sim/snmp` | `snmp_sim_list` | `snmp_sim_list()` → name, format, state (`snmp_sim_state_str`), oid_count, index_mode, warnings/errors, overlay_count, enabled, writable, flagged, both_formats |
| `GET /api/sim/snmp/{name}` | `snmp_sim_info` | `snmp_sim_info()` + `snmp_sim_messages()` (line, error/warn, text) |
| `GET /api/sim/snmp/{name}/walk?oid=&max=` | `snmp_sim_walk` (`name`, `oid`, `max`) | `snmp_sim_walk()`; per OID: `snmp_sim_oid_format`, `snmp_sim_type_name`, `snmp_sim_value_to_text`, and optionally the raw record |
| `POST …/{name}/set` `{oid,type,value}` | `snmp_sim_set` | `snmp_sim_value_from_text()` + `snmp_sim_edit_set()` |
| `POST …/{name}/delete` `{oid}` | `snmp_sim_delete` | `snmp_sim_edit_delete()` |
| `POST …/{name}/save` | `snmp_sim_save` | `snmp_sim_save()` |
| `POST …/{name}/discard` | `snmp_sim_discard` | `snmp_sim_discard()` |
| `POST …/{name}/reindex` | (none) | `snmp_sim_reindex(name, false)` |
| `POST …/{name}/configure` `{enabled,writable,live_uptime,description}` | `snmp_sim_configure` | `snmp_sim_configure()` |

- Cap `max` for walks, for example at 1000 (default 100), and return `next` (the last OID) so
  clients can page.
- Walks run on the REST/MCP task and take the lookup lock per OID only, so the agent is not
  blocked.
- **Web, Simulation tab:**
  - dataset list (the list fields above, and the messages);
  - upload into `/sdcard/snmp` (existing SD upload, bracketed by `snmp_sim_file_begin_write`/`end_write`);
  - enable/writable toggles (`configure`);
  - OID browser: paged `walk` with an `oid` prefix, plus edit, add and delete through
    `set`/`delete`, with Save and Discard buttons;
  - state `conflict`: show both buttons and explain that the file changed on the card.

## 6. Tasks, memory, timing

| Item | Where | Size |
|---|---|---|
| Worker task `snmp_sim` | stack in **PSRAM** (`xTaskCreatePinnedToCoreWithCaps`; it does SD I/O only, never flash or NVS), priority 3 | 6 KB |
| Index | PSRAM | about 24 to 27 B per OID in full mode (12 B entry plus the OID key, 1 to 3 B per sub-id); about 1 B per OID in sparse mode. All datasets share a 3 MB budget |
| Index build peak | PSRAM | Storage is chunked (48 KB entry chunks, 64 KB key chunks; no realloc copies) and trimmed at the end, so a build needs its final size plus at most about 112 KB. **The old index of the same dataset keeps serving until the swap**, so re-indexing a dataset that holds the whole budget peaks at about 2 � budget (6 MB with defaults). Lower `index_budget` if PSRAM is tight |
| Block cache | PSRAM | 256 KB |
| Lookup scratch, registry | PSRAM | about 20 KB record buffer and about 20 KB state for 32 datasets |
| Builder and save buffers | PSRAM, while running | about 25 KB and 60 KB |
| Overlay | PSRAM | about 40 B plus the value size per edited OID (at most 10,000 per dataset) |
| Mutexes | internal (FreeRTOS) | 3 global, plus 1 per dataset (created on first sight) |
| Caller stack (SNMP task) | internal | `snmp_sim_value_t` is 1.03 KB, so keep it static as in the sketch; the lookup path itself uses an estimated 1 KB of stack (not measured on the board). Add about 2 KB to the SNMP task stack |

Host numbers for 100k OIDs, 12 sub-ids each (`bench_snmp_sim`, `-O2`, x86):

| Format | Index | Build | GET | GETNEXT (random) | Full walk |
|---|---|---|---|---|---|
| snmprec | full, 27 B/OID | 21 ms | 2.6 µs | 2.6 µs | 0.6 µs/OID |
| snmprec | sparse, 0.8 B/OID | 18 ms | 14 µs | 14 µs | 4.3 µs/OID |
| walk | full | 27 ms | 2.7 µs | 2.7 µs | 0.6 µs/OID |
| walk | sparse | 22 ms | 15 µs | 15 µs | 5.1 µs/OID |

- On the ESP32-S3 the build is bound by SD read speed: 4 to 6 MB for 100k OIDs is expected to
  take seconds. Measure it on the board.
- A lookup reads at most one or two 4 KB blocks in full mode. In sparse mode it reads the blocks
  covering up to 32 records.

## 7. Behaviour worth knowing

- **Change detection:**
  - size and mtime, checked at most once per second on use, and by the worker every 5 s;
  - also `snmp_sim_file_end_write()`, `snmp_sim_reindex()` and `snmp_sim_poll()`;
  - directory scans are serialized (worker, poll and storage events).
  - FAT mtime has a 2 s granularity. A rewrite with the same size within 2 s is only seen through
    an explicit reindex or poll, or through the stale check below.
- **FATFS overwrite in place:** an upload that rewrites the file in place makes the old index's
  offsets point at new bytes.
  - Every read checks that the parsed OID equals the indexed one.
  - A reopened file must still have the indexed size and mtime.
  - A mismatch answers `NOT_READY` (no response) and queues a re-index.
  - The host test "file replaced during a walk" proves the POSIX behaviour, where a rename
    creates a new inode and the old handle keeps reading the old file. On FATFS, expect a short
    window of dropped requests instead.
- **Save:**
  - It writes `<file>.tmp`, fsyncs it, then replaces the file. FATFS needs an unlink first, and an
    interrupted save is recovered from `.tmp` at the next scan.
  - It rebuilds the index and clears only the saved overlay entries.
  - It rewrites the file in OID order and keeps every valid record byte for byte: walk enum
    labels, multi-line strings, snmprec variation tags. Comments, blank lines, invalid lines and
    "No Such Object" lines are dropped, and duplicates keep only the winner.
  - Edited OIDs are written in the file's format.
- **Sparse mode:**
  - It needs a file sorted by OID.
  - A file that is unsorted and too big for the remaining budget goes to state `error` with the
    message "sort it by OID".
  - Datasets idle for at least 60 s are dropped first, least recently used first, so busy datasets
    don't thrash.
- **Walk format:**
  - `snmpwalk -On`, also with `-Oe`, `-Ot` and `-OU`; `-Ot` timeticks are bare numbers.
  - Don't use `-Oq` or `-OQ`: without type prefixes the values are ambiguous.
  - Symbolic walks (`SNMPv2-MIB::…`, `iso.3…`) are rejected per line, with the line number and
    the hint "record the walk with snmpwalk -On".

## 8. Verified on the host (`make test`, ASan/UBSan, 29,111 checks)

- **Key order:** includes 16383/16384 and 2^28 boundaries, and 20k random pairs.
- **Fixtures:** both formats with tricky lines, CRLF files, symbolic walks.
- **100k round trip:** GETNEXT and pinned walks in full and sparse mode, both formats, plus random
  GETs.
- **Unsorted input and duplicates:**
  - unsorted files;
  - duplicates, where the later one wins. Adjacent duplicates are reported with both line
    numbers; non-adjacent ones in unsorted files get a summary count.
  - unsorted files over budget;
  - sparse mode with duplicates.
- **Long records:** records over 16 KB are rejected (build, sparse scan, walk, save), and values
  over 1024 bytes are truncated with a warning.
- **Upload protocol:** `begin_write` and `end_write`.
- **Edits:** overlay set/add/delete, save in both formats and both modes, re-open, discard.
- **Conflict:** an external change with unsaved edits, resolved by save (merge) or discard. A save
  is not mistaken for an external change.
- **SNMP SET:** notWritable, wrongType and noCreation; the sidecar read and written; live uptime
  on GET and GETNEXT.
- **Discovery and storage:**
  - name rules;
  - the flagged real community;
  - both formats present;
  - upper-case extensions;
  - `.tmp` recovery;
  - SD removed and back;
  - file deleted.
- **LRU and handles:** LRU eviction and budget; more datasets than file handles; a file replaced
  while its handle is closed.
- **Background worker:** rate-limited change detection; the old index keeps serving during
  re-index; the first-index wait (`snmp_sim_prepare`).
- **File replaced during a walk:** the walk completes on the old index, and the next walk sees the
  new file.
- **Real recordings:** snmpsim's recorded device data, three `.snmprec` files, and two net-snmp
  `snmpwalk` outputs, 161 to 3,882 OIDs each. Walk-back through the index is byte-identical to
  the source files, minus the "No more variables" marker lines. No snmpd or SNMP device was
  reachable from the host, so no live walk was taken.
  - To reproduce, create a venv and install `snmpsim-lextudio` (`python3 -m venv /tmp/snmpvenv`,
    then `/tmp/snmpvenv/bin/pip install snmpsim-lextudio`).
  - Copy `site-packages/snmpsim/data/recorded/{linux-full-walk,winxp-full-walk,eaton-9PX-partial-walk}.snmprec`
    and `data/foreignformats/{linux,winxp1}.snmpwalk` (renamed to `*.walk`) into
    `/tmp/snmp_sim_realdata`.
  - Without that directory the real-data test is skipped.
- Nothing about FATFS was verified on the device; the build was only compiled and linked.

## 9. Open questions for phase 11

1. OIDs outside `1.x` cannot be served through a leaf at `.1`. Should the dataset MIB also
   register `.0` and `.2`?
2. Should the lwIP limits be raised (`SNMP_MAX_OBJ_ID_LEN` 64 to 128, octet strings 1024), or
   should values be truncated in the glue?
3. Should the overlay be saved automatically (for example, on SNMP SET after N seconds)? PLAN
   says edits are lost on reboot, as in the emulator, which is how it works now.
4. Re-indexing keeps the old index until the swap, so the peak is about 2 � budget for the
   largest dataset. Accept it, or lower `index_budget`?
5. A REST/MCP `walk` of a large dataset holds a pinned index. If the file is replaced
   meanwhile, the old index stays in PSRAM until the walk ends; it is not counted against the
   budget after the swap.

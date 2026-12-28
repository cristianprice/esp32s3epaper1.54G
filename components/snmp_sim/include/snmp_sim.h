/* SNMP simulation core: datasets from .snmprec / snmpwalk -On files, indexed in PSRAM, values read
 * from the file on demand, with a RAM overlay for live edits. See INTEGRATION.md.
 *
 * Thread model: lookups (get/getnext/getbulk/set) normally come from the single SNMP receive task;
 * management calls (list/info/walk/edit/save/...) from REST/MCP tasks. Every call is thread safe.
 * Index builds run in a background worker; a lookup never waits longer than the configured lock
 * timeout, except the very first index of a dataset (first_index_wait_ms, default 2 s). */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SNMP_SIM_NAME_MAX     32   /* dataset name: [A-Za-z0-9._-]{1,32} */
#define SNMP_SIM_OID_MAX      128  /* sub-identifiers */
#define SNMP_SIM_VALUE_MAX    1024 /* value bytes (octets/opaque); longer walk values are truncated */
#define SNMP_SIM_DESC_MAX     128
#define SNMP_SIM_MAX_DATASETS 32
#define SNMP_SIM_MSG_MAX      50   /* parse messages kept per dataset */
#define SNMP_SIM_MSG_TEXT     120
#define SNMP_SIM_RECORD_MAX   (16 * 1024) /* longest record (line, or multi-line walk value) */

/* Value types; the numbers are the ASN.1/BER tags, identical to lwIP's SNMP_ASN1_TYPE_* and to
 * the snmprec type field. */
typedef enum {
    SNMP_SIM_T_INTEGER   = 0x02,
    SNMP_SIM_T_OCTETS    = 0x04,
    SNMP_SIM_T_NULL      = 0x05,
    SNMP_SIM_T_OID       = 0x06,
    SNMP_SIM_T_IPADDR    = 0x40,
    SNMP_SIM_T_COUNTER32 = 0x41,
    SNMP_SIM_T_GAUGE32   = 0x42,
    SNMP_SIM_T_TIMETICKS = 0x43,
    SNMP_SIM_T_OPAQUE    = 0x44,
    SNMP_SIM_T_COUNTER64 = 0x46,
} snmp_sim_type_t;

/* Value in lwIP's raw layout: INTEGER int32, Counter32/Gauge32/TimeTicks uint32, Counter64 uint64,
 * IpAddress 4 bytes in network order, OID uint32 array (len = 4 * sub-ids), octets/opaque bytes,
 * NULL len 0. `len` is the number of valid bytes in `v`. */
typedef struct {
    uint8_t  type;
    uint16_t len;
    union {
        int32_t  i32;
        uint32_t u32;
        uint64_t u64;
        uint32_t oid[SNMP_SIM_VALUE_MAX / 4];
        uint8_t  bytes[SNMP_SIM_VALUE_MAX];
    } v;
} snmp_sim_value_t;

typedef enum {
    SNMP_SIM_OK = 0,
    SNMP_SIM_ERR_NO_DATASET,     /* unknown/flagged/removed dataset or storage gone: no response */
    SNMP_SIM_ERR_DISABLED,       /* dataset disabled in its sidecar: no response */
    SNMP_SIM_ERR_NOT_READY,      /* first index still running, or index in error: no response */
    SNMP_SIM_ERR_BUSY,           /* lock timeout: drop the packet, the manager retries */
    SNMP_SIM_ERR_NO_SUCH_OBJECT, /* GET: OID not in the dataset */
    SNMP_SIM_ERR_END_OF_MIB,     /* GETNEXT: nothing after this OID */
    SNMP_SIM_ERR_NOT_WRITABLE,   /* SNMP SET on a dataset without "writable" */
    SNMP_SIM_ERR_WRONG_TYPE,     /* SNMP SET with a type different from the current value */
    SNMP_SIM_ERR_NO_CREATION,    /* SNMP SET on an OID that does not exist */
    SNMP_SIM_ERR_BAD_VALUE,      /* unparseable value/type/OID text */
    SNMP_SIM_ERR_NO_MEM,
    SNMP_SIM_ERR_IO,
    SNMP_SIM_ERR_INVALID,        /* bad argument, bad name */
} snmp_sim_err_t;

typedef enum { SNMP_SIM_FMT_SNMPREC = 0, SNMP_SIM_FMT_WALK = 1 } snmp_sim_format_t;

typedef enum {
    SNMP_SIM_ST_IDLE = 0,  /* discovered, no index in memory (never used, or dropped by LRU) */
    SNMP_SIM_ST_INDEXING,  /* first index running (a re-index keeps the state READY) */
    SNMP_SIM_ST_READY,
    SNMP_SIM_ST_ERROR,     /* see messages */
    SNMP_SIM_ST_CONFLICT,  /* file changed on disk while unsaved overlay edits exist */
} snmp_sim_state_t;

typedef enum { SNMP_SIM_IDX_NONE = 0, SNMP_SIM_IDX_FULL, SNMP_SIM_IDX_SPARSE } snmp_sim_index_mode_t;

typedef struct {
    const char *dir;              /* dataset directory, default "/sdcard/snmp" */
    const char *real_community;   /* the board's own v2c community, default "public" */
    size_t   index_budget;        /* all indexes together, default 3 MB; above it: sparse */
    size_t   cache_size;          /* block cache, default 256 KB */
    size_t   cache_block;         /* block size, default 4 KB */
    uint32_t sparse_step;         /* sparse index keeps every Nth OID, default 32 */
    uint32_t first_index_wait_ms; /* a lookup waits this long for a first index, default 2000 */
    uint32_t lock_timeout_ms;     /* lookups give up (BUSY) after this, default 250 */
    uint32_t check_interval_ms;   /* stat() of the file on use at most this often, default 1000 */
    uint32_t watch_interval_ms;   /* background directory/stat poll, default 5000; 0 = none */
    uint32_t evict_idle_ms;       /* only datasets idle this long are dropped for budget, 60000 */
    uint32_t overlay_max;         /* overlay entries per dataset, default 10000 */
    uint32_t overlay_budget;      /* bytes of all overlays together (PSRAM), default 512 KB:
                                     edits beyond it fail with SNMP_SIM_ERR_NO_MEM (audit M13) */
    uint32_t max_open_files;      /* dataset files kept open (LRU), default 4, max 16; the
                                     builder and save use one more each while running */
    bool     background;          /* start the worker task (default true); false = builds run
                                     synchronously in the calling task (tests) */
    uint32_t worker_stack;        /* default 6144 */
    int      worker_prio;         /* default 3 */
    /* Live sysUpTime.0 in centiseconds; NULL = always serve the recorded value. */
    uint32_t (*uptime_cs)(void);
} snmp_sim_config_t;

typedef struct {
    char     name[SNMP_SIM_NAME_MAX + 1];
    char     description[SNMP_SIM_DESC_MAX];
    snmp_sim_format_t format;
    snmp_sim_state_t state;
    snmp_sim_index_mode_t index_mode;
    bool     enabled, writable, live_uptime;
    bool     conflict;
    bool     reindexing;          /* a background re-index is running or queued */
    bool     saving;              /* a snmp_sim_save_async() save is queued or running */
    int      last_save;           /* snmp_sim_err_t of the last finished async save, -1 = none */
    bool     flagged;             /* named like the real community: never served */
    bool     both_formats;        /* <name>.snmprec and <name>.walk both exist; snmprec used */
    uint32_t oid_count;           /* unique OIDs in the file */
    uint32_t warnings, errors;    /* parse warnings/errors (all, not only the first 50) */
    uint32_t duplicates, skipped; /* duplicate OIDs (later wins); skipped walk lines */
    uint32_t overlay_count;       /* unsaved edits (sets + deletes) */
    uint32_t index_bytes;         /* PSRAM used by the index */
    uint32_t index_ms;            /* last index build time */
    uint64_t file_size;
    int64_t  file_mtime;
    uint32_t last_use_ms;
} snmp_sim_info_t;

typedef struct {
    uint32_t line;                /* 1-based line in the file, 0 = not line-specific */
    bool     error;               /* false = warning */
    char     text[SNMP_SIM_MSG_TEXT];
} snmp_sim_msg_t;

/* raw/raw_len: the record text in the file (NULL for overlay values). Return false to stop. */
typedef bool (*snmp_sim_walk_cb)(void *ctx, const uint32_t *oid, size_t oid_len,
                                 const snmp_sim_value_t *val, const char *raw, size_t raw_len);

/* ---- lifecycle ---- */
void snmp_sim_default_config(snmp_sim_config_t *cfg);
snmp_sim_err_t snmp_sim_init(const snmp_sim_config_t *cfg);  /* scans the directory */
void snmp_sim_deinit(void);
/* The board's own SNMP community: a dataset with this name is flagged and never served. */
void snmp_sim_set_real_community(const char *community);
/* SD card removed (false) / back (true): datasets become unavailable / are rescanned. */
void snmp_sim_set_storage_available(bool available);
/* Directory rescan plus size/mtime check of every dataset; the worker calls it every
 * watch_interval_ms. */
void snmp_sim_poll(void);
/* Upload protocol (FTP STOR, web upload, MCP sd_write, delete/rename) for a file in the dataset
 * directory: call begin before opening the file for writing; it closes snmp_sim's handles on it
 * (FATFS must not write, unlink or rename a file that is open elsewhere) and holds the dataset
 * (requests get no response) until end, which re-scans and re-indexes. `path` is the full path,
 * e.g. "/sdcard/snmp/core-switch.walk"; other paths are ignored by begin. */
void snmp_sim_file_begin_write(const char *path);
void snmp_sim_file_end_write(const char *path);

/* ---- agent path (SNMP receive task) ---- */
/* true when `name` is a dataset that answers requests (exists, enabled, not flagged). The glue
 * uses it to dispatch a community (v2c) or a v3 user's view to the dataset leaf. */
bool snmp_sim_exists(const char *name);
/* Makes sure the dataset has an index, waiting up to first_index_wait_ms for a first build.
 * SNMP_SIM_OK = answer the request; any error = drop the packet (no response), as for an
 * unknown community. Call it once per packet before snmp_receive(). */
snmp_sim_err_t snmp_sim_prepare(const char *name);
/* GET / GETNEXT (oid_len 0 = from the start) with the overlay applied. They wait at most
 * lock_timeout_ms for the dataset lock: SNMP_SIM_ERR_BUSY then means drop the packet. */
snmp_sim_err_t snmp_sim_get(const char *name, const uint32_t *oid, size_t oid_len,
                            snmp_sim_value_t *val);
snmp_sim_err_t snmp_sim_getnext(const char *name, const uint32_t *oid, size_t oid_len,
                                uint32_t *next, size_t *next_len, snmp_sim_value_t *val);
/* Up to max_rep successive GETNEXTs from oid; returns the count through *count. */
snmp_sim_err_t snmp_sim_getbulk(const char *name, const uint32_t *oid, size_t oid_len,
                                uint32_t max_rep, snmp_sim_walk_cb cb, void *ctx, uint32_t *count);
/* SNMP SET: checks writable, existence (noCreation) and type (wrongType), then sets. */
snmp_sim_err_t snmp_sim_set_test(const char *name, const uint32_t *oid, size_t oid_len,
                                 const snmp_sim_value_t *val);
snmp_sim_err_t snmp_sim_set(const char *name, const uint32_t *oid, size_t oid_len,
                            const snmp_sim_value_t *val);

/* ---- management (REST/MCP/web) ---- */
/* list/info/messages copy the state under the dataset lock (they may wait for it). list fills up
 * to max entries of the datasets present; messages copies up to max index/parse messages. */
size_t snmp_sim_list(snmp_sim_info_t *out, size_t max);
snmp_sim_err_t snmp_sim_info(const char *name, snmp_sim_info_t *info);
size_t snmp_sim_messages(const char *name, snmp_sim_msg_t *out, size_t max);
/* Walks up to max OIDs after start (start_len 0 = from the beginning) on a pinned index: a file
 * replaced meanwhile does not disturb the walk; the next walk sees the new file. */
snmp_sim_err_t snmp_sim_walk(const char *name, const uint32_t *start, size_t start_len,
                             uint32_t max, snmp_sim_walk_cb cb, void *ctx, uint32_t *count);
/* Overlay edits, allowed whether or not the dataset is writable. */
snmp_sim_err_t snmp_sim_edit_set(const char *name, const uint32_t *oid, size_t oid_len,
                                 const snmp_sim_value_t *val);
snmp_sim_err_t snmp_sim_edit_delete(const char *name, const uint32_t *oid, size_t oid_len);
/* Merge the overlay into the file (.tmp, fsync, rename), keeping the file's format. */
snmp_sim_err_t snmp_sim_save(const char *name);
/* The same save, run by the background worker (callers with small or shared stacks: MCP in the
 * 8080 server task). Waits at most wait_ms: then *pending = true and SNMP_SIM_OK, and the save
 * goes on (snmp_sim_info(): saving, then last_save). SNMP_SIM_ERR_BUSY while one is queued or
 * running for this dataset. Without the background worker it saves in the caller. */
snmp_sim_err_t snmp_sim_save_async(const char *name, uint32_t wait_ms, bool *pending);
/* Drops all unsaved overlay edits; SNMP_SIM_ERR_BUSY while a build or save runs. */
snmp_sim_err_t snmp_sim_discard(const char *name);
/* Queues a re-index; wait = block until it finished (at most 120 s, then SNMP_SIM_ERR_BUSY). */
snmp_sim_err_t snmp_sim_reindex(const char *name, bool wait);
/* -1 = keep. Writes <name>.json. description NULL = keep. */
snmp_sim_err_t snmp_sim_configure(const char *name, int enabled, int writable, int live_uptime,
                                  const char *description);

/* ---- conversions ---- */
const char *snmp_sim_err_str(snmp_sim_err_t err);
const char *snmp_sim_state_str(snmp_sim_state_t st);
const char *snmp_sim_type_name(uint8_t type);           /* "INTEGER", "OCTET STRING", ... */
bool snmp_sim_valid_name(const char *name);
/* "1.3.6.1" or ".1.3.6.1" */
bool snmp_sim_oid_parse(const char *text, uint32_t *oid, size_t *oid_len);
size_t snmp_sim_oid_format(const uint32_t *oid, size_t oid_len, char *buf, size_t n);
/* type: net-snmp snmpset letters (i s x n o a c u t C), snmprec tags (2 4 4x 5 6 64 65 66 67 68
 * 68x 70) or names (integer string hex null oid ipaddress counter32 gauge32 timeticks opaque
 * counter64). */
snmp_sim_err_t snmp_sim_value_from_text(const char *type, const char *text,
                                        snmp_sim_value_t *val);
/* Display text: printable strings as is, other octets as hex "0A 1B", numbers in decimal. */
size_t snmp_sim_value_to_text(const snmp_sim_value_t *val, char *buf, size_t n);
/* One record as net-snmp `snmpwalk -On` prints it (no trailing newline). */
size_t snmp_sim_format_walk(const uint32_t *oid, size_t oid_len, const snmp_sim_value_t *val,
                            char *buf, size_t n);
/* One snmprec line "oid|tag|value" (no trailing newline). */
size_t snmp_sim_format_snmprec(const uint32_t *oid, size_t oid_len, const snmp_sim_value_t *val,
                               char *buf, size_t n);

#ifdef __cplusplus
}
#endif

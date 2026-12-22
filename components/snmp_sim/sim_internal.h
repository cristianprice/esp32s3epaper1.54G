/* Internal interfaces of snmp_sim (not for other components). */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include "snmp_sim.h"
#include "snmp_sim_port.h"

/* ---------------- OID keys ----------------
 * An OID is stored as an order-preserving, prefix-free byte string so that memcmp() order equals
 * lexicographic OID order (BER base-128 does not have this property). Per sub-identifier:
 *   < 2^7   0xxxxxxx
 *   < 2^14  10xxxxxx +1 byte
 *   < 2^21  110xxxxx +2 bytes
 *   < 2^28  1110xxxx +3 bytes
 *   else    11110000 +4 bytes
 * Typical MIB-2 OIDs take one byte per sub-identifier. */
#define SIM_KEY_MAX (SNMP_SIM_OID_MAX * 5)

size_t sim_key_encode(const uint32_t *oid, size_t n, uint8_t *key);
size_t sim_key_decode(const uint8_t *key, size_t klen, uint32_t *oid, size_t max); /* 0 = bad */
int sim_key_cmp(const uint8_t *a, size_t al, const uint8_t *b, size_t bl);

/* Parses dotted decimal (optional leading dot) from s[0..n). *end = first unparsed char. */
bool sim_oid_parse_n(const char *s, size_t n, uint32_t *oid, size_t *len, size_t *used);

/* ---------------- record parsing ---------------- */
typedef enum {
    SIM_REC_OK = 0,
    SIM_REC_SKIP,      /* not a value: "No Such Object", "No more variables", comment, blank */
    SIM_REC_ERR,       /* malformed: msg set */
    SIM_REC_SYMBOLIC,  /* walk made without -On */
} sim_rec_status_t;

/* `warn` receives a warning text for OK records that need one (variation module, units, ...). */
sim_rec_status_t sim_parse_record(snmp_sim_format_t fmt, const char *rec, size_t n,
                                  uint32_t *oid, size_t *oid_len, snmp_sim_value_t *val,
                                  char *msg, size_t msgn, bool *warn);
/* Parses only the OID at the start of a record (fast path for scans). */
bool sim_parse_record_oid(snmp_sim_format_t fmt, const char *rec, size_t n, uint32_t *oid,
                          size_t *oid_len);

/* ---------------- record reader ----------------
 * Reads a file through `fill` into a window buffer and splits it into records: one line for
 * snmprec; for walks a record line plus continuation lines (multi-line quoted STRING, Hex-STRING
 * rows). The same code is used by the index builder (streaming file reads) and by lookups and
 * save (block cache reads). */
typedef size_t (*sim_fill_fn)(void *ctx, uint32_t off, uint8_t *dst, size_t n);

typedef enum {
    SIM_RK_RECORD = 0,  /* candidate value record; still to be parsed */
    SIM_RK_JUNK,        /* line that is not a record (reported as error) */
    SIM_RK_SYMBOLIC,    /* line that looks like a symbolic-OID walk record */
    SIM_RK_TOO_LONG,    /* record longer than the buffer */
} sim_rec_kind_t;

typedef struct {
    sim_fill_fn fill;
    void       *ctx;
    snmp_sim_format_t fmt;
    uint8_t    *buf;
    size_t      cap;
    uint32_t    base;   /* file offset of buf[0] */
    size_t      len;    /* valid bytes in buf */
    uint32_t    pos;    /* file offset of the next unread byte */
    uint32_t    mark;   /* file offset that must stay in buf */
    uint32_t    limit;  /* stop at this offset */
    uint32_t    line;   /* 1-based number of the last line returned */
    bool        eof;
} sim_rd_t;

typedef struct {
    uint32_t off, len;  /* record bytes, without the final newline */
    uint32_t line;      /* first line */
    sim_rec_kind_t kind;
    const char *p;      /* pointer to the bytes, valid until the next call */
} sim_rec_t;

void sim_rd_init(sim_rd_t *r, snmp_sim_format_t fmt, sim_fill_fn fill, void *ctx, uint8_t *buf,
                 size_t cap, uint32_t start, uint32_t limit, uint32_t start_line);
bool sim_rd_next(sim_rd_t *r, sim_rec_t *rec); /* false at end */

/* ---------------- formatting helpers ---------------- */
bool sim_is_printable(const uint8_t *p, size_t n);  /* net-snmp rule: isprint || isspace */

/* ---------------- block cache ----------------
 * Also owns the open FILE handles of the indexes: at most `max_files` are open (LRU), opened on
 * demand and checked against the index's size/mtime when reopened (sd_service has a global
 * open-file limit). */
struct sim_index;
typedef struct sim_cache sim_cache_t;
sim_cache_t *sim_cache_create(size_t size, size_t block, uint32_t max_files);
void sim_cache_destroy(sim_cache_t *c);
/* Reads n bytes at off of the index's file. Returns bytes read (short = end of file, I/O error,
 * or the file no longer matches the index). Thread safe. */
size_t sim_cache_read(sim_cache_t *c, struct sim_index *ix, uint32_t off, uint8_t *dst, size_t n);
/* Forgets the index: drops its blocks and closes its file. */
void sim_cache_drop(sim_cache_t *c, struct sim_index *ix);
/* Closes every cached handle on `path` (before the file is replaced or rewritten). Indexes keep
 * working: the next read reopens the file and checks that it still matches. */
void sim_cache_close_path(sim_cache_t *c, const char *path);
void sim_cache_stats(sim_cache_t *c, uint32_t *hits, uint32_t *misses);

/* ---------------- index ---------------- */
#define SIM_ENT_SIZE 12 /* key_off u32, rec_off u32, rec_len u24 | key_len u8 */

/* Index storage in fixed PSRAM chunks: no realloc copies while building, and only the last chunk
 * of each kind is partly used (trimmed when the build ends). */
#define SIM_EC_SHIFT 12                  /* 4096 entries (48 KB) per entry chunk */
#define SIM_EC_N     (1u << SIM_EC_SHIFT)
#define SIM_AC_SHIFT 16                  /* 64 KB key-arena chunks; key_off = chunk << 16 | off */
#define SIM_AC_SIZE  (1u << SIM_AC_SHIFT)

typedef struct {
    uint8_t **ec;           /* entry chunks */
    uint32_t nec, ecap;
    uint8_t **ac;           /* key arena chunks */
    uint32_t nac, acap;
    uint32_t n;             /* entries */
    uint32_t aused;         /* bytes used in the last arena chunk */
    size_t   keys;          /* key bytes in total */
} sim_store_t;

typedef struct sim_msgs {
    snmp_sim_msg_t *m;   /* first SNMP_SIM_MSG_MAX */
    uint32_t n;
    uint32_t warnings, errors;
} sim_msgs_t;

void sim_msgs_add(sim_msgs_t *ms, bool error, uint32_t line, const char *fmt, ...)
    __attribute__((format(printf, 4, 5)));
void sim_msgs_free(sim_msgs_t *ms);

typedef struct sim_index {
    uint32_t id;            /* cache key, unique per build */
    FILE    *f;             /* open on demand by the cache (NULL = closed) */
    char    *fbuf;          /* f's stdio buffer (PSRAM), freed after fclose */
    char    *path;
    bool     stale;         /* reopened file no longer matches */
    snmp_sim_format_t fmt;
    uint32_t file_size;
    int64_t  mtime;
    snmp_sim_index_mode_t mode;
    uint32_t count;         /* entries (checkpoints in sparse mode) */
    uint32_t oids;          /* unique OIDs */
    uint32_t dups, skipped;
    sim_store_t st;         /* count entries */
    size_t   bytes;         /* memory charged to the budget */
    uint32_t build_ms;
    int      refs;          /* protected by the owning dataset's lock */
} sim_index_t;

typedef struct {
    const char *path;
    snmp_sim_format_t fmt;
    size_t   budget;        /* bytes this index may use */
    uint32_t sparse_step;
    /* Called when the full index would exceed `budget`: may free other indexes and return a
     * larger budget (or the same one). */
    size_t (*reclaim)(void *ctx, size_t need);
    void    *reclaim_ctx;
    /* Polled every few hundred records: true stops the build (NULL is returned), for example
     * when an uploader starts replacing the file. May be NULL. */
    bool   (*cancel)(void *ctx);
    void    *cancel_ctx;
} sim_build_opts_t;

/* Builds an index; returns NULL on fatal errors (messages explain). */
sim_index_t *sim_index_build(const sim_build_opts_t *o, sim_msgs_t *msgs);
void sim_index_free(sim_index_t *ix);

/* Lookup context: block cache plus a scratch window (protected by the caller). */
typedef struct {
    sim_cache_t *cache;
    uint8_t     *buf;
    size_t       cap;
    uint8_t     *kbuf;  /* SIM_KEY_MAX bytes */
} sim_io_t;

typedef struct {
    uint8_t  key[SIM_KEY_MAX];
    size_t   klen;
    uint32_t oid[SNMP_SIM_OID_MAX];
    size_t   oid_len;
    snmp_sim_value_t val;
    uint32_t rec_off, rec_len;
} sim_hit_t;

typedef enum { SIM_LK_OK = 0, SIM_LK_NONE, SIM_LK_STALE } sim_lk_t;
/* exact=true: GET; else first OID strictly greater than key. raw bytes stay in io->buf. */
sim_lk_t sim_index_lookup(sim_index_t *ix, sim_io_t *io, const uint8_t *key, size_t klen,
                          bool exact, sim_hit_t *hit);

/* Iterates all OIDs in order (deduplicated); cb gets the raw record. Uses own buffer. */
typedef bool (*sim_iter_cb)(void *ctx, const sim_hit_t *hit, const char *raw);
bool sim_index_foreach(sim_index_t *ix, sim_cache_t *cache, sim_iter_cb cb, void *ctx);

/* ---------------- overlay ---------------- */
typedef struct {
    uint8_t *key;
    uint16_t klen;
    bool     del;
    uint32_t seq;
    snmp_sim_value_t *val; /* NULL for deletes; allocated to the value's size */
} sim_ov_ent_t;

typedef struct {
    sim_ov_ent_t *e;
    uint32_t n, cap;
    uint32_t seq;
} sim_overlay_t;

bool sim_ov_set(sim_overlay_t *ov, const uint8_t *key, size_t klen, const snmp_sim_value_t *val);
bool sim_ov_del(sim_overlay_t *ov, const uint8_t *key, size_t klen);
const sim_ov_ent_t *sim_ov_find(const sim_overlay_t *ov, const uint8_t *key, size_t klen);
const sim_ov_ent_t *sim_ov_next(const sim_overlay_t *ov, const uint8_t *key, size_t klen);
void sim_ov_clear(sim_overlay_t *ov, uint32_t max_seq); /* drop entries with seq <= max_seq */
bool sim_ov_copy(const sim_overlay_t *src, sim_overlay_t *dst);
void sim_ov_free(sim_overlay_t *ov);
/* fopen(path, "rb") with a SIM_STDIO_BUF stdio buffer in PSRAM (*buf, free it after fclose):
 * newlib's own buffer is plain malloc, so internal RAM on the device, and the cache keeps files
 * open for long (internal heap fragmentation). Unbuffered if the buffer cannot be had. */
#define SIM_STDIO_BUF 4096
FILE *sim_fopen_rb(const char *path, char **buf);
/* Bytes held by all overlays (and save snapshots) together; the cost of one more entry. */
size_t sim_ov_bytes(void);
size_t sim_ov_cost(size_t klen, const snmp_sim_value_t *val);
snmp_sim_value_t *sim_value_dup(const snmp_sim_value_t *v);
void sim_value_copy(snmp_sim_value_t *dst, const snmp_sim_value_t *src);

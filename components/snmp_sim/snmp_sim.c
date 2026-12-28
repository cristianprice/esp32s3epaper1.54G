/* snmp_sim: dataset registry, lookups with overlay, save/discard, change detection, worker.
 *
 * State: one global sim_g_t (G, PSRAM) with a fixed table of SNMP_SIM_MAX_DATASETS slots. A slot
 * is never freed once used (its lock lives until deinit), so ds_t pointers stay valid; `present`
 * says whether the dataset file currently exists.
 *
 * Locks (taken in this order; the block cache lock is innermost):
 *   G->scan   one directory scan at a time
 *   G->op     the shared lookup scratch (G->io, G->hit, G->cur, G->qkey); held with d->lock for
 *             the whole of one lookup
 *   G->g      registry (slot table) and the index budget (used_bytes); evict_one takes a
 *             dataset lock under it, but only with a timeout
 *   d->lock   everything else in a ds_t: index pointer, state, overlay, messages, flags
 * Long work (index builds, writing the save file) runs with no lock held: the dataset is marked
 * `busy`, and the index in use is pinned with a reference (refs, under d->lock) so a concurrent
 * re-index cannot free it.
 *
 * Tasks: lookups from the SNMP receive task wait at most cfg.lock_timeout_ms and never build an
 * index themselves (with the background worker); the worker task ("snmp_sim") does directory
 * scans, builds and queued saves; management calls (REST/MCP/web tasks) use longer waits.
 *
 * Upload protocol: begin_write sets `hold` (requests get no response) and, if a build or save is
 * running, `stale` so its result is dropped; end_write clears `hold` and queues a re-index. */
#include <dirent.h>
#include <errno.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "sim_internal.h"

/* PATH_LEN: full path of a dataset file or sidecar. RD_CAP: lookup window (see sim_index.c).
 * LONG_WAIT: lock wait of management calls. */
#define PATH_LEN   192
#define RD_CAP     (SNMP_SIM_RECORD_MAX + 4096)
#define LONG_WAIT  5000u

typedef struct {
    bool     used, present, seen;
    char     name[SNMP_SIM_NAME_MAX + 1];
    char     path[PATH_LEN];
    snmp_sim_format_t fmt;
    bool     both_formats, flagged;
    /* sidecar */
    bool     enabled, writable, live_uptime;
    char     desc[SNMP_SIM_DESC_MAX];
    bool     side_known;
    int64_t  side_mtime, side_size;
    /* state (lock) */
    ssp_mutex_t *lock;
    sim_index_t *idx;
    snmp_sim_state_t state;
    bool     conflict, req, busy;   /* req: (re)index queued; busy: build or save running */
    bool     hold;      /* file being written by an uploader */
    bool     stale;     /* written while a build/save ran: its result is dropped (audit M7) */
    sim_msgs_t msgs;
    uint32_t last_check, last_use, build_ms;
    bool     known;     /* known_size/known_mtime valid: the file as last indexed */
    int64_t  known_mtime, known_size;
    sim_overlay_t ov;
    /* save in the worker (snmp_sim_save_async), lock */
    bool     save_req, saving;
    uint32_t save_seq, save_done;  /* requests made / finished */
    snmp_sim_err_t save_err;       /* result of the last finished one */
} ds_t;

typedef struct {
    snmp_sim_config_t cfg;
    char     dir[PATH_LEN - 48];
    char     community[64];
    ssp_mutex_t *g;     /* registry, budget accounting */
    ssp_mutex_t *op;    /* lookup scratch (io buffer, hits) */
    ssp_mutex_t *scan;  /* one directory scan at a time */
    ssp_event_t *ev;
    sim_cache_t *cache;
    sim_io_t io;
    sim_hit_t hit;      /* result scratch */
    uint8_t  cur[SIM_KEY_MAX];  /* GETNEXT cursor in core() (op lock) */
    uint8_t  qkey[SIM_KEY_MAX]; /* query key (op lock) */
    ds_t     ds[SNMP_SIM_MAX_DATASETS];
    size_t   used_bytes;
    bool     storage;
    volatile bool stop, worker_running;
    uint32_t last_poll;
    volatile bool rescan_req; /* poll()/storage back with the worker running: rescan there */
} sim_g_t;

/* NULL until snmp_sim_init(); every public call checks it. */
static sim_g_t *G;

/* sysUpTime.0 (RFC 3418), served live when the dataset has live_uptime. */
static const uint32_t SYSUPTIME[] = {1, 3, 6, 1, 2, 1, 1, 3, 0};

/* ---------------- helpers ---------------- */

static bool stat_file(const char *path, int64_t *size, int64_t *mtime)
{
    struct stat st;
    if (stat(path, &st) != 0) return false;
    *size = (int64_t)st.st_size;
    *mtime = (int64_t)st.st_mtime;
    return true;
}

static bool path_join(char *buf, size_t n, const char *dir, const char *name, const char *ext)
{
    int w = snprintf(buf, n, "%s/%s%s", dir, name, ext);
    return w > 0 && (size_t)w < n;
}

/* Length consistent with the type (lwIP raw layout, see snmp_sim.h); OIDs need at least two
 * sub-identifiers. */
static bool valid_value(const snmp_sim_value_t *v)
{
    switch (v->type) {
    case SNMP_SIM_T_INTEGER: case SNMP_SIM_T_IPADDR: case SNMP_SIM_T_COUNTER32:
    case SNMP_SIM_T_GAUGE32: case SNMP_SIM_T_TIMETICKS:
        return v->len == 4;
    case SNMP_SIM_T_COUNTER64: return v->len == 8;
    case SNMP_SIM_T_NULL: return v->len == 0;
    case SNMP_SIM_T_OID: return v->len >= 8 && v->len % 4 == 0 && v->len <= SNMP_SIM_OID_MAX * 4;
    case SNMP_SIM_T_OCTETS: case SNMP_SIM_T_OPAQUE: return v->len <= SNMP_SIM_VALUE_MAX;
    default: return false;
    }
}

static bool valid_oid(const uint32_t *oid, size_t len)
{
    return oid && len >= 1 && len <= SNMP_SIM_OID_MAX;
}

static bool is_sysuptime(const uint32_t *oid, size_t len)
{
    return len == 9 && memcmp(oid, SYSUPTIME, sizeof SYSUPTIME) == 0;
}

/* Present dataset by name, or NULL. The slot stays valid after G->g is released. */
static ds_t *find_ds(const char *name)
{
    if (!G || !name) return NULL;
    ds_t *r = NULL;
    ssp_mutex_lock(G->g, UINT32_MAX);
    for (int i = 0; i < SNMP_SIM_MAX_DATASETS; i++) {
        ds_t *d = &G->ds[i];
        if (d->used && d->present && strcmp(d->name, name) == 0) { r = d; break; }
    }
    ssp_mutex_unlock(G->g);
    return r;
}

/* Drops one reference; true when it was the last. Call with d->lock held, then idx_destroy()
 * after unlocking. */
static bool idx_unref(sim_index_t *ix) { return ix && --ix->refs == 0; }

/* Forgets the index in the block cache (blocks, open file), then frees it. No lock held. */
static void idx_destroy(sim_index_t *ix)
{
    if (!ix) return;
    sim_cache_drop(G->cache, ix);
    sim_index_free(ix);
}

/* ---------------- sidecar ---------------- */

/* Minimal reader for the sidecar <name>.json, which snmp_sim_configure() writes itself: finds
 * "key": and returns the value text after the colon (no nesting, first match wins). */
static const char *json_key(const char *s, const char *key)
{
    char pat[40];
    snprintf(pat, sizeof pat, "\"%s\"", key);
    const char *p = strstr(s, pat);
    if (!p) return NULL;
    p += strlen(pat);
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    if (*p != ':') return NULL;
    p++;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    return p;
}

static void json_bool(const char *s, const char *key, bool *out)
{
    const char *p = json_key(s, key);
    if (!p) return;
    if (strncmp(p, "true", 4) == 0) *out = true;
    else if (strncmp(p, "false", 5) == 0) *out = false;
}

/* Copies a JSON string value; unicode escapes (backslash-u) become '?'. Leaves out untouched if
 * missing. */
static void json_str(const char *s, const char *key, char *out, size_t n)
{
    const char *p = json_key(s, key);
    if (!p || *p != '"') return;
    size_t k = 0;
    for (p++; *p && *p != '"' && k + 1 < n; p++) {
        char c = *p;
        if (c == '\\' && p[1]) {
            p++;
            switch (*p) {
            case 'n': c = '\n'; break;
            case 't': c = '\t'; break;
            case 'r': c = '\r'; break;
            case 'u': c = '?'; for (int i = 0; i < 4 && p[1]; i++) p++; break;
            default: c = *p; break;
            }
        }
        out[k++] = c;
    }
    out[k] = 0;
}

static void sidecar_path(const ds_t *d, char *buf, size_t n)
{
    if (!path_join(buf, n, G->dir, d->name, ".json")) buf[0] = 0;
}

/* Reads <name>.json when it changed. Call with d->lock held. */
static void sidecar_load(ds_t *d)
{
    char p[PATH_LEN];
    sidecar_path(d, p, sizeof p);
    int64_t sz, mt;
    if (!stat_file(p, &sz, &mt)) {
        if (d->side_known) { /* sidecar deleted: back to defaults */
            d->enabled = true;
            d->writable = false;
            d->live_uptime = true;
            d->desc[0] = 0;
        }
        d->side_known = false;
        return;
    }
    if (d->side_known && sz == d->side_size && mt == d->side_mtime) return;
    d->side_known = true;
    d->side_size = sz;
    d->side_mtime = mt;
    d->enabled = true;
    d->writable = false;
    d->live_uptime = true;
    d->desc[0] = 0;
    FILE *f = fopen(p, "rb");
    if (!f) return;
    char buf[1024];
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[n] = 0;
    json_bool(buf, "enabled", &d->enabled);
    json_bool(buf, "writable", &d->writable);
    json_bool(buf, "live_uptime", &d->live_uptime);
    json_str(buf, "description", d->desc, sizeof d->desc);
}

/* Writes path through path.tmp + fsync + ssp_replace(), so a crash leaves the old or the new
 * file. 0 = ok. */
static int write_file_atomic(const char *path, const char *data, size_t n)
{
    char tmp[PATH_LEN + 8];
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    FILE *f = fopen(tmp, "wb");
    if (!f) return -1;
    bool ok = fwrite(data, 1, n, f) == n && ssp_fsync(f) == 0;
    ok = (fclose(f) == 0) && ok;
    if (!ok || ssp_replace(tmp, path) != 0) {
        remove(tmp);
        return -1;
    }
    return 0;
}

/* ---------------- building ---------------- */

static size_t index_bytes(const ds_t *d) { return d->idx ? d->idx->bytes : 0; }

/* Frees the index of the least recently used idle dataset. Returns false if none. */
static bool evict_one(ds_t *self)
{
    uint32_t now = ssp_now_ms();
    ds_t *best = NULL;
    ssp_mutex_lock(G->g, UINT32_MAX);
    for (int i = 0; i < SNMP_SIM_MAX_DATASETS; i++) {
        ds_t *d = &G->ds[i];
        if (!d->used || d == self || !d->idx || d->busy) continue;
        if (now - d->last_use < G->cfg.evict_idle_ms) continue;
        if (!best || (int32_t)(d->last_use - best->last_use) < 0) best = d;
    }
    sim_index_t *freed = NULL;
    if (best && ssp_mutex_lock(best->lock, 50)) {
        if (best->idx && !best->busy && best->idx->refs == 1) {
            freed = best->idx;
            best->idx = NULL;
            freed->refs = 0;
            if (best->state == SNMP_SIM_ST_READY) best->state = SNMP_SIM_ST_IDLE;
            G->used_bytes -= freed->bytes;
        }
        ssp_mutex_unlock(best->lock);
    }
    ssp_mutex_unlock(G->g);
    if (freed) idx_destroy(freed);
    return freed != NULL;
}

/* Index budget left for d: the global budget minus the other datasets' indexes. */
static size_t budget_for(ds_t *d)
{
    ssp_mutex_lock(G->g, UINT32_MAX);
    size_t others = G->used_bytes - index_bytes(d);
    size_t avail = G->cfg.index_budget > others ? G->cfg.index_budget - others : 0;
    ssp_mutex_unlock(G->g);
    return avail;
}

/* sim_build_opts_t.reclaim: evicts idle datasets until `need` fits or none is left. */
static size_t reclaim_cb(void *ctx, size_t need)
{
    ds_t *d = ctx;
    size_t avail = budget_for(d);
    while (avail < need && evict_one(d)) avail = budget_for(d);
    return avail;
}

/* Installs a new index (or a failure). clear_seq > 0 also clears saved overlay entries.
 * Takes over *msgs, clears busy and charges the budget; the old index is released. */
static void install(ds_t *d, sim_index_t *ix, sim_msgs_t *msgs, uint32_t clear_seq, bool clear_conflict)
{
    ssp_mutex_lock(d->lock, UINT32_MAX);
    sim_index_t *old = d->idx;
    d->idx = ix;
    sim_msgs_free(&d->msgs);
    d->msgs = *msgs;
    memset(msgs, 0, sizeof(*msgs));
    if (ix) {
        d->known = true;
        d->known_size = ix->file_size;
        d->known_mtime = ix->mtime;
        d->build_ms = ix->build_ms;
        d->state = (ix->oids == 0 && d->msgs.errors) ? SNMP_SIM_ST_ERROR : SNMP_SIM_ST_READY;
    } else {
        d->state = SNMP_SIM_ST_ERROR;
        d->known = stat_file(d->path, &d->known_size, &d->known_mtime);
    }
    if (clear_seq) sim_ov_clear(&d->ov, clear_seq);
    if (clear_conflict) d->conflict = false;
    d->busy = false;
    d->last_check = ssp_now_ms();
    bool free_old = idx_unref(old);
    ssp_mutex_unlock(d->lock);
    ssp_mutex_lock(G->g, UINT32_MAX);
    G->used_bytes += ix ? ix->bytes : 0;
    G->used_bytes -= old ? old->bytes : 0;
    ssp_mutex_unlock(G->g);
    if (free_old) idx_destroy(old);
}

/* An uploader started writing the file (begin_write) since the build began. */
static bool build_cancelled(void *ctx)
{
    ds_t *d = ctx;
    ssp_mutex_lock(d->lock, UINT32_MAX);
    bool c = d->hold || d->stale;
    ssp_mutex_unlock(d->lock);
    return c;
}

/* Builds the index for d (d->busy must be set). Retries if the file changes while scanning.
 * *cancelled: an uploader took the file meanwhile; the caller drops the result (see drop_build). */
static sim_index_t *build(ds_t *d, sim_msgs_t *msgs, bool *cancelled)
{
    char path[PATH_LEN];
    *cancelled = false;
    ssp_mutex_lock(d->lock, UINT32_MAX);
    memcpy(path, d->path, sizeof path);
    snmp_sim_format_t fmt = d->fmt;
    ssp_mutex_unlock(d->lock);
    for (int attempt = 0; attempt < 3; attempt++) {
        sim_build_opts_t o = {
            .path = path, .fmt = fmt, .budget = budget_for(d), .sparse_step = G->cfg.sparse_step,
            .reclaim = reclaim_cb, .reclaim_ctx = d, .cancel = build_cancelled, .cancel_ctx = d,
        };
        sim_msgs_free(msgs);
        sim_index_t *ix = sim_index_build(&o, msgs);
        if (build_cancelled(d)) {   /* also when it finished: it may have read a half-written file */
            sim_index_free(ix);
            *cancelled = true;
            return NULL;
        }
        if (!ix) return NULL;
        int64_t sz, mt;
        if (stat_file(path, &sz, &mt) && sz == ix->file_size && mt == ix->mtime) return ix;
        sim_index_free(ix); /* changed while scanning (upload in progress?): again */
        ssp_sleep_ms(200);
    }
    sim_msgs_add(msgs, true, 0, "file keeps changing while being indexed");
    return NULL;
}

/* A build that an upload overtook: nothing is installed, the dataset stays queued and is
 * indexed again once the upload ends (end_write) or right away if it already has. */
static void drop_build(ds_t *d)
{
    ssp_mutex_lock(d->lock, UINT32_MAX);
    d->busy = false;
    d->stale = false;
    d->req = true;
    ssp_mutex_unlock(d->lock);
    if (G->cfg.background) ssp_event_signal(G->ev);
}

/* Runs a queued (re)index of d in the calling task (the worker, or the caller without one). */
static void run_pending(ds_t *d)
{
    ssp_mutex_lock(d->lock, UINT32_MAX);
    if (!d->req || d->busy || !d->present || d->hold) {
        ssp_mutex_unlock(d->lock);
        return;
    }
    d->req = false;
    d->busy = true;
    d->stale = false;
    if (!d->idx) d->state = SNMP_SIM_ST_INDEXING;
    ssp_mutex_unlock(d->lock);
    sim_msgs_t msgs = {0};
    bool cancelled;
    sim_index_t *ix = build(d, &msgs, &cancelled);
    if (cancelled) {
        drop_build(d);
    } else {
        install(d, ix, &msgs, 0, false);
    }
    sim_msgs_free(&msgs);
}

/* Worker: every queued build, one after the other. */
static void run_all_pending(void)
{
    for (int i = 0; i < SNMP_SIM_MAX_DATASETS && !G->stop; i++)
        if (G->ds[i].used) run_pending(&G->ds[i]);
}

/* Queues a (re)index and wakes the worker. */
static void request_reindex(ds_t *d) /* d->lock held */
{
    d->req = true;
    if (G->cfg.background) ssp_event_signal(G->ev);
}

/* File changed on disk? d->lock held. stat() at most every check_interval_ms unless forced; a
 * change queues a re-index (and marks a conflict when unsaved edits exist). */
static void check_change(ds_t *d, bool force)
{
    uint32_t now = ssp_now_ms();
    if (!force && now - d->last_check < G->cfg.check_interval_ms) return;
    d->last_check = now;
    if (!d->known || d->busy || d->req) return;
    int64_t sz, mt;
    if (!stat_file(d->path, &sz, &mt)) return; /* removal is handled by the directory scan */
    if (sz == d->known_size && mt == d->known_mtime) return;
    if (d->ov.n) d->conflict = true;
    request_reindex(d);
}

/* ---------------- directory scan ---------------- */

/* Case-insensitive suffix test (suf in lower case); *base = length of the part before it. */
static bool ends_with_ci(const char *s, const char *suf, size_t *base)
{
    size_t n = strlen(s), m = strlen(suf);
    if (n <= m) return false;
    for (size_t i = 0; i < m; i++) {
        char a = s[n - m + i], b = suf[i];
        if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
        if (a != b) return false;
    }
    *base = n - m;
    return true;
}

/* Slot of `name`, or a newly taken free slot with defaults. G->g held. NULL when full. */
static ds_t *slot_for(const char *name)
{
    ds_t *free_slot = NULL;
    for (int i = 0; i < SNMP_SIM_MAX_DATASETS; i++) {
        ds_t *d = &G->ds[i];
        if (d->used && strcmp(d->name, name) == 0) return d;
        if (!d->used && !free_slot) free_slot = d;
    }
    if (!free_slot) return NULL;
    if (!free_slot->lock) free_slot->lock = ssp_mutex_create();
    if (!free_slot->lock) return NULL;
    free_slot->used = true;
    size_t nl = strlen(name);
    if (nl > SNMP_SIM_NAME_MAX) nl = SNMP_SIM_NAME_MAX;
    memcpy(free_slot->name, name, nl);
    free_slot->name[nl] = 0;
    free_slot->enabled = true;
    free_slot->live_uptime = true;
    free_slot->state = SNMP_SIM_ST_IDLE;
    return free_slot;
}

/* Drops the index and edits of a dataset whose file disappeared. d->lock held; returns the
 * index to destroy after unlocking. */
static sim_index_t *drop_dataset(ds_t *d, size_t *freed_bytes)
{
    sim_index_t *old = d->idx;
    d->idx = NULL;
    d->state = SNMP_SIM_ST_IDLE;
    d->known = false;
    d->conflict = false;
    d->req = false;
    sim_ov_free(&d->ov);
    sim_msgs_free(&d->msgs);
    *freed_bytes += old ? old->bytes : 0;
    return idx_unref(old) ? old : NULL;
}

/* Returns bytes of dropped indexes to the budget. */
static void uncharge(size_t bytes)
{
    if (!bytes) return;
    ssp_mutex_lock(G->g, UINT32_MAX);
    G->used_bytes -= bytes;
    ssp_mutex_unlock(G->g);
}

static void rescan_locked(void);

/* Directory scan: discovers <name>.snmprec / <name>.walk files, recovers interrupted saves,
 * loads sidecars, checks known files for changes and drops datasets whose file is gone. */
static void rescan(void)
{
    ssp_mutex_lock(G->scan, UINT32_MAX);
    rescan_locked();
    ssp_mutex_unlock(G->scan);
}

static void rescan_locked(void)
{
    DIR *dir = opendir(G->dir);
    if (!dir) return;
    for (int i = 0; i < SNMP_SIM_MAX_DATASETS; i++) G->ds[i].seen = false;
    /* first pass: names and formats */
    typedef struct {
        char name[SNMP_SIM_NAME_MAX + 1];
        char file[SNMP_SIM_NAME_MAX + 10]; /* real file name (extension case as on disk) */
        snmp_sim_format_t fmt;
        bool both;
    } found_t;
    found_t *found = ssp_calloc(SNMP_SIM_MAX_DATASETS, sizeof(found_t));
    if (!found) { closedir(dir); return; }
    bool any_busy = false;
    for (int i = 0; i < SNMP_SIM_MAX_DATASETS; i++) any_busy |= G->ds[i].used && G->ds[i].busy;
    int nf = 0;
    struct dirent *de;
    while ((de = readdir(dir)) != NULL) {
        char fname[SNMP_SIM_NAME_MAX + 16];
        size_t fl = strlen(de->d_name);
        if (fl >= sizeof fname) continue;
        memcpy(fname, de->d_name, fl + 1);
        size_t base, b2;
        snmp_sim_format_t fmt;
        if (ends_with_ci(fname, ".snmprec.tmp", &b2) || ends_with_ci(fname, ".walk.tmp", &b2)) {
            /* A save interrupted between unlink and rename (FATFS) leaves only <file>.tmp. */
            char tmp[PATH_LEN], dst[PATH_LEN];
            if (any_busy || !path_join(tmp, sizeof tmp, G->dir, fname, "")) continue;
            memcpy(dst, tmp, sizeof dst);
            dst[strlen(dst) - 4] = 0;
            int64_t s1, m1;
            /* only when the dataset file itself is missing; skipped while any build/save runs */
            if (stat_file(dst, &s1, &m1) || rename(tmp, dst) != 0) continue;
            fname[fl - 4] = 0; /* recovered: treat it as the dataset file */
        }
        if (ends_with_ci(fname, ".snmprec", &base)) fmt = SNMP_SIM_FMT_SNMPREC;
        else if (ends_with_ci(fname, ".walk", &base)) fmt = SNMP_SIM_FMT_WALK;
        else continue;
        if (base == 0 || base > SNMP_SIM_NAME_MAX) continue;
        char name[SNMP_SIM_NAME_MAX + 1];
        memcpy(name, fname, base);
        name[base] = 0;
        if (!snmp_sim_valid_name(name)) continue;
        int k;
        for (k = 0; k < nf; k++) if (strcmp(found[k].name, name) == 0) break;
        if (k == nf) {
            if (nf == SNMP_SIM_MAX_DATASETS) continue;
            nf++;
            memcpy(found[k].name, name, base + 1);
        } else {
            found[k].both = true;
            if (fmt != SNMP_SIM_FMT_SNMPREC) continue; /* snmprec wins */
        }
        found[k].fmt = fmt;
        memcpy(found[k].file, fname, strlen(fname) + 1);
    }
    closedir(dir);

    /* second pass: register or update each dataset found */
    for (int k = 0; k < nf; k++) {
        ssp_mutex_lock(G->g, UINT32_MAX);
        ds_t *d = slot_for(found[k].name);
        ssp_mutex_unlock(G->g);
        if (!d) continue;
        char path[PATH_LEN];
        if (!path_join(path, sizeof path, G->dir, found[k].file, "")) continue;
        sim_index_t *dead = NULL;
        size_t fb = 0;
        ssp_mutex_lock(d->lock, UINT32_MAX);
        if (d->present && (d->fmt != found[k].fmt || strcmp(d->path, path) != 0) && !d->busy) {
            dead = drop_dataset(d, &fb); /* format switched: start over */
        }
        d->seen = true;
        d->fmt = found[k].fmt;
        memcpy(d->path, path, sizeof path);
        d->both_formats = found[k].both;
        d->flagged = strcmp(d->name, G->community) == 0;
        d->present = true;
        sidecar_load(d);
        if (d->idx) check_change(d, true);
        ssp_mutex_unlock(d->lock);
        uncharge(fb);
        if (dead) idx_destroy(dead);
    }
    ssp_free(found);
    /* third pass: datasets whose file is no longer in the directory */
    for (int i = 0; i < SNMP_SIM_MAX_DATASETS; i++) {
        ds_t *d = &G->ds[i];
        if (!d->used || d->seen || !d->present) continue;
        ssp_mutex_lock(d->lock, UINT32_MAX);
        sim_index_t *dead = NULL;
        size_t fb = 0;
        if (!d->busy && !d->hold) { /* held: an upload replaces the file */
            d->present = false;
            dead = drop_dataset(d, &fb);
        }
        ssp_mutex_unlock(d->lock);
        uncharge(fb);
        if (dead) idx_destroy(dead);
    }
}

/* ---------------- worker ---------------- */

static snmp_sim_err_t save_impl(ds_t *d, const char *name, bool in_worker);

/* Saves queued by snmp_sim_save_async(), one at a time, in this task. */
static void run_saves(void)
{
    for (int i = 0; i < SNMP_SIM_MAX_DATASETS && !G->stop; i++) {
        ds_t *d = &G->ds[i];
        if (!d->used) continue;
        ssp_mutex_lock(d->lock, UINT32_MAX);
        bool go = d->save_req && !d->saving;
        if (go) d->saving = true;
        char name[sizeof d->name];
        memcpy(name, d->name, sizeof name);
        ssp_mutex_unlock(d->lock);
        if (!go) continue;
        snmp_sim_err_t e = save_impl(d, name, true);
        ssp_mutex_lock(d->lock, UINT32_MAX);
        d->save_err = e;
        d->save_done = d->save_seq;
        d->save_req = false;
        d->saving = false;
        ssp_mutex_unlock(d->lock);
    }
}

/* Background task: wakes on G->ev or every 500 ms; rescans when asked or every
 * watch_interval_ms, then runs queued builds and saves. Exits when G->stop is set. */
static void worker(void *arg)
{
    (void)arg;
    while (!G->stop) {
        ssp_event_wait(G->ev, 500);
        if (G->stop) break;
        uint32_t now = ssp_now_ms();
        if (G->storage && (G->rescan_req ||
                           (G->cfg.watch_interval_ms && now - G->last_poll >= G->cfg.watch_interval_ms))) {
            G->rescan_req = false;
            G->last_poll = now;
            rescan();
        }
        if (G->storage) run_all_pending();
        run_saves();   /* also without a card: the save fails with its own error, never stays queued */
    }
    G->worker_running = false;
    ssp_task_exit();
}

/* ---------------- lifecycle ---------------- */

/* Defaults documented in snmp_sim_config_t (snmp_sim.h). */
void snmp_sim_default_config(snmp_sim_config_t *c)
{
    memset(c, 0, sizeof(*c));
    c->dir = "/sdcard/snmp";
    c->real_community = "public";
    c->index_budget = 3u * 1024 * 1024;
    c->cache_size = 256u * 1024;
    c->cache_block = 4096;
    c->sparse_step = 32;
    c->first_index_wait_ms = 2000;
    c->lock_timeout_ms = 250;
    c->check_interval_ms = 1000;
    c->watch_interval_ms = 5000;
    c->evict_idle_ms = 60000;
    c->overlay_max = 10000;
    c->overlay_budget = 512u * 1024;
    c->max_open_files = 4;
    c->background = true;
    c->worker_stack = 6144;
    c->worker_prio = 3;
}

/* Copies the config (strings into G), allocates locks, cache and lookup buffers, scans the
 * directory once in the caller, then starts the worker if configured. */
snmp_sim_err_t snmp_sim_init(const snmp_sim_config_t *cfg)
{
    if (G) return SNMP_SIM_ERR_INVALID;
    G = ssp_calloc(1, sizeof(*G));
    if (!G) return SNMP_SIM_ERR_NO_MEM;
    snmp_sim_default_config(&G->cfg);
    if (cfg) G->cfg = *cfg;
    if (!G->cfg.sparse_step) G->cfg.sparse_step = 32;
    if (!G->cfg.cache_block) G->cfg.cache_block = 4096;
    if (!G->cfg.cache_size) G->cfg.cache_size = 256u * 1024;
    if (cfg && !cfg->overlay_budget) G->cfg.overlay_budget = 512u * 1024;
    snprintf(G->dir, sizeof G->dir, "%s", G->cfg.dir ? G->cfg.dir : "/sdcard/snmp");
    snprintf(G->community, sizeof G->community, "%s", G->cfg.real_community ? G->cfg.real_community : "public");
    G->cfg.dir = G->dir;
    G->cfg.real_community = G->community;
    G->g = ssp_mutex_create();
    G->op = ssp_mutex_create();
    G->scan = ssp_mutex_create();
    G->ev = ssp_event_create();
    G->cache = sim_cache_create(G->cfg.cache_size, G->cfg.cache_block, G->cfg.max_open_files);
    G->io.cache = G->cache;
    G->io.cap = RD_CAP;
    G->io.buf = ssp_malloc(RD_CAP);
    G->io.kbuf = ssp_malloc(SIM_KEY_MAX);
    G->storage = true;
    if (!G->g || !G->op || !G->scan || !G->ev || !G->cache || !G->io.buf || !G->io.kbuf) {
        snmp_sim_deinit();
        return SNMP_SIM_ERR_NO_MEM;
    }
    rescan();
    G->last_poll = ssp_now_ms();
    if (G->cfg.background) {
        G->worker_running = true;
        if (!ssp_task_start(worker, NULL, "snmp_sim", G->cfg.worker_stack, G->cfg.worker_prio)) {
            G->worker_running = false;
            snmp_sim_deinit();
            return SNMP_SIM_ERR_NO_MEM;
        }
    }
    return SNMP_SIM_OK;
}

/* Stops the worker (waits up to 10 s for it) and frees everything. Callers must have stopped
 * using the API. */
void snmp_sim_deinit(void)
{
    if (!G) return;
    G->stop = true;
    if (G->ev) ssp_event_signal(G->ev);
    for (int i = 0; i < 1000 && G->worker_running; i++) ssp_sleep_ms(10);
    for (int i = 0; i < SNMP_SIM_MAX_DATASETS; i++) {
        ds_t *d = &G->ds[i];
        if (d->idx) idx_destroy(d->idx);
        sim_ov_free(&d->ov);
        sim_msgs_free(&d->msgs);
        if (d->lock) ssp_mutex_destroy(d->lock);
    }
    if (G->cache) sim_cache_destroy(G->cache);
    ssp_free(G->io.buf);
    ssp_free(G->io.kbuf);
    if (G->g) ssp_mutex_destroy(G->g);
    if (G->op) ssp_mutex_destroy(G->op);
    if (G->scan) ssp_mutex_destroy(G->scan);
    if (G->ev) ssp_event_destroy(G->ev);
    ssp_free(G);
    G = NULL;
}

/* A dataset named like the board's own community is flagged and never served. */
void snmp_sim_set_real_community(const char *community)
{
    if (!G || !community) return;
    ssp_mutex_lock(G->g, UINT32_MAX);
    snprintf(G->community, sizeof G->community, "%s", community);
    for (int i = 0; i < SNMP_SIM_MAX_DATASETS; i++)
        if (G->ds[i].used) G->ds[i].flagged = strcmp(G->ds[i].name, G->community) == 0;
    ssp_mutex_unlock(G->g);
}

/* Card removed: every dataset not busy is dropped (index, overlay, messages). Card back: rescan. */
void snmp_sim_set_storage_available(bool available)
{
    if (!G) return;
    G->storage = available;
    if (available) {
        /* With the worker, the directory scan (about 3 KB of stack) runs there, not in the
         * caller (an SD event or a writer's task). */
        if (G->cfg.background) {
            G->rescan_req = true;
            ssp_event_signal(G->ev);
        } else {
            rescan();
        }
        return;
    }
    for (int i = 0; i < SNMP_SIM_MAX_DATASETS; i++) {
        ds_t *d = &G->ds[i];
        if (!d->used) continue;
        ssp_mutex_lock(d->lock, UINT32_MAX);
        sim_index_t *dead = NULL;
        size_t fb = 0;
        if (!d->busy) {
            d->present = false;
            dead = drop_dataset(d, &fb);
        }
        ssp_mutex_unlock(d->lock);
        uncharge(fb);
        if (dead) idx_destroy(dead);
    }
}

/* See snmp_sim.h (upload protocol). */
void snmp_sim_file_begin_write(const char *path)
{
    if (!G || !path) return;
    ssp_mutex_lock(G->g, UINT32_MAX);
    ds_t *d = NULL;
    for (int i = 0; i < SNMP_SIM_MAX_DATASETS && !d; i++)
        if (G->ds[i].used && strcmp(G->ds[i].path, path) == 0) d = &G->ds[i];
    ssp_mutex_unlock(G->g);
    if (d) {
        /* Never waits (audit M7: this runs in the writer's task, which can be httpd or an FTP
         * session). A running build notices `hold`/`stale` within a few hundred records, stops
         * and leaves the dataset queued; whatever it read is dropped. A running save checks
         * them before it renames its file over the dataset. */
        ssp_mutex_lock(d->lock, UINT32_MAX);
        d->hold = true;
        if (d->busy) d->stale = true;
        ssp_mutex_unlock(d->lock);
    }
    sim_cache_close_path(G->cache, path);
}

/* Releases the hold and queues a re-index of a dataset that was indexed or in error; an
 * unsaved overlay becomes a conflict. Then a directory poll (new or renamed files). */
void snmp_sim_file_end_write(const char *path)
{
    if (!G || !path) return;
    for (int i = 0; i < SNMP_SIM_MAX_DATASETS; i++) {
        ds_t *d = &G->ds[i];
        if (!d->used) continue;
        ssp_mutex_lock(d->lock, UINT32_MAX);
        if (d->hold && strcmp(d->path, path) == 0) {
            d->hold = false;
            if (d->idx || d->state == SNMP_SIM_ST_ERROR) {
                if (d->ov.n) d->conflict = true;
                d->req = true;
            }
        }
        ssp_mutex_unlock(d->lock);
    }
    snmp_sim_poll();
}

/* Synchronous without the worker; otherwise only a request to the worker. */
void snmp_sim_poll(void)
{
    if (!G || !G->storage) return;
    if (!G->cfg.background) {
        rescan();
        run_all_pending();
        return;
    }
    G->rescan_req = true;   /* the worker rescans: callers (upload hooks) have small stacks */
    ssp_event_signal(G->ev);
}

/* Audit M13: all overlays together stay under cfg.overlay_budget bytes (PSRAM), so SETs and live
 * edits on many datasets cannot exhaust PSRAM and push other allocations into internal RAM. */
static bool ov_budget_ok(size_t klen, const snmp_sim_value_t *val)
{
    return !G->cfg.overlay_budget || sim_ov_bytes() + sim_ov_cost(klen, val) <= G->cfg.overlay_budget;
}

/* ---------------- lookups ---------------- */

/* Reads the flags without d->lock: a hint for dispatch; prepare() and the lookups check again. */
bool snmp_sim_exists(const char *name)
{
    ds_t *d = find_ds(name);
    return d && G->storage && !d->flagged && d->enabled;
}

/* On SNMP_SIM_OK returns with G->op and d->lock held and *ix = the current index.
 * Without an index it queues a build and polls (10 ms steps) for up to first_index_wait_ms
 * (30 s for management calls); without the worker it builds in the caller. A dataset in error
 * with nothing queued answers NOT_READY at once. Lock timeouts give SNMP_SIM_ERR_BUSY. */
static snmp_sim_err_t lookup_begin(const char *name, bool management, ds_t **pd, sim_index_t **pix,
                                   uint32_t lock_ms)
{
    if (!G) return SNMP_SIM_ERR_NO_DATASET;
    ds_t *d = find_ds(name);
    if (!d || !G->storage || d->flagged) return SNMP_SIM_ERR_NO_DATASET;
    if (!management && !d->enabled) return SNMP_SIM_ERR_DISABLED;
    uint32_t t0 = ssp_now_ms();
    for (;;) {
        if (!ssp_mutex_lock(G->op, lock_ms)) return SNMP_SIM_ERR_BUSY;
        if (!ssp_mutex_lock(d->lock, lock_ms)) {
            ssp_mutex_unlock(G->op);
            return SNMP_SIM_ERR_BUSY;
        }
        if (!d->present) {
            ssp_mutex_unlock(d->lock);
            ssp_mutex_unlock(G->op);
            return SNMP_SIM_ERR_NO_DATASET;
        }
        if (d->hold) {
            ssp_mutex_unlock(d->lock);
            ssp_mutex_unlock(G->op);
            return SNMP_SIM_ERR_NOT_READY;
        }
        d->last_use = ssp_now_ms();
        check_change(d, false);
        if (d->idx) {
            *pd = d;
            *pix = d->idx;
            return SNMP_SIM_OK;
        }
        bool failed = d->state == SNMP_SIM_ST_ERROR && !d->req && !d->busy;
        if (!failed && !d->busy && !d->req) {
            d->state = SNMP_SIM_ST_INDEXING;
            request_reindex(d);
        }
        ssp_mutex_unlock(d->lock);
        ssp_mutex_unlock(G->op);
        if (failed) return SNMP_SIM_ERR_NOT_READY;
        if (!G->cfg.background) {
            run_pending(d);
            continue;
        }
        uint32_t wait = management ? 30000 : G->cfg.first_index_wait_ms;
        if (ssp_now_ms() - t0 >= wait) return SNMP_SIM_ERR_NOT_READY;
        ssp_sleep_ms(10);
    }
}

/* Releases the locks taken by a successful lookup_begin(). */
static void lookup_end(ds_t *d)
{
    ssp_mutex_unlock(d->lock);
    ssp_mutex_unlock(G->op);
}

snmp_sim_err_t snmp_sim_prepare(const char *name)
{
    ds_t *d;
    sim_index_t *ix;
    snmp_sim_err_t err = lookup_begin(name, false, &d, &ix, G ? G->cfg.lock_timeout_ms : 0);
    if (!err) lookup_end(d);
    return err;
}

/* Replaces a recorded sysUpTime.0 by the board's live uptime (cfg.uptime_cs). */
static void apply_live(const ds_t *d, sim_hit_t *h)
{
    if (d->live_uptime && G->cfg.uptime_cs && is_sysuptime(h->oid, h->oid_len)) {
        h->val.type = SNMP_SIM_T_TIMETICKS;
        h->val.len = 4;
        h->val.v.u32 = G->cfg.uptime_cs();
    }
}

/* The file no longer matches the index: queue a re-index and answer NOT_READY (no response,
 * the manager retries). d->lock held. */
static snmp_sim_err_t stale(ds_t *d)
{
    if (!d->busy && !d->req) request_reindex(d);
    return SNMP_SIM_ERR_NOT_READY;
}

/* Fills a hit from an overlay entry (no raw record: rec_len 0). */
static void hit_from_overlay(sim_hit_t *h, const sim_ov_ent_t *e)
{
    memcpy(h->key, e->key, e->klen);
    h->klen = e->klen;
    h->oid_len = sim_key_decode(e->key, e->klen, h->oid, SNMP_SIM_OID_MAX);
    sim_value_copy(&h->val, e->val);
    h->rec_len = 0;
}

/* GET (exact) or GETNEXT on index + overlay; result in *h. *raw true if from the file (raw bytes
 * in G->io.buf). d->lock and G->op held. */
static snmp_sim_err_t core(ds_t *d, sim_index_t *ix, const uint8_t *key, size_t klen, bool exact,
                           sim_hit_t *h, bool *raw)
{
    *raw = false;
    if (exact) {
        const sim_ov_ent_t *e = sim_ov_find(&d->ov, key, klen);
        if (e) {
            if (e->del) return SNMP_SIM_ERR_NO_SUCH_OBJECT;
            hit_from_overlay(h, e);
            return SNMP_SIM_OK;
        }
        sim_lk_t lk = sim_index_lookup(ix, &G->io, key, klen, true, h);
        if (lk == SIM_LK_STALE) return stale(d);
        if (lk == SIM_LK_NONE) return SNMP_SIM_ERR_NO_SUCH_OBJECT;
        *raw = true;
        return SNMP_SIM_OK;
    }
    /* GETNEXT: merge the next index record and the next overlay entry; the overlay wins ties,
     * deleted entries (tombstones) are stepped over. Each step passes at least one overlay
     * entry, so ov.n + 2 iterations are enough. */
    memcpy(G->cur, key, klen);
    size_t cl = klen;
    for (uint32_t guard = 0; guard <= d->ov.n + 1; guard++) {
        sim_lk_t lk = sim_index_lookup(ix, &G->io, G->cur, cl, false, h);
        if (lk == SIM_LK_STALE) return stale(d);
        const sim_ov_ent_t *e = sim_ov_next(&d->ov, G->cur, cl);
        if (lk == SIM_LK_NONE && !e) return SNMP_SIM_ERR_END_OF_MIB;
        if (e && (lk == SIM_LK_NONE || sim_key_cmp(e->key, e->klen, h->key, h->klen) <= 0)) {
            if (e->del) {
                memcpy(G->cur, e->key, e->klen);
                cl = e->klen;
                continue;
            }
            hit_from_overlay(h, e);
            return SNMP_SIM_OK;
        }
        *raw = true;
        return SNMP_SIM_OK;
    }
    return SNMP_SIM_ERR_END_OF_MIB;
}

/* Agent GET: lock wait limited to lock_timeout_ms (BUSY = drop the packet). */
snmp_sim_err_t snmp_sim_get(const char *name, const uint32_t *oid, size_t oid_len, snmp_sim_value_t *val)
{
    if (!valid_oid(oid, oid_len) || !val) return SNMP_SIM_ERR_INVALID;
    ds_t *d;
    sim_index_t *ix;
    snmp_sim_err_t err = lookup_begin(name, false, &d, &ix, G ? G->cfg.lock_timeout_ms : 0);
    if (err) return err;
    size_t kl = sim_key_encode(oid, oid_len, G->qkey);
    bool raw;
    sim_hit_t *h = &G->hit;
    err = core(d, ix, G->qkey, kl, true, h, &raw);
    if (!err) {
        apply_live(d, h);
        sim_value_copy(val, &h->val);
    }
    lookup_end(d);
    return err;
}

/* Agent GETNEXT; oid_len 0 = from the start. */
snmp_sim_err_t snmp_sim_getnext(const char *name, const uint32_t *oid, size_t oid_len,
                                uint32_t *next, size_t *next_len, snmp_sim_value_t *val)
{
    if ((oid_len && !valid_oid(oid, oid_len)) || !next || !next_len || !val) return SNMP_SIM_ERR_INVALID;
    ds_t *d;
    sim_index_t *ix;
    snmp_sim_err_t err = lookup_begin(name, false, &d, &ix, G ? G->cfg.lock_timeout_ms : 0);
    if (err) return err;
    size_t kl = oid_len ? sim_key_encode(oid, oid_len, G->qkey) : 0;
    bool raw;
    sim_hit_t *h = &G->hit;
    err = core(d, ix, G->qkey, kl, false, h, &raw);
    if (!err) {
        apply_live(d, h);
        memcpy(next, h->oid, h->oid_len * sizeof(uint32_t));
        *next_len = h->oid_len;
        sim_value_copy(val, &h->val);
    }
    lookup_end(d);
    return err;
}

/* Shared walk loop: pins the index so a replaced file does not disturb it. Locks are taken per
 * step and released before cb runs, so cb may be slow (it may send data); the raw record is
 * copied out of the shared lookup buffer first. Used by GETBULK (agent timeouts) and by the
 * management walk (LONG_WAIT). */
static snmp_sim_err_t walk_impl(const char *name, bool management, const uint32_t *start,
                                size_t start_len, uint32_t max, snmp_sim_walk_cb cb, void *ctx,
                                uint32_t *count)
{
    if (count) *count = 0;
    if ((start_len && !valid_oid(start, start_len)) || !cb) return SNMP_SIM_ERR_INVALID;
    uint32_t lock_ms = management ? LONG_WAIT : (G ? G->cfg.lock_timeout_ms : 0);
    ds_t *d;
    sim_index_t *ix;
    snmp_sim_err_t err = lookup_begin(name, management, &d, &ix, lock_ms);
    if (err) return err;
    ix->refs++;
    lookup_end(d);

    sim_hit_t *h = ssp_malloc(sizeof(*h));
    char *rawbuf = ssp_malloc(SNMP_SIM_RECORD_MAX + 1);
    uint8_t *key = ssp_malloc(SIM_KEY_MAX);
    uint32_t n = 0;
    if (!h || !rawbuf || !key) err = SNMP_SIM_ERR_NO_MEM;
    size_t kl = (!err && start_len) ? sim_key_encode(start, start_len, key) : 0;
    while (!err && n < max) {
        if (!ssp_mutex_lock(G->op, lock_ms)) { err = SNMP_SIM_ERR_BUSY; break; }
        if (!ssp_mutex_lock(d->lock, lock_ms)) { ssp_mutex_unlock(G->op); err = SNMP_SIM_ERR_BUSY; break; }
        bool raw;
        err = core(d, ix, key, kl, false, &G->hit, &raw);
        size_t rl = 0;
        if (!err) {
            memcpy(h, &G->hit, sizeof(*h));
            if (raw) {
                rl = G->hit.rec_len;
                memcpy(rawbuf, G->io.buf, rl);
                rawbuf[rl] = 0;
            }
            apply_live(d, h);
        }
        ssp_mutex_unlock(d->lock);
        ssp_mutex_unlock(G->op);
        if (err == SNMP_SIM_ERR_END_OF_MIB) { err = SNMP_SIM_OK; break; }
        if (err) break;
        n++;
        memcpy(key, h->key, h->klen);
        kl = h->klen;
        if (!cb(ctx, h->oid, h->oid_len, &h->val, raw ? rawbuf : NULL, rl)) break;
    }
    ssp_mutex_lock(d->lock, UINT32_MAX);
    bool f = idx_unref(ix);
    ssp_mutex_unlock(d->lock);
    if (f) idx_destroy(ix);
    ssp_free(h);
    ssp_free(rawbuf);
    ssp_free(key);
    if (count) *count = n;
    return err;
}

snmp_sim_err_t snmp_sim_getbulk(const char *name, const uint32_t *oid, size_t oid_len,
                                uint32_t max_rep, snmp_sim_walk_cb cb, void *ctx, uint32_t *count)
{
    return walk_impl(name, false, oid, oid_len, max_rep, cb, ctx, count);
}

snmp_sim_err_t snmp_sim_walk(const char *name, const uint32_t *start, size_t start_len,
                             uint32_t max, snmp_sim_walk_cb cb, void *ctx, uint32_t *count)
{
    return walk_impl(name, true, start, start_len, max, cb, ctx, count);
}

/* ---------------- SET and edits ---------------- */

/* SNMP SET (RFC 3416 4.2.5): the dataset must be writable, the OID must exist (else
 * noCreation) and keep its type (else wrongType). apply = false is the test phase only. The
 * value goes to the overlay, within overlay_max and the global overlay budget. */
static snmp_sim_err_t set_check(const char *name, const uint32_t *oid, size_t oid_len,
                                const snmp_sim_value_t *val, bool apply)
{
    if (!valid_oid(oid, oid_len) || !val || !valid_value(val)) return SNMP_SIM_ERR_INVALID;
    ds_t *d;
    sim_index_t *ix;
    snmp_sim_err_t err = lookup_begin(name, false, &d, &ix, G ? G->cfg.lock_timeout_ms : 0);
    if (err) return err;
    if (!d->writable) {
        lookup_end(d);
        return SNMP_SIM_ERR_NOT_WRITABLE;
    }
    uint8_t *k2 = G->qkey;
    size_t kl = sim_key_encode(oid, oid_len, k2);
    bool raw;
    err = core(d, ix, k2, kl, true, &G->hit, &raw);
    if (err == SNMP_SIM_ERR_NO_SUCH_OBJECT) err = SNMP_SIM_ERR_NO_CREATION;
    else if (!err && G->hit.val.type != val->type) err = SNMP_SIM_ERR_WRONG_TYPE;
    if (!err && apply) {
        const sim_ov_ent_t *e = sim_ov_find(&d->ov, k2, kl);
        if (!e && d->ov.n >= G->cfg.overlay_max) err = SNMP_SIM_ERR_NO_MEM;
        else if (!ov_budget_ok(kl, val)) err = SNMP_SIM_ERR_NO_MEM;
        else if (!sim_ov_set(&d->ov, k2, kl, val)) err = SNMP_SIM_ERR_NO_MEM;
    }
    lookup_end(d);
    return err;
}

snmp_sim_err_t snmp_sim_set_test(const char *name, const uint32_t *oid, size_t oid_len,
                                 const snmp_sim_value_t *val)
{
    return set_check(name, oid, oid_len, val, false);
}

snmp_sim_err_t snmp_sim_set(const char *name, const uint32_t *oid, size_t oid_len,
                            const snmp_sim_value_t *val)
{
    return set_check(name, oid, oid_len, val, true);
}

/* Management edit: may create OIDs and change types, and does not need an index. */
snmp_sim_err_t snmp_sim_edit_set(const char *name, const uint32_t *oid, size_t oid_len,
                                 const snmp_sim_value_t *val)
{
    if (!valid_oid(oid, oid_len) || !val || !valid_value(val)) return SNMP_SIM_ERR_INVALID;
    ds_t *d = find_ds(name);
    if (!d || d->flagged) return SNMP_SIM_ERR_NO_DATASET;
    uint8_t *k2 = ssp_malloc(SIM_KEY_MAX);
    if (!k2) return SNMP_SIM_ERR_NO_MEM;
    size_t kl = sim_key_encode(oid, oid_len, k2);
    snmp_sim_err_t err = SNMP_SIM_OK;
    if (ssp_mutex_lock(d->lock, LONG_WAIT)) {
        const sim_ov_ent_t *e = sim_ov_find(&d->ov, k2, kl);
        if (!e && d->ov.n >= G->cfg.overlay_max) err = SNMP_SIM_ERR_NO_MEM;
        else if (!ov_budget_ok(kl, val)) err = SNMP_SIM_ERR_NO_MEM;
        else if (!sim_ov_set(&d->ov, k2, kl, val)) err = SNMP_SIM_ERR_NO_MEM;
        ssp_mutex_unlock(d->lock);
    } else {
        err = SNMP_SIM_ERR_BUSY;
    }
    ssp_free(k2);
    return err;
}

/* Management delete: a tombstone in the overlay; the OID must currently exist. */
snmp_sim_err_t snmp_sim_edit_delete(const char *name, const uint32_t *oid, size_t oid_len)
{
    if (!valid_oid(oid, oid_len)) return SNMP_SIM_ERR_INVALID;
    ds_t *d;
    sim_index_t *ix;
    snmp_sim_err_t err = lookup_begin(name, true, &d, &ix, LONG_WAIT);
    if (err) return err;
    uint8_t *k2 = G->qkey;
    size_t kl = sim_key_encode(oid, oid_len, k2);
    bool raw;
    err = core(d, ix, k2, kl, true, &G->hit, &raw);
    if (!err) {
        const sim_ov_ent_t *e = sim_ov_find(&d->ov, k2, kl);
        if (!e && d->ov.n >= G->cfg.overlay_max) err = SNMP_SIM_ERR_NO_MEM;
        else if (!ov_budget_ok(kl, NULL)) err = SNMP_SIM_ERR_NO_MEM;
        else if (!sim_ov_del(&d->ov, k2, kl)) err = SNMP_SIM_ERR_NO_MEM;
    }
    lookup_end(d);
    return err;
}

/* Drops all unsaved edits (BUSY while a build or save runs). */
snmp_sim_err_t snmp_sim_discard(const char *name)
{
    ds_t *d = find_ds(name);
    if (!d) return SNMP_SIM_ERR_NO_DATASET;
    if (!ssp_mutex_lock(d->lock, LONG_WAIT)) return SNMP_SIM_ERR_BUSY;
    snmp_sim_err_t err = SNMP_SIM_OK;
    if (d->busy) err = SNMP_SIM_ERR_BUSY;
    else {
        sim_ov_free(&d->ov);
        d->conflict = false;
    }
    ssp_mutex_unlock(d->lock);
    return err;
}

/* ---------------- save ---------------- */

/* Save: the index is iterated in OID order and merged with a snapshot of the overlay into
 * <file>.tmp, which then replaces the file; the file is re-indexed and the saved entries leave
 * the overlay (edits made meanwhile stay). */
#define SAVE_FBUF 4096

typedef struct {
    FILE *f;
    snmp_sim_format_t fmt;
    const sim_overlay_t *ov;
    uint32_t i;
    char *line;
    uint32_t oid[SNMP_SIM_OID_MAX];
    bool err;
} save_ctx_t;

/* Writes an overlay entry as a record in the file's format (deletes write nothing). */
static void save_ov(save_ctx_t *s, const sim_ov_ent_t *e)
{
    if (e->del || s->err) return;
    size_t ol = sim_key_decode(e->key, e->klen, s->oid, SNMP_SIM_OID_MAX);
    size_t n = s->fmt == SNMP_SIM_FMT_WALK
        ? snmp_sim_format_walk(s->oid, ol, e->val, s->line, SNMP_SIM_RECORD_MAX)
        : snmp_sim_format_snmprec(s->oid, ol, e->val, s->line, SNMP_SIM_RECORD_MAX);
    if (!n || fwrite(s->line, 1, n, s->f) != n || fputc('\n', s->f) == EOF) s->err = true;
}

/* Per file record: first the overlay entries sorting before it, then either the overlay's
 * replacement or the original record bytes unchanged. false stops on a write error. */
static bool save_cb(void *ctx, const sim_hit_t *hit, const char *raw)
{
    save_ctx_t *s = ctx;
    const sim_ov_ent_t *e = s->ov->e;
    while (s->i < s->ov->n && sim_key_cmp(e[s->i].key, e[s->i].klen, hit->key, hit->klen) < 0)
        save_ov(s, &e[s->i++]);
    if (s->i < s->ov->n && sim_key_cmp(e[s->i].key, e[s->i].klen, hit->key, hit->klen) == 0) {
        save_ov(s, &e[s->i++]);
    } else if (!s->err) {
        if (fwrite(raw, 1, hit->rec_len, s->f) != hit->rec_len || fputc('\n', s->f) == EOF) s->err = true;
    }
    return !s->err;
}

snmp_sim_err_t snmp_sim_save(const char *name)
{
    ds_t *d = find_ds(name);
    if (!d || d->flagged) return SNMP_SIM_ERR_NO_DATASET;
    return save_impl(d, name, false);
}

/* Queues the save for the worker and polls (10 ms) for its result up to wait_ms. */
snmp_sim_err_t snmp_sim_save_async(const char *name, uint32_t wait_ms, bool *pending)
{
    *pending = false;
    ds_t *d = find_ds(name);
    if (!d || d->flagged) return SNMP_SIM_ERR_NO_DATASET;
    if (!G->cfg.background) return save_impl(d, name, false);
    if (!ssp_mutex_lock(d->lock, LONG_WAIT)) return SNMP_SIM_ERR_BUSY;
    if (d->save_req) {   /* queued or running: one save per dataset at a time */
        ssp_mutex_unlock(d->lock);
        return SNMP_SIM_ERR_BUSY;
    }
    uint32_t seq = ++d->save_seq;
    d->save_req = true;
    ssp_mutex_unlock(d->lock);
    ssp_event_signal(G->ev);
    uint32_t t0 = ssp_now_ms();
    for (;;) {
        ssp_mutex_lock(d->lock, UINT32_MAX);
        bool done = d->save_done == seq;
        snmp_sim_err_t e = d->save_err;
        ssp_mutex_unlock(d->lock);
        if (done) return e;
        if (ssp_now_ms() - t0 >= wait_ms) {
            *pending = true;
            return SNMP_SIM_OK;
        }
        ssp_sleep_ms(10);
    }
}

/* The save itself (caller's task, or the worker for save_async). The overlay is snapshotted
 * under the locks; the file is written with no lock held (d->busy set, index pinned). */
static snmp_sim_err_t save_impl(ds_t *d, const char *name, bool in_worker)
{
    sim_index_t *ix;
    ds_t *dd;
    snmp_sim_err_t err = lookup_begin(name, true, &dd, &ix, LONG_WAIT);
    if (err) return err;
    if (d->busy) {
        lookup_end(d);
        return SNMP_SIM_ERR_BUSY;
    }
    /* The overlay must be merged into the file as it is now: re-index first if it changed. */
    int64_t csz, cmt;
    bool changed = d->req || !stat_file(d->path, &csz, &cmt) || csz != d->known_size || cmt != d->known_mtime;
    if (changed && d->ov.n) {
        if (!d->req) d->conflict = true;
        lookup_end(d);
        if (in_worker) {
            /* the worker would wait for itself in snmp_sim_reindex(wait): index here */
            snmp_sim_reindex(name, false);
            run_pending(d);
        } else if (snmp_sim_reindex(name, true) != SNMP_SIM_OK) {
            return SNMP_SIM_ERR_BUSY;
        }
        err = lookup_begin(name, true, &dd, &ix, LONG_WAIT);
        if (err) return err;
        if (d->busy || d->req) {
            lookup_end(d);
            return SNMP_SIM_ERR_BUSY;
        }
    }
    if (!d->ov.n) {
        d->conflict = false;
        lookup_end(d);
        return SNMP_SIM_OK;
    }
    sim_overlay_t snap;
    if (!sim_ov_copy(&d->ov, &snap)) {
        lookup_end(d);
        return SNMP_SIM_ERR_NO_MEM;
    }
    uint32_t snap_seq = d->ov.seq;
    d->busy = true;
    ix->refs++;
    char path[PATH_LEN], tmp[PATH_LEN + 8];
    memcpy(path, d->path, sizeof path);
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    save_ctx_t s = {.fmt = d->fmt, .ov = &snap};
    lookup_end(d);

    s.line = ssp_malloc(SNMP_SIM_RECORD_MAX);
    char *fbuf = ssp_malloc(SAVE_FBUF);   /* stdio buffer in PSRAM, not newlib's internal one */
    s.f = s.line && fbuf ? fopen(tmp, "wb") : NULL;
    if (!s.f) err = s.line && fbuf ? SNMP_SIM_ERR_IO : SNMP_SIM_ERR_NO_MEM;
    else setvbuf(s.f, fbuf, _IOFBF, SAVE_FBUF);
    if (!err) {
        if (!sim_index_foreach(ix, G->cache, save_cb, &s)) err = SNMP_SIM_ERR_IO;
        while (!err && !s.err && s.i < snap.n) save_ov(&s, &snap.e[s.i++]);
        if (s.err) err = SNMP_SIM_ERR_IO;
        if (ssp_fsync(s.f) != 0) err = SNMP_SIM_ERR_IO;
        if (fclose(s.f) != 0) err = SNMP_SIM_ERR_IO;
        if (!err) {
            /* Under d->lock, so an uploader's begin_write cannot slip in between the check and
             * the rename (it waits for the rename only). An upload that already started wins:
             * the edits stay in the overlay and the save answers busy. */
            ssp_mutex_lock(d->lock, UINT32_MAX);
            if (d->hold || d->stale) {
                err = SNMP_SIM_ERR_BUSY;
            } else {
                /* FATFS: never unlink/rename a file that is still open */
                sim_cache_close_path(G->cache, path);
                if (ssp_replace(tmp, path) != 0) err = SNMP_SIM_ERR_IO;
            }
            ssp_mutex_unlock(d->lock);
        }
        if (err) remove(tmp);
    }
    ssp_free(fbuf);   /* after fclose */
    ssp_free(s.line);
    sim_ov_free(&snap);

    sim_msgs_t msgs = {0};
    sim_index_t *nix = NULL;
    bool cancelled = false;
    if (!err) nix = build(d, &msgs, &cancelled);
    ssp_mutex_lock(d->lock, UINT32_MAX);
    bool f = idx_unref(ix);
    if (err) {
        d->busy = false;
        if (d->stale) { /* an upload began during the save: index it once it ends */
            d->stale = false;
            d->req = true;
        }
    }
    if (cancelled) {
        /* saved, then an upload took the file before the re-index: the saved edits are in the
         * replaced file, so they leave the overlay; the upload's file is indexed next */
        sim_ov_clear(&d->ov, snap_seq);
        d->conflict = false;
    }
    ssp_mutex_unlock(d->lock);
    if (f) idx_destroy(ix);
    if (cancelled) {
        drop_build(d);
    } else if (!err) {
        install(d, nix, &msgs, snap_seq, true); /* also clears busy */
    }
    sim_msgs_free(&msgs);
    return err;
}

/* ---------------- management ---------------- */

/* Queues a re-index; wait = poll until it finished (at most 120 s, then BUSY). */
snmp_sim_err_t snmp_sim_reindex(const char *name, bool wait)
{
    ds_t *d = find_ds(name);
    if (!d) return SNMP_SIM_ERR_NO_DATASET;
    ssp_mutex_lock(d->lock, UINT32_MAX);
    if (!d->idx && d->state != SNMP_SIM_ST_INDEXING) d->state = SNMP_SIM_ST_INDEXING;
    if (d->known && d->ov.n) {
        int64_t sz, mt;
        if (stat_file(d->path, &sz, &mt) && (sz != d->known_size || mt != d->known_mtime)) d->conflict = true;
    }
    request_reindex(d);
    ssp_mutex_unlock(d->lock);
    if (!G->cfg.background) {
        run_pending(d);
        return SNMP_SIM_OK;
    }
    if (!wait) return SNMP_SIM_OK;
    uint32_t t0 = ssp_now_ms();
    for (;;) {
        ssp_mutex_lock(d->lock, UINT32_MAX);
        bool done = !d->req && !d->busy;
        ssp_mutex_unlock(d->lock);
        if (done) return SNMP_SIM_OK;
        if (ssp_now_ms() - t0 > 120000) return SNMP_SIM_ERR_BUSY;
        ssp_sleep_ms(5);
    }
}

/* Snapshot of a dataset for list/info. d->lock held. */
static void fill_info(ds_t *d, snmp_sim_info_t *in)
{
    memset(in, 0, sizeof(*in));
    snprintf(in->name, sizeof in->name, "%s", d->name);
    snprintf(in->description, sizeof in->description, "%s", d->desc);
    in->format = d->fmt;
    in->state = d->state;
    if (d->conflict && d->state != SNMP_SIM_ST_ERROR) in->state = SNMP_SIM_ST_CONFLICT;
    in->index_mode = d->idx ? d->idx->mode : SNMP_SIM_IDX_NONE;
    in->enabled = d->enabled;
    in->writable = d->writable;
    in->live_uptime = d->live_uptime;
    in->conflict = d->conflict;
    in->reindexing = d->req || d->busy;
    in->saving = d->save_req;
    in->last_save = d->save_done ? (int)d->save_err : -1;
    in->flagged = d->flagged;
    in->both_formats = d->both_formats;
    if (d->idx) {
        in->oid_count = d->idx->oids;
        in->duplicates = d->idx->dups;
        in->skipped = d->idx->skipped;
        in->index_bytes = (uint32_t)d->idx->bytes;
        in->file_size = d->idx->file_size;
        in->file_mtime = d->idx->mtime;
    } else {
        int64_t sz, mt;
        if (stat_file(d->path, &sz, &mt)) {
            in->file_size = (uint64_t)sz;
            in->file_mtime = mt;
        }
    }
    in->warnings = d->msgs.warnings;
    in->errors = d->msgs.errors;
    in->overlay_count = d->ov.n;
    in->index_ms = d->build_ms;
    in->last_use_ms = d->last_use;
}

size_t snmp_sim_list(snmp_sim_info_t *out, size_t max)
{
    if (!G) return 0;
    size_t n = 0;
    for (int i = 0; i < SNMP_SIM_MAX_DATASETS && n < max; i++) {
        ds_t *d = &G->ds[i];
        if (!d->used || !d->present) continue;
        ssp_mutex_lock(d->lock, UINT32_MAX);
        if (d->present) fill_info(d, &out[n++]);
        ssp_mutex_unlock(d->lock);
    }
    return n;
}

snmp_sim_err_t snmp_sim_info(const char *name, snmp_sim_info_t *info)
{
    ds_t *d = find_ds(name);
    if (!d || !info) return SNMP_SIM_ERR_NO_DATASET;
    ssp_mutex_lock(d->lock, UINT32_MAX);
    fill_info(d, info);
    ssp_mutex_unlock(d->lock);
    return SNMP_SIM_OK;
}

size_t snmp_sim_messages(const char *name, snmp_sim_msg_t *out, size_t max)
{
    ds_t *d = find_ds(name);
    if (!d || !out) return 0;
    ssp_mutex_lock(d->lock, UINT32_MAX);
    size_t n = d->msgs.n < max ? d->msgs.n : max;
    if (n) memcpy(out, d->msgs.m, n * sizeof(*out));
    ssp_mutex_unlock(d->lock);
    return n;
}

/* JSON string escape for the sidecar description (control chars as unicode escapes); truncates to fit. */
static void json_escape(char *dst, size_t n, const char *s)
{
    size_t k = 0;
    for (; *s && k + 7 < n; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\') { dst[k++] = '\\'; dst[k++] = (char)c; }
        else if (c < 0x20) k += (size_t)snprintf(dst + k, n - k, "\\u%04x", c);
        else dst[k++] = (char)c;
    }
    dst[k] = 0;
}

/* Updates the flags in memory and rewrites <name>.json atomically; the new sidecar's size/mtime
 * are recorded so the next scan does not reload it. */
snmp_sim_err_t snmp_sim_configure(const char *name, int enabled, int writable, int live_uptime,
                                  const char *description)
{
    ds_t *d = find_ds(name);
    if (!d) return SNMP_SIM_ERR_NO_DATASET;
    if (!ssp_mutex_lock(d->lock, LONG_WAIT)) return SNMP_SIM_ERR_BUSY;
    if (enabled >= 0) d->enabled = enabled != 0;
    if (writable >= 0) d->writable = writable != 0;
    if (live_uptime >= 0) d->live_uptime = live_uptime != 0;
    if (description) snprintf(d->desc, sizeof d->desc, "%s", description);
    /* about 1.9 KB of text: PSRAM, not the caller's stack (httpd, mcp; audit L7) */
    enum { ESC = SNMP_SIM_DESC_MAX * 6 + 1, JSON = SNMP_SIM_DESC_MAX * 6 + 128 };
    struct { char esc[ESC], json[JSON], p[PATH_LEN]; } *t = ssp_malloc(sizeof(*t));
    if (!t) {
        ssp_mutex_unlock(d->lock);
        return SNMP_SIM_ERR_NO_MEM;
    }
    char *esc = t->esc, *json = t->json, *p = t->p;
    json_escape(esc, ESC, d->desc);
    int n = snprintf(json, JSON,
                     "{\n  \"enabled\": %s,\n  \"writable\": %s,\n  \"live_uptime\": %s,\n  \"description\": \"%s\"\n}\n",
                     d->enabled ? "true" : "false", d->writable ? "true" : "false",
                     d->live_uptime ? "true" : "false", esc);
    sidecar_path(d, p, PATH_LEN);
    snmp_sim_err_t err = SNMP_SIM_OK;
    if (n < 0 || n >= JSON || write_file_atomic(p, json, (size_t)n) != 0) err = SNMP_SIM_ERR_IO;
    int64_t sz, mt;
    if (!err && stat_file(p, &sz, &mt)) {
        d->side_known = true;
        d->side_size = sz;
        d->side_mtime = mt;
    }
    ssp_mutex_unlock(d->lock);
    ssp_free(t);
    return err;
}

const char *snmp_sim_err_str(snmp_sim_err_t err)
{
    switch (err) {
    case SNMP_SIM_OK: return "ok";
    case SNMP_SIM_ERR_NO_DATASET: return "no such dataset";
    case SNMP_SIM_ERR_DISABLED: return "dataset disabled";
    case SNMP_SIM_ERR_NOT_READY: return "dataset not ready (indexing or error)";
    case SNMP_SIM_ERR_BUSY: return "busy";
    case SNMP_SIM_ERR_NO_SUCH_OBJECT: return "no such object";
    case SNMP_SIM_ERR_END_OF_MIB: return "end of MIB";
    case SNMP_SIM_ERR_NOT_WRITABLE: return "dataset not writable";
    case SNMP_SIM_ERR_WRONG_TYPE: return "wrong type";
    case SNMP_SIM_ERR_NO_CREATION: return "no creation";
    case SNMP_SIM_ERR_BAD_VALUE: return "bad value";
    case SNMP_SIM_ERR_NO_MEM: return "out of memory";
    case SNMP_SIM_ERR_IO: return "I/O error";
    case SNMP_SIM_ERR_INVALID: return "invalid argument";
    }
    return "?";
}

const char *snmp_sim_state_str(snmp_sim_state_t st)
{
    switch (st) {
    case SNMP_SIM_ST_IDLE: return "idle";
    case SNMP_SIM_ST_INDEXING: return "indexing";
    case SNMP_SIM_ST_READY: return "ready";
    case SNMP_SIM_ST_ERROR: return "error";
    case SNMP_SIM_ST_CONFLICT: return "conflict";
    }
    return "?";
}

/* Dataset index: sorted OID keys with file offsets (full), or every Nth record of a sorted file
 * (sparse). Values stay in the file and are parsed on demand.
 *
 * Memory: entries and keys live in fixed-size PSRAM chunks (sim_store_t, see sim_internal.h);
 * each entry is SIM_ENT_SIZE bytes: key offset, record offset, record length (24 bits) and key
 * length (8 bits, so keys longer than 255 bytes are rejected).
 *
 * Threading: a build runs in one task (the background worker, or the caller for a save or a
 * synchronous build) on private data, so it needs no lock; the finished index is read-only.
 * Lookups and iteration only read the index; block reads go through the (locked) block cache,
 * and the caller serializes use of the sim_io_t scratch buffers.
 *
 * Full mode: every record has an entry; an unsorted file is sorted in the index, and duplicate
 * OIDs keep the later record. Sparse mode (chosen when the full index would exceed its budget):
 * only every Nth record of a file sorted by OID; a lookup scans the file from the nearest
 * checkpoint. */
#include <inttypes.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "sim_internal.h"

/* Reader window: the longest record plus room for the following lines. */
#define RD_CAP (SNMP_SIM_RECORD_MAX + 4096)

/* ---------------- messages ---------------- */

/* Counts every message, but keeps the text of only the first SNMP_SIM_MSG_MAX (array allocated
 * on first use). */
void sim_msgs_add(sim_msgs_t *ms, bool error, uint32_t line, const char *fmt, ...)
{
    if (error) ms->errors++;
    else ms->warnings++;
    if (ms->n >= SNMP_SIM_MSG_MAX) return;
    if (!ms->m) {
        ms->m = ssp_calloc(SNMP_SIM_MSG_MAX, sizeof(snmp_sim_msg_t));
        if (!ms->m) return;
    }
    snmp_sim_msg_t *m = &ms->m[ms->n++];
    m->line = line;
    m->error = error;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(m->text, sizeof m->text, fmt, ap);
    va_end(ap);
}

void sim_msgs_free(sim_msgs_t *ms)
{
    ssp_free(ms->m);
    memset(ms, 0, sizeof(*ms));
}

/* ---------------- chunked storage ---------------- */

/* Address of entry i (entry chunk i >> SIM_EC_SHIFT). */
static inline uint8_t *st_ent(const sim_store_t *st, uint32_t i)
{
    return st->ec[i >> SIM_EC_SHIFT] + (size_t)(i & (SIM_EC_N - 1)) * SIM_ENT_SIZE;
}

/* Address of the key at arena offset koff (chunk << SIM_AC_SHIFT | offset). */
static inline const uint8_t *st_key(const sim_store_t *st, uint32_t koff)
{
    return st->ac[koff >> SIM_AC_SHIFT] + (koff & (SIM_AC_SIZE - 1));
}

/* Grows a chunk pointer array (doubling) to hold at least `need` pointers. */
static bool grow_ptrs(uint8_t ***arr, uint32_t *cap, uint32_t need)
{
    if (need <= *cap) return true;
    uint32_t nc = *cap ? *cap * 2 : 8;
    uint8_t **na = ssp_realloc(*arr, nc * sizeof(*na));
    if (!na) return false;
    *arr = na;
    *cap = nc;
    return true;
}

/* Appends an entry: starts a new entry chunk every SIM_EC_N entries and a new arena chunk when
 * the key does not fit in the current one (keys never span chunks). false = out of memory. */
static bool st_push(sim_store_t *st, const uint8_t *key, size_t kl, uint32_t roff, uint32_t rlen)
{
    if ((st->n & (SIM_EC_N - 1)) == 0) {
        if (!grow_ptrs(&st->ec, &st->ecap, st->nec + 1)) return false;
        uint8_t *c = ssp_malloc((size_t)SIM_EC_N * SIM_ENT_SIZE);
        if (!c) return false;
        st->ec[st->nec++] = c;
    }
    if (!st->nac || st->aused + kl > SIM_AC_SIZE) {
        if (!grow_ptrs(&st->ac, &st->acap, st->nac + 1)) return false;
        uint8_t *c = ssp_malloc(SIM_AC_SIZE);
        if (!c) return false;
        st->ac[st->nac++] = c;
        st->aused = 0;
    }
    uint32_t koff = (st->nac - 1) << SIM_AC_SHIFT | st->aused;
    memcpy(st->ac[st->nac - 1] + st->aused, key, kl);
    st->aused += (uint32_t)kl;
    st->keys += kl;
    uint32_t w[3] = {koff, roff, rlen | (uint32_t)kl << 24};
    memcpy(st_ent(st, st->n), w, SIM_ENT_SIZE);
    st->n++;
    return true;
}

static void st_free(sim_store_t *st)
{
    for (uint32_t i = 0; i < st->nec; i++) ssp_free(st->ec[i]);
    for (uint32_t i = 0; i < st->nac; i++) ssp_free(st->ac[i]);
    ssp_free(st->ec);
    ssp_free(st->ac);
    memset(st, 0, sizeof(*st));
}

/* Frees unused entry chunks and shrinks the last chunk of each kind. */
static void st_trim(sim_store_t *st)
{
    uint32_t need = (st->n + SIM_EC_N - 1) >> SIM_EC_SHIFT;
    while (st->nec > need) ssp_free(st->ec[--st->nec]);
    if (st->nec && (st->n & (SIM_EC_N - 1))) {
        uint8_t *c = ssp_realloc(st->ec[st->nec - 1], (size_t)(st->n & (SIM_EC_N - 1)) * SIM_ENT_SIZE);
        if (c) st->ec[st->nec - 1] = c;
    }
    if (st->nac && st->aused && st->aused < SIM_AC_SIZE) {
        uint8_t *c = ssp_realloc(st->ac[st->nac - 1], st->aused);
        if (c) st->ac[st->nac - 1] = c;
    }
}

/* PSRAM used after st_trim(). */
static size_t st_bytes(const sim_store_t *st)
{
    size_t b = (size_t)(st->ecap + st->acap) * sizeof(uint8_t *);
    b += (size_t)st->n * SIM_ENT_SIZE;
    if (st->nac) b += (size_t)(st->nac - 1) * SIM_AC_SIZE + st->aused;
    return b;
}

/* Estimate during the build (entries + keys), compared against the budget. */
static size_t st_estimate(const sim_store_t *st) { return (size_t)st->n * SIM_ENT_SIZE + st->keys; }

/* Unpacks entry i into key offset/length and record offset/length. */
static inline void ent_read(const sim_store_t *st, uint32_t i, uint32_t *koff, uint32_t *klen,
                            uint32_t *roff, uint32_t *rlen)
{
    uint32_t w[3];
    memcpy(w, st_ent(st, i), SIM_ENT_SIZE);
    *koff = w[0];
    *roff = w[1];
    *rlen = w[2] & 0xFFFFFFu;
    *klen = w[2] >> 24;
}

static inline void ent_get(const sim_index_t *ix, uint32_t i, uint32_t *koff, uint32_t *klen,
                           uint32_t *roff, uint32_t *rlen)
{
    ent_read(&ix->st, i, koff, klen, roff, rlen);
}

/* Compares entry i's key with `key` (memcmp order = OID order). */
static int ent_cmp_key(const sim_index_t *ix, uint32_t i, const uint8_t *key, size_t klen)
{
    uint32_t ko, kl, ro, rl;
    ent_get(ix, i, &ko, &kl, &ro, &rl);
    return sim_key_cmp(st_key(&ix->st, ko), kl, key, klen);
}

/* First entry with key > (upper) or >= (lower) the given key. */
static uint32_t ix_bound(const sim_index_t *ix, const uint8_t *key, size_t klen, bool upper)
{
    uint32_t lo = 0, hi = ix->count;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        int c = ent_cmp_key(ix, mid, key, klen);
        if (c < 0 || (upper && c == 0)) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

/* ---------------- build ---------------- */

/* Reader source for the build: sequential reads of the open file, seeking only when needed. */
typedef struct {
    FILE    *f;
    uint32_t fpos;
} file_src_t;

static size_t file_fill(void *ctx, uint32_t off, uint8_t *dst, size_t n)
{
    file_src_t *s = ctx;
    if (s->fpos != off) {
        if (fseek(s->f, (long)off, SEEK_SET) != 0) return 0;
        s->fpos = off;
    }
    size_t got = fread(dst, 1, n, s->f);
    s->fpos += (uint32_t)got;
    return got;
}

/* Key, then file offset (so that among duplicates the later record sorts last). */
static int st_cmp(const sim_store_t *st, uint32_t i, uint32_t j)
{
    uint32_t ki, kli, ri, rli, kj, klj, rj, rlj;
    ent_read(st, i, &ki, &kli, &ri, &rli);
    ent_read(st, j, &kj, &klj, &rj, &rlj);
    int c = sim_key_cmp(st_key(st, ki), kli, st_key(st, kj), klj);
    if (c) return c;
    return ri < rj ? -1 : (ri > rj ? 1 : 0);
}

static void st_swap(sim_store_t *st, uint32_t i, uint32_t j)
{
    uint8_t t[SIM_ENT_SIZE];
    memcpy(t, st_ent(st, i), SIM_ENT_SIZE);
    memcpy(st_ent(st, i), st_ent(st, j), SIM_ENT_SIZE);
    memcpy(st_ent(st, j), t, SIM_ENT_SIZE);
}

/* Heapsort sift-down of `root` within the first n entries. */
static void sift(sim_store_t *st, uint32_t root, uint32_t n)
{
    for (;;) {
        uint32_t child = 2 * root + 1;
        if (child >= n) return;
        if (child + 1 < n && st_cmp(st, child, child + 1) < 0) child++;
        if (st_cmp(st, root, child) >= 0) return;
        st_swap(st, root, child);
        root = child;
    }
}

/* In-place heapsort: no extra memory while the index is being built. */
static void st_sort(sim_store_t *st)
{
    uint32_t n = st->n;
    if (n < 2) return;
    for (uint32_t i = n / 2; i-- > 0;) sift(st, i, n);
    for (uint32_t end = n - 1; end > 0; end--) {
        st_swap(st, 0, end);
        sift(st, 0, end);
    }
}

/* Keeps every step-th entry (in file order) in a new, compact store. */
static bool st_sparsify(sim_store_t *st, uint32_t step)
{
    sim_store_t ns = {0};
    for (uint32_t i = 0; i < st->n; i += step) {
        uint32_t ko, kl, ro, rl;
        ent_read(st, i, &ko, &kl, &ro, &rl);
        if (!st_push(&ns, st_key(st, ko), kl, ro, rl)) {
            st_free(&ns);
            return false;
        }
    }
    st_free(st);
    *st = ns;
    return true;
}

/* Last index id handed out; see the atomic increment in sim_index_build(). */
static uint32_t g_index_id;

/* Per-build scratch, heap-allocated (PSRAM) rather than on the caller's task stack. */
typedef struct {
    uint32_t oid[SNMP_SIM_OID_MAX];
    snmp_sim_value_t val;
    uint8_t key[SIM_KEY_MAX];
    uint8_t prev[SIM_KEY_MAX];
    char msg[SNMP_SIM_MSG_TEXT];
} bscratch_t;

/* Streams the file once through the record reader and builds the index:
 * - every record is parsed (to validate it and get its OID); problems become messages;
 * - while the estimate (entries + keys) exceeds the budget, o->reclaim may free other indexes;
 *   if it is still too large, the index turns sparse (only possible for a sorted file);
 * - a full index of an unsorted file is heapsorted afterwards, then deduplicated (later wins).
 * The file is closed at the end; the block cache reopens it on demand. Returns NULL on fatal
 * errors (cannot open, out of memory, cancelled, unsorted and too large). */
sim_index_t *sim_index_build(const sim_build_opts_t *o, sim_msgs_t *msgs)
{
    uint32_t t0 = ssp_now_ms();
    char *fbuf;
    FILE *f = sim_fopen_rb(o->path, &fbuf);   /* stdio buffer in PSRAM, not internal RAM */
    if (!f) {
        sim_msgs_add(msgs, true, 0, "cannot open %s", o->path);
        return NULL;
    }
    /* stat() by path, not fstat(): ESP-IDF's FATFS fstat() reports st_mtime = 0 (a FIL has no
     * timestamp), while stat() gives the directory entry's time, which build() and the cache
     * compare against. A change between fopen and stat is caught by build()'s re-check. */
    struct stat sb;
    if (stat(o->path, &sb) != 0 || sb.st_size >= 0x7FFFFFFF) {
        sim_msgs_add(msgs, true, 0, "cannot stat file, or larger than 2 GB");
        fclose(f);
        ssp_free(fbuf);
        return NULL;
    }
    sim_index_t *ix = ssp_calloc(1, sizeof(*ix));
    uint8_t *rbuf = ssp_malloc(RD_CAP);
    bscratch_t *sc = ssp_malloc(sizeof(*sc));
    sim_store_t st = {0};
    if (!ix || !rbuf || !sc) {
        sim_msgs_add(msgs, true, 0, "out of memory");
        goto fail;
    }
    ix->fmt = o->fmt;
    ix->file_size = (uint32_t)sb.st_size;
    ix->mtime = (int64_t)sb.st_mtime;

    file_src_t src = {f, 0};
    sim_rd_t rd;
    sim_rd_init(&rd, o->fmt, file_fill, &src, rbuf, RD_CAP, 0, ix->file_size, 1);
    size_t budget = o->budget;
    uint32_t step = o->sparse_step ? o->sparse_step : 32;
    bool sparse = false, sorted = true, have_prev = false;
    size_t prevl = 0;
    uint32_t ordinal = 0, uniq = 0, symbolic = 0, dups = 0, skipped = 0, prev_line = 0;
    sim_rec_t rec;
    uint32_t polled = 0;
    /* Sorted order and duplicates are checked against the previous record only. */
    while (sim_rd_next(&rd, &rec)) {
        if (o->cancel && (++polled & 255) == 0 && o->cancel(o->cancel_ctx)) {
            sim_msgs_add(msgs, true, 0, "indexing stopped: the file is being replaced");
            goto fail;
        }
        if (rec.kind == SIM_RK_TOO_LONG) {
            sim_msgs_add(msgs, true, rec.line, "record longer than %d bytes, ignored", SNMP_SIM_RECORD_MAX);
            continue;
        }
        if (rec.kind == SIM_RK_SYMBOLIC) {
            symbolic++;
            sim_msgs_add(msgs, true, rec.line, "symbolic OID: record the walk with snmpwalk -On");
            continue;
        }
        if (rec.kind == SIM_RK_JUNK) {
            sim_msgs_add(msgs, true, rec.line, "unrecognized line '%.*s'",
                         (int)(rec.len > 40 ? 40 : rec.len), rec.p);
            continue;
        }
        size_t olen;
        bool warn = false;
        sim_rec_status_t ps = sim_parse_record(o->fmt, rec.p, rec.len, sc->oid, &olen, &sc->val,
                                               sc->msg, sizeof sc->msg, &warn);
        if (ps == SIM_REC_SKIP) { skipped++; continue; }
        if (ps == SIM_REC_SYMBOLIC) symbolic++;
        if (ps != SIM_REC_OK) {
            sim_msgs_add(msgs, true, rec.line, "%s", sc->msg);
            continue;
        }
        if (warn) sim_msgs_add(msgs, false, rec.line, "%s", sc->msg);
        size_t kl = sim_key_encode(sc->oid, olen, sc->key);
        if (kl > 255) {
            sim_msgs_add(msgs, true, rec.line, "OID too long");
            continue;
        }
        int c = have_prev ? sim_key_cmp(sc->key, kl, sc->prev, prevl) : 1;
        if (c < 0) {
            if (sparse) {
                sim_msgs_add(msgs, true, rec.line,
                             "file is not sorted and too large for a full index: sort it by OID");
                goto fail;
            }
            sorted = false;
        }
        if (c > 0) uniq++;
        if (c == 0) { /* adjacent duplicate: reported with both line numbers */
            dups++;
            sim_msgs_add(msgs, false, rec.line, "duplicate OID (line %" PRIu32 "), the later one wins", prev_line);
        }
        if (!sparse) {
            if (!st_push(&st, sc->key, kl, rec.off, rec.len)) {
                sim_msgs_add(msgs, true, 0, "out of memory");
                goto fail;
            }
            if (st_estimate(&st) > budget && o->reclaim) budget = o->reclaim(o->reclaim_ctx, st_estimate(&st));
            if (st_estimate(&st) > budget) {
                if (!sorted) {
                    sim_msgs_add(msgs, true, rec.line,
                                 "file is not sorted and too large for a full index: sort it by OID");
                    goto fail;
                }
                if (!st_sparsify(&st, step)) {
                    sim_msgs_add(msgs, true, 0, "out of memory");
                    goto fail;
                }
                sparse = true;
            }
        } else if (ordinal % step == 0) {   /* sparse: one checkpoint every `step` records */
            if (!st_push(&st, sc->key, kl, rec.off, rec.len)) {
                sim_msgs_add(msgs, true, 0, "out of memory");
                goto fail;
            }
        }
        ordinal++;
        memcpy(sc->prev, sc->key, kl);
        prevl = kl;
        prev_line = rec.line;
        have_prev = true;
    }

    if (!sparse) {
        if (!sorted) {
            sim_msgs_add(msgs, false, 0, "file is not sorted by OID; sorted in the index");
            st_sort(&st);
        }
        /* Drop duplicates, keeping the later record (sorted by key, then file offset). */
        uint32_t k = 0, all_dups = 0;
        for (uint32_t i = 0; i < st.n; i++) {
            if (i + 1 < st.n) {
                uint32_t k1, l1, r1, x1, k2, l2, r2, x2;
                ent_read(&st, i, &k1, &l1, &r1, &x1);
                ent_read(&st, i + 1, &k2, &l2, &r2, &x2);
                if (sim_key_cmp(st_key(&st, k1), l1, st_key(&st, k2), l2) == 0) {
                    all_dups++;
                    continue;
                }
            }
            if (k != i) memcpy(st_ent(&st, k), st_ent(&st, i), SIM_ENT_SIZE);
            k++;
        }
        st.n = k;
        uniq = k;
        if (all_dups > dups) { /* duplicates that were not adjacent in the file */
            sim_msgs_add(msgs, false, 0, "%" PRIu32 " more duplicate OIDs (not adjacent in the file), the later ones win",
                         all_dups - dups);
            dups = all_dups;
        }
    }
    st_trim(&st);
    ix->st = st;
    memset(&st, 0, sizeof st);
    ix->count = ix->st.n;
    ix->oids = uniq;
    ix->dups = dups;
    ix->skipped = skipped;
    ix->mode = sparse ? SNMP_SIM_IDX_SPARSE : SNMP_SIM_IDX_FULL;
    if (symbolic && !uniq)
        sim_msgs_add(msgs, true, 0, "walk uses symbolic OIDs: re-record it with snmpwalk -On");
    fclose(f); /* reopened on demand by the cache */
    f = NULL;
    ssp_free(fbuf);
    fbuf = NULL;
    ix->path = ssp_malloc(strlen(o->path) + 1);
    if (!ix->path) {
        sim_msgs_add(msgs, true, 0, "out of memory");
        goto fail;
    }
    memcpy(ix->path, o->path, strlen(o->path) + 1);
    ix->bytes = sizeof(*ix) + strlen(o->path) + 1 + st_bytes(&ix->st);
    if (sparse && ix->bytes > o->budget)
        sim_msgs_add(msgs, false, 0, "sparse index still exceeds the budget");
    /* atomic: a save (caller's task) and the worker can build at the same time; two indexes
     * with one id would share block-cache entries (audit L10). 0 is never used. */
    uint32_t id;
    do {
        id = __atomic_add_fetch(&g_index_id, 1, __ATOMIC_RELAXED);
    } while (id == 0);
    ix->id = id;
    ix->refs = 1;
    ix->build_ms = ssp_now_ms() - t0;
    ssp_free(rbuf);
    ssp_free(sc);
    return ix;

fail:
    st_free(&st);
    ssp_free(rbuf);
    ssp_free(sc);
    if (ix) {
        st_free(&ix->st);
        ssp_free(ix->path);
        ssp_free(ix);
    }
    if (f) fclose(f);
    ssp_free(fbuf);
    return NULL;
}

/* Frees the index. One that was read through the block cache must be dropped from it first
 * (sim_cache_drop; snmp_sim.c does both in idx_destroy). */
void sim_index_free(sim_index_t *ix)
{
    if (!ix) return;
    if (ix->f) fclose(ix->f);
    ssp_free(ix->fbuf);
    ssp_free(ix->path);
    st_free(&ix->st);
    ssp_free(ix);
}

/* ---------------- lookup ---------------- */

/* Reader source for lookups and iteration: reads through the block cache. */
typedef struct {
    sim_cache_t *cache;
    sim_index_t *ix;
} cache_src_t;

static size_t cache_fill(void *ctx, uint32_t off, uint8_t *dst, size_t n)
{
    cache_src_t *s = ctx;
    return sim_cache_read(s->cache, s->ix, off, dst, n);
}

/* Parses a record into hit; false if it is not a valid value record. */
static bool parse_hit(const sim_index_t *ix, const char *p, size_t n, sim_hit_t *hit)
{
    bool warn;
    if (sim_parse_record(ix->fmt, p, n, hit->oid, &hit->oid_len, &hit->val, NULL, 0, &warn) != SIM_REC_OK)
        return false;
    hit->klen = sim_key_encode(hit->oid, hit->oid_len, hit->key);
    return true;
}

/* GET (exact) or GETNEXT lookup. Every record read back is re-parsed and its key compared with
 * the index entry: a mismatch, a short read or an unparseable record means the file changed
 * since the build, reported as SIM_LK_STALE (the caller re-indexes). */
sim_lk_t sim_index_lookup(sim_index_t *ix, sim_io_t *io, const uint8_t *key, size_t klen,
                          bool exact, sim_hit_t *hit)
{
    if (!ix->count) return SIM_LK_NONE;
    uint32_t ko, kl, ro, rl;
    if (ix->mode == SNMP_SIM_IDX_FULL) {
        uint32_t i = ix_bound(ix, key, klen, !exact);
        if (i >= ix->count) return SIM_LK_NONE;
        if (exact && ent_cmp_key(ix, i, key, klen) != 0) return SIM_LK_NONE;
        ent_get(ix, i, &ko, &kl, &ro, &rl);
        if (rl > io->cap) return SIM_LK_STALE;
        if (sim_cache_read(io->cache, ix, ro, io->buf, rl) != rl) return SIM_LK_STALE;
        if (!parse_hit(ix, (const char *)io->buf, rl, hit)) return SIM_LK_STALE;
        if (sim_key_cmp(hit->key, hit->klen, st_key(&ix->st, ko), kl) != 0) return SIM_LK_STALE;
        hit->rec_off = ro;
        hit->rec_len = rl;
        return SIM_LK_OK;
    }
    /* Sparse: scan from the last checkpoint <= key; at most about `step` records. */
    uint32_t c = ix_bound(ix, key, klen, true);
    c = c ? c - 1 : 0;
    ent_get(ix, c, &ko, &kl, &ro, &rl);
    uint32_t next_ro = c + 1 < ix->count ? (ent_get(ix, c + 1, &ko, &kl, &ro, &rl), ro) : ix->file_size;
    ent_get(ix, c, &ko, &kl, &ro, &rl);
    cache_src_t src = {io->cache, ix};
    sim_rd_t rd;
    sim_rd_init(&rd, ix->fmt, cache_fill, &src, io->buf, io->cap, ro, ix->file_size, 1);
    sim_rec_t rec;
    bool found = false, first = true;
    /* `hit` doubles as the scan buffer; the best key is kept in io->kbuf. */
    uint8_t *bkey = io->kbuf;
    size_t bkl = 0;
    uint32_t boff = 0, blen = 0;
    while (sim_rd_next(&rd, &rec)) {
        if (rec.kind != SIM_RK_RECORD) continue;
        if (!found && rec.off > next_ro && !exact) {
            /* past the next checkpoint without a result: impossible for a sorted file */
            return SIM_LK_STALE;
        }
        if (!parse_hit(ix, rec.p, rec.len, hit)) continue;
        if (first) {
            first = false;
            if (sim_key_cmp(hit->key, hit->klen, st_key(&ix->st, ko), kl) != 0) return SIM_LK_STALE;
        }
        int cmp = sim_key_cmp(hit->key, hit->klen, key, klen);
        if (exact) {
            if (cmp > 0) break;
            if (cmp == 0) { found = true; boff = rec.off; blen = rec.len; }
            if (rec.off > next_ro) break;
            continue;
        }
        if (cmp <= 0) continue;
        if (!found) {
            found = true;
            memcpy(bkey, hit->key, hit->klen);
            bkl = hit->klen;
            boff = rec.off;
            blen = rec.len;
        } else if (sim_key_cmp(hit->key, hit->klen, bkey, bkl) == 0) {
            boff = rec.off; /* duplicate: the later one wins */
            blen = rec.len;
        } else {
            break;
        }
    }
    if (!found) return SIM_LK_NONE;
    /* Re-read the winning record (the scan window has moved on). */
    if (blen > io->cap || sim_cache_read(io->cache, ix, boff, io->buf, blen) != blen)
        return SIM_LK_STALE;
    if (!parse_hit(ix, (const char *)io->buf, blen, hit)) return SIM_LK_STALE;
    hit->rec_off = boff;
    hit->rec_len = blen;
    return SIM_LK_OK;
}

/* ---------------- iteration (save) ---------------- */

/* Calls cb for every OID in order, once per OID (the later of duplicates). Full mode walks the
 * entries; sparse mode scans the file from the first checkpoint, holding each record back until
 * the next one shows it is not followed by a duplicate. Returns false on out of memory or when
 * the file no longer matches the index; true also when cb stopped early. */
bool sim_index_foreach(sim_index_t *ix, sim_cache_t *cache, sim_iter_cb cb, void *ctx)
{
    uint8_t *buf = ssp_malloc(RD_CAP);
    uint8_t *pend_raw = ssp_malloc(SNMP_SIM_RECORD_MAX);
    sim_hit_t *h = ssp_malloc(sizeof(*h));
    sim_hit_t *pend = ssp_malloc(sizeof(*pend));
    bool ok = buf && pend_raw && h && pend;
    if (ok && ix->mode == SNMP_SIM_IDX_FULL) {
        for (uint32_t i = 0; i < ix->count && ok; i++) {
            uint32_t ko, kl, ro, rl;
            ent_get(ix, i, &ko, &kl, &ro, &rl);
            if (rl > RD_CAP || sim_cache_read(cache, ix, ro, buf, rl) != rl ||
                !parse_hit(ix, (const char *)buf, rl, h) ||
                sim_key_cmp(h->key, h->klen, st_key(&ix->st, ko), kl) != 0) {
                ok = false;
                break;
            }
            h->rec_off = ro;
            h->rec_len = rl;
            if (!cb(ctx, h, (const char *)buf)) break;
        }
    } else if (ok && ix->count) {
        uint32_t ko, kl, ro, rl;
        ent_get(ix, 0, &ko, &kl, &ro, &rl);
        cache_src_t src = {cache, ix};
        sim_rd_t rd;
        sim_rd_init(&rd, ix->fmt, cache_fill, &src, buf, RD_CAP, ro, ix->file_size, 1);
        sim_rec_t rec;
        bool have = false, stop = false;
        while (!stop && sim_rd_next(&rd, &rec)) {
            if (rec.kind != SIM_RK_RECORD || !parse_hit(ix, rec.p, rec.len, h)) continue;
            h->rec_off = rec.off;
            h->rec_len = rec.len;
            if (have) {
                int c = sim_key_cmp(h->key, h->klen, pend->key, pend->klen);
                if (c < 0) { ok = false; break; } /* changed underneath */
                if (c > 0 && !cb(ctx, pend, (const char *)pend_raw)) stop = true;
            }
            memcpy(pend, h, sizeof(*h));
            memcpy(pend_raw, rec.p, rec.len);
            have = true;
        }
        if (ok && !stop && have) cb(ctx, pend, (const char *)pend_raw);
    }
    ssp_free(buf);
    ssp_free(pend_raw);
    ssp_free(h);
    ssp_free(pend);
    return ok;
}

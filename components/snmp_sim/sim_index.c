/* Dataset index: sorted OID keys with file offsets (full), or every Nth record of a sorted file
 * (sparse). Values stay in the file and are parsed on demand. */
#include <inttypes.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "sim_internal.h"

#define RD_CAP (SNMP_SIM_RECORD_MAX + 4096)

/* ---------------- messages ---------------- */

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

/* ---------------- entries ---------------- */

typedef struct {
    uint32_t key_off, rec_off, len_kl, line;
} bent_t; /* build-time entry; len_kl = rec_len (24 bits) | key_len << 24 */

static inline void ent_get(const sim_index_t *ix, uint32_t i, uint32_t *koff, uint32_t *klen,
                           uint32_t *roff, uint32_t *rlen)
{
    uint32_t w[3];
    memcpy(w, ix->ent + (size_t)i * SIM_ENT_SIZE, SIM_ENT_SIZE);
    *koff = w[0];
    *roff = w[1];
    *rlen = w[2] & 0xFFFFFFu;
    *klen = w[2] >> 24;
}

static int ent_cmp_key(const sim_index_t *ix, uint32_t i, const uint8_t *key, size_t klen)
{
    uint32_t ko, kl, ro, rl;
    ent_get(ix, i, &ko, &kl, &ro, &rl);
    return sim_key_cmp(ix->arena + ko, kl, key, klen);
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

static int bent_cmp(const uint8_t *arena, const bent_t *a, const bent_t *b)
{
    int c = sim_key_cmp(arena + a->key_off, a->len_kl >> 24, arena + b->key_off, b->len_kl >> 24);
    if (c) return c;
    return a->rec_off < b->rec_off ? -1 : (a->rec_off > b->rec_off ? 1 : 0);
}

static void sift(bent_t *e, const uint8_t *arena, size_t root, size_t n)
{
    for (;;) {
        size_t child = 2 * root + 1;
        if (child >= n) return;
        if (child + 1 < n && bent_cmp(arena, &e[child], &e[child + 1]) < 0) child++;
        if (bent_cmp(arena, &e[root], &e[child]) >= 0) return;
        bent_t t = e[root];
        e[root] = e[child];
        e[child] = t;
        root = child;
    }
}

static void heapsort_ents(bent_t *e, const uint8_t *arena, size_t n)
{
    if (n < 2) return;
    for (size_t i = n / 2; i-- > 0;) sift(e, arena, i, n);
    for (size_t end = n - 1; end > 0; end--) {
        bent_t t = e[0];
        e[0] = e[end];
        e[end] = t;
        sift(e, arena, 0, end);
    }
}

static uint32_t g_index_id;

typedef struct {
    bent_t  *e;
    size_t   n, cap;
    uint8_t *arena;
    size_t   alen, acap;
} bstate_t;

static bool bs_push(bstate_t *b, const uint8_t *key, size_t klen, uint32_t roff, uint32_t rlen,
                    uint32_t line)
{
    if (b->n == b->cap) {
        size_t nc = b->cap ? b->cap * 2 : 1024;
        bent_t *ne = ssp_realloc(b->e, nc * sizeof(bent_t));
        if (!ne) return false;
        b->e = ne;
        b->cap = nc;
    }
    if (b->alen + klen > b->acap) {
        size_t nc = b->acap ? b->acap * 2 : 16384;
        while (nc < b->alen + klen) nc *= 2;
        uint8_t *na = ssp_realloc(b->arena, nc);
        if (!na) return false;
        b->arena = na;
        b->acap = nc;
    }
    memcpy(b->arena + b->alen, key, klen);
    b->e[b->n].key_off = (uint32_t)b->alen;
    b->e[b->n].rec_off = roff;
    b->e[b->n].len_kl = rlen | (uint32_t)klen << 24;
    b->e[b->n].line = line;
    b->n++;
    b->alen += klen;
    return true;
}

/* Keeps every step-th entry (already in file order) and compacts the arena. */
static void bs_sparsify(bstate_t *b, uint32_t step)
{
    size_t k = 0, a = 0;
    for (size_t i = 0; i < b->n; i += step) {
        bent_t e = b->e[i];
        size_t kl = e.len_kl >> 24;
        memmove(b->arena + a, b->arena + e.key_off, kl);
        e.key_off = (uint32_t)a;
        a += kl;
        b->e[k++] = e;
    }
    b->n = k;
    b->alen = a;
}

static size_t final_bytes(size_t n, size_t alen)
{
    return sizeof(sim_index_t) + n * SIM_ENT_SIZE + alen;
}

typedef struct {
    uint32_t oid[SNMP_SIM_OID_MAX];
    snmp_sim_value_t val;
    uint8_t key[SIM_KEY_MAX];
    uint8_t prev[SIM_KEY_MAX];
    char msg[SNMP_SIM_MSG_TEXT];
} bscratch_t;

sim_index_t *sim_index_build(const sim_build_opts_t *o, sim_msgs_t *msgs)
{
    uint32_t t0 = ssp_now_ms();
    FILE *f = fopen(o->path, "rb");
    if (!f) {
        sim_msgs_add(msgs, true, 0, "cannot open %s", o->path);
        return NULL;
    }
    struct stat st;
    if (fstat(fileno(f), &st) != 0 || st.st_size >= 0x7FFFFFFF) {
        sim_msgs_add(msgs, true, 0, "cannot stat file, or larger than 2 GB");
        fclose(f);
        return NULL;
    }
    sim_index_t *ix = ssp_calloc(1, sizeof(*ix));
    uint8_t *rbuf = ssp_malloc(RD_CAP);
    bscratch_t *sc = ssp_malloc(sizeof(*sc));
    bstate_t b = {0};
    if (!ix || !rbuf || !sc) {
        sim_msgs_add(msgs, true, 0, "out of memory");
        goto fail;
    }
    ix->fmt = o->fmt;
    ix->file_size = (uint32_t)st.st_size;
    ix->mtime = (int64_t)st.st_mtime;

    file_src_t src = {f, 0};
    sim_rd_t rd;
    sim_rd_init(&rd, o->fmt, file_fill, &src, rbuf, RD_CAP, 0, ix->file_size, 1);
    size_t budget = o->budget;
    uint32_t step = o->sparse_step ? o->sparse_step : 32;
    bool sparse = false, sorted = true, have_prev = false;
    size_t prevl = 0;
    uint32_t ordinal = 0, uniq = 0, symbolic = 0, dups = 0, skipped = 0, prev_line = 0;
    sim_rec_t rec;
    while (sim_rd_next(&rd, &rec)) {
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
            if (sorted && sparse) {
                sim_msgs_add(msgs, true, rec.line,
                             "file is not sorted and too large for a full index: sort it by OID");
                goto fail;
            }
            sorted = false;
        }
        if (c > 0) uniq++;
        if (c == 0 && sparse) {
            dups++;
            sim_msgs_add(msgs, false, rec.line, "duplicate OID (line %" PRIu32 "), the later one wins", prev_line);
        }
        if (!sparse) {
            if (!bs_push(&b, sc->key, kl, rec.off, rec.len, rec.line)) {
                sim_msgs_add(msgs, true, 0, "out of memory");
                goto fail;
            }
            if (final_bytes(b.n, b.alen) > budget && o->reclaim)
                budget = o->reclaim(o->reclaim_ctx, final_bytes(b.n, b.alen));
            if (final_bytes(b.n, b.alen) > budget) {
                if (!sorted) {
                    sim_msgs_add(msgs, true, rec.line,
                                 "file is not sorted and too large for a full index: sort it by OID");
                    goto fail;
                }
                /* Dups before the switch are counted from the sorted, consecutive entries. */
                for (size_t i = 1; i < b.n; i++) {
                    if (sim_key_cmp(b.arena + b.e[i - 1].key_off, b.e[i - 1].len_kl >> 24,
                                    b.arena + b.e[i].key_off, b.e[i].len_kl >> 24) == 0) {
                        dups++;
                        sim_msgs_add(msgs, false, b.e[i].line,
                                     "duplicate OID (line %" PRIu32 "), the later one wins", b.e[i - 1].line);
                    }
                }
                bs_sparsify(&b, step);
                sparse = true;
            }
        } else if (ordinal % step == 0) {
            if (!bs_push(&b, sc->key, kl, rec.off, rec.len, rec.line)) {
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
            heapsort_ents(b.e, b.arena, b.n);
        }
        /* Drop duplicates, keeping the later record (sorted by key, then file offset). */
        size_t k = 0;
        for (size_t i = 0; i < b.n; i++) {
            if (i + 1 < b.n &&
                sim_key_cmp(b.arena + b.e[i].key_off, b.e[i].len_kl >> 24,
                            b.arena + b.e[i + 1].key_off, b.e[i + 1].len_kl >> 24) == 0) {
                dups++;
                sim_msgs_add(msgs, false, b.e[i + 1].line,
                             "duplicate OID (line %" PRIu32 "), the later one wins", b.e[i].line);
                continue;
            }
            b.e[k++] = b.e[i];
        }
        b.n = k;
        uniq = (uint32_t)k;
    }
    /* Pack 16-byte build entries into 12-byte entries in place. */
    for (size_t i = 0; i < b.n; i++) {
        uint32_t w[3] = {b.e[i].key_off, b.e[i].rec_off, b.e[i].len_kl};
        memcpy((uint8_t *)b.e + i * SIM_ENT_SIZE, w, SIM_ENT_SIZE);
    }
    ix->ent = b.n ? ssp_realloc(b.e, b.n * SIM_ENT_SIZE) : NULL;
    if (!b.n) ssp_free(b.e);
    if (b.n && !ix->ent) ix->ent = (uint8_t *)b.e; /* shrink failed: keep the larger block */
    b.e = NULL;
    ix->arena = b.alen ? ssp_realloc(b.arena, b.alen) : NULL;
    if (!b.alen) ssp_free(b.arena);
    if (b.alen && !ix->arena) ix->arena = b.arena;
    b.arena = NULL;
    ix->arena_len = b.alen;
    ix->count = (uint32_t)b.n;
    ix->oids = uniq;
    ix->dups = dups;
    ix->skipped = skipped;
    ix->mode = sparse ? SNMP_SIM_IDX_SPARSE : SNMP_SIM_IDX_FULL;
    ix->bytes = final_bytes(b.n, b.alen);
    if (symbolic && !uniq)
        sim_msgs_add(msgs, true, 0, "walk uses symbolic OIDs: re-record it with snmpwalk -On");
    if (sparse && ix->bytes > o->budget)
        sim_msgs_add(msgs, false, 0, "sparse index still exceeds the budget");
    fclose(f); /* reopened on demand by the cache */
    ix->path = ssp_malloc(strlen(o->path) + 1);
    if (!ix->path) {
        sim_msgs_add(msgs, true, 0, "out of memory");
        ix->f = NULL;
        sim_index_free(ix);
        ssp_free(rbuf);
        ssp_free(sc);
        return NULL;
    }
    memcpy(ix->path, o->path, strlen(o->path) + 1);
    ix->id = ++g_index_id ? g_index_id : ++g_index_id;
    ix->refs = 1;
    ix->build_ms = ssp_now_ms() - t0;
    ssp_free(rbuf);
    ssp_free(sc);
    return ix;

fail:
    ssp_free(b.e);
    ssp_free(b.arena);
    ssp_free(rbuf);
    ssp_free(sc);
    ssp_free(ix);
    fclose(f);
    return NULL;
}

void sim_index_free(sim_index_t *ix)
{
    if (!ix) return;
    if (ix->f) fclose(ix->f);
    ssp_free(ix->path);
    ssp_free(ix->ent);
    ssp_free(ix->arena);
    ssp_free(ix);
}

/* ---------------- lookup ---------------- */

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
        if (sim_key_cmp(hit->key, hit->klen, ix->arena + ko, kl) != 0) return SIM_LK_STALE;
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
            if (sim_key_cmp(hit->key, hit->klen, ix->arena + ko, kl) != 0) return SIM_LK_STALE;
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
                sim_key_cmp(h->key, h->klen, ix->arena + ko, kl) != 0) {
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

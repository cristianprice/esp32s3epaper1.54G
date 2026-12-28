/* Overlay of live edits: a sorted array of (key, value | tombstone) in PSRAM.
 *
 * No locking here: each dataset's overlay is protected by its dataset lock (snmp_sim.c). Only
 * the global byte counter is shared between datasets, hence atomic. Every entry carries the
 * overlay's sequence number at its last change, so a save can clear exactly the entries it
 * wrote (sim_ov_clear(max_seq)) and keep edits made while it ran. */
#include <stdatomic.h>
#include <stddef.h>
#include <string.h>
#include "sim_internal.h"

/* every key, value and entry array of every overlay (audit M13: global budget) */
static atomic_size_t g_ov_bytes;

size_t sim_ov_bytes(void) { return atomic_load(&g_ov_bytes); }
static void ov_add(size_t n) { atomic_fetch_add(&g_ov_bytes, n); }
static void ov_sub(size_t n) { atomic_fetch_sub(&g_ov_bytes, n); }

/* Values are stored compactly: header plus max(len, 8) bytes. Copy them out with
 * sim_value_copy(), never by struct assignment. */
static size_t value_size(const snmp_sim_value_t *v)
{
    return offsetof(snmp_sim_value_t, v) + (v->len < 8 ? 8 : v->len);
}

/* Compact heap copy of a value (value_size bytes). NULL on out of memory. */
snmp_sim_value_t *sim_value_dup(const snmp_sim_value_t *v)
{
    snmp_sim_value_t *d = ssp_malloc(value_size(v));
    if (d) memcpy(d, v, value_size(v));
    return d;
}

/* Upper estimate of what one more entry adds to sim_ov_bytes(), for the budget check. */
size_t sim_ov_cost(size_t klen, const snmp_sim_value_t *val)
{
    return klen + (val ? value_size(val) : 0) + 2 * sizeof(sim_ov_ent_t);   /* the array doubles */
}

void sim_value_copy(snmp_sim_value_t *dst, const snmp_sim_value_t *src)
{
    memcpy(dst, src, value_size(src));
}

/* index of the first entry with key >= k */
static uint32_t lower(const sim_overlay_t *ov, const uint8_t *k, size_t kl)
{
    uint32_t lo = 0, hi = ov->n;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (sim_key_cmp(ov->e[mid].key, ov->e[mid].klen, k, kl) < 0) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

/* Entry for key k: the existing one, or a new zeroed one inserted in order (array doubled when
 * full, key copied). NULL on out of memory. */
static sim_ov_ent_t *slot(sim_overlay_t *ov, const uint8_t *k, size_t kl)
{
    uint32_t i = lower(ov, k, kl);
    if (i < ov->n && sim_key_cmp(ov->e[i].key, ov->e[i].klen, k, kl) == 0) return &ov->e[i];
    if (ov->n == ov->cap) {
        uint32_t nc = ov->cap ? ov->cap * 2 : 16;
        sim_ov_ent_t *ne = ssp_realloc(ov->e, nc * sizeof(*ne));
        if (!ne) return NULL;
        ov_add((nc - ov->cap) * sizeof(*ne));
        ov->e = ne;
        ov->cap = nc;
    }
    uint8_t *key = ssp_malloc(kl);
    if (!key) return NULL;
    ov_add(kl);
    memcpy(key, k, kl);
    memmove(&ov->e[i + 1], &ov->e[i], (ov->n - i) * sizeof(*ov->e));
    ov->n++;
    sim_ov_ent_t *e = &ov->e[i];
    memset(e, 0, sizeof(*e));
    e->key = key;
    e->klen = (uint16_t)kl;
    return e;
}

/* Sets (or replaces) the value of key; clears a tombstone. false on out of memory. */
bool sim_ov_set(sim_overlay_t *ov, const uint8_t *key, size_t klen, const snmp_sim_value_t *val)
{
    snmp_sim_value_t *d = sim_value_dup(val);
    if (!d) return false;
    sim_ov_ent_t *e = slot(ov, key, klen);
    if (!e) { ssp_free(d); return false; }
    if (e->val) ov_sub(value_size(e->val));
    ssp_free(e->val);
    ov_add(value_size(d));
    e->val = d;
    e->del = false;
    e->seq = ++ov->seq;
    return true;
}

/* Marks key deleted (tombstone), freeing any value. false on out of memory. */
bool sim_ov_del(sim_overlay_t *ov, const uint8_t *key, size_t klen)
{
    sim_ov_ent_t *e = slot(ov, key, klen);
    if (!e) return false;
    if (e->val) ov_sub(value_size(e->val));
    ssp_free(e->val);
    e->val = NULL;
    e->del = true;
    e->seq = ++ov->seq;
    return true;
}

/* Exact match (value or tombstone), or NULL. */
const sim_ov_ent_t *sim_ov_find(const sim_overlay_t *ov, const uint8_t *key, size_t klen)
{
    uint32_t i = lower(ov, key, klen);
    if (i < ov->n && sim_key_cmp(ov->e[i].key, ov->e[i].klen, key, klen) == 0) return &ov->e[i];
    return NULL;
}

/* First entry with a key strictly greater than key (GETNEXT order), or NULL. */
const sim_ov_ent_t *sim_ov_next(const sim_overlay_t *ov, const uint8_t *key, size_t klen)
{
    uint32_t i = lower(ov, key, klen);
    if (i < ov->n && sim_key_cmp(ov->e[i].key, ov->e[i].klen, key, klen) == 0) i++;
    return i < ov->n ? &ov->e[i] : NULL;
}

/* Frees the entries with seq <= max_seq, keeping the order of the rest; the array itself is
 * freed when nothing is left. */
void sim_ov_clear(sim_overlay_t *ov, uint32_t max_seq)
{
    uint32_t k = 0;
    for (uint32_t i = 0; i < ov->n; i++) {
        if (ov->e[i].seq <= max_seq) {
            ov_sub(ov->e[i].klen + (ov->e[i].val ? value_size(ov->e[i].val) : 0));
            ssp_free(ov->e[i].key);
            ssp_free(ov->e[i].val);
        } else {
            ov->e[k++] = ov->e[i];
        }
    }
    ov->n = k;
    if (!k) {
        ov_sub(ov->cap * sizeof(*ov->e));
        ssp_free(ov->e);
        ov->e = NULL;
        ov->cap = 0;
    }
}

/* Deep copy (the save snapshot); counted in the global budget. On failure dst is empty. */
bool sim_ov_copy(const sim_overlay_t *src, sim_overlay_t *dst)
{
    memset(dst, 0, sizeof(*dst));
    if (!src->n) return true;
    dst->e = ssp_calloc(src->n, sizeof(*dst->e));
    if (!dst->e) return false;
    ov_add(src->n * sizeof(*dst->e));
    dst->cap = src->n;
    dst->seq = src->seq;
    for (uint32_t i = 0; i < src->n; i++) {
        sim_ov_ent_t *d = &dst->e[i];
        *d = src->e[i];
        d->key = ssp_malloc(d->klen);
        d->val = src->e[i].val ? sim_value_dup(src->e[i].val) : NULL;
        dst->n = i + 1;
        if (!d->key || (src->e[i].val && !d->val)) {
            ssp_free(d->key);   /* not counted yet: drop this entry, then the counted ones */
            ssp_free(d->val);
            dst->n = i;
            sim_ov_free(dst);
            return false;
        }
        ov_add(d->klen + (d->val ? value_size(d->val) : 0));
        memcpy(d->key, src->e[i].key, d->klen);
    }
    return true;
}

void sim_ov_free(sim_overlay_t *ov)
{
    sim_ov_clear(ov, UINT32_MAX);
    memset(ov, 0, sizeof(*ov));
}

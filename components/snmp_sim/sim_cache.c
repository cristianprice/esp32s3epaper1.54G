/* Block cache over dataset files: fixed-size blocks in PSRAM, LRU replacement, keyed by
 * (index generation id, block number) so a rebuilt index never sees blocks of an older one. */
#include <string.h>
#include "sim_internal.h"

typedef struct {
    uint32_t file_id;  /* 0 = empty */
    uint32_t blkno;
    uint32_t used;     /* LRU tick */
    uint32_t len;      /* valid bytes (short at end of file) */
} blk_t;

struct sim_cache {
    ssp_mutex_t *lock;
    size_t   bsize;
    uint32_t n;
    uint8_t *data;
    blk_t   *b;
    uint32_t tick;
    uint32_t hits, misses;
};

sim_cache_t *sim_cache_create(size_t size, size_t block)
{
    if (block < 512) block = 512;
    uint32_t n = (uint32_t)(size / block);
    if (n < 4) n = 4;
    sim_cache_t *c = ssp_calloc(1, sizeof(*c));
    if (!c) return NULL;
    c->lock = ssp_mutex_create();
    c->bsize = block;
    c->n = n;
    c->data = ssp_malloc((size_t)n * block);
    c->b = ssp_calloc(n, sizeof(blk_t));
    if (!c->lock || !c->data || !c->b) {
        sim_cache_destroy(c);
        return NULL;
    }
    return c;
}

void sim_cache_destroy(sim_cache_t *c)
{
    if (!c) return;
    if (c->lock) ssp_mutex_destroy(c->lock);
    ssp_free(c->data);
    ssp_free(c->b);
    ssp_free(c);
}

static blk_t *get_block(sim_cache_t *c, uint32_t file_id, FILE *f, uint32_t blkno, uint8_t **data)
{
    uint32_t victim = 0, oldest = UINT32_MAX;
    for (uint32_t i = 0; i < c->n; i++) {
        blk_t *b = &c->b[i];
        if (b->file_id == file_id && b->blkno == blkno) {
            c->hits++;
            b->used = ++c->tick;
            *data = c->data + (size_t)i * c->bsize;
            return b;
        }
        uint32_t age = b->file_id ? b->used : 0;
        if (age < oldest) { oldest = age; victim = i; }
    }
    c->misses++;
    blk_t *b = &c->b[victim];
    uint8_t *d = c->data + (size_t)victim * c->bsize;
    b->file_id = 0;
    if (fseek(f, (long)((uint64_t)blkno * c->bsize), SEEK_SET) != 0) return NULL;
    size_t got = fread(d, 1, c->bsize, f);
    if (got == 0 && ferror(f)) { clearerr(f); return NULL; }
    clearerr(f);
    b->file_id = file_id;
    b->blkno = blkno;
    b->len = (uint32_t)got;
    b->used = ++c->tick;
    *data = d;
    return b;
}

size_t sim_cache_read(sim_cache_t *c, uint32_t file_id, FILE *f, uint32_t off, uint8_t *dst,
                      size_t n)
{
    size_t total = 0;
    ssp_mutex_lock(c->lock, UINT32_MAX);
    while (n) {
        uint32_t blkno = (uint32_t)(off / c->bsize), boff = (uint32_t)(off % c->bsize);
        uint8_t *d;
        blk_t *b = get_block(c, file_id, f, blkno, &d);
        if (!b || boff >= b->len) break;
        size_t take = b->len - boff;
        if (take > n) take = n;
        memcpy(dst, d + boff, take);
        dst += take;
        off += (uint32_t)take;
        n -= take;
        total += take;
        if (b->len < c->bsize && boff + take >= b->len) break; /* end of file */
    }
    ssp_mutex_unlock(c->lock);
    return total;
}

void sim_cache_drop(sim_cache_t *c, uint32_t file_id)
{
    ssp_mutex_lock(c->lock, UINT32_MAX);
    for (uint32_t i = 0; i < c->n; i++)
        if (c->b[i].file_id == file_id) c->b[i].file_id = 0;
    ssp_mutex_unlock(c->lock);
}

void sim_cache_stats(sim_cache_t *c, uint32_t *hits, uint32_t *misses)
{
    ssp_mutex_lock(c->lock, UINT32_MAX);
    *hits = c->hits;
    *misses = c->misses;
    ssp_mutex_unlock(c->lock);
}

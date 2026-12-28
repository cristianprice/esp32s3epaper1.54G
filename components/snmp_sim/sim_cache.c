/* Block cache over dataset files: fixed-size blocks in PSRAM, LRU replacement, keyed by
 * (index generation id, block number) so a rebuilt index never sees blocks of an older one.
 *
 * One mutex (c->lock) protects everything, including the open FILE handles of the indexes
 * (sim_index_t.f / fbuf are only touched under it); it is held across the fread of a miss.
 * Blocks are found by a linear scan: the cache is small (default 256 KB / 4 KB = 64 blocks). */
#include <string.h>
#include <sys/stat.h>
#include "sim_internal.h"

typedef struct {
    uint32_t file_id;  /* 0 = empty */
    uint32_t blkno;
    uint32_t used;     /* LRU tick */
    uint32_t len;      /* valid bytes (short at end of file) */
} blk_t;

/* Upper bound for max_files (snmp_sim_config_t.max_open_files). */
#define MAX_HANDLES 16

struct sim_cache {
    ssp_mutex_t *lock;
    sim_index_t *open[MAX_HANDLES]; /* most recently used last */
    uint32_t nopen, max_files;
    size_t   bsize;
    uint32_t n;
    uint8_t *data;
    blk_t   *b;
    uint32_t tick;
    uint32_t hits, misses;
};

/* At least 4 blocks of at least 512 bytes. NULL on out of memory. */
sim_cache_t *sim_cache_create(size_t size, size_t block, uint32_t max_files)
{
    if (block < 512) block = 512;
    uint32_t n = (uint32_t)(size / block);
    if (n < 4) n = 4;
    sim_cache_t *c = ssp_calloc(1, sizeof(*c));
    if (!c) return NULL;
    c->lock = ssp_mutex_create();
    c->max_files = max_files < 1 ? 1 : (max_files > MAX_HANDLES ? MAX_HANDLES : max_files);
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

FILE *sim_fopen_rb(const char *path, char **buf)
{
    *buf = NULL;
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    *buf = ssp_malloc(SIM_STDIO_BUF);
    if (*buf) setvbuf(f, *buf, _IOFBF, SIM_STDIO_BUF);
    else setvbuf(f, NULL, _IONBF, 0);
    return f;
}

/* Closes open[i] (frees its PSRAM stdio buffer) and removes it from the LRU list. Lock held. */
static void close_slot(sim_cache_t *c, uint32_t i)
{
    sim_index_t *ix = c->open[i];
    if (ix->f) fclose(ix->f);
    ix->f = NULL;
    ssp_free(ix->fbuf);
    ix->fbuf = NULL;
    memmove(&c->open[i], &c->open[i + 1], (c->nopen - i - 1) * sizeof(c->open[0]));
    c->nopen--;
}

/* The index's file, opened if needed (closing the least recently used one). Lock held. */
static FILE *file_of(sim_cache_t *c, sim_index_t *ix)
{
    for (uint32_t i = 0; i < c->nopen; i++) {
        if (c->open[i] != ix) continue;
        memmove(&c->open[i], &c->open[i + 1], (c->nopen - i - 1) * sizeof(c->open[0]));
        c->open[c->nopen - 1] = ix;
        return ix->f;
    }
    if (ix->stale || !ix->path) return NULL;
    if (c->nopen >= c->max_files) close_slot(c, 0);
    char *fbuf;
    FILE *f = sim_fopen_rb(ix->path, &fbuf);   /* stdio buffer in PSRAM, not internal RAM */
    if (!f) return NULL;
    struct stat st;   /* by path: FATFS fstat() has no mtime (see sim_index_build) */
    if (stat(ix->path, &st) != 0 || (uint32_t)st.st_size != ix->file_size || (int64_t)st.st_mtime != ix->mtime) {
        fclose(f);
        ssp_free(fbuf);
        ix->stale = true; /* replaced since the index was built */
        return NULL;
    }
    ix->f = f;
    ix->fbuf = fbuf;
    c->open[c->nopen++] = ix;
    return f;
}

/* Block blkno of the index's file: a hit, or read into the LRU (or an empty) slot. NULL on
 * I/O error or when the file cannot be (re)opened or no longer matches. Lock held. */
static blk_t *get_block(sim_cache_t *c, sim_index_t *ix, uint32_t blkno, uint8_t **data)
{
    uint32_t file_id = ix->id;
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
    FILE *f = file_of(c, ix);
    if (!f) return NULL;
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

size_t sim_cache_read(sim_cache_t *c, sim_index_t *ix, uint32_t off, uint8_t *dst, size_t n)
{
    size_t total = 0;
    ssp_mutex_lock(c->lock, UINT32_MAX);
    while (n) {
        uint32_t blkno = (uint32_t)(off / c->bsize), boff = (uint32_t)(off % c->bsize);
        uint8_t *d;
        blk_t *b = get_block(c, ix, blkno, &d);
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

/* Called before an index is freed (idx_destroy in snmp_sim.c). */
void sim_cache_drop(sim_cache_t *c, sim_index_t *ix)
{
    ssp_mutex_lock(c->lock, UINT32_MAX);
    for (uint32_t i = 0; i < c->n; i++)
        if (c->b[i].file_id == ix->id) c->b[i].file_id = 0;
    for (uint32_t i = 0; i < c->nopen; i++)
        if (c->open[i] == ix) { close_slot(c, i); break; }
    ssp_mutex_unlock(c->lock);
}

void sim_cache_close_path(sim_cache_t *c, const char *path)
{
    ssp_mutex_lock(c->lock, UINT32_MAX);
    for (uint32_t i = 0; i < c->nopen;) {
        if (c->open[i]->path && strcmp(c->open[i]->path, path) == 0) close_slot(c, i);
        else i++;
    }
    ssp_mutex_unlock(c->lock);
}

void sim_cache_stats(sim_cache_t *c, uint32_t *hits, uint32_t *misses)
{
    ssp_mutex_lock(c->lock, UINT32_MAX);
    *hits = c->hits;
    *misses = c->misses;
    ssp_mutex_unlock(c->lock);
}

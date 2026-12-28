// Lock-free SPSC ring buffer and byte sources (file / memory). Portable core code (also built
// for the host tests); the ring storage comes from au_malloc() (PSRAM on the device).
//
// Ring: head and tail are free-running 32-bit counters; used = head - tail stays correct across
// their wrap because the size is a power of two (index = counter & (size - 1)). The producer
// publishes head with release after copying, the consumer reads it with acquire before copying
// (and the reverse for tail), so no lock is needed between exactly one writer and one reader.
#include <string.h>
#include "au_core.h"

int au_ring_init(au_ring_t *r, uint32_t size_pow2)
{
    if (!r || size_pow2 < 16 || (size_pow2 & (size_pow2 - 1))) {
        return AU_ERR_INVALID;
    }
    r->buf = au_malloc(size_pow2);
    if (!r->buf) {
        return AU_ERR_NO_MEM;
    }
    r->size = size_pow2;
    atomic_store(&r->head, 0);
    atomic_store(&r->tail, 0);
    return AU_OK;
}

void au_ring_deinit(au_ring_t *r)
{
    if (r) {
        au_free(r->buf);
        r->buf = NULL;
        r->size = 0;
    }
}

uint32_t au_ring_used(const au_ring_t *r)
{
    uint32_t head = atomic_load_explicit(&((au_ring_t *)r)->head, memory_order_acquire);
    uint32_t tail = atomic_load_explicit(&((au_ring_t *)r)->tail, memory_order_relaxed);
    return head - tail;
}

uint32_t au_ring_space(const au_ring_t *r)
{
    uint32_t tail = atomic_load_explicit(&((au_ring_t *)r)->tail, memory_order_acquire);
    uint32_t head = atomic_load_explicit(&((au_ring_t *)r)->head, memory_order_relaxed);
    return r->size - (head - tail);
}

// Copies n bytes in at counter position head, in up to two pieces when it wraps the end.
static void copy_in(au_ring_t *r, uint32_t head, const uint8_t *src, uint32_t n)
{
    uint32_t off = head & (r->size - 1);
    uint32_t first = r->size - off;
    if (first > n) {
        first = n;
    }
    memcpy(r->buf + off, src, first);
    memcpy(r->buf, src + first, n - first);
}

// Copies n bytes out from counter position tail, in up to two pieces.
static void copy_out(const au_ring_t *r, uint32_t tail, uint8_t *dst, uint32_t n)
{
    uint32_t off = tail & (r->size - 1);
    uint32_t first = r->size - off;
    if (first > n) {
        first = n;
    }
    memcpy(dst, r->buf + off, first);
    memcpy(dst + first, r->buf, n - first);
}

uint32_t au_ring_write(au_ring_t *r, const void *src, uint32_t n)
{
    uint32_t head = atomic_load_explicit(&r->head, memory_order_relaxed);
    uint32_t tail = atomic_load_explicit(&r->tail, memory_order_acquire);
    uint32_t space = r->size - (head - tail);
    if (n > space) {
        n = space;
    }
    if (n) {
        copy_in(r, head, src, n);
        atomic_store_explicit(&r->head, head + n, memory_order_release);
    }
    return n;
}

bool au_ring_write_all(au_ring_t *r, const void *src, uint32_t n)
{
    uint32_t head = atomic_load_explicit(&r->head, memory_order_relaxed);
    uint32_t tail = atomic_load_explicit(&r->tail, memory_order_acquire);
    if (r->size - (head - tail) < n) {
        return false;
    }
    copy_in(r, head, src, n);
    atomic_store_explicit(&r->head, head + n, memory_order_release);
    return true;
}

uint32_t au_ring_read(au_ring_t *r, void *dst, uint32_t n)
{
    uint32_t tail = atomic_load_explicit(&r->tail, memory_order_relaxed);
    uint32_t head = atomic_load_explicit(&r->head, memory_order_acquire);
    uint32_t used = head - tail;
    if (n > used) {
        n = used;
    }
    if (n) {
        copy_out(r, tail, dst, n);
        atomic_store_explicit(&r->tail, tail + n, memory_order_release);
    }
    return n;
}

bool au_ring_read_all(au_ring_t *r, void *dst, uint32_t n)
{
    uint32_t tail = atomic_load_explicit(&r->tail, memory_order_relaxed);
    uint32_t head = atomic_load_explicit(&r->head, memory_order_acquire);
    if (head - tail < n) {
        return false;
    }
    copy_out(r, tail, dst, n);
    atomic_store_explicit(&r->tail, tail + n, memory_order_release);
    return true;
}

// Moves tail up to head: a consumer-side operation. audio_svc also calls it from the producer
// task, but only while the other side is stopped (e.g. the recording ring after the worker ended).
void au_ring_flush(au_ring_t *r)
{
    uint32_t head = atomic_load_explicit(&r->head, memory_order_acquire);
    atomic_store_explicit(&r->tail, head, memory_order_release);
}

// ---------------------------------------------------------------------------------------
// Byte sources
// ---------------------------------------------------------------------------------------
// au_io_t backends: file_* wrap au_port files, mem_* read from a buffer the caller keeps alive.
static long file_read(au_io_t *io, void *buf, size_t n)
{
    long got = au_fread(io->f, buf, n);
    if (got > 0) {
        io->pos += (uint64_t)got;
    }
    return got;
}

static int file_seek(au_io_t *io, uint64_t off)
{
    if (off > io->size) {
        off = io->size;
    }
    int err = au_fseek(io->f, off);
    if (err == AU_OK) {
        io->pos = off;
    }
    return err;
}

static long mem_read(au_io_t *io, void *buf, size_t n)
{
    uint64_t left = io->size - io->pos;
    if (n > left) {
        n = (size_t)left;
    }
    memcpy(buf, io->mem + io->pos, n);
    io->pos += n;
    return (long)n;
}

static int mem_seek(au_io_t *io, uint64_t off)
{
    io->pos = off > io->size ? io->size : off;
    return AU_OK;
}

int au_io_open_file(au_io_t *io, const char *vpath)
{
    memset(io, 0, sizeof(*io));
    int err = au_fopen(vpath, AU_OPEN_READ, &io->f);
    if (err != AU_OK) {
        return err;
    }
    io->size = au_fsize(io->f);
    io->read = file_read;
    io->seek = file_seek;
    return AU_OK;
}

void au_io_open_mem(au_io_t *io, const void *data, size_t len)
{
    memset(io, 0, sizeof(*io));
    io->mem = data;
    io->size = len;
    io->read = mem_read;
    io->seek = mem_seek;
}

void au_io_close(au_io_t *io)
{
    if (io && io->f) {
        au_fclose(io->f);
        io->f = NULL;
    }
}

int au_io_read_full(au_io_t *io, void *buf, size_t n)
{
    uint8_t *p = buf;
    while (n) {
        long got = io->read(io, p, n);
        if (got < 0) {
            return (int)got;
        }
        if (got == 0) {
            return AU_EOF;
        }
        p += got;
        n -= (size_t)got;
    }
    return AU_OK;
}

const char *au_err_str(int err)
{
    switch (err) {
    case AU_OK: return "ok";
    case AU_ERR_INVALID: return "invalid argument";
    case AU_ERR_NOT_FOUND: return "not found";
    case AU_ERR_IO: return "I/O error";
    case AU_ERR_NO_MEM: return "out of memory";
    case AU_ERR_FORMAT: return "unsupported or corrupt audio format";
    case AU_ERR_BUSY: return "busy";
    case AU_ERR_STATE: return "not possible now";
    case AU_ERR_NO_CARD: return "no SD card";
    case AU_ERR_FULL: return "card full or size limit";
    case AU_EOF: return "end of stream";
    default: return "error";
    }
}

// Host (Linux) port for the unit tests. Not compiled for the device.
// A folder stands in for the SD card, the monotonic clock is fake (tests advance it), the
// key/value store is in memory, and rename() refuses to replace a file, as on FAT.
// Test state below is plain globals set by the test through hs_port_posix.h; only the core's
// mutexes are real (pthread), so multi-threaded tests exercise the core's own locking.
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <unistd.h>
#include "hs_core.h"
#include "hs_port_posix.h"

// Test-controlled state (see hs_port_posix.h for the setters).
static char s_root[512] = "/tmp";
static int64_t s_now_ms = 1000;
static time_t s_wall = 0;           // 0 = real time
static bool s_card = true;
static bool s_quiet = true;
static uint8_t s_ip[4] = {192, 168, 1, 222};
static bool s_has_ip = true;
static bool s_kv_guard;

// In-memory key/value store standing in for NVS: up to KV_MAX keys, linear search.
#define KV_MAX 16
static struct { char key[16]; void *val; size_t len; } s_kv[KV_MAX];

void hs_posix_set_root(const char *dir) { snprintf(s_root, sizeof(s_root), "%s", dir); }
void hs_posix_advance_ms(int64_t ms) { s_now_ms += ms; }
void hs_posix_set_wall(time_t t) { s_wall = t; }
void hs_posix_set_card(bool present) { s_card = present; }
void hs_posix_set_ip(const uint8_t *ip) { s_has_ip = ip != NULL; if (ip) memcpy(s_ip, ip, 4); }
void hs_posix_set_verbose(bool on) { s_quiet = !on; }
void hs_posix_kv_guard(bool on) { s_kv_guard = on; }
void hs_posix_kv_clear(void)
{
    for (int i = 0; i < KV_MAX; i++) { free(s_kv[i].val); memset(&s_kv[i], 0, sizeof(s_kv[i])); }
}

// Virtual card path -> host path under s_root.
static void abs_path(const char *vpath, char *out, size_t n)
{
    snprintf(out, n, "%s%s%s", s_root, vpath[0] == '/' ? "" : "/", vpath);
}

void *hs_malloc(size_t n) { return malloc(n ? n : 1); }
void *hs_calloc(size_t n, size_t size) { return calloc(n ? n : 1, size ? size : 1); }
void *hs_realloc(void *p, size_t n) { return realloc(p, n); }
void hs_free(void *p) { free(p); }

struct hs_mutex { pthread_mutex_t m; };
hs_mutex_t *hs_mutex_create(void)
{
    hs_mutex_t *m = malloc(sizeof(*m));
    if (m) pthread_mutex_init(&m->m, NULL);
    return m;
}
void hs_mutex_lock(hs_mutex_t *m) { pthread_mutex_lock(&m->m); }
void hs_mutex_unlock(hs_mutex_t *m) { pthread_mutex_unlock(&m->m); }

// Fake monotonic clock (hs_posix_advance_ms) so throttling tests need no sleeps; wall time is
// real unless a test pins it with hs_posix_set_wall().
int64_t hs_now_ms(void) { return s_now_ms; }
time_t hs_wall_time(void) { return s_wall ? s_wall : time(NULL); }

void hs_random(void *buf, size_t n)
{
    unsigned char *p = buf;
    while (n) {
        ssize_t r = getrandom(p, n, 0);
        if (r <= 0) abort();
        p += r;
        n -= (size_t)r;
    }
}

// errno -> HS_ERR_* (missing file or folder -> NOT_FOUND, anything else -> IO).
static int map_errno(int e)
{
    return e == ENOENT || e == ENOTDIR ? HS_ERR_NOT_FOUND : HS_ERR_IO;
}

int hs_fs_stat(const char *vpath, hs_stat_t *st)
{
    if (!s_card) return HS_ERR_NO_CARD;
    char p[1024];
    abs_path(vpath, p, sizeof(p));
    struct stat sb;
    if (stat(p, &sb) != 0) return map_errno(errno);
    st->is_dir = S_ISDIR(sb.st_mode);
    st->size = (uint64_t)sb.st_size;
    st->mtime = (int64_t)sb.st_mtime;
    return HS_OK;
}

struct hs_file { FILE *f; };

// Opening a folder is NOT_FOUND, as on the device.
int hs_fs_open(const char *vpath, hs_file_t **out, uint64_t *size)
{
    if (!s_card) return HS_ERR_NO_CARD;
    char p[1024];
    abs_path(vpath, p, sizeof(p));
    struct stat sb;
    if (stat(p, &sb) != 0) return map_errno(errno);
    if (S_ISDIR(sb.st_mode)) return HS_ERR_NOT_FOUND;
    FILE *f = fopen(p, "rb");
    if (!f) return map_errno(errno);
    hs_file_t *h = malloc(sizeof(*h));
    if (!h) { fclose(f); return HS_ERR_NO_MEM; }
    h->f = f;
    *out = h;
    if (size) *size = (uint64_t)sb.st_size;
    return HS_OK;
}

long hs_fs_read(hs_file_t *f, void *buf, size_t n)
{
    size_t r = fread(buf, 1, n, f->f);
    if (r == 0 && ferror(f->f)) return -1;
    return (long)r;
}

void hs_fs_close(hs_file_t *f)
{
    if (!f) return;
    fclose(f->f);
    free(f);
}

int hs_fs_write(const char *vpath, const void *data, size_t len)
{
    if (!s_card) return HS_ERR_NO_CARD;
    char p[1024];
    abs_path(vpath, p, sizeof(p));
    int fd = open(p, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return map_errno(errno);
    const char *c = data;
    while (len) {
        ssize_t w = write(fd, c, len);
        if (w <= 0) { close(fd); return HS_ERR_IO; }
        c += w;
        len -= (size_t)w;
    }
    int r = fsync(fd);
    if (close(fd) != 0 || r != 0) return HS_ERR_IO;
    return HS_OK;
}

int hs_fs_remove(const char *vpath)
{
    if (!s_card) return HS_ERR_NO_CARD;
    char p[1024];
    abs_path(vpath, p, sizeof(p));
    return unlink(p) == 0 ? HS_OK : map_errno(errno);
}

// Refuses to replace an existing target, mimicking FAT, so the save path (write .tmp, remove,
// rename) and its recovery are tested as on the card.
int hs_fs_rename(const char *from, const char *to)
{
    if (!s_card) return HS_ERR_NO_CARD;
    char a[1024], b[1024];
    abs_path(from, a, sizeof(a));
    abs_path(to, b, sizeof(b));
    if (access(b, F_OK) == 0) return HS_ERR_IO;     // FAT: no replacing rename
    return rename(a, b) == 0 ? HS_OK : map_errno(errno);
}

// Skips "." and ".."; entries that vanish while listing are skipped.
int hs_fs_list(const char *vpath, hs_list_cb_t cb, void *arg)
{
    if (!s_card) return HS_ERR_NO_CARD;
    char p[1024];
    abs_path(vpath, p, sizeof(p));
    DIR *d = opendir(p);
    if (!d) return map_errno(errno);
    struct dirent *e;
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        char q[1300];
        snprintf(q, sizeof(q), "%s/%s", p, e->d_name);
        struct stat sb;
        if (stat(q, &sb) != 0) continue;
        if (!cb(e->d_name, S_ISDIR(sb.st_mode), arg)) break;
    }
    closedir(d);
    return HS_OK;
}

// Always grants the full size on the host.
void *hs_buf_alloc(size_t want, size_t *got)
{
    void *p = malloc(want);
    if (got) *got = p ? want : 0;
    return p;
}

void hs_buf_free(void *buf) { free(buf); }

// With the guard on, any access aborts: tests use it to prove the request path never touches
// NVS. Buffer too small: HS_ERR_INVALID.
int hs_kv_get(const char *key, void *buf, size_t *len)
{
    if (s_kv_guard) { fprintf(stderr, "kv_get(%s) on the request path\n", key); abort(); }
    for (int i = 0; i < KV_MAX; i++) {
        if (s_kv[i].val && !strcmp(s_kv[i].key, key)) {
            if (s_kv[i].len > *len) return HS_ERR_INVALID;
            memcpy(buf, s_kv[i].val, s_kv[i].len);
            *len = s_kv[i].len;
            return HS_OK;
        }
    }
    return HS_ERR_NOT_FOUND;
}

// Replaces an existing key or takes the first free slot; full store: HS_ERR_NO_MEM.
int hs_kv_set(const char *key, const void *buf, size_t len)
{
    if (s_kv_guard) { fprintf(stderr, "kv_set(%s) on the request path\n", key); abort(); }
    int slot = -1;
    for (int i = 0; i < KV_MAX; i++) {
        if (s_kv[i].val && !strcmp(s_kv[i].key, key)) { slot = i; break; }
        if (!s_kv[i].val && slot < 0) slot = i;
    }
    if (slot < 0) return HS_ERR_NO_MEM;
    void *v = malloc(len ? len : 1);
    if (!v) return HS_ERR_NO_MEM;
    memcpy(v, buf, len);
    free(s_kv[slot].val);
    snprintf(s_kv[slot].key, sizeof(s_kv[slot].key), "%s", key);
    s_kv[slot].val = v;
    s_kv[slot].len = len;
    return HS_OK;
}

void hs_net_hostname(char *out, size_t n) { snprintf(out, n, "simstation-154g"); }

bool hs_net_ipv4(uint8_t ip[4])
{
    if (s_has_ip) memcpy(ip, s_ip, 4);
    return s_has_ip;
}

// Silent unless hs_posix_set_verbose(true); writes "[http_sim E|W|I] message" to stderr.
void hs_log(int level, const char *fmt, ...)
{
    if (s_quiet) return;
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "[http_sim %c] ", "EWI"[level < 0 ? 0 : level > 2 ? 2 : level]);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
}

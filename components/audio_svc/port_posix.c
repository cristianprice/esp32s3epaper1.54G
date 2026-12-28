// Host (Linux) implementation of au_port.h for the tests in test/host/audio_svc.
// A folder (au_posix_set_root) stands in for the SD card; the clock is settable.
// Not part of the firmware build (see CMakeLists.txt): built by the host test Makefile only.
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "au_port.h"

static char s_root[512] = "/tmp/au_card";
static time_t s_wall;
static bool s_wall_valid;
static int64_t s_fake_ms = -1;

// Test hooks: card root folder, wall clock (valid = "time is set") and a fixed monotonic clock
// (ms >= 0 freezes au_now_ms(), -1 returns to the real clock).
void au_posix_set_root(const char *root) { snprintf(s_root, sizeof(s_root), "%s", root); }
void au_posix_set_wall(time_t t, bool valid) { s_wall = t; s_wall_valid = valid; }
void au_posix_set_ms(int64_t ms) { s_fake_ms = ms; }

void *au_malloc(size_t n) { return malloc(n ? n : 1); }
void *au_calloc(size_t n, size_t size) { return calloc(n ? n : 1, size ? size : 1); }
void au_free(void *p) { free(p); }

int64_t au_now_ms(void)
{
    if (s_fake_ms >= 0) {
        return s_fake_ms;
    }
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

bool au_wall_time(time_t *out)
{
    *out = s_wall;
    return s_wall_valid;
}

// Files: plain stdio; au_fsync() only flushes (no fsync), enough for the tests.
struct au_file {
    FILE *fp;
};

// Virtual card path -> path below s_root.
static void abs_path(const char *vpath, char *out, size_t len)
{
    snprintf(out, len, "%s%s%s", s_root, vpath[0] == '/' ? "" : "/", vpath);
}

int au_fopen(const char *vpath, au_open_mode_t mode, au_file_t **out)
{
    char p[1024];
    abs_path(vpath, p, sizeof(p));
    const char *m = mode == AU_OPEN_READ ? "rb" : mode == AU_OPEN_WRITE ? "wb" : "r+b";
    FILE *fp = fopen(p, m);
    if (!fp) {
        return errno == ENOENT ? AU_ERR_NOT_FOUND : AU_ERR_IO;
    }
    au_file_t *f = malloc(sizeof(*f));
    if (!f) {
        fclose(fp);
        return AU_ERR_NO_MEM;
    }
    f->fp = fp;
    *out = f;
    return AU_OK;
}

long au_fread(au_file_t *f, void *buf, size_t n)
{
    size_t r = fread(buf, 1, n, f->fp);
    if (r == 0 && ferror(f->fp)) {
        return AU_ERR_IO;
    }
    return (long)r;
}

long au_fwrite(au_file_t *f, const void *buf, size_t n)
{
    size_t r = fwrite(buf, 1, n, f->fp);
    return r == n ? (long)r : AU_ERR_IO;
}

int au_fseek(au_file_t *f, uint64_t off)
{
    return fseeko(f->fp, (off_t)off, SEEK_SET) == 0 ? AU_OK : AU_ERR_IO;
}

uint64_t au_fsize(au_file_t *f)
{
    off_t cur = ftello(f->fp);
    fseeko(f->fp, 0, SEEK_END);
    off_t end = ftello(f->fp);
    fseeko(f->fp, cur, SEEK_SET);
    return end < 0 ? 0 : (uint64_t)end;
}

int au_fsync(au_file_t *f)
{
    return fflush(f->fp) == 0 ? AU_OK : AU_ERR_IO;
}

int au_fclose(au_file_t *f)
{
    if (!f) {
        return AU_OK;
    }
    int r = fclose(f->fp);
    free(f);
    return r == 0 ? AU_OK : AU_ERR_IO;
}

bool au_fexists(const char *vpath)
{
    char p[1024];
    abs_path(vpath, p, sizeof(p));
    struct stat st;
    return stat(p, &st) == 0;
}

int au_mkdir(const char *vpath)
{
    char p[1024];
    abs_path(vpath, p, sizeof(p));
    if (mkdir(p, 0755) == 0 || errno == EEXIST) {
        return AU_OK;
    }
    return AU_ERR_IO;
}

int au_list(const char *vpath, au_list_cb_t cb, void *arg)
{
    char p[1024];
    abs_path(vpath, p, sizeof(p));
    DIR *d = opendir(p);
    if (!d) {
        return AU_ERR_NOT_FOUND;
    }
    struct dirent *e;
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) {
            continue;
        }
        char fp[1300];
        snprintf(fp, sizeof(fp), "%s/%s", p, e->d_name);
        struct stat st;
        if (stat(fp, &st) != 0) {
            continue;
        }
        if (!cb(e->d_name, S_ISDIR(st.st_mode), (uint64_t)st.st_size, arg)) {
            break;
        }
    }
    closedir(d);
    return AU_OK;
}

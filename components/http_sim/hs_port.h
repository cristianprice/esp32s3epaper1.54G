// Platform hooks of the HTTP(S) simulator core. Two implementations:
//   port_idf.c   - ESP-IDF: sd_service (SD card), FreeRTOS mutex, PSRAM, NVS, esp_random
//   port_posix.c - Linux host tests: a root folder stands in for the card, a fake clock,
//                  an in-memory key/value store.
// Paths are "virtual" card paths such as "/http/lab/routes.json" (the card root is "/").
#pragma once

#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>

#ifdef __cplusplus
extern "C" {
#endif

// Result codes shared by the port and the core (0 = OK).
enum {
    HS_OK = 0,
    HS_ERR_INVALID = -1,    // bad argument / validation failed
    HS_ERR_NOT_FOUND = -2,  // no such file, profile or route
    HS_ERR_CONFLICT = -3,   // routes.json changed on the card while edits were unsaved
    HS_ERR_IO = -4,         // read/write error
    HS_ERR_NO_MEM = -5,
    HS_ERR_STATE = -6,      // not possible now (no profile, time not set, ...)
    HS_ERR_NO_CARD = -7,    // SD card not mounted
};

// Static data that may live in PSRAM on the device (EXT_RAM_BSS_ATTR); nothing on the host.
#ifdef ESP_PLATFORM
#include "esp_attr.h"
#define HS_EXT_BSS EXT_RAM_BSS_ATTR
#else
#define HS_EXT_BSS
#endif

// ---- memory: big buffers (routes, snapshots, transfer chunks) go to PSRAM on the device ----
void *hs_malloc(size_t n);
void *hs_calloc(size_t n, size_t size);
void *hs_realloc(void *p, size_t n);
void hs_free(void *p);

// ---- locking ----
typedef struct hs_mutex hs_mutex_t;
hs_mutex_t *hs_mutex_create(void);
void hs_mutex_lock(hs_mutex_t *m);
void hs_mutex_unlock(hs_mutex_t *m);

// ---- time ----
int64_t hs_now_ms(void);       // monotonic milliseconds
time_t hs_wall_time(void);     // UTC seconds (NTP/RTC on the device)
void hs_random(void *buf, size_t n);

// ---- files ----
typedef struct {
    bool is_dir;
    uint64_t size;
    int64_t mtime;             // seconds; FAT has 2 s resolution
} hs_stat_t;
int hs_fs_stat(const char *vpath, hs_stat_t *st);    // HS_OK, HS_ERR_NOT_FOUND, HS_ERR_NO_CARD, HS_ERR_IO
typedef struct hs_file hs_file_t;
int hs_fs_open(const char *vpath, hs_file_t **f, uint64_t *size);  // read only
long hs_fs_read(hs_file_t *f, void *buf, size_t n);  // bytes (0 = end), < 0 error
void hs_fs_close(hs_file_t *f);
// Creates or truncates vpath, writes data, syncs it to the card and closes it.
int hs_fs_write(const char *vpath, const void *data, size_t len);
int hs_fs_remove(const char *vpath);
int hs_fs_rename(const char *from, const char *to);  // may fail if `to` exists (FAT)
// Calls cb for each entry of a folder; cb returns false to stop.
typedef bool (*hs_list_cb_t)(const char *name, bool is_dir, void *arg);
int hs_fs_list(const char *vpath, hs_list_cb_t cb, void *arg);
// Transfer buffer (PSRAM, DMA-friendly on the device). Tries `want`, may return less.
void *hs_buf_alloc(size_t want, size_t *got);
void hs_buf_free(void *buf);

// ---- persistent key/value store (NVS namespace "http_sim" on the device) ----
int hs_kv_get(const char *key, void *buf, size_t *len);   // *len: in = capacity, out = size
int hs_kv_set(const char *key, const void *buf, size_t len);

// ---- network identity for the generated certificate ----
void hs_net_hostname(char *out, size_t n);   // "simstation-154g"
bool hs_net_ipv4(uint8_t ip[4]);             // false if no address yet

// ---- logging: level 0 error, 1 warning, 2 info ----
void hs_log(int level, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

#ifdef __cplusplus
}
#endif

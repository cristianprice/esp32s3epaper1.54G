// Platform hooks of the audio core. Two implementations:
//   port_idf.c   - ESP-IDF: sd_service (SD card), PSRAM (heap_caps), esp_timer, time()
//   port_posix.c - Linux host tests: a root folder stands in for the card, malloc, a settable
//                  clock.
// Paths are "virtual" card paths such as "/recordings/rec-20261221-154000.wav".
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>

#ifdef __cplusplus
extern "C" {
#endif

// Result codes shared by the port and the core (0 = OK).
enum {
    AU_OK = 0,
    AU_ERR_INVALID = -1,     // bad argument
    AU_ERR_NOT_FOUND = -2,   // no such file
    AU_ERR_IO = -3,          // read/write error
    AU_ERR_NO_MEM = -4,
    AU_ERR_FORMAT = -5,      // not a supported WAV/MP3 stream
    AU_ERR_BUSY = -6,        // file locked / codec busy
    AU_ERR_STATE = -7,       // not possible in the current state
    AU_ERR_NO_CARD = -8,     // SD card not mounted
    AU_ERR_FULL = -9,        // card full or size limit reached
    AU_EOF = 1,              // end of stream (not an error)
};
const char *au_err_str(int err);

// ---- memory: every sizeable buffer (rings, decoder state, file chunks) is PSRAM on the device ----
void *au_malloc(size_t n);
void *au_calloc(size_t n, size_t size);
void au_free(void *p);

// ---- time ----
int64_t au_now_ms(void);           // monotonic milliseconds
// Wall clock (UTC seconds). Returns false while the time is not set (no RTC, no SNTP yet).
bool au_wall_time(time_t *out);

// ---- files ----
typedef struct au_file au_file_t;
typedef enum {
    AU_OPEN_READ,
    AU_OPEN_WRITE,       // create or truncate
    AU_OPEN_RW,          // existing file, read and write, no truncation (header repair)
} au_open_mode_t;
int au_fopen(const char *vpath, au_open_mode_t mode, au_file_t **out);
long au_fread(au_file_t *f, void *buf, size_t n);          // bytes (0 = end), < 0 error
long au_fwrite(au_file_t *f, const void *buf, size_t n);   // bytes, < 0 error (AU_ERR_FULL)
int au_fseek(au_file_t *f, uint64_t off);
uint64_t au_fsize(au_file_t *f);
int au_fsync(au_file_t *f);
int au_fclose(au_file_t *f);                               // NULL is ignored
bool au_fexists(const char *vpath);
int au_mkdir(const char *vpath);                           // AU_OK also when it exists
// Calls cb for every entry of a folder; cb returns false to stop.
typedef bool (*au_list_cb_t)(const char *name, bool is_dir, uint64_t size, void *arg);
int au_list(const char *vpath, au_list_cb_t cb, void *arg);

#ifdef __cplusplus
}
#endif

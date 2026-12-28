// SD card service: SDMMC host, 1-bit bus, FATFS with long names, mounted at /sdcard. The pins
// come from board.h (BOARD_SD_*): e-paper board CLK 39, CMD 41, D0 40; ESP32-S3-GEEK CLK 36,
// CMD 35, D0 37 on a slot wired for SPI, with D3 (GPIO34) held high (BOARD_SD_HOLD_D3).
// Every user of the card (REST, MCP, FTP, display, audio, simulators) goes through
// these functions, so all of them see the same files and the same path rules.
//
// Paths: callers pass "virtual" paths relative to the card root, such as "/images/a.png",
// "images/a.png" or "/" (all the same). sd_path_normalize() turns them into "/a/b" form:
// repeated and trailing slashes and "." components are dropped; "..", backslashes, ':',
// control characters and the FAT-invalid characters *?"<>| are rejected
// (ESP_ERR_INVALID_ARG). Nothing can reach outside /sdcard.
//
// Locking: one mutex serialises mount state changes with metadata operations, opens and closes.
// sd_read()/sd_write() do not take it; FATFS locks the volume per call (FF_FS_REENTRANT), never
// for a whole transfer, so a 100 MB upload does not stall a listing.
//
// Busy files: sd_file_lock() marks a file in use (a recording in progress, the image on the
// screen). Deleting, renaming or overwriting it, or deleting/renaming a folder that contains
// it, fails with ESP_ERR_INVALID_STATE ("file busy") until sd_file_unlock(). Reading works.
//
// Card presence: there is no card-detect pin. A background task checks a mounted card every
// 2 s (CMD13) and tries to mount every 3 s when none is mounted, so a card inserted later is
// picked up. Listeners registered with sd_service_on_event() hear about inserts and removals.
//
// Errors (esp_err_t, text from sd_err_str()):
//   ESP_ERR_INVALID_ARG       bad path or argument
//   ESP_ERR_NOT_FOUND         no such file or folder
//   ESP_ERR_INVALID_STATE     file busy (locked)
//   ESP_ERR_NOT_ALLOWED       already exists / folder not empty / is a folder or a file
//   ESP_ERR_INVALID_RESPONSE  no card mounted
//   ESP_ERR_INVALID_SIZE      card full
//   ESP_FAIL                  I/O error
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>
#include <time.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define SD_MOUNT_POINT   "/sdcard"
#define SD_VPATH_MAX     256      // virtual path incl. NUL
#define SD_ABS_MAX       (SD_VPATH_MAX + 8)
#define SD_NAME_MAX      256
#define SD_MAX_FILES     12       // open files at once (all users)
#define SD_LOCKS_MAX     8

typedef struct {
    bool present;            // a card answered and is mounted
    bool mounted;
    char type[8];            // "SDSC", "SDHC", "SDXC", "MMC"
    char fs[8];              // "FAT12", "FAT16", "FAT32"
    char name[8];            // CID product name
    int mfg_id, oem_id, revision;
    uint32_t serial;
    int mfg_year, mfg_month;
    uint64_t capacity_bytes; // from the CSD
    uint64_t total_bytes;    // file system size
    uint64_t free_bytes;     // cached, see free_valid
    bool free_valid;
    int sector_size;
    int freq_khz;
    int bus_width;
    uint32_t mounts;         // successful mounts since boot
    int64_t last_change_us;  // esp_timer time of the last insert/remove (0 = none since boot)
    char last_error[48];     // why the last mount failed ("" if it worked)
} sd_info_t;

typedef struct {
    char name[SD_NAME_MAX];
    bool dir;
    uint64_t size;
    time_t mtime;            // epoch seconds (FAT keeps local time; converted with the TZ)
} sd_entry_t;

typedef enum {
    SD_EVENT_INSERTED,       // mounted (at boot, on demand or by the probe)
    SD_EVENT_REMOVED,        // card gone or unmounted
} sd_event_t;
typedef void (*sd_event_cb_t)(sd_event_t event, void *arg);

// Creates the mutexes, tries a first mount (no card is not an error) and starts the probe task.
// Call once from app_main before any other sd_* function; later calls return ESP_OK.
esp_err_t sd_service_start(void);
// Registers an insert/remove listener. Callbacks run in the probe task or in the task that called
// sd_mount()/sd_unmount(), outside the card mutex, so they may call sd_* functions; keep them short.
esp_err_t sd_service_on_event(sd_event_cb_t cb, void *arg);   // up to 8 listeners

// Mounts now (blocking: initialises the card under the card mutex) and ends a held unmount.
esp_err_t sd_mount(void);     // ESP_OK if mounted (already or now)
// ESP_ERR_INVALID_STATE while files are open. After an unmount on request the card stays
// unmounted until sd_mount() or until it is taken out (the next card inserted is mounted).
esp_err_t sd_unmount(void);
bool sd_is_mounted(void);     // lock-free snapshot: mounted and still answering
// Copies the card state; refreshes the free space first once it has been counted (cheap then).
void sd_get_info(sd_info_t *out);
const char *sd_err_str(esp_err_t err);

// "a//b/./c/" -> "/a/b/c"; out has SD_VPATH_MAX bytes.
esp_err_t sd_path_normalize(const char *in, char *out, size_t len);
// Joins a base virtual path and a (relative or absolute) argument, as FTP CWD does:
// "/a" + "b" = "/a/b", "/a" + "/c" = "/c". Then normalises.
esp_err_t sd_path_join(const char *base, const char *arg, char *out, size_t len);
// Virtual path -> "/sdcard/..." (normalised). For code that must use stdio itself.
esp_err_t sd_path_abs(const char *vpath, char *out, size_t len);

// ---- metadata ----
esp_err_t sd_stat(const char *vpath, sd_entry_t *out);    // name is the last component
// Calls cb for every entry of a folder (not "." or ".."); cb returns false to stop.
typedef bool (*sd_list_cb_t)(const sd_entry_t *e, void *arg);
esp_err_t sd_list(const char *vpath, sd_list_cb_t cb, void *arg);
esp_err_t sd_mkdir(const char *vpath, bool parents);      // ESP_ERR_NOT_ALLOWED if it exists
esp_err_t sd_rmdir(const char *vpath);                    // empty folders only
esp_err_t sd_remove(const char *vpath);                   // files only
esp_err_t sd_delete(const char *vpath);                   // file or empty folder
esp_err_t sd_rename(const char *from, const char *to);    // fails if `to` exists

// ---- file I/O (FATFS files; any task, no shared state between handles) ----
typedef struct sd_file sd_file_t;
typedef enum {
    SD_OPEN_READ,
    SD_OPEN_WRITE,           // create or truncate
    SD_OPEN_APPEND,          // create, append
    SD_OPEN_WRITE_AT,        // create, no truncation; sd_seek() to the start offset (FTP REST)
} sd_open_mode_t;
// Write modes fail with ESP_ERR_INVALID_STATE on a busy (locked) file: a service that locks
// its own file (a recorder) opens it first and locks it afterwards. While any file is open
// the card is not unmounted.
esp_err_t sd_open(const char *vpath, sd_open_mode_t mode, sd_file_t **out);
// Bytes done (may be short only at end of file for reads), or -1 with *err set if err != NULL
// (ESP_ERR_INVALID_SIZE = card full, ESP_ERR_INVALID_RESPONSE = card gone, ESP_FAIL = I/O).
ssize_t sd_read(sd_file_t *f, void *buf, size_t len, esp_err_t *err);
ssize_t sd_write(sd_file_t *f, const void *buf, size_t len, esp_err_t *err);
esp_err_t sd_seek(sd_file_t *f, uint64_t offset);
uint64_t sd_size(sd_file_t *f);
// Preallocates a contiguous area for a write of known size (faster writes); best effort.
void sd_reserve(sd_file_t *f, uint64_t size);
esp_err_t sd_sync(sd_file_t *f);
esp_err_t sd_close(sd_file_t *f);   // flushes; NULL is ignored

// Transfer buffer for sd_read()/sd_write(): PSRAM, cache-line aligned (the SDMMC driver
// bounces it through a small internal DMA buffer). Tries `want` bytes, then smaller.
// Free with sd_buf_free().
void *sd_buf_alloc(size_t want, size_t *got);
void sd_buf_free(void *buf);

// ---- busy locks ----
esp_err_t sd_file_lock(const char *vpath, const char *owner);  // ESP_ERR_INVALID_STATE if locked
void sd_file_unlock(const char *vpath);
// true if vpath is locked, or is a folder containing a locked file. *owner if not NULL.
bool sd_file_busy(const char *vpath, const char **owner);

// ---- write hooks (sd_hooks.c) ----
// fn(abs_path, true) runs before and fn(abs_path, false) after every write-mode open..close,
// delete and rename of a path under `prefix` (a folder such as "/snmp", case-insensitive),
// in the caller's task, outside the card mutex. abs_path is "/sdcard/...". Up to 2 hooks.
typedef void (*sd_write_hook_t)(const char *abs_path, bool begin, void *arg);
esp_err_t sd_service_set_write_hook(const char *prefix, sd_write_hook_t fn, void *arg);
// Brackets for a sequence of operations on one file (they nest per path, so the hooks see a
// single begin/end). true if a hook covers the path; sd_write_end() must follow either way.
bool sd_write_begin(const char *vpath);
void sd_write_end(const char *vpath);

#ifdef __cplusplus
}
#endif

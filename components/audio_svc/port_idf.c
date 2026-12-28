// ESP-IDF implementation of au_port.h: sd_service for files, PSRAM for big buffers.
//
// File I/O on PSRAM buffers goes through a small internal DMA staging buffer of our own
// (STAGE_LEN, while an audio file is open). Without it, sd_service would allocate its shared
// 16 KB internal bounce buffer for every recording or playback: a recording then cost 26 KB of
// internal RAM instead of about 14 KB, and each new 16 KB block split the largest free block
// further (65 KB -> 35 KB after two recordings). Audio needs at most ~190 KB/s, far below what
// 4 KB card commands give.
//
// Callers: only the audio_io worker opens files (play, record, repair); au_malloc() is also used
// by the audio task, the API callers and libhelix (its malloc/free are redirected here by
// CMakeLists.txt). s_stage_mtx guards s_stage and s_open.
//
// Per board: this file is compiled on every board, but on boards without audio (BOARD_HAS_AUDIO
// 0, the GEEK) nothing references it, so the linker drops it.
#include <string.h>
#include <time.h>
#include "au_port.h"
#include "esp_heap_caps.h"
#include "esp_memory_utils.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "sd_service.h"

#define STAGE_LEN 4096

static SemaphoreHandle_t s_stage_mtx;     // created at the first open
static uint8_t *s_stage;                  // internal DMA, while an audio file is open
static int s_open;                        // audio files open (guarded by s_stage_mtx)

#define TIME_VALID_EPOCH 1704067200   // 2024-01-01: earlier = clock not set (RTC/SNTP)

// PSRAM first (rings, decoder state, file chunks), internal RAM only as a fallback.
void *au_malloc(size_t n)
{
    void *p = heap_caps_malloc(n ? n : 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return p ? p : heap_caps_malloc(n ? n : 1, MALLOC_CAP_8BIT);
}

void *au_calloc(size_t n, size_t size)
{
    void *p = heap_caps_calloc(n ? n : 1, size ? size : 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return p ? p : heap_caps_calloc(n ? n : 1, size ? size : 1, MALLOC_CAP_8BIT);
}

void au_free(void *p)
{
    heap_caps_free(p);
}

int64_t au_now_ms(void)
{
    return esp_timer_get_time() / 1000;
}

// Time is valid once the RTC or SNTP has set it past TIME_VALID_EPOCH (recording names).
bool au_wall_time(time_t *out)
{
    *out = time(NULL);
    return *out >= TIME_VALID_EPOCH;
}

// sd_service esp_err_t -> AU_* (ESP_ERR_INVALID_RESPONSE = no card, INVALID_SIZE = card full).
static int map_err(esp_err_t e)
{
    switch (e) {
    case ESP_OK: return AU_OK;
    case ESP_ERR_INVALID_ARG: return AU_ERR_INVALID;
    case ESP_ERR_NOT_FOUND: return AU_ERR_NOT_FOUND;
    case ESP_ERR_INVALID_STATE: return AU_ERR_BUSY;
    case ESP_ERR_INVALID_RESPONSE: return AU_ERR_NO_CARD;
    case ESP_ERR_INVALID_SIZE: return AU_ERR_FULL;
    case ESP_ERR_NO_MEM: return AU_ERR_NO_MEM;
    case ESP_ERR_NOT_ALLOWED: return AU_ERR_INVALID;
    default: return AU_ERR_IO;
    }
}

struct au_file;   // an sd_file_t in disguise

int au_fopen(const char *vpath, au_open_mode_t mode, au_file_t **out)
{
    sd_open_mode_t m = mode == AU_OPEN_READ ? SD_OPEN_READ : mode == AU_OPEN_WRITE ? SD_OPEN_WRITE : SD_OPEN_WRITE_AT;
    if (mode == AU_OPEN_RW) {
        sd_entry_t e;
        esp_err_t err = sd_stat(vpath, &e);   // WRITE_AT would create a missing file
        if (err != ESP_OK) {
            return map_err(err);
        }
    }
    sd_file_t *f = NULL;
    esp_err_t err = sd_open(vpath, m, &f);
    if (err != ESP_OK) {
        return map_err(err);
    }
    if (s_stage_mtx == NULL) {             // created once, race-safe even with several opener tasks
        static portMUX_TYPE mux = portMUX_INITIALIZER_UNLOCKED;
        static StaticSemaphore_t mtx_buf;
        taskENTER_CRITICAL(&mux);
        if (s_stage_mtx == NULL) {
            s_stage_mtx = xSemaphoreCreateMutexStatic(&mtx_buf);
        }
        taskEXIT_CRITICAL(&mux);
    }
    xSemaphoreTake(s_stage_mtx, portMAX_DELAY);
    s_open++;
    xSemaphoreGive(s_stage_mtx);
    *out = (au_file_t *)f;
    return AU_OK;
}

// Takes the staging buffer for one PSRAM transfer; NULL (straight through) for internal
// buffers or when it cannot be allocated (sd_service then bounces it).
static uint8_t *stage_take(const void *buf)
{
    if (esp_ptr_internal(buf)) {
        return NULL;
    }
    xSemaphoreTake(s_stage_mtx, portMAX_DELAY);
    if (s_stage == NULL) {
        s_stage = heap_caps_aligned_alloc(4, STAGE_LEN, MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
    }
    if (s_stage == NULL) {
        xSemaphoreGive(s_stage_mtx);
    }
    return s_stage;
}

// Reads through the staging buffer in STAGE_LEN pieces when buf is in PSRAM; a short read
// means end of file. Holds s_stage_mtx for the whole call.
long au_fread(au_file_t *f, void *buf, size_t n)
{
    esp_err_t err = ESP_OK;
    uint8_t *st = stage_take(buf);
    if (st == NULL) {
        ssize_t r = sd_read((sd_file_t *)f, buf, n, &err);
        return r < 0 ? map_err(err) : (long)r;
    }
    size_t done = 0;
    while (done < n) {
        const size_t want = n - done < STAGE_LEN ? n - done : STAGE_LEN;
        ssize_t r = sd_read((sd_file_t *)f, st, want, &err);
        if (r < 0) {
            xSemaphoreGive(s_stage_mtx);
            return done ? (long)done : map_err(err);
        }
        memcpy((uint8_t *)buf + done, st, (size_t)r);
        done += (size_t)r;
        if ((size_t)r < want) {
            break;      // end of file
        }
    }
    xSemaphoreGive(s_stage_mtx);
    return (long)done;
}

// Same staging as au_fread(); a short count means the card is full.
long au_fwrite(au_file_t *f, const void *buf, size_t n)
{
    esp_err_t err = ESP_OK;
    uint8_t *st = stage_take(buf);
    if (st == NULL) {
        ssize_t r = sd_write((sd_file_t *)f, buf, n, &err);
        return r < 0 ? map_err(err) : (long)r;
    }
    size_t done = 0;
    while (done < n) {
        const size_t len = n - done < STAGE_LEN ? n - done : STAGE_LEN;
        memcpy(st, (const uint8_t *)buf + done, len);
        ssize_t r = sd_write((sd_file_t *)f, st, len, &err);
        if (r < 0) {
            xSemaphoreGive(s_stage_mtx);
            return map_err(err);
        }
        done += (size_t)r;
        if ((size_t)r < len) {
            break;      // card full
        }
    }
    xSemaphoreGive(s_stage_mtx);
    return (long)done;
}

int au_fseek(au_file_t *f, uint64_t off)
{
    return map_err(sd_seek((sd_file_t *)f, off));
}

uint64_t au_fsize(au_file_t *f)
{
    return sd_size((sd_file_t *)f);
}

int au_fsync(au_file_t *f)
{
    return map_err(sd_sync((sd_file_t *)f));
}

// Frees the staging buffer when the last audio file closes (internal RAM back to the heap).
int au_fclose(au_file_t *f)
{
    if (f == NULL) {
        return AU_OK;
    }
    const int err = map_err(sd_close((sd_file_t *)f));
    xSemaphoreTake(s_stage_mtx, portMAX_DELAY);
    if (--s_open == 0) {
        heap_caps_free(s_stage);
        s_stage = NULL;
    }
    xSemaphoreGive(s_stage_mtx);
    return err;
}

bool au_fexists(const char *vpath)
{
    sd_entry_t e;
    return sd_stat(vpath, &e) == ESP_OK;
}

// sd_mkdir() answers ESP_ERR_NOT_ALLOWED when the folder already exists: that is success here.
int au_mkdir(const char *vpath)
{
    esp_err_t err = sd_mkdir(vpath, true);
    return err == ESP_ERR_NOT_ALLOWED ? AU_OK : map_err(err);
}

typedef struct {
    au_list_cb_t cb;
    void *arg;
} list_ctx_t;

static bool list_tramp(const sd_entry_t *e, void *arg)
{
    list_ctx_t *c = arg;
    return c->cb(e->name, e->dir, e->size, c->arg);
}

int au_list(const char *vpath, au_list_cb_t cb, void *arg)
{
    list_ctx_t c = { cb, arg };
    return map_err(sd_list(vpath, list_tramp, &c));
}

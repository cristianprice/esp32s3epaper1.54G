// ESP-IDF implementation of au_port.h: sd_service for files, PSRAM for big buffers.
#include <string.h>
#include <time.h>
#include "au_port.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "sd_service.h"

#define TIME_VALID_EPOCH 1704067200   // 2024-01-01: earlier = clock not set (RTC/SNTP)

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

bool au_wall_time(time_t *out)
{
    *out = time(NULL);
    return *out >= TIME_VALID_EPOCH;
}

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
    *out = (au_file_t *)f;
    return AU_OK;
}

long au_fread(au_file_t *f, void *buf, size_t n)
{
    esp_err_t err = ESP_OK;
    ssize_t r = sd_read((sd_file_t *)f, buf, n, &err);
    return r < 0 ? map_err(err) : (long)r;
}

long au_fwrite(au_file_t *f, const void *buf, size_t n)
{
    esp_err_t err = ESP_OK;
    ssize_t r = sd_write((sd_file_t *)f, buf, n, &err);
    return r < 0 ? map_err(err) : (long)r;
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

int au_fclose(au_file_t *f)
{
    return f ? map_err(sd_close((sd_file_t *)f)) : AU_OK;
}

bool au_fexists(const char *vpath)
{
    sd_entry_t e;
    return sd_stat(vpath, &e) == ESP_OK;
}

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

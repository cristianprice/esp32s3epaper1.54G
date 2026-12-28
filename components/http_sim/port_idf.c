// ESP-IDF port of the HTTP(S) simulator core: SD card through sd_service, PSRAM buffers,
// FreeRTOS mutexes, NVS namespace "http_sim", esp_netif for the certificate SANs.
// Implements hs_port.h. File access goes through sd_service (virtual paths, "/" = card root),
// which does its own locking, so these functions may be called from any task. hs_kv_* (NVS)
// must only be called from tasks with an internal-RAM stack.
#include "board.h"
#include <stdio.h>
#include <string.h>
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_memory_utils.h"
#include "esp_netif.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "nvs.h"
#include "sd_service.h"
#include "hs_core.h"

static const char *TAG = "http_sim";
#define NVS_NS "http_sim"

// Allocators: PSRAM first, internal heap as a fallback. Zero-size requests are rounded up to 1
// byte so a successful call never returns NULL.
void *hs_malloc(size_t n)
{
    void *p = heap_caps_malloc(n ? n : 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return p ? p : malloc(n ? n : 1);
}

void *hs_calloc(size_t n, size_t size)
{
    void *p = heap_caps_calloc(n ? n : 1, size ? size : 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return p ? p : calloc(n ? n : 1, size ? size : 1);
}

void *hs_realloc(void *p, size_t n)
{
    void *q = heap_caps_realloc(p, n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return q ? q : realloc(p, n);
}

void hs_free(void *p)
{
    free(p);   // heap_caps memory is freed with free()
}

// hs_mutex_t is an opaque alias of a FreeRTOS mutex (not recursive; lock waits forever).
hs_mutex_t *hs_mutex_create(void)
{
    return (hs_mutex_t *)xSemaphoreCreateMutex();
}

void hs_mutex_lock(hs_mutex_t *m)
{
    xSemaphoreTake((SemaphoreHandle_t)m, portMAX_DELAY);
}

void hs_mutex_unlock(hs_mutex_t *m)
{
    xSemaphoreGive((SemaphoreHandle_t)m);
}

// Monotonic time since boot.
int64_t hs_now_ms(void)
{
    return esp_timer_get_time() / 1000;
}

// System time (set by NTP or the RTC); hs_time_valid() decides whether it is usable.
time_t hs_wall_time(void)
{
    return time(NULL);
}

// Hardware RNG (esp_fill_random); used for key generation and certificate serials.
void hs_random(void *buf, size_t n)
{
    esp_fill_random(buf, n);
}

// sd_service esp_err_t -> HS_ERR_*. ESP_ERR_INVALID_RESPONSE is treated as the card being
// unavailable.
static int map_err(esp_err_t e)
{
    switch (e) {
    case ESP_OK: return HS_OK;
    case ESP_ERR_NOT_FOUND:
    case ESP_ERR_INVALID_ARG: return HS_ERR_NOT_FOUND;   // a path sd_service refuses cannot exist
    case ESP_ERR_INVALID_RESPONSE: return HS_ERR_NO_CARD;
    case ESP_ERR_NO_MEM: return HS_ERR_NO_MEM;
    default: return HS_ERR_IO;
    }
}

// The card root "/" is reported as a folder without asking sd_service.
int hs_fs_stat(const char *vpath, hs_stat_t *st)
{
    if (!sd_is_mounted()) return HS_ERR_NO_CARD;
    if (!strcmp(vpath, "/")) {
        st->is_dir = true;
        st->size = 0;
        st->mtime = 0;
        return HS_OK;
    }
    sd_entry_t e;
    esp_err_t err = sd_stat(vpath, &e);
    if (err != ESP_OK) return map_err(err);
    st->is_dir = e.dir;
    st->size = e.size;
    st->mtime = (int64_t)e.mtime;
    return HS_OK;
}

// Wrapper around an sd_service file handle (small, internal heap).
struct hs_file {
    sd_file_t *f;
};

int hs_fs_open(const char *vpath, hs_file_t **out, uint64_t *size)
{
    sd_file_t *f;
    esp_err_t err = sd_open(vpath, SD_OPEN_READ, &f);
    if (err != ESP_OK) return map_err(err);
    hs_file_t *h = malloc(sizeof(*h));
    if (!h) {
        sd_close(f);
        return HS_ERR_NO_MEM;
    }
    h->f = f;
    *out = h;
    if (size) *size = sd_size(f);
    return HS_OK;
}

// Small reads into PSRAM (routes.json, PEM files: read_all reads in HS_SMALL_READ pieces) go
// through a short-lived internal buffer, so they do not make sd_service allocate its 16 KB
// internal DMA bounce buffer. Body streaming (8 KB chunks) uses the bounce buffer.
#define HS_SMALL_READ 4096
long hs_fs_read(hs_file_t *f, void *buf, size_t n)
{
    if (n <= HS_SMALL_READ && !esp_ptr_internal(buf)) {
        void *tmp = heap_caps_malloc(n ? n : 1, MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
        if (tmp) {
            const ssize_t r = sd_read(f->f, tmp, n, NULL);
            if (r > 0) memcpy(buf, tmp, (size_t)r);
            heap_caps_free(tmp);
            return (long)r;
        }
    }
    return (long)sd_read(f->f, buf, n, NULL);
}

void hs_fs_close(hs_file_t *f)
{
    if (!f) return;
    sd_close(f->f);
    free(f);
}

// Create/truncate, write, fsync and close; the first error wins (used for routes.json.tmp).
int hs_fs_write(const char *vpath, const void *data, size_t len)
{
    sd_file_t *f;
    esp_err_t err = sd_open(vpath, SD_OPEN_WRITE, &f);
    if (err != ESP_OK) return map_err(err);
    esp_err_t werr = ESP_OK;
    if (len && sd_write(f, data, len, &werr) != (ssize_t)len && werr == ESP_OK) werr = ESP_FAIL;
    if (werr == ESP_OK) werr = sd_sync(f);
    esp_err_t cerr = sd_close(f);
    if (werr == ESP_OK) werr = cerr;
    return map_err(werr);
}

int hs_fs_remove(const char *vpath)
{
    return map_err(sd_remove(vpath));
}

int hs_fs_rename(const char *from, const char *to)
{
    return map_err(sd_rename(from, to));
}

// Adapts sd_list's callback (sd_entry_t) to the port's hs_list_cb_t.
typedef struct {
    hs_list_cb_t cb;
    void *arg;
} list_ctx_t;

static bool list_cb(const sd_entry_t *e, void *arg)
{
    list_ctx_t *c = arg;
    return c->cb(e->name, e->dir, c->arg);
}

int hs_fs_list(const char *vpath, hs_list_cb_t cb, void *arg)
{
    list_ctx_t c = {cb, arg};
    return map_err(sd_list(vpath, list_cb, &c));
}

// Body transfer buffers come from sd_service (PSRAM, sized for its DMA path).
void *hs_buf_alloc(size_t want, size_t *got)
{
    return sd_buf_alloc(want, got);
}

void hs_buf_free(void *buf)
{
    sd_buf_free(buf);
}

// NVS: the caller's task must have its stack in internal RAM (flash writes disable the cache).
int hs_kv_get(const char *key, void *buf, size_t *len)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) return HS_ERR_NOT_FOUND;
    esp_err_t err = nvs_get_blob(h, key, buf, len);
    nvs_close(h);
    if (err == ESP_ERR_NVS_NOT_FOUND) return HS_ERR_NOT_FOUND;
    return err == ESP_OK ? HS_OK : HS_ERR_IO;
}

int hs_kv_set(const char *key, const void *buf, size_t len)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) return HS_ERR_IO;
    esp_err_t err = nvs_set_blob(h, key, buf, len);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err == ESP_OK ? HS_OK : HS_ERR_IO;
}

// The interface whose hostname/IP go into the device certificate: the station if it is up
// with an address, else the soft-AP if up, else the station handle (may have no IP yet).
static esp_netif_t *netif_up(void)
{
    static const char *const keys[] = {"WIFI_STA_DEF", "WIFI_AP_DEF"};
    for (size_t i = 0; i < sizeof(keys) / sizeof(*keys); i++) {
        esp_netif_t *n = esp_netif_get_handle_from_ifkey(keys[i]);
        esp_netif_ip_info_t ip;
        // The soft-AP netif keeps its static 192.168.4.1 while the AP is off: only count
        // interfaces that are up.
        if (n && esp_netif_is_netif_up(n) && esp_netif_get_ip_info(n, &ip) == ESP_OK && ip.ip.addr) return n;
    }
    return esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
}

void hs_net_hostname(char *out, size_t n)
{
    const char *h = NULL;
    esp_netif_t *nif = netif_up();
    if (!nif || esp_netif_get_hostname(nif, &h) != ESP_OK || !h || !*h) h = BOARD_HOSTNAME;
    snprintf(out, n, "%s", h);
}

bool hs_net_ipv4(uint8_t ip[4])
{
    esp_netif_t *nif = netif_up();
    esp_netif_ip_info_t info;
    if (!nif || esp_netif_get_ip_info(nif, &info) != ESP_OK || !info.ip.addr) return false;
    memcpy(ip, &info.ip.addr, 4);   // network byte order: first octet first
    return true;
}

// Port logging: level 0 -> error, 1 -> warning, 2+ -> info. Messages cut at 255 characters.
void hs_log(int level, const char *fmt, ...)
{
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (level <= 0) ESP_LOGE(TAG, "%s", buf);
    else if (level == 1) ESP_LOGW(TAG, "%s", buf);
    else ESP_LOGI(TAG, "%s", buf);
}

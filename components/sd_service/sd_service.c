// SD card service (API and rules in sd_service.h): mount/unmount, path normalisation, busy
// locks, metadata operations and FATFS file I/O for every user of the card.
//
// Tasks and locking:
// - s_mtx (recursive) guards the mount state (s_card, s_info, s_open) and is taken per
//   metadata call and per open/close; reads and writes of an open file do not take it (FATFS
//   locks the volume itself, FF_FS_REENTRANT).
// - s_lock_mux (spinlock) guards the busy-lock table; short_path() runs before it is taken.
// - s_bounce_mtx guards the shared internal DMA bounce buffer.
// - The "sd_probe" task (PSRAM stack) checks the card every 2 s, auto-mounts every 3 s and
//   computes the free space after a mount. Event listeners run outside s_mtx.
//
// Memory: FIL objects and transfer buffers are in PSRAM (XFER_CAPS) by default; only the 16 KB
// bounce buffer is internal DMA RAM, and only while files are open.
//
// Boards: the bus is the SDMMC host in 1-bit mode on both boards, pins from board.h
// (BOARD_SD_CLK/CMD/D0). On the GEEK the TF slot is wired for SPI, so BOARD_SD_HOLD_D3 drives
// D3 (the SPI chip select line) high and enables the internal pull-ups; see bus_config().
#include "sd_service.h"

#include <stdio.h>
#include <string.h>
#include <strings.h>
#include "board.h"
#include "diskio_impl.h"
#include "diskio_sdmmc.h"
#include "driver/sdmmc_host.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_memory_utils.h"
#include "esp_timer.h"
#include "esp_vfs_fat.h"
#include "ff.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "freertos/idf_additions.h"
#include "sdmmc_cmd.h"

static const char *TAG = "sd";

#define PROBE_MOUNTED_MS   2000
#define PROBE_UNMOUNTED_MS 3000
#define LISTENERS_MAX      8
// Transfer buffers and FIL objects: PSRAM (default, PSRAM-first rule) or internal DMA RAM.
// The SDMMC driver bounces non-DMA-capable buffers through its own small internal buffer.
#ifndef SD_XFER_BUF_INTERNAL
#define SD_XFER_BUF_INTERNAL 0
#endif
#if SD_XFER_BUF_INTERNAL
#define XFER_CAPS (MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA)
#else
#define XFER_CAPS (MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)
#endif

struct sd_file {
    FIL fil;
    bool write;
    char *hook_path;   // write hook covers this file: sd_write_end() at close (sd_hooks.c)
};
char *sd_hook_path_dup(const char *vpath);

static SemaphoreHandle_t s_mtx;           // recursive: mount state, metadata ops
static sdmmc_card_t *s_card;              // non-NULL while mounted
static char s_drv[4];                     // FATFS drive prefix, "0:"
static volatile bool s_gone;              // card stopped answering while files were open
static int s_open;                        // open files (guarded by s_mtx)
static sd_info_t s_info;                  // guarded by s_mtx
static struct { sd_event_cb_t cb; void *arg; } s_listeners[LISTENERS_MAX];
// PSRAM: task context only, under s_lock_mux (the mux itself stays internal).
EXT_RAM_BSS_ATTR static struct { char path[SD_VPATH_MAX]; const char *owner; } s_locks[SD_LOCKS_MAX];
static portMUX_TYPE s_lock_mux = portMUX_INITIALIZER_UNLOCKED;
static TaskHandle_t s_probe_task;
static bool s_held_unmounted;            // unmounted on request: no auto-mount until the card is swapped
static volatile bool s_shutdown;          // power-off: no new opens, I/O fails, no remount
#define BOUNCE_LEN (16 * 1024)
// Internal DMA bounce for PSRAM transfer buffers: allocated by the first read or write of a
// PSRAM buffer while files are open, freed when the last file closes, so it costs no internal
// RAM at idle, nor for files only read into internal buffers (small config files).
static uint8_t *s_bounce;
static SemaphoreHandle_t s_bounce_mtx;

#define LOCK()   xSemaphoreTakeRecursive(s_mtx, portMAX_DELAY)
#define UNLOCK() xSemaphoreGiveRecursive(s_mtx)

static const char *STD_DIRS[] = { "/images", "/recordings", "/snmp", "/http" };

// ---- errors ----

// Fixed English text for the esp_err_t codes this service returns (REST/MCP/FTP messages).
const char *sd_err_str(esp_err_t err)
{
    switch (err) {
    case ESP_OK: return "ok";
    case ESP_ERR_INVALID_ARG: return "invalid path";
    case ESP_ERR_NOT_FOUND: return "no such file or folder";
    case ESP_ERR_INVALID_STATE: return "file busy";
    case ESP_ERR_NOT_ALLOWED: return "already exists, not empty, or wrong type";
    case ESP_ERR_INVALID_RESPONSE: return "no SD card mounted";
    case ESP_ERR_INVALID_SIZE: return "SD card full";
    case ESP_ERR_NO_MEM: return "out of memory";
    default: return "SD card I/O error";
    }
}

// FATFS result -> the esp_err_t codes documented in sd_service.h.
static esp_err_t fr_err(FRESULT fr)
{
    switch (fr) {
    case FR_OK: return ESP_OK;
    case FR_NO_FILE:
    case FR_NO_PATH: return ESP_ERR_NOT_FOUND;
    case FR_INVALID_NAME: return ESP_ERR_INVALID_ARG;
    case FR_EXIST:
    case FR_DENIED: return ESP_ERR_NOT_ALLOWED;
    case FR_LOCKED: return ESP_ERR_INVALID_STATE;
    case FR_NOT_ENOUGH_CORE: return ESP_ERR_NO_MEM;
    case FR_NOT_READY:
    case FR_INVALID_DRIVE:
    case FR_NOT_ENABLED:
    case FR_NO_FILESYSTEM: return ESP_ERR_INVALID_RESPONSE;
    default: return ESP_FAIL;
    }
}

// ---- paths ----

// Control characters, backslash, ':' (drive prefix) and the FAT-invalid characters.
static bool bad_char(char c)
{
    return (unsigned char)c < 0x20 || c == 0x7f || strchr("\\:*?\"<>|", c) != NULL;
}

// Normalises `in` into out ("/a/b"). With allow_up, ".." pops a component (and fails above
// the root); without it, ".." is rejected.
static esp_err_t normalize(const char *in, char *out, size_t len, bool allow_up)
{
    if (in == NULL || out == NULL || len < 2) {
        return ESP_ERR_INVALID_ARG;
    }
    size_t o = 0;
    out[o++] = '/';
    out[o] = '\0';
    const char *p = in;
    while (*p) {
        while (*p == '/') {
            p++;
        }
        if (*p == '\0') {
            break;
        }
        const char *s = p;
        while (*p && *p != '/') {
            p++;
        }
        const size_t n = (size_t)(p - s);
        if (n == 1 && s[0] == '.') {
            continue;
        }
        if (n == 2 && s[0] == '.' && s[1] == '.') {
            if (!allow_up || o == 1) {
                return ESP_ERR_INVALID_ARG;
            }
            while (o > 1 && out[o - 1] != '/') {
                o--;
            }
            if (o > 1) {
                o--;  // drop the separator too
            }
            out[o] = '\0';
            continue;
        }
        bool only_dots = true;
        for (size_t i = 0; i < n; i++) {
            if (bad_char(s[i])) {
                return ESP_ERR_INVALID_ARG;
            }
            if (s[i] != '.' && s[i] != ' ') {
                only_dots = false;
            }
        }
        // FAT strips trailing dots and spaces, so "a." would silently become "a".
        if (only_dots || n >= SD_NAME_MAX || s[n - 1] == '.' || s[n - 1] == ' ') {
            return ESP_ERR_INVALID_ARG;
        }
        if (o > 1) {
            out[o++] = '/';
        }
        if (o + n + 1 > len) {
            return ESP_ERR_INVALID_ARG;
        }
        memcpy(out + o, s, n);
        o += n;
        out[o] = '\0';
    }
    return ESP_OK;
}

esp_err_t sd_path_normalize(const char *in, char *out, size_t len)
{
    return normalize(in, out, len, false);
}

esp_err_t sd_path_join(const char *base, const char *arg, char *out, size_t len)
{
    if (arg == NULL || arg[0] == '\0') {
        return normalize(base ? base : "/", out, len, true);
    }
    if (arg[0] == '/') {
        return normalize(arg, out, len, true);
    }
    char tmp[SD_VPATH_MAX * 2];
    if (snprintf(tmp, sizeof tmp, "%s/%s", base ? base : "/", arg) >= (int)sizeof tmp) {
        return ESP_ERR_INVALID_ARG;
    }
    return normalize(tmp, out, len, true);
}

esp_err_t sd_path_abs(const char *vpath, char *out, size_t len)
{
    char v[SD_VPATH_MAX];
    esp_err_t err = normalize(vpath, v, sizeof v, false);
    if (err != ESP_OK) {
        return err;
    }
    if (snprintf(out, len, "%s%s", SD_MOUNT_POINT, strcmp(v, "/") == 0 ? "" : v) >= (int)len) {
        return ESP_ERR_INVALID_ARG;
    }
    return ESP_OK;
}

// Virtual path -> FATFS path "0:/a/b" (also checks the card is mounted). Caller holds LOCK.
static esp_err_t ff_path(const char *vpath, char *out, size_t len, char *norm)
{
    char v[SD_VPATH_MAX];
    esp_err_t err = normalize(vpath, v, sizeof v, false);
    if (err != ESP_OK) {
        return err;
    }
    if (s_card == NULL || s_gone || s_shutdown) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    if (norm) {
        strcpy(norm, v);
    }
    return snprintf(out, len, "%s%s", s_drv, v) < (int)len ? ESP_OK : ESP_ERR_INVALID_ARG;
}

// ---- busy locks ----
//
// FATFS accepts a file's 8.3 alias ("/images/MISSIN~1.PNG") as well as its long name
// ("/images/missing_test_image.png"), and reports the 8.3 name when the alias was used, so
// the long name cannot be recovered from an alias. Locks are therefore also compared in their
// 8.3 form, which is the same whichever names a path uses: each existing component becomes
// its stored short name. s_lock_short (PSRAM) keeps that form for each lock ("" when the card
// was not mounted at lock time).

static char (*s_lock_short)[SD_VPATH_MAX];
static int s_lock_count;                    // guarded by s_lock_mux

// 8.3 form of the normalised path v into out (SD_VPATH_MAX); false when the card is not
// mounted. Components that do not exist are kept as given. Takes LOCK.
static bool short_path(const char *v, char *out)
{
    if (s_mtx == NULL) {
        return false;
    }
    LOCK();
    if (s_card == NULL || s_gone || s_shutdown) {
        UNLOCK();
        return false;
    }
    if (strcmp(v, "/") == 0) {
        UNLOCK();
        strcpy(out, "/");
        return true;
    }
    FILINFO *fi = heap_caps_malloc(sizeof *fi + SD_ABS_MAX, MALLOC_CAP_SPIRAM);
    if (fi == NULL) {
        UNLOCK();
        return false;
    }
    char *ff = (char *)(fi + 1);
    size_t ol = 0;
    bool ok = true;
    out[0] = '\0';
    for (const char *c = v; *c == '/';) {
        const char *e = strchr(c + 1, '/');
        const size_t n = e ? (size_t)(e - c - 1) : strlen(c + 1);
        // The prefix as given: any mix of long and short names resolves.
        snprintf(ff, SD_ABS_MAX, "%s%.*s", s_drv, (int)(c + 1 + n - v), v);
        const char *name = c + 1;
        size_t nl = n;
        if (f_stat(ff, fi) == FR_OK) {
            // Long name used: altname is the 8.3 name. 8.3 name used: fname is.
            name = fi->altname[0] ? fi->altname : fi->fname;
            nl = strlen(name);
        }
        if (ol + 1 + nl >= SD_VPATH_MAX) {
            ok = false;
            break;
        }
        out[ol++] = '/';
        memcpy(out + ol, name, nl);
        ol += nl;
        out[ol] = '\0';
        if (e == NULL) {
            break;
        }
        c = e;
    }
    heap_caps_free(fi);
    UNLOCK();
    return ok;
}

// true if the locked path is v or lies under folder v ("/" matches every lock).
static bool lock_matches(const char *locked, const char *v)
{
    if (strcmp(v, "/") == 0) {
        return locked[0] != '\0';
    }
    const size_t n = strlen(v);
    return strncasecmp(locked, v, n) == 0 && (locked[n] == '\0' || locked[n] == '/');
}

static bool any_locks(void)
{
    portENTER_CRITICAL(&s_lock_mux);
    const bool any = s_lock_count > 0;
    portEXIT_CRITICAL(&s_lock_mux);
    return any;
}

bool sd_file_busy(const char *vpath, const char **owner)
{
    char v[SD_VPATH_MAX], sv[SD_VPATH_MAX];
    if (!any_locks() || normalize(vpath, v, sizeof v, false) != ESP_OK) {
        return false;
    }
    const bool have_s = s_lock_short != NULL && short_path(v, sv);
    bool busy = false;
    portENTER_CRITICAL(&s_lock_mux);
    for (int i = 0; i < SD_LOCKS_MAX && !busy; i++) {
        if (s_locks[i].path[0] &&
            (lock_matches(s_locks[i].path, v) ||
             (have_s && s_lock_short[i][0] && lock_matches(s_lock_short[i], sv)))) {
            busy = true;
            if (owner) {
                *owner = s_locks[i].owner;
            }
        }
    }
    portEXIT_CRITICAL(&s_lock_mux);
    return busy;
}

// Takes a free slot of s_locks; a path already locked under its long or 8.3 name fails with
// ESP_ERR_INVALID_STATE. owner must be a static string (it is kept by pointer).
esp_err_t sd_file_lock(const char *vpath, const char *owner)
{
    char v[SD_VPATH_MAX], sv[SD_VPATH_MAX];
    esp_err_t err = normalize(vpath, v, sizeof v, false);
    if (err != ESP_OK || strcmp(v, "/") == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    const bool have_s = s_lock_short != NULL && short_path(v, sv);
    err = ESP_ERR_NO_MEM;
    portENTER_CRITICAL(&s_lock_mux);
    int free_slot = -1;
    for (int i = 0; i < SD_LOCKS_MAX; i++) {
        if (s_locks[i].path[0] == '\0') {
            if (free_slot < 0) {
                free_slot = i;
            }
        } else if (strcasecmp(s_locks[i].path, v) == 0 ||
                   (have_s && s_lock_short[i][0] && strcasecmp(s_lock_short[i], sv) == 0)) {
            err = ESP_ERR_INVALID_STATE;
            free_slot = -1;
            break;
        }
    }
    if (free_slot >= 0) {
        strcpy(s_locks[free_slot].path, v);
        s_locks[free_slot].owner = owner ? owner : "?";
        if (s_lock_short) {
            strcpy(s_lock_short[free_slot], have_s ? sv : "");
        }
        s_lock_count++;
        err = ESP_OK;
    }
    portEXIT_CRITICAL(&s_lock_mux);
    return err;
}

void sd_file_unlock(const char *vpath)
{
    char v[SD_VPATH_MAX], sv[SD_VPATH_MAX];
    if (normalize(vpath, v, sizeof v, false) != ESP_OK) {
        return;
    }
    const bool have_s = s_lock_short != NULL && short_path(v, sv);
    portENTER_CRITICAL(&s_lock_mux);
    for (int i = 0; i < SD_LOCKS_MAX; i++) {
        if (s_locks[i].path[0] &&
            (strcasecmp(s_locks[i].path, v) == 0 ||
             (have_s && s_lock_short[i][0] && strcasecmp(s_lock_short[i], sv) == 0))) {
            s_locks[i].path[0] = '\0';
            s_lock_count--;
        }
    }
    portEXIT_CRITICAL(&s_lock_mux);
}

// ---- events ----

esp_err_t sd_service_on_event(sd_event_cb_t cb, void *arg)
{
    for (int i = 0; i < LISTENERS_MAX; i++) {
        if (s_listeners[i].cb == NULL) {
            s_listeners[i].arg = arg;
            s_listeners[i].cb = cb;
            return ESP_OK;
        }
    }
    return ESP_ERR_NO_MEM;
}

// Calls every listener in the caller's task; callers never hold s_mtx here.
static void notify(sd_event_t ev)
{
    for (int i = 0; i < LISTENERS_MAX; i++) {
        if (s_listeners[i].cb) {
            s_listeners[i].cb(ev, s_listeners[i].arg);
        }
    }
}

// ---- mount ----

// Silences the SDMMC driver tags while probing, so an empty slot does not log an error every
// few seconds; restores them to WARN afterwards.
static void quiet_logs(bool quiet)
{
    static const char *tags[] = { "sdmmc_common", "sdmmc_init", "sdmmc_cmd", "sdmmc_req", "sdmmc_sd",
                                  "sdmmc_io", "vfs_fat_sdmmc", "sdmmc_periph", "diskio_sdmmc" };
    for (size_t i = 0; i < sizeof tags / sizeof tags[0]; i++) {
        esp_log_level_set(tags[i], quiet ? ESP_LOG_NONE : ESP_LOG_WARN);
    }
}

// Card identity and bus details for sd_get_info(), from the CID/CSD read at mount. LOCK held.
static void fill_card_info(void)
{
    sd_info_t *in = &s_info;
    const sdmmc_card_t *c = s_card;
    in->capacity_bytes = (uint64_t)c->csd.capacity * c->csd.sector_size;
    if (c->is_mmc) {
        strcpy(in->type, "MMC");
    } else if (c->ocr & SD_OCR_SDHC_CAP) {
        strcpy(in->type, in->capacity_bytes > 32ULL * 1024 * 1024 * 1024 ? "SDXC" : "SDHC");
    } else {
        strcpy(in->type, "SDSC");
    }
    memcpy(in->name, c->cid.name, sizeof in->name);
    in->name[sizeof in->name - 1] = '\0';
    in->mfg_id = c->cid.mfg_id;
    in->oem_id = c->cid.oem_id;
    in->revision = c->cid.revision;
    in->serial = (uint32_t)c->cid.serial;
    in->mfg_year = 2000 + ((c->cid.date >> 4) & 0xff);
    in->mfg_month = c->cid.date & 0xf;
    in->sector_size = c->csd.sector_size;
    in->freq_khz = c->real_freq_khz ? c->real_freq_khz : c->max_freq_khz;
    in->bus_width = c->log_bus_width == 0 ? 1 : (1 << c->log_bus_width);
}

// Creates the folders the services expect (images, recordings, SNMP and HTTP simulator data).
static void make_std_dirs(void)
{
    for (size_t i = 0; i < sizeof STD_DIRS / sizeof STD_DIRS[0]; i++) {
        char p[24];
        snprintf(p, sizeof p, "%s%s", s_drv, STD_DIRS[i]);
        FRESULT fr = f_mkdir(p);
        if (fr == FR_OK) {
            ESP_LOGI(TAG, "created %s", STD_DIRS[i]);
        } else if (fr != FR_EXIST) {
            ESP_LOGW(TAG, "mkdir %s: FRESULT %d", STD_DIRS[i], fr);
        }
    }
}

// SDMMC host and slot settings for this board (pins from board.h). Called before each mount or
// presence check, so the GEEK's D3 line is driven high again every time.
static void bus_config(sdmmc_host_t *host_out, sdmmc_slot_config_t *slot_out)
{
    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    host.max_freq_khz = SDMMC_FREQ_HIGHSPEED;  // 40 MHz, as Waveshare's 04_SD_Card
    sdmmc_slot_config_t slot = SDMMC_SLOT_CONFIG_DEFAULT();
    slot.width = 1;
    slot.clk = BOARD_SD_CLK;
    slot.cmd = BOARD_SD_CMD;
    slot.d0 = BOARD_SD_D0;
    // 1-bit bus: D1..D3 unused. The defaults name GPIO4/12/13, which are the VBAT ADC and the
    // e-paper SPI on the e-paper board (GPIO12 is the LCD clock on the GEEK).
    slot.d1 = GPIO_NUM_NC;
    slot.d2 = GPIO_NUM_NC;
    slot.d3 = GPIO_NUM_NC;
    slot.cd = SDMMC_SLOT_NO_CD;
    slot.wp = SDMMC_SLOT_NO_WP;
#if BOARD_SD_HOLD_D3
    slot.flags |= SDMMC_SLOT_FLAG_INTERNAL_PULLUP;
    // 1-bit SD mode on a slot wired for SPI (ESP32-S3-GEEK): DAT3 is the SPI chip select line.
    // Held high, the card stays in SD mode (low at CMD0 would select SPI mode).
    const gpio_config_t d3 = { .pin_bit_mask = 1ULL << BOARD_SD_D3, .mode = GPIO_MODE_OUTPUT,
                               .pull_up_en = GPIO_PULLUP_ENABLE };
    gpio_config(&d3);
    gpio_set_level(BOARD_SD_D3, 1);
#endif
    *host_out = host;
    *slot_out = slot;
}

// Card answering on the bus, without mounting it (used while held unmounted). LOCK held.
static bool card_present(void)
{
    sdmmc_host_t host;
    sdmmc_slot_config_t slot;
    bus_config(&host, &slot);
    quiet_logs(true);
    bool present = false;
    if (sdmmc_host_init() == ESP_OK) {
        if (sdmmc_host_init_slot(host.slot, &slot) == ESP_OK) {
            sdmmc_card_t *c = heap_caps_calloc(1, sizeof *c, MALLOC_CAP_INTERNAL);
            present = c && sdmmc_card_init(&host, c) == ESP_OK;
            heap_caps_free(c);
            sdmmc_host_deinit_slot(host.slot);
        }
        sdmmc_host_deinit();
    }
    quiet_logs(false);
    return present;
}

// Caller holds LOCK.
static esp_err_t do_mount(bool quiet)
{
    if (s_card != NULL) {
        return ESP_OK;
    }
    sdmmc_host_t host;
    sdmmc_slot_config_t slot;
    bus_config(&host, &slot);
    const esp_vfs_fat_sdmmc_mount_config_t mc = {
        .format_if_mount_failed = false,  // never format a card on its own
        .max_files = SD_MAX_FILES,
        .allocation_unit_size = 0,
    };
    if (quiet) {
        quiet_logs(true);
    }
    sdmmc_card_t *card = NULL;
    esp_err_t err = esp_vfs_fat_sdmmc_mount(SD_MOUNT_POINT, &host, &slot, &mc, &card);
    if (quiet) {
        quiet_logs(false);
    }
    if (err != ESP_OK) {
        snprintf(s_info.last_error, sizeof s_info.last_error, "%s", err == ESP_FAIL ? "no FAT file system (exFAT?)"
                 : err == ESP_ERR_TIMEOUT || err == ESP_ERR_INVALID_RESPONSE || err == ESP_ERR_INVALID_CRC
                     ? "no card" : esp_err_to_name(err));
        return err == ESP_FAIL ? ESP_FAIL : ESP_ERR_INVALID_RESPONSE;
    }
    s_card = card;
    s_gone = false;
    snprintf(s_drv, sizeof s_drv, "%u:", (unsigned)ff_diskio_get_pdrv_card(card));
    memset(&s_info, 0, offsetof(sd_info_t, mounts));
    s_info.last_error[0] = '\0';
    s_info.present = s_info.mounted = true;
    s_info.mounts++;
    s_info.last_change_us = esp_timer_get_time();
    fill_card_info();
    make_std_dirs();
    ESP_LOGI(TAG, "mounted %s %s %.1f GB, %d kHz, %d-bit, drive %s", s_info.type, s_info.name,
             s_info.capacity_bytes / 1e9, s_info.freq_khz, s_info.bus_width, s_drv);
    if (s_probe_task) {
        xTaskNotifyGive(s_probe_task);  // compute free space in the background
    }
    return ESP_OK;
}

// Caller holds LOCK.
static esp_err_t do_unmount(void)
{
    if (s_card == NULL) {
        return ESP_OK;
    }
    if (s_open > 0) {
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t err = esp_vfs_fat_sdcard_unmount(SD_MOUNT_POINT, s_card);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "unmount: %s", esp_err_to_name(err));
    }
    s_card = NULL;
    s_gone = false;
    s_info.present = s_info.mounted = false;
    s_info.free_valid = false;
    s_info.last_change_us = esp_timer_get_time();
    ESP_LOGI(TAG, "unmounted");
    return ESP_OK;
}

esp_err_t sd_mount(void)
{
    LOCK();
    const bool was = s_card != NULL;
    s_held_unmounted = false;
    esp_err_t err = do_mount(false);
    UNLOCK();
    if (err == ESP_OK && !was) {
        notify(SD_EVENT_INSERTED);
    }
    return err;
}

esp_err_t sd_unmount(void)
{
    LOCK();
    const bool was = s_card != NULL;
    esp_err_t err = do_unmount();
    if (err == ESP_OK) {
        s_held_unmounted = true;
        snprintf(s_info.last_error, sizeof s_info.last_error, "unmounted on request");
    }
    UNLOCK();
    if (err == ESP_OK && was) {
        notify(SD_EVENT_REMOVED);
    }
    return err;
}

bool sd_is_mounted(void)
{
    return s_card != NULL && !s_gone;
}

// Refreshes total/free bytes and the FAT type with f_getfree(). The first call after a mount
// may scan the whole FAT (slow on big cards), hence the probe task does it.
static void update_free(void)
{
    LOCK();
    if (s_card != NULL && !s_gone) {
        DWORD nclst = 0;
        FATFS *fs = NULL;
        char root[4];
        strcpy(root, s_drv);
        FRESULT fr = f_getfree(root, &nclst, &fs);
        if (fr == FR_OK && fs != NULL) {
#if FF_MAX_SS != FF_MIN_SS
            const uint64_t clst = (uint64_t)fs->csize * fs->ssize;
#else
            const uint64_t clst = (uint64_t)fs->csize * FF_MAX_SS;
#endif
            s_info.total_bytes = (uint64_t)(fs->n_fatent - 2) * clst;
            s_info.free_bytes = (uint64_t)nclst * clst;
            s_info.free_valid = true;
            strcpy(s_info.fs, fs->fs_type == FS_FAT12 ? "FAT12" : fs->fs_type == FS_FAT16 ? "FAT16" : "FAT32");
        }
    }
    UNLOCK();
}

void sd_get_info(sd_info_t *out)
{
    // Once FATFS knows the free cluster count it keeps it up to date, so this is cheap;
    // the first (possibly slow) count after a mount runs in the probe task.
    if (s_info.free_valid) {
        update_free();
    }
    LOCK();
    *out = s_info;
    out->present = out->mounted = s_card != NULL && !s_gone;
    UNLOCK();
}

// ---- probe task ----

// Background card watcher ("sd_probe" task). Mounted: CMD13 (sdmmc_get_status) every 2 s; two
// failures in a row mark the card gone and unmount it once no file is open. Unmounted: tries a
// quiet mount every 3 s, or while held unmounted only checks whether the card was taken out.
// A task notification (sent after a mount) makes it count the free space instead.
static void probe_task(void *arg)
{
    (void)arg;
    int failures = 0;
    for (;;) {
        const bool mounted = s_card != NULL;
        // A notification (mount just happened) computes the free space at once.
        if (ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(mounted ? PROBE_MOUNTED_MS : PROBE_UNMOUNTED_MS))) {
            const int64_t t0 = esp_timer_get_time();
            update_free();
            ESP_LOGI(TAG, "%s, %.1f MB free of %.1f MB (counted in %lld ms)", s_info.fs,
                     s_info.free_bytes / 1048576.0, s_info.total_bytes / 1048576.0,
                     (esp_timer_get_time() - t0) / 1000);
            continue;
        }
        sd_event_t ev = SD_EVENT_INSERTED;
        bool fire = false;
        LOCK();
        if (s_card != NULL) {
            quiet_logs(true);
            esp_err_t err = sdmmc_get_status(s_card);
            quiet_logs(false);
            failures = err == ESP_OK ? 0 : failures + 1;
            if (failures >= 2) {
                if (!s_gone) {
                    ESP_LOGW(TAG, "card not answering (%s): removed", esp_err_to_name(err));
                    s_gone = true;
                    s_info.last_change_us = esp_timer_get_time();
                    ev = SD_EVENT_REMOVED;
                    fire = true;
                }
                if (s_open == 0) {
                    do_unmount();
                    snprintf(s_info.last_error, sizeof s_info.last_error, "card removed");
                    failures = 0;
                }
            }
        } else if (s_held_unmounted || s_shutdown) {
            if (s_shutdown) {
                UNLOCK();
                continue;
            }
            // Stay unmounted while the same card sits in the slot; once it is gone, the
            // next card inserted is mounted again automatically.
            if (!card_present()) {
                s_held_unmounted = false;
                snprintf(s_info.last_error, sizeof s_info.last_error, "no card");
                ESP_LOGI(TAG, "card removed after unmount; auto-mount resumes");
            }
        } else if (do_mount(true) == ESP_OK) {
            ESP_LOGI(TAG, "card inserted");
            fire = true;
        }
        UNLOCK();
        if (fire) {
            notify(ev);
        }
    }
}

// Power-off: refuse new opens and make running transfers fail, give their owners up to 5 s
// to close (f_close flushes each file), then unmount. The probe no longer remounts.
static void shutdown_hook(void *arg)
{
    (void)arg;
    s_shutdown = true;
    for (int i = 0; i < 50 && s_open > 0; i++) {
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    LOCK();
    if (s_card != NULL) {
        if (s_open > 0) {
            ESP_LOGW(TAG, "shutdown with %d file(s) still open: not unmounting", s_open);
        } else {
            do_unmount();
        }
    }
    UNLOCK();
}

esp_err_t sd_service_start(void)
{
    if (s_mtx != NULL) {
        return ESP_OK;
    }
    s_mtx = xSemaphoreCreateRecursiveMutex();
    s_lock_short = heap_caps_calloc(SD_LOCKS_MAX, SD_VPATH_MAX, MALLOC_CAP_SPIRAM);
    s_bounce_mtx = xSemaphoreCreateMutex();
    if (s_mtx == NULL || s_bounce_mtx == NULL) {
        return ESP_ERR_NO_MEM;
    }
    LOCK();
    esp_err_t err = do_mount(false);
    UNLOCK();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "no card mounted at boot (%s); probing every %d s", s_info.last_error, PROBE_UNMOUNTED_MS / 1000);
    }
    board_shutdown_register("sd card", shutdown_hook, NULL);
    // PSRAM stack: the probe only talks to the card (SDMMC), never to flash or NVS.
    if (xTaskCreatePinnedToCoreWithCaps(probe_task, "sd_probe", 3584, NULL, 2, &s_probe_task, tskNO_AFFINITY,
                                        MALLOC_CAP_SPIRAM) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    if (s_card != NULL) {
        xTaskNotifyGive(s_probe_task);
    }
    return ESP_OK;
}

// ---- metadata ----

// FAT date/time fields (local time, 2 s resolution, years from 1980) -> epoch seconds.
static time_t fat_time(WORD fdate, WORD ftime)
{
    struct tm tm = {
        .tm_year = ((fdate >> 9) & 0x7f) + 80,
        .tm_mon = ((fdate >> 5) & 0xf) - 1,
        .tm_mday = fdate & 0x1f,
        .tm_hour = (ftime >> 11) & 0x1f,
        .tm_min = (ftime >> 5) & 0x3f,
        .tm_sec = (ftime & 0x1f) * 2,
        .tm_isdst = -1,
    };
    return mktime(&tm);
}

static void entry_from(const FILINFO *fi, sd_entry_t *e)
{
    strlcpy(e->name, fi->fname, sizeof e->name);
    e->dir = (fi->fattrib & AM_DIR) != 0;
    e->size = e->dir ? 0 : (uint64_t)fi->fsize;
    e->mtime = fat_time(fi->fdate, fi->ftime);
}

esp_err_t sd_stat(const char *vpath, sd_entry_t *out)
{
    char p[SD_ABS_MAX], v[SD_VPATH_MAX];
    LOCK();
    esp_err_t err = ff_path(vpath, p, sizeof p, v);
    if (err == ESP_OK) {
        if (strcmp(v, "/") == 0) {
            memset(out, 0, sizeof *out);
            strcpy(out->name, "/");
            out->dir = true;
        } else {
            FILINFO fi;
            err = fr_err(f_stat(p, &fi));
            if (err == ESP_OK) {
                entry_from(&fi, out);
            }
        }
    }
    UNLOCK();
    return err;
}

esp_err_t sd_list(const char *vpath, sd_list_cb_t cb, void *arg)
{
    char p[SD_ABS_MAX];
    LOCK();
    esp_err_t err = ff_path(vpath, p, sizeof p, NULL);
    if (err != ESP_OK) {
        UNLOCK();
        return err;
    }
    FF_DIR *dir = heap_caps_malloc(sizeof(FF_DIR), MALLOC_CAP_SPIRAM);
    FILINFO *fi = heap_caps_malloc(sizeof(FILINFO), MALLOC_CAP_SPIRAM);
    sd_entry_t *e = heap_caps_malloc(sizeof(sd_entry_t), MALLOC_CAP_SPIRAM);
    if (dir == NULL || fi == NULL || e == NULL) {
        err = ESP_ERR_NO_MEM;
    } else {
        FRESULT fr = f_opendir(dir, p);
        if (fr == FR_NO_PATH || fr == FR_NO_FILE) {
            // Distinguish "a file" from "nothing there".
            FILINFO st;
            fr = f_stat(p, &st) == FR_OK ? FR_DENIED : FR_NO_PATH;
        }
        err = fr_err(fr);
        if (fr == FR_OK) {
            for (;;) {
                fr = f_readdir(dir, fi);
                if (fr != FR_OK) {
                    err = fr_err(fr);
                    break;
                }
                if (fi->fname[0] == '\0') {
                    break;
                }
                entry_from(fi, e);
                if (!cb(e, arg)) {
                    break;
                }
            }
            f_closedir(dir);
        }
    }
    heap_caps_free(dir);
    heap_caps_free(fi);
    heap_caps_free(e);
    UNLOCK();
    return err;
}

esp_err_t sd_mkdir(const char *vpath, bool parents)
{
    char p[SD_ABS_MAX], v[SD_VPATH_MAX];
    LOCK();
    esp_err_t err = ff_path(vpath, p, sizeof p, v);
    if (err == ESP_OK && strcmp(v, "/") == 0) {
        err = ESP_ERR_NOT_ALLOWED;
    }
    if (err == ESP_OK && parents) {
        // Create each missing ancestor: "0:/a", "0:/a/b", ...
        const size_t base = strlen(s_drv);
        for (char *q = p + base + 1; err == ESP_OK && (q = strchr(q, '/')) != NULL; q++) {
            *q = '\0';
            FRESULT fr = f_mkdir(p);
            *q = '/';
            if (fr != FR_OK && fr != FR_EXIST) {
                err = fr_err(fr);
            }
        }
    }
    if (err == ESP_OK) {
        err = fr_err(f_mkdir(p));
    }
    UNLOCK();
    return err;
}

static esp_err_t unlink_checked(const char *vpath, int want)  // want: 0 file, 1 dir, -1 any
{
    char p[SD_ABS_MAX], v[SD_VPATH_MAX];
    const bool hook = sd_write_begin(vpath);
    LOCK();
    esp_err_t err = ff_path(vpath, p, sizeof p, v);
    if (err == ESP_OK && strcmp(v, "/") == 0) {
        err = ESP_ERR_NOT_ALLOWED;
    }
    if (err == ESP_OK && sd_file_busy(v, NULL)) {
        err = ESP_ERR_INVALID_STATE;
    }
    FILINFO fi;
    if (err == ESP_OK) {
        err = fr_err(f_stat(p, &fi));
    }
    if (err == ESP_OK && want >= 0 && ((fi.fattrib & AM_DIR) != 0) != (want == 1)) {
        err = ESP_ERR_NOT_ALLOWED;
    }
    if (err == ESP_OK) {
        err = fr_err(f_unlink(p));
    }
    UNLOCK();
    if (hook) {
        sd_write_end(vpath);
    }
    return err;
}

esp_err_t sd_rmdir(const char *vpath)  { return unlink_checked(vpath, 1); }
esp_err_t sd_remove(const char *vpath) { return unlink_checked(vpath, 0); }
esp_err_t sd_delete(const char *vpath) { return unlink_checked(vpath, -1); }

esp_err_t sd_rename(const char *from, const char *to)
{
    char pf[SD_ABS_MAX], pt[SD_ABS_MAX], vf[SD_VPATH_MAX], vt[SD_VPATH_MAX];
    const bool hook_from = sd_write_begin(from), hook_to = sd_write_begin(to);
    LOCK();
    esp_err_t err = ff_path(from, pf, sizeof pf, vf);
    if (err == ESP_OK) {
        err = ff_path(to, pt, sizeof pt, vt);
    }
    if (err == ESP_OK && (strcmp(vf, "/") == 0 || strcmp(vt, "/") == 0)) {
        err = ESP_ERR_NOT_ALLOWED;
    }
    if (err == ESP_OK && (sd_file_busy(vf, NULL) || sd_file_busy(vt, NULL))) {
        err = ESP_ERR_INVALID_STATE;
    }
    // Moving a folder into itself would detach it from the tree.
    const size_t n = strlen(vf);
    if (err == ESP_OK && strncasecmp(vt, vf, n) == 0 && vt[n] == '/') {
        err = ESP_ERR_INVALID_ARG;
    }
    if (err == ESP_OK) {
        err = fr_err(f_rename(pf, pt));
    }
    UNLOCK();
    if (hook_from) {
        sd_write_end(from);
    }
    if (hook_to) {
        sd_write_end(to);
    }
    return err;
}

// ---- file I/O ----

// Write modes run the write hook's begin before the card mutex is taken; the matching end runs
// at sd_close() (hook_path), or here at once if the open fails.
esp_err_t sd_open(const char *vpath, sd_open_mode_t mode, sd_file_t **out)
{
    *out = NULL;
    char p[SD_ABS_MAX], v[SD_VPATH_MAX];
    BYTE fm;
    switch (mode) {
    case SD_OPEN_READ: fm = FA_READ; break;
    case SD_OPEN_WRITE: fm = FA_WRITE | FA_CREATE_ALWAYS; break;
    case SD_OPEN_APPEND: fm = FA_WRITE | FA_OPEN_APPEND; break;
    case SD_OPEN_WRITE_AT: fm = FA_WRITE | FA_OPEN_ALWAYS; break;
    default: return ESP_ERR_INVALID_ARG;
    }
    const bool hook = mode != SD_OPEN_READ && sd_write_begin(vpath);
    LOCK();
    esp_err_t err = ff_path(vpath, p, sizeof p, v);
    if (err == ESP_OK && strcmp(v, "/") == 0) {
        err = ESP_ERR_NOT_ALLOWED;
    }
    if (err == ESP_OK && mode != SD_OPEN_READ && sd_file_busy(v, NULL)) {
        err = ESP_ERR_INVALID_STATE;
    }
    sd_file_t *f = NULL;
    if (err == ESP_OK) {
        // FIL holds a 512 B sector buffer for partial-sector I/O.
        f = heap_caps_aligned_calloc(64, 1, sizeof *f, XFER_CAPS);
        err = f ? ESP_OK : ESP_ERR_NO_MEM;
    }
    if (err == ESP_OK) {
        FRESULT fr = f_open(&f->fil, p, fm);
        if (fr == FR_NO_FILE && mode == SD_OPEN_READ) {
            FILINFO st;
            fr = f_stat(p, &st) == FR_OK ? FR_DENIED : FR_NO_FILE;  // a folder
        }
        err = fr_err(fr);
    }
    if (err == ESP_OK) {
        f->write = mode != SD_OPEN_READ;
        s_open++;
        *out = f;
    } else {
        heap_caps_free(f);
    }
    UNLOCK();
    if (hook && err == ESP_OK) {
        f->hook_path = sd_hook_path_dup(vpath);
    }
    if (hook && (err != ESP_OK || f->hook_path == NULL)) {
        sd_write_end(vpath);
    }
    return err;
}

static bool io_failed(FRESULT fr, esp_err_t *err)
{
    if (fr != FR_OK && err) {
        *err = fr_err(fr);
    }
    return fr != FR_OK;
}

// PSRAM buffers go through the shared internal DMA bounce buffer in BOUNCE_LEN pieces, one
// card command per piece (the SDMMC driver's own bounce path uses 8 KB commands). Internal
// buffers go straight through.
// Without the bounce buffer (no memory) PSRAM I/O goes through the driver's own bounce path.
static bool needs_bounce(const void *buf)
{
    if (esp_ptr_internal(buf)) {
        return false;
    }
    if (s_bounce == NULL) {
        LOCK();
        if (s_bounce == NULL && s_open > 0) {
            s_bounce = heap_caps_aligned_alloc(64, BOUNCE_LEN, MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
        }
        UNLOCK();
    }
    return s_bounce != NULL;
}

ssize_t sd_read(sd_file_t *f, void *buf, size_t len, esp_err_t *err)
{
    if (s_gone || s_shutdown) {
        io_failed(FR_NOT_READY, err);
        return -1;
    }
    UINT br = 0;
    if (!needs_bounce(buf)) {
        return io_failed(f_read(&f->fil, buf, len, &br), err) ? -1 : (ssize_t)br;
    }
    size_t done = 0;
    while (done < len) {
        const size_t n = len - done < BOUNCE_LEN ? len - done : BOUNCE_LEN;
        xSemaphoreTake(s_bounce_mtx, portMAX_DELAY);
        FRESULT fr = f_read(&f->fil, s_bounce, n, &br);
        if (fr == FR_OK) {
            memcpy((uint8_t *)buf + done, s_bounce, br);
        }
        xSemaphoreGive(s_bounce_mtx);
        if (io_failed(fr, err)) {
            return -1;
        }
        done += br;
        if (br < n) {
            break;  // end of file
        }
    }
    return (ssize_t)done;
}

ssize_t sd_write(sd_file_t *f, const void *buf, size_t len, esp_err_t *err)
{
    if (s_gone || s_shutdown) {
        io_failed(FR_NOT_READY, err);
        return -1;
    }
    size_t done = 0;
    while (done < len) {
        const bool bounce = needs_bounce(buf);
        const size_t n = !bounce ? len - done : (len - done < BOUNCE_LEN ? len - done : BOUNCE_LEN);
        UINT bw = 0;
        FRESULT fr;
        if (bounce) {
            xSemaphoreTake(s_bounce_mtx, portMAX_DELAY);
            memcpy(s_bounce, (const uint8_t *)buf + done, n);
            fr = f_write(&f->fil, s_bounce, n, &bw);
            xSemaphoreGive(s_bounce_mtx);
        } else {
            fr = f_write(&f->fil, (const uint8_t *)buf + done, n, &bw);
        }
        if (io_failed(fr, err)) {
            return -1;
        }
        if (bw < n) {
            if (err) {
                *err = ESP_ERR_INVALID_SIZE;  // FATFS reports a full volume as a short write
            }
            return -1;
        }
        done += n;
    }
    return (ssize_t)done;
}

esp_err_t sd_seek(sd_file_t *f, uint64_t offset)
{
    if (offset > 0xffffffffULL) {
        return ESP_ERR_INVALID_ARG;
    }
    return fr_err(f_lseek(&f->fil, (FSIZE_t)offset));
}

uint64_t sd_size(sd_file_t *f)
{
    return (uint64_t)f_size(&f->fil);
}

void sd_reserve(sd_file_t *f, uint64_t size)
{
    // Only an empty file can get a contiguous area; ignored if there is no such free run.
    if (size > 0 && size <= 0xffffffffULL && f_size(&f->fil) == 0) {
        f_expand(&f->fil, (FSIZE_t)size, 1);
    }
}

esp_err_t sd_sync(sd_file_t *f)
{
    return fr_err(f_sync(&f->fil));
}

// A gone card is not touched (f_close would fail on the bus); the last close frees the bounce
// buffer, and the write hook's end runs after the file is closed.
esp_err_t sd_close(sd_file_t *f)
{
    if (f == NULL) {
        return ESP_OK;
    }
    FRESULT fr = s_gone ? FR_NOT_READY : f_close(&f->fil);
    LOCK();
    if (--s_open == 0 && s_bounce != NULL) {
        xSemaphoreTake(s_bounce_mtx, portMAX_DELAY);  // nobody can be inside: no file is open
        heap_caps_free(s_bounce);
        s_bounce = NULL;
        xSemaphoreGive(s_bounce_mtx);
    }
    UNLOCK();
    char *hook_path = f->hook_path;
    heap_caps_free(f);
    if (hook_path) {
        sd_write_end(hook_path);
        heap_caps_free(hook_path);
    }
    return fr_err(fr);
}

void *sd_buf_alloc(size_t want, size_t *got)
{
    for (size_t n = want; n >= 2048; n /= 2) {
        void *b = heap_caps_aligned_alloc(64, n, XFER_CAPS);  // cache-line aligned for DMA
        if (b) {
            *got = n;
            return b;
        }
    }
    *got = 0;
    return NULL;
}

void sd_buf_free(void *buf)
{
    heap_caps_free(buf);
}

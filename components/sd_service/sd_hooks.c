// Write hooks (see sd_service_set_write_hook() in sd_service.h).
//
// Every writer of the card goes through sd_open (write modes), sd_close, sd_remove/sd_delete/
// sd_rmdir and sd_rename, which call sd_write_begin()/sd_write_end() for the paths they touch.
// A service that keeps files of one folder open or indexed (the SNMP simulator and /snmp)
// registers a hook for that folder and hears about each change before and after it happens.
//
// Brackets nest per path (case-insensitive, as FAT names are): a caller can wrap a sequence of
// operations on one file (REST upload: remove the old file, rename the new one into place) in
// its own sd_write_begin()/sd_write_end(), and the hook then sees one begin and one end. The
// hooks run in the caller's task, outside the card mutex.
#include "sd_service.h"

#include <stdio.h>
#include <string.h>
#include <strings.h>
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#define HOOKS_MAX 2
#define NEST_MAX  8

typedef struct {
    char prefix[32];
    size_t len;
    sd_write_hook_t fn;
    void *arg;
} hook_t;

typedef struct {
    char path[SD_VPATH_MAX];
    int depth;
} nest_t;

static hook_t s_hooks[HOOKS_MAX];
static int s_hook_count;
static nest_t *s_nest;            // PSRAM, NEST_MAX entries
static SemaphoreHandle_t s_nest_mtx;

// Registration is meant for start-up (no lock on s_hooks): the entry is filled first and the
// count published last, so a concurrent reader never sees a half-written hook.
esp_err_t sd_service_set_write_hook(const char *prefix, sd_write_hook_t fn, void *arg)
{
    char v[SD_VPATH_MAX];
    if (fn == NULL || prefix == NULL || sd_path_normalize(prefix, v, sizeof v) != ESP_OK ||
        strlen(v) >= sizeof s_hooks[0].prefix) {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_hook_count >= HOOKS_MAX) {
        return ESP_ERR_NO_MEM;
    }
    if (s_nest_mtx == NULL) {
        s_nest = heap_caps_calloc(NEST_MAX, sizeof *s_nest, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        s_nest_mtx = xSemaphoreCreateMutex();
        if (s_nest == NULL || s_nest_mtx == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }
    hook_t *h = &s_hooks[s_hook_count];
    strcpy(h->prefix, v);
    h->len = strlen(v);
    h->arg = arg;
    h->fn = fn;
    s_hook_count++;   // published last: readers check the count without a lock
    return ESP_OK;
}

static bool matches(const hook_t *h, const char *v)
{
    if (h->len == 1) {
        return true;  // "/": the whole card
    }
    return strncasecmp(v, h->prefix, h->len) == 0 && (v[h->len] == '\0' || v[h->len] == '/');
}

static bool any_match(const char *v)
{
    for (int i = 0; i < s_hook_count; i++) {
        if (matches(&s_hooks[i], v)) {
            return true;
        }
    }
    return false;
}

static void call_hooks(const char *v, bool begin)
{
    char abs[SD_ABS_MAX];
    snprintf(abs, sizeof abs, "%s%s", SD_MOUNT_POINT, strcmp(v, "/") == 0 ? "" : v);
    for (int i = 0; i < s_hook_count; i++) {
        if (matches(&s_hooks[i], v)) {
            s_hooks[i].fn(abs, begin, s_hooks[i].arg);
        }
    }
}

// Depth change for v: +1 (begin) or -1 (end). Returns true when the hooks must run: the first
// begin and the last end of a path, or any call when the nesting table is full.
static bool nest(const char *v, int delta)
{
    bool run = true;
    xSemaphoreTake(s_nest_mtx, portMAX_DELAY);
    nest_t *hit = NULL, *free_slot = NULL;
    for (int i = 0; i < NEST_MAX; i++) {
        if (s_nest[i].depth > 0 && strcasecmp(s_nest[i].path, v) == 0) {
            hit = &s_nest[i];
        } else if (s_nest[i].depth == 0 && free_slot == NULL) {
            free_slot = &s_nest[i];
        }
    }
    if (delta > 0) {
        if (hit) {
            hit->depth++;
            run = false;
        } else if (free_slot) {
            strcpy(free_slot->path, v);
            free_slot->depth = 1;
        }
    } else if (hit) {
        run = --hit->depth == 0;
    }
    xSemaphoreGive(s_nest_mtx);
    return run;
}

bool sd_write_begin(const char *vpath)
{
    char v[SD_VPATH_MAX];
    if (s_hook_count == 0 || vpath == NULL || sd_path_normalize(vpath, v, sizeof v) != ESP_OK || !any_match(v)) {
        return false;
    }
    if (nest(v, +1)) {
        call_hooks(v, true);
    }
    return true;
}

void sd_write_end(const char *vpath)
{
    char v[SD_VPATH_MAX];
    if (s_hook_count == 0 || vpath == NULL || sd_path_normalize(vpath, v, sizeof v) != ESP_OK || !any_match(v)) {
        return;
    }
    if (nest(v, -1)) {
        call_hooks(v, false);
    }
}

// PSRAM copy of a path for sd_file_t.hook_path (declared in sd_service.c, not public).
char *sd_hook_path_dup(const char *vpath)
{
    const size_t n = strlen(vpath) + 1;
    char *p = heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (p) {
        memcpy(p, vpath, n);
    }
    return p;
}

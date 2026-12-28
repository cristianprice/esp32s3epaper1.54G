/* ESP-IDF port: PSRAM allocations, FreeRTOS mutex/semaphore/task, esp_timer clock, FATFS replace.
 * Compiled only on ESP-IDF (ESP_PLATFORM); port_posix.c is the host-test counterpart. */
#ifdef ESP_PLATFORM
#include "snmp_sim_port.h"
#include <stdlib.h>
#include <unistd.h>
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "freertos/idf_additions.h"

/* Allocations always from PSRAM (MALLOC_CAP_SPIRAM), never internal RAM; size 0 is rounded up
 * to 1 so a successful call never returns NULL. */
void *ssp_malloc(size_t n) { return heap_caps_malloc(n ? n : 1, MALLOC_CAP_SPIRAM); }
void *ssp_calloc(size_t n, size_t sz) { return heap_caps_calloc(n ? n : 1, sz ? sz : 1, MALLOC_CAP_SPIRAM); }
void *ssp_realloc(void *p, size_t n) { return heap_caps_realloc(p, n ? n : 1, MALLOC_CAP_SPIRAM); }
void ssp_free(void *p) { heap_caps_free(p); }

/* ms to ticks; UINT32_MAX = wait forever. */
static TickType_t ticks(uint32_t ms)
{
    return ms == UINT32_MAX ? portMAX_DELAY : pdMS_TO_TICKS(ms);
}

/* Mutex = FreeRTOS mutex semaphore (priority inheritance); event = binary semaphore. */
ssp_mutex_t *ssp_mutex_create(void) { return (ssp_mutex_t *)xSemaphoreCreateMutex(); }
void ssp_mutex_destroy(ssp_mutex_t *m) { if (m) vSemaphoreDelete((SemaphoreHandle_t)m); }
bool ssp_mutex_lock(ssp_mutex_t *m, uint32_t timeout_ms)
{
    return xSemaphoreTake((SemaphoreHandle_t)m, ticks(timeout_ms)) == pdTRUE;
}
void ssp_mutex_unlock(ssp_mutex_t *m) { xSemaphoreGive((SemaphoreHandle_t)m); }

ssp_event_t *ssp_event_create(void) { return (ssp_event_t *)xSemaphoreCreateBinary(); }
void ssp_event_destroy(ssp_event_t *e) { if (e) vSemaphoreDelete((SemaphoreHandle_t)e); }
void ssp_event_signal(ssp_event_t *e) { xSemaphoreGive((SemaphoreHandle_t)e); }
bool ssp_event_wait(ssp_event_t *e, uint32_t timeout_ms)
{
    return xSemaphoreTake((SemaphoreHandle_t)e, ticks(timeout_ms)) == pdTRUE;
}

/* The worker only reads and writes the SD card (never flash or NVS), so its stack may live in
 * PSRAM. */
bool ssp_task_start(ssp_task_fn fn, void *arg, const char *name, uint32_t stack_bytes, int prio)
{
    TaskHandle_t h = NULL;
    return xTaskCreatePinnedToCoreWithCaps(fn, name, stack_bytes, arg, (UBaseType_t)prio, &h,
                                           tskNO_AFFINITY, MALLOC_CAP_SPIRAM) == pdPASS;
}

void ssp_task_exit(void) { vTaskDeleteWithCaps(NULL); }

/* Monotonic ms since boot (wraps after about 49 days; callers compare with unsigned
 * subtraction). ssp_sleep_ms sleeps at least one tick. */
uint32_t ssp_now_ms(void) { return (uint32_t)(esp_timer_get_time() / 1000); }
void ssp_sleep_ms(uint32_t ms) { vTaskDelay(pdMS_TO_TICKS(ms) ? pdMS_TO_TICKS(ms) : 1); }

/* fflush (stdio buffer to the file) then fsync (file to the card). */
int ssp_fsync(FILE *f)
{
    if (fflush(f) != 0) return -1;
    return fsync(fileno(f));
}

/* FATFS rename does not overwrite: unlink the target first. A crash between the two calls leaves
 * <dst>.tmp, which snmp_sim recovers on the next directory scan. */
int ssp_replace(const char *tmp, const char *dst)
{
    unlink(dst);
    return rename(tmp, dst);
}
#endif

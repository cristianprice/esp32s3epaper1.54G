/* Platform hooks for snmp_sim. Two implementations: port_idf.c (ESP-IDF, FreeRTOS, PSRAM) and
 * port_posix.c (Linux host tests). Files are accessed through stdio/dirent/stat, which both
 * platforms provide, so only allocation, locking, tasks, time and atomic replace live here. */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Big allocations (index, arena, cache, overlay, I/O buffers): PSRAM on the device. */
void *ssp_malloc(size_t n);
void *ssp_calloc(size_t n, size_t sz);
void *ssp_realloc(void *p, size_t n);
void  ssp_free(void *p);

typedef struct ssp_mutex ssp_mutex_t;
ssp_mutex_t *ssp_mutex_create(void);
void ssp_mutex_destroy(ssp_mutex_t *m);
bool ssp_mutex_lock(ssp_mutex_t *m, uint32_t timeout_ms); /* UINT32_MAX = forever */
void ssp_mutex_unlock(ssp_mutex_t *m);

/* Binary event used to wake the background worker. */
typedef struct ssp_event ssp_event_t;
ssp_event_t *ssp_event_create(void);
void ssp_event_destroy(ssp_event_t *e);
void ssp_event_signal(ssp_event_t *e);
bool ssp_event_wait(ssp_event_t *e, uint32_t timeout_ms);

typedef void (*ssp_task_fn)(void *arg);
/* Starts a detached task. The task must call ssp_task_exit() as its last action. */
bool ssp_task_start(ssp_task_fn fn, void *arg, const char *name, uint32_t stack_bytes, int prio);
void ssp_task_exit(void);

uint32_t ssp_now_ms(void);   /* monotonic milliseconds */
void ssp_sleep_ms(uint32_t ms);

int ssp_fsync(FILE *f);      /* flush stdio buffers and the file to the medium; 0 = ok */
/* Replaces dst with tmp (POSIX rename is atomic; FATFS needs unlink first). 0 = ok */
int ssp_replace(const char *tmp, const char *dst);

#ifdef __cplusplus
}
#endif

/* POSIX port for host tests (pthreads, CLOCK_MONOTONIC plus a test offset). Compiled only off
 * ESP-IDF; plain malloc stands in for PSRAM. */
#ifndef ESP_PLATFORM
#define _GNU_SOURCE
#include "snmp_sim_port.h"
#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

/* Tests can move the clock forward instead of sleeping. */
uint32_t ssp_test_clock_offset_ms;

void *ssp_malloc(size_t n) { return malloc(n ? n : 1); }
void *ssp_calloc(size_t n, size_t sz) { return calloc(n ? n : 1, sz ? sz : 1); }
void *ssp_realloc(void *p, size_t n) { return realloc(p, n ? n : 1); }
void ssp_free(void *p) { free(p); }

struct ssp_mutex { pthread_mutex_t m; };

ssp_mutex_t *ssp_mutex_create(void)
{
    ssp_mutex_t *m = malloc(sizeof(*m));
    if (m) pthread_mutex_init(&m->m, NULL);
    return m;
}

void ssp_mutex_destroy(ssp_mutex_t *m)
{
    if (!m) return;
    pthread_mutex_destroy(&m->m);
    free(m);
}

/* Absolute CLOCK_REALTIME deadline ms from now (pthread timed waits use CLOCK_REALTIME). */
static void deadline(struct timespec *ts, uint32_t ms)
{
    clock_gettime(CLOCK_REALTIME, ts);
    ts->tv_sec += ms / 1000;
    ts->tv_nsec += (long)(ms % 1000) * 1000000L;
    if (ts->tv_nsec >= 1000000000L) { ts->tv_sec++; ts->tv_nsec -= 1000000000L; }
}

bool ssp_mutex_lock(ssp_mutex_t *m, uint32_t timeout_ms)
{
    if (timeout_ms == UINT32_MAX) return pthread_mutex_lock(&m->m) == 0;
    struct timespec ts;
    deadline(&ts, timeout_ms);
    return pthread_mutex_timedlock(&m->m, &ts) == 0;
}

void ssp_mutex_unlock(ssp_mutex_t *m) { pthread_mutex_unlock(&m->m); }

/* Binary event (auto-reset): a mutex, a condition variable and a flag. */
struct ssp_event { pthread_mutex_t m; pthread_cond_t c; bool set; };

ssp_event_t *ssp_event_create(void)
{
    ssp_event_t *e = calloc(1, sizeof(*e));
    if (!e) return NULL;
    pthread_mutex_init(&e->m, NULL);
    pthread_cond_init(&e->c, NULL);
    return e;
}

void ssp_event_destroy(ssp_event_t *e)
{
    if (!e) return;
    pthread_cond_destroy(&e->c);
    pthread_mutex_destroy(&e->m);
    free(e);
}

void ssp_event_signal(ssp_event_t *e)
{
    pthread_mutex_lock(&e->m);
    e->set = true;
    pthread_cond_signal(&e->c);
    pthread_mutex_unlock(&e->m);
}

/* Waits up to timeout_ms for the flag and clears it; true if it was set. */
bool ssp_event_wait(ssp_event_t *e, uint32_t timeout_ms)
{
    struct timespec ts;
    deadline(&ts, timeout_ms);
    pthread_mutex_lock(&e->m);
    while (!e->set) {
        if (pthread_cond_timedwait(&e->c, &e->m, &ts) == ETIMEDOUT) break;
    }
    bool got = e->set;
    e->set = false;
    pthread_mutex_unlock(&e->m);
    return got;
}

/* Detached pthread; name, stack size and priority are ignored on the host. */
struct task_start { ssp_task_fn fn; void *arg; };

static void *task_tramp(void *p)
{
    struct task_start ts = *(struct task_start *)p;
    free(p);
    ts.fn(ts.arg);
    return NULL;
}

bool ssp_task_start(ssp_task_fn fn, void *arg, const char *name, uint32_t stack_bytes, int prio)
{
    (void)name; (void)stack_bytes; (void)prio;
    struct task_start *ts = malloc(sizeof(*ts));
    if (!ts) return false;
    ts->fn = fn;
    ts->arg = arg;
    pthread_t th;
    if (pthread_create(&th, NULL, task_tramp, ts) != 0) { free(ts); return false; }
    pthread_detach(th);
    return true;
}

void ssp_task_exit(void) {}

uint32_t ssp_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)(ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL) + ssp_test_clock_offset_ms;
}

void ssp_sleep_ms(uint32_t ms) { usleep(ms * 1000U); }

int ssp_fsync(FILE *f)
{
    if (fflush(f) != 0) return -1;
    return fsync(fileno(f));
}

/* POSIX rename() replaces dst atomically. */
int ssp_replace(const char *tmp, const char *dst) { return rename(tmp, dst); }
#endif

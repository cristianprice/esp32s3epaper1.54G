/* Allocation trace of the trap job path (fragmentation lead): which allocations would land in
 * the device's internal heap, at boot and per job. Run: make alloc (part of make test).
 *
 * Linked with -Wl,--wrap=malloc,--wrap=calloc,--wrap=realloc,--wrap=free,--wrap=socket,
 * --wrap=close, so every allocation made by the agent core, cJSON and the host port is seen.
 * The device's heap class of each one is taken from the port:
 *   - PSRAM: sa_malloc_big()/sa_calloc_big() (port_posix.c raises sa_posix_big around them) and
 *     cJSON (the firmware installs PSRAM hooks; this test installs equivalent ones);
 *   - internal: everything else that allocates here, i.e. what port_idf.c makes with FreeRTOS or
 *     plain malloc: signals (binary semaphores), the worker's TCB (thread start record), and
 *     one per UDP socket (lwIP's receive mailbox is a FreeRTOS queue).
 * Not traced: OpenSSL inside libcrypto (on the device mbedTLS allocates in PSRAM,
 * CONFIG_MBEDTLS_EXTERNAL_MEM_ALLOC=y) and libc internals. port_idf.c itself is not compiled
 * here; it mirrors port_posix.c's classes (sa_hash_begin uses sa_calloc_big on both). */
#include <arpa/inet.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>
#include "cJSON.h"
#include "port_posix.h"
#include "sa_internal.h"
#include "snmp_agent_json.h"

void *__real_malloc(size_t n);
void *__real_calloc(size_t n, size_t s);
void *__real_realloc(void *p, size_t n);
void __real_free(void *p);
int __real_socket(int d, int t, int p);
int __real_close(int fd);

enum { C_INT = 1, C_BIG = 2 };
#define TAB (1u << 16)
static struct { void *p; int c; } s_tab[TAB];
static pthread_mutex_t s_mx = PTHREAD_MUTEX_INITIALIZER;
static __thread volatile int t_cjson;  /* inside a cJSON hook: PSRAM on the device */
static long s_alloc[3], s_free[3], s_live[3];
static int s_sock_open[1024];

static size_t slot(void *p)
{
    return ((uintptr_t)p >> 4) * 2654435761u & (TAB - 1);
}

static void rec_add(void *p)
{
    if (!p) {
        return;
    }
    int c = (sa_posix_big || t_cjson) ? C_BIG : C_INT;
    pthread_mutex_lock(&s_mx);
    for (size_t i = slot(p), k = 0; k < TAB; k++, i = (i + 1) & (TAB - 1)) {
        if (!s_tab[i].p || s_tab[i].p == (void *)1) {
            s_tab[i].p = p;
            s_tab[i].c = c;
            break;
        }
    }
    s_alloc[c]++;
    s_live[c]++;
    pthread_mutex_unlock(&s_mx);
}

static void rec_del(void *p)
{
    if (!p) {
        return;
    }
    pthread_mutex_lock(&s_mx);
    for (size_t i = slot(p), k = 0; k < TAB && s_tab[i].p; k++, i = (i + 1) & (TAB - 1)) {
        if (s_tab[i].p == p) {
            s_free[s_tab[i].c]++;
            s_live[s_tab[i].c]--;
            s_tab[i].p = (void *)1;   /* tombstone */
            break;
        }
    }
    pthread_mutex_unlock(&s_mx);
}

void *__wrap_malloc(size_t n) { void *p = __real_malloc(n); rec_add(p); return p; }
void *__wrap_calloc(size_t n, size_t s) { void *p = __real_calloc(n, s); rec_add(p); return p; }
void __wrap_free(void *p) { rec_del(p); __real_free(p); }
void *__wrap_realloc(void *p, size_t n)
{
    rec_del(p);
    void *q = __real_realloc(p, n);
    rec_add(q ? q : p);
    return q;
}

int __wrap_socket(int d, int t, int pr)
{
    int fd = __real_socket(d, t, pr);
    if (fd >= 0 && fd < 1024) {
        pthread_mutex_lock(&s_mx);
        s_sock_open[fd] = 1;
        s_alloc[C_INT]++;   /* lwIP: netconn mailbox queue (xQueueCreate, internal) */
        s_live[C_INT]++;
        pthread_mutex_unlock(&s_mx);
    }
    return fd;
}

int __wrap_close(int fd)
{
    if (fd >= 0 && fd < 1024) {
        pthread_mutex_lock(&s_mx);
        if (s_sock_open[fd]) {
            s_sock_open[fd] = 0;
            s_free[C_INT]++;
            s_live[C_INT]--;
        }
        pthread_mutex_unlock(&s_mx);
    }
    return __real_close(fd);
}

static void *cj_malloc(size_t n)
{
    t_cjson++;
    void *p = malloc(n);
    t_cjson--;
    return p;
}

static void cj_free(void *p) { free(p); }

typedef struct { long a[3], f[3], l[3]; } snap_t;

static snap_t snap(void)
{
    snap_t s;
    pthread_mutex_lock(&s_mx);
    memcpy(s.a, s_alloc, sizeof(s.a));
    memcpy(s.f, s_free, sizeof(s.f));
    memcpy(s.l, s_live, sizeof(s.l));
    pthread_mutex_unlock(&s_mx);
    return s;
}

static void show(const char *what, snap_t a, snap_t b)
{
    printf("  %-44s internal: +%ld alloc -%ld free (live %+ld) | PSRAM: +%ld -%ld (live %+ld)\n", what,
           b.a[C_INT] - a.a[C_INT], b.f[C_INT] - a.f[C_INT], b.l[C_INT] - a.l[C_INT], b.a[C_BIG] - a.a[C_BIG],
           b.f[C_BIG] - a.f[C_BIG], b.l[C_BIG] - a.l[C_BIG]);
}

/* ---- a receiver on loopback that acks v2c informs ---- */

static int s_lsock, s_lport;
static volatile int s_lstop;

static void *listen_thread(void *arg)
{
    (void)arg;
    uint8_t buf[1500];
    while (!s_lstop) {
        struct sockaddr_in from;
        socklen_t fl = sizeof(from);
        int r = (int)recvfrom(s_lsock, buf, sizeof(buf), 0, (struct sockaddr *)&from, &fl);
        if (r <= 0 || buf[0] != 0x30) {
            continue;
        }
        int pdu = 4 + 3 + 2 + buf[8];   /* v2c: 30 82 hh ll | 02 01 01 | 04 len community | PDU */
        if (pdu < r && buf[6] == 1 && buf[pdu] == PDU_INFORM) {
            buf[pdu] = PDU_RESPONSE;
            sendto(s_lsock, buf, (size_t)r, 0, (struct sockaddr *)&from, fl);
        }
    }
    return NULL;
}

static int s_fail;

static int run_job(const char *json)
{
    cJSON *in = cJSON_Parse(json);
    cJSON *out = NULL;
    char err[160] = "";
    esp_err_t e = snmp_agent_json_trap_submit(in, 5000, &out, err, sizeof(err));
    cJSON_Delete(in);
    const char *st = out ? cJSON_GetStringValue(cJSON_GetObjectItem(out, "state")) : NULL;
    int sent = out ? (int)cJSON_GetNumberValue(cJSON_GetObjectItem(out, "sent")) : -1;
    if (e != ESP_OK || !st || strcmp(st, "done")) {
        fprintf(stderr, "FAIL job %s: %d %s\n", json, (int)e, err);
        s_fail++;
    }
    cJSON_Delete(out);
    return sent;
}

int main(void)
{
    cJSON_Hooks h = { cj_malloc, cj_free };
    cJSON_InitHooks(&h);
    sa_fake_reset();
    if (snmp_agent_init() != ESP_OK) {
        return 1;
    }
    sa_fake.fake_clock = false;
    sa_fake.wifi = (sa_wifi_t){ .mode = SA_WIFI_STA, .sta_connected = true };
    sa_poll_once();
    char msg[96];
    snmp_agent_user_t u = { .name = "shades", .auth = SNMP_AGENT_AUTH_SHA, .priv = SNMP_AGENT_PRIV_AES };
    snmp_agent_add_user(&u, "authpass1", "privpass1", msg, sizeof(msg));

    s_lsock = __real_socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    bind(s_lsock, (struct sockaddr *)&a, sizeof(a));
    socklen_t al = sizeof(a);
    getsockname(s_lsock, (struct sockaddr *)&a, &al);
    s_lport = ntohs(a.sin_port);
    struct timeval tv = { .tv_sec = 0, .tv_usec = 100000 };
    setsockopt(s_lsock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    pthread_t th;
    pthread_create(&th, NULL, listen_thread, NULL);

    char jobs[5][640];
    const char *R = "\"host\":\"127.0.0.1\",\"port\"";
    snprintf(jobs[0], sizeof(jobs[0]), "{\"oid\":\"coldStart\",\"varbinds\":[\"sysName.0\",\"ifOperStatus.1\","
             "{\"ref\":\"1.3.6.1.4.1.99999.9.1\",\"type\":\"s\",\"value\":\"hello\"}],"
             "\"receivers\":[{%s:%d,\"version\":\"v2c\"}]}", R, s_lport);
    snprintf(jobs[1], sizeof(jobs[1]), "{\"oid\":\"warmStart\",\"receivers\":[{%s:%d,\"version\":\"v2c\",\"inform\":true}]}",
             R, s_lport);
    snprintf(jobs[2], sizeof(jobs[2]), "{\"oid\":\"linkUp\",\"varbinds\":[\"ifOperStatus.1\"],"
             "\"receivers\":[{%s:%d,\"version\":\"v3\",\"user\":\"shades\"}]}", R, s_lport);
    snprintf(jobs[3], sizeof(jobs[3]), "{\"oid\":\"linkDown\",\"receivers\":[{%s:%d,\"version\":\"v3\",\"user\":\"tu\","
             "\"auth\":\"sha\",\"auth_pass\":\"authpass1\",\"priv\":\"aes\",\"priv_pass\":\"privpass1\"}]}", R, s_lport);
    snprintf(jobs[4], sizeof(jobs[4]), "{\"oid\":\"coldStart\",\"timeout_ms\":150,\"retries\":0,\"receivers\":["
             "{%s:9,\"version\":\"v3\",\"inform\":true,\"user\":\"tu\",\"auth\":\"md5\",\"auth_pass\":\"authpass1\"}]}", R);
    static const char *names[5] = { "v2c trap, 3 varbinds (live + literal)", "v2c inform (acked)",
                                    "v3 trap, agent user (stored keys, AES)", "v3 trap authPriv inline (2 key derivations)",
                                    "v3 inform, no receiver (discovery timeout)" };

    printf("trap job allocation trace (device heap class per allocation)\n");
    snap_t s0 = snap();
    if (snmp_agent_json_trap_start() != ESP_OK) {
        fprintf(stderr, "FAIL trap worker start\n");
        return 1;
    }
    usleep(100000);   /* the worker opens its socket and buffers */
    snap_t s1 = snap();
    show("boot: snmp_agent_json_trap_start()", s0, s1);
    long boot_int = s1.l[C_INT] - s0.l[C_INT];

    /* warm-up: every kind twice, so all 8 job slots hold a finished job */
    for (int r = 0; r < 2; r++) {
        for (int k = 0; k < 5; k++) {
            run_job(jobs[k]);
        }
    }
    snap_t s2 = snap();
    show("warm-up: 10 jobs", s1, s2);

    long int_allocs = 0, int_live = 0;
    for (int k = 0; k < 5; k++) {
        snap_t b = snap();
        int sent = 0;
        for (int r = 0; r < 4; r++) {
            sent += run_job(jobs[k]);
        }
        snap_t e = snap();
        char what[96];
        snprintf(what, sizeof(what), "4 x %s", names[k]);
        show(what, b, e);
        int_allocs += e.a[C_INT] - b.a[C_INT];
        int_live += e.l[C_INT] - b.l[C_INT];
        if (k < 4 && sent != 4) {
            fprintf(stderr, "FAIL %s: sent %d of 4\n", names[k], sent);
            s_fail++;
        }
    }
    printf("after warm-up: %ld internal allocations in 20 jobs (submit, worker, result JSON), %ld left live\n",
           int_allocs, int_live);
    printf("boot-time internal objects kept by the worker: %ld (TCB, 9 signals, socket mailbox)\n", boot_int);
    if (int_allocs != 0 || int_live != 0) {
        fprintf(stderr, "FAIL: the trap job path allocates internal RAM after warm-up\n");
        s_fail++;
    }
    s_lstop = 1;
    pthread_join(th, NULL);
    __real_close(s_lsock);
    printf("%s\n", s_fail ? "alloc trace FAILED" : "alloc trace OK");
    return s_fail ? 1 : 0;
}

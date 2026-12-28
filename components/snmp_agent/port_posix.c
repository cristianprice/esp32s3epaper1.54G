/* Host (POSIX) implementation of sa_port.h for the unit tests: pthread mutexes, an in-memory
 * key/value store, OpenSSL crypto and fake board state (sa_fake). Not built for the device. */
#ifndef ESP_PLATFORM
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "port_posix.h"
#include <netdb.h>
#include <arpa/inet.h>
#include <openssl/aes.h>
#include <openssl/des.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "sa_internal.h"

sa_fake_t sa_fake;

static pthread_mutex_t s_lock, s_req, s_trap, s_save;
static pthread_once_t s_once = PTHREAD_ONCE_INIT;
static struct timespec s_t0;

static void init_once(void)
{
    pthread_mutexattr_t a;
    pthread_mutexattr_init(&a);
    pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&s_lock, &a);
    pthread_mutex_init(&s_req, &a);
    pthread_mutex_init(&s_trap, &a);
    pthread_mutex_init(&s_save, &a);
    clock_gettime(CLOCK_MONOTONIC, &s_t0);
}

void sa_lock(void) { pthread_once(&s_once, init_once); pthread_mutex_lock(&s_lock); }
void sa_unlock(void) { pthread_mutex_unlock(&s_lock); }
void sa_req_lock(void) { pthread_once(&s_once, init_once); pthread_mutex_lock(&s_req); }
void sa_req_unlock(void) { pthread_mutex_unlock(&s_req); }
void sa_trap_lock(void) { pthread_once(&s_once, init_once); pthread_mutex_lock(&s_trap); }
void sa_trap_unlock(void) { pthread_mutex_unlock(&s_trap); }
void sa_save_lock(void) { pthread_once(&s_once, init_once); pthread_mutex_lock(&s_save); }
void sa_save_unlock(void) { pthread_mutex_unlock(&s_save); }

int64_t sa_now_us(void)
{
    if (sa_fake.fake_clock) {
        return sa_fake.now_us;
    }
    pthread_once(&s_once, init_once);
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)(t.tv_sec - s_t0.tv_sec) * 1000000 + (t.tv_nsec - s_t0.tv_nsec) / 1000;
}

uint32_t sa_uptime_cs(void) { return (uint32_t)(sa_now_us() / 10000); }

void sa_sleep_ms(uint32_t ms)
{
    if (sa_fake.fake_clock) {
        sa_fake.now_us += (int64_t)ms * 1000;
        return;
    }
    usleep(ms * 1000);
}

uint32_t sa_random32(void) { return (uint32_t)random() ^ ((uint32_t)random() << 16); }

typedef struct {
    pthread_mutex_t m;
    pthread_cond_t c;
    bool given;
} sa_sigobj_t;

void *sa_sig_create(void)
{
    sa_sigobj_t *s = calloc(1, sizeof(*s));
    if (!s) {
        return NULL;
    }
    pthread_condattr_t a;
    pthread_condattr_init(&a);
    pthread_condattr_setclock(&a, CLOCK_MONOTONIC);
    pthread_mutex_init(&s->m, NULL);
    pthread_cond_init(&s->c, &a);
    pthread_condattr_destroy(&a);
    return s;
}

void sa_sig_give(void *p)
{
    sa_sigobj_t *s = p;
    pthread_mutex_lock(&s->m);
    s->given = true;
    pthread_cond_signal(&s->c);
    pthread_mutex_unlock(&s->m);
}

/* Binary semaphore semantics like FreeRTOS: consumes one give. The timeout is real time even
 * with the fake clock. */
bool sa_sig_take(void *p, uint32_t ms)
{
    sa_sigobj_t *s = p;
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    t.tv_sec += ms / 1000;
    t.tv_nsec += (long)(ms % 1000) * 1000000;
    if (t.tv_nsec >= 1000000000) {
        t.tv_sec++;
        t.tv_nsec -= 1000000000;
    }
    pthread_mutex_lock(&s->m);
    while (!s->given && pthread_cond_timedwait(&s->c, &s->m, &t) == 0) {
    }
    bool got = s->given;
    s->given = false;
    pthread_mutex_unlock(&s->m);
    return got;
}

typedef struct {
    void (*fn)(void *);
    void *arg;
} thread_start_t;

static void *thread_main(void *p)
{
    thread_start_t ts = *(thread_start_t *)p;
    free(p);
    ts.fn(ts.arg);
    return NULL;
}

bool sa_worker_start(void (*fn)(void *), void *arg)
{
    thread_start_t *ts = malloc(sizeof(*ts));
    if (!ts) {
        return false;
    }
    ts->fn = fn;
    ts->arg = arg;
    pthread_t th;
    if (pthread_create(&th, NULL, thread_main, ts) != 0) {
        free(ts);
        return false;
    }
    pthread_detach(th);
    return true;
}

/* sa_posix_big: set while a "big" (PSRAM on the device) allocation runs, so a malloc wrapper
 * (test/host/snmp_agent/test_alloc.c, -Wl,--wrap=malloc) can tell the device's heap classes
 * apart: everything else that allocates here is internal RAM on the device. */
__thread volatile int sa_posix_big;   /* volatile: GCC assumes malloc reads no user globals */
void *sa_malloc_big(size_t n)
{
    sa_posix_big++;
    void *p = malloc(n);
    sa_posix_big--;
    return p;
}
void *sa_calloc_big(size_t n, size_t size)
{
    sa_posix_big++;
    void *p = calloc(n, size);
    sa_posix_big--;
    return p;
}
void sa_free(void *p) { free(p); }

/* ------------------------------------------------------------------ key/value store */

#define KV_MAX 48
typedef struct {
    char key[16];
    void *data;
    size_t len;
} kv_t;
static kv_t s_kv[KV_MAX];

bool sa_kv_get(const char *key, void *buf, size_t *len)
{
    for (int i = 0; i < KV_MAX; i++) {
        if (s_kv[i].data && !strcmp(s_kv[i].key, key)) {
            if (s_kv[i].len > *len) {
                return false;
            }
            memcpy(buf, s_kv[i].data, s_kv[i].len);
            *len = s_kv[i].len;
            return true;
        }
    }
    return false;
}

bool sa_kv_set(const char *key, const void *buf, size_t len)
{
    sa_fake.kv_writes++;
    if (strlen(key) > 15) {
        return false;   /* NVS key limit */
    }
    sa_kv_erase(key);
    for (int i = 0; i < KV_MAX; i++) {
        if (!s_kv[i].data) {
            s_kv[i].data = malloc(len ? len : 1);
            memcpy(s_kv[i].data, buf, len);
            s_kv[i].len = len;
            strcpy(s_kv[i].key, key);
            return true;
        }
    }
    return false;
}

void sa_kv_erase(const char *key)
{
    for (int i = 0; i < KV_MAX; i++) {
        if (s_kv[i].data && !strcmp(s_kv[i].key, key)) {
            free(s_kv[i].data);
            s_kv[i].data = NULL;
        }
    }
}

void sa_fake_kv_clear(void)
{
    for (int i = 0; i < KV_MAX; i++) {
        free(s_kv[i].data);
        s_kv[i].data = NULL;
    }
}

int sa_fake_kv_count(void)
{
    int n = 0;
    for (int i = 0; i < KV_MAX; i++) {
        n += s_kv[i].data != NULL;
    }
    return n;
}

/* ------------------------------------------------------------------ crypto (OpenSSL) */

typedef struct {
    EVP_MD_CTX *c;
    bool bad;
} hash_t;

/* Out-of-memory injection: after sa_fake.hash_fail_skip more successful calls, the next
 * sa_fake.hash_fail calls fail. */
void *sa_hash_begin(int alg)
{
    if (sa_fake.hash_fail > 0) {
        if (sa_fake.hash_fail_skip > 0) {
            sa_fake.hash_fail_skip--;
        } else {
            sa_fake.hash_fail--;
            return NULL;
        }
    }
    hash_t *h = sa_calloc_big(1, sizeof(*h));   /* PSRAM on the device, as port_idf.c */
    if (!h) {
        return NULL;
    }
    h->c = EVP_MD_CTX_new();
    if (!h->c || EVP_DigestInit_ex(h->c, alg == SA_HASH_MD5 ? EVP_md5() : EVP_sha1(), NULL) != 1) {
        EVP_MD_CTX_free(h->c);
        sa_free(h);
        return NULL;
    }
    return h;
}

void sa_hash_update(void *p, const void *data, size_t len)
{
    hash_t *h = p;
    if (h && !h->bad && EVP_DigestUpdate(h->c, data, len) != 1) {
        h->bad = true;
    }
}

bool sa_hash_end(void *p, uint8_t out[20])
{
    hash_t *h = p;
    memset(out, 0, 20);
    if (!h) {
        return false;
    }
    unsigned n = 0;
    bool ok = !h->bad && EVP_DigestFinal_ex(h->c, out, &n) == 1;
    EVP_MD_CTX_free(h->c);
    sa_free(h);
    if (!ok) {
        memset(out, 0, 20);
    }
    return ok;
}

bool sa_hmac(int alg, const uint8_t *key, size_t key_len, const uint8_t *msg, size_t len, uint8_t out[20])
{
    unsigned n = 20;
    return HMAC(alg == SA_HASH_MD5 ? EVP_md5() : EVP_sha1(), key, (int)key_len, msg, len, out, &n) != NULL;
}

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
bool sa_des_cbc_encrypt(const uint8_t key[8], const uint8_t iv[8], const uint8_t *in, uint8_t *out, size_t len)
{
    DES_cblock k, v;
    DES_key_schedule ks;
    memcpy(k, key, 8);
    memcpy(v, iv, 8);
    DES_set_key_unchecked(&k, &ks);
    DES_ncbc_encrypt(in, out, (long)len, &ks, &v, DES_ENCRYPT);
    return true;
}

bool sa_aes128_cfb_encrypt(const uint8_t key[16], const uint8_t iv[16], const uint8_t *in, uint8_t *out, size_t len)
{
    AES_KEY k;
    uint8_t v[16];
    int num = 0;
    memcpy(v, iv, 16);
    AES_set_encrypt_key(key, 128, &k);
    AES_cfb128_encrypt(in, out, len, &k, v, &num, AES_ENCRYPT);
    return true;
}
#pragma GCC diagnostic pop

/* ------------------------------------------------------------------ board and live state */

/* Default fake board: e-paper identity (8 MB flash and PSRAM), like the host build's entity
 * table (no SIMSTATION_BOARD_GEEK). */
void sa_fake_reset(void)
{
    memset(&sa_fake, 0, sizeof(sa_fake));
    static const uint8_t mac[6] = { 0x24, 0x0A, 0xC4, 0x11, 0x22, 0x33 };
    memcpy(sa_fake.board.mac_sta, mac, 6);
    memcpy(sa_fake.board.mac_base, mac, 6);
    memcpy(sa_fake.board.mac_ap, mac, 6);
    sa_fake.board.mac_ap[5]++;
    strcpy(sa_fake.board.fw_version, "v0.10-test");
    strcpy(sa_fake.board.idf_version, "v5.5.6");
    strcpy(sa_fake.board.chip_rev, "v0.2");
    strcpy(sa_fake.board.hostname, "simstation-154g");
    sa_fake.board.flash_mb = 8;
    sa_fake.board.psram_mb = 8;
    sa_fake.fake_clock = true;
    sa_fake.now_us = 0;
    sa_fake_kv_clear();
}

void sa_fake_advance_ms(int64_t ms) { sa_fake.now_us += ms * 1000; }

void sa_port_board(sa_board_t *out) { *out = sa_fake.board; }
void sa_port_netif_poll(sa_netif_sample_t out[2], sa_netif_sample_t final[2])
{
    memcpy(out, sa_fake.netif, sizeof(sa_fake.netif));
    memcpy(final, sa_fake.netif_final, sizeof(sa_fake.netif_final));
    memset(sa_fake.netif_final, 0, sizeof(sa_fake.netif_final));
}
void sa_port_wifi(sa_wifi_t *out) { *out = sa_fake.wifi; }
void sa_port_sensors(sa_sensors_t *out) { *out = sa_fake.sensors; }
void sa_port_battery(sa_battery_t *out) { *out = sa_fake.battery; }
void sa_port_sd(sa_sd_t *out) { *out = sa_fake.sd; }
void sa_port_ftp(sa_ftp_t *out) { *out = sa_fake.ftp; }
void sa_port_display(sa_display_t *out) { *out = sa_fake.display; }
void sa_port_mem(sa_mem_t *out) { *out = sa_fake.mem; }

bool sa_port_resolve(const char *host, uint32_t *ip)
{
    struct in_addr a;
    if (inet_aton(host, &a)) {
        *ip = a.s_addr;
        return true;
    }
    struct addrinfo hints = { .ai_family = AF_INET, .ai_socktype = SOCK_DGRAM }, *res = NULL;
    if (getaddrinfo(host, NULL, &hints, &res) == 0 && res) {
        *ip = ((struct sockaddr_in *)res->ai_addr)->sin_addr.s_addr;
        freeaddrinfo(res);
        return true;
    }
    return false;
}

/* ------------------------------------------------------------------ lwIP stand-ins */

void sa_lwip_counters(snmp_agent_counters_t *c) { (void)c; }
void sa_lwip_count_trap(void) { __atomic_fetch_add(&sa_fake.out_traps, 1, __ATOMIC_RELAXED); }

/* The system group lwIP serves on the device, then our own modules. */
bool sa_host_system_get(const uint32_t *oid, size_t len, sa_val_t *v)
{
    static const uint32_t sys[] = { 1, 3, 6, 1, 2, 1, 1 };
    if (len != 9 || memcmp(oid, sys, sizeof(sys)) || oid[8] != 0) {
        return false;
    }
    sa_lock();
    bool ok = true;
    switch (oid[7]) {
    case 1: sa_val_str(v, g_sa.sys_descr); break;
    case 2: {
        sa_oid_t o = g_sa.enterprise;
        sa_oid_append(&o, 1);
        sa_oid_append(&o, 1);
        sa_val_oid(v, o.v, o.len);
        break;
    }
    case 3: sa_val_u32(v, ASN_TIMETICKS, sa_uptime_cs()); break;
    case 4: sa_val_str(v, g_sa.cfg.sys_contact); break;
    case 5: sa_val_str(v, g_sa.cfg.sys_name); break;
    case 6: sa_val_str(v, g_sa.cfg.sys_location); break;
    case 7: sa_val_int(v, 72); break;
    default: ok = false; break;
    }
    sa_unlock();
    return ok;
}

/* Host stand-in for the lwIP-backed read in sa_lwip.c: system group plus the agent modules. */
bool snmp_agent_read_oid(const uint32_t *oid, size_t len, snmp_agent_value_t *out)
{
    return sa_host_system_get(oid, len, out) || sa_mib_read(oid, len, out);
}
#endif

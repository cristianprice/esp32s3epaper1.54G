/* Platform hooks of the SNMP agent core. port_idf.c implements them on the device (FreeRTOS,
 * NVS, mbedTLS, esp_timer, the board services); port_posix.c implements them for the host
 * unit tests (pthread, an in-memory key/value store, OpenSSL, fake board state). */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* ---- locking, time, memory ---- */

/* One recursive mutex guards the configuration and all MIB state. */
void sa_lock(void);
void sa_unlock(void);
/* Serialises "agent work": lwIP request processing and reading live values for traps (lwIP's
 * MIB-II thread synchronisation is not re-entrant). */
void sa_req_lock(void);
void sa_req_unlock(void);
/* One trap/inform call at a time. */
void sa_trap_lock(void);
void sa_trap_unlock(void);
/* Orders NVS writes of the configuration: taken before sa_lock and held across the write, so
 * sa_lock is never held while NVS writes (audit L13). */
void sa_save_lock(void);
void sa_save_unlock(void);

int64_t sa_now_us(void);              /* monotonic, since boot */
uint32_t sa_uptime_cs(void);          /* sysUpTime (hundredths of a second since boot) */
void sa_sleep_ms(uint32_t ms);
uint32_t sa_random32(void);

/* Binary signal for the trap job worker: give from any task, take with a timeout. */
void *sa_sig_create(void);                     /* NULL if no memory */
void sa_sig_give(void *sig);
bool sa_sig_take(void *sig, uint32_t ms);      /* true if given within ms (real time) */
/* Starts the "snmp_trap" worker task (once). It never writes flash or NVS: PSRAM stack on the
 * device unless SNMP_AGENT_STACK_INTERNAL. */
bool sa_worker_start(void (*fn)(void *), void *arg);

/* Big buffers (PSRAM on the device). */
void *sa_malloc_big(size_t n);
void *sa_calloc_big(size_t n, size_t size);
void sa_free(void *p);

/* ---- persistent key/value store (NVS namespace "snmp") ---- */

/* *len: buffer size in, stored size out. false if missing or too large. */
bool sa_kv_get(const char *key, void *buf, size_t *len);
bool sa_kv_set(const char *key, const void *buf, size_t len);
void sa_kv_erase(const char *key);

/* ---- crypto ---- */

enum { SA_HASH_MD5 = 1, SA_HASH_SHA1 = 2 };
/* NULL when there is no memory or the digest cannot be set up. */
void *sa_hash_begin(int alg);
/* A failed update is remembered and reported by sa_hash_end(). h may be NULL. */
void sa_hash_update(void *h, const void *data, size_t len);
/* Frees h; MD5 writes 16 bytes. false (out zeroed) when h is NULL or any step failed. */
bool sa_hash_end(void *h, uint8_t out[20]);
bool sa_hmac(int alg, const uint8_t *key, size_t key_len, const uint8_t *msg, size_t len, uint8_t out[20]);
bool sa_des_cbc_encrypt(const uint8_t key[8], const uint8_t iv[8], const uint8_t *in, uint8_t *out, size_t len);
bool sa_aes128_cfb_encrypt(const uint8_t key[16], const uint8_t iv[16], const uint8_t *in, uint8_t *out, size_t len);

/* ---- board identity ---- */

typedef struct {
    uint8_t mac_sta[6], mac_ap[6], mac_base[6];
    char fw_version[32];          /* app version */
    char idf_version[32];
    char chip_rev[16];            /* "v0.2" */
    uint32_t flash_mb, psram_mb;
    char hostname[33];            /* default sysName */
} sa_board_t;
void sa_port_board(sa_board_t *out);

/* ---- live state, sampled by the 1 s poll (never from MIB callbacks) ---- */

#define SA_NCTR 11  /* lwIP stats_mib2_netif_ctrs order: inoctets inucast innucast indiscards
                       inerrors inunknownprotos outoctets outucast outnucast outdiscards outerrors */

typedef struct {
    bool present;          /* lwIP netif exists (added) */
    uint32_t gen;          /* changes whenever the netif is (re-)added */
    uint32_t ctr[SA_NCTR];
} sa_netif_sample_t;

typedef enum { SA_WIFI_STA = 0, SA_WIFI_AP = 1 } sa_wifi_mode_t;
/* PHY rates for ifSpeed */
typedef enum { SA_PHY_NONE = 0, SA_PHY_11B, SA_PHY_11G, SA_PHY_HT20, SA_PHY_HT40, SA_PHY_LR } sa_phy_t;

typedef struct {
    sa_wifi_mode_t mode;   /* active mode */
    bool sta_connected;    /* associated with an IP */
    bool sta_connecting;   /* station enabled and trying (mode STA without IP, or AP fallback probe) */
    bool ap_active;
    char ssid[33];         /* station: configured network; AP: own SSID */
    uint8_t channel;
    int8_t rssi;           /* 0 = not connected */
    uint8_t ap_clients;
    uint32_t ip;           /* active interface address, network order */
    sa_phy_t sta_phy, ap_phy;
} sa_wifi_t;

/* SHTC3 and battery readings. Boards without that hardware (ESP32-S3-GEEK) have no real
 * reading (no SHTC3 sample; sys_info reports USB power with mv -1), and their entity rows do
 * not exist, so no MIB object shows these values there. */
typedef struct {
    int status;            /* 0 = no read yet, 1 = ok, 2 = unavailable */
    int32_t temp_c100, rh_c100;
    int64_t updated_us;    /* 0 = never */
    uint16_t shtc3_id;
} sa_sensors_t;

typedef struct {
    bool valid;
    int mv;
    int64_t updated_us;
} sa_battery_t;

typedef struct {
    bool present;
    char type[8];          /* SDHC ... */
    char name[8];          /* CID product name */
    int mfg_id, oem_id, revision, mfg_year, mfg_month;
    uint32_t serial;
    uint64_t capacity_bytes, total_bytes, free_bytes;
} sa_sd_t;

typedef struct {
    bool enabled, running, read_only;
    int sessions;
} sa_ftp_t;

typedef struct {
    bool refreshing;
    int screen;            /* 1 image, 2 status */
    uint32_t refresh_count;
} sa_display_t;

typedef struct {
    uint32_t heap_free, heap_min_free, internal_free, internal_min_free, psram_free, psram_total;
} sa_mem_t;

/* [0] = station, [1] = soft-AP. final[i].present: the netif was removed since the last poll
 * and final[i] holds its counters sampled right before the removal (same gen as before). */
void sa_port_netif_poll(sa_netif_sample_t out[2], sa_netif_sample_t final[2]);
void sa_port_wifi(sa_wifi_t *out);
void sa_port_sensors(sa_sensors_t *out);
void sa_port_battery(sa_battery_t *out);
void sa_port_sd(sa_sd_t *out);
void sa_port_ftp(sa_ftp_t *out);
void sa_port_display(sa_display_t *out);
void sa_port_mem(sa_mem_t *out);

/* Network: resolve an IPv4 host name (dotted, DNS, mDNS .local). */
bool sa_port_resolve(const char *host, uint32_t *ip_net_order);

/* ---- device only (port_idf.c, used by sa_lwip.c) ---- */

/* ifIndex of a lwIP netif: 1 station, 2 soft-AP, 0 anything else. Called in the tcpip thread. */
int sa_port_netif_ifindex(const void *netif);
/* Registers the netif add/remove hook and the sd_service listener (0 = ESP_OK). */
int sa_port_start(void);

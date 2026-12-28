/* ESP-IDF implementation of sa_port.h: FreeRTOS mutexes, NVS (namespace "snmp"), mbedTLS,
 * esp_timer, PSRAM allocations, and the board services sampled by the 1 s poll.
 *
 * Callers: the snmp_agent task (requests, poll), the snmp_trap worker, and API callers (httpd,
 * MCP, app_main). The four locks are recursive mutexes created on first use. NVS writes
 * (sa_kv_set/erase) only happen from API callers with internal stacks, never from the agent's
 * PSRAM-stack tasks. Big buffers and hash contexts go to PSRAM (sa_malloc_big).
 *
 * Per board: nothing here is board-specific at compile time. On the ESP32-S3-GEEK there is no
 * SHTC3 sample and sys_info reports USB power without a battery voltage; the agent samples them
 * anyway, but the entity rows that would show them do not exist on that board
 * (sa_mib_entity.c). */
#include <arpa/inet.h>
#include <string.h>
#include "display_svc.h"
#include "esp_app_desc.h"
#include "esp_chip_info.h"
#include "esp_flash.h"
#include "esp_heap_caps.h"
#include "esp_idf_version.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_netif_net_stack.h"
#include "esp_psram.h"
#include "esp_random.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "ftp_server.h"
#include "lwip/netdb.h"
#include "lwip/netif.h"
#include "lwip/priv/tcpip_priv.h"
#include "lwip/tcpip.h"
#include "mbedtls/cipher.h"
#include "mbedtls/md.h"
#include "net_services.h"
#include "nvs.h"
#include "sa_internal.h"
#include "sd_service.h"
#include "sensors.h"
#include "sys_info.h"
#include "wifi_manager.h"

#if !MIB2_STATS || !LWIP_STATS
#error "snmp_agent needs CONFIG_LWIP_STATS=y and MIB2_STATS=1 build-wide (per-netif counters)"
#endif

#define NVS_NS "snmp"

/* ------------------------------------------------------------------ locks, time, memory */

static SemaphoreHandle_t s_lock, s_req, s_trap, s_save;
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;

/* Lazy creation, safe against two tasks racing on first use: the loser deletes its mutex. */
static SemaphoreHandle_t get_mutex(SemaphoreHandle_t *m)
{
    if (!*m) {
        SemaphoreHandle_t n = xSemaphoreCreateRecursiveMutex();
        taskENTER_CRITICAL(&s_mux);
        if (!*m) {
            *m = n;
            n = NULL;
        }
        taskEXIT_CRITICAL(&s_mux);
        if (n) {
            vSemaphoreDelete(n);
        }
    }
    return *m;
}

void sa_lock(void) { xSemaphoreTakeRecursive(get_mutex(&s_lock), portMAX_DELAY); }
void sa_unlock(void) { xSemaphoreGiveRecursive(s_lock); }
void sa_req_lock(void) { xSemaphoreTakeRecursive(get_mutex(&s_req), portMAX_DELAY); }
void sa_req_unlock(void) { xSemaphoreGiveRecursive(s_req); }
void sa_trap_lock(void) { xSemaphoreTakeRecursive(get_mutex(&s_trap), portMAX_DELAY); }
void sa_trap_unlock(void) { xSemaphoreGiveRecursive(s_trap); }
void sa_save_lock(void) { xSemaphoreTakeRecursive(get_mutex(&s_save), portMAX_DELAY); }
void sa_save_unlock(void) { xSemaphoreGiveRecursive(s_save); }

int64_t sa_now_us(void) { return esp_timer_get_time(); }
/* same base as lwIP's sysUpTime (sys_now() / 10); wraps after about 497 days like TimeTicks */
uint32_t sa_uptime_cs(void) { return (uint32_t)(esp_timer_get_time() / 10000); }
void sa_sleep_ms(uint32_t ms) { vTaskDelay(pdMS_TO_TICKS(ms) ? pdMS_TO_TICKS(ms) : 1); }
uint32_t sa_random32(void) { return esp_random(); }

void *sa_sig_create(void) { return xSemaphoreCreateBinary(); }
void sa_sig_give(void *sig) { xSemaphoreGive((SemaphoreHandle_t)sig); }
bool sa_sig_take(void *sig, uint32_t ms) { return xSemaphoreTake((SemaphoreHandle_t)sig, pdMS_TO_TICKS(ms)) == pdTRUE; }

/* The trap worker: DNS, sockets, key localization and dataset lookups (snmp_sim), the same
 * call path as the snmp_agent task, hence the same stack size. */
#ifndef SNMP_AGENT_TRAP_TASK_STACK
#define SNMP_AGENT_TRAP_TASK_STACK 10240
#endif
#ifndef SNMP_AGENT_TRAP_TASK_PRIO
#define SNMP_AGENT_TRAP_TASK_PRIO 4
#endif

bool sa_worker_start(void (*fn)(void *), void *arg)
{
#if SNMP_AGENT_STACK_INTERNAL
    return xTaskCreate(fn, "snmp_trap", SNMP_AGENT_TRAP_TASK_STACK, arg, SNMP_AGENT_TRAP_TASK_PRIO, NULL) == pdPASS;
#else
    return xTaskCreatePinnedToCoreWithCaps(fn, "snmp_trap", SNMP_AGENT_TRAP_TASK_STACK, arg, SNMP_AGENT_TRAP_TASK_PRIO,
                                           NULL, tskNO_AFFINITY, MALLOC_CAP_SPIRAM) == pdPASS;
#endif
}

/* PSRAM first; falls back to internal RAM when PSRAM is exhausted (audit M13, left open). */
void *sa_malloc_big(size_t n)
{
    void *p = heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return p ? p : malloc(n);
}

void *sa_calloc_big(size_t n, size_t size)
{
    void *p = heap_caps_calloc(n, size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return p ? p : calloc(n, size);
}

void sa_free(void *p) { free(p); }

/* ------------------------------------------------------------------ NVS */

/* Reads the size first, so a stored blob larger than buf is refused instead of truncated. */
bool sa_kv_get(const char *key, void *buf, size_t *len)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        return false;
    }
    size_t need = 0;
    bool ok = nvs_get_blob(h, key, NULL, &need) == ESP_OK && need <= *len && nvs_get_blob(h, key, buf, &need) == ESP_OK;
    if (ok) {
        *len = need;
    }
    nvs_close(h);
    return ok;
}

bool sa_kv_set(const char *key, const void *buf, size_t len)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        return false;
    }
    bool ok = nvs_set_blob(h, key, buf, len) == ESP_OK && nvs_commit(h) == ESP_OK;
    nvs_close(h);
    return ok;
}

void sa_kv_erase(const char *key)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        if (nvs_erase_key(h, key) == ESP_OK) {
            nvs_commit(h);
        }
        nvs_close(h);
    }
}

/* ------------------------------------------------------------------ crypto (mbedTLS) */

typedef struct {
    mbedtls_md_context_t c;
    bool bad;   /* an update failed */
} hash_t;

/* Every step is checked: a digest computed after a failed setup (out of memory) would be a
 * wrong key that gets cached and saved (audit M10). */
void *sa_hash_begin(int alg)
{
    /* PSRAM like mbedTLS's own contexts (CONFIG_MBEDTLS_EXTERNAL_MEM_ALLOC): a key derivation
     * in a trap job leaves no small internal allocation behind */
    hash_t *h = sa_calloc_big(1, sizeof(*h));
    if (!h) {
        return NULL;
    }
    mbedtls_md_init(&h->c);
    const mbedtls_md_info_t *info = mbedtls_md_info_from_type(alg == SA_HASH_MD5 ? MBEDTLS_MD_MD5 : MBEDTLS_MD_SHA1);
    if (!info || mbedtls_md_setup(&h->c, info, 0) != 0 || mbedtls_md_starts(&h->c) != 0) {
        mbedtls_md_free(&h->c);
        sa_free(h);
        return NULL;
    }
    return h;
}

void sa_hash_update(void *p, const void *data, size_t len)
{
    hash_t *h = p;
    if (h && !h->bad && mbedtls_md_update(&h->c, data, len) != 0) {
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
    bool ok = !h->bad && mbedtls_md_finish(&h->c, out) == 0;
    mbedtls_md_free(&h->c);
    sa_free(h);
    if (!ok) {
        memset(out, 0, 20);
    }
    return ok;
}

bool sa_hmac(int alg, const uint8_t *key, size_t key_len, const uint8_t *msg, size_t len, uint8_t out[20])
{
    const mbedtls_md_info_t *info = mbedtls_md_info_from_type(alg == SA_HASH_MD5 ? MBEDTLS_MD_MD5 : MBEDTLS_MD_SHA1);
    if (!info || mbedtls_md_hmac(info, key, key_len, msg, len, out) != 0) {
        memset(out, 0, 20);
        return false;
    }
    return true;
}

/* One-shot encrypt with a fresh context: DES-CBC (RFC 3414 8.1, no padding: the caller pads to
 * 8 bytes) or AES-128-CFB (RFC 3826). false unless exactly len bytes came out. */
static bool cipher(mbedtls_cipher_type_t type, const uint8_t *key, int key_bits, const uint8_t *iv, size_t iv_len,
                   const uint8_t *in, uint8_t *out, size_t len)
{
    const mbedtls_cipher_info_t *info = mbedtls_cipher_info_from_type(type);
    if (!info) {
        return false;   /* DES needs CONFIG_MBEDTLS_DES_C=y */
    }
    mbedtls_cipher_context_t c;
    mbedtls_cipher_init(&c);
    size_t olen = 0, flen = 0;
    bool ok = mbedtls_cipher_setup(&c, info) == 0 && mbedtls_cipher_setkey(&c, key, key_bits, MBEDTLS_ENCRYPT) == 0 &&
              (type != MBEDTLS_CIPHER_DES_CBC || mbedtls_cipher_set_padding_mode(&c, MBEDTLS_PADDING_NONE) == 0) &&
              mbedtls_cipher_set_iv(&c, iv, iv_len) == 0 && mbedtls_cipher_reset(&c) == 0 &&
              mbedtls_cipher_update(&c, in, len, out, &olen) == 0 && mbedtls_cipher_finish(&c, out + olen, &flen) == 0 &&
              olen + flen == len;
    mbedtls_cipher_free(&c);
    return ok;
}

bool sa_des_cbc_encrypt(const uint8_t key[8], const uint8_t iv[8], const uint8_t *in, uint8_t *out, size_t len)
{
    return cipher(MBEDTLS_CIPHER_DES_CBC, key, 64, iv, 8, in, out, len);
}

bool sa_aes128_cfb_encrypt(const uint8_t key[16], const uint8_t iv[16], const uint8_t *in, uint8_t *out, size_t len)
{
    return cipher(MBEDTLS_CIPHER_AES_128_CFB128, key, 128, iv, 16, in, out, len);
}

/* ------------------------------------------------------------------ board identity */

/* Board identity for sysDescr, entPhysicalTable and the automatic engine ID (STA MAC). */
void sa_port_board(sa_board_t *out)
{
    memset(out, 0, sizeof(*out));
    esp_read_mac(out->mac_sta, ESP_MAC_WIFI_STA);
    esp_read_mac(out->mac_ap, ESP_MAC_WIFI_SOFTAP);
    esp_efuse_mac_get_default(out->mac_base);
    snprintf(out->fw_version, sizeof(out->fw_version), "%s", esp_app_get_description()->version);
    snprintf(out->idf_version, sizeof(out->idf_version), "%s", esp_get_idf_version());
    esp_chip_info_t ci;
    esp_chip_info(&ci);
    snprintf(out->chip_rev, sizeof(out->chip_rev), "v%d.%d", ci.revision / 100, ci.revision % 100);
    uint32_t flash = 0;
    esp_flash_get_size(NULL, &flash);
    out->flash_mb = flash >> 20;
    out->psram_mb = (uint32_t)(esp_psram_get_size() >> 20);
    const char *h = net_services_hostname();
    snprintf(out->hostname, sizeof(out->hostname), "%s", h && *h ? h : NET_DEFAULT_HOSTNAME);
}

/* ------------------------------------------------------------------ netif counters */

typedef struct {
    struct tcpip_api_call_data call;
    sa_netif_sample_t out[2];
} poll_call_t;

static uint32_t s_gen[2];                 /* bumped when the netif is (re-)added */
static sa_netif_sample_t s_final[2];      /* counters sampled at removal, guarded by s_mux */
static bool s_hooked;

NETIF_DECLARE_EXT_CALLBACK(s_netif_cb)

/* 0 = station netif, 1 = soft-AP netif, -1 = another netif (loopback) or NULL. */
static int which(const struct netif *n)
{
    for (int i = 0; i < 2; i++) {
        esp_netif_t *e = wifi_manager_netif(i == 0);
        if (n && e && esp_netif_get_netif_impl(e) == n) {
            return i;
        }
    }
    return -1;
}

int sa_port_netif_ifindex(const void *netif)
{
    int i = which(netif);
    return i < 0 ? 0 : i + 1;
}

static void sample(const struct netif *n, uint32_t gen, sa_netif_sample_t *s)
{
    const struct stats_mib2_netif_ctrs *c = &n->mib2_counters;
    s->present = true;
    s->gen = gen;
    s->ctr[SA_C_INOCT] = c->ifinoctets;
    s->ctr[SA_C_INUCAST] = c->ifinucastpkts;
    s->ctr[SA_C_INNUCAST] = c->ifinnucastpkts;
    s->ctr[SA_C_INDISC] = c->ifindiscards;
    s->ctr[SA_C_INERR] = c->ifinerrors;
    s->ctr[SA_C_INUNK] = c->ifinunknownprotos;
    s->ctr[SA_C_OUTOCT] = c->ifoutoctets;
    s->ctr[SA_C_OUTUCAST] = c->ifoutucastpkts;
    s->ctr[SA_C_OUTNUCAST] = c->ifoutnucastpkts;
    s->ctr[SA_C_OUTDISC] = c->ifoutdiscards;
    s->ctr[SA_C_OUTERR] = c->ifouterrors;
}

/* Generation of a netif instance: the add counter plus lwIP's netif number, so a re-created
 * netif never looks like the old one to sa_ifctr_update (counter restart from 0). */
static uint32_t gen_of(int i, const struct netif *n)
{
    return s_gen[i] << 8 | n->num;
}

/* ESP-IDF's Wi-Fi glue (esp_netif wlanif.c) never updates netif->mib2_counters: in lwIP only
 * the drivers do (MIB2_STATS_NETIF_ADD), the core does not, so with MIB2_STATS=1 alone every
 * interface counter stayed 0. The agent counts itself: it wraps netif->input (called by
 * wlanif_input in the Wi-Fi RX task) and netif->linkoutput (called from the tcpip thread) of
 * the two Wi-Fi netifs. Each direction has a single writer; the 1 s poll reads the 32-bit
 * fields in the tcpip thread. A re-created netif is wrapped again on LWIP_NSC_NETIF_ADDED or
 * by the next poll. A slot is never cleared, so late frames on a removed netif still reach
 * its original functions. */
typedef struct {
    struct netif *n;
    netif_input_fn in;
    netif_linkoutput_fn out;
} wrap_t;
static wrap_t s_wrap[2];

static inline bool l2_multicast(const struct pbuf *p)
{
    return p->len >= 1 && (((const uint8_t *)p->payload)[0] & 1);
}

static const wrap_t *wrap_of(const struct netif *n)
{
    for (int i = 0; i < 2; i++) {
        if (s_wrap[i].n == n) {
            return &s_wrap[i];
        }
    }
    return NULL;
}

static err_t count_input(struct pbuf *p, struct netif *n)
{
    const wrap_t *w = wrap_of(n);
    if (!w || !w->in) {
        pbuf_free(p);  // only while a slot is being re-assigned to a re-created netif
        return ERR_OK;
    }
    const u16_t len = p->tot_len;
    const bool multi = l2_multicast(p);
    const err_t err = w->in(p, n);
    if (err == ERR_OK) {
        n->mib2_counters.ifinoctets += len;
        if (multi) {
            n->mib2_counters.ifinnucastpkts++;
        } else {
            n->mib2_counters.ifinucastpkts++;
        }
    } else {
        n->mib2_counters.ifindiscards++;
    }
    return err;
}

static err_t count_linkoutput(struct netif *n, struct pbuf *p)
{
    const wrap_t *w = wrap_of(n);
    if (!w || !w->out) {
        return ERR_IF;
    }
    const u16_t len = p->tot_len;
    const bool multi = l2_multicast(p);
    const err_t err = w->out(n, p);
    if (err == ERR_OK) {
        n->mib2_counters.ifoutoctets += len;
        if (multi) {
            n->mib2_counters.ifoutnucastpkts++;
        } else {
            n->mib2_counters.ifoutucastpkts++;
        }
    } else {
        n->mib2_counters.ifoutdiscards++;
    }
    return err;
}

/* tcpip thread only */
static void wrap_netif(int i, struct netif *n)
{
    if (s_wrap[i].n == n && n->input == count_input && n->linkoutput == count_linkoutput) {
        return;
    }
    const wrap_t w = {
        .n = n,
        .in = n->input == count_input ? s_wrap[i].in : n->input,
        .out = n->linkoutput == count_linkoutput ? s_wrap[i].out : n->linkoutput,
    };
    s_wrap[i] = w;  // the slot first, then the pointers that lead to it
    n->input = count_input;
    n->linkoutput = count_linkoutput;
}

/* lwIP netif extended callback (tcpip thread): keeps the last counters of a netif that is
 * removed (mode switch), and wraps a newly added one. */
static void netif_cb(struct netif *netif, netif_nsc_reason_t reason, const netif_ext_callback_args_t *args)
{
    (void)args;
    int i = which(netif);
    if (i < 0) {
        return;
    }
    if (reason & LWIP_NSC_NETIF_REMOVED) {
        sa_netif_sample_t s;
        sample(netif, gen_of(i, netif), &s);
        taskENTER_CRITICAL(&s_mux);
        s_final[i] = s;
        taskEXIT_CRITICAL(&s_mux);
    }
    if (reason & LWIP_NSC_NETIF_ADDED) {
        s_gen[i]++;
        wrap_netif(i, netif);
    }
}

static bool in_list(const struct netif *n)
{
    struct netif *x;
    NETIF_FOREACH(x) {
        if (x == n) {
            return true;
        }
    }
    return false;
}

/* Runs in the tcpip thread (tcpip_api_call): registers the netif callback once, (re)wraps the
 * Wi-Fi netifs and samples their counters. A netif pointer from esp_netif is only used while it
 * is in lwIP's list. */
static err_t poll_fn(struct tcpip_api_call_data *call)
{
    poll_call_t *pc = (poll_call_t *)call;
    if (!s_hooked) {
        netif_add_ext_callback(&s_netif_cb, netif_cb);
        s_hooked = true;
    }
    for (int i = 0; i < 2; i++) {
        esp_netif_t *e = wifi_manager_netif(i == 0);
        struct netif *n = e ? esp_netif_get_netif_impl(e) : NULL;
        memset(&pc->out[i], 0, sizeof(pc->out[i]));
        if (n && in_list(n)) {
            wrap_netif(i, n);
            sample(n, gen_of(i, n), &pc->out[i]);
        }
    }
    return ERR_OK;
}

/* Blocks until the tcpip thread ran poll_fn; must be called without sa_lock held. */
void sa_port_netif_poll(sa_netif_sample_t out[2], sa_netif_sample_t final[2])
{
    poll_call_t pc;
    memset(&pc, 0, sizeof(pc));
    tcpip_api_call(poll_fn, &pc.call);
    memcpy(out, pc.out, sizeof(pc.out));
    taskENTER_CRITICAL(&s_mux);
    memcpy(final, s_final, sizeof(s_final));
    memset(s_final, 0, sizeof(s_final));
    taskEXIT_CRITICAL(&s_mux);
}

/* ------------------------------------------------------------------ services */

/* Negotiated PHY of the station link, for ifSpeed / ifHighSpeed. */
static sa_phy_t sta_phy(void)
{
    wifi_phy_mode_t m;
    if (esp_wifi_sta_get_negotiated_phymode(&m) != ESP_OK) {
        return SA_PHY_NONE;
    }
    switch (m) {
    case WIFI_PHY_MODE_11B: return SA_PHY_11B;
    case WIFI_PHY_MODE_11G: return SA_PHY_11G;
    case WIFI_PHY_MODE_HT40: return SA_PHY_HT40;
    case WIFI_PHY_MODE_LR: return SA_PHY_LR;
    default: return SA_PHY_HT20;
    }
}

static sa_phy_t ap_phy(void)
{
    uint8_t proto = 0;
    if (esp_wifi_get_protocol(WIFI_IF_AP, &proto) != ESP_OK) {
        return SA_PHY_NONE;
    }
    if (proto & WIFI_PROTOCOL_11N) {
        wifi_bandwidth_t bw = WIFI_BW_HT20;
        esp_wifi_get_bandwidth(WIFI_IF_AP, &bw);
        return bw == WIFI_BW_HT40 ? SA_PHY_HT40 : SA_PHY_HT20;
    }
    return (proto & WIFI_PROTOCOL_11G) ? SA_PHY_11G : SA_PHY_11B;
}

void sa_port_wifi(sa_wifi_t *out)
{
    memset(out, 0, sizeof(*out));
    wifi_mgr_status_t st;
    wifi_manager_get_status(&st);
    out->mode = st.mode == WIFI_MGR_MODE_AP ? SA_WIFI_AP : SA_WIFI_STA;
    out->sta_connected = st.sta_connected;
    out->sta_connecting = (st.mode == WIFI_MGR_MODE_STA && !st.sta_connected) || st.sta_probe;
    out->ap_active = st.ap_active;
    snprintf(out->ssid, sizeof(out->ssid), "%s", out->mode == SA_WIFI_AP ? st.ap_ssid : st.sta_ssid);
    out->ap_clients = st.ap_clients;
    struct in_addr a;
    if (inet_aton(st.sta_connected ? st.sta_ip : st.ap_ip, &a)) {
        out->ip = a.s_addr;
    }
    uint8_t ch = 0;
    wifi_second_chan_t second;
    if ((st.sta_connected || st.ap_active) && esp_wifi_get_channel(&ch, &second) == ESP_OK) {
        out->channel = ch;
    }
    if (st.sta_connected) {
        out->rssi = (int8_t)wifi_manager_rssi();
        out->sta_phy = sta_phy();
    }
    if (st.ap_active) {
        out->ap_phy = ap_phy();
    }
}

void sa_port_sensors(sa_sensors_t *out)
{
    sensors_reading_t r;
    sensors_get(&r);
    out->status = r.status == SENSORS_OK ? 1 : r.status == SENSORS_UNAVAILABLE ? 2 : 0;
    out->temp_c100 = r.temp_c100;
    out->rh_c100 = r.rh_c100;
    out->updated_us = r.updated_us;
    out->shtc3_id = sensors_shtc3_id();
}

void sa_port_battery(sa_battery_t *out)
{
    sys_battery_t b;
    sys_info_battery(&b);
    out->valid = b.valid;
    out->mv = b.mv;
    out->updated_us = b.updated_us;
}

void sa_port_sd(sa_sd_t *out)
{
    sd_info_t i;
    sd_get_info(&i);
    memset(out, 0, sizeof(*out));
    out->present = i.present && i.mounted;
    if (!out->present) {
        return;
    }
    snprintf(out->type, sizeof(out->type), "%s", i.type);
    snprintf(out->name, sizeof(out->name), "%s", i.name);
    out->mfg_id = i.mfg_id;
    out->oem_id = i.oem_id;
    out->revision = i.revision;
    out->mfg_year = i.mfg_year;
    out->mfg_month = i.mfg_month;
    out->serial = i.serial;
    out->capacity_bytes = i.capacity_bytes;
    out->total_bytes = i.total_bytes;
    out->free_bytes = i.free_valid ? i.free_bytes : 0;
}

void sa_port_ftp(sa_ftp_t *out)
{
    ftp_status_t s;
    ftp_server_get_status(&s);
    out->enabled = s.cfg.enabled;
    out->running = s.running;
    out->read_only = s.cfg.read_only;
    out->sessions = s.sessions;
}

void sa_port_display(sa_display_t *out)
{
    display_state_t s;
    display_svc_get_state(&s);
    out->refreshing = s.refreshing;
    out->screen = s.screen == DISPLAY_SCREEN_STATUS ? 2 : 1;
    out->refresh_count = s.refresh_count;
}

void sa_port_mem(sa_mem_t *out)
{
    out->heap_free = (uint32_t)heap_caps_get_free_size(MALLOC_CAP_DEFAULT);
    out->heap_min_free = (uint32_t)heap_caps_get_minimum_free_size(MALLOC_CAP_DEFAULT);
    out->internal_free = (uint32_t)heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    out->internal_min_free = (uint32_t)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL);
    out->psram_free = (uint32_t)heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    out->psram_total = (uint32_t)heap_caps_get_total_size(MALLOC_CAP_SPIRAM);
}

/* Trap receivers: dotted IPv4 first, then a blocking DNS / mDNS lookup (trap path only). */
bool sa_port_resolve(const char *host, uint32_t *ip)
{
    struct in_addr a;
    if (inet_aton(host, &a)) {
        *ip = a.s_addr;
        return true;
    }
    /* DNS, and mDNS for *.local (CONFIG_LWIP_DNS_SUPPORT_MDNS_QUERIES) */
    struct addrinfo hints = { .ai_family = AF_INET, .ai_socktype = SOCK_DGRAM }, *res = NULL;
    if (getaddrinfo(host, NULL, &hints, &res) == 0 && res) {
        *ip = ((struct sockaddr_in *)res->ai_addr)->sin_addr.s_addr;
        freeaddrinfo(res);
        return true;
    }
    return false;
}

/* ------------------------------------------------------------------ start */

static void on_sd(sd_event_t ev, void *arg)
{
    (void)arg;
    sa_poll_sd_event(ev == SD_EVENT_INSERTED);
}

int sa_port_start(void)
{
    return sd_service_on_event(on_sd, NULL);
}

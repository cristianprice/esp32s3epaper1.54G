/* Host unit tests for components/snmp_agent (portable core). Run: make test
 *
 * Built with ASan/UBSan against the agent core and its POSIX port (port_posix.c), which replaces
 * the board with sa_fake: Wi-Fi, SD card, sensors, battery, memory, key/value store and an optional
 * fake clock (sa_fake_advance_ms); crypto comes from OpenSSL (-lcrypto). Groups: request
 * pre-parse and limits, USM keys and engine ID, configuration and users, interface counters and
 * IF-MIB, ENTITY-MIB and sensors, walk order, JSON front end, and traps/informs sent to a loopback
 * UDP listener (trap jobs need the real clock). Checks are non-fatal; exit code 1 if any failed. */
#include <arpa/inet.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>
#include "port_posix.h"
#include "sa_ber.h"
#include "sa_internal.h"
#include "snmp_agent_json.h"
#include "snmp_frames.h"

static int s_fail, s_checks;

/* Non-fatal checks: count, print the failing expression, carry on. */
#define CHECK(c)                                                              \
    do {                                                                      \
        s_checks++;                                                           \
        if (!(c)) {                                                           \
            s_fail++;                                                         \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);      \
        }                                                                     \
    } while (0)

#define CHECK_EQ(a, b)                                                                              \
    do {                                                                                            \
        long long _a = (long long)(a), _b = (long long)(b);                                         \
        s_checks++;                                                                                 \
        if (_a != _b) {                                                                             \
            s_fail++;                                                                               \
            fprintf(stderr, "FAIL %s:%d: %s == %s (%lld != %lld)\n", __FILE__, __LINE__, #a, #b, _a, _b); \
        }                                                                                           \
    } while (0)

/* Lower-case hex of n bytes into out (2n + 1 chars). */
static void hex(const uint8_t *p, size_t n, char *out) { sa_hex(p, n, out); }

/* Fresh fake board (empty store) and a fresh agent. */
static void boot(void)
{
    sa_fake_reset();
    CHECK_EQ(snmp_agent_init(), ESP_OK);
}

/* re-init the agent on the same store, like a reboot */
static void reboot(void)
{
    sa_fake.now_us = 0;
    CHECK_EQ(snmp_agent_init(), ESP_OK);
}

/* MIB read helpers by dotted OID. On a missing OID get_int returns -999999, get_u 0xDEADBEEF and
 * get_str "<none>" (get_str uses a static buffer). */
static bool get_oid(const char *oid, sa_val_t *v)
{
    sa_oid_t o;
    if (!sa_oid_parse(oid, &o)) {
        return false;
    }
    return snmp_agent_read_oid(o.v, o.len, v);
}

static int32_t get_int(const char *oid)
{
    sa_val_t v;
    if (!get_oid(oid, &v)) {
        return -999999;
    }
    return v.v.i32;
}

static uint64_t get_u(const char *oid)
{
    sa_val_t v;
    if (!get_oid(oid, &v)) {
        return 0xDEADBEEF;
    }
    return v.type == ASN_COUNTER64 ? v.v.u64 : v.v.u32;
}

static const char *get_str(const char *oid)
{
    static char buf[300];
    sa_val_t v;
    if (!get_oid(oid, &v)) {
        return "<none>";
    }
    memcpy(buf, v.v.bytes, v.len);
    buf[v.len] = 0;
    return buf;
}

/* ------------------------------------------------------------------ USM */

/* USM primitives against published vectors: key localization (RFC 3414 A.3) and HMAC-96. */
static void test_key_localization(void)
{
    /* RFC 3414 A.3.1 / A.3.2: password "maplesyrup", engine ID 00..02 */
    const uint8_t eid[12] = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 2 };
    uint8_t k[20];
    char h[41];
    sa_usm_localize(SNMP_AGENT_AUTH_MD5, "maplesyrup", 10, eid, 12, k);
    hex(k, 16, h);
    CHECK(!strcmp(h, "526f5eed9fcce26f8964c2930787d82b"));
    sa_usm_localize(SNMP_AGENT_AUTH_SHA, "maplesyrup", 10, eid, 12, k);
    hex(k, 20, h);
    CHECK(!strcmp(h, "6695febc9288e36282235fc7151f128497b38f3f"));
    /* cached path gives the same key */
    sa_usm_localize(SNMP_AGENT_AUTH_SHA, "maplesyrup", 10, eid, 12, k);
    hex(k, 20, h);
    CHECK(!strcmp(h, "6695febc9288e36282235fc7151f128497b38f3f"));
    /* RFC 2202 HMAC-MD5 test case 2 / HMAC-SHA1 test case 2, truncated to 96 bits */
    uint8_t key[20] = "Jefe", out[12];
    sa_usm_hmac96(SNMP_AGENT_AUTH_MD5, key, (const uint8_t *)"what do ya want for nothing?", 28, out);
    /* key "Jefe" is 4 bytes but hmac96 uses the 16-byte key (zero padded = same HMAC) */
    hex(out, 12, h);
    CHECK(!strcmp(h, "750c783e6ab0b503eaa86e31"));
    sa_usm_hmac96(SNMP_AGENT_AUTH_SHA, key, (const uint8_t *)"what do ya want for nothing?", 28, out);
    hex(out, 12, h);
    CHECK(!strcmp(h, "effcdf6ae5eb2fa2d27416d5"));
}

/* Default engine ID, engine ID hex validation and a configured engine ID. */
static void test_engine_id(void)
{
    boot();
    snmp_agent_engine_t e;
    snmp_agent_get_engine(&e);
    CHECK(!strcmp(e.id_hex, "8001869f03240ac4112233"));
    CHECK_EQ(e.id_len, 11);
    CHECK(!e.configured);
    CHECK_EQ(e.boots, 1);

    uint8_t id[32], len;
    CHECK(!sa_engine_id_from_hex("80001f88", id, &len));        /* too short (4 bytes) */
    CHECK(!sa_engine_id_from_hex("80001f8804a", id, &len));     /* odd */
    CHECK(!sa_engine_id_from_hex("0000000000", id, &len));      /* all zero */
    CHECK(!sa_engine_id_from_hex("ffffffffff", id, &len));      /* all FF */
    CHECK(sa_engine_id_from_hex("80001F880401020304", id, &len) && len == 9 && id[2] == 0x1F);

    /* boots persist and increase once per boot */
    reboot();
    snmp_agent_get_engine(&e);
    CHECK_EQ(e.boots, 2);
    reboot();
    snmp_agent_get_engine(&e);
    CHECK_EQ(e.boots, 3);

    /* enterprise change moves the automatic engine ID */
    snmp_agent_config_t c;
    char msg[128];
    snmp_agent_get_config(&c);
    strcpy(c.enterprise_oid, "1.3.6.1.4.1.8072");
    CHECK_EQ(snmp_agent_set_config(&c, msg, sizeof(msg)), ESP_OK);
    snmp_agent_get_engine(&e);
    CHECK(!strcmp(e.id_hex, "80001f8803240ac4112233"));
    strcpy(c.engine_id_hex, "800000000401020304");
    CHECK_EQ(snmp_agent_set_config(&c, msg, sizeof(msg)), ESP_OK);
    snmp_agent_get_engine(&e);
    CHECK(e.configured && !strcmp(e.id_hex, "800000000401020304"));
}

/* snmpEngineTime from the 64-bit uptime: keeps rising past the 32-bit centisecond sysUpTime
 * wrap (497 days), and at 2^31-1 s increments snmpEngineBoots and restarts at 0 (RFC 3414
 * 2.2.2), the same for the trap path (sa_engine_time) and lwIP (snmpv3_get_engine_time). */
static void test_engine_time(void)
{
    boot();
    snmp_agent_engine_t e;
    snmp_agent_get_engine(&e);
    const uint32_t boots0 = e.boots;
    sa_fake.now_us = 1000LL * 1000000;
    CHECK_EQ(sa_engine_time(), 1000);
    /* 2^32 cs = 42949672.96 s: just before and after the sysUpTime wrap */
    sa_fake.now_us = 42949672LL * 1000000;
    CHECK_EQ(sa_engine_time(), 42949672);
    sa_fake.now_us = 42949680LL * 1000000;
    CHECK_EQ(sa_engine_time(), 42949680);
    sa_fake.now_us = 100000000LL * 1000000;   /* 1157 days */
    snmp_agent_get_engine(&e);
    CHECK_EQ(e.time_s, 100000000);
    CHECK_EQ(e.boots, boots0);
    /* just below the RFC 3414 maximum, then at it: boots + 1, time restarts */
    sa_fake.now_us = (int64_t)(SA_ENGINE_TIME_MAX - 1) * 1000000;
    CHECK_EQ(sa_engine_time(), SA_ENGINE_TIME_MAX - 1);
    sa_fake.now_us = (int64_t)SA_ENGINE_TIME_MAX * 1000000;
    snmp_agent_get_engine(&e);
    CHECK_EQ(e.time_s, 0);
    CHECK_EQ(e.boots, boots0 + 1);
    sa_fake.now_us += 5LL * 1000000;
    CHECK_EQ(sa_engine_time(), 5);
    snmp_agent_get_engine(&e);
    CHECK_EQ(e.boots, boots0 + 1);
    sa_fake.now_us = 0;
}

/* ------------------------------------------------------------------ configuration */

/* Defaults, rejection of invalid settings, ifAlias / entity aliases, and persistence across a reboot. */
static void test_config(void)
{
    boot();
    snmp_agent_config_t c;
    char msg[128];
    snmp_agent_get_config(&c);
    CHECK(c.v2c_enabled && c.v3_enabled);
    CHECK(!strcmp(c.community, "public"));
    CHECK(!strcmp(c.sys_name, "simstation-154g"));

    snmp_agent_config_t bad = c;
    strcpy(bad.community, "has space");
    CHECK_EQ(snmp_agent_set_config(&bad, msg, sizeof(msg)), ESP_ERR_INVALID_ARG);
    bad = c;
    strcpy(bad.enterprise_oid, "1.3.6.1.2.1");
    CHECK_EQ(snmp_agent_set_config(&bad, msg, sizeof(msg)), ESP_ERR_INVALID_ARG);
    bad = c;
    strcpy(bad.engine_id_hex, "zz");
    CHECK_EQ(snmp_agent_set_config(&bad, msg, sizeof(msg)), ESP_ERR_INVALID_ARG);
    bad = c;
    bad.sys_location[0] = '\t';
    bad.sys_location[1] = 0;
    CHECK_EQ(snmp_agent_set_config(&bad, msg, sizeof(msg)), ESP_ERR_INVALID_ARG);
    bad = c;
    bad.v2c_enabled = bad.v3_enabled = false;
    CHECK_EQ(snmp_agent_set_config(&bad, msg, sizeof(msg)), ESP_ERR_INVALID_ARG);

    strcpy(c.community, "lab-ro");
    strcpy(c.sys_contact, "ops@example.org");
    strcpy(c.sys_location, "Lab rack 3");
    c.v2c_enabled = false;
    CHECK_EQ(snmp_agent_set_config(&c, msg, sizeof(msg)), ESP_OK);
    CHECK_EQ(snmp_agent_set_if_alias(1, "uplink"), ESP_OK);
    CHECK_EQ(snmp_agent_set_if_alias(3, "x"), ESP_ERR_NOT_FOUND);
    char longs[80];
    memset(longs, 'a', 65);
    longs[65] = 0;
    CHECK_EQ(snmp_agent_set_if_alias(2, longs), ESP_ERR_INVALID_ARG);
    CHECK_EQ(snmp_agent_set_entity_alias(1, "front-desk", "ASSET-001"), ESP_OK);
    CHECK_EQ(snmp_agent_set_entity_alias(15, NULL, "BAT-7"), ESP_OK);
    CHECK_EQ(snmp_agent_set_entity_alias(19, "x", NULL), ESP_ERR_NOT_FOUND);

    reboot();   /* everything persisted */
    snmp_agent_get_config(&c);
    CHECK(!strcmp(c.community, "lab-ro") && !c.v2c_enabled && !strcmp(c.sys_location, "Lab rack 3"));
    CHECK(!strcmp(get_str("1.3.6.1.2.1.31.1.1.1.18.1"), "uplink"));
    CHECK(!strcmp(get_str("1.3.6.1.2.1.47.1.1.1.1.14.1"), "front-desk"));
    CHECK(!strcmp(get_str("1.3.6.1.2.1.47.1.1.1.1.15.1"), "ASSET-001"));
    CHECK(!strcmp(get_str("1.3.6.1.2.1.47.1.1.1.1.15.15"), "BAT-7"));
    CHECK(!strcmp(get_str("1.3.6.1.2.1.1.6.0"), "Lab rack 3"));
    char oid[64];
    snmp_agent_get_sys_object_id(oid, sizeof(oid));
    CHECK(!strcmp(oid, "1.3.6.1.4.1.99999.1.1"));
}

/* v3 users: password rules, localized key storage, updates, engine ID change. */
static void test_users(void)
{
    boot();
    char msg[128];
    snmp_agent_user_t u = { .name = "md5user", .auth = SNMP_AGENT_AUTH_MD5, .view = "device" };
    CHECK_EQ(snmp_agent_add_user(&u, "short", NULL, msg, sizeof(msg)), ESP_ERR_INVALID_ARG);
    CHECK_EQ(snmp_agent_add_user(&u, "maplesyrup", NULL, msg, sizeof(msg)), ESP_OK);
    CHECK_EQ(snmp_agent_add_user(&u, "maplesyrup", NULL, msg, sizeof(msg)), ESP_ERR_INVALID_STATE);
    snmp_agent_user_t p = { .name = "privuser", .auth = SNMP_AGENT_AUTH_SHA, .priv = SNMP_AGENT_PRIV_AES,
                            .rw = true, .view = "core-switch" };
    CHECK_EQ(snmp_agent_add_user(&p, "authpass1", NULL, msg, sizeof(msg)), ESP_ERR_INVALID_ARG);   /* no priv pass */
    CHECK_EQ(snmp_agent_add_user(&p, "authpass1", "privpass1", msg, sizeof(msg)), ESP_OK);
    snmp_agent_user_t bad = { .name = "bad user", .auth = SNMP_AGENT_AUTH_NONE };
    CHECK_EQ(snmp_agent_add_user(&bad, NULL, NULL, msg, sizeof(msg)), ESP_ERR_INVALID_ARG);
    snmp_agent_user_t bad2 = { .name = "nopriv", .priv = SNMP_AGENT_PRIV_DES };
    CHECK_EQ(snmp_agent_add_user(&bad2, NULL, "privpass1", msg, sizeof(msg)), ESP_ERR_INVALID_ARG);
    snmp_agent_user_t bad3 = { .name = "badview", .view = "a/b" };
    CHECK_EQ(snmp_agent_add_user(&bad3, NULL, NULL, msg, sizeof(msg)), ESP_ERR_INVALID_ARG);
    snmp_agent_user_t none = { .name = "public-v3" };
    CHECK_EQ(snmp_agent_add_user(&none, NULL, NULL, msg, sizeof(msg)), ESP_OK);

    /* the stored key is the localized key, the password is not stored anywhere */
    sa_lock();
    const sa_user_t *su = sa_user_find("md5user");
    uint8_t expect[20];
    sa_usm_localize(SNMP_AGENT_AUTH_MD5, "maplesyrup", 10, g_sa.eid, g_sa.eid_len, expect);
    CHECK(su && !memcmp(su->auth_key, expect, 16));
    sa_unlock();
    for (int i = 0; i < SNMP_AGENT_MAX_USERS; i++) {
        char key[16];
        uint8_t blob[512];
        size_t len = sizeof(blob);
        snprintf(key, sizeof(key), "u%d", i & 7);
        if (sa_kv_get(key, blob, &len)) {
            CHECK(!memmem(blob, len, "maplesyrup", 10));
            CHECK(!memmem(blob, len, "privpass1", 9));
        }
    }

    snmp_agent_user_t list[8];
    CHECK_EQ(snmp_agent_list_users(list, 8), 3);
    snmp_agent_user_t g;
    CHECK_EQ(snmp_agent_get_user("privuser", &g), ESP_OK);
    CHECK(g.rw && g.priv == SNMP_AGENT_PRIV_AES && !strcmp(g.view, "core-switch") && !g.needs_password);

    /* update: change view only, keep keys */
    g.rw = false;
    strcpy(g.view, "device");
    CHECK_EQ(snmp_agent_update_user(&g, NULL, NULL, msg, sizeof(msg)), ESP_OK);
    /* changing the protocol needs the passwords */
    g.auth = SNMP_AGENT_AUTH_MD5;
    CHECK_EQ(snmp_agent_update_user(&g, NULL, NULL, msg, sizeof(msg)), ESP_ERR_INVALID_ARG);

    /* engine ID change flags the users with keys */
    snmp_agent_config_t c;
    snmp_agent_get_config(&c);
    strcpy(c.engine_id_hex, "8000000004aabbccdd");
    CHECK_EQ(snmp_agent_set_config(&c, msg, sizeof(msg)), ESP_OK);
    snmp_agent_get_user("md5user", &g);
    CHECK(g.needs_password);
    snmp_agent_get_user("public-v3", &g);
    CHECK(!g.needs_password);
    snmp_agent_get_user("md5user", &g);
    CHECK_EQ(snmp_agent_update_user(&g, NULL, NULL, msg, sizeof(msg)), ESP_ERR_INVALID_ARG);
    CHECK_EQ(snmp_agent_update_user(&g, "maplesyrup", NULL, msg, sizeof(msg)), ESP_OK);
    snmp_agent_get_user("md5user", &g);
    CHECK(!g.needs_password);

    reboot();
    CHECK_EQ(snmp_agent_list_users(list, 8), 3);
    CHECK_EQ(snmp_agent_remove_user("privuser"), ESP_OK);
    CHECK_EQ(snmp_agent_remove_user("privuser"), ESP_ERR_NOT_FOUND);
    reboot();
    CHECK_EQ(snmp_agent_list_users(list, 8), 2);
    for (int i = 0; i < 6; i++) {
        snmp_agent_user_t x = { 0 };
        snprintf(x.name, sizeof(x.name), "u%d", i);
        snmp_agent_add_user(&x, NULL, NULL, msg, sizeof(msg));
    }
    snmp_agent_user_t ninth = { .name = "ninth" };
    CHECK_EQ(snmp_agent_add_user(&ninth, NULL, NULL, msg, sizeof(msg)), ESP_ERR_NO_MEM);
}

/* audit M10: a failed key derivation (out of memory) is reported; the key is never cached,
 * stored or saved */
static void test_key_oom(void)
{
    boot();
    char msg[128];
    static const uint8_t zero[20];
    const uint8_t eid[5] = { 0x80, 0, 0, 0, 9 };
    uint8_t k[20], good[20], again[20];
    for (int skip = 0; skip < 3; skip++) {   /* the cache tag, the 1 MB hash, the final hash */
        memset(k, 0xAA, sizeof(k));
        sa_fake.hash_fail = 1;
        sa_fake.hash_fail_skip = skip;
        CHECK(!sa_usm_localize(SNMP_AGENT_AUTH_SHA, "oompass123", 10, eid, 5, k));
        CHECK(!memcmp(k, zero, 20));
        CHECK_EQ(sa_fake.hash_fail, 0);
    }
    /* nothing was cached: the next call derives the right key, and the cache then hits */
    CHECK(sa_usm_localize(SNMP_AGENT_AUTH_SHA, "oompass123", 10, eid, 5, good));
    CHECK(memcmp(good, zero, 20) != 0);
    sa_fake.hash_fail = 1;
    sa_fake.hash_fail_skip = 1;   /* the tag succeeds, a second hash would fail: must not be needed */
    CHECK(sa_usm_localize(SNMP_AGENT_AUTH_SHA, "oompass123", 10, eid, 5, again));
    CHECK(!memcmp(good, again, 20));
    sa_fake.hash_fail = 0;
    sa_fake.hash_fail_skip = 0;

    /* add_user: ESP_ERR_NO_MEM, nothing stored or saved */
    int kv0 = sa_fake_kv_count();
    snmp_agent_user_t u = { .name = "oomuser", .auth = SNMP_AGENT_AUTH_SHA, .priv = SNMP_AGENT_PRIV_AES };
    snmp_agent_user_t g;
    sa_fake.hash_fail = 1;
    sa_fake.hash_fail_skip = 1;   /* auth key: tag ok, the 1 MB hash fails */
    CHECK_EQ(snmp_agent_add_user(&u, "oomauth123", "oompriv123", msg, sizeof(msg)), ESP_ERR_NO_MEM);
    CHECK(strstr(msg, "memory") != NULL);
    CHECK_EQ(snmp_agent_get_user("oomuser", &g), ESP_ERR_NOT_FOUND);
    sa_fake.hash_fail = 1;
    sa_fake.hash_fail_skip = 3;   /* auth key derived, the priv key's tag fails */
    CHECK_EQ(snmp_agent_add_user(&u, "oomauth123", "oompriv123", msg, sizeof(msg)), ESP_ERR_NO_MEM);
    CHECK_EQ(snmp_agent_get_user("oomuser", &g), ESP_ERR_NOT_FOUND);
    CHECK_EQ(sa_fake_kv_count(), kv0);
    sa_fake.hash_fail = 0;
    sa_fake.hash_fail_skip = 0;
    CHECK_EQ(snmp_agent_add_user(&u, "oomauth123", "oompriv123", msg, sizeof(msg)), ESP_OK);

    /* update: a failure keeps the old keys, in RAM and in the store */
    uint8_t ak[20], pk[20];
    sa_lock();
    memcpy(ak, sa_user_find("oomuser")->auth_key, 20);
    memcpy(pk, sa_user_find("oomuser")->priv_key, 20);
    sa_unlock();
    sa_fake.hash_fail = 1;
    CHECK_EQ(snmp_agent_update_user(&u, "newauth123", NULL, msg, sizeof(msg)), ESP_ERR_NO_MEM);
    sa_fake.hash_fail = 0;
    reboot();
    sa_lock();
    const sa_user_t *su = sa_user_find("oomuser");
    CHECK(su && !memcmp(su->auth_key, ak, 20) && !memcmp(su->priv_key, pk, 20));
    uint8_t expect[20];
    sa_usm_localize(SNMP_AGENT_AUTH_SHA, "oomauth123", 10, g_sa.eid, g_sa.eid_len, expect);
    CHECK(su && !memcmp(su->auth_key, expect, 20));
    sa_unlock();
}

/* ------------------------------------------------------------------ interfaces */

/* 64-bit interface counter accumulation from lwIP's 32-bit counters: wraps, netif removal and
 * re-creation (detected by absence or by a new generation number). */
static void test_counters(void)
{
    sa_ifctr_t c = { 0 };
    sa_netif_sample_t s = { .present = true, .gen = 1 };
    s.ctr[SA_C_INOCT] = 0xFFFFFF00u;
    sa_ifctr_update(&c, &s);
    CHECK_EQ(c.acc[SA_C_INOCT], 0xFFFFFF00ull);
    s.ctr[SA_C_INOCT] = 0x100;   /* 32-bit wrap */
    sa_ifctr_update(&c, &s);
    CHECK_EQ(c.acc[SA_C_INOCT], 0x100000100ull);
    /* netif removed (mode switch): totals stay */
    sa_netif_sample_t gone = { .present = false };
    sa_ifctr_update(&c, &gone);
    CHECK_EQ(c.acc[SA_C_INOCT], 0x100000100ull);
    /* re-added with a new number: lwIP restarted at zero */
    sa_netif_sample_t back = { .present = true, .gen = 2 };
    back.ctr[SA_C_INOCT] = 50;
    sa_ifctr_update(&c, &back);
    CHECK_EQ(c.acc[SA_C_INOCT], 0x100000100ull + 50);
    /* re-created between two polls without us seeing it absent: generation tells */
    sa_netif_sample_t again = { .present = true, .gen = 3 };
    again.ctr[SA_C_INOCT] = 7;
    sa_ifctr_update(&c, &again);
    CHECK_EQ(c.acc[SA_C_INOCT], 0x100000100ull + 57);
    again.ctr[SA_C_INOCT] = 9;
    sa_ifctr_update(&c, &again);
    CHECK_EQ(c.acc[SA_C_INOCT], 0x100000100ull + 59);
}

/* IF-MIB rows across Wi-Fi station / soft-AP switches and HC counters past a 32-bit wrap. */
static void test_interfaces(void)
{
    boot();
    /* station connected */
    sa_fake.wifi = (sa_wifi_t){ .mode = SA_WIFI_STA, .sta_connected = true, .sta_phy = SA_PHY_HT20, .rssi = -61,
                                .channel = 6 };
    strcpy(sa_fake.wifi.ssid, "LabNet");
    sa_fake.netif[0] = (sa_netif_sample_t){ .present = true, .gen = 1 };
    sa_fake.netif[0].ctr[SA_C_INOCT] = 1000;
    sa_fake.netif[0].ctr[SA_C_OUTOCT] = 2000;
    sa_fake_advance_ms(5000);
    sa_poll_once();
    CHECK_EQ(get_int("1.3.6.1.2.1.2.1.0"), 2);
    CHECK(!strcmp(get_str("1.3.6.1.2.1.2.2.1.2.1"), "ESP32-S3 Wi-Fi station"));
    CHECK(!strcmp(get_str("1.3.6.1.2.1.2.2.1.2.2"), "ESP32-S3 Wi-Fi soft-AP"));
    CHECK_EQ(get_int("1.3.6.1.2.1.2.2.1.3.1"), 71);
    CHECK_EQ(get_int("1.3.6.1.2.1.2.2.1.4.2"), 1500);
    CHECK_EQ(get_u("1.3.6.1.2.1.2.2.1.5.1"), 72200000);
    CHECK_EQ(get_u("1.3.6.1.2.1.2.2.1.5.2"), 0);
    CHECK_EQ(get_u("1.3.6.1.2.1.31.1.1.1.15.1"), 72);
    CHECK_EQ(get_int("1.3.6.1.2.1.2.2.1.7.1"), 1);
    CHECK_EQ(get_int("1.3.6.1.2.1.2.2.1.8.1"), 1);
    CHECK_EQ(get_int("1.3.6.1.2.1.2.2.1.7.2"), 2);
    CHECK_EQ(get_int("1.3.6.1.2.1.2.2.1.8.2"), 2);
    CHECK_EQ(get_u("1.3.6.1.2.1.2.2.1.9.1"), 0);      /* state from before the agent started */
    CHECK_EQ(get_u("1.3.6.1.2.1.2.2.1.10.1"), 1000);
    CHECK_EQ(get_u("1.3.6.1.2.1.31.1.1.1.10.1"), 2000);
    CHECK(!strcmp(get_str("1.3.6.1.2.1.31.1.1.1.1.1"), "wlan0"));
    CHECK(!strcmp(get_str("1.3.6.1.2.1.31.1.1.1.1.2"), "ap0"));
    sa_val_t v;
    CHECK(get_oid("1.3.6.1.2.1.2.2.1.6.1", &v) && v.len == 6 && v.v.bytes[5] == 0x33);
    CHECK(get_oid("1.3.6.1.2.1.2.2.1.6.2", &v) && v.len == 6 && v.v.bytes[5] == 0x34);
    CHECK(!get_oid("1.3.6.1.2.1.2.2.1.2.3", &v));     /* no ifIndex 3 */
    CHECK(!get_oid("1.3.6.1.2.1.2.2.1.23.1", &v));    /* no column 23 */

    /* switch to the soft-AP: station netif torn down (its last 24 octets harvested at removal),
     * AP netif created with a new lwIP number */
    sa_fake.wifi = (sa_wifi_t){ .mode = SA_WIFI_AP, .ap_active = true, .ap_phy = SA_PHY_HT20, .ap_clients = 1 };
    sa_fake.netif_final[0] = sa_fake.netif[0];
    sa_fake.netif_final[0].ctr[SA_C_INOCT] += 24;
    sa_fake.netif[0].present = false;
    sa_fake.netif[1] = (sa_netif_sample_t){ .present = true, .gen = 7 };
    sa_fake.netif[1].ctr[SA_C_INOCT] = 300;
    sa_fake_advance_ms(10000);   /* 15 s */
    sa_poll_once();
    CHECK(!strcmp(get_str("1.3.6.1.2.1.2.2.1.2.1"), "ESP32-S3 Wi-Fi station"));   /* indices stay */
    CHECK_EQ(get_int("1.3.6.1.2.1.2.2.1.8.1"), 2);
    CHECK_EQ(get_int("1.3.6.1.2.1.2.2.1.8.2"), 1);
    CHECK_EQ(get_u("1.3.6.1.2.1.2.2.1.9.1"), 1500);
    CHECK_EQ(get_u("1.3.6.1.2.1.2.2.1.9.2"), 1500);
    CHECK_EQ(get_u("1.3.6.1.2.1.2.2.1.10.1"), 1024);   /* station counters kept while down */
    CHECK_EQ(get_u("1.3.6.1.2.1.2.2.1.10.2"), 300);

    /* back to the station, connecting (dormant), new netif number, counters restart at 0 */
    sa_fake.wifi = (sa_wifi_t){ .mode = SA_WIFI_STA, .sta_connecting = true };
    sa_fake.netif[0] = (sa_netif_sample_t){ .present = true, .gen = 9 };
    sa_fake.netif[0].ctr[SA_C_INOCT] = 40;
    sa_fake.netif[1].present = false;
    sa_fake_advance_ms(1000);
    sa_poll_once();
    CHECK_EQ(get_int("1.3.6.1.2.1.2.2.1.8.1"), 5);    /* dormant */
    CHECK_EQ(get_int("1.3.6.1.2.1.2.2.1.7.1"), 1);
    CHECK_EQ(get_u("1.3.6.1.2.1.2.2.1.10.1"), 1064);  /* continuous */
    CHECK_EQ(get_u("1.3.6.1.2.1.31.1.1.1.6.1"), 1064);
    CHECK_EQ(get_u("1.3.6.1.2.1.2.2.1.10.2"), 300);
    sa_fake.wifi.sta_connected = true;
    sa_fake.wifi.sta_connecting = false;
    sa_fake.wifi.sta_phy = SA_PHY_11G;
    sa_fake_advance_ms(1000);
    sa_poll_once();
    CHECK_EQ(get_int("1.3.6.1.2.1.2.2.1.8.1"), 1);
    CHECK_EQ(get_u("1.3.6.1.2.1.2.2.1.9.1"), 1700);
    CHECK_EQ(get_u("1.3.6.1.2.1.2.2.1.5.1"), 54000000);

    /* HC counters past a 32-bit wrap on a live netif */
    sa_fake.netif[0].ctr[SA_C_INOCT] = 0xFFFFFFF0u;
    sa_poll_once();
    sa_fake.netif[0].ctr[SA_C_INOCT] = 0x20;
    sa_poll_once();
    CHECK_EQ(get_u("1.3.6.1.2.1.31.1.1.1.6.1"), 1024ull + 0x100000020ull);
    CHECK_EQ(get_u("1.3.6.1.2.1.2.2.1.10.1"), (uint32_t)(1024ull + 0x100000020ull));
}

/* ------------------------------------------------------------------ entity */

/* Number of instances under a column OID, counted with GETNEXT. */
static int count_rows(const char *column_prefix)
{
    sa_oid_t start, next;
    sa_val_t v;
    sa_oid_parse(column_prefix, &start);
    sa_oid_t cur = start;
    int n = 0;
    while (sa_mib_read_next(cur.v, cur.len, &next, &v) && sa_oid_is_prefix(&start, &next)) {
        n++;
        cur = next;
    }
    return n;
}

/* ENTITY-MIB physical table: row count, and the SD card rows that come and go with the card. */
static void test_entity(void)
{
    boot();
    sa_fake.sd.present = false;
    sa_fake.sensors.shtc3_id = 0x0887;
    sa_fake_advance_ms(3000);
    sa_poll_once();
    CHECK_EQ(count_rows("1.3.6.1.2.1.47.1.1.1.1.7"), 17);
    CHECK(!strcmp(get_str("1.3.6.1.2.1.47.1.1.1.1.7.1"), "Waveshare ESP32-S3-ePaper-1.54G"));
    CHECK_EQ(get_int("1.3.6.1.2.1.47.1.1.1.1.5.1"), 3);
    CHECK_EQ(get_int("1.3.6.1.2.1.47.1.1.1.1.6.1"), -1);
    CHECK_EQ(get_int("1.3.6.1.2.1.47.1.1.1.1.5.15"), 14);
    CHECK_EQ(get_int("1.3.6.1.2.1.47.1.1.1.1.4.17"), 4);
    CHECK(!strcmp(get_str("1.3.6.1.2.1.47.1.1.1.1.11.1"), "24:0A:C4:11:22:33"));
    CHECK(!strcmp(get_str("1.3.6.1.2.1.47.1.1.1.1.11.11"), "0x0887"));
    CHECK(!strcmp(get_str("1.3.6.1.2.1.47.1.1.1.1.9.1"), "v0.10-test"));
    CHECK(!strcmp(get_str("1.3.6.1.2.1.47.1.1.1.1.8.2"), "v0.2"));
    CHECK(!strcmp(get_str("1.3.6.1.2.1.47.1.1.1.1.2.2"), "ESP32-S3 SiP module, 8 MB flash, 8 MB PSRAM"));
    CHECK(!strcmp(get_str("1.3.6.1.2.1.47.1.1.1.1.12.11"), "Sensirion"));
    sa_val_t v;
    CHECK(get_oid("1.3.6.1.2.1.47.1.1.1.1.3.1", &v) && v.type == ASN_OID && v.len == 4 * 9 && v.v.oid[6] == 99999);
    CHECK(get_oid("1.3.6.1.2.1.47.1.1.1.1.3.2", &v) && v.len == 8 && v.v.oid[0] == 0);
    CHECK(!get_oid("1.3.6.1.2.1.47.1.1.1.1.7.7", &v));
    CHECK_EQ(get_u("1.3.6.1.2.1.47.1.4.1.0"), 0);
    CHECK_EQ(count_rows("1.3.6.1.2.1.47.1.3.3.1.1"), 16);   /* every row but the chassis and the SD card */
    CHECK(get_oid("1.3.6.1.2.1.47.1.3.2.1.2.4.0", &v) && v.type == ASN_OID && v.v.oid[10] == 1);

    /* card inserted */
    sa_fake.sd = (sa_sd_t){ .present = true, .capacity_bytes = 31914983424ull, .total_bytes = 31902400000ull,
                            .free_bytes = 31000000000ull, .serial = 0x1234ABCD, .mfg_id = 3, .revision = 0x80,
                            .mfg_year = 2023, .mfg_month = 5 };
    strcpy(sa_fake.sd.type, "SDHC");
    strcpy(sa_fake.sd.name, "SD32G");
    sa_fake_advance_ms(2000);   /* 5 s */
    sa_poll_sd_event(true);
    sa_fake_advance_ms(500);
    sa_poll_once();
    CHECK_EQ(count_rows("1.3.6.1.2.1.47.1.1.1.1.7"), 18);
    CHECK_EQ(get_u("1.3.6.1.2.1.47.1.4.1.0"), 500);
    CHECK(!strcmp(get_str("1.3.6.1.2.1.47.1.1.1.1.2.7"), "SDHC card, 31.9 GB"));
    CHECK(!strcmp(get_str("1.3.6.1.2.1.47.1.1.1.1.13.7"), "SD32G"));
    CHECK(!strcmp(get_str("1.3.6.1.2.1.47.1.1.1.1.11.7"), "1234ABCD"));
    CHECK(!strcmp(get_str("1.3.6.1.2.1.47.1.1.1.1.8.7"), "8.0"));
    CHECK_EQ(get_int("1.3.6.1.2.1.47.1.1.1.1.16.7"), 1);
    CHECK(get_oid("1.3.6.1.2.1.47.1.1.1.1.17.7", &v) && v.len == 8 && v.v.bytes[0] == 0x07 && v.v.bytes[1] == 0xE7 &&
          v.v.bytes[2] == 5);
    CHECK_EQ(count_rows("1.3.6.1.2.1.47.1.3.3.1.1"), 17);
    CHECK_EQ(get_int("1.3.6.1.2.1.47.1.3.3.1.1.6.7"), 7);
    CHECK_EQ(get_u("1.3.6.1.4.1.99999.2.1.2.1.0"), 1);
    CHECK_EQ(get_u("1.3.6.1.4.1.99999.2.1.2.3.0"), 31000000000ull / 1024);

    /* removed: row 7 and its containment row go, entLastChangeTime moves (no event: poll sees it) */
    sa_fake.sd.present = false;
    sa_fake_advance_ms(4000);
    sa_poll_once();
    CHECK_EQ(count_rows("1.3.6.1.2.1.47.1.1.1.1.7"), 17);
    CHECK_EQ(get_u("1.3.6.1.2.1.47.1.4.1.0"), 950);
    CHECK(!get_oid("1.3.6.1.2.1.47.1.3.3.1.1.6.7", &v));
    CHECK_EQ(get_int("1.3.6.1.4.1.99999.2.1.2.1.0"), 2);

    /* removed and re-inserted between two polls: the event tells */
    sa_fake_advance_ms(1000);
    sa_poll_sd_event(false);
    sa_poll_sd_event(true);
    sa_fake_advance_ms(300);
    sa_poll_once();
    CHECK_EQ(get_u("1.3.6.1.2.1.47.1.4.1.0"), 1050);
}

/* ENTITY-SENSOR-MIB (1.3.6.1.2.1.99) values from the fake sensors, battery and Wi-Fi, including
 * hundredths-to-tenths rounding and sensors that stop answering. */
static void test_sensors(void)
{
    CHECK_EQ(sa_c100_to_c10(2347), 235);
    CHECK_EQ(sa_c100_to_c10(2344), 234);
    CHECK_EQ(sa_c100_to_c10(2345), 235);
    CHECK_EQ(sa_c100_to_c10(-535), -54);
    CHECK_EQ(sa_c100_to_c10(-534), -53);
    CHECK_EQ(sa_c100_to_c10(0), 0);
    boot();
    sa_fake_advance_ms(20000);
    sa_fake.sensors = (sa_sensors_t){ .status = 1, .temp_c100 = 2347, .rh_c100 = 4120, .updated_us = 15000000 };
    sa_fake.battery = (sa_battery_t){ .valid = true, .mv = 3987, .updated_us = 12000000 };
    sa_fake.wifi = (sa_wifi_t){ .mode = SA_WIFI_STA, .sta_connected = true, .rssi = -61, .sta_phy = SA_PHY_HT20 };
    sa_poll_once();
    const char *T = "1.3.6.1.2.1.99.1.1.1.";
    char o[64];
#define S(col, idx) (snprintf(o, sizeof(o), "%s%d.%d", T, col, idx), o)
    CHECK_EQ(get_int(S(1, 12)), 8);
    CHECK_EQ(get_int(S(2, 12)), 9);
    CHECK_EQ(get_int(S(3, 12)), 1);
    CHECK_EQ(get_int(S(4, 12)), 235);
    CHECK_EQ(get_int(S(5, 12)), 1);
    CHECK(!strcmp(get_str(S(6, 12)), "C"));
    CHECK_EQ(get_u(S(7, 12)), 1500);
    CHECK_EQ(get_u(S(8, 12)), 10000);
    CHECK_EQ(get_int(S(1, 13)), 9);
    CHECK_EQ(get_int(S(4, 13)), 412);
    CHECK(!strcmp(get_str(S(6, 13)), "%RH"));
    CHECK_EQ(get_int(S(1, 16)), 4);
    CHECK_EQ(get_int(S(2, 16)), 8);
    CHECK_EQ(get_int(S(3, 16)), 0);
    CHECK_EQ(get_int(S(4, 16)), 3987);
    CHECK_EQ(get_u(S(8, 16)), 300000);
    CHECK(!strcmp(get_str(S(6, 16)), "V"));
    CHECK_EQ(get_int(S(1, 17)), 1);     /* other(1): RFC 3433 has no dBm type */
    CHECK(!strcmp(get_str(S(6, 17)), "dBm"));
    CHECK_EQ(get_int(S(4, 17)), -61);
    CHECK_EQ(get_int(S(5, 17)), 1);
    CHECK_EQ(get_u(S(7, 17)), 2000);
    sa_val_t v;
    CHECK(!get_oid("1.3.6.1.2.1.99.1.1.1.4.11", &v));   /* not a sensor row */

    /* sensor stops answering, Wi-Fi drops */
    sa_fake.sensors.status = 2;
    sa_fake.wifi.sta_connected = false;
    sa_fake_advance_ms(1000);
    sa_poll_once();
    CHECK_EQ(get_int(S(5, 12)), 2);
    CHECK_EQ(get_int(S(4, 12)), 235);    /* last good value */
    CHECK_EQ(get_int(S(5, 17)), 2);
    sa_fake.battery.valid = false;
    sa_poll_once();
    CHECK_EQ(get_int(S(5, 16)), 2);
#undef S
}

/* ------------------------------------------------------------------ walk order and private MIB */

/* A full GETNEXT walk: row counts per table, strict OID order, private branch placement. */
static void test_walk(void)
{
    boot();
    sa_fake.sd.present = true;
    sa_fake.wifi = (sa_wifi_t){ .mode = SA_WIFI_STA, .sta_connected = true, .channel = 11, .ip = htonl(0xC0A801DE) };
    strcpy(sa_fake.wifi.ssid, "LabNet");
    sa_fake.mem = (sa_mem_t){ .heap_free = 5000000, .internal_free = 60000, .psram_total = 8388608 };
    sa_fake.ftp = (sa_ftp_t){ .enabled = true, .running = true, .sessions = 1 };
    sa_poll_once();
    sa_oid_t cur = { .v = { 1, 3, 6 }, .len = 3 }, next;
    sa_val_t v;
    int n = 0, bad = 0;
    while (sa_mib_read_next(cur.v, cur.len, &next, &v)) {
        if (sa_oid_cmp(&next, &cur) <= 0) {
            bad++;
        }
        sa_val_t again;
        if (!sa_mib_read(next.v, next.len, &again) || again.type != v.type) {
            bad++;
        }
        cur = next;
        n++;
    }
    CHECK_EQ(bad, 0);
    /* 1 + 2x22 | 2x19 + 2 | 18x17 + 1 + 17 + 1 | 4x8 | 26 private */
    CHECK_EQ(n, 1 + 44 + 38 + 2 + 306 + 1 + 17 + 1 + 32 + 26);
    CHECK_EQ(get_int("1.3.6.1.4.1.99999.2.1.1.1.0"), 1);
    CHECK(!strcmp(get_str("1.3.6.1.4.1.99999.2.1.1.2.0"), "LabNet"));
    CHECK_EQ(get_int("1.3.6.1.4.1.99999.2.1.1.3.0"), 11);
    CHECK(get_oid("1.3.6.1.4.1.99999.2.1.1.6.0", &v) && v.type == ASN_IPADDR && v.v.bytes[3] == 0xDE);
    CHECK_EQ(get_int("1.3.6.1.4.1.99999.2.1.3.1.0"), 1);
    CHECK_EQ(get_u("1.3.6.1.4.1.99999.2.1.3.4.0"), 1);
    CHECK_EQ(get_u("1.3.6.1.4.1.99999.2.1.6.6.0"), 8388608);
    CHECK_EQ(get_int("1.3.6.1.4.1.99999.2.1.5.1.0"), 1);   /* audio unknown */

    /* the private branch follows the enterprise OID */
    snmp_agent_config_t c;
    char msg[64];
    snmp_agent_get_config(&c);
    strcpy(c.enterprise_oid, "1.3.6.1.4.1.4242.7");
    CHECK_EQ(snmp_agent_set_config(&c, msg, sizeof(msg)), ESP_OK);
    CHECK_EQ(get_int("1.3.6.1.4.1.4242.7.2.1.1.3.0"), 11);
    CHECK(!get_oid("1.3.6.1.4.1.99999.2.1.1.3.0", &v));

    sa_oid_t r;
    CHECK(sa_ref_parse("ifOperStatus.2", &r) && r.len == 11 && r.v[9] == 8 && r.v[10] == 2);
    CHECK(sa_ref_parse("SNMPv2-MIB::sysName.0", &r) && r.len == 9 && r.v[7] == 5);
    CHECK(sa_ref_parse(".1.3.6.1.2.1.1.3.0", &r) && r.len == 9);
    CHECK(!sa_ref_parse("ifFoo.1", &r));
    CHECK(!sa_ref_parse("sysNameX", &r));
}

/* ------------------------------------------------------------------ traps (local listener) */

/* UDP receiver on 127.0.0.1 (ephemeral port) with its own thread; keeps the last datagram and,
 * if ack is set, answers v2c informs. */
typedef struct {
    int sock;
    int port;
    int received;
    uint8_t last[1500];
    int last_len;
    int ack;            /* answer informs */
    volatile int stop;
    pthread_t th;
} listener_t;

static void *listen_thread(void *arg)
{
    listener_t *l = arg;
    while (!l->stop) {
        uint8_t buf[1500];
        struct sockaddr_in from;
        socklen_t fl = sizeof(from);
        int r = (int)recvfrom(l->sock, buf, sizeof(buf), 0, (struct sockaddr *)&from, &fl);
        if (r <= 0) {
            continue;
        }
        memcpy(l->last, buf, (size_t)r);
        l->last_len = r;
        l->received++;
        if (l->ack) {
            /* turn the v2c InformRequest into a Response: same message, PDU tag A6 -> A2 */
            int pdu = 4 + 3 + 2 + buf[8];   /* 30 82 hh ll | 02 01 01 | 04 len community | PDU */
            if (pdu < r && buf[pdu] == PDU_INFORM) {
                buf[pdu] = PDU_RESPONSE;
            }
            sendto(l->sock, buf, (size_t)r, 0, (struct sockaddr *)&from, fl);
        }
    }
    return NULL;
}

static listener_t *listener_start(int ack)
{
    listener_t *l = calloc(1, sizeof(*l));
    l->sock = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    bind(l->sock, (struct sockaddr *)&a, sizeof(a));
    socklen_t al = sizeof(a);
    getsockname(l->sock, (struct sockaddr *)&a, &al);
    l->port = ntohs(a.sin_port);
    struct timeval tv = { .tv_sec = 0, .tv_usec = 100000 };
    setsockopt(l->sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    l->ack = ack;
    pthread_create(&l->th, NULL, listen_thread, l);
    return l;
}

static void listener_stop(listener_t *l)
{
    l->stop = 1;
    pthread_join(l->th, NULL);
    close(l->sock);
    free(l);
}

/* Direct trap/inform sends: v2c trap encoding, request validation, v3 user rules, inform ack,
 * retries and timeout to a closed port, rate pacing. Uses the real clock. */
static void test_traps_local(void)
{
    boot();
    sa_fake.fake_clock = false;   /* real time for socket timeouts */
    sa_fake.wifi = (sa_wifi_t){ .mode = SA_WIFI_STA, .sta_connected = true };
    sa_poll_once();
    listener_t *l = listener_start(0);
    snmp_agent_trap_vb_t vbs[3] = {
        { .ref = "sysName.0" },
        { .ref = "ifOperStatus.1" },
        { .ref = "1.3.6.1.4.1.99999.9.1", .type = "s", .value = "hello" },
    };
    snmp_agent_trap_receiver_t rc = { .port = (uint16_t)l->port, .community = "trapcomm" };
    strcpy(rc.host, "127.0.0.1");
    snmp_agent_trap_t req = { .trap_oid = "linkUp", .vbs = vbs, .nvb = 3, .receivers = &rc, .nreceivers = 1,
                              .retries = -1 };
    snmp_agent_trap_result_t res;
    char err[128];
    CHECK_EQ(snmp_agent_send_trap(&req, &res, NULL, err, sizeof(err)), ESP_OK);
    CHECK(!strcmp(res.status, "sent"));
    usleep(200000);
    CHECK_EQ(l->received, 1);
    /* decode: SEQ { 1, "trapcomm", A7 { reqid 0 0 { {sysUpTime} {snmpTrapOID linkUp} {sysName} {ifOper} {lit} } } } */
    sa_ber_r_t r, msg, pdu, vbl, vb;
    int64_t ver;
    const uint8_t *s;
    size_t sl;
    sa_ber_r_init(&r, l->last, (size_t)l->last_len);
    CHECK(sa_ber_enter(&r, ASN_SEQUENCE, &msg) && sa_ber_get_int(&msg, &ver) && ver == 1);
    CHECK(sa_ber_get_str(&msg, ASN_OCTET_STR, &s, &sl) && sl == 8 && !memcmp(s, "trapcomm", 8));
    CHECK(sa_ber_enter(&msg, PDU_TRAPV2, &pdu));
    int64_t x;
    sa_ber_get_int(&pdu, &x);
    sa_ber_get_int(&pdu, &x);
    sa_ber_get_int(&pdu, &x);
    CHECK(sa_ber_enter(&pdu, ASN_SEQUENCE, &vbl));
    sa_oid_t oid;
    sa_bval_t val;
    int n = 0;
    while (sa_ber_enter(&vbl, ASN_SEQUENCE, &vb)) {
        CHECK(sa_ber_get_oid(&vb, &oid) && sa_ber_get_val(&vb, &val));
        if (n == 0) CHECK(val.type == ASN_TIMETICKS);
        if (n == 1) CHECK(val.type == ASN_OID && val.oid.len == 10 && val.oid.v[9] == 4);
        if (n == 2) CHECK(val.type == ASN_OCTET_STR && val.slen == 15 && !memcmp(val.s, "simstation-154g", 15));
        if (n == 3) CHECK(val.type == ASN_INTEGER && val.i == 1);
        if (n == 4) CHECK(val.type == ASN_OCTET_STR && val.slen == 5);
        n++;
    }
    CHECK_EQ(n, 5);

    /* validation */
    snmp_agent_trap_vb_t badvb = { .ref = "ifFoo.1" };
    req.vbs = &badvb;
    req.nvb = 1;
    CHECK_EQ(snmp_agent_send_trap(&req, &res, NULL, err, sizeof(err)), ESP_ERR_INVALID_ARG);
    snmp_agent_trap_vb_t badlit = { .ref = "1.3.6.1.4.1.99999.9.1", .type = "i", .value = "12x" };
    req.vbs = &badlit;
    CHECK_EQ(snmp_agent_send_trap(&req, &res, NULL, err, sizeof(err)), ESP_ERR_INVALID_ARG);
    snmp_agent_trap_vb_t missing = { .ref = "ifDescr.9" };
    req.vbs = &missing;
    CHECK_EQ(snmp_agent_send_trap(&req, &res, NULL, err, sizeof(err)), ESP_ERR_INVALID_ARG);
    req.nvb = 0;
    strcpy(req.trap_oid, "notATrap");
    CHECK_EQ(snmp_agent_send_trap(&req, &res, NULL, err, sizeof(err)), ESP_ERR_INVALID_ARG);
    strcpy(req.trap_oid, "1.3.6.1.4.1.99999.0.1");
    req.nreceivers = 51;
    CHECK_EQ(snmp_agent_send_trap(&req, &res, NULL, err, sizeof(err)), ESP_ERR_INVALID_ARG);
    req.nreceivers = 1;
    /* v3 trap with an unknown user and no inline credentials */
    snmp_agent_trap_receiver_t v3 = rc;
    v3.v3 = true;
    strcpy(v3.user, "nobody");
    req.receivers = &v3;
    CHECK_EQ(snmp_agent_send_trap(&req, &res, NULL, err, sizeof(err)), ESP_OK);
    CHECK(!strcmp(res.status, "error") && strstr(res.error, "not an agent user"));
    /* v3 inform with an agent user only: needs passwords inline */
    v3.inform = true;
    char umsg[64];
    snmp_agent_user_t u = { .name = "shauser", .auth = SNMP_AGENT_AUTH_SHA };
    snmp_agent_add_user(&u, "authpass1", NULL, umsg, sizeof(umsg));
    strcpy(v3.user, "shauser");
    CHECK_EQ(snmp_agent_send_trap(&req, &res, NULL, err, sizeof(err)), ESP_OK);
    CHECK(!strcmp(res.status, "error") && strstr(res.error, "inline"));

    /* v2c inform: acked by the listener */
    l->ack = 1;
    rc.inform = true;
    req.receivers = &rc;
    CHECK_EQ(snmp_agent_send_trap(&req, &res, NULL, err, sizeof(err)), ESP_OK);
    CHECK(!strcmp(res.status, "acked"));
    CHECK_EQ(res.attempts, 1);

    /* inform to a closed port: 1 + 3 retries, then timeout */
    listener_stop(l);
    snmp_agent_trap_receiver_t dead = { .port = 9, .inform = true };
    strcpy(dead.host, "127.0.0.1");
    req.receivers = &dead;
    req.timeout_ms = 200;
    int traps0 = sa_fake.out_traps;
    CHECK_EQ(snmp_agent_send_trap(&req, &res, NULL, err, sizeof(err)), ESP_OK);
    CHECK(!strcmp(res.status, "timeout"));
    CHECK_EQ(res.attempts, 4);
    /* snmpOutTraps: one notification generated, its 3 retransmissions are not counted */
    CHECK_EQ(sa_fake.out_traps - traps0, 1);
    /* v3 inform to the closed port: only engine discovery probes go out (Get PDUs, not
     * notifications), so snmpOutTraps does not move */
    snmp_agent_trap_receiver_t dead3 = dead;
    dead3.v3 = true;
    strcpy(dead3.user, "probe");
    strcpy(dead3.auth, "sha");
    strcpy(dead3.auth_pass, "authpass1");
    req.receivers = &dead3;
    traps0 = sa_fake.out_traps;
    CHECK_EQ(snmp_agent_send_trap(&req, &res, NULL, err, sizeof(err)), ESP_OK);
    CHECK(!strcmp(res.status, "timeout") && strstr(res.error, "discovery"));
    CHECK_EQ(sa_fake.out_traps - traps0, 0);
    req.receivers = &dead;

    /* pacing: 25 traps go out at 10/s */
    listener_t *l2 = listener_start(0);
    snmp_agent_trap_receiver_t many[25];
    for (int i = 0; i < 25; i++) {
        many[i] = (snmp_agent_trap_receiver_t){ .port = (uint16_t)l2->port };
        strcpy(many[i].host, "127.0.0.1");
    }
    snmp_agent_trap_result_t mres[25];
    req.receivers = many;
    req.nreceivers = 25;
    snmp_agent_counters_t c0, c1;
    snmp_agent_get_counters(&c0);
    traps0 = sa_fake.out_traps;
    int64_t t0 = sa_now_us();
    CHECK_EQ(snmp_agent_send_trap(&req, mres, NULL, err, sizeof(err)), ESP_OK);
    int64_t dt = sa_now_us() - t0;
    usleep(200000);
    CHECK_EQ(l2->received, 25);
    CHECK(dt >= 1300000 && dt < 4000000);
    snmp_agent_get_counters(&c1);
    CHECK_EQ(c1.traps_sent - c0.traps_sent, 25);
    CHECK_EQ(sa_fake.out_traps - traps0, 25);   /* 25 traps, one each */
    CHECK(c1.traps_paced > c0.traps_paced);
    listener_stop(l2);
    sa_fake.fake_clock = true;
}

/* ------------------------------------------------------------------ trap jobs (audit H3) */

static int s_hook_calls, s_hook_sent;

/* Trap-done hook: counts finished jobs and sent receivers (called from the trap worker thread). */
static void done_hook(uint32_t job, int sent, int acked, int failed, void *ctx)
{
    (void)job;
    (void)acked;
    (void)failed;
    (void)ctx;
    __atomic_add_fetch(&s_hook_calls, 1, __ATOMIC_SEQ_CST);
    __atomic_add_fetch(&s_hook_sent, sent, __ATOMIC_SEQ_CST);
}

/* Accessors for a job result: "state", a numeric field, and field k of results[i] ("" if absent). */
static const char *jstate(const cJSON *o)
{
    const char *s = cJSON_GetStringValue(cJSON_GetObjectItem(o, "state"));
    return s ? s : "";
}

static int jnum(const cJSON *o, const char *k)
{
    return (int)cJSON_GetNumberValue(cJSON_GetObjectItem(o, k));
}

static const char *jres(const cJSON *o, int i, const char *k)
{
    const char *s = cJSON_GetStringValue(cJSON_GetObjectItem(cJSON_GetArrayItem(cJSON_GetObjectItem(o, "results"), i), k));
    return s ? s : "";
}

/* Parses json and submits it as a trap job, waiting up to wait_ms for the result. */
static esp_err_t submit(const char *json, int wait_ms, cJSON **out, char *err, size_t n)
{
    cJSON *in = cJSON_Parse(json);
    esp_err_t e = snmp_agent_json_trap_submit(in, wait_ms, out, err, n);
    cJSON_Delete(in);
    return e;
}

/* polls the job until it has finished (or max_ms); the caller frees the result */
static cJSON *wait_job(uint32_t id, int max_ms)
{
    cJSON *o = NULL;
    for (int t = 0; t < max_ms; t += 20) {
        cJSON_Delete(o);
        o = NULL;
        if (snmp_agent_json_trap_status(id, &o) != ESP_OK) {
            return NULL;
        }
        if (!strcmp(jstate(o), "done") || !strcmp(jstate(o), "error")) {
            break;
        }
        usleep(20000);
    }
    return o;
}

/* Asynchronous trap jobs (submit/status): results within the wait, request errors, pending
 * informs, no lock held across waits, queue limit, wall-clock cap, done hook. */
static void test_trap_jobs(void)
{
    boot();
    sa_fake.fake_clock = false;
    sa_fake.wifi = (sa_wifi_t){ .mode = SA_WIFI_STA, .sta_connected = true };
    sa_poll_once();
    snmp_agent_set_trap_done_hook(done_hook, NULL);
    listener_t *l = listener_start(1);
    char req[1024], err[160];
    cJSON *out = NULL;

    /* a trap finishes within the wait: the whole result at once */
    snprintf(req, sizeof(req), "{\"oid\":\"coldStart\",\"varbinds\":[\"sysName.0\"],"
             "\"receivers\":[{\"host\":\"127.0.0.1\",\"port\":%d,\"version\":\"v2c\"}]}", l->port);
    CHECK_EQ(submit(req, 2000, &out, err, sizeof(err)), ESP_OK);
    CHECK(out && !strcmp(jstate(out), "done") && jnum(out, "sent") == 1 && !strcmp(jres(out, 0, "status"), "sent"));
    uint32_t first = (uint32_t)jnum(out, "job");
    CHECK(first > 0);
    cJSON_Delete(out);

    /* request errors: nothing is queued */
    CHECK_EQ(submit("{\"oid\":\"notATrap\",\"receivers\":[{\"host\":\"127.0.0.1\"}]}", 2000, &out, err, sizeof(err)),
             ESP_ERR_INVALID_ARG);
    CHECK(out == NULL && strstr(err, "trap_oid") != NULL);
    CHECK_EQ(submit("{\"oid\":\"coldStart\",\"varbinds\":[\"ifFoo.1\"],\"receivers\":[{\"host\":\"h\"}]}", 2000, &out,
                    err, sizeof(err)), ESP_ERR_INVALID_ARG);
    /* a varbind that only fails when read live: the job ends in error (a request error within the wait) */
    snprintf(req, sizeof(req), "{\"oid\":\"coldStart\",\"varbinds\":[\"ifDescr.9\"],"
             "\"receivers\":[{\"host\":\"127.0.0.1\",\"port\":%d}]}", l->port);
    CHECK_EQ(submit(req, 2000, &out, err, sizeof(err)), ESP_ERR_INVALID_ARG);
    CHECK(strstr(err, "no such instance") != NULL);

    /* informs to a dead port, wait 0: the job answer comes at once, receivers pending */
    const char *dead2 = "{\"oid\":\"coldStart\",\"timeout_ms\":300,\"retries\":1,\"receivers\":["
                        "{\"host\":\"127.0.0.1\",\"port\":9,\"version\":\"v2c\",\"inform\":true},"
                        "{\"host\":\"127.0.0.1\",\"port\":9,\"version\":\"v2c\",\"inform\":true}]}";
    int64_t t0 = sa_now_us();
    CHECK_EQ(submit(dead2, 0, &out, err, sizeof(err)), ESP_OK);
    CHECK(sa_now_us() - t0 < 100000);
    CHECK(out && (!strcmp(jstate(out), "queued") || !strcmp(jstate(out), "running")));
    CHECK_EQ(jnum(out, "pending"), 2);
    CHECK(!strcmp(jres(out, 1, "status"), "pending"));
    CHECK(cJSON_GetArraySize(cJSON_GetObjectItem(out, "results")) == 2);
    uint32_t slow = (uint32_t)jnum(out, "job");
    cJSON_Delete(out);
    /* meanwhile a direct send is not held up by the inform wait (no lock across waits) */
    usleep(50000);
    snmp_agent_trap_receiver_t rc = { .port = (uint16_t)l->port };
    strcpy(rc.host, "127.0.0.1");
    snmp_agent_trap_t direct = { .trap_oid = "warmStart", .receivers = &rc, .nreceivers = 1, .retries = -1 };
    snmp_agent_trap_result_t res;
    t0 = sa_now_us();
    CHECK_EQ(snmp_agent_send_trap(&direct, &res, NULL, err, sizeof(err)), ESP_OK);
    CHECK(sa_now_us() - t0 < 250000);
    CHECK(!strcmp(res.status, "sent"));
    cJSON *st = NULL;
    CHECK_EQ(snmp_agent_json_trap_status(slow, &st), ESP_OK);
    CHECK(st && !strcmp(jstate(st), "running"));
    cJSON_Delete(st);
    out = wait_job(slow, 5000);
    CHECK(out && !strcmp(jstate(out), "done") && jnum(out, "failed") == 2 && jnum(out, "sent") == 0);
    CHECK(!strcmp(jres(out, 1, "status"), "timeout") && cJSON_GetObjectItem(out, "pending") == NULL);
    cJSON_Delete(out);
    CHECK_EQ(snmp_agent_json_trap_status(999999, &out), ESP_ERR_NOT_FOUND);
    CHECK_EQ(snmp_agent_json_trap_status(first, &out), ESP_OK);   /* finished jobs stay pollable */
    CHECK(out && !strcmp(jstate(out), "done"));
    cJSON_Delete(out);

    /* at most 4 jobs queued or running */
    const char *dead1 = "{\"oid\":\"coldStart\",\"timeout_ms\":300,\"retries\":0,\"receivers\":["
                        "{\"host\":\"127.0.0.1\",\"port\":9,\"inform\":true}]}";
    uint32_t ids[4] = { 0 };
    for (int i = 0; i < 4; i++) {
        CHECK_EQ(submit(dead1, 0, &out, err, sizeof(err)), ESP_OK);
        ids[i] = out ? (uint32_t)jnum(out, "job") : 0;
        cJSON_Delete(out);
    }
    CHECK_EQ(submit(dead1, 0, &out, err, sizeof(err)), ESP_ERR_INVALID_STATE);
    CHECK(out == NULL && strstr(err, "busy") != NULL);
    for (int i = 0; i < 4; i++) {
        out = wait_job(ids[i], 5000);
        CHECK(out && !strcmp(jstate(out), "done") && !strcmp(jres(out, 0, "status"), "timeout"));
        cJSON_Delete(out);
    }

    /* one call is capped in wall-clock time: the receivers left report the limit */
    sa_trap_call_max_ms = 700;
    const char *dead3 = "{\"oid\":\"coldStart\",\"timeout_ms\":500,\"retries\":1,\"receivers\":["
                        "{\"host\":\"127.0.0.1\",\"port\":9,\"inform\":true},"
                        "{\"host\":\"127.0.0.1\",\"port\":9,\"inform\":true},"
                        "{\"host\":\"127.0.0.1\",\"port\":9,\"inform\":true}]}";
    t0 = sa_now_us();
    CHECK_EQ(submit(dead3, 5000, &out, err, sizeof(err)), ESP_OK);
    int64_t dt = sa_now_us() - t0;
    CHECK(dt >= 600000 && dt < 1500000);
    CHECK(out && !strcmp(jstate(out), "done") && jnum(out, "failed") == 3);
    CHECK(!strcmp(jres(out, 0, "status"), "timeout"));
    CHECK(!strcmp(jres(out, 2, "status"), "error") && strstr(jres(out, 2, "error"), "time limit") != NULL);
    cJSON_Delete(out);
    sa_trap_call_max_ms = SNMP_AGENT_TRAP_CALL_MAX_MS;

    usleep(100000);
    /* the hook ran once per finished job (not for the request error): first, slow, 4 queued, capped */
    CHECK_EQ(__atomic_load_n(&s_hook_calls, __ATOMIC_SEQ_CST), 7);
    CHECK_EQ(__atomic_load_n(&s_hook_sent, __ATOMIC_SEQ_CST), 1);
    snmp_agent_set_trap_done_hook(NULL, NULL);
    listener_stop(l);
    sa_fake.fake_clock = true;
}

/* The "empty MCP answer" of an 08_traps run: REST and MCP answer from what submit/status give
 * back, and mcp_result_json() ignores NULL. Contract: ESP_OK always comes with a result, any
 * error with a message (submit) and no result. Checked with every cJSON allocation failing
 * in turn, from the first one on, while jobs finish within and after the wait. */
static int s_cj_left = -1;   /* allocations left before cJSON fails; -1 = never */

/* cJSON malloc hook that fails once s_cj_left reaches 0. */
static void *cj_fail_malloc(size_t n)
{
    if (s_cj_left == 0) {
        return NULL;
    }
    if (s_cj_left > 0) {
        s_cj_left--;
    }
    return malloc(n);
}

static void test_trap_answer_contract(void)
{
    boot();
    sa_fake.fake_clock = false;
    sa_fake.wifi = (sa_wifi_t){ .mode = SA_WIFI_STA, .sta_connected = true };
    sa_poll_once();
    listener_t *l = listener_start(1);
    char req[512], err[160];
    snprintf(req, sizeof(req), "{\"oid\":\"coldStart\",\"varbinds\":[\"sysName.0\"],"
             "\"receivers\":[{\"host\":\"127.0.0.1\",\"port\":%d,\"version\":\"v2c\",\"inform\":true},"
             "{\"host\":\"127.0.0.1\",\"port\":%d}]}", l->port, l->port);
    cJSON *in = cJSON_Parse(req);
    cJSON_Hooks h = { cj_fail_malloc, free };
    int ok = 0, failed = 0;
    for (int k = 0; k < 60; k++) {
        for (int wait = 0; wait <= 2000; wait += 2000) {
            cJSON *out = NULL;
            err[0] = 0;
            cJSON_InitHooks(&h);
            s_cj_left = k;
            esp_err_t e = snmp_agent_json_trap_submit(in, wait, &out, err, sizeof(err));
            s_cj_left = -1;
            cJSON_InitHooks(NULL);
            CHECK((e == ESP_OK) == (out != NULL));
            CHECK(e == ESP_OK || err[0] != 0);
            uint32_t id = out ? (uint32_t)jnum(out, "job") : 0;
            ok += e == ESP_OK;
            failed += e != ESP_OK;
            cJSON_Delete(out);
            if (id) {
                cJSON *st = NULL;
                cJSON_InitHooks(&h);
                s_cj_left = k;
                esp_err_t e2 = snmp_agent_json_trap_status(id, &st);
                s_cj_left = -1;
                cJSON_InitHooks(NULL);
                CHECK((e2 == ESP_OK) == (st != NULL));
                cJSON_Delete(st);
                cJSON_Delete(wait_job(id, 3000));
            } else {
                usleep(20000);   /* let a job queued before the answer failed finish */
            }
        }
    }
    printf("  trap answer contract: %d answers with a result, %d errors with a message\n", ok, failed);
    CHECK(ok > 0 && failed > 0);
    cJSON_Delete(in);
    listener_stop(l);
    sa_fake.fake_clock = true;
}

/* ------------------------------------------------------------------ JSON front end */

/* JSON front end used by REST/MCP: config patches (all-or-nothing), capped arrays and minimal NVS
 * writes, users (passwords never returned), trap request validation. */
static void test_json(void)
{
    boot();
    char msg[160];
    cJSON *in = cJSON_Parse("{\"versions\":{\"v2c\":false},\"sys_location\":\"Rack 4\","
                            "\"interfaces\":[{\"if_index\":2,\"alias\":\"guest AP\"}],"
                            "\"entities\":[{\"index\":7,\"asset_id\":\"SD-01\"}]}");
    CHECK_EQ(snmp_agent_json_set_config(in, msg, sizeof(msg)), ESP_OK);
    cJSON_Delete(in);
    cJSON *c = snmp_agent_json_config();
    CHECK(!cJSON_IsTrue(cJSON_GetObjectItem(cJSON_GetObjectItem(c, "versions"), "v2c")));
    CHECK(cJSON_IsTrue(cJSON_GetObjectItem(cJSON_GetObjectItem(c, "versions"), "v3")));
    CHECK(!strcmp(cJSON_GetObjectItem(c, "sys_location")->valuestring, "Rack 4"));
    CHECK(!strcmp(cJSON_GetObjectItem(c, "sys_object_id")->valuestring, "1.3.6.1.4.1.99999.1.1"));
    CHECK(!strcmp(cJSON_GetObjectItem(cJSON_GetArrayItem(cJSON_GetObjectItem(c, "interfaces"), 1), "alias")->valuestring,
                  "guest AP"));
    CHECK(!strcmp(cJSON_GetObjectItem(cJSON_GetArrayItem(cJSON_GetObjectItem(c, "entities"), 6), "asset_id")->valuestring,
                  "SD-01"));
    CHECK_EQ(cJSON_GetArraySize(cJSON_GetObjectItem(c, "entities")), 18);
    cJSON_Delete(c);
    /* nothing applied when one part is invalid */
    in = cJSON_Parse("{\"sys_location\":\"X\",\"interfaces\":[{\"if_index\":3,\"alias\":\"x\"}]}");
    CHECK_EQ(snmp_agent_json_set_config(in, msg, sizeof(msg)), ESP_ERR_INVALID_ARG);
    cJSON_Delete(in);
    in = cJSON_Parse("{\"versions\":{\"v1\":true}}");
    CHECK_EQ(snmp_agent_json_set_config(in, msg, sizeof(msg)), ESP_ERR_INVALID_ARG);
    cJSON_Delete(in);
    snmp_agent_config_t cfg;
    snmp_agent_get_config(&cfg);
    CHECK(!strcmp(cfg.sys_location, "Rack 4"));

    /* audit M8: capped arrays; one NVS write per changed blob and request, none when unchanged */
    char big[2048];
    int p = snprintf(big, sizeof(big), "{\"interfaces\":[{\"if_index\":1,\"alias\":\"a\"},"
                                       "{\"if_index\":2,\"alias\":\"b\"}],\"entities\":[");
    for (int i = 1; i <= 18; i++) {
        p += snprintf(big + p, sizeof(big) - (size_t)p, "%s{\"index\":%d,\"alias\":\"e%d\",\"asset_id\":\"A%d\"}",
                      i > 1 ? "," : "", i, i, i);
    }
    snprintf(big + p, sizeof(big) - (size_t)p, "]}");
    int w0 = sa_fake.kv_writes;
    in = cJSON_Parse(big);
    CHECK_EQ(snmp_agent_json_set_config(in, msg, sizeof(msg)), ESP_OK);
    CHECK_EQ(sa_fake.kv_writes - w0, 1);   /* the alias blob only: the config did not change */
    w0 = sa_fake.kv_writes;
    CHECK_EQ(snmp_agent_json_set_config(in, msg, sizeof(msg)), ESP_OK);
    CHECK_EQ(sa_fake.kv_writes - w0, 0);   /* same values again: no write at all */
    cJSON_Delete(in);
    CHECK(!strcmp(get_str("1.3.6.1.2.1.47.1.1.1.1.15.18"), "A18"));
    CHECK(!strcmp(get_str("1.3.6.1.2.1.31.1.1.1.18.2"), "b"));
    in = cJSON_Parse("{\"sys_location\":\"Rack 5\",\"entities\":[{\"index\":3,\"alias\":\"x\"}]}");
    w0 = sa_fake.kv_writes;
    CHECK_EQ(snmp_agent_json_set_config(in, msg, sizeof(msg)), ESP_OK);
    CHECK_EQ(sa_fake.kv_writes - w0, 2);   /* config and aliases, once each */
    cJSON_Delete(in);
    in = cJSON_Parse("{\"interfaces\":[{\"if_index\":1,\"alias\":\"a\"},{\"if_index\":2,\"alias\":\"b\"},"
                     "{\"if_index\":1,\"alias\":\"c\"}]}");
    w0 = sa_fake.kv_writes;
    CHECK_EQ(snmp_agent_json_set_config(in, msg, sizeof(msg)), ESP_ERR_INVALID_ARG);
    CHECK(strstr(msg, "at most 2") != NULL);
    cJSON_Delete(in);
    p = snprintf(big, sizeof(big), "{\"sys_location\":\"never\",\"entities\":[");
    for (int i = 0; i < 19; i++) {
        p += snprintf(big + p, sizeof(big) - (size_t)p, "%s{\"index\":1,\"alias\":\"z\"}", i ? "," : "");
    }
    snprintf(big + p, sizeof(big) - (size_t)p, "]}");
    in = cJSON_Parse(big);
    CHECK_EQ(snmp_agent_json_set_config(in, msg, sizeof(msg)), ESP_ERR_INVALID_ARG);
    CHECK(strstr(msg, "at most 18") != NULL);
    cJSON_Delete(in);
    CHECK_EQ(sa_fake.kv_writes - w0, 0);
    snmp_agent_get_config(&cfg);
    CHECK(!strcmp(cfg.sys_location, "Rack 5"));
    /* the single-row setters skip unchanged values too */
    w0 = sa_fake.kv_writes;
    CHECK_EQ(snmp_agent_set_if_alias(2, "b"), ESP_OK);
    CHECK_EQ(snmp_agent_set_entity_alias(3, "x", NULL), ESP_OK);
    CHECK_EQ(snmp_agent_set_config(&cfg, msg, sizeof(msg)), ESP_OK);
    CHECK_EQ(sa_fake.kv_writes - w0, 0);
    CHECK_EQ(snmp_agent_set_if_alias(2, "c"), ESP_OK);
    CHECK_EQ(sa_fake.kv_writes - w0, 1);

    in = cJSON_Parse("{\"name\":\"ops\",\"auth\":\"sha\",\"priv\":\"aes128\",\"auth_pass\":\"authpass1\","
                     "\"priv_pass\":\"privpass1\",\"access\":\"rw\",\"view\":\"core-switch\"}");
    CHECK_EQ(snmp_agent_json_add_user(in, msg, sizeof(msg)), ESP_OK);
    cJSON_Delete(in);
    in = cJSON_Parse("{\"name\":\"ops\",\"access\":\"ro\"}");
    CHECK_EQ(snmp_agent_json_update_user(in, msg, sizeof(msg)), ESP_OK);
    cJSON_Delete(in);
    in = cJSON_Parse("{\"name\":\"ops\",\"access\":\"admin\"}");
    CHECK_EQ(snmp_agent_json_update_user(in, msg, sizeof(msg)), ESP_ERR_INVALID_ARG);
    cJSON_Delete(in);
    cJSON *u = snmp_agent_json_users();
    cJSON *u0 = cJSON_GetArrayItem(u, 0);
    CHECK(!strcmp(cJSON_GetObjectItem(u0, "level")->valuestring, "authPriv"));
    CHECK(!strcmp(cJSON_GetObjectItem(u0, "access")->valuestring, "ro"));
    CHECK(!strcmp(cJSON_GetObjectItem(u0, "priv")->valuestring, "aes"));
    char *txt = cJSON_PrintUnformatted(u);
    CHECK(!strstr(txt, "pass1") && !strstr(txt, "auth_pass"));   /* passwords never returned */
    free(txt);
    cJSON_Delete(u);
    cJSON *e = snmp_agent_json_engine();
    CHECK(!strcmp(cJSON_GetObjectItem(e, "engine_id")->valuestring, "8001869f03240ac4112233"));
    cJSON_Delete(e);
    cJSON *k = snmp_agent_json_counters();
    CHECK(cJSON_GetObjectItem(k, "traps_sent") != NULL);
    cJSON_Delete(k);
    in = cJSON_Parse("{\"oid\":\"coldStart\",\"receivers\":[{\"host\":\"127.0.0.1\",\"version\":\"v1\"}]}");
    char err[160];
    CHECK(snmp_agent_json_send_trap(in, err, sizeof(err)) == NULL && strstr(err, "v1"));
    cJSON_Delete(in);
}

/* ------------------------------------------------------------------ security: pre-parse, user limits */

/* sa_peek() on a built frame. */
static bool peek_frame(const fr_buf_t *f, sa_peek_t *pk) { return sa_peek(f->b, f->n, pk); }

/* v3 frame with the given user, auth/priv parameter lengths and engine ID length (prefix of eid);
 * msgFlags 0x07 (auth, priv, reportable). */
static void v3_frame(fr_buf_t *f, const char *user, size_t ulen, size_t auth, size_t priv, size_t eid_len, int gd_extra)
{
    static const char eid[40] = "\x80\x00\x01\x86\x9f\x03\x11\x22\x33\x44\x55" "ABCDEFGHIJKLMNOPQRSTUVWXYZ";
    fr_v3_t a = { eid, eid_len, user, ulen, auth, priv, 0, 0x07, gd_extra };
    fr_v3(f, &a);
}

/* Malformed-packet corpus through the receive task's pre-parse (review H1, C1). */
static void test_peek(void)
{
    fr_buf_t f;
    sa_peek_t pk;
    /* accepted: what net-snmp sends (short, 0x82 and leading-zero 0x84 lengths, as lwIP does) */
    for (int form = 0; form <= 4; form += 2) {
        fr_len_form = form;
        fr_v2c(&f, 1, "public", 6);
        CHECK(peek_frame(&f, &pk) && pk.ver == SA_PEEK_V2C && !strcmp(pk.name, "public"));
        v3_frame(&f, "simuser", 7, 12, 8, 11, 0);
        CHECK(peek_frame(&f, &pk) && pk.ver == SA_PEEK_V3 && !strcmp(pk.name, "simuser"));
        v3_frame(&f, "", 0, 0, 0, 0, 0);   /* discovery: empty engine ID and user */
        CHECK(peek_frame(&f, &pk) && pk.ver == SA_PEEK_V3 && pk.name[0] == 0);
    }
    fr_len_form = 0;
    v3_frame(&f, "abcdefghijklmnopqrstuvwxyz01234", 31, 12, 8, 32, 0);   /* every field at its maximum */
    CHECK(peek_frame(&f, &pk) && strlen(pk.name) == 31);
    static const char c32[] = "abcdefghijklmnopqrstuvwxyz012345";
    fr_v2c(&f, 1, c32, 32);
    CHECK(peek_frame(&f, &pk) && !strcmp(pk.name, c32));

    /* rejected: oversize fields (C1 and the other fixed-size fields of lwIP's request) */
    v3_frame(&f, "u", 1, 13, 0, 11, 0);
    CHECK(!peek_frame(&f, &pk));
    v3_frame(&f, "u", 1, 1000, 0, 11, 0);
    CHECK(!peek_frame(&f, &pk));
    v3_frame(&f, "u", 1, 0, 9, 11, 0);
    CHECK(!peek_frame(&f, &pk));
    v3_frame(&f, "u", 1, 0, 0, 33, 0);
    CHECK(!peek_frame(&f, &pk));
    v3_frame(&f, "abcdefghijklmnopqrstuvwxyz012345", 32, 0, 0, 11, 0);
    CHECK(!peek_frame(&f, &pk));
    fr_v2c(&f, 1, "abcdefghijklmnopqrstuvwxyz0123456", 33);
    CHECK(!peek_frame(&f, &pk));
    /* rejected: names with a NUL (lwIP's strcmp would see a prefix), empty community */
    fr_v2c(&f, 1, "pub\0lic", 7);
    CHECK(!peek_frame(&f, &pk));
    fr_v2c(&f, 1, "", 0);
    CHECK(!peek_frame(&f, &pk));
    v3_frame(&f, "ali\0ce", 6, 0, 0, 11, 0);
    CHECK(!peek_frame(&f, &pk));
    /* the old sentinel community is just an unknown community now (no special meaning) */
    fr_v2c(&f, 1, "\x01", 1);
    CHECK(peek_frame(&f, &pk) && !strcmp(pk.name, "\x01") && !sa_validate_name(pk.name, SNMP_AGENT_NAME_MAX));
    /* rejected: versions this agent does not serve (v1 = 0, 2, 4) */
    fr_v2c(&f, 0, "public", 6);
    CHECK(!peek_frame(&f, &pk) && pk.ver == -2);
    fr_v2c(&f, 2, "public", 6);
    CHECK(!peek_frame(&f, &pk) && pk.ver == -2);
    /* rejected: msgGlobalData whose declared length does not end where its fields end (the
     * decoy-USM-block trick: lwIP reads it field by field and ignores that length) */
    v3_frame(&f, "simuser", 7, 12, 0, 11, 3);
    CHECK(!peek_frame(&f, &pk));
    /* rejected: encodings lwIP refuses or reads differently */
    static const uint8_t indefinite[] = { 0x30, 0x80, 0x02, 0x01, 0x01, 0x04, 0x01, 'p', 0x00, 0x00 };
    CHECK(!sa_peek(indefinite, sizeof(indefinite), &pk));
    static const uint8_t ext_tag[] = { 0x3f, 0x05, 0x02, 0x01, 0x01, 0x04, 0x00 };
    CHECK(!sa_peek(ext_tag, sizeof(ext_tag), &pk));
    static const uint8_t len_ffff[] = { 0x30, 0x82, 0xff, 0xff, 0x02, 0x01, 0x01 };
    CHECK(!sa_peek(len_ffff, sizeof(len_ffff), &pk));
    static const uint8_t int5[] = { 0x30, 0x0a, 0x02, 0x05, 0x00, 0x00, 0x00, 0x00, 0x01, 0x04, 0x01, 'p' };
    CHECK(!sa_peek(int5, sizeof(int5), &pk));
    /* rejected: trailing bytes, every truncation, and a length longer than the datagram */
    fr_v2c(&f, 1, "public", 6);
    fr_buf_t g = f;
    g.b[g.n++] = 0;
    CHECK(!peek_frame(&g, &pk));
    for (size_t n = 0; n < f.n; n++) {
        CHECK(!sa_peek(f.b, n, &pk));
    }
    g = f;
    g.b[1] = (uint8_t)(g.b[1] + 1);
    CHECK(!peek_frame(&g, &pk));
    CHECK(!sa_peek(NULL, 0, &pk));
    /* random garbage and mutations never crash (ASan) */
    for (int it = 0; it < 50000; it++) {
        uint8_t b[256];
        size_t n = (size_t)(random() % sizeof(b));
        if (it & 1) {
            memcpy(b, f.b, f.n);
            n = f.n;
            b[random() % n] = (uint8_t)random();
        } else {
            for (size_t i = 0; i < n; i++) {
                b[i] = (uint8_t)random();
            }
        }
        uint8_t *heap = malloc(n ? n : 1);   /* exact size: ASan sees any over-read */
        memcpy(heap, b, n);
        sa_peek(heap, n, &pk);
        free(heap);
    }
}

/* review H6: engine ID + user name <= 30 bytes (lwIP's usmUserTable index array) */
static void test_user_limits(void)
{
    boot();
    char msg[160];
    sa_lock();
    uint8_t elen = g_sa.eid_len;
    sa_unlock();
    CHECK_EQ(elen, 11);
    snmp_agent_user_t u = { .view = "device" };
    strcpy(u.name, "abcdefghijklmnopqrs");   /* 19: fits with 11 */
    CHECK_EQ(snmp_agent_add_user(&u, NULL, NULL, msg, sizeof(msg)), ESP_OK);
    strcpy(u.name, "abcdefghijklmnopqrst");  /* 20: too long */
    CHECK_EQ(snmp_agent_add_user(&u, NULL, NULL, msg, sizeof(msg)), ESP_ERR_INVALID_ARG);
    CHECK(strstr(msg, "at most 19"));
    strcpy(u.name, "abcdefghijklmnopqrstuvwxyz012345");   /* 32 */
    CHECK_EQ(snmp_agent_add_user(&u, NULL, NULL, msg, sizeof(msg)), ESP_ERR_INVALID_ARG);

    /* an engine ID that leaves no room for an existing user is refused */
    snmp_agent_config_t c;
    snmp_agent_get_config(&c);
    strcpy(c.engine_id_hex, "800000000401020304050607");   /* 12 bytes: the 19-char user no longer fits */
    CHECK_EQ(snmp_agent_set_config(&c, msg, sizeof(msg)), ESP_ERR_INVALID_ARG);
    CHECK(strstr(msg, "abcdefghijklmnopqrs"));
    strcpy(c.engine_id_hex, "8000000004010203040506");     /* 11 bytes: fine */
    CHECK_EQ(snmp_agent_set_config(&c, msg, sizeof(msg)), ESP_OK);
    strcpy(c.engine_id_hex, "80000000040102030405060708090a0b0c0d0e0f101112131415161718191a1b");   /* 32 */
    CHECK_EQ(snmp_agent_set_config(&c, msg, sizeof(msg)), ESP_ERR_INVALID_ARG);

    /* a stored user that does not fit (older firmware) is kept, flagged and never reaches lwIP */
    sa_lock();
    int slot = -1;
    for (int i = 0; i < SNMP_AGENT_MAX_USERS && slot < 0; i++) {
        if (!g_sa.users[i].used) {
            slot = i;
        }
    }
    CHECK(slot >= 0);
    sa_user_t legacy = { .used = true, .name = "abcdefghijklmnopqrstuvwxyz01234", .view = "device" };
    g_sa.users[slot] = legacy;
    const sa_user_t *lu = sa_user_find(legacy.name);
    CHECK(lu && !sa_user_usable(lu) && sa_user_keys_ok(lu));
    CHECK(sa_user_usable(sa_user_find("abcdefghijklmnopqrs")));
    sa_unlock();
    snmp_agent_user_t g;
    CHECK_EQ(snmp_agent_get_user(legacy.name, &g), ESP_OK);
    CHECK(g.name_too_long && !g.needs_password);
    CHECK_EQ(snmp_agent_get_user("abcdefghijklmnopqrs", &g), ESP_OK);
    CHECK(!g.name_too_long);
    CHECK(sa_user_name_fits(30 - 11, 11) && !sa_user_name_fits(31 - 11, 11) && !sa_user_name_fits(0, 11) &&
          !sa_user_name_fits(1, 30));
}

/* review L9: OID text parsing (trap OIDs and varbind refs come from REST/MCP) */
static void test_oid_limits(void)
{
    sa_oid_t o;
    CHECK(sa_oid_parse("1.3.6.1.2.1.1.1.0", &o) && o.len == 9);
    CHECK(sa_oid_parse("1.3.4294967295", &o) && o.v[2] == 4294967295u);
    CHECK(!sa_oid_parse("1.3.4294967296", &o));   /* saturated to 0xFFFFFFFF on a 32-bit target */
    CHECK(!sa_oid_parse("1.3.99999999999999999999999", &o));
    CHECK(!sa_oid_parse("3.1", &o));
    CHECK(!sa_oid_parse("1.40", &o));
    CHECK(sa_oid_parse("2.100.3", &o));
    CHECK(sa_oid_parse_suffix("4294967295.7", &o) && o.len == 2);   /* suffixes have no arc rules */
}

int main(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    srandom(1);   /* reproducible random input */
    test_peek();
    test_user_limits();
    test_oid_limits();
    test_key_localization();
    test_engine_id();
    test_engine_time();
    test_config();
    test_users();
    test_key_oom();
    test_counters();
    test_interfaces();
    test_entity();
    test_sensors();
    test_walk();
    test_json();
    test_traps_local();
    test_trap_jobs();
    test_trap_answer_contract();
    printf("%d checks, %d failed\n", s_checks, s_fail);
    return s_fail ? 1 : 0;
}

/* Host test of lwIP's SNMP message parser as the device builds it (ASan/UBSan):
 *   - components/snmp_agent/lwip_patched/snmp_msg.c (default), or the unpatched IDF file
 *     (make lwip-unpatched: the oversize msgAuthenticationParameters frame must then make ASan
 *     report a stack-buffer-overflow, which shows that this test detects the bug);
 *   - the request check hook (SNMP_MSG_REQUEST_CHECK) that binds lwIP's parse to the receive
 *     task's pre-parse (sa_peek.c), including a differential fuzz: for every mutated frame that
 *     sa_peek() accepts, lwIP must decode the same version and community/user.
 * Frames go through snmp_receive() exactly as on the device; the MIB tree, USM and transport
 * are stubs (stubs.c). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "lwip/apps/snmp.h"
#include "lwip/apps/snmp_core.h"
#include "lwip/pbuf.h"
#include "snmp_msg.h"
#include "../snmp_frames.h"

static int s_fail, s_checks;
#define CHECK(c)                                                                     \
    do {                                                                             \
        s_checks++;                                                                  \
        if (!(c)) {                                                                  \
            s_fail++;                                                                \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);             \
        }                                                                            \
    } while (0)

/* stubs.c */
extern int g_stub_get_user_calls, g_stub_sends;
extern const char *g_stub_engine_id;
extern u8_t g_stub_engine_id_len;

#ifndef UNPATCHED
/* sa_peek.c (compiled in; its sa_peek_t layout is mirrored here to keep lwIP's and the
 * agent's headers apart) */
typedef struct {
    int ver;
    char name[33];
} peek_t;
_Bool sa_peek(const uint8_t *buf, size_t len, peek_t *out);
#endif

/* ------------------------------------------------------------------ the request check hook */

static int s_hook_calls, s_hook_mismatch;
static int s_hook_version = -1;
static char s_hook_name[64];
static const char *s_expect_name;   /* NULL: accept everything */
static int s_expect_ver = -1;        /* -1: any */

/* The hook (-DSNMP_MSG_REQUEST_CHECK=test_request_check in the Makefile): records what lwIP
 * decoded and vetoes (returns 0) when it differs from the expected version/name. */
u8_t test_request_check(u8_t version, const char *name)
{
    s_hook_calls++;
    s_hook_version = version;
    snprintf(s_hook_name, sizeof(s_hook_name), "%s", name);
    if ((s_expect_ver >= 0 && version != s_expect_ver) || (s_expect_name && strcmp(s_expect_name, name))) {
        s_hook_mismatch++;
        return 0;
    }
    return 1;
}

/* Feeds a frame to snmp_receive(); returns how many replies lwIP tried to send. */
static int feed_raw(const uint8_t *b, size_t n)
{
    struct pbuf *p = pbuf_alloc(PBUF_TRANSPORT, (u16_t)n, PBUF_RAM);
    if (!p) {
        abort();
    }
    pbuf_take(p, b, (u16_t)n);
    ip_addr_t src;
    ip_addr_set_zero(&src);
    int before = g_stub_sends;
    snmp_receive(NULL, p, &src, 50000);
    pbuf_free(p);
    return g_stub_sends - before;
}

static int feed(const fr_buf_t *f) { return feed_raw(f->b, f->n); }

static const char EID[] = "\x80\x00\x01\x86\x9f\x03\x11\x22\x33\x44\x55";   /* 11 bytes */

/* v3 frame with msgFlags 0x04 (reportable only, noAuthNoPriv). */
static void v3(fr_buf_t *f, const char *eid, size_t eid_len, const char *user, size_t user_len, size_t auth_len,
               size_t priv_len, size_t ctx_name_len)
{
    fr_v3_t a = { eid, eid_len, user, user_len, auth_len, priv_len, ctx_name_len, 0x04, 0 };
    fr_v3(f, &a);
}

/* Field-size limits of the v2c/v3 parser (incl. the oversize-field cases) and the request hook. */
static void test_fields(void)
{
    fr_buf_t f;
    /* baseline: a well-formed v2c GET and a v3 discovery request are processed */
    fr_v2c(&f, 1, "public", 6);
    feed(&f);
#ifndef UNPATCHED
    CHECK(s_hook_calls == 1 && s_hook_version == 1 && !strcmp(s_hook_name, "public"));
#endif
    v3(&f, "", 0, "", 0, 0, 0, 0);
    unsigned long errs = snmp_stats.inasnparseerrs;
    CHECK(feed(&f) == 1);   /* report (unknownEngineID) */
    CHECK(snmp_stats.inasnparseerrs == errs);
    /* the same with 0x84 long-form lengths everywhere: lwIP answers both */
    fr_len_form = 4;
    fr_v2c(&f, 1, "public", 6);
    CHECK(feed(&f) == 1);
    v3(&f, "", 0, "", 0, 0, 0, 0);
    CHECK(feed(&f) == 1);
    fr_len_form = 0;
    CHECK(snmp_stats.inasnparseerrs == errs);

    /* a SET with an empty write community (the agent's read-only device view) is answered with
     * notWritable (upstream lwIP with v3 compiled in dropped it, see the PATCH in snmp_msg.c) */
    {
        fr_buf_t m = { 0 };
        fr_int(&m, 1);
        fr_str(&m, "public", 6);
        fr_pdu(&m, 0xa3);
        f.n = 0;
        fr_tlv(&f, 0x30, m.b, m.n);
        int sent = feed(&f);
#ifndef UNPATCHED
        CHECK(sent == 1);
#else
        printf("unpatched: read-only SET answered: %d\n", sent);
#endif
    }

    /* C1: msgAuthenticationParameters of 12 is accepted, 13 and 1000 are parse errors (the
     * unpatched file overflows the stack here: ASan aborts) */
    v3(&f, EID, 11, "user", 4, 12, 0, 0);
    errs = snmp_stats.inasnparseerrs;
    feed(&f);
    CHECK(snmp_stats.inasnparseerrs == errs);
    v3(&f, EID, 11, "user", 4, 13, 0, 0);
    CHECK(feed(&f) == 0);
    CHECK(snmp_stats.inasnparseerrs == errs + 1);
    v3(&f, "", 0, "user", 4, 1000, 0, 0);
    CHECK(feed(&f) == 0);
    CHECK(snmp_stats.inasnparseerrs == errs + 2);
    v3(&f, EID, 11, "", 0, 1400, 0, 0);
    CHECK(feed(&f) == 0);

    /* the other fixed-size fields: msgPrivacyParameters 8, engine ID 32, user name 31 (32 is
     * rejected: lwIP keeps it without a terminator), contextName 32 */
    static const char long_eid[40] = "\x80\x00\x01\x86\x9f\x04ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
    static const char long_user[40] = "abcdefghijklmnopqrstuvwxyz0123456789ABC";
    errs = snmp_stats.inasnparseerrs;
    v3(&f, EID, 11, "user", 4, 0, 9, 0);
    CHECK(feed(&f) == 0);
    v3(&f, long_eid, 33, "user", 4, 0, 0, 0);
    CHECK(feed(&f) == 0);
    v3(&f, EID, 11, long_user, 32, 0, 0, 0);
    CHECK(feed(&f) == 0);
    v3(&f, EID, 11, "user", 4, 0, 0, 33);
    CHECK(feed(&f) == 0);
    CHECK(snmp_stats.inasnparseerrs == errs + 4);
    v3(&f, long_eid, 32, "user", 4, 12, 8, 32);   /* all at their maximum: parsed */
    CHECK(feed(&f) == 1);                         /* report: unknownEngineID */
    v3(&f, EID, 11, "user", 4, 12, 8, 32);
    CHECK(feed(&f) == 1);                         /* response (noSuchObject) */
    CHECK(snmp_stats.inasnparseerrs == errs + 4);
    v3(&f, EID, 11, long_user, 31, 0, 0, 0);
    s_hook_calls = 0;
    feed(&f);
    CHECK(snmp_stats.inasnparseerrs == errs + 4);
#ifndef UNPATCHED
    CHECK(s_hook_calls == 1 && strlen(s_hook_name) == 31);   /* NUL terminated at 31 */

    /* H1: the hook sees lwIP's own version and user and can veto the frame before any lookup */
    s_expect_name = "alice";
    v3(&f, EID, 11, "mallory", 7, 0, 0, 0);
    int users = g_stub_get_user_calls;
    CHECK(feed(&f) == 0);
    CHECK(s_hook_version == 3 && !strcmp(s_hook_name, "mallory"));
    CHECK(g_stub_get_user_calls == users);   /* vetoed before snmpv3_get_user() */
    v3(&f, EID, 11, "alice", 5, 0, 0, 0);
    feed(&f);
    CHECK(g_stub_get_user_calls > users);
    s_expect_name = "public";
    fr_v2c(&f, 1, "other", 5);
    CHECK(feed(&f) == 0);
    CHECK(s_hook_version == 1 && !strcmp(s_hook_name, "other"));
    s_expect_name = NULL;
#endif
}

#ifndef UNPATCHED
/* Differential fuzz: mutate valid frames; whenever sa_peek() accepts one, lwIP must reach the
 * hook with exactly the version and name sa_peek() saw (or reject the frame before). */
static void test_differential(void)
{
    static fr_buf_t seeds[8];
    int ns = 0;
    fr_len_form = 0;
    fr_v2c(&seeds[ns++], 1, "public", 6);
    fr_len_form = 2;
    fr_v2c(&seeds[ns++], 1, "core-switch", 11);
    fr_len_form = 4;
    fr_v2c(&seeds[ns++], 1, "public", 6);
    fr_len_form = 0;
    v3(&seeds[ns++], EID, 11, "user", 4, 12, 8, 0);
    v3(&seeds[ns++], "", 0, "", 0, 0, 0, 0);
    fr_len_form = 2;
    v3(&seeds[ns++], EID, 11, "alice", 5, 12, 0, 4);
    fr_len_form = 4;
    v3(&seeds[ns++], EID, 11, "user", 4, 0, 0, 0);
    fr_len_form = 0;
    srandom(7);
    int accepted = 0, mism = s_hook_mismatch;
    for (int it = 0; it < 200000; it++) {
        const fr_buf_t *sd = &seeds[it % ns];
        uint8_t b[4096];
        size_t n = sd->n;
        memcpy(b, sd->b, n);
        int muts = 1 + (int)(random() % 3);
        for (int k = 0; k < muts; k++) {
            size_t at = (size_t)random() % n;
            switch (random() % 4) {
            case 0: b[at] = (uint8_t)random(); break;
            case 1: b[at] ^= (uint8_t)(1u << (random() % 8)); break;
            case 2: b[at] = (uint8_t)(b[at] + (random() % 5) - 2); break;
            default:
                if (n > 2 && at < n - 1) {
                    memmove(b + at, b + at + 1, n - at - 1);
                    n--;
                }
                break;
            }
        }
        peek_t pk;
        if (!sa_peek(b, n, &pk)) {
            continue;
        }
        accepted++;
        s_expect_ver = pk.ver;
        s_expect_name = pk.name;
        feed_raw(b, n);
    }
    s_expect_ver = -1;
    s_expect_name = NULL;
    printf("differential: %d mutated frames accepted by sa_peek, %d lwIP disagreements\n", accepted,
           s_hook_mismatch - mism);
    CHECK(accepted > 1000);
    CHECK(s_hook_mismatch == mism);
}
#endif

int main(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    /* agent setup: v2c and v3 on, v1 off, empty write community */
    snmp_set_community("public");
    snmp_set_community_write("");
    snmp_v1_enable(0);
    snmp_v2c_enable(1);
    snmp_v3_enable(1);
    g_stub_engine_id = EID;
    g_stub_engine_id_len = 11;
    test_fields();
#ifndef UNPATCHED
    test_differential();
#endif
    printf("%d checks, %d failed\n", s_checks, s_fail);
    return s_fail ? 1 : 0;
}

/* Traps and informs on request (PLAN 12), ported from esp32SnmpEmulator trap_sender.c onto the
 * portable BER encoder and USM primitives: v2c Trap/Inform, v3 Trap (this agent is the
 * authoritative engine) and v3 Inform (engine discovery per receiver, cached engine ID).
 * Nothing is stored: each call names its receivers. BSD sockets (lwIP on the device).
 *
 * Tasks: REST and MCP run it as jobs in the "snmp_trap" worker (sa_json.c, PSRAM stack);
 * host tools call snmp_agent_send_trap directly, possibly in parallel. Locks: sa_trap_lock for
 * the engine cache and the pacing bucket (short), sa_lock for agent state and counters,
 * sa_req_lock per real-agent read (snmp_agent_read_oid). Memory: message, PDU and receive
 * buffers (3 x 1472 B) and varbind arrays are PSRAM; the worker keeps its socket and buffers.
 * Known limit (docs, review L1): inform acknowledgements and reports are matched by request or
 * message ID only, not authenticated. Same on every board. */
#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "sa_internal.h"
#include "sa_ber.h"
#ifdef ESP_PLATFORM
#include "lwip/sockets.h"
#include <unistd.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#endif

#define MSG_MAX       1472   /* one UDP datagram in a 1500-byte MTU */
#define ENGINE_CACHE  4      /* receivers whose discovered engine (v3 informs) is remembered */

typedef struct {
    sa_oid_t oid;
    sa_val_t val;
} vb_t;

typedef struct {
    sa_oid_t trap_oid;
    uint32_t uptime;
    vb_t *vb;
    size_t nvb;
} trap_t;

typedef struct {
    char user[SNMP_AGENT_NAME_MAX + 1];
    int auth, priv;
    bool stored_keys;               /* keys of an agent user (localized to our engine ID) */
    uint8_t akey[20], pkey[20];
    char apass[SNMP_AGENT_PASS_MAX + 1], ppass[SNMP_AGENT_PASS_MAX + 1];
} cred_t;

typedef struct {
    bool used;
    uint32_t ip;
    uint16_t port;
    uint8_t eid[SNMP_AGENT_ENGINE_ID_MAX];
    uint8_t elen;
    uint32_t boots, etime;
    int64_t at_us;
} engine_t;

/* Shared by concurrent calls, guarded by sa_trap_lock(), which is held only for short
 * reads and updates, never across DNS, sends or waits for replies (audit H3). */
static engine_t s_engines[ENGINE_CACHE];
static int64_t s_bucket_us;
static const snmp_agent_dataset_ops_t *s_ds_ops;

int sa_trap_call_max_ms = SNMP_AGENT_TRAP_CALL_MAX_MS;

static const struct {
    const char *name;
    uint32_t last;
} STD[] = { { "coldStart", 1 }, { "warmStart", 2 }, { "linkDown", 3 }, { "linkUp", 4 }, { "authenticationFailure", 5 } };
/* snmpTraps (RFC 3418): the standard traps are snmpTraps.1 .. .5 */
static const uint32_t SNMP_TRAPS[] = { 1, 3, 6, 1, 6, 3, 1, 1, 5 };
static const uint32_t SYSUPTIME0[] = { 1, 3, 6, 1, 2, 1, 1, 3, 0 };
static const uint32_t TRAPOID0[] = { 1, 3, 6, 1, 6, 3, 1, 1, 4, 1, 0 };

/* ------------------------------------------------------------------ dataset resolver */

/* Also bumps cfg_version, so the lwIP glue re-applies its configuration on the next packet. */
void snmp_agent_set_dataset_resolver(const snmp_agent_dataset_ops_t *ops)
{
    sa_lock();
    s_ds_ops = ops;
    g_sa.cfg_version++;
    sa_unlock();
}

const snmp_agent_dataset_ops_t *sa_dataset_ops(void)
{
    sa_lock();
    const snmp_agent_dataset_ops_t *o = s_ds_ops;
    sa_unlock();
    return o;
}

/* ------------------------------------------------------------------ literals */

#define ERR(...)                           \
    do {                                   \
        if (err && n) {                    \
            snprintf(err, n, __VA_ARGS__); \
        }                                  \
    } while (0)

static bool ieq(const char *a, const char *b)
{
    while (*a && *b && tolower((unsigned char)*a) == tolower((unsigned char)*b)) {
        a++;
        b++;
    }
    return !*a && !*b;
}

/* net-snmp style type letters (snmptrap) or full names; 0x104 is a private code for hex input
 * (encoded as OCTET STRING); 0 = unknown. */
static int type_from_name(const char *t)
{
    if (!strcmp(t, "i") || ieq(t, "integer") || ieq(t, "integer32") || ieq(t, "int")) return ASN_INTEGER;
    if (!strcmp(t, "u") || ieq(t, "unsigned") || ieq(t, "unsigned32") || ieq(t, "gauge") || ieq(t, "gauge32")) return ASN_GAUGE32;
    if (!strcmp(t, "c") || ieq(t, "counter") || ieq(t, "counter32")) return ASN_COUNTER32;
    if (!strcmp(t, "C") || ieq(t, "counter64")) return ASN_COUNTER64;
    if (!strcmp(t, "t") || ieq(t, "timeticks")) return ASN_TIMETICKS;
    if (!strcmp(t, "s") || ieq(t, "string") || ieq(t, "octetstring") || ieq(t, "octet_string")) return ASN_OCTET_STR;
    if (!strcmp(t, "x") || ieq(t, "hex") || ieq(t, "hexstring") || ieq(t, "hex-string")) return 0x104;
    if (!strcmp(t, "o") || ieq(t, "oid") || ieq(t, "objectidentifier")) return ASN_OID;
    if (!strcmp(t, "a") || ieq(t, "ipaddress") || ieq(t, "ip")) return ASN_IPADDR;
    if (!strcmp(t, "n") || ieq(t, "null")) return ASN_NULL;
    return 0;
}

/* Whole decimal string: signed fits Integer32, unsigned at most max (no minus sign). */
static bool parse_num(const char *s, bool sign, uint64_t max, int64_t *out)
{
    char *end;
    errno = 0;
    if (!*s) {
        return false;
    }
    if (sign) {
        long long v = strtoll(s, &end, 10);
        if (*end || errno || v < -2147483648LL || v > 2147483647LL) {
            return false;
        }
        *out = v;
    } else {
        if (*s == '-') {
            return false;
        }
        unsigned long long v = strtoull(s, &end, 10);
        if (*end || errno || v > max) {
            return false;
        }
        *out = (int64_t)v;
    }
    return true;
}

/* A literal varbind value from its type and text, in lwIP's raw value layout. */
static bool literal(const char *type, const char *text, sa_val_t *v)
{
    int t = type_from_name(type);
    int64_t n;
    memset(v, 0, offsetof(sa_val_t, v) + 8);
    switch (t) {
    case ASN_INTEGER:
        if (!parse_num(text, true, 0, &n)) return false;
        sa_val_int(v, (int32_t)n);
        return true;
    case ASN_GAUGE32:
    case ASN_COUNTER32:
    case ASN_TIMETICKS:
        if (!parse_num(text, false, 0xFFFFFFFFull, &n)) return false;
        sa_val_u32(v, (uint8_t)t, (uint32_t)n);
        return true;
    case ASN_COUNTER64: {
        char *end;
        errno = 0;
        if (!*text || *text == '-') return false;
        unsigned long long u = strtoull(text, &end, 10);
        if (*end || errno) return false;
        sa_val_u64(v, u);
        return true;
    }
    case ASN_OCTET_STR:
        if (strlen(text) > 255) return false;
        sa_val_str(v, text);
        return true;
    case 0x104: { /* hex: "0a 1b", "0a:1b", "0a1b" */
        uint8_t buf[255];
        size_t len = 0;
        int nib = -1;
        for (const char *p = text; *p; p++) {
            if (*p == ' ' || *p == ':' || *p == '-') continue;
            if (!isxdigit((unsigned char)*p)) return false;
            int d = isdigit((unsigned char)*p) ? *p - '0' : tolower((unsigned char)*p) - 'a' + 10;
            if (nib < 0) {
                nib = d;
            } else {
                if (len >= sizeof(buf)) return false;
                buf[len++] = (uint8_t)(nib << 4 | d);
                nib = -1;
            }
        }
        if (nib >= 0) return false;
        sa_val_bytes(v, buf, len);
        return true;
    }
    case ASN_OID: {
        sa_oid_t o;
        if (!sa_ref_parse(text, &o)) return false;
        sa_val_oid(v, o.v, o.len);
        return true;
    }
    case ASN_IPADDR: {
        struct in_addr a;
        if (!inet_aton(text, &a)) return false;
        sa_val_ip(v, a.s_addr);
        return true;
    }
    case ASN_NULL:
        v->type = ASN_NULL;
        v->len = 0;
        return true;
    default:
        return false;
    }
}

/* ------------------------------------------------------------------ encoding */

static void put_val(sa_ber_w_t *w, const sa_val_t *v)
{
    switch (v->type) {
    case ASN_INTEGER:
        sa_ber_put_int(w, ASN_INTEGER, v->v.i32);
        break;
    case ASN_COUNTER32:
    case ASN_GAUGE32:
    case ASN_TIMETICKS:
        sa_ber_put_uint(w, v->type, v->v.u32);
        break;
    case ASN_COUNTER64:
        sa_ber_put_uint(w, v->type, v->v.u64);
        break;
    case ASN_OID: {
        sa_oid_t o;
        size_t n = v->len / 4;
        o.len = (uint8_t)(n > SA_OID_MAX ? SA_OID_MAX : n);
        memcpy(o.v, v->v.oid, o.len * 4u);
        sa_ber_put_oid(w, &o);
        break;
    }
    case ASN_NULL:
        sa_ber_put_null(w, ASN_NULL);
        break;
    default:
        /* a dataset or MIB read never sets len past the buffer, but the encoder must not
         * trust it (review H4: values read into fixed buffers are bounded at the reader) */
        sa_ber_put_str(w, v->type, v->v.bytes, v->len > SNMP_AGENT_VALUE_MAX ? SNMP_AGENT_VALUE_MAX : v->len);
        break;
    }
}

/* RFC 3416 4.2.6: the first two varbinds of a v2 Trap or Inform are sysUpTime.0 and
 * snmpTrapOID.0, then the request's varbinds. */
static void put_varbinds(sa_ber_w_t *w, const trap_t *t)
{
    sa_oid_t o;
    size_t vbl = sa_ber_seq_begin(w, ASN_SEQUENCE);
    size_t m = sa_ber_seq_begin(w, ASN_SEQUENCE);
    memcpy(o.v, SYSUPTIME0, sizeof(SYSUPTIME0));
    o.len = SA_ARRAY_LEN(SYSUPTIME0);
    sa_ber_put_oid(w, &o);
    sa_ber_put_uint(w, ASN_TIMETICKS, t->uptime);
    sa_ber_seq_end(w, m);
    m = sa_ber_seq_begin(w, ASN_SEQUENCE);
    memcpy(o.v, TRAPOID0, sizeof(TRAPOID0));
    o.len = SA_ARRAY_LEN(TRAPOID0);
    sa_ber_put_oid(w, &o);
    sa_ber_put_oid(w, &t->trap_oid);
    sa_ber_seq_end(w, m);
    for (size_t i = 0; i < t->nvb; i++) {
        m = sa_ber_seq_begin(w, ASN_SEQUENCE);
        sa_ber_put_oid(w, &t->vb[i].oid);
        put_val(w, &t->vb[i].val);
        sa_ber_seq_end(w, m);
    }
    sa_ber_seq_end(w, vbl);
}

/* SNMPv2 Trap / Inform PDU, or an empty Get (t == NULL) for engine discovery */
static void put_pdu(sa_ber_w_t *w, uint8_t tag, int32_t reqid, const trap_t *t)
{
    size_t m = sa_ber_seq_begin(w, tag);
    sa_ber_put_int(w, ASN_INTEGER, reqid);
    sa_ber_put_int(w, ASN_INTEGER, 0);
    sa_ber_put_int(w, ASN_INTEGER, 0);
    if (t) {
        put_varbinds(w, t);
    } else {
        size_t e = sa_ber_seq_begin(w, ASN_SEQUENCE);
        sa_ber_seq_end(w, e);
    }
    sa_ber_seq_end(w, m);
}

/* Community-based v2c message (version field 1); 0 when it does not fit cap. */
static size_t build_v2c(uint8_t *buf, size_t cap, const char *community, const trap_t *t, bool inform, int32_t reqid)
{
    sa_ber_w_t w;
    sa_ber_w_init(&w, buf, cap);
    size_t m = sa_ber_seq_begin(&w, ASN_SEQUENCE);
    sa_ber_put_int(&w, ASN_INTEGER, 1);
    sa_ber_put_str(&w, ASN_OCTET_STR, community, strlen(community));
    put_pdu(&w, inform ? PDU_INFORM : PDU_TRAPV2, reqid, t);
    sa_ber_seq_end(&w, m);
    return w.overflow ? 0 : w.pos;
}

/* SNMPv3 message around an encoded PDU. Keys are unused for noAuthNoPriv.
 * RFC 3412 msgGlobalData + RFC 3414 USM security parameters. The scoped PDU is encrypted
 * first (privacy), then msgAuthenticationParameters is sent as 12 zero bytes and the HMAC
 * over the whole finished message is written into that place (RFC 3414 6.3.1). The scratch
 * buffers are PSRAM, freed before return. 0 on overflow or a crypto failure. */
static size_t build_v3(uint8_t *buf, size_t cap, int32_t msgid, bool reportable, const uint8_t *eid, uint8_t elen,
                       uint32_t boots, uint32_t etime, const char *user, int auth, int priv, const uint8_t *akey,
                       const uint8_t *pkey, const uint8_t *pdu, size_t pdu_len)
{
    size_t scap = pdu_len + 80;
    uint8_t *scoped = sa_malloc_big(scap + 8);
    uint8_t *enc = priv ? sa_malloc_big(scap + 8) : NULL;
    if (!scoped || (priv && !enc)) {
        sa_free(scoped);
        sa_free(enc);
        return 0;
    }
    sa_ber_w_t s;
    sa_ber_w_init(&s, scoped, scap);
    size_t sm = sa_ber_seq_begin(&s, ASN_SEQUENCE);
    sa_ber_put_str(&s, ASN_OCTET_STR, eid, elen);   /* contextEngineID */
    sa_ber_put_str(&s, ASN_OCTET_STR, "", 0);       /* contextName */
    sa_ber_put_raw(&s, pdu, pdu_len);
    sa_ber_seq_end(&s, sm);

    uint8_t salt[8] = { 0 };
    size_t enc_len = 0;
    if (priv && (s.overflow || !sa_usm_encrypt(priv, pkey, boots, etime, scoped, s.pos, enc, &enc_len, salt))) {
        sa_free(scoped);
        sa_free(enc);
        return 0;
    }
    uint8_t flags = (uint8_t)((auth ? 1 : 0) | (priv ? 2 : 0) | (reportable ? 4 : 0));
    sa_ber_w_t w;
    sa_ber_w_init(&w, buf, cap);
    size_t m = sa_ber_seq_begin(&w, ASN_SEQUENCE);
    sa_ber_put_int(&w, ASN_INTEGER, 3);
    size_t g = sa_ber_seq_begin(&w, ASN_SEQUENCE);
    sa_ber_put_int(&w, ASN_INTEGER, msgid);
    sa_ber_put_int(&w, ASN_INTEGER, MSG_MAX);
    sa_ber_put_str(&w, ASN_OCTET_STR, &flags, 1);
    sa_ber_put_int(&w, ASN_INTEGER, 3);             /* USM */
    sa_ber_seq_end(&w, g);
    size_t sp = sa_ber_seq_begin(&w, ASN_OCTET_STR);
    size_t sps = sa_ber_seq_begin(&w, ASN_SEQUENCE);
    sa_ber_put_str(&w, ASN_OCTET_STR, eid, elen);
    sa_ber_put_int(&w, ASN_INTEGER, boots);
    sa_ber_put_int(&w, ASN_INTEGER, etime);
    sa_ber_put_str(&w, ASN_OCTET_STR, user, strlen(user));
    static const uint8_t zeros[12] = { 0 };
    sa_ber_put_tl(&w, ASN_OCTET_STR, auth ? 12 : 0);
    size_t auth_pos = w.pos;
    if (auth) {
        sa_ber_put_raw(&w, zeros, 12);
    }
    sa_ber_put_str(&w, ASN_OCTET_STR, salt, priv ? 8 : 0);
    sa_ber_seq_end(&w, sps);
    sa_ber_seq_end(&w, sp);
    if (priv) {
        sa_ber_put_str(&w, ASN_OCTET_STR, enc, enc_len);
    } else {
        sa_ber_put_raw(&w, scoped, s.pos);
    }
    sa_ber_seq_end(&w, m);
    bool bad = w.overflow || s.overflow;
    sa_free(scoped);
    sa_free(enc);
    if (bad) {
        return 0;
    }
    if (auth && !sa_usm_hmac96(auth, akey, buf, w.pos, buf + auth_pos)) {
        return 0;
    }
    return w.pos;
}

/* ------------------------------------------------------------------ replies */

typedef struct {
    int32_t msgid;
    uint8_t flags;
    uint8_t eid[SNMP_AGENT_ENGINE_ID_MAX];
    uint8_t elen;
    uint32_t boots, etime;
    uint8_t pdu_tag;      /* 0 if encrypted */
    int32_t reqid;
    sa_oid_t first_oid;
} reply_t;

/* PDU tag, request ID and the first varbind OID (a report names its usmStats counter there). */
static bool parse_pdu(sa_ber_r_t *r, reply_t *out)
{
    uint8_t tag;
    size_t len;
    if (!sa_ber_read_tl(r, &tag, &len)) return false;
    sa_ber_r_t p = { r->p, r->p + len };
    int64_t reqid, es, ei;
    if (!sa_ber_get_int(&p, &reqid) || !sa_ber_get_int(&p, &es) || !sa_ber_get_int(&p, &ei)) return false;
    out->pdu_tag = tag;
    out->reqid = (int32_t)reqid;
    sa_ber_r_t vbl, vb;
    out->first_oid.len = 0;
    if (sa_ber_enter(&p, ASN_SEQUENCE, &vbl) && sa_ber_enter(&vbl, ASN_SEQUENCE, &vb)) {
        sa_ber_get_oid(&vb, &out->first_oid);
    }
    return true;
}

/* Just enough of a reply to match it: v2c Response (request ID), or v3 header fields, the
 * authoritative engine ID, boots and time, and for plain-text v3 the PDU. */
static bool parse_reply(const uint8_t *buf, size_t len, int *version, reply_t *out)
{
    memset(out, 0, sizeof(*out));
    sa_ber_r_t r, msg;
    sa_ber_r_init(&r, buf, len);
    int64_t ver;
    if (!sa_ber_enter(&r, ASN_SEQUENCE, &msg) || !sa_ber_get_int(&msg, &ver)) return false;
    *version = (int)ver;
    if (ver != 3) {
        const uint8_t *c;
        size_t cl;
        return sa_ber_get_str(&msg, ASN_OCTET_STR, &c, &cl) && parse_pdu(&msg, out);
    }
    sa_ber_r_t g, spr, sp;
    int64_t msgid, maxsz, model;
    const uint8_t *s;
    size_t sl;
    if (!sa_ber_enter(&msg, ASN_SEQUENCE, &g) || !sa_ber_get_int(&g, &msgid) || !sa_ber_get_int(&g, &maxsz) ||
        !sa_ber_get_str(&g, ASN_OCTET_STR, &s, &sl) || sl != 1 || !sa_ber_get_int(&g, &model)) {
        return false;
    }
    out->msgid = (int32_t)msgid;
    out->flags = s[0];
    if (!sa_ber_get_str(&msg, ASN_OCTET_STR, &s, &sl)) return false;
    sa_ber_r_init(&spr, s, sl);
    int64_t boots, etime;
    if (!sa_ber_enter(&spr, ASN_SEQUENCE, &sp) || !sa_ber_get_str(&sp, ASN_OCTET_STR, &s, &sl) ||
        sl > SNMP_AGENT_ENGINE_ID_MAX || !sa_ber_get_int(&sp, &boots) || !sa_ber_get_int(&sp, &etime)) {
        return false;
    }
    memcpy(out->eid, s, sl);
    out->elen = (uint8_t)sl;
    out->boots = (uint32_t)boots;
    out->etime = (uint32_t)etime;
    if (out->flags & 2) {
        return true;   /* encrypted: a response (reports are never encrypted) */
    }
    sa_ber_r_t sc;
    if (!sa_ber_enter(&msg, ASN_SEQUENCE, &sc) || !sa_ber_get_str(&sc, ASN_OCTET_STR, &s, &sl) ||
        !sa_ber_get_str(&sc, ASN_OCTET_STR, &s, &sl)) {
        return false;
    }
    return parse_pdu(&sc, out);
}

/* Name of the usmStats counter (1.3.6.1.6.3.15.1.1.<n>.0, RFC 3414) a report carries. */
static const char *report_name(const sa_oid_t *o)
{
    static const char *names[] = { "report", "unsupportedSecLevel", "notInTimeWindow", "unknownUserName",
                                   "unknownEngineID", "wrongDigest", "decryptionError" };
    static const uint32_t usm_stats[] = { 1, 3, 6, 1, 6, 3, 15, 1, 1 };
    if (o->len >= 10 && !memcmp(o->v, usm_stats, sizeof(usm_stats)) && o->v[9] >= 1 && o->v[9] <= 6) {
        return names[o->v[9]];
    }
    return names[0];
}

/* ------------------------------------------------------------------ transport */

/* 10 notifications/s over all calls: a slot is reserved under the lock, the wait is outside. */
static void rate_pace(void)
{
    const int64_t step = 1000000 / SNMP_AGENT_TRAP_RATE_PER_S;
    sa_trap_lock();
    int64_t now = sa_now_us();
    if (s_bucket_us < now - step * SNMP_AGENT_TRAP_RATE_PER_S) {
        s_bucket_us = now - step * SNMP_AGENT_TRAP_RATE_PER_S;
    }
    s_bucket_us += step;
    int64_t wait = s_bucket_us - now;
    sa_trap_unlock();
    if (wait > 0) {
        sa_lock();
        g_sa.ctr.traps_paced++;
        sa_unlock();
        sa_sleep_ms((uint32_t)(wait / 1000 + 1));
    }
}

/* One datagram. snmpOutTraps is counted by the caller (count_notification()), not here: an
 * engine discovery probe is a Get, not a notification. */
static bool send_to(int sock, uint32_t ip, uint16_t port, const uint8_t *buf, size_t len)
{
    struct sockaddr_in to;
    memset(&to, 0, sizeof(to));
    to.sin_family = AF_INET;
    to.sin_port = htons(port);
    to.sin_addr.s_addr = ip;
    return sendto(sock, buf, len, 0, (struct sockaddr *)&to, sizeof(to)) == (int)len;
}

/* snmpOutTraps (RFC 3418: "Trap PDUs which have been generated"): once per notification and
 * receiver, at its first successful send. Inform retransmissions and the resends after a
 * notInTimeWindow / unknownEngineID report carry the same notification and are not counted;
 * v3 engine discovery probes never are. */
static void count_notification(bool *counted)
{
    if (!*counted) {
        *counted = true;
        sa_lwip_count_trap();
    }
}

typedef bool (*match_fn)(const reply_t *, int, const void *);

/* Waits up to timeout_ms, but never past `limit` (the call's deadline). */
static bool wait_reply(int sock, uint32_t ip, uint16_t port, int timeout_ms, int64_t limit, uint8_t *buf, size_t cap,
                       match_fn match, const void *ctx, reply_t *out)
{
    int64_t deadline = sa_now_us() + (int64_t)timeout_ms * 1000;
    if (deadline > limit) {
        deadline = limit;
    }
    for (;;) {
        int64_t left = deadline - sa_now_us();
        if (left <= 0) {
            return false;
        }
        int64_t ms = (left + 999) / 1000;   /* lwIP: whole ms, 0 = forever */
        struct timeval tv = { .tv_sec = (time_t)(ms / 1000), .tv_usec = (suseconds_t)((ms % 1000) * 1000) };
        setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        struct sockaddr_in from;
        socklen_t fl = sizeof(from);
        int r = (int)recvfrom(sock, buf, cap, 0, (struct sockaddr *)&from, &fl);
        if (r < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
            sa_sleep_ms(10);   /* a socket error: no busy loop until the deadline (audit L11) */
        }
        if (r <= 0) {
            continue;
        }
        if (from.sin_addr.s_addr != ip || from.sin_port != htons(port)) {
            continue;
        }
        int ver;
        if (parse_reply(buf, (size_t)r, &ver, out) && match(out, ver, ctx)) {
            return true;
        }
    }
}

static bool match_reqid(const reply_t *r, int ver, const void *ctx)
{
    return ver != 3 && r->pdu_tag == PDU_RESPONSE && r->reqid == *(const int32_t *)ctx;
}

static bool match_msgid(const reply_t *r, int ver, const void *ctx)
{
    return ver == 3 && r->msgid == *(const int32_t *)ctx;
}

static int32_t rand_id(void)
{
    return (int32_t)(sa_random32() & 0x7FFFFFFF);
}

/* ------------------------------------------------------------------ v3 */

/* sa_trap_lock() held */
static engine_t *engine_find(uint32_t ip, uint16_t port)
{
    for (int i = 0; i < ENGINE_CACHE; i++) {
        if (s_engines[i].used && s_engines[i].ip == ip && s_engines[i].port == port) {
            return &s_engines[i];
        }
    }
    return NULL;
}

/* A copy of the cached engine of a receiver: no pointer into the cache is kept across waits. */
static bool engine_get(uint32_t ip, uint16_t port, engine_t *out)
{
    sa_trap_lock();
    engine_t *e = engine_find(ip, port);
    if (e) {
        *out = *e;
    }
    sa_trap_unlock();
    return e != NULL;
}

static void engine_forget(uint32_t ip, uint16_t port)
{
    sa_trap_lock();
    engine_t *e = engine_find(ip, port);
    if (e) {
        e->used = false;
    }
    sa_trap_unlock();
}

/* sa_trap_lock() held */
static engine_t *engine_store_locked(uint32_t ip, uint16_t port, const reply_t *r)
{
    engine_t *e = engine_find(ip, port);
    if (!e) {
        e = &s_engines[0];
        for (int i = 0; i < ENGINE_CACHE; i++) {
            if (!s_engines[i].used) {
                e = &s_engines[i];
                break;
            }
            if (s_engines[i].at_us < e->at_us) {
                e = &s_engines[i];
            }
        }
    }
    e->used = true;
    e->ip = ip;
    e->port = port;
    memcpy(e->eid, r->eid, r->elen);
    e->elen = r->elen;
    e->boots = r->boots;
    e->etime = r->etime;
    e->at_us = sa_now_us();
    return e;
}

static void engine_store(uint32_t ip, uint16_t port, const reply_t *r, engine_t *copy)
{
    sa_trap_lock();
    *copy = *engine_store_locked(ip, port, r);
    sa_trap_unlock();
}

/* The receiver's snmpEngineTime now, extrapolated from when its engine was learned. */
static uint32_t engine_time_now(const engine_t *e)
{
    return e->etime + (uint32_t)((sa_now_us() - e->at_us) / 1000000);
}

/* v3 credentials of a receiver: an agent user's stored keys (traps only), or inline names and
 * passwords (auth defaults to sha, priv to aes when a priv_pass is given). An explicit level
 * may lower the security level, never raise it. */
static bool get_cred(const snmp_agent_trap_receiver_t *rc, cred_t *c, char *err, size_t n)
{
    memset(c, 0, sizeof(*c));
    if (!rc->user[0]) {
        snprintf(err, n, "v3 receiver needs 'user'");
        return false;
    }
    snprintf(c->user, sizeof(c->user), "%s", rc->user);
    bool inline_cred = rc->auth[0] || rc->auth_pass[0];
    if (!inline_cred) {
        if (rc->inform) {
            snprintf(err, n, "v3 informs need auth_pass (and priv_pass) inline: passwords are not stored");
            return false;
        }
        sa_lock();
        const sa_user_t *u = sa_user_find(rc->user);
        bool ok = u && sa_user_keys_ok(u);   /* outbound only: no usmUserTable limit */
        if (ok) {
            c->auth = u->auth;
            c->priv = u->priv;
            memcpy(c->akey, u->auth_key, 20);
            memcpy(c->pkey, u->priv_key, 20);
            c->stored_keys = true;
        }
        sa_unlock();
        if (!ok) {
            snprintf(err, n, u ? "user '%s' needs new passwords (engine ID changed)"
                               : "v3 user '%s' is not an agent user; give auth/auth_pass inline", rc->user);
            return false;
        }
    } else {
        snmp_agent_auth_t a;
        snmp_agent_priv_t p;
        if (!snmp_agent_auth_from_name(rc->auth[0] ? rc->auth : "sha", &a) ||
            !snmp_agent_priv_from_name(rc->priv[0] ? rc->priv : (rc->priv_pass[0] ? "aes" : "none"), &p)) {
            snprintf(err, n, "auth must be md5|sha|none, priv des|aes|none");
            return false;
        }
        c->auth = a;
        c->priv = a == SNMP_AGENT_AUTH_NONE ? SNMP_AGENT_PRIV_NONE : p;
        snprintf(c->apass, sizeof(c->apass), "%s", rc->auth_pass);
        snprintf(c->ppass, sizeof(c->ppass), "%s", rc->priv_pass);
        if ((c->auth && strlen(c->apass) < SNMP_AGENT_PASS_MIN) || (c->priv && strlen(c->ppass) < SNMP_AGENT_PASS_MIN)) {
            snprintf(err, n, "v3 passwords must be at least 8 characters");
            return false;
        }
    }
    if (rc->level[0]) {
        if (ieq(rc->level, "noAuthNoPriv")) {
            c->auth = SNMP_AGENT_AUTH_NONE;
            c->priv = SNMP_AGENT_PRIV_NONE;
        } else if (ieq(rc->level, "authNoPriv")) {
            if (!c->auth) {
                snprintf(err, n, "user '%s' has no auth for authNoPriv", c->user);
                return false;
            }
            c->priv = SNMP_AGENT_PRIV_NONE;
        } else if (ieq(rc->level, "authPriv")) {
            if (!c->auth || !c->priv) {
                snprintf(err, n, "user '%s' lacks auth/priv for authPriv", c->user);
                return false;
            }
        } else {
            snprintf(err, n, "level must be noAuthNoPriv|authNoPriv|authPriv");
            return false;
        }
    }
    return true;
}

static const char *level_name(const cred_t *c)
{
    return c->priv ? "authPriv" : c->auth ? "authNoPriv" : "noAuthNoPriv";
}

/* ------------------------------------------------------------------ per receiver */

static void time_limit_error(snmp_agent_trap_result_t *res)
{
    snprintf(res->error, sizeof(res->error), "call time limit (%d s) reached", sa_trap_call_max_ms / 1000);
}

/* One receiver: resolve, then v2c, or v3 with this agent as the authoritative engine (trap) or
 * the receiver's engine, discovered and cached (inform). Informs retry `retries` times with
 * timeout_ms each; nothing waits past `limit`. buf, pdu and rx are MSG_MAX each. */
static void send_one(int sock, const snmp_agent_trap_receiver_t *rc, const trap_t *t, int timeout_ms, int retries,
                     int64_t limit, uint8_t *buf, uint8_t *pdu, uint8_t *rx, snmp_agent_trap_result_t *res)
{
    snprintf(res->status, sizeof(res->status), "error");
    uint16_t port = rc->port ? rc->port : 162;
    uint32_t ip;
    if (sa_now_us() >= limit) {
        time_limit_error(res);
        return;
    }
    if (!rc->host[0] || !sa_port_resolve(rc->host, &ip)) {
        snprintf(res->error, sizeof(res->error), "cannot resolve host '%s'", rc->host);
        return;
    }
    int64_t t0 = sa_now_us();
    int tries = rc->inform ? retries + 1 : 1;
    bool counted = false;
    if (!rc->v3) {
        int32_t reqid = rand_id();
        size_t len = build_v2c(buf, MSG_MAX, rc->community[0] ? rc->community : "public", t, rc->inform, reqid);
        if (!len) {
            snprintf(res->error, sizeof(res->error), "message too large");
            return;
        }
        for (int a = 0; a < tries && sa_now_us() < limit; a++) {
            rate_pace();
            res->attempts++;
            if (!send_to(sock, ip, port, buf, len)) {
                snprintf(res->error, sizeof(res->error), "sendto failed (errno %d)", errno);
                return;
            }
            count_notification(&counted);
            if (!rc->inform) {
                snprintf(res->status, sizeof(res->status), "sent");
                return;
            }
            reply_t r;
            if (wait_reply(sock, ip, port, timeout_ms, limit, rx, MSG_MAX, match_reqid, &reqid, &r)) {
                snprintf(res->status, sizeof(res->status), "acked");
                res->rtt_ms = (int)((sa_now_us() - t0) / 1000);
                return;
            }
        }
        snprintf(res->status, sizeof(res->status), "timeout");
        if (res->attempts < tries) {
            time_limit_error(res);
        } else {
            snprintf(res->error, sizeof(res->error), "no response after %d attempt(s)", res->attempts);
        }
        return;
    }

    cred_t c;
    if (!get_cred(rc, &c, res->error, sizeof(res->error))) {
        return;
    }
    snprintf(res->level, sizeof(res->level), "%s", level_name(&c));

    uint8_t eid[SNMP_AGENT_ENGINE_ID_MAX], elen;
    uint32_t boots = 0, etime = 0;
    engine_t eng;            /* informs: a copy of the receiver's engine (cache entry) */
    bool have_eng = false;
    if (!rc->inform) {
        sa_lock();   /* traps: this agent is the authoritative engine */
        memcpy(eid, g_sa.eid, g_sa.eid_len);
        elen = g_sa.eid_len;
        etime = sa_engine_time();   /* first: it may increment boots (RFC 3414 wrap) */
        boots = g_sa.boots;
        sa_unlock();
    } else {
        have_eng = engine_get(ip, port, &eng);
        if (!have_eng) {
            /* RFC 3414 4: discovery (noAuthNoPriv, empty engine ID, reportable) */
            sa_ber_w_t w;
            sa_ber_w_init(&w, pdu, MSG_MAX);
            put_pdu(&w, PDU_GET, rand_id(), NULL);
            int32_t msgid = rand_id();
            size_t len = build_v3(buf, MSG_MAX, msgid, true, NULL, 0, 0, 0, "", 0, 0, NULL, NULL, pdu, w.pos);
            reply_t r;
            bool got = false;
            for (int a = 0; a < tries && !got && len && sa_now_us() < limit; a++) {
                send_to(sock, ip, port, buf, len);
                got = wait_reply(sock, ip, port, timeout_ms, limit, rx, MSG_MAX, match_msgid, &msgid, &r);
            }
            if (!got || !r.elen) {
                snprintf(res->status, sizeof(res->status), "timeout");
                if (sa_now_us() >= limit) {
                    time_limit_error(res);
                } else {
                    snprintf(res->error, sizeof(res->error), "engine discovery failed (no report from receiver)");
                }
                return;
            }
            engine_store(ip, port, &r, &eng);
            have_eng = true;
        }
        memcpy(eid, eng.eid, eng.elen);
        elen = eng.elen;
    }
    sa_hex(eid, elen, res->engine_id);

    /* inline passwords: localize to the engine ID in use (key cache in sa_usm.c) */
    if (!c.stored_keys || rc->inform) {
        if (!sa_usm_localize(c.auth, c.apass, strlen(c.apass), eid, elen, c.akey) ||
            (c.priv && !sa_usm_localize(c.auth, c.ppass, strlen(c.ppass), eid, elen, c.pkey))) {
            snprintf(res->error, sizeof(res->error), "key derivation failed (out of memory)");
            return;
        }
    }

    int32_t reqid = rand_id();
    sa_ber_w_t w;
    sa_ber_w_init(&w, pdu, MSG_MAX);
    put_pdu(&w, rc->inform ? PDU_INFORM : PDU_TRAPV2, reqid, t);
    if (w.overflow) {
        snprintf(res->error, sizeof(res->error), "message too large");
        return;
    }
    size_t pdu_len = w.pos;
    bool resynced = false, rekeyed = false;
    for (int a = 0; a < tries && sa_now_us() < limit; a++) {
        if (have_eng) {
            boots = eng.boots;
            etime = engine_time_now(&eng);
        }
        int32_t msgid = rand_id();
        size_t len = build_v3(buf, MSG_MAX, msgid, rc->inform, eid, elen, boots, etime, c.user, c.auth, c.priv, c.akey,
                              c.pkey, pdu, pdu_len);
        if (!len) {
            snprintf(res->error, sizeof(res->error), "message too large or encryption failed");
            return;
        }
        rate_pace();
        res->attempts++;
        if (!send_to(sock, ip, port, buf, len)) {
            snprintf(res->error, sizeof(res->error), "sendto failed (errno %d)", errno);
            return;
        }
        count_notification(&counted);
        if (!rc->inform) {
            snprintf(res->status, sizeof(res->status), "sent");
            return;
        }
        reply_t r;
        if (!wait_reply(sock, ip, port, timeout_ms, limit, rx, MSG_MAX, match_msgid, &msgid, &r)) {
            continue;
        }
        if (r.pdu_tag == PDU_REPORT) {
            const char *rep = report_name(&r.first_oid);
            if (!strcmp(rep, "notInTimeWindow") && !resynced) {
                engine_store(ip, port, &r, &eng);
                have_eng = true;
                resynced = true;
                a--;   /* retry once with the receiver's clock, not counted */
                continue;
            }
            if (!strcmp(rep, "unknownEngineID") && rc->inform && !rekeyed && r.elen &&
                (r.elen != elen || memcmp(r.eid, eid, elen))) {
                /* The receiver restarted with a new engine ID (the cache held the old one).
                 * Its report carries the new authoritative engine ID: store it, localize the
                 * keys for it and retry once, not counted, instead of failing this call. */
                engine_store(ip, port, &r, &eng);
                memcpy(eid, eng.eid, eng.elen);
                elen = eng.elen;
                sa_hex(eid, elen, res->engine_id);
                if (!sa_usm_localize(c.auth, c.apass, strlen(c.apass), eid, elen, c.akey) ||
                    (c.priv && !sa_usm_localize(c.auth, c.ppass, strlen(c.ppass), eid, elen, c.pkey))) {
                    engine_forget(ip, port);
                    snprintf(res->error, sizeof(res->error), "key derivation failed (out of memory)");
                    return;
                }
                rekeyed = true;
                resynced = false;
                a--;
                continue;
            }
            if (!strcmp(rep, "unknownEngineID") && have_eng) {
                engine_forget(ip, port);   /* rediscover next time */
            }
            snprintf(res->error, sizeof(res->error), "receiver reported %s", rep);
            return;
        }
        snprintf(res->status, sizeof(res->status), "acked");
        res->rtt_ms = (int)((sa_now_us() - t0) / 1000);
        return;
    }
    snprintf(res->status, sizeof(res->status), "timeout");
    if (res->attempts < tries) {
        time_limit_error(res);
    } else {
        snprintf(res->error, sizeof(res->error), "no response after %d attempt(s)", res->attempts);
    }
}

/* ------------------------------------------------------------------ request parsing */

/* Standard trap names map to snmpTraps.<n> (RFC 3418); anything else via sa_ref_parse. */
bool sa_trap_oid_parse(const char *s, sa_oid_t *o)
{
    for (size_t i = 0; i < SA_ARRAY_LEN(STD); i++) {
        if (ieq(s, STD[i].name)) {
            memcpy(o->v, SNMP_TRAPS, sizeof(SNMP_TRAPS));
            o->len = SA_ARRAY_LEN(SNMP_TRAPS);
            return sa_oid_append(o, STD[i].last);
        }
    }
    return sa_ref_parse(s, o) && o->len >= 2;
}

/* Live value of a varbind: the real agent, or a simulated dataset through the resolver. */
static bool read_live(const char *dataset, const sa_oid_t *oid, sa_val_t *v)
{
    if (!dataset || !dataset[0]) {
        return snmp_agent_read_oid(oid->v, oid->len, v);
    }
    const snmp_agent_dataset_ops_t *ops = sa_dataset_ops();
    if (!ops || !ops->get || (ops->exists && !ops->exists(dataset, ops->ctx))) {
        return false;
    }
    if (ops->prepare && !ops->prepare(dataset, ops->ctx)) {
        return false;
    }
    return ops->get(dataset, oid->v, oid->len, v, ops->ctx) == SNMP_AGENT_DS_OK;
}

/* Resolves the notification OID and every varbind (literal or live); the uptime is taken once,
 * so every receiver gets the same sysUpTime.0. t->vb (PSRAM) is freed by the caller. */
static bool build_trap(const snmp_agent_trap_t *req, trap_t *t, char *err, size_t n)
{
    if (!sa_trap_oid_parse(req->trap_oid, &t->trap_oid)) {
        ERR("trap_oid: an OID or coldStart|warmStart|linkDown|linkUp|authenticationFailure (got '%s')", req->trap_oid);
        return false;
    }
    t->uptime = sa_uptime_cs();
    t->nvb = req->nvb;
    t->vb = req->nvb ? sa_calloc_big(req->nvb, sizeof(vb_t)) : NULL;
    if (req->nvb && !t->vb) {
        ERR("out of memory");
        return false;
    }
    if (req->dataset[0] && !sa_validate_name(req->dataset, SNMP_AGENT_NAME_MAX)) {
        ERR("dataset: invalid name '%s'", req->dataset);
        return false;
    }
    /* No sa_req_lock() around the loop (audit M12): a dataset lookup can wait up to 2 s for a
     * first index, and 30 of them would stall the SNMP agent task for a minute. Real-agent
     * reads take it per object (snmp_agent_read_oid), snmp_sim has its own locks. */
    bool ok = true;
    for (size_t i = 0; i < req->nvb && ok; i++) {
        const snmp_agent_trap_vb_t *s = &req->vbs[i];
        vb_t *d = &t->vb[i];
        const char *ds = s->dataset[0] ? s->dataset : req->dataset;
        if (!sa_ref_parse(s->ref, &d->oid)) {
            ERR("varbinds[%d]: unknown object or bad OID '%s'", (int)i, s->ref);
            ok = false;
        } else if (s->type[0]) {
            if (!type_from_name(s->type)) {
                ERR("varbinds[%d]: unknown type '%s' (i u c C t s x o a n)", (int)i, s->type);
                ok = false;
            } else if (!literal(s->type, s->value, &d->val)) {
                ERR("varbinds[%d]: bad value '%s' for its type", (int)i, s->value);
                ok = false;
            }
        } else if (!read_live(ds, &d->oid, &d->val)) {
            ERR("varbinds[%d]: no such instance '%s'%s (give type and value for a literal)", (int)i, s->ref,
                ds[0] ? " in the dataset" : "");
            ok = false;
        }
    }
    return ok;
}

/* Everything that can be checked without reading live values (no locks, no I/O): REST and MCP
 * call it before they queue a trap job. */
esp_err_t sa_trap_check(const snmp_agent_trap_t *req, char *err, size_t n)
{
    if (err && n) {
        err[0] = 0;
    }
    if (!req || !req->receivers || req->nreceivers < 1) {
        ERR("at least one receiver is required");
        return ESP_ERR_INVALID_ARG;
    }
    if (req->nreceivers > SNMP_AGENT_TRAP_MAX_RECEIVERS) {
        ERR("at most %d receivers per call", SNMP_AGENT_TRAP_MAX_RECEIVERS);
        return ESP_ERR_INVALID_ARG;
    }
    if (req->nvb > SNMP_AGENT_TRAP_MAX_VBS || (req->nvb && !req->vbs)) {
        ERR("at most %d varbinds", SNMP_AGENT_TRAP_MAX_VBS);
        return ESP_ERR_INVALID_ARG;
    }
    int timeout_ms = req->timeout_ms ? req->timeout_ms : 1000;
    int retries = req->retries < 0 ? 3 : req->retries;
    if (timeout_ms < 100 || timeout_ms > 10000 || retries > 5) {
        ERR("timeout_ms must be 100..10000 and retries 0..5");
        return ESP_ERR_INVALID_ARG;
    }
    for (size_t i = 0; i < req->nreceivers; i++) {
        if (!req->receivers[i].host[0]) {
            ERR("receivers[%d]: host is required", (int)i);
            return ESP_ERR_INVALID_ARG;
        }
    }
    sa_oid_t o;
    if (!sa_trap_oid_parse(req->trap_oid, &o)) {
        ERR("trap_oid: an OID or coldStart|warmStart|linkDown|linkUp|authenticationFailure (got '%s')", req->trap_oid);
        return ESP_ERR_INVALID_ARG;
    }
    if (req->dataset[0] && !sa_validate_name(req->dataset, SNMP_AGENT_NAME_MAX)) {
        ERR("dataset: invalid name '%s'", req->dataset);
        return ESP_ERR_INVALID_ARG;
    }
    for (size_t i = 0; i < req->nvb; i++) {
        const snmp_agent_trap_vb_t *s = &req->vbs[i];
        sa_val_t *v = sa_malloc_big(sizeof(*v));
        bool ok = v != NULL;
        if (!ok) {
            ERR("out of memory");
        } else if (!sa_ref_parse(s->ref, &o)) {
            ERR("varbinds[%d]: unknown object or bad OID '%s'", (int)i, s->ref);
            ok = false;
        } else if (s->type[0] && !type_from_name(s->type)) {
            ERR("varbinds[%d]: unknown type '%s' (i u c C t s x o a n)", (int)i, s->type);
            ok = false;
        } else if (s->type[0] && !literal(s->type, s->value, v)) {
            ERR("varbinds[%d]: bad value '%s' for its type", (int)i, s->value);
            ok = false;
        } else if (s->dataset[0] && !sa_validate_name(s->dataset, SNMP_AGENT_NAME_MAX)) {
            ERR("varbinds[%d]: invalid dataset name '%s'", (int)i, s->dataset);
            ok = false;
        }
        sa_free(v);
        if (!ok) {
            return ESP_ERR_INVALID_ARG;
        }
    }
    return ESP_OK;
}

int sa_trap_socket_open(void)
{
    int sock = (int)socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0) {
        return -1;
    }
    struct sockaddr_in any;
    memset(&any, 0, sizeof(any));
    any.sin_family = AF_INET;
    any.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(sock, (struct sockaddr *)&any, sizeof(any)) != 0) {
        close(sock);
        return -1;
    }
    return sock;
}

/* At most 64 datagrams, 16 bytes each read (the rest is discarded by recv). */
void sa_trap_socket_drain(int sock)
{
    uint8_t b[16];
    for (int i = 0; sock >= 0 && i < 64; i++) {
        if (recv(sock, b, sizeof(b), MSG_DONTWAIT) < 0) {
            break;   /* EAGAIN: empty */
        }
    }
}

esp_err_t sa_trap_run(const snmp_agent_trap_t *req, snmp_agent_trap_result_t *results, uint32_t *uptime_out,
                      char *err, size_t n, void (*progress)(void *ctx, size_t done), void *ctx, int sock,
                      uint8_t *work)
{
    if (!results) {
        ERR("no result array");
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t e = sa_trap_check(req, err, n);
    if (e != ESP_OK) {
        return e;
    }
    int timeout_ms = req->timeout_ms ? req->timeout_ms : 1000;
    int retries = req->retries < 0 ? 3 : req->retries;
    trap_t t;
    memset(&t, 0, sizeof(t));
    if (!build_trap(req, &t, err, n)) {
        sa_free(t.vb);
        return ESP_ERR_INVALID_ARG;
    }
    if (uptime_out) {
        *uptime_out = t.uptime;
    }
    _Static_assert(SA_TRAP_WORK_SIZE == MSG_MAX * 3, "work buffer: message, PDU and receive buffer");
    const bool own_sock = sock < 0, own_buf = work == NULL;
    uint8_t *buf = own_buf ? sa_malloc_big(SA_TRAP_WORK_SIZE) : work;
    if (own_sock) {
        sock = sa_trap_socket_open();
    }
    if (!buf || sock < 0) {
        ERR("no memory or socket");
        if (own_sock && sock >= 0) {
            close(sock);
        }
        if (own_buf) {
            sa_free(buf);
        }
        sa_free(t.vb);
        return ESP_ERR_NO_MEM;
    }

    /* No lock across the receivers (audit H3): each call has its own socket and buffers (the
     * worker's are its own, direct callers get fresh ones); the
     * engine cache and the pacing bucket are locked only while read or updated. The whole call
     * stops at sa_trap_call_max_ms; receivers left then report "call time limit". */
    const int64_t limit = sa_now_us() + (int64_t)sa_trap_call_max_ms * 1000;
    for (size_t i = 0; i < req->nreceivers; i++) {
        snmp_agent_trap_result_t *r = &results[i];
        memset(r, 0, sizeof(*r));
        send_one(sock, &req->receivers[i], &t, timeout_ms, retries, limit, buf, buf + MSG_MAX, buf + 2 * MSG_MAX, r);
        bool good = !strcmp(r->status, "sent") || !strcmp(r->status, "acked");
        sa_lock();
        if (good) {
            g_sa.ctr.traps_sent++;
            if (!strcmp(r->status, "acked")) {
                g_sa.ctr.informs_acked++;
            }
        } else {
            g_sa.ctr.traps_failed++;
        }
        sa_unlock();
        if (progress) {
            progress(ctx, i + 1);
        }
    }
    /* LIFO: the buffers allocated last go first */
    if (own_sock) {
        close(sock);
    }
    if (own_buf) {
        sa_free(buf);
    }
    sa_free(t.vb);
    return ESP_OK;
}

esp_err_t snmp_agent_send_trap(const snmp_agent_trap_t *req, snmp_agent_trap_result_t *results, uint32_t *uptime_out,
                               char *err, size_t n)
{
    return sa_trap_run(req, results, uptime_out, err, n, NULL, NULL, -1, NULL);
}

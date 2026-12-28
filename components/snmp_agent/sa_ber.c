/* Minimal BER encoder/decoder and OID helpers (ported from esp32SnmpEmulator ber.c).
 * Used by the trap path (sa_trap.c: encoding notifications, decoding inform responses and
 * discovery reports) and by OID parsing (enterprise OID, trap varbind refs). Requests to the
 * agent itself are decoded by lwIP (and pre-parsed by sa_peek.c, which has its own stricter
 * reader).
 * Portable C, no allocation, no locks: buffers belong to the caller. */
#include <errno.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include "sa_ber.h"

/* ---------- OID helpers ---------- */

bool sa_oid_parse(const char *str, sa_oid_t *out)
{
    /* X.690: first arc 0..2, second arc 0..39 under 0 and 1 (else the first BER sub-identifier
     * 40 * a + b is ambiguous or overflows) */
    return sa_oid_parse_suffix(str, out) && out->len >= 2 && out->v[0] <= 2 && (out->v[0] == 2 || out->v[1] <= 39) &&
           out->v[1] <= 0xFFFFFFFFu - 80;
}

bool sa_oid_parse_suffix(const char *str, sa_oid_t *out)
{
    out->len = 0;
    if (!str) return false;
    const char *p = str;
    if (*p == '.') p++;
    while (*p) {
        if (*p < '0' || *p > '9') return false;
        char *end;
        errno = 0;
        unsigned long long v = strtoull(p, &end, 10);   /* 64-bit: a 32-bit unsigned long saturates */
        if (end == p || errno == ERANGE || v > 0xFFFFFFFFULL) return false;
        if (!sa_oid_append(out, (uint32_t)v)) return false;
        p = end;
        if (*p == '.') {
            p++;
            if (!*p) return false;
        } else if (*p) {
            return false;
        }
    }
    return out->len >= 1;
}

int sa_oid_format(const sa_oid_t *oid, char *buf, size_t cap)
{
    size_t n = 0;
    if (cap) buf[0] = 0;
    for (int i = 0; i < oid->len; i++) {
        int k = snprintf(buf + n, cap > n ? cap - n : 0, i ? ".%lu" : "%lu", (unsigned long)oid->v[i]);
        if (k < 0) return -1;
        n += (size_t)k;
    }
    return (int)n;
}

int sa_oid_cmp(const sa_oid_t *a, const sa_oid_t *b)
{
    int n = a->len < b->len ? a->len : b->len;
    for (int i = 0; i < n; i++) {
        if (a->v[i] != b->v[i]) return a->v[i] < b->v[i] ? -1 : 1;
    }
    return a->len == b->len ? 0 : (a->len < b->len ? -1 : 1);
}

bool sa_oid_is_prefix(const sa_oid_t *prefix, const sa_oid_t *oid)
{
    if (prefix->len > oid->len) return false;
    return memcmp(prefix->v, oid->v, prefix->len * sizeof(uint32_t)) == 0;
}

bool sa_oid_append(sa_oid_t *oid, uint32_t sub)
{
    if (oid->len >= SA_OID_MAX) return false;
    oid->v[oid->len++] = sub;
    return true;
}

/* ---------- writer ----------
 * The writer never writes past cap: it keeps counting pos and sets overflow, so the caller
 * checks overflow once at the end (and pos tells the size that would have been needed). */

void sa_ber_w_init(sa_ber_w_t *w, uint8_t *buf, size_t cap)
{
    w->buf = buf;
    w->cap = cap;
    w->pos = 0;
    w->overflow = false;
}

static void put_byte(sa_ber_w_t *w, uint8_t b)
{
    if (w->pos < w->cap) w->buf[w->pos] = b;
    else w->overflow = true;
    w->pos++;
}

void sa_ber_put_raw(sa_ber_w_t *w, const void *data, size_t len)
{
    if (w->pos + len <= w->cap) {
        if (len) memcpy(w->buf + w->pos, data, len);
    } else {
        w->overflow = true;
    }
    w->pos += len;
}

void sa_ber_put_tl(sa_ber_w_t *w, uint8_t tag, size_t len)
{
    put_byte(w, tag);
    if (len < 0x80) {
        put_byte(w, (uint8_t)len);
    } else if (len <= 0xFF) {
        put_byte(w, 0x81);
        put_byte(w, (uint8_t)len);
    } else {
        put_byte(w, 0x82);
        put_byte(w, (uint8_t)(len >> 8));
        put_byte(w, (uint8_t)len);
    }
}

/* Always a 3-byte long-form length (0x82 hh ll), back-patched by sa_ber_seq_end: allowed by
 * BER (not DER) and keeps nested sequences single-pass. */
size_t sa_ber_seq_begin(sa_ber_w_t *w, uint8_t tag)
{
    put_byte(w, tag);
    size_t mark = w->pos;
    put_byte(w, 0x82);
    put_byte(w, 0);
    put_byte(w, 0);
    return mark;
}

void sa_ber_seq_end(sa_ber_w_t *w, size_t mark)
{
    size_t len = w->pos - (mark + 3);
    if (w->overflow || mark + 3 > w->cap) return;
    if (len > 0xFFFF) {
        w->overflow = true;
        return;
    }
    w->buf[mark + 1] = (uint8_t)(len >> 8);
    w->buf[mark + 2] = (uint8_t)len;
}

void sa_ber_put_int(sa_ber_w_t *w, uint8_t tag, int64_t v)
{
    uint8_t tmp[9];
    int n = 0;
    /* minimal two's complement */
    for (int i = 7; i >= 0; i--) tmp[n++] = (uint8_t)(v >> (i * 8));
    int start = 0;
    while (start < 7 && ((tmp[start] == 0x00 && !(tmp[start + 1] & 0x80)) ||
                         (tmp[start] == 0xFF && (tmp[start + 1] & 0x80)))) {
        start++;
    }
    sa_ber_put_tl(w, tag, (size_t)(8 - start));
    sa_ber_put_raw(w, tmp + start, (size_t)(8 - start));
}

/* Unsigned types (Counter32/64, Gauge32, TimeTicks): a leading 0x00 byte is kept when the top
 * bit is set, so up to 9 content bytes for Counter64. */
void sa_ber_put_uint(sa_ber_w_t *w, uint8_t tag, uint64_t v)
{
    uint8_t tmp[9];
    tmp[0] = 0;
    for (int i = 0; i < 8; i++) tmp[i + 1] = (uint8_t)(v >> ((7 - i) * 8));
    int start = 0;
    while (start < 8 && tmp[start] == 0 && !(tmp[start + 1] & 0x80)) start++;
    sa_ber_put_tl(w, tag, (size_t)(9 - start));
    sa_ber_put_raw(w, tmp + start, (size_t)(9 - start));
}

void sa_ber_put_str(sa_ber_w_t *w, uint8_t tag, const void *data, size_t len)
{
    sa_ber_put_tl(w, tag, len);
    sa_ber_put_raw(w, data, len);
}

void sa_ber_put_null(sa_ber_w_t *w, uint8_t tag)
{
    put_byte(w, tag);
    put_byte(w, 0);
}

/* Bytes of one OID sub-identifier in base-128 (7 bits per byte, high bit = more follows). */
static int sub_len(uint32_t v)
{
    int n = 1;
    while (v >= 0x80) {
        v >>= 7;
        n++;
    }
    return n;
}

static void put_sub(sa_ber_w_t *w, uint32_t v)
{
    int n = sub_len(v);
    for (int i = n - 1; i >= 0; i--) put_byte(w, (uint8_t)(((v >> (7 * i)) & 0x7F) | (i ? 0x80 : 0)));
}

void sa_ber_put_oid(sa_ber_w_t *w, const sa_oid_t *oid)
{
    if (oid->len < 2) {
        /* encode 0.0 for empty/short oids */
        sa_ber_put_tl(w, ASN_OID, 1);
        put_byte(w, oid->len ? (uint8_t)(oid->v[0] * 40) : 0);
        return;
    }
    uint32_t first = oid->v[0] * 40 + oid->v[1];
    size_t len = (size_t)sub_len(first);
    for (int i = 2; i < oid->len; i++) len += (size_t)sub_len(oid->v[i]);
    sa_ber_put_tl(w, ASN_OID, len);
    put_sub(w, first);
    for (int i = 2; i < oid->len; i++) put_sub(w, oid->v[i]);
}

bool sa_ber_put_val(sa_ber_w_t *w, const sa_bval_t *v)
{
    switch (v->type) {
    case ASN_INTEGER:
        sa_ber_put_int(w, ASN_INTEGER, v->i);
        break;
    case ASN_COUNTER32:
    case ASN_GAUGE32:
    case ASN_TIMETICKS:
        sa_ber_put_uint(w, v->type, v->u & 0xFFFFFFFFULL);
        break;
    case ASN_COUNTER64:
        sa_ber_put_uint(w, v->type, v->u);
        break;
    case ASN_OCTET_STR:
    case ASN_OPAQUE:
    case ASN_IPADDR:
        sa_ber_put_str(w, v->type, v->s, v->slen);
        break;
    case ASN_OID:
        sa_ber_put_oid(w, &v->oid);
        break;
    case ASN_NULL:
    case ASN_NOSUCHOBJECT:
    case ASN_NOSUCHINSTANCE:
    case ASN_ENDOFMIBVIEW:
        sa_ber_put_null(w, v->type);
        break;
    default:
        return false;
    }
    return !w->overflow;
}

/* ---------- reader ----------
 * Every read checks the remaining span first, so a declared length never reads past end. */

void sa_ber_r_init(sa_ber_r_t *r, const uint8_t *p, size_t len)
{
    r->p = p;
    r->end = p + len;
}

/* Single-byte tag and a short or long length (at most 3 length bytes); false when the content
 * would run past the end. */
bool sa_ber_read_tl(sa_ber_r_t *r, uint8_t *tag, size_t *len)
{
    if (r->end - r->p < 2) return false;
    *tag = *r->p++;
    uint8_t b = *r->p++;
    if (b < 0x80) {
        *len = b;
    } else {
        int n = b & 0x7F;
        if (n == 0 || n > 3 || r->end - r->p < n) return false;
        size_t l = 0;
        while (n--) l = (l << 8) | *r->p++;
        *len = l;
    }
    return (size_t)(r->end - r->p) >= *len;
}

bool sa_ber_enter(sa_ber_r_t *r, uint8_t expect_tag, sa_ber_r_t *inner)
{
    uint8_t tag;
    size_t len;
    if (!sa_ber_read_tl(r, &tag, &len) || tag != expect_tag) return false;
    inner->p = r->p;
    inner->end = r->p + len;
    r->p += len;
    return true;
}

static bool read_int_body(const uint8_t *p, size_t len, int64_t *v, bool is_unsigned)
{
    if (len == 0 || len > 9) return false;
    int64_t x = (!is_unsigned && (p[0] & 0x80)) ? -1 : 0;
    for (size_t i = 0; i < len; i++) x = (int64_t)(((uint64_t)x << 8) | p[i]);
    *v = x;
    return true;
}

bool sa_ber_get_int(sa_ber_r_t *r, int64_t *v)
{
    uint8_t tag;
    size_t len;
    if (!sa_ber_read_tl(r, &tag, &len) || tag != ASN_INTEGER) return false;
    if (!read_int_body(r->p, len, v, false)) return false;
    r->p += len;
    return true;
}

bool sa_ber_get_str(sa_ber_r_t *r, uint8_t expect_tag, const uint8_t **s, size_t *len)
{
    uint8_t tag;
    if (!sa_ber_read_tl(r, &tag, len) || tag != expect_tag) return false;
    *s = r->p;
    r->p += *len;
    return true;
}

/* X.690 8.19: the first sub-identifier holds 40 * arc1 + arc2 (arc1 = 2 takes everything from
 * 80 up). Rejects sub-identifiers above 32 bits and a truncated last one. */
bool sa_ber_decode_oid(const uint8_t *p, size_t len, sa_oid_t *oid)
{
    oid->len = 0;
    if (len == 0) return false;
    uint32_t v = 0;
    bool first = true;
    for (size_t i = 0; i < len; i++) {
        if (v > (0xFFFFFFFFu >> 7)) return false;
        v = (v << 7) | (p[i] & 0x7F);
        if (!(p[i] & 0x80)) {
            if (first) {
                uint32_t a = v < 40 ? 0 : (v < 80 ? 1 : 2);
                if (!sa_oid_append(oid, a) || !sa_oid_append(oid, v - a * 40)) return false;
                first = false;
            } else if (!sa_oid_append(oid, v)) {
                return false;
            }
            v = 0;
        } else if (i == len - 1) {
            return false;
        }
    }
    return true;
}

bool sa_ber_get_oid(sa_ber_r_t *r, sa_oid_t *oid)
{
    uint8_t tag;
    size_t len;
    if (!sa_ber_read_tl(r, &tag, &len) || tag != ASN_OID) return false;
    if (!sa_ber_decode_oid(r->p, len, oid)) return false;
    r->p += len;
    return true;
}

bool sa_ber_get_val(sa_ber_r_t *r, sa_bval_t *v)
{
    uint8_t tag;
    size_t len;
    memset(v, 0, sizeof(*v) - sizeof(v->oid));
    v->oid.len = 0;
    if (!sa_ber_read_tl(r, &tag, &len)) return false;
    v->type = tag;
    const uint8_t *p = r->p;
    r->p += len;
    switch (tag) {
    case ASN_INTEGER:
        return read_int_body(p, len, &v->i, false);
    case ASN_COUNTER32:
    case ASN_GAUGE32:
    case ASN_TIMETICKS:
    case ASN_COUNTER64: {
        int64_t x;
        if (!read_int_body(p, len, &x, true)) return false;
        v->u = (uint64_t)x;
        return true;
    }
    case ASN_OCTET_STR:
    case ASN_OPAQUE:
        v->s = p;
        v->slen = (uint16_t)len;
        return true;
    case ASN_IPADDR:
        v->s = p;
        v->slen = (uint16_t)len;
        return len == 4;
    case ASN_OID:
        return sa_ber_decode_oid(p, len, &v->oid);
    case ASN_NULL:
    case ASN_NOSUCHOBJECT:
    case ASN_NOSUCHINSTANCE:
    case ASN_ENDOFMIBVIEW:
        return len == 0;
    default:
        return false;
    }
}

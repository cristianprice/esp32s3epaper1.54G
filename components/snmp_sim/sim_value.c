/* OID keys, record parsers (.snmprec and snmpwalk -On) and formatters.
 *
 * Pure functions with no global state and no locking: safe to call from any task. They run on
 * the SNMP receive task's stack too (lookups parse records on demand), so large buffers are
 * avoided here; the caller supplies the snmp_sim_value_t and message buffers.
 *
 * Formats:
 * - snmprec (snmpsim): "OID|tag|value", tag = decimal ASN.1 tag, optional 'x' suffix for a hex
 *   value and optional ":module" (snmpsim variation module, served here as a static value).
 * - walk: net-snmp `snmpwalk -On` output, "OID = TYPE: value", possibly multi-line (the record
 *   reader joins the lines). */
#include <inttypes.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include "sim_internal.h"

/* ---------------- small helpers ---------------- */

static bool is_digit(char c) { return c >= '0' && c <= '9'; }
static bool is_alpha(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }
static bool is_ws(char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; }

/* Value of a hex digit, -1 if c is not one. */
static int hexval(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* Formats a parse message into msg (no-op when msg is NULL, as for lookups). */
static void setmsg(char *msg, size_t msgn, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
static void setmsg(char *msg, size_t msgn, const char *fmt, ...)
{
    if (!msg || !msgn) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, msgn, fmt, ap);
    va_end(ap);
}

static bool has_prefix(const char *s, size_t n, const char *p)
{
    size_t l = strlen(p);
    return n >= l && memcmp(s, p, l) == 0;
}

/* ASCII case-insensitive has_prefix(). */
static bool has_prefix_ci(const char *s, size_t n, const char *p)
{
    size_t l = strlen(p);
    if (n < l) return false;
    for (size_t i = 0; i < l; i++) {
        char a = s[i], b = p[i];
        if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a');
        if (a != b) return false;
    }
    return true;
}

/* Unsigned decimal at s[*i]; advances *i. false on no digit or a value above max. */
static bool parse_u64(const char *s, size_t n, size_t *i, uint64_t max, uint64_t *out)
{
    size_t j = *i;
    if (j >= n || !is_digit(s[j])) return false;
    uint64_t v = 0;
    while (j < n && is_digit(s[j])) {
        unsigned d = (unsigned)(s[j] - '0');
        if (v > (max - d) / 10) return false;
        v = v * 10 + d;
        j++;
    }
    *i = j;
    *out = v;
    return true;
}

/* Signed 32-bit decimal with optional sign at s[*i]; advances *i. */
static bool parse_i32(const char *s, size_t n, size_t *i, int32_t *out)
{
    size_t j = *i;
    bool neg = false;
    if (j < n && (s[j] == '-' || s[j] == '+')) { neg = s[j] == '-'; j++; }
    uint64_t v;
    if (!parse_u64(s, n, &j, neg ? 2147483648ULL : 2147483647ULL, &v)) return false;
    *out = neg ? (int32_t)(-(int64_t)v) : (int32_t)v;
    *i = j;
    return true;
}

/* Index of the first non-whitespace char at or after i. */
static size_t skip_ws(const char *s, size_t n, size_t i)
{
    while (i < n && is_ws(s[i])) i++;
    return i;
}

static bool only_ws(const char *s, size_t n, size_t i) { return skip_ws(s, n, i) == n; }

/* Hex bytes, optionally separated by whitespace or ':' ("0a0b", "0A 0B", "0a:0b"). Bytes past
 * `cap` are validated but dropped; *trunc tells (NULL = treat as an error). */
static bool parse_hex_t(const char *s, size_t n, uint8_t *out, size_t cap, uint16_t *len, bool *trunc)
{
    size_t k = 0;
    for (size_t i = 0; i < n;) {
        if (is_ws(s[i]) || s[i] == ':') { i++; continue; }
        int h = hexval(s[i]);
        int l = i + 1 < n ? hexval(s[i + 1]) : -1;
        if (h < 0 || l < 0) return false;
        if (k >= cap) {
            if (!trunc) return false;
            *trunc = true;
        } else {
            out[k++] = (uint8_t)(h << 4 | l);
        }
        i += 2;
    }
    *len = (uint16_t)k;
    return true;
}

static bool parse_hex(const char *s, size_t n, uint8_t *out, size_t cap, uint16_t *len)
{
    return parse_hex_t(s, n, out, cap, len, NULL);
}

/* Dotted quad "a.b.c.d" into 4 bytes (network order); trailing whitespace allowed. */
static bool parse_ipv4(const char *s, size_t n, uint8_t *out)
{
    size_t i = 0;
    for (int k = 0; k < 4; k++) {
        uint64_t v;
        if (!parse_u64(s, n, &i, 255, &v)) return false;
        out[k] = (uint8_t)v;
        if (k < 3) {
            if (i >= n || s[i] != '.') return false;
            i++;
        }
    }
    return only_ws(s, n, i);
}

bool sim_is_printable(const uint8_t *p, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        uint8_t c = p[i];
        bool pr = c >= 0x20 && c <= 0x7e;
        bool sp = c == ' ' || (c >= '\t' && c <= '\r');
        if (!pr && !sp) return false;
    }
    return true;
}

/* ---------------- OID keys ---------------- */

/* Encodes an OID as a sortable key (scheme in sim_internal.h); key needs SIM_KEY_MAX bytes.
 * Returns the key length. */
size_t sim_key_encode(const uint32_t *oid, size_t n, uint8_t *key)
{
    size_t k = 0;
    for (size_t i = 0; i < n; i++) {
        uint32_t v = oid[i];
        if (v < 0x80u) {
            key[k++] = (uint8_t)v;
        } else if (v < 0x4000u) {
            key[k++] = (uint8_t)(0x80u | (v >> 8));
            key[k++] = (uint8_t)v;
        } else if (v < 0x200000u) {
            key[k++] = (uint8_t)(0xC0u | (v >> 16));
            key[k++] = (uint8_t)(v >> 8);
            key[k++] = (uint8_t)v;
        } else if (v < 0x10000000u) {
            key[k++] = (uint8_t)(0xE0u | (v >> 24));
            key[k++] = (uint8_t)(v >> 16);
            key[k++] = (uint8_t)(v >> 8);
            key[k++] = (uint8_t)v;
        } else {
            key[k++] = 0xF0u;
            key[k++] = (uint8_t)(v >> 24);
            key[k++] = (uint8_t)(v >> 16);
            key[k++] = (uint8_t)(v >> 8);
            key[k++] = (uint8_t)v;
        }
    }
    return k;
}

/* Inverse of sim_key_encode(). Returns the number of sub-identifiers, 0 on a truncated key or
 * more than `max` sub-identifiers. */
size_t sim_key_decode(const uint8_t *key, size_t klen, uint32_t *oid, size_t max)
{
    size_t n = 0;
    for (size_t i = 0; i < klen;) {
        uint8_t b = key[i];
        size_t extra;
        uint32_t v;
        if (b < 0x80u) { extra = 0; v = b; }
        else if (b < 0xC0u) { extra = 1; v = b & 0x3Fu; }
        else if (b < 0xE0u) { extra = 2; v = b & 0x1Fu; }
        else if (b < 0xF0u) { extra = 3; v = b & 0x0Fu; }
        else { extra = 4; v = 0; }
        if (i + 1 + extra > klen || n >= max) return 0;
        for (size_t j = 1; j <= extra; j++) v = (v << 8) | key[i + j];
        oid[n++] = v;
        i += 1 + extra;
    }
    return n;
}

/* memcmp order, a shorter key first when it is a prefix: lexicographic OID order. */
int sim_key_cmp(const uint8_t *a, size_t al, const uint8_t *b, size_t bl)
{
    size_t m = al < bl ? al : bl;
    int c = m ? memcmp(a, b, m) : 0;
    if (c) return c;
    return al < bl ? -1 : (al > bl ? 1 : 0);
}

/* ---------------- OID text ---------------- */

/* Stops at the first char that does not continue the OID (a '.' must be followed by a digit),
 * so it also parses the OID at the start of a record. */
bool sim_oid_parse_n(const char *s, size_t n, uint32_t *oid, size_t *len, size_t *used)
{
    size_t i = 0, k = 0;
    if (i < n && s[i] == '.') i++;
    for (;;) {
        uint64_t v;
        if (!parse_u64(s, n, &i, UINT32_MAX, &v)) return false;
        if (k >= SNMP_SIM_OID_MAX) return false;
        oid[k++] = (uint32_t)v;
        if (i + 1 < n && s[i] == '.' && is_digit(s[i + 1])) { i++; continue; }
        break;
    }
    *len = k;
    if (used) *used = i;
    return true;
}

bool snmp_sim_oid_parse(const char *text, uint32_t *oid, size_t *oid_len)
{
    if (!text) return false;
    size_t n = strlen(text), used;
    if (!sim_oid_parse_n(text, n, oid, oid_len, &used)) return false;
    return only_ws(text, n, used);
}

/* Dotted decimal without a leading dot. On overflow the output stops at the last whole
 * sub-identifier that fits; returns the length written. */
size_t snmp_sim_oid_format(const uint32_t *oid, size_t oid_len, char *buf, size_t n)
{
    size_t k = 0;
    if (!n) return 0;
    buf[0] = 0;
    for (size_t i = 0; i < oid_len; i++) {
        int w = snprintf(buf + k, n - k, i ? ".%" PRIu32 : "%" PRIu32, oid[i]);
        if (w < 0 || (size_t)w >= n - k) { buf[k] = 0; return k; }
        k += (size_t)w;
    }
    return k;
}

/* ---------------- typed value text ---------------- */

/* The ASN.1 tags snmp_sim supports (snmp_sim_type_t). */
static bool valid_type(unsigned t)
{
    switch (t) {
    case SNMP_SIM_T_INTEGER: case SNMP_SIM_T_OCTETS: case SNMP_SIM_T_NULL: case SNMP_SIM_T_OID:
    case SNMP_SIM_T_IPADDR: case SNMP_SIM_T_COUNTER32: case SNMP_SIM_T_GAUGE32:
    case SNMP_SIM_T_TIMETICKS: case SNMP_SIM_T_OPAQUE: case SNMP_SIM_T_COUNTER64:
        return true;
    default:
        return false;
    }
}

/* Value text of the given type (snmprec rules; `hex` = the 'x' suffix). */
static bool parse_typed(uint8_t type, bool hex, const char *s, size_t n, snmp_sim_value_t *val,
                        char *msg, size_t msgn)
{
    memset(val, 0, offsetof(snmp_sim_value_t, v) + 8);
    val->type = type;
    size_t i = 0;
    uint64_t u;
    if (hex) {
        uint16_t l;
        if (!parse_hex(s, n, val->v.bytes, SNMP_SIM_VALUE_MAX, &l)) {
            setmsg(msg, msgn, "bad hex value (or longer than %d bytes)", SNMP_SIM_VALUE_MAX);
            return false;
        }
        if (type == SNMP_SIM_T_OCTETS || type == SNMP_SIM_T_OPAQUE) { val->len = l; return true; }
        if (type == SNMP_SIM_T_IPADDR && l == 4) { val->len = 4; return true; }
        setmsg(msg, msgn, "hex form not supported for type %u", type);
        return false;
    }
    switch (type) {
    case SNMP_SIM_T_INTEGER:
        i = skip_ws(s, n, 0);
        if (!parse_i32(s, n, &i, &val->v.i32) || !only_ws(s, n, i)) break;
        val->len = 4;
        return true;
    case SNMP_SIM_T_OCTETS:
    case SNMP_SIM_T_OPAQUE:
        if (n > SNMP_SIM_VALUE_MAX) {
            setmsg(msg, msgn, "value longer than %d bytes", SNMP_SIM_VALUE_MAX);
            return false;
        }
        if (n) memcpy(val->v.bytes, s, n);
        val->len = (uint16_t)n;
        return true;
    case SNMP_SIM_T_NULL:
        val->len = 0;
        return true;
    case SNMP_SIM_T_OID: {
        size_t ol, used;
        i = skip_ws(s, n, 0);
        if (!sim_oid_parse_n(s + i, n - i, val->v.oid, &ol, &used) || !only_ws(s, n, i + used)) break;
        val->len = (uint16_t)(ol * 4);
        return true;
    }
    case SNMP_SIM_T_IPADDR:
        if (parse_ipv4(s, n, val->v.bytes)) { val->len = 4; return true; }
        if (n == 4) { memcpy(val->v.bytes, s, 4); val->len = 4; return true; } /* snmpsim raw */
        break;
    case SNMP_SIM_T_COUNTER32:
    case SNMP_SIM_T_GAUGE32:
    case SNMP_SIM_T_TIMETICKS:
        i = skip_ws(s, n, 0);
        if (!parse_u64(s, n, &i, UINT32_MAX, &u) || !only_ws(s, n, i)) break;
        val->v.u32 = (uint32_t)u;
        val->len = 4;
        return true;
    case SNMP_SIM_T_COUNTER64:
        i = skip_ws(s, n, 0);
        if (!parse_u64(s, n, &i, UINT64_MAX, &u) || !only_ws(s, n, i)) break;
        val->v.u64 = u;
        val->len = 8;
        return true;
    default:
        setmsg(msg, msgn, "unsupported type %u", type);
        return false;
    }
    setmsg(msg, msgn, "bad %s value '%.*s'", snmp_sim_type_name(type), (int)(n > 40 ? 40 : n), s);
    return false;
}

/* Finds "key=" in a comma separated module argument list. */
static bool module_arg(const char *s, size_t n, const char *key, const char **v, size_t *vl)
{
    size_t kl = strlen(key);
    for (size_t i = 0; i < n;) {
        size_t e = i;
        while (e < n && s[e] != ',') e++;
        if (e - i > kl && memcmp(s + i, key, kl) == 0 && s[i + kl] == '=') {
            *v = s + i + kl + 1;
            *vl = e - i - kl - 1;
            return true;
        }
        i = e + 1;
    }
    return false;
}

/* One snmprec line "OID|tag[x][:module]|value". A symbolic OID is reported as
 * SIM_REC_SYMBOLIC so the caller can give a specific hint. */
static sim_rec_status_t parse_snmprec(const char *rec, size_t n, uint32_t *oid, size_t *oid_len,
                                      snmp_sim_value_t *val, char *msg, size_t msgn, bool *warn)
{
    while (n && (rec[n - 1] == '\r' || rec[n - 1] == '\n')) n--;
    if (only_ws(rec, n, 0) || rec[0] == '#') return SIM_REC_SKIP;
    const char *p1 = memchr(rec, '|', n);
    if (!p1) {
        setmsg(msg, msgn, "missing '|' (expected OID|type|value)");
        return SIM_REC_ERR;
    }
    size_t ol = (size_t)(p1 - rec), used;
    if (!sim_oid_parse_n(rec, ol, oid, oid_len, &used) || used != ol) {
        setmsg(msg, msgn, "bad OID '%.*s'", (int)(ol > 40 ? 40 : ol), rec);
        return is_alpha(rec[0]) ? SIM_REC_SYMBOLIC : SIM_REC_ERR;
    }
    const char *t = p1 + 1, *end = rec + n;
    const char *p2 = memchr(t, '|', (size_t)(end - t));
    if (!p2) {
        setmsg(msg, msgn, "missing second '|' (expected OID|type|value)");
        return SIM_REC_ERR;
    }
    size_t tl = (size_t)(p2 - t), i = 0;
    uint64_t type;
    if (!parse_u64(t, tl, &i, 255, &type)) {
        setmsg(msg, msgn, "unsupported type tag '%.*s'", (int)(tl > 30 ? 30 : tl), t);
        return SIM_REC_ERR;
    }
    bool hex = false;
    const char *module = NULL;
    size_t modl = 0;
    if (i < tl && t[i] == 'x') { hex = true; i++; }
    if (i < tl && t[i] == ':') { module = t + i + 1; modl = tl - i - 1; i = tl; }
    if (i != tl || !valid_type((unsigned)type)) {
        setmsg(msg, msgn, "unsupported type tag '%.*s'", (int)(tl > 30 ? 30 : tl), t);
        return SIM_REC_ERR;
    }
    const char *v = p2 + 1;
    size_t vl = (size_t)(end - v);
    if (!module) {
        return parse_typed((uint8_t)type, hex, v, vl, val, msg, msgn) ? SIM_REC_OK : SIM_REC_ERR;
    }
    /* Variation module: serve a static value. Use the text itself if it parses, else the
     * module's value= / initial= argument, else zero/empty. */
    char tmp[8];
    const char *a;
    size_t al;
    if ((module_arg(v, vl, "value", &a, &al) && parse_typed((uint8_t)type, hex, a, al, val, tmp, sizeof tmp)) ||
        (module_arg(v, vl, "initial", &a, &al) && parse_typed((uint8_t)type, hex, a, al, val, tmp, sizeof tmp)) ||
        (!memchr(v, '=', vl) && parse_typed((uint8_t)type, hex, v, vl, val, tmp, sizeof tmp))) {
        setmsg(msg, msgn, "variation module '%.*s' not supported, served as a static value",
               (int)(modl > 20 ? 20 : modl), module);
    } else {
        memset(val, 0, sizeof(*val));
        val->type = (uint8_t)type;
        val->len = (type == SNMP_SIM_T_COUNTER64) ? 8 : (type == SNMP_SIM_T_OID) ? 8 :
                   (type == SNMP_SIM_T_OCTETS || type == SNMP_SIM_T_OPAQUE || type == SNMP_SIM_T_NULL) ? 0 : 4;
        if (type == SNMP_SIM_T_OID) { val->v.oid[0] = 0; val->v.oid[1] = 0; }
        setmsg(msg, msgn, "variation module '%.*s' not supported, served as a static zero/empty value",
               (int)(modl > 20 ? 20 : modl), module);
    }
    *warn = true;
    return SIM_REC_OK;
}

/* BITS: hex bytes, then (without MIBs) the numbers of the set bits, or labels "name(n)".
 * The value is stored as OCTET STRING (BITS is an OCTET STRING on the wire, RFC 2578 7.1.4).
 * Kept small: this runs on the SNMP task stack. */
#define BITS_MAX_TOK 96
#define BITS_MAX_BYTES 32
static bool parse_bits(const char *s, size_t n, snmp_sim_value_t *val)
{
    uint16_t tb[BITS_MAX_TOK], tl[BITS_MAX_TOK];
    size_t nt = 0;
    for (size_t i = 0; i < n;) {
        if (is_ws(s[i])) { i++; continue; }
        size_t b = i;
        while (i < n && !is_ws(s[i])) i++;
        if (nt >= BITS_MAX_TOK || b > UINT16_MAX || i - b > UINT16_MAX) return false;
        tb[nt] = (uint16_t)b;
        tl[nt++] = (uint16_t)(i - b);
    }
    size_t nbytes = 0;
    while (nbytes < nt && nbytes < BITS_MAX_BYTES && tl[nbytes] == 2 &&
           hexval(s[tb[nbytes]]) >= 0 && hexval(s[tb[nbytes] + 1]) >= 0)
        nbytes++;
    /* The longest byte prefix whose set bits match the tail (numbers, or labels "name(n)"). */
    for (size_t k = nbytes; k > 0; k--) {
        uint8_t b[BITS_MAX_BYTES];
        for (size_t j = 0; j < k; j++) b[j] = (uint8_t)(hexval(s[tb[j]]) << 4 | hexval(s[tb[j] + 1]));
        size_t t = k;
        bool ok = true;
        for (size_t bit = 0; bit < k * 8 && ok; bit++) {
            if (!(b[bit / 8] & (0x80u >> (bit % 8)))) continue;
            if (t >= nt) { ok = false; break; }
            const char *tk = s + tb[t];
            if (memchr(tk, '(', tl[t])) { t++; continue; }
            size_t p = 0;
            uint64_t v;
            if (!parse_u64(tk, tl[t], &p, 0xFFFFFFFFu, &v) || p != tl[t] || v != bit) ok = false;
            t++;
        }
        if (ok && t == nt) {
            memcpy(val->v.bytes, b, k);
            val->len = (uint16_t)k;
            return true;
        }
    }
    if (nt == 0) { val->len = 0; return true; }
    return false;
}

/* "Opaque: Float: x" / "Opaque: Double: x" back into net-snmp's Opaque-wrapped encoding:
 * extension tag 0x9F 0x78 (float, 4 bytes) or 0x9F 0x79 (double, 8 bytes), big-endian IEEE 754. */
static void encode_float_opaque(snmp_sim_value_t *val, const char *s, size_t n, bool dbl)
{
    char tmp[64];
    size_t l = n < sizeof tmp - 1 ? n : sizeof tmp - 1;
    memcpy(tmp, s, l);
    tmp[l] = 0;
    uint8_t *p = val->v.bytes;
    p[0] = 0x9F;
    if (dbl) {
        double d = strtod(tmp, NULL);
        uint64_t u;
        memcpy(&u, &d, 8);
        p[1] = 0x79; p[2] = 8;
        for (int i = 0; i < 8; i++) p[3 + i] = (uint8_t)(u >> (56 - 8 * i));
        val->len = 11;
    } else {
        float f = strtof(tmp, NULL);
        uint32_t u;
        memcpy(&u, &f, 4);
        p[1] = 0x78; p[2] = 4;
        for (int i = 0; i < 4; i++) p[3 + i] = (uint8_t)(u >> (24 - 8 * i));
        val->len = 7;
    }
}

/* Number with optional trailing text (units, "(n)" forms are handled by the caller). */
static bool num_then_text(const char *s, size_t n, size_t i, bool *trailing)
{
    *trailing = !only_ws(s, n, i);
    return true;
}

/* One snmpwalk -On record "OID = TYPE: value" (continuation lines already joined). Handles the
 * net-snmp output forms: quoted/unquoted STRING, Hex-STRING (wrapped rows), enum "label(n)",
 * numbers followed by units (warning), Timeticks "(n) d:hh:mm:ss.cc", Opaque Float/Double,
 * BITS, "Wrong Type (should be X): " prefixes, and skips "No Such Object/Instance" and
 * "No more variables". Values over SNMP_SIM_VALUE_MAX are truncated with a warning. */
static sim_rec_status_t parse_walk(const char *rec, size_t n, uint32_t *oid, size_t *oid_len,
                                   snmp_sim_value_t *val, char *msg, size_t msgn, bool *warn)
{
    while (n && (rec[n - 1] == '\r' || rec[n - 1] == '\n')) n--;
    if (only_ws(rec, n, 0)) return SIM_REC_SKIP;
    size_t used;
    if (!sim_oid_parse_n(rec, n, oid, oid_len, &used)) {
        if (is_alpha(rec[0])) {
            setmsg(msg, msgn, "symbolic OID '%.*s': record the walk with snmpwalk -On",
                   (int)(n > 40 ? 40 : n), rec);
            return SIM_REC_SYMBOLIC;
        }
        setmsg(msg, msgn, "bad OID at start of line");
        return SIM_REC_ERR;
    }
    size_t i = used;
    while (i < n && (rec[i] == ' ' || rec[i] == '\t')) i++;
    if (i >= n || rec[i] != '=') {
        if (i < n && (is_alpha(rec[i]) || rec[i] == '.')) {
            setmsg(msg, msgn, "symbolic OID: record the walk with snmpwalk -On");
            return SIM_REC_SYMBOLIC;
        }
        setmsg(msg, msgn, "missing ' = ' after the OID");
        return SIM_REC_ERR;
    }
    i++;
    while (i < n && (rec[i] == ' ' || rec[i] == '\t')) i++;
    const char *v = rec + i;
    size_t vl = n - i;

    if (has_prefix(v, vl, "Wrong Type (should be ")) {
        const char *e = NULL;
        for (size_t k = 0; k + 2 < vl; k++)
            if (v[k] == ')' && v[k + 1] == ':' && v[k + 2] == ' ') { e = v + k + 3; break; }
        if (!e) { setmsg(msg, msgn, "bad 'Wrong Type' value"); return SIM_REC_ERR; }
        vl -= (size_t)(e - v);
        v = e;
    }
    if (has_prefix(v, vl, "No Such Object") || has_prefix(v, vl, "No Such Instance") ||
        has_prefix(v, vl, "No more variables")) {
        return SIM_REC_SKIP;
    }
    memset(val, 0, offsetof(snmp_sim_value_t, v) + 8);
    size_t j;
    uint64_t u;
    bool trailing = false;

/* AFTER(p): index just past prefix p and one optional space. TRUNCATED(): set the warning. */
#define AFTER(p) (j = strlen(p), j < vl && v[j] == ' ' ? j + 1 : j)
#define TRUNCATED() (setmsg(msg, msgn, "value longer than %d bytes, truncated", SNMP_SIM_VALUE_MAX), *warn = true)
    if (vl == 2 && v[0] == '"' && v[1] == '"') {
        val->type = SNMP_SIM_T_OCTETS;
        val->len = 0;
        return SIM_REC_OK;
    }
    if (has_prefix(v, vl, "STRING:")) {
        size_t k = AFTER("STRING:");
        val->type = SNMP_SIM_T_OCTETS;
        if (k < vl && v[k] == '"') {
            size_t o = 0;
            bool closed = false;
            for (k++; k < vl; k++) {
                char c = v[k];
                if (c == '\\' && k + 1 < vl && (v[k + 1] == '"' || v[k + 1] == '\\')) c = v[++k];
                else if (c == '"') { closed = true; k++; break; }
                if (o < SNMP_SIM_VALUE_MAX) val->v.bytes[o++] = (uint8_t)c;
                else trailing = true;
            }
            if (!closed) { setmsg(msg, msgn, "unterminated quoted STRING"); return SIM_REC_ERR; }
            if (!only_ws(v, vl, k)) { setmsg(msg, msgn, "text after closing quote"); return SIM_REC_ERR; }
            val->len = (uint16_t)o;
            if (trailing) TRUNCATED();
            return SIM_REC_OK;
        }
        size_t l = vl - k;
        if (l > SNMP_SIM_VALUE_MAX) { l = SNMP_SIM_VALUE_MAX; TRUNCATED(); }
        memcpy(val->v.bytes, v + k, l);
        val->len = (uint16_t)l;
        return SIM_REC_OK;
    }
    if (has_prefix(v, vl, "Hex-STRING:")) {
        size_t k = AFTER("Hex-STRING:");
        val->type = SNMP_SIM_T_OCTETS;
        if (!parse_hex_t(v + k, vl - k, val->v.bytes, SNMP_SIM_VALUE_MAX, &val->len, &trailing)) {
            setmsg(msg, msgn, "bad Hex-STRING");
            return SIM_REC_ERR;
        }
        if (trailing) TRUNCATED();
        return SIM_REC_OK;
    }
    if (has_prefix(v, vl, "INTEGER:")) {
        size_t k = AFTER("INTEGER:");
        val->type = SNMP_SIM_T_INTEGER;
        val->len = 4;
        const char *lp = memchr(v + k, '(', vl - k);
        if (lp && k < vl && !is_digit(v[k]) && v[k] != '-') { /* enum label(n) */
            size_t p = (size_t)(lp - v) + 1;
            if (!parse_i32(v, vl, &p, &val->v.i32) || p >= vl || v[p] != ')') {
                setmsg(msg, msgn, "bad enumerated INTEGER");
                return SIM_REC_ERR;
            }
            return SIM_REC_OK;
        }
        if (!parse_i32(v, vl, &k, &val->v.i32)) { setmsg(msg, msgn, "bad INTEGER"); return SIM_REC_ERR; }
        num_then_text(v, vl, k, &trailing);
        if (trailing) { setmsg(msg, msgn, "text after INTEGER ignored (units?)"); *warn = true; }
        return SIM_REC_OK;
    }
    static const struct { const char *p; uint8_t t; } u32types[] = {
        {"Counter32:", SNMP_SIM_T_COUNTER32}, {"Gauge32:", SNMP_SIM_T_GAUGE32},
        {"UInteger32:", SNMP_SIM_T_GAUGE32}, {"Unsigned32:", SNMP_SIM_T_GAUGE32},
    };
    for (size_t t = 0; t < sizeof u32types / sizeof u32types[0]; t++) {
        if (!has_prefix(v, vl, u32types[t].p)) continue;
        size_t k = AFTER(u32types[t].p);
        val->type = u32types[t].t;
        val->len = 4;
        if (!parse_u64(v, vl, &k, UINT32_MAX, &u)) {
            setmsg(msg, msgn, "bad %s value", snmp_sim_type_name(val->type));
            return SIM_REC_ERR;
        }
        val->v.u32 = (uint32_t)u;
        num_then_text(v, vl, k, &trailing);
        if (trailing) { setmsg(msg, msgn, "text after number ignored (units?)"); *warn = true; }
        return SIM_REC_OK;
    }
    if (has_prefix(v, vl, "Counter64:")) {
        size_t k = AFTER("Counter64:");
        val->type = SNMP_SIM_T_COUNTER64;
        val->len = 8;
        if (!parse_u64(v, vl, &k, UINT64_MAX, &u)) { setmsg(msg, msgn, "bad Counter64"); return SIM_REC_ERR; }
        val->v.u64 = u;
        return SIM_REC_OK;
    }
    if (has_prefix(v, vl, "Timeticks:")) {
        size_t k = AFTER("Timeticks:");
        val->type = SNMP_SIM_T_TIMETICKS;
        val->len = 4;
        if (k < vl && v[k] == '(') k++;
        if (!parse_u64(v, vl, &k, UINT32_MAX, &u)) { setmsg(msg, msgn, "bad Timeticks"); return SIM_REC_ERR; }
        val->v.u32 = (uint32_t)u;
        return SIM_REC_OK;
    }
    if (has_prefix(v, vl, "OID:")) {
        size_t k = AFTER("OID:"), ol, us;
        val->type = SNMP_SIM_T_OID;
        if (!sim_oid_parse_n(v + k, vl - k, val->v.oid, &ol, &us) || !only_ws(v, vl, k + us)) {
            setmsg(msg, msgn, "symbolic or bad OID value: record the walk with snmpwalk -On");
            return SIM_REC_ERR;
        }
        val->len = (uint16_t)(ol * 4);
        return SIM_REC_OK;
    }
    if (has_prefix(v, vl, "IpAddress:")) {
        size_t k = AFTER("IpAddress:");
        val->type = SNMP_SIM_T_IPADDR;
        val->len = 4;
        if (!parse_ipv4(v + k, vl - k, val->v.bytes)) { setmsg(msg, msgn, "bad IpAddress"); return SIM_REC_ERR; }
        return SIM_REC_OK;
    }
    if (has_prefix(v, vl, "Network Address:")) {
        size_t k = AFTER("Network Address:");
        val->type = SNMP_SIM_T_IPADDR;
        if (!parse_hex(v + k, vl - k, val->v.bytes, 4, &val->len) || val->len != 4) {
            setmsg(msg, msgn, "bad Network Address");
            return SIM_REC_ERR;
        }
        return SIM_REC_OK;
    }
    if (has_prefix_ci(v, vl, "Opaque:")) {
        size_t k = AFTER("Opaque:");
        val->type = SNMP_SIM_T_OPAQUE;
        if (has_prefix(v + k, vl - k, "Float:")) {
            k += 6;
            encode_float_opaque(val, v + k, vl - k, false);
            return SIM_REC_OK;
        }
        if (has_prefix(v + k, vl - k, "Double:")) {
            k += 7;
            encode_float_opaque(val, v + k, vl - k, true);
            return SIM_REC_OK;
        }
        if (!parse_hex(v + k, vl - k, val->v.bytes, SNMP_SIM_VALUE_MAX, &val->len)) {
            setmsg(msg, msgn, "unsupported Opaque value (only hex, Float, Double)");
            return SIM_REC_ERR;
        }
        return SIM_REC_OK;
    }
    if (has_prefix(v, vl, "BITS:")) {
        size_t k = AFTER("BITS:");
        val->type = SNMP_SIM_T_OCTETS;
        if (!parse_bits(v + k, vl - k, val)) { setmsg(msg, msgn, "bad BITS value"); return SIM_REC_ERR; }
        return SIM_REC_OK;
    }
    if (has_prefix(v, vl, "NULL") && only_ws(v, vl, 4)) {
        val->type = SNMP_SIM_T_NULL;
        val->len = 0;
        return SIM_REC_OK;
    }
    /* snmpwalk -Ot prints TimeTicks as a bare number (INTEGER always keeps its prefix). */
    j = 0;
    if (parse_u64(v, vl, &j, UINT32_MAX, &u) && only_ws(v, vl, j)) {
        val->type = SNMP_SIM_T_TIMETICKS;
        val->len = 4;
        val->v.u32 = (uint32_t)u;
        return SIM_REC_OK;
    }
#undef AFTER
#undef TRUNCATED
    setmsg(msg, msgn, "unknown value type '%.*s'", (int)(vl > 24 ? 24 : vl), v);
    return SIM_REC_ERR;
}

/* Dispatches on the file format. *warn is set (if not NULL) when an OK record carries a
 * warning in msg. */
sim_rec_status_t sim_parse_record(snmp_sim_format_t fmt, const char *rec, size_t n,
                                  uint32_t *oid, size_t *oid_len, snmp_sim_value_t *val,
                                  char *msg, size_t msgn, bool *warn)
{
    bool w = false;
    if (msg && msgn) msg[0] = 0;
    sim_rec_status_t st = fmt == SNMP_SIM_FMT_WALK
        ? parse_walk(rec, n, oid, oid_len, val, msg, msgn, &w)
        : parse_snmprec(rec, n, oid, oid_len, val, msg, msgn, &w);
    if (warn) *warn = w;
    return st;
}

/* Both formats start with the dotted OID, so `fmt` is unused. */
bool sim_parse_record_oid(snmp_sim_format_t fmt, const char *rec, size_t n, uint32_t *oid,
                          size_t *oid_len)
{
    (void)fmt;
    size_t used;
    return sim_oid_parse_n(rec, n, oid, oid_len, &used);
}

/* ---------------- names and conversions ---------------- */

const char *snmp_sim_type_name(uint8_t type)
{
    switch (type) {
    case SNMP_SIM_T_INTEGER: return "INTEGER";
    case SNMP_SIM_T_OCTETS: return "OCTET STRING";
    case SNMP_SIM_T_NULL: return "NULL";
    case SNMP_SIM_T_OID: return "OBJECT IDENTIFIER";
    case SNMP_SIM_T_IPADDR: return "IpAddress";
    case SNMP_SIM_T_COUNTER32: return "Counter32";
    case SNMP_SIM_T_GAUGE32: return "Gauge32";
    case SNMP_SIM_T_TIMETICKS: return "TimeTicks";
    case SNMP_SIM_T_OPAQUE: return "Opaque";
    case SNMP_SIM_T_COUNTER64: return "Counter64";
    default: return "?";
    }
}

static bool streq_ci(const char *a, const char *b)
{
    return strlen(a) == strlen(b) && has_prefix_ci(a, strlen(a), b);
}

/* Type names are matched case-insensitively except single letters; see snmp_sim.h for the
 * accepted spellings. The text then follows the snmprec value rules (parse_typed). */
snmp_sim_err_t snmp_sim_value_from_text(const char *type, const char *text, snmp_sim_value_t *val)
{
    if (!type || !text || !val) return SNMP_SIM_ERR_INVALID;
    static const struct { const char *names; uint8_t t; bool hex; } map[] = {
        {"i,integer,int,integer32,2", SNMP_SIM_T_INTEGER, false},
        {"s,string,octets,octet string,4", SNMP_SIM_T_OCTETS, false},
        {"x,hex,hex-string,4x", SNMP_SIM_T_OCTETS, true},
        {"n,null,5", SNMP_SIM_T_NULL, false},
        {"o,oid,object identifier,6", SNMP_SIM_T_OID, false},
        {"a,ipaddress,ip,64", SNMP_SIM_T_IPADDR, false},
        {"64x", SNMP_SIM_T_IPADDR, true},
        {"c,counter32,counter,65", SNMP_SIM_T_COUNTER32, false},
        {"u,g,gauge32,gauge,unsigned,unsigned32,66", SNMP_SIM_T_GAUGE32, false},
        {"t,timeticks,67", SNMP_SIM_T_TIMETICKS, false},
        {"opaque,68x", SNMP_SIM_T_OPAQUE, true},
        {"68", SNMP_SIM_T_OPAQUE, false},
        {"C,counter64,70", SNMP_SIM_T_COUNTER64, false},
    };
    int found = -1;
    /* single letters are case sensitive (c = Counter32, C = Counter64) */
    for (size_t m = 0; m < sizeof map / sizeof map[0] && found < 0; m++) {
        const char *p = map[m].names;
        while (*p) {
            const char *e = strchr(p, ',');
            size_t l = e ? (size_t)(e - p) : strlen(p);
            char nm[24];
            if (l < sizeof nm) {
                memcpy(nm, p, l);
                nm[l] = 0;
                bool match = l == 1 ? strcmp(nm, type) == 0 : streq_ci(nm, type);
                if (match) { found = (int)m; break; }
            }
            p += l;
            if (*p == ',') p++;
        }
    }
    if (found < 0) return SNMP_SIM_ERR_BAD_VALUE;
    return parse_typed(map[found].t, map[found].hex, text, strlen(text), val, NULL, 0)
        ? SNMP_SIM_OK : SNMP_SIM_ERR_BAD_VALUE;
}

/* ---------------- formatting ---------------- */

/* Bounded string builder: b[0..n), k bytes used, always NUL terminated; trunc is set (and
 * further output dropped) once something did not fit. */
typedef struct { char *b; size_t n, k; bool trunc; } sb_t;

static void sb_printf(sb_t *s, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void sb_printf(sb_t *s, const char *fmt, ...)
{
    if (s->trunc || s->k >= s->n) { s->trunc = true; return; }
    va_list ap;
    va_start(ap, fmt);
    int w = vsnprintf(s->b + s->k, s->n - s->k, fmt, ap);
    va_end(ap);
    if (w < 0 || (size_t)w >= s->n - s->k) { s->trunc = true; s->b[s->k] = 0; return; }
    s->k += (size_t)w;
}

static void sb_putc(sb_t *s, char c)
{
    if (s->trunc || s->k + 1 >= s->n) { s->trunc = true; return; }
    s->b[s->k++] = c;
    s->b[s->k] = 0;
}

/* Appends an OID; dot = with a leading dot (walk style). */
static void sb_oid(sb_t *s, const uint32_t *oid, size_t n, bool dot)
{
    for (size_t i = 0; i < n; i++) sb_printf(s, (dot || i) ? ".%" PRIu32 : "%" PRIu32, oid[i]);
}

/* net-snmp hex: "%02X " per byte, newline after each 16 bytes when more follow. */
static void sb_hex_netsnmp(sb_t *s, const uint8_t *p, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        if (i && i % 16 == 0) sb_putc(s, '\n');
        sb_printf(s, "%02X ", p[i]);
    }
}

/* Decodes a net-snmp Opaque Float/Double (see encode_float_opaque); false for other Opaques. */
static bool opaque_float(const snmp_sim_value_t *v, double *d, bool *dbl)
{
    const uint8_t *p = v->v.bytes;
    if (v->len == 7 && p[0] == 0x9F && p[1] == 0x78 && p[2] == 4) {
        uint32_t u = (uint32_t)p[3] << 24 | (uint32_t)p[4] << 16 | (uint32_t)p[5] << 8 | p[6];
        float f;
        memcpy(&f, &u, 4);
        *d = f;
        *dbl = false;
        return true;
    }
    if (v->len == 11 && p[0] == 0x9F && p[1] == 0x79 && p[2] == 8) {
        uint64_t u = 0;
        for (int i = 0; i < 8; i++) u = u << 8 | p[3 + i];
        memcpy(d, &u, 8);
        *dbl = true;
        return true;
    }
    return false;
}

/* net-snmp style: "Timeticks: (n) [d day(s), ]h:mm:ss.cc" (n in centiseconds). */
static void sb_timeticks(sb_t *s, uint32_t t)
{
    uint32_t cs = t % 100, x = t / 100;
    uint32_t days = x / 86400;
    x %= 86400;
    uint32_t h = x / 3600, m = (x % 3600) / 60, sec = x % 60;
    sb_printf(s, "Timeticks: (%" PRIu32 ") ", t);
    if (days == 1) sb_printf(s, "1 day, ");
    else if (days > 1) sb_printf(s, "%" PRIu32 " days, ", days);
    sb_printf(s, "%" PRIu32 ":%02" PRIu32 ":%02" PRIu32 ".%02" PRIu32, h, m, sec, cs);
}

/* Returns the length, or 0 if the buffer was too small or the type unknown. */
size_t snmp_sim_format_walk(const uint32_t *oid, size_t oid_len, const snmp_sim_value_t *val,
                            char *buf, size_t n)
{
    if (!n) return 0;
    sb_t s = {buf, n, 0, false};
    buf[0] = 0;
    sb_oid(&s, oid, oid_len, true);
    sb_printf(&s, " = ");
    const uint8_t *b = val->v.bytes;
    double d;
    bool dbl;
    switch (val->type) {
    case SNMP_SIM_T_INTEGER: sb_printf(&s, "INTEGER: %" PRId32, val->v.i32); break;
    case SNMP_SIM_T_OCTETS:
        if (val->len == 0) {
            sb_printf(&s, "\"\"");
        } else if (sim_is_printable(b, val->len)) {
            sb_printf(&s, "STRING: \"");
            for (size_t i = 0; i < val->len; i++) {
                if (b[i] == '"' || b[i] == '\\') sb_putc(&s, '\\');
                sb_putc(&s, (char)b[i]);
            }
            sb_putc(&s, '"');
        } else {
            sb_printf(&s, "Hex-STRING: ");
            sb_hex_netsnmp(&s, b, val->len);
        }
        break;
    case SNMP_SIM_T_NULL: sb_printf(&s, "NULL"); break;
    case SNMP_SIM_T_OID:
        sb_printf(&s, "OID: ");
        sb_oid(&s, val->v.oid, val->len / 4, true);
        break;
    case SNMP_SIM_T_IPADDR: sb_printf(&s, "IpAddress: %u.%u.%u.%u", b[0], b[1], b[2], b[3]); break;
    case SNMP_SIM_T_COUNTER32: sb_printf(&s, "Counter32: %" PRIu32, val->v.u32); break;
    case SNMP_SIM_T_GAUGE32: sb_printf(&s, "Gauge32: %" PRIu32, val->v.u32); break;
    case SNMP_SIM_T_TIMETICKS: sb_timeticks(&s, val->v.u32); break;
    case SNMP_SIM_T_OPAQUE:
        if (opaque_float(val, &d, &dbl)) {
            sb_printf(&s, dbl ? "Opaque: Double: %f" : "Opaque: Float: %f", d);
        } else {
            sb_printf(&s, "OPAQUE: ");
            sb_hex_netsnmp(&s, b, val->len);
        }
        break;
    case SNMP_SIM_T_COUNTER64: sb_printf(&s, "Counter64: %" PRIu64, val->v.u64); break;
    default: return 0;
    }
    return s.trunc ? 0 : s.k;
}

/* Printable octets as text, anything else (and every Opaque) as lowercase hex with the 'x' tag
 * suffix. Returns the length, or 0 if the buffer was too small or the type unknown. */
size_t snmp_sim_format_snmprec(const uint32_t *oid, size_t oid_len, const snmp_sim_value_t *val,
                               char *buf, size_t n)
{
    if (!n) return 0;
    sb_t s = {buf, n, 0, false};
    buf[0] = 0;
    sb_oid(&s, oid, oid_len, false);
    const uint8_t *b = val->v.bytes;
    bool text = true;
    switch (val->type) {
    case SNMP_SIM_T_INTEGER: sb_printf(&s, "|2|%" PRId32, val->v.i32); break;
    case SNMP_SIM_T_OCTETS:
    case SNMP_SIM_T_OPAQUE:
        for (size_t i = 0; i < val->len; i++)
            if (b[i] < 0x20 || b[i] > 0x7e) text = false;
        if (val->type == SNMP_SIM_T_OPAQUE) text = false;
        if (text) {
            sb_printf(&s, "|4|");
            for (size_t i = 0; i < val->len; i++) sb_putc(&s, (char)b[i]);
        } else {
            sb_printf(&s, val->type == SNMP_SIM_T_OPAQUE ? "|68x|" : "|4x|");
            for (size_t i = 0; i < val->len; i++) sb_printf(&s, "%02x", b[i]);
        }
        break;
    case SNMP_SIM_T_NULL: sb_printf(&s, "|5|"); break;
    case SNMP_SIM_T_OID:
        sb_printf(&s, "|6|");
        sb_oid(&s, val->v.oid, val->len / 4, false);
        break;
    case SNMP_SIM_T_IPADDR: sb_printf(&s, "|64|%u.%u.%u.%u", b[0], b[1], b[2], b[3]); break;
    case SNMP_SIM_T_COUNTER32: sb_printf(&s, "|65|%" PRIu32, val->v.u32); break;
    case SNMP_SIM_T_GAUGE32: sb_printf(&s, "|66|%" PRIu32, val->v.u32); break;
    case SNMP_SIM_T_TIMETICKS: sb_printf(&s, "|67|%" PRIu32, val->v.u32); break;
    case SNMP_SIM_T_COUNTER64: sb_printf(&s, "|70|%" PRIu64, val->v.u64); break;
    default: return 0;
    }
    return s.trunc ? 0 : s.k;
}

/* Output may be truncated (unlike the record formatters, the partial text is returned). */
size_t snmp_sim_value_to_text(const snmp_sim_value_t *val, char *buf, size_t n)
{
    if (!n) return 0;
    sb_t s = {buf, n, 0, false};
    buf[0] = 0;
    const uint8_t *b = val->v.bytes;
    double d;
    bool dbl;
    switch (val->type) {
    case SNMP_SIM_T_INTEGER: sb_printf(&s, "%" PRId32, val->v.i32); break;
    case SNMP_SIM_T_OCTETS:
        if (sim_is_printable(b, val->len)) {
            for (size_t i = 0; i < val->len; i++) sb_putc(&s, (char)b[i]);
            break;
        }
        /* fallthrough */
    case SNMP_SIM_T_OPAQUE:
        if (val->type == SNMP_SIM_T_OPAQUE && opaque_float(val, &d, &dbl)) {
            sb_printf(&s, "%f", d);
            break;
        }
        for (size_t i = 0; i < val->len; i++) sb_printf(&s, i ? " %02X" : "%02X", b[i]);
        break;
    case SNMP_SIM_T_NULL: break;
    case SNMP_SIM_T_OID: sb_oid(&s, val->v.oid, val->len / 4, false); break;
    case SNMP_SIM_T_IPADDR: sb_printf(&s, "%u.%u.%u.%u", b[0], b[1], b[2], b[3]); break;
    case SNMP_SIM_T_COUNTER32: case SNMP_SIM_T_GAUGE32: case SNMP_SIM_T_TIMETICKS:
        sb_printf(&s, "%" PRIu32, val->v.u32);
        break;
    case SNMP_SIM_T_COUNTER64: sb_printf(&s, "%" PRIu64, val->v.u64); break;
    default: return 0;
    }
    return s.k;
}

/* [A-Za-z0-9._-]{1,SNMP_SIM_NAME_MAX}, not "." or ".." (the name becomes a file name). */
bool snmp_sim_valid_name(const char *name)
{
    if (!name) return false;
    size_t n = strlen(name);
    if (n < 1 || n > SNMP_SIM_NAME_MAX) return false;
    for (size_t i = 0; i < n; i++) {
        char c = name[i];
        if (!(is_alpha(c) || is_digit(c) || c == '.' || c == '_' || c == '-')) return false;
    }
    return strcmp(name, ".") != 0 && strcmp(name, "..") != 0;
}

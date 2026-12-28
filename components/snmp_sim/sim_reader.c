/* Record reader: splits a file into records (snmprec lines, or walk records with continuation
 * lines), through a window buffer filled by a callback.
 *
 * The reader owns no memory: the caller passes the window buffer (PSRAM on the device) and a
 * fill callback (a streaming file read for the index builder, sim_cache_read() for lookups and
 * save). A sim_rd_t is not shared between tasks; locking, if any, is the caller's business.
 *
 * Window invariants: buf[0..len) holds the file bytes [base, base + len); bytes from `mark` on
 * must stay in the buffer (the start of the record being assembled), so the window only slides
 * forward to `mark`. A record longer than the buffer is reported as SIM_RK_TOO_LONG and skipped. */
#include <string.h>
#include "sim_internal.h"

static bool is_digit(char c) { return c >= '0' && c <= '9'; }
static bool is_alpha(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }
static bool is_hex(char c)
{
    return is_digit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

/* Starts reading at file offset `start` (line number `start_line`, 1-based; 0 = unknown) and
 * stops at `limit`. */
void sim_rd_init(sim_rd_t *r, snmp_sim_format_t fmt, sim_fill_fn fill, void *ctx, uint8_t *buf,
                 size_t cap, uint32_t start, uint32_t limit, uint32_t start_line)
{
    memset(r, 0, sizeof(*r));
    r->fill = fill;
    r->ctx = ctx;
    r->fmt = fmt;
    r->buf = buf;
    r->cap = cap;
    r->base = r->pos = r->mark = start;
    r->limit = limit;
    r->line = start_line ? start_line - 1 : 0;
}

/* Reads more bytes after buf[len]; false at end of data. */
static bool rd_more(sim_rd_t *r)
{
    if (r->eof) return false;
    uint32_t end = r->base + (uint32_t)r->len;
    if (end >= r->limit || r->len >= r->cap) {
        if (end >= r->limit) r->eof = true;
        return false;
    }
    size_t want = r->cap - r->len;
    if (want > r->limit - end) want = r->limit - end;
    size_t got = r->fill(r->ctx, end, r->buf + r->len, want);
    if (got == 0) { r->eof = true; return false; }
    r->len += got;
    return true;
}

/* Next line at r->pos. 1 = line, 0 = end, -1 = line too long (skipped). */
static int rd_getline(sim_rd_t *r, uint32_t *loff, uint32_t *llen)
{
    for (;;) {
        size_t idx = r->pos - r->base;
        if (idx < r->len) {
            const uint8_t *nl = memchr(r->buf + idx, '\n', r->len - idx);
            if (nl) {
                *loff = r->pos;
                *llen = (uint32_t)(nl - (r->buf + idx));
                r->pos += *llen + 1;
                r->line++;
                return 1;
            }
        }
        /* Need more data: drop bytes before the mark, then fill. */
        size_t shift = r->mark - r->base;
        if (shift) {
            memmove(r->buf, r->buf + shift, r->len - shift);
            r->len -= shift;
            r->base = r->mark;
            continue;
        }
        if (rd_more(r)) continue;
        if (!r->eof) break; /* buffer full: too long */
        idx = r->pos - r->base;
        if (idx < r->len) { /* last line without newline */
            *loff = r->pos;
            *llen = (uint32_t)(r->len - idx);
            r->pos += *llen;
            r->line++;
            return 1;
        }
        return 0;
    }
    /* Too long: discard the buffer and skip to the end of the current line. */
    r->line++;
    for (;;) {
        r->base += (uint32_t)r->len;
        r->len = 0;
        r->pos = r->mark = r->base;
        if (!rd_more(r)) return -1;
        const uint8_t *nl = memchr(r->buf, '\n', r->len);
        if (nl) {
            r->pos = r->base + (uint32_t)(nl - r->buf) + 1;
            r->mark = r->pos;
            return -1;
        }
    }
}

/* Pointer into the window for file offset `off` (must be inside [base, base + len)). */
static const char *ptr(const sim_rd_t *r, uint32_t off) { return (const char *)r->buf + (off - r->base); }

/* true for an empty line or one with only spaces, tabs and CR (CRLF files). */
static bool blank(const char *p, size_t n)
{
    for (size_t i = 0; i < n; i++)
        if (p[i] != ' ' && p[i] != '\t' && p[i] != '\r') return false;
    return true;
}

/* "<.>1.3.6 = ..." ; returns the offset of the value (after "= ") or 0. */
static size_t record_start(const char *p, size_t n)
{
    size_t i = 0;
    if (i < n && p[i] == '.') i++;
    if (i >= n || !is_digit(p[i])) return 0;
    while (i < n && (is_digit(p[i]) || (p[i] == '.' && i + 1 < n && is_digit(p[i + 1])))) i++;
    while (i < n && p[i] == ' ') i++;
    if (i >= n || p[i] != '=') return 0;
    i++;
    if (i < n && p[i] != ' ' && p[i] != '\r') return 0;
    while (i < n && p[i] == ' ') i++;
    return i;
}

/* A walk line like "IF-MIB::ifDescr.1 = STRING: ...": made without -On, so the OID is a name
 * name, not numeric (reported as SIM_RK_SYMBOLIC). */
static bool looks_symbolic(const char *p, size_t n)
{
    if (!n || !is_alpha(p[0])) return false;
    for (size_t i = 0; i + 2 < n; i++)
        if (p[i] == ' ' && p[i + 1] == '=' && (p[i + 2] == ' ' || p[i + 2] == '\r')) return true;
    return false;
}

/* true for a continuation row of a Hex-STRING value: only space-separated two-digit hex pairs
 * (net-snmp wraps long hex values onto several lines). */
static bool hex_line(const char *p, size_t n)
{
    size_t pairs = 0;
    for (size_t i = 0; i < n;) {
        if (p[i] == ' ' || p[i] == '\t' || p[i] == '\r') { i++; continue; }
        if (i + 1 >= n || !is_hex(p[i]) || !is_hex(p[i + 1])) return false;
        if (i + 2 < n && p[i + 2] != ' ' && p[i + 2] != '\r') return false;
        pairs++;
        i += 2;
    }
    return pairs > 0;
}

static bool starts(const char *p, size_t n, const char *s)
{
    size_t l = strlen(s);
    return n >= l && memcmp(p, s, l) == 0;
}

/* How the lines after a walk record line continue its value:
 *   CONT_QUOTED   STRING: "... with an unclosed quote: every line up to the closing quote
 *   CONT_UNQUOTED STRING: without quotes: following non-blank lines that are not records
 *   CONT_HEX      Hex-STRING / BITS / Opaque: following hex-pair rows */
typedef enum { CONT_NONE, CONT_QUOTED, CONT_UNQUOTED, CONT_HEX } cont_t;

/* Scans a quoted string body; returns true when the closing quote was seen. */
static bool scan_quoted(const char *p, size_t n, bool *esc)
{
    for (size_t i = 0; i < n; i++) {
        if (*esc) { *esc = false; continue; }
        if (p[i] == '\\') *esc = true;
        else if (p[i] == '"') return true;
    }
    return false;
}

/* Continuation mode of a walk value `v` (the text after "= "). Looks through a net-snmp
 * "Wrong Type (should be X): " prefix to the real value. Opaque Float/Double are single-line. */
static cont_t cont_mode(const char *v, size_t n, bool *esc)
{
    if (starts(v, n, "Wrong Type (should be ")) {
        for (size_t k = 0; k + 2 < n; k++) {
            if (v[k] == ')' && v[k + 1] == ':' && v[k + 2] == ' ') { v += k + 3; n -= k + 3; break; }
        }
    }
    if (starts(v, n, "STRING: \"")) {
        *esc = false;
        return scan_quoted(v + 9, n - 9, esc) ? CONT_NONE : CONT_QUOTED;
    }
    if (starts(v, n, "STRING:")) return CONT_UNQUOTED;
    if (starts(v, n, "Hex-STRING:") || starts(v, n, "BITS:") || starts(v, n, "OPAQUE:") ||
        (starts(v, n, "Opaque:") && !starts(v, n, "Opaque: Float") && !starts(v, n, "Opaque: Double")))
        return CONT_HEX;
    return CONT_NONE;
}

/* Returns the next record (blank lines and snmprec '#' comments skipped). For walks a record
 * is the "OID = TYPE: value" line plus its continuation lines; a line that does not end the
 * value is pushed back (pos/line restored) to start the next record. rec->p is valid only
 * until the next call, since the window may slide. */
bool sim_rd_next(sim_rd_t *r, sim_rec_t *rec)
{
    for (;;) {
        r->mark = r->pos;   /* keep the whole record in the window while it is assembled */
        uint32_t lo, ll;
        int g = rd_getline(r, &lo, &ll);
        if (g == 0) return false;
        memset(rec, 0, sizeof(*rec));
        if (g < 0) {
            rec->kind = SIM_RK_TOO_LONG;
            rec->line = r->line;
            rec->p = "";
            return true;
        }
        const char *p = ptr(r, lo);
        if (blank(p, ll)) continue;
        rec->off = lo;
        rec->line = r->line;
        if (r->fmt == SNMP_SIM_FMT_SNMPREC) {
            if (p[0] == '#') continue;
            rec->len = ll;
            rec->p = p;
            rec->kind = ll > SNMP_SIM_RECORD_MAX ? SIM_RK_TOO_LONG : SIM_RK_RECORD;
            return true;
        }
        size_t vo = record_start(p, ll);
        if (!vo) {
            rec->len = ll;
            rec->p = p;
            rec->kind = looks_symbolic(p, ll) ? SIM_RK_SYMBOLIC : SIM_RK_JUNK;
            return true;
        }
        bool esc = false;
        cont_t mode = cont_mode(p + vo, ll - vo, &esc);
        uint32_t end = lo + ll;
        while (mode != CONT_NONE) {
            uint32_t save_pos = r->pos, save_line = r->line;
            uint32_t lo2, ll2;
            g = rd_getline(r, &lo2, &ll2);
            if (g == 0) break;
            if (g < 0) {
                rec->kind = SIM_RK_TOO_LONG;
                rec->len = 0;
                rec->p = "";
                return true;
            }
            const char *p2 = ptr(r, lo2);
            bool take;
            if (mode == CONT_QUOTED) {
                take = true;
                if (scan_quoted(p2, ll2, &esc)) mode = CONT_NONE;
            } else if (mode == CONT_HEX) {
                take = hex_line(p2, ll2) && !record_start(p2, ll2);
            } else {
                take = !blank(p2, ll2) && !record_start(p2, ll2) && !looks_symbolic(p2, ll2);
            }
            if (!take) {
                r->pos = save_pos;
                r->line = save_line;
                break;
            }
            end = lo2 + ll2;
        }
        rec->len = end - lo;
        rec->p = ptr(r, lo);
        rec->kind = rec->len > SNMP_SIM_RECORD_MAX ? SIM_RK_TOO_LONG : SIM_RK_RECORD;
        return true;
    }
}

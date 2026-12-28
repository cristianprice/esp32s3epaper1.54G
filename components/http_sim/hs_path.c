// Path rules, MIME types and Accept-Encoding negotiation.
// Portable (device and host) helpers used by the route validator and the request path:
//   - method name <-> HS_M_* bit and the "Allow" list (RFC 9110 section 10.2.1);
//   - request-target splitting and path normalisation (RFC 3986 percent-decoding, with the
//     traversal and FAT-alias rules from INTEGRATION.md);
//   - relative card path and profile name checks;
//   - extension -> MIME type table;
//   - Accept-Encoding parsing for gzip (RFC 9110 section 12.5.3).
// Pure functions with no shared state: safe from any task, no locking, no allocation.
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include "hs_core.h"

// Index i of this table is the bit position of the method in the HS_M_* mask (hs_core.h).
static const char *const s_method_names[] = {"GET", "HEAD", "POST", "PUT", "PATCH", "DELETE", "OPTIONS"};

// Case-sensitive (RFC 9110 section 9.1: method names are case-sensitive).
unsigned hs_method_bit(const char *name)
{
    for (unsigned i = 0; name && i < sizeof(s_method_names) / sizeof(*s_method_names); i++) {
        if (!strcmp(name, s_method_names[i])) return 1u << i;
    }
    return 0;
}

// Builds "GET, HEAD, ..." in table order; stops (keeping what fits) when out is too small.
void hs_allow_string(unsigned mask, char *out, size_t n)
{
    size_t len = 0;
    if (n) out[0] = 0;
    for (unsigned i = 0; i < sizeof(s_method_names) / sizeof(*s_method_names); i++) {
        if (!(mask & (1u << i))) continue;
        int w = snprintf(out + len, n - len, "%s%s", len ? ", " : "", s_method_names[i]);
        if (w < 0 || (size_t)w >= n - len) return;
        len += (size_t)w;
    }
}

// The path ends at the first '?' (query) or '#' (fragment), RFC 3986 section 3.
size_t hs_split_target(const char *uri)
{
    return strcspn(uri, "?#");
}

// Value of one hex digit, -1 if c is not one.
static int unhex(unsigned char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

// Single pass over in[0..len): each character (after %XX decoding) is appended to out, and at
// every '/' (or the end) the segment just written is examined: empty segments are skipped,
// "." is removed, ".." rejects the whole path. Because the check runs on decoded bytes,
// "%2e%2e" is caught as well. Decoding happens exactly once, so "%252e" stays a literal "%2e".
int hs_path_normalize(const char *in, size_t len, char *out, size_t out_n, bool *trailing_slash)
{
    if (trailing_slash) *trailing_slash = false;
    if (!in || !len || in[0] != '/' || len > HS_URI_MAX || out_n < 2) return HS_ERR_INVALID;
    size_t o = 0;          // output length
    size_t seg = 0;        // output index where the current segment starts (after its '/')
    out[o++] = '/';
    seg = o;
    for (size_t i = 1; i <= len; i++) {
        bool boundary = i == len || in[i] == '/';
        if (boundary) {
            size_t slen = o - seg;
            if (slen == 0) {
                // empty segment: "//" or the end after a slash
            } else if (slen == 1 && out[seg] == '.') {
                o = seg;                       // "." -> dropped
            } else if (slen == 2 && out[seg] == '.' && out[seg + 1] == '.') {
                return HS_ERR_INVALID;         // ".." (also from %2e%2e)
            } else {
                if (o + 1 >= out_n) return HS_ERR_INVALID;
                out[o++] = '/';
                seg = o;
            }
            continue;
        }
        unsigned char c = (unsigned char)in[i];
        if (c == '%') {
            if (i + 2 >= len) return HS_ERR_INVALID;
            int hi = unhex((unsigned char)in[i + 1]), lo = hi < 0 ? -1 : unhex((unsigned char)in[i + 2]);
            if (hi < 0 || lo < 0) return HS_ERR_INVALID;
            c = (unsigned char)(hi << 4 | lo);
            i += 2;
            if (c == '/') return HS_ERR_INVALID;   // encoded slash
        }
        if (c < 0x20 || c == 0x7f || c == '\\') return HS_ERR_INVALID;
        if (o + 1 >= out_n) return HS_ERR_INVALID;
        out[o++] = (char)c;
    }
    if (o > 1 && out[o - 1] == '/') o--;      // segment separator added after the last segment
    out[o] = 0;
    if (o > HS_PATH_MAX) return HS_ERR_INVALID;
    if (trailing_slash) *trailing_slash = in[len - 1] == '/' && o > 1;
    return HS_OK;
}

// FAT silently strips a trailing '.' or ' ', so "x." would alias "x": such names are refused.
bool hs_fat_segment_ok(const char *seg, size_t len)
{
    if (!len || len > 255) return false;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)seg[i];
        if (c < 0x20 || c == 0x7f || strchr(":*?\"<>|\\", c)) return false;
    }
    return seg[len - 1] != '.' && seg[len - 1] != ' ';
}

// why (optional) receives a static English reason, used in the route validator's messages.
// tls/ is refused (any case, since FAT is case-insensitive) so a route cannot serve the key.
int hs_relpath_check(const char *rel, const char **why)
{
    const char *dummy;
    if (!why) why = &dummy;
    size_t len = rel ? strlen(rel) : 0;
    if (!len) { *why = "must not be empty"; return HS_ERR_INVALID; }
    if (len > HS_BODY_FILE_MAX) { *why = "is too long (max 200 bytes)"; return HS_ERR_INVALID; }
    if (rel[0] == '/') { *why = "must be relative to the profile folder"; return HS_ERR_INVALID; }
    const char *p = rel;
    bool first = true;
    while (*p) {
        size_t sl = strcspn(p, "/");
        if (sl == 0) { *why = "has an empty path segment"; return HS_ERR_INVALID; }
        if ((sl == 1 && p[0] == '.') || (sl == 2 && p[0] == '.' && p[1] == '.')) {
            *why = "must not contain '.' or '..' segments";
            return HS_ERR_INVALID;
        }
        if (!hs_fat_segment_ok(p, sl)) {
            *why = "has a character that is not allowed in a file name";
            return HS_ERR_INVALID;
        }
        if (first && sl == 3 && !strncasecmp(p, "tls", 3)) {
            *why = "must not point into tls/";
            return HS_ERR_INVALID;
        }
        first = false;
        p += sl;
        if (*p == '/') {
            p++;
            if (!*p) { *why = "must name a file, not a folder"; return HS_ERR_INVALID; }
        }
    }
    return HS_OK;
}

// 1..HS_PROFILE_MAX characters of [A-Za-z0-9._-], not starting with '.' (INTEGRATION.md 7.9).
bool hs_profile_name_ok(const char *name)
{
    size_t len = name ? strlen(name) : 0;
    if (!len || len > HS_PROFILE_MAX || name[0] == '.') return false;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)name[i];
        if (!isalnum(c) && c != '.' && c != '_' && c != '-') return false;
    }
    return true;
}

// Extension (without the dot, compared case-insensitively) -> Content-Type. Text types carry
// "; charset=utf-8". Linear search: the table is small and only used per response.
static const struct { const char *ext, *type; } s_mime[] = {
    {"html", "text/html; charset=utf-8"}, {"htm", "text/html; charset=utf-8"},
    {"css", "text/css; charset=utf-8"}, {"js", "text/javascript; charset=utf-8"},
    {"mjs", "text/javascript; charset=utf-8"}, {"json", "application/json"},
    {"xml", "application/xml"}, {"txt", "text/plain; charset=utf-8"},
    {"csv", "text/csv; charset=utf-8"}, {"md", "text/markdown; charset=utf-8"},
    {"svg", "image/svg+xml"}, {"png", "image/png"}, {"jpg", "image/jpeg"},
    {"jpeg", "image/jpeg"}, {"gif", "image/gif"}, {"ico", "image/x-icon"},
    {"webp", "image/webp"}, {"bmp", "image/bmp"}, {"woff", "font/woff"},
    {"woff2", "font/woff2"}, {"ttf", "font/ttf"}, {"otf", "font/otf"},
    {"pdf", "application/pdf"}, {"zip", "application/zip"}, {"gz", "application/gzip"},
    {"wasm", "application/wasm"}, {"mp3", "audio/mpeg"}, {"wav", "audio/wav"},
    {"mp4", "video/mp4"}, {"webm", "video/webm"}, {"map", "application/json"},
    {"cgi", "text/html; charset=utf-8"}, {"asp", "text/html; charset=utf-8"},
    {"xhtml", "application/xhtml+xml"}, {"bin", "application/octet-stream"},
};

// Only the extension of the last path segment counts ("a.b/c" has none).
const char *hs_mime_type(const char *name)
{
    const char *slash = strrchr(name, '/');
    const char *dot = strrchr(slash ? slash : name, '.');
    if (dot && dot[1]) {
        for (size_t i = 0; i < sizeof(s_mime) / sizeof(*s_mime); i++) {
            if (!strcasecmp(dot + 1, s_mime[i].ext)) return s_mime[i].type;
        }
    }
    return "application/octet-stream";
}

// Parses an Accept-Encoding list (RFC 9110 section 12.5.3): "gzip" or "x-gzip" with its q
// value decides; without it, "*" decides; with neither, gzip is not acceptable. q=0 means
// "not acceptable". Other parameters are skipped. A malformed q counts as 0.
bool hs_accepts_gzip(const char *ae)
{
    if (!ae) return false;
    double gzip_q = -1, star_q = -1;
    const char *p = ae;
    while (*p) {
        while (*p == ' ' || *p == '\t' || *p == ',') p++;
        if (!*p) break;
        const char *name = p;
        while (*p && *p != ',' && *p != ';' && *p != ' ' && *p != '\t') p++;
        size_t nl = (size_t)(p - name);
        double q = 1;
        while (*p && *p != ',') {
            while (*p == ' ' || *p == '\t' || *p == ';') p++;
            if ((p[0] == 'q' || p[0] == 'Q') && p[1] == '=') {
                char *end;
                q = strtod(p + 2, &end);
                if (end == p + 2) q = 0;   // malformed q -> not acceptable
                p = end;
            } else {
                while (*p && *p != ',' && *p != ';') p++;
            }
        }
        if ((nl == 4 && !strncasecmp(name, "gzip", 4)) || (nl == 6 && !strncasecmp(name, "x-gzip", 6))) {
            gzip_q = q;
        } else if (nl == 1 && name[0] == '*') {
            star_q = q;
        }
    }
    if (gzip_q >= 0) return gzip_q > 0;
    return star_q > 0;
}

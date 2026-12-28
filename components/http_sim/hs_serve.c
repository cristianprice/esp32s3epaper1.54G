// Request handling: route matching, www/ document root, response head, body streaming.
// Everything here is portable; the device layer only supplies a send/sleep sink.
//
// Flow of one request (hs_serve): hs_acquire() takes a reference on the current routes
// snapshot (and polls routes.json for changes, throttled), hs_decide() picks the response
// (route, www/ file, or a generated error), the sink sleeps delay_ms, then send_response()
// writes the head and streams the body in HS_CHUNK pieces from a hs_buf_alloc() buffer.
// The snapshot reference is held for the whole response, so a reload during a long download
// does not free the route it is serving. Runs in the request workers (device) or the test
// thread (host); several requests may run concurrently: no shared mutable state here other
// than the atomic counters behind hs_count_response() and the snapshot refcounts.
// Request handling rules are listed in INTEGRATION.md, "Request handling rules".
#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include "hs_core.h"

// Reason phrases (RFC 9110 section 15); unknown codes get a generic phrase per class.
static const struct { int code; const char *text; } s_reasons[] = {
    {200, "OK"}, {201, "Created"}, {202, "Accepted"}, {203, "Non-Authoritative Information"},
    {204, "No Content"}, {205, "Reset Content"}, {206, "Partial Content"}, {207, "Multi-Status"},
    {300, "Multiple Choices"}, {301, "Moved Permanently"}, {302, "Found"}, {303, "See Other"},
    {304, "Not Modified"}, {307, "Temporary Redirect"}, {308, "Permanent Redirect"},
    {400, "Bad Request"}, {401, "Unauthorized"}, {402, "Payment Required"}, {403, "Forbidden"},
    {404, "Not Found"}, {405, "Method Not Allowed"}, {406, "Not Acceptable"},
    {407, "Proxy Authentication Required"}, {408, "Request Timeout"}, {409, "Conflict"},
    {410, "Gone"}, {411, "Length Required"}, {412, "Precondition Failed"},
    {413, "Content Too Large"}, {414, "URI Too Long"}, {415, "Unsupported Media Type"},
    {416, "Range Not Satisfiable"}, {417, "Expectation Failed"}, {418, "I'm a teapot"},
    {421, "Misdirected Request"}, {422, "Unprocessable Content"}, {423, "Locked"},
    {425, "Too Early"}, {426, "Upgrade Required"}, {428, "Precondition Required"},
    {429, "Too Many Requests"}, {431, "Request Header Fields Too Large"},
    {451, "Unavailable For Legal Reasons"}, {500, "Internal Server Error"},
    {501, "Not Implemented"}, {502, "Bad Gateway"}, {503, "Service Unavailable"},
    {504, "Gateway Timeout"}, {505, "HTTP Version Not Supported"}, {507, "Insufficient Storage"},
    {511, "Network Authentication Required"},
};

const char *hs_reason(int status)
{
    for (size_t i = 0; i < sizeof(s_reasons) / sizeof(*s_reasons); i++) {
        if (s_reasons[i].code == status) return s_reasons[i].text;
    }
    if (status >= 500) return "Server Error";
    if (status >= 400) return "Client Error";
    if (status >= 300) return "Redirect";
    return "OK";
}

// RFC 9110 sections 15.3.5 and 15.4.5: 204 and 304 never carry content (and no
// Content-Length is sent for them). 205 with a body is refused by the route validator.
static bool no_body_status(int s)
{
    return s == 204 || s == 304;
}

// Short "404 Not Found\n" bodies for responses the simulator makes itself.
static void set_text(hs_response_t *r, int status)
{
    static const struct { int code; const char *body; } texts[] = {
        {400, "400 Bad Request\n"}, {404, "404 Not Found\n"}, {405, "405 Method Not Allowed\n"},
        {406, "406 Not Acceptable\n"}, {413, "413 Content Too Large\n"},
        {500, "500 Internal Server Error\n"}, {501, "501 Not Implemented\n"},
        {503, "503 Service Unavailable\n"},
    };
    r->status = status;
    r->route = NULL;
    r->content_type = "text/plain; charset=utf-8";
    r->body_kind = HS_BODY_TEXT;
    r->body = "";
    r->body_len = 0;
    for (size_t i = 0; i < sizeof(texts) / sizeof(*texts); i++) {
        if (texts[i].code == status) {
            r->body = texts[i].body;
            r->body_len = strlen(texts[i].body);
        }
    }
}

// Exact route: same normalised path. Prefix route (written with a final "/" + "*", e.g. for
// /api stored as "/api"): the path
// itself or anything below it, matching whole segments only ("/apix" does not match).
// An empty prefix (the all-paths route) matches everything.
static bool path_matches(const hs_route_t *rt, const char *p)
{
    if (!rt->prefix) return !strcmp(rt->path, p);
    if (!rt->path_len) return true;
    return !strncmp(p, rt->path, rt->path_len) && (p[rt->path_len] == 0 || p[rt->path_len] == '/');
}

// True for an existing regular file; *size (optional) gets its length.
static bool is_file(const char *vpath, uint64_t *size)
{
    hs_stat_t st;
    if (hs_fs_stat(vpath, &st) != HS_OK || st.is_dir) return false;
    if (size) *size = st.size;
    return true;
}

// Result of serve_www(): not found (fall through to 405/404), a file was opened, or a
// response was produced without a file (301 redirect, 406).
typedef enum { WWW_NONE, WWW_SERVED, WWW_REPLIED } www_t;

// Maps the normalised path into <base>/www. Every segment must be a plain FAT name.
static bool www_vpath(const hs_snapshot_t *s, const char *np, char *out, size_t n)
{
    for (const char *p = np + 1; *p;) {
        size_t sl = strcspn(p, "/");
        if (!hs_fat_segment_ok(p, sl)) return false;
        p += sl;
        if (*p == '/') p++;
    }
    int w = snprintf(out, n, "%s/www%s", s->base, strcmp(np, "/") ? np : "");
    return w > 0 && (size_t)w < n - 16;     // room for "/index.html" and ".gz"
}

// Whether GET would find something for np under www/ (file, .gz sibling, or folder index);
// used to answer 405 instead of 404 for other methods.
static bool www_exists(const hs_snapshot_t *s, const char *np)
{
    char vp[HS_VPATH_MAX + 32];
    if (!www_vpath(s, np, vp, sizeof(vp))) return false;
    hs_stat_t st;
    if (hs_fs_stat(vp, &st) != HS_OK) {
        strcat(vp, ".gz");
        return is_file(vp, NULL);
    }
    if (!st.is_dir) return true;
    strcat(vp, "/index.html");
    if (is_file(vp, NULL)) return true;
    strcat(vp, ".gz");
    return is_file(vp, NULL);
}

// GET/HEAD fallback to <profile>/www. A folder serves index.html, or 301 to "<path>/" when the
// request had no trailing slash (the original query is kept; a request target containing
// control characters or too long for the Location buffer gets no redirect). A "/file/" with
// a trailing slash is not found. The ".gz" sibling is preferred when the client accepts gzip;
// Vary is sent whenever a sibling exists, so caches keep both variants (RFC 9110 section 12.5.5).
// If only the .gz exists and gzip is refused, 406. Content-Type always follows the
// uncompressed name.
static www_t serve_www(const hs_snapshot_t *s, const hs_request_t *req, const char *np, bool trailing,
                       hs_response_t *r)
{
    char vp[HS_VPATH_MAX + 32];
    if (!www_vpath(s, np, vp, sizeof(vp))) return WWW_NONE;
    hs_stat_t st;
    int e = hs_fs_stat(vp, &st);
    if (e == HS_OK && st.is_dir) {
        if (!trailing && strcmp(np, "/")) {
            // Directory without a trailing slash: redirect so relative links resolve.
            size_t pl = hs_split_target(req->uri);
            if (pl + 2 + strlen(req->uri + pl) > sizeof(r->location)) return WWW_NONE;
            for (const char *c = req->uri; *c; c++) {
                if ((unsigned char)*c < 0x20 || *c == 0x7f) return WWW_NONE;
            }
            snprintf(r->location, sizeof(r->location), "%.*s/%s", (int)pl, req->uri, req->uri + pl);
            set_text(r, 301);
            r->body = "";
            r->body_len = 0;
            return WWW_REPLIED;
        }
        strcat(vp, "/index.html");
    } else if (e == HS_OK && trailing) {
        return WWW_NONE;                      // "/file.html/"
    }
    uint64_t size = 0, gz_size = 0;
    bool plain = is_file(vp, &size);
    char gz[sizeof(vp) + 4];
    snprintf(gz, sizeof(gz), "%s.gz", vp);
    bool has_gz = is_file(gz, &gz_size);
    bool accept = hs_accepts_gzip(req->accept_encoding);
    const char *open_path = NULL;
    if (has_gz && accept) {
        open_path = gz;
        r->gzip = true;
    } else if (plain) {
        open_path = vp;
    } else if (has_gz) {
        set_text(r, 406);
        r->vary = true;
        return WWW_REPLIED;
    } else {
        return WWW_NONE;
    }
    uint64_t len = 0;
    if (hs_fs_open(open_path, &r->file, &len) != HS_OK) {
        r->gzip = false;
        return WWW_NONE;
    }
    snprintf(r->file_path, sizeof(r->file_path), "%s", open_path);
    r->status = 200;
    r->vary = has_gz;
    r->content_type = hs_mime_type(vp);
    r->body_kind = HS_BODY_FILE;
    r->body_len = len;
    return WWW_SERVED;
}

// Takes ownership of the snapshot reference (released by hs_response_free()), also on errors.
// Order: unsupported method 501, no profile 503, bad path 400, routes in order, then the www/
// fallback for GET/HEAD, then 405 (with Allow listing the methods of matching routes, plus
// GET/HEAD when www/ has the path) or 404. A missing body_file gives 500 but keeps delay_ms.
void hs_decide(hs_snapshot_t *snap, const hs_request_t *req, hs_response_t *r)
{
    memset(r, 0, sizeof(*r));
    r->snap = snap;
    unsigned m = hs_method_bit(req->method);
    r->head = m == HS_M_HEAD;
    if (!m) { set_text(r, 501); return; }
    if (!snap || !snap->base[0]) { set_text(r, 503); return; }
    char np[HS_PATH_MAX + 1];
    bool trailing = false;
    size_t pl = hs_split_target(req->uri);
    if (hs_path_normalize(req->uri, pl, np, sizeof(np), &trailing) != HS_OK) { set_text(r, 400); return; }

    // allowed: every method some route for this path answers (for 405 Allow); a GET route
    // implies HEAD (RFC 9110 section 9.3.2).
    unsigned allowed = 0;
    const hs_route_t *match = NULL;
    // First the method itself (or "*"); a HEAD with no HEAD route then takes the first GET route.
    const hs_route_t *get_for_head = NULL;
    for (int i = 0; i < snap->count; i++) {
        const hs_route_t *rt = &snap->routes[i];
        if (!path_matches(rt, np)) continue;
        allowed |= rt->methods | ((rt->methods & HS_M_GET) ? HS_M_HEAD : 0);
        if (!match && (rt->methods & m)) match = rt;
        if (!get_for_head && m == HS_M_HEAD && (rt->methods & HS_M_GET)) get_for_head = rt;
    }
    if (!match) match = get_for_head;
    if (match) {
        r->route = match;
        r->status = match->status;
        r->delay_ms = match->delay_ms;
        r->content_type = match->content_type;
        if (match->body_file) {
            uint64_t len = 0;
            if (hs_fs_open(match->body_file, &r->file, &len) != HS_OK) {
                hs_log(1, "route %s %s: body_file %s cannot be opened", match->method_str, match->path_str,
                       match->body_file);
                set_text(r, 500);
                r->delay_ms = match->delay_ms;
                return;
            }
            snprintf(r->file_path, sizeof(r->file_path), "%s", match->body_file);
            r->body_kind = HS_BODY_FILE;
            r->body_len = len;
            if (!r->content_type) r->content_type = hs_mime_type(match->body_file);
        } else if (match->body) {
            r->body_kind = HS_BODY_INLINE;
            r->body = match->body;
            r->body_len = match->body_len;
            if (!r->content_type) r->content_type = "text/plain; charset=utf-8";
        }
        return;
    }
    if (m & (HS_M_GET | HS_M_HEAD)) {
        if (serve_www(snap, req, np, trailing, r) != WWW_NONE) return;
    } else if (www_exists(snap, np)) {
        allowed |= HS_M_GET | HS_M_HEAD;
    }
    if (allowed) {
        set_text(r, 405);
        r->allow = allowed;
    } else {
        set_text(r, 404);
    }
}

// Closes the body file and drops the snapshot reference. Does not free r itself.
void hs_response_free(hs_response_t *r)
{
    if (r->file) hs_fs_close(r->file);
    r->file = NULL;
    hs_snapshot_unref(r->snap);
    r->snap = NULL;
}

// Bounded append buffer for the response head; overflow is sticky.
typedef struct {
    char *buf;
    size_t n, len;
    bool overflow;
} out_t;

static void put(out_t *o, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void put(out_t *o, const char *fmt, ...)
{
    if (o->overflow) return;
    va_list ap;
    va_start(ap, fmt);
    int w = vsnprintf(o->buf + o->len, o->n - o->len, fmt, ap);
    va_end(ap);
    if (w < 0 || (size_t)w >= o->n - o->len) o->overflow = true;
    else o->len += (size_t)w;
}

// HTTP/1.1 status line and fields (RFC 9112 section 4, RFC 9110). Content-Length is always
// sent when a body is allowed, also for HEAD (the length GET would send, RFC 9110 section
// 9.3.2), so connections can be kept alive. A route's own headers are added only when the
// route's status is being sent (not when its body_file failed and a 500 replaced it).
int hs_format_head(const hs_response_t *r, char *buf, size_t n)
{
    out_t o = {buf, n, 0, false};
    put(&o, "HTTP/1.1 %d %s\r\n", r->status, hs_reason(r->status));
    bool body_allowed = !no_body_status(r->status);
    if (body_allowed && r->content_type && r->body_kind != HS_BODY_NONE) put(&o, "Content-Type: %s\r\n", r->content_type);
    if (body_allowed) put(&o, "Content-Length: %" PRIu64 "\r\n", r->body_len);
    if (r->gzip) put(&o, "Content-Encoding: gzip\r\n");
    if (r->vary) put(&o, "Vary: Accept-Encoding\r\n");
    if (r->allow) {
        char allow[64];
        hs_allow_string(r->allow, allow, sizeof(allow));
        put(&o, "Allow: %s\r\n", allow);
    }
    if (r->location[0]) put(&o, "Location: %s\r\n", r->location);
    if (r->route && r->status == r->route->status) {
        for (int i = 0; i < r->route->header_count; i++) {
            put(&o, "%s: %s\r\n", r->route->headers[i].name, r->route->headers[i].value);
        }
    }
    if (r->close) put(&o, "Connection: close\r\n");
    put(&o, "\r\n");
    return o.overflow ? -1 : (int)o.len;
}

// Sends head and body. Returns bytes of body sent, or -1 on a send/read failure.
static int64_t send_response(hs_response_t *r, const hs_sink_t *sink)
{
    size_t cap = 0;
    char *buf = hs_buf_alloc(HS_CHUNK, &cap);
    if (!buf) return -1;
    int64_t sent = 0;
    int hl = hs_format_head(r, buf, cap);
    if (hl < 0 || sink->send(sink->ctx, buf, (size_t)hl) < 0) {
        sent = -1;
    } else if (!r->head && !no_body_status(r->status)) {
        if (r->body_kind == HS_BODY_INLINE || r->body_kind == HS_BODY_TEXT) {
            if (r->body_len && sink->send(sink->ctx, r->body, (size_t)r->body_len) < 0) sent = -1;
            else sent = (int64_t)r->body_len;
        } else if (r->body_kind == HS_BODY_FILE) {
            uint64_t left = r->body_len;
            while (left) {
                size_t want = left < cap ? (size_t)left : cap;
                long got = hs_fs_read(r->file, buf, want);
                // A file that shrank under us cannot honour Content-Length: abort.
                if (got <= 0 || sink->send(sink->ctx, buf, (size_t)got) < 0) { sent = -1; break; }
                left -= (uint64_t)got;
                sent += got;
            }
        }
    }
    hs_buf_free(buf);
    return sent;
}

// hs_response_t is ~1.4 KB: it lives on the heap (PSRAM), not on the listener/worker stacks.
// Card missing: 503 for every request (INTEGRATION.md 7.8).
int hs_serve(const hs_request_t *req, const hs_sink_t *sink, bool *close_conn)
{
    hs_response_t *r = hs_calloc(1, sizeof(*r));
    if (!r) {
        if (close_conn) *close_conn = true;
        return -1;
    }
    hs_snapshot_t *snap = hs_acquire();
    if (!hs_card_ok()) {
        r->snap = snap;
        set_text(r, 503);
        r->head = !strcmp(req->method, "HEAD");
    } else {
        hs_decide(snap, req, r);
    }
    if (r->delay_ms && sink->sleep_ms) sink->sleep_ms(sink->ctx, r->delay_ms);
    int64_t sent = send_response(r, sink);
    hs_count_response(r, r->status, sent > 0 ? (uint64_t)sent : 0);
    if (close_conn) *close_conn = r->close || sent < 0;
    hs_response_free(r);
    hs_free(r);
    return sent < 0 ? -1 : 0;
}

// For refusals the device layer makes before routing (400, 413, 503); no snapshot involved.
int hs_serve_status(int status, bool close, const hs_sink_t *sink)
{
    hs_response_t *r = hs_calloc(1, sizeof(*r));
    if (!r) return -1;
    set_text(r, status);
    r->close = close;
    int64_t sent = send_response(r, sink);
    hs_count_response(r, status, sent > 0 ? (uint64_t)sent : 0);
    hs_free(r);
    return sent < 0 ? -1 : 0;
}

// ---- "test a route" (web / MCP): no socket, no counters, no delay ----

// Text that can go into a JSON string as is (TAB, CR, LF allowed). UTF-8 bytes >= 0x80 pass.
static bool printable(const char *p, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)p[i];
        if ((c < 0x20 && c != '\n' && c != '\r' && c != '\t') || c == 0x7f) return false;
    }
    return true;
}

// Standard base64 (RFC 4648 section 4) with padding, NUL terminated, hs_malloc'd (caller frees).
static char *base64(const unsigned char *p, size_t n)
{
    static const char t[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    char *o = hs_malloc((n + 2) / 3 * 4 + 1), *q = o;
    if (!o) return NULL;
    for (size_t i = 0; i < n; i += 3) {
        uint32_t v = (uint32_t)p[i] << 16 | (i + 1 < n ? (uint32_t)p[i + 1] << 8 : 0) | (i + 2 < n ? p[i + 2] : 0);
        *q++ = t[v >> 18 & 63];
        *q++ = t[v >> 12 & 63];
        *q++ = i + 1 < n ? t[v >> 6 & 63] : '=';
        *q++ = i + 2 < n ? t[v & 63] : '=';
    }
    *q = 0;
    return o;
}

// Builds the response exactly as hs_serve() would, then turns the formatted head back into a
// headers object (by splitting "Name: value" lines) so the result matches the wire. The body
// preview is capped at max_body (at most 64 KB) and at the transfer buffer size; gzip or
// binary bodies are returned as base64. Not counted, and delay_ms is reported but not waited.
cJSON *http_sim_test_request(const char *method, const char *uri, const char *accept_encoding, size_t max_body)
{
    cJSON *o = cJSON_CreateObject();
    if (!o) return NULL;
    if (!method || !uri || strlen(uri) > HS_URI_MAX) {
        cJSON_AddStringToObject(o, "error", "method and a uri of at most 1024 bytes are required");
        return o;
    }
    if (max_body > 65536) max_body = 65536;
    hs_request_t req = {method, uri, accept_encoding};
    hs_response_t r;
    hs_snapshot_t *snap = hs_acquire();
    if (!hs_card_ok()) {
        memset(&r, 0, sizeof(r));
        r.snap = snap;
        set_text(&r, 503);
    } else {
        hs_decide(snap, &req, &r);
    }
    size_t cap = 0;
    char *buf = hs_buf_alloc(HS_CHUNK, &cap);
    int hl = buf ? hs_format_head(&r, buf, cap) : -1;
    if (hl > 0) {
        buf[hl] = 0;
        char *line = buf, *eol = strstr(line, "\r\n");
        cJSON_AddNumberToObject(o, "status", r.status);
        cJSON_AddStringToObject(o, "reason", hs_reason(r.status));
        cJSON *h = cJSON_AddObjectToObject(o, "headers");
        for (line = eol + 2; (eol = strstr(line, "\r\n")) && eol != line; line = eol + 2) {
            *eol = 0;
            char *colon = strchr(line, ':');
            if (colon) { *colon = 0; cJSON_AddStringToObject(h, line, colon + 2); }
        }
        if (r.route) cJSON_AddNumberToObject(o, "route_index", (double)(r.route - snap->routes));
        if (r.file_path[0]) cJSON_AddStringToObject(o, "file", r.file_path);
        if (r.delay_ms) cJSON_AddNumberToObject(o, "delay_ms", r.delay_ms);
        cJSON_AddNumberToObject(o, "body_length", (double)r.body_len);
        size_t want = r.head || no_body_status(r.status) ? 0 : (size_t)(r.body_len < max_body ? r.body_len : max_body);
        if (want > cap) want = cap;
        size_t got = 0;
        if (want && (r.body_kind == HS_BODY_INLINE || r.body_kind == HS_BODY_TEXT)) {
            memcpy(buf, r.body, want);
            got = want;
        } else if (want && r.body_kind == HS_BODY_FILE) {
            while (got < want) {
                long n = hs_fs_read(r.file, buf + got, want - got);
                if (n <= 0) break;
                got += (size_t)n;
            }
        }
        if (!r.gzip && printable(buf, got)) {
            cJSON_AddItemToObject(o, "body", cJSON_CreateString(""));
            char *s = hs_malloc(got + 1);
            if (s) {
                memcpy(s, buf, got);
                s[got] = 0;
                cJSON_ReplaceItemInObject(o, "body", cJSON_CreateString(s));
                hs_free(s);
            }
        } else {
            char *b = base64((unsigned char *)buf, got);
            cJSON_AddStringToObject(o, "body_base64", b ? b : "");
            hs_free(b);
        }
        cJSON_AddBoolToObject(o, "body_truncated", got < r.body_len && !r.head && !no_body_status(r.status));
    } else {
        cJSON_AddStringToObject(o, "error", "out of memory");
    }
    hs_buf_free(buf);
    hs_response_free(&r);
    return o;
}

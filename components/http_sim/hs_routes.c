// routes.json: parser, validator (messages carry the JSON path) and snapshot compiler.
//
// Validation runs on the cJSON tree and stops at the first problem, writing a message that
// names its place ("routes[3].headers[\"X-A\"]: ..."). A validated array is then compiled into
// an immutable hs_snapshot_t: every string is copied with hs_malloc (PSRAM on the device), so
// the snapshot does not depend on the cJSON document and can be shared by request workers.
// Snapshots are reference counted with C11 atomics: no mutex is needed to hold or release one;
// the last hs_snapshot_unref() frees it. hs_core.c owns the "current snapshot" pointer.
// Nothing here touches the card or NVS; safe from any task.
#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include "hs_core.h"

// Every field a route object may have; anything else is an error, so a save never drops data.
static const char *const s_fields[] = {
    "name", "method", "path", "status", "headers", "body", "body_file", "content_type", "delay_ms",
};
// Framing headers the simulator writes itself.
// RFC 9112 section 6 and RFC 9110 section 7.6.1 (hop-by-hop / connection-specific fields).
static const char *const s_managed[] = {
    "Content-Length", "Transfer-Encoding", "Connection", "Keep-Alive", "Upgrade", "Trailer", "TE",
};

// Formats the error message into err (if given) and returns HS_ERR_INVALID.
static int fail(char *err, size_t n, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
static int fail(char *err, size_t n, const char *fmt, ...)
{
    if (err && n) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(err, n, fmt, ap);
        va_end(ap);
    }
    return HS_ERR_INVALID;
}

// A JSON number that is an integer in [min, max] (cJSON stores numbers as double).
static bool is_int(const cJSON *v, long min, long max)
{
    if (!cJSON_IsNumber(v)) return false;
    double d = v->valuedouble;
    return d >= (double)min && d <= (double)max && d == (double)(long)d;
}

// Control characters other than TAB (RFC 9110 section 5.5 allows HTAB in field values).
static bool has_ctl(const char *s)
{
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        if ((*p < 0x20 && *p != '\t') || *p == 0x7f) return true;
    }
    return false;
}

// tchar of RFC 9110 section 5.6.2: a header name must be a token.
static bool token_char(unsigned char c)
{
    return isalnum(c) || (c && strchr("!#$%&'*+-.^_`|~", c));
}

// Route path: "/exact" or "/prefix/*". Fills the normalised form.
static int route_path(const char *s, char *out, size_t n, bool *prefix)
{
    size_t len = strlen(s);
    *prefix = len >= 2 && s[len - 2] == '/' && s[len - 1] == '*';
    if (*prefix) len -= 1;                       // keep the slash: "/api/" or "/"
    if (memchr(s, '*', len)) return HS_ERR_INVALID;
    if (hs_path_normalize(s, len, out, n, NULL) != HS_OK) return HS_ERR_INVALID;
    if (*prefix && !strcmp(out, "/")) out[0] = 0;   // "/*" matches everything
    return HS_OK;
}

// Order of checks: field names (unknown / duplicate; cJSON keeps duplicates as separate
// children), then each field. The duplicate scans are O(n^2) but n is tiny (9 fields,
// 16 headers). The header size estimate counts "name: value\r\n" so all headers of a route
// fit the response head buffer.
int hs_route_validate(const cJSON *r, int idx, char *err, size_t n)
{
    char where[24];
    snprintf(where, sizeof(where), "routes[%d]", idx);
    if (!cJSON_IsObject(r)) return fail(err, n, "%s: must be an object", where);
    for (const cJSON *f = r->child; f; f = f->next) {
        size_t i = 0;
        while (i < sizeof(s_fields) / sizeof(*s_fields) && strcmp(f->string, s_fields[i])) i++;
        if (i == sizeof(s_fields) / sizeof(*s_fields)) {
            return fail(err, n, "%s: unknown field \"%s\" (allowed: name, method, path, status, headers, "
                        "body, body_file, content_type, delay_ms)", where, f->string);
        }
        for (const cJSON *g = r->child; g != f; g = g->next) {
            if (!strcmp(g->string, f->string)) return fail(err, n, "%s: duplicate field \"%s\"", where, f->string);
        }
    }
    const cJSON *name = cJSON_GetObjectItemCaseSensitive(r, "name");
    if (name && (!cJSON_IsString(name) || !*name->valuestring || strlen(name->valuestring) > HS_NAME_MAX ||
                 has_ctl(name->valuestring))) {
        return fail(err, n, "%s.name: must be a string of 1 to %d characters", where, HS_NAME_MAX);
    }
    const cJSON *method = cJSON_GetObjectItemCaseSensitive(r, "method");
    if (!method) return fail(err, n, "%s.method: missing (use \"*\" for any method)", where);
    if (!cJSON_IsString(method) || (strcmp(method->valuestring, "*") && !hs_method_bit(method->valuestring))) {
        return fail(err, n, "%s.method: must be one of GET, HEAD, POST, PUT, PATCH, DELETE, OPTIONS or \"*\"", where);
    }
    const cJSON *path = cJSON_GetObjectItemCaseSensitive(r, "path");
    if (!path) return fail(err, n, "%s.path: missing", where);
    if (!cJSON_IsString(path) || path->valuestring[0] != '/') {
        return fail(err, n, "%s.path: must be a string starting with '/'", where);
    }
    char norm[HS_PATH_MAX + 1];
    bool prefix;
    if (strlen(path->valuestring) > HS_PATH_MAX) return fail(err, n, "%s.path: is too long (max %d bytes)", where, HS_PATH_MAX);
    if (route_path(path->valuestring, norm, sizeof(norm), &prefix) != HS_OK) {
        return fail(err, n, "%s.path: invalid path (\"..\", backslash, control character, encoded '/', "
                    "bad %%-escape, or '*' other than a final \"/*\")", where);
    }
    const cJSON *status = cJSON_GetObjectItemCaseSensitive(r, "status");
    if (status && !is_int(status, 200, 599)) return fail(err, n, "%s.status: must be an integer from 200 to 599", where);
    int st = status ? status->valueint : 200;
    const cJSON *headers = cJSON_GetObjectItemCaseSensitive(r, "headers");
    if (headers) {
        if (!cJSON_IsObject(headers)) return fail(err, n, "%s.headers: must be an object of name: value strings", where);
        int count = 0;
        size_t total = 0;
        for (const cJSON *h = headers->child; h; h = h->next) {
            const char *hn = h->string;
            if (++count > HS_MAX_HEADERS) return fail(err, n, "%s.headers: too many headers (max %d)", where, HS_MAX_HEADERS);
            size_t hl = strlen(hn);
            bool ok = hl > 0 && hl <= HS_HEADER_NAME_MAX;
            for (size_t i = 0; ok && i < hl; i++) ok = token_char((unsigned char)hn[i]);
            if (!ok) return fail(err, n, "%s.headers[\"%.64s\"]: invalid header name", where, hn);
            for (size_t i = 0; i < sizeof(s_managed) / sizeof(*s_managed); i++) {
                if (!strcasecmp(hn, s_managed[i])) return fail(err, n, "%s.headers[\"%s\"]: is set by the simulator", where, hn);
            }
            if (!strcasecmp(hn, "Content-Type")) return fail(err, n, "%s.headers[\"%s\"]: use the content_type field", where, hn);
            for (const cJSON *g = headers->child; g != h; g = g->next) {
                if (!strcasecmp(g->string, hn)) return fail(err, n, "%s.headers[\"%s\"]: duplicate header name", where, hn);
            }
            if (!cJSON_IsString(h)) return fail(err, n, "%s.headers[\"%s\"]: value must be a string", where, hn);
            if (strlen(h->valuestring) > HS_HEADER_VALUE_MAX) {
                return fail(err, n, "%s.headers[\"%s\"]: value is too long (max %d bytes)", where, hn, HS_HEADER_VALUE_MAX);
            }
            if (has_ctl(h->valuestring)) return fail(err, n, "%s.headers[\"%s\"]: value contains a control character", where, hn);
            total += hl + strlen(h->valuestring) + 4;
            if (total > HS_HEADERS_TOTAL_MAX) {
                return fail(err, n, "%s.headers: too large (max %d bytes in total)", where, HS_HEADERS_TOTAL_MAX);
            }
        }
    }
    const cJSON *body = cJSON_GetObjectItemCaseSensitive(r, "body");
    const cJSON *body_file = cJSON_GetObjectItemCaseSensitive(r, "body_file");
    if (body && body_file) return fail(err, n, "%s: body and body_file are mutually exclusive", where);
    if (body) {
        if (!cJSON_IsString(body)) return fail(err, n, "%s.body: must be a string", where);
        if (strlen(body->valuestring) > HS_INLINE_BODY_MAX) {
            return fail(err, n, "%s.body: is too long (max %d bytes; use body_file)", where, HS_INLINE_BODY_MAX);
        }
    }
    if (body_file) {
        const char *why = "must be a string";
        if (!cJSON_IsString(body_file) || hs_relpath_check(body_file->valuestring, &why) != HS_OK) {
            return fail(err, n, "%s.body_file: %s", where, why);
        }
    }
    if ((body || body_file) && (st == 204 || st == 205 || st == 304)) {
        return fail(err, n, "%s: status %d does not allow a body", where, st);
    }
    const cJSON *ct = cJSON_GetObjectItemCaseSensitive(r, "content_type");
    if (ct && (!cJSON_IsString(ct) || !*ct->valuestring || strlen(ct->valuestring) > HS_CONTENT_TYPE_MAX ||
               has_ctl(ct->valuestring))) {
        return fail(err, n, "%s.content_type: must be a string of 1 to %d characters", where, HS_CONTENT_TYPE_MAX);
    }
    const cJSON *delay = cJSON_GetObjectItemCaseSensitive(r, "delay_ms");
    if (delay && !is_int(delay, 0, HS_DELAY_MAX_MS)) {
        return fail(err, n, "%s.delay_ms: must be an integer from 0 to %d", where, HS_DELAY_MAX_MS);
    }
    return HS_OK;
}

// Both routes must already be validated (fields are dereferenced without checks).
bool hs_route_same(const cJSON *a, const cJSON *b)
{
    const char *ma = cJSON_GetObjectItemCaseSensitive(a, "method")->valuestring;
    const char *mb = cJSON_GetObjectItemCaseSensitive(b, "method")->valuestring;
    if (strcmp(ma, mb)) return false;
    char pa[HS_PATH_MAX + 1], pb[HS_PATH_MAX + 1];
    bool xa, xb;
    route_path(cJSON_GetObjectItemCaseSensitive(a, "path")->valuestring, pa, sizeof(pa), &xa);
    route_path(cJSON_GetObjectItemCaseSensitive(b, "path")->valuestring, pb, sizeof(pb), &xb);
    return xa == xb && !strcmp(pa, pb);
}

// Also rejects duplicate (method, normalised path) pairs: O(n^2) over at most HS_MAX_ROUTES.
const cJSON *hs_routes_validate(const cJSON *doc, char *err, size_t n)
{
    const cJSON *routes = doc;
    if (cJSON_IsObject(doc)) {
        for (const cJSON *f = doc->child; f; f = f->next) {
            if (strcmp(f->string, "routes")) {
                fail(err, n, "unknown top-level field \"%s\" (expected \"routes\")", f->string);
                return NULL;
            }
        }
        routes = cJSON_GetObjectItemCaseSensitive(doc, "routes");
        if (!routes) { fail(err, n, "missing \"routes\" array"); return NULL; }
    }
    if (!cJSON_IsArray(routes)) {
        fail(err, n, "routes: must be an array");
        return NULL;
    }
    int idx = 0;
    for (const cJSON *r = routes->child; r; r = r->next, idx++) {
        if (idx >= HS_MAX_ROUTES) { fail(err, n, "routes: too many routes (max %d)", HS_MAX_ROUTES); return NULL; }
        if (hs_route_validate(r, idx, err, n) != HS_OK) return NULL;
        int j = 0;
        for (const cJSON *p = routes->child; p != r; p = p->next, j++) {
            if (hs_route_same(p, r)) {
                fail(err, n, "routes[%d]: same method and path as routes[%d]", idx, j);
                return NULL;
            }
        }
    }
    return routes;
}

// Nesting depth outside strings (cJSON parses recursively; keep it shallow for small stacks).
static int json_depth(const char *t, size_t len, int *line, int *col)
{
    int depth = 0, max = 0;
    bool str = false, esc = false;
    *line = 1;
    *col = 0;
    for (size_t i = 0; i < len; i++) {
        char c = t[i];
        if (c == '\n') { (*line)++; *col = 0; } else (*col)++;
        if (str) {
            if (esc) esc = false;
            else if (c == '\\') esc = true;
            else if (c == '"') str = false;
        } else if (c == '"') {
            str = true;
        } else if (c == '[' || c == '{') {
            if (++depth > max) max = depth;
            if (max > HS_JSON_DEPTH_MAX) return max;
        } else if (c == ']' || c == '}') {
            depth--;
        }
    }
    return max;
}

// json_depth() runs first so a deeply nested file is refused before cJSON's recursive parser
// could overflow a small task stack. Line/column of a syntax error come from cJSON's error
// position (return_parse_end). require_null_terminated is false because text is length bound,
// so trailing data is checked here by hand.
cJSON *hs_routes_parse(const char *text, size_t len, char *err, size_t n)
{
    int dl, dc;
    if (json_depth(text, len, &dl, &dc) > HS_JSON_DEPTH_MAX) {
        fail(err, n, "JSON nested too deeply at line %d, column %d (max %d levels)", dl, dc, HS_JSON_DEPTH_MAX);
        return NULL;
    }
    const char *end = NULL;
    cJSON *doc = cJSON_ParseWithLengthOpts(text, len, &end, false);
    if (!doc) {
        int line = 1, col = 1;
        if (end && end >= text && end <= text + len) {
            for (const char *p = text; p < end; p++) {
                if (*p == '\n') { line++; col = 1; } else col++;
            }
        }
        fail(err, n, "JSON syntax error at line %d, column %d", line, col);
        return NULL;
    }
    // Anything but whitespace after the document is an error too.
    while (end && end < text + len && isspace((unsigned char)*end)) end++;
    if (end && end < text + len && *end) {
        int line = 1, col = 1;
        for (const char *p = text; p < end; p++) {
            if (*p == '\n') { line++; col = 1; } else col++;
        }
        cJSON_Delete(doc);
        fail(err, n, "JSON syntax error at line %d, column %d (data after the document)", line, col);
        return NULL;
    }
    if (!hs_routes_validate(doc, err, n)) {
        cJSON_Delete(doc);
        return NULL;
    }
    return doc;
}

// ---- snapshots ----

// strdup into hs_malloc memory (PSRAM on the device). NULL in, NULL out.
static char *dup_str(const char *s)
{
    if (!s) return NULL;
    size_t n = strlen(s) + 1;
    char *d = hs_malloc(n);
    if (d) memcpy(d, s, n);
    return d;
}

// Frees a route's strings (not the route itself, which lives in the snapshot's array).
static void route_free(hs_route_t *r)
{
    hs_free(r->name);
    hs_free(r->method_str);
    hs_free(r->path_str);
    hs_free(r->path);
    for (int i = 0; i < r->header_count; i++) {
        hs_free(r->headers[i].name);
        hs_free(r->headers[i].value);
    }
    hs_free(r->headers);
    hs_free(r->content_type);
    hs_free(r->body);
    hs_free(r->body_file);
}

// Also used for half-built snapshots: route_free() tolerates NULL fields.
static void snapshot_free(hs_snapshot_t *s)
{
    for (int i = 0; s->routes && i < s->count; i++) route_free(&s->routes[i]);
    hs_free(s->routes);
    hs_free(s);
}

// The string value of r[key], or NULL if absent or not a string.
static const char *str_of(const cJSON *r, const char *key)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(r, key);
    return cJSON_IsString(v) ? v->valuestring : NULL;
}

// Copies one validated route object into o. body_file is made absolute: base + "/" + rel
// ("/http/<profile>/data/x.bin"). Returns false on out of memory; the caller frees the
// partially filled route with snapshot_free(). The final expression checks that each optional
// string was copied when present (dup_str returns NULL on failure too).
static bool route_compile(hs_route_t *o, const cJSON *r, const char *base)
{
    o->name = dup_str(str_of(r, "name"));
    o->method_str = dup_str(str_of(r, "method"));
    o->methods = strcmp(o->method_str ? o->method_str : "", "*") ? hs_method_bit(o->method_str) : HS_M_ALL;
    o->path_str = dup_str(str_of(r, "path"));
    char norm[HS_PATH_MAX + 1];
    if (!o->method_str || !o->path_str || route_path(o->path_str, norm, sizeof(norm), &o->prefix) != HS_OK) return false;
    o->path = dup_str(norm);
    o->path_len = strlen(norm);
    const cJSON *st = cJSON_GetObjectItemCaseSensitive(r, "status");
    o->status = st ? st->valueint : 200;
    const cJSON *headers = cJSON_GetObjectItemCaseSensitive(r, "headers");
    int hc = cJSON_GetArraySize(headers);
    if (hc > 0) {
        o->headers = hs_calloc((size_t)hc, sizeof(*o->headers));
        if (!o->headers) return false;
        for (const cJSON *h = headers->child; h; h = h->next) {
            hs_header_t *d = &o->headers[o->header_count++];
            d->name = dup_str(h->string);
            d->value = dup_str(h->valuestring);
            if (!d->name || !d->value) return false;
        }
    }
    o->content_type = dup_str(str_of(r, "content_type"));
    const char *body = str_of(r, "body");
    if (body) {
        o->body = dup_str(body);
        o->body_len = strlen(body);
        if (!o->body) return false;
    }
    const char *bf = str_of(r, "body_file");
    if (bf) {
        size_t n = strlen(base) + 1 + strlen(bf) + 1;
        o->body_file = hs_malloc(n);
        if (!o->body_file) return false;
        snprintf(o->body_file, n, "%s/%s", base, bf);
    }
    const cJSON *delay = cJSON_GetObjectItemCaseSensitive(r, "delay_ms");
    o->delay_ms = delay ? (uint32_t)delay->valueint : 0;
    return o->path && (!o->content_type) == !str_of(r, "content_type") && (!o->name) == !str_of(r, "name");
}

// prev (may be NULL) is only read, to carry hit counters over; the caller keeps its reference.
hs_snapshot_t *hs_snapshot_build(const cJSON *routes, const char *profile, const hs_snapshot_t *prev)
{
    hs_snapshot_t *s = hs_calloc(1, sizeof(*s));
    if (!s) return NULL;
    atomic_init(&s->refs, 1);
    if (profile && *profile) {
        snprintf(s->profile, sizeof(s->profile), "%s", profile);
        snprintf(s->base, sizeof(s->base), HS_HTTP_ROOT "/%s", profile);
    }
    int count = routes ? cJSON_GetArraySize(routes) : 0;
    if (count > 0) {
        s->routes = hs_calloc((size_t)count, sizeof(*s->routes));
        if (!s->routes) { hs_free(s); return NULL; }
        for (const cJSON *r = routes->child; r; r = r->next) {
            hs_route_t *o = &s->routes[s->count++];
            atomic_init(&o->hits, 0);
            if (!route_compile(o, r, s->base)) { snapshot_free(s); return NULL; }
            // Keep the hit counter of the same route (method + path) across reloads and edits.
            for (int i = 0; prev && i < prev->count; i++) {
                const hs_route_t *p = &prev->routes[i];
                if (!strcmp(p->method_str, o->method_str) && !strcmp(p->path_str, o->path_str)) {
                    atomic_store(&o->hits, atomic_load(&((hs_route_t *)p)->hits));
                    break;
                }
            }
        }
    }
    return s;
}

void hs_snapshot_ref(hs_snapshot_t *s)
{
    if (s) atomic_fetch_add(&s->refs, 1);
}

// Thread safe; whoever drops the count from 1 to 0 frees the snapshot.
void hs_snapshot_unref(hs_snapshot_t *s)
{
    if (s && atomic_fetch_sub(&s->refs, 1) == 1) snapshot_free(s);
}

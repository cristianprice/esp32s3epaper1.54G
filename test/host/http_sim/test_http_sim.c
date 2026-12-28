// Host tests for components/http_sim (built with ASan/UBSan by the Makefile).
//
// Run: `make test` in this directory, i.e. test_http_sim <fixtures dir> <TLS output dir>.
// The core runs on its POSIX port (port_posix.c / hs_port_posix.h): the "SD card" is a mkdtemp
// directory under /tmp, the clock and key/value store are fakes the tests control, and responses
// are written into an in-memory fake connection instead of a socket. Covered: path normalization and
// helpers, routes.json validation fixtures, route matching, www/ static files, send failures,
// snapshot swaps, live edits/save/conflict, profiles and card removal, late card insertion, and
// (test_tls.c, or the SKIPPED stub) TLS. Set HS_VERBOSE=1 for the core's log output.
// Checks are non-fatal; the exit code is 1 if any failed.
#define _GNU_SOURCE
#include <dirent.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "hs_core.h"
#include "hs_port_posix.h"

static int s_checks, s_failures;   // CHECK totals (test_tls.c adds via hs_test_checks)
static char s_root[256];           // temporary directory standing in for the SD card
static const char *s_fixtures = "fixtures";

#define CHECK(cond, ...) do { \
    s_checks++; \
    if (!(cond)) { \
        s_failures++; \
        fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
        fprintf(stderr, __VA_ARGS__); \
        fputc('\n', stderr); \
    } \
} while (0)
#define CHECK_STR(a, b) do { const char *_a = (a), *_b = (b); \
    CHECK(_a && _b && !strcmp(_a, _b), "got \"%s\", want \"%s\"", _a ? _a : "(null)", _b ? _b : "(null)"); } while (0)
#define CHECK_INT(a, b) do { long long _a = (a), _b = (b); CHECK(_a == _b, "got %lld, want %lld", _a, _b); } while (0)

// ---- files under the fake card ----

// mkdir -p for a path relative to the card root.
static void mkdirs(const char *rel)
{
    char p[512];
    snprintf(p, sizeof(p), "%s/%s", s_root, rel);
    for (char *c = p + strlen(s_root) + 1; *c; c++) {
        if (*c == '/') { *c = 0; mkdir(p, 0755); *c = '/'; }
    }
    mkdir(p, 0755);
}

// Writes a file on the card (creating parent dirs); exits with status 2 on failure.
static void put_file(const char *rel, const void *data, size_t len)
{
    char p[512];
    snprintf(p, sizeof(p), "%s/%s", s_root, rel);
    char d[512];
    snprintf(d, sizeof(d), "%s", rel);
    char *slash = strrchr(d, '/');
    if (slash) { *slash = 0; mkdirs(d); }
    FILE *f = fopen(p, "wb");
    if (!f) { perror(p); exit(2); }
    fwrite(data, 1, len, f);
    fclose(f);
}

static void put_text(const char *rel, const char *text)
{
    put_file(rel, text, strlen(text));
}

// Reads a whole file into a NUL-terminated malloc'd buffer (caller frees); NULL if missing.
static char *read_file(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *b = malloc((size_t)n + 1);
    size_t got = fread(b, 1, (size_t)n, f);
    fclose(f);
    b[got] = 0;
    if (len) *len = got;
    return b;
}

static char *read_card(const char *rel, size_t *len)
{
    char p[512];
    snprintf(p, sizeof(p), "%s/%s", s_root, rel);
    return read_file(p, len);
}

static bool card_exists(const char *rel)
{
    char p[512];
    snprintf(p, sizeof(p), "%s/%s", s_root, rel);
    return access(p, F_OK) == 0;
}

// ---- a fake connection ----

// Sink context: accumulates everything hs_serve sends, records requested delays instead of
// sleeping, and can simulate a client that disconnects on the n-th send.
typedef struct {
    char *data;
    size_t len, cap;
    uint32_t slept;
    int fail_after;            // fail the n-th send (0 = never)
    int sends;
} conn_t;

static int conn_send(void *ctx, const void *d, size_t n)
{
    conn_t *c = ctx;
    if (c->fail_after && ++c->sends >= c->fail_after) return -1;
    if (c->len + n + 1 > c->cap) {
        c->cap = (c->len + n + 1) * 2;
        c->data = realloc(c->data, c->cap);
    }
    memcpy(c->data + c->len, d, n);
    c->len += n;
    c->data[c->len] = 0;
    return 0;
}

static void conn_sleep(void *ctx, uint32_t ms)
{
    ((conn_t *)ctx)->slept += ms;
}

// A parsed response: status code, raw head (up to and including the blank line), body view into c.data.
typedef struct {
    int status;
    char head[4096];
    const char *body;
    size_t body_len;
    uint32_t slept;
    bool close;
    conn_t c;
} resp_t;

static void resp_free(resp_t *r)
{
    free(r->c.data);
    memset(r, 0, sizeof(*r));
}

// Serves one request (ae = Accept-Encoding, may be NULL) through hs_serve into r and splits the
// output at the first CRLFCRLF into head and body; status is parsed from "HTTP/1.1 NNN".
static void request(resp_t *r, const char *method, const char *uri, const char *ae)
{
    memset(r, 0, sizeof(*r));
    hs_request_t req = {method, uri, ae};
    hs_sink_t sink = {conn_send, conn_sleep, &r->c};
    int e = hs_serve(&req, &sink, &r->close);
    CHECK_INT(e, 0);
    if (!r->c.data) return;
    char *end = strstr(r->c.data, "\r\n\r\n");
    CHECK(end != NULL, "no end of head");
    if (!end) return;
    size_t hl = (size_t)(end - r->c.data) + 4;
    snprintf(r->head, sizeof(r->head), "%.*s", (int)hl, r->c.data);
    r->body = r->c.data + hl;
    r->body_len = r->c.len - hl;
    r->status = atoi(r->c.data + 9);
    r->slept = r->c.slept;
}

// Value of a response header ("" if absent).
static const char *header(const resp_t *r, const char *name)
{
    static char v[512];
    v[0] = 0;
    char key[80];
    snprintf(key, sizeof(key), "\r\n%s: ", name);
    const char *p = strcasestr(r->head, key);
    if (!p) return v;
    p += strlen(key);
    size_t n = strcspn(p, "\r");
    snprintf(v, sizeof(v), "%.*s", (int)n, p);
    return v;
}

static bool has_header(const resp_t *r, const char *name)
{
    char key[80];
    snprintf(key, sizeof(key), "\r\n%s: ", name);
    return strcasestr(r->head, key) != NULL;
}

// Moves the fake clock past the core's card poll interval, so the next request re-checks the card.
static void next_poll(void)
{
    hs_posix_advance_ms(HS_POLL_INTERVAL_MS + 1);
}

// Rewrites a file so its size and mtime both change (FAT keeps mtime in 2 s steps).
static void touch_back(const char *rel, int seconds)
{
    char p[512];
    snprintf(p, sizeof(p), "%s/%s", s_root, rel);
    struct stat st;
    stat(p, &st);
    char cmd[700];
    snprintf(cmd, sizeof(cmd), "touch -d @%ld '%s'", (long)st.st_mtime - seconds, p);
    if (system(cmd) != 0) fprintf(stderr, "touch failed\n");
}

// Restarts the core with an empty key/value store and the card present.
static void reset_core(void)
{
    hs_core_deinit();
    hs_posix_kv_clear();
    hs_posix_set_card(true);
    http_sim_init_t init = {.reserved_ports = {8080, 21}};
    CHECK_INT(hs_core_init(&init), HS_OK);
}

// ======================================================================================

// Pure helpers: target normalization (percent-decoding, dot segments, rejected traversal/control
// bytes), relative body_file paths, Accept-Encoding gzip negotiation, MIME types, profile names, Allow.
static void test_paths(void)
{
    static const struct { const char *in, *out; bool trailing; } ok[] = {
        {"/", "/", false}, {"/a//b/./c/", "/a/b/c", true}, {"/%7Euser", "/~user", false},
        {"/.", "/", false}, {"/a/.", "/a", false}, {"/x%20y", "/x y", false}, {"//", "/", false},
        {"/caf%C3%A9", "/caf\xc3\xa9", false}, {"/a/b/", "/a/b", true},
    };
    for (size_t i = 0; i < sizeof(ok) / sizeof(*ok); i++) {
        char out[HS_PATH_MAX + 1];
        bool t = false;
        int e = hs_path_normalize(ok[i].in, strlen(ok[i].in), out, sizeof(out), &t);
        CHECK(e == HS_OK, "normalize %s -> %d", ok[i].in, e);
        if (e == HS_OK) CHECK_STR(out, ok[i].out);
        CHECK(t == ok[i].trailing, "trailing for %s", ok[i].in);
    }
    static const char *const bad[] = {
        "", "a", "/a/../b", "/..", "/%2e%2e/x", "/%2E%2e/x", "/a/%2e%2e", "/a/.%2e/b", "/a\\b", "/a%5cb",
        "/a%5Cb", "/a%00b", "/a%2fb", "/a%2Fb", "/a%zz", "/a%2", "/a%", "/a\x01", "/a%0d%0aX: y", "/a%7f",
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(*bad); i++) {
        char out[HS_PATH_MAX + 1];
        CHECK(hs_path_normalize(bad[i], strlen(bad[i]), out, sizeof(out), NULL) == HS_ERR_INVALID, "accepted %s", bad[i]);
    }
    char longp[600];
    memset(longp, 'a', sizeof(longp));
    longp[0] = '/';
    char out[HS_PATH_MAX + 1];
    CHECK(hs_path_normalize(longp, 300, out, sizeof(out), NULL) == HS_ERR_INVALID, "long path accepted");
    CHECK_INT(hs_split_target("/a/b?x=1#f"), 4);

    static const char *const rel_ok[] = {"data/x.json", "a.bin", "www/index.html", "tlsx/a"};
    for (size_t i = 0; i < sizeof(rel_ok) / sizeof(*rel_ok); i++) CHECK(hs_relpath_check(rel_ok[i], NULL) == HS_OK, "%s", rel_ok[i]);
    static const char *const rel_bad[] = {"", "../x", "a/../b", "./a", "/x", "tls/key.pem", "TLS/cert.pem", "a\\b", "a/",
                                          "a//b", "con.", "a :b", "a*b"};
    for (size_t i = 0; i < sizeof(rel_bad) / sizeof(*rel_bad); i++) CHECK(hs_relpath_check(rel_bad[i], NULL) != HS_OK, "%s", rel_bad[i]);

    static const struct { const char *ae; bool yes; } gz[] = {
        {"gzip", true}, {"GZIP", true}, {"gzip;q=0", false}, {"gzip; q=0.0", false}, {"deflate, gzip;q=0.5", true},
        {"*", true}, {"*;q=0", false}, {"br", false}, {"gzip;q=0, *", false}, {"*, gzip;q=0", false},
        {"x-gzip", true}, {"", false}, {NULL, false}, {"gzip, deflate, br", true}, {"identity", false},
    };
    for (size_t i = 0; i < sizeof(gz) / sizeof(*gz); i++) CHECK(hs_accepts_gzip(gz[i].ae) == gz[i].yes, "accept-encoding %s", gz[i].ae ? gz[i].ae : "NULL");

    CHECK_STR(hs_mime_type("index.html"), "text/html; charset=utf-8");
    CHECK_STR(hs_mime_type("/a/b/APP.JS"), "text/javascript; charset=utf-8");
    CHECK_STR(hs_mime_type("logo.png"), "image/png");
    CHECK_STR(hs_mime_type("x.unknown"), "application/octet-stream");
    CHECK_STR(hs_mime_type("/a.b/noext"), "application/octet-stream");
    CHECK(hs_profile_name_ok("lab-1_x.y"), "profile ok");
    CHECK(!hs_profile_name_ok("../x") && !hs_profile_name_ok(".hidden") && !hs_profile_name_ok("a/b") &&
          !hs_profile_name_ok("") && !hs_profile_name_ok("abcdefghijabcdefghijabcdefghijabc"), "bad profile names");
    char allow[64];
    hs_allow_string(HS_M_ALL, allow, sizeof(allow));
    CHECK_STR(allow, "GET, HEAD, POST, PUT, PATCH, DELETE, OPTIONS");
}

// ---- routes.json fixtures: every invalid file must fail with exactly the .err message ----

static void test_fixtures(void)
{
    char dir[512];
    snprintf(dir, sizeof(dir), "%s/invalid", s_fixtures);
    DIR *d = opendir(dir);
    CHECK(d != NULL, "no fixtures in %s", dir);
    int n = 0;
    struct dirent *e;
    while (d && (e = readdir(d))) {
        size_t l = strlen(e->d_name);
        if (l < 6 || strcmp(e->d_name + l - 5, ".json")) continue;
        char p[1024], ep[1024];
        snprintf(p, sizeof(p), "%s/%s", dir, e->d_name);
        snprintf(ep, sizeof(ep), "%s/%.*s.err", dir, (int)(l - 5), e->d_name);
        size_t len;
        char *text = read_file(p, &len);
        char *want = read_file(ep, NULL);
        char err[256] = "";
        cJSON *doc = hs_routes_parse(text, len, err, sizeof(err));
        CHECK(doc == NULL, "%s was accepted", e->d_name);
        cJSON_Delete(doc);
        if (want) {
            want[strcspn(want, "\n")] = 0;
            CHECK(!strcmp(err, want), "%s: got \"%s\", want \"%s\"", e->d_name, err, want);
        } else {
            CHECK(0, "%s: no .err file; message is \"%s\"", e->d_name, err);
        }
        free(text);
        free(want);
        n++;
    }
    if (d) closedir(d);
    CHECK(n >= 30, "only %d invalid fixtures", n);

    snprintf(dir, sizeof(dir), "%s/valid", s_fixtures);
    d = opendir(dir);
    n = 0;
    while (d && (e = readdir(d))) {
        if (!strstr(e->d_name, ".json")) continue;
        char p[1024];
        snprintf(p, sizeof(p), "%s/%s", dir, e->d_name);
        size_t len;
        char *text = read_file(p, &len);
        char err[256] = "";
        cJSON *doc = hs_routes_parse(text, len, err, sizeof(err));
        CHECK(doc != NULL, "%s rejected: %s", e->d_name, err);
        if (doc) {
            const cJSON *routes = cJSON_IsArray(doc) ? doc : cJSON_GetObjectItem(doc, "routes");
            hs_snapshot_t *s = hs_snapshot_build(routes, "p", NULL);
            CHECK(s && s->count == cJSON_GetArraySize(routes), "%s snapshot", e->d_name);
            hs_snapshot_unref(s);
        }
        cJSON_Delete(doc);
        free(text);
        n++;
    }
    if (d) closedir(d);
    CHECK(n >= 4, "only %d valid fixtures", n);

    // Generated limits.
    cJSON *arr = cJSON_CreateArray();
    for (int i = 0; i <= HS_MAX_ROUTES; i++) {
        cJSON *r = cJSON_CreateObject();
        char p[32];
        snprintf(p, sizeof(p), "/r%d", i);
        cJSON_AddStringToObject(r, "method", "GET");
        cJSON_AddStringToObject(r, "path", p);
        cJSON_AddItemToArray(arr, r);
    }
    char err[256];
    CHECK(hs_routes_validate(arr, err, sizeof(err)) == NULL, "129 routes accepted");
    CHECK_STR(err, "routes: too many routes (max 128)");
    cJSON_DeleteItemFromArray(arr, 0);
    CHECK(hs_routes_validate(arr, err, sizeof(err)) != NULL, "128 routes rejected: %s", err);
    cJSON_Delete(arr);

    cJSON *r = cJSON_CreateObject();
    cJSON_AddStringToObject(r, "method", "GET");
    cJSON_AddStringToObject(r, "path", "/a");
    char *big = malloc(HS_INLINE_BODY_MAX + 2);
    memset(big, 'x', HS_INLINE_BODY_MAX + 1);
    big[HS_INLINE_BODY_MAX + 1] = 0;
    cJSON_AddStringToObject(r, "body", big);
    CHECK_INT(hs_route_validate(r, 7, err, sizeof(err)), HS_ERR_INVALID);
    CHECK_STR(err, "routes[7].body: is too long (max 16384 bytes; use body_file)");
    free(big);
    cJSON_DeleteItemFromObject(r, "body");
    cJSON *h = cJSON_AddObjectToObject(r, "headers");
    for (int i = 0; i <= HS_MAX_HEADERS; i++) {
        char k[16];
        snprintf(k, sizeof(k), "X-H%d", i);
        cJSON_AddStringToObject(h, k, "v");
    }
    CHECK_INT(hs_route_validate(r, 0, err, sizeof(err)), HS_ERR_INVALID);
    CHECK_STR(err, "routes[0].headers: too many headers (max 16)");
    cJSON_DeleteItemFromObject(r, "headers");
    h = cJSON_AddObjectToObject(r, "headers");
    char *longv = malloc(HS_HEADER_VALUE_MAX + 2);
    memset(longv, 'v', HS_HEADER_VALUE_MAX + 1);
    longv[HS_HEADER_VALUE_MAX + 1] = 0;
    cJSON_AddStringToObject(h, "X-Long", longv);
    free(longv);
    CHECK_INT(hs_route_validate(r, 0, err, sizeof(err)), HS_ERR_INVALID);
    CHECK_STR(err, "routes[0].headers[\"X-Long\"]: value is too long (max 1024 bytes)");
    cJSON_DeleteItemFromObject(r, "headers");
    h = cJSON_AddObjectToObject(r, "headers");
    char *v1000 = malloc(1001);
    memset(v1000, 'v', 1000);
    v1000[1000] = 0;
    for (int i = 0; i < 5; i++) {
        char k[24];
        snprintf(k, sizeof(k), "X-Big%d", i);
        cJSON_AddStringToObject(h, k, v1000);
    }
    free(v1000);
    CHECK_INT(hs_route_validate(r, 2, err, sizeof(err)), HS_ERR_INVALID);
    CHECK_STR(err, "routes[2].headers: too large (max 4096 bytes in total)");
    cJSON_Delete(r);

    // Deep nesting is refused before cJSON recurses into it.
    char deep[64];
    snprintf(deep, sizeof(deep), "{\"routes\": [[[[[[[[[1]]]]]]]]]}");
    CHECK(hs_routes_parse(deep, strlen(deep), err, sizeof(err)) == NULL, "deep accepted");
    CHECK_STR(err, "JSON nested too deeply at line 1, column 19 (max 8 levels)");
    const char *quoted = "[{\"method\":\"GET\",\"path\":\"/a\",\"body\":\"[[[[[[[[[[[[\"}]";
    cJSON *qd = hs_routes_parse(quoted, strlen(quoted), err, sizeof(err));
    CHECK(qd != NULL, "brackets in strings: %s", err);
    cJSON_Delete(qd);

    // A routes.json over the size limit is refused by the loader with a clear message.
    char *huge = malloc(HS_ROUTES_FILE_MAX + 10);
    memset(huge, ' ', HS_ROUTES_FILE_MAX + 10);
    memcpy(huge, "[]", 2);
    mkdirs("http/huge");
    put_file("http/huge/routes.json", huge, HS_ROUTES_FILE_MAX + 10);
    free(huge);
    reset_core();
    CHECK_INT(http_sim_select_profile("huge", false, err, sizeof(err)), HS_OK);
    cJSON *st = http_sim_status();
    CHECK_STR(cJSON_GetObjectItem(st, "state")->valuestring, "error");
    CHECK_STR(cJSON_GetObjectItem(st, "error")->valuestring, "routes.json: file is too large (max 262144 bytes)");
    cJSON_Delete(st);
}

// ---- a profile used by the matching, www and edit tests ----

static const char *s_lab_routes =
    "{\"routes\": [\n"
    " {\"name\": \"status\", \"method\": \"GET\", \"path\": \"/api/status\", \"body\": \"{\\\"ok\\\":true}\",\n"
    "  \"content_type\": \"application/json\", \"headers\": {\"X-Sim\": \"1\", \"Cache-Control\": \"no-store\"}},\n"
    " {\"method\": \"POST\", \"path\": \"/api/status\", \"status\": 201, \"body\": \"created\"},\n"
    " {\"method\": \"*\", \"path\": \"/any\", \"status\": 202},\n"
    " {\"method\": \"GET\", \"path\": \"/files/*\", \"body_file\": \"data/blob.bin\"},\n"
    " {\"method\": \"DELETE\", \"path\": \"/files/*\", \"status\": 204},\n"
    " {\"method\": \"GET\", \"path\": \"/missing\", \"body_file\": \"data/nope.bin\"},\n"
    " {\"method\": \"PUT\", \"path\": \"/page.html\", \"body\": \"put\"},\n"
    " {\"method\": \"GET\", \"path\": \"/slow\", \"delay_ms\": 1500, \"body\": \"slow\"},\n"
    " {\"method\": \"GET\", \"path\": \"/redirect\", \"status\": 302, \"headers\": {\"Location\": \"/x\"}},\n"
    " {\"method\": \"GET\", \"path\": \"/caf%C3%A9\", \"body\": \"unicode\"},\n"
    " {\"method\": \"HEAD\", \"path\": \"/head-only\", \"status\": 200}\n"
    "]}\n";

static unsigned char s_blob[20000];

// Creates the "lab" profile (routes, data/ and www/ files, a tls/key.pem that must never be served)
// and a one-route "default" profile on the fake card.
static void make_lab(void)
{
    put_text("http/lab/routes.json", s_lab_routes);
    for (size_t i = 0; i < sizeof(s_blob); i++) s_blob[i] = (unsigned char)(i * 7 + 3);
    put_file("http/lab/data/blob.bin", s_blob, sizeof(s_blob));
    put_text("http/lab/www/index.html", "<h1>home</h1>");
    put_text("http/lab/www/page.html", "<p>page</p>");
    put_text("http/lab/www/app.js", "console.log('plain');");
    put_file("http/lab/www/app.js.gz", "\x1f\x8b\x08\x00GZ", 7);
    put_file("http/lab/www/only.css.gz", "\x1f\x8b\x08\x00" "CSS", 8);
    put_text("http/lab/www/docs/index.html", "<p>docs</p>");
    put_file("http/lab/www/img/logo.png", "\x89PNG", 4);
    put_text("http/lab/www/my file.txt", "space");
    put_text("http/lab/tls/key.pem", "secret");
    put_text("http/default/routes.json", "[{\"method\": \"GET\", \"path\": \"/\", \"body\": \"default profile\"}]");
}

// Route matching on the lab profile: methods, wildcards, body_file, status/headers, delays, HEAD/405.
static void test_matching(void)
{
    reset_core();
    char err[256];
    CHECK_INT(http_sim_select_profile("lab", false, err, sizeof(err)), HS_OK);
    resp_t r;

    request(&r, "GET", "/api/status", NULL);
    CHECK_INT(r.status, 200);
    CHECK_STR(header(&r, "Content-Type"), "application/json");
    CHECK_STR(header(&r, "Content-Length"), "11");
    CHECK_STR(header(&r, "X-Sim"), "1");
    CHECK_STR(header(&r, "Cache-Control"), "no-store");
    CHECK(r.body_len == 11 && !memcmp(r.body, "{\"ok\":true}", 11), "body");
    CHECK(!strncmp(r.head, "HTTP/1.1 200 OK\r\n", 17), "status line %s", r.head);
    resp_free(&r);

    request(&r, "GET", "/api/status?x=1&y=../../etc#frag", NULL);
    CHECK_INT(r.status, 200);
    resp_free(&r);

    request(&r, "HEAD", "/api/status", NULL);
    CHECK_INT(r.status, 200);
    CHECK_STR(header(&r, "Content-Length"), "11");
    CHECK_INT(r.body_len, 0);
    resp_free(&r);

    request(&r, "POST", "/api/status", NULL);
    CHECK_INT(r.status, 201);
    CHECK(r.body_len == 7 && !memcmp(r.body, "created", 7), "post body");
    CHECK_STR(header(&r, "Content-Type"), "text/plain; charset=utf-8");
    resp_free(&r);

    request(&r, "PUT", "/api/status", NULL);
    CHECK_INT(r.status, 405);
    CHECK_STR(header(&r, "Allow"), "GET, HEAD, POST");
    resp_free(&r);

    static const char *const any[] = {"GET", "HEAD", "POST", "PUT", "PATCH", "DELETE", "OPTIONS"};
    for (size_t i = 0; i < 7; i++) {
        request(&r, any[i], "/any", NULL);
        CHECK(r.status == 202, "%s /any -> %d", any[i], r.status);
        resp_free(&r);
    }

    request(&r, "GET", "/files/a/b.bin", NULL);
    CHECK_INT(r.status, 200);
    CHECK_INT(r.body_len, sizeof(s_blob));
    CHECK(r.body_len == sizeof(s_blob) && !memcmp(r.body, s_blob, sizeof(s_blob)), "blob streamed");
    CHECK_STR(header(&r, "Content-Type"), "application/octet-stream");
    resp_free(&r);

    request(&r, "GET", "/files", NULL);
    CHECK_INT(r.status, 200);
    resp_free(&r);
    request(&r, "GET", "/filesX", NULL);
    CHECK_INT(r.status, 404);
    resp_free(&r);

    request(&r, "DELETE", "/files/x", NULL);
    CHECK_INT(r.status, 204);
    CHECK(!has_header(&r, "Content-Length") && r.body_len == 0, "204 has no length/body");
    resp_free(&r);

    request(&r, "POST", "/files/x", NULL);
    CHECK_INT(r.status, 405);
    CHECK_STR(header(&r, "Allow"), "GET, HEAD, DELETE");
    resp_free(&r);

    request(&r, "GET", "/missing", NULL);
    CHECK_INT(r.status, 500);
    resp_free(&r);

    request(&r, "GET", "/unknown", NULL);
    CHECK_INT(r.status, 404);
    CHECK(r.body_len > 0 && !memcmp(r.body, "404 Not Found\n", r.body_len), "404 text");
    resp_free(&r);
    request(&r, "HEAD", "/unknown", NULL);
    CHECK_INT(r.status, 404);
    CHECK_INT(r.body_len, 0);
    resp_free(&r);
    request(&r, "DELETE", "/unknown", NULL);
    CHECK_INT(r.status, 404);
    resp_free(&r);

    request(&r, "TRACE", "/", NULL);
    CHECK_INT(r.status, 501);
    resp_free(&r);

    request(&r, "GET", "/slow", NULL);
    CHECK_INT(r.status, 200);
    CHECK_INT(r.slept, 1500);
    resp_free(&r);

    request(&r, "GET", "/redirect", NULL);
    CHECK_INT(r.status, 302);
    CHECK_STR(header(&r, "Location"), "/x");
    CHECK_STR(header(&r, "Content-Length"), "0");
    resp_free(&r);

    request(&r, "GET", "/caf%c3%a9", NULL);
    CHECK_INT(r.status, 200);
    resp_free(&r);

    // A HEAD route after a GET route for the same path still answers HEAD.
    r.status = 0;
    {
        cJSON *g = cJSON_Parse("{\"method\":\"GET\",\"path\":\"/hs\",\"body\":\"g\"}");
        cJSON *hd = cJSON_Parse("{\"method\":\"HEAD\",\"path\":\"/hs\",\"status\":299}");
        char e2[256];
        CHECK(http_sim_set_route(g, -1, false, e2, sizeof(e2)) >= 0, "%s", e2);
        CHECK(http_sim_set_route(hd, -1, false, e2, sizeof(e2)) >= 0, "%s", e2);
        cJSON_Delete(g);
        cJSON_Delete(hd);
        request(&r, "HEAD", "/hs", NULL);
        CHECK_INT(r.status, 299);
        resp_free(&r);
        request(&r, "GET", "/hs", NULL);
        CHECK_INT(r.status, 200);
        resp_free(&r);
        CHECK_INT(http_sim_discard(e2, sizeof(e2)), HS_OK);
    }

    // A HEAD-only route: GET on it is 405 with Allow: HEAD.
    request(&r, "HEAD", "/head-only", NULL);
    CHECK_INT(r.status, 200);
    resp_free(&r);
    request(&r, "GET", "/head-only", NULL);
    CHECK_INT(r.status, 405);
    CHECK_STR(header(&r, "Allow"), "HEAD");
    resp_free(&r);

    // GET on a path that only has a PUT route: www/ wins (the GET matched no route).
    request(&r, "GET", "/page.html", NULL);
    CHECK_INT(r.status, 200);
    CHECK(r.body_len == 11 && !memcmp(r.body, "<p>page</p>", 11), "www page");
    resp_free(&r);
    request(&r, "PUT", "/page.html", NULL);
    CHECK_INT(r.status, 200);
    CHECK(r.body_len == 3 && !memcmp(r.body, "put", 3), "put route");
    resp_free(&r);
    request(&r, "POST", "/page.html", NULL);
    CHECK_INT(r.status, 405);
    CHECK_STR(header(&r, "Allow"), "GET, HEAD, PUT");
    resp_free(&r);
    request(&r, "POST", "/index.html", NULL);
    CHECK_INT(r.status, 405);
    CHECK_STR(header(&r, "Allow"), "GET, HEAD");
    resp_free(&r);

    // Traversal and malformed targets.
    static const char *const attacks[] = {
        "/../routes.json", "/%2e%2e/routes.json", "/www/%2E%2E/%2e%2e/lab/tls/key.pem", "/..%5c..%5ctls%5ckey.pem",
        "/a\\..\\tls", "/a%00.html", "/a%2f..%2ftls", "/%", "/index.html%0d%0aX-Injected:%201",
    };
    for (size_t i = 0; i < sizeof(attacks) / sizeof(*attacks); i++) {
        request(&r, "GET", attacks[i], NULL);
        CHECK(r.status == 400, "%s -> %d", attacks[i], r.status);
        CHECK(!has_header(&r, "X-Injected"), "header injection");
        resp_free(&r);
    }
    static const char *const not_found[] = {"/tls/key.pem", "/routes.json", "/data/blob.bin", "/www/index.html",
                                            "/index.html./", "/index.html.", "/img/logo.png%20"};
    for (size_t i = 0; i < sizeof(not_found) / sizeof(*not_found); i++) {
        request(&r, "GET", not_found[i], NULL);
        CHECK(r.status == 404, "%s -> %d", not_found[i], r.status);
        resp_free(&r);
    }
}

// Static files from www/ (index.html, .gz variants, MIME types, the test-a-route API). Runs on the lab
// profile left selected by test_matching (no reset_core here).
static void test_www(void)
{
    resp_t r;
    request(&r, "GET", "/", NULL);
    CHECK_INT(r.status, 200);
    CHECK_STR(header(&r, "Content-Type"), "text/html; charset=utf-8");
    CHECK(r.body_len == 13 && !memcmp(r.body, "<h1>home</h1>", 13), "index");
    CHECK(!has_header(&r, "Vary"), "no vary without .gz");
    resp_free(&r);

    request(&r, "GET", "/docs", NULL);
    CHECK_INT(r.status, 301);
    CHECK_STR(header(&r, "Location"), "/docs/");
    resp_free(&r);
    request(&r, "GET", "/docs?lang=en", NULL);
    CHECK_INT(r.status, 301);
    CHECK_STR(header(&r, "Location"), "/docs/?lang=en");
    resp_free(&r);
    request(&r, "GET", "/docs/", NULL);
    CHECK_INT(r.status, 200);
    CHECK(r.body_len == 11 && !memcmp(r.body, "<p>docs</p>", 11), "docs index");
    resp_free(&r);

    request(&r, "GET", "/app.js", "gzip, deflate, br");
    CHECK_INT(r.status, 200);
    CHECK_STR(header(&r, "Content-Encoding"), "gzip");
    CHECK_STR(header(&r, "Vary"), "Accept-Encoding");
    CHECK_STR(header(&r, "Content-Type"), "text/javascript; charset=utf-8");
    CHECK_STR(header(&r, "Content-Length"), "7");
    CHECK(r.body_len == 7 && !memcmp(r.body, "\x1f\x8b\x08\x00GZ", 7), "gz body");
    resp_free(&r);

    request(&r, "HEAD", "/app.js", "gzip");
    CHECK_INT(r.status, 200);
    CHECK_STR(header(&r, "Content-Length"), "7");
    CHECK_INT(r.body_len, 0);
    resp_free(&r);

    request(&r, "GET", "/app.js", NULL);
    CHECK_INT(r.status, 200);
    CHECK(!has_header(&r, "Content-Encoding"), "no gzip");
    CHECK_STR(header(&r, "Vary"), "Accept-Encoding");
    CHECK(r.body_len == 21, "plain js %zu", r.body_len);
    resp_free(&r);

    request(&r, "GET", "/app.js", "gzip;q=0, deflate");
    CHECK(!has_header(&r, "Content-Encoding"), "q=0 refuses gzip");
    resp_free(&r);

    request(&r, "GET", "/only.css", NULL);
    CHECK_INT(r.status, 406);
    CHECK_STR(header(&r, "Vary"), "Accept-Encoding");
    resp_free(&r);
    request(&r, "GET", "/only.css", "gzip");
    CHECK_INT(r.status, 200);
    CHECK_STR(header(&r, "Content-Type"), "text/css; charset=utf-8");
    CHECK_STR(header(&r, "Content-Encoding"), "gzip");
    resp_free(&r);

    request(&r, "GET", "/img/logo.png", NULL);
    CHECK_INT(r.status, 200);
    CHECK_STR(header(&r, "Content-Type"), "image/png");
    resp_free(&r);

    request(&r, "GET", "/my%20file.txt", NULL);
    CHECK_INT(r.status, 200);
    CHECK(r.body_len == 5, "file with a space");
    resp_free(&r);

    request(&r, "GET", "/index.html/", NULL);
    CHECK_INT(r.status, 404);
    resp_free(&r);

    // The "test a route" API returns the same answer without a socket.
    cJSON *t = http_sim_test_request("GET", "/app.js", "gzip", 4);
    CHECK_INT(cJSON_GetObjectItem(t, "status")->valueint, 200);
    CHECK_STR(cJSON_GetObjectItem(cJSON_GetObjectItem(t, "headers"), "Content-Encoding")->valuestring, "gzip");
    CHECK(cJSON_GetObjectItem(t, "body_base64") != NULL, "gzip body is base64");
    CHECK(cJSON_IsTrue(cJSON_GetObjectItem(t, "body_truncated")), "truncated");
    cJSON_Delete(t);
    t = http_sim_test_request("GET", "/api/status", NULL, 1024);
    CHECK_STR(cJSON_GetObjectItem(t, "body")->valuestring, "{\"ok\":true}");
    CHECK_INT(cJSON_GetObjectItem(t, "route_index")->valueint, 0);
    cJSON_Delete(t);
}

static void test_send_failure(void)
{
    // A client that goes away mid-body: hs_serve reports it and asks to close.
    hs_request_t req = {"GET", "/files/x", NULL};
    conn_t c = {.fail_after = 2};
    hs_sink_t sink = {conn_send, conn_sleep, &c};
    bool close = false;
    CHECK_INT(hs_serve(&req, &sink, &close), -1);
    CHECK(close, "close after failure");
    free(c.data);
}

// ---- snapshots: in-flight responses keep the table they started with ----

static void test_snapshot_swap(void)
{
    reset_core();
    char err[256];
    CHECK_INT(http_sim_select_profile("lab", false, err, sizeof(err)), HS_OK);

    // Start a response and keep it "in flight".
    hs_snapshot_t *old = hs_acquire();
    hs_request_t req = {"GET", "/api/status", NULL};
    hs_response_t inflight;
    hs_decide(old, &req, &inflight);
    CHECK_INT(inflight.status, 200);
    CHECK_INT(atomic_load(&old->refs), 2);

    // routes.json replaced on the card (FTP upload).
    put_text("http/lab/routes.json", "[{\"method\": \"GET\", \"path\": \"/api/status\", \"status\": 503, \"body\": \"maintenance\"}]");
    resp_t r;
    hs_posix_advance_ms(HS_POLL_INTERVAL_MS / 2);
    request(&r, "GET", "/api/status", NULL);
    CHECK_INT(r.status, 200);                 // throttled: not checked yet
    resp_free(&r);
    next_poll();
    request(&r, "GET", "/api/status", NULL);
    CHECK_INT(r.status, 503);                 // new table
    CHECK(r.body_len == 11, "new body");
    resp_free(&r);

    // The old snapshot is only referenced by the in-flight response now.
    CHECK_INT(atomic_load(&old->refs), 1);
    char head[1024];
    int hl = hs_format_head(&inflight, head, sizeof(head));
    CHECK(hl > 0 && strstr(head, "HTTP/1.1 200 OK") && strstr(head, "X-Sim: 1"), "old head %s", head);
    CHECK(inflight.body_kind == HS_BODY_INLINE && !memcmp(inflight.body, "{\"ok\":true}", 11), "old body");
    hs_response_free(&inflight);               // frees the old table (ASan checks the rest)

    put_text("http/lab/routes.json", s_lab_routes);
    next_poll();
    request(&r, "GET", "/api/status", NULL);
    CHECK_INT(r.status, 200);
    resp_free(&r);

    // Many swaps while responses hold references.
    hs_response_t held[8];
    for (int i = 0; i < 8; i++) {
        hs_decide(hs_acquire(), &req, &held[i]);
        char body[64];
        snprintf(body, sizeof(body), "[{\"method\":\"GET\",\"path\":\"/api/status\",\"status\":%d}]", 200 + i);
        put_text("http/lab/routes.json", body);
        if (i % 2) touch_back("http/lab/routes.json", 10);
        next_poll();
        hs_poll(false);
    }
    for (int i = 0; i < 8; i++) {
        CHECK(held[i].status == (i == 0 ? 200 : 200 + i - 1), "held[%d] = %d", i, held[i].status);
        hs_response_free(&held[i]);
    }
    put_text("http/lab/routes.json", s_lab_routes);
    next_poll();
    hs_poll(false);
}

// ---- live edits, save, reload, conflict ----

// Number of routes in the live table (http_sim_list_routes).
static int route_count(void)
{
    cJSON *l = http_sim_list_routes();
    int n = cJSON_GetArraySize(cJSON_GetObjectItem(l, "routes"));
    cJSON_Delete(l);
    return n;
}

// The core's "state" field from http_sim_status() (static buffer).
static const char *state(void)
{
    static char s[32];
    cJSON *st = http_sim_status();
    snprintf(s, sizeof(s), "%s", cJSON_GetObjectItem(st, "state")->valuestring);
    cJSON_Delete(st);
    return s;
}

// Route edits through the API: upsert/insert/replace, hit counters, save, discard, conflict with a
// changed file on the card, interrupted-save recovery, broken or deleted routes.json.
static void test_live_edit(void)
{
    reset_core();
    char err[256];
    CHECK_INT(http_sim_select_profile("lab", false, err, sizeof(err)), HS_OK);
    CHECK_STR(state(), "ready");
    int base = route_count();
    CHECK_INT(base, 11);

    cJSON *r = cJSON_Parse("{\"method\":\"GET\",\"path\":\"/new\",\"body\":\"fresh\"}");
    CHECK_INT(http_sim_set_route(r, -1, false, err, sizeof(err)), base);
    cJSON_Delete(r);
    CHECK_STR(state(), "dirty");
    resp_t resp;
    request(&resp, "GET", "/new", NULL);
    CHECK_INT(resp.status, 200);
    CHECK(resp.body_len == 5, "edit applies at once");
    resp_free(&resp);

    // Upsert by method + path replaces in place.
    r = cJSON_Parse("{\"method\":\"GET\",\"path\":\"/new/\",\"status\":418,\"body\":\"teapot\"}");
    CHECK_INT(http_sim_set_route(r, -1, false, err, sizeof(err)), base);
    cJSON_Delete(r);
    CHECK_INT(route_count(), base + 1);
    request(&resp, "GET", "/new", NULL);
    CHECK_INT(resp.status, 418);
    CHECK(!strncmp(resp.head, "HTTP/1.1 418 I'm a teapot", 25), "reason");
    resp_free(&resp);

    // Insert at the front: ordered list, first match wins.
    r = cJSON_Parse("{\"method\":\"*\",\"path\":\"/api/*\",\"status\":503}");
    CHECK_INT(http_sim_set_route(r, 0, true, err, sizeof(err)), 0);
    cJSON_Delete(r);
    request(&resp, "GET", "/api/status", NULL);
    CHECK_INT(resp.status, 503);
    resp_free(&resp);
    CHECK_INT(http_sim_remove_route(0, NULL, NULL, err, sizeof(err)), 0);
    request(&resp, "GET", "/api/status", NULL);
    CHECK_INT(resp.status, 200);
    resp_free(&resp);

    // Errors carry the route path.
    r = cJSON_Parse("{\"method\":\"GET\",\"path\":\"/x\",\"status\":99}");
    CHECK_INT(http_sim_set_route(r, 3, false, err, sizeof(err)), HS_ERR_INVALID);
    CHECK_STR(err, "routes[3].status: must be an integer from 200 to 599");
    CHECK_INT(http_sim_set_route(r, 500, false, err, sizeof(err)), HS_ERR_NOT_FOUND);
    cJSON_Delete(r);
    r = cJSON_Parse("{\"method\":\"POST\",\"path\":\"/api/status\"}");
    CHECK_INT(http_sim_set_route(r, 0, false, err, sizeof(err)), HS_ERR_INVALID);
    CHECK_STR(err, "routes[1]: same method and path as routes[0]");
    cJSON_Delete(r);
    CHECK_INT(http_sim_remove_route(-1, "GET", "/nope", err, sizeof(err)), HS_ERR_NOT_FOUND);
    CHECK_STR(err, "no route GET /nope");

    // Replace by index.
    r = cJSON_Parse("{\"method\":\"GET\",\"path\":\"/api/status\",\"body\":\"v2\"}");
    CHECK_INT(http_sim_set_route(r, 0, false, err, sizeof(err)), 0);
    cJSON_Delete(r);

    // Hits survive edits for the same method + path.
    for (int i = 0; i < 3; i++) { request(&resp, "GET", "/api/status", NULL); resp_free(&resp); }
    cJSON *l = http_sim_list_routes();
    cJSON *first = cJSON_GetArrayItem(cJSON_GetObjectItem(l, "routes"), 0);
    CHECK_INT(cJSON_GetObjectItem(first, "hits")->valueint, 4);    // 1 earlier + 3
    CHECK_INT(cJSON_GetObjectItem(first, "index")->valueint, 0);
    cJSON_Delete(l);
    r = cJSON_Parse("{\"method\":\"GET\",\"path\":\"/api/status\",\"body\":\"v3\"}");
    http_sim_set_route(r, -1, false, err, sizeof(err));
    cJSON_Delete(r);
    l = http_sim_list_routes();
    first = cJSON_GetArrayItem(cJSON_GetObjectItem(l, "routes"), 0);
    CHECK_INT(cJSON_GetObjectItem(first, "hits")->valueint, 4);
    cJSON_Delete(l);

    // Save: atomic replace, then the file is the new truth and no reload/conflict follows.
    CHECK_INT(http_sim_save(false, err, sizeof(err)), HS_OK);
    CHECK_STR(state(), "ready");
    CHECK(!card_exists("http/lab/routes.json.tmp"), "no .tmp left");
    size_t len;
    char *saved = read_card("http/lab/routes.json", &len);
    char perr[256];
    cJSON *doc = hs_routes_parse(saved, len, perr, sizeof(perr));
    CHECK(doc != NULL, "saved file parses: %s", perr);
    CHECK(cJSON_IsObject(doc), "kept the object form");
    CHECK_INT(cJSON_GetArraySize(cJSON_GetObjectItem(doc, "routes")), base + 1);
    CHECK_STR(cJSON_GetObjectItem(cJSON_GetArrayItem(cJSON_GetObjectItem(doc, "routes"), 0), "body")->valuestring, "v3");
    cJSON_Delete(doc);
    free(saved);
    next_poll();
    CHECK_STR(state(), "ready");

    // Discard drops edits.
    CHECK_INT(http_sim_remove_route(-1, "GET", "/new", err, sizeof(err)), base);
    CHECK_INT(route_count(), base);
    CHECK_INT(http_sim_discard(err, sizeof(err)), HS_OK);
    CHECK_INT(route_count(), base + 1);
    CHECK_STR(state(), "ready");

    // Conflict: edits pending, then the file changes on the card.
    CHECK_INT(http_sim_remove_route(-1, "GET", "/new", err, sizeof(err)), base);
    put_text("http/lab/routes.json", "[{\"method\":\"GET\",\"path\":\"/ftp\",\"body\":\"uploaded\"}]");
    next_poll();
    CHECK_STR(state(), "conflict");
    request(&resp, "GET", "/api/status", NULL);
    CHECK_INT(resp.status, 200);              // edits keep serving
    resp_free(&resp);
    CHECK_INT(http_sim_save(false, err, sizeof(err)), HS_ERR_CONFLICT);
    CHECK_STR(err, "routes.json changed on the SD card since it was loaded: discard to load it, or save with force to overwrite it");
    CHECK_INT(http_sim_discard(err, sizeof(err)), HS_OK);
    CHECK_STR(state(), "ready");
    CHECK_INT(route_count(), 1);
    request(&resp, "GET", "/ftp", NULL);
    CHECK_INT(resp.status, 200);
    resp_free(&resp);

    // Conflict found only at save time (no poll in between), then force.
    r = cJSON_Parse("{\"method\":\"GET\",\"path\":\"/mine\"}");
    http_sim_set_route(r, -1, false, err, sizeof(err));
    cJSON_Delete(r);
    put_text("http/lab/routes.json", "[{\"method\":\"GET\",\"path\":\"/theirs\"},{\"method\":\"GET\",\"path\":\"/more\"}]");
    CHECK_INT(http_sim_save(false, err, sizeof(err)), HS_ERR_CONFLICT);
    CHECK_INT(http_sim_save(true, err, sizeof(err)), HS_OK);
    saved = read_card("http/lab/routes.json", &len);
    CHECK(strstr(saved, "/mine") && !strstr(saved, "/theirs"), "forced save wrote the edits");
    CHECK(saved[0] == '[', "kept the array form");
    free(saved);

    // Recovery from an interrupted save (old file removed, .tmp complete).
    put_text("http/lab/routes.json.tmp", "[{\"method\":\"GET\",\"path\":\"/recovered\"}]");
    char p[512];
    snprintf(p, sizeof(p), "%s/http/lab/routes.json", s_root);
    unlink(p);
    CHECK_INT(http_sim_discard(err, sizeof(err)), HS_OK);
    request(&resp, "GET", "/recovered", NULL);
    CHECK_INT(resp.status, 200);
    resp_free(&resp);
    CHECK(card_exists("http/lab/routes.json") && !card_exists("http/lab/routes.json.tmp"), "recovered file");

    // A broken file while clean: keep serving the last good table, report the error.
    put_text("http/lab/routes.json", "[{\"method\":\"GET\",\n \"path\":\"/x\",,}]");
    next_poll();
    cJSON *st = http_sim_status();
    CHECK_STR(cJSON_GetObjectItem(st, "state")->valuestring, "error");
    CHECK_STR(cJSON_GetObjectItem(st, "error")->valuestring, "routes.json: JSON syntax error at line 2, column 15");
    cJSON_Delete(st);
    request(&resp, "GET", "/recovered", NULL);
    CHECK_INT(resp.status, 200);
    resp_free(&resp);
    CHECK_INT(http_sim_save(false, err, sizeof(err)), HS_ERR_CONFLICT);
    CHECK_STR(err, "routes.json on the SD card is invalid: fix it and discard, or save with force to replace it with the routes in use");
    put_text("http/lab/routes.json", "[{\"method\":\"GET\",\"path\":\"/fixed\",\"body_file\":\"data/none.bin\"}]");
    next_poll();
    st = http_sim_status();
    CHECK_STR(cJSON_GetObjectItem(st, "state")->valuestring, "ready");
    CHECK(cJSON_GetObjectItem(st, "error") == NULL, "error cleared");
    CHECK_STR(cJSON_GetArrayItem(cJSON_GetObjectItem(st, "warnings"), 0)->valuestring,
              "routes[0].body_file: /http/lab/data/none.bin not found");
    cJSON_Delete(st);

    // routes.json deleted: the profile serves www/ only.
    unlink(p);
    next_poll();
    CHECK_INT(route_count(), 0);
    request(&resp, "GET", "/", NULL);
    CHECK_INT(resp.status, 200);
    resp_free(&resp);
    put_text("http/lab/routes.json", s_lab_routes);
    next_poll();
    CHECK_INT(route_count(), 11);
}

// Profile selection and persistence, unsaved-edit protection, card removal/insertion, counters, config.
static void test_card_and_profiles(void)
{
    reset_core();
    char err[256];
    // Default choice: the "default" profile.
    cJSON *st = http_sim_status();
    CHECK_STR(cJSON_GetObjectItem(st, "profile")->valuestring, "default");
    cJSON_Delete(st);
    cJSON *pl = http_sim_list_profiles();
    CHECK(cJSON_GetArraySize(pl) >= 2, "profiles listed");
    cJSON_Delete(pl);

    CHECK_INT(http_sim_select_profile("../etc", false, err, sizeof(err)), HS_ERR_INVALID);
    CHECK_INT(http_sim_select_profile("nope", false, err, sizeof(err)), HS_ERR_NOT_FOUND);
    CHECK_STR(err, "no profile folder /http/nope");
    CHECK_INT(http_sim_select_profile("lab", false, err, sizeof(err)), HS_OK);

    // Unsaved edits block a switch unless forced.
    cJSON *r = cJSON_Parse("{\"method\":\"GET\",\"path\":\"/tmp\"}");
    http_sim_set_route(r, -1, false, err, sizeof(err));
    cJSON_Delete(r);
    CHECK_INT(http_sim_select_profile("default", false, err, sizeof(err)), HS_ERR_CONFLICT);
    CHECK_INT(http_sim_select_profile("default", true, err, sizeof(err)), HS_OK);
    resp_t resp;
    request(&resp, "GET", "/", NULL);
    CHECK(resp.body_len == 15 && !memcmp(resp.body, "default profile", 15), "default profile served");
    resp_free(&resp);

    // The choice is remembered (key/value store) across a restart of the core.
    CHECK_INT(http_sim_select_profile("lab", false, err, sizeof(err)), HS_OK);
    hs_core_deinit();
    http_sim_init_t init = {.reserved_ports = {8080, 21}};
    hs_core_init(&init);
    char prof[40];
    CHECK_STR(hs_active_profile(prof, sizeof(prof)), "lab");

    // Card removed: 503 and edits refused; back: served again.
    hs_posix_set_card(false);
    next_poll();
    request(&resp, "GET", "/api/status", NULL);
    CHECK_INT(resp.status, 503);
    resp_free(&resp);
    CHECK_STR(state(), "no_card");
    r = cJSON_Parse("{\"method\":\"GET\",\"path\":\"/x\"}");
    CHECK_INT(http_sim_set_route(r, -1, false, err, sizeof(err)), HS_ERR_NO_CARD);
    cJSON_Delete(r);
    hs_posix_set_card(true);
    next_poll();
    request(&resp, "GET", "/api/status", NULL);
    CHECK_INT(resp.status, 200);
    resp_free(&resp);

    // Counters.
    st = http_sim_status();
    cJSON *cnt = cJSON_GetObjectItem(st, "counters");
    CHECK(cJSON_GetObjectItem(cnt, "requests")->valuedouble > 0 && cJSON_GetObjectItem(cnt, "bytes_sent")->valuedouble > 0 &&
          cJSON_GetObjectItem(cnt, "2xx")->valuedouble > 0 && cJSON_GetObjectItem(cnt, "5xx")->valuedouble > 0, "counters");
    cJSON_Delete(st);

    // Configuration.
    http_sim_config_t c = {true, true, 8080, 443};
    CHECK_INT(http_sim_configure(&c, err, sizeof(err)), HS_ERR_INVALID);
    CHECK_STR(err, "port 8080 is used by another service");
    c = (http_sim_config_t){true, true, 8443, 8443};
    CHECK_INT(http_sim_configure(&c, err, sizeof(err)), HS_ERR_INVALID);
    c = (http_sim_config_t){true, false, 8081, 8080};      // disabled listener may keep any port
    CHECK_INT(http_sim_configure(&c, err, sizeof(err)), HS_OK);
    char kv[48];
    size_t kl = sizeof(kv) - 1;
    CHECK_INT(hs_kv_get("cfg", kv, &kl), HS_OK);
    kv[kl] = 0;
    CHECK_STR(kv, "1,0,8081,8080");
    hs_core_deinit();
    hs_core_init(&init);
    http_sim_config_t got;
    http_sim_get_config(&got);
    CHECK(got.http_enabled && !got.https_enabled && got.http_port == 8081, "config reloaded");

    CHECK_INT(http_sim_err_status(HS_ERR_CONFLICT), 409);
}

// /http appears after start (card inserted later): the first requests pick the profile
// without touching the key/value store (NVS on PSRAM-stack workers would crash).
static void test_late_card(void)
{
    char cmd[600];
    snprintf(cmd, sizeof(cmd), "mv '%s/http' '%s/http.off'", s_root, s_root);
    if (system(cmd) != 0) fprintf(stderr, "mv failed\n");
    reset_core();
    char err[256];
    CHECK_STR(state(), "no_profile");
    hs_posix_kv_guard(true);
    resp_t r;
    request(&r, "GET", "/", NULL);
    CHECK_INT(r.status, 503);
    resp_free(&r);
    snprintf(cmd, sizeof(cmd), "mv '%s/http.off' '%s/http'", s_root, s_root);
    if (system(cmd) != 0) fprintf(stderr, "mv failed\n");
    next_poll();
    request(&r, "GET", "/", NULL);
    CHECK_INT(r.status, 200);
    CHECK(r.body_len == 15 && !memcmp(r.body, "default profile", 15), "default profile after late card");
    resp_free(&r);
    hs_posix_kv_guard(false);
    (void)err;
}

void test_tls(const char *out_dir);     // test_tls.c (or the SKIPPED stub)

// argv[1]: fixtures dir (default "fixtures"), argv[2]: TLS output dir (default /tmp/hs_tls_out).
int main(int argc, char **argv)
{
    if (argc > 1) s_fixtures = argv[1];
    snprintf(s_root, sizeof(s_root), "/tmp/hs_test_XXXXXX");
    if (!mkdtemp(s_root)) { perror("mkdtemp"); return 2; }
    hs_posix_set_root(s_root);
    hs_posix_set_verbose(getenv("HS_VERBOSE") != NULL);
    make_lab();

    test_paths();
    test_fixtures();
    test_matching();
    test_www();
    test_send_failure();
    test_snapshot_swap();
    test_live_edit();
    test_card_and_profiles();
    test_late_card();
    hs_core_deinit();
    test_tls(argc > 2 ? argv[2] : "/tmp/hs_tls_out");
    hs_core_deinit();
    hs_posix_kv_clear();

    char cmd[300];
    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", s_root);
    if (system(cmd) != 0) fprintf(stderr, "cleanup failed\n");
    printf("%d checks, %d failures\n", s_checks, s_failures);
    return s_failures ? 1 : 0;
}

// Shared with test_tls.c
int hs_test_checks(int add, int fail) { s_checks += add; s_failures += fail; return s_failures; }
const char *hs_test_root(void) { return s_root; }

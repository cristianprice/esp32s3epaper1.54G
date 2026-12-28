// Simulator state: active profile, current route snapshot (swapped atomically), change
// detection on routes.json, live edits with save/discard/conflict, configuration, counters.
//
// Locking model:
//   - S.lock protects every field of S except the counters and card_ok. It is taken by the
//     request path (hs_acquire: poll + take a snapshot reference) and by the management API
//     (REST/MCP/web tasks). Card stats and the routes.json load run while it is held, so a
//     reload briefly delays new requests; in-flight responses are not affected because they
//     hold their own snapshot reference.
//   - S.cfg_lock serialises http_sim_configure(): it is held across the device layer's
//     apply_config() (listener restarts) without holding S.lock.
//   - Device ops callbacks (listener_status, profile_changed, ...) are called without S.lock.
//   - Counters are C11 atomics; card_ok is a plain bool read without the lock (a stale value
//     only affects one request's 503 decision).
// Snapshot model: S.snap is immutable once built; edits build a new snapshot from a validated
// copy of S.work and swap it in (set_snapshot), the old one is freed when its last in-flight
// user drops it. S.work is the cJSON route array that save writes back.
// Memory: S itself sits in PSRAM (HS_EXT_BSS); snapshots, S.work and file text via hs_malloc
// / cJSON hooks (PSRAM on the device).
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "hs_core.h"

// At most this many load-time warnings (missing body files) are kept for status.
#define WARN_MAX 8

// PSRAM (HS_EXT_BSS): task context only. The C11 atomics below are safe there because
// CONFIG_STDATOMIC_S32C1I_SPIRAM_WORKAROUND (default with SPIRAM) routes them through
// library calls that lock instead of using S32C1I on external RAM.
HS_EXT_BSS static struct {
    hs_mutex_t *lock;        // state below
    hs_mutex_t *cfg_lock;    // serialises configure()
    bool inited;
    http_sim_config_t cfg;
    uint16_t reserved[HTTP_SIM_MAX_RESERVED_PORTS];
    char profile[HS_PROFILE_MAX + 1];
    hs_snapshot_t *snap;     // current; the state owns one reference
    cJSON *work;             // route array mirrored by snap (what save writes)
    bool top_array;          // routes.json was a bare array
    bool dirty, conflict, stale;
    bool base_exists;        // routes.json at load/save time
    hs_stat_t base;
    int64_t last_poll;
    bool card_ok;
    char error[320];
    char saved_profile[HS_PROFILE_MAX + 1];   // NVS choice, read once at init (no NVS on the request path)
    char warnings[WARN_MAX][128];
    int warning_count;
    hs_device_ops_t ops;
    hs_tls_info_t tls;
    atomic_uint requests, classes[5], tls_ok, tls_err;
    _Atomic uint64_t bytes;
} S;

// Formats the message into err (if given) and returns code.
static int fail(char *err, size_t n, int code, const char *fmt, ...) __attribute__((format(printf, 4, 5)));
static int fail(char *err, size_t n, int code, const char *fmt, ...)
{
    if (err && n) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(err, n, fmt, ap);
        va_end(ap);
    }
    return code;
}

// "/http/<profile>/routes.json" + suffix ("" or ".tmp").
static void routes_vpath(const char *profile, const char *suffix, char *out, size_t n)
{
    snprintf(out, n, HS_HTTP_ROOT "/%s/routes.json%s", profile, suffix);
}

// ---- configuration (key/value "cfg": "http,https,http_port,https_port") ----

// Reads the saved listener configuration; defaults (both enabled, 80/443) when absent or
// malformed. Called once from hs_core_init(), never on the request path.
static void config_load(void)
{
    S.cfg = (http_sim_config_t){true, true, HTTP_SIM_DEFAULT_HTTP_PORT, HTTP_SIM_DEFAULT_HTTPS_PORT};
    char buf[48];
    size_t len = sizeof(buf) - 1;
    if (hs_kv_get("cfg", buf, &len) != HS_OK) return;
    buf[len] = 0;
    int h, s, hp, sp;
    if (sscanf(buf, "%d,%d,%d,%d", &h, &s, &hp, &sp) == 4 && hp > 0 && hp < 65536 && sp > 0 && sp < 65536) {
        S.cfg = (http_sim_config_t){h != 0, s != 0, (uint16_t)hp, (uint16_t)sp};
    }
}

// ---- loading ----

// Reads a whole file (at most HS_ROUTES_FILE_MAX) into a NUL-terminated hs_malloc buffer.
// Returns HS_OK or HS_ERR_*; a short read is HS_ERR_IO.
static int read_all(const char *vpath, char **out, size_t *len, char *err, size_t n)
{
    hs_file_t *f;
    uint64_t size;
    int e = hs_fs_open(vpath, &f, &size);
    if (e != HS_OK) return fail(err, n, e, "cannot open %s", vpath);
    if (size > HS_ROUTES_FILE_MAX) {
        hs_fs_close(f);
        return fail(err, n, HS_ERR_INVALID, "routes.json: file is too large (max %d bytes)", HS_ROUTES_FILE_MAX);
    }
    char *buf = hs_malloc((size_t)size + 1);
    if (!buf) { hs_fs_close(f); return fail(err, n, HS_ERR_NO_MEM, "out of memory reading %s", vpath); }
    size_t got = 0;
    while (got < size) {
        size_t want = (size_t)size - got;
        if (want > 4096) want = 4096;              // small reads: no SD bounce buffer (port_idf)
        long r = hs_fs_read(f, buf + got, want);
        if (r <= 0) break;
        got += (size_t)r;
    }
    hs_fs_close(f);
    if (got != size) { hs_free(buf); return fail(err, n, HS_ERR_IO, "read error on %s", vpath); }
    buf[got] = 0;
    *out = buf;
    *len = got;
    return HS_OK;
}

// Makes s current (the state takes over the caller's reference) and drops the state's
// reference to the previous one. Caller holds S.lock.
static void set_snapshot(hs_snapshot_t *s)
{
    hs_snapshot_t *old = S.snap;
    S.snap = s;
    hs_snapshot_unref(old);
}

// Lists routes whose body_file is missing now (they will answer 500). Card stats; S.lock held.
static void collect_warnings(const hs_snapshot_t *s)
{
    S.warning_count = 0;
    for (int i = 0; i < s->count && S.warning_count < WARN_MAX; i++) {
        const hs_route_t *r = &s->routes[i];
        hs_stat_t st;
        if (r->body_file && (hs_fs_stat(r->body_file, &st) != HS_OK || st.is_dir)) {
            snprintf(S.warnings[S.warning_count++], sizeof(S.warnings[0]), "routes[%d].body_file: %s not found",
                     i, r->body_file);
        }
    }
}

// Loads routes.json of `profile` and makes it current. On error nothing changes.
static int load_locked(const char *profile_arg, char *err, size_t n)
{
    char profile[HS_PROFILE_MAX + 1];      // profile_arg may be S.profile itself
    snprintf(profile, sizeof(profile), "%s", profile_arg);
    char vp[HS_VPATH_MAX], tmp[HS_VPATH_MAX];
    routes_vpath(profile, "", vp, sizeof(vp));
    routes_vpath(profile, ".tmp", tmp, sizeof(tmp));
    hs_stat_t st;
    int e = hs_fs_stat(vp, &st);
    if (e == HS_ERR_NOT_FOUND && hs_fs_stat(tmp, &st) == HS_OK && !st.is_dir) {
        // A save was interrupted after the old file was removed: the .tmp is complete.
        hs_log(1, "recovering %s from %s", vp, tmp);
        if (hs_fs_rename(tmp, vp) == HS_OK) e = hs_fs_stat(vp, &st);
    }
    if (e == HS_ERR_NO_CARD) {
        S.card_ok = false;
        return fail(err, n, e, "SD card not available");
    }
    cJSON *doc = NULL, *routes = NULL;
    bool top_array = false, exists = e == HS_OK && !st.is_dir;
    // Parse errors are written after a "routes.json: " prefix in err (when it fits), so the
    // message names the file. On success err is cleared again.
    if (exists) {
        char *text;
        size_t len;
        e = read_all(vp, &text, &len, err, n);
        if (e != HS_OK) return e;
        static const char prefix[] = "routes.json: ";
        size_t pl = sizeof(prefix) - 1;
        if (n > pl + 1) memcpy(err, prefix, pl);
        doc = hs_routes_parse(text, len, n > pl + 1 ? err + pl : err, n > pl + 1 ? n - pl : n);
        hs_free(text);
        if (!doc) return HS_ERR_INVALID;
        if (n) err[0] = 0;
        top_array = cJSON_IsArray(doc);
        routes = top_array ? doc : cJSON_DetachItemFromObjectCaseSensitive(doc, "routes");
        if (!top_array) cJSON_Delete(doc);
    } else if (e != HS_OK && e != HS_ERR_NOT_FOUND) {
        return fail(err, n, e, "cannot read %s", vp);
    } else {
        routes = cJSON_CreateArray();
    }
    if (!routes) return fail(err, n, HS_ERR_NO_MEM, "out of memory");
    // Hit counters carry over only when reloading the same profile.
    hs_snapshot_t *s = hs_snapshot_build(routes, profile, strcmp(S.profile, profile) ? NULL : S.snap);
    if (!s) { cJSON_Delete(routes); return fail(err, n, HS_ERR_NO_MEM, "out of memory building the route table"); }
    set_snapshot(s);
    cJSON_Delete(S.work);
    S.work = routes;
    S.top_array = top_array;
    snprintf(S.profile, sizeof(S.profile), "%s", profile);
    S.base_exists = exists;
    S.base = exists ? st : (hs_stat_t){0};
    S.dirty = S.conflict = S.stale = false;
    S.error[0] = 0;
    S.card_ok = true;
    collect_warnings(s);
    return HS_OK;
}

// hs_fs_list callback: keeps the alphabetically first valid profile folder name in arg.
static bool pick_first(const char *name, bool is_dir, void *arg)
{
    char *best = arg;
    if (is_dir && hs_profile_name_ok(name) && (!*best || strcmp(name, best) < 0)) {
        snprintf(best, HS_PROFILE_MAX + 1, "%s", name);
    }
    return true;
}

// A valid profile name with a folder under /http.
static bool profile_exists(const char *name)
{
    char vp[HS_VPATH_MAX];
    hs_stat_t st;
    snprintf(vp, sizeof(vp), HS_HTTP_ROOT "/%s", name);
    return hs_profile_name_ok(name) && hs_fs_stat(vp, &st) == HS_OK && st.is_dir;
}

// Saved profile, else "default", else the first by name.
static void choose_profile_locked(void)
{
    char name[HS_PROFILE_MAX + 1];
    snprintf(name, sizeof(name), "%s", S.saved_profile);
    if (!profile_exists(name)) {
        name[0] = 0;
        if (profile_exists("default")) strcpy(name, "default");
        else hs_fs_list(HS_HTTP_ROOT, pick_first, name);
    }
    if (!*name) return;
    char *err = S.error;           // message buffer (keeps the stack small)
    if (load_locked(name, err, sizeof(S.error)) != HS_OK) {
        // Serve www/ of the profile with no routes and report why.
        hs_snapshot_t *s = hs_snapshot_build(NULL, name, NULL);
        if (s) {
            set_snapshot(s);
            cJSON_Delete(S.work);
            S.work = cJSON_CreateArray();
            snprintf(S.profile, sizeof(S.profile), "%s", name);
            S.dirty = S.conflict = false;
            S.stale = true;
            char vp[HS_VPATH_MAX];
            routes_vpath(name, "", vp, sizeof(vp));
            hs_stat_t st;
            S.base_exists = hs_fs_stat(vp, &st) == HS_OK;
            S.base = S.base_exists ? st : (hs_stat_t){0};
        }
        hs_log(0, "profile %s: %s", name, err);
    }
}

// routes.json change detection (S.lock held), at most once per HS_POLL_INTERVAL_MS unless
// force. With no profile yet, waits for /http to appear (card inserted later). Otherwise
// compares the file's existence, size and mtime with the baseline from the last load/save
// (FAT mtime has 2 s resolution: a same-size rewrite within 2 s goes unnoticed, see
// INTEGRATION.md 9.3). A card that came back counts as a change. Clean profile: reload;
// unsaved edits: set conflict instead; invalid file: keep the old table (stale), and move
// the baseline so it is not re-parsed on every poll.
static void poll_locked(bool force)
{
    int64_t now = hs_now_ms();
    if (!force && S.last_poll && now - S.last_poll < HS_POLL_INTERVAL_MS) return;
    S.last_poll = now;
    if (!S.profile[0]) {
        hs_stat_t st;
        int e = hs_fs_stat(HS_HTTP_ROOT, &st);
        S.card_ok = e != HS_ERR_NO_CARD;
        if (e == HS_OK && st.is_dir) choose_profile_locked();
        return;
    }
    char vp[HS_VPATH_MAX];
    routes_vpath(S.profile, "", vp, sizeof(vp));
    hs_stat_t st;
    int e = hs_fs_stat(vp, &st);
    if (e == HS_ERR_NO_CARD || e == HS_ERR_IO) {
        S.card_ok = false;
        return;
    }
    bool returned = !S.card_ok;
    S.card_ok = true;
    bool exists = e == HS_OK && !st.is_dir;
    bool changed = returned || exists != S.base_exists ||
                   (exists && (st.size != S.base.size || st.mtime != S.base.mtime));
    if (!changed) return;
    if (S.dirty) {
        if (!S.conflict) hs_log(1, "%s changed on the card while route edits are unsaved: conflict", vp);
        S.conflict = true;
        return;
    }
    if (load_locked(S.profile, S.error, sizeof(S.error)) != HS_OK) {
        // Keep serving the last good table; do not re-parse until the file changes again.
        S.stale = true;
        S.base_exists = exists;
        S.base = exists ? st : (hs_stat_t){0};
        hs_log(0, "%s: %s (keeping the previous routes)", vp, S.error);
    } else {
        hs_log(2, "%s reloaded: %d routes", vp, S.snap->count);
    }
}

// ---- public core functions ----

// Reads NVS (config and saved profile) once, so the request path never touches it; then
// picks and loads the profile. On the device it runs in the one-shot hs_init task (internal
// stack). Idempotent. Returns HS_ERR_NO_MEM only if the mutexes or the empty snapshot
// cannot be created; a missing card or bad routes.json is reported through status instead.
int hs_core_init(const http_sim_init_t *init)
{
    if (S.inited) return HS_OK;
    if (!S.lock) S.lock = hs_mutex_create();
    if (!S.cfg_lock) S.cfg_lock = hs_mutex_create();
    if (!S.lock || !S.cfg_lock) return HS_ERR_NO_MEM;
    if (init) memcpy(S.reserved, init->reserved_ports, sizeof(S.reserved));
    config_load();
    size_t plen = sizeof(S.saved_profile) - 1;
    if (hs_kv_get("profile", S.saved_profile, &plen) == HS_OK) S.saved_profile[plen] = 0;
    else S.saved_profile[0] = 0;
    S.card_ok = true;
    snprintf(S.tls.source, sizeof(S.tls.source), "none");
    hs_mutex_lock(S.lock);
    S.snap = hs_snapshot_build(NULL, NULL, NULL);
    hs_stat_t st;
    S.card_ok = hs_fs_stat("/", &st) != HS_ERR_NO_CARD;
    choose_profile_locked();
    S.last_poll = hs_now_ms();
    hs_mutex_unlock(S.lock);
    S.inited = true;
    return S.snap ? HS_OK : HS_ERR_NO_MEM;
}

// Host tests only: drops all state so the next hs_core_init() starts clean.
void hs_core_deinit(void)
{
    if (!S.inited) return;
    hs_snapshot_unref(S.snap);
    cJSON_Delete(S.work);
    // The mutexes are leaked on purpose (tests re-init); they are tiny.
    hs_mutex_t *l = S.lock, *c = S.cfg_lock;
    memset(&S, 0, sizeof(S));
    S.lock = l;
    S.cfg_lock = c;
}

void hs_core_set_device_ops(const hs_device_ops_t *ops)
{
    if (ops) S.ops = *ops;
    else memset(&S.ops, 0, sizeof(S.ops));
}

// Request path: poll (throttled) and return a new reference to the current snapshot. The
// caller releases it with hs_snapshot_unref() (hs_response_free() does it).
hs_snapshot_t *hs_acquire(void)
{
    hs_mutex_lock(S.lock);
    poll_locked(false);
    hs_snapshot_t *s = S.snap;
    hs_snapshot_ref(s);
    hs_mutex_unlock(S.lock);
    return s;
}

void hs_poll(bool force)
{
    hs_mutex_lock(S.lock);
    poll_locked(force);
    hs_mutex_unlock(S.lock);
}

// Result of the last stat; read without the lock (see the locking notes above).
bool hs_card_ok(void)
{
    return S.card_ok;
}

const char *hs_active_profile(char *out, size_t n)
{
    hs_mutex_lock(S.lock);
    snprintf(out, n, "%s", S.profile);
    hs_mutex_unlock(S.lock);
    return out;
}

// Called once per response from the request workers. status / 100 - 1 indexes the 1xx..5xx
// counters. The route's hit counter lives in the (shared, otherwise immutable) snapshot,
// hence the const cast; it is atomic.
void hs_count_response(const hs_response_t *r, int status, uint64_t bytes)
{
    atomic_fetch_add(&S.requests, 1);
    int c = status / 100 - 1;
    if (c >= 0 && c < 5) atomic_fetch_add(&S.classes[c], 1);
    atomic_fetch_add(&S.bytes, bytes);
    if (r && r->route) atomic_fetch_add(&((hs_route_t *)r->route)->hits, 1);
}

void hs_count_tls(bool ok)
{
    atomic_fetch_add(ok ? &S.tls_ok : &S.tls_err, 1);
}

// Published by the TLS identity task; read by status and http_sim_tls_info().
void hs_tls_set_info(const hs_tls_info_t *info)
{
    hs_mutex_lock(S.lock);
    S.tls = *info;
    hs_mutex_unlock(S.lock);
}

// ---- management API ----

int http_sim_err_status(int err)
{
    switch (err) {
    case HS_OK: return 200;
    case HS_ERR_INVALID: return 400;
    case HS_ERR_NOT_FOUND: return 404;
    case HS_ERR_CONFLICT:
    case HS_ERR_STATE: return 409;
    case HS_ERR_NO_CARD: return 503;
    default: return 500;
    }
}

// status "state", in priority order. S.lock held.
static const char *state_name(void)
{
    if (!S.card_ok) return "no_card";
    if (!S.profile[0]) return "no_profile";
    if (S.conflict) return "conflict";
    if (S.stale) return "error";
    if (S.dirty) return "dirty";
    return "ready";
}

static cJSON *config_json(const http_sim_config_t *c)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "http_enabled", c->http_enabled);
    cJSON_AddBoolToObject(o, "https_enabled", c->https_enabled);
    cJSON_AddNumberToObject(o, "http_port", c->http_port);
    cJSON_AddNumberToObject(o, "https_port", c->https_port);
    return o;
}

// Profile and table state under S.lock; listener state from the device layer and the
// counters are added after unlocking.
cJSON *http_sim_status(void)
{
    cJSON *o = cJSON_CreateObject();
    if (!o) return NULL;
    hs_mutex_lock(S.lock);
    poll_locked(false);
    if (S.profile[0]) cJSON_AddStringToObject(o, "profile", S.profile);
    else cJSON_AddNullToObject(o, "profile");
    cJSON_AddStringToObject(o, "state", state_name());
    cJSON_AddBoolToObject(o, "dirty", S.dirty);
    cJSON_AddBoolToObject(o, "conflict", S.conflict);
    if (S.error[0]) cJSON_AddStringToObject(o, "error", S.error);
    cJSON *w = cJSON_AddArrayToObject(o, "warnings");
    for (int i = 0; i < S.warning_count; i++) cJSON_AddItemToArray(w, cJSON_CreateString(S.warnings[i]));
    cJSON_AddNumberToObject(o, "routes", S.snap ? S.snap->count : 0);
    cJSON_AddItemToObject(o, "config", config_json(&S.cfg));
    cJSON_AddStringToObject(o, "tls_source", S.tls.source);
    hs_mutex_unlock(S.lock);
    cJSON *http = cJSON_AddObjectToObject(o, "http"), *https = cJSON_AddObjectToObject(o, "https");
    if (S.ops.listener_status) S.ops.listener_status(http, https);
    cJSON *c = cJSON_AddObjectToObject(o, "counters");
    cJSON_AddNumberToObject(c, "requests", atomic_load(&S.requests));
    static const char *const names[] = {"1xx", "2xx", "3xx", "4xx", "5xx"};
    for (int i = 0; i < 5; i++) cJSON_AddNumberToObject(c, names[i], atomic_load(&S.classes[i]));
    cJSON_AddNumberToObject(c, "bytes_sent", (double)atomic_load(&S.bytes));
    cJSON_AddNumberToObject(c, "tls_handshakes", atomic_load(&S.tls_ok));
    cJSON_AddNumberToObject(c, "tls_errors", atomic_load(&S.tls_err));
    return o;
}

// hs_fs_list context for http_sim_list_profiles().
typedef struct {
    cJSON *arr;
} list_ctx_t;

// Adds {name, routes_json, www, tls} for each valid profile folder (a few stats each).
static bool add_profile(const char *name, bool is_dir, void *arg)
{
    list_ctx_t *ctx = arg;
    if (!is_dir || !hs_profile_name_ok(name)) return true;
    cJSON *p = cJSON_CreateObject();
    cJSON_AddStringToObject(p, "name", name);
    char vp[HS_VPATH_MAX];
    hs_stat_t st;
    snprintf(vp, sizeof(vp), HS_HTTP_ROOT "/%s/routes.json", name);
    cJSON_AddBoolToObject(p, "routes_json", hs_fs_stat(vp, &st) == HS_OK && !st.is_dir);
    snprintf(vp, sizeof(vp), HS_HTTP_ROOT "/%s/www", name);
    cJSON_AddBoolToObject(p, "www", hs_fs_stat(vp, &st) == HS_OK && st.is_dir);
    snprintf(vp, sizeof(vp), HS_HTTP_ROOT "/%s/tls/cert.pem", name);
    cJSON_AddBoolToObject(p, "tls", hs_fs_stat(vp, &st) == HS_OK && !st.is_dir);
    cJSON_AddItemToArray(ctx->arr, p);
    return true;
}

cJSON *http_sim_list_profiles(void)
{
    list_ctx_t ctx = {cJSON_CreateArray()};
    if (!ctx.arr) return NULL;
    hs_fs_list(HS_HTTP_ROOT, add_profile, &ctx);
    char active[HS_PROFILE_MAX + 1];
    hs_active_profile(active, sizeof(active));
    cJSON *p;
    cJSON_ArrayForEach(p, ctx.arr) {
        cJSON_AddBoolToObject(p, "active", !strcmp(cJSON_GetObjectItem(p, "name")->valuestring, active));
    }
    return ctx.arr;
}

// Writes NVS ("profile"): call from a task with an internal stack (INTEGRATION.md 3). If the
// new profile's routes.json is invalid, choose_profile_locked() still selects it (www/ only,
// error in status) and HS_OK is returned; HS_ERR_IO only if a different profile ended up active.
// profile_changed (HTTPS restart, identity may differ) runs after unlocking.
int http_sim_select_profile(const char *name, bool force, char *err, size_t n)
{
    if (!hs_profile_name_ok(name)) {
        return fail(err, n, HS_ERR_INVALID, "invalid profile name (1 to %d of A-Z a-z 0-9 . _ -, not starting with '.')",
                    HS_PROFILE_MAX);
    }
    hs_mutex_lock(S.lock);
    int e = HS_OK;
    if (!profile_exists(name)) {
        e = fail(err, n, HS_ERR_NOT_FOUND, "no profile folder " HS_HTTP_ROOT "/%s", name);
    } else if (S.dirty && strcmp(name, S.profile) && !force) {
        e = fail(err, n, HS_ERR_CONFLICT, "profile %s has unsaved route edits: save or discard them first, or use force",
                 S.profile);
    } else {
        // Remember the choice first, so choose_profile_locked() picks it even if routes.json is bad.
        hs_kv_set("profile", name, strlen(name));
        snprintf(S.saved_profile, sizeof(S.saved_profile), "%s", name);
        char lerr[320];
        if (load_locked(name, lerr, sizeof(lerr)) != HS_OK) {
            S.profile[0] = 0;
            choose_profile_locked();
            if (strcmp(S.profile, name)) e = fail(err, n, HS_ERR_IO, "%s", lerr);
        }
    }
    hs_mutex_unlock(S.lock);
    if (e == HS_OK && S.ops.profile_changed) S.ops.profile_changed();
    return e;
}

// The working route array (with unsaved edits) plus index and live hit count per route.
cJSON *http_sim_list_routes(void)
{
    cJSON *o = cJSON_CreateObject();
    if (!o) return NULL;
    hs_mutex_lock(S.lock);
    poll_locked(false);
    if (S.profile[0]) cJSON_AddStringToObject(o, "profile", S.profile);
    else cJSON_AddNullToObject(o, "profile");
    cJSON_AddBoolToObject(o, "dirty", S.dirty);
    cJSON_AddBoolToObject(o, "conflict", S.conflict);
    cJSON *arr = cJSON_AddArrayToObject(o, "routes");
    int i = 0;
    const cJSON *r;
    cJSON_ArrayForEach(r, S.work) {
        cJSON *d = cJSON_Duplicate(r, true);
        cJSON_AddNumberToObject(d, "index", i);
        if (S.snap && i < S.snap->count) cJSON_AddNumberToObject(d, "hits", atomic_load(&S.snap->routes[i].hits));
        cJSON_AddItemToArray(arr, d);
        i++;
    }
    hs_mutex_unlock(S.lock);
    return o;
}

// Validates `candidate` (a full route array), makes it current and marks the profile dirty.
// Takes ownership of candidate.
static int commit_locked(cJSON *candidate, char *err, size_t n)
{
    char msg[256];
    if (!hs_routes_validate(candidate, msg, sizeof(msg))) {
        cJSON_Delete(candidate);
        return fail(err, n, HS_ERR_INVALID, "%s", msg);
    }
    hs_snapshot_t *s = hs_snapshot_build(candidate, S.profile, S.snap);
    if (!s) {
        cJSON_Delete(candidate);
        return fail(err, n, HS_ERR_NO_MEM, "out of memory building the route table");
    }
    set_snapshot(s);
    cJSON_Delete(S.work);
    S.work = candidate;
    S.dirty = true;
    collect_warnings(s);
    return HS_OK;
}

// Edits need an active profile and the card present (save/discard touch the card).
static int edit_ready_locked(char *err, size_t n)
{
    poll_locked(false);
    if (!S.profile[0]) return fail(err, n, HS_ERR_STATE, "no HTTP profile is active");
    if (!S.card_ok) return fail(err, n, HS_ERR_NO_CARD, "SD card not available");
    return HS_OK;
}

// The route is validated with its future index (for messages), then applied to a copy of
// S.work; commit_locked() re-validates the whole array (duplicates, count) before swapping.
int http_sim_set_route(const cJSON *route, int index, bool insert, char *err, size_t n)
{
    hs_mutex_lock(S.lock);
    int e = edit_ready_locked(err, n);
    int count = cJSON_GetArraySize(S.work);
    int at = index;
    if (e == HS_OK && index >= 0 && (index > count || (!insert && index == count))) {
        e = fail(err, n, HS_ERR_NOT_FOUND, "route index %d out of range (0..%d)", index, insert ? count : count - 1);
    }
    if (e == HS_OK && index < 0) {
        at = count;
        insert = true;
    }
    char msg[256];
    if (e == HS_OK && hs_route_validate(route, at, msg, sizeof(msg)) != HS_OK) {
        e = fail(err, n, HS_ERR_INVALID, "%s", msg);
    }
    if (e == HS_OK && index < 0) {
        // Upsert: same method and path replaces in place.
        int i = 0;
        const cJSON *r;
        cJSON_ArrayForEach(r, S.work) {
            if (hs_route_same(r, route)) { at = i; insert = false; break; }
            i++;
        }
    }
    if (e == HS_OK) {
        cJSON *cand = cJSON_Duplicate(S.work, true);
        cJSON *item = cJSON_Duplicate(route, true);
        if (!cand || !item) {
            cJSON_Delete(cand);
            cJSON_Delete(item);
            e = fail(err, n, HS_ERR_NO_MEM, "out of memory");
        } else {
            if (insert && at == count) cJSON_AddItemToArray(cand, item);
            else if (insert) cJSON_InsertItemInArray(cand, at, item);
            else cJSON_ReplaceItemInArray(cand, at, item);
            e = commit_locked(cand, err, n);
        }
    }
    hs_mutex_unlock(S.lock);
    return e == HS_OK ? at : e;
}

// By method + path: a throw-away route object is validated so the path is normalised the
// same way as in hs_route_same().
int http_sim_remove_route(int index, const char *method, const char *path, char *err, size_t n)
{
    hs_mutex_lock(S.lock);
    int e = edit_ready_locked(err, n);
    int count = cJSON_GetArraySize(S.work);
    if (e == HS_OK && index < 0) {
        cJSON *probe = cJSON_CreateObject();
        cJSON_AddStringToObject(probe, "method", method ? method : "");
        cJSON_AddStringToObject(probe, "path", path ? path : "");
        char msg[256];
        if (hs_route_validate(probe, 0, msg, sizeof(msg)) != HS_OK) {
            e = fail(err, n, HS_ERR_INVALID, "give an index, or a valid method and path");
        } else {
            int i = 0;
            const cJSON *r;
            cJSON_ArrayForEach(r, S.work) {
                if (hs_route_same(r, probe)) { index = i; break; }
                i++;
            }
            if (index < 0) e = fail(err, n, HS_ERR_NOT_FOUND, "no route %s %s", method, path);
        }
        cJSON_Delete(probe);
    } else if (e == HS_OK && index >= count) {
        e = fail(err, n, HS_ERR_NOT_FOUND, "route index %d out of range (0..%d)", index, count - 1);
    }
    if (e == HS_OK) {
        cJSON *cand = cJSON_Duplicate(S.work, true);
        if (!cand) e = fail(err, n, HS_ERR_NO_MEM, "out of memory");
        else {
            cJSON_DeleteItemFromArray(cand, index);
            e = commit_locked(cand, err, n);
        }
    }
    hs_mutex_unlock(S.lock);
    return e == HS_OK ? index : e;
}

// Forces a poll first so a change made on the card just now is seen. Refuses (HS_ERR_CONFLICT)
// without force when the card file changed since load, or when it is invalid (stale) and
// would be overwritten while the user may be fixing it. Keeps the file's form (bare array
// or {"routes": [...]}). After writing, the new size/mtime become the baseline so the save
// does not trigger its own reload.
int http_sim_save(bool force, char *err, size_t n)
{
    hs_mutex_lock(S.lock);
    int e = edit_ready_locked(err, n);
    char vp[HS_VPATH_MAX], tmp[HS_VPATH_MAX];
    if (e == HS_OK) {
        poll_locked(true);
        routes_vpath(S.profile, "", vp, sizeof(vp));
        routes_vpath(S.profile, ".tmp", tmp, sizeof(tmp));
        hs_stat_t st;
        int se = hs_fs_stat(vp, &st);
        bool exists = se == HS_OK && !st.is_dir;
        bool changed = exists != S.base_exists || (exists && (st.size != S.base.size || st.mtime != S.base.mtime));
        if ((S.conflict || changed) && !force) {
            S.conflict = true;
            e = fail(err, n, HS_ERR_CONFLICT, "routes.json changed on the SD card since it was loaded: "
                     "discard to load it, or save with force to overwrite it");
        } else if (S.stale && !force) {
            // The file on the card is invalid; the table in use is an older one.
            e = fail(err, n, HS_ERR_CONFLICT, "routes.json on the SD card is invalid: fix it and discard, "
                     "or save with force to replace it with the routes in use");
        }
    }
    char *text = NULL;
    if (e == HS_OK) {
        // The wrapper object only references S.work, so deleting it leaves S.work intact.
        cJSON *doc = S.top_array ? S.work : cJSON_CreateObject();
        if (!S.top_array && doc) cJSON_AddItemReferenceToObject(doc, "routes", S.work);
        text = doc ? cJSON_Print(doc) : NULL;
        if (!S.top_array) cJSON_Delete(doc);   // deletes only the reference
        if (!text) e = fail(err, n, HS_ERR_NO_MEM, "out of memory");
    }
    if (e == HS_OK) {
        // FAT cannot rename over an existing file: write .tmp (synced), remove the old file,
        // rename. If power fails in between, load_locked() recovers from the .tmp.
        size_t len = strlen(text);
        int we = hs_fs_write(tmp, text, len);
        if (we == HS_OK) {
            int re = hs_fs_remove(vp);
            if (re != HS_OK && re != HS_ERR_NOT_FOUND) we = re;
        }
        if (we == HS_OK) we = hs_fs_rename(tmp, vp);
        if (we != HS_OK) {
            e = fail(err, n, we, "could not write %s", vp);
        } else {
            hs_stat_t st;
            S.base_exists = hs_fs_stat(vp, &st) == HS_OK;
            S.base = S.base_exists ? st : (hs_stat_t){0};
            S.dirty = S.conflict = S.stale = false;
            S.error[0] = 0;
        }
        cJSON_free(text);
    }
    hs_mutex_unlock(S.lock);
    return e;
}

// Reloads routes.json from the card, dropping unsaved edits and clearing conflict.
int http_sim_discard(char *err, size_t n)
{
    hs_mutex_lock(S.lock);
    int e = edit_ready_locked(err, n);
    if (e == HS_OK) e = load_locked(S.profile, err, n);
    hs_mutex_unlock(S.lock);
    return e;
}

void http_sim_get_config(http_sim_config_t *out)
{
    hs_mutex_lock(S.lock);
    *out = S.cfg;
    hs_mutex_unlock(S.lock);
}

// Validates (ports non-zero, distinct when both are enabled, not reserved), lets the device
// layer apply it (start/stop/restart listeners), then stores it in S and in NVS as
// "http,https,http_port,https_port". Writes NVS: internal-stack task only.
int http_sim_configure(const http_sim_config_t *c, char *err, size_t n)
{
    if (!c->http_port || !c->https_port) return fail(err, n, HS_ERR_INVALID, "ports must be 1 to 65535");
    if (c->http_enabled && c->https_enabled && c->http_port == c->https_port) {
        return fail(err, n, HS_ERR_INVALID, "HTTP and HTTPS need different ports");
    }
    for (int i = 0; i < HTTP_SIM_MAX_RESERVED_PORTS && S.reserved[i]; i++) {
        if ((c->http_enabled && c->http_port == S.reserved[i]) || (c->https_enabled && c->https_port == S.reserved[i])) {
            return fail(err, n, HS_ERR_INVALID, "port %u is used by another service", S.reserved[i]);
        }
    }
    hs_mutex_lock(S.cfg_lock);
    http_sim_config_t old;
    http_sim_get_config(&old);
    int e = S.ops.apply_config ? S.ops.apply_config(&old, c, err, n) : HS_OK;
    if (e == HS_OK) {
        hs_mutex_lock(S.lock);
        S.cfg = *c;
        hs_mutex_unlock(S.lock);
        char buf[48];
        int len = snprintf(buf, sizeof(buf), "%d,%d,%u,%u", c->http_enabled, c->https_enabled, c->http_port, c->https_port);
        if (hs_kv_set("cfg", buf, (size_t)len) != HS_OK) e = fail(err, n, HS_ERR_IO, "applied, but could not save the configuration");
    }
    hs_mutex_unlock(S.cfg_lock);
    return e;
}

// Copy of the published identity info; never includes the private key.
cJSON *http_sim_tls_info(void)
{
    hs_mutex_lock(S.lock);
    hs_tls_info_t t = S.tls;
    hs_mutex_unlock(S.lock);
    cJSON *o = cJSON_CreateObject();
    if (!o) return NULL;
    cJSON_AddStringToObject(o, "source", t.source);
    if (t.fingerprint[0]) {
        cJSON_AddStringToObject(o, "sha256_fingerprint", t.fingerprint);
        cJSON_AddStringToObject(o, "not_before", t.not_before);
        cJSON_AddStringToObject(o, "not_after", t.not_after);
        cJSON_AddStringToObject(o, "subject", t.subject);
        cJSON_AddStringToObject(o, "sans", t.sans);
    }
    if (t.error[0]) cJSON_AddStringToObject(o, "error", t.error);
    return o;
}

// Device: delegated to hs_server_idf.c (asynchronous, restarts HTTPS).
int http_sim_tls_regenerate(char *err, size_t n)
{
    if (S.ops.tls_regenerate) return S.ops.tls_regenerate(err, n);
    // No device layer (host): regenerate the device certificate and publish its info.
    char base[HS_VPATH_MAX];
    char prof[HS_PROFILE_MAX + 1];
    hs_active_profile(prof, sizeof(prof));
    snprintf(base, sizeof(base), HS_HTTP_ROOT "/%s", prof);
    hs_pem_pair_t pair = {0};
    hs_tls_info_t info;
    int e = hs_tls_identity(prof[0] ? base : NULL, true, &pair, &info, err, n);
    hs_pem_pair_free(&pair);
    if (e == HS_OK) hs_tls_set_info(&info);
    return e;
}

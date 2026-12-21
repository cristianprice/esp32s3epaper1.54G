// Internal, portable parts of the HTTP(S) simulator: path rules, routes.json, snapshots,
// request handling and state. Host tests include this header directly.
#pragma once

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "cJSON.h"
#include "hs_port.h"
#include "http_sim.h"

#ifdef __cplusplus
extern "C" {
#endif

// ---- limits ----
#define HS_PATH_MAX          255           // normalised URL path
#define HS_URI_MAX           1024          // raw request target
#define HS_VPATH_MAX         256           // card path
#define HS_PROFILE_MAX       32
#define HS_MAX_ROUTES        128
#define HS_MAX_HEADERS       16
#define HS_HEADER_NAME_MAX   64
#define HS_HEADER_VALUE_MAX  1024
#define HS_INLINE_BODY_MAX   16384
#define HS_ROUTES_FILE_MAX   (256 * 1024)
#define HS_CONTENT_TYPE_MAX  128
#define HS_NAME_MAX          64
#define HS_BODY_FILE_MAX     200
#define HS_DELAY_MAX_MS      60000
#define HS_CHUNK             8192          // body streaming chunk
#define HS_REQ_BODY_MAX      (64 * 1024)   // request bodies above this get 413
#define HS_REQ_BODY_TIME_MS  10000         // time limit to drain a request body
#define HS_POLL_INTERVAL_MS  1000          // routes.json change check, at most this often
#define HS_HTTP_ROOT         "/http"

// ---- methods ----
enum {
    HS_M_GET = 1 << 0, HS_M_HEAD = 1 << 1, HS_M_POST = 1 << 2, HS_M_PUT = 1 << 3,
    HS_M_PATCH = 1 << 4, HS_M_DELETE = 1 << 5, HS_M_OPTIONS = 1 << 6,
    HS_M_ALL = 0x7f,
};
unsigned hs_method_bit(const char *name);           // 0 if unsupported
void hs_allow_string(unsigned mask, char *out, size_t n);   // "GET, HEAD, POST"

// ---- paths (hs_path.c) ----
// Normalises the path of a request target or route: decodes %XX once, collapses "//",
// drops "." segments and a trailing slash (reported in *trailing_slash).
// Rejects (HS_ERR_INVALID): no leading '/', "..", encoded traversal, backslash (raw or
// %5C), NUL and control characters, encoded '/' (%2F), bad %-escapes, > HS_PATH_MAX.
// The query (?...) and fragment (#...) must be stripped by the caller (hs_split_target).
int hs_path_normalize(const char *in, size_t len, char *out, size_t out_n, bool *trailing_slash);
// Splits "path?query#frag" -> length of the path part.
size_t hs_split_target(const char *uri);
// A relative card path (body_file): segments of safe FAT names, no "..", no leading '/'.
int hs_relpath_check(const char *rel, const char **why);
// A segment usable as a FAT file name (no :*?"<>|\, controls, not ending in '.' or ' ').
bool hs_fat_segment_ok(const char *seg, size_t len);
bool hs_profile_name_ok(const char *name);
const char *hs_mime_type(const char *name);         // by extension, default octet-stream
bool hs_accepts_gzip(const char *accept_encoding);

// ---- routes (hs_routes.c) ----
typedef struct {
    char *name;
    char *value;
} hs_header_t;

typedef struct {
    char *name;                 // optional label
    char *method_str;           // as written ("GET", "*")
    unsigned methods;           // HS_M_* mask (HS_M_ALL for "*")
    char *path_str;             // as written
    char *path;                 // normalised; for prefix routes without "/*" ("" = all)
    size_t path_len;
    bool prefix;
    int status;
    hs_header_t *headers;
    int header_count;
    char *content_type;         // NULL = default
    char *body;                 // inline body (may be NULL)
    size_t body_len;
    char *body_file;            // card path ("/http/p/x.json") or NULL
    uint32_t delay_ms;
    atomic_uint hits;           // requests served by this route
} hs_route_t;

typedef struct hs_snapshot {
    atomic_int refs;
    char profile[HS_PROFILE_MAX + 1];
    char base[HS_VPATH_MAX];    // "/http/<profile>" ("" = no profile)
    int count;
    hs_route_t *routes;
} hs_snapshot_t;

// Validates a routes.json document (object {"routes": [...]} or a bare array) and returns
// the route array (borrowed from doc). On error: message "<json path>: <problem>".
const cJSON *hs_routes_validate(const cJSON *doc, char *err, size_t n);
// Validates one route object; idx is used in messages ("routes[idx]...").
int hs_route_validate(const cJSON *r, int idx, char *err, size_t n);
// Same method string and same normalised path (both routes already validated).
bool hs_route_same(const cJSON *a, const cJSON *b);
// Parses text (with line/column for syntax errors) and validates. Returns the document.
cJSON *hs_routes_parse(const char *text, size_t len, char *err, size_t n);
// Compiles a validated route array into a snapshot with refs = 1.
hs_snapshot_t *hs_snapshot_build(const cJSON *routes, const char *profile, const hs_snapshot_t *prev);
void hs_snapshot_ref(hs_snapshot_t *s);
void hs_snapshot_unref(hs_snapshot_t *s);

// ---- request handling (hs_serve.c) ----
typedef struct {
    const char *method;          // "GET", ...
    const char *uri;             // raw request target ("/a/b?x=1")
    const char *accept_encoding; // NULL if absent
} hs_request_t;

typedef struct {
    // Sends len bytes; returns 0 or < 0 to abort (connection is then closed).
    int (*send)(void *ctx, const void *data, size_t len);
    void (*sleep_ms)(void *ctx, uint32_t ms);
    void *ctx;
} hs_sink_t;

typedef enum { HS_BODY_NONE, HS_BODY_INLINE, HS_BODY_FILE, HS_BODY_TEXT } hs_body_kind_t;

// What hs_decide() chose. Holds a snapshot reference and maybe an open file:
// release with hs_response_free().
typedef struct {
    int status;
    const hs_route_t *route;     // NULL for www/errors
    hs_snapshot_t *snap;
    unsigned allow;              // 405: allowed methods
    char location[HS_URI_MAX + 2];
    const char *content_type;
    bool gzip;                   // Content-Encoding: gzip
    bool vary;                   // Vary: Accept-Encoding
    bool head;                   // HEAD: headers only
    bool close;                  // Connection: close
    hs_body_kind_t body_kind;
    const char *body;            // inline or text body
    uint64_t body_len;
    hs_file_t *file;
    char file_path[HS_VPATH_MAX + 40];
    uint32_t delay_ms;
} hs_response_t;

void hs_decide(hs_snapshot_t *snap, const hs_request_t *req, hs_response_t *out);
void hs_response_free(hs_response_t *r);
// Formats the status line and headers into buf; returns the length or -1 if too small.
int hs_format_head(const hs_response_t *r, char *buf, size_t n);
const char *hs_reason(int status);

// Full request: poll for routes.json changes, pick the response, wait delay_ms, send head
// and body (in HS_CHUNK pieces). close_conn: the server should close the connection.
// Returns 0, or < 0 if sending failed.
int hs_serve(const hs_request_t *req, const hs_sink_t *sink, bool *close_conn);
// Same for a request that is refused before routing (400, 413, 503) - counts it, sends it.
int hs_serve_status(int status, bool close, const hs_sink_t *sink);

// ---- core state (hs_core.c) ----
int hs_core_init(const http_sim_init_t *init);   // loads config and active profile
void hs_core_deinit(void);                       // tests
hs_snapshot_t *hs_acquire(void);                 // polls (throttled), refs current snapshot
void hs_poll(bool force);                        // routes.json change detection
bool hs_card_ok(void);
void hs_count_response(const hs_response_t *r, int status, uint64_t bytes);
void hs_count_tls(bool handshake_ok);
const char *hs_active_profile(char *out, size_t n);

// Listener hooks the device layer installs (NULL on the host).
typedef struct {
    int (*apply_config)(const http_sim_config_t *old_cfg, const http_sim_config_t *new_cfg,
                        char *err, size_t n);
    void (*profile_changed)(void);                // restart HTTPS (identity may differ)
    void (*listener_status)(cJSON *http, cJSON *https);   // running, errors
    int (*tls_regenerate)(char *err, size_t n);
} hs_device_ops_t;
void hs_core_set_device_ops(const hs_device_ops_t *ops);

// ---- TLS identity (hs_tls.c, mbedTLS) ----
typedef struct {
    char *cert;                  // PEM, NUL terminated (len includes the NUL)
    size_t cert_len;
    char *key;
    size_t key_len;
} hs_pem_pair_t;
typedef struct {
    char source[16];             // "profile", "device", "none"
    char fingerprint[96];        // SHA-256, "AB:CD:..."
    char not_before[24];         // "2026-12-21T10:00:00Z"
    char not_after[24];
    char subject[128];
    char sans[192];              // "DNS:a, DNS:b, IP:1.2.3.4"
    char error[256];             // why the profile pair was not used, or generation failed
} hs_tls_info_t;
void hs_pem_pair_free(hs_pem_pair_t *p);
// Parses and checks a cert/key pair; fills info (fingerprint, validity, subject, SANs).
int hs_tls_check_pair(const hs_pem_pair_t *p, hs_tls_info_t *info, char *err, size_t n);
// Generates an ECDSA P-256 self-signed certificate valid from now - 1 h for 10 years.
// dns: NULL-terminated list; ip may be NULL.
int hs_tls_generate(const char *const *dns, const uint8_t *ip, time_t now, hs_pem_pair_t *out,
                    char *err, size_t n);
// The identity for a profile: tls/cert.pem + tls/key.pem when present and valid, else the
// device certificate from the key/value store, generated (and stored) when missing,
// unparsable or expired. Needs a valid wall clock to generate (HS_ERR_STATE otherwise).
int hs_tls_identity(const char *profile_base, bool regenerate, hs_pem_pair_t *out,
                    hs_tls_info_t *info, char *err, size_t n);
void hs_tls_set_info(const hs_tls_info_t *info);  // what the HTTPS listener uses now
bool hs_time_valid(time_t now);

#ifdef __cplusplus
}
#endif

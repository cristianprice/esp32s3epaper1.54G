// HTTP(S) device simulator (PLAN 13.2): serves a simulated site from /sdcard/http/<profile>/
// on its own HTTP (80) and HTTPS (443) listeners.
//
// Profile layout:
//   routes.json   ordered route list (see INTEGRATION.md for the schema and limits)
//   www/          document root for GET/HEAD that no route matches (index.html, .gz siblings)
//   tls/cert.pem  optional custom HTTPS identity (with tls/key.pem)
//
// The management functions below are what REST (/api/sim/http/...), MCP (http_sim_*) and the
// web app call. They are thread safe. Functions returning cJSON* return a new object the
// caller deletes (NULL only when out of memory). Functions returning int return HS_OK (0) or
// a negative HS_ERR_* code (hs_port.h) with a human-readable message in err.
// Suggested HTTP status for REST: http_sim_err_status().
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "cJSON.h"

#ifdef __cplusplus
extern "C" {
#endif

#define HTTP_SIM_DEFAULT_HTTP_PORT   80
#define HTTP_SIM_DEFAULT_HTTPS_PORT  443
#define HTTP_SIM_HTTP_CTRL_PORT      32781   // 8080 server uses 32780
#define HTTP_SIM_HTTPS_CTRL_PORT     32782
#define HTTP_SIM_MAX_RESERVED_PORTS  8

typedef struct {
    bool http_enabled;
    bool https_enabled;
    uint16_t http_port;
    uint16_t https_port;
} http_sim_config_t;

typedef struct {
    // TCP ports other services own (8080, 21, ...). configure() rejects them. 0-terminated.
    uint16_t reserved_ports[HTTP_SIM_MAX_RESERVED_PORTS];
} http_sim_init_t;

// ---- device life cycle (port_idf / hs_server_idf.c) ----
// Call after sd_service_start(), Wi-Fi/netif and NVS init. Loads the saved configuration
// and active profile, then starts the enabled listeners. Listeners are enabled by default
// when /sdcard/http exists; a card inserted later is picked up.
int http_sim_start(const http_sim_init_t *init);
// Stops both listeners (blocks on the server lock); worker tasks and timers stay.
void http_sim_stop(void);
// True once http_sim_start() got past the core init: the management API below may be used.
// Before that (or after a failed start) callers must not use it.
bool http_sim_started(void);

// ---- management API (portable core) ----
cJSON *http_sim_status(void);                        // profile, state, listeners, counters
cJSON *http_sim_list_profiles(void);                 // [{name, routes_json, www, tls}]
// Makes `name` the active profile and saves the choice in NVS, so call it from a task with an
// internal-RAM stack. HS_ERR_CONFLICT if the current profile has unsaved route edits (unless
// force); an invalid routes.json still selects the profile (www/ only, error in the status).
int http_sim_select_profile(const char *name, bool force, char *err, size_t n);
cJSON *http_sim_list_routes(void);                   // {profile, dirty, conflict, routes:[...]}
// Adds or replaces a route (a routes.json route object).
//   index >= 0, insert = false: replace routes[index]
//   index >= 0, insert = true:  insert before routes[index] (index == count appends)
//   index < 0:                  replace the route with the same method and path, else append
// Returns the route's index (>= 0) or HS_ERR_*.
int http_sim_set_route(const cJSON *route, int index, bool insert, char *err, size_t n);
// Removes routes[index], or (index < 0) the route with this method and path.
int http_sim_remove_route(int index, const char *method, const char *path, char *err, size_t n);
// Writes the routes to routes.json (.tmp, sync, replace). If the file changed on the card
// since it was loaded, fails with HS_ERR_CONFLICT unless force.
int http_sim_save(bool force, char *err, size_t n);
int http_sim_discard(char *err, size_t n);           // re-reads routes.json, drops edits
void http_sim_get_config(http_sim_config_t *out);  // current listener settings
int http_sim_configure(const http_sim_config_t *cfg, char *err, size_t n);  // saved in NVS
cJSON *http_sim_tls_info(void);                      // source, fingerprint, expiry, SANs, error
int http_sim_tls_regenerate(char *err, size_t n);    // new device certificate
// Runs a request through the simulator without a socket (web "test a route"): status,
// headers and the first max_body bytes of the body (base64 when binary).
cJSON *http_sim_test_request(const char *method, const char *uri, const char *accept_encoding,
                             size_t max_body);
int http_sim_err_status(int err);                    // HS_ERR_* -> 400/404/409/500/503

#ifdef __cplusplus
}
#endif

// Device HTTP server on port 8080: web app, REST API (/api/...) and MCP (/mcp).
//
// Services add their routes with http_server_register(), before or after
// http_server_start(); routes registered early are queued and installed at start. URIs use
// esp_http_server's wildcard matching ("/api/sd/*"); the first registered match wins, so
// register specific routes before wildcards of the same method. There is no catch-all route:
// the web app is served at "/" and unknown paths get a JSON 404.
//
// Handlers run one at a time in the server task (stack HTTP_SERVER_STACK). Bodies should be
// received into PSRAM with http_recv_body()/http_recv_json().
//
// Long transfers (SD card up- and downloads) must not hold that task: such a handler calls
// http_run_async(), which hands the request to one of HTTP_ASYNC_WORKERS worker tasks
// (esp_http_server async requests) and returns at once, so the web app and MCP keep being
// served on the other connections meanwhile. When every worker is busy the client gets 503.
// The workers' stacks are in PSRAM, so an async handler must never write flash or NVS
// (that runs with the cache off); SD card I/O (SDMMC) and sockets are fine.
//
// cJSON allocates from PSRAM (hooks installed by http_server_json_init(), called at start).
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include "cJSON.h"
#include "esp_err.h"
#include "esp_http_server.h"

#ifdef __cplusplus
extern "C" {
#endif

#define HTTP_SERVER_PORT        8080
#define HTTP_SERVER_CTRL_PORT   32780   // httpd control socket; other instances use others
#define HTTP_SERVER_MAX_ROUTES  112
#define HTTP_SERVER_STACK       7168    // high-water mark: ~2.7 KB used before MCP
#define HTTP_JSON_MAX_BODY      (64 * 1024)
#define HTTP_MAX_SOCKETS        7       // open connections on 8080
#define HTTP_ASYNC_WORKERS      2
#define HTTP_ASYNC_STACK        6144    // PSRAM; ~4 KB used by a transfer
#define HTTP_SEND_WAIT_S        10      // httpd send_wait_timeout
#ifndef HTTP_SEND_STALL_TIMEOUTS
#define HTTP_SEND_STALL_TIMEOUTS 3      // http_send_raw gives up after this many timeouts in a row (30 s)
#endif

// Queues (before start) or installs a route. The struct is copied; `uri` must stay valid.
esp_err_t http_server_register(const httpd_uri_t *route);
// Convenience: one route from parts.
esp_err_t http_server_route(const char *uri, httpd_method_t method, esp_err_t (*handler)(httpd_req_t *));

// Starts httpd and the async workers and installs the queued routes; a second call does
// nothing. ESP_ERR_NO_MEM or the httpd_start() error on failure.
esp_err_t http_server_start(void);
// The httpd handle, NULL before start.
httpd_handle_t http_server_handle(void);

// Runs fn(req) in a worker task. Call it from a handler and return its result. fn returns
// ESP_OK after sending a complete response, anything else to close the connection (for
// example when a request body was not read to the end).
typedef esp_err_t (*http_async_fn_t)(httpd_req_t *req);
esp_err_t http_run_async(httpd_req_t *req, http_async_fn_t fn);
// Like http_run_async() but sends nothing when it cannot dispatch: ESP_ERR_NOT_FINISHED when
// every worker is busy, ESP_ERR_NO_MEM; the caller then answers the request itself.
esp_err_t http_try_async(httpd_req_t *req, http_async_fn_t fn);
// Busy workers right now (0..HTTP_ASYNC_WORKERS).
int http_async_busy(void);

// Sends raw bytes on the request's connection (all of them). For handlers that write their
// own status line and headers (Content-Length, Range replies). ESP_FAIL when the peer is gone
// or has read nothing for HTTP_SEND_STALL_TIMEOUTS x HTTP_SEND_WAIT_S; the handler then
// returns ESP_FAIL so the connection is closed.
esp_err_t http_send_raw(httpd_req_t *req, const char *buf, size_t len);

// Installs the PSRAM-preferring cJSON allocator (idempotent).
void http_server_json_init(void);
void *http_psram_alloc(size_t size);   // PSRAM first, then internal RAM
void http_psram_free(void *p);

// ---- helpers for handlers ----

// Sends `obj` as application/json with the given status ("200 OK" when NULL) and frees it.
esp_err_t http_send_json(httpd_req_t *req, const char *status, cJSON *obj);
// {"error": msg} with an HTTP status such as "400 Bad Request".
esp_err_t http_send_error(httpd_req_t *req, const char *status, const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));
// {"ok": true} plus optional message.
esp_err_t http_send_ok(httpd_req_t *req, const char *msg);

// Receives the whole body (Content-Length required, <= max) into a NUL-terminated PSRAM
// buffer. On failure an error response has already been sent and *out is NULL.
// Exception: ESP_FAIL (connection failed or the body came too slowly) sends nothing; the handler
// then returns ESP_FAIL so the connection is closed.
esp_err_t http_recv_body(httpd_req_t *req, size_t max, char **out, size_t *len);
// Receives and parses a JSON object body (HTTP_JSON_MAX_BODY). On failure an error response
// has been sent and NULL is returned. An empty body gives an empty object.
cJSON *http_recv_json(httpd_req_t *req);

// Query parameter helpers: true if present (value URL-decoded into buf).
bool http_query_str(httpd_req_t *req, const char *key, char *buf, size_t len);
bool http_query_int(httpd_req_t *req, const char *key, long *out);

#ifdef __cplusplus
}
#endif

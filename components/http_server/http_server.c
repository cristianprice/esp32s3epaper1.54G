// esp_http_server wrapper for port 8080; see http_server.h for the usage rules.
//
// Tasks: handlers run in the httpd task, one at a time; http_run_async() hands long requests to
// HTTP_ASYNC_WORKERS worker tasks ("http_io0", ...) whose stacks are in PSRAM.
//
// Locking: s_mtx (created on first use) serialises route registration and server start
// (s_pending, s_routes, s_route_count, s_server). The Connection: close flags s_req_close and
// s_req_async are only touched in the httpd task.
//
// Memory: the route tables are static .bss in PSRAM (EXT_RAM_BSS_ATTR); request bodies, query
// strings and cJSON trees are allocated PSRAM first.
#include "http_server.h"

#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "freertos/idf_additions.h"
#include "json_depth.h"

static const char *TAG = "http";

#define RECV_TIMEOUT_RETRIES 5   // httpd_req_recv timeouts (10 s each) tolerated per body, in total
// Whole-body deadline (slow-drip clients): BODY_TIME_BASE_S plus 1 s per BODY_MIN_RATE bytes.
#define BODY_TIME_BASE_S     30
#define BODY_MIN_RATE        2048

static httpd_handle_t s_server;
// PSRAM: written before start, read once by http_server_start() (httpd copies each route).
EXT_RAM_BSS_ATTR static httpd_uri_t s_pending[HTTP_SERVER_MAX_ROUTES];
static size_t s_pending_count;
static size_t s_route_count;
static SemaphoreHandle_t s_mtx;
static bool s_json_hooks;

// ---- memory ----

// PSRAM first, any internal memory as the fallback.
void *http_psram_alloc(size_t size)
{
    return heap_caps_malloc_prefer(size, 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT, MALLOC_CAP_DEFAULT);
}

void http_psram_free(void *p)
{
    heap_caps_free(p);
}

void http_server_json_init(void)
{
    if (!s_json_hooks) {
        cJSON_Hooks hooks = { .malloc_fn = http_psram_alloc, .free_fn = http_psram_free };
        cJSON_InitHooks(&hooks);
        s_json_hooks = true;
    }
}

// ---- registration ----

// Registration mutex, created on first use.
static void lock(void)
{
    if (s_mtx == NULL) {
        s_mtx = xSemaphoreCreateMutex();
    }
    xSemaphoreTake(s_mtx, portMAX_DELAY);
}

static void unlock(void)
{
    xSemaphoreGive(s_mtx);
}

// ---- Connection: close ----
// esp_http_server keeps every connection open. Each (non-WebSocket) route is installed through
// dispatch(), which runs the real handler and, when the request said "Connection: close",
// adds that header to the response and closes the session once the response is out. These
// flags are only touched in the httpd task (handlers run one at a time).
EXT_RAM_BSS_ATTR static httpd_uri_t s_routes[HTTP_SERVER_MAX_ROUTES];  // originals, read by dispatch()
static bool s_req_close;     // the request being handled asked for Connection: close
static bool s_req_async;     // its handler passed it to an async worker

// True if the Connection header lists the "close" option. The header is a comma-separated
// list of case-insensitive options (RFC 9110 section 7.6.1).
static bool wants_close(httpd_req_t *req)
{
    char v[24];
    if (httpd_req_get_hdr_value_str(req, "Connection", v, sizeof v) != ESP_OK) {
        return false;  // absent (HTTP/1.1 default keep-alive) or too long to be "close"
    }
    for (char *t = strtok(v, ", \t"); t != NULL; t = strtok(NULL, ", \t")) {
        if (strcasecmp(t, "close") == 0) {
            return true;
        }
    }
    return false;
}

// Handler installed for every non-WebSocket route. req->user_ctx points at the original route in
// s_routes; its own user_ctx is restored before its handler runs. After a "close" request the
// connection is closed once the response is out (RFC 9112 section 9.6), unless the handler went
// async (then the worker closes it) or failed (httpd closes it anyway).
static esp_err_t dispatch(httpd_req_t *req)
{
    const httpd_uri_t *r = req->user_ctx;
    req->user_ctx = r->user_ctx;
    s_req_close = wants_close(req);
    s_req_async = false;
    if (s_req_close) {
        httpd_resp_set_hdr(req, "Connection", "close");
    }
    const esp_err_t err = r->handler(req);
    if (s_req_close && err == ESP_OK && !s_req_async) {
        httpd_sess_trigger_close(req->handle, httpd_req_to_sockfd(req));
    }
    s_req_close = false;
    return err;
}

// Registers one route with httpd, wrapped in dispatch() unless it is a WebSocket route.
// Caller holds s_mtx and the server is running.
static esp_err_t install(const httpd_uri_t *route)
{
    if (s_route_count >= HTTP_SERVER_MAX_ROUTES) {
        ESP_LOGE(TAG, "route %s: more than %d routes", route->uri, HTTP_SERVER_MAX_ROUTES);
        return ESP_ERR_NO_MEM;
    }
    httpd_uri_t reg = *route;
    if (!route->is_websocket) {
        s_routes[s_route_count] = *route;
        reg.handler = dispatch;
        reg.user_ctx = &s_routes[s_route_count];
    }
    esp_err_t err = httpd_register_uri_handler(s_server, &reg);
    if (err == ESP_OK) {
        s_route_count++;
    } else {
        ESP_LOGE(TAG, "route %s (method %d): %s", route->uri, route->method, esp_err_to_name(err));
    }
    return err;
}

esp_err_t http_server_register(const httpd_uri_t *route)
{
    if (route == NULL || route->uri == NULL || route->handler == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    lock();
    esp_err_t err = ESP_OK;
    if (s_server != NULL) {
        err = install(route);
    } else if (s_pending_count < HTTP_SERVER_MAX_ROUTES) {
        s_pending[s_pending_count++] = *route;
    } else {
        err = ESP_ERR_NO_MEM;
    }
    unlock();
    return err;
}

esp_err_t http_server_route(const char *uri, httpd_method_t method, esp_err_t (*handler)(httpd_req_t *))
{
    const httpd_uri_t r = { .uri = uri, .method = method, .handler = handler };
    return http_server_register(&r);
}

httpd_handle_t http_server_handle(void)
{
    return s_server;
}

// ---- responses ----

// CORS open to any origin and no caching, on every JSON response.
static void common_headers(httpd_req_t *req)
{
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
}

// When the JSON cannot be printed (out of memory) a fixed 500 body is sent instead.
esp_err_t http_send_json(httpd_req_t *req, const char *status, cJSON *obj)
{
    char *text = obj ? cJSON_PrintUnformatted(obj) : NULL;
    cJSON_Delete(obj);
    if (text == NULL) {
        httpd_resp_set_status(req, "500 Internal Server Error");
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_sendstr(req, "{\"error\":\"out of memory\"}");
    }
    common_headers(req);
    httpd_resp_set_status(req, status ? status : "200 OK");
    httpd_resp_set_type(req, "application/json");
    esp_err_t err = httpd_resp_send(req, text, (ssize_t)strlen(text));
    cJSON_free(text);
    return err;
}

esp_err_t http_send_error(httpd_req_t *req, const char *status, const char *fmt, ...)
{
    char msg[160];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    ESP_LOGW(TAG, "%s %s: %s", status, req->uri, msg);
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "error", msg);
    return http_send_json(req, status, o);
}

esp_err_t http_send_ok(httpd_req_t *req, const char *msg)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "ok", true);
    if (msg) {
        cJSON_AddStringToObject(o, "message", msg);
    }
    return http_send_json(req, NULL, o);
}

// ---- requests ----

// Returns ESP_ERR_INVALID_SIZE (413 sent), ESP_ERR_NO_MEM (503 sent) or ESP_FAIL (receive
// failed or too slow, nothing sent; the handler returns ESP_FAIL so httpd closes the socket).
esp_err_t http_recv_body(httpd_req_t *req, size_t max, char **out, size_t *len)
{
    *out = NULL;
    *len = 0;
    const size_t n = req->content_len;
    if (n > max) {
        http_send_error(req, "413 Payload Too Large", "body %u B exceeds the %u B limit", (unsigned)n, (unsigned)max);
        return ESP_ERR_INVALID_SIZE;
    }
    char *buf = http_psram_alloc(n + 1);
    if (buf == NULL) {
        http_send_error(req, "503 Service Unavailable", "out of memory");
        return ESP_ERR_NO_MEM;
    }
    size_t got = 0;
    int timeouts = 0;
    const int64_t deadline = esp_timer_get_time() + ((int64_t)BODY_TIME_BASE_S + (int64_t)(n / BODY_MIN_RATE)) * 1000000;
    while (got < n) {
        int r = httpd_req_recv(req, buf + got, n - got);
        if (r == HTTPD_SOCK_ERR_TIMEOUT && ++timeouts <= RECV_TIMEOUT_RETRIES) {
            continue;
        }
        if (r > 0 && esp_timer_get_time() > deadline) {
            http_psram_free(buf);
            ESP_LOGW(TAG, "%s: body too slow (%u/%u B), closing", req->uri, (unsigned)got, (unsigned)n);
            // httpd would drain the rest of the body in its own task: cut the connection instead.
            shutdown(httpd_req_to_sockfd(req), SHUT_RDWR);
            return ESP_FAIL;
        }
        if (r <= 0) {
            http_psram_free(buf);
            ESP_LOGW(TAG, "%s: receive failed at %u/%u B", req->uri, (unsigned)got, (unsigned)n);
            return ESP_FAIL;  // the socket is closed by the caller returning ESP_FAIL
        }
        got += (size_t)r;
    }
    buf[n] = '\0';
    *out = buf;
    *len = n;
    return ESP_OK;
}

// The depth pre-scan runs before cJSON, which recurses once per nesting level (json_depth.h).
cJSON *http_recv_json(httpd_req_t *req)
{
    if (req->content_len == 0) {
        return cJSON_CreateObject();
    }
    char *body;
    size_t len;
    if (http_recv_body(req, HTTP_JSON_MAX_BODY, &body, &len) != ESP_OK) {
        return NULL;
    }
    if (json_too_deep(body, len, JSON_DEPTH_MAX)) {
        http_psram_free(body);
        http_send_error(req, "400 Bad Request", "JSON nested deeper than %d levels", JSON_DEPTH_MAX);
        return NULL;
    }
    cJSON *o = cJSON_ParseWithLength(body, len);
    http_psram_free(body);
    if (!cJSON_IsObject(o)) {
        cJSON_Delete(o);
        http_send_error(req, "400 Bad Request", "body must be a JSON object");
        return NULL;
    }
    return o;
}

// In-place form decoding: '+' becomes a space and %XX a byte; a malformed % sequence is kept.
static void url_decode(char *s)
{
    char *w = s;
    for (const char *r = s; *r; r++) {
        if (*r == '+') {
            *w++ = ' ';
        } else if (*r == '%' && isxdigit((unsigned char)r[1]) && isxdigit((unsigned char)r[2])) {
            const char hex[3] = { r[1], r[2], 0 };
            *w++ = (char)strtol(hex, NULL, 16);
            r += 2;
        } else {
            *w++ = *r;
        }
    }
    *w = '\0';
}

// The query string is copied to a temporary PSRAM buffer. false also when the value does not
// fit in buf or memory is short.
bool http_query_str(httpd_req_t *req, const char *key, char *buf, size_t len)
{
    const size_t qlen = httpd_req_get_url_query_len(req);
    if (qlen == 0) {
        return false;
    }
    char *q = http_psram_alloc(qlen + 1);
    if (q == NULL) {
        return false;
    }
    bool found = httpd_req_get_url_query_str(req, q, qlen + 1) == ESP_OK &&
                 httpd_query_key_value(q, key, buf, len) == ESP_OK;
    http_psram_free(q);
    if (found) {
        url_decode(buf);
    }
    return found;
}

// The whole value must be a base-10 integer; *out is untouched otherwise.
bool http_query_int(httpd_req_t *req, const char *key, long *out)
{
    char buf[24];
    if (!http_query_str(req, key, buf, sizeof buf)) {
        return false;
    }
    char *end;
    long v = strtol(buf, &end, 10);
    if (end == buf || *end != '\0') {
        return false;
    }
    *out = v;
    return true;
}

// ---- async workers ----

// One request handed to a worker; req is the copy made by httpd_req_async_handler_begin().
typedef struct {
    httpd_req_t *req;
    http_async_fn_t fn;
    bool close;  // the request asked for Connection: close
} async_job_t;

static QueueHandle_t s_async_q;
static SemaphoreHandle_t s_async_free;   // counts idle workers

// Worker loop: runs a job, closes the session after an error or a Connection: close request,
// completes the async request (httpd may then reuse the socket) and marks itself idle.
static void async_worker(void *arg)
{
    (void)arg;
    for (;;) {
        async_job_t job;
        if (xQueueReceive(s_async_q, &job, portMAX_DELAY) != pdTRUE) {
            continue;
        }
        esp_err_t err = job.fn(job.req);
        if (err != ESP_OK || job.close) {
            httpd_sess_trigger_close(job.req->handle, httpd_req_to_sockfd(job.req));
        }
        httpd_req_async_handler_complete(job.req);
        xSemaphoreGive(s_async_free);
    }
}

// Job queue, counting semaphore of idle workers and the worker tasks (priority 5).
static esp_err_t async_init(void)
{
    s_async_q = xQueueCreate(HTTP_ASYNC_WORKERS, sizeof(async_job_t));
    s_async_free = xSemaphoreCreateCounting(HTTP_ASYNC_WORKERS, HTTP_ASYNC_WORKERS);
    if (s_async_q == NULL || s_async_free == NULL) {
        return ESP_ERR_NO_MEM;
    }
    for (int i = 0; i < HTTP_ASYNC_WORKERS; i++) {
        char name[12];
        snprintf(name, sizeof name, "http_io%d", i);
        // PSRAM stacks: async handlers must not write flash or NVS (see http_server.h).
        if (xTaskCreatePinnedToCoreWithCaps(async_worker, name, HTTP_ASYNC_STACK, NULL, 5, NULL, tskNO_AFFINITY,
                                            MALLOC_CAP_SPIRAM) != pdPASS) {
            return ESP_ERR_NO_MEM;
        }
    }
    return ESP_OK;
}

int http_async_busy(void)
{
    return s_async_free ? HTTP_ASYNC_WORKERS - (int)uxSemaphoreGetCount(s_async_free) : 0;
}

// Called from a handler in the httpd task (it reads s_req_close). Taking s_async_free without
// waiting reserves an idle worker before the request is detached from httpd.
esp_err_t http_try_async(httpd_req_t *req, http_async_fn_t fn)
{
    if (s_async_q == NULL || xSemaphoreTake(s_async_free, 0) != pdTRUE) {
        return ESP_ERR_NOT_FINISHED;
    }
    async_job_t job = { .fn = fn, .close = s_req_close };
    if (httpd_req_async_handler_begin(req, &job.req) != ESP_OK) {
        xSemaphoreGive(s_async_free);
        return ESP_ERR_NO_MEM;
    }
    s_req_async = true;  // the worker closes the session if asked (dispatch() must not)
    xQueueSend(s_async_q, &job, portMAX_DELAY);  // a free worker exists, so this never blocks long
    return ESP_OK;
}

esp_err_t http_run_async(httpd_req_t *req, http_async_fn_t fn)
{
    const esp_err_t err = http_try_async(req, fn);
    if (err == ESP_ERR_NOT_FINISHED) {
        httpd_resp_set_hdr(req, "Retry-After", "5");
        return http_send_error(req, "503 Service Unavailable", "%d file transfers already running; retry later",
                               HTTP_ASYNC_WORKERS);
    }
    if (err != ESP_OK) {
        return http_send_error(req, "503 Service Unavailable", "out of memory");
    }
    return ESP_OK;
}

esp_err_t http_send_raw(httpd_req_t *req, const char *buf, size_t len)
{
    int timeouts = 0;  // consecutive: each is send_wait_timeout (10 s) without progress
    while (len > 0) {
        int n = httpd_send(req, buf, len);
        if (n == HTTPD_SOCK_ERR_TIMEOUT && ++timeouts < HTTP_SEND_STALL_TIMEOUTS) {
            continue;
        }
        if (n <= 0) {
            if (n == HTTPD_SOCK_ERR_TIMEOUT) {
                ESP_LOGW(TAG, "%s: peer stopped reading (%d s without progress), dropping it", req->uri,
                         HTTP_SEND_STALL_TIMEOUTS * HTTP_SEND_WAIT_S);
            }
            return ESP_FAIL;
        }
        timeouts = 0;
        buf += n;
        len -= (size_t)n;
    }
    return ESP_OK;
}

// ---- server ----

// 404 handler for unmatched URIs. It does not go through dispatch(), so it handles
// Connection: close itself.
static esp_err_t not_found(httpd_req_t *req, httpd_err_code_t code)
{
    (void)code;
    const bool close = wants_close(req);
    if (close) {
        httpd_resp_set_hdr(req, "Connection", "close");
    }
    const esp_err_t err = http_send_error(req, "404 Not Found", "no such resource: %s", req->uri);
    if (close && err == ESP_OK) {
        httpd_sess_trigger_close(req->handle, httpd_req_to_sockfd(req));
    }
    return err;
}

// Starts the async workers and httpd, then installs the routes queued so far. Idempotent.
// lru_purge_enable lets httpd close the least recently used connection when all
// HTTP_MAX_SOCKETS are in use; recv_wait_timeout is per httpd_req_recv call.
esp_err_t http_server_start(void)
{
    http_server_json_init();
    lock();
    if (s_server != NULL) {
        unlock();
        return ESP_OK;
    }
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.server_port = HTTP_SERVER_PORT;
    cfg.ctrl_port = HTTP_SERVER_CTRL_PORT;
    cfg.stack_size = HTTP_SERVER_STACK;
    cfg.max_uri_handlers = HTTP_SERVER_MAX_ROUTES + 1;
    cfg.max_open_sockets = HTTP_MAX_SOCKETS;
    cfg.lru_purge_enable = true;
    cfg.max_resp_headers = 10;  // default 8; dispatch() may add "Connection: close"
    cfg.recv_wait_timeout = 10;
    cfg.send_wait_timeout = HTTP_SEND_WAIT_S;
    cfg.uri_match_fn = httpd_uri_match_wildcard;

    esp_err_t err = async_init();
    if (err != ESP_OK) {
        unlock();
        return err;
    }
    err = httpd_start(&s_server, &cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "httpd_start on %d failed: %s", cfg.server_port, esp_err_to_name(err));
        s_server = NULL;
        unlock();
        return err;
    }
    for (size_t i = 0; i < s_pending_count; i++) {
        install(&s_pending[i]);
    }
    s_pending_count = 0;
    // No catch-all route (an "OPTIONS /*" would turn every unknown path into a 405): the
    // web app is same-origin, and /mcp answers its own CORS preflight.
    httpd_register_err_handler(s_server, HTTPD_404_NOT_FOUND, not_found);
    ESP_LOGI(TAG, "listening on %d, %u routes (max %d), stack %d", cfg.server_port,
             (unsigned)s_route_count, HTTP_SERVER_MAX_ROUTES, HTTP_SERVER_STACK);
    unlock();
    return ESP_OK;
}

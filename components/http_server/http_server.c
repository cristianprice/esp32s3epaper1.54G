#include "http_server.h"

#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

static const char *TAG = "http";

#define RECV_TIMEOUT_RETRIES 5

static httpd_handle_t s_server;
static httpd_uri_t s_pending[HTTP_SERVER_MAX_ROUTES];
static size_t s_pending_count;
static size_t s_route_count;
static SemaphoreHandle_t s_mtx;
static bool s_json_hooks;

// ---- memory ----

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

static esp_err_t install(const httpd_uri_t *route)
{
    esp_err_t err = httpd_register_uri_handler(s_server, route);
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

static void common_headers(httpd_req_t *req)
{
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
}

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
    while (got < n) {
        int r = httpd_req_recv(req, buf + got, n - got);
        if (r == HTTPD_SOCK_ERR_TIMEOUT && ++timeouts <= RECV_TIMEOUT_RETRIES) {
            continue;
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
    cJSON *o = cJSON_ParseWithLength(body, len);
    http_psram_free(body);
    if (!cJSON_IsObject(o)) {
        cJSON_Delete(o);
        http_send_error(req, "400 Bad Request", "body must be a JSON object");
        return NULL;
    }
    return o;
}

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

// ---- server ----

static esp_err_t not_found(httpd_req_t *req, httpd_err_code_t code)
{
    (void)code;
    return http_send_error(req, "404 Not Found", "no such resource: %s", req->uri);
}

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
    cfg.max_open_sockets = 6;
    cfg.lru_purge_enable = true;
    cfg.recv_wait_timeout = 10;
    cfg.send_wait_timeout = 10;
    cfg.uri_match_fn = httpd_uri_match_wildcard;

    esp_err_t err = httpd_start(&s_server, &cfg);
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

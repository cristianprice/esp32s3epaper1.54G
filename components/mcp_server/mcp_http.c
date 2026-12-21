/**
 * @file mcp_http.c
 * @brief MCP Streamable HTTP transport on the device's shared 8080 server (http_server).
 *
 * POST /mcp     JSON-RPC message or batch -> application/json reply (or 202)
 * GET  /mcp     405: no server-initiated SSE stream
 * DELETE /mcp   200: sessions are stateless, nothing to tear down
 * OPTIONS /mcp  CORS preflight
 *
 * Bodies are received into PSRAM up to CONFIG_MCP_MAX_BODY_KB. Each body is executed under
 * one mutex, so tool calls run strictly one at a time in arrival order. They run in the
 * http_server task (HTTP_SERVER_STACK), so a slow tool (wifi_scan, up to 15 s) also holds
 * the web app and REST requests for that time.
 */
#include "mcp_internal.h"

#include <stdio.h>
#include <string.h>
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "http_server.h"
#include "sdkconfig.h"

static const char *TAG = "mcp_http";

#define MAX_BODY ((size_t)CONFIG_MCP_MAX_BODY_KB * 1024)
#define RECV_TIMEOUT_RETRIES 5

static char s_session_id[33];
static uint32_t s_req_count;
static SemaphoreHandle_t s_run_mtx;
static bool s_registered;

static void set_common_headers(httpd_req_t *req)
{
    httpd_resp_set_hdr(req, "Mcp-Session-Id", s_session_id);
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_set_hdr(req, "Access-Control-Expose-Headers", "Mcp-Session-Id");
}

static esp_err_t send_json(httpd_req_t *req, const char *status, const char *json, size_t len)
{
    set_common_headers(req);
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, json, (ssize_t)len);
}

/** Sends a transport-level JSON-RPC error (id null) with the given HTTP status. */
static esp_err_t send_rpc_error(httpd_req_t *req, const char *status, int code, const char *msg)
{
    ESP_LOGW(TAG, "%s: %s", status, msg);
    char *json = mcp_rpc_error_json(code, msg);
    esp_err_t err;
    if (json) {
        err = send_json(req, status, json, strlen(json));
        mcp_free(json);
    } else {
        httpd_resp_set_status(req, status);
        err = httpd_resp_send(req, NULL, 0);
    }
    return err;
}

/** Receives exactly `len` bytes, tolerating a few socket timeouts. */
static esp_err_t recv_body(httpd_req_t *req, char *buf, size_t len)
{
    size_t got = 0;
    int timeouts = 0;
    while (got < len) {
        int n = httpd_req_recv(req, buf + got, len - got);
        if (n == HTTPD_SOCK_ERR_TIMEOUT && ++timeouts <= RECV_TIMEOUT_RETRIES) {
            continue;
        }
        if (n <= 0) {
            ESP_LOGW(TAG, "recv failed at %u/%u B (%d)", (unsigned)got, (unsigned)len, n);
            return ESP_FAIL;
        }
        got += (size_t)n;
    }
    return ESP_OK;
}

static esp_err_t post_mcp(httpd_req_t *req)
{
    uint32_t n = ++s_req_count;
    size_t len = req->content_len;

    if (len == 0) {
        return send_rpc_error(req, "411 Length Required", -32600,
                              "Request body with Content-Length required");
    }
    if (len > MAX_BODY) {
        char msg[96];
        snprintf(msg, sizeof(msg), "Request body %u B exceeds the %u B limit", (unsigned)len,
                 (unsigned)MAX_BODY);
        return send_rpc_error(req, "413 Payload Too Large", -32600, msg);
    }
    char *body = mcp_alloc(len + 1);
    if (!body) {
        return send_rpc_error(req, "503 Service Unavailable", -32603,
                              "Out of memory receiving request");
    }
    int64_t t0 = esp_timer_get_time();
    if (recv_body(req, body, len) != ESP_OK) {
        mcp_free(body);
        return ESP_FAIL;  /* closes the socket */
    }
    body[len] = '\0';
    int64_t t_recv = esp_timer_get_time();

    char *out = NULL;
    size_t out_len = 0;
    if (xSemaphoreTake(s_run_mtx, pdMS_TO_TICKS(CONFIG_MCP_LOCK_WAIT_MS)) != pdTRUE) {
        mcp_free(body);
        return send_rpc_error(req, "503 Service Unavailable", -32603, "Device busy: previous request still running");
    }
    mcp_rpc_handle(body, len, &out, &out_len);
    xSemaphoreGive(s_run_mtx);
    mcp_free(body);
    int64_t t_exec = esp_timer_get_time();

    esp_err_t err;
    if (!out) {
        /* Only notifications / responses: acknowledge without a body. */
        set_common_headers(req);
        httpd_resp_set_status(req, "202 Accepted");
        err = httpd_resp_send(req, NULL, 0);
    } else {
        err = send_json(req, "200 OK", out, out_len);
        mcp_free(out);
    }
    ESP_LOGI(TAG, "#%lu %u B in -> %u B out (recv %lld, exec %lld, send %lld ms)%s",
             (unsigned long)n, (unsigned)len, (unsigned)out_len,
             (long long)(t_recv - t0) / 1000, (long long)(t_exec - t_recv) / 1000,
             (long long)(esp_timer_get_time() - t_exec) / 1000,
             err == ESP_OK ? "" : " SEND FAILED");
    return err;
}

static esp_err_t get_mcp(httpd_req_t *req)
{
    /* No server->client stream; MCP allows answering 405 here. */
    set_common_headers(req);
    httpd_resp_set_status(req, "405 Method Not Allowed");
    httpd_resp_set_hdr(req, "Allow", "POST, DELETE, OPTIONS");
    return httpd_resp_send(req, NULL, 0);
}

static esp_err_t delete_mcp(httpd_req_t *req)
{
    ESP_LOGI(TAG, "session closed by client");
    set_common_headers(req);
    return httpd_resp_send(req, NULL, 0);
}

static esp_err_t options_mcp(httpd_req_t *req)
{
    set_common_headers(req);
    httpd_resp_set_status(req, "204 No Content");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Methods", "POST, GET, DELETE, OPTIONS");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Headers",
                       "Content-Type, Accept, Mcp-Session-Id, Mcp-Protocol-Version, Authorization");
    return httpd_resp_send(req, NULL, 0);
}

esp_err_t mcp_server_register_http(void)
{
    if (s_registered) {
        return ESP_OK;
    }
    mcp_mem_init();
    s_run_mtx = xSemaphoreCreateMutex();
    if (!s_run_mtx) {
        return ESP_ERR_NO_MEM;
    }
    snprintf(s_session_id, sizeof(s_session_id), "%08lx%08lx%08lx%08lx",
             (unsigned long)esp_random(), (unsigned long)esp_random(),
             (unsigned long)esp_random(), (unsigned long)esp_random());
    const httpd_uri_t uris[] = {
        {.uri = "/mcp", .method = HTTP_POST, .handler = post_mcp},
        {.uri = "/mcp", .method = HTTP_GET, .handler = get_mcp},
        {.uri = "/mcp", .method = HTTP_DELETE, .handler = delete_mcp},
        {.uri = "/mcp", .method = HTTP_OPTIONS, .handler = options_mcp},
    };
    esp_err_t first = ESP_OK;
    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++) {
        esp_err_t err = http_server_register(&uris[i]);
        if (err != ESP_OK && first == ESP_OK) {
            first = err;
        }
    }
    s_registered = first == ESP_OK;
    ESP_LOGI(TAG, "MCP at /mcp: %u tools, body limit %u KB", (unsigned)mcp_registry_count(),
             (unsigned)CONFIG_MCP_MAX_BODY_KB);
    return first;
}

/**
 * @file mcp_http.c
 * @brief MCP Streamable HTTP transport on the device's shared 8080 server (http_server).
 *
 * POST /mcp     JSON-RPC message or batch -> application/json reply (or 202)
 * GET  /mcp     405: no server-initiated SSE stream
 * DELETE /mcp   200: sessions are stateless, nothing to tear down
 * OPTIONS /mcp  CORS preflight
 *
 * Limits (PSRAM): one body may be up to CONFIG_MCP_MAX_BODY_KB (else 413 and a JSON-RPC
 * error naming the limit); all bodies being received or executed together may use
 * CONFIG_MCP_MAX_INFLIGHT_KB (else 503 "device memory busy, retry"). Both are checked from
 * Content-Length before anything is allocated; a refused body is not stored (see refuse()).
 *
 * Small bodies (<= CONFIG_MCP_INLINE_MAX_KB) are received and executed in the http_server
 * task. Larger ones are received by an http_server async worker (PSRAM stack, no flash
 * writes there) and executed by the "mcp" task (internal stack, since tools may write NVS),
 * so the web app keeps answering while a megabyte arrives. Execution is serialised by one
 * mutex: tool calls run strictly one at a time.
 */
#include "board.h"
#include "mcp_internal.h"

#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "http_server.h"
#include "json_depth.h"
#include "sdkconfig.h"

static const char *TAG = "mcp_http";

#define MAX_BODY        ((size_t)CONFIG_MCP_MAX_BODY_KB * 1024)
#define INFLIGHT_BUDGET ((size_t)CONFIG_MCP_MAX_INFLIGHT_KB * 1024)
#define INLINE_MAX      ((size_t)CONFIG_MCP_INLINE_MAX_KB * 1024)
#define RECV_TIMEOUT_RETRIES 5
/* Whole-body deadline (slow-drip clients): BODY_TIME_BASE_S plus 1 s per BODY_MIN_RATE bytes. */
#define BODY_TIME_BASE_S     30
#define BODY_MIN_RATE        2048
#define EXEC_BUSY       ((size_t)-1)
#define DRAIN_MAX       ((size_t)4 * 1024 * 1024)   // refused bodies up to this are read and dropped
#define DRAIN_CHUNK     ((size_t)16 * 1024)
/* Inline requests wait at most this long for a running one (in httpd: the web app waits too). */
#define INLINE_LOCK_WAIT_MS (CONFIG_MCP_LOCK_WAIT_MS < 2000 ? CONFIG_MCP_LOCK_WAIT_MS : 2000)

static char s_session_id[33];         // random per boot; sent, never checked
static uint32_t s_req_count;
static SemaphoreHandle_t s_run_mtx;      // serialises execution (mcp_rpc_handle)
static bool s_registered;

static portMUX_TYPE s_budget_mux = portMUX_INITIALIZER_UNLOCKED;
static size_t s_inflight;        // bytes of request bodies reserved

/* A large body handed from an async worker to the "mcp" task; the worker waits on `done`. */
typedef struct {
    const char *body;
    size_t len;
    char *out;
    size_t out_len;              // EXEC_BUSY: the run mutex was not obtained
    SemaphoreHandle_t done;
} exec_job_t;
static QueueHandle_t s_exec_q;

/* Reserves n bytes of the in-flight budget, plus 2 x n of the board's shared PSRAM budget
 * (board_psram_take(); only limited on 2 MB PSRAM boards). Fails, reserving nothing, if either
 * is exhausted. *now is the in-flight amount afterwards. Spinlock only, so callable from any
 * task without blocking. */
static bool budget_take(size_t n, size_t *now)
{
    bool ok = false;
    portENTER_CRITICAL(&s_budget_mux);
    if (s_inflight + n <= INFLIGHT_BUDGET) {
        s_inflight += n;
        ok = true;
    }
    *now = s_inflight;
    portEXIT_CRITICAL(&s_budget_mux);
    // Also the board's shared PSRAM budget (2 MB boards; unlimited elsewhere): body, parsed
    // JSON and decoded data, about 2 x the body (measured), while the request runs.
    if (ok && !board_psram_take(2 * n)) {
        portENTER_CRITICAL(&s_budget_mux);
        s_inflight -= n;
        portEXIT_CRITICAL(&s_budget_mux);
        ok = false;
    }
    return ok;
}

/* Returns what budget_take(n) reserved (both budgets). */
static void budget_give(size_t n)
{
    portENTER_CRITICAL(&s_budget_mux);
    s_inflight = s_inflight >= n ? s_inflight - n : 0;
    portEXIT_CRITICAL(&s_budget_mux);
    board_psram_give(2 * n);
}

/* Session id and CORS headers on every /mcp response. */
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
        err = send_json(req, status, MCP_RPC_OOM_JSON, strlen(MCP_RPC_OOM_JSON));
    }
    return err;
}

/**
 * Refuses a request without keeping its body. esp_http_server calls handlers only once the
 * body is arriving (even a client sending "Expect: 100-continue" gives up waiting and sends
 * it), and closing with unread data resets the connection before the client reads the
 * answer: so up to DRAIN_MAX bytes are read and dropped; bigger bodies: answer and close.
 */
static esp_err_t refuse(httpd_req_t *req, const char *status, int code, const char *msg)
{
    size_t left = req->content_len;
    const bool drain = left <= DRAIN_MAX;
    if (!drain) {
        httpd_resp_set_hdr(req, "Connection", "close");
    }
    send_rpc_error(req, status, code, msg);
    if (!drain) {
        return ESP_FAIL;  /* the connection is closed */
    }
    char *buf = mcp_alloc(DRAIN_CHUNK);
    int timeouts = 0;
    while (buf && left > 0) {
        int n = httpd_req_recv(req, buf, left < DRAIN_CHUNK ? left : DRAIN_CHUNK);
        if (n == HTTPD_SOCK_ERR_TIMEOUT && ++timeouts <= RECV_TIMEOUT_RETRIES) {
            continue;
        }
        if (n <= 0) {
            break;
        }
        left -= (size_t)n;
    }
    mcp_free(buf);
    return left == 0 ? ESP_OK : ESP_FAIL;
}

/** Receives exactly `len` bytes, tolerating a few socket timeouts. */
static esp_err_t recv_body(httpd_req_t *req, char *buf, size_t len)
{
    size_t got = 0;
    int timeouts = 0;
    const int64_t deadline = esp_timer_get_time() + ((int64_t)BODY_TIME_BASE_S + (int64_t)(len / BODY_MIN_RATE)) * 1000000;
    while (got < len) {
        int n = httpd_req_recv(req, buf + got, len - got);
        if (n == HTTPD_SOCK_ERR_TIMEOUT && ++timeouts <= RECV_TIMEOUT_RETRIES) {
            continue;
        }
        if (n > 0 && esp_timer_get_time() > deadline) {
            ESP_LOGW(TAG, "body too slow (%u/%u B), closing", (unsigned)got, (unsigned)len);
            /* httpd would drain the rest of the body in its own task: cut the connection instead. */
            shutdown(httpd_req_to_sockfd(req), SHUT_RDWR);
            return ESP_FAIL;
        }
        if (n <= 0) {
            ESP_LOGW(TAG, "recv failed at %u/%u B (%d)", (unsigned)got, (unsigned)len, n);
            return ESP_FAIL;
        }
        got += (size_t)n;
    }
    return ESP_OK;
}

/** Executes one body under the run mutex. false if the mutex was not obtained within wait_ms. */
static bool execute(const char *body, size_t len, char **out, size_t *out_len, uint32_t wait_ms)
{
    *out = NULL;
    *out_len = 0;
    if (xSemaphoreTake(s_run_mtx, pdMS_TO_TICKS(wait_ms)) != pdTRUE) {
        return false;
    }
    mcp_rpc_handle(body, len, out, out_len);
    xSemaphoreGive(s_run_mtx);
    return true;
}

/* "mcp" task (internal-RAM stack): executes the bodies received by async workers. */
static void exec_task(void *arg)
{
    (void)arg;
    for (;;) {
        exec_job_t *job;
        if (xQueueReceive(s_exec_q, &job, portMAX_DELAY) == pdTRUE) {
            if (!execute(job->body, job->len, &job->out, &job->out_len, CONFIG_MCP_LOCK_WAIT_MS)) {
                job->out = NULL;
                job->out_len = EXEC_BUSY;
            }
            xSemaphoreGive(job->done);
        }
    }
}

/**
 * Receives the body (already counted in the budget), executes it and sends the reply.
 * in_worker: running in an async worker (PSRAM stack), so execution goes to the MCP task.
 */
static esp_err_t serve(httpd_req_t *req, bool in_worker)
{
    const uint32_t n = ++s_req_count;
    const size_t len = req->content_len;
    const int64_t t0 = esp_timer_get_time();
    char *body = mcp_alloc(len + 1);
    if (!body) {
        return refuse(req, "503 Service Unavailable", -32603, "Out of memory receiving request");
    }
    if (recv_body(req, body, len) != ESP_OK) {
        mcp_free(body);
        return ESP_FAIL;  /* closes the socket */
    }
    body[len] = '\0';
    const int64_t t_recv = esp_timer_get_time();
    if (json_too_deep(body, len, JSON_DEPTH_MAX)) {
        /* cJSON recurses per level: refuse before parsing on a small stack (httpd / mcp). */
        mcp_free(body);
        char msg[64];
        snprintf(msg, sizeof(msg), "JSON nested deeper than %d levels", JSON_DEPTH_MAX);
        return send_rpc_error(req, "400 Bad Request", -32600, msg);
    }

    char *out = NULL;
    size_t out_len = 0;
    bool ran;
    if (in_worker) {
        exec_job_t job = {.body = body, .len = len, .done = xSemaphoreCreateBinary()};
        exec_job_t *jp = &job;
        if (!job.done) {
            mcp_free(body);
            return send_rpc_error(req, "503 Service Unavailable", -32603, "Out of memory");
        }
        xQueueSend(s_exec_q, &jp, portMAX_DELAY);
        xSemaphoreTake(job.done, portMAX_DELAY);
        vSemaphoreDelete(job.done);
        ran = job.out_len != EXEC_BUSY;
        out = job.out;
        out_len = ran ? job.out_len : 0;
    } else {
        ran = execute(body, len, &out, &out_len, INLINE_LOCK_WAIT_MS);
    }
    mcp_free(body);
    if (!ran) {
        httpd_resp_set_hdr(req, "Retry-After", "2");
        return send_rpc_error(req, "503 Service Unavailable", -32000,
                              "device busy, retry (previous request still running)");
    }
    const int64_t t_exec = esp_timer_get_time();

    esp_err_t err;
    if (!out) {
        /* Only notifications / responses: acknowledge without a body. */
        set_common_headers(req);
        httpd_resp_set_status(req, "202 Accepted");
        err = httpd_resp_send(req, NULL, 0);
    } else {
        err = send_json(req, "200 OK", out, out_len);
        mcp_rpc_free_reply(out);
    }
    ESP_LOGI(TAG, "#%lu %u B in -> %u B out (recv %lld, exec %lld, send %lld ms)%s%s",
             (unsigned long)n, (unsigned)len, (unsigned)out_len,
             (long long)(t_recv - t0) / 1000, (long long)(t_exec - t_recv) / 1000,
             (long long)(esp_timer_get_time() - t_exec) / 1000, in_worker ? " [worker]" : "",
             err == ESP_OK ? "" : " SEND FAILED");
    return err;
}

/* Async worker entry; returns the request's budget share when done. */
static esp_err_t serve_async(httpd_req_t *req)
{
    const size_t len = req->content_len;
    const esp_err_t err = serve(req, true);
    budget_give(len);
    return err;
}

/* POST /mcp in the httpd task: checks Content-Length against the per-body limit and the
 * in-flight budget, then serves small bodies inline and hands large ones to an async worker. */
static esp_err_t post_mcp(httpd_req_t *req)
{
    const size_t len = req->content_len;
    char msg[136];

    if (len == 0) {
        return send_rpc_error(req, "411 Length Required", -32600,
                              "Request body with Content-Length required");
    }
    if (len > MAX_BODY) {
        snprintf(msg, sizeof(msg),
                 "Request body %u B exceeds the %u KB limit; send large files in chunks (sd_write) or over FTP",
                 (unsigned)len, (unsigned)CONFIG_MCP_MAX_BODY_KB);
        return refuse(req, "413 Payload Too Large", -32600, msg);
    }
    size_t now;
    if (!budget_take(len, &now)) {
        snprintf(msg, sizeof(msg), "device memory busy, retry (%u KB of the %u KB budget for MCP requests in flight is in use)",
                 (unsigned)(now / 1024), (unsigned)CONFIG_MCP_MAX_INFLIGHT_KB);
        httpd_resp_set_hdr(req, "Retry-After", "2");
        return refuse(req, "503 Service Unavailable", -32000, msg);
    }
    if (len <= INLINE_MAX) {
        const esp_err_t err = serve(req, false);
        budget_give(len);
        return err;
    }
    if (http_try_async(req, serve_async) == ESP_OK) {
        return ESP_OK;  /* the worker owns the request and its share of the budget now */
    }
    budget_give(len);
    httpd_resp_set_hdr(req, "Retry-After", "2");
    return refuse(req, "503 Service Unavailable", -32000,
                  "device busy (every transfer worker is in use), retry");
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

/* Creates the run mutex, the exec queue and the "mcp" task, picks the session id and registers
 * the four /mcp routes. Returns the first route registration error. */
esp_err_t mcp_server_register_http(void)
{
    if (s_registered) {
        return ESP_OK;
    }
    mcp_mem_init();
    s_run_mtx = xSemaphoreCreateMutex();
    s_exec_q = xQueueCreate(HTTP_ASYNC_WORKERS, sizeof(exec_job_t *));
    if (!s_run_mtx || !s_exec_q ||
        xTaskCreate(exec_task, "mcp", CONFIG_MCP_TASK_STACK, NULL, 5, NULL) != pdPASS) {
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
    ESP_LOGI(TAG, "MCP at /mcp: %u tools, body limit %u KB, %u KB in flight", (unsigned)mcp_registry_count(),
             (unsigned)CONFIG_MCP_MAX_BODY_KB, (unsigned)CONFIG_MCP_MAX_INFLIGHT_KB);
    return first;
}

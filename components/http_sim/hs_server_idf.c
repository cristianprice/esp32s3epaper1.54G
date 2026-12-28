// Device side of the HTTP(S) simulator: the HTTP (80) and HTTPS (443) listeners.
//
// Each listener is its own esp_http_server instance (control ports 32781/32782; the 8080
// server uses 32780) with one wildcard handler for every method. The handler only hands
// the request to a small worker pool (esp_http_server async requests), so a delay_ms route
// or a 50 MB download does not hold the listener task: other clients keep being served
// until all HS_WORKERS are busy; further requests wait in a queue (HS_QUEUE), and get 503
// when it is full. Workers drain the request body (size/time limited, never stored) and
// run the portable hs_serve(), which streams the body from the SD card in 8 KB chunks.
//
// HTTPS identity (profile tls/ pair or device certificate) is resolved in a one-shot task
// with an internal stack (mbedTLS key generation, NVS write); it waits for a valid clock.
//
// Tasks and locking:
//   - listener tasks (esp_http_server, PSRAM stacks): on_request() only queues the request;
//   - hs_wk0..2 workers (PSRAM stacks): serve_job(), never write flash or NVS;
//   - hs_tls (one-shot, internal stack): https_task();
//   - esp_timer task: reap_cb() (1 s) and ip_wait_cb() (500 ms), both use a non-blocking
//     take of s_lock and simply skip a tick when it is busy;
//   - REST/MCP callers via the hs_device_ops_t callbacks, and the sd_service event task.
// s_lock (FreeRTOS mutex) protects the listener structs (handles, ports, errors, pairs,
// pending) and serialises start/stop. `active` and `inflight` are atomics read by workers
// without the lock. The per-connection slot table is guarded by the s_slot_mux spinlock
// because it is touched from listener and worker tasks.
#include "board.h"
#include <stdatomic.h>
#include <string.h>
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "sdkconfig.h"
#include "sd_service.h"
#include "hs_core.h"
#if CONFIG_ESP_HTTPS_SERVER_ENABLE
#include "esp_https_server.h"
#endif

static const char *TAG = "http_sim";

#define HS_WORKERS        3
#define HS_WORKER_STACK   8192     // PSRAM; workers never write flash/NVS
#define HS_QUEUE          8
// esp_http_server uses 3 sockets of its own (listener, control send, control receive).
#define HS_HTTP_SOCKETS   3        // 3 + 3 = 6 sockets
#if BOARD_PSRAM_SMALL
#define HS_HTTPS_SOCKETS  1        // 2 MB PSRAM board: one TLS session (each costs ~40 KB of PSRAM)
#else
#define HS_HTTPS_SOCKETS  2        // 2 TLS sessions + 3 = 5 sockets (budget said 4; see INTEGRATION.md)
#endif
#define HS_HTTP_STACK     4096     // listener tasks (PSRAM): parsing only
#define HS_HTTPS_STACK    10240    // TLS handshakes run in the listener task
#define HS_TLS_TASK_STACK 8192     // internal: key generation + NVS
#define HS_STOP_WAIT_MS   10000
#define HS_INIT_STACK     6144     // internal, one-shot: first profile load + NVS read
// Connections. LRU purge is off: with it, esp_http_server spins on the listening socket while
// every session is busy (delay_ms, big downloads) and may close a just-accepted connection
// before its request is read (client sees a reset). Without it, extra connections wait in the
// TCP backlog until a session frees; the reaper below frees idle keep-alive sessions so they
// cannot block waiting clients.
#define HS_SLOTS          4        // >= HS_HTTP_SOCKETS, HS_HTTPS_SOCKETS
#define HS_IDLE_FULL_MS   2000     // all sessions used: close those idle this long
#define HS_IDLE_MAX_MS    30000    // close any session idle this long
#define HS_TLS_IP_WAIT_MS 30000    // at boot, wait this long for an IP (it goes into the certificate SANs)

// One per listener (HTTP and HTTPS). Fields other than the atomics are protected by s_lock.
typedef struct {
    const char *name;
    bool tls;
    httpd_handle_t h;
    uint16_t port;
    atomic_bool active;
    atomic_int inflight;
    char error[160];
    hs_pem_pair_t pair;      // HTTPS: must outlive the server (parsed per handshake)
    bool pending;            // HTTPS: identity task running
    uint16_t max_sessions;
    struct { int fd; int64_t last_ms; int busy; } slot[HS_SLOTS];   // per-connection activity (reaper)
} listener_t;

// Queue element: an async copy of the request (httpd_req_async_handler_begin) and its listener.
typedef struct {
    httpd_req_t *req;
    listener_t *l;
} job_t;

static listener_t s_http = {.name = "HTTP", .max_sessions = HS_HTTP_SOCKETS},
                  s_https = {.name = "HTTPS", .tls = true, .max_sessions = HS_HTTPS_SOCKETS};
static SemaphoreHandle_t s_lock;     // listener state
static portMUX_TYPE s_slot_mux = portMUX_INITIALIZER_UNLOCKED;

// Records activity on a connection: busy +1 when a request starts, -1 when it is answered.
static void slot_touch(listener_t *l, int fd, int busy_delta)
{
    const int64_t now = hs_now_ms();
    taskENTER_CRITICAL(&s_slot_mux);
    int free_i = -1, i;
    for (i = 0; i < HS_SLOTS && l->slot[i].fd != fd; i++) {
        if (free_i < 0 && l->slot[i].fd < 0) free_i = i;
    }
    if (i == HS_SLOTS && free_i >= 0) {
        i = free_i;
        l->slot[i].fd = fd;
        l->slot[i].busy = 0;
    }
    if (i < HS_SLOTS) {
        l->slot[i].last_ms = now;
        l->slot[i].busy += busy_delta;
        if (l->slot[i].busy < 0) l->slot[i].busy = 0;
    }
    taskEXIT_CRITICAL(&s_slot_mux);
}

// Caller holds s_lock. Closes idle sessions: after HS_IDLE_MAX_MS, or after HS_IDLE_FULL_MS
// when every session is in use (someone may be waiting in the backlog).
static void reap_listener(listener_t *l)
{
    if (!l->h) return;
    size_t n = HS_SLOTS;
    int fds[HS_SLOTS];
    if (httpd_get_client_list(l->h, &n, fds) != ESP_OK) return;
    const int64_t now = hs_now_ms();
    int close_fd[HS_SLOTS], nclose = 0;
    taskENTER_CRITICAL(&s_slot_mux);
    for (int i = 0; i < HS_SLOTS; i++) {            // forget closed connections
        bool open = false;
        for (size_t k = 0; k < n; k++) open |= fds[k] == l->slot[i].fd;
        if (!open) l->slot[i].fd = -1;
    }
    for (size_t k = 0; k < n; k++) {                  // new connections (no request yet)
        int i, free_i = -1;
        for (i = 0; i < HS_SLOTS && l->slot[i].fd != fds[k]; i++) {
            if (free_i < 0 && l->slot[i].fd < 0) free_i = i;
        }
        if (i == HS_SLOTS && free_i >= 0) {
            l->slot[free_i].fd = fds[k];
            l->slot[free_i].last_ms = now;
            l->slot[free_i].busy = 0;
        }
    }
    const int64_t limit = n >= l->max_sessions ? HS_IDLE_FULL_MS : HS_IDLE_MAX_MS;
    for (int i = 0; i < HS_SLOTS; i++) {
        if (l->slot[i].fd >= 0 && l->slot[i].busy == 0 && now - l->slot[i].last_ms >= limit) {
            close_fd[nclose++] = l->slot[i].fd;
            l->slot[i].last_ms = now;                 // do not ask twice
        }
    }
    taskEXIT_CRITICAL(&s_slot_mux);
    for (int i = 0; i < nclose; i++) httpd_sess_trigger_close(l->h, close_fd[i]);
}

// esp_timer callback (every second): never blocks on s_lock, which may be held for seconds
// while a listener stops.
static void reap_cb(void *arg)
{
    (void)arg;
    if (xSemaphoreTake(s_lock, 0) != pdTRUE) return;
    reap_listener(&s_http);
    reap_listener(&s_https);
    xSemaphoreGive(s_lock);
}
// s_jobs: request queue (HS_QUEUE entries) feeding the workers. s_https_gen: generation of the
// HTTPS identity job; bumping it cancels a pending or deferred job. s_started: start succeeded.
static QueueHandle_t s_jobs;
static atomic_int s_https_gen;
static bool s_started;

// ---- sink: httpd_send on the (async) request ----

typedef struct {
    httpd_req_t *req;
    listener_t *l;
    bool force;              // send even while the listener is stopping (refusals)
} sink_ctx_t;

// hs_sink_t send: loops over partial httpd_send() writes; gives up when the listener is stopping
// (unless force) or the send fails / times out (send_wait_timeout).
static int sink_send(void *ctx, const void *data, size_t len)
{
    sink_ctx_t *c = ctx;
    const char *p = data;
    while (len) {
        if (!c->force && !atomic_load(&c->l->active)) return -1;   // listener stopping
        int n = httpd_send(c->req, p, len);
        if (n <= 0) return -1;                               // error or send timeout
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

// hs_sink_t sleep for delay_ms, in 100 ms steps so a stopping listener is not held up.
static void sink_sleep(void *ctx, uint32_t ms)
{
    sink_ctx_t *c = ctx;
    while (ms && atomic_load(&c->l->active)) {
        uint32_t step = ms > 100 ? 100 : ms;
        vTaskDelay(pdMS_TO_TICKS(step));
        ms -= step;
    }
}

// Reads and drops the request body: at most HS_REQ_BODY_MAX bytes in HS_REQ_BODY_TIME_MS.
static bool drain_body(httpd_req_t *req, listener_t *l)
{
    // Small stack buffer: workers run on PSRAM stacks with 8 KB; the bytes are discarded.
    char buf[256];
    size_t left = req->content_len;
    int64_t deadline = hs_now_ms() + HS_REQ_BODY_TIME_MS;
    while (left) {
        if (hs_now_ms() > deadline || !atomic_load(&l->active)) return false;
        int n = httpd_req_recv(req, buf, left < sizeof(buf) ? left : sizeof(buf));
        if (n == HTTPD_SOCK_ERR_TIMEOUT) continue;
        if (n <= 0) return false;
        left -= (size_t)n;
    }
    return true;
}

// Worker side of one request: 413 (and close) above HS_REQ_BODY_MAX, else drain the body and
// run hs_serve(). Chunked request bodies are not supported by esp_http_server (INTEGRATION.md
// 7.5). Ends with httpd_req_async_handler_complete(), which frees the request copy.
static void serve_job(const job_t *job)
{
    httpd_req_t *req = job->req;
    sink_ctx_t ctx = {req, job->l, false};
    hs_sink_t sink = {sink_send, sink_sleep, &ctx};
    bool close = false;
    if (req->content_len > HS_REQ_BODY_MAX) {
        hs_serve_status(413, true, &sink);
        close = true;
    } else if (!drain_body(req, job->l)) {
        close = true;                                    // client too slow or gone
    } else {
        char ae[160] = "";
        bool has_ae = httpd_req_get_hdr_value_str(req, "Accept-Encoding", ae, sizeof(ae)) != ESP_ERR_NOT_FOUND;
        hs_request_t r = {http_method_str((enum http_method)req->method), req->uri, has_ae ? ae : NULL};
        hs_serve(&r, &sink, &close);
    }
    const int fd = httpd_req_to_sockfd(req);
    if (close) httpd_sess_trigger_close(req->handle, fd);
    slot_touch(job->l, fd, -1);
    httpd_req_async_handler_complete(req);
}

// Worker loop: one job at a time; inflight lets stop_listener() wait for running responses.
static void worker_task(void *arg)
{
    (void)arg;
    job_t job;
    for (;;) {
        if (xQueueReceive(s_jobs, &job, portMAX_DELAY) != pdTRUE) continue;
        serve_job(&job);
        atomic_fetch_sub(&job.l->inflight, 1);
    }
}

// Sends a short error from the listener task itself (no worker) and closes the connection.
static esp_err_t refuse(httpd_req_t *req, listener_t *l, int status)
{
    sink_ctx_t ctx = {req, l, true};
    hs_sink_t sink = {sink_send, NULL, &ctx};
    hs_serve_status(status, true, &sink);
    return ESP_FAIL;   // closes the connection
}

// Wildcard handler for every method and URI, running in the listener task. It must not block:
// it copies the request for async handling and queues it. If the queue is full, the copy is
// answered 503 right here and closed. Returning ESP_OK leaves the session open for the worker.
static esp_err_t on_request(httpd_req_t *req)
{
    listener_t *l = req->user_ctx;
    if (!atomic_load(&l->active)) return refuse(req, l, 503);
    slot_touch(l, httpd_req_to_sockfd(req), +1);
    httpd_req_t *copy = NULL;
    if (httpd_req_async_handler_begin(req, &copy) != ESP_OK) {
        slot_touch(l, httpd_req_to_sockfd(req), -1);
        return refuse(req, l, 503);
    }
    job_t job = {copy, l};
    atomic_fetch_add(&l->inflight, 1);
    if (xQueueSend(s_jobs, &job, 0) != pdTRUE) {
        atomic_fetch_sub(&l->inflight, 1);
        sink_ctx_t ctx = {copy, l, true};
        hs_sink_t sink = {sink_send, NULL, &ctx};
        hs_serve_status(503, true, &sink);
        httpd_sess_trigger_close(copy->handle, httpd_req_to_sockfd(copy));
        slot_touch(l, httpd_req_to_sockfd(copy), -1);
        httpd_req_async_handler_complete(copy);
    }
    return ESP_OK;
}

// Settings shared by both listeners. recv/send_wait_timeout are in seconds (esp_http_server).
// Listener stacks go to PSRAM (task_caps, needs CONFIG_SPIRAM_ALLOW_STACK_EXTERNAL_MEMORY).
static void base_config(httpd_config_t *c, uint16_t port, uint16_t ctrl, uint16_t sockets, size_t stack)
{
    c->server_port = port;
    c->ctrl_port = ctrl;
    c->max_open_sockets = sockets;
    c->max_uri_handlers = 1;
    c->uri_match_fn = httpd_uri_match_wildcard;
    c->lru_purge_enable = false;         // see HS_IDLE_FULL_MS: waiting clients queue in the backlog
    c->backlog_conn = 8;
    c->recv_wait_timeout = 5;
    c->send_wait_timeout = 5;
    c->stack_size = stack;
    c->task_caps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
    c->task_priority = tskIDLE_PRIORITY + 4;
}

// One wildcard handler (every URI) with HTTP_ANY: all routing is done by the portable core.
static esp_err_t register_handler(listener_t *l)
{
    const httpd_uri_t uri = {.uri = "/*", .method = HTTP_ANY, .handler = on_request, .user_ctx = l};
    return httpd_register_uri_handler(l->h, &uri);
}

// ---- HTTP listener ----

// Caller holds s_lock. Starts the plain HTTP server; error text kept in s_http.error for status.
static int start_http(uint16_t port)
{
    httpd_config_t c = HTTPD_DEFAULT_CONFIG();
    base_config(&c, port, HTTP_SIM_HTTP_CTRL_PORT, HS_HTTP_SOCKETS, HS_HTTP_STACK);
    s_http.port = port;
    esp_err_t e = httpd_start(&s_http.h, &c);
    if (e == ESP_OK && (e = register_handler(&s_http)) != ESP_OK) {
        httpd_stop(s_http.h);
    }
    if (e != ESP_OK) {
        s_http.h = NULL;
        snprintf(s_http.error, sizeof(s_http.error), "cannot listen on port %u: %s", port, esp_err_to_name(e));
        ESP_LOGE(TAG, "HTTP: %s", s_http.error);
        return HS_ERR_STATE;
    }
    s_http.error[0] = 0;
    atomic_store(&s_http.active, true);
    ESP_LOGI(TAG, "HTTP simulator on port %u", port);
    return HS_OK;
}

// Caller holds s_lock. Marks the listener inactive (workers abort sends and sleeps), waits up
// to HS_STOP_WAIT_MS for in-flight requests, then stops the server and frees the PEM pair the
// TLS server was using.
static void stop_listener(listener_t *l)
{
    if (!l->h) return;
    atomic_store(&l->active, false);     // workers abort their sends and sleeps
    for (int t = 0; atomic_load(&l->inflight) > 0 && t < HS_STOP_WAIT_MS / 20; t++) vTaskDelay(pdMS_TO_TICKS(20));
    if (atomic_load(&l->inflight) > 0) ESP_LOGW(TAG, "%s: stopping with %d requests in flight", l->name, atomic_load(&l->inflight));
#if CONFIG_ESP_HTTPS_SERVER_ENABLE
    if (l->tls) httpd_ssl_stop(l->h);
    else
#endif
        httpd_stop(l->h);
    l->h = NULL;
    hs_pem_pair_free(&l->pair);
    ESP_LOGI(TAG, "%s simulator on port %u stopped", l->name, l->port);
}

// ---- HTTPS listener ----

#if CONFIG_ESP_HTTPS_SERVER_ENABLE
// Counts successful TLS sessions (handshake done).
static void tls_user_cb(esp_https_server_user_cb_arg_t *arg)
{
    if (arg->user_cb_state == HTTPD_SSL_USER_CB_SESS_CREATE) hs_count_tls(true);
}

// Counts TLS errors (failed handshakes etc.) from the esp_https_server event.
static void on_https_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg; (void)base; (void)data;
    if (id == HTTPS_SERVER_EVENT_ERROR) hs_count_tls(false);
}
#endif

// Identity job, heap allocated; the task frees it. gen must still match s_https_gen to act.
typedef struct {
    int gen;
    bool regenerate;
} tls_job_t;

// One-shot hs_tls task: resolve the identity (hs_tls_identity, may generate a key and write
// NVS, hence the internal stack), publish its info, then start the HTTPS server with it under
// s_lock. Without a valid clock it retries every 5 s. If a newer job or a stop bumped
// s_https_gen meanwhile, the result is dropped. The PEM pair is kept in s_https.pair while the
// server runs (esp_https_server parses it per handshake).
static void https_task(void *arg)
{
    tls_job_t job = *(tls_job_t *)arg;
    free(arg);
    bool waiting_logged = false;
    for (;;) {
        if (atomic_load(&s_https_gen) != job.gen) break;          // superseded or stopped
        char prof[HS_PROFILE_MAX + 1], base[HS_VPATH_MAX];
        hs_active_profile(prof, sizeof(prof));
        snprintf(base, sizeof(base), HS_HTTP_ROOT "/%s", prof);
        hs_pem_pair_t pair = {0};
        hs_tls_info_t info;
        char err[160];
        int e = hs_tls_identity(prof[0] ? base : NULL, job.regenerate, &pair, &info, err, sizeof(err));
        hs_tls_set_info(&info);
        if (e == HS_ERR_STATE) {
            // No valid clock yet (NTP/RTC): retry until there is one.
            xSemaphoreTake(s_lock, portMAX_DELAY);
            snprintf(s_https.error, sizeof(s_https.error), "waiting for a valid system time to create the certificate");
            xSemaphoreGive(s_lock);
            if (!waiting_logged) ESP_LOGW(TAG, "HTTPS: %s", err);
            waiting_logged = true;
            hs_pem_pair_free(&pair);
            vTaskDelay(pdMS_TO_TICKS(5000));
            continue;
        }
        job.regenerate = false;
        xSemaphoreTake(s_lock, portMAX_DELAY);
        if (atomic_load(&s_https_gen) != job.gen) {
            hs_pem_pair_free(&pair);
        } else if (e != HS_OK) {
            hs_pem_pair_free(&pair);
            snprintf(s_https.error, sizeof(s_https.error), "%s", err);
            ESP_LOGE(TAG, "HTTPS: %s", err);
        } else {
#if CONFIG_ESP_HTTPS_SERVER_ENABLE
            httpd_ssl_config_t c = HTTPD_SSL_CONFIG_DEFAULT();
            base_config(&c.httpd, s_https.port, HTTP_SIM_HTTPS_CTRL_PORT, HS_HTTPS_SOCKETS, HS_HTTPS_STACK);
            c.port_secure = s_https.port;
            c.servercert = (const uint8_t *)pair.cert;
            c.servercert_len = pair.cert_len;
            c.prvtkey_pem = (const uint8_t *)pair.key;
            c.prvtkey_len = pair.key_len;
            c.session_tickets = false;
            c.user_cb = tls_user_cb;
            c.tls_handshake_timeout_ms = 5000;
            esp_err_t se = httpd_ssl_start(&s_https.h, &c);
            if (se == ESP_OK && (se = register_handler(&s_https)) != ESP_OK) httpd_ssl_stop(s_https.h);
            if (se != ESP_OK) {
                s_https.h = NULL;
                hs_pem_pair_free(&pair);
                snprintf(s_https.error, sizeof(s_https.error), "cannot listen on port %u: %s", s_https.port,
                         esp_err_to_name(se));
                ESP_LOGE(TAG, "HTTPS: %s", s_https.error);
            } else {
                s_https.pair = pair;
                snprintf(s_https.error, sizeof(s_https.error), "%s", info.error);
                atomic_store(&s_https.active, true);
                ESP_LOGI(TAG, "HTTPS simulator on port %u (%s certificate %s)", s_https.port, info.source, info.fingerprint);
            }
#else
            hs_pem_pair_free(&pair);
            snprintf(s_https.error, sizeof(s_https.error), "HTTPS is not built in (CONFIG_ESP_HTTPS_SERVER_ENABLE)");
#endif
        }
        s_https.pending = false;
        xSemaphoreGive(s_lock);
        break;
    }
    ESP_LOGI(TAG, "HTTPS identity task done, stack left %u bytes", (unsigned)uxTaskGetStackHighWaterMark(NULL));
    vTaskDelete(NULL);
}

// Caller holds s_lock. Creates the identity task, which starts the listener.
static int create_tls_task(tls_job_t *job)
{
    if (xTaskCreate(https_task, "hs_tls", HS_TLS_TASK_STACK, job, tskIDLE_PRIORITY + 3, NULL) != pdPASS) {
        free(job);
        s_https.pending = false;
        snprintf(s_https.error, sizeof(s_https.error), "cannot start the HTTPS identity task (no memory)");
        return HS_ERR_NO_MEM;
    }
    return HS_OK;
}

// At boot http_sim starts before Wi-Fi has an address. The identity task is created only once
// there is one (or after HS_TLS_IP_WAIT_MS): a new device certificate gets the IP SAN, and its
// 8 KB internal stack does not overlap the Wi-Fi start-up (the lowest point of the heap).
static esp_timer_handle_t s_ip_timer;
static tls_job_t *s_ip_job;
static int64_t s_ip_since;

// esp_timer callback (every 500 ms) while a deferred identity job waits for an IP address.
static void ip_wait_cb(void *arg)
{
    (void)arg;
    uint8_t ip[4];
    if (xSemaphoreTake(s_lock, 0) != pdTRUE) return;    // busy (a listener stopping): next tick
    if (s_ip_job && atomic_load(&s_https_gen) != s_ip_job->gen) {
        free(s_ip_job);                                   // superseded or stopped
        s_ip_job = NULL;
    } else if (s_ip_job && (hs_net_ipv4(ip) || hs_now_ms() - s_ip_since >= HS_TLS_IP_WAIT_MS)) {
        tls_job_t *job = s_ip_job;
        s_ip_job = NULL;
        s_https.error[0] = 0;
        create_tls_task(job);
    }
    if (!s_ip_job) esp_timer_stop(s_ip_timer);
    xSemaphoreGive(s_lock);
}

// Caller holds s_lock. Starts the identity task (now, or once there is an IP address).
static int start_https(uint16_t port, bool regenerate)
{
    tls_job_t *job = malloc(sizeof(*job));
    if (!job) return HS_ERR_NO_MEM;
    job->gen = atomic_fetch_add(&s_https_gen, 1) + 1;
    job->regenerate = regenerate;
    s_https.port = port;
    s_https.pending = true;
    s_https.error[0] = 0;
    uint8_t ip[4];
    if (hs_net_ipv4(ip)) return create_tls_task(job);
    if (!s_ip_timer) {
        const esp_timer_create_args_t a = {.callback = ip_wait_cb, .name = "hs_ipwait"};
        if (esp_timer_create(&a, &s_ip_timer) != ESP_OK) return create_tls_task(job);
    }
    free(s_ip_job);                                       // an older deferred job is superseded
    s_ip_job = job;
    s_ip_since = hs_now_ms();
    snprintf(s_https.error, sizeof(s_https.error), "waiting for an IP address");
    esp_timer_stop(s_ip_timer);
    esp_timer_start_periodic(s_ip_timer, 500 * 1000);
    return HS_OK;
}

// Caller holds s_lock.
static void stop_https(void)
{
    atomic_fetch_add(&s_https_gen, 1);      // cancels a pending identity task
    s_https.pending = false;
    stop_listener(&s_https);
}

// ---- configuration ----

// Listeners run only when /http exists on the card (INTEGRATION.md 2).
static bool http_dir_exists(void)
{
    hs_stat_t st;
    return hs_fs_stat(HS_HTTP_ROOT, &st) == HS_OK && st.is_dir;
}

// Caller holds s_lock.
// Brings the listeners in line with c: stops/starts only those whose enable state or port
// changed. If the new HTTP port cannot be opened, the old port is restarted (rollback) and the
// error returned. HTTPS start is asynchronous, so its errors show up later in status.
static int apply(const http_sim_config_t *old, const http_sim_config_t *c, char *err, size_t n)
{
    bool run = http_dir_exists();
    bool http_on = s_http.h != NULL, https_on = s_https.h != NULL || s_https.pending;
    bool want_http = run && c->http_enabled, want_https = run && c->https_enabled;
    bool http_change = http_on != want_http || (want_http && s_http.port != c->http_port);
    bool https_change = https_on != want_https || (want_https && s_https.port != c->https_port);
    if (http_change) stop_listener(&s_http);
    if (https_change) stop_https();
    int e = HS_OK;
    if (http_change && want_http && (e = start_http(c->http_port)) != HS_OK) {
        snprintf(err, n, "HTTP: %s", s_http.error);
        if (old && old->http_enabled && old->http_port != c->http_port) start_http(old->http_port);   // roll back
    }
    if (e == HS_OK && https_change && want_https) e = start_https(c->https_port, false);
    if (e != HS_OK && err[0] == 0) snprintf(err, n, "HTTPS: %s", s_https.error);
    return e;
}

// hs_device_ops_t callbacks, called by hs_core.c without its own lock held.
static int op_apply_config(const http_sim_config_t *old, const http_sim_config_t *c, char *err, size_t n)
{
    if (err && n) err[0] = 0;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    int e = apply(old, c, err, n);
    xSemaphoreGive(s_lock);
    return e;
}

static void op_profile_changed(void)
{
    // The profile may bring its own tls/ pair: restart HTTPS with the new identity.
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_https.h || s_https.pending) {
        uint16_t port = s_https.port;
        stop_https();
        start_https(port, false);
    }
    xSemaphoreGive(s_lock);
}

static int op_tls_regenerate(char *err, size_t n)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    uint16_t port = s_https.port;
    bool running = s_https.h || s_https.pending;
    int e = HS_OK;
    if (running) {
        stop_https();
        e = start_https(port, true);
    } else {
        snprintf(err, n, "HTTPS is not running: enable it to create the certificate");
        e = HS_ERR_STATE;
    }
    xSemaphoreGive(s_lock);
    return e;
}

// status.http / status.https objects. Caller holds s_lock.
static void listener_json(const listener_t *l, cJSON *o)
{
    cJSON_AddBoolToObject(o, "running", l->h != NULL);
    cJSON_AddNumberToObject(o, "port", l->port);
    cJSON_AddNumberToObject(o, "in_flight", atomic_load(&l->inflight));
    if (l->tls) cJSON_AddBoolToObject(o, "starting", l->pending);
    if (l->error[0]) cJSON_AddStringToObject(o, "error", l->error);
}

static void op_listener_status(cJSON *http, cJSON *https)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    listener_json(&s_http, http);
    listener_json(&s_https, https);
    xSemaphoreGive(s_lock);
}

// sd_service listener: a card inserted later starts the enabled listeners. Runs in the task
// that reported the event (see INTEGRATION.md 9.8 for the stack note).
static void on_sd_event(sd_event_t ev, void *arg)
{
    (void)arg;
    if (ev != SD_EVENT_INSERTED) return;      // on removal the listeners answer 503
    http_sim_config_t c;
    http_sim_get_config(&c);
    char err[160] = "";
    xSemaphoreTake(s_lock, portMAX_DELAY);
    apply(&c, &c, err, sizeof(err));
    xSemaphoreGive(s_lock);
}

typedef struct {
    const http_sim_init_t *init;
    TaskHandle_t caller;
    int result;
} init_job_t;

// One-shot hs_init task: hs_core_init() on an internal stack, then wakes the caller.
static void init_task(void *arg)
{
    init_job_t *job = arg;
    job->result = hs_core_init(job->init);
    ESP_LOGI(TAG, "core init done, stack left %u bytes", (unsigned)uxTaskGetStackHighWaterMark(NULL));
    xTaskNotifyGive(job->caller);
    vTaskDelete(NULL);
}

// Order: mutex and queue, workers, core init (blocking, in hs_init), device ops, HTTPS error
// events, SD insert events, reaper timer, then the listeners. Not safe to call twice
// concurrently; a second call after success is a no-op.
int http_sim_start(const http_sim_init_t *init)
{
    if (s_started) return HS_OK;
    s_lock = xSemaphoreCreateMutex();
    s_jobs = xQueueCreate(HS_QUEUE, sizeof(job_t));
    if (!s_lock || !s_jobs) return HS_ERR_NO_MEM;
    for (int i = 0; i < HS_WORKERS; i++) {
        char name[12];
        snprintf(name, sizeof(name), "hs_wk%d", i);
        if (xTaskCreatePinnedToCoreWithCaps(worker_task, name, HS_WORKER_STACK, NULL, tskIDLE_PRIORITY + 4, NULL,
                                            tskNO_AFFINITY, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
            ESP_LOGE(TAG, "cannot create worker %d", i);
            return HS_ERR_NO_MEM;
        }
    }
    // The first profile load (parse + validate routes.json, NVS read) needs ~3.5 KB of stack:
    // run it in a short-lived internal-stack task so the caller (main task) can stay small.
    init_job_t job = {init, xTaskGetCurrentTaskHandle(), HS_ERR_NO_MEM};
    if (xTaskCreate(init_task, "hs_init", HS_INIT_STACK, &job, tskIDLE_PRIORITY + 5, NULL) != pdPASS) return HS_ERR_NO_MEM;
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    int e = job.result;
    if (e != HS_OK) return e;
    static const hs_device_ops_t ops = {
        .apply_config = op_apply_config,
        .profile_changed = op_profile_changed,
        .listener_status = op_listener_status,
        .tls_regenerate = op_tls_regenerate,
    };
    hs_core_set_device_ops(&ops);
#if CONFIG_ESP_HTTPS_SERVER_ENABLE
    esp_event_handler_register(ESP_HTTPS_SERVER_EVENT, HTTPS_SERVER_EVENT_ERROR, on_https_event, NULL);
#endif
    sd_service_on_event(on_sd_event, NULL);
    for (int i = 0; i < HS_SLOTS; i++) s_http.slot[i].fd = s_https.slot[i].fd = -1;
    static esp_timer_handle_t reaper;
    const esp_timer_create_args_t ra = {.callback = reap_cb, .name = "hs_reap"};
    if (esp_timer_create(&ra, &reaper) == ESP_OK) esp_timer_start_periodic(reaper, 1000 * 1000);
    s_started = true;
    http_sim_config_t c;
    http_sim_get_config(&c);
    char err[160] = "";
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (!http_dir_exists()) ESP_LOGI(TAG, "no " HS_HTTP_ROOT " folder on the SD card: listeners wait for it");
    e = apply(NULL, &c, err, sizeof(err));
    xSemaphoreGive(s_lock);
    if (e != HS_OK) ESP_LOGE(TAG, "%s", err);
    return e;
}

bool http_sim_started(void)
{
    return s_started;
}

// Stops both listeners (workers and timers stay). s_started is left set.
void http_sim_stop(void)
{
    if (!s_started) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    stop_listener(&s_http);
    stop_https();
    xSemaphoreGive(s_lock);
}

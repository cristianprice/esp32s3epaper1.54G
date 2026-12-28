// SNMP agent: boot glue with the SNMP simulator, shared service functions and the /api/snmp
// REST routes (see snmp_api.h). Every handler is a thin wrapper around snmp_agent_json.h, the
// same functions the MCP tools call.
//
// Tasks: the dataset callbacks run in the agent's SNMP task (one packet at a time), the
// application hooks in its poll (once from snmp_agent_start() in app_main, then in the SNMP
// task), the trap-done hook in the agent's snmp_trap worker, the
// REST handlers in the 8080 server task or an http_server async worker (POST /api/snmp/trap).
// Large temporaries (config copy, audio state) are PSRAM allocations, not stack.
// Per board: the simulator's memory budgets come from board.h (BOARD_SNMP_SIM_*; the GEEK's are
// far smaller, see boards/geek/board.h), and on a board without audio ssAudioState reports
// notAvailable and the trap_sent beep is a no-op of the audio stub.
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include "audio_svc.h"
#include "board.h"
#include "display_svc.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "http_server.h"
#include "sd_service.h"
#include "snmp_agent.h"
#include "snmp_agent_json.h"
#include "snmp_api.h"
#include "snmp_sim.h"

static const char *TAG = "snmp_api";

#define MSG_LEN 192

// ---- dataset resolver: snmp_sim behind the agent's lwIP dataset leaf ----

// Both are lwIP's raw value layout (snmp_agent.h, snmp_sim.h): the agent's buffer is passed to
// snmp_sim as is, so the trap path (another task) and the SNMP task need no shared scratch.
_Static_assert(sizeof(snmp_sim_value_t) == sizeof(snmp_agent_value_t), "value layouts differ");
_Static_assert(offsetof(snmp_sim_value_t, type) == offsetof(snmp_agent_value_t, type), "value layouts differ");
_Static_assert(offsetof(snmp_sim_value_t, len) == offsetof(snmp_agent_value_t, len), "value layouts differ");
_Static_assert(offsetof(snmp_sim_value_t, v) == offsetof(snmp_agent_value_t, v), "value layouts differ");
_Static_assert(sizeof(((snmp_sim_value_t *)0)->v) == sizeof(((snmp_agent_value_t *)0)->v), "value layouts differ");

#define SIM_VAL(p) ((snmp_sim_value_t *)(void *)(p))
#define SIM_CVAL(p) ((const snmp_sim_value_t *)(const void *)(p))

// snmp_sim error -> agent dataset result (snmp_agent INTEGRATION.md section 8).
static snmp_agent_ds_result_t ds_map(snmp_sim_err_t e)
{
    switch (e) {
    case SNMP_SIM_OK: return SNMP_AGENT_DS_OK;
    case SNMP_SIM_ERR_NO_SUCH_OBJECT:
    case SNMP_SIM_ERR_END_OF_MIB: return SNMP_AGENT_DS_NO_SUCH;
    case SNMP_SIM_ERR_NOT_WRITABLE: return SNMP_AGENT_DS_NOT_WRITABLE;
    case SNMP_SIM_ERR_NO_CREATION: return SNMP_AGENT_DS_NO_CREATION;
    case SNMP_SIM_ERR_WRONG_TYPE: return SNMP_AGENT_DS_WRONG_TYPE;
    case SNMP_SIM_ERR_BAD_VALUE: return SNMP_AGENT_DS_WRONG_VALUE;
    default: return SNMP_AGENT_DS_ERROR;
    }
}

static bool ds_exists(const char *name, void *ctx)
{
    (void)ctx;
    return snmp_sim_exists(name);
}

static bool ds_prepare(const char *name, void *ctx)
{
    (void)ctx;
    return snmp_sim_prepare(name) == SNMP_SIM_OK;
}

static snmp_agent_ds_result_t ds_get(const char *name, const uint32_t *oid, size_t oid_len,
                                     snmp_agent_value_t *out, void *ctx)
{
    (void)ctx;
    return ds_map(snmp_sim_get(name, oid, oid_len, SIM_VAL(out)));
}

// snmp_sim returns OIDs of up to SNMP_SIM_OID_MAX sub-ids; lwIP takes SNMP_MAX_OBJ_ID_LEN (64).
// OIDs that do not fit are skipped, so a walk continues past them instead of ending. At most
// 16 in a row (audit L12: each skip is a dataset lookup under the agent's request lock, and a
// GETBULK repeats this per repetition).
#define DS_SKIP_MAX 16
static snmp_agent_ds_result_t ds_next(const char *name, const uint32_t *oid, size_t oid_len, uint32_t *next,
                                      size_t *next_len, snmp_agent_value_t *out, void *ctx)
{
    (void)ctx;
    uint32_t buf[SNMP_SIM_OID_MAX];
    const uint32_t *cur = oid;
    size_t cur_len = oid_len;
    for (int i = 0; i < DS_SKIP_MAX; i++) {
        size_t nl = 0;
        // snmp_sim encodes `cur` before it writes `buf`, so cur may point into buf.
        snmp_sim_err_t e = snmp_sim_getnext(name, cur, cur_len, buf, &nl, SIM_VAL(out));
        if (e != SNMP_SIM_OK) {
            return ds_map(e);
        }
        if (nl <= *next_len) {
            memcpy(next, buf, nl * sizeof(uint32_t));
            *next_len = nl;
            return SNMP_AGENT_DS_OK;
        }
        cur = buf;
        cur_len = nl;
    }
    return SNMP_AGENT_DS_ERROR;
}

static snmp_agent_ds_result_t ds_set_test(const char *name, const uint32_t *oid, size_t oid_len,
                                          const snmp_agent_value_t *val, void *ctx)
{
    (void)ctx;
    return ds_map(snmp_sim_set_test(name, oid, oid_len, SIM_CVAL(val)));
}

static snmp_agent_ds_result_t ds_set(const char *name, const uint32_t *oid, size_t oid_len,
                                     const snmp_agent_value_t *val, void *ctx)
{
    (void)ctx;
    return ds_map(snmp_sim_set(name, oid, oid_len, SIM_CVAL(val)));
}

static const snmp_agent_dataset_ops_t DS_OPS = {
    .exists = ds_exists,
    .prepare = ds_prepare,
    .get = ds_get,
    .next = ds_next,
    .set_test = ds_set_test,
    .set = ds_set,
    .ctx = NULL,
};

// ---- application hooks of the private MIB ----

// Runs in the SNMP task (1 s poll): the screen's current image file, "" for none or a colour.
static bool hook_image_path(char *out, size_t len, void *ctx)
{
    (void)ctx;
    display_image_t *im = heap_caps_malloc(sizeof *im, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (im == NULL) {
        return false;
    }
    display_svc_get_image(im);
    snprintf(out, len, "%s", im->kind == DISPLAY_IMG_FILE ? im->path : "");
    heap_caps_free(im);
    return true;
}

// Returns 0 = unknown (no memory for the state copy), else for ssAudioState: 1 idle,
// 2 recording, 3 playing, 4 paused, 5 not available on this board (the agent adds 1 for the
// MIB enum).
// Live listen without a recording (monitoring) writes no file, so it reports idle. Called by the
// agent's poll: once from snmp_agent_start() (app_main, 4 KB stack), then only from the SNMP
// task, so the calls never overlap. The 0.6 KB state copy lives in PSRAM, not on the stack.
static int hook_audio_state(void *ctx)
{
    (void)ctx;
    if (!board_caps()->audio) {
        return 5;   // notAvailable(6): no audio hardware on this board
    }
    static audio_state_t *st;
    if (st == NULL) {
        st = heap_caps_malloc(sizeof(*st), MALLOC_CAP_SPIRAM);
        if (st == NULL) {
            return 0;   // unknown(1)
        }
    }
    audio_svc_get_state(st);
    switch (st->mode) {
    case AUDIO_RECORDING: return 2;
    case AUDIO_PLAYING:   return 3;
    case AUDIO_PAUSED:    return 4;
    default:              return 1;
    }
}

static const snmp_agent_app_hooks_t APP_HOOKS = {
    .image_path = hook_image_path,
    .audio_state = hook_audio_state,
    .ctx = NULL,
};

// Runs in the agent's snmp_trap worker when a trap job ends (REST or MCP, also when nobody
// waits for it any more). audio_svc_alert() never blocks; silent unless that alert is enabled.
static void on_trap_done(uint32_t job, int sent, int acked, int failed, void *ctx)
{
    (void)job;
    (void)acked;
    (void)failed;
    (void)ctx;
    if (sent > 0) {
        audio_svc_alert(AUDIO_ALERT_TRAP_SENT);
    }
}

// ---- simulator plumbing: uptime, SD card, uploads ----

static uint32_t uptime_cs(void)
{
    return (uint32_t)(esp_timer_get_time() / 10000);
}

// sd_service listener (one of its event slots): tells the simulator whether the card is there.
static void on_sd_event(sd_event_t ev, void *arg)
{
    (void)arg;
    snmp_sim_set_storage_available(ev == SD_EVENT_INSERTED);
}

// sd_service write hook for /snmp: FTP STOR/APPE/DELE/RNFR+RNTO, REST PUT/DELETE/move and MCP
// sd_write/sd_delete/sd_move all pass through it (snmp_sim upload protocol).
static void on_sd_write(const char *abs_path, bool begin, void *arg)
{
    (void)arg;
    if (begin) {
        snmp_sim_file_begin_write(abs_path);
    } else {
        snmp_sim_file_end_write(abs_path);
    }
}

// Tells the simulator the agent's read community, so a dataset of the same name is flagged
// and never served (the real MIBs win). The config copy is in PSRAM, not on the stack.
static void sync_community(void)
{
    snmp_agent_config_t *cfg = heap_caps_malloc(sizeof *cfg, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (cfg) {
        snmp_agent_get_config(cfg);
        snmp_sim_set_real_community(cfg->community);
        heap_caps_free(cfg);
    }
}

// Starts snmp_sim, wires SD events and the /snmp write hook, and installs the dataset
// resolver. Runs in sim_init_task below.
static esp_err_t sim_start(void)
{
    snmp_sim_config_t c;
    snmp_sim_default_config(&c);   // /sdcard/snmp, 4 open files
    // Memory budgets from the board profile (e-paper: 3 MB index, 256 KB cache, 512 KB overlays)
    c.index_budget = BOARD_SNMP_SIM_INDEX_BUDGET;
    c.cache_size = BOARD_SNMP_SIM_CACHE_SIZE;
    c.overlay_budget = BOARD_SNMP_SIM_OVERLAY_BUDGET;
    c.worker_stack = 8192;         // PSRAM; the worker also runs MCP saves (file write + re-index)
    c.uptime_cs = uptime_cs;
    snmp_sim_err_t serr = snmp_sim_init(&c);
    if (serr != SNMP_SIM_OK) {
        ESP_LOGE(TAG, "SNMP simulator: %s", snmp_sim_err_str(serr));
        return ESP_FAIL;
    }
    sync_community();
    snmp_sim_set_storage_available(sd_is_mounted());
    esp_err_t err = sd_service_on_event(on_sd_event, NULL);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "no SD event slot left: the simulator only sees card changes through its 5 s watcher");
    }
    err = sd_service_set_write_hook("/snmp", on_sd_write, NULL);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "no SD write hook slot left: uploads to /snmp are only seen by the 5 s watcher");
    }
    snmp_agent_set_dataset_resolver(&DS_OPS);
    ESP_LOGI(TAG, "SNMP simulator on /sdcard/snmp, dataset resolver installed");
    return ESP_OK;
}

// snmp_sim_init() scans /sdcard/snmp and reads the sidecars (about 3 KB of stack), too much
// for the 4 KB app_main stack: it runs in a short-lived task with a PSRAM stack (SD reads
// only, no flash or NVS writes), and app_main waits for it.
static SemaphoreHandle_t s_init_done;
static esp_err_t s_init_err;

static void sim_init_task(void *arg)
{
    (void)arg;
    s_init_err = sim_start();
    xSemaphoreGive(s_init_done);
    vTaskSuspend(NULL);   // deleted by api_snmp_start()
}

esp_err_t api_snmp_start(void)
{
    snmp_agent_set_app_hooks(&APP_HOOKS);
    snmp_agent_set_trap_done_hook(on_trap_done, NULL);
    // The trap worker and what it keeps (TCB, signals, UDP socket) now, with the other boot-time
    // allocations, not in the middle of the free internal heap at the first trap.
    if (snmp_agent_json_trap_start() != ESP_OK) {
        ESP_LOGW(TAG, "trap worker not started (no memory): the first trap request retries");
    }
    s_init_done = xSemaphoreCreateBinary();
    TaskHandle_t t = NULL;
    if (s_init_done == NULL ||
        xTaskCreatePinnedToCoreWithCaps(sim_init_task, "snmp_sim_init", 6144, NULL, 5, &t, tskNO_AFFINITY,
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        ESP_LOGE(TAG, "SNMP simulator: no memory for the init task");
        return ESP_ERR_NO_MEM;
    }
    if (xSemaphoreTake(s_init_done, pdMS_TO_TICKS(15000)) != pdTRUE) {
        ESP_LOGE(TAG, "SNMP simulator: init did not finish in 15 s");
        return ESP_ERR_TIMEOUT;   // the task is left alone; it gives the semaphore when done
    }
    // The task gives the semaphore just before it suspends itself: wait (at most 100 ticks)
    // until it really is suspended before deleting it.
    for (int i = 0; i < 100 && eTaskGetState(t) != eSuspended; i++) {
        vTaskDelay(1);
    }
    vTaskDeleteWithCaps(t);
    vSemaphoreDelete(s_init_done);
    s_init_done = NULL;
    return s_init_err;
}

// ---- shared service functions (REST and MCP) ----

cJSON *api_snmp_json(void)
{
    cJSON *o = cJSON_CreateObject();
    if (o == NULL) {
        return NULL;
    }
    cJSON *cfg = snmp_agent_json_config(), *cnt = snmp_agent_json_counters(), *eng = snmp_agent_json_engine();
    if (cfg == NULL || cnt == NULL || eng == NULL) {
        cJSON_Delete(cfg);
        cJSON_Delete(cnt);
        cJSON_Delete(eng);
        cJSON_Delete(o);
        return NULL;
    }
    cJSON_AddItemToObject(o, "config", cfg);
    cJSON_AddItemToObject(o, "counters", cnt);
    cJSON_AddItemToObject(o, "engine", eng);
    return o;
}

esp_err_t api_snmp_set_config(const cJSON *in, char *msg, size_t msg_len)
{
    esp_err_t err = snmp_agent_json_set_config(in, msg, msg_len);
    if (err == ESP_OK) {
        sync_community();   // a dataset named like the read community is flagged, never served
    }
    return err;
}

// ---- REST ----

// HTTP status for an agent API error (config and user calls).
static const char *status_for(esp_err_t err)
{
    switch (err) {
    case ESP_ERR_INVALID_ARG:
    case ESP_ERR_INVALID_SIZE: return "400 Bad Request";
    case ESP_ERR_NOT_FOUND: return "404 Not Found";
    case ESP_ERR_INVALID_STATE: return "409 Conflict";
    case ESP_ERR_NO_MEM: return "507 Insufficient Storage";
    default: return "500 Internal Server Error";
    }
}

static esp_err_t send_or_500(httpd_req_t *req, cJSON *o)
{
    if (o == NULL) {
        return http_send_error(req, "500 Internal Server Error", "out of memory");
    }
    return http_send_json(req, NULL, o);
}

static esp_err_t get_snmp(httpd_req_t *req)
{
    return send_or_500(req, api_snmp_json());
}

static esp_err_t post_snmp(httpd_req_t *req)
{
    cJSON *body = http_recv_json(req);
    if (body == NULL) {
        return ESP_OK;
    }
    char msg[MSG_LEN] = "";
    esp_err_t err = api_snmp_set_config(body, msg, sizeof msg);
    cJSON_Delete(body);
    if (err != ESP_OK) {
        return http_send_error(req, status_for(err), "%s", msg[0] ? msg : esp_err_to_name(err));
    }
    return send_or_500(req, api_snmp_json());
}

static esp_err_t get_users(httpd_req_t *req)
{
    return send_or_500(req, snmp_agent_json_users());
}

// Zeroes a password string in the parsed request body before it is freed, so it does not
// linger in the heap.
static void wipe(cJSON *body, const char *key)
{
    cJSON *p = cJSON_GetObjectItemCaseSensitive(body, key);
    if (cJSON_IsString(p) && p->valuestring) {
        memset(p->valuestring, 0, strlen(p->valuestring));
    }
}

// Add, or update with "update": true. Key localization (about 2 x 1 MB of hashing) runs here,
// in the server task, which has an internal stack: the user is saved to NVS.
static esp_err_t post_users(httpd_req_t *req)
{
    cJSON *body = http_recv_json(req);
    if (body == NULL) {
        return ESP_OK;
    }
    char msg[MSG_LEN] = "";
    const bool update = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(body, "update"));
    esp_err_t err = update ? snmp_agent_json_update_user(body, msg, sizeof msg)
                           : snmp_agent_json_add_user(body, msg, sizeof msg);
    wipe(body, "auth_pass");
    wipe(body, "priv_pass");
    cJSON_Delete(body);
    if (err != ESP_OK) {
        return http_send_error(req, status_for(err), "%s", msg[0] ? msg : esp_err_to_name(err));
    }
    return send_or_500(req, snmp_agent_json_users());
}

static esp_err_t delete_users(httpd_req_t *req)
{
    char name[SNMP_AGENT_NAME_MAX + 1];
    if (!http_query_str(req, "name", name, sizeof name) || name[0] == '\0') {
        return http_send_error(req, "400 Bad Request", "query parameter 'name' required");
    }
    esp_err_t err = snmp_agent_remove_user(name);
    if (err != ESP_OK) {
        return http_send_error(req, status_for(err), "user '%s': %s", name,
                               err == ESP_ERR_NOT_FOUND ? "no such user" : esp_err_to_name(err));
    }
    return send_or_500(req, snmp_agent_json_users());
}

static esp_err_t get_engine(httpd_req_t *req)
{
    return send_or_500(req, snmp_agent_json_engine());
}

// Traps and informs run as jobs in the SNMP agent's own worker task (audit H3): informs wait
// for acknowledgements (up to a minute), which must never hold the 8080 server. POST queues the
// job and waits at most wait_ms (body, 0..5000, default 5000) in an http_server async worker:
// 200 with the result when it finished, else 202 with {"job", "state": "queued|running", ...};
// GET /api/snmp/trap?job=<id> polls. With every async worker busy it answers from the server
// task without waiting (202 unless the job finished at once).
static esp_err_t trap_reply(httpd_req_t *req, esp_err_t e, cJSON *out, const char *err)
{
    switch (e) {
    case ESP_OK: {
        const char *st = cJSON_GetStringValue(cJSON_GetObjectItem(out, "state"));
        return http_send_json(req, st && strcmp(st, "done") == 0 ? NULL : "202 Accepted", out);
    }
    case ESP_ERR_INVALID_STATE: return http_send_error(req, "503 Service Unavailable", "%s", err);
    case ESP_ERR_NO_MEM: return http_send_error(req, "507 Insufficient Storage", "%s", err[0] ? err : "out of memory");
    case ESP_ERR_NOT_FOUND: return http_send_error(req, "500 Internal Server Error", "%s", err);
    default: return http_send_error(req, "400 Bad Request", "%s", err[0] ? err : "bad request");
    }
}

static esp_err_t post_trap_wait(httpd_req_t *req, int max_wait_ms)
{
    cJSON *body = http_recv_json(req);
    if (body == NULL) {
        return ESP_OK;
    }
    const cJSON *w = cJSON_GetObjectItemCaseSensitive(body, "wait_ms");
    int wait_ms = cJSON_IsNumber(w) ? w->valueint : max_wait_ms;
    if (wait_ms > max_wait_ms) {
        wait_ms = max_wait_ms;
    }
    char err[MSG_LEN] = "";
    cJSON *out = NULL;
    esp_err_t e = snmp_agent_json_trap_submit(body, wait_ms, &out, err, sizeof err);
    cJSON_Delete(body);
    return trap_reply(req, e, out, err);
}

static esp_err_t post_trap_async(httpd_req_t *req)
{
    return post_trap_wait(req, SNMP_AGENT_TRAP_WAIT_MAX_MS);
}

static esp_err_t post_trap(httpd_req_t *req)
{
    esp_err_t err = http_try_async(req, post_trap_async);
    if (err == ESP_ERR_NOT_FINISHED || err == ESP_ERR_NO_MEM) {
        return post_trap_wait(req, 0);   // every worker busy (file transfers): queue, never wait here
    }
    return err;
}

static esp_err_t get_trap(httpd_req_t *req)
{
    long job = 0;
    if (!http_query_int(req, "job", &job) || job <= 0) {
        return http_send_error(req, "400 Bad Request", "query parameter 'job' (from POST /api/snmp/trap) required");
    }
    cJSON *out = NULL;
    esp_err_t e = snmp_agent_json_trap_status((uint32_t)job, &out);
    if (e == ESP_ERR_NOT_FOUND) {
        return http_send_error(req, "404 Not Found", "no trap job %ld (the last %d finished jobs are kept)", job,
                               SNMP_AGENT_TRAP_JOBS_KEPT);
    }
    return send_or_500(req, out);
}

esp_err_t device_api_register_sim_snmp_rest(void);

esp_err_t device_api_register_snmp_rest(void)
{
    static const struct {
        const char *uri;
        httpd_method_t method;
        esp_err_t (*fn)(httpd_req_t *);
    } routes[] = {
        { "/api/snmp", HTTP_GET, get_snmp },
        { "/api/snmp", HTTP_POST, post_snmp },
        { "/api/snmp/users", HTTP_GET, get_users },
        { "/api/snmp/users", HTTP_POST, post_users },
        { "/api/snmp/users", HTTP_DELETE, delete_users },
        { "/api/snmp/engine", HTTP_GET, get_engine },
        { "/api/snmp/trap", HTTP_POST, post_trap },
        { "/api/snmp/trap", HTTP_GET, get_trap },
    };
    esp_err_t first = ESP_OK;
    for (size_t i = 0; i < sizeof routes / sizeof routes[0]; i++) {
        esp_err_t err = http_server_route(routes[i].uri, routes[i].method, routes[i].fn);
        if (first == ESP_OK) {
            first = err;
        }
    }
    esp_err_t err = device_api_register_sim_snmp_rest();
    return first != ESP_OK ? first : err;
}

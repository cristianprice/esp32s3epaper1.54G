// SNMP simulation management (PLAN 13.3): JSON builders shared by REST and MCP, and the
// /api/sim/snmp REST routes (see snmp_api.h). Walks run in the calling task and take the
// simulator's lookup lock per OID only, so the SNMP agent keeps answering meanwhile.
//
// Callers: REST handlers (8080 server task, or an http_server async worker for saves) and the
// MCP tools. The large buffers (info structs, message lists, OID and value text, walk state)
// are PSRAM allocations freed before return, not stack. Nothing here is
// board-specific; the simulator's memory budgets are set per board in snmp_api.c.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_heap_caps.h"
#include "http_server.h"
#include "snmp_api.h"
#include "snmp_sim.h"

#define MSG_LEN      192
#define WALK_DEFAULT 100
#define WALK_MAX     1000
#define WALK_RAW_MAX 200                  // rows with "raw" (up to 16 KB of record text each)
#define WALK_BYTES   (256 * 1024)         // about this much JSON per page, then more: true (audit M9)
#define TEXT_MAX     (SNMP_SIM_VALUE_MAX * 3 + 16)   // octets as "0A 1B ..."
#define OID_TEXT_MAX (SNMP_SIM_OID_MAX * 11 + 2)

// Zeroed PSRAM buffer (heap_caps_free to release).
static void *ps_alloc(size_t n)
{
    return heap_caps_calloc(1, n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
}

// Fills msg with "<what>: <error text>" and returns e as int (the API's error convention).
static int fail(snmp_sim_err_t e, char *msg, size_t n, const char *what)
{
    snprintf(msg, n, "%s: %s", what, snmp_sim_err_str(e));
    return (int)e;
}

const char *api_sim_snmp_http_status(int sim_err)
{
    switch ((snmp_sim_err_t)sim_err) {
    case SNMP_SIM_OK: return "200 OK";
    case SNMP_SIM_ERR_NO_DATASET: return "404 Not Found";
    case SNMP_SIM_ERR_NOT_READY:
    case SNMP_SIM_ERR_BUSY:
    case SNMP_SIM_ERR_DISABLED: return "503 Service Unavailable";
    case SNMP_SIM_ERR_NO_SUCH_OBJECT:
    case SNMP_SIM_ERR_END_OF_MIB: return "404 Not Found";
    case SNMP_SIM_ERR_NOT_WRITABLE:
    case SNMP_SIM_ERR_NO_CREATION: return "409 Conflict";
    case SNMP_SIM_ERR_NO_MEM: return "507 Insufficient Storage";
    case SNMP_SIM_ERR_IO: return "500 Internal Server Error";
    default: return "400 Bad Request";
    }
}

static const char *fmt_name(snmp_sim_format_t f)
{
    return f == SNMP_SIM_FMT_WALK ? "walk" : "snmprec";
}

static const char *mode_name(snmp_sim_index_mode_t m)
{
    return m == SNMP_SIM_IDX_FULL ? "full" : m == SNMP_SIM_IDX_SPARSE ? "sparse" : "none";
}

// The dataset fields shared by the list and info answers (see the MCP tool descriptions).
static void add_info(cJSON *o, const snmp_sim_info_t *in)
{
    cJSON_AddStringToObject(o, "name", in->name);
    cJSON_AddStringToObject(o, "format", fmt_name(in->format));
    char file[SNMP_SIM_NAME_MAX + 16];
    snprintf(file, sizeof file, "/snmp/%s.%s", in->name, fmt_name(in->format));
    cJSON_AddStringToObject(o, "file", file);
    cJSON_AddStringToObject(o, "state", snmp_sim_state_str(in->state));
    cJSON_AddStringToObject(o, "index_mode", mode_name(in->index_mode));
    cJSON_AddNumberToObject(o, "oid_count", in->oid_count);
    cJSON_AddNumberToObject(o, "warnings", in->warnings);
    cJSON_AddNumberToObject(o, "errors", in->errors);
    cJSON_AddNumberToObject(o, "duplicates", in->duplicates);
    cJSON_AddNumberToObject(o, "skipped", in->skipped);
    cJSON_AddNumberToObject(o, "overlay_count", in->overlay_count);
    cJSON_AddBoolToObject(o, "enabled", in->enabled);
    cJSON_AddBoolToObject(o, "writable", in->writable);
    cJSON_AddBoolToObject(o, "live_uptime", in->live_uptime);
    cJSON_AddBoolToObject(o, "conflict", in->conflict);
    cJSON_AddBoolToObject(o, "reindexing", in->reindexing);
    cJSON_AddBoolToObject(o, "saving", in->saving);
    if (in->last_save >= 0) {   // the last background save (MCP snmp_sim_save)
        cJSON_AddStringToObject(o, "last_save", snmp_sim_err_str((snmp_sim_err_t)in->last_save));
    }
    cJSON_AddBoolToObject(o, "flagged", in->flagged);
    cJSON_AddBoolToObject(o, "both_formats", in->both_formats);
    cJSON_AddStringToObject(o, "description", in->description);
    cJSON_AddNumberToObject(o, "index_bytes", in->index_bytes);
    cJSON_AddNumberToObject(o, "index_ms", in->index_ms);
    cJSON_AddNumberToObject(o, "file_size", (double)in->file_size);
    cJSON_AddNumberToObject(o, "file_mtime", (double)in->file_mtime);
}

cJSON *api_sim_snmp_list_json(void)
{
    snmp_sim_info_t *list = ps_alloc(SNMP_SIM_MAX_DATASETS * sizeof *list);
    if (list == NULL) {
        return NULL;
    }
    const size_t n = snmp_sim_list(list, SNMP_SIM_MAX_DATASETS);
    cJSON *o = cJSON_CreateObject();
    cJSON *arr = cJSON_AddArrayToObject(o, "datasets");
    if (arr == NULL) {   // audit L9: no rows into a parent that does not exist
        cJSON_Delete(o);
        heap_caps_free(list);
        return NULL;
    }
    for (size_t i = 0; i < n; i++) {
        cJSON *d = cJSON_CreateObject();
        if (cJSON_AddItemToArray(arr, d)) {
            add_info(d, &list[i]);
        } else {
            cJSON_Delete(d);
        }
    }
    cJSON_AddStringToObject(o, "dir", "/snmp");
    heap_caps_free(list);
    return o;
}

int api_sim_snmp_info_json(const char *name, cJSON **out, char *msg, size_t msg_len)
{
    *out = NULL;
    snmp_sim_info_t *in = ps_alloc(sizeof *in);
    snmp_sim_msg_t *msgs = ps_alloc(SNMP_SIM_MSG_MAX * sizeof *msgs);
    if (in == NULL || msgs == NULL) {
        heap_caps_free(in);
        heap_caps_free(msgs);
        return fail(SNMP_SIM_ERR_NO_MEM, msg, msg_len, "info");
    }
    snmp_sim_err_t e = snmp_sim_info(name, in);
    if (e != SNMP_SIM_OK) {
        heap_caps_free(in);
        heap_caps_free(msgs);
        return fail(e, msg, msg_len, name);
    }
    cJSON *o = cJSON_CreateObject();
    cJSON *arr = cJSON_AddArrayToObject(o, "messages");
    if (arr == NULL) {   // audit L9
        cJSON_Delete(o);
        heap_caps_free(in);
        heap_caps_free(msgs);
        return fail(SNMP_SIM_ERR_NO_MEM, msg, msg_len, "info");
    }
    add_info(o, in);
    const size_t n = snmp_sim_messages(name, msgs, SNMP_SIM_MSG_MAX);
    for (size_t i = 0; i < n; i++) {
        cJSON *m = cJSON_CreateObject();
        if (!cJSON_AddItemToArray(arr, m)) {
            cJSON_Delete(m);
            continue;
        }
        cJSON_AddNumberToObject(m, "line", msgs[i].line);
        cJSON_AddStringToObject(m, "level", msgs[i].error ? "error" : "warning");
        cJSON_AddStringToObject(m, "text", msgs[i].text);
    }
    heap_caps_free(in);
    heap_caps_free(msgs);
    *out = o;
    return SNMP_SIM_OK;
}

// ---- walk ----
// snmp_sim_walk calls walk_cb per record in OID order; a page ends at max rows, at the end of
// the prefix subtree, or once about WALK_BYTES of JSON were produced.

typedef struct {
    cJSON *arr;
    const uint32_t *prefix;
    size_t prefix_len;
    bool raw;
    bool left_prefix;       // stopped at the end of the subtree
    bool full;              // stopped at WALK_BYTES
    size_t bytes;           // estimated JSON size of the rows so far
    uint32_t count;
    char *text;             // TEXT_MAX
    char *oid_text;         // OID_TEXT_MAX
    char *last;             // OID_TEXT_MAX: last OID added
} walk_ctx_t;

// Letter for snmp_sim_value_from_text() that round-trips the displayed value.
static const char *edit_type(const snmp_sim_value_t *v, const char *text)
{
    switch (v->type) {
    case SNMP_SIM_T_INTEGER: return "i";
    case SNMP_SIM_T_OCTETS:
        return strlen(text) == v->len && memcmp(text, v->v.bytes, v->len) == 0 ? "s" : "x";
    case SNMP_SIM_T_NULL: return "n";
    case SNMP_SIM_T_OID: return "o";
    case SNMP_SIM_T_IPADDR: return "a";
    case SNMP_SIM_T_COUNTER32: return "c";
    case SNMP_SIM_T_GAUGE32: return "u";
    case SNMP_SIM_T_TIMETICKS: return "t";
    case SNMP_SIM_T_OPAQUE: return "opaque";
    case SNMP_SIM_T_COUNTER64: return "C";
    default: return "";
    }
}

static void add_row(walk_ctx_t *c, const uint32_t *oid, size_t oid_len, const snmp_sim_value_t *val,
                    const char *raw, size_t raw_len)
{
    snmp_sim_oid_format(oid, oid_len, c->oid_text, OID_TEXT_MAX);
    snmp_sim_value_to_text(val, c->text, TEXT_MAX);
    cJSON *r = cJSON_CreateObject();
    if (!cJSON_AddItemToArray(c->arr, r)) {   // audit L9: the row would leak
        cJSON_Delete(r);
        r = NULL;   // the cJSON_Add* below are no-ops
    }
    cJSON_AddStringToObject(r, "oid", c->oid_text);
    cJSON_AddStringToObject(r, "type", snmp_sim_type_name(val->type));
    cJSON_AddNumberToObject(r, "tag", val->type);
    cJSON_AddStringToObject(r, "edit_type", edit_type(val, c->text));
    cJSON_AddStringToObject(r, "value", c->text);
    cJSON_AddBoolToObject(r, "edited", raw == NULL);   // overlay value (unsaved edit)
    if (c->raw && raw) {
        char *s = ps_alloc(raw_len + 1);
        if (s) {
            memcpy(s, raw, raw_len);
            cJSON_AddStringToObject(r, "raw", s);
            heap_caps_free(s);
        }
    }
    memcpy(c->last, c->oid_text, OID_TEXT_MAX);
    c->count++;
    c->bytes += strlen(c->oid_text) + strlen(c->text) + (c->raw && raw ? raw_len : 0) + 96;
}

// oid is in the subtree of prefix (or equal to it).
static bool under(const uint32_t *oid, size_t len, const uint32_t *prefix, size_t plen)
{
    return len >= plen && memcmp(oid, prefix, plen * sizeof(uint32_t)) == 0;
}

// Returns false to stop the walk (left the subtree or the page is full).
static bool walk_cb(void *ctx, const uint32_t *oid, size_t oid_len, const snmp_sim_value_t *val, const char *raw,
                    size_t raw_len)
{
    walk_ctx_t *c = ctx;
    if (c->prefix_len && !under(oid, oid_len, c->prefix, c->prefix_len)) {
        c->left_prefix = true;
        return false;
    }
    if (c->bytes >= WALK_BYTES) {   // the page is big enough: the client continues from "next"
        c->full = true;
        return false;
    }
    add_row(c, oid, oid_len, val, raw, raw_len);
    return true;
}

int api_sim_snmp_walk_json(const char *name, const char *oid, const char *prefix, int max, bool raw,
                           cJSON **out, char *msg, size_t msg_len)
{
    *out = NULL;
    if (max <= 0) {
        max = WALK_DEFAULT;
    }
    if (max > WALK_MAX) {
        max = WALK_MAX;
    }
    if (raw && max > WALK_RAW_MAX) {
        max = WALK_RAW_MAX;
    }
    uint32_t *start = ps_alloc(2 * SNMP_SIM_OID_MAX * sizeof(uint32_t));
    snmp_sim_value_t *val = ps_alloc(sizeof *val);
    walk_ctx_t c = { .raw = raw, .text = ps_alloc(TEXT_MAX), .oid_text = ps_alloc(OID_TEXT_MAX),
                     .last = ps_alloc(OID_TEXT_MAX) };
    int ret = SNMP_SIM_OK;
    if (start == NULL || val == NULL || c.text == NULL || c.oid_text == NULL || c.last == NULL) {
        ret = fail(SNMP_SIM_ERR_NO_MEM, msg, msg_len, "walk");
        goto done;
    }
    uint32_t *pfx = start + SNMP_SIM_OID_MAX;
    size_t start_len = 0, pfx_len = 0;
    if (oid && oid[0] && !snmp_sim_oid_parse(oid, start, &start_len)) {
        snprintf(msg, msg_len, "oid '%s' is not a numeric OID (1.3.6.1...)", oid);
        ret = SNMP_SIM_ERR_BAD_VALUE;
        goto done;
    }
    if (prefix && prefix[0] && !snmp_sim_oid_parse(prefix, pfx, &pfx_len)) {
        snprintf(msg, msg_len, "prefix '%s' is not a numeric OID", prefix);
        ret = SNMP_SIM_ERR_BAD_VALUE;
        goto done;
    }
    if (pfx_len && start_len == 0) {   // no start: begin at the subtree
        memcpy(start, pfx, pfx_len * sizeof(uint32_t));
        start_len = pfx_len;
    }
    c.prefix = pfx;
    c.prefix_len = pfx_len;
    c.arr = cJSON_CreateArray();
    if (c.arr == NULL) {
        ret = fail(SNMP_SIM_ERR_NO_MEM, msg, msg_len, "walk");
        goto done;
    }
    // The subtree root itself, when it is an object (a walk starts after its start OID).
    if (pfx_len && start_len == pfx_len && memcmp(start, pfx, pfx_len * sizeof(uint32_t)) == 0 &&
        snmp_sim_get(name, start, start_len, val) == SNMP_SIM_OK) {
        add_row(&c, start, start_len, val, NULL, 0);
        cJSON *row = cJSON_GetArrayItem(c.arr, 0);
        if (row != NULL) {
            cJSON *f = cJSON_CreateFalse();
            if (!cJSON_ReplaceItemInObject(row, "edited", f)) {
                cJSON_Delete(f);
            }
        }
    }
    uint32_t got = 0;
    snmp_sim_err_t e = SNMP_SIM_OK;
    if ((uint32_t)max > c.count) {
        e = snmp_sim_walk(name, start, start_len, (uint32_t)max - c.count, walk_cb, &c, &got);
    }
    if (e != SNMP_SIM_OK) {
        cJSON_Delete(c.arr);
        ret = fail(e, msg, msg_len, name);
        goto done;
    }
    cJSON *o = cJSON_CreateObject();
    if (o == NULL) {   // never "ok" without a result (MCP would answer with nothing)
        cJSON_Delete(c.arr);
        ret = fail(SNMP_SIM_ERR_NO_MEM, msg, msg_len, "walk");
        goto done;
    }
    cJSON_AddStringToObject(o, "name", name);
    cJSON_AddItemToObject(o, "oids", c.arr);
    cJSON_AddNumberToObject(o, "count", c.count);
    const bool more = !c.left_prefix && (c.full || c.count >= (uint32_t)max);
    cJSON_AddBoolToObject(o, "more", more);
    if (c.count) {
        cJSON_AddStringToObject(o, "next", c.last);   // pass as ?oid= for the next page
    }
    *out = o;
done:
    heap_caps_free(start);
    heap_caps_free(val);
    heap_caps_free(c.text);
    heap_caps_free(c.oid_text);
    heap_caps_free(c.last);
    return ret;
}

// ---- edits and actions ----

static bool parse_oid(const char *text, uint32_t *oid, size_t *len, char *msg, size_t msg_len)
{
    if (text == NULL || !snmp_sim_oid_parse(text, oid, len) || *len == 0) {
        snprintf(msg, msg_len, "'oid' must be a numeric OID such as 1.3.6.1.2.1.1.5.0");
        return false;
    }
    return true;
}

int api_sim_snmp_set(const char *name, const char *oid, const char *type, const char *value, char *msg,
                     size_t msg_len)
{
    uint32_t *o = ps_alloc(SNMP_SIM_OID_MAX * sizeof(uint32_t));
    snmp_sim_value_t *val = ps_alloc(sizeof *val);
    size_t len = 0;
    int ret = SNMP_SIM_OK;
    if (o == NULL || val == NULL) {
        ret = fail(SNMP_SIM_ERR_NO_MEM, msg, msg_len, "set");
    } else if (!parse_oid(oid, o, &len, msg, msg_len)) {
        ret = SNMP_SIM_ERR_BAD_VALUE;
    } else if (type == NULL || value == NULL || snmp_sim_value_from_text(type, value, val) != SNMP_SIM_OK) {
        snprintf(msg, msg_len, "bad 'type'/'value': type is i s x n o a c u t C (or integer, string, hex, "
                 "null, oid, ipaddress, counter32, gauge32, timeticks, opaque, counter64)");
        ret = SNMP_SIM_ERR_BAD_VALUE;
    } else {
        snmp_sim_err_t e = snmp_sim_edit_set(name, o, len, val);
        if (e != SNMP_SIM_OK) {
            ret = fail(e, msg, msg_len, name);
        }
    }
    heap_caps_free(o);
    heap_caps_free(val);
    return ret;
}

int api_sim_snmp_delete(const char *name, const char *oid, char *msg, size_t msg_len)
{
    uint32_t *o = ps_alloc(SNMP_SIM_OID_MAX * sizeof(uint32_t));
    size_t len = 0;
    int ret = SNMP_SIM_OK;
    if (o == NULL) {
        ret = fail(SNMP_SIM_ERR_NO_MEM, msg, msg_len, "delete");
    } else if (!parse_oid(oid, o, &len, msg, msg_len)) {
        ret = SNMP_SIM_ERR_BAD_VALUE;
    } else {
        snmp_sim_err_t e = snmp_sim_edit_delete(name, o, len);
        if (e != SNMP_SIM_OK) {
            ret = fail(e, msg, msg_len, name);
        }
    }
    heap_caps_free(o);
    return ret;
}

int api_sim_snmp_save(const char *name, char *msg, size_t msg_len)
{
    snmp_sim_err_t e = snmp_sim_save(name);
    return e == SNMP_SIM_OK ? SNMP_SIM_OK : fail(e, msg, msg_len, name);
}

int api_sim_snmp_save_async(const char *name, uint32_t wait_ms, bool *pending, char *msg, size_t msg_len)
{
    snmp_sim_err_t e = snmp_sim_save_async(name, wait_ms, pending);
    if (e == SNMP_SIM_ERR_BUSY) {
        snprintf(msg, msg_len, "%s: busy (a save or re-index of this dataset is running; poll snmp_sim_info)", name);
        return (int)e;
    }
    return e == SNMP_SIM_OK ? SNMP_SIM_OK : fail(e, msg, msg_len, name);
}

int api_sim_snmp_discard(const char *name, char *msg, size_t msg_len)
{
    snmp_sim_err_t e = snmp_sim_discard(name);
    return e == SNMP_SIM_OK ? SNMP_SIM_OK : fail(e, msg, msg_len, name);
}

int api_sim_snmp_reindex(const char *name, char *msg, size_t msg_len)
{
    snmp_sim_err_t e = snmp_sim_reindex(name, false);
    return e == SNMP_SIM_OK ? SNMP_SIM_OK : fail(e, msg, msg_len, name);
}

// Boolean argument as 1 / 0, or -1 when absent (snmp_sim_configure keeps the value).
static int tri(const cJSON *args, const char *key)
{
    const cJSON *b = cJSON_GetObjectItemCaseSensitive(args, key);
    return cJSON_IsBool(b) ? cJSON_IsTrue(b) : -1;
}

int api_sim_snmp_configure(const char *name, const cJSON *args, char *msg, size_t msg_len)
{
    const cJSON *d = cJSON_GetObjectItemCaseSensitive(args, "description");
    if (d && (!cJSON_IsString(d) || strlen(d->valuestring) >= SNMP_SIM_DESC_MAX)) {
        snprintf(msg, msg_len, "'description' must be a string of up to %d characters", SNMP_SIM_DESC_MAX - 1);
        return SNMP_SIM_ERR_BAD_VALUE;
    }
    snmp_sim_err_t e = snmp_sim_configure(name, tri(args, "enabled"), tri(args, "writable"), tri(args, "live_uptime"),
                                          d ? d->valuestring : NULL);
    return e == SNMP_SIM_OK ? SNMP_SIM_OK : fail(e, msg, msg_len, name);
}

// ---- REST ----

// REST answer: the error with its HTTP status, or the JSON (taken over).
static esp_err_t send_sim(httpd_req_t *req, int err, cJSON *o, const char *msg)
{
    if (err != SNMP_SIM_OK) {
        return http_send_error(req, api_sim_snmp_http_status(err), "%s", msg);
    }
    if (o == NULL) {
        return http_send_error(req, "500 Internal Server Error", "out of memory");
    }
    return http_send_json(req, NULL, o);
}

// "/api/sim/snmp/<name>[/<action>]" -> name, action ("" if none). False if malformed.
static bool split_uri(const char *uri, char *name, char *action, size_t action_len)
{
    static const char BASE[] = "/api/sim/snmp/";
    if (strncmp(uri, BASE, sizeof BASE - 1) != 0) {
        return false;
    }
    const char *p = uri + sizeof BASE - 1;
    const char *q = strchr(p, '?');
    size_t n = q ? (size_t)(q - p) : strlen(p);
    const char *slash = memchr(p, '/', n);
    const size_t nl = slash ? (size_t)(slash - p) : n;
    if (nl == 0 || nl > SNMP_SIM_NAME_MAX) {
        return false;
    }
    memcpy(name, p, nl);
    name[nl] = '\0';
    action[0] = '\0';
    if (slash) {
        const size_t al = n - nl - 1;
        if (al >= action_len) {
            return false;
        }
        memcpy(action, slash + 1, al);
        action[al] = '\0';
    }
    return snmp_sim_valid_name(name);
}

static esp_err_t get_list(httpd_req_t *req)
{
    return send_sim(req, SNMP_SIM_OK, api_sim_snmp_list_json(), "");
}

static esp_err_t get_dataset(httpd_req_t *req)
{
    char name[SNMP_SIM_NAME_MAX + 1], action[16], msg[MSG_LEN] = "";
    if (!split_uri(req->uri, name, action, sizeof action)) {
        return http_send_error(req, "400 Bad Request", "expected /api/sim/snmp/<name>[/walk]; names are [A-Za-z0-9._-]{1,32}");
    }
    cJSON *o = NULL;
    int err;
    if (action[0] == '\0') {
        err = api_sim_snmp_info_json(name, &o, msg, sizeof msg);
    } else if (strcmp(action, "walk") == 0) {
        char *oid = ps_alloc(OID_TEXT_MAX), *pfx = ps_alloc(OID_TEXT_MAX);
        if (oid == NULL || pfx == NULL) {
            heap_caps_free(oid);
            heap_caps_free(pfx);
            return http_send_error(req, "507 Insufficient Storage", "out of memory");
        }
        long max = WALK_DEFAULT, raw = 0;
        http_query_str(req, "oid", oid, OID_TEXT_MAX);
        http_query_str(req, "prefix", pfx, OID_TEXT_MAX);
        http_query_int(req, "max", &max);
        http_query_int(req, "raw", &raw);
        err = api_sim_snmp_walk_json(name, oid, pfx, (int)max, raw != 0, &o, msg, sizeof msg);
        heap_caps_free(oid);
        heap_caps_free(pfx);
    } else {
        return http_send_error(req, "404 Not Found", "unknown action '%s' (GET: walk)", action);
    }
    return send_sim(req, err, o, msg);
}

static const char *jstr(const cJSON *o, const char *key)
{
    const cJSON *s = cJSON_GetObjectItemCaseSensitive(o, key);
    return cJSON_IsString(s) ? s->valuestring : NULL;
}

// POST actions; on success the answer is the dataset info after the change.
static esp_err_t post_dataset_run(httpd_req_t *req)
{
    char name[SNMP_SIM_NAME_MAX + 1], action[16], msg[MSG_LEN] = "";
    if (!split_uri(req->uri, name, action, sizeof action) || action[0] == '\0') {
        return http_send_error(req, "400 Bad Request",
                               "expected POST /api/sim/snmp/<name>/{set,delete,save,discard,reindex,configure}");
    }
    cJSON *body = http_recv_json(req);
    if (body == NULL) {
        return ESP_OK;
    }
    int err;
    if (strcmp(action, "set") == 0) {
        const cJSON *v = cJSON_GetObjectItemCaseSensitive(body, "value");
        char num[32];
        const char *value = jstr(body, "value");
        if (value == NULL && cJSON_IsNumber(v)) {
            snprintf(num, sizeof num, "%.0f", v->valuedouble);
            value = num;
        }
        err = api_sim_snmp_set(name, jstr(body, "oid"), jstr(body, "type"), value, msg, sizeof msg);
    } else if (strcmp(action, "delete") == 0) {
        err = api_sim_snmp_delete(name, jstr(body, "oid"), msg, sizeof msg);
    } else if (strcmp(action, "save") == 0) {
        err = api_sim_snmp_save(name, msg, sizeof msg);
    } else if (strcmp(action, "discard") == 0) {
        err = api_sim_snmp_discard(name, msg, sizeof msg);
    } else if (strcmp(action, "reindex") == 0) {
        err = api_sim_snmp_reindex(name, msg, sizeof msg);
    } else if (strcmp(action, "configure") == 0) {
        err = api_sim_snmp_configure(name, body, msg, sizeof msg);
    } else {
        cJSON_Delete(body);
        return http_send_error(req, "404 Not Found", "unknown action '%s'", action);
    }
    cJSON_Delete(body);
    cJSON *o = NULL;
    if (err == SNMP_SIM_OK) {
        int e2 = api_sim_snmp_info_json(name, &o, msg, sizeof msg);
        if (e2 != SNMP_SIM_OK) {   // e.g. a reindex dropped it meanwhile: still a success
            return http_send_ok(req, action);
        }
    }
    return send_sim(req, err, o, msg);
}

// A save rewrites the dataset file, syncs it and re-indexes it (seconds for a big dataset, and
// it may first wait for a running re-index): it runs in an http_server async worker, never in
// the 8080 server task (audit M11). SD only, so the worker's PSRAM stack is fine. The other
// actions only touch RAM or queue work.
static esp_err_t post_dataset(httpd_req_t *req)
{
    char name[SNMP_SIM_NAME_MAX + 1], action[16];
    if (split_uri(req->uri, name, action, sizeof action) && strcmp(action, "save") == 0) {
        esp_err_t err = http_try_async(req, post_dataset_run);
        if (err == ESP_ERR_NOT_FINISHED || err == ESP_ERR_NO_MEM) {
            return http_send_error(req, "503 Service Unavailable", "every HTTP worker is busy (file transfers); retry");
        }
        return err;
    }
    return post_dataset_run(req);
}

esp_err_t device_api_register_sim_snmp_rest(void)
{
    // Exact path first, then the wildcards of the same methods (first match wins).
    esp_err_t first = http_server_route("/api/sim/snmp", HTTP_GET, get_list);
    esp_err_t err = http_server_route("/api/sim/snmp/*", HTTP_GET, get_dataset);
    if (first == ESP_OK) {
        first = err;
    }
    err = http_server_route("/api/sim/snmp/*", HTTP_POST, post_dataset);
    return first != ESP_OK ? first : err;
}

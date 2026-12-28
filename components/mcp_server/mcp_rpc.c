/**
 * @file mcp_rpc.c
 * @brief JSON-RPC 2.0 parsing and MCP method dispatch.
 *
 * Runs under the MCP run mutex (see mcp_http.c), one HTTP body at a time: in the http_server
 * task for small bodies, in the "mcp" task for larger ones (over CONFIG_MCP_INLINE_MAX_KB).
 * Handles single messages and batches; notifications and client
 * responses produce no output. Protocol errors use the standard JSON-RPC
 * codes; tool failures are reported inside a successful result with
 * `isError: true`, as MCP requires, so the LLM can read and correct them.
 */
#include "board.h"
#include "mcp_internal.h"

#include <string.h>
#include "esp_app_desc.h"
#include "esp_log.h"
#include "esp_timer.h"

static const char *TAG = "mcp_rpc";

/* Standard JSON-RPC 2.0 error codes (specification section 5.1). */
enum {
    RPC_PARSE_ERROR = -32700,
    RPC_INVALID_REQUEST = -32600,
    RPC_METHOD_NOT_FOUND = -32601,
    RPC_INVALID_PARAMS = -32602,
    RPC_INTERNAL_ERROR = -32603,
};

/** Protocol revisions we can speak, newest first; the first one is our default. */
static const char *const PROTOCOL_VERSIONS[] = {"2025-06-18", "2025-03-26", "2024-11-05"};

/* ---- Message builders --------------------------------------------------- */

/* Response skeleton echoing the request id; id NULL gives "id": null, which JSON-RPC requires
 * when the id could not be determined (parse error, invalid request). */
static cJSON *make_response(const cJSON *id)
{
    cJSON *resp = cJSON_CreateObject();
    cJSON_AddStringToObject(resp, "jsonrpc", "2.0");
    cJSON_AddItemToObject(resp, "id", id ? cJSON_Duplicate(id, true) : cJSON_CreateNull());
    return resp;
}

/* Success response; takes ownership of result. */
static cJSON *make_result(const cJSON *id, cJSON *result)
{
    cJSON *resp = make_response(id);
    cJSON_AddItemToObject(resp, "result", result);
    return resp;
}

/* Error response {code, message}; also logged. */
static cJSON *make_error(const cJSON *id, int code, const char *msg)
{
    ESP_LOGW(TAG, "rpc error %d: %s", code, msg);
    cJSON *resp = make_response(id);
    cJSON *err = cJSON_AddObjectToObject(resp, "error");
    cJSON_AddNumberToObject(err, "code", code);
    cJSON_AddStringToObject(err, "message", msg);
    return resp;
}

const char MCP_RPC_OOM_JSON[] =
    "{\"jsonrpc\":\"2.0\",\"id\":null,\"error\":{\"code\":-32603,\"message\":\"out of memory\"}}";

void mcp_rpc_free_reply(char *json)
{
    if (json && json != MCP_RPC_OOM_JSON) {
        mcp_free(json);
    }
}

/* true for messages that get no answer: notifications (method, no id) and responses sent by
 * the client (no method, result or error). Everything else, invalid messages included, is
 * answered. */
static bool is_silent(const cJSON *msg)
{
    if (!cJSON_IsObject(msg)) {
        return false;
    }
    if (cJSON_GetObjectItem(msg, "method")) {
        return cJSON_GetObjectItem(msg, "id") == NULL;
    }
    return cJSON_GetObjectItem(msg, "result") || cJSON_GetObjectItem(msg, "error");
}

char *mcp_rpc_error_json(int code, const char *msg)
{
    mcp_mem_init();
    cJSON *resp = make_error(NULL, code, msg);
    char *out = cJSON_PrintUnformatted(resp);
    cJSON_Delete(resp);
    return out;
}

/* ---- Methods ------------------------------------------------------------ */

/* MCP initialize: protocol version negotiation, capabilities (tools only, no list_changed
 * notifications), serverInfo and the optional instructions text. */
static cJSON *do_initialize(const cJSON *id, const cJSON *params)
{
    /* Echo the client's version when we support it, otherwise offer ours. */
    const char *want = cJSON_GetStringValue(cJSON_GetObjectItem(params, "protocolVersion"));
    const char *version = PROTOCOL_VERSIONS[0];
    for (size_t i = 0; want && i < sizeof(PROTOCOL_VERSIONS) / sizeof(PROTOCOL_VERSIONS[0]); i++) {
        if (strcmp(want, PROTOCOL_VERSIONS[i]) == 0) {
            version = PROTOCOL_VERSIONS[i];
        }
    }
    const cJSON *ci = cJSON_GetObjectItem(params, "clientInfo");
    ESP_LOGI(TAG, "initialize: client '%s' %s, protocol %s -> %s",
             cJSON_GetStringValue(cJSON_GetObjectItem(ci, "name")) ?: "?",
             cJSON_GetStringValue(cJSON_GetObjectItem(ci, "version")) ?: "",
             want ? want : "?", version);

    cJSON *res = cJSON_CreateObject();
    cJSON_AddStringToObject(res, "protocolVersion", version);
    cJSON *caps = cJSON_AddObjectToObject(res, "capabilities");
    cJSON *tools = cJSON_AddObjectToObject(caps, "tools");
    cJSON_AddFalseToObject(tools, "listChanged");
    cJSON *info = cJSON_AddObjectToObject(res, "serverInfo");
    cJSON_AddStringToObject(info, "name", BOARD_HOSTNAME);
    cJSON_AddStringToObject(info, "title", BOARD_DEVICE_NAME " (" BOARD_MODEL ")");
    cJSON_AddStringToObject(info, "version", esp_app_get_description()->version);
    const char *instr = mcp_registry_instructions();
    if (instr) {
        cJSON_AddStringToObject(res, "instructions", instr);
    }
    return make_result(id, res);
}

static cJSON *do_tools_list(const cJSON *id)
{
    cJSON *res = cJSON_CreateObject();
    cJSON_AddItemToObject(res, "tools", mcp_registry_list());
    ESP_LOGD(TAG, "tools/list: %u tools", (unsigned)mcp_registry_count());
    return make_result(id, res);
}

/* Set at boot; a plain static read without a lock. */
static mcp_call_hook_t s_call_hook;

void mcp_server_set_call_hook(mcp_call_hook_t hook)
{
    s_call_hook = hook;
}

/* tools/call: a missing or unknown tool and non-object arguments are protocol errors (-32602);
 * everything the tool reports, including a non-ESP_OK return, becomes a result with isError. */
static cJSON *do_tools_call(const cJSON *id, const cJSON *params)
{
    const char *name = cJSON_GetStringValue(cJSON_GetObjectItem(params, "name"));
    if (!name) {
        return make_error(id, RPC_INVALID_PARAMS, "tools/call: missing 'name'");
    }
    const mcp_tool_t *tool = mcp_registry_find(name);
    if (!tool) {
        char msg[96];
        snprintf(msg, sizeof(msg), "Unknown tool: %s", name);
        return make_error(id, RPC_INVALID_PARAMS, msg);
    }
    const cJSON *args = cJSON_GetObjectItem(params, "arguments");
    cJSON *empty = NULL;
    if (!args || cJSON_IsNull(args)) {
        args = empty = cJSON_CreateObject();
    } else if (!cJSON_IsObject(args)) {
        return make_error(id, RPC_INVALID_PARAMS, "tools/call: 'arguments' must be an object");
    }

    if (s_call_hook) {
        s_call_hook(name);
    }
    mcp_result_t r = {.content = cJSON_CreateArray()};
    int64_t t0 = esp_timer_get_time();
    esp_err_t err = tool->fn(args, &r);
    int64_t dt_ms = (esp_timer_get_time() - t0) / 1000;
    cJSON_Delete(empty);

    /* A hard failure still becomes a tool result the LLM can read. */
    if (err != ESP_OK && !r.is_error) {
        mcp_result_error(&r, "%s failed: %s", name, esp_err_to_name(err));
    }
    if (r.is_error) {
        ESP_LOGW(TAG, "tool %s -> error (%lld ms)", name, (long long)dt_ms);
    } else {
        ESP_LOGI(TAG, "tool %s ok (%lld ms)", name, (long long)dt_ms);
    }

    cJSON *res = cJSON_CreateObject();
    cJSON_AddItemToObject(res, "content", r.content);
    if (r.structured) {
        cJSON_AddItemToObject(res, "structuredContent", r.structured);
    }
    cJSON_AddBoolToObject(res, "isError", r.is_error);
    return make_result(id, res);
}

/**
 * Handles one message. Returns the response, or NULL for notifications and
 * for responses sent by the client (we never send requests, so ignore them).
 */
static cJSON *handle_one(const cJSON *msg)
{
    if (!cJSON_IsObject(msg)) {
        return make_error(NULL, RPC_INVALID_REQUEST, "message must be a JSON object");
    }
    const cJSON *id = cJSON_GetObjectItem(msg, "id");
    const char *ver = cJSON_GetStringValue(cJSON_GetObjectItem(msg, "jsonrpc"));
    const char *method = cJSON_GetStringValue(cJSON_GetObjectItem(msg, "method"));
    const cJSON *params = cJSON_GetObjectItem(msg, "params");

    if (!method) {
        if (cJSON_GetObjectItem(msg, "result") || cJSON_GetObjectItem(msg, "error")) {
            return NULL;
        }
        return make_error(id, RPC_INVALID_REQUEST, "missing 'method'");
    }
    if (!ver || strcmp(ver, "2.0") != 0) {
        return make_error(id, RPC_INVALID_REQUEST, "'jsonrpc' must be \"2.0\"");
    }
    if (!id) {
        /* notifications/initialized, notifications/cancelled, ... */
        ESP_LOGD(TAG, "notification %s", method);
        return NULL;
    }
    ESP_LOGD(TAG, "request %s", method);
    if (strcmp(method, "initialize") == 0) {
        return do_initialize(id, params);
    }
    if (strcmp(method, "ping") == 0) {
        return make_result(id, cJSON_CreateObject());
    }
    if (strcmp(method, "tools/list") == 0) {
        return do_tools_list(id);
    }
    if (strcmp(method, "tools/call") == 0) {
        return do_tools_call(id, params);
    }
    char msg_buf[96];
    snprintf(msg_buf, sizeof(msg_buf), "Method not found: %s", method);
    return make_error(id, RPC_METHOD_NOT_FOUND, msg_buf);
}

/* Batches follow JSON-RPC 2.0 section 6: one response per request in the array, none for
 * notifications, no reply at all when the batch held only notifications, and an empty array
 * is an Invalid Request. `need` tracks whether some reply must be sent, so that an allocation
 * failure falls back to the static MCP_RPC_OOM_JSON instead of an empty 202. */
void mcp_rpc_handle(const char *body, size_t len, char **out_json, size_t *out_len)
{
    mcp_mem_init();
    *out_json = NULL;
    *out_len = 0;

    int64_t t0 = esp_timer_get_time();
    cJSON *root = cJSON_ParseWithLength(body, len);
    int64_t t_parse = esp_timer_get_time();
    cJSON *resp = NULL;
    /* A parse error, a request, or a batch holding one needs an answer: never a bare 202 */
    bool need = true;
    if (cJSON_IsArray(root) && cJSON_GetArraySize(root) > 0) {
        need = false;
        const cJSON *m;
        cJSON_ArrayForEach(m, root) {
            need = need || !is_silent(m);
        }
    } else if (root && !cJSON_IsArray(root)) {
        need = !is_silent(root);
    }

    if (!root) {
        resp = make_error(NULL, RPC_PARSE_ERROR, "Parse error: body is not valid JSON");
    } else if (cJSON_IsArray(root)) {
        /* Batch: answer every request, skip notifications; empty batch is invalid. */
        if (cJSON_GetArraySize(root) == 0) {
            resp = make_error(NULL, RPC_INVALID_REQUEST, "empty batch");
        } else {
            resp = cJSON_CreateArray();
            const cJSON *msg;
            cJSON_ArrayForEach(msg, root) {
                cJSON *r = handle_one(msg);
                if (r) {
                    cJSON_AddItemToArray(resp, r);
                }
            }
            if (cJSON_GetArraySize(resp) == 0) {
                cJSON_Delete(resp);
                resp = NULL;
            }
        }
    } else {
        resp = handle_one(root);
    }
    cJSON_Delete(root);

    if (resp) {
        *out_json = cJSON_PrintUnformatted(resp);
        cJSON_Delete(resp);
        if (*out_json) {
            *out_len = strlen(*out_json);
        } else {
            ESP_LOGE(TAG, "out of memory serializing the response");
            *out_json = mcp_rpc_error_json(RPC_INTERNAL_ERROR, "out of memory building response");
            *out_len = *out_json ? strlen(*out_json) : 0;
        }
    }
    if (*out_json == NULL && need) {
        /* the reply (or an error object inside handle_one) could not be allocated */
        ESP_LOGE(TAG, "out of memory: static error reply");
        *out_json = (char *)MCP_RPC_OOM_JSON;
        *out_len = strlen(MCP_RPC_OOM_JSON);
    }
    ESP_LOGD(TAG, "body %u B: parse %lld us, total %lld us, reply %u B", (unsigned)len,
             (long long)(t_parse - t0), (long long)(esp_timer_get_time() - t0), (unsigned)*out_len);
}

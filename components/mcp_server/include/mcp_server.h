/**
 * @file mcp_server.h
 * @brief MCP (Model Context Protocol) server over Streamable HTTP (ported from esp32_mcp).
 *
 * Transport: `POST /mcp` with a JSON-RPC 2.0 message (or batch); responses are
 * plain `application/json` (no SSE). `GET /mcp` answers 405, `DELETE /mcp` 200.
 * Supported methods: `initialize`, `ping`, `tools/list`, `tools/call`, and the
 * `notifications/*` the client sends.
 *
 * Memory: request bodies, parsed JSON and responses live in PSRAM (see
 * CONFIG_MCP_MAX_BODY_KB), so large calls do not consume internal RAM.
 *
 * Limits: CONFIG_MCP_MAX_BODY_KB per request (HTTP 413), CONFIG_MCP_MAX_INFLIGHT_KB
 * for all request bodies at once (HTTP 503 "device memory busy, retry").
 *
 * Ordering: each HTTP request is executed under one mutex, so requests and the
 * tool calls inside them run strictly one at a time, in arrival order. Tool
 * handlers of small requests run in the http_server task (holding the web app
 * meanwhile); requests over CONFIG_MCP_INLINE_MAX_KB run in the "mcp" task. Both
 * stacks are internal, so handlers may write NVS.
 *
 * Usage (stateless, tools only):
 *   1. register tools with mcp_server_register_tool() (any time; each service
 *      component registers its own tools, see mcp_tools);
 *   2. mcp_server_register_http() adds /mcp to the shared 8080 http_server.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "cJSON.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Opaque result being built by a tool handler (content list + error flag). */
typedef struct mcp_result mcp_result_t;

/**
 * @brief Tool implementation.
 *
 * Runs in the http_server task or the mcp task, one call at a time. Build the result with the mcp_result_*()
 * helpers. Return ESP_OK even for "soft" failures reported with
 * mcp_result_error() (they reach the LLM as `isError: true` so it can fix its
 * call); any other return value is turned into such an error automatically.
 *
 * @param args Always a JSON object (empty if the client sent no arguments).
 */
typedef esp_err_t (*mcp_tool_fn_t)(const cJSON *args, mcp_result_t *res);

/** @brief Static tool description; must stay valid for the lifetime of the program. */
typedef struct {
    const char *name;          /**< Unique tool name, e.g. "wifi_status". */
    const char *description;   /**< What it does, for the LLM; mention units and side effects. */
    const char *input_schema;  /**< JSON Schema of the arguments as a JSON string (type "object"). */
    mcp_tool_fn_t fn;
} mcp_tool_t;

/**
 * @brief Adds a tool to the registry (shown by tools/list).
 * @return ESP_OK, ESP_ERR_INVALID_ARG (bad schema JSON / missing fields),
 *         ESP_ERR_INVALID_STATE (duplicate name) or ESP_ERR_NO_MEM (registry full).
 */
esp_err_t mcp_server_register_tool(const mcp_tool_t *tool);

/**
 * @brief Sets the `instructions` text returned by initialize (copied).
 * Describe the device here: display size, capabilities, conventions.
 */
void mcp_server_set_instructions(const char *text);

/**
 * @brief Optional hook called once per tools/call of a known tool, before its handler, with
 *        the tool name (e.g. an alert beep). Runs in the http_server or mcp task: keep it short.
 */
typedef void (*mcp_call_hook_t)(const char *tool_name);
void mcp_server_set_call_hook(mcp_call_hook_t hook);

/** @brief Registers POST/GET/DELETE/OPTIONS /mcp on http_server (before or after it starts). */
esp_err_t mcp_server_register_http(void);

/* ---- Result builders (tool handlers only) ---------------------------- */

/** @brief Appends a text content item (printf-style). */
void mcp_result_text(mcp_result_t *r, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

/**
 * @brief Sets a JSON object as the result: added as `structuredContent` and,
 *        for older clients, as a text item with the serialized JSON.
 *        Takes ownership of @p obj.
 */
void mcp_result_json(mcp_result_t *r, cJSON *obj);

/** Adds a base64-encoded MCP image content item; data is copied, not retained. */
esp_err_t mcp_result_image(mcp_result_t *r, const char *mime, const uint8_t *data, size_t len);

/**
 * @brief Marks the call as failed (`isError: true`) with a readable message
 *        the LLM can act on. Returns ESP_OK so handlers can `return mcp_result_error(...)`.
 */
esp_err_t mcp_result_error(mcp_result_t *r, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

/* ---- Argument helpers ------------------------------------------------- */

/** @brief String argument, or @p def if missing / not a string. */
const char *mcp_arg_str(const cJSON *args, const char *key, const char *def);

/** @brief Integer argument, or @p def if missing / not a number. */
int mcp_arg_int(const cJSON *args, const char *key, int def);

/** @brief Boolean argument, or @p def if missing / not a boolean. */
bool mcp_arg_bool(const cJSON *args, const char *key, bool def);

/* ---- Memory ------------------------------------------------------------ */

/** @brief Allocates from PSRAM when available, otherwise internal RAM. */
void *mcp_alloc(size_t size);

/** @brief Frees memory from mcp_alloc() (or cJSON). NULL is ignored. */
void mcp_free(void *p);

#ifdef __cplusplus
}
#endif

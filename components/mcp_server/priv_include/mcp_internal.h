/**
 * @file mcp_internal.h
 * @brief Glue shared by the mcp_server compilation units (not public).
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include "mcp_server.h"

/** Result under construction; see the mcp_result_*() builders. */
struct mcp_result {
    cJSON *content;     /**< Array of content items ({type:"text",text:...}, ...). */
    cJSON *structured;  /**< Optional structuredContent object (owned). */
    bool is_error;
};

/** Installs the PSRAM-preferring allocator as cJSON's allocator (idempotent). */
void mcp_mem_init(void);

/* Registry (mcp_registry.c) */

/** Looks up a tool by name; NULL if unknown. */
const mcp_tool_t *mcp_registry_find(const char *name);

/** Builds the tools/list `tools` array (caller owns it). */
cJSON *mcp_registry_list(void);

/** Number of registered tools (for logging). */
size_t mcp_registry_count(void);

/** Instructions text for initialize, or NULL. */
const char *mcp_registry_instructions(void);

/* RPC (mcp_rpc.c) */

/**
 * Parses and executes one HTTP body (single message or batch).
 *
 * @param body      JSON text (need not be NUL-terminated); freed by the caller.
 * @param len       Body length.
 * @param out_json  Serialized response (mcp_free() it), or NULL when nothing
 *                  must be returned (only notifications/responses were sent).
 * @param out_len   Length of *out_json.
 */
void mcp_rpc_handle(const char *body, size_t len, char **out_json, size_t *out_len);

/**
 * Serialized JSON-RPC error with a null id, used by the HTTP layer for
 * transport-level failures (too large, out of memory). Caller frees.
 */
char *mcp_rpc_error_json(int code, const char *msg);

/** Static JSON-RPC error (-32603, id null) sent when even the error reply cannot be allocated.
 *  mcp_rpc_handle() may return this pointer in *out_json: never pass it to mcp_free(). */
extern const char MCP_RPC_OOM_JSON[];
/** Frees a reply from mcp_rpc_handle() unless it is MCP_RPC_OOM_JSON. */
void mcp_rpc_free_reply(char *json);

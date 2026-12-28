/**
 * @file mcp_registry.c
 * @brief Tool registry, result builders and argument helpers.
 *
 * Tools are registered at boot (before or after the server starts) and never
 * removed, so lookups during requests need no locking beyond the registration
 * mutex guarding the append.
 */
#include "mcp_internal.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include "sdkconfig.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "mbedtls/base64.h"

static const char *TAG = "mcp_reg";

typedef struct {
    const mcp_tool_t *tool;
    cJSON *schema;  /**< Parsed input_schema, duplicated into each tools/list reply. */
} entry_t;

// PSRAM: written at boot (registration), read-only afterwards; task context only.
EXT_RAM_BSS_ATTR static entry_t s_tools[CONFIG_MCP_MAX_TOOLS];
static size_t s_count;
static char *s_instructions;
static SemaphoreHandle_t s_mtx;

/* Registration mutex; also taken by find/list because a tool may still be registering. */
static void lock(void)
{
    /* Lazily created: registration may happen before mcp_server_start(). */
    if (!s_mtx) {
        s_mtx = xSemaphoreCreateMutex();
    }
    xSemaphoreTake(s_mtx, portMAX_DELAY);
}

static void unlock(void)
{
    xSemaphoreGive(s_mtx);
}

/* The schema is parsed once here (after mcp_mem_init(), so into PSRAM) and duplicated into
 * each tools/list reply. The tool struct itself is kept by pointer, not copied. */
esp_err_t mcp_server_register_tool(const mcp_tool_t *tool)
{
    mcp_mem_init();
    if (!tool || !tool->name || !tool->description || !tool->input_schema || !tool->fn) {
        return ESP_ERR_INVALID_ARG;
    }
    cJSON *schema = cJSON_Parse(tool->input_schema);
    if (!cJSON_IsObject(schema)) {
        ESP_LOGE(TAG, "tool '%s': input_schema is not a JSON object", tool->name);
        cJSON_Delete(schema);
        return ESP_ERR_INVALID_ARG;
    }
    lock();
    esp_err_t err = ESP_OK;
    for (size_t i = 0; i < s_count; i++) {
        if (strcmp(s_tools[i].tool->name, tool->name) == 0) {
            err = ESP_ERR_INVALID_STATE;
        }
    }
    if (err == ESP_OK && s_count >= CONFIG_MCP_MAX_TOOLS) {
        err = ESP_ERR_NO_MEM;
    }
    if (err == ESP_OK) {
        s_tools[s_count++] = (entry_t){.tool = tool, .schema = schema};
    }
    unlock();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "tool '%s' not registered: %s", tool->name, esp_err_to_name(err));
        cJSON_Delete(schema);
    } else {
        ESP_LOGD(TAG, "registered '%s'", tool->name);
    }
    return err;
}

/* Replaces the stored copy (PSRAM); NULL clears it. */
void mcp_server_set_instructions(const char *text)
{
    mcp_mem_init();
    lock();
    mcp_free(s_instructions);
    s_instructions = NULL;
    if (text) {
        size_t n = strlen(text) + 1;
        s_instructions = mcp_alloc(n);
        if (s_instructions) {
            memcpy(s_instructions, text, n);
        }
    }
    unlock();
}

/* Read without the mutex: instructions and tools are set at boot (see the file header). */
const char *mcp_registry_instructions(void)
{
    return s_instructions;
}

size_t mcp_registry_count(void)
{
    return s_count;
}

const mcp_tool_t *mcp_registry_find(const char *name)
{
    lock();
    const mcp_tool_t *found = NULL;
    for (size_t i = 0; i < s_count && !found; i++) {
        if (strcmp(s_tools[i].tool->name, name) == 0) {
            found = s_tools[i].tool;
        }
    }
    unlock();
    return found;
}

cJSON *mcp_registry_list(void)
{
    cJSON *arr = cJSON_CreateArray();
    lock();
    for (size_t i = 0; i < s_count; i++) {
        cJSON *t = cJSON_CreateObject();
        cJSON_AddStringToObject(t, "name", s_tools[i].tool->name);
        cJSON_AddStringToObject(t, "description", s_tools[i].tool->description);
        cJSON_AddItemToObject(t, "inputSchema", cJSON_Duplicate(s_tools[i].schema, true));
        cJSON_AddItemToArray(arr, t);
    }
    unlock();
    return arr;
}

/* ---- Result builders ---------------------------------------------------- */

/** vprintf into a PSRAM buffer sized exactly for the text. */
static char *vformat(const char *fmt, va_list ap)
{
    va_list ap2;
    va_copy(ap2, ap);
    int n = vsnprintf(NULL, 0, fmt, ap2);
    va_end(ap2);
    if (n < 0) {
        return NULL;
    }
    char *buf = mcp_alloc((size_t)n + 1);
    if (buf) {
        vsnprintf(buf, (size_t)n + 1, fmt, ap);
    }
    return buf;
}

/* Appends an MCP TextContent item; NULL text (allocation failed) becomes a placeholder. */
static void add_text(mcp_result_t *r, const char *text)
{
    cJSON *item = cJSON_CreateObject();
    cJSON_AddStringToObject(item, "type", "text");
    cJSON_AddStringToObject(item, "text", text ? text : "(out of memory)");
    cJSON_AddItemToArray(r->content, item);
}

void mcp_result_text(mcp_result_t *r, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    char *text = vformat(fmt, ap);
    va_end(ap);
    add_text(r, text);
    mcp_free(text);
}

/* Replaces any earlier structured object; NULL obj is ignored. */
void mcp_result_json(mcp_result_t *r, cJSON *obj)
{
    if (!obj) {
        return;
    }
    char *text = cJSON_PrintUnformatted(obj);
    add_text(r, text);
    mcp_free(text);
    cJSON_Delete(r->structured);
    r->structured = obj;
}

/* MCP ImageContent item {type: "image", mimeType, data: base64}. The encoded size is
 * 4 * ceil(len / 3) + 1 (NUL); the length check keeps that from overflowing size_t. */
esp_err_t mcp_result_image(mcp_result_t *r, const char *mime, const uint8_t *data, size_t len)
{
    if (!mime || !data || !len || len > (SIZE_MAX - 4) / 4 * 3) {
        return ESP_ERR_INVALID_ARG;
    }
    size_t size = ((len + 2) / 3) * 4 + 1;
    char *encoded = mcp_alloc(size);
    size_t written = 0;
    if (!encoded) {
        return ESP_ERR_NO_MEM;
    }
    if (mbedtls_base64_encode((uint8_t *)encoded, size, &written, data, len)) {
        mcp_free(encoded);
        return ESP_FAIL;
    }
    cJSON *item = cJSON_CreateObject();
    cJSON *value = cJSON_CreateStringReference(encoded);
    if (!item || !value) {
        cJSON_Delete(item);
        cJSON_Delete(value);
        mcp_free(encoded);
        return ESP_ERR_NO_MEM;
    }
    /* Transfer the PSRAM string to cJSON instead of making another base64 copy. */
    value->type &= ~cJSON_IsReference;
    if (!cJSON_AddStringToObject(item, "type", "image") ||
        !cJSON_AddStringToObject(item, "mimeType", mime)) {
        cJSON_Delete(value);
        cJSON_Delete(item);
        return ESP_ERR_NO_MEM;
    }
    if (!cJSON_AddItemToObject(item, "data", value)) {
        cJSON_Delete(value);
        cJSON_Delete(item);
        return ESP_ERR_NO_MEM;
    }
    if (!cJSON_AddItemToArray(r->content, item)) {
        cJSON_Delete(item);
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

esp_err_t mcp_result_error(mcp_result_t *r, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    char *text = vformat(fmt, ap);
    va_end(ap);
    ESP_LOGW(TAG, "tool error: %s", text ? text : "?");
    add_text(r, text);
    mcp_free(text);
    r->is_error = true;
    return ESP_OK;
}

/* ---- Argument helpers --------------------------------------------------- */

const char *mcp_arg_str(const cJSON *args, const char *key, const char *def)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(args, key);
    return cJSON_IsString(v) ? v->valuestring : def;
}

/* cJSON's valueint truncates a fraction and saturates at INT_MIN / INT_MAX. */
int mcp_arg_int(const cJSON *args, const char *key, int def)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(args, key);
    return cJSON_IsNumber(v) ? v->valueint : def;
}

bool mcp_arg_bool(const cJSON *args, const char *key, bool def)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(args, key);
    return cJSON_IsBool(v) ? cJSON_IsTrue(v) : def;
}

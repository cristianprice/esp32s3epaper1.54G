/**
 * @file mcp_mem.c
 * @brief PSRAM-preferring allocation for MCP payloads and cJSON.
 *
 * Request bodies, cJSON trees, decoded data and responses can be megabytes;
 * keeping them in PSRAM leaves internal RAM to Wi-Fi and the drivers.
 * On boards without PSRAM the same calls fall back to internal RAM, and the
 * smaller CONFIG_MCP_MAX_BODY_KB default keeps that safe.
 */
#include "mcp_internal.h"

#include "esp_heap_caps.h"
#include "esp_log.h"

static const char *TAG = "mcp_mem";
static bool s_hooks_installed;

void *mcp_alloc(size_t size)
{
    /* PSRAM first, then any 8-bit capable RAM. */
    void *p = heap_caps_malloc_prefer(size, 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT,
                                      MALLOC_CAP_DEFAULT);
    if (!p && size > 1024) {
        ESP_LOGW(TAG, "alloc %u B failed (PSRAM free %u, largest %u)", (unsigned)size,
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM));
    }
    return p;
}

void mcp_free(void *p)
{
    heap_caps_free(p);
}

void mcp_mem_init(void)
{
    if (s_hooks_installed) {
        return;
    }
    /* http_server_json_init() installs an equivalent PSRAM-first allocator; whichever runs last
     * wins, and both free with heap_caps_free(). */
    /* Global for all cJSON users in the firmware, which is what we want. */
    cJSON_Hooks hooks = {.malloc_fn = mcp_alloc, .free_fn = mcp_free};
    cJSON_InitHooks(&hooks);
    s_hooks_installed = true;
    ESP_LOGI(TAG, "cJSON uses PSRAM-preferring allocator");
}

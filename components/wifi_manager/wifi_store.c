/**
 * @file wifi_store.c
 * @brief Stores wifi_mgr_config_t as a single versioned NVS blob.
 *
 * The blob is the raw struct prefixed with a layout version. Changing
 * wifi_mgr_config_t must bump STORE_VERSION: an old blob is then reported as
 * "not found" and the manager regenerates defaults instead of misreading it.
 */
#include "wifi_store.h"

#include <string.h>
#include "nvs.h"

#define STORE_NAMESPACE "wifi_mgr"
#define STORE_KEY       "cfg"
#define STORE_VERSION   2u  /* 2: open soft-AP, no ap_pass */

/** On-flash record: version tag + configuration. */
typedef struct {
    uint32_t version;
    wifi_mgr_config_t cfg;
} store_blob_t;

esp_err_t wifi_store_load(wifi_mgr_config_t *out)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(STORE_NAMESPACE, NVS_READONLY, &h);
    if (err != ESP_OK) {
        return err;  /* ESP_ERR_NVS_NOT_FOUND when the namespace was never written */
    }
    store_blob_t blob;
    size_t len = sizeof(blob);
    err = nvs_get_blob(h, STORE_KEY, &blob, &len);
    nvs_close(h);
    if (err != ESP_OK) {
        return err;
    }
    if (len != sizeof(blob) || blob.version != STORE_VERSION) {
        return ESP_ERR_NVS_NOT_FOUND;  /* layout changed: treat as unconfigured */
    }
    /* Defensive: guarantee termination even if flash content is corrupt. */
    blob.cfg.sta_ssid[WIFI_MGR_SSID_MAX] = '\0';
    blob.cfg.sta_pass[WIFI_MGR_PASS_MAX] = '\0';
    blob.cfg.ap_ssid[WIFI_MGR_SSID_MAX] = '\0';
    *out = blob.cfg;
    return ESP_OK;
}

esp_err_t wifi_store_save(const wifi_mgr_config_t *cfg)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(STORE_NAMESPACE, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    store_blob_t blob = {.version = STORE_VERSION, .cfg = *cfg};
    err = nvs_set_blob(h, STORE_KEY, &blob, sizeof(blob));
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    return err;
}

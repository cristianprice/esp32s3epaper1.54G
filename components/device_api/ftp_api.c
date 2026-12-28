// FTP server state and settings for REST (GET/POST /api/ftp) and MCP (ftp_status, ftp_configure).
#include <stdio.h>
#include <string.h>
#include "device_api.h"
#include "ftp_server.h"
#include "http_server.h"
#include "wifi_manager.h"

#define MSG_LEN 160

// The URL uses the station address when connected, else the soft-AP address.
cJSON *api_ftp_json(void)
{
    ftp_status_t st;
    ftp_server_get_status(&st);
    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "enabled", st.cfg.enabled);
    cJSON_AddBoolToObject(o, "running", st.running);
    cJSON_AddBoolToObject(o, "read_only", st.cfg.read_only);
    cJSON_AddNumberToObject(o, "port", FTP_PORT);
    cJSON_AddNumberToObject(o, "pasv_min", st.cfg.pasv_min);
    cJSON_AddNumberToObject(o, "pasv_max", st.cfg.pasv_max);
    cJSON_AddNumberToObject(o, "idle_timeout_s", st.cfg.idle_timeout_s);
    cJSON_AddNumberToObject(o, "max_sessions", FTP_MAX_SESSIONS);
    wifi_mgr_status_t w;
    wifi_manager_get_status(&w);
    const char *ip = w.sta_connected ? w.sta_ip : w.ap_ip;
    if (ip[0]) {
        char url[40];
        snprintf(url, sizeof url, "ftp://%s/", ip);
        cJSON_AddStringToObject(o, "url", url);
    }
    cJSON *ss = cJSON_AddArrayToObject(o, "sessions");
    for (int i = 0; i < FTP_MAX_SESSIONS; i++) {
        const ftp_session_info_t *si = &st.session[i];
        if (!si->active) {
            continue;
        }
        cJSON *s = cJSON_CreateObject();
        cJSON_AddStringToObject(s, "client", si->client);
        cJSON_AddStringToObject(s, "user", si->user);
        cJSON_AddStringToObject(s, "cwd", si->cwd);
        cJSON_AddNumberToObject(s, "idle_s", si->idle_s);
        if (si->transfer[0]) {
            cJSON_AddStringToObject(s, "transfer", si->transfer);
        }
        cJSON_AddItemToArray(ss, s);
    }
    cJSON *c = cJSON_AddObjectToObject(o, "counters");
    cJSON_AddNumberToObject(c, "bytes_received", (double)st.bytes_rx);
    cJSON_AddNumberToObject(c, "bytes_sent", (double)st.bytes_tx);
    cJSON_AddNumberToObject(c, "files_received", st.files_rx);
    cJSON_AddNumberToObject(c, "files_sent", st.files_tx);
    cJSON_AddNumberToObject(c, "sessions_total", st.sessions_total);
    cJSON_AddNumberToObject(c, "sessions_rejected", st.sessions_rejected);
    return o;
}

// Validates every field before anything changes, then hands the whole config to
// ftp_server_configure() (which may still reject it; msg says why).
esp_err_t api_ftp_configure(const cJSON *in, char *msg, size_t len)
{
    ftp_config_t c;
    ftp_server_get_config(&c);
    const cJSON *v;
    if ((v = cJSON_GetObjectItem(in, "enabled")) != NULL) {
        if (!cJSON_IsBool(v)) {
            snprintf(msg, len, "enabled must be true or false");
            return ESP_ERR_INVALID_ARG;
        }
        c.enabled = cJSON_IsTrue(v);
    }
    if ((v = cJSON_GetObjectItem(in, "read_only")) != NULL) {
        if (!cJSON_IsBool(v)) {
            snprintf(msg, len, "read_only must be true or false");
            return ESP_ERR_INVALID_ARG;
        }
        c.read_only = cJSON_IsTrue(v);
    }
    static const struct { const char *key; int min, max; } NUMS[] = {
        { "pasv_min", 1024, 65535 }, { "pasv_max", 1024, 65535 }, { "idle_timeout_s", 30, 3600 },
    };
    for (size_t i = 0; i < sizeof NUMS / sizeof NUMS[0]; i++) {
        if ((v = cJSON_GetObjectItem(in, NUMS[i].key)) == NULL) {
            continue;
        }
        if (!cJSON_IsNumber(v) || v->valuedouble < NUMS[i].min || v->valuedouble > NUMS[i].max) {
            snprintf(msg, len, "%s must be %d..%d", NUMS[i].key, NUMS[i].min, NUMS[i].max);
            return ESP_ERR_INVALID_ARG;
        }
        const uint16_t n = (uint16_t)v->valuedouble;
        if (i == 0) {
            c.pasv_min = n;
        } else if (i == 1) {
            c.pasv_max = n;
        } else {
            c.idle_timeout_s = n;
        }
    }
    return ftp_server_configure(&c, msg, len);
}

// GET /api/ftp
static esp_err_t get_ftp(httpd_req_t *req)
{
    return http_send_json(req, NULL, api_ftp_json());
}

// POST /api/ftp: partial settings; 400 with the message if rejected, else the new state.
static esp_err_t post_ftp(httpd_req_t *req)
{
    cJSON *body = http_recv_json(req);
    if (body == NULL) {
        return ESP_OK;
    }
    char msg[MSG_LEN];
    esp_err_t err = api_ftp_configure(body, msg, sizeof msg);
    cJSON_Delete(body);
    if (err != ESP_OK) {
        return http_send_error(req, "400 Bad Request", "%s", msg);
    }
    return http_send_json(req, NULL, api_ftp_json());
}

esp_err_t device_api_register_ftp_rest(void)
{
    esp_err_t err = http_server_route("/api/ftp", HTTP_GET, get_ftp);
    if (err == ESP_OK) {
        err = http_server_route("/api/ftp", HTTP_POST, post_ftp);
    }
    return err;
}

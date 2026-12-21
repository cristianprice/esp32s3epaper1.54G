#include "web_ui.h"

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "esp_log.h"
#include "http_server.h"

extern const uint8_t web_index_gz[];
extern const size_t web_index_gz_len;
extern const size_t web_index_raw_len;

static const char *TAG = "web_ui";

static esp_err_t get_index(httpd_req_t *req)
{
    // Every current browser accepts gzip; the page is only stored compressed.
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Content-Encoding", "gzip");
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache");
    return httpd_resp_send(req, (const char *)web_index_gz, (ssize_t)web_index_gz_len);
}

static esp_err_t get_favicon(httpd_req_t *req)
{
    httpd_resp_set_status(req, "204 No Content");
    return httpd_resp_send(req, NULL, 0);
}

esp_err_t web_ui_register(void)
{
    ESP_LOGI(TAG, "web app: %u B (%u B gzip)", (unsigned)web_index_raw_len, (unsigned)web_index_gz_len);
    esp_err_t err = http_server_route("/", HTTP_GET, get_index);
    if (err == ESP_OK) {
        err = http_server_route("/index.html", HTTP_GET, get_index);
    }
    if (err == ESP_OK) {
        err = http_server_route("/favicon.ico", HTTP_GET, get_favicon);
    }
    return err;
}

// Board profile in the API: the "board" object of /api/status (and MCP device_info), and the
// "not available on this board" answer for REST routes of hardware the board lacks.
#include "board.h"
#include "device_api.h"
#include "http_server.h"

// Handler installed in place of the real one on boards without the hardware. Same text as the
// MCP tool error, so the web app and clients can match it.
esp_err_t api_not_available(httpd_req_t *req)
{
    return http_send_error(req, "501 Not Implemented", "%s", BOARD_NOT_AVAILABLE);
}

// The route is always registered, so a missing feature answers 501 instead of 404.
esp_err_t api_route(const char *uri, httpd_method_t method, esp_err_t (*fn)(httpd_req_t *), bool available)
{
    return http_server_route(uri, method, available ? fn : api_not_available);
}

// The web app builds its UI from this: image_width/height is the area below the toolbar that
// images are fitted to, and "instant" is true for the LCD (no slow e-paper refresh).
// "display" and "sd" are true on every board so far.
cJSON *api_board_json(void)
{
    const board_caps_t *b = board_caps();
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "id", b->id);
    cJSON_AddStringToObject(o, "name", b->device_name);
    cJSON_AddStringToObject(o, "model", b->model);
    cJSON *d = cJSON_AddObjectToObject(o, "display");
    cJSON_AddStringToObject(d, "type", b->display_type);
    cJSON_AddNumberToObject(d, "width", b->display_w);
    cJSON_AddNumberToObject(d, "height", b->display_h);
    cJSON_AddNumberToObject(d, "toolbar_height", b->toolbar_h);
    cJSON_AddNumberToObject(d, "image_width", b->display_w);
    cJSON_AddNumberToObject(d, "image_height", b->display_h - b->toolbar_h);
    cJSON_AddStringToObject(d, "colors", b->display_colors);
    cJSON_AddStringToObject(d, "description", b->display_desc);
    cJSON_AddBoolToObject(d, "instant", BOARD_DISPLAY_LCD);
    cJSON_AddNumberToObject(d, "refresh_s", BOARD_REFRESH_S);   // typical full refresh, 0 = at once
    cJSON_AddStringToObject(o, "sd_bus", b->sd_bus);
    cJSON *f = cJSON_AddObjectToObject(o, "features");
    cJSON_AddBoolToObject(f, "display", true);
    cJSON_AddBoolToObject(f, "sd", true);
    cJSON_AddBoolToObject(f, "audio", b->audio);
    cJSON_AddBoolToObject(f, "sensors", b->sensors);
    cJSON_AddBoolToObject(f, "rtc", b->rtc);
    cJSON_AddBoolToObject(f, "battery", b->battery);
    cJSON_AddBoolToObject(f, "power_off", b->power_off);
    cJSON_AddStringToObject(o, "not_available_text", BOARD_NOT_AVAILABLE);
    return o;
}

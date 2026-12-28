// Embedded single-page web app (gzipped), served at "/" on the 8080 server.
#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

// Registers the web app routes ("/", "/index.html", "/favicon.ico") with http_server_route().
// Call from app_main before http_server_start(). Does not block.
// Returns ESP_OK, or the first route registration error (e.g. no route slot left).
esp_err_t web_ui_register(void);

#ifdef __cplusplus
}
#endif

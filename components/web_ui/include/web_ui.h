// Embedded single-page web app (gzipped), served at "/" on the 8080 server.
#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t web_ui_register(void);

#ifdef __cplusplus
}
#endif

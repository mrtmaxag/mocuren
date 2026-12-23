#pragma once

#include "esp_err.h"
#include "esp_http_server.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Registers POST /ota (firmware upload) and GET /ota.html on the control
 * server. */
esp_err_t ota_http_register(httpd_handle_t server);

#ifdef __cplusplus
}
#endif

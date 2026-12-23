#pragma once

#include "esp_err.h"
#include "esp_http_server.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Registers /eye.json on the existing control server. */
esp_err_t eye_http_register(httpd_handle_t server);

#ifdef __cplusplus
}
#endif

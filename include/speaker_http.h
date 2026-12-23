#pragma once

#include "esp_err.h"
#include "esp_http_server.h"

#ifdef __cplusplus
extern "C" {
#endif

/* /speaker.json, /speaker/beep, /speaker/volume on the control server. */
esp_err_t speaker_http_register(httpd_handle_t server);

#ifdef __cplusplus
}
#endif

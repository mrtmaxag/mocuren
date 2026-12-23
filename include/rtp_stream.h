#pragma once

#include <stdint.h>

#include "esp_err.h"

esp_err_t rtp_stream_start(void);
uint32_t rtp_stream_get_ssrc(void);

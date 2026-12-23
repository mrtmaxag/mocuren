#pragma once

#include <stdbool.h>

#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"

#include "audio_block.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Static fan-out between the capture task and the network sinks. */
typedef struct {
    QueueHandle_t rtp_q;
    QueueHandle_t http_q;
    QueueHandle_t stt_q;        /* raw 20 ms blocks for the wake task */
    volatile bool http_enabled; /* set by the HTTP audio handler */
    volatile bool stt_enabled;  /* set once the wake task is running */
} stream_hub_t;

esp_err_t stream_hub_init(void);
stream_hub_t *stream_hub_get(void);

/* Non-blocking; drops (and counts) a block when a sink queue is full. */
void stream_hub_push(const audio_block_t *blk);

#ifdef __cplusplus
}
#endif

#pragma once

#include <stdint.h>

#include "app_config.h"

/* One captured PCM frame as passed from the I2S task to the network
 * sinks. Fixed size so it can live in a static FreeRTOS queue. */
typedef struct {
    uint32_t rtp_ts;  /* RTP timestamp of the first sample in pcm[] */
    uint16_t samples; /* valid samples, <= AUDIO_SAMPLES_PER_FRAME   */
    uint16_t reserved;
    int16_t pcm[AUDIO_SAMPLES_PER_FRAME];
} audio_block_t;

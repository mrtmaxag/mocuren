#include "stream_hub.h"

#include "app_stats.h"

static stream_hub_t s_hub;

static StaticQueue_t s_rtp_q_struct;
static StaticQueue_t s_http_q_struct;
static StaticQueue_t s_stt_q_struct;

/* Storage for the fixed-size audio blocks. Both are aligned so the queue
 * can move 32-bit words without unaligned accesses. */
static uint8_t s_rtp_q_storage[RTP_QUEUE_DEPTH * sizeof(audio_block_t)]
    __attribute__((aligned(4)));
static uint8_t s_http_q_storage[HTTP_QUEUE_DEPTH * sizeof(audio_block_t)]
    __attribute__((aligned(4)));
static uint8_t s_stt_q_storage[STT_QUEUE_DEPTH * sizeof(audio_block_t)]
    __attribute__((aligned(4)));

static bool s_initialized;

esp_err_t stream_hub_init(void)
{
    if (s_initialized) {
        return ESP_OK;
    }

    s_hub.rtp_q = xQueueCreateStatic(RTP_QUEUE_DEPTH, sizeof(audio_block_t),
                                     s_rtp_q_storage, &s_rtp_q_struct);
    s_hub.http_q = xQueueCreateStatic(HTTP_QUEUE_DEPTH, sizeof(audio_block_t),
                                      s_http_q_storage, &s_http_q_struct);
    s_hub.stt_q = xQueueCreateStatic(STT_QUEUE_DEPTH, sizeof(audio_block_t),
                                     s_stt_q_storage, &s_stt_q_struct);
    if (s_hub.rtp_q == NULL || s_hub.http_q == NULL || s_hub.stt_q == NULL) {
        return ESP_ERR_NO_MEM;
    }

    s_hub.http_enabled = false;
    s_hub.stt_enabled = false;
    s_initialized = true;
    return ESP_OK;
}

stream_hub_t *stream_hub_get(void)
{
    return &s_hub;
}

void stream_hub_push(const audio_block_t *blk)
{
    if (xQueueSend(s_hub.rtp_q, blk, 0) != pdPASS) {
        g_stats.rtp_dropped++;
    }

    if (s_hub.http_enabled) {
        if (xQueueSend(s_hub.http_q, blk, 0) != pdPASS) {
            g_stats.http_dropped++;
        }
    }

    if (s_hub.stt_enabled) {
        if (xQueueSend(s_hub.stt_q, blk, 0) != pdPASS) {
            g_stats.stt_dropped++;
        }
    }
}

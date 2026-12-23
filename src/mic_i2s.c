#include "mic_i2s.h"

#include <inttypes.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "driver/gpio.h"
#include "driver/i2s_std.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "esp_random.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "app_config.h"
#include "app_stats.h"
#include "audio_block.h"
#include "stream_hub.h"

static const char *TAG = "mic";

/* 10 ms per DMA buffer, 6 buffers = 60 ms of hardware slack. */
#define MIC_DMA_FRAME_NUM ((AUDIO_SAMPLE_RATE_HZ) / 100)

_Static_assert((1000 % AUDIO_FRAME_MS) == 0,
               "AUDIO_FRAME_MS must divide 1000");
_Static_assert((AUDIO_SAMPLE_RATE_HZ % (1000 / AUDIO_FRAME_MS)) == 0,
               "sample rate must be an integer number of samples per frame");
_Static_assert(AUDIO_FRAME_BYTES <= 1400, "audio frame must fit one Ethernet MTU");
_Static_assert(MIC_GAIN >= 1 && MIC_GAIN <= 64, "MIC_GAIN must be between 1 and 64");
_Static_assert(MIC_SLOT_INDEX == 0 || MIC_SLOT_INDEX == 1, "MIC_SLOT_INDEX must be 0 or 1");

static i2s_chan_handle_t s_rx;

/* Static working buffers: never on the task stack, never malloc'd. */
static int32_t s_raw[AUDIO_SAMPLES_PER_FRAME * 2]; /* 2 slots x int32 */
static audio_block_t s_block;
static uint32_t s_rtp_ts;
static bool s_first_block_logged;

static bool IRAM_ATTR i2s_overflow_cb(i2s_chan_handle_t handle,
                                      i2s_event_data_t *event, void *user_ctx)
{
    (void)handle;
    (void)event;
    (void)user_ctx;
    g_stats.dma_ovf++;
    return false;
}

static void mic_task(void *arg)
{
    (void)arg;

    const size_t bytes_per_frame = 2u * sizeof(int32_t);

    for (;;) {
        size_t bytes_read = 0;
        /* The last argument of i2s_channel_read() is milliseconds, not ticks. */
        esp_err_t err = i2s_channel_read(s_rx, s_raw, sizeof(s_raw), &bytes_read,
                                         100);

        if (err == ESP_ERR_TIMEOUT) {
            g_stats.mic_read_timeouts++;
            if (bytes_read != 0) {
                /* A partial DMA read can start the next iteration mid-frame,
                 * which would swap left/right slots. Restart the channel so
                 * the stream resynchronises on a frame boundary. */
                (void)i2s_channel_disable(s_rx);
                (void)i2s_channel_enable(s_rx);
                g_stats.mic_resyncs++;
            }
            continue;
        }
        if (err != ESP_OK) {
            g_stats.mic_read_errors++;
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }

        if ((bytes_read % bytes_per_frame) != 0) {
            (void)i2s_channel_disable(s_rx);
            (void)i2s_channel_enable(s_rx);
            g_stats.mic_resyncs++;
            continue;
        }

        size_t frames = bytes_read / bytes_per_frame;
        if (frames == 0) {
            continue;
        }
        if (frames > AUDIO_SAMPLES_PER_FRAME) {
            frames = AUDIO_SAMPLES_PER_FRAME;
        }

        s_block.rtp_ts = s_rtp_ts;
        s_block.samples = (uint16_t)frames;
        s_block.reserved = 0;

        uint32_t peak = 0;
        uint32_t sum_abs = 0;

        if (!s_first_block_logged) {
            uint32_t raw_peak_left = 0;
            uint32_t raw_peak_right = 0;
            for (size_t i = 0; i < frames; i++) {
                int32_t left = s_raw[i * 2] >> 8;      /* 24-bit domain */
                int32_t right = s_raw[i * 2 + 1] >> 8;
                uint32_t al = (left < 0) ? (uint32_t)(-left) : (uint32_t)left;
                uint32_t ar = (right < 0) ? (uint32_t)(-right) : (uint32_t)right;
                if (al > raw_peak_left) {
                    raw_peak_left = al;
                }
                if (ar > raw_peak_right) {
                    raw_peak_right = ar;
                }
            }
            s_first_block_logged = true;
            ESP_LOGI(TAG, "first block: %u samples, 24-bit peak left=%" PRIu32
                          " right=%" PRIu32 ", using %s, raw[%d]=%" PRId32,
                     (unsigned)frames, raw_peak_left, raw_peak_right,
                     (MIC_SLOT_INDEX == 0) ? "left" : "right", MIC_SLOT_INDEX,
                     s_raw[MIC_SLOT_INDEX]);
        }

        for (size_t i = 0; i < frames; i++) {
            /* 24 -> 16 bit, then saturating digital gain. */
            int32_t scaled = (int32_t)(s_raw[i * 2 + MIC_SLOT_INDEX] >> MIC_RAW_SHIFT);
            scaled *= MIC_GAIN;
            if (scaled > 32767) {
                scaled = 32767;
            } else if (scaled < -32768) {
                scaled = -32768;
            }
            int16_t pcm = (int16_t)scaled;
            s_block.pcm[i] = pcm;

            uint32_t a = (pcm < 0) ? (uint32_t)(-(int32_t)pcm) : (uint32_t)pcm;
            if (a > peak) {
                peak = a;
            }
            sum_abs += a;
        }

        /* Advance even if the queues drop the block: the receiver must see a
         * real timeline gap, not time-compressed audio. */
        s_rtp_ts += (uint32_t)frames;

        g_stats.mic_blocks++;
        if (peak > g_stats.peak) {
            g_stats.peak = peak;
        }
        g_stats.sum_abs += sum_abs;

        stream_hub_push(&s_block);
    }
}

esp_err_t mic_i2s_start(void)
{
    i2s_chan_config_t chan_cfg =
        I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_AUTO, I2S_ROLE_MASTER);
    chan_cfg.dma_desc_num = 6;
    chan_cfg.dma_frame_num = MIC_DMA_FRAME_NUM;

    esp_err_t err = i2s_new_channel(&chan_cfg, NULL, &s_rx);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "i2s_new_channel: %s", esp_err_to_name(err));
        return err;
    }

    i2s_std_config_t std_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(AUDIO_SAMPLE_RATE_HZ),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(
            I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,
            .bclk = (gpio_num_t)MIC_PIN_BCLK,
            .ws = (gpio_num_t)MIC_PIN_WS,
            .dout = I2S_GPIO_UNUSED,
            .din = (gpio_num_t)MIC_PIN_SD,
            .invert_flags = {
                .mclk_inv = false,
                .bclk_inv = false,
                .ws_inv = false,
            },
        },
    };
    /* INMP441 needs 32 clocks per data word (64 per stereo frame);
     * the left slot carries valid data when L/R is tied to GND. */
    std_cfg.slot_cfg.slot_bit_width = I2S_SLOT_BIT_WIDTH_32BIT;
    std_cfg.slot_cfg.slot_mask = I2S_STD_SLOT_BOTH;

    err = i2s_channel_init_std_mode(s_rx, &std_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "i2s_channel_init_std_mode: %s", esp_err_to_name(err));
        return err;
    }

    i2s_event_callbacks_t callbacks = {
        .on_recv_q_ovf = i2s_overflow_cb,
    };
    err = i2s_channel_register_event_callback(s_rx, &callbacks, NULL);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "event callback registration: %s", esp_err_to_name(err));
    }

    err = i2s_channel_enable(s_rx);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "i2s_channel_enable: %s", esp_err_to_name(err));
        return err;
    }

    s_rtp_ts = esp_random();

    BaseType_t ok = xTaskCreatePinnedToCore(mic_task, "mic", MIC_TASK_STACK_BYTES,
                                            NULL, MIC_TASK_PRIO, NULL,
                                            MIC_TASK_CORE);
    if (ok != pdPASS) {
        ESP_LOGE(TAG, "mic task create failed");
        return ESP_ERR_NO_MEM;
    }

    ESP_LOGI(TAG, "I2S master: %d Hz, %d-bit slots, bclk=%d ws=%d din=%d, gain x%d",
             AUDIO_SAMPLE_RATE_HZ, 32, MIC_PIN_BCLK, MIC_PIN_WS, MIC_PIN_SD,
             MIC_GAIN);
    return ESP_OK;
}

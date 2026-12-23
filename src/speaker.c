#include "speaker.h"

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

#include "esp_log.h"

#include "app_stats.h"
#include "speaker_config.h"

#if SPK_ENABLE

#include "driver/i2s_std.h"
#include "esp_timer.h"
#include "nvs.h"

#include "spk_ring.h"

static const char *TAG = "speaker";

/* The mic keeps I2S0: its I2S_NUM_AUTO allocation picks the first controller
 * whose requested direction is free. If the speaker also used AUTO it could
 * land on the same controller as the mic's RX later; the driver would then
 * run the pair in full-duplex and share BCLK/WS, overriding one set of pins.
 * Claim I2S1 explicitly so the two directions never share a controller. */
#define SPK_I2S_PORT I2S_NUM_1

_Static_assert(SPK_DMA_FRAME_NUM == AUDIO_SAMPLE_RATE_HZ / 100,
               "DMA buffer must stay 10 ms");
_Static_assert(SPK_CHUNK_SAMPLES == AUDIO_SAMPLES_PER_FRAME,
               "chunk must be one AUDIO_FRAME_MS block");
_Static_assert(SPK_TONE_MIN_MS >= AUDIO_FRAME_MS,
               "tones are quantised to whole 20 ms chunks");
_Static_assert(SPK_TONE_MAX_HZ * 2 <= AUDIO_SAMPLE_RATE_HZ,
               "tone frequency must stay below Nyquist");

#define SPK_MS_TO_SAMPLES(ms) (((ms) * AUDIO_SAMPLE_RATE_HZ) / 1000)
#define SPK_START_SAMPLES  SPK_MS_TO_SAMPLES(SPK_START_MS)
#define SPK_TARGET_SAMPLES SPK_MS_TO_SAMPLES(SPK_TARGET_MS)
#define SPK_MAX_SAMPLES    SPK_MS_TO_SAMPLES(SPK_MAX_MS)

_Static_assert(SPK_RING_SAMPLES >= SPK_MAX_SAMPLES,
               "ring must hold the latency ceiling");
_Static_assert(SPK_MAX_SAMPLES > SPK_TARGET_SAMPLES,
               "over-latency trim must actually reduce the fill");
_Static_assert(SPK_START_SAMPLES >= SPK_CHUNK_SAMPLES,
               "must be able to play a whole chunk after starting");

#define SPK_ATTACK_SAMPLES  ((AUDIO_SAMPLE_RATE_HZ * SPK_TONE_ATTACK_MS) / 1000)
#define SPK_RELEASE_SAMPLES ((AUDIO_SAMPLE_RATE_HZ * SPK_TONE_RELEASE_MS) / 1000)

typedef struct {
    uint16_t freq_hz;
    uint16_t ms;
    uint8_t amp_pct; /* 0..100 of full scale, before master volume */
    uint8_t gap_ms;  /* silence after the tone, quantised to chunks */
} spk_tone_cmd_t;

/* 256-entry sine, full scale. .rodata in flash (512 B), no RAM. */
static const int16_t k_sine[256] = {
        0,   804,  1608,  2410,  3212,  4011,  4808,  5602,
     6393,  7179,  7962,  8739,  9512, 10278, 11039, 11793,
    12539, 13279, 14010, 14732, 15446, 16151, 16846, 17530,
    18204, 18868, 19519, 20159, 20787, 21403, 22005, 22594,
    23170, 23731, 24279, 24811, 25329, 25832, 26319, 26790,
    27245, 27683, 28105, 28510, 28898, 29268, 29621, 29956,
    30273, 30571, 30852, 31113, 31356, 31580, 31785, 31971,
    32137, 32285, 32412, 32521, 32609, 32678, 32728, 32757,
    32767, 32757, 32728, 32678, 32609, 32521, 32412, 32285,
    32137, 31971, 31785, 31580, 31356, 31113, 30852, 30571,
    30273, 29956, 29621, 29268, 28898, 28510, 28105, 27683,
    27245, 26790, 26319, 25832, 25329, 24811, 24279, 23731,
    23170, 22594, 22005, 21403, 20787, 20159, 19519, 18868,
    18204, 17530, 16846, 16151, 15446, 14732, 14010, 13279,
    12539, 11793, 11039, 10278,  9512,  8739,  7962,  7179,
     6393,  5602,  4808,  4011,  3212,  2410,  1608,   804,
        0,  -804, -1608, -2410, -3212, -4011, -4808, -5602,
    -6393, -7179, -7962, -8739, -9512, -10278, -11039, -11793,
   -12539, -13279, -14010, -14732, -15446, -16151, -16846, -17530,
   -18204, -18868, -19519, -20159, -20787, -21403, -22005, -22594,
   -23170, -23731, -24279, -24811, -25329, -25832, -26319, -26790,
   -27245, -27683, -28105, -28510, -28898, -29268, -29621, -29956,
   -30273, -30571, -30852, -31113, -31356, -31580, -31785, -31971,
   -32137, -32285, -32412, -32521, -32609, -32678, -32728, -32757,
   -32767, -32757, -32728, -32678, -32609, -32521, -32412, -32285,
   -32137, -31971, -31785, -31580, -31356, -31113, -30852, -30571,
   -30273, -29956, -29621, -29268, -28898, -28510, -28105, -27683,
   -27245, -26790, -26319, -25832, -25329, -24811, -24279, -23731,
   -23170, -22594, -22005, -21403, -20787, -20159, -19519, -18868,
   -18204, -17530, -16846, -16151, -15446, -14732, -14010, -13279,
   -12539, -11793, -11039, -10278,  -9512,  -8739,  -7962,  -7179,
    -6393,  -5602,  -4808,  -4011,  -3212,  -2410,  -1608,   -804,
};

static i2s_chan_handle_t s_tx;

static StaticQueue_t s_q_struct;
static uint8_t s_q_storage[SPK_TONE_QUEUE_DEPTH * sizeof(spk_tone_cmd_t)]
    __attribute__((aligned(4)));
static QueueHandle_t s_q;

/* 20 ms chunk: never on the task stack, never malloc'd. */
static int16_t s_chunk[SPK_CHUNK_SAMPLES];

static volatile uint8_t s_volume = SPK_VOL_DEFAULT;
static int32_t s_gain_q15;
static bool s_started;
static uint32_t s_write_errors;
static volatile bool s_stream_active;
static volatile bool s_stream_restart;
static volatile bool s_stream_resync;
static volatile bool s_stream_finishing;
static volatile bool s_vol_dirty;
static volatile uint32_t s_vol_dirty_ms;

static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static speaker_status_t s_status;

static int32_t volume_to_q15(uint8_t pct)
{
    return ((int32_t)pct * 32767) / 100;
}

static void set_state(uint8_t state)
{
    portENTER_CRITICAL(&s_lock);
    s_status.state = state;
    portEXIT_CRITICAL(&s_lock);
}

/* Linear gain ramp over one chunk so slider moves and boot/first tone do not
 * click. Runs on the 20 ms chunk, never per network block. */
static void apply_volume(int16_t *buf, size_t n)
{
    if (n == 0) {
        return;
    }

    const int32_t target = volume_to_q15(s_volume);
    const int32_t delta = target - s_gain_q15;

    for (size_t i = 0; i < n; i++) {
        const int32_t g = s_gain_q15 + (delta * (int32_t)i) / (int32_t)n;
        int32_t s = ((int32_t)buf[i] * g) >> 15;
        if (s > 32767) {
            s = 32767;
        } else if (s < -32768) {
            s = -32768;
        }
        buf[i] = (int16_t)s;
    }
    s_gain_q15 = target;
}

static size_t tone_samples(uint16_t ms)
{
    const size_t chunks = ((size_t)ms + AUDIO_FRAME_MS - 1) / AUDIO_FRAME_MS;
    return chunks * (size_t)AUDIO_SAMPLES_PER_FRAME;
}

static void task_set_state(uint8_t *state, uint8_t next)
{
    if (*state != next) {
        *state = next;
        set_state(next);
    }
}

/* Drop buffered stream audio down to the target depth (after a tone, or when
 * the ring ran ahead of the I2S clock). Consumer context only. */
static void trim_stream_to_target(void)
{
    const size_t fill = spk_ring_fill();
    if (fill > (size_t)SPK_TARGET_SAMPLES) {
        const size_t dropped =
            spk_ring_discard(fill - (size_t)SPK_TARGET_SAMPLES);
        g_stats.spk_skips += (uint32_t)dropped;
    }
}

static void speaker_task(void *arg)
{
    (void)arg;

    spk_tone_cmd_t cur = {0};
    bool tone_on = false;
    uint32_t phase = 0;
    uint32_t phase_step = 0;
    size_t tone_total = 0;
    size_t tone_left = 0;
    uint32_t gap_left = 0;
    uint8_t state = SPK_STATE_IDLE;

    for (;;) {
        /* A newer tone preempts whatever is playing (beeps cut the chime and
         * cut the network stream). The queue check runs once per 20 ms chunk.
         * While an inter-note gap is running the next queued note waits:
         * otherwise the gap would be skipped, because the chime's second note
         * is already in the queue. */
        spk_tone_cmd_t cmd;
        if (gap_left == 0 && xQueueReceive(s_q, &cmd, 0) == pdPASS) {
            cur = cmd;
            tone_on = true;
            tone_total = tone_samples(cur.ms);
            tone_left = tone_total;
            phase = 0;
            phase_step = (uint32_t)(((uint64_t)cur.freq_hz << 32) /
                                    AUDIO_SAMPLE_RATE_HZ);
            gap_left = 0;
            g_stats.spk_tones++;
            task_set_state(&state, SPK_STATE_TONE);
        }

        /* A fresh stream start: wait for the start depth before playing.
         * speaker_stream_start() already emptied the ring; this only fixes
         * the state (unless a tone/gap owns the output, whose finish path
         * will apply the same transition). */
        if (s_stream_restart) {
            s_stream_restart = false;
            if (!tone_on && gap_left == 0) {
                task_set_state(&state, SPK_STATE_WAIT);
            }
        }

        /* A source-side discontinuity (RTP marker/SSRC change): drop what is
         * buffered and wait for a fresh start depth. Deferred while a tone
         * owns the output; the flag stays set. */
        if (s_stream_resync && !tone_on && gap_left == 0) {
            s_stream_resync = false;
            if (s_stream_active) {
                spk_ring_reset();
                task_set_state(&state, SPK_STATE_WAIT);
            }
        }

        bool silence_chunk = false;

        if (tone_on) {
            for (size_t i = 0; i < SPK_CHUNK_SAMPLES; i++) {
                if (i >= tone_left) {
                    s_chunk[i] = 0;
                    continue;
                }

                const uint32_t done =
                    (uint32_t)(tone_total - tone_left) + (uint32_t)i;
                int32_t env = 32767;
                if (done < (uint32_t)SPK_ATTACK_SAMPLES) {
                    env = (int32_t)((32767u * done) /
                                    (uint32_t)SPK_ATTACK_SAMPLES);
                }
                const uint32_t tail = (uint32_t)tone_total - done;
                if (tail < (uint32_t)SPK_RELEASE_SAMPLES) {
                    const int32_t r = (int32_t)((32767u * tail) /
                                                (uint32_t)SPK_RELEASE_SAMPLES);
                    if (r < env) {
                        env = r;
                    }
                }

                const int32_t amp = (env * (int32_t)cur.amp_pct) / 100;
                const int32_t sample =
                    ((int32_t)k_sine[(phase >> 24) & 0xFF] * amp) >> 15;
                phase += phase_step;
                s_chunk[i] = (int16_t)sample;
            }

            tone_left = (tone_left >= SPK_CHUNK_SAMPLES)
                            ? tone_left - SPK_CHUNK_SAMPLES
                            : 0;
            if (tone_left == 0) {
                tone_on = false;
                gap_left = ((uint32_t)cur.gap_ms * AUDIO_SAMPLE_RATE_HZ) / 1000u;
                if (gap_left == 0) {
                    if (s_stream_active) {
                        /* The stream kept buffering while the tone played;
                         * throw away that backlog so latency returns to the
                         * target (and wait to re-fill if it was short). At a
                         * clean file end keep the remaining tail instead. */
                        if (!s_stream_finishing) {
                            trim_stream_to_target();
                        }
                        task_set_state(&state, SPK_STATE_WAIT);
                    } else {
                        task_set_state(&state, SPK_STATE_IDLE);
                    }
                }
            }
        } else if (gap_left > 0) {
            memset(s_chunk, 0, sizeof(s_chunk));
            silence_chunk = true;
        } else if (s_stream_active) {
            size_t fill = spk_ring_fill();
            if (!s_stream_finishing && fill > (size_t)SPK_MAX_SAMPLES) {
                /* Source ran ahead (or we were paused by a tone): drop back
                 * to the target depth so latency stays bounded. */
                trim_stream_to_target();
                fill = spk_ring_fill();
            }

            if (s_stream_finishing) {
                /* Clean end of a finite stream: play out the whole chunks
                 * already buffered, then stop without an artificial underrun.
                 * The producer pads its final short block, so fill is a
                 * multiple of SPK_CHUNK_SAMPLES here. */
                if (fill >= (size_t)SPK_CHUNK_SAMPLES) {
                    task_set_state(&state, SPK_STATE_STREAM);
                    (void)spk_ring_pop(s_chunk, SPK_CHUNK_SAMPLES);
                } else {
                    s_stream_active = false;
                    s_stream_finishing = false;
                    spk_ring_reset();
                    task_set_state(&state, SPK_STATE_IDLE);
                    memset(s_chunk, 0, sizeof(s_chunk));
                    silence_chunk = true;
                }
            } else {
                if (state != SPK_STATE_STREAM &&
                    fill >= (size_t)SPK_START_SAMPLES) {
                    task_set_state(&state, SPK_STATE_STREAM);
                }

                if (state == SPK_STATE_STREAM) {
                    if (fill >= (size_t)SPK_CHUNK_SAMPLES) {
                        (void)spk_ring_pop(s_chunk, SPK_CHUNK_SAMPLES);
                    } else {
                        g_stats.spk_underruns++;
                        task_set_state(&state, SPK_STATE_WAIT);
                        memset(s_chunk, 0, sizeof(s_chunk));
                        silence_chunk = true;
                    }
                } else {
                    memset(s_chunk, 0, sizeof(s_chunk));
                    silence_chunk = true;
                }
            }
        } else {
            if (state != SPK_STATE_IDLE) {
                spk_ring_reset();
                task_set_state(&state, SPK_STATE_IDLE);
            }
            memset(s_chunk, 0, sizeof(s_chunk));
            silence_chunk = true;
        }

        apply_volume(s_chunk, SPK_CHUNK_SAMPLES);

        size_t written = 0;
        const esp_err_t err = i2s_channel_write(
            s_tx, s_chunk, sizeof(s_chunk), &written, pdMS_TO_TICKS(100));
        if (err != ESP_OK || written != sizeof(s_chunk)) {
            g_stats.spk_errors++;
            /* Log the first failure only; a dead channel would otherwise
             * flood the UART from this 50 Hz loop. */
            if (s_write_errors++ == 0) {
                ESP_LOGW(TAG, "i2s write: %s (%u/%u bytes)",
                         err == ESP_OK ? "short write" : esp_err_to_name(err),
                         (unsigned)written, (unsigned)sizeof(s_chunk));
            }
            vTaskDelay(pdMS_TO_TICKS(10));
        }

        if (silence_chunk && gap_left > 0) {
            gap_left = (gap_left > SPK_CHUNK_SAMPLES)
                           ? gap_left - SPK_CHUNK_SAMPLES
                           : 0;
            if (gap_left == 0) {
                if (s_stream_active) {
                    if (!s_stream_finishing) {
                        trim_stream_to_target();
                    }
                    task_set_state(&state, SPK_STATE_WAIT);
                } else {
                    task_set_state(&state, SPK_STATE_IDLE);
                }
            }
        }
    }
}

static void destroy_channel(void)
{
    if (s_tx != NULL) {
        (void)i2s_channel_disable(s_tx);
        (void)i2s_del_channel(s_tx);
        s_tx = NULL;
    }
}

static esp_err_t enqueue(const spk_tone_cmd_t *cmd)
{
    return (xQueueSend(s_q, cmd, 0) == pdPASS) ? ESP_OK : ESP_ERR_TIMEOUT;
}

static uint32_t vol_now_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

static void vol_load(void)
{
    nvs_handle_t h;
    if (nvs_open(SPK_NVS_NAMESPACE, NVS_READONLY, &h) != ESP_OK) {
        return;
    }
    uint8_t v;
    if (nvs_get_u8(h, "vol", &v) == ESP_OK && v <= 100) {
        s_volume = v;
    }
    nvs_close(h);
}

static void vol_save(uint8_t v)
{
    nvs_handle_t h;
    if (nvs_open(SPK_NVS_NAMESPACE, NVS_READWRITE, &h) != ESP_OK) {
        ESP_LOGW(TAG, "nvs open failed, volume not saved");
        return;
    }
    esp_err_t err = nvs_set_u8(h, "vol", v);
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "nvs save vol: %s", esp_err_to_name(err));
    }
}

/* Low-priority store task: the audio task must never touch flash. A volume
 * change is written once the value has been quiet for SPK_VOL_SAVE_MS. */
static void volume_save_task(void *arg)
{
    (void)arg;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(500));
        if (!s_vol_dirty) {
            continue;
        }
        const uint32_t since = s_vol_dirty_ms;
        if ((uint32_t)(vol_now_ms() - since) < SPK_VOL_SAVE_MS) {
            continue;
        }
        const uint8_t v = s_volume;
        vol_save(v);
        if (s_vol_dirty_ms == since && s_volume == v) {
            s_vol_dirty = false;
        }
    }
}

esp_err_t speaker_start(void)
{
    if (s_started) {
        return ESP_OK;
    }

    spk_ring_init();
    vol_load();

    s_q = xQueueCreateStatic(SPK_TONE_QUEUE_DEPTH, sizeof(spk_tone_cmd_t),
                             s_q_storage, &s_q_struct);
    if (s_q == NULL) {
        ESP_LOGE(TAG, "tone queue create failed");
        return ESP_ERR_NO_MEM;
    }

    i2s_chan_config_t chan_cfg =
        I2S_CHANNEL_DEFAULT_CONFIG(SPK_I2S_PORT, I2S_ROLE_MASTER);
    chan_cfg.dma_desc_num = SPK_DMA_DESC_NUM;
    chan_cfg.dma_frame_num = SPK_DMA_FRAME_NUM;
    /* TX underrun sends zeros instead of repeating the last DMA buffer,
     * which would hold the last tone note forever. */
    chan_cfg.auto_clear = true;

    esp_err_t err = i2s_new_channel(&chan_cfg, &s_tx, NULL);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "i2s_new_channel: %s", esp_err_to_name(err));
        s_tx = NULL;
        return err;
    }

    i2s_std_config_t std_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(AUDIO_SAMPLE_RATE_HZ),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(
            I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_MONO),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,
            .bclk = (gpio_num_t)SPK_PIN_BCLK,
            .ws = (gpio_num_t)SPK_PIN_LRCK,
            .dout = (gpio_num_t)SPK_PIN_DIN,
            .din = I2S_GPIO_UNUSED,
            .invert_flags = {
                .mclk_inv = false,
                .bclk_inv = false,
                .ws_inv = false,
            },
        },
    };
    /* Mono + slot_mask BOTH (the S3 default): the HAL enables tx_mono and
     * tx_chan_equal, so the same sample goes to L and R. The amp then plays
     * correctly whether SD_MODE selects the left slot or (L+R)/2. */
    std_cfg.slot_cfg.slot_bit_width = I2S_SLOT_BIT_WIDTH_16BIT;

    err = i2s_channel_init_std_mode(s_tx, &std_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "i2s_channel_init_std_mode: %s", esp_err_to_name(err));
        destroy_channel();
        return err;
    }

    err = i2s_channel_enable(s_tx);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "i2s_channel_enable: %s", esp_err_to_name(err));
        destroy_channel();
        return err;
    }

    s_gain_q15 = volume_to_q15(s_volume);

    if (xTaskCreatePinnedToCore(speaker_task, "speaker", SPK_TASK_STACK, NULL,
                                SPK_TASK_PRIO, NULL,
                                SPK_TASK_CORE) != pdPASS) {
        ESP_LOGE(TAG, "task create failed");
        destroy_channel();
        return ESP_ERR_NO_MEM;
    }

    portENTER_CRITICAL(&s_lock);
    s_status.ready = true;
    s_status.state = SPK_STATE_IDLE;
    s_status.volume = s_volume;
    portEXIT_CRITICAL(&s_lock);

    s_started = true;

    if (xTaskCreatePinnedToCore(volume_save_task, "spk_vol",
                                SPK_VOL_TASK_STACK, NULL, SPK_VOL_TASK_PRIO,
                                NULL, SPK_VOL_TASK_CORE) != pdPASS) {
        ESP_LOGW(TAG, "volume save task create failed");
    }

    ESP_LOGI(TAG,
             "I2S TX %d Hz, 16-bit mono, bclk=%d lrc=%d dout=%d, vol=%u%%, "
             "dma %dx%d frames",
             AUDIO_SAMPLE_RATE_HZ, SPK_PIN_BCLK, SPK_PIN_LRCK, SPK_PIN_DIN,
             (unsigned)s_volume, SPK_DMA_DESC_NUM, SPK_DMA_FRAME_NUM);
    return ESP_OK;
}

esp_err_t speaker_tone(uint16_t freq_hz, uint16_t ms, uint8_t amp_pct)
{
    if (freq_hz < SPK_TONE_MIN_HZ || freq_hz > SPK_TONE_MAX_HZ ||
        ms < SPK_TONE_MIN_MS || ms > SPK_TONE_MAX_MS || amp_pct > 100) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_started || s_q == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    const spk_tone_cmd_t cmd = {
        .freq_hz = freq_hz,
        .ms = ms,
        .amp_pct = amp_pct,
        .gap_ms = 0,
    };
    return enqueue(&cmd);
}

esp_err_t speaker_chime(void)
{
    if (!s_started || s_q == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    const spk_tone_cmd_t first = {
        .freq_hz = SPK_CHIME_HZ_1,
        .ms = 100,
        .amp_pct = SPK_CHIME_AMP,
        .gap_ms = 60,
    };
    const spk_tone_cmd_t second = {
        .freq_hz = SPK_CHIME_HZ_2,
        .ms = 140,
        .amp_pct = SPK_CHIME_AMP,
        .gap_ms = 0,
    };

    esp_err_t err = enqueue(&first);
    if (err != ESP_OK) {
        return err;
    }
    return enqueue(&second);
}

esp_err_t speaker_stream_start(void)
{
    if (!s_started) {
        return ESP_ERR_INVALID_STATE;
    }
    if (s_stream_active) {
        return ESP_ERR_INVALID_STATE;
    }

    /* spk_ring_reset() is only safe while the speaker task is not popping.
     * The task publishes WAIT/STREAM before it touches the ring and goes back
     * to IDLE only after it has discarded the old stream, so these states mean
     * "a previous stream is still draining" (after speaker_stream_stop() the
     * task leaves them within one 20 ms chunk). TONE/IDLE never pop. */
    speaker_status_t st;
    speaker_get_status(&st);
    if (st.state == SPK_STATE_WAIT || st.state == SPK_STATE_STREAM) {
        return ESP_ERR_INVALID_STATE;
    }

    spk_ring_reset();
    s_stream_restart = true;
    s_stream_finishing = false;
    s_stream_active = true;
    return ESP_OK;
}

void speaker_stream_stop(void)
{
    s_stream_finishing = false;
    s_stream_active = false;
}

void speaker_stream_finish(void)
{
    if (s_stream_active) {
        s_stream_finishing = true;
    }
}

bool speaker_stream_active(void)
{
    return s_stream_active;
}

size_t speaker_push_pcm(const int16_t *pcm, size_t samples)
{
    if (!s_started || pcm == NULL || samples == 0 || !s_stream_active) {
        return 0;
    }

    const size_t accepted = spk_ring_push(pcm, samples);
    if (accepted != samples) {
        g_stats.spk_overflows++;
    }
    return accepted;
}

size_t speaker_ring_fill(void)
{
    return spk_ring_fill();
}

void speaker_stream_resync(void)
{
    s_stream_resync = true;
}

void speaker_set_volume(uint8_t pct)
{
    if (pct > 100) {
        pct = 100;
    }
    const bool changed = (pct != s_volume);
    s_volume = pct;
    const uint32_t now = vol_now_ms();

    portENTER_CRITICAL(&s_lock);
    s_status.volume = pct;
    if (changed) {
        s_vol_dirty_ms = now;
        s_vol_dirty = true;
    }
    portEXIT_CRITICAL(&s_lock);
}

uint8_t speaker_get_volume(void)
{
    return s_volume;
}

bool speaker_is_ready(void)
{
    return s_started;
}

void speaker_get_status(speaker_status_t *out)
{
    if (out == NULL) {
        return;
    }
    portENTER_CRITICAL(&s_lock);
    *out = s_status;
    portEXIT_CRITICAL(&s_lock);
}

const char *speaker_state_name(uint8_t state)
{
    switch (state) {
    case SPK_STATE_TONE:
        return "tone";
    case SPK_STATE_WAIT:
        return "wait";
    case SPK_STATE_STREAM:
        return "stream";
    case SPK_STATE_IDLE:
    default:
        return "idle";
    }
}

#else /* !SPK_ENABLE */

esp_err_t speaker_start(void)
{
    return ESP_ERR_NOT_SUPPORTED;
}

esp_err_t speaker_tone(uint16_t freq_hz, uint16_t ms, uint8_t amp_pct)
{
    (void)freq_hz;
    (void)ms;
    (void)amp_pct;
    return ESP_ERR_NOT_SUPPORTED;
}

esp_err_t speaker_chime(void)
{
    return ESP_ERR_NOT_SUPPORTED;
}

esp_err_t speaker_stream_start(void)
{
    return ESP_ERR_NOT_SUPPORTED;
}

void speaker_stream_stop(void)
{
}

void speaker_stream_finish(void)
{
}

bool speaker_stream_active(void)
{
    return false;
}

size_t speaker_push_pcm(const int16_t *pcm, size_t samples)
{
    (void)pcm;
    (void)samples;
    return 0;
}

size_t speaker_ring_fill(void)
{
    return 0;
}

void speaker_stream_resync(void)
{
}

void speaker_set_volume(uint8_t pct)
{
    (void)pct;
}

uint8_t speaker_get_volume(void)
{
    return 0;
}

bool speaker_is_ready(void)
{
    return false;
}

void speaker_get_status(speaker_status_t *out)
{
    if (out != NULL) {
        out->ready = false;
        out->state = 0;
        out->volume = 0;
    }
}

const char *speaker_state_name(uint8_t state)
{
    (void)state;
    return "off";
}

#endif /* SPK_ENABLE */

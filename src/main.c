#include <inttypes.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "esp_err.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_heap_caps.h"
#include "esp_ota_ops.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"

#include "app_config.h"
#include "app_stats.h"
#include "actuator.h"
#include "cpu_stats.h"
#include "eye.h"
#include "eye_config.h"
#include "http_stream.h"
#include "lcd.h"
#include "mic_i2s.h"
#include "rtp_stream.h"
#include "servo_config.h"
#include "speaker.h"
#include "speaker_config.h"
#include "spk_net.h"
#include "stt_wake.h"
#include "stt_ws.h"
#include "stream_hub.h"
#include "wifi_sta.h"

static const char *TAG = "app";

static esp_err_t nvs_init(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES ||
        err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    return err;
}

static void stats_task(void *arg)
{
    (void)arg;

    uint32_t last_blocks = 0;

    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(STATS_PERIOD_MS));

        uint32_t blocks = g_stats.mic_blocks;
        uint32_t delta_blocks = blocks - last_blocks;
        last_blocks = blocks;

        uint32_t sum_abs = g_stats.sum_abs;
        g_stats.sum_abs = 0;
        uint32_t peak = g_stats.peak;
        g_stats.peak = 0;

        uint32_t samples = delta_blocks * AUDIO_SAMPLES_PER_FRAME;
        uint32_t mean_abs = (samples != 0) ? (sum_abs / samples) : 0;

        char ip[16];
        if (!wifi_sta_get_ip(ip, sizeof(ip))) {
            (void)snprintf(ip, sizeof(ip), "offline");
        }

        eye_status_t eye;
        eye_get_status(&eye);

        const char *imu_state;
        if (!eye_is_ready()) {
            imu_state = "off";
        } else if (!eye.sensor_ok) {
            imu_state = "missing";
        } else if (eye.stale) {
            imu_state = "stale";
        } else {
            imu_state = "ok";
        }

        actuator_status_t act;
        actuator_get_status(&act);

        speaker_status_t spk;
        speaker_get_status(&spk);
        const char *spk_state =
            spk.ready ? speaker_state_name(spk.state) : "off";
        const char *spk_src = spk_net_source_name(spk_net_source());

        ESP_LOGI(TAG,
                 "cap=%" PRIu32 " rtp=%" PRIu32 "/%" PRIu32 "/%" PRIu32
                 " http=%" PRIu32 "/%" PRIu32 " stt=%" PRIu32 "/%" PRIu32
                 " stt_drop=%" PRIu32 " dma_ovf=%" PRIu32 " resync=%" PRIu32
                 " peak=%" PRIu32 " mean=%" PRIu32 " rssi=%d ip=%s heap_int=%" PRIu32
                 " imu=%s i2c_err=%" PRIu32 " impacts=%" PRIu32
                 " srv=%d/%d spk=%s/%s/%u/%" PRIu32 "/%" PRIu32,
                 delta_blocks, g_stats.rtp_sent, g_stats.rtp_errors,
                 g_stats.rtp_dropped, g_stats.http_sent, g_stats.http_dropped,
                 g_stats.stt_utts, g_stats.stt_errors, g_stats.stt_dropped,
                 g_stats.dma_ovf, g_stats.mic_resyncs,
                 peak, mean_abs, (int)wifi_sta_get_rssi(), ip,
                 (uint32_t)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                 imu_state, eye.i2c_errors, eye.impacts,
                 (int)act.servo.angle[0], (int)act.servo.angle[1],
                 spk_state, spk_src, (unsigned)spk.volume,
                 g_stats.spk_underruns, g_stats.spk_overflows);
    }
}

void app_main(void)
{
    ESP_LOGI(TAG, "ESP32-S3 INMP441 audio streamer");
    ESP_LOGI(TAG, "audio %d Hz mono s16, %d ms frames (%d samples / %d bytes)",
             AUDIO_SAMPLE_RATE_HZ, AUDIO_FRAME_MS, AUDIO_SAMPLES_PER_FRAME,
             AUDIO_FRAME_BYTES);
    ESP_LOGI(TAG, "I2S bclk=%d ws=%d din=%d (L/R must be tied to GND)",
             MIC_PIN_BCLK, MIC_PIN_WS, MIC_PIN_SD);
    ESP_LOGI(TAG, "RTP %s:%d pt=%d ttl=%d", STREAM_DEST_IP, STREAM_DEST_PORT,
             RTP_PAYLOAD_TYPE, RTP_MCAST_TTL);

    ESP_ERROR_CHECK(nvs_init());
    ESP_ERROR_CHECK(stream_hub_init());

    /* The round display shows the live IP/RSSI/activity dashboard by default.
     * If the panel or the images partition is missing, the audio path must
     * still come up, so a failure here is only a warning. */
    const esp_err_t lcd_err = lcd_start();
    if (lcd_err != ESP_OK) {
        ESP_LOGW(TAG, "display unavailable: %s", esp_err_to_name(lcd_err));
    }

#if SPK_ENABLE
    /* The speaker claims I2S1 explicitly; the mic's I2S_NUM_AUTO then picks
     * I2S0. The boot chime proves the amp path. */
    esp_err_t spk_err = speaker_start();
    if (spk_err != ESP_OK) {
        ESP_LOGW(TAG, "speaker unavailable: %s", esp_err_to_name(spk_err));
    } else {
        if (SPK_BOOT_CHIME) {
            esp_err_t chime_err = speaker_chime();
            if (chime_err != ESP_OK) {
                ESP_LOGW(TAG, "boot chime: %s", esp_err_to_name(chime_err));
            }
        }
        esp_err_t net_err = spk_net_init();
        if (net_err != ESP_OK) {
            ESP_LOGW(TAG, "speaker network task unavailable: %s",
                     esp_err_to_name(net_err));
        }
    }
#endif

#if EYE_ENABLE
    esp_err_t eye_err = eye_start();
    if (eye_err != ESP_OK) {
        ESP_LOGW(TAG, "eye task unavailable: %s", esp_err_to_name(eye_err));
    }
#endif

#if SERVO_ENABLE
    esp_err_t act_err = actuator_start();
    if (act_err != ESP_OK) {
        ESP_LOGW(TAG, "servo task unavailable: %s", esp_err_to_name(act_err));
    }
#endif

    esp_err_t stt_err = stt_wake_start();
    if (stt_err != ESP_OK) {
        ESP_LOGW(TAG, "wake word/STT unavailable: %s", esp_err_to_name(stt_err));
    } else if (stt_wake_is_ready()) {
        esp_err_t ws_err = stt_ws_init();
        if (ws_err != ESP_OK) {
            ESP_LOGW(TAG, "STT websocket unavailable: %s", esp_err_to_name(ws_err));
        }
    }

    ESP_ERROR_CHECK(wifi_sta_start());
    ESP_ERROR_CHECK(rtp_stream_start());

    esp_err_t err = http_stream_start();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "HTTP endpoints unavailable: %s", esp_err_to_name(err));
    }

    ESP_ERROR_CHECK(mic_i2s_start());

    BaseType_t ok = xTaskCreatePinnedToCore(stats_task, "stats", STATS_TASK_STACK,
                                            NULL, STATS_TASK_PRIO, NULL,
                                            STATS_TASK_CORE);
    if (ok != pdPASS) {
        ESP_LOGE(TAG, "stats task create failed");
    }

    esp_err_t cpu_err = cpu_stats_start();
    if (cpu_err != ESP_OK) {
        ESP_LOGW(TAG, "cpu stats unavailable: %s", esp_err_to_name(cpu_err));
    }

    const esp_partition_t *running = esp_ota_get_running_partition();
    if (running != NULL) {
        ESP_LOGI(TAG, "running from '%s' at 0x%08" PRIx32, running->label,
                 running->address);
    }

#ifdef CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE
    /* A freshly OTA'd image boots in "pending verify". Confirm it only now
     * that every subsystem started, so a crash before this point makes the
     * bootloader roll back to the previous image on the next reset. */
    if (esp_ota_mark_app_valid_cancel_rollback() == ESP_OK) {
        ESP_LOGI(TAG, "firmware marked valid");
    }
#endif

    ESP_LOGI(TAG, "running; RTP ssrc=0x%08" PRIx32, rtp_stream_get_ssrc());
}

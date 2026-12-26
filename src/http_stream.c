#include "http_stream.h"

#include <inttypes.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "esp_app_desc.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "app_config.h"
#include "app_stats.h"
#include "actuator.h"
#include "audio_block.h"
#include "eye.h"
#include "eye_http.h"
#include "lcd_http.h"
#include "ota_http.h"
#include "rtp_stream.h"
#include "servo_http.h"
#include "speaker.h"
#include "speaker_config.h"
#include "speaker_http.h"
#include "spk_net.h"
#include "stream_hub.h"
#include "stt_ws.h"
#include "web_ui.h"
#include "wifi_sta.h"

static const char *TAG = "http";

/* Idle time after which the audio stream is closed. */
#define HTTP_AUDIO_IDLE_SECONDS 5

static httpd_handle_t s_audio_server;
static httpd_handle_t s_ctrl_server;

static uint8_t s_wav_header[44];
static char s_sdp[512];
static char s_page[6144];
static char s_json[3072];

/* Only the audio handler uses this block (the audio server is single-client). */
static audio_block_t s_http_block;

static void put_le16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)(v >> 8);
}

static void put_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

/* 44-byte canonical WAV header. The sizes are deliberately 0xFFFFFFFF:
 * this is a live, unbounded s16le stream (the same layout VLC/ffmpeg accept
 * for an HTTP WAV stream). */
static void build_wav_header(void)
{
    const uint16_t channels = 1;
    const uint16_t bits = 16;
    const uint32_t rate = AUDIO_SAMPLE_RATE_HZ;
    const uint32_t byte_rate = rate * channels * (bits / 8u);
    const uint16_t block_align = channels * (bits / 8u);

    memcpy(s_wav_header, "RIFF", 4);
    put_le32(s_wav_header + 4, 0xFFFFFFFFu);
    memcpy(s_wav_header + 8, "WAVEfmt ", 8);
    put_le32(s_wav_header + 16, 16);
    put_le16(s_wav_header + 20, 1); /* PCM */
    put_le16(s_wav_header + 22, channels);
    put_le32(s_wav_header + 24, rate);
    put_le32(s_wav_header + 28, byte_rate);
    put_le16(s_wav_header + 32, block_align);
    put_le16(s_wav_header + 34, bits);
    memcpy(s_wav_header + 36, "data", 4);
    put_le32(s_wav_header + 40, 0xFFFFFFFFu);
}


static void html_escape(const char *src, char *dst, size_t cap)
{
    size_t o = 0;

    for (; *src != '\0'; src++) {
        const char *add = NULL;
        switch (*src) {
        case '<': add = "&lt;"; break;
        case '>': add = "&gt;"; break;
        case '&': add = "&amp;"; break;
        case '"': add = "&quot;"; break;
        default: break;
        }

        if (add != NULL) {
            size_t n = strlen(add);
            if (o + n >= cap) {
                break;
            }
            memcpy(dst + o, add, n);
            o += n;
        } else {
            if (o + 1 >= cap) {
                break;
            }
            dst[o++] = *src;
        }
    }
    dst[o] = '\0';
}

static void json_escape(const char *src, char *dst, size_t cap)
{
    size_t o = 0;

    for (; *src != '\0' && o + 7 < cap; src++) {
        unsigned char c = (unsigned char)*src;
        switch (c) {
        case '"':  dst[o++] = '\\'; dst[o++] = '"';  break;
        case '\\': dst[o++] = '\\'; dst[o++] = '\\'; break;
        case '\n': dst[o++] = '\\'; dst[o++] = 'n';  break;
        case '\r': dst[o++] = '\\'; dst[o++] = 'r';  break;
        case '\t': dst[o++] = '\\'; dst[o++] = 't';  break;
        default:
            if (c >= 0x20) {
                dst[o++] = (char)c;
            }
            break;
        }
    }
    dst[o] = '\0';
}

static void build_sdp(void)
{
    (void)snprintf(s_sdp, sizeof(s_sdp),
                   "v=0\r\n"
                   "o=- 0 0 IN IP4 %s\r\n"
                   "s=ESP32-S3 INMP441 microphone\r\n"
                   "c=IN IP4 %s\r\n"
                   "t=0 0\r\n"
                   "m=audio %d RTP/AVP %d\r\n"
                   "a=rtpmap:%d L16/%d/1\r\n"
                   "a=ptime:%d\r\n",
                   STREAM_DEST_IP, STREAM_DEST_IP, STREAM_DEST_PORT,
                   RTP_PAYLOAD_TYPE, RTP_PAYLOAD_TYPE, AUDIO_SAMPLE_RATE_HZ,
                   AUDIO_FRAME_MS);
}

static void get_ip_string(char *buf, size_t len)
{
    if (!wifi_sta_get_ip(buf, len)) {
        (void)snprintf(buf, len, "0.0.0.0");
    }
}

static void build_status_page(void)
{
    char ip[16];
    get_ip_string(ip, sizeof(ip));

    int64_t uptime_s = esp_timer_get_time() / 1000000;
    const char *net_mode = wifi_sta_is_ap() ? " (AP)" : "";

    stt_ws_status_t stt;
    stt_ws_get_status(&stt);
    char stt_text[STT_TRANSCRIPT_MAX * 2];
    if (stt.text[0] != '\0') {
        html_escape(stt.text, stt_text, sizeof(stt_text));
    } else {
        (void)snprintf(stt_text, sizeof(stt_text), "&mdash;");
    }

    eye_status_t eye;
    eye_get_status(&eye);
    const char *imu_state = !eye.sensor_ok
                                ? "missing"
                                : (eye.stale ? "stale" : "ok");
    const char *imu_suffix = !eye.sensor_ok ? "" : (eye.stale ? " (frozen)" : "");

    actuator_status_t act;
    actuator_get_status(&act);

    int written = snprintf(
        s_page, sizeof(s_page),
        "<!doctype html><html><head><meta charset=\"utf-8\">"
        "<meta http-equiv=\"refresh\" content=\"2\">"
        "<title>ESP32-S3 INMP441</title></head><body>"
        "<h1>ESP32-S3 INMP441 stream</h1>"
        "<p>IP <b>%s</b>%s &middot; RSSI %d dBm &middot; uptime %" PRId64 " s</p>"
        "<p>Audio %d Hz, mono, %d-bit, %d ms frames</p>"
        "<p>RTP sent %" PRIu32 ", errors %" PRIu32 ", dropped %" PRIu32
        " &rarr; %s:%d</p>"
        "<p>HTTP clients %" PRIu32 ", blocks %" PRIu32 ", dropped %" PRIu32
        "</p>"
        "<p>I2S blocks %" PRIu32 ", timeouts %" PRIu32 ", resyncs %" PRIu32
        ", DMA overflows %" PRIu32 "</p>"
        "<p>Peak %" PRIu32 ", sum |s16| %" PRIu32 ", heap %" PRIu32
        " bytes</p>"
        "<p>STT %s%s &middot; %" PRIu32 " utt &middot; %" PRIu32 " bytes &middot; "
        "%" PRIu32 " errors &middot; %" PRIu32 " no-speech &middot; "
        "%" PRIu32 " conn-fail</p>"
        "<p>IMU %s%s &middot; roll %.1f&deg; &middot; pitch %.1f&deg; &middot; "
        "yaw %.1f&deg; &middot; |a| %.2f g &middot; gyro %.1f&deg;/s</p>"
        "<p>MPU i2c %" PRIu32 " err &middot; bad %" PRIu32
        " &middot; impacts %" PRIu32 " &middot; cal %s %u%%</p>"
        "<p>Servos %s &middot; %d&deg;/%d&deg; &middot; limits %u-%u / %u-%u "
        "&middot; slew %u/%u &deg;/s</p>"
        "<p>Last transcript: <b>%s</b></p>"
        "<p><a href=\"http://%s:%d/audio.wav\">audio.wav</a> &middot; "
        "<a href=\"/stream.sdp\">stream.sdp</a> &middot; "
        "<a href=\"/status.json\">status.json</a> &middot; "
        "<a href=\"/eye.json\">eye.json</a> &middot; "
        "<a href=\"/servo.html\">servo control</a> &middot; "
        "<a href=\"/servo.json\">servo.json</a> &middot; "
        "<a href=\"/ota.html\">firmware update</a></p>"
        "</body></html>",
        ip, net_mode, (int)wifi_sta_get_rssi(), uptime_s, AUDIO_SAMPLE_RATE_HZ,
        AUDIO_BITS_PER_SAMPLE, AUDIO_FRAME_MS, g_stats.rtp_sent,
        g_stats.rtp_errors, g_stats.rtp_dropped, STREAM_DEST_IP,
        STREAM_DEST_PORT, g_stats.http_clients, g_stats.http_sent,
        g_stats.http_dropped, g_stats.mic_blocks, g_stats.mic_read_timeouts,
        g_stats.mic_resyncs, g_stats.dma_ovf, g_stats.peak, g_stats.sum_abs,
        (uint32_t)esp_get_free_heap_size(),
        stt_ws_state_name(stt.state),
        stt.server_down ? " (server down)"
                        : (stt.connected ? " (connected)" : ""),
        stt.utterances, stt.sent_bytes, stt.errors, stt.no_speech,
        stt.connect_failures,
        imu_state, imu_suffix, (double)eye.roll, (double)eye.pitch,
        (double)eye.yaw, (double)eye.total_g, (double)eye.gyro_mag,
        eye.i2c_errors, eye.bad_reads, eye.impacts,
        eye_cal_name(eye.cal_mode), (unsigned)eye.cal_progress,
        act.ready ? "ready" : "off",
        (int)act.servo.angle[0], (int)act.servo.angle[1],
        (unsigned)act.servo.lo[0], (unsigned)act.servo.hi[0],
        (unsigned)act.servo.lo[1], (unsigned)act.servo.hi[1],
        (unsigned)act.servo.slew[0], (unsigned)act.servo.slew[1], stt_text,
        ip, HTTP_AUDIO_PORT);

    if (written < 0 || (size_t)written >= sizeof(s_page)) {
        ESP_LOGW(TAG, "status page truncated");
    }
}

static void build_status_json(void)
{
    char ip[16];
    get_ip_string(ip, sizeof(ip));

    int64_t uptime_s = esp_timer_get_time() / 1000000;

    stt_ws_status_t stt;
    stt_ws_get_status(&stt);
    char stt_text[STT_TRANSCRIPT_MAX * 2];
    json_escape(stt.text, stt_text, sizeof(stt_text));

    speaker_status_t spk;
    speaker_get_status(&spk);

    /* Which OTA slot is running and what the app descriptor says: this is how
     * the UI shows that an upload actually switched slots. */
    const esp_partition_t *running = esp_ota_get_running_partition();
    const char *slot = (running != NULL) ? running->label : "?";
    const char *fw = esp_app_get_description()->version;

    int written = snprintf(
        s_json, sizeof(s_json),
        "{\"ip\":\"%s\",\"ap\":%s,\"rssi\":%d,\"uptime_s\":%" PRId64 ",\"rate\":%d,"
        "\"channels\":1,\"bits\":%d,\"frame_ms\":%d,\"dest\":\"%s\","
        "\"port\":%d,\"rtp_sent\":%" PRIu32 ",\"rtp_errors\":%" PRIu32 ","
        "\"rtp_dropped\":%" PRIu32 ",\"http_clients\":%" PRIu32 ","
        "\"http_sent\":%" PRIu32 ",\"http_dropped\":%" PRIu32 ","
        "\"mic_blocks\":%" PRIu32 ",\"mic_timeouts\":%" PRIu32 ","
        "\"mic_resyncs\":%" PRIu32 ",\"dma_ovf\":%" PRIu32 ","
        "\"heap\":%" PRIu32 ",\"ssrc\":%" PRIu32 ","
        "\"peak\":%" PRIu32 ",\"slot\":\"%s\",\"fw\":\"%s\","
        "\"stt_enabled\":%s,\"stt_state\":\"%s\",\"stt_connected\":%s,"
        "\"stt_server_down\":%s,\"stt_conn_fail\":%" PRIu32 ","
        "\"stt_utts\":%" PRIu32 ",\"stt_bytes\":%" PRIu32 ","
        "\"stt_errors\":%" PRIu32 ",\"stt_no_speech\":%" PRIu32 ","
        "\"stt_stream_drop\":%" PRIu32 ","
        "\"stt_text\":\"%s\","
        "\"spk_ready\":%s,\"spk_state\":\"%s\",\"spk_source\":\"%s\","
        "\"spk_vol\":%u,\"spk_under\":%" PRIu32 ",\"spk_over\":%" PRIu32 ","
        "\"spk_skips\":%" PRIu32 ",\"spk_rtp_lost\":%" PRIu32 ","
        "\"spk_http_bytes\":%" PRIu32 ",\"spk_http_conn\":%" PRIu32 ","
        "\"spk_http_resume\":%" PRIu32 "}\n",
        ip, wifi_sta_is_ap() ? "true" : "false", (int)wifi_sta_get_rssi(),
        uptime_s, AUDIO_SAMPLE_RATE_HZ,
        AUDIO_BITS_PER_SAMPLE, AUDIO_FRAME_MS, STREAM_DEST_IP,
        STREAM_DEST_PORT, g_stats.rtp_sent, g_stats.rtp_errors,
        g_stats.rtp_dropped, g_stats.http_clients, g_stats.http_sent,
        g_stats.http_dropped, g_stats.mic_blocks, g_stats.mic_read_timeouts,
        g_stats.mic_resyncs, g_stats.dma_ovf,
        (uint32_t)esp_get_free_heap_size(), rtp_stream_get_ssrc(),
        g_stats.peak, slot, fw,
        stt.enabled ? "true" : "false", stt_ws_state_name(stt.state),
        stt.connected ? "true" : "false",
        stt.server_down ? "true" : "false", stt.connect_failures,
        stt.utterances, stt.sent_bytes,
        stt.errors, stt.no_speech, stt.stream_drops, stt_text,
        spk.ready ? "true" : "false", speaker_state_name(spk.state),
        spk_net_source_name(spk_net_source()), (unsigned)spk.volume,
        g_stats.spk_underruns, g_stats.spk_overflows, g_stats.spk_skips,
        g_stats.spk_rtp_lost, g_stats.spk_http_bytes, g_stats.spk_http_conn,
        g_stats.spk_http_resumes);

    if (written < 0 || (size_t)written >= sizeof(s_json)) {
        ESP_LOGW(TAG, "status json truncated");
    }
}

static esp_err_t audio_get_handler(httpd_req_t *req)
{
    stream_hub_t *hub = stream_hub_get();

    httpd_resp_set_type(req, "audio/wav");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");

    if (httpd_resp_send_chunk(req, (const char *)s_wav_header,
                              sizeof(s_wav_header)) != ESP_OK) {
        return ESP_FAIL;
    }

    /* Drop anything captured before this client connected. */
    while (xQueueReceive(hub->http_q, &s_http_block, 0) == pdPASS) {
        /* discard */
    }

    hub->http_enabled = true;
    g_stats.http_clients = 1;

    int idle = 0;
    esp_err_t result = ESP_OK;

    for (;;) {
        if (xQueueReceive(hub->http_q, &s_http_block,
                          pdMS_TO_TICKS(1000)) != pdPASS) {
            if (++idle >= HTTP_AUDIO_IDLE_SECONDS) {
                break;
            }
            continue;
        }
        idle = 0;

        size_t len = (size_t)s_http_block.samples * AUDIO_BYTES_PER_SAMPLE;
        if (len > sizeof(s_http_block.pcm)) {
            len = sizeof(s_http_block.pcm);
        }
        if (len == 0) {
            continue;
        }

        if (httpd_resp_send_chunk(req, (const char *)s_http_block.pcm,
                                  (ssize_t)len) != ESP_OK) {
            result = ESP_FAIL;
            break;
        }
        g_stats.http_sent++;
    }

    hub->http_enabled = false;
    g_stats.http_clients = 0;
    (void)httpd_resp_send_chunk(req, NULL, 0);
    return result;
}

static esp_err_t audio_root_handler(httpd_req_t *req)
{
    static const char page[] =
        "ESP32-S3 INMP441 live audio\n"
        "  /audio.wav  - live WAV stream (open in VLC)\n"
        "Control UI: http://<device-ip>:8081/  (text status: /status)\n";
    httpd_resp_set_type(req, "text/plain");
    return httpd_resp_sendstr(req, page);
}

static esp_err_t status_get_handler(httpd_req_t *req)
{
    build_status_page();
    httpd_resp_set_type(req, "text/html");
    return httpd_resp_sendstr(req, s_page);
}

static esp_err_t status_json_handler(httpd_req_t *req)
{
    build_status_json();
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, s_json);
}

static esp_err_t sdp_get_handler(httpd_req_t *req)
{
    build_sdp();
    httpd_resp_set_type(req, "application/sdp");
    return httpd_resp_sendstr(req, s_sdp);
}

static esp_err_t register_uri(httpd_handle_t server, const char *uri,
                              httpd_method_t method,
                              esp_err_t (*handler)(httpd_req_t *req))
{
    httpd_uri_t entry = {
        .uri = uri,
        .method = method,
        .handler = handler,
        .user_ctx = NULL,
    };
    esp_err_t err = httpd_register_uri_handler(server, &entry);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "register %s: %s", uri, esp_err_to_name(err));
    }
    return err;
}

esp_err_t http_stream_start(void)
{
    build_wav_header();
    build_sdp();

    httpd_config_t ctrl_cfg = HTTPD_DEFAULT_CONFIG();
    ctrl_cfg.server_port = HTTP_CONTROL_PORT;
    ctrl_cfg.ctrl_port = 32768;
    ctrl_cfg.max_open_sockets = 5;
    /* /, /status, /status.json, /stream.sdp, /eye.json, /servo.json,
     * /servo.html, /servo, /servo/limits, /servo/slew, /servo/home,
     * POST /ota, /ota.html, /speaker.json, /speaker/beep, /speaker/play,
     * /speaker/stop, /speaker/volume, /speaker/config, /speaker.html,
     * /lcd.json, /lcd/show, /lcd/status, /lcd/off, /lcd/backlight,
     * /lcd/rotation, /images.json, POST /images/upload, POST /images/delete:
     * 29. Leave room for future endpoints. */
    ctrl_cfg.max_uri_handlers = 40;
    ctrl_cfg.stack_size = HTTP_TASK_STACK_BYTES;
    ctrl_cfg.task_priority = HTTP_CTRL_TASK_PRIO;
    ctrl_cfg.core_id = 0;
    ctrl_cfg.lru_purge_enable = true;
    ctrl_cfg.recv_wait_timeout = 5;
    ctrl_cfg.send_wait_timeout = 5;

    esp_err_t err = httpd_start(&s_ctrl_server, &ctrl_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "control server: %s", esp_err_to_name(err));
        return err;
    }

    /* The dense text page stays at /status; / is the embedded control UI. */
    esp_err_t ui_err = web_ui_register(s_ctrl_server);
    if (ui_err != ESP_OK) {
        ESP_LOGW(TAG, "web ui unavailable: %s", esp_err_to_name(ui_err));
    }
    (void)register_uri(s_ctrl_server, "/status", HTTP_GET, status_get_handler);
    (void)register_uri(s_ctrl_server, "/status.json", HTTP_GET,
                       status_json_handler);
    (void)register_uri(s_ctrl_server, "/stream.sdp", HTTP_GET, sdp_get_handler);
    ui_err = eye_http_register(s_ctrl_server);
    if (ui_err != ESP_OK) {
        ESP_LOGW(TAG, "eye endpoint unavailable: %s", esp_err_to_name(ui_err));
    }
    ui_err = servo_http_register(s_ctrl_server);
    if (ui_err != ESP_OK) {
        ESP_LOGW(TAG, "servo endpoints incomplete: %s", esp_err_to_name(ui_err));
    }
#if SPK_ENABLE
    ui_err = speaker_http_register(s_ctrl_server);
    if (ui_err != ESP_OK) {
        ESP_LOGW(TAG, "speaker endpoints incomplete: %s",
                 esp_err_to_name(ui_err));
    }
#endif
    ui_err = ota_http_register(s_ctrl_server);
    if (ui_err != ESP_OK) {
        ESP_LOGW(TAG, "OTA endpoint unavailable: %s", esp_err_to_name(ui_err));
    }
    ui_err = lcd_http_register(s_ctrl_server);
    if (ui_err != ESP_OK) {
        ESP_LOGW(TAG, "display endpoints incomplete: %s",
                 esp_err_to_name(ui_err));
    }

    httpd_config_t audio_cfg = HTTPD_DEFAULT_CONFIG();
    audio_cfg.server_port = HTTP_AUDIO_PORT;
    audio_cfg.ctrl_port = 32769;
    audio_cfg.max_open_sockets = 4;
    audio_cfg.stack_size = HTTP_TASK_STACK_BYTES;
    audio_cfg.task_priority = HTTP_AUDIO_TASK_PRIO;
    audio_cfg.core_id = 0;
    audio_cfg.lru_purge_enable = true;
    audio_cfg.recv_wait_timeout = 5;
    audio_cfg.send_wait_timeout = 5;

    err = httpd_start(&s_audio_server, &audio_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "audio server: %s", esp_err_to_name(err));
        return err;
    }

    (void)register_uri(s_audio_server, "/audio.wav", HTTP_GET,
                       audio_get_handler);
    (void)register_uri(s_audio_server, "/", HTTP_GET, audio_root_handler);

    ESP_LOGI(TAG, "audio http://<device-ip>:%d/audio.wav", HTTP_AUDIO_PORT);
    ESP_LOGI(TAG, "ui http://<device-ip>:%d/  status /status  sdp /stream.sdp",
             HTTP_CONTROL_PORT);
    return ESP_OK;
}

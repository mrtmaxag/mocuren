#include "stt_ws.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_websocket_client.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "app_stats.h"

static const char *TAG = "stt_ws";

#define WS_CONNECTED_BIT BIT0
#define WS_FINAL_BIT     BIT1
#define WS_ERROR_BIT     BIT2
#define WS_STOPPED_BIT   BIT3

#define RING_SAMPLES        (STT_RING_BYTES / (int)sizeof(int16_t))
#define PRE_ROLL_SAMPLES    ((STT_PRE_ROLL_MS * AUDIO_SAMPLE_RATE_HZ) / 1000)
#define ONSET_GUARD_SAMPLES ((STT_ONSET_GUARD_MS * AUDIO_SAMPLE_RATE_HZ) / 1000)
#define MAX_UTT_SAMPLES     ((STT_MAX_UTTERANCE_MS * AUDIO_SAMPLE_RATE_HZ) / 1000)
#define MIN_SPEECH_SAMPLES  ((STT_MIN_SPEECH_MS * AUDIO_SAMPLE_RATE_HZ) / 1000)
#define END_SILENCE_SAMPLES ((STT_END_SILENCE_MS * AUDIO_SAMPLE_RATE_HZ) / 1000)
#define NO_SPEECH_SAMPLES   ((STT_NO_SPEECH_TIMEOUT_MS * AUDIO_SAMPLE_RATE_HZ) / 1000)
#define DROP_LIMIT_SAMPLES  ((STT_STREAM_DROP_LIMIT_MS * AUDIO_SAMPLE_RATE_HZ) / 1000)
#define CHUNK_SAMPLES       (STT_WS_CHUNK_BYTES / (int)sizeof(int16_t))

/* ------------------------------------------------------------------ */
/*  Storage                                                            */
/* ------------------------------------------------------------------ */

static bool s_enabled;

/* Single PSRAM stream buffer: one writer (wake task), one reader (upload
 * task). Audio is never held past the moment the socket frees up. */
static int16_t *s_ring;
static volatile uint32_t s_w; /* samples written (monotonic) */
static volatile uint32_t s_r; /* samples read (monotonic)   */

static volatile bool s_upload_active;
static volatile bool s_stop_requested;
typedef enum {
    END_NONE = 0,
    END_SILENCE,
    END_CAP,
    END_ABORT,
} stt_end_reason_t;
static volatile stt_end_reason_t s_end_reason;
static uint32_t s_session_start_r;
static volatile bool s_abort;
static volatile uint32_t s_end_w;      /* final sample of the session */
static uint32_t s_dropped_samples;     /* writer only, current session */

static SemaphoreHandle_t s_start_sem;  /* given at speech onset */
static StaticSemaphore_t s_start_sem_buf;
static SemaphoreHandle_t s_lock;       /* guards s_text / s_last_error */
static StaticSemaphore_t s_lock_buf;

/* Capture state: written by the wake task, read for the status page. */
static volatile stt_ws_state_t s_state;
static uint32_t s_trigger_w;
static uint32_t s_onset_w;
static uint32_t s_speech_samples;
static uint32_t s_silence_samples;

static volatile uint32_t s_utts;
static volatile uint32_t s_sent_bytes;
static volatile uint32_t s_errors;
static volatile uint32_t s_no_speech;
static char s_text[STT_TRANSCRIPT_MAX];
static char s_last_error[64];

/* One chunk staged from the ring before a send (4 KiB). */
static int16_t s_tx[CHUNK_SAMPLES];

/* WebSocket client. */
static esp_websocket_client_handle_t s_client;
static volatile bool s_client_running;
static volatile bool s_connected;
static volatile bool s_server_down;
static volatile bool s_half_open;
static volatile uint32_t s_conn_failures;
static volatile int64_t s_down_until_us;
static StaticEventGroup_t s_evt_buf;
static EventGroupHandle_t s_evt;
static char s_uri[192];
static char s_headers[192];
static char s_rx[1024];
static size_t s_rx_len;
static volatile bool s_got_final;

/* ------------------------------------------------------------------ */
/*  Small helpers                                                      */
/* ------------------------------------------------------------------ */

const char *stt_ws_state_name(stt_ws_state_t state)
{
    switch (state) {
    case STT_WS_DISABLED:  return "disabled";
    case STT_WS_IDLE:      return "idle";
    case STT_WS_ARMED:     return "capturing";
    case STT_WS_STREAMING: return "streaming";
    default:               return "?";
    }
}

static const char *end_reason_name(stt_end_reason_t reason)
{
    switch (reason) {
    case END_SILENCE: return "silence";
    case END_CAP:     return "cap";
    case END_ABORT:   return "abort";
    default:          return "none";
    }
}

static void set_text(const char *text)
{
    if (s_lock == NULL) {
        return;
    }
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(100)) != pdPASS) {
        return;
    }
    strncpy(s_text, text, sizeof(s_text) - 1);
    s_text[sizeof(s_text) - 1] = '\0';
    xSemaphoreGive(s_lock);
}

static void set_last_error(const char *msg)
{
    if (s_lock == NULL) {
        return;
    }
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(100)) != pdPASS) {
        return;
    }
    strncpy(s_last_error, msg, sizeof(s_last_error) - 1);
    s_last_error[sizeof(s_last_error) - 1] = '\0';
    xSemaphoreGive(s_lock);
}

/* ------------------------------------------------------------------ */
/*  Ring buffer                                                        */
/* ------------------------------------------------------------------ */

static void ring_store(uint32_t pos, const int16_t *pcm, size_t samples)
{
    size_t idx = pos % (uint32_t)RING_SAMPLES;
    size_t first = (size_t)RING_SAMPLES - idx;
    if (first > samples) {
        first = samples;
    }
    memcpy(&s_ring[idx], pcm, first * sizeof(int16_t));
    if (samples > first) {
        memcpy(&s_ring[0], pcm + first, (samples - first) * sizeof(int16_t));
    }
}

static void ring_copy(uint32_t pos, int16_t *dst, size_t samples)
{
    size_t idx = pos % (uint32_t)RING_SAMPLES;
    size_t first = (size_t)RING_SAMPLES - idx;
    if (first > samples) {
        first = samples;
    }
    memcpy(dst, &s_ring[idx], first * sizeof(int16_t));
    if (samples > first) {
        memcpy(dst + first, &s_ring[0], (samples - first) * sizeof(int16_t));
    }
}

/* History mode (idle/armed): no reader, older audio may be overwritten. */
static void ring_write_history(const int16_t *pcm, size_t samples)
{
    ring_store(s_w, pcm, samples);
    __sync_synchronize();
    s_w += (uint32_t)samples;
}

/* Streaming mode: never overwrite unread audio. Drop the new block if the
 * reader has fallen a whole ring behind. */
static void ring_write_stream(const int16_t *pcm, size_t samples)
{
    uint32_t w = s_w;
    uint32_t used = w - s_r;

    if (used + samples > (uint32_t)RING_SAMPLES) {
        s_dropped_samples += (uint32_t)samples;
        g_stats.stt_stream_drop += (uint32_t)samples;
        if (!s_abort && s_dropped_samples >= (uint32_t)DROP_LIMIT_SAMPLES) {
            s_abort = true;
            s_end_reason = END_ABORT;
            s_end_w = w;
            __sync_synchronize();
            s_stop_requested = true;
            ESP_LOGW(TAG, "stream overrun: %u ms dropped, aborting",
                     (unsigned)(s_dropped_samples * 1000u /
                                AUDIO_SAMPLE_RATE_HZ));
        }
        return;
    }

    ring_store(w, pcm, samples);
    __sync_synchronize();
    s_w = w + (uint32_t)samples;
}

/* ------------------------------------------------------------------ */
/*  JSON                                                               */
/* ------------------------------------------------------------------ */

static int hex4(const char *p)
{
    int v = 0;
    for (int i = 0; i < 4; i++) {
        char c = p[i];
        v <<= 4;
        if (c >= '0' && c <= '9') {
            v |= c - '0';
        } else if (c >= 'a' && c <= 'f') {
            v |= c - 'a' + 10;
        } else if (c >= 'A' && c <= 'F') {
            v |= c - 'A' + 10;
        } else {
            return -1;
        }
    }
    return v;
}

static size_t utf8_put(uint32_t cp, char *out)
{
    if (cp < 0x80) {
        out[0] = (char)cp;
        return 1;
    }
    if (cp < 0x800) {
        out[0] = (char)(0xC0 | (cp >> 6));
        out[1] = (char)(0x80 | (cp & 0x3F));
        return 2;
    }
    if (cp < 0x10000) {
        out[0] = (char)(0xE0 | (cp >> 12));
        out[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[2] = (char)(0x80 | (cp & 0x3F));
        return 3;
    }
    out[0] = (char)(0xF0 | (cp >> 18));
    out[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
    out[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
    out[3] = (char)(0x80 | (cp & 0x3F));
    return 4;
}

/* Copy the JSON string value of `key` into out (UTF-8, unescaped). */
static bool json_get_string(const char *json, const char *key, char *out,
                            size_t out_len)
{
    if (json == NULL || out == NULL || out_len == 0) {
        return false;
    }
    out[0] = '\0';

    char pat[24];
    int n = snprintf(pat, sizeof(pat), "\"%s\"", key);
    if (n < 0 || (size_t)n >= sizeof(pat)) {
        return false;
    }

    const char *p = strstr(json, pat);
    if (p == NULL) {
        return false;
    }
    p += strlen(pat);
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') {
        p++;
    }
    if (*p != ':') {
        return false;
    }
    p++;
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') {
        p++;
    }
    if (*p != '"') {
        return false;
    }
    p++;

    size_t o = 0;
    while (*p != '\0' && *p != '"') {
        char c = *p++;
        if (c == '\\') {
            char e = *p++;
            switch (e) {
            case '"':  c = '"';  break;
            case '\\': c = '\\'; break;
            case '/':  c = '/';  break;
            case 'b':  c = '\b'; break;
            case 'f':  c = '\f'; break;
            case 'n':  c = '\n'; break;
            case 'r':  c = '\r'; break;
            case 't':  c = '\t'; break;
            case 'u': {
                int v = hex4(p);
                if (v < 0) {
                    c = '?';
                    break;
                }
                p += 4;
                uint32_t cp = (uint32_t)v;
                if (cp >= 0xD800u && cp <= 0xDBFFu && p[0] == '\\' &&
                    p[1] == 'u') {
                    int lo = hex4(p + 2);
                    if (lo >= 0xDC00 && lo <= 0xDFFF) {
                        cp = 0x10000u + ((cp - 0xD800u) << 10) +
                             ((uint32_t)lo - 0xDC00u);
                        p += 6;
                    }
                }
                char tmp[4];
                size_t tn = utf8_put(cp, tmp);
                for (size_t k = 0; k < tn && o + 1 < out_len; k++) {
                    out[o++] = tmp[k];
                }
                continue;
            }
            default:
                c = e;
                break;
            }
        }
        if (o + 1 < out_len) {
            out[o++] = c;
        }
    }
    out[o] = '\0';
    return true;
}

/* ------------------------------------------------------------------ */
/*  WebSocket                                                          */
/* ------------------------------------------------------------------ */

static void handle_json(const char *json)
{
    char type[16];
    if (!json_get_string(json, "type", type, sizeof(type))) {
        return;
    }

    if (strcmp(type, "final") == 0) {
        char text[STT_TRANSCRIPT_MAX];
        if (!json_get_string(json, "text", text, sizeof(text))) {
            text[0] = '\0';
        }
        set_text(text);
        s_got_final = true;
        xEventGroupSetBits(s_evt, WS_FINAL_BIT);
        if (text[0] != '\0') {
            ESP_LOGI(TAG, "final: \"%s\"", text);
        } else {
            ESP_LOGW(TAG, "final: (empty transcript)");
        }
    } else if (strcmp(type, "partial") == 0) {
        char text[STT_TRANSCRIPT_MAX];
        if (json_get_string(json, "text", text, sizeof(text))) {
            ESP_LOGD(TAG, "partial: \"%s\"", text);
        }
    } else if (strcmp(type, "error") == 0) {
        char msg[64];
        if (!json_get_string(json, "message", msg, sizeof(msg))) {
            msg[0] = '\0';
        }
        set_last_error(msg[0] != '\0' ? msg : "server error");
        if (s_upload_active) {
            s_errors++;
            g_stats.stt_errors++;
        }
        xEventGroupSetBits(s_evt, WS_ERROR_BIT);
        ESP_LOGE(TAG, "server error: %s", msg);
    }
}

static void ws_event_handler(void *arg, esp_event_base_t event_base,
                             int32_t event_id, void *event_data)
{
    (void)arg;
    (void)event_base;

    esp_websocket_event_data_t *data =
        (esp_websocket_event_data_t *)event_data;

    switch (event_id) {
    case WEBSOCKET_EVENT_CONNECTED:
        s_connected = true;
        xEventGroupSetBits(s_evt, WS_CONNECTED_BIT);
        ESP_LOGI(TAG, "connected to server");
        break;

    case WEBSOCKET_EVENT_DISCONNECTED:
    case WEBSOCKET_EVENT_CLOSED:
        s_connected = false;
        xEventGroupClearBits(s_evt, WS_CONNECTED_BIT);
        /* The server closes right after "final"; a close without one means the
         * stream died, so wake the uploader instead of waiting for the timeout. */
        if (s_upload_active && !s_got_final) {
            s_errors++;
            g_stats.stt_errors++;
            set_last_error("connection closed during upload");
            xEventGroupSetBits(s_evt, WS_ERROR_BIT);
        }
        ESP_LOGD(TAG, "disconnected");
        break;

    case WEBSOCKET_EVENT_DATA:
        if (data != NULL && data->op_code == 0x1 && data->payload_len > 0) {
            size_t offset = (size_t)data->payload_offset;
            size_t len = (size_t)data->data_len;
            if (offset == 0) {
                s_rx_len = 0;
            }
            size_t room = sizeof(s_rx) - 1 - s_rx_len;
            if (len > room) {
                len = room;
            }
            if (len > 0) {
                memcpy(s_rx + s_rx_len, data->data_ptr, len);
                s_rx_len += len;
            }
            if (offset + (size_t)data->data_len >= (size_t)data->payload_len) {
                s_rx[s_rx_len] = '\0';
                handle_json(s_rx);
                s_rx_len = 0;
            }
        }
        break;

    case WEBSOCKET_EVENT_FINISH:
        s_client_running = false;
        s_connected = false;
        xEventGroupClearBits(s_evt, WS_CONNECTED_BIT);
        xEventGroupSetBits(s_evt, WS_STOPPED_BIT);
        ESP_LOGD(TAG, "client finished");
        break;

    case WEBSOCKET_EVENT_ERROR:
        s_connected = false;
        xEventGroupClearBits(s_evt, WS_CONNECTED_BIT);
        if (data != NULL) {
            ESP_LOGD(TAG, "error type=%d handshake=%d errno=%d",
                     (int)data->error_handle.error_type,
                     data->error_handle.esp_ws_handshake_status_code,
                     data->error_handle.esp_transport_sock_errno);
        }
        if (s_upload_active) {
            s_errors++;
            g_stats.stt_errors++;
            set_last_error("websocket error");
            xEventGroupSetBits(s_evt, WS_ERROR_BIT);
            ESP_LOGW(TAG, "error while uploading");
        }
        break;

    default:
        break;
    }
}

static void ws_stop_client(void)
{
    if (s_client_running) {
        (void)esp_websocket_client_stop(s_client);
        s_client_running = false;
    }
}

/* One full start/wait/stop cycle. Auto and close reconnect are disabled, so
 * every attempt is owned by this task and ends deterministically. */
static bool ws_connect_attempt(void)
{
    if (esp_websocket_client_is_connected(s_client)) {
        return true;
    }

    xEventGroupClearBits(s_evt, WS_CONNECTED_BIT | WS_ERROR_BIT |
                                    WS_STOPPED_BIT | WS_FINAL_BIT);
    s_connected = false;
    ws_stop_client();

    /* Mark running before start: the client task can connect and finish very
     * quickly, and its FINISH event must be allowed to clear this flag. */
    s_client_running = true;
    esp_err_t err = esp_websocket_client_start(s_client);
    if (err != ESP_OK) {
        /* A previous FINISH event can race with the library's state reset.
         * Stop/wait for it and try the start once more. */
        (void)esp_websocket_client_stop(s_client);
        s_client_running = false;
        s_client_running = true;
        err = esp_websocket_client_start(s_client);
        if (err != ESP_OK) {
            s_client_running = false;
            ESP_LOGW(TAG, "client start: %s", esp_err_to_name(err));
            return false;
        }
    }

    const EventBits_t bits = xEventGroupWaitBits(
        s_evt, WS_CONNECTED_BIT | WS_ERROR_BIT | WS_STOPPED_BIT,
        pdFALSE, pdFALSE, pdMS_TO_TICKS(STT_WS_CONNECT_TIMEOUT_MS));
    if ((bits & WS_CONNECTED_BIT) != 0 &&
        esp_websocket_client_is_connected(s_client)) {
        return true;
    }

    ws_stop_client();
    return false;
}

/* Circuit breaker: a session tries a bounded number of connects, then stops
 * STT networking and sets a cooldown. After the cooldown the next wake gets a
 * single half-open probe. A successful connect resets the breaker. */
static bool ws_ensure_connected(void)
{
    if (esp_websocket_client_is_connected(s_client)) {
        s_conn_failures = 0;
        s_server_down = false;
        s_half_open = false;
        return true;
    }
    if (s_server_down) {
        return false;
    }

    const uint32_t max_attempts =
        s_half_open ? 1u : (uint32_t)STT_WS_CONNECT_MAX_ATTEMPTS;
    for (uint32_t i = 0; i < max_attempts; i++) {
        if (i > 0) {
            vTaskDelay(pdMS_TO_TICKS(STT_WS_CONNECT_RETRY_MS));
        }
        if (ws_connect_attempt()) {
            s_conn_failures = 0;
            s_server_down = false;
            s_half_open = false;
            return true;
        }
        s_conn_failures++;
        ESP_LOGW(TAG, "connect attempt %u/%u failed",
                 (unsigned)(i + 1), (unsigned)max_attempts);
    }

    s_half_open = false;
    s_server_down = true;
    s_down_until_us = esp_timer_get_time() +
                      (int64_t)STT_WS_SERVER_COOLDOWN_MS * 1000;
    ESP_LOGW(TAG,
             "ASR server unreachable; STT requests paused for %d ms",
             STT_WS_SERVER_COOLDOWN_MS);
    return false;
}

static bool ws_send_text(const char *text)
{
    int len = (int)strlen(text);
    int sent = esp_websocket_client_send_text(s_client, text, len,
                                              pdMS_TO_TICKS(3000));
    if (sent != len) {
        ESP_LOGW(TAG, "text send: %d/%d", sent, len);
        return false;
    }
    return true;
}

static size_t build_start_json(char *buf, size_t cap)
{
    int n = snprintf(buf, cap, "{\"type\":\"start\"");
    if (n < 0 || (size_t)n >= cap) {
        return 0;
    }
    if (STT_WS_MODEL[0] != '\0') {
        int r = snprintf(buf + n, cap - (size_t)n, ",\"model\":\"%s\"",
                         STT_WS_MODEL);
        if (r < 0 || (size_t)r >= cap - (size_t)n) {
            return 0;
        }
        n += r;
    }
    if (STT_WS_LANGUAGE[0] != '\0') {
        int r = snprintf(buf + n, cap - (size_t)n, ",\"language\":\"%s\"",
                         STT_WS_LANGUAGE);
        if (r < 0 || (size_t)r >= cap - (size_t)n) {
            return 0;
        }
        n += r;
    }
    int r = snprintf(buf + n, cap - (size_t)n, ",\"pnc\":%s,\"itn\":%s}",
                     STT_WS_PNC ? "true" : "false",
                     STT_WS_ITN ? "true" : "false");
    if (r < 0 || (size_t)r >= cap - (size_t)n) {
        return 0;
    }
    n += r;
    return (size_t)n;
}

static void upload_failed(const char *why)
{
    s_errors++;
    g_stats.stt_errors++;
    set_last_error(why);
    ESP_LOGW(TAG, "upload failed: %s", why);
}

/* Send everything the capture produced, as it becomes available. */
static bool stream_pcm(bool *aborted)
{
    *aborted = false;

    for (;;) {
        if (s_abort) {
            *aborted = true;
            return false;
        }

        uint32_t w = s_w;
        uint32_t avail = w - s_r;

        if (s_stop_requested) {
            __sync_synchronize();
            uint32_t end = s_end_w;
            if ((int32_t)(s_r - end) >= 0) {
                return true;
            }
            if (avail > end - s_r) {
                avail = end - s_r;
            }
        }

        if (avail == 0) {
            if (s_stop_requested) {
                return true;
            }
            /* Audio arrives every 20 ms; poll without blocking the socket. */
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }

        size_t n = (avail > (uint32_t)CHUNK_SAMPLES) ? (size_t)CHUNK_SAMPLES
                                                    : (size_t)avail;
        ring_copy(s_r, s_tx, n);
        int sent = esp_websocket_client_send_bin(
            s_client, (const char *)s_tx, (int)(n * sizeof(int16_t)),
            pdMS_TO_TICKS(5000));
        if (sent != (int)(n * sizeof(int16_t))) {
            ESP_LOGW(TAG, "pcm send: %d/%u", sent,
                     (unsigned)(n * sizeof(int16_t)));
            return false;
        }
        s_r += (uint32_t)n;
        s_sent_bytes += (uint32_t)(n * sizeof(int16_t));
        g_stats.stt_sent_bytes += (uint32_t)(n * sizeof(int16_t));
    }
}

static void run_session(void)
{
    s_got_final = false;
    xEventGroupClearBits(s_evt, WS_FINAL_BIT | WS_ERROR_BIT);
    if (!ws_ensure_connected()) {
        upload_failed("server not reachable");
        return;
    }

    char start[192];
    if (build_start_json(start, sizeof(start)) == 0 || !ws_send_text(start)) {
        upload_failed("start frame");
        return;
    }

    ESP_LOGI(TAG, "session open, streaming live audio");

    bool aborted = false;
    if (!stream_pcm(&aborted) && !aborted) {
        upload_failed("pcm stream");
        return;
    }

    if (!ws_send_text("{\"type\":\"stop\"}")) {
        upload_failed("stop frame");
        return;
    }

    EventBits_t bits = xEventGroupWaitBits(
        s_evt, WS_FINAL_BIT | WS_ERROR_BIT, pdTRUE, pdFALSE,
        pdMS_TO_TICKS(STT_WS_FINAL_TIMEOUT_MS));

    uint32_t sent_samples = s_r - s_session_start_r;
    ESP_LOGI(TAG, "session done: %.2f s, %u B, end=%s, drops=%u",
             (double)sent_samples / (double)AUDIO_SAMPLE_RATE_HZ,
             (unsigned)(sent_samples * sizeof(int16_t)),
             end_reason_name(s_end_reason), (unsigned)s_dropped_samples);

    if (aborted) {
        /* The server still finalizes the audio it received, but the stream
         * had a hole: do not present it as the command's transcript. */
        set_text("");
        upload_failed("stream overrun");
        return;
    }
    if ((bits & WS_FINAL_BIT) != 0) {
        s_utts++;
        g_stats.stt_utts++;
    } else if ((bits & WS_ERROR_BIT) != 0) {
        upload_failed("server reported an error");
    } else {
        upload_failed("final timeout");
    }
}

static void stt_ws_task(void *arg)
{
    (void)arg;

    for (;;) {
        if (xSemaphoreTake(s_start_sem, portMAX_DELAY) != pdPASS) {
            continue;
        }
        run_session();
        s_upload_active = false;
    }
}

/* ------------------------------------------------------------------ */
/*  Capture / VAD                                                      */
/* ------------------------------------------------------------------ */

static uint32_t frame_peak(const int16_t *pcm, size_t samples)
{
    uint32_t peak = 0;
    for (size_t i = 0; i < samples; i++) {
        int32_t v = pcm[i];
        uint32_t a = (v < 0) ? (uint32_t)(-v) : (uint32_t)v;
        if (a > peak) {
            peak = a;
        }
    }
    return peak;
}

static void start_session(size_t onset_samples, uint32_t onset_peak)
{
    s_onset_w = s_w - (uint32_t)onset_samples;
    s_r = (s_onset_w > (uint32_t)PRE_ROLL_SAMPLES)
              ? (s_onset_w - (uint32_t)PRE_ROLL_SAMPLES)
              : 0;
    s_session_start_r = s_r;
    s_end_w = 0;
    s_stop_requested = false;
    s_abort = false;
    s_end_reason = END_NONE;
    s_dropped_samples = 0;
    s_upload_active = true;
    s_state = STT_WS_STREAMING;
    xSemaphoreGive(s_start_sem);
    ESP_LOGI(TAG, "speech: streaming (pre-roll %d ms, onset peak %u)",
             STT_PRE_ROLL_MS, (unsigned)onset_peak);
}

void stt_ws_notify_wake(void)
{
    if (!s_enabled) {
        return;
    }
    if (s_state != STT_WS_IDLE || s_upload_active) {
        ESP_LOGW(TAG, "wake ignored (%s)", stt_ws_state_name(s_state));
        return;
    }
    if (s_server_down) {
        const int64_t now = esp_timer_get_time();
        if (now < s_down_until_us) {
            ESP_LOGW(TAG, "wake ignored: ASR server down, %lld ms left",
                     (long long)((s_down_until_us - now) / 1000));
            return;
        }
        s_server_down = false;
        s_half_open = true;
        ESP_LOGI(TAG, "ASR cooldown expired; one probe on this wake");
    }

    s_trigger_w = s_w;
    s_speech_samples = 0;
    s_silence_samples = 0;
    s_state = STT_WS_ARMED;
    ESP_LOGI(TAG, "wake: waiting for speech");
}

void stt_ws_on_audio(const int16_t *pcm, size_t samples)
{
    if (!s_enabled || pcm == NULL || samples == 0) {
        return;
    }

    /* The upload task cleared s_upload_active: reap the finished session. */
    if (s_state == STT_WS_STREAMING && !s_upload_active) {
        s_state = STT_WS_IDLE;
        s_stop_requested = false;
        s_abort = false;
        s_dropped_samples = 0;
    }

    if (s_state == STT_WS_STREAMING && !s_stop_requested) {
        ring_write_stream(pcm, samples);
    } else if (s_state == STT_WS_STREAMING) {
        /* Capture ended; keep the ring frozen until the uploader is done. */
    } else {
        ring_write_history(pcm, samples);
    }

    if (s_state == STT_WS_ARMED) {
        /* Ignore the tail of the wake word itself. */
        if (s_w - s_trigger_w < (uint32_t)ONSET_GUARD_SAMPLES) {
            return;
        }
        uint32_t peak = frame_peak(pcm, samples);
        if (peak >= STT_VAD_PEAK_MIN) {
            s_speech_samples = (uint32_t)samples;
            s_silence_samples = 0;
            start_session(samples, peak);
        } else if (s_w - s_trigger_w >= (uint32_t)NO_SPEECH_SAMPLES) {
            s_state = STT_WS_IDLE;
            s_no_speech++;
            g_stats.stt_no_speech++;
            ESP_LOGW(TAG, "no speech within %d ms after wake, discarded",
                     STT_NO_SPEECH_TIMEOUT_MS);
        }
        return;
    }

    if (s_state == STT_WS_STREAMING && !s_stop_requested) {
        uint32_t peak = frame_peak(pcm, samples);
        if (peak >= STT_VAD_PEAK_MIN) {
            s_speech_samples += (uint32_t)samples;
            s_silence_samples = 0;
        } else if (s_speech_samples > 0) {
            s_silence_samples += (uint32_t)samples;
        }

        if (s_silence_samples >= (uint32_t)END_SILENCE_SAMPLES) {
            if (s_speech_samples < (uint32_t)MIN_SPEECH_SAMPLES) {
                ESP_LOGW(TAG, "short utterance (%u ms speech)",
                         (unsigned)(s_speech_samples * 1000u /
                                    AUDIO_SAMPLE_RATE_HZ));
            }
            s_end_reason = END_SILENCE;
            s_end_w = s_w;
            __sync_synchronize();
            s_stop_requested = true;
        } else if (s_w - s_onset_w >= (uint32_t)MAX_UTT_SAMPLES) {
            s_end_reason = END_CAP;
            s_end_w = s_w;
            __sync_synchronize();
            s_stop_requested = true;
        }
    }
}

void stt_ws_get_status(stt_ws_status_t *out)
{
    if (out == NULL) {
        return;
    }
    memset(out, 0, sizeof(*out));
    out->enabled = s_enabled;
    out->connected = s_connected;
    out->state = s_state;
    out->utterances = s_utts;
    out->sent_bytes = s_sent_bytes;
    out->errors = s_errors;
    out->no_speech = s_no_speech;
    out->stream_drops = g_stats.stt_stream_drop;
    out->server_down = s_server_down;
    out->connect_failures = s_conn_failures;

    if (s_lock != NULL &&
        xSemaphoreTake(s_lock, pdMS_TO_TICKS(50)) == pdPASS) {
        memcpy(out->text, s_text, sizeof(out->text));
        memcpy(out->last_error, s_last_error, sizeof(out->last_error));
        xSemaphoreGive(s_lock);
    }
}

stt_ws_state_t stt_ws_get_state(void)
{
    return s_state;
}

bool stt_ws_is_enabled(void)
{
    return s_enabled;
}

esp_err_t stt_ws_init(void)
{
    s_lock = xSemaphoreCreateMutexStatic(&s_lock_buf);
    s_start_sem = xSemaphoreCreateBinaryStatic(&s_start_sem_buf);
    s_evt = xEventGroupCreateStatic(&s_evt_buf);
    if (s_lock == NULL || s_start_sem == NULL || s_evt == NULL) {
        return ESP_ERR_NO_MEM;
    }

    s_state = STT_WS_IDLE;

    if (STT_WS_HOST[0] == '\0') {
        s_state = STT_WS_DISABLED;
        ESP_LOGI(TAG, "disabled: set STT_WS_HOST in include/stt_config.h");
        return ESP_OK;
    }

    s_ring = (int16_t *)heap_caps_malloc(STT_RING_BYTES,
                                         MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (s_ring == NULL) {
        ESP_LOGE(TAG, "PSRAM allocation failed (%d KiB ring)",
                 STT_RING_BYTES / 1024);
        s_state = STT_WS_DISABLED;
        return ESP_ERR_NO_MEM;
    }

    (void)snprintf(s_uri, sizeof(s_uri), "ws://%s:%d%s", STT_WS_HOST,
                   STT_WS_PORT, STT_WS_PATH);

    esp_websocket_client_config_t cfg = {0};
    cfg.uri = s_uri;
    /* Retry policy is owned by ws_ensure_connected(): no background socket
     * activity between utterances, and no reconnect after the server closes
     * a finished session. */
    cfg.disable_auto_reconnect = true;
    cfg.enable_close_reconnect = false;
    cfg.network_timeout_ms = STT_WS_CONNECT_TIMEOUT_MS;
    cfg.buffer_size = STT_WS_CHUNK_BYTES;
    cfg.task_stack = 4096;
    cfg.task_prio = 4;
    cfg.task_core_id_set = true;
    cfg.task_core_id = 0;

    if (STT_WS_TOKEN[0] != '\0') {
        (void)snprintf(s_headers, sizeof(s_headers),
                       "Authorization: Bearer %s\r\n", STT_WS_TOKEN);
        cfg.headers = s_headers;
    }

    s_client = esp_websocket_client_init(&cfg);
    if (s_client == NULL) {
        ESP_LOGE(TAG, "esp_websocket_client_init failed");
        s_state = STT_WS_DISABLED;
        return ESP_FAIL;
    }

    esp_err_t err = esp_websocket_register_events(
        s_client, WEBSOCKET_EVENT_ANY, ws_event_handler, NULL);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "event registration: %s", esp_err_to_name(err));
        (void)esp_websocket_client_destroy(s_client);
        s_client = NULL;
        s_state = STT_WS_DISABLED;
        return err;
    }

    BaseType_t ok = xTaskCreatePinnedToCore(stt_ws_task, "stt_ws",
                                            STT_WS_TASK_STACK, NULL,
                                            STT_WS_TASK_PRIO, NULL,
                                            STT_WS_TASK_CORE);
    if (ok != pdPASS) {
        ESP_LOGE(TAG, "upload task create failed");
        (void)esp_websocket_client_destroy(s_client);
        s_client = NULL;
        s_state = STT_WS_DISABLED;
        return ESP_ERR_NO_MEM;
    }

    s_enabled = true;
    ESP_LOGI(TAG, "server %s, language \"%s\", pnc=%d itn=%d",
             s_uri, STT_WS_LANGUAGE, STT_WS_PNC, STT_WS_ITN);
    ESP_LOGI(TAG, "stream ring %u bytes (%.1f s), drop limit %d ms",
             (unsigned)STT_RING_BYTES,
             (double)STT_RING_BYTES /
                 (double)(AUDIO_SAMPLE_RATE_HZ * (int)sizeof(int16_t)),
             STT_STREAM_DROP_LIMIT_MS);
    return ESP_OK;
}

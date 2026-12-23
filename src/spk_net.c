#include "spk_net.h"

#include "speaker_config.h"

#if SPK_ENABLE

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "esp_http_client.h"
#include "esp_log.h"
#include "nvs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"
#include "sys/select.h"

#include "app_config.h"
#include "app_stats.h"
#include "speaker.h"

static const char *TAG = "spk_net";

#define NET_CMD_QUEUE_DEPTH 4
#define RTP_MAX_PACKET      1500
#define RTP_HEADER_BYTES    12
#define RTP_MAX_SAMPLES     (RTP_MAX_PACKET / 2)

/* A sequence jump larger than this is treated as a new sender session rather
 * than a burst of lost packets. */
#define RTP_LOST_RESYNC_LIMIT 1000u

/* One 20 ms block per HTTP read, matching the speaker chunk size. */
#define HTTP_READ_SAMPLES AUDIO_SAMPLES_PER_FRAME
#define HTTP_READ_BYTES   (HTTP_READ_SAMPLES * (int)sizeof(int16_t))
#define HTTP_WAV_MAX_HEADER_BYTES (64u * 1024u)
#define HTTP_WAV_DATA_UNKNOWN     0xFFFFFFFFu
#define HTTP_READ_TIMEOUTS_MAX    5u
#define HTTP_FINISH_TIMEOUT_MS    5000u

typedef enum {
    HTTP_RD_DATA = 0,
    HTTP_RD_EOF,
    HTTP_RD_TIMEOUT,
    HTTP_RD_ERROR,
} http_rd_t;

typedef struct {
    uint64_t data_offset;   /* file offset of the first PCM byte */
    uint64_t data_size;     /* PCM bytes in the data chunk */
    bool data_size_known;   /* false for the 0xFFFFFFFF streaming marker */
} http_wav_t;

typedef enum {
    HTTP_OPEN_WHOLE = 0,   /* 200, WAV header parsed */
    HTTP_OPEN_RESUMED,     /* 206, continuing at the requested offset */
    HTTP_OPEN_RESTART,     /* Range ignored: 200, header parsed from 0 */
    HTTP_OPEN_RANGE_REJECT,/* 416, offset not satisfiable */
    HTTP_OPEN_FAIL,
} http_open_t;

typedef enum {
    NET_CMD_PLAY = 1,
    NET_CMD_STOP,
} net_cmd_t;

typedef struct {
    uint8_t cmd;
    uint8_t src;
    char url[SPK_NET_URL_MAX];
} net_msg_t;

typedef enum {
    WAIT_TIMEOUT = 0,
    WAIT_STOP,
    WAIT_PLAY,
} wait_result_t;

static StaticQueue_t s_q_struct;
static uint8_t s_q_storage[NET_CMD_QUEUE_DEPTH * sizeof(net_msg_t)]
    __attribute__((aligned(4)));
static QueueHandle_t s_q;

static bool s_started;
static volatile spk_src_t s_source;

/* Runtime network configuration. The control task writes it and the net task
 * reads a snapshot under s_cfg_lock when it opens a source. */
static char s_cfg_url[SPK_NET_URL_MAX] = SPK_DEFAULT_URL;
static char s_cfg_base[SPK_NET_URL_MAX] = SPK_DEFAULT_BASE_URL;
static char s_cfg_group[16] = SPK_RTP_GROUP;
static uint16_t s_cfg_port = (uint16_t)SPK_RTP_PORT;
static portMUX_TYPE s_cfg_lock = portMUX_INITIALIZER_UNLOCKED;
static bool s_cfg_loaded;

/* Task-private state for source switching. The net task is a singleton, so
 * the active URL and the next queued play command can live here instead of
 * on the stack (keeps every stack frame well below 256 bytes). */
static net_msg_t s_next_msg;
static char s_active_url[SPK_NET_URL_MAX];

/* Task-private buffers: no heap, no large stack frames. RTP and HTTP never
 * run at the same time. */
static uint8_t s_rx[RTP_MAX_PACKET];
static int16_t s_pcm[RTP_MAX_SAMPLES];
static uint8_t s_http_buf[HTTP_READ_BYTES];
static int16_t s_http_pcm[HTTP_READ_SAMPLES];

/* speaker_stream_start() refuses while the task is still draining the previous
 * stream (wait/stream); give it a few 20 ms chunks to go idle. */
static esp_err_t arm_speaker_stream(void)
{
    for (int attempt = 0; attempt < 40; attempt++) {
        const esp_err_t err = speaker_stream_start();
        if (err == ESP_OK) {
            return ESP_OK;
        }
        if (err != ESP_ERR_INVALID_STATE) {
            return err;
        }
        vTaskDelay(pdMS_TO_TICKS(5));
    }
    return ESP_ERR_INVALID_STATE;
}

/* Wait for a command, or time out. A STOP returns WAIT_STOP; a PLAY copies
 * the whole message (source + URL) into *play and returns WAIT_PLAY. Called
 * only from the net task, which owns the command queue. */
static wait_result_t wait_command(uint32_t timeout_ms, net_msg_t *play)
{
    const TickType_t start = xTaskGetTickCount();
    const TickType_t timeout_ticks = pdMS_TO_TICKS(timeout_ms);

    for (;;) {
        const TickType_t elapsed = xTaskGetTickCount() - start;
        const TickType_t remain =
            (elapsed < timeout_ticks) ? (timeout_ticks - elapsed) : 0;

        net_msg_t msg;
        if (xQueueReceive(s_q, &msg, remain) == pdPASS) {
            if (msg.cmd == NET_CMD_PLAY) {
                if (play != NULL) {
                    *play = msg;
                }
                return WAIT_PLAY;
            }
            if (msg.cmd == NET_CMD_STOP) {
                return WAIT_STOP;
            }
        }

        if ((xTaskGetTickCount() - start) >= timeout_ticks) {
            return WAIT_TIMEOUT;
        }
    }
}

static void cfg_copy_str(char *dst, size_t dst_len, const char *src)
{
    if (dst_len == 0) {
        return;
    }
    size_t n = strlen(src);
    if (n >= dst_len) {
        n = dst_len - 1;
    }
    memcpy(dst, src, n);
    dst[n] = '\0';
}

/* Plain http:// only, bounded, and free of characters that would need JSON
 * escaping in /speaker.json. */
static esp_err_t url_check(const char *url)
{
    if (url == NULL || url[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }
    const size_t len = strlen(url);
    if (len >= SPK_NET_URL_MAX) {
        return ESP_ERR_INVALID_ARG;
    }
    if (strncmp(url, "http://", 7) != 0) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    for (size_t i = 0; i < len; i++) {
        const unsigned char c = (unsigned char)url[i];
        if (c < 0x20u || c == '"' || c == '\\') {
            return ESP_ERR_INVALID_ARG;
        }
    }
    return ESP_OK;
}

static bool group_valid(const char *group)
{
    if (group == NULL || group[0] == '\0' || strlen(group) >= 16u) {
        return false;
    }
    uint32_t addr;
    if (inet_aton(group, &addr) != 1) {
        return false;
    }
    const uint32_t first = ntohl(addr) >> 24;
    return first >= 224u && first <= 239u;
}

/* Validate a server base URL and normalize it to a directory prefix: plain
 * http://, no query/fragment, and a trailing '/'. */
static esp_err_t base_normalize(const char *base, char *out, size_t out_len)
{
    if (base == NULL || base[0] == '\0' || out == NULL || out_len < 2) {
        return ESP_ERR_INVALID_ARG;
    }
    const size_t len = strlen(base);
    if (len >= out_len) {
        return ESP_ERR_INVALID_ARG;
    }
    if (strncmp(base, "http://", 7) != 0) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    for (size_t i = 0; i < len; i++) {
        const unsigned char c = (unsigned char)base[i];
        if (c <= 0x20u || c == 0x7fu || c == '"' || c == '\\' ||
            c == '?' || c == '#') {
            return ESP_ERR_INVALID_ARG;
        }
    }
    const bool has_slash = (base[len - 1] == '/');
    if (len + (has_slash ? 0u : 1u) >= out_len) {
        return ESP_ERR_INVALID_ARG;
    }
    if (out != base) {
        memcpy(out, base, len);
    }
    if (!has_slash) {
        out[len] = '/';
        out[len + 1] = '\0';
    } else {
        out[len] = '\0';
    }
    return ESP_OK;
}

static void save_nvs_str(const char *key, const char *value)
{
    nvs_handle_t h;
    if (nvs_open(SPK_NVS_NAMESPACE, NVS_READWRITE, &h) != ESP_OK) {
        ESP_LOGW(TAG, "nvs open failed, %s not saved", key);
        return;
    }
    esp_err_t err = nvs_set_str(h, key, value);
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "nvs save %s: %s", key, esp_err_to_name(err));
    }
}

static void save_nvs_u16(const char *key, uint16_t value)
{
    nvs_handle_t h;
    if (nvs_open(SPK_NVS_NAMESPACE, NVS_READWRITE, &h) != ESP_OK) {
        ESP_LOGW(TAG, "nvs open failed, %s not saved", key);
        return;
    }
    esp_err_t err = nvs_set_u16(h, key, value);
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "nvs save %s: %s", key, esp_err_to_name(err));
    }
}

static void load_config(void)
{
    if (s_cfg_url[0] != '\0' && url_check(s_cfg_url) != ESP_OK) {
        ESP_LOGW(TAG, "invalid SPK_DEFAULT_URL, ignoring");
        s_cfg_url[0] = '\0';
    }
    if (s_cfg_base[0] != '\0') {
        if (base_normalize(s_cfg_base, s_cfg_base,
                           sizeof(s_cfg_base)) != ESP_OK) {
            ESP_LOGW(TAG, "invalid SPK_DEFAULT_BASE_URL, ignoring");
            s_cfg_base[0] = '\0';
        }
    }
    if (!group_valid(s_cfg_group)) {
        ESP_LOGW(TAG, "invalid SPK_RTP_GROUP '%s'", s_cfg_group);
    }
    if (s_cfg_port == 0) {
        s_cfg_port = 5004;
    }

    nvs_handle_t h;
    if (nvs_open(SPK_NVS_NAMESPACE, NVS_READONLY, &h) != ESP_OK) {
        return;
    }

    char buf[SPK_NET_URL_MAX];
    size_t len = sizeof(buf);
    if (nvs_get_str(h, "url", buf, &len) == ESP_OK &&
        url_check(buf) == ESP_OK) {
        cfg_copy_str(s_cfg_url, sizeof(s_cfg_url), buf);
    }

    len = sizeof(buf);
    if (nvs_get_str(h, "base", buf, &len) == ESP_OK &&
        base_normalize(buf, buf, sizeof(buf)) == ESP_OK) {
        cfg_copy_str(s_cfg_base, sizeof(s_cfg_base), buf);
    }

    char group[16];
    len = sizeof(group);
    if (nvs_get_str(h, "grp", group, &len) == ESP_OK && group_valid(group)) {
        cfg_copy_str(s_cfg_group, sizeof(s_cfg_group), group);
    }

    uint16_t port;
    if (nvs_get_u16(h, "port", &port) == ESP_OK && port != 0) {
        s_cfg_port = port;
    }
    nvs_close(h);
}

/* Apply a URL that has already passed url_check(), and persist it. */
static void set_url_runtime(const char *url)
{
    bool changed;
    portENTER_CRITICAL(&s_cfg_lock);
    changed = (strcmp(s_cfg_url, url) != 0);
    if (changed) {
        cfg_copy_str(s_cfg_url, sizeof(s_cfg_url), url);
    }
    portEXIT_CRITICAL(&s_cfg_lock);
    if (changed) {
        save_nvs_str("url", url);
    }
}

static void set_base_runtime(const char *base)
{
    bool changed;
    portENTER_CRITICAL(&s_cfg_lock);
    changed = (strcmp(s_cfg_base, base) != 0);
    if (changed) {
        cfg_copy_str(s_cfg_base, sizeof(s_cfg_base), base);
    }
    portEXIT_CRITICAL(&s_cfg_lock);
    if (changed) {
        save_nvs_str("base", base);
    }
}

/* ------------------------------------------------------------------ */
/*  RTP/UDP receiver                                                   */
/* ------------------------------------------------------------------ */

static int rtp_open(const char *group, uint16_t port)
{
    const int fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (fd < 0) {
        ESP_LOGE(TAG, "socket: errno %d", errno);
        return -1;
    }

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(port);
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        ESP_LOGE(TAG, "bind :%u: errno %d", (unsigned)port, errno);
        close(fd);
        return -1;
    }

    /* Join the multicast group the firmware's own sender uses. Unicast to the
     * same port keeps working even if the join fails (AP blocks multicast). */
    struct ip_mreq mreq;
    memset(&mreq, 0, sizeof(mreq));
    if (inet_aton(group, &mreq.imr_multiaddr.s_addr) != 1) {
        ESP_LOGE(TAG, "bad multicast group '%s'", group);
    } else {
        mreq.imr_interface.s_addr = htonl(INADDR_ANY);
        if (setsockopt(fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq,
                       sizeof(mreq)) < 0) {
            ESP_LOGW(TAG,
                     "multicast join %s failed: errno %d "
                     "(unicast on :%u still works)",
                     group, errno, (unsigned)port);
        }
    }

    /* Non-blocking + select: SO_RCVTIMEO requires CONFIG_LWIP_SO_RCVTIMEO,
     * which this build does not enable. */
    const int flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0) {
        (void)fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    }
    return fd;
}

static bool rtp_wait_readable(int fd)
{
    fd_set set;
    FD_ZERO(&set);
    FD_SET(fd, &set);

    struct timeval tv = {
        .tv_sec = 0,
        .tv_usec = SPK_RTP_RECV_TIMEOUT_MS * 1000,
    };
    const int rc = select(fd + 1, &set, NULL, NULL, &tv);
    return rc > 0 && FD_ISSET(fd, &set);
}

/* RTP receiver loop. Returns true with *next filled when a /speaker/play
 * arrived while running (the task switches sources), false on stop/error. */
static bool rtp_run(net_msg_t *next)
{
    char group[16];
    uint16_t port;
    portENTER_CRITICAL(&s_cfg_lock);
    memcpy(group, s_cfg_group, sizeof(group));
    port = s_cfg_port;
    portEXIT_CRITICAL(&s_cfg_lock);

    const int fd = rtp_open(group, port);
    if (fd < 0) {
        g_stats.spk_net_errors++;
        return false;
    }
    if (arm_speaker_stream() != ESP_OK) {
        ESP_LOGE(TAG, "speaker stream arm failed");
        g_stats.spk_net_errors++;
        close(fd);
        return false;
    }

    s_source = SPK_SRC_RTP;
    ESP_LOGI(TAG, "RTP receiver: %s:%u, payload type %d",
             group, (unsigned)port, RTP_PAYLOAD_TYPE);

    bool synced = false;
    bool pt_logged = false;
    uint16_t last_seq = 0;
    uint32_t last_ssrc = 0;
    bool has_next = false;

    for (;;) {
        const wait_result_t wr = wait_command(0, next);
        if (wr == WAIT_STOP) {
            break;
        }
        if (wr == WAIT_PLAY) {
            has_next = true;
            break;
        }

        if (!rtp_wait_readable(fd)) {
            continue;
        }

        struct sockaddr_in from;
        socklen_t from_len = sizeof(from);
        const int n = recvfrom(fd, s_rx, sizeof(s_rx), 0,
                               (struct sockaddr *)&from, &from_len);
        if (n < 0) {
            if (errno != EAGAIN && errno != EWOULDBLOCK) {
                g_stats.spk_net_errors++;
            }
            continue;
        }
        if (n < RTP_HEADER_BYTES || (s_rx[0] >> 6) != 2) {
            continue;
        }

        const uint8_t pt = s_rx[1] & 0x7Fu;
        if (pt != RTP_PAYLOAD_TYPE) {
            if (!pt_logged) {
                ESP_LOGW(TAG, "ignoring RTP payload type %u (expected %d)",
                         (unsigned)pt, RTP_PAYLOAD_TYPE);
                pt_logged = true;
            }
            continue;
        }

        const bool marker = (s_rx[1] & 0x80u) != 0;
        const uint16_t seq = (uint16_t)(((uint16_t)s_rx[2] << 8) | s_rx[3]);
        const uint32_t ssrc = ((uint32_t)s_rx[8] << 24) |
                              ((uint32_t)s_rx[9] << 16) |
                              ((uint32_t)s_rx[10] << 8) | s_rx[11];

        /* 12-byte fixed header + CSRC list + optional extension header. */
        size_t hdr = RTP_HEADER_BYTES + 4u * (size_t)(s_rx[0] & 0x0Fu);
        if ((s_rx[0] & 0x10u) != 0) {
            if ((size_t)n < hdr + 4u) {
                continue;
            }
            const size_t words = ((size_t)s_rx[hdr + 2] << 8) | s_rx[hdr + 3];
            hdr += 4u + 4u * words;
        }
        if ((size_t)n <= hdr) {
            continue;
        }
        const size_t payload = (size_t)n - hdr;
        if ((payload & 1u) != 0u) {
            continue;
        }
        const size_t samples = payload / 2u;
        if (samples > RTP_MAX_SAMPLES) {
            continue;
        }

        bool resync = false;
        if (!synced) {
            synced = true;
            last_seq = seq;
            last_ssrc = ssrc;
        } else if (ssrc != last_ssrc) {
            /* New sender (or a restarted one): drop the old backlog. */
            resync = true;
            last_ssrc = ssrc;
            last_seq = seq;
        } else {
            const uint16_t diff = (uint16_t)(seq - last_seq);
            if (diff == 0) {
                continue; /* duplicate packet: do not push twice */
            }
            if (marker || diff > RTP_LOST_RESYNC_LIMIT) {
                resync = true;
            } else {
                g_stats.spk_rtp_lost += (uint32_t)(diff - 1u);
            }
            last_seq = seq;
        }

        if (resync) {
            g_stats.spk_rtp_resync++;
            speaker_stream_resync();
        }

        /* RTP L16 is big-endian; the speaker path is native s16. */
        const uint8_t *p = &s_rx[hdr];
        for (size_t i = 0; i < samples; i++) {
            s_pcm[i] = (int16_t)(((uint16_t)p[2u * i] << 8) | p[2u * i + 1u]);
        }

        g_stats.spk_rtp_pkts++;
        (void)speaker_push_pcm(s_pcm, samples);
    }

    ESP_LOGI(TAG, "RTP receiver stopped");
    speaker_stream_stop();
    s_source = SPK_SRC_NONE;
    close(fd);
    return has_next;
}

/* ------------------------------------------------------------------ */
/*  HTTP WAV client                                                    */
/* ------------------------------------------------------------------ */

static uint16_t rd16(const uint8_t *p)
{
    return (uint16_t)(p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* Read exactly n bytes from the HTTP body, or fail (EOF/timeout/error). */
static bool http_read_exact(esp_http_client_handle_t client, uint8_t *dst,
                            size_t n)
{
    size_t got = 0;
    while (got < n) {
        const int r = esp_http_client_read(client, (char *)dst + got,
                                           (int)(n - got));
        if (r <= 0) {
            return false;
        }
        got += (size_t)r;
    }
    return true;
}

/* Read up to `want` bytes once and classify the result. A timeout leaves the
 * connection alive; a zero return is a clean end of the response body. */
static http_rd_t http_read_some(esp_http_client_handle_t client, uint8_t *dst,
                                size_t want, size_t *got)
{
    *got = 0;
    const int r = esp_http_client_read(client, (char *)dst, (int)want);
    if (r > 0) {
        *got = (size_t)r;
        return HTTP_RD_DATA;
    }
    if (r == -ESP_ERR_HTTP_EAGAIN) {
        return HTTP_RD_TIMEOUT;
    }
    if (r == 0) {
        return esp_http_client_is_complete_data_received(client)
                   ? HTTP_RD_EOF
                   : HTTP_RD_ERROR;
    }
    return HTTP_RD_ERROR;
}

static bool http_skip(esp_http_client_handle_t client, size_t n)
{
    while (n > 0) {
        const size_t chunk =
            (n < sizeof(s_http_buf)) ? n : sizeof(s_http_buf);
        if (!http_read_exact(client, s_http_buf, chunk)) {
            return false;
        }
        n -= chunk;
    }
    return true;
}

/* Consume the RIFF/WAVE header and stop at the first byte of the `data`
 * payload. Only 16 kHz mono 16-bit PCM is accepted. */
static bool wav_parse_header(esp_http_client_handle_t client, http_wav_t *wav)
{
    uint8_t riff[12];
    if (!http_read_exact(client, riff, sizeof(riff))) {
        return false;
    }
    if (memcmp(riff, "RIFF", 4) != 0 || memcmp(riff + 8, "WAVE", 4) != 0) {
        ESP_LOGW(TAG, "WAV: not a RIFF/WAVE stream");
        return false;
    }

    size_t consumed = sizeof(riff);
    bool have_fmt = false;

    for (;;) {
        uint8_t ch[8];
        if (!http_read_exact(client, ch, sizeof(ch))) {
            return false;
        }
        consumed += sizeof(ch);
        const uint32_t size = rd32(ch + 4);

        if (memcmp(ch, "data", 4) == 0) {
            if (!have_fmt) {
                ESP_LOGW(TAG, "WAV: data chunk before fmt");
                return false;
            }
            wav->data_offset = (uint64_t)consumed;
            wav->data_size = (uint64_t)size;
            wav->data_size_known = (size != HTTP_WAV_DATA_UNKNOWN);
            return true;
        }

        /* Everything before `data` is bounded so a bogus chunk size cannot
         * make the receiver spin. */
        if ((size_t)size > HTTP_WAV_MAX_HEADER_BYTES ||
            consumed + (size_t)size > HTTP_WAV_MAX_HEADER_BYTES) {
            ESP_LOGW(TAG, "WAV: header too large (chunk size %" PRIu32 ")",
                     size);
            return false;
        }

        if (memcmp(ch, "fmt ", 4) == 0) {
            if (size < 16u) {
                ESP_LOGW(TAG, "WAV: fmt chunk too short");
                return false;
            }
            const size_t want = (size < 40u) ? (size_t)size : 40u;
            uint8_t fmt[40];
            if (!http_read_exact(client, fmt, want)) {
                return false;
            }
            consumed += want;
            if ((size_t)size > want) {
                if (!http_skip(client, (size_t)size - want)) {
                    return false;
                }
                consumed += (size_t)size - want;
            }
            if ((size & 1u) != 0u) {
                if (!http_skip(client, 1u)) {
                    return false;
                }
                consumed++;
            }

            const uint16_t tag = rd16(fmt);
            const uint16_t channels = rd16(fmt + 2);
            const uint32_t rate = rd32(fmt + 4);
            const uint16_t bits = rd16(fmt + 14);
            uint16_t format = tag;
            if (tag == 0xFFFEu) { /* WAVE_FORMAT_EXTENSIBLE */
                if (want < 40u) {
                    ESP_LOGW(TAG, "WAV: short extensible fmt chunk");
                    return false;
                }
                format = rd16(fmt + 24); /* first 2 bytes of SubFormat GUID */
            }
            if (format != 1u || channels != 1u ||
                rate != (uint32_t)AUDIO_SAMPLE_RATE_HZ || bits != 16u) {
                ESP_LOGW(TAG,
                         "unsupported WAV: fmt=%u ch=%u rate=%" PRIu32
                         " bits=%u (need PCM 16 kHz mono s16)",
                         (unsigned)format, (unsigned)channels, rate,
                         (unsigned)bits);
                return false;
            }
            have_fmt = true;
        } else {
            if (!http_skip(client, (size_t)size)) {
                return false;
            }
            consumed += size;
            if ((size & 1u) != 0u) {
                if (!http_skip(client, 1u)) {
                    return false;
                }
                consumed++;
            }
        }

        if (consumed > HTTP_WAV_MAX_HEADER_BYTES) {
            ESP_LOGW(TAG, "WAV: header too large");
            return false;
        }
    }
}

/* Open the URL, optionally with a Range header. A full response parses the
 * WAV header; a 206 response continues straight into the PCM payload. The
 * response must have a Content-Length or chunked encoding: the IDF client
 * treats a body without either as chunked, so a close-delimited WAV does not
 * work. On Range the server should reply 206; a 200 means it ignored the
 * header and the file restarts from byte 0. */
static http_open_t http_connect(const char *url, uint64_t range_offset,
                                http_wav_t *wav,
                                esp_http_client_handle_t *client_out)
{
    *client_out = NULL;
    esp_http_client_config_t cfg = {
        .url = url,
        .method = HTTP_METHOD_GET,
        .timeout_ms = SPK_HTTP_TIMEOUT_MS,
        .disable_auto_redirect = true,
        .buffer_size = 1024,
    };

    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (client == NULL) {
        ESP_LOGE(TAG, "http client init failed");
        return HTTP_OPEN_FAIL;
    }

    if (range_offset > 0) {
        char range[48];
        const int n = snprintf(range, sizeof(range), "bytes=%" PRIu64 "-",
                               range_offset);
        if (n < 0 || (size_t)n >= sizeof(range) ||
            esp_http_client_set_header(client, "Range", range) != ESP_OK) {
            ESP_LOGW(TAG, "bad Range offset %" PRIu64, range_offset);
            (void)esp_http_client_cleanup(client);
            return HTTP_OPEN_FAIL;
        }
    }

    if (esp_http_client_open(client, 0) != ESP_OK) {
        ESP_LOGW(TAG, "http open failed: %s", url);
        (void)esp_http_client_cleanup(client);
        return HTTP_OPEN_FAIL;
    }
    if (esp_http_client_fetch_headers(client) < 0) {
        ESP_LOGW(TAG, "http headers failed: %s", url);
        (void)esp_http_client_close(client);
        (void)esp_http_client_cleanup(client);
        return HTTP_OPEN_FAIL;
    }

    const int status = esp_http_client_get_status_code(client);
    http_open_t result = HTTP_OPEN_FAIL;

    if (range_offset == 0) {
        if (status == 200 && wav_parse_header(client, wav)) {
            result = HTTP_OPEN_WHOLE;
        }
    } else if (status == 206) {
        result = HTTP_OPEN_RESUMED;
    } else if (status == 200) {
        /* The server ignored Range; the body starts at the file beginning. */
        if (wav_parse_header(client, wav)) {
            result = HTTP_OPEN_RESTART;
        }
    } else if (status == 416) {
        ESP_LOGW(TAG, "http 416 at offset %" PRIu64, range_offset);
        result = HTTP_OPEN_RANGE_REJECT;
    }

    if (result == HTTP_OPEN_RANGE_REJECT) {
        (void)esp_http_client_close(client);
        (void)esp_http_client_cleanup(client);
        return result;
    }
    if (result == HTTP_OPEN_FAIL) {
        ESP_LOGW(TAG, "http status %d: %s", status, url);
        (void)esp_http_client_close(client);
        (void)esp_http_client_cleanup(client);
        return result;
    }
    *client_out = client;
    return result;
}

/* Convert one block of little-endian PCM. A short final block is padded with
 * silence to the speaker's 320-sample chunk so it plays out without an
 * artificial underrun. */
static bool http_push_block(size_t bytes)
{
    if (bytes == 0) {
        return true;
    }
    const size_t samples = bytes / 2u;
    for (size_t i = 0; i < samples; i++) {
        s_http_pcm[i] = (int16_t)rd16(&s_http_buf[2u * i]);
    }
    for (size_t i = samples; i < HTTP_READ_SAMPLES; i++) {
        s_http_pcm[i] = 0;
    }
    if (speaker_push_pcm(s_http_pcm, HTTP_READ_SAMPLES) != HTTP_READ_SAMPLES) {
        return false;
    }
    g_stats.spk_http_bytes += (uint32_t)bytes;
    return true;
}

#define HTTP_TARGET_SAMPLES \
    (((uint32_t)SPK_TARGET_MS * AUDIO_SAMPLE_RATE_HZ) / 1000u)

/* HTTP WAV client loop. A finite file plays once: after all PCM bytes from
 * the WAV data chunk have been pushed (the final short block padded), the
 * stream is finished gracefully and the source becomes idle. A read timeout
 * keeps the connection alive; a broken connection reconnects with HTTP Range
 * from the byte after the last block already handed to the speaker, so a
 * network problem never stops the source or loses/replays audio. Reading is
 * paced by the ring fill, so TCP flow control throttles the server. */
static bool http_run(const char *url, net_msg_t *next)
{
    if (url == NULL || strncmp(url, "http://", 7) != 0) {
        ESP_LOGE(TAG, "http: bad URL");
        return false;
    }
    if (arm_speaker_stream() != ESP_OK) {
        ESP_LOGE(TAG, "speaker stream arm failed");
        g_stats.spk_net_errors++;
        return false;
    }

    s_source = SPK_SRC_HTTP;
    uint32_t retry_ms = SPK_HTTP_RECONNECT_MIN_MS;
    http_wav_t wav = {0};
    bool have_wav = false;
    uint64_t pcm_done = 0;
    bool result = false;

    for (;;) {
        wait_result_t wr = wait_command(0, next);
        if (wr == WAIT_PLAY) {
            result = true;
            break;
        }
        if (wr == WAIT_STOP) {
            break;
        }

        const uint64_t range =
            have_wav ? (wav.data_offset + pcm_done) : 0;
        esp_http_client_handle_t client = NULL;
        const http_open_t opened = http_connect(url, range, &wav, &client);
        if (opened == HTTP_OPEN_FAIL || opened == HTTP_OPEN_RANGE_REJECT) {
            if (opened == HTTP_OPEN_RANGE_REJECT) {
                /* The saved offset no longer matches the file; start over. */
                have_wav = false;
                pcm_done = 0;
            }
            g_stats.spk_net_errors++;
            wr = wait_command(retry_ms, next);
            if (wr == WAIT_PLAY) {
                result = true;
                break;
            }
            if (wr == WAIT_STOP) {
                break;
            }
            retry_ms = (retry_ms > SPK_HTTP_RECONNECT_MAX_MS / 2)
                           ? SPK_HTTP_RECONNECT_MAX_MS
                           : retry_ms * 2;
            continue;
        }

        if (opened == HTTP_OPEN_WHOLE) {
            have_wav = true;
            pcm_done = 0;
        } else if (opened == HTTP_OPEN_RESTART) {
            ESP_LOGW(TAG, "server ignored Range, restarting file");
            have_wav = true;
            pcm_done = 0;
        } else { /* HTTP_OPEN_RESUMED */
            g_stats.spk_http_resumes++;
        }
        g_stats.spk_http_conn++;
        retry_ms = SPK_HTTP_RECONNECT_MIN_MS;

        bool clean_eof = false;
        bool failed = false;
        bool switch_out = false;
        bool stop_out = false;
        uint32_t timeouts = 0;
        size_t block_fill = 0;

        for (;;) {
            wr = wait_command(0, next);
            if (wr == WAIT_PLAY) {
                switch_out = true;
                break;
            }
            if (wr == WAIT_STOP) {
                stop_out = true;
                break;
            }

            if (wav.data_size_known && pcm_done >= wav.data_size) {
                clean_eof = true;
                break;
            }

            if (speaker_ring_fill() > (size_t)HTTP_TARGET_SAMPLES) {
                wr = wait_command(10, next);
                if (wr == WAIT_PLAY) {
                    switch_out = true;
                    break;
                }
                if (wr == WAIT_STOP) {
                    stop_out = true;
                    break;
                }
                continue;
            }

            size_t block_target = HTTP_READ_BYTES;
            if (wav.data_size_known) {
                const uint64_t remaining = wav.data_size - pcm_done;
                if (remaining < (uint64_t)block_target) {
                    block_target = (size_t)remaining;
                }
            }

            if (block_fill >= block_target) {
                if (!http_push_block(block_fill)) {
                    failed = true;
                    break;
                }
                pcm_done += block_fill;
                block_fill = 0;
                if (wav.data_size_known && pcm_done >= wav.data_size) {
                    clean_eof = true;
                    break;
                }
                continue;
            }

            size_t got = 0;
            const http_rd_t rd = http_read_some(
                client, s_http_buf + block_fill, block_target - block_fill,
                &got);
            if (rd == HTTP_RD_DATA) {
                block_fill += got;
                timeouts = 0;
            } else if (rd == HTTP_RD_TIMEOUT) {
                timeouts++;
                if (timeouts >= HTTP_READ_TIMEOUTS_MAX) {
                    failed = true;
                    break;
                }
            } else if (rd == HTTP_RD_EOF) {
                if (wav.data_size_known) {
                    /* Response ended before the data chunk did. Not EOF for
                     * the file: reconnect and resume. */
                    failed = true;
                    break;
                }
                if (block_fill > 0) {
                    if (!http_push_block(block_fill)) {
                        failed = true;
                        break;
                    }
                    pcm_done += block_fill;
                    block_fill = 0;
                }
                clean_eof = true;
                break;
            } else {
                failed = true;
                break;
            }
        }

        /* Tell the speaker before doing any cleanup: the last block is
         * already pushed, and this prevents the next 20 ms tick from treating
         * the end of the file as an underrun. */
        if (clean_eof) {
            speaker_stream_finish();
        }
        (void)esp_http_client_close(client);
        (void)esp_http_client_cleanup(client);

        if (clean_eof) {
            /* Let the speaker play the already-buffered tail, then stop
             * without counting a synthetic underrun. */
            const TickType_t start = xTaskGetTickCount();
            while (speaker_stream_active()) {
                if ((xTaskGetTickCount() - start) >
                    pdMS_TO_TICKS(HTTP_FINISH_TIMEOUT_MS)) {
                    ESP_LOGW(TAG, "stream finish timeout");
                    speaker_stream_stop();
                    break;
                }
                vTaskDelay(pdMS_TO_TICKS(10));
            }
            s_source = SPK_SRC_NONE;
            return false;
        }
        if (switch_out) {
            result = true;
            break;
        }
        if (stop_out) {
            break;
        }
        if (failed) {
            g_stats.spk_net_errors++;
        }

        /* Broken transfer: keep the source active and resume from pcm_done. */
        wr = wait_command(retry_ms, next);
        if (wr == WAIT_PLAY) {
            result = true;
            break;
        }
        if (wr == WAIT_STOP) {
            break;
        }
        retry_ms = (retry_ms > SPK_HTTP_RECONNECT_MAX_MS / 2)
                       ? SPK_HTTP_RECONNECT_MAX_MS
                       : retry_ms * 2;
    }

    speaker_stream_stop();
    s_source = SPK_SRC_NONE;
    return result;
}

/* ------------------------------------------------------------------ */
/*  Task                                                               */
/* ------------------------------------------------------------------ */

static void spk_net_task(void *arg)
{
    (void)arg;
    spk_src_t active = SPK_SRC_NONE;

    for (;;) {
        if (active == SPK_SRC_NONE) {
            net_msg_t msg;
            if (xQueueReceive(s_q, &msg, portMAX_DELAY) == pdPASS &&
                msg.cmd == NET_CMD_PLAY) {
                active = (spk_src_t)msg.src;
                memcpy(s_active_url, msg.url, sizeof(s_active_url));
            }
            continue;
        }

        bool has_next = false;
        if (active == SPK_SRC_RTP) {
            has_next = rtp_run(&s_next_msg);
        } else if (active == SPK_SRC_HTTP) {
            has_next = http_run(s_active_url, &s_next_msg);
        } else {
            ESP_LOGW(TAG, "source %u not supported", (unsigned)active);
            active = SPK_SRC_NONE;
            continue;
        }

        if (has_next && s_next_msg.cmd == NET_CMD_PLAY) {
            active = (spk_src_t)s_next_msg.src;
            memcpy(s_active_url, s_next_msg.url, sizeof(s_active_url));
        } else {
            active = SPK_SRC_NONE;
        }
    }
}

esp_err_t spk_net_init(void)
{
    if (s_started) {
        return ESP_OK;
    }

    if (!s_cfg_loaded) {
        load_config();
        s_cfg_loaded = true;
    }

    if (s_q == NULL) {
        s_q = xQueueCreateStatic(NET_CMD_QUEUE_DEPTH, sizeof(net_msg_t),
                                 s_q_storage, &s_q_struct);
        if (s_q == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }

    if (xTaskCreatePinnedToCore(spk_net_task, "spk_net", SPK_NET_STACK, NULL,
                                SPK_NET_PRIO, NULL, SPK_NET_CORE) != pdPASS) {
        ESP_LOGE(TAG, "task create failed");
        return ESP_ERR_NO_MEM;
    }

    s_started = true;
    return ESP_OK;
}

esp_err_t spk_net_play(spk_src_t src, const char *url)
{
    if (src != SPK_SRC_RTP && src != SPK_SRC_HTTP) {
        return ESP_ERR_INVALID_ARG;
    }

    net_msg_t msg;
    memset(&msg, 0, sizeof(msg));
    msg.cmd = NET_CMD_PLAY;
    msg.src = (uint8_t)src;

    if (src == SPK_SRC_HTTP) {
        const esp_err_t err = url_check(url);
        if (err != ESP_OK) {
            if (err == ESP_ERR_NOT_SUPPORTED) {
                ESP_LOGW(TAG, "only plain http:// URLs are supported");
            }
            return err;
        }
        cfg_copy_str(msg.url, sizeof(msg.url), url);
    }

    if (!s_started || s_q == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (xQueueSend(s_q, &msg, 0) != pdPASS) {
        return ESP_ERR_TIMEOUT;
    }
    if (src == SPK_SRC_HTTP) {
        set_url_runtime(url);
    }
    return ESP_OK;
}

esp_err_t spk_net_play_name(const char *name)
{
    if (name == NULL || name[0] == '\0' ||
        strlen(name) >= (size_t)SPK_NET_NAME_MAX) {
        return ESP_ERR_INVALID_ARG;
    }
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    for (const char *p = name; *p != '\0'; p++) {
        const unsigned char c = (unsigned char)*p;
        if (c < 0x20u || c == 0x7fu || c == '/' || c == '\\') {
            return ESP_ERR_INVALID_ARG;
        }
    }

    const char *base = spk_net_get_base_url();
    if (base[0] == '\0') {
        return ESP_ERR_INVALID_STATE;
    }

    char url[SPK_NET_URL_MAX];
    const size_t blen = strlen(base);
    if (blen >= sizeof(url)) {
        return ESP_ERR_INVALID_ARG;
    }
    memcpy(url, base, blen);
    size_t pos = blen;
    static const char hex[] = "0123456789ABCDEF";

    for (const char *p = name; *p != '\0'; p++) {
        const unsigned char c = (unsigned char)*p;
        const bool unreserved =
            (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '.' ||
            c == '_' || c == '~';
        if (unreserved) {
            if (pos + 1u >= sizeof(url)) {
                return ESP_ERR_INVALID_ARG;
            }
            url[pos++] = (char)c;
        } else {
            if (pos + 3u >= sizeof(url)) {
                return ESP_ERR_INVALID_ARG;
            }
            url[pos++] = '%';
            url[pos++] = hex[c >> 4];
            url[pos++] = hex[c & 0x0fu];
        }
    }
    url[pos] = '\0';
    return spk_net_play(SPK_SRC_HTTP, url);
}

const char *spk_net_get_url(void)
{
    return s_cfg_url;
}

const char *spk_net_get_base_url(void)
{
    return s_cfg_base;
}

const char *spk_net_get_rtp_group(void)
{
    return s_cfg_group;
}

uint16_t spk_net_get_rtp_port(void)
{
    return s_cfg_port;
}

esp_err_t spk_net_set_url(const char *url)
{
    const esp_err_t err = url_check(url);
    if (err != ESP_OK) {
        return err;
    }
    set_url_runtime(url);
    return ESP_OK;
}

esp_err_t spk_net_set_base_url(const char *base)
{
    char norm[SPK_NET_URL_MAX];
    const esp_err_t err = base_normalize(base, norm, sizeof(norm));
    if (err != ESP_OK) {
        return err;
    }
    set_base_runtime(norm);
    return ESP_OK;
}

esp_err_t spk_net_set_rtp_group(const char *group)
{
    if (!group_valid(group)) {
        return ESP_ERR_INVALID_ARG;
    }
    bool changed;
    portENTER_CRITICAL(&s_cfg_lock);
    changed = (strcmp(s_cfg_group, group) != 0);
    if (changed) {
        cfg_copy_str(s_cfg_group, sizeof(s_cfg_group), group);
    }
    portEXIT_CRITICAL(&s_cfg_lock);
    if (changed) {
        save_nvs_str("grp", group);
    }
    return ESP_OK;
}

esp_err_t spk_net_set_rtp_port(uint16_t port)
{
    if (port == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    bool changed;
    portENTER_CRITICAL(&s_cfg_lock);
    changed = (s_cfg_port != port);
    if (changed) {
        s_cfg_port = port;
    }
    portEXIT_CRITICAL(&s_cfg_lock);
    if (changed) {
        save_nvs_u16("port", port);
    }
    return ESP_OK;
}

void spk_net_stop(void)
{
    if (!s_started || s_q == NULL) {
        return;
    }

    net_msg_t msg;
    memset(&msg, 0, sizeof(msg));
    msg.cmd = NET_CMD_STOP;
    if (xQueueSend(s_q, &msg, 0) != pdPASS) {
        ESP_LOGW(TAG, "stop command dropped (queue full)");
    }
}

spk_src_t spk_net_source(void)
{
    return s_source;
}

#else /* !SPK_ENABLE */

esp_err_t spk_net_init(void)
{
    return ESP_ERR_NOT_SUPPORTED;
}

esp_err_t spk_net_play(spk_src_t src, const char *url)
{
    (void)src;
    (void)url;
    return ESP_ERR_NOT_SUPPORTED;
}

void spk_net_stop(void)
{
}

spk_src_t spk_net_source(void)
{
    return SPK_SRC_NONE;
}

esp_err_t spk_net_play_name(const char *name)
{
    (void)name;
    return ESP_ERR_NOT_SUPPORTED;
}

const char *spk_net_get_url(void)
{
    return "";
}

const char *spk_net_get_base_url(void)
{
    return "";
}

const char *spk_net_get_rtp_group(void)
{
    return SPK_RTP_GROUP;
}

uint16_t spk_net_get_rtp_port(void)
{
    return (uint16_t)SPK_RTP_PORT;
}

esp_err_t spk_net_set_url(const char *url)
{
    (void)url;
    return ESP_ERR_NOT_SUPPORTED;
}

esp_err_t spk_net_set_base_url(const char *base)
{
    (void)base;
    return ESP_ERR_NOT_SUPPORTED;
}

esp_err_t spk_net_set_rtp_group(const char *group)
{
    (void)group;
    return ESP_ERR_NOT_SUPPORTED;
}

esp_err_t spk_net_set_rtp_port(uint16_t port)
{
    (void)port;
    return ESP_ERR_NOT_SUPPORTED;
}

#endif /* SPK_ENABLE */

const char *spk_net_source_name(spk_src_t src)
{
    switch (src) {
    case SPK_SRC_RTP:
        return "rtp";
    case SPK_SRC_HTTP:
        return "http";
    case SPK_SRC_NONE:
    default:
        return "none";
    }
}

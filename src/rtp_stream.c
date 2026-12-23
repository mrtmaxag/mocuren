#include "rtp_stream.h"

#include <errno.h>
#include <inttypes.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>

#include "esp_log.h"
#include "esp_mac.h"
#include "esp_random.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/sockets.h"

#include "app_config.h"
#include "app_stats.h"
#include "audio_block.h"
#include "stream_hub.h"
#include "wifi_sta.h"

static const char *TAG = "rtp";

#define RTP_HEADER_BYTES 12
#define RTP_PACKET_BYTES (RTP_HEADER_BYTES + AUDIO_FRAME_BYTES)

_Static_assert(RTP_PACKET_BYTES <= 1400,
               "RTP packet must fit in an Ethernet MTU");

static int s_sock = -1;
static struct sockaddr_in s_dest;
static uint32_t s_ssrc;

/* Static tx buffer and receive block (both tasks are singletons). */
static uint8_t s_packet[RTP_PACKET_BYTES];
static audio_block_t s_block;

static uint32_t make_ssrc(void)
{
    uint8_t mac[6] = {0};
    if (esp_read_mac(mac, ESP_MAC_WIFI_STA) != ESP_OK) {
        return 0x1A2B3C4Du;
    }
    uint32_t ssrc = ((uint32_t)mac[2] << 24) | ((uint32_t)mac[3] << 16) |
                    ((uint32_t)mac[4] << 8) | (uint32_t)mac[5];
    return (ssrc != 0u) ? ssrc : 0x1A2B3C4Du;
}

static void rtp_write_header(uint8_t *buf, bool marker, uint16_t seq,
                             uint32_t timestamp)
{
    buf[0] = 0x80; /* V=2, P=0, X=0, CC=0 */
    buf[1] = (uint8_t)((marker ? 0x80u : 0u) | (uint8_t)RTP_PAYLOAD_TYPE);
    buf[2] = (uint8_t)(seq >> 8);
    buf[3] = (uint8_t)(seq & 0xFFu);
    buf[4] = (uint8_t)(timestamp >> 24);
    buf[5] = (uint8_t)(timestamp >> 16);
    buf[6] = (uint8_t)(timestamp >> 8);
    buf[7] = (uint8_t)(timestamp & 0xFFu);
    buf[8] = (uint8_t)(s_ssrc >> 24);
    buf[9] = (uint8_t)(s_ssrc >> 16);
    buf[10] = (uint8_t)(s_ssrc >> 8);
    buf[11] = (uint8_t)(s_ssrc & 0xFFu);
}

static void rtp_task(void *arg)
{
    (void)arg;

    stream_hub_t *hub = stream_hub_get();
    uint16_t seq = (uint16_t)esp_random();
    bool marker = true;

    for (;;) {
        if (!wifi_sta_is_connected()) {
            /* Keep the queue shallow while the link is down and make the
             * first packet after reconnection a marker packet. */
            while (xQueueReceive(hub->rtp_q, &s_block, 0) == pdPASS) {
                g_stats.rtp_dropped++;
            }
            marker = true;
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }

        if (xQueueReceive(hub->rtp_q, &s_block, pdMS_TO_TICKS(100)) != pdPASS) {
            continue;
        }

        size_t samples = s_block.samples;
        if (samples == 0 || samples > AUDIO_SAMPLES_PER_FRAME) {
            continue;
        }

        rtp_write_header(s_packet, marker, seq, s_block.rtp_ts);

        uint8_t *payload = s_packet + RTP_HEADER_BYTES;
        for (size_t i = 0; i < samples; i++) {
            uint16_t v = (uint16_t)s_block.pcm[i];
            payload[2 * i] = (uint8_t)(v >> 8);
            payload[2 * i + 1] = (uint8_t)(v & 0xFFu);
        }

        ssize_t sent = sendto(s_sock, s_packet,
                              (int)(RTP_HEADER_BYTES + samples * AUDIO_BYTES_PER_SAMPLE),
                              0, (const struct sockaddr *)&s_dest, sizeof(s_dest));
        if (sent < 0) {
            g_stats.rtp_errors++;
        } else {
            g_stats.rtp_sent++;
            marker = false;
        }
        seq++;
    }
}

esp_err_t rtp_stream_start(void)
{
    s_ssrc = make_ssrc();

    s_sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s_sock < 0) {
        ESP_LOGE(TAG, "socket: errno %d", errno);
        return ESP_FAIL;
    }

    /* Non-blocking: a full lwIP buffer must drop a packet, never stall the
     * audio path. */
    int flags = fcntl(s_sock, F_GETFL, 0);
    if (flags >= 0) {
        (void)fcntl(s_sock, F_SETFL, flags | O_NONBLOCK);
    }

    uint8_t ttl = RTP_MCAST_TTL;
    (void)setsockopt(s_sock, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof(ttl));
    uint8_t loop = 0;
    (void)setsockopt(s_sock, IPPROTO_IP, IP_MULTICAST_LOOP, &loop, sizeof(loop));

    memset(&s_dest, 0, sizeof(s_dest));
    s_dest.sin_family = AF_INET;
    s_dest.sin_port = htons((uint16_t)STREAM_DEST_PORT);
    if (inet_pton(AF_INET, STREAM_DEST_IP, &s_dest.sin_addr) != 1) {
        ESP_LOGE(TAG, "invalid STREAM_DEST_IP \"%s\"", STREAM_DEST_IP);
        close(s_sock);
        s_sock = -1;
        return ESP_ERR_INVALID_ARG;
    }

    BaseType_t ok = xTaskCreatePinnedToCore(rtp_task, "rtp", RTP_TASK_STACK_BYTES,
                                            NULL, RTP_TASK_PRIO, NULL,
                                            RTP_TASK_CORE);
    if (ok != pdPASS) {
        ESP_LOGE(TAG, "rtp task create failed");
        return ESP_ERR_NO_MEM;
    }

    ESP_LOGI(TAG, "RTP L16 mono -> %s:%d, pt=%d, ssrc=0x%08" PRIx32,
             STREAM_DEST_IP, STREAM_DEST_PORT, RTP_PAYLOAD_TYPE, s_ssrc);
    return ESP_OK;
}

uint32_t rtp_stream_get_ssrc(void)
{
    return s_ssrc;
}

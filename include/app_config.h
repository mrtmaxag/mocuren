#pragma once

#include "wifi_cred.h"
#include "secrets.h"

/* ------------------------------------------------------------------ */
/*  INMP441 wiring (ESP32-S3)                                         */
/*  The module is an I2S slave: no MCLK is needed.                    */
/* ------------------------------------------------------------------ */
#define MIC_PIN_BCLK 14
#define MIC_PIN_WS   16
#define MIC_PIN_SD   17

/* Which I2S slot carries the mic:
 *   0 = left  (L/R pin tied to GND)
 *   1 = right (L/R pin tied to 3V3)
 * The first-block log prints both slot peaks so this is easy to check. */
#define MIC_SLOT_INDEX 0

/* ------------------------------------------------------------------ */
/*  Audio format                                                       */
/* ------------------------------------------------------------------ */
#define AUDIO_SAMPLE_RATE_HZ   16000
#define AUDIO_BITS_PER_SAMPLE  16
#define AUDIO_BYTES_PER_SAMPLE (AUDIO_BITS_PER_SAMPLE / 8)
#define AUDIO_FRAME_MS         20
#define AUDIO_SAMPLES_PER_FRAME \
    ((AUDIO_SAMPLE_RATE_HZ * AUDIO_FRAME_MS) / 1000)
#define AUDIO_FRAME_BYTES (AUDIO_SAMPLES_PER_FRAME * AUDIO_BYTES_PER_SAMPLE)

/* INMP441 sends 24-bit two's complement, left-justified in a 32-bit I2S
 * slot, so the top 16 bits of the received word are the s16 sample.
 * If a particular module turns out to be right-justified, change this to 8. */
#define MIC_RAW_SHIFT 16

/* Integer digital gain applied before the 24 -> 16 bit conversion:
 *   1 = no gain, 2 = +6 dB, 4 = +12 dB, 8 = +18 dB, 16 = +24 dB.
 * The conversion saturates, so a too-large value clips rather than wraps.
 * Tune it with the "peak" value in the 5 s stats log / status page:
 * keep speech peaks below ~32000. */
#define MIC_GAIN 8

/* ------------------------------------------------------------------ */
/*  RTP / network                                                      */
/* ------------------------------------------------------------------ */
#ifndef STREAM_DEST_IP
#define STREAM_DEST_IP "239.255.42.99"
#endif
#ifndef STREAM_DEST_PORT
#define STREAM_DEST_PORT 5004
#endif

#define RTP_PAYLOAD_TYPE 11 /* L16 mono, static payload type */
#define RTP_MCAST_TTL    1

#define HTTP_AUDIO_PORT   8080
#define HTTP_CONTROL_PORT 8081

/* ------------------------------------------------------------------ */
/*  OTA upload                                                         */
/* ------------------------------------------------------------------ */
/* POST /ota?key=<OTA_KEY> with the raw firmware.bin body writes the inactive
 * OTA slot and reboots into it. OTA_KEY lives in secrets.h; an empty key
 * disables the endpoint. */
#ifndef OTA_KEY
#define OTA_KEY ""
#endif
#define OTA_HTTP_BUF_SIZE 4096

#define WIFI_HOSTNAME "esp32-mic"

/* Multi-network station: one attempt per network in priority order,
 * WIFI_MAX_ROUNDS full passes, then the fallback access point. While the AP
 * is running the manager scans every WIFI_AP_SCAN_MS and rejoins a known
 * network as soon as one appears. */
#define WIFI_CONNECT_TIMEOUT_MS 10000
#define WIFI_MAX_ROUNDS         3
#define WIFI_SCAN_MAX_APS       12
#define WIFI_AP_CHANNEL         1
#define WIFI_AP_MAX_CONN        4
#define WIFI_AP_SCAN_MS         30000

/* Fallback AP credentials come from secrets.h; these are the defaults. */
#ifndef WIFI_AP_SSID
#define WIFI_AP_SSID     "esp32-mic-setup"
#endif
#ifndef WIFI_AP_PASSWORD
#define WIFI_AP_PASSWORD "esp-setup-123"
#endif

/* ------------------------------------------------------------------ */
/*  Queues and tasks                                                   */
/* ------------------------------------------------------------------ */
#define STT_QUEUE_DEPTH  16 /* raw 20 ms blocks for the wake task */
#define RTP_QUEUE_DEPTH  16 /* 16 x 20 ms = 320 ms */
#define HTTP_QUEUE_DEPTH 8  /* 8  x 20 ms = 160 ms */

#define MIC_TASK_CORE        1
#define MIC_TASK_PRIO        10
#define MIC_TASK_STACK_BYTES 3072

#define RTP_TASK_CORE        0
#define RTP_TASK_PRIO        6
#define RTP_TASK_STACK_BYTES 3072

#define HTTP_TASK_CORE        0
#define HTTP_AUDIO_TASK_PRIO  5
#define HTTP_CTRL_TASK_PRIO   4
#define HTTP_TASK_STACK_BYTES 6144

#define WIFI_MGR_TASK_PRIO    4
#define WIFI_MGR_TASK_STACK   3072

#define STATS_TASK_CORE  0
#define STATS_TASK_PRIO  2
#define STATS_TASK_STACK 3072
#define STATS_PERIOD_MS  5000

/* ------------------------------------------------------------------ */
/*  Per-task CPU usage                                                 */
/* ------------------------------------------------------------------ */
/* src/cpu_stats.c prints a per-task CPU table every CPU_STATS_PERIOD_MS,
 * measured as deltas of the FreeRTOS run-time counters (CONFIG_FREERTOS_
 * GENERATE_RUN_TIME_STATS, esp_timer source). Percentages are relative to
 * all CPU time, i.e. both cores.
 *
 * Release builds: set CPU_STATS_ENABLE to 0 (or -DCPU_STATS_ENABLE=0 in
 * build_flags). The task, the report and all of its output disappear; only
 * the run-time counter update per context switch remains, and even that can
 * be dropped by setting CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS=n in
 * sdkconfig.defaults and doing a clean build. */
#ifndef CPU_STATS_ENABLE
#define CPU_STATS_ENABLE 1
#endif
#define CPU_STATS_PERIOD_MS  10000
#define CPU_STATS_TASK_CORE  0
#define CPU_STATS_TASK_PRIO  1
#define CPU_STATS_TASK_STACK 3072

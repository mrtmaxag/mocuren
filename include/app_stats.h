#pragma once

#include <stdint.h>

/* Counters shared between tasks. Only one writer per field (except the
 * peak/sum_abs accumulators) so plain volatile 32-bit accesses are enough. */
typedef struct {
    volatile uint32_t mic_blocks;
    volatile uint32_t mic_read_timeouts;
    volatile uint32_t mic_read_errors;
    volatile uint32_t mic_resyncs;
    volatile uint32_t dma_ovf;

    volatile uint32_t rtp_sent;
    volatile uint32_t rtp_errors;
    volatile uint32_t rtp_dropped;

    volatile uint32_t http_sent;
    volatile uint32_t http_dropped;
    volatile uint32_t http_clients;

    volatile uint32_t stt_dropped;
    volatile uint32_t stt_utts;       /* uploads that produced a final */
    volatile uint32_t stt_sent_bytes; /* PCM bytes uploaded */
    volatile uint32_t stt_errors;
    volatile uint32_t stt_no_speech;
    volatile uint32_t stt_stream_drop; /* samples dropped on ring overrun */

    volatile uint32_t spk_tones;     /* tones started on the speaker */
    volatile uint32_t spk_errors;    /* I2S TX write failures */
    volatile uint32_t spk_underruns; /* stream ran dry while playing */
    volatile uint32_t spk_overflows; /* stream blocks dropped, ring full */
    volatile uint32_t spk_skips;     /* samples skipped to bound latency */
    volatile uint32_t spk_rtp_pkts;  /* valid RTP L16 packets accepted */
    volatile uint32_t spk_rtp_lost;  /* packets missing from sequence gaps */
    volatile uint32_t spk_rtp_resync;/* SSRC change, marker or huge seq jump */
    volatile uint32_t spk_http_bytes;/* PCM bytes accepted from the HTTP source */
    volatile uint32_t spk_http_conn; /* successful HTTP WAV connections */
    volatile uint32_t spk_http_resumes; /* HTTP 206 range resumes */
    volatile uint32_t spk_net_errors;/* socket/bind/arm/HTTP failures */

    volatile uint32_t peak;    /* max |s16| over the reporting window */
    volatile uint32_t sum_abs; /* sum of |s16| over the reporting window */
} app_stats_t;

extern app_stats_t g_stats;

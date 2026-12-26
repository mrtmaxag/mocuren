#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#include "stt_config.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    STT_WS_DISABLED = 0, /* STT_WS_HOST is empty */
    STT_WS_IDLE,         /* waiting for a wake word */
    STT_WS_ARMED,        /* wake fired, waiting for the first speech frame */
    STT_WS_STREAMING,    /* session open: PCM is being uploaded as it arrives */
} stt_ws_state_t;

typedef struct {
    bool enabled;
    bool connected;
    bool server_down;     /* circuit breaker open (cooldown) */
    stt_ws_state_t state;
    uint32_t utterances;  /* utterances that produced a final transcript */
    uint32_t sent_bytes;  /* PCM bytes uploaded */
    uint32_t errors;      /* connection/send/timeout/server errors */
    uint32_t connect_failures; /* failed connect attempts since last success */
    uint32_t no_speech;   /* wake fired but no usable speech was captured */
    uint32_t stream_drops; /* PCM samples dropped because the ring overran */
    char text[STT_TRANSCRIPT_MAX]; /* last final transcript (UTF-8) */
    char last_error[64];
} stt_ws_status_t;

/* Allocate the PSRAM ring and the upload task. Returns ESP_OK (disabled) when
 * STT_WS_HOST is empty. Call after stt_wake_start(). */
esp_err_t stt_ws_init(void);
bool stt_ws_is_enabled(void);

/* Called from the wake task for every captured 20 ms block, before the block
 * is fed to the wake-word frontend. Writes the ring and runs the energy VAD.
 * Never blocks. */
void stt_ws_on_audio(const int16_t *pcm, size_t samples);

/* Called from the wake task when the wake word fires. */
void stt_ws_notify_wake(void);

/* Snapshot for the status page. Safe from any task. */
void stt_ws_get_status(stt_ws_status_t *out);

/* Capture state only; no snapshot copy. Safe from any task. */
stt_ws_state_t stt_ws_get_state(void);

/* Human-readable state name (for logs and the status page). */
const char *stt_ws_state_name(stt_ws_state_t state);

#ifdef __cplusplus
}
#endif

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Playback state shown in /speaker.json and the stats log. */
typedef enum {
    SPK_STATE_IDLE = 0,
    SPK_STATE_TONE,   /* a tone (or its inter-note gap) is playing */
    SPK_STATE_WAIT,   /* stream active, ring below the start depth */
    SPK_STATE_STREAM, /* stream active, ring being drained */
} spk_state_t;

typedef struct {
    bool ready;
    uint8_t state; /* spk_state_t */
    uint8_t volume;
} speaker_status_t;

/* I2S TX init + speaker task + static tone queue. The amp uses I2S_NUM_1
 * explicitly; the microphone uses I2S_NUM_AUTO -> I2S0, so the two never share
 * a controller. Call once from init before the first tone/stream. */
esp_err_t speaker_start(void);

/* Queue a tone: freq in Hz, duration in ms, amplitude 0..100 % FS.
 * Non-blocking; returns ESP_ERR_TIMEOUT when the queue is full. */
esp_err_t speaker_tone(uint16_t freq_hz, uint16_t ms, uint8_t amp_pct);

/* Two-note boot chime (880 Hz / 1175 Hz). */
esp_err_t speaker_chime(void);

/* Arm the network-stream path: clears the jitter ring and puts the state
 * machine in "wait". No producer may be pushing until this returns.
 * Returns ESP_ERR_INVALID_STATE if a previous stream is still active/draining
 * (call speaker_stream_stop() and retry once the state is idle/tone). */
esp_err_t speaker_stream_start(void);

/* Disarm the stream; the task returns to idle and discards the ring. The
 * caller must stop its producer before/after this call. Asynchronous: the
 * state machine leaves wait/stream within one 20 ms chunk. */
void speaker_stream_stop(void);
/* Graceful end for a finite stream: keep playing the whole buffered chunks
 * and then leave the stream idle without counting an underrun. The producer
 * must have finished pushing (the final short block already padded) and must
 * not call speaker_stream_stop() until speaker_stream_active() is false. */
void speaker_stream_finish(void);
bool speaker_stream_active(void);

/* Non-blocking producer push (network task context). Copies the whole block
 * or nothing; returns the number of samples accepted (0 when full/dropped).
 * Only accepts data while a stream is armed. */
size_t speaker_push_pcm(const int16_t *pcm, size_t samples);

/* Samples currently buffered in the jitter ring. */
size_t speaker_ring_fill(void);

/* Ask the speaker task to drop the buffered stream and wait for a fresh
 * start depth (RTP marker/SSRC change). Safe to call from the producer. */
void speaker_stream_resync(void);

/* Master volume 0..100 %. Applied with a per-chunk ramp. */
void speaker_set_volume(uint8_t pct);
uint8_t speaker_get_volume(void);

bool speaker_is_ready(void);

/* Copy the current status. */
void speaker_get_status(speaker_status_t *out);

/* "idle" / "tone" / "wait" / "stream", for logs and JSON. */
const char *speaker_state_name(uint8_t state);

#ifdef __cplusplus
}
#endif

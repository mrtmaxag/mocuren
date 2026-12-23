#pragma once

#include "app_config.h"

#define STT_ENABLE 1

/* microWakeWord model, flashed as a raw TFLite flatbuffer into the `model`
 * partition (see partitions.csv and model/README.md). */
#define STT_MODEL_PARTITION "model"
#define STT_MODEL_NAME      "hey_jarvis"
#define STT_PROB_CUTOFF     0.9f
#define STT_SLIDING_WINDOW  5

/* TFLite Micro arena. Try internal RAM first, then PSRAM. */
#define STT_TENSOR_ARENA_BYTES (32 * 1024)
#define STT_TENSOR_ARENA_FALLBACK_BYTES (64 * 1024)
#define STT_VAR_ARENA_BYTES    1024

/* Wake task. The frontend needs 16 kHz mono 20 ms blocks (320 samples). */
#define STT_TASK_CORE          1
#define STT_TASK_PRIO          6
#define STT_TASK_STACK_BYTES   8192

/* ------------------------------------------------------------------ */
/*  transcribe-server WebSocket (shaba/transcribe-server)              */
/* ------------------------------------------------------------------ */
/* Plain ws:// endpoint: ws://<host>:<port><path>. Set STT_WS_HOST to the
 * server's LAN address without a scheme ("192.168.1.42"). An empty host
 * keeps the whole STT upload path disabled (wake word still runs).
 * The server must be started with --host 0.0.0.0 (it binds 127.0.0.1 by
 * default) and with a real model (--engine transcribe -m ...). */
#define STT_WS_HOST     "192.168.1.107"
#define STT_WS_PORT     8010
#define STT_WS_PATH     "/v1/audio/stream"

/* Optional: "Authorization: Bearer <token>" when the server runs with
 * --api-key. Empty means no auth header. */
#define STT_WS_TOKEN    ""

/* Optional start-frame fields. Empty model = server default (first alias).
 * Language codes are case-insensitive; "ru" is the hint for this setup. */
#define STT_WS_MODEL    ""
#define STT_WS_LANGUAGE ""

/* pnc = punctuation/capitalisation, itn = inverse text normalisation
 * ("двадцать пять" -> "25"). Sent as JSON booleans in the start frame. */
#define STT_WS_PNC      1
#define STT_WS_ITN      1

/* ------------------------------------------------------------------ */
/*  Utterance capture                                                  */
/* ------------------------------------------------------------------ */
/* PSRAM stream buffer. Audio is uploaded live, so this only has to cover
 * the pre-roll plus the worst-case socket/network backlog; the utterance
 * itself is never buffered. 10 s = 320,000 B, which also keeps a short
 * command fully in the ring if the WebSocket connects late. Long utterances
 * stream out and do not grow memory. */
#define STT_RING_MS              10000
#define STT_RING_BYTES \
    ((STT_RING_MS * AUDIO_SAMPLE_RATE_HZ * (int)sizeof(int16_t)) / 1000)

/* Overflow policy: when the reader falls a full ring behind, new blocks are
 * dropped. After this much cumulative dropped audio the utterance is
 * aborted (a hole in the middle of speech produces a garbage transcript). */
#define STT_STREAM_DROP_LIMIT_MS 200
/* Audio kept from before the wake detection, so the first syllable of the
 * command is not clipped. */
#define STT_PRE_ROLL_MS          300
/* After the wake, ignore VAD peaks for this long so the tail of the wake
 * word itself does not open a session. The pre-roll covers a command that
 * starts inside this window. */
#define STT_ONSET_GUARD_MS       200
/* Endpointing: a capture is sent once it has at least MIN_SPEECH_MS of
 * speech followed by END_SILENCE_MS of silence. */
#define STT_MIN_SPEECH_MS        200
#define STT_END_SILENCE_MS       1500
/* Abort a capture if no speech starts within this time after the wake. */
#define STT_NO_SPEECH_TIMEOUT_MS 3000
/* Session cap only (no allocation): a capture longer than this is ended and
 * uploaded. Streaming means raising it costs no extra RAM; 30 s covers long
 * dictation, while the VAD normally ends a command much sooner. */
#define STT_MAX_UTTERANCE_MS     30000

/* Energy VAD, per 20 ms frame, on the post-gain s16 samples.
 * A frame counts as speech when its absolute peak reaches this value.
 * With MIC_GAIN 8 the idle room peak is typically 150-600, so 1000 keeps
 * quiet speech while rejecting the noise floor. Check "peak" in the 5 s
 * stats log while the room is quiet and use roughly 3x that value. */
#define STT_VAD_PEAK_MIN         1800

/* ------------------------------------------------------------------ */
/*  Upload task                                                        */
/* ------------------------------------------------------------------ */
#define STT_WS_TASK_CORE         0
#define STT_WS_TASK_PRIO         4
#define STT_WS_TASK_STACK        6144
#define STT_WS_CHUNK_BYTES       4096
/* Per-attempt connect timeout. Also used as the WebSocket network timeout so
 * a dead host cannot keep one attempt blocked for the old 5 s default. */
#define STT_WS_CONNECT_TIMEOUT_MS 2000
/* Circuit breaker: after this many consecutive failed connects, stop starting
 * sockets and ignore wakes for the cooldown below. Once the cooldown expires,
 * the next wake is allowed one probe. Reset on any successful connect. */
#define STT_WS_CONNECT_MAX_ATTEMPTS 5
#define STT_WS_CONNECT_RETRY_MS   500
#define STT_WS_SERVER_COOLDOWN_MS 60000
/* The server transcribes on CPU. Scale with the audio length (4x the cap
 * plus 30 s) so a 30 s utterance is not killed at 60 s. */
#define STT_WS_FINAL_TIMEOUT_MS  (STT_MAX_UTTERANCE_MS * 4 + 30000)
#define STT_TRANSCRIPT_MAX       384

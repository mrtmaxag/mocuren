#pragma once

#include <stdint.h>

#include "app_config.h"

/* MAX98357A I2S class-D mono amplifier on the second I2S controller.
 * The module's GAIN and SD_MODE pins are strapped in hardware; the firmware
 * only drives BCLK/LRC/DIN. See SPEAKER_PLAN.md. */
#ifndef SPK_ENABLE
#define SPK_ENABLE 1
#endif

#define SPK_PIN_BCLK 18
#define SPK_PIN_LRCK 21
#define SPK_PIN_DIN  47

/* One 20 ms chunk per write; DMA is 4 x 10 ms so a write blocks briefly. */
#define SPK_DMA_DESC_NUM  4
#define SPK_DMA_FRAME_NUM 160
#define SPK_CHUNK_SAMPLES AUDIO_SAMPLES_PER_FRAME
#define SPK_CHUNK_BYTES   (SPK_CHUNK_SAMPLES * (int)sizeof(int16_t))

/* The speaker feed runs next to the mic on core 1 (I2S0 is the mic, I2S1 the
 * amp). Priority 7 is below the mic (10) and above stt_wake (6), and takes
 * the task off core 0 where Wi-Fi/esp_timer and the outbound RTP sender live. */
#define SPK_TASK_CORE  1
#define SPK_TASK_PRIO  7
#define SPK_TASK_STACK 3072

/* Tones are queued to the speaker task (depth 8: boot chime + beeps). */
#define SPK_TONE_QUEUE_DEPTH 8

#define SPK_TONE_MIN_HZ 100
#define SPK_TONE_MAX_HZ 8000
#define SPK_TONE_MIN_MS 20
#define SPK_TONE_MAX_MS 2000

/* Envelope edges keep the beeps click-free. */
#define SPK_TONE_ATTACK_MS  5
#define SPK_TONE_RELEASE_MS 10

/* Tone amplitudes are relative to full scale; the master volume multiplies
 * them, so a 50 % full-scale tone at volume 70 % peaks around 35 % FS. */
#define SPK_CHIME_AMP  50
#define SPK_WAKE_AMP   40
#define SPK_BEEP_AMP   50
#define SPK_CHIME_HZ_1 880
#define SPK_CHIME_HZ_2 1175
#define SPK_WAKE_HZ    1000
#define SPK_WAKE_MS    60
#define SPK_BEEP_HZ    1000

#define SPK_BEEP_DEFAULT_HZ SPK_BEEP_HZ
#define SPK_BEEP_DEFAULT_MS 100

#define SPK_VOL_DEFAULT 40

/* Volume persistence: a low-priority task writes NVS 2 s after the last
 * change, so slider drags do not cause a flash write per tick. */
#define SPK_VOL_TASK_CORE  0
#define SPK_VOL_TASK_PRIO  1
#define SPK_VOL_TASK_STACK 3072
#define SPK_VOL_SAVE_MS    2000

/* Jitter-ring policy for the network stream, in milliseconds of 16 kHz
 * mono audio. The ring capacity itself (1024 ms) is SPK_RING_SAMPLES in
 * spk_ring.h. Raised from 150/150/400 after hardware counters showed the
 * 512 ms ring overfilling and the trim discarding ~1.3 s of a clip. */
#define SPK_START_MS  300 /* start playing once this much is buffered */
#define SPK_TARGET_MS 300 /* depth restored after a tone / over-latency */
#define SPK_MAX_MS    600 /* consumer skips ahead above this depth */

/* Network source task: RTP receiver or finite-file HTTP WAV client. */
#define SPK_NET_CORE  0
#define SPK_NET_PRIO  4
#define SPK_NET_STACK 6144

/* RTP receiver defaults. Same group/port as the firmware's own sender, so a
 * second board can play the first board's microphone. */
#ifndef SPK_RTP_GROUP
#define SPK_RTP_GROUP "239.255.42.99"
#endif
#ifndef SPK_RTP_PORT
#define SPK_RTP_PORT 5004
#endif
#define SPK_RTP_RECV_TIMEOUT_MS 100

/* Compile-time default for /speaker/play?src=http when neither url= nor name=
 * is given. The last played URL is persisted in NVS. Empty = url required. */
#ifndef SPK_DEFAULT_URL
#define SPK_DEFAULT_URL ""
#endif

/* Local media-server root for /speaker/play?src=http&name=... . The trailing
 * '/' is added when missing. Empty = play-by-name disabled until configured. */
#ifndef SPK_DEFAULT_BASE_URL
#define SPK_DEFAULT_BASE_URL ""
#endif

/* HTTP WAV client tuning. timeout_ms covers connect/header/read; backoff is
 * 1 s doubling to 30 s while the source stays active. */
#define SPK_HTTP_TIMEOUT_MS        1000
#define SPK_HTTP_RECONNECT_MIN_MS  1000
#define SPK_HTTP_RECONNECT_MAX_MS  30000

/* Built-in sounds (the wake beep is wired in stt_wake.cpp). */
#define SPK_BOOT_CHIME 1
#define SPK_WAKE_BEEP  1

/* Runtime settings live in NVS namespace "spk": the debounced volume, the last
 * full URL, the media-server base and the RTP group/port. Compile-time values
 * above are defaults/fallbacks. */
#define SPK_NVS_NAMESPACE "spk"

#pragma once

#include <stddef.h>
#include <stdint.h>

/* Single-producer / single-consumer PCM ring for the 16 kHz speaker stream.
 * All functions are task-context safe for one producer and one consumer;
 * push/pop/discard are lock-free (C11 atomics on the indices).
 *
 * Capacity 16384 samples = 1024 ms @ 16 kHz. Power of two so the index wrap
 * is a mask. The ring itself never allocates. */
#define SPK_RING_SAMPLES 16384

#ifdef __cplusplus
extern "C" {
#endif

/* Reset to empty. Must be called with no producer pushing. */
void spk_ring_init(void);

/* Consumer-side clear: discard everything currently buffered. */
void spk_ring_reset(void);

/* Samples currently buffered (producer index - consumer index). */
size_t spk_ring_fill(void);

/* Append samples. If the whole block does not fit, nothing is written and 0
 * is returned (the newest block is dropped, never a partial block). */
size_t spk_ring_push(const int16_t *pcm, size_t samples);

/* Copy up to `samples` out in FIFO order; returns the number copied. */
size_t spk_ring_pop(int16_t *dst, size_t samples);

/* Drop up to `samples` oldest samples; returns the number dropped. */
size_t spk_ring_discard(size_t samples);

#ifdef __cplusplus
}
#endif

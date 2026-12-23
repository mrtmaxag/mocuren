#include "spk_ring.h"

#include <stdatomic.h>
#include <string.h>

_Static_assert((SPK_RING_SAMPLES & (SPK_RING_SAMPLES - 1)) == 0,
               "SPK_RING_SAMPLES must be a power of two");

/* Producer and consumer are separate tasks (and possibly separate cores), so
 * the indices use acquire/release atomics: the release store of the write
 * index publishes the copied samples, the acquire load of the read index
 * tells the producer those slots are free again. The payload itself is plain
 * memory. */
static int16_t s_buf[SPK_RING_SAMPLES];
static _Atomic uint32_t s_w;
static _Atomic uint32_t s_r;

static inline uint32_t ring_mask(uint32_t idx)
{
    return idx & (uint32_t)(SPK_RING_SAMPLES - 1);
}

void spk_ring_init(void)
{
    atomic_store_explicit(&s_w, 0, memory_order_relaxed);
    atomic_store_explicit(&s_r, 0, memory_order_relaxed);
}

void spk_ring_reset(void)
{
    const uint32_t w = atomic_load_explicit(&s_w, memory_order_acquire);
    atomic_store_explicit(&s_r, w, memory_order_release);
}

size_t spk_ring_fill(void)
{
    const uint32_t w = atomic_load_explicit(&s_w, memory_order_acquire);
    const uint32_t r = atomic_load_explicit(&s_r, memory_order_acquire);
    return (size_t)(w - r);
}

size_t spk_ring_push(const int16_t *pcm, size_t samples)
{
    if (pcm == NULL || samples == 0 || samples > SPK_RING_SAMPLES) {
        return 0;
    }

    const uint32_t w = atomic_load_explicit(&s_w, memory_order_relaxed);
    const uint32_t r = atomic_load_explicit(&s_r, memory_order_acquire);
    const size_t fill = (size_t)(w - r);
    if (samples > (size_t)SPK_RING_SAMPLES - fill) {
        return 0;
    }

    const size_t idx = ring_mask(w);
    const size_t first = (SPK_RING_SAMPLES - idx < samples)
                             ? SPK_RING_SAMPLES - idx
                             : samples;
    memcpy(&s_buf[idx], pcm, first * sizeof(s_buf[0]));
    if (samples > first) {
        memcpy(&s_buf[0], pcm + first, (samples - first) * sizeof(s_buf[0]));
    }

    atomic_store_explicit(&s_w, w + (uint32_t)samples, memory_order_release);
    return samples;
}

size_t spk_ring_pop(int16_t *dst, size_t samples)
{
    if (dst == NULL || samples == 0) {
        return 0;
    }

    const uint32_t r = atomic_load_explicit(&s_r, memory_order_relaxed);
    const uint32_t w = atomic_load_explicit(&s_w, memory_order_acquire);
    const size_t fill = (size_t)(w - r);
    if (fill == 0) {
        return 0;
    }
    if (samples > fill) {
        samples = fill;
    }
    if (samples > SPK_RING_SAMPLES) {
        samples = SPK_RING_SAMPLES;
    }

    const size_t idx = ring_mask(r);
    const size_t first = (SPK_RING_SAMPLES - idx < samples)
                             ? SPK_RING_SAMPLES - idx
                             : samples;
    memcpy(dst, &s_buf[idx], first * sizeof(s_buf[0]));
    if (samples > first) {
        memcpy(dst + first, &s_buf[0], (samples - first) * sizeof(s_buf[0]));
    }

    atomic_store_explicit(&s_r, r + (uint32_t)samples, memory_order_release);
    return samples;
}

size_t spk_ring_discard(size_t samples)
{
    if (samples == 0) {
        return 0;
    }

    const uint32_t r = atomic_load_explicit(&s_r, memory_order_relaxed);
    const uint32_t w = atomic_load_explicit(&s_w, memory_order_acquire);
    const size_t fill = (size_t)(w - r);
    if (samples > fill) {
        samples = fill;
    }

    atomic_store_explicit(&s_r, r + (uint32_t)samples, memory_order_release);
    return samples;
}

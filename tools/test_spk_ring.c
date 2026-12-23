/* Host-side test for the speaker jitter ring (no ESP-IDF required).
 *
 *   gcc -Wall -Wextra -Werror -Iinclude tools/test_spk_ring.c \
 *       src/spk_ring.c -pthread -o /tmp/test_spk_ring && /tmp/test_spk_ring
 */
#include <assert.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "spk_ring.h"

#define STRESS_SAMPLES (SPK_RING_SAMPLES * 80)

static int16_t s_in[SPK_RING_SAMPLES];
static int16_t s_out[SPK_RING_SAMPLES];

static void *producer_thread(void *arg)
{
    (void)arg;
    int16_t block[320];
    uint32_t seq = 0;

    while (seq < STRESS_SAMPLES) {
        for (size_t i = 0; i < 320; i++) {
            block[i] = (int16_t)((seq + i) % 30000);
        }
        while (spk_ring_push(block, 320) == 0) {
            sched_yield();
        }
        seq += 320;
    }
    return NULL;
}

int main(void)
{
    /* Empty, basic push/pop in order. */
    spk_ring_init();
    assert(spk_ring_fill() == 0);
    assert(spk_ring_pop(s_out, 16) == 0);
    for (int i = 0; i < 320; i++) {
        s_in[i] = (int16_t)i;
    }
    assert(spk_ring_push(s_in, 320) == 320);
    assert(spk_ring_fill() == 320);
    memset(s_out, 0, sizeof(s_out));
    assert(spk_ring_pop(s_out, 320) == 320);
    for (int i = 0; i < 320; i++) {
        assert(s_out[i] == (int16_t)i);
    }
    assert(spk_ring_fill() == 0);

    /* Partial pop returns only what is available. */
    for (int i = 0; i < 50; i++) {
        s_in[i] = (int16_t)i;
    }
    assert(spk_ring_push(s_in, 50) == 50);
    assert(spk_ring_pop(s_out, 100) == 50);
    assert(spk_ring_fill() == 0);

    /* Fill, drain half, refill across the wrap, then overflow. */
    const size_t half = SPK_RING_SAMPLES / 2;
    spk_ring_init();
    for (int i = 0; i < SPK_RING_SAMPLES; i++) {
        s_in[i] = (int16_t)(i & 0x7FFF);
    }
    assert(spk_ring_push(s_in, SPK_RING_SAMPLES) == SPK_RING_SAMPLES);
    assert(spk_ring_push(s_in, 1) == 0); /* full: drop newest block */
    assert(spk_ring_fill() == SPK_RING_SAMPLES);
    assert(spk_ring_pop(s_out, half) == half);
    assert(spk_ring_fill() == half);
    for (size_t i = 0; i < half; i++) {
        s_in[i] = (int16_t)(10000 + i);
    }
    assert(spk_ring_push(s_in, half) == half);
    assert(spk_ring_fill() == SPK_RING_SAMPLES);
    assert(spk_ring_push(s_in, 1) == 0);
    assert(spk_ring_pop(s_out, SPK_RING_SAMPLES) == SPK_RING_SAMPLES);
    for (size_t i = 0; i < half; i++) {
        assert(s_out[i] == (int16_t)((half + i) & 0x7FFF));
    }
    for (size_t i = 0; i < half; i++) {
        assert(s_out[half + i] == (int16_t)(10000 + i));
    }
    assert(spk_ring_fill() == 0);

    /* Discard drops the oldest samples, keeping the FIFO order. */
    spk_ring_init();
    for (int i = 0; i < 1000; i++) {
        s_in[i] = (int16_t)i;
    }
    assert(spk_ring_push(s_in, 1000) == 1000);
    assert(spk_ring_discard(300) == 300);
    assert(spk_ring_fill() == 700);
    assert(spk_ring_pop(s_out, 700) == 700);
    for (int i = 0; i < 700; i++) {
        assert(s_out[i] == (int16_t)(300 + i));
    }
    assert(spk_ring_discard(10) == 0);

    /* Reset empties the ring; oversized pushes are refused. */
    spk_ring_init();
    assert(spk_ring_push(s_in, 100) == 100);
    spk_ring_reset();
    assert(spk_ring_fill() == 0);
    assert(spk_ring_pop(s_out, 10) == 0);
    assert(spk_ring_push(s_in, SPK_RING_SAMPLES + 1) == 0);
    assert(spk_ring_fill() == 0);

    /* Concurrent producer/consumer: no loss, no reordering, correct wrap.
     * The producer retries when the ring is full, so every sample must
     * arrive exactly once and in sequence. */
    spk_ring_init();
    pthread_t prod;
    assert(pthread_create(&prod, NULL, producer_thread, NULL) == 0);
    uint32_t received = 0;
    while (received < STRESS_SAMPLES) {
        const size_t n = spk_ring_pop(s_out, 320);
        if (n == 0) {
            sched_yield();
            continue;
        }
        for (size_t i = 0; i < n; i++) {
            assert(s_out[i] == (int16_t)((received + i) % 30000));
        }
        received += (uint32_t)n;
    }
    assert(pthread_join(prod, NULL) == 0);
    assert(spk_ring_fill() == 0);

    printf("spk_ring: all tests passed\n");
    return 0;
}

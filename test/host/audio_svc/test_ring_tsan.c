// ThreadSanitizer build of the SPSC ring stress test: one producer thread, one consumer
// thread, 32 MB through a 4 KB ring in random-sized pieces, plus whole-frame writes with
// drops (the live-listen pattern). TSan reports any data race on the ring's memory.
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include "au_core.h"
// Built and run by `make tsan` (part of `make test`); exits non-zero on a data mismatch or if the
// number of frames read differs from the number written.

#define TOTAL (32u * 1024 * 1024)

static au_ring_t r;
static unsigned long long bad;   // corrupted / out-of-order bytes or frames seen by a consumer
static _Atomic int frames_done;  // set by the frame producer when it has finished writing

// Byte-stream producer: writes TOTAL bytes of a position-derived pattern in random-sized chunks
// (simple LCG), retrying partial writes until each chunk is in.
static void *prod(void *a)
{
    (void)a;
    uint8_t buf[1000];
    uint64_t sent = 0;
    uint32_t s = 1;
    while (sent < TOTAL) {
        s = s * 1103515245u + 12345u;
        size_t n = 1 + (s >> 16) % sizeof(buf);
        if (n > TOTAL - sent) n = TOTAL - sent;
        for (size_t i = 0; i < n; i++) buf[i] = (uint8_t)((sent + i) ^ ((sent + i) >> 9));
        size_t d = 0;
        while (d < n) {
            d += au_ring_write(&r, buf + d, (uint32_t)(n - d));
            if (d < n) sched_yield();
        }
        sent += n;
    }
    return NULL;
}

// Byte-stream consumer: reads random-sized chunks and checks each byte against the pattern.
static void *cons(void *a)
{
    (void)a;
    uint8_t buf[1500];
    uint64_t got = 0;
    uint32_t s = 3;
    while (got < TOTAL) {
        s = s * 1103515245u + 12345u;
        uint32_t k = au_ring_read(&r, buf, 1 + (s >> 16) % sizeof(buf));
        if (!k) { sched_yield(); continue; }
        for (uint32_t i = 0; i < k; i++) if (buf[i] != (uint8_t)((got + i) ^ ((got + i) >> 9))) bad++;
        got += k;
    }
    return NULL;
}

// Frame test counters: frames written, dropped (ring full), read.
static unsigned long long fw, fd, fr;
// Frame producer: 200000 frames of 320 int16 samples, each written all-or-nothing; a frame that
// does not fit is dropped rather than waited for.
static void *fprod(void *a)
{
    (void)a;
    int16_t f[320];
    for (int i = 0; i < 200000; i++) {
        for (int k = 0; k < 320; k++) f[k] = (int16_t)(i + k);
        if (au_ring_write_all(&r, f, sizeof(f))) fw++; else fd++;
    }
    frames_done = 1;
    return NULL;
}
// Frame consumer: reads whole frames only, checks each is intact and not a repeat of the previous
// one, and stops once the producer is done and the ring is empty.
static void *fcons(void *a)
{
    (void)a;
    int16_t f[320];
    int last = -1;
    for (;;) {
        if (au_ring_read_all(&r, f, sizeof(f))) {
            fr++;
            if (f[319] != (int16_t)(f[0] + 319) || (int)f[0] == last) bad++;
            last = f[0];
        } else if (frames_done && au_ring_used(&r) == 0) {
            break;
        } else {
            sched_yield();
        }
    }
    return NULL;
}

int main(void)
{
    // part 1: byte stream through a 4 KB ring
    au_ring_init(&r, 4096);
    pthread_t a, b;
    pthread_create(&a, NULL, prod, NULL);
    pthread_create(&b, NULL, cons, NULL);
    pthread_join(a, NULL);
    pthread_join(b, NULL);
    au_ring_deinit(&r);

    // part 2: whole-frame writes with drops through an 8 KB ring
    au_ring_init(&r, 8192);
    pthread_create(&a, NULL, fprod, NULL);
    pthread_create(&b, NULL, fcons, NULL);
    pthread_join(a, NULL);
    pthread_join(b, NULL);
    au_ring_deinit(&r);
    printf("tsan ring: %u MB streamed, frames written %llu dropped %llu read %llu, %llu bad\n", TOTAL >> 20, fw, fd, fr, bad);
    return (bad || fr != fw) ? 1 : 0;
}

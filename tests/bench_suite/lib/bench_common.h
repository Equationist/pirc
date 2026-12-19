/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Shared deterministic timing & checksum harness for Mainframe C benchmarks.
 * Uses CLOCK_MONOTONIC, runs warmup + N timed samples, prints median ms and checksum.
 */

#ifndef PIRC_BENCH_COMMON_H
#define PIRC_BENCH_COMMON_H

#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

static uint64_t bench_now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * UINT64_C(1000000000) + (uint64_t)ts.tv_nsec;
}

static void bench_sort_u64(uint64_t *a, int n) {
    for (int i = 1; i < n; ++i) {
        uint64_t v = a[i];
        int j = i - 1;
        while (j >= 0 && a[j] > v) {
            a[j + 1] = a[j];
            j--;
        }
        a[j + 1] = v;
    }
}

static uint64_t bench_fnv1a(const void *data, size_t len, uint64_t seed) {
    const uint8_t *p = (const uint8_t *)data;
    uint64_t h = seed ? seed : UINT64_C(0xcbf29ce484222325);
    for (size_t i = 0; i < len; ++i) {
        h ^= (uint64_t)p[i];
        h *= UINT64_C(0x100000001b3);
    }
    return h;
}

/* Generate deterministic mixed realistic corpus (English-like text, XML/code patterns,
 * structured records, and pseudorandom binary blocks) for compression/parsing/crypto. */
static void bench_fill_corpus(uint8_t *buf, size_t len) {
    static const char *const phrases[] = {
        "The quick brown fox jumps over the lazy dog. ",
        "compiler optimization register allocation instruction scheduling ",
        "<record id=\"1042\" status=\"active\"><value>3.14159265</value></record>\n",
        "for (int i = 0; i < n; ++i) { sum += a[i] * b[i]; }\n",
        "0123456789abcdef0123456789ABCDEF\n",
        "HTTP/1.1 200 OK\r\nContent-Type: application/xml\r\n\r\n",
        "SELECT id, name, score FROM metrics WHERE score > 90 ORDER BY id;\n",
        "function step(x, y, dt) return x + y * dt end\n"
    };
    uint64_t st = UINT64_C(0x9e3779b97f4a7c15);
    size_t pos = 0;
    while (pos < len) {
        st ^= st << 13;
        st ^= st >> 7;
        st ^= st << 17;
        unsigned mode = (unsigned)(st & 7u);
        if (mode < 6u) {
            const char *s = phrases[(st >> 3u) & 7u];
            while (*s && pos < len) buf[pos++] = (uint8_t)*s++;
        } else if (mode == 6u) {
            /* Repeated byte run */
            uint8_t c = (uint8_t)('A' + ((st >> 8u) % 26u));
            size_t run = 8u + (size_t)((st >> 16u) & 31u);
            for (size_t k = 0; k < run && pos < len; ++k) buf[pos++] = c;
        } else {
            /* High-entropy bytes */
            for (int k = 0; k < 8 && pos < len; ++k) {
                buf[pos++] = (uint8_t)((st >> (k * 8)) & 0xFFu);
            }
        }
    }
}

typedef uint64_t (*bench_iter_fn)(void *ctx);

static int bench_run_harness(const char *name, bench_iter_fn fn, void *ctx,
                             int warmup, int samples) {
    const char *env_s = getenv("BENCH_SAMPLES");
    if (env_s && atoi(env_s) > 0) samples = atoi(env_s);
    if (samples < 1) samples = 1;
    if (samples > 64) samples = 64;

    uint64_t chk = 0;
    for (int w = 0; w < warmup; ++w) {
        chk = fn(ctx);
    }

    uint64_t times[64];
    for (int s = 0; s < samples; ++s) {
        uint64_t t0 = bench_now_ns();
        uint64_t c  = fn(ctx);
        uint64_t t1 = bench_now_ns();
        if (s > 0 && c != chk) {
            fprintf(stderr, "BENCH %s ERROR: nondeterministic checksum 0x%016" PRIx64
                    " vs 0x%016" PRIx64 "\n", name, c, chk);
            return 1;
        }
        chk = c;
        times[s] = t1 - t0;
    }

    bench_sort_u64(times, samples);
    uint64_t med_ns = times[samples / 2];
    double med_ms = (double)med_ns / 1e6;
    printf("BENCH=%s MEDIAN_MS=%.3f MIN_MS=%.3f CHK=0x%016" PRIx64 "\n",
           name, med_ms, (double)times[0] / 1e6, chk);
    return 0;
}

#endif /* PIRC_BENCH_COMMON_H */

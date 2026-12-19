/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Mainframe C Benchmark: KissFFT (mixed-radix 2/3/4/5 complex & real FFTs).
 * Paired with mainframe_f77/bench_fftpack.f to compare C vs Fortran signal processing.
 */

#include "../lib/bench_common.h"
#include "kiss_fft.h"
#include "kiss_fftr.h"
#include <math.h>

#define NMAX 1024

static uint64_t bench_kissfft_iter(void *vp) {
    (void)vp;
    static const int lens[5] = { 256, 360, 512, 720, 1024 };
    kiss_fft_cpx cin[NMAX], cout[NMAX], cback[NMAX];
    kiss_fft_scalar rin[NMAX], rback[NMAX];
    kiss_fft_cpx rfreq[NMAX / 2 + 1];

    double acc = 0.0;
    for (int l = 0; l < 5; ++l) {
        int n = lens[l];
        kiss_fft_cfg cf_fwd  = kiss_fft_alloc(n, 0, NULL, NULL);
        kiss_fft_cfg cf_inv  = kiss_fft_alloc(n, 1, NULL, NULL);
        kiss_fftr_cfg rf_fwd = kiss_fftr_alloc(n, 0, NULL, NULL);
        kiss_fftr_cfg rf_inv = kiss_fftr_alloc(n, 1, NULL, NULL);

        for (int i = 0; i < n; ++i) {
            cin[i].r = (float)sin((double)(i + 1) * 0.13);
            cin[i].i = (float)cos((double)(i + 1) * 0.07);
            rin[i]   = (float)(sin((double)(i + 1) * 0.11) + 0.5 * cos((double)(i + 1) * 0.29));
        }
        float inv_n = 1.0f / (float)n;
        for (int r = 0; r < 120; ++r) {
            kiss_fft(cf_fwd, cin, cout);
            kiss_fft(cf_inv, cout, cback);
            for (int i = 0; i < n; ++i) {
                cin[i].r = cback[i].r * inv_n;
                cin[i].i = cback[i].i * inv_n;
            }
            kiss_fftr(rf_fwd, rin, rfreq);
            kiss_fftri(rf_inv, rfreq, rback);
            for (int i = 0; i < n; ++i) {
                rin[i] = rback[i] * inv_n;
            }
        }
        for (int i = 0; i < n; ++i) {
            acc += (double)cin[i].r + (double)cin[i].i + (double)rin[i];
        }
        free(cf_fwd); free(cf_inv); free(rf_fwd); free(rf_inv);
    }
    return (uint64_t)(int64_t)llround(acc * 100.0);
}

int main(void) {
    return bench_run_harness("kissfft", bench_kissfft_iter, NULL, 1, 7);
}

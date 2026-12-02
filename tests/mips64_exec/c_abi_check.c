/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Bidirectional clang -O2 <-> pirc MIPS64 N64 C ABI conformance test
 * (tested on BOTH Big-Endian mips64-unknown-elf and Little-Endian mips64el-unknown-elf!).
 */

#include <stdarg.h>
#include <stdint.h>

typedef struct { uint8_t a; } S1;
typedef struct { uint8_t a, b, c; } S3;
typedef struct { float a, b; } SF8;
typedef struct { double a, b; } SD16;
typedef struct { uint64_t a, b; } S16;
typedef struct { uint64_t a, b, c; } S24;

extern int64_t  pir_sum10(int64_t a, int64_t b, int64_t c, int64_t d, int64_t e,
                          int64_t f, int64_t g, int64_t h, int64_t i, int64_t j);
extern double   pir_mix_args(int32_t a, double b, float c, int32_t d, double e);
extern S1       pir_ret_s1(S1 x);
extern S3       pir_ret_s3(S3 x);
extern SF8      pir_ret_sf8(SF8 x);
extern SD16     pir_ret_sd16(SD16 x);
extern S16      pir_ret_s16(S16 x);
extern S24      pir_ret_s24(S24 x);
extern int64_t  pir_sum_va(int32_t n, ...);
extern int64_t  pir_big_frame_s7(int64_t x);

int64_t c_sum10(int64_t a, int64_t b, int64_t c, int64_t d, int64_t e,
                int64_t f, int64_t g, int64_t h, int64_t i, int64_t j) {
    return a*1 + b*2 + c*3 + d*4 + e*5 + f*6 + g*7 + h*8 + i*9 + j*10;
}

double c_mix_args(int32_t a, double b, float c, int32_t d, double e) {
    return (double)a + b * 2.0 + (double)c * 3.0 + (double)d * 4.0 + e * 5.0;
}

S1 c_ret_s1(S1 x) { return (S1){ (uint8_t)(x.a + 1u) }; }
S3 c_ret_s3(S3 x) { return (S3){ (uint8_t)(x.a + 1u), (uint8_t)(x.b + 2u), (uint8_t)(x.c + 3u) }; }
SF8 c_ret_sf8(SF8 x) { return (SF8){ x.a + x.b, x.b * 2.0f }; }
SD16 c_ret_sd16(SD16 x) { return (SD16){ x.a + 10.0, x.b + 20.0 }; }
S16 c_ret_s16(S16 x) { return (S16){ x.a + 100u, x.b + 200u }; }
S24 c_ret_s24(S24 x) { return (S24){ x.a + 1u, x.b + 2u, x.c + 3u }; }

int64_t c_sum_va(int32_t n, ...) {
    va_list ap;
    va_start(ap, n);
    int32_t a = va_arg(ap, int32_t);
    double  d = va_arg(ap, double);
    S1 s1     = va_arg(ap, S1);
    S16 s16   = va_arg(ap, S16);
    va_end(ap);
    return (int64_t)n + (int64_t)a + (int64_t)d + (int64_t)s1.a + (int64_t)s16.a + (int64_t)s16.b;
}

int c_run_checks_from_c(void) {
    if (pir_sum10(1,2,3,4,5,6,7,8,9,10) != 385) return 1;
    double rm = pir_mix_args(1, 2.5, 1.5f, 3, 4.0);
    if (rm < 42.499 || rm > 42.501) return 2;
    S1 r1 = pir_ret_s1((S1){41});
    if (r1.a != 42u) return 3;
    S3 r3 = pir_ret_s3((S3){10, 20, 30});
    if (r3.a != 11u || r3.b != 22u || r3.c != 33u) return 4;
    SF8 rf = pir_ret_sf8((SF8){1.5f, 2.5f});
    if (rf.a < 3.999f || rf.a > 4.001f || rf.b < 4.999f || rf.b > 5.001f) return 5;
    SD16 rd = pir_ret_sd16((SD16){3.25, 4.75});
    if (rd.a < 13.249 || rd.a > 13.251 || rd.b < 24.749 || rd.b > 24.751) return 6;
    S16 r16 = pir_ret_s16((S16){1000, 2000});
    if (r16.a != 1100u || r16.b != 2200u) return 7;
    S24 r24 = pir_ret_s24((S24){10, 20, 30});
    if (r24.a != 11u || r24.b != 22u || r24.c != 33u) return 8;
    if (pir_sum_va(1, 2, 3.0, (S1){7}, (S16){100, 200}) != 313) return 9;
    {
        register int64_t s7_canary asm("$23") = 0x123456789ABCDEF0LL;
        asm volatile("" : "+r"(s7_canary));
        int64_t bf = pir_big_frame_s7(42);
        asm volatile("" : "+r"(s7_canary));
        if (s7_canary != 0x123456789ABCDEF0LL) return 10;
        if (bf != 2232) return 11;
    }
    return 0;
}

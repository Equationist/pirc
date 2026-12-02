/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Bidirectional clang -O2 <-> pirc IBM s390x (SystemZ z13) ELF C ABI conformance test.
 */

#include <stdarg.h>
#include <stdint.h>

typedef struct { uint8_t a; } S1;
typedef struct { uint8_t a, b, c; } S3;
typedef struct { float a; } SF4;
typedef struct { double a; } SD8;
typedef struct { float a, b; } SF8;
typedef struct { uint64_t a; } S8;
typedef struct { uint64_t a, b; } S16;
typedef struct { uint64_t a, b, c; } S24;
typedef struct { uint8_t tag; __int128 val; } SI128;

extern int64_t  pir_sum10(int64_t a, int64_t b, int64_t c, int64_t d, int64_t e,
                          int64_t f, int64_t g, int64_t h, int64_t i, int64_t j);
extern double   pir_mix_args(int32_t a, double b, float c, int32_t d, double e,
                             float f, double g, int64_t h);
extern S1       pir_ret_s1(S1 x);
extern S3       pir_ret_s3(S3 x);
extern SF4      pir_ret_sf4(int32_t k, SF4 x);
extern SD8      pir_ret_sd8(SD8 x);
extern SF8      pir_ret_sf8(int32_t k, SF8 x, int64_t after);
extern S16      pir_ret_s16(S16 x);
extern S24      pir_ret_s24(S24 x);
extern int64_t  pir_sum_va(int32_t n, ...);
extern __int128 pir_ret_i128(__int128 x);
extern int64_t  pir_i128_after4(int64_t a, int64_t b, int64_t c, int64_t d, __int128 x, int64_t tail);
extern __int128 pir_ret_i128_3gp(int64_t a, int64_t b, int64_t c, __int128 x);
extern int64_t  pir_i128_stack(int64_t a, int64_t b, int64_t c, int64_t d, int64_t e, __int128 x, int64_t tail);
extern int64_t  pir_va_i128(int32_t n, ...);
extern int64_t  pir_si128_check(const SI128 *p);

int64_t c_sum10(int64_t a, int64_t b, int64_t c, int64_t d, int64_t e,
                int64_t f, int64_t g, int64_t h, int64_t i, int64_t j) {
    return a*1 + b*2 + c*3 + d*4 + e*5 + f*6 + g*7 + h*8 + i*9 + j*10;
}

double c_mix_args(int32_t a, double b, float c, int32_t d, double e,
                  float f, double g, int64_t h) {
    return (double)a + b * 2.0 + (double)c * 3.0 + (double)d * 4.0 +
           e * 5.0 + (double)f * 6.0 + g * 7.0 + (double)h * 8.0;
}

S1  c_ret_s1(S1 x)  { return (S1){ (uint8_t)(x.a + 1u) }; }
S3  c_ret_s3(S3 x)  { return (S3){ (uint8_t)(x.a + 1u), (uint8_t)(x.b + 2u), (uint8_t)(x.c + 3u) }; }
SF4 c_ret_sf4(int32_t k, SF4 x) { return (SF4){ x.a + (float)k }; }
SD8 c_ret_sd8(SD8 x) { return (SD8){ x.a + 10.5 }; }
SF8 c_ret_sf8(int32_t k, SF8 x, int64_t after) {
    return (SF8){ x.a + (float)k, x.b + (float)after };
}
S16 c_ret_s16(S16 x) { return (S16){ x.a + 100u, x.b + 200u }; }
S24 c_ret_s24(S24 x) { return (S24){ x.a + 1u, x.b + 2u, x.c + 3u }; }

int64_t c_sum_va(int32_t n, ...) {
    va_list ap;
    va_start(ap, n);
    int32_t a = va_arg(ap, int32_t);
    double  d = va_arg(ap, double);
    S1 s1     = va_arg(ap, S1);
    S8 s8     = va_arg(ap, S8);
    S16 s16   = va_arg(ap, S16);
    va_end(ap);
    return (int64_t)n + (int64_t)a + (int64_t)d + (int64_t)s1.a + (int64_t)s8.a +
           (int64_t)s16.a + (int64_t)s16.b;
}

__int128 c_ret_i128(__int128 x) {
    return x + (((__int128)1 << 64) | 5);
}

int64_t c_i128_after4(int64_t a, int64_t b, int64_t c, int64_t d, __int128 x, int64_t tail) {
    return a + b + c + d + (int64_t)x + (int64_t)(x >> 64) + tail;
}

__int128 c_ret_i128_3gp(int64_t a, int64_t b, int64_t c, __int128 x) {
    return x + (__int128)(a + b + c);
}

int64_t c_i128_stack(int64_t a, int64_t b, int64_t c, int64_t d, int64_t e, __int128 x, int64_t tail) {
    return a + b + c + d + e + (int64_t)x + (int64_t)(x >> 64) + tail;
}

int64_t c_va_i128(int32_t n, ...) {
    va_list ap;
    va_start(ap, n);
    __int128 x = va_arg(ap, __int128);
    int64_t tail = va_arg(ap, int64_t);
    va_end(ap);
    return (int64_t)n + (int64_t)x + (int64_t)(x >> 64) + tail;
}

int64_t c_si128_check(const SI128 *p) {
    return (int64_t)p->tag + (int64_t)p->val + (int64_t)(p->val >> 64);
}

int c_run_checks_from_c(void) {
    if (pir_sum10(1,2,3,4,5,6,7,8,9,10) != 385) return 1;
    double rm = pir_mix_args(1, 2.5, 1.5f, 3, 4.0, 0.5f, 2.0, 5);
    /* 1 + 5 + 4.5 + 12 + 20 + 3 + 14 + 40 = 99.5 */
    if (rm < 99.499 || rm > 99.501) return 2;
    S1 r1 = pir_ret_s1((S1){41});
    if (r1.a != 42u) return 3;
    S3 r3 = pir_ret_s3((S3){10, 20, 30});
    if (r3.a != 11u || r3.b != 22u || r3.c != 33u) return 4;
    SF4 rf4 = pir_ret_sf4(3, (SF4){2.25f});
    if (rf4.a < 5.249f || rf4.a > 5.251f) return 5;
    SD8 rd8 = pir_ret_sd8((SD8){4.25});
    if (rd8.a < 14.749 || rd8.a > 14.751) return 6;
    SF8 rf8 = pir_ret_sf8(2, (SF8){1.5f, 2.5f}, 10);
    if (rf8.a < 3.499f || rf8.a > 3.501f || rf8.b < 12.499f || rf8.b > 12.501f) return 7;
    S16 r16 = pir_ret_s16((S16){1000, 2000});
    if (r16.a != 1100u || r16.b != 2200u) return 8;
    S24 r24 = pir_ret_s24((S24){10, 20, 30});
    if (r24.a != 11u || r24.b != 22u || r24.c != 33u) return 9;
    if (pir_sum_va(1, 2, 3.0, (S1){7}, (S8){50}, (S16){100, 200}) != 363) return 10;

    /* Bidirectional SystemZ ELF __int128 ABI (indirect param, hidden sret, 8B align) */
    __int128 v128 = ((__int128)7 << 64) | 99;
    __int128 r128 = pir_ret_i128(v128);
    if ((int64_t)r128 != 104 || (int64_t)(r128 >> 64) != 8) return 21;
    if (pir_i128_after4(1, 2, 3, 4, v128, 50) != 166) return 22;
    __int128 r3gp = pir_ret_i128_3gp(10, 20, 30, v128);
    if ((int64_t)r3gp != 159 || (int64_t)(r3gp >> 64) != 7) return 23;
    if (pir_i128_stack(1, 2, 3, 4, 5, v128, 50) != 171) return 24;
    if (pir_va_i128(5, v128, (int64_t)200) != 311) return 25;
    SI128 si = { 9u, ((__int128)3 << 64) | 40 };
    if (pir_si128_check(&si) != 52) return 26;
    return 0;
}

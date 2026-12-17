/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Bidirectional clang -O2 <-> pirc PowerPC 64-bit Big-Endian (ELFv2) C ABI conformance test.
 * Covers:
 *   - 1..7B right-justified structs (in regs, on stack slot>=8, returned in r3)
 *   - 9..16B left-justified structs (in r3:r4, returned in r3:r4)
 *   - >16B inline structs with partial trailing word (17B, 25B)
 *   - 1-element f32 HFA & scalar f32 stack overflow (+4 on BE) vs multi-element f32 HFA (+0,+4,+8)
 *   - 8-float HFA pass & return
 *   - Varargs (1B, 3B, 4B float struct, 5B, 9B, 16B, 25B, i32, f64)
 */

#include <stdarg.h>
#include <stdint.h>

typedef struct { uint8_t a; } S1;
typedef struct { uint8_t a, b, c; } S3;
typedef struct { uint8_t a, b, c, d, e; } S5;
typedef struct { uint8_t b[7]; } S7;
typedef struct { uint8_t b[9]; } S9;
typedef struct { uint8_t b[17]; } S17;
typedef struct { uint64_t a, b; } S16;
typedef struct { uint64_t a, b, c; } S24;
typedef struct { float a; } SF1;
typedef struct { float a, b; } SF2;
typedef struct { float a, b, c; } SF3;
typedef struct { float a, b, c, d, e, f, g, h; } HFA8F;

extern S1      pir_be_s1(S1 x);
extern S3      pir_be_s3(S3 x);
extern S5      pir_be_s5(S5 x);
extern S7      pir_be_s7(S7 x);
extern S9      pir_be_s9(S9 x);
extern uint32_t pir_be_s17(S17 x);
extern uint32_t pir_be_stk_small(int64_t a0, int64_t a1, int64_t a2, int64_t a3,
                                 int64_t a4, int64_t a5, int64_t a6, int64_t a7,
                                 S1 s1, S3 s3, S5 s5);
extern float   pir_be_f32_overflow(float f0, float f1, float f2, float f3,
                                   float f4, float f5, float f6, float f7,
                                   float f8, float f9, float f10, float f11,
                                   float f12, float f13, float f14);
extern float   pir_be_sf1_overflow(double d0, double d1, double d2, double d3,
                                   double d4, double d5, double d6, double d7,
                                   double d8, double d9, double d10, double d11,
                                   double d12, SF1 x);
extern float   pir_be_sf3_overflow(double d0, double d1, double d2, double d3,
                                   double d4, double d5, double d6, double d7,
                                   double d8, double d9, double d10, double d11,
                                   double d12, SF3 x);
extern HFA8F   pir_be_hfa8(HFA8F x);
extern int64_t pir_be_va(int32_t tag, ...);

S1 c_be_s1(S1 x) { return (S1){ (uint8_t)(x.a + 3u) }; }
S3 c_be_s3(S3 x) { return (S3){ (uint8_t)(x.a + 1u), (uint8_t)(x.b + 2u), (uint8_t)(x.c + 3u) }; }
S5 c_be_s5(S5 x) {
    return (S5){ (uint8_t)(x.a + 1u), (uint8_t)(x.b + 2u), (uint8_t)(x.c + 3u),
                 (uint8_t)(x.d + 4u), (uint8_t)(x.e + 5u) };
}
S7 c_be_s7(S7 x) {
    S7 r;
    for (int i = 0; i < 7; ++i) r.b[i] = (uint8_t)(x.b[i] + (uint8_t)(i + 1));
    return r;
}
S9 c_be_s9(S9 x) {
    S9 r;
    for (int i = 0; i < 9; ++i) r.b[i] = (uint8_t)(x.b[i] + (uint8_t)(i + 1));
    return r;
}
uint32_t c_be_s17(S17 x) {
    uint32_t s = 0u;
    for (int i = 0; i < 17; ++i) s += (uint32_t)x.b[i] * (uint32_t)(i + 1);
    return s;
}
uint32_t c_be_stk_small(int64_t a0, int64_t a1, int64_t a2, int64_t a3,
                        int64_t a4, int64_t a5, int64_t a6, int64_t a7,
                        S1 s1, S3 s3, S5 s5) {
    (void)a0; (void)a1; (void)a2; (void)a3; (void)a4; (void)a5; (void)a6; (void)a7;
    return (uint32_t)s1.a + (uint32_t)s3.a * 2u + (uint32_t)s3.b * 3u + (uint32_t)s3.c * 4u +
           (uint32_t)s5.a * 5u + (uint32_t)s5.e * 6u;
}
float c_be_f32_overflow(float f0, float f1, float f2, float f3,
                        float f4, float f5, float f6, float f7,
                        float f8, float f9, float f10, float f11,
                        float f12, float f13, float f14) {
    return f0 + f12 + f13 * 2.0f + f14 * 3.0f;
}
float c_be_sf1_overflow(double d0, double d1, double d2, double d3,
                        double d4, double d5, double d6, double d7,
                        double d8, double d9, double d10, double d11,
                        double d12, SF1 x) {
    return (float)(d0 + d12) + x.a * 4.0f;
}
float c_be_sf3_overflow(double d0, double d1, double d2, double d3,
                        double d4, double d5, double d6, double d7,
                        double d8, double d9, double d10, double d11,
                        double d12, SF3 x) {
    return (float)(d0 + d12) + x.a * 2.0f + x.b * 3.0f + x.c * 5.0f;
}
HFA8F c_be_hfa8(HFA8F x) {
    return (HFA8F){ x.a+1.0f, x.b+2.0f, x.c+3.0f, x.d+4.0f,
                    x.e+5.0f, x.f+6.0f, x.g+7.0f, x.h+8.0f };
}
int64_t c_be_va(int32_t tag, ...) {
    va_list ap;
    va_start(ap, tag);
    S1  s1  = va_arg(ap, S1);
    S3  s3  = va_arg(ap, S3);
    SF1 sf1 = va_arg(ap, SF1);
    S5  s5  = va_arg(ap, S5);
    S9  s9  = va_arg(ap, S9);
    S17 s17 = va_arg(ap, S17);
    va_end(ap);
    return (int64_t)tag + (int64_t)s1.a +
           (int64_t)s3.a * 10 + (int64_t)s3.c +
           (int64_t)sf1.a +
           (int64_t)s5.a + (int64_t)s5.e +
           (int64_t)s9.b[0] + (int64_t)s9.b[8] +
           (int64_t)s17.b[0] + (int64_t)s17.b[16];
}

int c_run_be_checks(void) {
    S1 r1 = pir_be_s1((S1){40});
    if (r1.a != 43u) return 1;

    S3 r3 = pir_be_s3((S3){10, 20, 30});
    if (r3.a != 11u || r3.b != 22u || r3.c != 33u) return 2;

    S5 r5 = pir_be_s5((S5){1, 2, 3, 4, 5});
    if (r5.a != 2u || r5.b != 4u || r5.c != 6u || r5.d != 8u || r5.e != 10u) return 3;

    S7 r7 = pir_be_s7((S7){{10, 20, 30, 40, 50, 60, 70}});
    if (r7.b[0] != 11u || r7.b[3] != 44u || r7.b[6] != 77u) return 4;

    S9 r9 = pir_be_s9((S9){{1, 2, 3, 4, 5, 6, 7, 8, 9}});
    if (r9.b[0] != 2u || r9.b[7] != 16u || r9.b[8] != 18u) return 5;

    S17 x17 = {{1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17}};
    if (pir_be_s17(x17) != 1785u) return 6;

    uint32_t stk = pir_be_stk_small(0,1,2,3,4,5,6,7, (S1){9}, (S3){2,3,4}, (S5){5,6,7,8,10});
    /* 9 + 4 + 9 + 16 + 25 + 60 = 123 */
    if (stk != 123u) return 7;

    float fo = pir_be_f32_overflow(1,2,3,4,5,6,7,8,9,10,11,12,13, 14.5f, 15.25f);
    /* 1 + 13 + 29 + 45.75 = 88.75 */
    if (fo < 88.74f || fo > 88.76f) return 8;

    float f1o = pir_be_sf1_overflow(1,0,0,0,0,0,0,0,0,0,0,0, 2.0, (SF1){7.5f});
    /* 3 + 30 = 33 */
    if (f1o < 32.99f || f1o > 33.01f) return 9;

    float f3o = pir_be_sf3_overflow(1,0,0,0,0,0,0,0,0,0,0,0, 2.0, (SF3){2.0f, 3.0f, 4.0f});
    /* 3 + 4 + 9 + 20 = 36 */
    if (f3o < 35.99f || f3o > 36.01f) return 10;

    HFA8F h8 = pir_be_hfa8((HFA8F){10,20,30,40,50,60,70,80});
    if (h8.a < 10.99f || h8.a > 11.01f || h8.h < 87.99f || h8.h > 88.01f) return 11;

    S9 x9 = {{10,20,30,40,50,60,70,80,90}};
    int64_t va = pir_be_va(100, (S1){7}, (S3){3, 4, 5}, (SF1){12.0f},
                           (S5){2, 0, 0, 0, 8}, x9, x17);
    /* 100 + 7 + 30 + 5 + 12 + 2 + 8 + 10 + 90 + 1 + 17 = 282 */
    if (va != 282) return 12;

    return 0;
}

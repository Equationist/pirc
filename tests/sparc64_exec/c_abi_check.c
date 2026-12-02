/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Bidirectional clang (--target=sparc64-unknown-elf -mcpu=v9 -O2) <-> pirc
 * System V SPARCv9 64-bit Big-Endian C ABI conformance test:
 *   - Slot-indexed GP (%o0..%o5) and FP (%f1/%f3/.. for f32, %f0/%f2/.. for f64) + stack overflow
 *   - Left-justified small structs (S1, S4, S8, S16) in registers
 *   - FP structs (F8 {f32,f32}, D16 {f64,f64}) in FP registers
 *   - Mixed 24B struct (Mix24 {char, double, int}) passed by ptr, returned in %o0, %f2, %o2!
 *   - 32B struct (S32) returned in %o0..%o3; 40B struct (S40) via hidden sret %o0!
 *   - Variadic functions spanning %i0..%i5 home + stack overflow [%fp+2223+]
 */

#include <stdarg.h>
#include <stdint.h>

typedef struct { uint8_t a; } S1;
typedef struct { uint32_t a; } S4;
typedef struct { int32_t a; int32_t b; } S8;
typedef struct { int64_t a; int64_t b; } S16;
typedef struct { float a; float b; } F8;
typedef struct { double a; double b; } D16;
typedef struct { char tag; double d; int32_t k; } Mix24;
typedef struct { int64_t a; int64_t b; int64_t c; int64_t d; } S32;
typedef struct { int64_t a; int64_t b; int64_t c; int64_t d; int64_t e; } S40;
typedef struct { int32_t a; float b; } MixIF;
typedef struct { float a; int32_t b; } MixFI;
typedef struct { float a; double b; } MixFD;
typedef struct { float a; } F1;

/* --- C callees invoked by PIR --- */

float   c_mix9(int32_t a, float b, double c, int32_t d, float e, double f,
               int32_t g, float h, double i);
S1      c_ret_s1(S1 s);
S4      c_ret_s4(S4 s);
S8      c_ret_s8(S8 s);
S16     c_ret_s16(S16 s);
F8      c_ret_f8(F8 f);
D16     c_ret_d16(D16 d);
Mix24   c_ret_mix24(Mix24 m);
S32     c_ret_s32(S32 s);
S40     c_ret_s40(S40 s);
MixIF   c_ret_mixif(MixIF m);
MixFI   c_ret_mixfi(MixFI m);
MixFD   c_ret_mixfd(MixFD m);
F1      c_ret_f1(F1 f);
MixIF   c_ret_mixif_slot6(int64_t a, int64_t b, int64_t c, int64_t d, int64_t e, int64_t f, MixIF m);
int64_t c_variadic_mix(int32_t tag, ...);

float c_mix9(int32_t a, float b, double c, int32_t d, float e, double f,
             int32_t g, float h, double i) {
    return (float)a + b + (float)c + (float)d + e + (float)f + (float)g + h + (float)i;
}

S1 c_ret_s1(S1 s) { S1 r = { (uint8_t)(s.a + 13u) }; return r; }
S4 c_ret_s4(S4 s) { S4 r = { s.a * 5u + 3u }; return r; }
S8 c_ret_s8(S8 s) { S8 r = { s.a + s.b, s.a - s.b }; return r; }
S16 c_ret_s16(S16 s) { S16 r = { s.a + s.b, s.a * 2 - s.b }; return r; }
F8 c_ret_f8(F8 f) { F8 r = { f.a + f.b, f.a - f.b }; return r; }
D16 c_ret_d16(D16 d) { D16 r = { d.a * 2.0, d.b + 3.5 }; return r; }
Mix24 c_ret_mix24(Mix24 m) { Mix24 r = { (char)(m.tag + 1), m.d + 2.5, m.k * 3 + 7 }; return r; }
S32 c_ret_s32(S32 s) { S32 r = { s.a + 1, s.b + 2, s.c + 3, s.d + 4 }; return r; }
S40 c_ret_s40(S40 s) { S40 r = { s.a + 10, s.b + 20, s.c + 30, s.d + 40, s.e + 50 }; return r; }
MixIF c_ret_mixif(MixIF m) { MixIF r = { m.a + 7, m.b + 1.5f }; return r; }
MixFI c_ret_mixfi(MixFI m) { MixFI r = { m.a + 2.5f, m.b - 9 }; return r; }
MixFD c_ret_mixfd(MixFD m) { MixFD r = { m.a + 1.5f, m.b + 2.5 }; return r; }
F1 c_ret_f1(F1 f) { F1 r = { f.a + 3.0f }; return r; }
MixIF c_ret_mixif_slot6(int64_t a, int64_t b, int64_t c, int64_t d, int64_t e, int64_t f, MixIF m) {
    MixIF r = { m.a + (int32_t)(a + b + c + d + e + f), m.b + 0.5f };
    return r;
}

int64_t c_variadic_mix(int32_t tag, ...) {
    va_list ap;
    va_start(ap, tag);
    int32_t v0 = va_arg(ap, int32_t);
    double  v1 = va_arg(ap, double);
    int64_t v2 = va_arg(ap, int64_t);
    double  v3 = va_arg(ap, double);
    int64_t v4 = va_arg(ap, int64_t);
    int32_t v5 = va_arg(ap, int32_t); /* slot 6 -> stack [%fp+2223]! */
    va_end(ap);
    return (int64_t)tag + (int64_t)v0 + (int64_t)v1 + v2 + (int64_t)v3 + v4 + (int64_t)v5;
}

/* --- PIR callees invoked by C --- */

extern float   pir_mix9(int32_t a, float b, double c, int32_t d, float e, double f,
                        int32_t g, float h, double i);
extern S1      pir_ret_s1(S1 s);
extern F8      pir_ret_f8(F8 f);
extern Mix24   pir_ret_mix24(Mix24 m);
extern S32     pir_ret_s32(S32 s);
extern S40     pir_ret_s40(S40 s);
extern MixIF   pir_ret_mixif(MixIF m);
extern MixFI   pir_ret_mixfi(MixFI m);
extern MixFD   pir_ret_mixfd(MixFD m);
extern F1      pir_ret_f1(F1 f);
extern MixIF   pir_ret_mixif_slot6(int64_t a, int64_t b, int64_t c, int64_t d, int64_t e, int64_t f, MixIF m);
extern int64_t pir_variadic_sum(int32_t tag, ...);

int32_t run_c_calls_pir(void);
int32_t run_c_calls_pir(void) {
    float rm = pir_mix9(1, 2.0f, 3.0, 4, 5.0f, 6.0, 7, 8.0f, 9.0);
    if ((int32_t)rm != 45) return 1;

    S1 s1 = pir_ret_s1((S1){ 20 });
    if (s1.a != 33) return 2;

    F8 f8 = pir_ret_f8((F8){ 10.0f, 4.0f });
    if ((int32_t)f8.a != 14 || (int32_t)f8.b != 6) return 3;

    Mix24 m1 = pir_ret_mix24((Mix24){ 5, 8.0, 10 });
    if (m1.tag != 6 || (int32_t)m1.d != 20 || m1.k != 27) return 4;

    S32 s32 = pir_ret_s32((S32){ 10, 20, 30, 40 });
    if (s32.a != 11 || s32.b != 22 || s32.c != 33 || s32.d != 44) return 5;

    S40 s40 = pir_ret_s40((S40){ 1, 2, 3, 4, 5 });
    if (s40.a != 11 || s40.b != 22 || s40.c != 33 || s40.d != 44 || s40.e != 55) return 6;

    int64_t vr = pir_variadic_sum(9, (int32_t)12, 34.0, 4000000000LL, (int32_t)100, (int64_t)50, (int32_t)25);
    if (vr != 4000000230LL) return 7;

    MixIF mif = pir_ret_mixif((MixIF){ -10, 2.5f });
    if (mif.a != -3 || mif.b != 4.0f) return 8;

    MixFI mfi = pir_ret_mixfi((MixFI){ 1.5f, 20 });
    if (mfi.a != 4.0f || mfi.b != 11) return 9;

    MixFD mfd = pir_ret_mixfd((MixFD){ 2.5f, 10.5 });
    if (mfd.a != 4.0f || mfd.b != 13.0) return 10;

    F1 f1 = pir_ret_f1((F1){ 4.5f });
    if (f1.a != 7.5f) return 11;

    MixIF ms6 = pir_ret_mixif_slot6(1, 2, 3, 4, 5, 6, (MixIF){ 100, 3.5f });
    if (ms6.a != 121 || ms6.b != 4.0f) return 12;

    return 0;
}

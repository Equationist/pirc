/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Shared minimal bare-metal MCU harness and freestanding frontend stubs
 * for Ada 83, Fortran 77, Modula-2, and Algol 68 embedded tests.
 * Compiled with -ffunction-sections -fdata-sections and linked with
 * pirld --gc-sections alongside runtime/pir_rt_*.{S,c}.
 */

#include <stdint.h>
#include <stddef.h>

extern int putchar(int c);
extern void *memcpy(void *dst, const void *src, size_t n);
extern void *memmove(void *dst, const void *src, size_t n);
extern void *memset(void *dst, int c, size_t n);
extern int memcmp(const void *a, const void *b, size_t n);
extern uint32_t emb_fe_run(void);

/* Pure single-precision IEEE-754 sinf/cosf (no double/libm dependency) */
static float emb_reduce_pi(float x) {
    const float TWO_PI = 6.28318530718f;
    const float PI     = 3.14159265359f;
    int32_t k = (int32_t)(x * 0.15915494309f + (x >= 0.0f ? 0.5f : -0.5f));
    x -= (float)k * TWO_PI;
    if (x >  PI) x -= TWO_PI;
    if (x < -PI) x += TWO_PI;
    return x;
}

float sinf(float x) {
    const float PI = 3.14159265359f;
    const float HALF_PI = 1.57079632679f;
    x = emb_reduce_pi(x);
    if (x >  HALF_PI) x =  PI - x;
    if (x < -HALF_PI) x = -PI - x;
    float x2 = x * x;
    return x * (1.0f + x2 * (-0.16666667f + x2 * (0.0083333310f +
                x2 * (-0.0001984090f + x2 * 2.752556e-6f))));
}

float cosf(float x) {
    return sinf(x + 1.57079632679f);
}

static void print_chk(uint32_t chk) {
    static const char hex[16] = "0123456789abcdef";
    putchar('C'); putchar('H'); putchar('K'); putchar('=');
    putchar('0'); putchar('x');
    for (int sh = 28; sh >= 0; sh -= 4) {
        putchar((int)hex[(chk >> sh) & 0xFu]);
    }
    putchar('\n');
}

int main(void) {
    uint32_t chk = emb_fe_run();
    print_chk(chk);
    return 0;
}

/* ---- Ada 83 minimal bare-metal stubs (checks enabled) ---- */
const int __ada_exc_constraint_error = 1;
const int __ada_exc_program_error    = 2;
const int __ada_exc_storage_error    = 3;

void __ada_raise(void *tag) {
    (void)tag;
    __builtin_trap();
}

void __gnat_last_chance_handler(const char *file, int line) {
    (void)file; (void)line;
    __builtin_trap();
}

#if defined(__arm__)
__attribute__((weak)) void __aeabi_memclr4(void *dst, size_t n) {
    memset(dst, 0, n);
}
__attribute__((weak)) void __aeabi_memclr(void *dst, size_t n) {
    memset(dst, 0, n);
}
__attribute__((weak)) void __aeabi_memmove4(void *dst, const void *src, size_t n) {
    memmove(dst, src, n);
}
__attribute__((weak)) void __aeabi_memcpy4(void *dst, const void *src, size_t n) {
    memcpy(dst, src, n);
}
#endif

static uint8_t ada_ss_buf[32768] __attribute__((aligned(8)));
static int64_t ada_ss_top = 0;

int64_t __ada_ss_mark(void) {
    return ada_ss_top;
}

void *__ada_ss_alloc(int64_t sz, int64_t align) {
    int64_t a = align > 8 ? align : 8;
    int64_t off = (ada_ss_top + a - 1) & ~(a - 1);
    if (off + sz > (int64_t)sizeof(ada_ss_buf)) __builtin_trap();
    ada_ss_top = off + sz;
    return &ada_ss_buf[off];
}

void __ada_ss_release(int64_t mark) {
    ada_ss_top = mark;
}

/* GNAT light-RTS secondary stack & exception stubs sharing ada_ss_buf */
void ada__exceptions__call_last_chance_handler_with_message(const char *msg, int line) {
    (void)msg; (void)line;
    __builtin_trap();
}

uintptr_t system__secondary_stack__ss_mark(void) {
    return (uintptr_t)ada_ss_top;
}

void *system__secondary_stack__ss_allocate(size_t storage_size, size_t alignment) {
    return __ada_ss_alloc((int64_t)storage_size, (int64_t)alignment);
}

void system__secondary_stack__ss_release(uintptr_t mark) {
    ada_ss_top = (int64_t)mark;
}

static uint8_t ada_heap[16384] __attribute__((aligned(8)));
static size_t  ada_hp = 0;

void *__ada_alloc(int64_t sz) {
    size_t n = (sz > 0) ? (size_t)sz : 8u;
    n = (n + 7u) & ~(size_t)7u;
    if (ada_hp + n > sizeof(ada_heap)) __builtin_trap();
    void *p = &ada_heap[ada_hp];
    ada_hp += n;
    return p;
}

void __ada_free(void *p) { (void)p; }
void *__ada_global_master(void) { return NULL; }
void __ada_master_activate_group(void *m, int64_t g) { (void)m; (void)g; }

float __ada_fpow_f32(float base, int32_t exp) {
    float b = base;
    float res = 1.0f;
    uint32_t e = (exp < 0) ? (uint32_t)(-(int64_t)exp) : (uint32_t)exp;
    while (e > 0u) {
        if (e & 1u) res *= b;
        b *= b;
        e >>= 1u;
    }
    if (exp < 0) res = 1.0f / res;
    return res;
}

/* IEEE-754 f64 -> i64 round-half-away-from-zero using pure integer bit ops
 * (zero soft-float double library dependencies on SP-only MCUs). */
int64_t __ada_f64_to_i64_round(double x, int64_t lo, int64_t hi, int32_t chk) {
    union { double d; uint64_t u; } conv;
    conv.d = x;
    uint64_t bits = conv.u;
    int neg = (bits >> 63) != 0u;
    uint64_t absb = bits & UINT64_C(0x7FFFFFFFFFFFFFFF);
    int expb = (int)(absb >> 52);
    uint64_t fracb = absb & UINT64_C(0x000FFFFFFFFFFFFF);
    int64_t v = 0;

    if (expb == 2047) {
        if (chk != 0) __builtin_trap();
        return 0;
    }
    if (expb < 1022) {
        v = 0;
    } else if (expb == 1022) {
        v = neg ? -1 : 1;
    } else if (expb >= 1086) {
        if (neg && expb == 1086 && fracb == 0u) {
            v = INT64_MIN;
        } else {
            if (chk != 0) __builtin_trap();
            return neg ? INT64_MIN : INT64_MAX;
        }
    } else {
        uint64_t sig = fracb | (UINT64_C(1) << 52);
        uint64_t mag;
        if (expb < 1075) {
            int sh = 1075 - expb;
            mag = (sig >> sh) + ((sig >> (sh - 1)) & 1u);
        } else {
            mag = sig << (expb - 1075);
        }
        v = neg ? -(int64_t)mag : (int64_t)mag;
    }
    if (chk != 0 && (v < lo || v > hi)) __builtin_trap();
    return v;
}

/* ---- Modula-2 minimal bare-metal HALT stub ---- */
void M2__M2RT__Halt(void) {
    __builtin_trap();
}

/* ---- Fortran 77 minimal bare-metal bounds-check stub (-C) ---- */
int s_rnge(char *varn, int offset, char *procn, int line) {
    (void)varn; (void)offset; (void)procn; (void)line;
    __builtin_trap();
}

/* ---- Algol 68 minimal bare-metal runtime stubs (checks enabled) ---- */
#if UINTPTR_MAX <= 0xffffffffu
typedef int32_t a68_int_t;
#else
typedef int64_t a68_int_t;
#endif

static uint8_t a68_heap[131072] __attribute__((aligned(8)));
static size_t  a68_hp = 0;

void *__a68_alloc(a68_int_t sz) {
    size_t n = (sz > 0) ? (size_t)sz : 8u;
    n = (n + 7u) & ~(size_t)7u;
    if (a68_hp + n > sizeof(a68_heap)) __builtin_trap();
    void *p = &a68_heap[a68_hp];
    a68_hp += n;
    return p;
}

void *__a68_alloc_zero(a68_int_t sz) {
    size_t n = (sz > 0) ? (size_t)sz : 8u;
    void *p = __a68_alloc((a68_int_t)n);
    memset(p, 0, n);
    return p;
}

void *__a68_memmove(void *dst, const void *src, a68_int_t n) {
    if (n > 0) memmove(dst, src, (size_t)n);
    return dst;
}

void __a68_trap_bounds(a68_int_t idx, a68_int_t lo, a68_int_t hi) {
    (void)idx; (void)lo; (void)hi;
    __builtin_trap();
}

void __a68_trap_divzero(void) {
    __builtin_trap();
}

typedef struct {
    void     *ptr;
    a68_int_t len;
} A68EmbVec;

a68_int_t __a68_str_cmp(A68EmbVec a, A68EmbVec b) {
    a68_int_t la = (a.ptr && a.len > 0) ? a.len : 0;
    a68_int_t lb = (b.ptr && b.len > 0) ? b.len : 0;
    a68_int_t ml = (la < lb) ? la : lb;
    if (ml > 0) {
        int c = memcmp(a.ptr, b.ptr, (size_t)ml);
        if (c != 0) return (c < 0) ? -1 : 1;
    }
    if (la < lb) return -1;
    if (la > lb) return 1;
    return 0;
}

/* ---- GCC ga68 minimal bare-metal runtime stubs (bounds checks enabled) ---- */
void _libga68_bounds(const char *file, unsigned int line, int idx, int lo, int hi) {
    (void)file; (void)line; (void)idx; (void)lo; (void)hi;
    __builtin_trap();
}

void *_libga68_malloc(size_t sz) {
    return __a68_alloc((a68_int_t)sz);
}

/* ---- GCC gm2 minimal bare-metal module registration stubs ---- */
void m2pim_M2RTS_RegisterModule(const char *name, const char *lib,
                                void (*init)(void), void (*fini)(void),
                                void (*deps)(void)) {
    (void)name; (void)lib; (void)init; (void)fini; (void)deps;
}

void m2pim_M2RTS_RequestDependant(const char *m, const char *d) {
    (void)m; (void)d;
}

void m2pim_M2RTS_HALT(int exitcode) {
    (void)exitcode;
    __builtin_trap();
}

#if defined(__arm__)
__attribute__((weak)) void __aeabi_unwind_cpp_pr0(void) { __builtin_trap(); }
__attribute__((weak)) void __aeabi_unwind_cpp_pr1(void) { __builtin_trap(); }
#if defined(__ARM_ARCH_7EM__)
extern uint64_t __udivdi3(uint64_t a, uint64_t b);
extern uint64_t __umoddi3(uint64_t a, uint64_t b);
extern int64_t  __divdi3(int64_t a, int64_t b);
extern int64_t  __moddi3(int64_t a, int64_t b);

__attribute__((used)) void __emb_t2_uldivmod_out(uint64_t a, uint64_t b, uint64_t *out) {
    out[0] = __udivdi3(a, b);
    out[1] = __umoddi3(a, b);
}
__attribute__((used)) void __emb_t2_ldivmod_out(int64_t a, int64_t b, int64_t *out) {
    out[0] = __divdi3(a, b);
    out[1] = __moddi3(a, b);
}
__attribute__((weak, naked)) void __aeabi_uldivmod(void) {
    __asm__ volatile(
        "push {r4, lr}\n"
        "sub sp, sp, #24\n"
        "add r4, sp, #8\n"
        "str r4, [sp, #0]\n"
        "bl __emb_t2_uldivmod_out\n"
        "ldr r0, [sp, #8]\n"
        "ldr r1, [sp, #12]\n"
        "ldr r2, [sp, #16]\n"
        "ldr r3, [sp, #20]\n"
        "add sp, sp, #24\n"
        "pop {r4, pc}\n"
    );
}
__attribute__((weak, naked)) void __aeabi_ldivmod(void) {
    __asm__ volatile(
        "push {r4, lr}\n"
        "sub sp, sp, #24\n"
        "add r4, sp, #8\n"
        "str r4, [sp, #0]\n"
        "bl __emb_t2_ldivmod_out\n"
        "ldr r0, [sp, #8]\n"
        "ldr r1, [sp, #12]\n"
        "ldr r2, [sp, #16]\n"
        "ldr r3, [sp, #20]\n"
        "add sp, sp, #24\n"
        "pop {r4, pc}\n"
    );
}
#endif
#endif

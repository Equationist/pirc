/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * Minimal native host runtime for PIR:
 *   1. Shadow-stack exception unwinder (__pir_exc_head, __pir_setjmp, __pir_unwind_resume)
 *   2. Portable 128-bit division/remainder helpers (__pir_divti3, __pir_udivti3,
 *      __pir_modti3, __pir_umodti3) — namespaced to never collide with libgcc/compiler-rt.
 *
 * Canonical frame layout (matches lower/exceptions.c):
 *   offset 0:               struct PirExcFrame *prev;
 *   offset sizeof(void *):  void *exn;
 *   offset 2*sizeof(void*): jmp_buf jb; (384 bytes reserved on stack; 656 on PPC64)
 */
#include <setjmp.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__powerpc64__)
#define PIR_EXC_JB_BYTES 656u
#else
#define PIR_EXC_JB_BYTES 384u
#endif

typedef struct PirExcFrame {
    struct PirExcFrame *prev;
    void               *exn;
    union {
        jmp_buf  jb;
        uint64_t pad[PIR_EXC_JB_BYTES / sizeof(uint64_t)];
    } jb_u;
} PirExcFrame;

typedef char pir_exc_frame_jmpbuf_check[(sizeof(jmp_buf) <= PIR_EXC_JB_BYTES) ? 1 : -1];
typedef char pir_exc_frame_jb_off_check[(offsetof(PirExcFrame, jb_u) == 2u * sizeof(void *)) ? 1 : -1];

/* Shared TLS shadow-stack head (weak so PIR modules can also emit a weak zeroinit definition). */
#if defined(_MSC_VER)
__declspec(thread) PirExcFrame *__pir_exc_head = NULL;
#elif defined(__APPLE__) || defined(__GNUC__) || defined(__clang__)
__attribute__((weak)) __thread PirExcFrame *__pir_exc_head = NULL;
#else
_Thread_local PirExcFrame *__pir_exc_head = NULL;
#endif

/*
 * __pir_setjmp MUST NOT establish its own stack frame before calling _setjmp,
 * otherwise returning from __pir_setjmp would invalidate the saved SP/LR.
 */
#if defined(__APPLE__) && defined(__aarch64__)
__asm__(
    ".text\n"
    ".globl ___pir_setjmp\n"
    ".p2align 2\n"
    "___pir_setjmp:\n"
    "    b __setjmp\n"
);
#elif defined(__APPLE__) && defined(__x86_64__)
__asm__(
    ".text\n"
    ".globl ___pir_setjmp\n"
    "___pir_setjmp:\n"
    "    jmp __setjmp\n"
);
#elif defined(_WIN32) && defined(__x86_64__)
__asm__(
    ".text\n"
    ".globl __pir_setjmp\n"
    "__pir_setjmp:\n"
    "    xor %edx, %edx\n"
    "    jmp _setjmp\n"
);
#elif defined(_WIN32) && defined(__aarch64__)
__asm__(
    ".text\n"
    ".globl __pir_setjmp\n"
    ".p2align 2\n"
    "__pir_setjmp:\n"
    "    mov x1, #0\n"
    "    b _setjmp\n"
);
#elif defined(__aarch64__) || defined(__loongarch__) || \
      defined(__powerpc64__) || defined(__powerpc__) || defined(__arm__)
__asm__(
    ".text\n"
    ".globl __pir_setjmp\n"
    ".p2align 2\n"
    "__pir_setjmp:\n"
    "    b _setjmp\n"
);
#elif defined(__x86_64__) || defined(__i386__)
__asm__(
    ".text\n"
    ".globl __pir_setjmp\n"
    "__pir_setjmp:\n"
    "    jmp _setjmp\n"
);
#elif defined(__riscv)
__asm__(
    ".text\n"
    ".globl __pir_setjmp\n"
    ".p2align 2\n"
    "__pir_setjmp:\n"
    "    tail _setjmp\n"
);
#elif defined(__s390x__)
__asm__(
    ".text\n"
    ".globl __pir_setjmp\n"
    ".p2align 2\n"
    "__pir_setjmp:\n"
    "    jg _setjmp\n"
);
#elif defined(__sparc__)
__asm__(
    ".text\n"
    ".globl __pir_setjmp\n"
    ".p2align 2\n"
    "__pir_setjmp:\n"
    "    ba _setjmp\n"
    "    nop\n"
);
#elif defined(__mips__)
__asm__(
    ".text\n"
    ".globl __pir_setjmp\n"
    ".p2align 2\n"
    "__pir_setjmp:\n"
    "    j _setjmp\n"
    "    nop\n"
);
#else
#error "Unsupported target architecture for __pir_setjmp"
#endif

#if defined(_WIN32)
#define PIR_LONGJMP(jb, val) longjmp((jb), (val))
#else
#define PIR_LONGJMP(jb, val) _longjmp((jb), (val))
#endif

typedef struct {
    int32_t  start_rel;
    int32_t  end_rel;
    uint32_t lpad_id;
} PirLsdaEntry;

typedef struct {
    uint32_t     count;
    PirLsdaEntry entries[1];
} PirLsdaTable;

void __pir_unwind_resume(void *exn);
void __pir_unwind_resume(void *exn) {
#if defined(__GNUC__) || defined(__clang__)
    void **start_fp = (void **)__builtin_frame_address(0);
#endif
    PirExcFrame *top = __pir_exc_head;
    while (top != NULL) {
        uintptr_t raw_prev = (uintptr_t)top->prev;
        PirExcFrame *prev = (PirExcFrame *)(raw_prev & ~(uintptr_t)1u);
        if ((raw_prev & (uintptr_t)1u) == 0u) {
            /* Standard shadow-stack frame: pop and jump to landing pad. */
            __pir_exc_head = prev;
            top->exn = exn;
            PIR_LONGJMP(top->jb_u.jb, 1);
        }
        /* Table-based unwind frame: inspect exact call-site return PC of `top`'s frame. */
        const PirLsdaTable *lsda = NULL;
        memcpy(&lsda, (const uint8_t *)top + 2u * sizeof(void *) + PIR_EXC_JB_BYTES, sizeof(lsda));
        int lpad_val = 0;
        if (lsda && lsda->count > 0u) {
            uintptr_t base = (uintptr_t)lsda;
            uintptr_t top_addr = (uintptr_t)top;
#if defined(__GNUC__) || defined(__clang__)
            void **fp = start_fp;
            for (int depth = 0; depth < 4096 && fp != NULL && ((uintptr_t)fp & 7u) == 0u; ++depth) {
                void **next_fp = (void **)fp[0];
                if ((uintptr_t)next_fp > top_addr) {
                    uintptr_t ret_pc = (uintptr_t)fp[1];
                    for (uint32_t i = 0u; i < lsda->count; ++i) {
                        uintptr_t lo = base + (uintptr_t)(intptr_t)lsda->entries[i].start_rel;
                        uintptr_t hi = base + (uintptr_t)(intptr_t)lsda->entries[i].end_rel;
                        if (ret_pc > lo && ret_pc <= hi) {
                            lpad_val = (int)lsda->entries[i].lpad_id;
                            break;
                        }
                    }
                    break;
                }
                if (next_fp <= fp) break;
                fp = next_fp;
            }
#endif
        }
        if (lpad_val > 0) {
            top->exn = exn;
            PIR_LONGJMP(top->jb_u.jb, lpad_val);
        }
        /* Unmatched (e.g. `resume` inside catch block): pop and continue walking up. */
        __pir_exc_head = prev;
        top = prev;
    }
    fprintf(stderr, "pir_rt: unhandled exception (%p)\n", exn);
    abort();
}

/* =========================================================================
 * Portable 128-bit Division / Remainder Helpers (__pir_*ti3)
 * ========================================================================= */

typedef struct {
#if defined(__BYTE_ORDER__) && defined(__ORDER_BIG_ENDIAN__) && \
    (__BYTE_ORDER__ == __ORDER_BIG_ENDIAN__)
    uint64_t hi;
    uint64_t lo;
#else
    uint64_t lo;
    uint64_t hi;
#endif
} PirU128;

static void pir_u128_neg(uint64_t *lo, uint64_t *hi) {
    uint64_t nlo = ~(*lo) + 1u;
    uint64_t nhi = ~(*hi) + (nlo == 0u ? 1u : 0u);
    *lo = nlo;
    *hi = nhi;
}

static void pir_u128_divmod(uint64_t alo, uint64_t ahi,
                            uint64_t blo, uint64_t bhi,
                            uint64_t *qlo, uint64_t *qhi,
                            uint64_t *rlo, uint64_t *rhi) {
    uint64_t ql = 0u, qh = 0u, rl = 0u, rh = 0u;
    for (int i = 127; i >= 0; --i) {
        rh = (rh << 1u) | (rl >> 63u);
        rl = (rl << 1u) | ((i >= 64) ? ((ahi >> (i - 64)) & 1u) : ((alo >> i) & 1u));
        if (rh > bhi || (rh == bhi && rl >= blo)) {
            uint64_t borrow = (rl < blo) ? 1u : 0u;
            rl -= blo;
            rh -= bhi + borrow;
            if (i >= 64) {
                qh |= (uint64_t)1u << (i - 64);
            } else {
                ql |= (uint64_t)1u << i;
            }
        }
    }
    *qlo = ql; *qhi = qh; *rlo = rl; *rhi = rh;
}

static void pir_ti3_common(PirU128 *out, uint64_t alo, uint64_t ahi,
                           uint64_t blo, uint64_t bhi,
                           int is_signed, int want_rem) {
    int neg_a = 0, neg_b = 0;
    if (is_signed) {
        if ((ahi >> 63u) != 0u) { neg_a = 1; pir_u128_neg(&alo, &ahi); }
        if ((bhi >> 63u) != 0u) { neg_b = 1; pir_u128_neg(&blo, &bhi); }
    }
    uint64_t ql, qh, rl, rh;
    pir_u128_divmod(alo, ahi, blo, bhi, &ql, &qh, &rl, &rh);
    uint64_t lo = want_rem ? rl : ql;
    uint64_t hi = want_rem ? rh : qh;
    if (is_signed && (want_rem ? neg_a : (neg_a != neg_b))) {
        pir_u128_neg(&lo, &hi);
    }
    out->lo = lo;
    out->hi = hi;
}

void __pir_divti3(PirU128 *out, uint64_t alo, uint64_t ahi, uint64_t blo, uint64_t bhi);
void __pir_udivti3(PirU128 *out, uint64_t alo, uint64_t ahi, uint64_t blo, uint64_t bhi);
void __pir_modti3(PirU128 *out, uint64_t alo, uint64_t ahi, uint64_t blo, uint64_t bhi);
void __pir_umodti3(PirU128 *out, uint64_t alo, uint64_t ahi, uint64_t blo, uint64_t bhi);

void __pir_divti3(PirU128 *out, uint64_t alo, uint64_t ahi, uint64_t blo, uint64_t bhi)  { pir_ti3_common(out, alo, ahi, blo, bhi, 1, 0); }
void __pir_udivti3(PirU128 *out, uint64_t alo, uint64_t ahi, uint64_t blo, uint64_t bhi) { pir_ti3_common(out, alo, ahi, blo, bhi, 0, 0); }
void __pir_modti3(PirU128 *out, uint64_t alo, uint64_t ahi, uint64_t blo, uint64_t bhi)  { pir_ti3_common(out, alo, ahi, blo, bhi, 1, 1); }
void __pir_umodti3(PirU128 *out, uint64_t alo, uint64_t ahi, uint64_t blo, uint64_t bhi) { pir_ti3_common(out, alo, ahi, blo, bhi, 0, 1); }

/* =========================================================================
 * 3. Portable 128-bit Atomic Helpers (__pir_atomic_*_16)
 * ========================================================================= */

static volatile int pir_atomic16_locks[64];

static volatile int *pir_a16_lock(const void *p) {
    uintptr_t u = (uintptr_t)p;
    return &pir_atomic16_locks[(u >> 4u) & 63u];
}

static void pir_a16_acquire(volatile int *lk) {
    while (__sync_lock_test_and_set(lk, 1) != 0) {}
}

static void pir_a16_release(volatile int *lk) {
    __sync_lock_release(lk);
}

void __pir_atomic_load_16(const void *ptr, void *out, int32_t order);
void __pir_atomic_store_16(void *ptr, const void *val, int32_t order);
void __pir_atomic_rmw_16(int32_t op, void *ptr, const void *val, void *out, int32_t order);
uint8_t __pir_atomic_cmpxchg_16(void *ptr, const void *exp, const void *des, void *out,
                                int32_t succ_ord, int32_t fail_ord);

void __pir_atomic_load_16(const void *ptr, void *out, int32_t order) {
    (void)order;
    volatile int *lk = pir_a16_lock(ptr);
    pir_a16_acquire(lk);
    memcpy(out, ptr, 16u);
    pir_a16_release(lk);
}

void __pir_atomic_store_16(void *ptr, const void *val, int32_t order) {
    (void)order;
    volatile int *lk = pir_a16_lock(ptr);
    pir_a16_acquire(lk);
    memcpy(ptr, val, 16u);
    pir_a16_release(lk);
}

void __pir_atomic_rmw_16(int32_t op, void *ptr, const void *val, void *out, int32_t order) {
    (void)order;
    volatile int *lk = pir_a16_lock(ptr);
    pir_a16_acquire(lk);
    uint64_t o[2], v[2], n[2];
    memcpy(o, ptr, 16u);
    memcpy(v, val, 16u);
    memcpy(out, o, 16u);
    n[0] = o[0]; n[1] = o[1];
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
    if (op == 0)      { n[1] = o[1] + v[1]; n[0] = o[0] + v[0] + (n[1] < o[1] ? 1u : 0u); }
    else if (op == 1) { n[1] = o[1] - v[1]; n[0] = o[0] - v[0] - (o[1] < v[1] ? 1u : 0u); }
#else
    if (op == 0)      { n[0] = o[0] + v[0]; n[1] = o[1] + v[1] + (n[0] < o[0] ? 1u : 0u); }
    else if (op == 1) { n[0] = o[0] - v[0]; n[1] = o[1] - v[1] - (o[0] < v[0] ? 1u : 0u); }
#endif
    else if (op == 2) { n[0] = o[0] & v[0]; n[1] = o[1] & v[1]; }
    else if (op == 3) { n[0] = o[0] | v[0]; n[1] = o[1] | v[1]; }
    else if (op == 4) { n[0] = o[0] ^ v[0]; n[1] = o[1] ^ v[1]; }
    else if (op == 5) { n[0] = v[0];        n[1] = v[1];        }
    memcpy(ptr, n, 16u);
    pir_a16_release(lk);
}

uint8_t __pir_atomic_cmpxchg_16(void *ptr, const void *exp, const void *des, void *out,
                                int32_t succ_ord, int32_t fail_ord) {
    (void)succ_ord; (void)fail_ord;
    volatile int *lk = pir_a16_lock(ptr);
    pir_a16_acquire(lk);
    uint8_t cur[16];
    memcpy(cur, ptr, 16u);
    memcpy(out, cur, 16u);
    uint8_t ok = (memcmp(cur, exp, 16u) == 0) ? 1u : 0u;
    if (ok) memcpy(ptr, des, 16u);
    pir_a16_release(lk);
    return ok;
}

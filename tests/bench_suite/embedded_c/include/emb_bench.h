/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Shared freestanding embedded benchmark header.
 * Automatically scales buffer/iteration presets for 8/16-bit MCUs (AVR 8 KiB SRAM,
 * MSP430 64 KiB) vs 32-bit MCUs (Cortex-M0, Cortex-M4F, RV32EC, RV32IMAC, RV32IMAFC).
 */

#ifndef _EMB_BENCH_H
#define _EMB_BENCH_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#if defined(__AVR__)
extern void _pir_avr_putc(int c);
static inline void emb_putc(int c) { _pir_avr_putc(c); }
#elif defined(__MSP430__)
extern void __pir_msp430_putc(int c);
static inline void emb_putc(int c) { __pir_msp430_putc(c); }
#else
extern int putchar(int c);
static inline void emb_putc(int c) { (void)putchar(c); }
#endif

#if defined(__AVR__) || defined(__MSP430__)
#define EMB_TINY 1
#else
#define EMB_TINY 0
#endif

static inline uint32_t emb_fnv1a_u32(uint32_t h, uint32_t v) {
    h ^= (v & 0xFFu);        h *= UINT32_C(16777619);
    h ^= ((v >> 8) & 0xFFu); h *= UINT32_C(16777619);
    h ^= ((v >> 16) & 0xFFu);h *= UINT32_C(16777619);
    h ^= ((v >> 24) & 0xFFu);h *= UINT32_C(16777619);
    return h;
}

static inline uint32_t emb_fnv1a_bytes(const uint8_t *p, size_t n, uint32_t h) {
    if (h == 0u) h = UINT32_C(2166136261);
    for (size_t i = 0; i < n; ++i) {
        h ^= (uint32_t)p[i];
        h *= UINT32_C(16777619);
    }
    return h;
}

static inline void emb_print_chk(uint32_t chk) {
    static const char hex[16] = {
        '0','1','2','3','4','5','6','7','8','9','a','b','c','d','e','f'
    };
    emb_putc('C'); emb_putc('H'); emb_putc('K'); emb_putc('=');
    emb_putc('0'); emb_putc('x');
    for (int sh = 28; sh >= 0; sh -= 4) {
        emb_putc(hex[(chk >> sh) & 0xFu]);
    }
    emb_putc('\n');
}

#endif /* _EMB_BENCH_H */

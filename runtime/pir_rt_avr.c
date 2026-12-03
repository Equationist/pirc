/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Freestanding C99 runtime for bare-metal AVR (ATmega1280, QEMU -M mega).
 */

#include <stdint.h>

extern void _pir_avr_exit(int16_t code) __attribute__((noreturn));
extern void _pir_avr_putc(int16_t ch);

static inline uint8_t pir_avr_irq_save(void) {
    uint8_t sreg;
    __asm__ volatile("in %0, 0x3f\n\tcli" : "=r"(sreg) :: "memory");
    return sreg;
}

static inline void pir_avr_irq_restore(uint8_t sreg) {
    __asm__ volatile("out 0x3f, %0" :: "r"(sreg) : "memory");
}

#define PIR_RT_PUTC(ch)         _pir_avr_putc((int16_t)(ch))
#define PIR_RT_EXIT(code)       _pir_avr_exit((int16_t)(code))
#define PIR_RT_LONGJMP_VAL_T    int16_t
#define PIR_RT_INT_IS_I32       1
#define PIR_RT_EXC_JB_BYTES     32u
#define PIR_RT_HEAP_ALIGN       1u
#define PIR_RT_HEAP_HDR_SZ      2u
#define PIR_RT_NEED_HI3         1
#define PIR_RT_NEED_SI3         1
#define PIR_RT_NEED_DI3         1
#define PIR_RT_NEED_MUL32_64    1
#define PIR_RT_MUL32(a, b)      __mulsi3((a), (b))
#define PIR_RT_MUL64(a, b)      __muldi3((a), (b))
#define PIR_RT_NEED_SOFTFP      1
#define PIR_RT_SOFT_FLOAT       1
#define PIR_RT_NEED_ATOMIC4     1
#define PIR_RT_NEED_ATOMIC8     1
#define PIR_RT_ATOMIC_LOCK(p)   (void)(p); uint8_t pir_sreg_ = pir_avr_irq_save()
#define PIR_RT_ATOMIC_UNLOCK()  pir_avr_irq_restore(pir_sreg_)

#include "pir_rt_bare_common.h"

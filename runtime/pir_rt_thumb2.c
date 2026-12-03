/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Freestanding C99 runtime helpers for bare-metal ARM Thumb-2 (Cortex-M7 MPS2-AN500).
 */

#include <stdint.h>

extern void __pir_t2_exit(int code) __attribute__((noreturn));
extern void __pir_t2_putc(int ch);

static inline uint32_t pir_t2_irq_save(void) {
    uint32_t pm;
    __asm__ volatile("mrs %0, primask\n\tcpsid i\n\tdmb ish" : "=r"(pm) :: "memory");
    return pm;
}

static inline void pir_t2_irq_restore(uint32_t pm) {
    __asm__ volatile("dmb ish\n\tmsr primask, %0" :: "r"(pm) : "memory");
}

#define PIR_RT_PUTC(ch)         __pir_t2_putc((int)(ch))
#define PIR_RT_EXIT(code)       __pir_t2_exit((int)(code))
#define PIR_RT_NEED_DI3         1
#define PIR_RT_NEED_ATOMIC8     1
#define PIR_RT_ATOMIC_LOCK(p)   (void)(p); uint32_t pir_pm_ = pir_t2_irq_save()
#define PIR_RT_ATOMIC_UNLOCK()  pir_t2_irq_restore(pir_pm_)

#include "pir_rt_bare_common.h"

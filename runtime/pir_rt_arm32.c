/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Freestanding C99 runtime helpers for bare-metal ARM32 (ARMv7-A A32 + VFPv3-D16, QEMU -M virt).
 */

extern void __pir_arm32_exit(int code) __attribute__((noreturn));
extern void __pir_arm32_putc(int ch);

static inline void pir_arm32_dmb(void) {
    __asm__ volatile("dmb ish" ::: "memory");
}

#define PIR_RT_PUTC(ch)         __pir_arm32_putc((int)(ch))
#define PIR_RT_EXIT(code)       __pir_arm32_exit((int)(code))
#define PIR_RT_EXC_TLS          1
#define PIR_RT_NEED_DI3         1
#define PIR_RT_NEED_ATOMIC8     1
#define PIR_RT_ATOMIC_LOCK(p)   do { (void)(p); pir_arm32_dmb(); } while (0)
#define PIR_RT_ATOMIC_UNLOCK()  pir_arm32_dmb()

#include "pir_rt_bare_common.h"

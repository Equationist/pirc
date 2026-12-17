/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Freestanding C99 runtime helpers for bare-metal RISC-V RV32EC (riscv32ec-unknown-elf).
 * No M, A, F, or D extensions; uses IRQ-masked mstatus CSR for 64-bit atomics.
 */

#include <stdint.h>

extern void _pir_rv32ec_exit(int code) __attribute__((noreturn));
extern void _pir_rv32ec_putc(int ch);

static inline uint32_t pir_rv32ec_irq_save(void) {
    uint32_t ms;
    __asm__ volatile("csrrci %0, mstatus, 8" : "=r"(ms) :: "memory");
    return ms;
}

static inline void pir_rv32ec_irq_restore(uint32_t ms) {
    __asm__ volatile("csrw mstatus, %0" :: "r"(ms) : "memory");
}

#define PIR_RT_PUTC(ch)         _pir_rv32ec_putc((int)(ch))
#define PIR_RT_EXIT(code)       _pir_rv32ec_exit((int)(code))
#define PIR_RT_EXC_TLS          1
#define PIR_RT_HEAP_ALIGN       4u
#define PIR_RT_HEAP_HDR_SZ      8u
#define PIR_RT_NEED_SI3         1
#define PIR_RT_NEED_DI3         1
#define PIR_RT_NEED_MUL32_64    1
#define PIR_RT_NEED_DI_SHIFTS   1
#define PIR_RT_NEED_SOFTFP      1
#define PIR_RT_SOFT_FLOAT       1
#define PIR_RT_NEED_ATOMIC8     1
#define PIR_RT_ATOMIC_LOCK(p)   (void)(p); uint32_t pir_ms_ = pir_rv32ec_irq_save()
#define PIR_RT_ATOMIC_UNLOCK()  pir_rv32ec_irq_restore(pir_ms_)

#include "pir_rt_bare_common.h"

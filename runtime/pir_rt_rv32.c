/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Freestanding C99 runtime helpers for bare-metal RISC-V 32-bit (riscv32-unknown-elf).
 */

extern void _pir_rv32_exit(int code) __attribute__((noreturn));
extern void _pir_rv32_putc(int ch);

#define PIR_RT_PUTC(ch)          _pir_rv32_putc((int)(ch))
#define PIR_RT_EXIT(code)        _pir_rv32_exit((int)(code))
#define PIR_RT_EXC_TLS           1
#define PIR_RT_NEED_DI3          1
#define PIR_RT_NEED_ATOMIC8      1
#define PIR_RT_ATOMIC8_SPINLOCK  1

#include "pir_rt_bare_common.h"

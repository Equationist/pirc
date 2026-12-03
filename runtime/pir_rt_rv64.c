/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Freestanding C99 runtime helpers for bare-metal RISC-V 64-bit (riscv64-unknown-elf).
 */

extern void _pir_rv64_exit(int code) __attribute__((noreturn));
extern void _pir_rv64_putc(int ch);

#define PIR_RT_PUTC(ch)    _pir_rv64_putc((int)(ch))
#define PIR_RT_EXIT(code)  _pir_rv64_exit((int)(code))
#define PIR_RT_EXC_TLS     1

#include "pir_rt_bare_common.h"

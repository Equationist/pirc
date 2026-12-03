/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Freestanding C99 runtime helpers for bare-metal SPARCv9 64-bit Big-Endian
 * (sparc64-unknown-elf on QEMU sun4u).
 */

extern void _pir_sparc64_exit(int code) __attribute__((noreturn));
extern void _pir_sparc64_putc(int ch);

#define PIR_RT_PUTC(ch)    _pir_sparc64_putc((int)(ch))
#define PIR_RT_EXIT(code)  _pir_sparc64_exit((int)(code))

#include "pir_rt_bare_common.h"

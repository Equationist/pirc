/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Freestanding C99 runtime helpers for bare-metal SPARCv8 32-bit Big-Endian
 * (sparc-unknown-elf on QEMU leon3_generic).
 */

extern void _pir_sparc32_exit(int code) __attribute__((noreturn));
extern void _pir_sparc32_putc(int ch);

#define PIR_RT_PUTC(ch)        _pir_sparc32_putc((int)(ch))
#define PIR_RT_EXIT(code)      _pir_sparc32_exit((int)(code))
#define PIR_RT_NEED_DI3        1
#define PIR_RT_NEED_DI_SHIFTS  1
#define PIR_RT_NEED_FIXDFDI    1
#define PIR_RT_NEED_ATOMIC8    1

#include "pir_rt_bare_common.h"

/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Freestanding bare-metal PowerPC 64-bit Little-Endian runtime for QEMU pseries (x-vof=on).
 */

extern int  _pir_ppc64_putchar(int ch);
extern void _pir_ppc64_halt(void) __attribute__((noreturn));

void _pir_ppc64_exit(int code) __attribute__((noreturn));

#define PIR_RT_PUTC(ch)          _pir_ppc64_putchar((int)(ch))
#define PIR_RT_EXIT(code)        _pir_ppc64_exit((int)(code))
#define PIR_RT_EXIT_NO_MASK      1
#define PIR_RT_EXC_JB_BYTES      656u
#define PIR_RT_UNWIND_EXIT_CODE  134
#define PIR_RT_ABORT_EXIT_CODE   134

#include "pir_rt_bare_common.h"

void _pir_ppc64_exit(int code) {
    printf("<<PIR_EXIT:%d>>\n", code & 0xFF);
    _pir_ppc64_halt();
}

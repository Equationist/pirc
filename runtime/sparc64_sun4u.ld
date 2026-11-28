/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Bare-metal SPARCv9 (QEMU -M sun4u, MMU off, 128MB physical RAM at 0x00000000).
 * Loaded directly at 0x00100000 via `-device loader,file=prog.elf` and entered
 * from a 44-byte PROM reset trampoline at 0x1fff0000020.
 */

ENTRY(_start)

SECTIONS
{
    . = 0x00100000;

    .text : {
        *(.text.boot)
        *(.text .text.*)
    }

    .rodata : ALIGN(16) {
        *(.rodata .rodata.*)
    }

    .data : ALIGN(16) {
        *(.data .data.* .tdata .tdata.*)
    }

    .bss (NOLOAD) : ALIGN(16) {
        __bss_start = .;
        *(.bss .bss.* .tbss .tbss.* COMMON)
        . = ALIGN(16);
        __bss_end = .;
    }

    . = ALIGN(4096);
    __heap_start = .;
    __heap_end   = 0x06000000;
    _stack_top   = 0x07FF0000;
}

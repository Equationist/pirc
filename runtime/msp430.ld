/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Bare-metal TI MSP430 64 KiB flat Von Neumann linker script.
 *   0x0000..0x01FF : MMIO (0x0020 putc, 0x0022 exit)
 *   0x0200..0x1FFF : .text + .rodata + .data + .bss + heap (grows up)
 *   ..0xFDFF       : stack (grows down from 0xFE00)
 */
ENTRY(_start)

SECTIONS {
    . = 0x0200;

    .text : {
        *(.text.boot)
        *(.text .text.*)
    }

    .rodata : ALIGN(2) {
        *(.rodata .rodata.*)
    }

    .data : ALIGN(2) {
        *(.data .data.*)
    }

    .bss (NOLOAD) : ALIGN(2) {
        __bss_start = .;
        *(.bss .bss.*)
        *(COMMON)
        . = ALIGN(2);
        __bss_end = .;
    }

    . = ALIGN(2);
    __heap_start = .;
    __heap_end   = 0xE000;
    __stack_top  = 0xFE00;
}

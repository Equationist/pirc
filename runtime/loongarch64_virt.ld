/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Bare-metal LoongArch64 linker script for QEMU virt (128 MiB RAM at 0x0,
 * boot_info reserved at 0x0..0x100000; kernel image loaded at 0x00200000).
 */

ENTRY(_start)

SECTIONS
{
    . = 0x00200000;

    .text : ALIGN(4096) {
        *(.text.startup*)
        *(.text*)
    }

    .rodata : ALIGN(4096) {
        *(.rodata*)
    }

    .data : ALIGN(4096) {
        *(.data*)
        *(.sdata*)
    }

    .bss : ALIGN(16) {
        __bss_start = .;
        *(.bss*)
        *(.sbss*)
        *(COMMON)
        . = ALIGN(16);
        __bss_end = .;
    }

    . = ALIGN(4096);
    __heap_start = .;
    __heap_end   = 0x07000000;
    __stack_top  = 0x07FF0000;
}

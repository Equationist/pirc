/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Linker script for QEMU ARM MPS2-AN505 (Cortex-M33, ARMv8-M Mainline / Baseline).
 *   FLASH : 0x10000000 .. 0x103FFFFF (4 MiB)
 *   RAM   : 0x38000000 .. 0x381FFFFF (2 MiB)
 */

ENTRY(_start)

MEMORY
{
    FLASH (rx)  : ORIGIN = 0x10000000, LENGTH = 4M
    RAM   (rwx) : ORIGIN = 0x38000000, LENGTH = 2M
}

SECTIONS
{
    .text : ALIGN(4)
    {
        KEEP(*(.vectors))
        *(.text .text.*)
        *(.rodata .rodata.*)
        . = ALIGN(4);
    } > FLASH

    .data : ALIGN(4)
    {
        __data_start = .;
        *(.data .data.*)
        *(.data.rel.ro .data.rel.ro.*)
        . = ALIGN(4);
        __data_end = .;
    } > RAM AT > FLASH

    __data_load = LOADADDR(.data);

    .bss (NOLOAD) : ALIGN(8)
    {
        __bss_start = .;
        *(.bss .bss.*)
        *(COMMON)
        . = ALIGN(8);
        __bss_end = .;
    } > RAM

    __heap_start = ALIGN(8);
    __heap_end   = ORIGIN(RAM) + LENGTH(RAM) - 0x40000; /* Reserve 256 KiB for stack */
    __stack_top  = ORIGIN(RAM) + LENGTH(RAM) - 8;       /* 8-byte aligned SP */
}

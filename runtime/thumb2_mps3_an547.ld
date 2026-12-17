/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Linker script for QEMU ARM MPS3-AN547 (Cortex-M55, ARMv8.1-M / ARMv8-M Mainline + FPv5-D16).
 *   FLASH : 0x00000000 .. 0x0007FFFF (512 KiB)
 *   RAM   : 0x20000000 .. 0x2007FFFF (512 KiB)
 */

ENTRY(_start)

MEMORY
{
    FLASH (rx)  : ORIGIN = 0x00000000, LENGTH = 512K
    RAM   (rwx) : ORIGIN = 0x20000000, LENGTH = 512K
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
    __heap_end   = ORIGIN(RAM) + LENGTH(RAM) - 0x20000; /* Reserve 128 KiB for stack */
    __stack_top  = ORIGIN(RAM) + LENGTH(RAM) - 8;       /* 8-byte aligned SP */
}

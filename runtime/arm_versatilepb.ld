/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Bare-metal ARMv6 / ARMv5TE / ARMv4T linker script for QEMU -M versatilepb
 * (-cpu arm1176 / arm926 / ti925t).
 *   RAM : 0x00010000 .. 0x0400FFFF (64 MiB)
 */

ENTRY(_start)

MEMORY
{
    RAM (rwx) : ORIGIN = 0x00010000, LENGTH = 64M
}

SECTIONS
{
    .text : ALIGN(16)
    {
        KEEP(*(.text.vectors))
        *(.text.boot)
        *(.text .text.*)
    } > RAM

    .rodata : ALIGN(16)
    {
        *(.rodata .rodata.*)
    } > RAM

    .data : ALIGN(16)
    {
        *(.data .data.*)
        *(.data.rel.ro .data.rel.ro.*)
    } > RAM

    .bss (NOLOAD) : ALIGN(16)
    {
        __bss_start = .;
        *(.bss .bss.*)
        *(COMMON)
        . = ALIGN(16);
        __bss_end = .;
    } > RAM

    . = ALIGN(16);
    __heap_start = .;
    __heap_end   = ORIGIN(RAM) + LENGTH(RAM) - 0x100000; /* Reserve 1 MiB for stack */
    __stack_top  = ORIGIN(RAM) + LENGTH(RAM) - 8;        /* 8-byte aligned SP */
}

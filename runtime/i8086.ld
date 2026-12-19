/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Linker script for Intel 8086 Real Mode flat tiny/small model (CS=DS=SS=ES):
 *   0x0000 .. 0x00FF : reserved null-pointer guard / PSP
 *   0x0100 .. 0xFFFF : flat 64 KiB real-mode segment (.text, .rodata, .data, .bss, stack)
 */

ENTRY(_start)

SECTIONS {
    .text 0x0100 : {
        KEEP(*(.text.startup))
        *(.text .text.*)
        . = ALIGN(2);
    }

    .rodata : {
        *(.rodata .rodata.*)
        . = ALIGN(2);
    }

    .data : {
        __data_start = .;
        *(.data.rel.ro .data.rel.ro.*)
        *(.data .data.*)
        *(.tdata .tdata.*)
        . = ALIGN(2);
        __data_end = .;
    }

    .bss (NOLOAD) : {
        __bss_start = .;
        *(.bss .bss.*)
        *(.tbss .tbss.*)
        *(COMMON)
        . = ALIGN(2);
        __bss_end = .;
    }

    __heap_start = __bss_end;
    __stack_top  = 0xFFFE;

    /DISCARD/ : {
        *(.comment)
        *(.note.*)
        *(.eh_frame*)
    }
}

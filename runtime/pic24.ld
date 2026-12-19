/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Linker script for Microchip PIC24 (pic24-unknown-elf, EM_DSPIC = 118):
 *   FLASH (rx) : ELF VMA 0x000400 .. 0x03FFFF (PC = VMA >> 1 -> 0x0200 .. 0x1FFFF, 64K insns)
 *   SRAM  (rw) : ELF VMA 0x800800 .. 0x807DFF (Harvard 0x800000 offset; data addr 0x0800 .. 0x7DFF)
 *   PSV   (r)  : ELF VMA 0x808000 .. 0x80FFFF (PSV 32 KiB flash window; data addr 0x8000 .. 0xFFFF)
 */

ENTRY(_start)

MEMORY {
    FLASH (rx) : ORIGIN = 0x000400, LENGTH = 255K
    SRAM  (rw) : ORIGIN = 0x800800, LENGTH = 28K
    PSV   (r)  : ORIGIN = 0x808000, LENGTH = 32K
}

SECTIONS {
    .text 0x000400 : {
        KEEP(*(.text.startup))
        *(.text .text.*)
        . = ALIGN(4);
    } > FLASH

    .rodata 0x808000 : {
        *(.rodata .rodata.*)
        . = ALIGN(2);
    } > PSV

    .data 0x800800 : {
        __data_start = .;
        *(.data.rel.ro .data.rel.ro.*)
        *(.data .data.*)
        *(.tdata .tdata.*)
        . = ALIGN(2);
        __data_end = .;
    } > SRAM

    .bss (NOLOAD) : {
        __bss_start = .;
        *(.bss .bss.*)
        *(.tbss .tbss.*)
        *(COMMON)
        . = ALIGN(2);
        __bss_end = .;
    } > SRAM

    __heap_start = __bss_end;
    __stack_top  = 0x807400;
    __hw_sp_base = 0x807400;

    /DISCARD/ : {
        *(.comment)
        *(.note.*)
        *(.eh_frame*)
    }
}

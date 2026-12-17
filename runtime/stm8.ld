/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Bare-metal STMicroelectronics STM8S208 linker script (stm8-unknown-elf):
 *   RAM   : 0x0026 .. 0x17FF (6106 bytes; 0x0000..0x0025 reserved for ZP register file)
 *   FLASH : 0x8000 .. 0xFFFF (32 KiB 16-bit directly addressable Von Neumann Flash)
 */

ENTRY(_vectors)

MEMORY {
    RAM   (rw) : ORIGIN = 0x0026, LENGTH = 0x17DA
    FLASH (rx) : ORIGIN = 0x8000, LENGTH = 32K
}

SECTIONS {
    .vectors 0x8000 : {
        KEEP(*(.vectors))
    } > FLASH

    .text : {
        *(.text.startup)
        *(.text .text.*)
        _etext = .;
    } > FLASH

    .rodata : ALIGN(2) {
        *(.rodata .rodata.*)
        *(.data.rel.ro .data.rel.ro.*)
    } > FLASH

    .data : ALIGN(2) {
        __data_start = .;
        *(.data .data.*)
        *(.tdata .tdata.*)
        __data_end = .;
    } > RAM AT> FLASH

    __data_load_start = LOADADDR(.data);

    .bss (NOLOAD) : ALIGN(2) {
        __bss_start = .;
        *(.bss .bss.*)
        *(.tbss .tbss.*)
        *(COMMON)
        __bss_end = .;
    } > RAM

    __stack_top = 0x17FF;

    /DISCARD/ : {
        *(.comment)
        *(.note.*)
        *(.eh_frame*)
    }
}

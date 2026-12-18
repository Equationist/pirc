/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Bare-metal Multiboot1 linker script for QEMU x86_64 (-kernel).
 */
ENTRY(_start)

PHDRS {
    load PT_LOAD FLAGS(7);
    tls  PT_TLS  FLAGS(4);
}

SECTIONS {
    . = 0x00100000;

    .text : {
        *(.multiboot)
        *(.text.boot)
        *(.text .text.*)
    } :load

    .rodata : ALIGN(16) {
        *(.rodata .rodata.*)
    } :load

    .data : ALIGN(16) {
        *(.data .data.*)
    } :load

    .tdata : ALIGN(16) {
        *(.tdata .tdata.*)
    } :load :tls

    .tbss (NOLOAD) : ALIGN(16) {
        *(.tbss .tbss.*)
        . = ALIGN(16);
    } :load :tls

    .bss (NOLOAD) : ALIGN(4096) {
        *(.bss.pt)
        __bss_start = .;
        *(.bss .bss.*)
        *(COMMON)
        . = ALIGN(16);
        __bss_end = .;
    } :load

    _stack_top = 0x01000000;
}

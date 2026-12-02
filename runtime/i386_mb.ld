/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Bare-metal Multiboot1 linker script for QEMU i386 (-kernel).
 * Loads at 1 MiB (0x00100000) with 16 MiB RAM.
 */
ENTRY(_start)

PHDRS {
    load PT_LOAD FLAGS(7); /* R|W|X */
    tls  PT_TLS  FLAGS(4); /* R */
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
        __tdata_start = .;
        *(.tdata .tdata.*)
        __tdata_end = .;
    } :load :tls

    .tbss (NOLOAD) : ALIGN(16) {
        __tbss_start = .;
        *(.tbss .tbss.*)
        . = ALIGN(16);
        __tbss_end = .;
    } :load :tls

    /* Advance location counter past NOLOAD .tbss so _tls_tcb sits at PT_TLS end. */
    . = __tbss_end;

    .bss (NOLOAD) : ALIGN(16) {
        /* Variant-II TLS TCB sits immediately after aligned PT_TLS end */
        _tls_tcb = .;
        . += 16;
        __bss_start = .;
        *(.bss .bss.*)
        *(COMMON)
        . = ALIGN(16);
        __bss_end = .;
    } :load

    /* Place heap at 2 MiB (above QEMU Multiboot info/cmdline appended after .bss). */
    __heap_start = 0x00200000;
    __heap_end = 0x01000000 - 0x40000; /* Reserve 256 KiB for stack */
    _stack_top = 0x01000000;
}

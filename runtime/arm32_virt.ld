/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Bare-metal ARMv7-A (A32 + VFPv3-D16) linker script for QEMU -M virt -cpu cortex-a15.
 * RAM starts at 0x40000000; load at 0x40100000 (above DTB) with 64 MiB stack/heap headroom.
 */
ENTRY(_start)

PHDRS {
    load PT_LOAD FLAGS(7);
    tls  PT_TLS  FLAGS(4);
}

SECTIONS {
    . = 0x40100000;

    .text : {
        *(.text.vectors)
        *(.text.boot)
        *(.text .text.*)
    } :load

    .rodata : ALIGN(16) {
        *(.rodata .rodata.*)
    } :load

    .data : ALIGN(16) {
        *(.data .data.*)
    } :load

    /* Variant-I TLS: 8-byte TCB immediately precedes .tdata */
    .tls_tcb : ALIGN(16) {
        _tls_tcb = .;
        . += 8;
    } :load

    .tdata : {
        __tdata_start = .;
        *(.tdata .tdata.*)
        __tdata_end = .;
    } :load :tls

    .tbss (NOLOAD) : {
        __tbss_start = .;
        *(.tbss .tbss.*)
        __tbss_end = .;
    } :load :tls

    . = ALIGN(__tbss_end, 16);

    .bss (NOLOAD) : ALIGN(16) {
        __bss_start = .;
        *(.bss .bss.*)
        *(COMMON)
        . = ALIGN(16);
        __bss_end = .;
    } :load

    . = ALIGN(16);
    __heap_start = .;
    __heap_end   = 0x43F00000;
    __stack_top  = 0x44000000;
}

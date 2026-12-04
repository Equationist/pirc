/*
 * Bare-metal PowerPC 64-bit Little-Endian QEMU pseries (-M pseries,x-vof=on) Linker Script.
 * VMA starts at 0x400000 with LMA AT(0x0) so QEMU spapr loads the image cleanly at 0x400000.
 */
ENTRY(_start)

MEMORY {
    RAM (rwx) : ORIGIN = 0x00400000, LENGTH = 64M
}

SECTIONS {
    . = 0x00400000;

    .text : AT(0x0) {
        *(.text.startup*)
        *(.text*)
    } > RAM

    .rodata : ALIGN(16) {
        *(.rodata*)
    } > RAM

    .data : ALIGN(16) {
        *(.data*)
        *(.got*)
        . = ALIGN(8);
        __toc_start = .;
        *(.toc*)
    } > RAM

    .bss (NOLOAD) : ALIGN(16) {
        __bss_start = .;
        *(.bss*)
        *(COMMON)
        . = ALIGN(16);
        __bss_end = .;
    } > RAM

    . = ALIGN(16);
    __heap_start = .;
    . = ORIGIN(RAM) + LENGTH(RAM) - 0x00200000;
    __heap_end = .;
    __stack_top = ORIGIN(RAM) + LENGTH(RAM) - 128;

    /DISCARD/ : {
        *(.eh_frame*)
        *(.comment*)
        *(.note*)
    }
}

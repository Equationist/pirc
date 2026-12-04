/*
 * Bare-metal MIPS64 QEMU Malta (-M malta) Linker Script (BE & LE).
 * CKSEG0 cached RAM at 0xffffffff80100000 (maps to physical 0x00100000).
 */
ENTRY(_start)

MEMORY {
    RAM (rwx) : ORIGIN = 0xffffffff80100000, LENGTH = 64M
}

SECTIONS {
    . = 0xffffffff80100000;

    .text : {
        *(.text.startup*)
        *(.text*)
    } > RAM

    .rodata : ALIGN(16) {
        *(.rodata*)
    } > RAM

    .data : ALIGN(16) {
        *(.data*)
        _gp = ALIGN(16) + 0x7ff0;
        *(.sdata*)
    } > RAM

    .bss (NOLOAD) : ALIGN(16) {
        __bss_start = .;
        *(.bss*)
        *(.sbss*)
        *(COMMON)
        . = ALIGN(16);
        __bss_end = .;
    } > RAM

    . = ALIGN(16);
    __heap_start = .;
    . = ORIGIN(RAM) + LENGTH(RAM) - 0x00200000;
    __heap_end = .;
    __stack_top = ORIGIN(RAM) + LENGTH(RAM) - 64;

    /DISCARD/ : {
        *(.eh_frame*)
        *(.comment*)
        *(.note*)
        *(.MIPS.abiflags*)
        *(.MIPS.options*)
        *(.reginfo*)
        *(.pdr*)
    }
}

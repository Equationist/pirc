/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Minimal bare-metal i386 Multiboot1 startup, SSE2+x87 init, flat GDT + %gs TLS TCB,
 * IDT trap handler (#DE/#UD/#GP -> exit 132), debugcon I/O (0xE9/0xEA) + isa-debug-exit (0xF4),
 * and __pir_setjmp / __pir_longjmp for QEMU qemu-system-i386.
 */

    .section .multiboot,"a",@progbits
    .align 4
    .long 0x1BADB002
    .long 0x00000000
    .long -(0x1BADB002)

    .section .text.boot,"ax",@progbits
    .globl _start
    .p2align 4
_start:
    cli
    cld

    /* Initialize 16-byte aligned stack pointer. */
    movl    $_stack_top, %esp
    xorl    %ebp, %ebp

    /* Enable x87 + SSE/SSE2: CR0.EM=0, CR0.MP=1, CR0.NE=1; CR4.OSFXSR=1, CR4.OSXMMEXCPT=1. */
    movl    %cr0, %eax
    andl    $~0x00000004, %eax
    orl     $0x00000022, %eax
    movl    %eax, %cr0
    movl    %cr4, %eax
    orl     $0x00000600, %eax
    movl    %eax, %cr4
    fninit

    /* Zero .tbss and .bss. */
    movl    $__tbss_start, %edi
    movl    $__tbss_end, %ecx
    subl    %edi, %ecx
    xorl    %eax, %eax
    rep stosb

    movl    $__bss_start, %edi
    movl    $__bss_end, %ecx
    subl    %edi, %ecx
    xorl    %eax, %eax
    rep stosb

    /* Initialize Variant-II TLS TCB self-pointer: *(_tls_tcb) = &_tls_tcb. */
    movl    $_tls_tcb, %eax
    movl    %eax, (%eax)

    /* Patch GDT entry 3 (selector 0x18, %gs) base address = &_tls_tcb. */
    movw    %ax, _pir_gdt_gs + 2
    shrl    $16, %eax
    movb    %al, _pir_gdt_gs + 4
    movb    %ah, _pir_gdt_gs + 7

    /* Load flat GDT and reload segment registers (%gs = 0x18 -> TCB). */
    lgdt    _pir_gdtr
    ljmp    $0x08, $1f
1:
    movw    $0x10, %ax
    movw    %ax, %ds
    movw    %ax, %es
    movw    %ax, %ss
    movw    %ax, %fs
    movw    $0x18, %ax
    movw    %ax, %gs

    /* Populate 32-entry IDT (vectors 0..31: all x86 architectural CPU exceptions) -> _pir_i386_trap. */
    movl    $_pir_idt, %edi
    movl    $32, %ecx
2:
    movl    $_pir_i386_trap, %eax
    movw    %ax, 0(%edi)            /* offset 15..0 */
    movw    $0x0008, 2(%edi)        /* code selector */
    movb    $0x00, 4(%edi)          /* zero */
    movb    $0x8E, 5(%edi)          /* present, DPL=0, 32-bit interrupt gate */
    shrl    $16, %eax
    movw    %ax, 6(%edi)            /* offset 31..16 */
    addl    $8, %edi
    decl    %ecx
    jnz     2b
    lidt    _pir_idtr

    /* Call main(0, NULL) with 16-byte aligned esp before `call`. */
    subl    $8, %esp
    pushl   $0
    pushl   $0
    call    main
    andl    $0xFF, %eax
    pushl   %eax
    call    _pir_i386_exit

    .text
    .p2align 4
_pir_i386_trap:
    /* Reset DF and stack pointer so traps with DF=1 or stack overflow exit cleanly. */
    cld
    movl    $_stack_top, %esp
    /* PIR trap (ud2) / CPU exception -> exit code 132 (matches SIGILL / pirc --interp). */
    pushl   $132
    call    _pir_i386_exit

    /* void _pir_i386_exit(int code) -- writes exact byte to port 0xEA, exits via port 0xF4 */
    .globl _pir_i386_exit
    .p2align 4
_pir_i386_exit:
    movl    4(%esp), %eax
    movw    $0xEA, %dx
    outb    %al, %dx
    xorl    %eax, %eax
    movw    $0xF4, %dx
    outl    %eax, %dx
1:
    hlt
    jmp     1b

    /* void _pir_i386_putc(int ch) -- writes 1 byte to QEMU isa-debugcon (port 0xE9) */
    .globl _pir_i386_putc
    .p2align 4
_pir_i386_putc:
    movb    4(%esp), %al
    movw    $0xE9, %dx
    outb    %al, %dx
    ret

    /* int __pir_setjmp(void *jb) -- saves ebx, esi, edi, ebp, esp, eip (24 bytes) */
    .globl __pir_setjmp
    .p2align 4
__pir_setjmp:
    movl    4(%esp), %eax
    movl    %ebx,  0(%eax)
    movl    %esi,  4(%eax)
    movl    %edi,  8(%eax)
    movl    %ebp, 12(%eax)
    leal    4(%esp), %ecx
    movl    %ecx, 16(%eax)          /* caller esp after ret */
    movl    0(%esp), %ecx
    movl    %ecx, 20(%eax)          /* return eip */
    xorl    %eax, %eax
    ret

    /* void __pir_longjmp(void *jb, int val) */
    .globl __pir_longjmp
    .p2align 4
__pir_longjmp:
    movl    4(%esp), %edx           /* jb */
    movl    8(%esp), %eax           /* val */
    testl   %eax, %eax
    jnz     1f
    movl    $1, %eax
1:
    movl     0(%edx), %ebx
    movl     4(%edx), %esi
    movl     8(%edx), %edi
    movl    12(%edx), %ebp
    movl    16(%edx), %esp
    jmpl    *20(%edx)

    .data
    .p2align 4
_pir_gdt:
    .quad   0x0000000000000000      /* 0x00: null */
    .quad   0x00CF9A000000FFFF      /* 0x08: flat 4GB 32-bit code */
    .quad   0x00CF92000000FFFF      /* 0x10: flat 4GB 32-bit data */
_pir_gdt_gs:
    .quad   0x00CF92000000FFFF      /* 0x18: %gs TLS data (base patched at boot) */
_pir_gdt_end:

_pir_gdtr:
    .word   _pir_gdt_end - _pir_gdt - 1
    .long   _pir_gdt

_pir_idtr:
    .word   32 * 8 - 1
    .long   _pir_idt

    .bss
    .p2align 4
_pir_idt:
    .space  32 * 8

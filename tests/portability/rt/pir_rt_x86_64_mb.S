/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Minimal bare-metal x86_64 Multiboot1 (32->64-bit long mode) startup for
 * qemu-system-x86_64. Calls main(0, NULL), writes low byte of return value to
 * debugcon port 0xEA, and exits via isa-debug-exit port 0xF4.
 */

    .section .multiboot,"a",@progbits
    .align 4
    .long 0x1BADB002
    .long 0x00000000
    .long -(0x1BADB002)

    .section .text.boot,"ax",@progbits
    .code32
    .globl _start
    .p2align 4
_start:
    cli
    cld

    /* Zero 3 page-table pages (PML4, PDPT, PD) at _pt_base (12 KiB). */
    movl    $_pt_base, %edi
    xorl    %eax, %eax
    movl    $(3 * 1024), %ecx
    rep stosl

    /* PML4[0] = PDPT | Present | RW */
    movl    $_pt_pdpt, %eax
    orl     $0x03, %eax
    movl    %eax, _pt_pml4

    /* PDPT[0] = PD | Present | RW */
    movl    $_pt_pd, %eax
    orl     $0x03, %eax
    movl    %eax, _pt_pdpt

    /* Identity-map first 64 MiB using 32 x 2 MiB huge pages in PD[0..31]. */
    movl    $_pt_pd, %edi
    movl    $0x00000083, %eax   /* Present | RW | PS(2MiB) */
    movl    $32, %ecx
1:
    movl    %eax, (%edi)
    movl    $0, 4(%edi)
    addl    $0x00200000, %eax
    addl    $8, %edi
    decl    %ecx
    jnz     1b

    /* Enable PAE + OSFXSR + OSXMMEXCPT in CR4. */
    movl    %cr4, %eax
    orl     $0x00000620, %eax
    movl    %eax, %cr4

    /* Load CR3 with PML4 physical address. */
    movl    $_pt_pml4, %eax
    movl    %eax, %cr3

    /* Enable Long Mode (IA32_EFER.LME = bit 8). */
    movl    $0xC0000080, %ecx
    rdmsr
    orl     $0x00000100, %eax
    wrmsr

    /* Enable Paging + SSE (CR0.PG=1, CR0.MP=1, CR0.NE=1, CR0.EM=0). */
    movl    %cr0, %eax
    andl    $~0x00000004, %eax
    orl     $0x80000022, %eax
    movl    %eax, %cr0

    /* Load 64-bit GDT and far-jump to 64-bit code segment (0x08). */
    lgdt    _gdt64_ptr
    ljmp    $0x08, $_start64

    .code64
    .p2align 4
_start64:
    movw    $0x10, %ax
    movw    %ax, %ds
    movw    %ax, %es
    movw    %ax, %ss
    movw    %ax, %fs
    movw    %ax, %gs

    /* Initialize 16-byte aligned 64-bit stack. */
    movq    $_stack_top, %rsp
    xorq    %rbp, %rbp

    /* Zero .bss. */
    movq    $__bss_start, %rdi
    movq    $__bss_end, %rcx
    subq    %rdi, %rcx
    xorl    %eax, %eax
    rep stosb

    /* Point IA32_FS_BASE (0xC0000100) at static 64-byte TLS TCB (_tls_tcb). */
    movq    $_tls_tcb, %rax
    movq    %rax, (%rax)
    movl    $0xC0000100, %ecx
    movq    %rax, %rdx
    shrq    $32, %rdx
    wrmsr

    /* Call main(0, NULL). Stack is 16-byte aligned before call. */
    xorl    %edi, %edi
    xorl    %esi, %esi
    call    main

    /* Write low byte of exit code to port 0xEA, then exit via port 0xF4. */
    movw    $0x00EA, %dx
    outb    %al, %dx
    movw    $0x00F4, %dx
    movl    $0, %eax
    outl    %eax, %dx
2:
    hlt
    jmp     2b

    .text
    .globl memcpy
    .p2align 4
memcpy:
    movq    %rdi, %rax
    movq    %rdx, %rcx
    rep movsb
    ret

    .globl memmove
    .p2align 4
memmove:
    movq    %rdi, %rax
    movq    %rdx, %rcx
    cmpq    %rsi, %rdi
    jbe     .Lmm_fwd
    leaq    -1(%rdi,%rcx), %rdi
    leaq    -1(%rsi,%rcx), %rsi
    std
    rep movsb
    cld
    ret
.Lmm_fwd:
    rep movsb
    ret

    .globl memset
    .p2align 4
memset:
    movq    %rdi, %r8
    movl    %esi, %eax
    movq    %rdx, %rcx
    rep stosb
    movq    %r8, %rax
    ret

    .globl __pir_setjmp
    .p2align 4
__pir_setjmp:
    xorl    %eax, %eax
    ret

    .globl __pir_longjmp
    .p2align 4
__pir_longjmp:
    ud2

    .globl __pir_unwind_resume
    .p2align 4
__pir_unwind_resume:
    ud2

    .section .rodata
    .align 16
_gdt64:
    .quad 0x0000000000000000    /* 0x00: null */
    .quad 0x00AF9A000000FFFF    /* 0x08: 64-bit code (L=1, P=1, DPL=0, S=1, Type=0xA) */
    .quad 0x00AF92000000FFFF    /* 0x10: 64-bit data (P=1, DPL=0, S=1, Type=0x2) */
_gdt64_end:
_gdt64_ptr:
    .word (_gdt64_end - _gdt64 - 1)
    .long _gdt64

    .section .bss.pt,"aw",@nobits
    .align 4096
_pt_base:
_pt_pml4:
    .skip 4096
_pt_pdpt:
    .skip 4096
_pt_pd:
    .skip 4096
    .align 16
    .skip 64
_tls_tcb:
    .skip 64


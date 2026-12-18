/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Minimal bare-metal AArch64 startup for QEMU virt (-M virt -cpu cortex-a57
 * -semihosting-config enable=on,target=native -kernel <elf>).
 * Enables FP/SIMD and a minimal 1-level identity MMU map so RAM (0x40000000+)
 * has Normal Memory attributes (allowing unaligned accesses just like hosted OSes).
 */

    .section .text.boot,"ax",@progbits
    .globl _start
    .p2align 4
_start:
    /* Install exception vector table so any unexpected fault exits cleanly (132). */
    ldr     x0, =_a64_vectors
    msr     vbar_el1, x0

    /* Enable FP/SIMD at EL1 (CPACR_EL1.FPEN = 0b11). */
    mov     x0, #(3 << 20)
    msr     cpacr_el1, x0
    isb

    /* Set up 1-level (4 KiB granule, L1 1 GiB blocks) identity MMU map:
     *   Attr0 = 0xFF (Normal, Inner/Outer WB-WA Cacheable)
     *   Attr1 = 0x00 (Device-nGnRnE)
     *   L1[0] = 0x00000000..0x3FFFFFFF (Device)
     *   L1[1] = 0x40000000..0x7FFFFFFF (Normal RAM)
     */
    mov     x0, #0xFF
    msr     mair_el1, x0

    /* TCR_EL1: T0SZ=32 (4 GiB VA), TG0=0 (4KB), SH0=3 (IS), ORGN0=1, IRGN0=1, IPS=0 (32-bit PA) */
    movz    x0, #0x3520
    msr     tcr_el1, x0

    ldr     x0, =_a64_l1_table
    msr     ttbr0_el1, x0
    isb

    mrs     x0, sctlr_el1
    orr     x0, x0, #1          /* M = 1 (MMU enable) */
    orr     x0, x0, #(1 << 2)   /* C = 1 (D-cache enable) */
    orr     x0, x0, #(1 << 12)  /* I = 1 (I-cache enable) */
    bic     x0, x0, #(1 << 1)   /* A = 0 (allow unaligned accesses) */
    msr     sctlr_el1, x0
    isb

    /* Set 16-byte aligned stack pointer. */
    ldr     x0, =_stack_top
    mov     sp, x0
    mov     x29, xzr

    /* Zero .bss. */
    ldr     x0, =__bss_start
    ldr     x1, =__bss_end
1:
    cmp     x0, x1
    b.hs    2f
    strb    wzr, [x0], #1
    b       1b
2:

    /* Set TPIDR_EL0 to static TLS TCB buffer. */
    ldr     x0, =_tls_tcb
    msr     tpidr_el0, x0

    /* Call main(0, NULL). */
    mov     x0, xzr
    mov     x1, xzr
    bl      main

    /* Exit with low 8 bits of main()'s return value. */
    and     x0, x0, #0xFF
    b       _a64_semi_exit

_a64_trap_exit:
    mov     x0, #132
_a64_semi_exit:
    /* AArch64 semihosting SYS_EXIT_EXTENDED (0x20):
     *   param[0] = 0x20026 (ADP_Stopped_ApplicationExit)
     *   param[1] = exit_code
     */
    ldr     x2, =_stack_top
    mov     sp, x2
    sub     sp, sp, #16
    movz    x1, #0x0026
    movk    x1, #0x0002, lsl #16
    stp     x1, x0, [sp]
    mov     x1, sp
    mov     w0, #0x20
    hlt     #0xf000
3:
    wfe
    b       3b

    .p2align 11
_a64_vectors:
    .rept 16
    b       _a64_trap_exit
    .space  124
    .endr

    .text
    .globl memcpy
    .p2align 2
memcpy:
    mov     x3, x0
    cbz     x2, 2f
1:
    ldrb    w4, [x1], #1
    strb    w4, [x0], #1
    subs    x2, x2, #1
    b.ne    1b
2:
    mov     x0, x3
    ret

    .globl memmove
    .p2align 2
memmove:
    mov     x3, x0
    cbz     x2, 3f
    cmp     x0, x1
    b.ls    1f
    add     x0, x0, x2
    add     x1, x1, x2
2:
    ldrb    w4, [x1, #-1]!
    strb    w4, [x0, #-1]!
    subs    x2, x2, #1
    b.ne    2b
    mov     x0, x3
    ret
1:
    ldrb    w4, [x1], #1
    strb    w4, [x0], #1
    subs    x2, x2, #1
    b.ne    1b
3:
    mov     x0, x3
    ret

    .globl memset
    .p2align 2
memset:
    mov     x3, x0
    cbz     x2, 2f
1:
    strb    w1, [x0], #1
    subs    x2, x2, #1
    b.ne    1b
2:
    mov     x0, x3
    ret

    .globl __pir_setjmp
    .p2align 2
__pir_setjmp:
    mov     w0, #0
    ret

    .globl __pir_longjmp
    .p2align 2
__pir_longjmp:
    b       _a64_trap_exit

    .globl __pir_unwind_resume
    .p2align 2
__pir_unwind_resume:
    b       _a64_trap_exit

    .section .bss
    .p2align 4
_tls_tcb:
    .skip 128

    .section .rodata
    .p2align 12
_a64_l1_table:
    /* Entry 0 (0x00000000..0x3FFFFFFF): 1 GiB Device block (Attr1, AF=1, Block=1) */
    .quad   0x0000000000000405
    /* Entry 1 (0x40000000..0x7FFFFFFF): 1 GiB Normal WB-WA RAM block (Attr0, ISH, AF=1, Block=1) */
    .quad   0x0000000040000701
    .quad   0
    .quad   0

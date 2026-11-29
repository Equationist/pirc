/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Bare-metal LoongArch64 LP64D startup, EENTRY trap handler, NS16550A console,
 * GED syscon poweroff, and setjmp/longjmp for QEMU -M virt.
 */

    .section .text.startup, "ax", @progbits
    .globl _start
    .type _start, @function
    .p2align 2
_start:
    /* Enable FPU (bit 0 = FPE) and LSX 128-bit SIMD (bit 1 = SXE) in CSR EUEN (0x2) */
    li.d    $t0, 0x3
    csrxchg $t0, $t0, 0x2

    /* Install exception entry (CSR EENTRY = 0xc, 4KB-aligned) -> _pir_la64_trap */
    la.local $t0, _pir_la64_trap
    csrwr   $t0, 0xc

    /* Zero .bss [__bss_start, __bss_end) */
    la.local $t0, __bss_start
    la.local $t1, __bss_end
1:
    bgeu    $t0, $t1, 2f
    st.b    $zero, $t0, 0
    addi.d  $t0, $t0, 1
    b       1b
2:

    /* Set 16-byte aligned stack pointer */
    la.local $sp, __stack_top
    move    $fp, $zero

    /* Call main(0, NULL) and exit cleanly */
    move    $a0, $zero
    move    $a1, $zero
    bl      main
    bl      _pir_la64_exit
    b       _pir_la64_halt
    .size _start, .-_start

    .section .text, "ax", @progbits

/* Exception / break 0 trap handler (4096-byte aligned for CSR EENTRY) */
    .globl _pir_la64_trap
    .type _pir_la64_trap, @function
    .p2align 12
_pir_la64_trap:
    la.local $sp, __stack_top
    li.d    $a0, 132
    bl      _pir_la64_exit
    b       _pir_la64_halt
    .size _pir_la64_trap, .-_pir_la64_trap

/* int _pir_la64_putchar(int ch) via NS16550A UART at 0x1fe001e0 */
    .globl _pir_la64_putchar
    .type _pir_la64_putchar, @function
    .p2align 2
_pir_la64_putchar:
    li.d    $t0, 0x1fe001e0
    st.b    $a0, $t0, 0
    ret
    .size _pir_la64_putchar, .-_pir_la64_putchar

/* Clean instant QEMU poweroff via GED syscon at 0x100e001c (value 0x34) */
    .globl _pir_la64_halt
    .type _pir_la64_halt, @function
    .p2align 2
_pir_la64_halt:
    li.d    $t0, 0x100e001c
    li.w    $t1, 0x34
    st.b    $t1, $t0, 0
1:
    idle    0
    b       1b
    .size _pir_la64_halt, .-_pir_la64_halt

/* int __pir_setjmp(void *env) */
    .globl __pir_setjmp
    .type __pir_setjmp, @function
    .p2align 2
__pir_setjmp:
    st.d    $ra, $a0, 0
    st.d    $sp, $a0, 8
    st.d    $fp, $a0, 16
    st.d    $s0, $a0, 24
    st.d    $s1, $a0, 32
    st.d    $s2, $a0, 40
    st.d    $s3, $a0, 48
    st.d    $s4, $a0, 56
    st.d    $s5, $a0, 64
    st.d    $s6, $a0, 72
    st.d    $s7, $a0, 80
    st.d    $s8, $a0, 88
    fst.d   $fs0, $a0, 96
    fst.d   $fs1, $a0, 104
    fst.d   $fs2, $a0, 112
    fst.d   $fs3, $a0, 120
    fst.d   $fs4, $a0, 128
    fst.d   $fs5, $a0, 136
    fst.d   $fs6, $a0, 144
    fst.d   $fs7, $a0, 152
    move    $a0, $zero
    ret
    .size __pir_setjmp, .-__pir_setjmp

/* void __pir_longjmp(void *env, int val) */
    .globl __pir_longjmp
    .type __pir_longjmp, @function
    .p2align 2
__pir_longjmp:
    ld.d    $ra, $a0, 0
    ld.d    $sp, $a0, 8
    ld.d    $fp, $a0, 16
    ld.d    $s0, $a0, 24
    ld.d    $s1, $a0, 32
    ld.d    $s2, $a0, 40
    ld.d    $s3, $a0, 48
    ld.d    $s4, $a0, 56
    ld.d    $s5, $a0, 64
    ld.d    $s6, $a0, 72
    ld.d    $s7, $a0, 80
    ld.d    $s8, $a0, 88
    fld.d   $fs0, $a0, 96
    fld.d   $fs1, $a0, 104
    fld.d   $fs2, $a0, 112
    fld.d   $fs3, $a0, 120
    fld.d   $fs4, $a0, 128
    fld.d   $fs5, $a0, 136
    fld.d   $fs6, $a0, 144
    fld.d   $fs7, $a0, 152
    bnez    $a1, 1f
    li.d    $a1, 1
1:
    move    $a0, $a1
    ret
    .size __pir_longjmp, .-__pir_longjmp

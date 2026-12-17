/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Minimal bare-metal RISC-V RV32EC (ILP32E, x0..x15 only, RVC) startup,
 * trap handler, UART0 I/O, SiFive virt test finisher exit, and setjmp/longjmp
 * for QEMU virt (-M virt -cpu rv32e,c=true,zicsr=true -nographic -monitor none -bios none).
 */

    .attribute arch, "rv32ec"
    .option rvc
    .option norelax

    .section .text.boot,"ax",@progbits
    .globl _start
    .p2align 2
_start:
    /* Install machine trap handler (PIR trap / c.unimp exits with code 132). */
    lla     t0, _pir_rv32ec_trap
    csrw    mtvec, t0

    /* Initialize stack pointer (4-byte aligned per ILP32E). */
    lla     sp, _stack_top

    /* Initialize thread pointer tp to .tdata start for local-exec TLS. */
    lla     tp, __tdata_start

    /* Zero .tbss and .bss. */
    lla     t0, __tbss_start
    lla     t1, __tbss_end
1:
    bgeu    t0, t1, 2f
    sb      zero, 0(t0)
    addi    t0, t0, 1
    j       1b
2:
    lla     t0, __bss_start
    lla     t1, __bss_end
3:
    bgeu    t0, t1, 4f
    sw      zero, 0(t0)
    addi    t0, t0, 4
    j       3b
4:
    /* Call main(0, NULL) and exit QEMU with its low 8-bit exit code. */
    li      a0, 0
    li      a1, 0
    call    main
    andi    a0, a0, 0xFF
    j       _pir_rv32ec_exit

    .text
    .p2align 2
_pir_rv32ec_trap:
    /* Reset stack pointer so stack-overflow traps do not double-fault. */
    lla     sp, _stack_top
    /* PIR trap (c.unimp) -> exit code 132 (matches SIGILL / pirc --interp). */
    li      a0, 132
    j       _pir_rv32ec_exit

    /* void _pir_rv32ec_exit(int code) -- exits QEMU via SiFive virt test finisher (0x100000) */
    .globl _pir_rv32ec_exit
    .p2align 1
_pir_rv32ec_exit:
    li      t0, 0x100000
    andi    t1, a0, 0xFF
    beqz    t1, 1f
    slli    t1, t1, 16
    li      t2, 0x3333              /* FINISHER_FAIL | (code << 16) */
    or      t1, t1, t2
    sw      t1, 0(t0)
    j       2f
1:
    li      t1, 0x5555              /* FINISHER_PASS */
    sw      t1, 0(t0)
2:
    j       2b

    /* void _pir_rv32ec_putc(int ch) -- writes 1 byte to QEMU virt NS16550A UART0 */
    .globl _pir_rv32ec_putc
    .p2align 1
_pir_rv32ec_putc:
    li      t0, 0x10000000
    sb      a0, 0(t0)
    ret

    /* int __pir_setjmp(void *jb) -- saves RV32E callee-saved ra, sp, s0, s1 (16 bytes) */
    .globl __pir_setjmp
    .p2align 1
__pir_setjmp:
    sw      ra,  0(a0)
    sw      sp,  4(a0)
    sw      s0,  8(a0)
    sw      s1, 12(a0)
    li      a0, 0
    ret

    /* void __pir_longjmp(void *jb, int val) */
    .globl __pir_longjmp
    .p2align 1
__pir_longjmp:
    lw      ra,  0(a0)
    lw      sp,  4(a0)
    lw      s0,  8(a0)
    lw      s1, 12(a0)
    bnez    a1, 1f
    li      a1, 1
1:
    mv      a0, a1
    ret

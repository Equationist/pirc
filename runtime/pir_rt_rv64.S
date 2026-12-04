/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Minimal bare-metal RISC-V 64-bit startup, trap handler, semihosting I/O/exit,
 * and setjmp/longjmp for QEMU virt (-machine virt -bios none -semihosting).
 */

    .section .text.boot,"ax",@progbits
    .globl _start
    .p2align 2
_start:
    /* Enable FPU (mstatus.FS = Dirty = 0x6000) and RVV (mstatus.VS = Dirty = 0x0600).
     * On CPUs without V extension, mstatus.VS is hardwired 0 so setting bit 9..10 is harmless. */
    li      t0, 0x6600
    csrs    mstatus, t0

    /* Install machine trap handler (PIR trap / unimp exits with code 132). */
    lla     t0, _pir_rv64_trap
    csrw    mtvec, t0

    /* Initialize 16-byte aligned stack pointer. */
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
    sd      zero, 0(t0)
    addi    t0, t0, 8
    j       3b
4:
    /* Call main(0, NULL) and exit QEMU with its low 8-bit exit code. */
    li      a0, 0
    li      a1, 0
    call    main
    andi    a0, a0, 0xFF
    j       _pir_rv64_exit

    .text
    .p2align 2
_pir_rv64_trap:
    /* Reset stack pointer so stack-overflow traps do not double-fault in _pir_rv64_exit. */
    lla     sp, _stack_top
    /* PIR trap (unimp) -> exit code 132 (matches SIGILL / pirc --interp). */
    li      a0, 132
    j       _pir_rv64_exit

    /* void _pir_rv64_exit(int code) -- exits QEMU via RISC-V semihosting SYS_EXIT_EXTENDED */
    .globl _pir_rv64_exit
    .p2align 2
_pir_rv64_exit:
    addi    sp, sp, -16
    li      t0, 0x20026             /* ADP_Stopped_ApplicationExit */
    sd      t0, 0(sp)
    sd      a0, 8(sp)               /* subcode = host exit code */
    li      a0, 0x20                /* SYS_EXIT_EXTENDED */
    mv      a1, sp
    .option push
    .option norvc
    slli    zero, zero, 0x1f
    ebreak
    srai    zero, zero, 0x7
    .option pop
    /* Fallback: SiFive virt test finisher at 0x100000 */
    li      t0, 0x100000
    ld      t1, 8(sp)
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

    /* void _pir_rv64_putc(int ch) -- writes 1 byte to QEMU virt NS16550A UART0 (stdout) */
    .globl _pir_rv64_putc
    .p2align 2
_pir_rv64_putc:
    li      t0, 0x10000000
    sb      a0, 0(t0)
    ret

    /* int __pir_setjmp(void *jb) -- saves ra, sp, s0..s11, fs0..fs11 (208 bytes) */
    .globl __pir_setjmp
    .p2align 2
__pir_setjmp:
    sd      ra,    0(a0)
    sd      sp,    8(a0)
    sd      s0,   16(a0)
    sd      s1,   24(a0)
    sd      s2,   32(a0)
    sd      s3,   40(a0)
    sd      s4,   48(a0)
    sd      s5,   56(a0)
    sd      s6,   64(a0)
    sd      s7,   72(a0)
    sd      s8,   80(a0)
    sd      s9,   88(a0)
    sd      s10,  96(a0)
    sd      s11, 104(a0)
    fsd     fs0, 112(a0)
    fsd     fs1, 120(a0)
    fsd     fs2, 128(a0)
    fsd     fs3, 136(a0)
    fsd     fs4, 144(a0)
    fsd     fs5, 152(a0)
    fsd     fs6, 160(a0)
    fsd     fs7, 168(a0)
    fsd     fs8, 176(a0)
    fsd     fs9, 184(a0)
    fsd     fs10,192(a0)
    fsd     fs11,200(a0)
    li      a0, 0
    ret

    /* void __pir_longjmp(void *jb, int val) */
    .globl __pir_longjmp
    .p2align 2
__pir_longjmp:
    ld      ra,    0(a0)
    ld      sp,    8(a0)
    ld      s0,   16(a0)
    ld      s1,   24(a0)
    ld      s2,   32(a0)
    ld      s3,   40(a0)
    ld      s4,   48(a0)
    ld      s5,   56(a0)
    ld      s6,   64(a0)
    ld      s7,   72(a0)
    ld      s8,   80(a0)
    ld      s9,   88(a0)
    ld      s10,  96(a0)
    ld      s11, 104(a0)
    fld     fs0, 112(a0)
    fld     fs1, 120(a0)
    fld     fs2, 128(a0)
    fld     fs3, 136(a0)
    fld     fs4, 144(a0)
    fld     fs5, 152(a0)
    fld     fs6, 160(a0)
    fld     fs7, 168(a0)
    fld     fs8, 176(a0)
    fld     fs9, 184(a0)
    fld     fs10,192(a0)
    fld     fs11,200(a0)
    bnez    a1, 1f
    li      a1, 1
1:
    mv      a0, a1
    ret

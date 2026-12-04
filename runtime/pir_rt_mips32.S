/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Bare-metal MIPS32r2 startup, Malta UART / reset, and setjmp/longjmp.
 * Works identically for both Big-Endian (mips) and Little-Endian (mipsel).
 */

    .set mips32r2
    .set noreorder
    .set noat

    .section .text.startup, "ax", @progbits
    .globl _start
    .type _start, @function
_start:
    /* Install bare-metal general exception vector at 0x80000180 (for PIR trap / break -> exit 132) */
    lui   $8, %hi(_pir_mips32_exc_vec)
    addiu $8, $8, %lo(_pir_mips32_exc_vec)
    lui   $9, 0x8000
    ori   $9, $9, 0x0180
    lw    $10, 0($8)
    sw    $10, 0($9)
    lw    $10, 4($8)
    sw    $10, 4($9)
    lw    $10, 8($8)
    sw    $10, 8($9)
    lw    $10, 12($8)
    sw    $10, 12($9)
    /* Synchronize D-cache/I-cache for the installed exception vector (MIPS32r2). */
    synci 0($9)
    synci 4($9)
    synci 8($9)
    synci 12($9)
    sync
    lui   $10, %hi(.Lexc_synced)
    addiu $10, $10, %lo(.Lexc_synced)
    jr.hb $10
    nop
.Lexc_synced:

    /* Enable CP1 FPU (CU1 = bit 29) and clear BEV (bit 22) so exceptions vector to 0x80000180 */
    mfc0  $8, $12
    lui   $9, 0x2000
    or    $8, $8, $9
    lui   $9, 0xFFBF
    ori   $9, $9, 0xFFFF
    and   $8, $8, $9
    mtc0  $8, $12
    ehb

    /* Initialize global pointer ($gp = _gp) and stack pointer ($sp, 16-byte aligned + 16B O32 home) */
    lui   $gp, %hi(_gp)
    addiu $gp, $gp, %lo(_gp)
    lui   $sp, %hi(__stack_top)
    addiu $sp, $sp, %lo(__stack_top)
    addiu $sp, $sp, -16
    addu  $fp, $0, $0

    /* Zero .bss (4-byte chunks, then any trailing bytes) */
    lui   $8, %hi(__bss_start)
    addiu $8, $8, %lo(__bss_start)
    lui   $9, %hi(__bss_end)
    addiu $9, $9, %lo(__bss_end)
1:
    addiu $11, $8, 4
    sltu  $10, $9, $11         /* $10 = (__bss_end < cur + 4) */
    bne   $10, $0, 2f
    nop
    sw    $0, 0($8)
    b     1b
    addiu $8, $8, 4
2:
    sltu  $10, $8, $9          /* $10 = (cur < __bss_end) */
    beq   $10, $0, 3f
    nop
    sb    $0, 0($8)
    b     2b
    addiu $8, $8, 1
3:
    /* Call main(0, NULL) */
    addu  $4, $0, $0
    addu  $5, $0, $0
    jal   main
    nop

    /* Report exit status and halt Malta cleanly */
    addu  $4, $2, $0
    jal   _pir_mips32_exit
    nop

4:
    b     4b
    nop
    .size _start, .-_start

_pir_mips32_exc_vec:
    lui   $26, %hi(_pir_mips32_trap)
    addiu $26, $26, %lo(_pir_mips32_trap)
    jr    $26
    nop

_pir_mips32_trap:
    lui   $gp, %hi(_gp)
    addiu $gp, $gp, %lo(_gp)
    lui   $sp, %hi(__stack_top)
    addiu $sp, $sp, %lo(__stack_top)
    addiu $sp, $sp, -16
    addiu $4, $0, 132
    jal   _pir_mips32_exit
    nop
    b     _pir_mips32_halt
    nop

    .text

    .globl _pir_mips32_putchar
    .type _pir_mips32_putchar, @function
_pir_mips32_putchar:
    /* Malta NS16550A COM1 TX holding register at KSEG1 0xB80003F8 */
    lui   $8, 0xB800
    sb    $4, 0x03F8($8)
    jr    $ra
    addu  $2, $4, $0
    .size _pir_mips32_putchar, .-_pir_mips32_putchar

    .globl _pir_mips32_halt
    .type _pir_mips32_halt, @function
_pir_mips32_halt:
    /* Malta FPGA soft-reset register 0xBF000500 <- 0x42 (exits QEMU -no-reboot) */
    lui   $8, 0xBF00
    addiu $9, $0, 0x42
    sw    $9, 0x0500($8)
1:
    b     1b
    nop
    .size _pir_mips32_halt, .-_pir_mips32_halt

    /* int __pir_setjmp(void *env) / setjmp — saves $s0..$s7, $fp, $sp, $ra, $f20..$f30 */
    .globl __pir_setjmp
    .type __pir_setjmp, @function
    .globl setjmp
    .type setjmp, @function
__pir_setjmp:
setjmp:
    sw    $16,  0($4)
    sw    $17,  4($4)
    sw    $18,  8($4)
    sw    $19, 12($4)
    sw    $20, 16($4)
    sw    $21, 20($4)
    sw    $22, 24($4)
    sw    $23, 28($4)
    sw    $30, 32($4)
    sw    $29, 36($4)
    sw    $31, 40($4)
    sdc1  $f20, 48($4)
    sdc1  $f22, 56($4)
    sdc1  $f24, 64($4)
    sdc1  $f26, 72($4)
    sdc1  $f28, 80($4)
    sdc1  $f30, 88($4)
    jr    $ra
    addu  $2, $0, $0
    .size setjmp, .-setjmp
    .size __pir_setjmp, .-__pir_setjmp

    /* void __pir_longjmp(void *env, int val) / longjmp */
    .globl __pir_longjmp
    .type __pir_longjmp, @function
    .globl longjmp
    .type longjmp, @function
__pir_longjmp:
longjmp:
    lw    $16,  0($4)
    lw    $17,  4($4)
    lw    $18,  8($4)
    lw    $19, 12($4)
    lw    $20, 16($4)
    lw    $21, 20($4)
    lw    $22, 24($4)
    lw    $23, 28($4)
    lw    $30, 32($4)
    lw    $29, 36($4)
    lw    $31, 40($4)
    ldc1  $f20, 48($4)
    ldc1  $f22, 56($4)
    ldc1  $f24, 64($4)
    ldc1  $f26, 72($4)
    ldc1  $f28, 80($4)
    ldc1  $f30, 88($4)
    bne   $5, $0, 1f
    addu  $2, $5, $0
    addiu $2, $0, 1
1:
    jr    $ra
    nop
    .size longjmp, .-longjmp

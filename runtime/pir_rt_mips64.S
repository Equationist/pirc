/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Bare-metal MIPS64r2 startup, Malta UART / reset, trap vector, and setjmp/longjmp.
 * Works identically for both Big-Endian (mips64) and Little-Endian (mips64el).
 */

    .set mips64r2
    .set noreorder
    .set noat

    .section .text.startup, "ax", @progbits
    .globl _start
    .type _start, @function
_start:
    /* Install bare-metal general exception vector at 0xffffffff80000180 (trap/break -> exit 132) */
    lui    $8, %hi(_pir_mips64_exc_vec)
    daddiu $8, $8, %lo(_pir_mips64_exc_vec)
    lui    $9, 0x8000
    ori    $9, $9, 0x0180
    lw     $10, 0($8)
    sw     $10, 0($9)
    lw     $10, 4($8)
    sw     $10, 4($9)
    lw     $10, 8($8)
    sw     $10, 8($9)
    lw     $10, 12($8)
    sw     $10, 12($9)
    /* Synchronize D-cache/I-cache for the installed exception vector (MIPS64r2). */
    synci  0($9)
    synci  4($9)
    synci  8($9)
    synci  12($9)
    sync
    lui    $10, %hi(.Lexc_synced)
    daddiu $10, $10, %lo(.Lexc_synced)
    jr.hb  $10
    nop
.Lexc_synced:

    /* Enable CP1 FPU (CU1 = bit 29, FR = bit 26 -> 32x64-bit FPRs) and clear BEV (bit 22) */
    mfc0   $8, $12
    lui    $9, 0x2400
    or     $8, $8, $9
    lui    $9, 0xFFBF
    ori    $9, $9, 0xFFFF
    and    $8, $8, $9
    mtc0   $8, $12
    ehb

    /* If MIPS MSA is present (Config0..4 continuation chain + Config3.MSAP), enable Config5.MSAEn. */
    mfc0   $8, $16, 0
    bgez   $8, .Lno_msa        /* Config0.M (bit 31) == 0 -> no Config1 */
    nop
    mfc0   $8, $16, 1
    bgez   $8, .Lno_msa        /* Config1.M (bit 31) == 0 -> no Config2 */
    nop
    mfc0   $8, $16, 2
    bgez   $8, .Lno_msa        /* Config2.M (bit 31) == 0 -> no Config3 */
    nop
    mfc0   $8, $16, 3
    lui    $9, 0x1000          /* Config3.MSAP (bit 28) */
    and    $10, $8, $9
    beq    $10, $0, .Lno_msa
    nop
    bgez   $8, .Lno_msa        /* Config3.M (bit 31) == 0 -> no Config4/Config5 */
    nop
    mfc0   $8, $16, 4
    bgez   $8, .Lno_msa        /* Config4.M (bit 31) == 0 -> no Config5 */
    nop
    mfc0   $8, $16, 5
    lui    $9, 0x0800          /* Config5.MSAEn (bit 27) */
    or     $8, $8, $9
    mtc0   $8, $16, 5
    ehb
.Lno_msa:

    /* Initialize $gp = _gp and 16-byte-aligned $sp */
    lui    $gp, %hi(_gp)
    daddiu $gp, $gp, %lo(_gp)
    lui    $sp, %hi(__stack_top)
    daddiu $sp, $sp, %lo(__stack_top)
    daddu  $fp, $0, $0

    /* Zero .bss (8-byte chunks, then any trailing bytes) */
    lui    $8, %hi(__bss_start)
    daddiu $8, $8, %lo(__bss_start)
    lui    $9, %hi(__bss_end)
    daddiu $9, $9, %lo(__bss_end)
1:
    daddiu $11, $8, 8
    sltu   $10, $9, $11        /* $10 = (__bss_end < cur + 8) */
    bne    $10, $0, 2f
    nop
    sd     $0, 0($8)
    b      1b
    daddiu $8, $8, 8
2:
    sltu   $10, $8, $9         /* $10 = (cur < __bss_end) */
    beq    $10, $0, 3f
    nop
    sb     $0, 0($8)
    b      2b
    daddiu $8, $8, 1
3:
    /* Call main(0, NULL) */
    daddu  $4, $0, $0
    daddu  $5, $0, $0
    jal    main
    nop

    /* Report exit status and halt Malta cleanly */
    daddu  $4, $2, $0
    jal    _pir_mips64_exit
    nop

4:
    b      4b
    nop
    .size _start, .-_start

_pir_mips64_exc_vec:
    lui    $26, %hi(_pir_mips64_trap)
    daddiu $26, $26, %lo(_pir_mips64_trap)
    jr     $26
    nop

_pir_mips64_trap:
    lui    $gp, %hi(_gp)
    daddiu $gp, $gp, %lo(_gp)
    lui    $sp, %hi(__stack_top)
    daddiu $sp, $sp, %lo(__stack_top)
    daddiu $4, $0, 132
    jal    _pir_mips64_exit
    nop
    b      _pir_mips64_halt
    nop

    .text

    .globl _pir_mips64_putchar
    .type _pir_mips64_putchar, @function
_pir_mips64_putchar:
    /* Malta NS16550A COM1 TX holding register at CKSEG1 0xffffffffb80003f8 */
    lui    $8, 0xB800
    sb     $4, 0x03F8($8)
    jr     $ra
    daddu  $2, $4, $0
    .size _pir_mips64_putchar, .-_pir_mips64_putchar

    .globl _pir_mips64_halt
    .type _pir_mips64_halt, @function
_pir_mips64_halt:
    /* Malta FPGA soft-reset register 0xffffffffbf000500 <- 0x42 */
    lui    $8, 0xBF00
    daddiu $9, $0, 0x42
    sw     $9, 0x0500($8)
1:
    b      1b
    nop
    .size _pir_mips64_halt, .-_pir_mips64_halt

    /* int __pir_setjmp(void *env) / setjmp — saves $s0..$s7, $gp, $fp, $sp, $ra, $f24..$f31 */
    .globl __pir_setjmp
    .type __pir_setjmp, @function
    .globl setjmp
    .type setjmp, @function
__pir_setjmp:
setjmp:
    sd     $16,   0($4)
    sd     $17,   8($4)
    sd     $18,  16($4)
    sd     $19,  24($4)
    sd     $20,  32($4)
    sd     $21,  40($4)
    sd     $22,  48($4)
    sd     $23,  56($4)
    sd     $28,  64($4)
    sd     $30,  72($4)
    sd     $29,  80($4)
    sd     $31,  88($4)
    sdc1   $f24, 96($4)
    sdc1   $f25, 104($4)
    sdc1   $f26, 112($4)
    sdc1   $f27, 120($4)
    sdc1   $f28, 128($4)
    sdc1   $f29, 136($4)
    sdc1   $f30, 144($4)
    sdc1   $f31, 152($4)
    jr     $ra
    daddu  $2, $0, $0
    .size setjmp, .-setjmp
    .size __pir_setjmp, .-__pir_setjmp

    /* void __pir_longjmp(void *env, int val) / longjmp */
    .globl __pir_longjmp
    .type __pir_longjmp, @function
    .globl longjmp
    .type longjmp, @function
__pir_longjmp:
longjmp:
    ld     $16,   0($4)
    ld     $17,   8($4)
    ld     $18,  16($4)
    ld     $19,  24($4)
    ld     $20,  32($4)
    ld     $21,  40($4)
    ld     $22,  48($4)
    ld     $23,  56($4)
    ld     $28,  64($4)
    ld     $30,  72($4)
    ld     $29,  80($4)
    ld     $31,  88($4)
    ldc1   $f24, 96($4)
    ldc1   $f25, 104($4)
    ldc1   $f26, 112($4)
    ldc1   $f27, 120($4)
    ldc1   $f28, 128($4)
    ldc1   $f29, 136($4)
    ldc1   $f30, 144($4)
    ldc1   $f31, 152($4)
    bne    $5, $0, 1f
    daddu  $2, $5, $0
    daddiu $2, $0, 1
1:
    jr     $ra
    nop
    .size longjmp, .-longjmp
    .size __pir_longjmp, .-__pir_longjmp

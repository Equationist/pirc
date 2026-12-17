/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Bare-metal PowerPC 64-bit (ELFv2 LE & BE / POWER8) startup for QEMU pseries (x-vof=on),
 * H_PUT_TERM_CHAR serial output, H_RTAS instant exit, Program Exception (0x700) trap vector,
 * and 64-bit ELFv2 __pir_setjmp / __pir_longjmp.
 */

    .abiversion 2
    .section .text.startup, "ax", @progbits
    .globl _start
    .type _start, @function
_start:
#ifdef __LITTLE_ENDIAN__
    /* Standard Linux PPC64LE FIXUP_ENDIAN:
     * Entered in BE mode by VOF: 0x48000008 branches +8 to BE->LE rfid trampoline.
     * In LE mode: 0x08000048 is a no-op trap (tdi 0,0,72) and falls through to b _le_entry. */
    .byte 0x48, 0x00, 0x00, 0x08
    b _le_entry
    .byte 0x7d, 0x60, 0x00, 0xa6   /* mfmsr r11 */
    .byte 0x61, 0x6b, 0x00, 0x01   /* ori r11, r11, 1 (MSR_LE) */
    .byte 0x7d, 0x7b, 0x03, 0xa6   /* mtsrr1 r11 */
    .byte 0x48, 0x00, 0x00, 0x05   /* bl .+4 */
    .byte 0x7d, 0x68, 0x02, 0xa6   /* mflr r11 */
    .byte 0x39, 0x6b, 0x00, 0x10   /* addi r11, r11, 16 */
    .byte 0x7d, 0x7a, 0x03, 0xa6   /* mtsrr0 r11 */
    .byte 0x4c, 0x00, 0x00, 0x24   /* rfid */
#endif

_le_entry:
    /* Enable 64-bit mode (MSR.SF = 1ULL<<63), FP (0x2000), VSX (0x00800000), VEC (0x02000000) */
    li    10, 1
    sldi  10, 10, 63
    mfmsr 11
    or    11, 11, 10
    oris  11, 11, 0x0280
    ori   11, 11, 0x2000
    mtmsrd 11
    isync

    /* Initialize TOC pointer r2 and 16B-aligned stack pointer r1 */
    lis   2, .TOC.@ha
    addi  2, 2, .TOC.@l
    lis   1, __stack_top@ha
    addi  1, 1, __stack_top@l
    li    0, 0
    std   0, 0(1)

    /* Install Program Exception vector (tw 31,0,0 -> exit 132) at physical 0x700 */
    lis   8, _pir_ppc64_exc_vec@ha
    addi  8, 8, _pir_ppc64_exc_vec@l
    li    9, 0x700
    li    10, 20
1:
    lwz   11, 0(8)
    stw   11, 0(9)
    dcbst 0, 9
    sync
    icbi  0, 9
    addi  8, 8, 4
    addi  9, 9, 4
    addi  10, 10, -1
    cmpwi 10, 0
    bne   1b
    isync

    /* Zero .bss */
    lis   8, __bss_start@ha
    addi  8, 8, __bss_start@l
    lis   9, __bss_end@ha
    addi  9, 9, __bss_end@l
    li    10, 0
2:
    cmpd  8, 9
    bge   3f
    std   10, 0(8)
    addi  8, 8, 8
    b     2b
3:
    /* Reserve initial 96-byte ELFv2 call frame for main(0, NULL) */
    stdu  1, -96(1)
    li    3, 0
    li    4, 0
    bl    main
    nop

    /* Report exit status and halt QEMU pseries cleanly */
    bl    _pir_ppc64_exit
    nop
4:
    b     4b
    .size _start, .-_start

/* Exception trampoline copied verbatim to 0x700 (works regardless of LPCR.ILE!) */
    .p2align 2
_pir_ppc64_exc_vec:
#ifdef __LITTLE_ENDIAN__
    .byte 0x48, 0x00, 0x00, 0x08   /* BE: b .+8 ; LE: tdi 0,0,72 */
    b     1f
    .byte 0x7d, 0x60, 0x00, 0xa6   /* mfmsr r11 */
    .byte 0x61, 0x6b, 0x00, 0x01   /* ori r11, r11, 1 */
    .byte 0x7d, 0x7b, 0x03, 0xa6   /* mtsrr1 r11 */
    .byte 0x48, 0x00, 0x00, 0x05   /* bl .+4 */
    .byte 0x7d, 0x68, 0x02, 0xa6   /* mflr r11 */
    .byte 0x39, 0x6b, 0x00, 0x10   /* addi r11, r11, 16 */
    .byte 0x7d, 0x7a, 0x03, 0xa6   /* mtsrr0 r11 */
    .byte 0x4c, 0x00, 0x00, 0x24   /* rfid */
1:
#endif
    lis   12, _pir_ppc64_trap@ha
    addi  12, 12, _pir_ppc64_trap@l
    mtctr 12
    bctr

_pir_ppc64_trap:
    /* Re-enable 64-bit mode (MSR.SF) + FP + VSX + VEC after Program Exception */
    li    10, 1
    sldi  10, 10, 63
    mfmsr 11
    or    11, 11, 10
    oris  11, 11, 0x0280
    ori   11, 11, 0x2000
    mtmsrd 11
    isync
    lis   2, .TOC.@ha
    addi  2, 2, .TOC.@l
    lis   1, __stack_top@ha
    addi  1, 1, __stack_top@l
    stdu  1, -96(1)
    li    3, 132
    bl    _pir_ppc64_exit
    nop
    bl    _pir_ppc64_halt
    nop
    b     .

    .text

    .globl _pir_ppc64_putchar
    .type _pir_ppc64_putchar, @function
_pir_ppc64_putchar:
.Lgep_put:
    addis 2, 12, .TOC.-.Lgep_put@ha
    addi  2, 2, .TOC.-.Lgep_put@l
.Llep_put:
    .localentry _pir_ppc64_putchar, .Llep_put-.Lgep_put
    /* PAPR H_PUT_TERM_CHAR (0x58), VTY channel 0x71000000, len=1, byte in high byte of r6 */
    mr    9, 3
    andi. 6, 3, 0xff
    sldi  6, 6, 56
    li    3, 0x58
    lis   4, 0x7100
    li    5, 1
    sc    1
    mr    3, 9
    blr
    .size _pir_ppc64_putchar, .-_pir_ppc64_putchar

    .globl _pir_ppc64_halt
    .type _pir_ppc64_halt, @function
_pir_ppc64_halt:
.Lgep_halt:
    addis 2, 12, .TOC.-.Lgep_halt@ha
    addi  2, 2, .TOC.-.Lgep_halt@l
.Llep_halt:
    .localentry _pir_ppc64_halt, .Llep_halt-.Lgep_halt
    /* Scan RTAS tokens 0x2000..0x2030 with nargs=0, nret=1 (system-reboot -> clean QEMU exit with -no-reboot) */
    addis 14, 2, _pir_rtas_args@toc@ha
    addi  14, 14, _pir_rtas_args@toc@l
    li    15, 0x2000
1:
#ifdef __LITTLE_ENDIAN__
    stwbrx 15, 0, 14
#else
    stw   15, 0(14)
#endif
    li    3, 0
    ori   3, 3, 0xf000
    mr    4, 14
    sc    1
    addi  15, 15, 1
    cmpwi 15, 0x2030
    blt   1b
2:
    b     2b
    .size _pir_ppc64_halt, .-_pir_ppc64_halt

    /* int __pir_setjmp(void *env) / setjmp — saves r1, r2, LR, CR, r14..r31, f14..f31, v20..v31 (512B) */
    .globl __pir_setjmp
    .type __pir_setjmp, @function
    .globl setjmp
    .type setjmp, @function
__pir_setjmp:
setjmp:
    mflr  0
    mfcr  4
    std   1,    0(3)
    std   2,    8(3)
    std   0,   16(3)
    std   4,   24(3)
    std   14,  32(3)
    std   15,  40(3)
    std   16,  48(3)
    std   17,  56(3)
    std   18,  64(3)
    std   19,  72(3)
    std   20,  80(3)
    std   21,  88(3)
    std   22,  96(3)
    std   23, 104(3)
    std   24, 112(3)
    std   25, 120(3)
    std   26, 128(3)
    std   27, 136(3)
    std   28, 144(3)
    std   29, 152(3)
    std   30, 160(3)
    std   31, 168(3)
    stfd  14, 176(3)
    stfd  15, 184(3)
    stfd  16, 192(3)
    stfd  17, 200(3)
    stfd  18, 208(3)
    stfd  19, 216(3)
    stfd  20, 224(3)
    stfd  21, 232(3)
    stfd  22, 240(3)
    stfd  23, 248(3)
    stfd  24, 256(3)
    stfd  25, 264(3)
    stfd  26, 272(3)
    stfd  27, 280(3)
    stfd  28, 288(3)
    stfd  29, 296(3)
    stfd  30, 304(3)
    stfd  31, 312(3)
    /* Save callee-saved AltiVec/VSX v20..v31 (vs52..vs63) at offsets 320..496. */
    addi  5, 3, 320
    stxvd2x 52, 0, 5
    addi  5, 5, 16
    stxvd2x 53, 0, 5
    addi  5, 5, 16
    stxvd2x 54, 0, 5
    addi  5, 5, 16
    stxvd2x 55, 0, 5
    addi  5, 5, 16
    stxvd2x 56, 0, 5
    addi  5, 5, 16
    stxvd2x 57, 0, 5
    addi  5, 5, 16
    stxvd2x 58, 0, 5
    addi  5, 5, 16
    stxvd2x 59, 0, 5
    addi  5, 5, 16
    stxvd2x 60, 0, 5
    addi  5, 5, 16
    stxvd2x 61, 0, 5
    addi  5, 5, 16
    stxvd2x 62, 0, 5
    addi  5, 5, 16
    stxvd2x 63, 0, 5
    li    3, 0
    blr
    .size setjmp, .-setjmp
    .size __pir_setjmp, .-__pir_setjmp

    /* void __pir_longjmp(void *env, int val) / longjmp */
    .globl __pir_longjmp
    .type __pir_longjmp, @function
    .globl longjmp
    .type longjmp, @function
__pir_longjmp:
longjmp:
    ld    1,    0(3)
    ld    2,    8(3)
    ld    0,   16(3)
    ld    5,   24(3)
    ld    14,  32(3)
    ld    15,  40(3)
    ld    16,  48(3)
    ld    17,  56(3)
    ld    18,  64(3)
    ld    19,  72(3)
    ld    20,  80(3)
    ld    21,  88(3)
    ld    22,  96(3)
    ld    23, 104(3)
    ld    24, 112(3)
    ld    25, 120(3)
    ld    26, 128(3)
    ld    27, 136(3)
    ld    28, 144(3)
    ld    29, 152(3)
    ld    30, 160(3)
    ld    31, 168(3)
    lfd   14, 176(3)
    lfd   15, 184(3)
    lfd   16, 192(3)
    lfd   17, 200(3)
    lfd   18, 208(3)
    lfd   19, 216(3)
    lfd   20, 224(3)
    lfd   21, 232(3)
    lfd   22, 240(3)
    lfd   23, 248(3)
    lfd   24, 256(3)
    lfd   25, 264(3)
    lfd   26, 272(3)
    lfd   27, 280(3)
    lfd   28, 288(3)
    lfd   29, 296(3)
    lfd   30, 304(3)
    lfd   31, 312(3)
    /* Restore callee-saved AltiVec/VSX v20..v31 (vs52..vs63) from offsets 320..496. */
    addi  6, 3, 320
    lxvd2x 52, 0, 6
    addi  6, 6, 16
    lxvd2x 53, 0, 6
    addi  6, 6, 16
    lxvd2x 54, 0, 6
    addi  6, 6, 16
    lxvd2x 55, 0, 6
    addi  6, 6, 16
    lxvd2x 56, 0, 6
    addi  6, 6, 16
    lxvd2x 57, 0, 6
    addi  6, 6, 16
    lxvd2x 58, 0, 6
    addi  6, 6, 16
    lxvd2x 59, 0, 6
    addi  6, 6, 16
    lxvd2x 60, 0, 6
    addi  6, 6, 16
    lxvd2x 61, 0, 6
    addi  6, 6, 16
    lxvd2x 62, 0, 6
    addi  6, 6, 16
    lxvd2x 63, 0, 6
    mtlr  0
    mtcr  5
    cmpwi 4, 0
    bne   1f
    li    4, 1
1:
    extsw 3, 4
    blr
    .size longjmp, .-longjmp
    .size __pir_longjmp, .-__pir_longjmp

    .section .data
    .p2align 3
_pir_rtas_args:
    /* Big-endian 32-bit RTAS args: token, nargs=0, nret=1, status=0 */
    .byte 0x00, 0x00, 0x20, 0x00
    .byte 0x00, 0x00, 0x00, 0x00
    .byte 0x00, 0x00, 0x00, 0x01
    .byte 0x00, 0x00, 0x00, 0x00

// Copyright (c) 2026 Ummon Karpe
// SPDX-License-Identifier: MIT
//
// Minimal bare-metal Motorola 68040 startup, exception vector table (VBR),
// Goldfish TTY output (0xFF008000), Goldfish virt-ctrl poweroff (0xFF009004),
// and __pir_setjmp / __pir_longjmp for QEMU qemu-system-m68k -M virt -cpu m68040.

    .text
    .p2align 2
    .globl _start
_start:
    movea.l #_stack_top, %sp
    movea.l #0, %a6

    // Install VBR pointing to our exception vector table so `illegal` (vector 4)
    // and division-by-zero (vector 5) exit cleanly with code 132.
    lea     _pir_vbr_table, %a0
    movec   %a0, %vbr

    // Zero .bss [_pir_bss_start, __heap_start)
    move.l  #_pir_bss_start, %d0
    move.l  #__heap_start, %d1
    moveq   #0, %d2
.L_bss_loop:
    cmp.l   %d1, %d0
    bhs     .L_bss_done
    movea.l %d0, %a0
    move.b  %d2, (%a0)
    add.l   #1, %d0
    bra     .L_bss_loop
.L_bss_done:

    // Call main(0, NULL)
    move.l  #0, -(%sp)
    move.l  #0, -(%sp)
    jsr     main
    lea     8(%sp), %sp

    and.l   #255, %d0
    move.l  %d0, -(%sp)
    jsr     _pir_m68k_exit

    .p2align 2
_pir_m68k_trap:
    movea.l #_stack_top, %sp
    move.l  #132, -(%sp)
    jsr     _pir_m68k_exit

    .p2align 2
    .globl __m68k_read_tp
__m68k_read_tp:
    movea.l #0, %a0
    rts

    // void _pir_m68k_putc(int ch) -- writes 1 byte to QEMU Goldfish TTY at 0xFF008000
    .p2align 2
    .globl _pir_m68k_putc
_pir_m68k_putc:
    move.l  4(%sp), %d0
    and.l   #255, %d0
    movea.l #0xFF008000, %a0
    move.l  %d0, (%a0)
    rts

    // void _pir_m68k_exit(int code) -- prints "<<PIR_EXIT:NNN>>\n" and shuts down virt-ctrl
    .p2align 2
    .globl _pir_m68k_exit
_pir_m68k_exit:
    move.l  4(%sp), %d2
    and.l   #255, %d2
    lea     _pir_exit_pfx, %a1
.L_pfx_loop:
    moveq   #0, %d0
    move.b  (%a1), %d0
    tst.l   %d0
    beq     .L_pfx_done
    adda.l  #1, %a1
    movea.l #0xFF008000, %a0
    move.l  %d0, (%a0)
    bra     .L_pfx_loop
.L_pfx_done:
    // Print decimal 0..255 (hundreds, tens, ones)
    move.l  %d2, %d3
    divu.l  #100, %d3
    tst.l   %d3
    beq     .L_skip_h
    move.l  %d3, %d0
    add.l   #48, %d0
    movea.l #0xFF008000, %a0
    move.l  %d0, (%a0)
    muls.l  #100, %d3
    sub.l   %d3, %d2
    bra     .L_do_tens
.L_skip_h:
    cmp.l   #10, %d2
    blt     .L_do_ones
.L_do_tens:
    move.l  %d2, %d3
    divu.l  #10, %d3
    move.l  %d3, %d0
    add.l   #48, %d0
    movea.l #0xFF008000, %a0
    move.l  %d0, (%a0)
    muls.l  #10, %d3
    sub.l   %d3, %d2
.L_do_ones:
    move.l  %d2, %d0
    add.l   #48, %d0
    movea.l #0xFF008000, %a0
    move.l  %d0, (%a0)

    lea     _pir_exit_sfx, %a1
.L_sfx_loop:
    moveq   #0, %d0
    move.b  (%a1), %d0
    tst.l   %d0
    beq     .L_poweroff
    adda.l  #1, %a1
    movea.l #0xFF008000, %a0
    move.l  %d0, (%a0)
    bra     .L_sfx_loop
.L_poweroff:
    movea.l #0xFF009000, %a0
    move.l  #2, 4(%a0)
.L_halt:
    bra     .L_halt

    // int __pir_setjmp(void *jb)
    // Layout of jb (120 bytes):
    //   0..23:   d2..d7 (24B)
    //   24..43:  a2..a6 (20B)
    //   44..47:  caller sp (4B)
    //   48..51:  return pc (4B)
    //   52..123: fp2..fp7 (72B)
    .p2align 2
    .globl __pir_setjmp
__pir_setjmp:
    movea.l 4(%sp), %a0
    movem.l %d2/%d3/%d4/%d5/%d6/%d7/%a2/%a3/%a4/%a5/%a6, (%a0)
    lea     4(%sp), %a1
    move.l  %a1, 44(%a0)
    move.l  (%sp), 48(%a0)
    lea     52(%a0), %a0
    fmovem.x %fp2/%fp3/%fp4/%fp5/%fp6/%fp7, (%a0)
    moveq   #0, %d0
    rts

    // void __pir_longjmp(void *jb, int val)
    .p2align 2
    .globl __pir_longjmp
__pir_longjmp:
    movea.l 4(%sp), %a0
    move.l  8(%sp), %d0
    tst.l   %d0
    bne     .L_lj_nz
    moveq   #1, %d0
.L_lj_nz:
    lea     52(%a0), %a1
    fmovem.x (%a1), %fp2/%fp3/%fp4/%fp5/%fp6/%fp7
    movea.l 44(%a0), %sp
    movea.l 48(%a0), %a1
    movem.l (%a0), %d2/%d3/%d4/%d5/%d6/%d7/%a2/%a3/%a4/%a5/%a6
    jmp     (%a1)

    .section .rodata
    .p2align 2
_pir_exit_pfx:
    .asciz "<<PIR_EXIT:"
_pir_exit_sfx:
    .asciz ">>\n"

    .p2align 4
_pir_vbr_table:
    .long _stack_top
    .long _start
    .long _pir_m68k_trap
    .long _pir_m68k_trap
    .long _pir_m68k_trap
    .long _pir_m68k_trap
    .long _pir_m68k_trap
    .long _pir_m68k_trap
    .long _pir_m68k_trap
    .long _pir_m68k_trap
    .long _pir_m68k_trap
    .long _pir_m68k_trap
    .long _pir_m68k_trap
    .long _pir_m68k_trap
    .long _pir_m68k_trap
    .long _pir_m68k_trap

    .bss
_pir_bss_start:

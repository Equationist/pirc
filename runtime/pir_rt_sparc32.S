/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Bare-metal SPARCv8 (LEON3 / QEMU -M leon3_generic) startup, trap table
 * (register window overflow/underflow + ta 3 window flush + fault -> exit 132),
 * APBUART0 serial output, clean shutdown, atomic spinlock, and setjmp/longjmp.
 */

    .section .text.boot, "ax", @progbits
    .globl _start
    .type _start, @function
    .balign 4
_start:
    /* 1. Install 4096-byte-aligned trap table, set WIM=2 (window 1 invalid),
     *    enable FPU (PSR.EF=0x1000), Supervisor (S=0x80), PIL=15 (0x0F00),
     *    CWP=0, and Enable Traps (ET=0x20). */
    sethi   %hi(_pir_sparc32_tbr), %g1
    or      %g1, %lo(_pir_sparc32_tbr), %g1
    wr      %g1, 0, %tbr
    mov     2, %g1
    wr      %g1, 0, %wim
    rd      %psr, %g1
    andn    %g1, 0x1F, %g1          /* CWP = 0 */
    sethi   %hi(0x1FA0), %g2
    or      %g2, %lo(0x1FA0), %g2   /* EF | PIL=15 | S | ET */
    or      %g1, %g2, %g1
    wr      %g1, 0, %psr
    nop
    nop
    nop

    /* 2. Initialize stack pointer & frame pointer (16-byte aligned, 96-byte frame). */
    sethi   %hi(_stack_top), %sp
    or      %sp, %lo(_stack_top), %sp
    sub     %sp, 96, %sp
    mov     %g0, %fp

    /* 3. Zero BSS [__bss_start, __bss_end). */
    sethi   %hi(__bss_start), %g1
    or      %g1, %lo(__bss_start), %g1
    sethi   %hi(__bss_end), %g2
    or      %g2, %lo(__bss_end), %g2
.Lbss_loop:
    cmp     %g1, %g2
    bgeu    .Lbss_done
    nop
    stb     %g0, [%g1]
    ba      .Lbss_loop
    add     %g1, 1, %g1
.Lbss_done:

    /* 4. Call main(0, 0) and exit with (ret & 0xFF). */
    mov     %g0, %o0
    call    main
    mov     %g0, %o1
    and     %o0, 0xFF, %o0
    call    _pir_sparc32_exit
    nop

    .text
    .balign 4096
_pir_sparc32_tbr:
    /* tt = 0x00 .. 0x04 */
    .rept 5
    ba      _pir_sparc32_trap_abort
    nop
    nop
    nop
    .endr
    /* tt = 0x05: window_overflow */
    ba      _pir_win_overflow
    nop
    nop
    nop
    /* tt = 0x06: window_underflow */
    ba      _pir_win_underflow
    nop
    nop
    nop
    /* tt = 0x07 .. 0x82 (124 entries) */
    .rept 124
    ba      _pir_sparc32_trap_abort
    nop
    nop
    nop
    .endr
    /* tt = 0x83: ta 3 (ST_FLUSH_WINDOWS) */
    ba      _pir_win_flush
    nop
    nop
    nop
    /* tt = 0x84 .. 0xFF (124 entries) */
    .rept 124
    ba      _pir_sparc32_trap_abort
    nop
    nop
    nop
    .endr

    /* Register window overflow handler (NWINDOWS = 8).
     * Entered in the invalid window with ET=0; %l1=PC, %l2=nPC.
     * Clear WIM to 0 during save/restore so neither save nor restore can trap,
     * then install the rotated WIM before rett! */
_pir_win_overflow:
    mov     %wim, %l3
    srl     %l3, 1, %l4
    sll     %l3, 7, %l3
    or      %l3, %l4, %l3
    and     %l3, 0xFF, %l3
    wr      %g0, 0, %wim
    nop
    nop
    nop
    save
    st      %l0, [%sp + 0]
    st      %l1, [%sp + 4]
    st      %l2, [%sp + 8]
    st      %l3, [%sp + 12]
    st      %l4, [%sp + 16]
    st      %l5, [%sp + 20]
    st      %l6, [%sp + 24]
    st      %l7, [%sp + 28]
    st      %i0, [%sp + 32]
    st      %i1, [%sp + 36]
    st      %i2, [%sp + 40]
    st      %i3, [%sp + 44]
    st      %i4, [%sp + 48]
    st      %i5, [%sp + 52]
    st      %i6, [%sp + 56]
    st      %i7, [%sp + 60]
    restore
    wr      %l3, 0, %wim
    nop
    nop
    nop
    jmp     %l1
    rett    %l2

    /* Register window underflow handler (NWINDOWS = 8).
     * Entered at CWP-1 with ET=0; %l1=PC, %l2=nPC. */
_pir_win_underflow:
    mov     %wim, %l3
    sll     %l3, 1, %l4
    srl     %l3, 7, %l3
    or      %l3, %l4, %l3
    and     %l3, 0xFF, %l3
    wr      %g0, 0, %wim
    nop
    nop
    nop
    restore
    restore
    ld      [%sp + 0],  %l0
    ld      [%sp + 4],  %l1
    ld      [%sp + 8],  %l2
    ld      [%sp + 12], %l3
    ld      [%sp + 16], %l4
    ld      [%sp + 20], %l5
    ld      [%sp + 24], %l6
    ld      [%sp + 28], %l7
    ld      [%sp + 32], %i0
    ld      [%sp + 36], %i1
    ld      [%sp + 40], %i2
    ld      [%sp + 44], %i3
    ld      [%sp + 48], %i4
    ld      [%sp + 52], %i5
    ld      [%sp + 56], %i6
    ld      [%sp + 60], %i7
    save
    save
    wr      %l3, 0, %wim
    nop
    nop
    nop
    jmp     %l1
    rett    %l2

    /* Software trap ta 3 (ST_FLUSH_WINDOWS): flush all live register windows
     * from caller outward until old WIM, then set WIM = 1 << ((caller_cwp + 1) & 7). */
_pir_win_flush:
    mov     %g1, %l3
    mov     %g2, %l4
    mov     %g3, %l5
    mov     %g4, %l6
    mov     %wim, %g1
    wr      %g0, 0, %wim
    nop
    nop
    nop
    restore
    mov     1, %g2
.Lflush_loop:
    rd      %psr, %g3
    and     %g3, 7, %g3
    mov     1, %g4
    sll     %g4, %g3, %g4
    andcc   %g4, %g1, %g0
    bne     .Lflush_done
    nop
    st      %l0, [%sp + 0]
    st      %l1, [%sp + 4]
    st      %l2, [%sp + 8]
    st      %l3, [%sp + 12]
    st      %l4, [%sp + 16]
    st      %l5, [%sp + 20]
    st      %l6, [%sp + 24]
    st      %l7, [%sp + 28]
    st      %i0, [%sp + 32]
    st      %i1, [%sp + 36]
    st      %i2, [%sp + 40]
    st      %i3, [%sp + 44]
    st      %i4, [%sp + 48]
    st      %i5, [%sp + 52]
    st      %i6, [%sp + 56]
    st      %i7, [%sp + 60]
    restore
    ba      .Lflush_loop
    add     %g2, 1, %g2
.Lflush_done:
    cmp     %g2, 0
    ble     .Lflush_back
    nop
    save
    ba      .Lflush_done
    sub     %g2, 1, %g2
.Lflush_back:
    /* Back in trap window T = (C - 1) & 7; mark (C + 1) & 7 = (T + 2) & 7 invalid. */
    rd      %psr, %g3
    add     %g3, 2, %g3
    and     %g3, 7, %g3
    mov     1, %g4
    sll     %g4, %g3, %g4
    wr      %g4, 0, %wim
    nop
    nop
    nop
    mov     %l3, %g1
    mov     %l4, %g2
    mov     %l5, %g3
    mov     %l6, %g4
    jmp     %l2
    rett    %l2 + 4

    /* Any unexpected hardware/software trap (div0, illegal insn, unaligned, etc.) -> exit 132. */
_pir_sparc32_trap_abort:
    ba      _pir_sparc32_exit
    mov     132, %o0

    /* Leaf: void _pir_sparc32_putc(int ch) -> GRLIB APBUART0 TX at 0x80000100. */
    .globl _pir_sparc32_putc
    .type _pir_sparc32_putc, @function
_pir_sparc32_putc:
    sethi   %hi(0x80000100), %g1
    or      %g1, %lo(0x80000100), %g1
    and     %o0, 0xFF, %g2
    retl
    st      %g2, [%g1]

    /* Leaf: void _pir_sparc32_exit(int code) -> prints <<PIR_EXIT:NNN>>\n then halts QEMU. */
    .globl _pir_sparc32_exit
    .type _pir_sparc32_exit, @function
_pir_sparc32_exit:
    and     %o0, 0xFF, %o2          /* code in %o2 (0..255) */
    sethi   %hi(0x80000100), %g1
    or      %g1, %lo(0x80000100), %g1
    sethi   %hi(.Lexit_prefix), %g2
    or      %g2, %lo(.Lexit_prefix), %g2
.Lpx_loop:
    ldub    [%g2], %g3
    cmp     %g3, 0
    be      .Lpx_num
    nop
    st      %g3, [%g1]
    ba      .Lpx_loop
    add     %g2, 1, %g2
.Lpx_num:
    /* Print %o2 (0..255) in decimal using repeated subtraction (no div needed). */
    mov     0, %g2                  /* hundreds */
    mov     0, %g3                  /* tens */
.Lh_loop:
    cmp     %o2, 100
    bl      .Lh_done
    nop
    sub     %o2, 100, %o2
    ba      .Lh_loop
    add     %g2, 1, %g2
.Lh_done:
    cmp     %g2, 0
    be      .Lt_loop
    nop
    add     %g2, 48, %g4
    st      %g4, [%g1]
.Lt_loop:
    cmp     %o2, 10
    bl      .Lt_done
    nop
    sub     %o2, 10, %o2
    ba      .Lt_loop
    add     %g3, 1, %g3
.Lt_done:
    orcc    %g2, %g3, %g0
    be      .Lo_put
    nop
    add     %g3, 48, %g4
    st      %g4, [%g1]
.Lo_put:
    add     %o2, 48, %g4
    st      %g4, [%g1]
    mov     62, %g4                 /* '>' */
    st      %g4, [%g1]
    st      %g4, [%g1]
    mov     10, %g4                 /* '\n' */
    st      %g4, [%g1]

    /* Disable traps (ET=0) and execute ta 0 -> SPARC error mode -> QEMU -no-reboot exits 0. */
    rd      %psr, %g2
    andn    %g2, 0x20, %g2
    wr      %g2, 0, %psr
    nop
    nop
    nop
    ta      0
.Lhalt:
    ba      .Lhalt
    nop

    /* Leaf: int __pir_setjmp(void *jb) */
    .globl __pir_setjmp
    .type __pir_setjmp, @function
__pir_setjmp:
    ta      3                       /* flush caller register windows to stack */
    st      %sp, [%o0 + 0]
    st      %fp, [%o0 + 4]
    st      %o7, [%o0 + 8]
    st      %l0, [%o0 + 12]
    st      %l1, [%o0 + 16]
    st      %l2, [%o0 + 20]
    st      %l3, [%o0 + 24]
    st      %l4, [%o0 + 28]
    st      %l5, [%o0 + 32]
    st      %l6, [%o0 + 36]
    st      %l7, [%o0 + 40]
    st      %i0, [%o0 + 44]
    st      %i1, [%o0 + 48]
    st      %i2, [%o0 + 52]
    st      %i3, [%o0 + 56]
    st      %i4, [%o0 + 60]
    st      %i5, [%o0 + 64]
    st      %i7, [%o0 + 68]
    retl
    mov     0, %o0

    /* Leaf: void __pir_longjmp(void *jb, int val) */
    .globl __pir_longjmp
    .type __pir_longjmp, @function
__pir_longjmp:
    ta      3                       /* flush active windows & invalidate caller window so next restore reloads from [%fp] */
    cmp     %o1, 0
    bne     .Llj_ok
    nop
    mov     1, %o1
.Llj_ok:
    ld      [%o0 + 0],  %sp
    ld      [%o0 + 4],  %fp
    ld      [%o0 + 8],  %o7
    ld      [%o0 + 12], %l0
    ld      [%o0 + 16], %l1
    ld      [%o0 + 20], %l2
    ld      [%o0 + 24], %l3
    ld      [%o0 + 28], %l4
    ld      [%o0 + 32], %l5
    ld      [%o0 + 36], %l6
    ld      [%o0 + 40], %l7
    ld      [%o0 + 44], %i0
    ld      [%o0 + 48], %i1
    ld      [%o0 + 52], %i2
    ld      [%o0 + 56], %i3
    ld      [%o0 + 60], %i4
    ld      [%o0 + 64], %i5
    ld      [%o0 + 68], %i7
    retl
    mov     %o1, %o0

    .section .rodata, "a", @progbits
.Lexit_prefix:
    .asciz  "<<PIR_EXIT:"

    .section .bss, "aw", @nobits
    .globl __pir_sparc32_lock
    .balign 4
__pir_sparc32_lock:
    .skip   4

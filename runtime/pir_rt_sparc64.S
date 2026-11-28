/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Bare-metal SPARCv9 64-bit Big-Endian (QEMU -M sun4u, MMU off) startup,
 * 32KB-aligned trap table (inline spill_0_normal / fill_0_normal + fault -> exit 132),
 * COM1 (0x1fe020003f8 ASI 0x15) serial output, clean shutdown, and flushw setjmp/longjmp.
 */

    .section .text.boot, "ax", @progbits
    .globl _start
    .type _start, @function
    .balign 4
_start:
    /* 1. Clear TL=0, enable FPU (PSTATE.PEF=0x10 | PRIV=0x04 | IE=0x02, FPRS.FEF=4),
     *    initialize register window state (NWINDOWS=8 -> cansave=6, cleanwin=7),
     *    and install 32KB-aligned %tba. */
    wrpr    %g0, 0, %tl
    wrpr    %g0, 0x16, %pstate
    wr      %g0, 4, %fprs
    wrpr    %g0, 0, %cwp
    wrpr    %g0, 6, %cansave
    wrpr    %g0, 0, %canrestore
    wrpr    %g0, 0, %otherwin
    wrpr    %g0, 7, %cleanwin
    wrpr    %g0, 0, %wstate

    sethi   %hi(_pir_sparc64_tba), %g1
    or      %g1, %lo(_pir_sparc64_tba), %g1
    wrpr    %g1, 0, %tba

    /* 2. Initialize stack pointer with SPARCv9 +2047 bias:
     *    %sp = _stack_top - 176 - 2047  =>  (%sp + 2047) is 16-byte aligned! */
    sethi   %hi(_stack_top), %sp
    or      %sp, %lo(_stack_top), %sp
    sub     %sp, 176 + 2047, %sp
    mov     %g0, %fp

    /* 3. Zero BSS [__bss_start, __bss_end). */
    sethi   %hi(__bss_start), %g1
    or      %g1, %lo(__bss_start), %g1
    sethi   %hi(__bss_end), %g2
    or      %g2, %lo(__bss_end), %g2
.Lbss_loop:
    cmp     %g1, %g2
    bgeu    %xcc, .Lbss_done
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
    call    _pir_sparc64_exit
    nop

    .text
    .balign 32768
_pir_sparc64_tba:
    /* TL = 0, tt = 0x000 .. 0x07F (128 entries x 32B) */
    .rept 128
    ba      %xcc, _pir_sparc64_trap_abort
    nop
    nop
    nop
    nop
    nop
    nop
    nop
    .endr

    /* TL = 0, tt = 0x080 .. 0x083: spill_0_normal (128B = 32 insns inline!) */
    stx     %l0, [%sp + 2047 + 0]
    stx     %l1, [%sp + 2047 + 8]
    stx     %l2, [%sp + 2047 + 16]
    stx     %l3, [%sp + 2047 + 24]
    stx     %l4, [%sp + 2047 + 32]
    stx     %l5, [%sp + 2047 + 40]
    stx     %l6, [%sp + 2047 + 48]
    stx     %l7, [%sp + 2047 + 56]
    stx     %i0, [%sp + 2047 + 64]
    stx     %i1, [%sp + 2047 + 72]
    stx     %i2, [%sp + 2047 + 80]
    stx     %i3, [%sp + 2047 + 88]
    stx     %i4, [%sp + 2047 + 96]
    stx     %i5, [%sp + 2047 + 104]
    stx     %i6, [%sp + 2047 + 112]
    stx     %i7, [%sp + 2047 + 120]
    saved
    retry
    .rept 14
    nop
    .endr

    /* TL = 0, tt = 0x084 .. 0x0BF (60 entries x 32B) */
    .rept 60
    ba      %xcc, _pir_sparc64_trap_abort
    nop
    nop
    nop
    nop
    nop
    nop
    nop
    .endr

    /* TL = 0, tt = 0x0C0 .. 0x0C3: fill_0_normal (128B = 32 insns inline!) */
    ldx     [%sp + 2047 + 0],   %l0
    ldx     [%sp + 2047 + 8],   %l1
    ldx     [%sp + 2047 + 16],  %l2
    ldx     [%sp + 2047 + 24],  %l3
    ldx     [%sp + 2047 + 32],  %l4
    ldx     [%sp + 2047 + 40],  %l5
    ldx     [%sp + 2047 + 48],  %l6
    ldx     [%sp + 2047 + 56],  %l7
    ldx     [%sp + 2047 + 64],  %i0
    ldx     [%sp + 2047 + 72],  %i1
    ldx     [%sp + 2047 + 80],  %i2
    ldx     [%sp + 2047 + 88],  %i3
    ldx     [%sp + 2047 + 96],  %i4
    ldx     [%sp + 2047 + 104], %i5
    ldx     [%sp + 2047 + 112], %i6
    ldx     [%sp + 2047 + 120], %i7
    restored
    retry
    .rept 14
    nop
    .endr

    /* TL = 0, tt = 0x0C4 .. 0x1FF (316 entries x 32B) + TL > 0 (512 entries x 32B) */
    .rept 828
    ba      %xcc, _pir_sparc64_trap_abort
    nop
    nop
    nop
    nop
    nop
    nop
    nop
    .endr

    /* Any unexpected trap (div0, illegal insn, ta 5 trap, unaligned) -> exit 132. */
_pir_sparc64_trap_abort:
    call    _pir_sparc64_exit
    mov     132, %o0

    /* Leaf: void _pir_sparc64_putc(int ch) -> sun4u COM1 at 0x1fe020003f8 (ASI 0x15). */
    .globl _pir_sparc64_putc
    .type _pir_sparc64_putc, @function
_pir_sparc64_putc:
    sethi   %hi(0x1fe00000), %g1
    sllx    %g1, 12, %g1
    sethi   %hi(0x02000000), %g2
    or      %g1, %g2, %g1
    or      %g1, 0x3f8, %g1
    and     %o0, 0xFF, %g2
    retl
    stba    %g2, [%g1] 0x15

    /* Leaf: void _pir_sparc64_exit(int code) -> prints <<PIR_EXIT:NNN>>\n then halts QEMU. */
    .globl _pir_sparc64_exit
    .type _pir_sparc64_exit, @function
_pir_sparc64_exit:
    and     %o0, 0xFF, %o2
    sethi   %hi(0x1fe00000), %g1
    sllx    %g1, 12, %g1
    sethi   %hi(0x02000000), %g2
    or      %g1, %g2, %g1
    or      %g1, 0x3f8, %g1
    sethi   %hi(.Lexit_prefix), %g2
    or      %g2, %lo(.Lexit_prefix), %g2
.Lpx_loop:
    ldub    [%g2], %g3
    cmp     %g3, 0
    be      %xcc, .Lpx_num
    nop
    stba    %g3, [%g1] 0x15
    ba      .Lpx_loop
    add     %g2, 1, %g2
.Lpx_num:
    mov     0, %g2
    mov     0, %g3
.Lh_loop:
    cmp     %o2, 100
    bl      %xcc, .Lh_done
    nop
    sub     %o2, 100, %o2
    ba      .Lh_loop
    add     %g2, 1, %g2
.Lh_done:
    cmp     %g2, 0
    be      %xcc, .Lt_loop
    nop
    add     %g2, 48, %g4
    stba    %g4, [%g1] 0x15
.Lt_loop:
    cmp     %o2, 10
    bl      %xcc, .Lt_done
    nop
    sub     %o2, 10, %o2
    ba      .Lt_loop
    add     %g3, 1, %g3
.Lt_done:
    orcc    %g2, %g3, %g0
    be      %xcc, .Lo_put
    nop
    add     %g3, 48, %g4
    stba    %g4, [%g1] 0x15
.Lo_put:
    add     %o2, 48, %g4
    stba    %g4, [%g1] 0x15
    mov     62, %g4
    stba    %g4, [%g1] 0x15
    stba    %g4, [%g1] 0x15
    mov     10, %g4
    stba    %g4, [%g1] 0x15

    /* Force immediate QEMU termination via MAXTL error state (TL=5 + ta 0). */
    wrpr    %g0, 5, %tl
    ta      0
.Lhalt:
    ba      .Lhalt
    nop

    /* Leaf: int __pir_setjmp(void *jb) */
    .globl __pir_setjmp
    .type __pir_setjmp, @function
__pir_setjmp:
    flushw
    stx     %sp, [%o0 + 0]
    stx     %fp, [%o0 + 8]
    stx     %o7, [%o0 + 16]
    stx     %l0, [%o0 + 24]
    stx     %l1, [%o0 + 32]
    stx     %l2, [%o0 + 40]
    stx     %l3, [%o0 + 48]
    stx     %l4, [%o0 + 56]
    stx     %l5, [%o0 + 64]
    stx     %l6, [%o0 + 72]
    stx     %l7, [%o0 + 80]
    stx     %i0, [%o0 + 88]
    stx     %i1, [%o0 + 96]
    stx     %i2, [%o0 + 104]
    stx     %i3, [%o0 + 112]
    stx     %i4, [%o0 + 120]
    stx     %i5, [%o0 + 128]
    stx     %i7, [%o0 + 136]
    retl
    mov     0, %o0

    /* Leaf: void __pir_longjmp(void *jb, int val) */
    .globl __pir_longjmp
    .type __pir_longjmp, @function
__pir_longjmp:
    flushw
    cmp     %o1, 0
    bne     %xcc, .Llj_ok
    nop
    mov     1, %o1
.Llj_ok:
    ldx     [%o0 + 0],   %sp
    ldx     [%o0 + 8],   %fp
    ldx     [%o0 + 16],  %o7
    ldx     [%o0 + 24],  %l0
    ldx     [%o0 + 32],  %l1
    ldx     [%o0 + 40],  %l2
    ldx     [%o0 + 48],  %l3
    ldx     [%o0 + 56],  %l4
    ldx     [%o0 + 64],  %l5
    ldx     [%o0 + 72],  %l6
    ldx     [%o0 + 80],  %l7
    ldx     [%o0 + 88],  %i0
    ldx     [%o0 + 96],  %i1
    ldx     [%o0 + 104], %i2
    ldx     [%o0 + 112], %i3
    ldx     [%o0 + 120], %i4
    ldx     [%o0 + 128], %i5
    ldx     [%o0 + 136], %i7
    retl
    mov     %o1, %o0

    .section .rodata, "a", @progbits
.Lexit_prefix:
    .asciz  "<<PIR_EXIT:"

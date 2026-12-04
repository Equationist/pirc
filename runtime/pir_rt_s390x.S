/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Bare-metal IBM s390x (SystemZ z13) startup, trap handler, SCLP VT220 console,
 * disabled-wait halt, and setjmp/longjmp for QEMU s390-ccw-virtio.
 */

    .section .text.startup, "ax", @progbits
    .globl _start
    .type _start, @function
    .p2align 3
_start:
    /* Set initial stack pointer below __stack_top */
    lgrl    %r15, .Lstack_top
    aghi    %r15, -160
    lghi    %r0, 0
    stg     %r0, 0(%r15)

    /* Enable AFP (CR0 bit 45 = 0x00040000) and Vector Facility (CR0 bit 46 = 0x00020000) */
    stctg   %c0, %c0, 8(%r15)
    lg      %r0, 8(%r15)
    oilf    %r0, 0x00060000
    stg     %r0, 8(%r15)
    lctlg   %c0, %c0, 8(%r15)

    /* Install Program Interruption New PSW at physical 0x01d0 -> _pir_s390x_trap */
    lgrl    %r0, .Ltrap_psw_hi
    lgrl    %r1, .Ltrap_psw_lo
    lghi    %r2, 0x1d0
    stg     %r0, 0(%r2)
    stg     %r1, 8(%r2)

    /* Zero .bss [__bss_start, __bss_end) */
    lgrl    %r2, .Lbss_start
    lgrl    %r3, .Lbss_end
    lghi    %r0, 0
1:
    clgr    %r2, %r3
    jghe    2f
    stc     %r0, 0(%r2)
    aghi    %r2, 1
    jg      1b
2:

    /* Initialize SCLP VT220 console (Write Event Mask = 0x00780005, mask = 0x40) */
    lgrl    %r2, .Lsccb_init_addr
    llilf   %r1, 0x00780005
    .insn   rre, 0xb2200000, %r1, %r2

    /* Call main(0, NULL) and pass return value to _pir_s390x_exit */
    lghi    %r2, 0
    lghi    %r3, 0
    brasl   %r14, main
    brasl   %r14, _pir_s390x_exit
    jg      _pir_s390x_halt
    .size _start, .-_start

    .p2align 3
.Lstack_top:       .quad __stack_top
.Lbss_start:       .quad __bss_start
.Lbss_end:         .quad __bss_end
.Ltrap_psw_hi:     .quad 0x0000000180000000
.Ltrap_psw_lo:     .quad _pir_s390x_trap
.Lsccb_init_addr:  .quad _pir_sclp_init_sccb

    .section .text, "ax", @progbits

/* Program interruption handler (PIR_OP_TRAP = .short 0x0000): exit with code 132 (SIGILL) */
    .globl _pir_s390x_trap
    .type _pir_s390x_trap, @function
    .p2align 3
_pir_s390x_trap:
    lgrl    %r15, .Ltrap_stack
    aghi    %r15, -160
    lghi    %r0, 0
    stg     %r0, 0(%r15)
    lghi    %r2, 132
    brasl   %r14, _pir_s390x_exit
    jg      _pir_s390x_halt
    .size _pir_s390x_trap, .-_pir_s390x_trap
    .p2align 3
.Ltrap_stack: .quad __stack_top

/* int _pir_s390x_putchar(int ch) via SCLP Write Event Data (0x00760005, VT220 type 0x1a) */
    .globl _pir_s390x_putchar
    .type _pir_s390x_putchar, @function
    .p2align 3
_pir_s390x_putchar:
    lgr     %r3, %r2
    lgrl    %r2, .Lsccb_tx_addr
    lghi    %r0, 15
    sth     %r0, 0(%r2)         /* SCCB length = 15 */
    lghi    %r0, 0
    st      %r0, 2(%r2)         /* reserved + flags */
    sth     %r0, 6(%r2)         /* response code = 0 */
    lghi    %r0, 7
    sth     %r0, 8(%r2)         /* Event Buffer length = 7 */
    lghi    %r0, 0x1a
    stc     %r0, 10(%r2)        /* Event Type = VT220 (0x1a) */
    lghi    %r0, 0
    stc     %r0, 11(%r2)        /* Flags = 0 */
    sth     %r0, 12(%r2)        /* Reserved = 0 */
    stc     %r3, 14(%r2)        /* Character byte */
    llilf   %r1, 0x00760005
    .insn   rre, 0xb2200000, %r1, %r2
    lgr     %r2, %r3
    br      %r14
    .size _pir_s390x_putchar, .-_pir_s390x_putchar
    .p2align 3
.Lsccb_tx_addr: .quad _pir_sclp_tx_sccb

/* Clean instant QEMU shutdown via disabled-wait PSW */
    .globl _pir_s390x_halt
    .type _pir_s390x_halt, @function
    .p2align 3
_pir_s390x_halt:
    larl    %r1, .Lhalt_psw
    lpswe   0(%r1)
    jg      _pir_s390x_halt
    .size _pir_s390x_halt, .-_pir_s390x_halt
    .p2align 3
.Lhalt_psw:
    .quad 0x0002000180000000
    .quad 0x0000000000000000

/* int __pir_setjmp(void *env) */
    .globl __pir_setjmp
    .type __pir_setjmp, @function
    .p2align 3
__pir_setjmp:
    stmg    %r6, %r15, 0(%r2)
    std     %f8,  80(%r2)
    std     %f9,  88(%r2)
    std     %f10, 96(%r2)
    std     %f11, 104(%r2)
    std     %f12, 112(%r2)
    std     %f13, 120(%r2)
    std     %f14, 128(%r2)
    std     %f15, 136(%r2)
    lghi    %r2, 0
    br      %r14
    .size __pir_setjmp, .-__pir_setjmp

/* void __pir_longjmp(void *env, int val) */
    .globl __pir_longjmp
    .type __pir_longjmp, @function
    .p2align 3
__pir_longjmp:
    lgr     %r1, %r2
    ltgfr   %r2, %r3
    jgne    1f
    lghi    %r2, 1
1:
    ld      %f8,  80(%r1)
    ld      %f9,  88(%r1)
    ld      %f10, 96(%r1)
    ld      %f11, 104(%r1)
    ld      %f12, 112(%r1)
    ld      %f13, 120(%r1)
    ld      %f14, 128(%r1)
    ld      %f15, 136(%r1)
    lmg     %r6, %r15, 0(%r1)
    br      %r14
    .size __pir_longjmp, .-__pir_longjmp

    .section .data, "aw", @progbits
    .p2align 12
_pir_sclp_init_sccb:
    .short  28                  /* SCCB length */
    .short  0
    .short  0
    .short  0                   /* response code */
    .short  0                   /* reserved */
    .short  4                   /* mask length = 4 */
    .long   0x00000040          /* receive mask: VT220 */
    .long   0x00000040          /* send mask: VT220 */
    .long   0                   /* sclp receive mask */
    .long   0                   /* sclp send mask */

    .section .bss, "aw", @nobits
    .p2align 12
_pir_sclp_tx_sccb:
    .space  4096

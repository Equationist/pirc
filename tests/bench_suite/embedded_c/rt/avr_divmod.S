; Copyright (c) 2026 Ummon Karpe
; SPDX-License-Identifier: MIT
;
; AVR EABI __udivmodsi4 / __divmodsi4 wrappers forwarding to pir_rt_avr.c's
; __udivsi3 / __umodsi3 / __divsi3 / __modsi3 so clang and pirc share the
; exact same 32-bit division helpers on ATmega1280.
;
; ABI: in  r25:r22 = dividend (a), r21:r18 = divisor (b)
;      out r21:r18 = quotient (q), r25:r22 = remainder (r)

    .text
    .globl __udivmodsi4
__udivmodsi4:
    push r10
    push r11
    push r12
    push r13
    push r14
    push r15
    push r16
    push r17
    movw r10, r22
    movw r12, r24
    movw r14, r18
    movw r16, r20
    call __udivsi3
    ; q is now in r25:r22; save q in r14..r17 after loading b
    push r22
    push r23
    push r24
    push r25
    movw r22, r10
    movw r24, r12
    movw r18, r14
    movw r20, r16
    call __umodsi3
    ; r is now in r25:r22; pop q into r21:r18
    pop  r21
    pop  r20
    pop  r19
    pop  r18
    pop  r17
    pop  r16
    pop  r15
    pop  r14
    pop  r13
    pop  r12
    pop  r11
    pop  r10
    ret

    .globl __divmodsi4
__divmodsi4:
    push r10
    push r11
    push r12
    push r13
    push r14
    push r15
    push r16
    push r17
    movw r10, r22
    movw r12, r24
    movw r14, r18
    movw r16, r20
    call __divsi3
    push r22
    push r23
    push r24
    push r25
    movw r22, r10
    movw r24, r12
    movw r18, r14
    movw r20, r16
    call __modsi3
    pop  r21
    pop  r20
    pop  r19
    pop  r18
    pop  r17
    pop  r16
    pop  r15
    pop  r14
    pop  r13
    pop  r12
    pop  r11
    pop  r10
    ret

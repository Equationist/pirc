; Copyright (c) 2026 Ummon Karpe
; SPDX-License-Identifier: BSD-3-Clause
;
; Bare-metal TI MSP430 startup, MMIO I/O (0x0020 putc, 0x0022 exit),
; __mspabi_mpyi / __mspabi_mpyl, and __pir_setjmp / __pir_longjmp.

	.section .text.boot,"ax",@progbits
	.p2align 1
	.globl _start
	.type _start, @function
_start:
	mov #__stack_top, r1
	; Zero .bss
	mov #__bss_start, r12
	mov #__bss_end, r13
1:
	cmp r13, r12
	jhs 2f
	mov.b #0, 0(r12)
	inc r12
	jmp 1b
2:
#ifdef PIR_MSP430_MAIN_I32_SRET
	sub #4, r1
	mov r1, r12
	call #main
	mov 0(r1), r12
#else
	mov #0, r12
	mov #0, r13
	call #main
#endif
	and #255, r12
	call #__pir_msp430_exit
3:
	jmp 3b
	.size _start, .-_start

	.text
	.p2align 1
	.globl __pir_msp430_exit
	.type __pir_msp430_exit, @function
__pir_msp430_exit:
	mov.b r12, &0x0022
1:
	jmp 1b
	.size __pir_msp430_exit, .-__pir_msp430_exit

	.p2align 1
	.globl __pir_msp430_putc
	.type __pir_msp430_putc, @function
__pir_msp430_putc:
	mov.b r12, &0x0020
	ret
	.size __pir_msp430_putc, .-__pir_msp430_putc

	; int __pir_setjmp(void *jb) -- saves r4..r10, caller SP, return PC (18 bytes)
	.p2align 1
	.globl __pir_setjmp
	.type __pir_setjmp, @function
__pir_setjmp:
	mov r4,   0(r12)
	mov r5,   2(r12)
	mov r6,   4(r12)
	mov r7,   6(r12)
	mov r8,   8(r12)
	mov r9,  10(r12)
	mov r10, 12(r12)
	mov r1,  r13
	add #2,  r13
	mov r13, 14(r12)
	mov 0(r1), r13
	mov r13, 16(r12)
	mov #0, r12
	mov #0, r13
	ret
	.size __pir_setjmp, .-__pir_setjmp

	; void __pir_longjmp(void *jb, int val)
	.p2align 1
	.globl __pir_longjmp
	.type __pir_longjmp, @function
__pir_longjmp:
	mov r12, r11
	mov r13, r12
	mov #0, r13
	cmp #0, r12
	jne 1f
	mov #1, r12
1:
	mov  0(r11), r4
	mov  2(r11), r5
	mov  4(r11), r6
	mov  6(r11), r7
	mov  8(r11), r8
	mov 10(r11), r9
	mov 12(r11), r10
	mov 14(r11), r1
	mov 16(r11), r0
	.size __pir_longjmp, .-__pir_longjmp

	; int16_t __mspabi_mpyi(int16_t a: r12, int16_t b: r13) -> r12
	.p2align 1
	.globl __mspabi_mpyi
	.type __mspabi_mpyi, @function
__mspabi_mpyi:
	mov r12, r14
	mov #0, r12
1:
	bit #1, r13
	jz 2f
	add r14, r12
2:
	rla r14
	clrc
	rrc r13
	jnz 1b
	ret
	.size __mspabi_mpyi, .-__mspabi_mpyi

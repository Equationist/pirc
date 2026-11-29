# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: BSD-3-Clause
#
# Bare-metal Xtensa Call0 (dc232b / QEMU -M sim -cpu dc232b) startup,
# simcall semihosting I/O & exit, and setjmp/longjmp.

	.text
	.p2align 2
	.literal_position
	.literal .L_sp_init, 0xD0800000
	.globl _start
	.type _start, @function
_start:
	l32r a1, .L_sp_init
	movi a15, 0
	movi a2, 0
	movi a3, 0
	call0 main
	movi a8, 255
	and a3, a2, a8
	movi a2, 1
	simcall
	ill
	.size _start, .-_start

	.p2align 2
	.globl _pir_xt_exit
	.type _pir_xt_exit, @function
_pir_xt_exit:
	movi a8, 255
	and a3, a2, a8
	movi a2, 1
	simcall
	ill
	.size _pir_xt_exit, .-_pir_xt_exit

	.p2align 2
	.globl _pir_xt_putc
	.type _pir_xt_putc, @function
_pir_xt_putc:
	addi a1, a1, -16
	s8i a2, a1, 0
	movi a2, 4
	movi a3, 1
	mov a4, a1
	movi a5, 1
	simcall
	addi a1, a1, 16
	ret
	.size _pir_xt_putc, .-_pir_xt_putc

	.p2align 2
	.globl __pir_setjmp
	.type __pir_setjmp, @function
__pir_setjmp:
	# Save a0 (RA), a1 (SP), a12, a13, a14, a15 (FP) into jb[0..23]
	s32i a0, a2, 0
	s32i a1, a2, 4
	s32i a12, a2, 8
	s32i a13, a2, 12
	s32i a14, a2, 16
	s32i a15, a2, 20
	movi a2, 0
	ret
	.size __pir_setjmp, .-__pir_setjmp

	.p2align 2
	.globl __pir_longjmp
	.type __pir_longjmp, @function
__pir_longjmp:
	# Restore a0, a1, a12..a15 from a2; return (a3 ? a3 : 1) in a2
	l32i a0, a2, 0
	l32i a1, a2, 4
	l32i a12, a2, 8
	l32i a13, a2, 12
	l32i a14, a2, 16
	l32i a15, a2, 20
	mov a2, a3
	bnez a2, .L_lj_ok
	movi a2, 1
.L_lj_ok:
	ret
	.size __pir_longjmp, .-__pir_longjmp

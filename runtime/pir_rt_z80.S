; Copyright (c) 2026 Ummon Karpe
; SPDX-License-Identifier: MIT
;
; Bare-metal Zilog Z80 startup, uCsim simif I/O (0xFFFF write/stop, 0xFFFE exit),
; indirect call trampoline, __pir_setjmp / __pir_longjmp, and hand-tuned 16-bit
; __mulhi3 / __udivhi3 / __umodhi3 / __divhi3 / __modhi3.
;
; ABI register mapping:
;   r0 = DE            (caller-saved arg0/ret0)
;   r1 = BC            (caller-saved arg1/ret1)
;   r2 = 0xFF80..0xFF81 (caller-saved arg2/ret2)
;   r3 = 0xFF82..0xFF83 (caller-saved arg3/ret3)
;   r4..r9 = 0xFF84..0xFF8F (callee-saved)
;   t0..t2 = 0xFF90..0xFF95 (caller-saved regalloc scratches)
;   rt_tmp = 0xFF96..0xFF97 (runtime scratch)
;   fp = IX, sp = SP (initialized to 0xFF7E)

	.section .text.startup, "ax", @progbits
	.globl _start
	.type _start, @function
_start:
	LD SP, 0xFF7E
	CALL __pir_z80_call_main
	LD A, E
	LD (0xFFFE), A
	LD A, 0x73
	LD (0xFFFF), A
	HALT
	.size _start, .-_start

	.text
	.weak __pir_z80_call_main
	.type __pir_z80_call_main, @function
__pir_z80_call_main:
	LD DE, 0x0000
	LD BC, 0x0000
	CALL main
	RET
	.size __pir_z80_call_main, .-__pir_z80_call_main

	.globl __z80_icall
	.type __z80_icall, @function
__z80_icall:
	JP (HL)
	.size __z80_icall, .-__z80_icall

	.globl __pir_z80_putc
	.type __pir_z80_putc, @function
__pir_z80_putc:
	LD HL, 0xFFFF
	LD (HL), 0x77
	LD (HL), E
	RET
	.size __pir_z80_putc, .-__pir_z80_putc

	.globl __pir_z80_exit
	.type __pir_z80_exit, @function
__pir_z80_exit:
	LD A, E
	LD (0xFFFE), A
	LD A, 0x73
	LD (0xFFFF), A
	HALT
	.size __pir_z80_exit, .-__pir_z80_exit

; int __pir_setjmp(void *jb: DE) -> 0 (in DE)
; Saves r4..r9 (12B), IX (2B), ret PC (2B), caller SP (2B) = 18B (<= 24B jb).
	.globl __pir_setjmp
	.type __pir_setjmp, @function
__pir_setjmp:
	LD HL, 0xFF84
	LD BC, 0x000C
	LDIR
	PUSH IX
	POP HL
	LD A, L
	LD (DE), A
	INC DE
	LD A, H
	LD (DE), A
	INC DE
	POP HL
	PUSH HL
	LD A, L
	LD (DE), A
	INC DE
	LD A, H
	LD (DE), A
	INC DE
	LD HL, 0x0002
	ADD HL, SP
	LD A, L
	LD (DE), A
	INC DE
	LD A, H
	LD (DE), A
	LD DE, 0x0000
	RET
	.size __pir_setjmp, .-__pir_setjmp

; void __pir_longjmp(void *jb: DE, int val: BC)
	.globl __pir_longjmp
	.type __pir_longjmp, @function
__pir_longjmp:
	LD A, B
	OR C
	JR NZ, .Ljmp_nz
	INC BC
.Ljmp_nz:
	LD (0xFF96), BC
	EX DE, HL
	LD DE, 0xFF84
	LD BC, 0x000C
	LDIR
	LD E, (HL)
	INC HL
	LD D, (HL)
	INC HL
	PUSH DE
	POP IX
	LD C, (HL)
	INC HL
	LD B, (HL)
	INC HL
	LD A, (HL)
	INC HL
	LD H, (HL)
	LD L, A
	LD SP, HL
	PUSH BC
	LD DE, (0xFF96)
	RET
	.size __pir_longjmp, .-__pir_longjmp

; uint16_t __mulhi3(uint16_t a: DE, uint16_t b: BC) -> DE
	.globl __mulhi3
	.type __mulhi3, @function
__mulhi3:
	LD HL, 0x0000
	LD A, 0x10
.Lmul_lp:
	ADD HL, HL
	SLA C
	RL B
	JR NC, .Lmul_sk
	ADD HL, DE
.Lmul_sk:
	DEC A
	JR NZ, .Lmul_lp
	EX DE, HL
	RET
	.size __mulhi3, .-__mulhi3

; Shared unsigned 16/16 division core: DE = a, BC = b -> DE = quot, HL = rem
	.type __udivmod16, @function
__udivmod16:
	LD HL, 0x0000
	LD A, 0x10
.Ludiv_lp:
	SLA E
	RL D
	ADC HL, HL
	JR C, .Ludiv_ovf
	OR A
	SBC HL, BC
	JR NC, .Ludiv_set
	ADD HL, BC
	JR .Ludiv_nxt
.Ludiv_ovf:
	OR A
	SBC HL, BC
.Ludiv_set:
	INC E
.Ludiv_nxt:
	DEC A
	JR NZ, .Ludiv_lp
	RET
	.size __udivmod16, .-__udivmod16

; uint16_t __udivhi3(uint16_t a: DE, uint16_t b: BC) -> DE
	.globl __udivhi3
	.type __udivhi3, @function
__udivhi3:
	JP __udivmod16
	.size __udivhi3, .-__udivhi3

; uint16_t __umodhi3(uint16_t a: DE, uint16_t b: BC) -> DE
	.globl __umodhi3
	.type __umodhi3, @function
__umodhi3:
	CALL __udivmod16
	EX DE, HL
	RET
	.size __umodhi3, .-__umodhi3

; int16_t __divhi3(int16_t a: DE, int16_t b: BC) -> DE
	.globl __divhi3
	.type __divhi3, @function
__divhi3:
	LD A, D
	XOR B
	PUSH AF
	BIT 7, D
	JR Z, .Lsdiv_a_pos
	XOR A
	SUB E
	LD E, A
	SBC A, A
	SUB D
	LD D, A
.Lsdiv_a_pos:
	BIT 7, B
	JR Z, .Lsdiv_b_pos
	XOR A
	SUB C
	LD C, A
	SBC A, A
	SUB B
	LD B, A
.Lsdiv_b_pos:
	CALL __udivmod16
	POP AF
	BIT 7, A
	JR Z, .Lsdiv_done
	XOR A
	SUB E
	LD E, A
	SBC A, A
	SUB D
	LD D, A
.Lsdiv_done:
	RET
	.size __divhi3, .-__divhi3

; int16_t __modhi3(int16_t a: DE, int16_t b: BC) -> DE
	.globl __modhi3
	.type __modhi3, @function
__modhi3:
	LD A, D
	PUSH AF
	BIT 7, D
	JR Z, .Lsmod_a_pos
	XOR A
	SUB E
	LD E, A
	SBC A, A
	SUB D
	LD D, A
.Lsmod_a_pos:
	BIT 7, B
	JR Z, .Lsmod_b_pos
	XOR A
	SUB C
	LD C, A
	SBC A, A
	SUB B
	LD B, A
.Lsmod_b_pos:
	CALL __udivmod16
	EX DE, HL
	POP AF
	BIT 7, A
	JR Z, .Lsmod_done
	XOR A
	SUB E
	LD E, A
	SBC A, A
	SUB D
	LD D, A
.Lsmod_done:
	RET
	.size __modhi3, .-__modhi3

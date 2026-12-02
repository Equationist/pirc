; Copyright (c) 2026 Ummon Karpe
; SPDX-License-Identifier: BSD-3-Clause
;
; Bare-metal Intel 8051 (MCS-51) startup, MMIO I/O (XDATA 0xFFF0 putc, 0xFFF1 exit),
; indirect call trampoline, __pir_setjmp / __pir_longjmp, and hand-tuned 16-bit
; hardware-accelerated __mulhi3 / __udivhi3 / __umodhi3 / __divhi3 / __modhi3.
;
; ABI register mapping (IRAM):
;   r0 = R0:R1 (0x00:0x01) arg0/ret0   r1 = R2:R3 (0x02:0x03) arg1/ret1
;   r2 = R4:R5 (0x04:0x05) arg2/ret2   r3 = R6:R7 (0x06:0x07) arg3/ret3
;   r4..r9 = 0x20..0x2B (callee-saved) r13 = 0x0A:0x0B (callee-saved)
;   SPX = 0x0C:0x0D (XDATA stack ptr)  FPX = 0x0E:0x0F (XDATA frame ptr)
;   RT scratch bytes = 0x18..0x1F

	.text
	.globl _start
	.type _start, @function
_start:
	MOV SP, #0x2F
	MOV 0x0C, #0x00
	MOV 0x0D, #0xFC
	LCALL __pir_i8051_call_main
	MOV DPTR, #0xFFF1
	MOV A, R0
	MOVX @DPTR, A
1:
	SJMP 1b
	.size _start, .-_start

	.weak __pir_i8051_call_main
	.type __pir_i8051_call_main, @function
__pir_i8051_call_main:
	MOV R0, #0
	MOV R1, #0
	MOV R2, #0
	MOV R3, #0
	LCALL main
	RET
	.size __pir_i8051_call_main, .-__pir_i8051_call_main

	.globl __i8051_icall
	.type __i8051_icall, @function
__i8051_icall:
	CLR A
	JMP @A+DPTR
	.size __i8051_icall, .-__i8051_icall

	.globl __pir_i8051_putc
	.type __pir_i8051_putc, @function
__pir_i8051_putc:
	MOV DPTR, #0xFFF0
	MOV A, R0
	MOVX @DPTR, A
	RET
	.size __pir_i8051_putc, .-__pir_i8051_putc

	.globl __pir_i8051_exit
	.type __pir_i8051_exit, @function
__pir_i8051_exit:
	MOV DPTR, #0xFFF1
	MOV A, R0
	MOVX @DPTR, A
1:
	SJMP 1b
	.size __pir_i8051_exit, .-__pir_i8051_exit

; int __pir_setjmp(void *jb: r0) -> 0
; Saves r4..r9 (0x20..0x2B), r13 (0x0A..0x0B), SPX (0x0C..0x0D), FPX (0x0E..0x0F),
; return PC (2B), and caller hardware SP (1B) = 21 bytes total (<= 24B jb).
	.globl __pir_setjmp
	.type __pir_setjmp, @function
__pir_setjmp:
	MOV DPL, R0
	MOV DPH, R1
	MOV R0, #0x20
	MOV R2, #12
1:
	MOV A, @R0
	MOVX @DPTR, A
	INC R0
	INC DPTR
	DJNZ R2, 1b
	MOV R0, #0x0A
	MOV R2, #6
2:
	MOV A, @R0
	MOVX @DPTR, A
	INC R0
	INC DPTR
	DJNZ R2, 2b
	; Save return PC (top 2 bytes on hardware IRAM SP) and caller SP (SP - 2)
	MOV R0, SP
	MOV A, @R0
	MOVX @DPTR, A
	INC DPTR
	DEC R0
	MOV A, @R0
	MOVX @DPTR, A
	INC DPTR
	DEC R0
	MOV A, R0
	MOVX @DPTR, A
	MOV R0, #0
	MOV R1, #0
	MOV R2, #0
	MOV R3, #0
	RET
	.size __pir_setjmp, .-__pir_setjmp

; void __pir_longjmp(void *jb: r0, int val: r1)
	.globl __pir_longjmp
	.type __pir_longjmp, @function
__pir_longjmp:
	; Save val (or 1 if val == 0) in 0x18:0x19
	MOV A, R2
	ORL A, R3
	JNZ 1f
	MOV 0x18, #1
	MOV 0x19, #0
	SJMP 2f
1:
	MOV 0x18, R2
	MOV 0x19, R3
2:
	MOV DPL, R0
	MOV DPH, R1
	MOV R0, #0x20
	MOV R2, #12
3:
	MOVX A, @DPTR
	MOV @R0, A
	INC R0
	INC DPTR
	DJNZ R2, 3b
	MOV R0, #0x0A
	MOV R2, #6
4:
	MOVX A, @DPTR
	MOV @R0, A
	INC R0
	INC DPTR
	DJNZ R2, 4b
	; Read pc_hi -> 0x1A, pc_lo -> 0x1B, caller SP -> SP
	MOVX A, @DPTR
	MOV 0x1A, A
	INC DPTR
	MOVX A, @DPTR
	MOV 0x1B, A
	INC DPTR
	MOVX A, @DPTR
	MOV SP, A
	; Push return PC onto restored SP (lo then hi)
	PUSH 0x1B
	PUSH 0x1A
	MOV R0, 0x18
	MOV R1, 0x19
	MOV R2, #0
	MOV R3, #0
	RET
	.size __pir_longjmp, .-__pir_longjmp

; uint16_t __mulhi3(uint16_t a: R0:R1, uint16_t b: R2:R3) -> R0:R1
	.globl __mulhi3
	.type __mulhi3, @function
__mulhi3:
	MOV A, R0
	MOV B, R2
	MUL AB
	MOV R4, A
	MOV R5, B
	MOV A, R0
	MOV B, R3
	MUL AB
	ADD A, R5
	MOV R5, A
	MOV A, R1
	MOV B, R2
	MUL AB
	ADD A, R5
	MOV R1, A
	MOV R0, 0x04
	RET
	.size __mulhi3, .-__mulhi3

; Internal unsigned 16-bit divmod:
;   Input : dividend a = R0:R1 (lo:hi), divisor b = R2:R3 (lo:hi)
;   Output: quotient = R0:R1 (lo:hi), remainder = R4:R5 (lo:hi)
;   Preserves all callee-saved registers!
_i8051_udivmod16:
	MOV A, R3
	JNZ .Ludiv16_wide
	; Divisor is 8-bit (R3 == 0): check if dividend is also 8-bit!
	MOV A, R1
	JNZ .Ludiv16_by8
	; Fast path 1: 8-bit / 8-bit using single hardware DIV AB! (15 MC total)
	MOV A, R0
	MOV B, R2
	DIV AB
	MOV R0, A
	MOV R1, #0
	MOV R4, B
	MOV R5, #0
	RET

.Ludiv16_by8:
	; Fast path 2: 16-bit / 8-bit using DIV AB for hi byte + 8-iter loop for lo byte!
	MOV B, R2
	DIV AB
	MOV R6, A         ; R6 = q_hi
	MOV A, B          ; A  = rem (0 <= rem < b)
	MOV R7, #8
1:
	XCH A, R0
	ADD A, ACC
	XCH A, R0
	RLC A
	JC 2f
	CJNE A, 0x02, 3f
3:
	JC 4f
2:
	CLR C
	SUBB A, R2
	INC R0
4:
	DJNZ R7, 1b
	MOV R4, A         ; rem_lo
	MOV R5, #0        ; rem_hi
	MOV R1, 0x06      ; q_hi
	RET

.Ludiv16_wide:
	; General path: divisor >= 256 (R3 != 0) -> quotient < 256 (8 iterations only!)
	MOV R4, 0x01      ; rem_lo = a_hi
	MOV R5, #0        ; rem_hi = 0
	MOV R7, #8
1:
	MOV A, R0
	ADD A, ACC
	MOV R0, A
	MOV A, R4
	RLC A
	MOV R4, A
	MOV A, R5
	RLC A
	MOV R5, A
	JC 2f
	CLR C
	MOV A, R4
	SUBB A, R2
	MOV B, A
	MOV A, R5
	SUBB A, R3
	JC 3f
	MOV R4, B
	MOV R5, A
	INC R0
	SJMP 3f
2:
	CLR C
	MOV A, R4
	SUBB A, R2
	MOV R4, A
	MOV A, R5
	SUBB A, R3
	MOV R5, A
	INC R0
3:
	DJNZ R7, 1b
	MOV R1, #0
	RET

	.globl __udivhi3
	.type __udivhi3, @function
__udivhi3:
	LJMP _i8051_udivmod16
	.size __udivhi3, .-__udivhi3

	.globl __umodhi3
	.type __umodhi3, @function
__umodhi3:
	LCALL _i8051_udivmod16
	MOV R0, 0x04
	MOV R1, 0x05
	RET
	.size __umodhi3, .-__umodhi3

; Signed 16-bit div: int16_t __divhi3(int16_t a: R0:R1, int16_t b: R2:R3) -> R0:R1
	.globl __divhi3
	.type __divhi3, @function
__divhi3:
	MOV A, R1
	XRL A, R3
	MOV 0x18, A       ; bit 7 of 0x18 = result sign
	MOV A, R1
	JNB 0xE7, 1f
	CLR C
	CLR A
	SUBB A, R0
	MOV R0, A
	CLR A
	SUBB A, R1
	MOV R1, A
1:
	MOV A, R3
	JNB 0xE7, 2f
	CLR C
	CLR A
	SUBB A, R2
	MOV R2, A
	CLR A
	SUBB A, R3
	MOV R3, A
2:
	LCALL _i8051_udivmod16
	MOV A, 0x18
	JNB 0xE7, 3f
	CLR C
	CLR A
	SUBB A, R0
	MOV R0, A
	CLR A
	SUBB A, R1
	MOV R1, A
3:
	RET
	.size __divhi3, .-__divhi3

; Signed 16-bit mod: int16_t __modhi3(int16_t a: R0:R1, int16_t b: R2:R3) -> R0:R1
	.globl __modhi3
	.type __modhi3, @function
__modhi3:
	MOV 0x18, R1      ; bit 7 of 0x18 = sign of dividend a
	MOV A, R1
	JNB 0xE7, 1f
	CLR C
	CLR A
	SUBB A, R0
	MOV R0, A
	CLR A
	SUBB A, R1
	MOV R1, A
1:
	MOV A, R3
	JNB 0xE7, 2f
	CLR C
	CLR A
	SUBB A, R2
	MOV R2, A
	CLR A
	SUBB A, R3
	MOV R3, A
2:
	LCALL _i8051_udivmod16
	MOV R0, 0x04
	MOV R1, 0x05
	MOV A, 0x18
	JNB 0xE7, 3f
	CLR C
	CLR A
	SUBB A, R0
	MOV R0, A
	CLR A
	SUBB A, R1
	MOV R1, A
3:
	RET
	.size __modhi3, .-__modhi3

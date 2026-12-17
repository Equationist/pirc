; Copyright (c) 2026 Ummon Karpe
; SPDX-License-Identifier: MIT
;
; Bare-metal WDC 65816 native 16-bit mode (M=0, X=0) runtime:
;   - Startup (_start: CLC; XCE; REP #$30; S=$03FF; SP=$FC00), MMIO I/O ($FFF0/$FFF1)
;   - __pir_setjmp / __pir_longjmp (20-byte jmp_buf <= 24B, full 16-bit HW S)
;   - Native 16-bit __mulhi3, __udivhi3, __umodhi3, __divhi3, __modhi3

	.text
	.globl _start
	.type _start, @function
_start:
	CLC
	XCE
	REP #$30
	CLD
	LDA #$03FF
	TCS
	LDA #$FC00
	STA $1E
	JSR __pir_mos65_call_main
	SEP #$20
	LDA $00
	STA $FFF1
	REP #$20
.Lstart_halt:
	BRA .Lstart_halt
	.size _start, .-_start

	.weak __pir_mos65_call_main
	.type __pir_mos65_call_main, @function
__pir_mos65_call_main:
	STZ $00
	STZ $02
	JSR main
	RTS
	.size __pir_mos65_call_main, .-__pir_mos65_call_main

	.globl __mos65_icall
	.type __mos65_icall, @function
__mos65_icall:
	JMP ($0020)
	.size __mos65_icall, .-__mos65_icall

	.globl __pir_mos65_putc
	.type __pir_mos65_putc, @function
__pir_mos65_putc:
	SEP #$20
	LDA $00
	STA $FFF0
	REP #$20
	RTS
	.size __pir_mos65_putc, .-__pir_mos65_putc

	.globl __pir_mos65_exit
	.type __pir_mos65_exit, @function
__pir_mos65_exit:
	SEP #$20
	LDA $00
	STA $FFF1
	REP #$20
.Lexit_halt:
	BRA .Lexit_halt
	.size __pir_mos65_exit, .-__pir_mos65_exit

; int __pir_setjmp(void *jb: r0) -> 0
; Layout (20 bytes <= 24B):
;   [0..11]  : r4..r9 ($08..$13)
;   [12..13] : fp     ($1C..$1D)
;   [14..15] : sp     ($1E..$1F)
;   [16..17] : return PC-1 (16-bit)
;   [18..19] : caller 16-bit HW S
	.globl __pir_setjmp
	.type __pir_setjmp, @function
__pir_setjmp:
	LDY #$0000
	LDX #$0000
.Lsj_loop:
	LDA $08,X
	STA ($00),Y
	INX
	INX
	INY
	INY
	CPX #$000C
	BNE .Lsj_loop
	LDA $1C
	STA ($00),Y
	INY
	INY
	LDA $1E
	STA ($00),Y
	INY
	INY
	PLA
	STA $28
	STA ($00),Y
	INY
	INY
	TSC
	STA ($00),Y
	LDA $28
	PHA
	STZ $00
	STZ $02
	RTS
	.size __pir_setjmp, .-__pir_setjmp

; void __pir_longjmp(void *jb: r0, int val: r1)
	.globl __pir_longjmp
	.type __pir_longjmp, @function
__pir_longjmp:
	LDA $02
	BNE .Llj_nz
	LDA #$0001
.Llj_nz:
	STA $28
	LDY #$0000
	LDX #$0000
.Llj_loop:
	LDA ($00),Y
	STA $08,X
	INX
	INX
	INY
	INY
	CPX #$000C
	BNE .Llj_loop
	LDA ($00),Y
	STA $1C
	INY
	INY
	LDA ($00),Y
	STA $1E
	INY
	INY
	LDA ($00),Y
	STA $2A
	INY
	INY
	LDA ($00),Y
	TCS
	LDA $2A
	PHA
	LDA $28
	STA $00
	STZ $02
	RTS
	.size __pir_longjmp, .-__pir_longjmp

; uint16_t __mulhi3(uint16_t a: r0, uint16_t b: r1) -> r0 (native 16-bit!)
	.globl __mulhi3
	.type __mulhi3, @function
__mulhi3:
	STZ $22
	LDX #$0010
.Lmul_loop:
	LSR $02
	BCC .Lmul_skip
	CLC
	LDA $22
	ADC $00
	STA $22
.Lmul_skip:
	ASL $00
	DEX
	BNE .Lmul_loop
	LDA $22
	STA $00
	RTS
	.size __mulhi3, .-__mulhi3

; Internal: _udivmod16(a: $00, b: $02) -> q in $00, rem in $22 (native 16-bit!)
	.type _udivmod16, @function
_udivmod16:
	STZ $22
	LDX #$0010
.Ludiv_loop:
	ASL $00
	ROL $22
	SEC
	LDA $22
	SBC $02
	BCC .Ludiv_nosub
	STA $22
	INC $00
.Ludiv_nosub:
	DEX
	BNE .Ludiv_loop
	RTS
	.size _udivmod16, .-_udivmod16

	.globl __udivhi3
	.type __udivhi3, @function
__udivhi3:
	JSR _udivmod16
	RTS
	.size __udivhi3, .-__udivhi3

	.globl __umodhi3
	.type __umodhi3, @function
__umodhi3:
	JSR _udivmod16
	LDA $22
	STA $00
	RTS
	.size __umodhi3, .-__umodhi3

	.globl __divhi3
	.type __divhi3, @function
__divhi3:
	LDA $00
	EOR $02
	STA $24
	LDA $00
	BPL .Ldiv_apos
	EOR #$FFFF
	INC A
	STA $00
.Ldiv_apos:
	LDA $02
	BPL .Ldiv_bpos
	EOR #$FFFF
	INC A
	STA $02
.Ldiv_bpos:
	JSR _udivmod16
	LDA $24
	BPL .Ldiv_done
	LDA $00
	EOR #$FFFF
	INC A
	STA $00
.Ldiv_done:
	RTS
	.size __divhi3, .-__divhi3

	.globl __modhi3
	.type __modhi3, @function
__modhi3:
	LDA $00
	STA $24
	BPL .Lmod_apos
	EOR #$FFFF
	INC A
	STA $00
.Lmod_apos:
	LDA $02
	BPL .Lmod_bpos
	EOR #$FFFF
	INC A
	STA $02
.Lmod_bpos:
	JSR _udivmod16
	LDA $22
	LDX $24
	BPL .Lmod_done
	EOR #$FFFF
	INC A
.Lmod_done:
	STA $00
	RTS
	.size __modhi3, .-__modhi3

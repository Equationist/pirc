; Copyright (c) 2026 Ummon Karpe
; SPDX-License-Identifier: MIT
;
; Bare-metal MOS 6502 & WDC 65C02 runtime (strictly NMOS 6502 opcodes):
;   - Startup (_start), MMIO I/O ($FFF0 putc, $FFF1 exit)
;   - Indirect call trampoline (__mos65_icall)
;   - __pir_setjmp / __pir_longjmp (19-byte jmp_buf <= 24B)
;   - 16-bit __mulhi3, __udivhi3, __umodhi3, __divhi3, __modhi3
;
; Zero Page ABI:
;   r0..r3  = $00..$07 (caller-saved arg/ret)
;   r4..r9  = $08..$13 (callee-saved)
;   r10     = $14..$15 (caller-saved)
;   t0..t2  = $16..$1B (caller-saved scratches)
;   fp      = $1C..$1D (callee-saved frame ptr)
;   sp      = $1E..$1F (software data stack ptr)
;   scratch = $20..$2F (ZP_PTR=$20:$21, runtime=$22..$2F)

	.text
	.globl _start
	.type _start, @function
_start:
	CLD
	LDX #$FF
	TXS
	LDA #$00
	STA $1E
	LDA #$FC
	STA $1F
	JSR __pir_mos65_call_main
	LDA $00
	STA $FFF1
.Lstart_halt:
	JMP .Lstart_halt
	.size _start, .-_start

	.weak __pir_mos65_call_main
	.type __pir_mos65_call_main, @function
__pir_mos65_call_main:
	LDA #$00
	STA $00
	STA $01
	STA $02
	STA $03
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
	LDA $00
	STA $FFF0
	RTS
	.size __pir_mos65_putc, .-__pir_mos65_putc

	.globl __pir_mos65_exit
	.type __pir_mos65_exit, @function
__pir_mos65_exit:
	LDA $00
	STA $FFF1
.Lexit_halt:
	JMP .Lexit_halt
	.size __pir_mos65_exit, .-__pir_mos65_exit

; int __pir_setjmp(void *jb: r0) -> 0
; Layout (19 bytes <= 24B):
;   [0..11]  : r4..r9 ($08..$13)
;   [12..13] : fp     ($1C..$1D)
;   [14..15] : sp     ($1E..$1F)
;   [16..17] : return PCL, PCH
;   [18]     : caller HW S
	.globl __pir_setjmp
	.type __pir_setjmp, @function
__pir_setjmp:
	LDY #$00
	LDX #$00
.Lsj_loop:
	LDA $08,X
	STA ($00),Y
	INX
	INY
	CPX #$0C
	BNE .Lsj_loop
	LDA $1C
	STA ($00),Y
	INY
	LDA $1D
	STA ($00),Y
	INY
	LDA $1E
	STA ($00),Y
	INY
	LDA $1F
	STA ($00),Y
	INY
	; Pop return address (PCL then PCH), capture caller S, then restore return address
	PLA
	STA $28
	STA ($00),Y
	INY
	PLA
	STA $29
	STA ($00),Y
	INY
	TSX
	TXA
	STA ($00),Y
	LDA $29
	PHA
	LDA $28
	PHA
	LDA #$00
	STA $00
	STA $01
	STA $02
	STA $03
	RTS
	.size __pir_setjmp, .-__pir_setjmp

; void __pir_longjmp(void *jb: r0, int val: r1)
	.globl __pir_longjmp
	.type __pir_longjmp, @function
__pir_longjmp:
	LDA $02
	ORA $03
	BNE .Llj_nz
	LDA #$01
	STA $28
	LDA #$00
	STA $29
	JMP .Llj_val_ok
.Llj_nz:
	LDA $02
	STA $28
	LDA $03
	STA $29
.Llj_val_ok:
	LDY #$00
	LDX #$00
.Llj_loop:
	LDA ($00),Y
	STA $08,X
	INX
	INY
	CPX #$0C
	BNE .Llj_loop
	LDA ($00),Y
	STA $1C
	INY
	LDA ($00),Y
	STA $1D
	INY
	LDA ($00),Y
	STA $1E
	INY
	LDA ($00),Y
	STA $1F
	INY
	LDA ($00),Y
	STA $2A
	INY
	LDA ($00),Y
	STA $2B
	INY
	LDA ($00),Y
	TAX
	TXS
	LDA $2B
	PHA
	LDA $2A
	PHA
	LDA $28
	STA $00
	LDA $29
	STA $01
	LDA #$00
	STA $02
	STA $03
	RTS
	.size __pir_longjmp, .-__pir_longjmp

; uint16_t __mulhi3(uint16_t a: r0, uint16_t b: r1) -> r0
	.globl __mulhi3
	.type __mulhi3, @function
__mulhi3:
	LDA #$00
	STA $22
	STA $23
	LDX #$10
.Lmul_loop:
	LSR $03
	ROR $02
	BCC .Lmul_skip
	CLC
	LDA $22
	ADC $00
	STA $22
	LDA $23
	ADC $01
	STA $23
.Lmul_skip:
	ASL $00
	ROL $01
	DEX
	BNE .Lmul_loop
	LDA $22
	STA $00
	LDA $23
	STA $01
	RTS
	.size __mulhi3, .-__mulhi3

; Internal: _udivmod16(a: $00:$01, b: $02:$03) -> q in $00:$01, rem in $22:$23
	.type _udivmod16, @function
_udivmod16:
	LDA #$00
	STA $22
	STA $23
	LDX #$10
.Ludiv_loop:
	ASL $00
	ROL $01
	ROL $22
	ROL $23
	SEC
	LDA $22
	SBC $02
	TAY
	LDA $23
	SBC $03
	BCC .Ludiv_nosub
	STY $22
	STA $23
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
	LDA $23
	STA $01
	RTS
	.size __umodhi3, .-__umodhi3

	.globl __divhi3
	.type __divhi3, @function
__divhi3:
	LDA $01
	EOR $03
	STA $25
	LDA $01
	BPL .Ldiv_apos
	SEC
	LDA #$00
	SBC $00
	STA $00
	LDA #$00
	SBC $01
	STA $01
.Ldiv_apos:
	LDA $03
	BPL .Ldiv_bpos
	SEC
	LDA #$00
	SBC $02
	STA $02
	LDA #$00
	SBC $03
	STA $03
.Ldiv_bpos:
	JSR _udivmod16
	LDA $25
	BPL .Ldiv_done
	SEC
	LDA #$00
	SBC $00
	STA $00
	LDA #$00
	SBC $01
	STA $01
.Ldiv_done:
	RTS
	.size __divhi3, .-__divhi3

	.globl __modhi3
	.type __modhi3, @function
__modhi3:
	LDA $01
	STA $24
	BPL .Lmod_apos
	SEC
	LDA #$00
	SBC $00
	STA $00
	LDA #$00
	SBC $01
	STA $01
.Lmod_apos:
	LDA $03
	BPL .Lmod_bpos
	SEC
	LDA #$00
	SBC $02
	STA $02
	LDA #$00
	SBC $03
	STA $03
.Lmod_bpos:
	JSR _udivmod16
	LDA $22
	STA $00
	LDA $23
	STA $01
	LDA $24
	BPL .Lmod_done
	SEC
	LDA #$00
	SBC $00
	STA $00
	LDA #$00
	SBC $01
	STA $01
.Lmod_done:
	RTS
	.size __modhi3, .-__modhi3

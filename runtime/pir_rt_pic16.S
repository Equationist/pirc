; Copyright (c) 2026 Ummon Karpe
; SPDX-License-Identifier: BSD-3-Clause
;
; Bare-metal Microchip PIC16 Enhanced Mid-Range (PIC16F1xxx) startup,
; MMIO I/O (0xFFF0 putchar, 0xFFF1 exit), setjmp/longjmp, and fast
; hand-tuned 16-bit multiply & division helpers.

	.text

	.weak _start
	.type _start, @function
_start:
	MOVLB 0
	MOVLW 0x00
	MOVWF FSR1L
	MOVLW 0xFC
	MOVWF FSR1H
	CLRF R0L
	CLRF R0H
	CLRF R1L
	CLRF R1H
	CALL main
	MOVLW 0xF1
	MOVWF FSR0L
	MOVLW 0xFF
	MOVWF FSR0H
	MOVF R0L, W
	MOVWF INDF0
	TRAP
	.size _start, .-_start

	; void _pir_pic_putc(int16_t ch: R0)
	.globl _pir_pic_putc
	.type _pir_pic_putc, @function
_pir_pic_putc:
	MOVLW 0xF0
	MOVWF FSR0L
	MOVLW 0xFF
	MOVWF FSR0H
	MOVF R0L, W
	MOVWF INDF0
	RETURN
	.size _pir_pic_putc, .-_pir_pic_putc

	; void _pir_pic_exit(int16_t code: R0)
	.globl _pir_pic_exit
	.type _pir_pic_exit, @function
_pir_pic_exit:
	MOVLW 0xF1
	MOVWF FSR0L
	MOVLW 0xFF
	MOVWF FSR0H
	MOVF R0L, W
	MOVWF INDF0
	TRAP
	.size _pir_pic_exit, .-_pir_pic_exit

	; int16_t __pir_setjmp(void *jb: R0) -> 0
	; Saves R4..R7 (8B), FP (2B), FSR1 (2B), STKPTR (1B), TOSL/TOSH (2B) = 15 bytes.
	.globl __pir_setjmp
	.type __pir_setjmp, @function
__pir_setjmp:
	MOVF R0L, W
	MOVWF FSR0L
	MOVF R0H, W
	MOVWF FSR0H
	MOVF R4L, W
	MOVWI FSR0++
	MOVF R4H, W
	MOVWI FSR0++
	MOVF R5L, W
	MOVWI FSR0++
	MOVF R5H, W
	MOVWI FSR0++
	MOVF R6L, W
	MOVWI FSR0++
	MOVF R6H, W
	MOVWI FSR0++
	MOVF R7L, W
	MOVWI FSR0++
	MOVF R7H, W
	MOVWI FSR0++
	MOVF FPL, W
	MOVWI FSR0++
	MOVF FPH, W
	MOVWI FSR0++
	MOVF FSR1L, W
	MOVWI FSR0++
	MOVF FSR1H, W
	MOVWI FSR0++
	MOVF STKPTR, W
	MOVWI FSR0++
	MOVF TOSL, W
	MOVWI FSR0++
	MOVF TOSH, W
	MOVWF INDF0
	CLRF R0L
	CLRF R0H
	CLRF R1L
	CLRF R1H
	RETURN
	.size __pir_setjmp, .-__pir_setjmp

	; void __pir_longjmp(void *jb: R0, int16_t val: R1)
	.globl __pir_longjmp
	.type __pir_longjmp, @function
__pir_longjmp:
	MOVF R0L, W
	MOVWF FSR0L
	MOVF R0H, W
	MOVWF FSR0H
	MOVF R1L, W
	IORWF R1H, W
	BTFSS STATUS, 2
	BRA .Llj16_nz
	MOVLW 1
	MOVWF R0L
	CLRF R0H
	BRA .Llj16_val_ok
.Llj16_nz:
	MOVF R1L, W
	MOVWF R0L
	MOVF R1H, W
	MOVWF R0H
.Llj16_val_ok:
	CLRF R1L
	CLRF R1H
	MOVIW FSR0++
	MOVWF R4L
	MOVIW FSR0++
	MOVWF R4H
	MOVIW FSR0++
	MOVWF R5L
	MOVIW FSR0++
	MOVWF R5H
	MOVIW FSR0++
	MOVWF R6L
	MOVIW FSR0++
	MOVWF R6H
	MOVIW FSR0++
	MOVWF R7L
	MOVIW FSR0++
	MOVWF R7H
	MOVIW FSR0++
	MOVWF FPL
	MOVIW FSR0++
	MOVWF FPH
	MOVIW FSR0++
	MOVWF FSR1L
	MOVIW FSR0++
	MOVWF FSR1H
	MOVIW FSR0++
	MOVWF STKPTR
	MOVIW FSR0++
	MOVWF TOSL
	MOVF INDF0, W
	MOVWF TOSH
	RETURN
	.size __pir_longjmp, .-__pir_longjmp

	; Fast early-exit 16x16->16 multiply: R0 = R0 * R1
	; Uses PIC16F1xxx 1-TCY LSRF/RRF/LSLF/RLF/ADDWFC + 8-bit multiplier fast path.
	; Clobbers R0, R1, AT0, AT1, WREG, STATUS.
	.globl __mulhi3
	.type __mulhi3, @function
__mulhi3:
	; If R1H == 0, enter fast 8-bit multiplier loop directly.
	MOVF R1H, F
	BTFSC STATUS, 2
	BRA .Lmul16_fast8
	; If R0H == 0, swap R0 <-> R1 so the 8-bit operand is in R1L!
	MOVF R0H, F
	BTFSS STATUS, 2
	BRA .Lmul16_full
	MOVF R1L, W
	MOVWF AT0
	MOVF R1H, W
	MOVWF AT1
	MOVF R0L, W
	MOVWF R1L
	BRA .Lmul16_fast8_loaded
.Lmul16_fast8:
	MOVF R0L, W
	MOVWF AT0
	MOVF R0H, W
	MOVWF AT1
.Lmul16_fast8_loaded:
	CLRF R0L
	CLRF R0H
	MOVF R1L, F
	BTFSC STATUS, 2
	RETURN
.Lmul8_loop:
	LSRF R1L, F
	BTFSS STATUS, 0
	BRA .Lmul8_noadd
	MOVF AT0, W
	ADDWF R0L, F
	MOVF AT1, W
	ADDWFC R0H, F
.Lmul8_noadd:
	MOVF R1L, F
	BTFSC STATUS, 2
	RETURN
	LSLF AT0, F
	RLF AT1, F
	BRA .Lmul8_loop
.Lmul16_full:
	MOVF R0L, W
	MOVWF AT0
	MOVF R0H, W
	MOVWF AT1
	CLRF R0L
	CLRF R0H
.Lmul16_loop:
	LSRF R1H, F
	RRF R1L, F
	BTFSS STATUS, 0
	BRA .Lmul16_noadd
	MOVF AT0, W
	ADDWF R0L, F
	MOVF AT1, W
	ADDWFC R0H, F
.Lmul16_noadd:
	MOVF R1L, W
	IORWF R1H, W
	BTFSC STATUS, 2
	RETURN
	LSLF AT0, F
	RLF AT1, F
	BRA .Lmul16_loop
	.size __mulhi3, .-__mulhi3

	; Internal unsigned 16/16 restoring division:
	;   Input : R0 = dividend, R1 = divisor
	;   Output: R0 = quotient, AT1:AT0 = remainder
	;   Clobbers: AT0..AT3, WREG, STATUS (preserves AT4..AT8)
	.globl _pic16_udivmod16
	.type _pic16_udivmod16, @function
_pic16_udivmod16:
	CLRF AT0
	CLRF AT1
	MOVF R0H, W
	IORWF R1H, W
	BTFSS STATUS, 2
	BRA .Ludiv16_full
	MOVLW 8
	MOVWF AT2
.Ludiv8_loop:
	LSLF R0L, F
	RLF AT0, F
	MOVF R1L, W
	SUBWF AT0, W
	BTFSS STATUS, 0
	BRA .Ludiv8_nosub
	MOVWF AT0
	BSF R0L, 0
.Ludiv8_nosub:
	DECFSZ AT2, F
	BRA .Ludiv8_loop
	RETURN
.Ludiv16_full:
	MOVLW 16
	MOVWF AT2
.Ludiv16_loop:
	LSLF R0L, F
	RLF R0H, F
	RLF AT0, F
	RLF AT1, F
	MOVF R1L, W
	SUBWF AT0, W
	MOVWF AT3
	MOVF R1H, W
	SUBWFB AT1, W
	BTFSS STATUS, 0
	BRA .Ludiv16_nosub
	MOVWF AT1
	MOVF AT3, W
	MOVWF AT0
	BSF R0L, 0
.Ludiv16_nosub:
	DECFSZ AT2, F
	BRA .Ludiv16_loop
	RETURN
	.size _pic16_udivmod16, .-_pic16_udivmod16

	; uint16_t __udivhi3(uint16_t a: R0, uint16_t b: R1) -> R0
	.globl __udivhi3
	.type __udivhi3, @function
__udivhi3:
	GOTO _pic16_udivmod16
	.size __udivhi3, .-__udivhi3

	; uint16_t __umodhi3(uint16_t a: R0, uint16_t b: R1) -> R0
	.globl __umodhi3
	.type __umodhi3, @function
__umodhi3:
	CALL _pic16_udivmod16
	MOVF AT0, W
	MOVWF R0L
	MOVF AT1, W
	MOVWF R0H
	RETURN
	.size __umodhi3, .-__umodhi3

	; int16_t __divhi3(int16_t a: R0, int16_t b: R1) -> R0
	.globl __divhi3
	.type __divhi3, @function
__divhi3:
	MOVF R0H, W
	XORWF R1H, W
	MOVWF AT4
	BTFSS R0H, 7
	BRA .Ldiv16_apos
	COMF R0L, F
	COMF R0H, F
	INCF R0L, F
	BTFSC STATUS, 2
	INCF R0H, F
.Ldiv16_apos:
	BTFSS R1H, 7
	BRA .Ldiv16_bpos
	COMF R1L, F
	COMF R1H, F
	INCF R1L, F
	BTFSC STATUS, 2
	INCF R1H, F
.Ldiv16_bpos:
	CALL _pic16_udivmod16
	BTFSS AT4, 7
	RETURN
	COMF R0L, F
	COMF R0H, F
	INCF R0L, F
	BTFSC STATUS, 2
	INCF R0H, F
	RETURN
	.size __divhi3, .-__divhi3

	; int16_t __modhi3(int16_t a: R0, int16_t b: R1) -> R0
	.globl __modhi3
	.type __modhi3, @function
__modhi3:
	MOVF R0H, W
	MOVWF AT4
	BTFSS R0H, 7
	BRA .Lmod16_apos
	COMF R0L, F
	COMF R0H, F
	INCF R0L, F
	BTFSC STATUS, 2
	INCF R0H, F
.Lmod16_apos:
	BTFSS R1H, 7
	BRA .Lmod16_bpos
	COMF R1L, F
	COMF R1H, F
	INCF R1L, F
	BTFSC STATUS, 2
	INCF R1H, F
.Lmod16_bpos:
	CALL _pic16_udivmod16
	MOVF AT0, W
	MOVWF R0L
	MOVF AT1, W
	MOVWF R0H
	BTFSS AT4, 7
	RETURN
	COMF R0L, F
	COMF R0H, F
	INCF R0L, F
	BTFSC STATUS, 2
	INCF R0H, F
	RETURN
	.size __modhi3, .-__modhi3

	; Internal unsigned 32/32 restoring division:
	;   Input : R1:R0 = dividend (a), R3:R2 = divisor (b)
	;   Output: R1:R0 = quotient, AT3:AT2:AT1:AT0 = remainder
	;   Clobbers: AT0..AT7, R0..R3, WREG, STATUS (preserves AT8, R4..R7)
	.globl _pic16_udivmod32
	.type _pic16_udivmod32, @function
_pic16_udivmod32:
	; Fast 16-bit path: if a_hi == 0 && b_hi == 0, delegate to _pic16_udivmod16!
	MOVF R1L, W
	IORWF R1H, W
	IORWF R3L, W
	IORWF R3H, W
	BTFSS STATUS, 2
	BRA .Ludiv32_full
	MOVF R2L, W
	MOVWF R1L
	MOVF R2H, W
	MOVWF R1H
	CALL _pic16_udivmod16
	CLRF R1L
	CLRF R1H
	CLRF AT2
	CLRF AT3
	RETURN
.Ludiv32_full:
	CLRF AT0
	CLRF AT1
	CLRF AT2
	CLRF AT3
	MOVLW 32
	MOVWF AT4
.Ludiv32_loop:
	LSLF R0L, F
	RLF R0H, F
	RLF R1L, F
	RLF R1H, F
	RLF AT0, F
	RLF AT1, F
	RLF AT2, F
	RLF AT3, F
	MOVF R2L, W
	SUBWF AT0, W
	MOVWF AT5
	MOVF R2H, W
	SUBWFB AT1, W
	MOVWF AT6
	MOVF R3L, W
	SUBWFB AT2, W
	MOVWF AT7
	MOVF R3H, W
	SUBWFB AT3, W
	BTFSS STATUS, 0
	BRA .Ludiv32_nosub
	MOVWF AT3
	MOVF AT7, W
	MOVWF AT2
	MOVF AT6, W
	MOVWF AT1
	MOVF AT5, W
	MOVWF AT0
	BSF R0L, 0
.Ludiv32_nosub:
	DECFSZ AT4, F
	BRA .Ludiv32_loop
	RETURN
	.size _pic16_udivmod32, .-_pic16_udivmod32

	; uint32_t __udivsi3(uint32_t a: R1:R0, uint32_t b: R3:R2) -> R1:R0
	.globl __udivsi3
	.type __udivsi3, @function
__udivsi3:
	GOTO _pic16_udivmod32
	.size __udivsi3, .-__udivsi3

	; uint32_t __umodsi3(uint32_t a: R1:R0, uint32_t b: R3:R2) -> R1:R0
	.globl __umodsi3
	.type __umodsi3, @function
__umodsi3:
	CALL _pic16_udivmod32
	MOVF AT0, W
	MOVWF R0L
	MOVF AT1, W
	MOVWF R0H
	MOVF AT2, W
	MOVWF R1L
	MOVF AT3, W
	MOVWF R1H
	RETURN
	.size __umodsi3, .-__umodsi3

	; int32_t __divsi3(int32_t a: R1:R0, int32_t b: R3:R2) -> R1:R0
	.globl __divsi3
	.type __divsi3, @function
__divsi3:
	MOVF R1H, W
	XORWF R3H, W
	MOVWF AT8
	BTFSS R1H, 7
	BRA .Ldiv32_apos
	COMF R0L, F
	COMF R0H, F
	COMF R1L, F
	COMF R1H, F
	INCF R0L, F
	BTFSC STATUS, 2
	INCF R0H, F
	BTFSC STATUS, 2
	INCF R1L, F
	BTFSC STATUS, 2
	INCF R1H, F
.Ldiv32_apos:
	BTFSS R3H, 7
	BRA .Ldiv32_bpos
	COMF R2L, F
	COMF R2H, F
	COMF R3L, F
	COMF R3H, F
	INCF R2L, F
	BTFSC STATUS, 2
	INCF R2H, F
	BTFSC STATUS, 2
	INCF R3L, F
	BTFSC STATUS, 2
	INCF R3H, F
.Ldiv32_bpos:
	CALL _pic16_udivmod32
	BTFSS AT8, 7
	RETURN
	COMF R0L, F
	COMF R0H, F
	COMF R1L, F
	COMF R1H, F
	INCF R0L, F
	BTFSC STATUS, 2
	INCF R0H, F
	BTFSC STATUS, 2
	INCF R1L, F
	BTFSC STATUS, 2
	INCF R1H, F
	RETURN
	.size __divsi3, .-__divsi3

	; int32_t __modsi3(int32_t a: R1:R0, int32_t b: R3:R2) -> R1:R0
	.globl __modsi3
	.type __modsi3, @function
__modsi3:
	MOVF R1H, W
	MOVWF AT8
	BTFSS R1H, 7
	BRA .Lmod32_apos
	COMF R0L, F
	COMF R0H, F
	COMF R1L, F
	COMF R1H, F
	INCF R0L, F
	BTFSC STATUS, 2
	INCF R0H, F
	BTFSC STATUS, 2
	INCF R1L, F
	BTFSC STATUS, 2
	INCF R1H, F
.Lmod32_apos:
	BTFSS R3H, 7
	BRA .Lmod32_bpos
	COMF R2L, F
	COMF R2H, F
	COMF R3L, F
	COMF R3H, F
	INCF R2L, F
	BTFSC STATUS, 2
	INCF R2H, F
	BTFSC STATUS, 2
	INCF R3L, F
	BTFSC STATUS, 2
	INCF R3H, F
.Lmod32_bpos:
	CALL _pic16_udivmod32
	MOVF AT0, W
	MOVWF R0L
	MOVF AT1, W
	MOVWF R0H
	MOVF AT2, W
	MOVWF R1L
	MOVF AT3, W
	MOVWF R1H
	BTFSS AT8, 7
	RETURN
	COMF R0L, F
	COMF R0H, F
	COMF R1L, F
	COMF R1H, F
	INCF R0L, F
	BTFSC STATUS, 2
	INCF R0H, F
	BTFSC STATUS, 2
	INCF R1L, F
	BTFSC STATUS, 2
	INCF R1H, F
	RETURN
	.size __modsi3, .-__modsi3

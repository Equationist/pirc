; Copyright (c) 2026 Ummon Karpe
; SPDX-License-Identifier: BSD-3-Clause
;
; Bare-metal Microchip PIC18 startup, indirect call trampoline, MMIO I/O
; (0xFFF0 putchar, 0xFFF1 exit), setjmp/longjmp, and fast 16-bit division helpers.

	.text

	.weak _start
	.type _start, @function
_start:
	LFSR 1, 0xFC00
	CLRF R0L
	CLRF R0H
	CLRF R1L
	CLRF R1H
	CALL main
	MOVFF R0L, MMIO_EXIT
	TRAP
	.size _start, .-_start

	; Indirect call trampoline: AT1:AT0 = target code word address.
	; Caller used CALL _pic18_icall, so return PC is already on HW stack.
	.globl _pic18_icall
	.type _pic18_icall, @function
_pic18_icall:
	MOVFF AT1, PCLATH
	MOVF AT0, W
	MOVWF PCL
	.size _pic18_icall, .-_pic18_icall

	; void _pir_pic_putc(int16_t ch: R0)
	.globl _pir_pic_putc
	.type _pir_pic_putc, @function
_pir_pic_putc:
	MOVFF R0L, MMIO_PUTC
	RETURN
	.size _pir_pic_putc, .-_pir_pic_putc

	; void _pir_pic_exit(int16_t code: R0)
	.globl _pir_pic_exit
	.type _pir_pic_exit, @function
_pir_pic_exit:
	MOVFF R0L, MMIO_EXIT
	TRAP
	.size _pir_pic_exit, .-_pir_pic_exit

	; int16_t __pir_setjmp(void *jb: R0) -> 0
	; Saves R4..R7 (8B), FSR2 (2B), FSR1 (2B), STKPTR (1B), TOSL/TOSH (2B) = 15 bytes.
	.globl __pir_setjmp
	.type __pir_setjmp, @function
__pir_setjmp:
	MOVFF R0L, FSR0L
	MOVFF R0H, FSR0H
	MOVFF R4L, POSTINC0
	MOVFF R4H, POSTINC0
	MOVFF R5L, POSTINC0
	MOVFF R5H, POSTINC0
	MOVFF R6L, POSTINC0
	MOVFF R6H, POSTINC0
	MOVFF R7L, POSTINC0
	MOVFF R7H, POSTINC0
	MOVFF FSR2L, POSTINC0
	MOVFF FSR2H, POSTINC0
	MOVFF FSR1L, POSTINC0
	MOVFF FSR1H, POSTINC0
	MOVFF STKPTR, POSTINC0
	MOVFF TOSL, POSTINC0
	MOVFF TOSH, INDF0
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
	MOVFF R0L, FSR0L
	MOVFF R0H, FSR0H
	; Return value in R0 (if val == 0, return 1).
	MOVF R1L, W
	IORWF R1H, W
	BNZ .Llj_nz
	MOVLW 1
	MOVWF R0L
	CLRF R0H
	BRA .Llj_val_ok
.Llj_nz:
	MOVFF R1L, R0L
	MOVFF R1H, R0H
.Llj_val_ok:
	CLRF R1L
	CLRF R1H
	MOVFF POSTINC0, R4L
	MOVFF POSTINC0, R4H
	MOVFF POSTINC0, R5L
	MOVFF POSTINC0, R5H
	MOVFF POSTINC0, R6L
	MOVFF POSTINC0, R6H
	MOVFF POSTINC0, R7L
	MOVFF POSTINC0, R7H
	MOVFF POSTINC0, FSR2L
	MOVFF POSTINC0, FSR2H
	MOVFF POSTINC0, FSR1L
	MOVFF POSTINC0, FSR1H
	MOVFF POSTINC0, STKPTR
	MOVFF POSTINC0, TOSL
	MOVFF INDF0, TOSH
	RETURN
	.size __pir_longjmp, .-__pir_longjmp

	; Internal unsigned 16/16 restoring division:
	;   Input : R0 = dividend, R1 = divisor
	;   Output: R0 = quotient, AT1:AT0 = remainder
	;   Clobbers: AT0, AT1, AT2, AT3, WREG, STATUS (preserves AT4..AT8)
	.globl _pic18_udivmod16
	.type _pic18_udivmod16, @function
_pic18_udivmod16:
	CLRF AT0
	CLRF AT1
	; 8-bit fast path: if R0H == 0 && R1H == 0, run 8-bit loop (~2x faster!)
	MOVF R0H, W
	IORWF R1H, W
	BNZ .Ludiv16_full
	MOVLW 8
	MOVWF AT2
.Ludiv8_loop:
	BCF STATUS, 0
	RLCF R0L, F
	RLCF AT0, F
	MOVF R1L, W
	SUBWF AT0, W
	BNC .Ludiv8_nosub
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
	BCF STATUS, 0
	RLCF R0L, F
	RLCF R0H, F
	RLCF AT0, F
	RLCF AT1, F
	MOVF R1L, W
	SUBWF AT0, W
	MOVWF AT3
	MOVF R1H, W
	SUBWFB AT1, W
	BNC .Ludiv16_nosub
	MOVWF AT1
	MOVFF AT3, AT0
	BSF R0L, 0
.Ludiv16_nosub:
	DECFSZ AT2, F
	BRA .Ludiv16_loop
	RETURN
	.size _pic18_udivmod16, .-_pic18_udivmod16

	; uint16_t __udivhi3(uint16_t a: R0, uint16_t b: R1) -> R0
	.globl __udivhi3
	.type __udivhi3, @function
__udivhi3:
	GOTO _pic18_udivmod16
	.size __udivhi3, .-__udivhi3

	; uint16_t __umodhi3(uint16_t a: R0, uint16_t b: R1) -> R0
	.globl __umodhi3
	.type __umodhi3, @function
__umodhi3:
	CALL _pic18_udivmod16
	MOVFF AT0, R0L
	MOVFF AT1, R0H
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
	BRA .Ldiv_apos
	COMF R0L, F
	COMF R0H, F
	INCF R0L, F
	BTFSC STATUS, 2
	INCF R0H, F
.Ldiv_apos:
	BTFSS R1H, 7
	BRA .Ldiv_bpos
	COMF R1L, F
	COMF R1H, F
	INCF R1L, F
	BTFSC STATUS, 2
	INCF R1H, F
.Ldiv_bpos:
	CALL _pic18_udivmod16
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
	MOVFF R0H, AT4
	BTFSS R0H, 7
	BRA .Lmod_apos
	COMF R0L, F
	COMF R0H, F
	INCF R0L, F
	BTFSC STATUS, 2
	INCF R0H, F
.Lmod_apos:
	BTFSS R1H, 7
	BRA .Lmod_bpos
	COMF R1L, F
	COMF R1H, F
	INCF R1L, F
	BTFSC STATUS, 2
	INCF R1H, F
.Lmod_bpos:
	CALL _pic18_udivmod16
	MOVFF AT0, R0L
	MOVFF AT1, R0H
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
	.globl _pic18_udivmod32
	.type _pic18_udivmod32, @function
_pic18_udivmod32:
	; Fast 16-bit path: if a_hi == 0 && b_hi == 0, delegate to _pic18_udivmod16!
	MOVF R1L, W
	IORWF R1H, W
	IORWF R3L, W
	IORWF R3H, W
	BNZ .Ludiv32_full
	MOVFF R2L, R1L
	MOVFF R2H, R1H
	CALL _pic18_udivmod16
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
	BCF STATUS, 0
	RLCF R0L, F
	RLCF R0H, F
	RLCF R1L, F
	RLCF R1H, F
	RLCF AT0, F
	RLCF AT1, F
	RLCF AT2, F
	RLCF AT3, F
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
	BNC .Ludiv32_nosub
	MOVWF AT3
	MOVFF AT7, AT2
	MOVFF AT6, AT1
	MOVFF AT5, AT0
	BSF R0L, 0
.Ludiv32_nosub:
	DECFSZ AT4, F
	BRA .Ludiv32_loop
	RETURN
	.size _pic18_udivmod32, .-_pic18_udivmod32

	; uint32_t __udivsi3(uint32_t a: R1:R0, uint32_t b: R3:R2) -> R1:R0
	.globl __udivsi3
	.type __udivsi3, @function
__udivsi3:
	GOTO _pic18_udivmod32
	.size __udivsi3, .-__udivsi3

	; uint32_t __umodsi3(uint32_t a: R1:R0, uint32_t b: R3:R2) -> R1:R0
	.globl __umodsi3
	.type __umodsi3, @function
__umodsi3:
	CALL _pic18_udivmod32
	MOVFF AT0, R0L
	MOVFF AT1, R0H
	MOVFF AT2, R1L
	MOVFF AT3, R1H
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
	CALL _pic18_udivmod32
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
	MOVFF R1H, AT8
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
	CALL _pic18_udivmod32
	MOVFF AT0, R0L
	MOVFF AT1, R0H
	MOVFF AT2, R1L
	MOVFF AT3, R1H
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

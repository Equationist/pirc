; Copyright (c) 2026 Ummon Karpe
; SPDX-License-Identifier: MIT
;
; Bare-metal STMicroelectronics STM8S208 startup, reset vector, and setjmp/longjmp.
;
; Register file in Zero Page (0x00..0x25, Big-Endian):
;   r0..r3  = 0x00..0x07 (caller-saved args/rets)
;   r4..r9  = 0x08..0x13 (callee-saved)
;   r10     = 0x14..0x15 (caller-saved)
;   r11..12 = 0x16..0x19 (caller-saved scratches)
;   r13     = 0x1A..0x1B (callee-saved scratch)
;   fp      = 0x1C..0x1D (callee-saved frame pointer)
;   T0..T7  = 0x1E..0x25 (internal temporaries)
;
; UART1 (stdout): SR=0x5230, DR=0x5231, CR2=0x5235 (TEN=0x08)
; UART3 (exit):   SR=0x5240, DR=0x5241, CR2=0x5245 (TEN=0x08)

	.section .vectors, "ax"
	.globl _vectors
_vectors:
	.byte 0x82, 0x00
	.word _start

	.section .text.startup, "ax"
	.globl _start
	.type _start, @function
_start:
	; Initialize hardware SP = 0x17FF (top of 6 KiB STM8S208 RAM)
	ldw x, #0x17FF
	ldw sp, x

	; Enable UART1 TX (stdout) and UART3 TX (exit code)
	mov 0x5235, #0x08
	mov 0x5245, #0x08

	; Copy initialized .data from Flash (__data_load_start) to RAM (__data_start..__data_end)
	ldw x, #__data_load_start
	ldw y, #__data_start
.Lcopy_loop:
	cpw y, #__data_end
	jruge .Lcopy_done
	ld a, (x)
	ld (y), a
	incw x
	incw y
	jra .Lcopy_loop
.Lcopy_done:

	; Zero .bss (__bss_start..__bss_end)
	ldw x, #__bss_start
.Lbss_loop:
	cpw x, #__bss_end
	jruge .Lbss_done
	clr (x)
	incw x
	jra .Lbss_loop
.Lbss_done:

	; Call main (via __pir_stm8_call_main wrapper) and exit with low byte of result
	call __pir_stm8_call_main
	call __pir_stm8_exit
	break
	.size _start, .-_start

	.globl __pir_stm8_call_main
	.type __pir_stm8_call_main, @function
__pir_stm8_call_main:
	; Default: pass argc=0, argv=NULL in r0, r1 and call main
	; (PIR-CC i32 main variant allocates 4-byte sret buffer on SP and passes ptr in r0)
	clrw x
	ldw 0x00, x
	ldw 0x02, x
	call main
	ret
	.size __pir_stm8_call_main, .-__pir_stm8_call_main

	.globl __pir_stm8_halt
	.type __pir_stm8_halt, @function
__pir_stm8_halt:
	break
	jra __pir_stm8_halt
	.size __pir_stm8_halt, .-__pir_stm8_halt

; int __pir_setjmp(void *jb /* r0 */)
; Saves r4..r9, r13, fp, sp, and return address (20 bytes) into jb.
	.globl __pir_setjmp
	.type __pir_setjmp, @function
__pir_setjmp:
	ldw x, 0x00
	ldw y, 0x08
	ldw (x), y
	ldw y, 0x0A
	ldw (2, x), y
	ldw y, 0x0C
	ldw (4, x), y
	ldw y, 0x0E
	ldw (6, x), y
	ldw y, 0x10
	ldw (8, x), y
	ldw y, 0x12
	ldw (10, x), y
	ldw y, 0x1A
	ldw (12, x), y
	ldw y, 0x1C
	ldw (14, x), y
	ldw y, sp
	ldw (16, x), y
	ldw y, (1, sp)
	ldw (18, x), y
	clrw x
	ldw 0x00, x
	ldw 0x02, x
	ret
	.size __pir_setjmp, .-__pir_setjmp

; void __pir_longjmp(void *jb /* r0 */, int val /* r1 */)
	.globl __pir_longjmp
	.type __pir_longjmp, @function
__pir_longjmp:
	ldw x, 0x00
	ldw 0x1E, x
	ldw x, (x)
	ldw 0x08, x
	ldw x, 0x1E
	ldw x, (2, x)
	ldw 0x0A, x
	ldw x, 0x1E
	ldw x, (4, x)
	ldw 0x0C, x
	ldw x, 0x1E
	ldw x, (6, x)
	ldw 0x0E, x
	ldw x, 0x1E
	ldw x, (8, x)
	ldw 0x10, x
	ldw x, 0x1E
	ldw x, (10, x)
	ldw 0x12, x
	ldw x, 0x1E
	ldw x, (12, x)
	ldw 0x1A, x
	ldw x, 0x1E
	ldw x, (14, x)
	ldw 0x1C, x
	ldw x, 0x1E
	ldw x, (16, x)
	ldw sp, x
	ldw x, 0x1E
	ldw x, (18, x)
	ldw (1, sp), x
	ldw x, 0x02
	tnzw x
	jrne .Llj_nz
	incw x
.Llj_nz:
	ldw 0x02, x
	clrw x
	ldw 0x00, x
	ret
	.size __pir_longjmp, .-__pir_longjmp

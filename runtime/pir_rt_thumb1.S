@ Copyright (c) 2026 Ummon Karpe
@ SPDX-License-Identifier: MIT
@
@ Bare-metal ARM Cortex-M0 / M0+ (ARMv6-M Thumb-1) startup, ARM semihosting I/O & exit,
@ fault trap handler, setjmp/longjmp, and EABI 64-bit divmod wrappers for QEMU -M microbit.

	.syntax unified
#if !defined(__ARM_ARCH) || __ARM_ARCH < 8
	.arch armv6-m
#endif
	.thumb

	.section .vectors, "a", %progbits
	.p2align 2
	.globl __vectors
__vectors:
	.word __stack_top
	.word _start
	.word __pir_t2_trap   @ NMI
	.word __pir_t2_trap   @ HardFault
	.word 0
	.word 0
	.word 0
	.word 0
	.word 0
	.word 0
	.word 0
	.word __pir_t2_trap   @ SVCall
	.word 0
	.word 0
	.word __pir_t2_trap   @ PendSV
	.word __pir_t2_trap   @ SysTick

	.text
	.p2align 1
	.globl _start
	.type _start, %function
	.thumb_func
_start:
	@ Copy .data from Flash (__data_load) to RAM (__data_start..__data_end)
	ldr r0, =__data_start
	ldr r1, =__data_end
	ldr r2, =__data_load
1:
	cmp r0, r1
	bhs 2f
	ldr r3, [r2]
	str r3, [r0]
	adds r2, #4
	adds r0, #4
	b 1b
2:

	@ Clear .bss (__bss_start..__bss_end)
	ldr r0, =__bss_start
	ldr r1, =__bss_end
	movs r2, #0
3:
	cmp r0, r1
	bhs 4f
	str r2, [r0]
	adds r0, #4
	b 3b
4:

	@ Call main(0, NULL)
	movs r0, #0
	movs r1, #0
	bl main
	uxtb r0, r0
	bl __pir_t2_exit
5:
	b 5b
	.p2align 2
	.ltorg
	.size _start, .-_start

	.p2align 1
	.globl __pir_t2_exit
	.type __pir_t2_exit, %function
	.thumb_func
__pir_t2_exit:
	@ ARM semihosting SYS_EXIT_EXTENDED (0x20): block = { ADP_Stopped_ApplicationExit, code }
	sub sp, sp, #8
	ldr r2, =0x00020026
	str r2, [sp, #0]
	str r0, [sp, #4]
	movs r0, #0x20
	mov r1, sp
	bkpt #0xAB
1:
	b 1b
	.p2align 2
	.ltorg
	.size __pir_t2_exit, .-__pir_t2_exit

	.p2align 1
	.globl __pir_t2_trap
	.type __pir_t2_trap, %function
	.thumb_func
__pir_t2_trap:
	ldr r0, =__stack_top
	mov sp, r0
	movs r0, #132
	b __pir_t2_exit
	.p2align 2
	.ltorg
	.size __pir_t2_trap, .-__pir_t2_trap

	.p2align 1
	.globl __pir_t2_putc
	.type __pir_t2_putc, %function
	.thumb_func
__pir_t2_putc:
	@ ARM semihosting SYS_WRITEC (0x03): r1 = pointer to byte
	sub sp, sp, #8
	mov r1, sp
	strb r0, [r1]
	movs r0, #0x03
	bkpt #0xAB
	add sp, sp, #8
	bx lr
	.size __pir_t2_putc, .-__pir_t2_putc

	.p2align 1
	.globl __pir_setjmp
	.type __pir_setjmp, %function
	.thumb_func
__pir_setjmp:
	@ Save r4..r7, r8..r11, sp, lr (40 bytes) using pure ARMv6-M Thumb-1 instructions
	stmia r0!, {r4, r5, r6, r7}
	mov r1, r8
	mov r2, r9
	mov r3, r10
	stmia r0!, {r1, r2, r3}
	mov r1, r11
	mov r2, sp
	mov r3, lr
	stmia r0!, {r1, r2, r3}
	movs r0, #0
	bx lr
	.size __pir_setjmp, .-__pir_setjmp

	.p2align 1
	.globl __pir_longjmp
	.type __pir_longjmp, %function
	.thumb_func
__pir_longjmp:
	@ Restore r4..r11, sp, lr from r0; return (r1 ? r1 : 1) in r0
	mov r2, r0
	adds r2, #16
	ldmia r2!, {r4, r5, r6, r7}
	mov r8, r4
	mov r9, r5
	mov r10, r6
	mov r11, r7
	ldmia r2!, {r4, r5}
	mov sp, r4
	mov lr, r5
	ldmia r0!, {r4, r5, r6, r7}
	mov r0, r1
	cmp r0, #0
	bne 1f
	movs r0, #1
1:
	bx lr
	.size __pir_longjmp, .-__pir_longjmp

	.p2align 1
	.globl __aeabi_uldivmod
	.type __aeabi_uldivmod, %function
	.thumb_func
__aeabi_uldivmod:
	@ RTABI32: (r0:r1 / r2:r3) -> quot in r0:r1, rem in r2:r3
	@ Maintain 8-byte SP alignment across the C call (-8 push, -24 sub = -32B).
	push {r4, lr}
	sub sp, sp, #24
	add r4, sp, #8
	str r4, [sp, #0]
	@ Call __pir_t1_uldivmod_out(a_lo=r0, a_hi=r1, b_lo=r2, b_hi=r3, out=[sp])
	bl __pir_t1_uldivmod_out
	ldr r0, [sp, #8]
	ldr r1, [sp, #12]
	ldr r2, [sp, #16]
	ldr r3, [sp, #20]
	add sp, sp, #24
	pop {r4, pc}
	.size __aeabi_uldivmod, .-__aeabi_uldivmod

	.p2align 1
	.globl __aeabi_ldivmod
	.type __aeabi_ldivmod, %function
	.thumb_func
__aeabi_ldivmod:
	@ Maintain 8-byte SP alignment across the C call (-8 push, -24 sub = -32B).
	push {r4, lr}
	sub sp, sp, #24
	add r4, sp, #8
	str r4, [sp, #0]
	bl __pir_t1_ldivmod_out
	ldr r0, [sp, #8]
	ldr r1, [sp, #12]
	ldr r2, [sp, #16]
	ldr r3, [sp, #20]
	add sp, sp, #24
	pop {r4, pc}
	.size __aeabi_ldivmod, .-__aeabi_ldivmod

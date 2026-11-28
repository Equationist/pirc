@ Copyright (c) 2026 Ummon Karpe
@ SPDX-License-Identifier: BSD-3-Clause
@
@ Bare-metal ARMv7-A (A32 + VFPv3-D16) startup, exception vectors (VBAR),
@ TPIDRURO Variant-I TLS init, ARM semihosting I/O & exit (svc #0x123456),
@ and __pir_setjmp / __pir_longjmp for QEMU -M virt -cpu cortex-a15.

	.syntax unified
	.arch armv7-a
	.arch_extension idiv
	.fpu vfpv3-d16
	.arm

	.section .text.vectors, "ax", %progbits
	.p2align 5
	.globl __arm32_vectors
__arm32_vectors:
	b _start             @ Reset
	b __pir_arm32_trap   @ Undefined Instruction (udf #0)
	b __pir_arm32_trap   @ SVC
	b __pir_arm32_trap   @ Prefetch Abort
	b __pir_arm32_trap   @ Data Abort
	b __pir_arm32_trap   @ Reserved
	b __pir_arm32_trap   @ IRQ
	b __pir_arm32_trap   @ FIQ

	.section .text.boot, "ax", %progbits
	.p2align 2
	.globl _start
	.type _start, %function
_start:
	@ Initialize 8-byte-aligned stack
	ldr sp, =__stack_top

	@ Install exception vector table via VBAR
	ldr r0, =__arm32_vectors
	mcr p15, 0, r0, c12, c0, 0
	isb

	@ Enable VFPv3 (CPACR CP10/CP11 full access + FPEXC.EN)
	mrc p15, 0, r0, c1, c0, 2
	orr r0, r0, #(0xF << 20)
	mcr p15, 0, r0, c1, c0, 2
	isb
	mov r0, #0x40000000
	vmsr fpexc, r0

	@ Clear .tbss (__tbss_start..__tbss_end)
	ldr r0, =__tbss_start
	ldr r1, =__tbss_end
	mov r2, #0
1:
	cmp r0, r1
	bhs 2f
	strb r2, [r0], #1
	b 1b
2:

	@ Clear .bss (__bss_start..__bss_end)
	ldr r0, =__bss_start
	ldr r1, =__bss_end
	mov r2, #0
3:
	cmp r0, r1
	bhs 4f
	str r2, [r0], #4
	b 3b
4:

	@ Initialize Variant-I TLS thread pointer (TPIDRURO = &_tls_tcb)
	ldr r0, =_tls_tcb
	mcr p15, 0, r0, c13, c0, 3
	isb

	@ Enable flat 1:1 Normal-RAM MMU (4096 x 1MiB sections) so ARMv7-A unaligned
	@ ldr/str/ldrh/strh match Linux Normal-memory semantics (SCTLR.A=0, SCTLR.M=1)
	ldr r0, =__arm32_ttb
	mov r1, #0
	movw r2, #0x0C0E
6:
	orr r3, r2, r1, lsl #20
	str r3, [r0, r1, lsl #2]
	add r1, r1, #1
	cmp r1, #4096
	blo 6b
	dsb
	mcr p15, 0, r0, c2, c0, 0    @ TTBR0 = __arm32_ttb
	mvn r0, #0
	mcr p15, 0, r0, c3, c0, 0    @ DACR = manager for all domains
	mrc p15, 0, r0, c1, c0, 0    @ SCTLR
	bic r0, r0, #0x0002          @ clear A (alignment fault)
	orr r0, r0, #0x0001          @ set M (enable MMU)
	mcr p15, 0, r0, c1, c0, 0
	isb

	@ Call main(0, NULL)
	mov r0, #0
	mov r1, #0
	bl main
	and r0, r0, #0xFF
	bl __pir_arm32_exit
5:
	b 5b
	.size _start, .-_start

	.text
	.p2align 2
	.globl __pir_arm32_exit
	.type __pir_arm32_exit, %function
__pir_arm32_exit:
	sub sp, sp, #8
	movw r2, #0x0026
	movt r2, #0x0002
	str r2, [sp, #0]
	str r0, [sp, #4]
	mov r0, #0x20
	mov r1, sp
	svc #0x123456
1:
	b 1b
	.size __pir_arm32_exit, .-__pir_arm32_exit

	.p2align 2
	.globl __pir_arm32_trap
	.type __pir_arm32_trap, %function
__pir_arm32_trap:
	ldr sp, =__stack_top
	mov r0, #132
	b __pir_arm32_exit
	.size __pir_arm32_trap, .-__pir_arm32_trap

	.p2align 2
	.globl __pir_arm32_putc
	.type __pir_arm32_putc, %function
__pir_arm32_putc:
	sub sp, sp, #8
	strb r0, [sp, #0]
	mov r0, #0x03
	mov r1, sp
	svc #0x123456
	add sp, sp, #8
	bx lr
	.size __pir_arm32_putc, .-__pir_arm32_putc

	.p2align 2
	.globl __pir_setjmp
	.type __pir_setjmp, %function
__pir_setjmp:
	stmia r0!, {r4, r5, r6, r7, r8, r9, r10, r11}
	mov r2, sp
	mov r3, lr
	stmia r0!, {r2, r3}
#ifdef __ARM_FP
	vstmia.64 r0!, {d8-d15}
#endif
	mov r0, #0
	bx lr
	.size __pir_setjmp, .-__pir_setjmp

	.p2align 2
	.globl __pir_longjmp
	.type __pir_longjmp, %function
__pir_longjmp:
	ldmia r0!, {r4, r5, r6, r7, r8, r9, r10, r11}
	ldmia r0!, {r2, r3}
	mov sp, r2
	mov lr, r3
#ifdef __ARM_FP
	vldmia.64 r0!, {d8-d15}
#endif
	cmp r1, #0
	moveq r1, #1
	mov r0, r1
	bx lr
	.size __pir_longjmp, .-__pir_longjmp

	.bss
	.p2align 14
__arm32_ttb:
	.space 16384

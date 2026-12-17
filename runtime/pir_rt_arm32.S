@ Copyright (c) 2026 Ummon Karpe
@ SPDX-License-Identifier: MIT
@
@ Bare-metal ARM32 (ARMv4T / ARMv5TE / ARMv6 / ARMv7-A) startup, exception vectors,
@ optional VFP + TPIDRURO TLS + MMU init, ARM semihosting I/O & exit (svc #0x123456),
@ and __pir_setjmp / __pir_longjmp for QEMU (-M virt / -M versatilepb).

	.syntax unified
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

#if defined(__ARM_ARCH) && __ARM_ARCH >= 7
	@ Install exception vector table via VBAR
	ldr r0, =__arm32_vectors
	mcr p15, 0, r0, c12, c0, 0
	isb
#else
	@ Install exception vector stub at 0x00000000 (RAM on QEMU VersatilePB)
	mov r0, #0
	ldr r1, =__arm32_vec_stub
	mov r2, #16
0:
	ldr r3, [r1], #4
	str r3, [r0], #4
	subs r2, r2, #1
	bne 0b
#endif

#ifdef __ARM_FP
	@ Enable VFP (CPACR CP10/CP11 full access + FPEXC.EN)
	mrc p15, 0, r0, c1, c0, 2
	orr r0, r0, #(0xF << 20)
	mcr p15, 0, r0, c1, c0, 2
#if defined(__ARM_ARCH) && __ARM_ARCH >= 7
	isb
#elif defined(__ARM_ARCH) && __ARM_ARCH == 6
	mov r0, #0
	mcr p15, 0, r0, c7, c5, 4
#endif
	mov r0, #0x40000000
	vmsr fpexc, r0
#endif

#if defined(__ARM_ARCH) && __ARM_ARCH >= 7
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
#endif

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

#if defined(__ARM_ARCH) && __ARM_ARCH >= 7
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
#endif

	@ Call main(0, NULL)
	mov r0, #0
	mov r1, #0
	bl main
	and r0, r0, #0xFF
	bl __pir_arm32_exit
5:
	b 5b
	.p2align 2
	.ltorg
#if !defined(__ARM_ARCH) || __ARM_ARCH < 7
	.p2align 2
__arm32_vec_stub:
	ldr pc, [pc, #24]
	ldr pc, [pc, #24]
	ldr pc, [pc, #24]
	ldr pc, [pc, #24]
	ldr pc, [pc, #24]
	ldr pc, [pc, #24]
	ldr pc, [pc, #24]
	ldr pc, [pc, #24]
	.word _start
	.word __pir_arm32_trap
	.word __pir_arm32_trap
	.word __pir_arm32_trap
	.word __pir_arm32_trap
	.word __pir_arm32_trap
	.word __pir_arm32_trap
	.word __pir_arm32_trap
#endif
	.size _start, .-_start

	.text
	.p2align 2
	.globl __pir_arm32_exit
	.type __pir_arm32_exit, %function
__pir_arm32_exit:
	sub sp, sp, #8
	mov r2, #0x26
	orr r2, r2, #0x00020000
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
	.p2align 2
	.ltorg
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

#if !defined(__ARM_ARCH) || __ARM_ARCH < 7
	.p2align 2
	.globl __aeabi_uldivmod
	.type __aeabi_uldivmod, %function
__aeabi_uldivmod:
	push {r4, lr}
	sub sp, sp, #24
	add r4, sp, #8
	str r4, [sp, #0]
	bl __pir_arm_uldivmod_out
	ldr r0, [sp, #8]
	ldr r1, [sp, #12]
	ldr r2, [sp, #16]
	ldr r3, [sp, #20]
	add sp, sp, #24
	pop {r4, lr}
	bx lr
	.size __aeabi_uldivmod, .-__aeabi_uldivmod

	.p2align 2
	.globl __aeabi_ldivmod
	.type __aeabi_ldivmod, %function
__aeabi_ldivmod:
	push {r4, lr}
	sub sp, sp, #24
	add r4, sp, #8
	str r4, [sp, #0]
	bl __pir_arm_ldivmod_out
	ldr r0, [sp, #8]
	ldr r1, [sp, #12]
	ldr r2, [sp, #16]
	ldr r3, [sp, #20]
	add sp, sp, #24
	pop {r4, lr}
	bx lr
	.size __aeabi_ldivmod, .-__aeabi_ldivmod

	.bss
#else
	.bss
	.p2align 14
__arm32_ttb:
	.space 16384
#endif

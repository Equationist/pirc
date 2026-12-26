/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

#ifndef PIR_BACKEND_MIR_H
#define PIR_BACKEND_MIR_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "common/arena.h"
#include "common/vec.h"
#include "ir/ir.h"

/* =========================================================================
 * 1. Register Model (Shared across ARM64 & future x86-64 backends)
 * ========================================================================= */

typedef uint32_t MVReg;
typedef uint16_t MPReg;

#define MREG_NONE   ((MPReg)0xFFFFu)
#define MVREG_NONE  ((MVReg)0xFFFFFFFFu)
#define MBLOCK_NONE ((uint32_t)0xFFFFFFFFu)

typedef enum {
    MREG_CLASS_GP = 0,  /* General-purpose integer/pointer registers */
    MREG_CLASS_FP       /* Floating-point & SIMD vector registers */
} MRegClass;

static inline uint32_t mreg_num(MPReg r) {
    return (r >= 32u) ? (uint32_t)(r - 32u) : (uint32_t)r;
}

/* ARM64 physical register numbering:
 *   0..30  : x0..x30  (w0..w30)
 *   31     : sp / xzr (special)
 *   32..63 : v0..v31  (s0..s31 / d0..d31 / q0..q31)
 */
#define A64_GP(n)   ((MPReg)(n))
#define A64_FP(n)   ((MPReg)(32u + (n)))
#define A64_SP      ((MPReg)31u)
#define A64_XZR     ((MPReg)31u)
#define A64_FP_REG  ((MPReg)29u)
#define A64_LR_REG  ((MPReg)30u)

/* Dedicated scratch registers (never allocated by regalloc) */
#define A64_SCRATCH_GP0 A64_GP(15u)
#define A64_SCRATCH_GP1 A64_GP(16u)
#define A64_SCRATCH_GP2 A64_GP(17u)
#define A64_SCRATCH_FP0 A64_FP(29u)
#define A64_SCRATCH_FP1 A64_FP(30u)
#define A64_SCRATCH_FP2 A64_FP(31u)

static inline bool a64_is_fp_preg(MPReg r) {
    return r >= 32u && r < 64u;
}

static inline uint32_t a64_reg_num(MPReg r) {
    return mreg_num(r);
}

/* x86-64 physical register numbering:
 *   0..15  : rax, rcx, rdx, rbx, rsp, rbp, rsi, rdi, r8..r15
 *   32..47 : xmm0..xmm15
 */
#define X64_GP(n)   ((MPReg)(n))
#define X64_XMM(n)  ((MPReg)(32u + (n)))
#define X64_RAX     X64_GP(0u)
#define X64_RCX     X64_GP(1u)
#define X64_RDX     X64_GP(2u)
#define X64_RBX     X64_GP(3u)
#define X64_RSP     X64_GP(4u)
#define X64_RBP     X64_GP(5u)
#define X64_RSI     X64_GP(6u)
#define X64_RDI     X64_GP(7u)
#define X64_R8      X64_GP(8u)
#define X64_R9      X64_GP(9u)
#define X64_R10     X64_GP(10u)
#define X64_R11     X64_GP(11u)
#define X64_R12     X64_GP(12u)
#define X64_R13     X64_GP(13u)
#define X64_R14     X64_GP(14u)
#define X64_R15     X64_GP(15u)

/* Dedicated x86-64 scratch registers (never allocated by regalloc).
 * r10, r11, xmm14, xmm15 are reserved scratches; r15 and xmm13 are allocatable. */
#define X64_SCRATCH_GP0 X64_R10
#define X64_SCRATCH_GP1 X64_R11
#define X64_SCRATCH_FP1 X64_XMM(14u)
#define X64_SCRATCH_FP2 X64_XMM(15u)

/* Dedicated i386 (32-bit x86) scratch registers (never allocated by regalloc).
 * Allocatable GP pool is {eax, ecx, edx, ebx} (all 4 have 8-bit subregs al/cl/dl/bl);
 * esi and edi are callee-saved scratch regs (saved whenever touched). */
#define I386_SCRATCH_GP0 X64_RSI
#define I386_SCRATCH_GP1 X64_RDI
#define I386_SCRATCH_FP0 X64_XMM(5u)
#define I386_SCRATCH_FP1 X64_XMM(6u)
#define I386_SCRATCH_FP2 X64_XMM(7u)

static inline bool x64_is_fp_preg(MPReg r) {
    return r >= 32u && r < 48u;
}

static inline uint32_t x64_reg_num(MPReg r) {
    return mreg_num(r);
}

/* RISC-V 32-bit (RV32IMAFD) physical register numbering:
 *   0..31  : x0..x31 (zero, ra, sp, gp, tp, t0..t2, s0/fp, s1, a0..a7, s2..s11, t3..t6)
 *   32..63 : f0..f31 (ft0..ft7, fs0..fs1, fa0..fa7, fs2..fs11, ft8..ft11)
 */
#define RV32_GP(n)   ((MPReg)(n))
#define RV32_FP(n)   ((MPReg)(32u + (n)))
#define RV32_ZERO    RV32_GP(0u)
#define RV32_RA      RV32_GP(1u)
#define RV32_SP      RV32_GP(2u)
#define RV32_GP_REG  RV32_GP(3u)
#define RV32_TP      RV32_GP(4u)
#define RV32_T0      RV32_GP(5u)
#define RV32_T1      RV32_GP(6u)
#define RV32_T2      RV32_GP(7u)
#define RV32_S0      RV32_GP(8u)   /* Frame pointer fp */
#define RV32_S1      RV32_GP(9u)
#define RV32_A0      RV32_GP(10u)
#define RV32_A1      RV32_GP(11u)
#define RV32_A2      RV32_GP(12u)
#define RV32_A3      RV32_GP(13u)
#define RV32_A4      RV32_GP(14u)
#define RV32_A5      RV32_GP(15u)
#define RV32_A6      RV32_GP(16u)
#define RV32_A7      RV32_GP(17u)
#define RV32_T3      RV32_GP(28u)
#define RV32_T4      RV32_GP(29u)
#define RV32_T5      RV32_GP(30u)
#define RV32_T6      RV32_GP(31u)
#define RV32_FA0     RV32_FP(10u)

/* Dedicated RV32 scratch registers (never allocated by regalloc). */
#define RV32_SCRATCH_GP0 RV32_T4
#define RV32_SCRATCH_GP1 RV32_T5
#define RV32_SCRATCH_GP2 RV32_T6
#define RV32_SCRATCH_FP0 RV32_FP(29u) /* ft9 */
#define RV32_SCRATCH_FP1 RV32_FP(30u) /* ft10 */
#define RV32_SCRATCH_FP2 RV32_FP(31u) /* ft11 */

static inline bool rv32_is_fp_preg(MPReg r) {
    return r >= 32u && r < 64u;
}

static inline uint32_t rv32_reg_num(MPReg r) {
    return mreg_num(r);
}

/* PowerPC 32-bit Big-Endian (SysV SVR4) physical register numbering:
 *   0..31  : r0..r31 (r0=non-base tmp, r1=sp, r2=tp, r3..r10=args, r11..r12=scratch,
 *                     r13=sda, r14..r29=callee-saved, r30=callee-saved scratch2, r31=fp)
 *   32..63 : f0..f31 (f0=asm tmp, f1..f8=args, f9..f10=caller-saved, f11..f13=scratch,
 *                     f14..f31=callee-saved)
 */
#define PPC_GP(n)    ((MPReg)(n))
#define PPC_FP(n)    ((MPReg)(32u + (n)))
#define PPC_R0       PPC_GP(0u)
#define PPC_SP       PPC_GP(1u)
#define PPC_R2       PPC_GP(2u)
#define PPC_R3       PPC_GP(3u)
#define PPC_R4       PPC_GP(4u)
#define PPC_R5       PPC_GP(5u)
#define PPC_R6       PPC_GP(6u)
#define PPC_R7       PPC_GP(7u)
#define PPC_R8       PPC_GP(8u)
#define PPC_R9       PPC_GP(9u)
#define PPC_R10      PPC_GP(10u)
#define PPC_R11      PPC_GP(11u)
#define PPC_R12      PPC_GP(12u)
#define PPC_R13      PPC_GP(13u)
#define PPC_R30      PPC_GP(30u)
#define PPC_FP_REG   PPC_GP(31u)
#define PPC_F0       PPC_FP(0u)
#define PPC_F1       PPC_FP(1u)

/* Dedicated PPC32 scratch registers (ALL non-r0 so all are valid base registers!). */
#define PPC_SCRATCH_GP0 PPC_R11
#define PPC_SCRATCH_GP1 PPC_R12
#define PPC_SCRATCH_GP2 PPC_R30 /* callee-saved; saved when touched by 3-way spill or frame */
#define PPC_SCRATCH_FP0 PPC_FP(11u)
#define PPC_SCRATCH_FP1 PPC_FP(12u)
#define PPC_SCRATCH_FP2 PPC_FP(13u)
/* PowerPC 64-bit ELFv2 uses f1..f13 for up to 13 FP args, so use callee-saved f29..f31 as scratches. */
#define PPC64_SCRATCH_FP0 PPC_FP(29u)
#define PPC64_SCRATCH_FP1 PPC_FP(30u)
#define PPC64_SCRATCH_FP2 PPC_FP(31u)

static inline bool ppc_is_fp_preg(MPReg r) {
    return r >= 32u && r < 64u;
}

static inline uint32_t ppc_reg_num(MPReg r) {
    return mreg_num(r);
}

/* AVR 8-bit / 16-bit-pair physical register numbering:
 *   0..15  : 16-bit register pairs r(2p):r(2p+1)
 *            pair 0  = r0:r1   (RESERVED: __tmp_reg__ / __zero_reg__ == 0)
 *            pair 1..7 = r2:r3 .. r14:r15 (callee-saved allocatable)
 *            pair 8  = r16:r17 (callee-saved scratch2 / ABI arg pair #4)
 *            pair 9..12 = r18:r19 .. r24:r25 (caller-saved allocatable / arg pairs #3..#0)
 *            pair 13 = r26:r27 (X: caller-saved scratch0)
 *            pair 14 = r28:r29 (Y: callee-saved frame pointer)
 *            pair 15 = r30:r31 (Z: caller-saved scratch1 / icall / lpm)
 */
#define AVR_PAIR(p)     ((MPReg)(p))
#define AVR_R0R1        AVR_PAIR(0u)
#define AVR_R8R9        AVR_PAIR(4u)
#define AVR_R10R11      AVR_PAIR(5u)
#define AVR_R12R13      AVR_PAIR(6u)
#define AVR_R14R15      AVR_PAIR(7u)
#define AVR_R16R17      AVR_PAIR(8u)
#define AVR_R18R19      AVR_PAIR(9u)
#define AVR_R20R21      AVR_PAIR(10u)
#define AVR_R22R23      AVR_PAIR(11u)
#define AVR_R24R25      AVR_PAIR(12u)
#define AVR_X           AVR_PAIR(13u)
#define AVR_Y           AVR_PAIR(14u)
#define AVR_Z           AVR_PAIR(15u)
#define AVR_FP_REG      AVR_Y
#define AVR_SCRATCH_GP0 AVR_X
#define AVR_SCRATCH_GP1 AVR_Z
#define AVR_SCRATCH_GP2 AVR_R16R17

static inline uint32_t avr_lo_reg(MPReg p) {
    return (uint32_t)p * 2u;
}

static inline uint32_t avr_hi_reg(MPReg p) {
    return (uint32_t)p * 2u + 1u;
}

/* TI MSP430 (16-bit Von Neumann, msp430-unknown-elf) physical register numbering:
 *   0..15 : r0(PC), r1(SP), r2(SR/CG1), r3(CG2),
 *           r4(FP), r5..r8(callee-saved allocatable),
 *           r9(callee-saved scratch2), r10(callee-saved scratch1),
 *           r11(caller-saved scratch0), r12..r15(caller-saved args/rets)
 */
#define MSP_GP(n)       ((MPReg)(n))
#define MSP_PC          MSP_GP(0u)
#define MSP_SP          MSP_GP(1u)
#define MSP_SR          MSP_GP(2u)
#define MSP_CG          MSP_GP(3u)
#define MSP_FP          MSP_GP(4u)
#define MSP_R5          MSP_GP(5u)
#define MSP_R6          MSP_GP(6u)
#define MSP_R7          MSP_GP(7u)
#define MSP_R8          MSP_GP(8u)
#define MSP_R9          MSP_GP(9u)
#define MSP_R10         MSP_GP(10u)
#define MSP_R11         MSP_GP(11u)
#define MSP_R12         MSP_GP(12u)
#define MSP_R13         MSP_GP(13u)
#define MSP_R14         MSP_GP(14u)
#define MSP_R15         MSP_GP(15u)
#define MSP_SCRATCH_GP0 MSP_R11
#define MSP_SCRATCH_GP1 MSP_R10
#define MSP_SCRATCH_GP2 MSP_R9

/* Microchip PIC18 & PIC16 Enhanced Mid-Range physical register numbering:
 *   0..3   : r0..r3  (caller-saved allocatable 16-bit pairs; arg/ret #0..#3)
 *   4..7   : r4..r7  (callee-saved allocatable 16-bit pairs)
 *   8..10  : t0..t2  (caller-saved regalloc scratches GP0/GP1/GP2)
 *   11     : fp      (frame pointer: FSR2 on PIC18, Bank 0 0x30:0x31 on PIC16)
 *   12     : sp      (software stack pointer: FSR1 on PIC18 & PIC16)
 */
#define PIC_GP(n)       ((MPReg)(n))
#define PIC_R0          PIC_GP(0u)
#define PIC_R1          PIC_GP(1u)
#define PIC_R2          PIC_GP(2u)
#define PIC_R3          PIC_GP(3u)
#define PIC_R4          PIC_GP(4u)
#define PIC_R5          PIC_GP(5u)
#define PIC_R6          PIC_GP(6u)
#define PIC_R7          PIC_GP(7u)
#define PIC_T0          PIC_GP(8u)
#define PIC_T1          PIC_GP(9u)
#define PIC_T2          PIC_GP(10u)
#define PIC_FP          PIC_GP(11u)
#define PIC_SP          PIC_GP(12u)
#define PIC_SCRATCH_GP0 PIC_T0
#define PIC_SCRATCH_GP1 PIC_T1
#define PIC_SCRATCH_GP2 PIC_T2

/* Motorola 68000 / 68040 (big-endian, split data/address banks + FPU %fp0..%fp7):
 *   0..7   : %d0..%d7 (d0..d1 caller-saved, d2..d4 callee-saved allocatable,
 *            d5..d7 callee-saved scratches GP2/GP1/GP0)
 *   8..15  : %a0..%a7 (a0..a1 caller-saved addr temps, a6=FP, a7=SP)
 *   32..39 : %fp0..%fp7 (fp0..fp1 caller-saved, fp2..fp4 callee-saved allocatable,
 *            fp5..fp7 callee-saved scratches FP0/FP1/FP2)
 */
#define M68K_D(n)        ((MPReg)(n))
#define M68K_A(n)        ((MPReg)(8u + (n)))
#define M68K_FP(n)       ((MPReg)(32u + (n)))
#define M68K_D0          M68K_D(0u)
#define M68K_D1          M68K_D(1u)
#define M68K_D2          M68K_D(2u)
#define M68K_D3          M68K_D(3u)
#define M68K_D4          M68K_D(4u)
#define M68K_D5          M68K_D(5u)
#define M68K_D6          M68K_D(6u)
#define M68K_D7          M68K_D(7u)
#define M68K_A0          M68K_A(0u)
#define M68K_A1          M68K_A(1u)
#define M68K_FP_REG      M68K_A(6u)
#define M68K_SP          M68K_A(7u)
#define M68K_SCRATCH_GP0 M68K_D7
#define M68K_SCRATCH_GP1 M68K_D6
#define M68K_SCRATCH_GP2 M68K_D5
#define M68K_SCRATCH_FP0 M68K_FP(5u)
#define M68K_SCRATCH_FP1 M68K_FP(6u)
#define M68K_SCRATCH_FP2 M68K_FP(7u)

/* SPARC 32-bit / 64-bit (SPARCv8 / SPARCv9) physical register numbering:
 *   0..7   : %g0..%g7 (%g0=zero, %g1..%g4=asm temps, %g5..%g7=reserved/TLS)
 *   8..15  : %o0..%o7 (%o0..%o5=caller-saved args/rets, %o6=%sp, %o7=call RA)
 *   16..23 : %l0..%l7 (%l0..%l4=window-saved allocatable, %l5..%l7=window-saved scratches)
 *   24..31 : %i0..%i7 (%i0..%i5=window-saved incoming args/allocatable, %i6=%fp, %i7=ret RA)
 *   32..63 : %f0..%f31 (even pairs %f0,%f2..%f24 allocatable; %f26,%f28,%f30 scratches)
 */
#define SPARC_G(n)        ((MPReg)(n))
#define SPARC_O(n)        ((MPReg)(8u + (n)))
#define SPARC_L(n)        ((MPReg)(16u + (n)))
#define SPARC_I(n)        ((MPReg)(24u + (n)))
#define SPARC_F(n)        ((MPReg)(32u + (n)))
#define SPARC_G0          SPARC_G(0u)
#define SPARC_G1          SPARC_G(1u)
#define SPARC_G2          SPARC_G(2u)
#define SPARC_G3          SPARC_G(3u)
#define SPARC_G4          SPARC_G(4u)
#define SPARC_O0          SPARC_O(0u)
#define SPARC_O1          SPARC_O(1u)
#define SPARC_SP          SPARC_O(6u)
#define SPARC_O7          SPARC_O(7u)
#define SPARC_I0          SPARC_I(0u)
#define SPARC_I1          SPARC_I(1u)
#define SPARC_FP_REG      SPARC_I(6u)
#define SPARC_I7          SPARC_I(7u)
#define SPARC_SCRATCH_GP0 SPARC_L(5u)
#define SPARC_SCRATCH_GP1 SPARC_L(6u)
#define SPARC_SCRATCH_GP2 SPARC_L(7u)
#define SPARC_SCRATCH_FP0 SPARC_F(26u)
#define SPARC_SCRATCH_FP1 SPARC_F(28u)
#define SPARC_SCRATCH_FP2 SPARC_F(30u)

/* MIPS 32-bit / 64-bit (MIPS32r2 O32 & MIPS64r2 N64) physical register numbering:
 *   0..31  : $0($zero), $1($at=asm tmp), $2..$3($v0..$v1), $4..$7($a0..$a3),
 *            $8..$11($t0..$t3 / N64 $a4..$a7), $12..$13($t4..$t5),
 *            $14..$15($t6..$t7 = GP0/GP1 scratches),
 *            $16..$22($s0..$s6 callee-saved alloc), $23($s7 = GP2 scratch),
 *            $24..$25($t8..$t9 = asm tmps / indirect call), $26..$27($k0..$k1),
 *            $28($gp), $29($sp), $30($fp), $31($ra)
 *   32..63 : $f0..$f31 (O32 uses even pairs; N64 uses all 32 64-bit FPRs)
 */
#define MIPS_GP(n)        ((MPReg)(n))
#define MIPS_FP(n)        ((MPReg)(32u + (n)))
#define MIPS_ZERO         MIPS_GP(0u)
#define MIPS_AT           MIPS_GP(1u)
#define MIPS_V0           MIPS_GP(2u)
#define MIPS_V1           MIPS_GP(3u)
#define MIPS_A0           MIPS_GP(4u)
#define MIPS_A1           MIPS_GP(5u)
#define MIPS_A2           MIPS_GP(6u)
#define MIPS_A3           MIPS_GP(7u)
#define MIPS_T0           MIPS_GP(8u)
#define MIPS_T1           MIPS_GP(9u)
#define MIPS_T2           MIPS_GP(10u)
#define MIPS_T3           MIPS_GP(11u)
#define MIPS_T4           MIPS_GP(12u)
#define MIPS_T5           MIPS_GP(13u)
#define MIPS_S0           MIPS_GP(16u)
#define MIPS_S7           MIPS_GP(23u)
#define MIPS_T8           MIPS_GP(24u)
#define MIPS_T9           MIPS_GP(25u)
#define MIPS_GP_REG       MIPS_GP(28u)
#define MIPS_SP           MIPS_GP(29u)
#define MIPS_FP_REG       MIPS_GP(30u)
#define MIPS_RA           MIPS_GP(31u)
#define MIPS_SCRATCH_GP0  MIPS_GP(14u)
#define MIPS_SCRATCH_GP1  MIPS_GP(15u)
#define MIPS_SCRATCH_GP2  MIPS_GP(23u)
#define MIPS_SCRATCH_FP0  MIPS_FP(10u)
#define MIPS_SCRATCH_FP1  MIPS_FP(16u)
#define MIPS_SCRATCH_FP2  MIPS_FP(18u)
/* MIPS64 N64 uses $f12..$f19 as arg registers, so use caller-saved $f20..$f22 as scratches ($f23 = asm tmp). */
#define MIPS64_SCRATCH_FP0 MIPS_FP(20u)
#define MIPS64_SCRATCH_FP1 MIPS_FP(21u)
#define MIPS64_SCRATCH_FP2 MIPS_FP(22u)

static inline bool mips_is_fp_preg(MPReg r) {
    return r >= 32u && r < 64u;
}

static inline uint32_t mips_reg_num(MPReg r) {
    return mreg_num(r);
}

/* IBM s390x (SystemZ z13, 64-bit Big-Endian) physical register numbering:
 *   0..15  : %r0..%r15 (%r0=non-base tmp, %r1=asm tmp, %r2..%r5=caller-saved args/rets,
 *            %r6..%r9=callee-saved alloc (%r6=arg #5), %r10=GP2 scratch, %r11=FP,
 *            %r12=GP1 scratch, %r13=GP0 scratch, %r14=RA, %r15=SP)
 *   32..47 : %f0..%f15 (%f0..%f7=caller-saved (%f0,%f2,%f4,%f6 args), %f8..%f12=callee-saved alloc,
 *            %f13..%f15=callee-saved scratches FP0/FP1/FP2)
 */
#define S390_GP(n)       ((MPReg)(n))
#define S390_FP(n)       ((MPReg)(32u + (n)))
#define S390_R0          S390_GP(0u)
#define S390_R1          S390_GP(1u)
#define S390_R2          S390_GP(2u)
#define S390_R3          S390_GP(3u)
#define S390_R4          S390_GP(4u)
#define S390_R5          S390_GP(5u)
#define S390_R6          S390_GP(6u)
#define S390_R10         S390_GP(10u)
#define S390_FP_REG      S390_GP(11u)
#define S390_R12         S390_GP(12u)
#define S390_R13         S390_GP(13u)
#define S390_LR          S390_GP(14u)
#define S390_SP          S390_GP(15u)
#define S390_SCRATCH_GP0 S390_R13
#define S390_SCRATCH_GP1 S390_R12
#define S390_SCRATCH_GP2 S390_R10
#define S390_SCRATCH_FP0 S390_FP(13u)
#define S390_SCRATCH_FP1 S390_FP(14u)
#define S390_SCRATCH_FP2 S390_FP(15u)

static inline bool s390_is_fp_preg(MPReg r) {
    return r >= 32u && r < 48u;
}

static inline uint32_t s390_reg_num(MPReg r) {
    return mreg_num(r);
}

/* Xtensa (32-bit LE, Call0 ABI, soft-float) physical register numbering:
 *   0..15 : a0..a15
 *           a0      = return address (RA)
 *           a1      = stack pointer (SP, 16-byte aligned)
 *           a2..a7  = caller-saved arg/return regs (6 GP arg slots, 4 GP ret slots a2..a5)
 *           a8      = dedicated assembler temp (never allocated by regalloc)
 *           a9..a11 = caller-saved regalloc scratches (GP0/GP1/GP2)
 *           a12..a14 = callee-saved allocatable GP regs
 *           a15     = callee-saved frame pointer (FP)
 */
#define XT_A(n)         ((MPReg)(n))
#define XT_RA           XT_A(0u)
#define XT_SP           XT_A(1u)
#define XT_A2           XT_A(2u)
#define XT_A3           XT_A(3u)
#define XT_A4           XT_A(4u)
#define XT_A5           XT_A(5u)
#define XT_A6           XT_A(6u)
#define XT_A7           XT_A(7u)
#define XT_ASM_TMP      XT_A(8u)
#define XT_SCRATCH_GP0  XT_A(9u)
#define XT_SCRATCH_GP1  XT_A(10u)
#define XT_SCRATCH_GP2  XT_A(11u)
#define XT_A12          XT_A(12u)
#define XT_A13          XT_A(13u)
#define XT_A14          XT_A(14u)
#define XT_FP           XT_A(15u)

/* Intel 8051 / MCS-51 (16-bit register-pair ABI over IRAM) physical register numbering:
 *   0..3   : r0..r3  = Bank 0 R0:R1, R2:R3, R4:R5, R6:R7 (IRAM 0x00..0x07, caller-saved args/rets)
 *   4..9   : r4..r9  = IRAM 0x20:0x21 .. 0x2A:0x2B (callee-saved allocatable, bit-addressable!)
 *   10     : r10     = IRAM 0x2C:0x2D (caller-saved allocatable, bit-addressable!)
 *   11     : r11     = IRAM 0x2E:0x2F (caller-saved SCRATCH_GP0, bit-addressable!)
 *   12     : r12     = IRAM 0x08:0x09 (caller-saved SCRATCH_GP1)
 *   13     : r13     = IRAM 0x0A:0x0B (callee-saved SCRATCH_GP2)
 *   14     : SPX     = IRAM 0x0C:0x0D (16-bit software XDATA stack pointer)
 *   15     : FPX     = IRAM 0x0E:0x0F (16-bit software XDATA frame pointer, callee-saved)
 */
#define I8051_GP(n)       ((MPReg)(n))
#define I8051_R0          I8051_GP(0u)
#define I8051_R1          I8051_GP(1u)
#define I8051_R2          I8051_GP(2u)
#define I8051_R3          I8051_GP(3u)
#define I8051_R4          I8051_GP(4u)
#define I8051_R5          I8051_GP(5u)
#define I8051_R6          I8051_GP(6u)
#define I8051_R7          I8051_GP(7u)
#define I8051_R8          I8051_GP(8u)
#define I8051_R9          I8051_GP(9u)
#define I8051_R10         I8051_GP(10u)
#define I8051_R11         I8051_GP(11u)
#define I8051_R12         I8051_GP(12u)
#define I8051_R13         I8051_GP(13u)
#define I8051_SP          I8051_GP(14u)
#define I8051_FP          I8051_GP(15u)
#define I8051_SCRATCH_GP0 I8051_R11
#define I8051_SCRATCH_GP1 I8051_R12
#define I8051_SCRATCH_GP2 I8051_R13

/* Zilog Z80 (16-bit register-pair ABI) physical register numbering:
 *   0      : r0  = DE          (hardware 16-bit pair, caller-saved, arg/ret #0)
 *   1      : r1  = BC          (hardware 16-bit pair, caller-saved, arg/ret #1)
 *   2..3   : r2..r3            (fixed RAM 0xFF80..0xFF83, caller-saved, arg/ret #2..#3)
 *   4..9   : r4..r9            (fixed RAM 0xFF84..0xFF8F, callee-saved allocatable)
 *   10..12 : t0..t2            (fixed RAM 0xFF90..0xFF95, caller-saved regalloc scratches GP0..GP2)
 *   13     : fp  = IX          (hardware 16-bit index reg, callee-saved frame pointer)
 *   14     : sp  = SP          (hardware 16-bit stack pointer)
 * Dedicated hardware workhorses (never allocated, always free between MIR insts): HL, A/F, IY.
 */
#define Z80_GP(n)         ((MPReg)(n))
#define Z80_R0            Z80_GP(0u)
#define Z80_R1            Z80_GP(1u)
#define Z80_R2            Z80_GP(2u)
#define Z80_R3            Z80_GP(3u)
#define Z80_R4            Z80_GP(4u)
#define Z80_R5            Z80_GP(5u)
#define Z80_R6            Z80_GP(6u)
#define Z80_R7            Z80_GP(7u)
#define Z80_R8            Z80_GP(8u)
#define Z80_R9            Z80_GP(9u)
#define Z80_T0            Z80_GP(10u)
#define Z80_T1            Z80_GP(11u)
#define Z80_T2            Z80_GP(12u)
#define Z80_FP            Z80_GP(13u)
#define Z80_SP            Z80_GP(14u)
#define Z80_SCRATCH_GP0   Z80_T0
#define Z80_SCRATCH_GP1   Z80_T1
#define Z80_SCRATCH_GP2   Z80_T2
#define Z80_REG_RAM_BASE  0xFF80u
#define Z80_RT_TMP_ADDR   0xFF96u

/* STMicroelectronics STM8 (16-bit Big-Endian Zero-Page register-pair ABI):
 *   0..3   : r0..r3  = ZP 0x00..0x07 (caller-saved arg/ret #0..#3)
 *   4..9   : r4..r9  = ZP 0x08..0x13 (callee-saved allocatable)
 *   10     : r10     = ZP 0x14..0x15 (caller-saved allocatable)
 *   11..12 : r11..12 = ZP 0x16..0x19 (caller-saved regalloc scratches GP0..GP1)
 *   13     : r13     = ZP 0x1A..0x1B (callee-saved regalloc scratch GP2)
 *   14     : sp      = hardware 16-bit SP register
 *   15     : fp      = ZP 0x1C..0x1D (callee-saved frame pointer when use_fp)
 *   ZP 0x1E..0x25    = emitter internal byte temporaries T0..T7
 * Hardware execution workhorses (never allocated, always free across MIR insts): X, Y, A.
 */
#define STM8_GP(n)         ((MPReg)(n))
#define STM8_R0            STM8_GP(0u)
#define STM8_R1            STM8_GP(1u)
#define STM8_R2            STM8_GP(2u)
#define STM8_R3            STM8_GP(3u)
#define STM8_R4            STM8_GP(4u)
#define STM8_R5            STM8_GP(5u)
#define STM8_R6            STM8_GP(6u)
#define STM8_R7            STM8_GP(7u)
#define STM8_R8            STM8_GP(8u)
#define STM8_R9            STM8_GP(9u)
#define STM8_R10           STM8_GP(10u)
#define STM8_R11           STM8_GP(11u)
#define STM8_R12           STM8_GP(12u)
#define STM8_R13           STM8_GP(13u)
#define STM8_SP            STM8_GP(14u)
#define STM8_FP            STM8_GP(15u)
#define STM8_SCRATCH_GP0   STM8_R11
#define STM8_SCRATCH_GP1   STM8_R12
#define STM8_SCRATCH_GP2   STM8_R13

/* MOS 6502 / WDC 65C02 / WDC 65816 (16-bit Zero Page register-pair ABI):
 *   0..3   : r0..r3   = ZP $00..$07 (caller-saved arg/ret #0..#3)
 *   4..9   : r4..r9   = ZP $08..$13 (callee-saved allocatable)
 *   10     : r10      = ZP $14..$15 (caller-saved allocatable)
 *   11..13 : t0..t2   = ZP $16..$1B (caller-saved regalloc scratches GP0..GP2)
 *   14     : fp       = ZP $1C..$1D (callee-saved software frame pointer)
 *   15     : sp       = ZP $1E..$1F (16-bit software data stack pointer)
 * Emitter / runtime internal Zero Page scratch: $20..$2F
 *   $20:$21 = ZP_PTR (indirect load/store/call/switch vector; even-aligned -> no 6502 JMP bug)
 *   $22:$23 = ZP_TMP0, $24:$25 = ZP_TMP1, $26:$27 = ZP_TMP2, $28..$2F = runtime scratch.
 */
#define MOS65_GP(n)         ((MPReg)(n))
#define MOS65_R0            MOS65_GP(0u)
#define MOS65_R1            MOS65_GP(1u)
#define MOS65_R2            MOS65_GP(2u)
#define MOS65_R3            MOS65_GP(3u)
#define MOS65_R4            MOS65_GP(4u)
#define MOS65_R5            MOS65_GP(5u)
#define MOS65_R6            MOS65_GP(6u)
#define MOS65_R7            MOS65_GP(7u)
#define MOS65_R8            MOS65_GP(8u)
#define MOS65_R9            MOS65_GP(9u)
#define MOS65_R10           MOS65_GP(10u)
#define MOS65_T0            MOS65_GP(11u)
#define MOS65_T1            MOS65_GP(12u)
#define MOS65_T2            MOS65_GP(13u)
#define MOS65_FP            MOS65_GP(14u)
#define MOS65_SP            MOS65_GP(15u)
#define MOS65_SCRATCH_GP0   MOS65_T0
#define MOS65_SCRATCH_GP1   MOS65_T1
#define MOS65_SCRATCH_GP2   MOS65_T2
#define MOS65_ZP_PTR        0x20u
#define MOS65_ZP_TMP0       0x22u
#define MOS65_ZP_TMP1       0x24u
#define MOS65_ZP_TMP2       0x26u

/* Microchip PIC24 / dsPIC (16-bit Modified Harvard RISC, W0..W15):
 *   W0..W3   : caller-saved allocatable ABI args/rets (#0..#3)
 *   W4..W5   : caller-saved allocatable temporaries
 *   W6..W7   : caller-saved regalloc/emitter scratches GP0/GP1 (even pair for MUL.UU/SS!)
 *   W8..W11  : callee-saved allocatable GP registers (even pairs for PUSH.D/POP.D!)
 *   W12      : callee-saved scratch GP2 (only saved if touched)
 *   W13      : callee-saved Frame Pointer (FP, only saved if use_fp)
 *   W14      : downward Data Stack Pointer (SP, 2-byte aligned, [W14 + Slit10])
 *   W15      : upward Hardware Call/Return & Callee-Save Stack Pointer (CALL/RETURN/PUSH/POP)
 */
#define PIC24_W(n)          ((MPReg)(n))
#define PIC24_W0            PIC24_W(0u)
#define PIC24_W1            PIC24_W(1u)
#define PIC24_W2            PIC24_W(2u)
#define PIC24_W3            PIC24_W(3u)
#define PIC24_W4            PIC24_W(4u)
#define PIC24_W5            PIC24_W(5u)
#define PIC24_W6            PIC24_W(6u)
#define PIC24_W7            PIC24_W(7u)
#define PIC24_W8            PIC24_W(8u)
#define PIC24_W9            PIC24_W(9u)
#define PIC24_W10           PIC24_W(10u)
#define PIC24_W11           PIC24_W(11u)
#define PIC24_W12           PIC24_W(12u)
#define PIC24_W13           PIC24_W(13u)
#define PIC24_W14           PIC24_W(14u)
#define PIC24_W15           PIC24_W(15u)
#define PIC24_FP            PIC24_W13
#define PIC24_SP            PIC24_W14
#define PIC24_HWSP          PIC24_W15
#define PIC24_SCRATCH_GP0   PIC24_W6
#define PIC24_SCRATCH_GP1   PIC24_W7
#define PIC24_SCRATCH_GP2   PIC24_W12

/* Intel 8086 Real Mode (16-bit flat tiny/small model CS=DS=SS=ES):
 *   Reuses x86 physical register numbering 0..7:
 *     AX(0), CX(1), DX(2) : caller-saved allocatable (arg regs AX, DX, CX; ret AX:DX)
 *     BX(3)               : callee-saved allocatable (valid base reg [bx+disp])
 *     SP(4), BP(5)        : stack pointer / frame pointer ([bp+disp])
 *     SI(6), DI(7)        : callee-saved scratches GP0/GP1 (valid index regs [si], [di])
 */
#define I8086_AX            X64_RAX
#define I8086_CX            X64_RCX
#define I8086_DX            X64_RDX
#define I8086_BX            X64_RBX
#define I8086_SP            X64_RSP
#define I8086_BP            X64_RBP
#define I8086_SI            X64_RSI
#define I8086_DI            X64_RDI
#define I8086_SCRATCH_GP0   I8086_SI
#define I8086_SCRATCH_GP1   I8086_DI

/* ARM Thumb-2 (ARMv7E-M, Cortex-M7 FPv5-D16) physical register numbering:
 *   0..15  : GP r0..r15
 *            r0..r3   caller-saved args/rets
 *            r4..r6, r8..r9 callee-saved allocatable
 *            r7       frame pointer (FP)
 *            r10, r11 callee-saved scratches (GP2, GP1)
 *            r12 (ip) caller-saved scratch (GP0)
 *            r13 (sp), r14 (lr), r15 (pc)
 *   32..47 : VFP d0..d15 (f32 lives in low single lane s(2*k), f64 in d(k))
 *            d0..d7   caller-saved args/rets (overlay s0..s15)
 *            d8..d12  callee-saved allocatable
 *            d13..d15 callee-saved scratches (FP0, FP1, FP2)
 */
#define T2_GP(n)        ((MPReg)(n))
#define T2_D(n)         ((MPReg)(32u + (n)))
#define T2_R0           T2_GP(0u)
#define T2_R1           T2_GP(1u)
#define T2_R2           T2_GP(2u)
#define T2_R3           T2_GP(3u)
#define T2_R4           T2_GP(4u)
#define T2_R5           T2_GP(5u)
#define T2_R6           T2_GP(6u)
#define T2_FP_REG       T2_GP(7u)
#define T2_R8           T2_GP(8u)
#define T2_R9           T2_GP(9u)
#define T2_R10          T2_GP(10u)
#define T2_R11          T2_GP(11u)
#define T2_R12          T2_GP(12u)
#define T2_SP           T2_GP(13u)
#define T2_LR           T2_GP(14u)
#define T2_PC           T2_GP(15u)
#define T2_SCRATCH_GP0  T2_R12
#define T2_SCRATCH_GP1  T2_R11
#define T2_SCRATCH_GP2  T2_R10
#define T2_SCRATCH_FP0  T2_D(13u)
#define T2_SCRATCH_FP1  T2_D(14u)
#define T2_SCRATCH_FP2  T2_D(15u)

static inline uint32_t t2_reg_num(MPReg r) {
    return mreg_num(r);
}

static inline uint32_t t2_s_lo(MPReg d) {
    return t2_reg_num(d) * 2u;
}

static inline uint32_t t2_s_hi(MPReg d) {
    return t2_reg_num(d) * 2u + 1u;
}

/* =========================================================================
 * 2. Condition Codes, NEON Arrangements & Machine Opcodes
 * ========================================================================= */

typedef enum {
    MCOND_EQ = 0,
    MCOND_NE,
    MCOND_CS, /* HS: unsigned >= / carry set */
    MCOND_CC, /* LO: unsigned <  / carry clear */
    MCOND_MI, /* negative / ordered float < */
    MCOND_PL, /* non-negative / unordered-or->= */
    MCOND_VS, /* overflow set / unordered */
    MCOND_VC, /* overflow clear / ordered */
    MCOND_HI, /* unsigned > */
    MCOND_LS, /* unsigned <= */
    MCOND_GE, /* signed >= */
    MCOND_LT, /* signed < */
    MCOND_GT, /* signed > */
    MCOND_LE, /* signed <= */
    MCOND_P,  /* x86-64 parity even (PF=1 / unordered float) */
    MCOND_NP  /* x86-64 parity odd  (PF=0 / ordered float) */
} MCond;

typedef enum {
    MARR_NONE = 0,
    MARR_8B,
    MARR_4H,
    MARR_2S,
    MARR_16B,
    MARR_8H,
    MARR_4S,
    MARR_2D,
    MARR_32B,
    MARR_16H,
    MARR_8S,
    MARR_4D,
    MARR_64B,
    MARR_32H,
    MARR_16S,
    MARR_8D
} MVecArr;

typedef enum {
    PIR_VCVT_NONE = 0,
    PIR_VCVT_SEXT_B2H,   /* v8i8  -> v8i16 */
    PIR_VCVT_SEXT_H2W,   /* v4i16 -> v4i32 */
    PIR_VCVT_SEXT_W2D,   /* v2i32 -> v2i64 */
    PIR_VCVT_ZEXT_B2H,   /* v8i8  -> v8i16 */
    PIR_VCVT_ZEXT_H2W,   /* v4i16 -> v4i32 */
    PIR_VCVT_ZEXT_W2D,   /* v2i32 -> v2i64 */
    PIR_VCVT_TRUNC_H2B,  /* v8i16 -> v8i8  */
    PIR_VCVT_TRUNC_W2H,  /* v4i32 -> v4i16 */
    PIR_VCVT_TRUNC_D2W,  /* v2i64 -> v2i32 */
    PIR_VCVT_SITOFP_W2S, /* v4i32 -> v4f32 (or v2i32 -> v2f32) */
    PIR_VCVT_UITOFP_W2S, /* v4i32 -> v4f32 (or v2i32 -> v2f32) */
    PIR_VCVT_SITOFP_D2D, /* v2i64 -> v2f64 */
    PIR_VCVT_UITOFP_D2D, /* v2i64 -> v2f64 */
    PIR_VCVT_FPTOSI_S2W, /* v4f32 -> v4i32 (or v2f32 -> v2i32) */
    PIR_VCVT_FPTOUI_S2W, /* v4f32 -> v4i32 (or v2f32 -> v2i32) */
    PIR_VCVT_FPTOSI_D2D, /* v2f64 -> v2i64 */
    PIR_VCVT_FPTOUI_D2D, /* v2f64 -> v2i64 */
    PIR_VCVT_FPEXT_S2D,  /* v2f32 -> v2f64 */
    PIR_VCVT_FPTRUNC_D2S /* v2f64 -> v2f32 */
} PirVecCvtKind;

typedef enum {
    MADDR_OFFSET = 0,   /* [base, #imm] */
    MADDR_PRE_INDEX,    /* [base, #imm]! */
    MADDR_POST_INDEX    /* [base], #imm */
} MAddrMode;

typedef enum {
    /* Target-independent pseudo-ops (resolved by regalloc & frame layout) */
    MI_NOP = 0,
    MI_COPY,            /* dst = src (reg-to-reg, width in inst.width: 4, 8, 16) */
    MI_PCOPY,           /* Parallel copy bundle (index in inst.aux_id) */
    MI_FRAME_ADDR,      /* dst = &slot[slot_id] + imm */
    MI_LOAD_SLOT,       /* dst = *(T*)(&slot[slot_id] + imm) */
    MI_STORE_SLOT,      /* *(T*)(&slot[slot_id] + imm) = src */
    MI_LOAD_INARG,      /* dst = *(T*)(caller_sp + imm) */
    MI_INARG_ADDR,      /* dst = &caller_sp[imm] (SysV x64 inline stack byval) */
    MI_STORE_OUTARG,    /* *(T*)(sp + imm) = src */
    MI_COPY_OUTARG_MEM, /* memcpy(sp + imm, src_ptr, aux_id) (SysV x64 inline stack byval) */
    MI_VA_START,        /* init va_list at ptr operand[0] */
    MI_CALL_ADJ_DOWN,   /* if has_alloca_dyn: sub sp, sp, #imm before call */
    MI_CALL_ADJ_UP,     /* if has_alloca_dyn: add sp, sp, #imm after call */

    /* ARM64 Integer / ALU */
    MI_A64_MOVZ,        /* dst, #imm16, lsl #shift */
    MI_A64_MOVN,        /* dst, #imm16, lsl #shift */
    MI_A64_MOVK,        /* dst, #imm16, lsl #shift (updates dst in place) */
    MI_A64_MOV_RR,      /* mov dst, src (32 or 64) */
    MI_A64_ADD_RR,      /* add dst, rn, rm */
    MI_A64_ADD_RI,      /* add dst, rn, #imm12 (with optional lsl #12 in aux) */
    MI_A64_ADDS_RR,     /* adds dst, rn, rm */
    MI_A64_ADDS_RI,     /* adds dst, rn, #imm12 */
    MI_A64_SUB_RR,      /* sub dst, rn, rm */
    MI_A64_SUB_RI,      /* sub dst, rn, #imm12 */
    MI_A64_SUBS_RR,     /* subs dst, rn, rm */
    MI_A64_SUBS_RI,     /* subs dst, rn, #imm12 */
    MI_A64_ADCS,        /* adcs dst, rn, rm */
    MI_A64_SBCS,        /* sbcs dst, rn, rm */
    MI_A64_ADC,         /* adc dst, rn, rm (rm may be A64_ZR for zero) */
    MI_A64_SBC,         /* sbc dst, rn, rm (rm may be A64_ZR for zero) */
    MI_A64_EXTR,        /* extr dst, rn(hi), rm(lo), #imm */
    MI_A64_MUL,         /* mul dst, rn, rm */
    MI_A64_MADD,        /* madd dst, rn, rm, ra  (ra + rn * rm) */
    MI_A64_MSUB,        /* msub dst, rn, rm, ra  (ra - rn * rm) */
    MI_A64_SMULL,       /* smull xd, wn, wm */
    MI_A64_UMULL,       /* umull xd, wn, wm */
    MI_A64_SMULH,       /* smulh xd, xn, xm */
    MI_A64_UMULH,       /* umulh xd, xn, xm */
    MI_A64_SDIV,        /* sdiv dst, rn, rm */
    MI_A64_UDIV,        /* udiv dst, rn, rm */
    MI_A64_AND_RR,      /* and dst, rn, rm */
    MI_A64_ORR_RR,      /* orr dst, rn, rm */
    MI_A64_EOR_RR,      /* eor dst, rn, rm */
    MI_A64_AND_RI,      /* and dst, rn, #bitmask */
    MI_A64_ORR_RI,      /* orr dst, rn, #bitmask */
    MI_A64_EOR_RI,      /* eor dst, rn, #bitmask */
    MI_A64_LSL_RR,      /* lslv dst, rn, rm */
    MI_A64_LSR_RR,      /* lsrv dst, rn, rm */
    MI_A64_ASR_RR,      /* asrv dst, rn, rm */
    MI_A64_ROR_RR,      /* rorv dst, rn, rm */
    MI_A64_LSL_RI,      /* lsl dst, rn, #imm */
    MI_A64_LSR_RI,      /* lsr dst, rn, #imm */
    MI_A64_ASR_RI,      /* asr dst, rn, #imm */
    MI_A64_ROR_RI,      /* ror dst, rn, #imm */
    MI_A64_CLZ,         /* clz dst, rn */
    MI_A64_RBIT,        /* rbit dst, rn */
    MI_A64_REV,         /* rev dst, rn (32 or 64) */
    MI_A64_REV16,       /* rev16 dst, rn */
    MI_A64_SXTB,        /* sxtb dst, wn */
    MI_A64_SXTH,        /* sxth dst, wn */
    MI_A64_SXTW,        /* sxtw xd, wn */
    MI_A64_UXTB,        /* uxtb wd, wn */
    MI_A64_UXTH,        /* uxth wd, wn */
    MI_A64_CMP_RR,      /* cmp rn, rm */
    MI_A64_CMP_RI,      /* cmp rn, #imm12 */
    MI_A64_CCMP,        /* ccmp rn, rm/#uimm5, #nzcv, cond (ops[0]=rn, ops[1]=rm|imm5, aux_width=nzcv, cc=cond) */
    MI_A64_CMP_SXTW,    /* cmp xn, wm, sxtw */
    MI_A64_CMP_ASR63,   /* cmp xn, xm, asr #63 */
    MI_A64_CSET,        /* cset dst, cond */
    MI_A64_CSEL,        /* csel dst, rn, rm, cond */
    MI_A64_CSINC,       /* csinc dst, rn, rm, cond */
    MI_A64_CNEG,        /* cneg dst, rn, cond */
    MI_A64_UBFX,        /* ubfx dst, rn, #lsb, #width (aux_width=lsb, aux_lane2=width) */

    /* ARM64 Memory, Stack, Symbols, TLS & Atomics */
    MI_A64_LDR,         /* ldr[b/h/w/x/s/d/q] dst, [base, #imm] (unsigned/signed) */
    MI_A64_LDR_REG,     /* ldr[b/h/w/x/s/d/q] dst, [base, idx, lsl #shift] */
    MI_A64_STR,         /* str[b/h/w/x/s/d/q] src, [base, #imm] */
    MI_A64_STR_REG,     /* str[b/h/w/x/s/d/q] src, [base, idx, lsl #shift] */
    MI_A64_LDP,         /* ldp r1, r2, [base, #imm] (offset/post) */
    MI_A64_STP,         /* stp r1, r2, [base, #imm] (offset/pre) */
    MI_A64_MOV_SP,      /* mov dst, sp (aux=0) or mov sp, src (aux=1) */
    MI_A64_SYM_ADDR,    /* materialize address of global/func symbol (PIC PAGE/GOT) */
    MI_A64_TLS_ADDR,    /* materialize TLS address into x0 (clobbers caller-saved on Darwin) */
    MI_A64_LDAR,        /* ldar[b/h/w/x] dst, [base] */
    MI_A64_STLR,        /* stlr[b/h/w/x] src, [base] */
    MI_A64_DMB,         /* dmb ish / ishld / ishst (aux = PirMemOrder) */
    MI_A64_ATOMIC_RMW,  /* LL/SC atomic rmw loop (dst_old, ptr, val; aux=rmw_op, order) */
    MI_A64_ATOMIC_CAS,  /* LL/SC atomic cmpxchg loop (dst_old, dst_ok, ptr, exp, des) */

    /* ARM64 Scalar Floating-Point */
    MI_A64_FMOV_RR,     /* fmov s/d or mov v.16b */
    MI_A64_FMOV_IMM,    /* fmov s/d, #imm8 (imm >= 0) or fmov s/d, wzr/xzr (imm == -1) */
    MI_A64_FMOV_G2F,    /* fmov s/d, w/x */
    MI_A64_FMOV_F2G,    /* fmov w/x, s/d */
    MI_A64_FADD,        /* fadd s/d */
    MI_A64_FSUB,        /* fsub s/d */
    MI_A64_FMUL,        /* fmul s/d */
    MI_A64_FDIV,        /* fdiv s/d */
    MI_A64_FNEG,        /* fneg s/d */
    MI_A64_FABS,        /* fabs s/d */
    MI_A64_FSQRT,       /* fsqrt s/d */
    MI_A64_FMADD,       /* fmadd d, a, b, c */
    MI_A64_FMINNM,      /* fminnm d, a, b */
    MI_A64_FMAXNM,      /* fmaxnm d, a, b */
    MI_A64_FRINTM,      /* frintm d, a (floor) */
    MI_A64_FRINTP,      /* frintp d, a (ceil) */
    MI_A64_FRINTZ,      /* frintz d, a (trunc) */
    MI_A64_FRINTA,      /* frinta d, a (round ties away) */
    MI_A64_FCMP,        /* fcmp sn/dn, sm/dm */
    MI_A64_FCSEL,       /* fcsel sd/dd, sn/dn, sm/dm, cond */
    MI_A64_FCVT,        /* fcvt d->s (width=4) or s->d (width=8) */
    MI_A64_SCVTF,       /* scvtf dst_fp, src_gp (aux=src_width) */
    MI_A64_UCVTF,       /* ucvtf dst_fp, src_gp (aux=src_width) */
    MI_A64_FCVTZS,      /* fcvtzs dst_gp, src_fp (aux=src_fp_width) */
    MI_A64_FCVTZU,      /* fcvtzu dst_gp, src_fp (aux=src_fp_width) */

    /* ARM64 NEON SIMD */
    MI_A64_VADD,        /* add vd.arr, vn.arr, vm.arr */
    MI_A64_VSUB,        /* sub vd.arr, vn.arr, vm.arr */
    MI_A64_VMUL,        /* mul vd.arr, vn.arr, vm.arr */
    MI_A64_VAND,        /* and vd.16b, vn.16b, vm.16b */
    MI_A64_VORR,        /* orr vd.16b, vn.16b, vm.16b */
    MI_A64_VEOR,        /* eor vd.16b, vn.16b, vm.16b */
    MI_A64_VMVN,        /* not vd.16b, vn.16b */
    MI_A64_VBIT,        /* bit vd.16b, vn.16b, vm.16b (in-place on vd = fv, vn = tv, vm = mask) */
    MI_A64_VFADD,       /* fadd vd.arr, vn.arr, vm.arr */
    MI_A64_VFSUB,       /* fsub vd.arr, vn.arr, vm.arr */
    MI_A64_VFMUL,       /* fmul vd.arr, vn.arr, vm.arr */
    MI_A64_VFMLA,       /* fmla vd.arr, vn.arr, vm.arr (in-place accumulator: vd += vn * vm) */
    MI_A64_VFDIV,       /* fdiv vd.arr, vn.arr, vm.arr */
    MI_A64_VFNEG,       /* fneg vd.arr, vn.arr */
    MI_A64_VFABS,       /* fabs vd.arr, vn.arr */
    MI_A64_VCMEQ,       /* cmeq vd.arr, vn.arr, vm.arr */
    MI_A64_VCMGT,       /* cmgt vd.arr, vn.arr, vm.arr */
    MI_A64_VCMGE,       /* cmge vd.arr, vn.arr, vm.arr */
    MI_A64_VCMHI,       /* cmhi vd.arr, vn.arr, vm.arr */
    MI_A64_VCMHS,       /* cmhs vd.arr, vn.arr, vm.arr */
    MI_A64_VFCMEQ,      /* fcmeq vd.arr, vn.arr, vm.arr */
    MI_A64_VFCMGT,      /* fcmgt vd.arr, vn.arr, vm.arr */
    MI_A64_VFCMGE,      /* fcmge vd.arr, vn.arr, vm.arr */
    MI_A64_VDUP_GP,     /* dup vd.arr, wn/xn */
    MI_A64_VDUP_LANE,   /* dup vd.arr, vn.elem[0] */
    MI_A64_VUMOV,       /* umov wd/xd, vn.elem[lane] */
    MI_A64_VFMOV_LANE,  /* dup/mov s/d dst, vn.elem[lane] */
    MI_A64_VINS_GP,     /* ins vd.elem[lane], wn/xn (read-modify-write vd) */
    MI_A64_VINS_LANE,   /* ins vd.elem[dst_lane], vn.elem[src_lane] */
    MI_A64_VSHL_S,      /* sshl vd.arr, vn.arr, vm.arr */
    MI_A64_VSHL_U,      /* ushl vd.arr, vn.arr, vm.arr */
    MI_A64_VSHL_IMM,    /* shl vd.arr, vn.arr, #imm */
    MI_A64_VSHR_U_IMM,  /* ushr vd.arr, vn.arr, #imm */
    MI_A64_VSHR_S_IMM,  /* sshr vd.arr, vn.arr, #imm */
    MI_A64_VNEG,        /* neg vd.arr, vn.arr */
    MI_A64_VABS,        /* abs vd.arr, vn.arr */
    MI_A64_VUABDL,      /* uabdl vd.8h, vn.8b, vm.8b */
    MI_A64_VUABAL,      /* uabal vd.8h, vn.8b, vm.8b (in-place accumulator: vd += |vn - vm|) */
    MI_A64_VCNT,        /* cnt vd.8b, vn.8b */
    MI_A64_VADDV,       /* addv bd, vn.8b */
    MI_A64_VSCVTF,      /* scvtf vd.arr, vn.arr */
    MI_A64_VUCVTF,      /* ucvtf vd.arr, vn.arr */
    MI_A64_VFCVTZS,     /* fcvtzs vd.arr, vn.arr */
    MI_A64_VFCVTZU,     /* fcvtzu vd.arr, vn.arr */
    MI_A64_VMLA,        /* mla (aux_id=0) / mls (aux_id=1) vd.arr, vn.arr, vm.arr (defuse vd) */
    MI_A64_VSMULL,      /* smull vd.wide, vn.narrow, vm.narrow (arr = wide dst arr) */
    MI_A64_VUMULL,      /* umull vd.wide, vn.narrow, vm.narrow (arr = wide dst arr) */
    MI_A64_VSMLAL,      /* smlal (aux_id=0) / smlsl (aux_id=1) vd.wide, vn.narrow, vm.narrow (defuse vd) */
    MI_A64_VUMLAL,      /* umlal (aux_id=0) / umlsl (aux_id=1) vd.wide, vn.narrow, vm.narrow (defuse vd) */
    MI_A64_VUQSUB,      /* uqsub vd.arr, vn.arr, vm.arr */
    MI_A64_VSMIN,       /* smin vd.arr, vn.arr, vm.arr */
    MI_A64_VSMAX,       /* smax vd.arr, vn.arr, vm.arr */
    MI_A64_VUMIN,       /* umin vd.arr, vn.arr, vm.arr */
    MI_A64_VUMAX,       /* umax vd.arr, vn.arr, vm.arr */
    MI_A64_VREV64,      /* rev64 vd.arr, vn.arr */
    MI_A64_VEXT,        /* ext vd.16b, vn.16b, vm.16b, #imm (aux_width=imm) */

    /* ARM64 Control Flow */
    MI_A64_B,           /* b target_block */
    MI_A64_BCOND,       /* b.<cond> target_block */
    MI_A64_CBZ,         /* cbz rn, target_block */
    MI_A64_CBNZ,        /* cbnz rn, target_block */
    MI_A64_TBZ,         /* tbz rn, #bit, target_block */
    MI_A64_TBNZ,        /* tbnz rn, #bit, target_block */
    MI_A64_BL,          /* bl symbol (call clobbers!) */
    MI_A64_BLR,         /* blr rn (call clobbers!) */
    MI_A64_SWITCH_TBL,  /* PC-relative jump table dispatch (val, jtable_id, default_blk) */
    MI_A64_RET,         /* ret (epilogue marker before frame pass) */
    MI_A64_TAIL_B,      /* b symbol (tail-call epilogue marker before frame pass) */
    MI_A64_TAIL_BR,     /* br x17 (indirect tail-call epilogue marker before frame pass) */
    MI_A64_UDF,         /* udf #0 (deterministic SIGILL / exit 132 trap) */

    /* x86-64 Data Movement, Memory & Addressing */
    MI_X64_MOV_RR,      /* mov dst, src (32 or 64) */
    MI_X64_MOV_RI,      /* mov dst, imm64 (32 or 64) */
    MI_X64_MOVSX,       /* movsx/movsxd dst, src (aux_width = 1, 2, or 4 -> width 4 or 8) */
    MI_X64_MOVZX,       /* movzx dst, src (aux_width = 1 or 2 -> width 4) */
    MI_X64_MOV_RM,      /* mov/movzx/movsx dst, [base + disp] */
    MI_X64_MOV_RM_IDX,  /* mov/movzx/movsx dst, [base + idx*scale + disp] */
    MI_X64_MOV_MR,      /* mov [base + disp], src */
    MI_X64_MOV_MR_IDX,  /* mov [base + idx*scale + disp], src */
    MI_X64_MOVBE_RM,    /* movbe dst, [base + disp] (width 2/4/8; width=2 also movzx to 32) */
    MI_X64_MOVBE_RM_IDX,/* movbe dst, [base + idx*scale + disp] (width 2/4/8) */
    MI_X64_MOVBE_MR,    /* movbe [base + disp], src (width 2/4/8) */
    MI_X64_MOVBE_MR_IDX,/* movbe [base + idx*scale + disp], src (width 2/4/8) */
    MI_X64_MOV_MI,      /* mov [base + disp], imm32 */
    MI_X64_MOV_MI_IDX,  /* mov [base + idx*scale + disp], imm32 */
    MI_X64_LEA,         /* lea dst, [base + disp] */
    MI_X64_LEA_IDX,     /* lea dst, [base + idx*scale + disp] (or [idx*scale + disp] when op_count==3) */
    MI_X64_PUSH,        /* push reg */
    MI_X64_POP,         /* pop reg */
    MI_X64_MOV_RSP,     /* mov dst, rsp (aux_id=0) or mov rsp, src (aux_id=1) */
    MI_X64_SYM_ADDR,    /* PIC RIP-relative lea or GOT load */
    MI_X64_TLS_ADDR,    /* Mach-O @TLVP thunk call (returns rax) or Linux fs:[0]+@TPOFF */

    /* x86-64 Integer ALU (2-address: ops[0] is defuse) */
    MI_X64_ADD_RR,
    MI_X64_ADD_RI,
    MI_X64_SUB_RR,
    MI_X64_SUB_RI,
    MI_X64_ADC_RR,
    MI_X64_ADC_RI,
    MI_X64_SBB_RR,
    MI_X64_SBB_RI,
    MI_X64_SHRD_RI,     /* shrd dst(defuse lo), src(hi), #imm8 */
    MI_X64_SHLD_RI,     /* shld dst(defuse hi), src(lo), #imm8 */
    MI_X64_IMUL_RR,     /* imul dst, src (2-address) */
    MI_X64_IMUL_RRI,    /* imul dst, src, imm32 (3-address) */
    MI_X64_MUL_1,       /* mul src (rdx:rax = rax * src, unsigned) */
    MI_X64_IMUL_1,      /* imul src (rdx:rax = rax * src, signed) */
    MI_X64_CQO,         /* cdq (width=4) / cqo (width=8) */
    MI_X64_IDIV,        /* idiv src (rdx:rax / src -> rax=q, rdx=r) */
    MI_X64_DIV,         /* div src (rdx:rax / src -> rax=q, rdx=r) */
    MI_X64_AND_RR,
    MI_X64_AND_RI,
    MI_X64_OR_RR,
    MI_X64_OR_RI,
    MI_X64_XOR_RR,
    MI_X64_XOR_RI,
    MI_X64_NEG,
    MI_X64_NOT,
    MI_X64_SHL_RI,
    MI_X64_SHR_RI,
    MI_X64_SAR_RI,
    MI_X64_ROL_RI,
    MI_X64_ROR_RI,
    MI_X64_SHL_CL,
    MI_X64_SHR_CL,
    MI_X64_SAR_CL,
    MI_X64_ROL_CL,
    MI_X64_ROR_CL,
    MI_X64_BSR,
    MI_X64_BSF,
    MI_X64_POPCNT,      /* popcnt dst, src (width 4 or 8) */
    MI_X64_LZCNT,       /* lzcnt dst, src (width 4 or 8) */
    MI_X64_TZCNT,       /* tzcnt dst, src (width 4 or 8) */
    MI_X64_BSWAP,
    /* x86-64 BMI1 (3-operand / single-instruction bit manipulation) */
    MI_X64_ANDN,        /* andn dst, src1, src2 -> dst = ~src1 & src2 (width 4 or 8) */
    MI_X64_BLSR,        /* blsr dst, src -> dst = src & (src - 1) (width 4 or 8) */
    MI_X64_BLSI,        /* blsi dst, src -> dst = src & -src (width 4 or 8) */
    /* x86-64 BMI2 (3-operand / flagless) */
    MI_X64_SHLX,        /* shlx dst, src, cnt (width 4 or 8) */
    MI_X64_SHRX,        /* shrx dst, src, cnt (width 4 or 8) */
    MI_X64_SARX,        /* sarx dst, src, cnt (width 4 or 8) */
    MI_X64_RORX,        /* rorx dst, src, imm8 (width 4 or 8) */
    MI_X64_MULX,        /* mulx dst_hi, dst_lo, src (implicit use rdx; width 4 or 8) */
    MI_X64_BZHI,        /* bzhi dst, src, idx (width 4 or 8) */
    MI_X64_CMP_RR,
    MI_X64_CMP_RI,
    MI_X64_CMP_RM,      /* aux_id=0: cmp reg, [base+disp]; aux_id=1: cmp [base+disp], reg */
    MI_X64_CMP_RM_IDX,  /* aux_id=0/1 with [base + idx*scale + disp] */
    MI_X64_CMP_MI,      /* cmp <qual> [base+disp], imm32 */
    MI_X64_CMP_MI_IDX,  /* cmp <qual> [base + idx*scale + disp], imm32 */
    MI_X64_ALU_RM,      /* aux_id=ADD/SUB/AND/OR/XOR/IMUL_RR: op dst, [base+disp] */
    MI_X64_ALU_RM_IDX,  /* aux_id=ALU op: op dst, [base + idx*scale + disp] */
    MI_X64_ALU_MI,      /* aux_id=ADD/SUB/AND/OR/XOR_RI: op <qual> [base+disp], imm32 */
    MI_X64_TEST_RR,
    MI_X64_TEST_RI,
    MI_X64_TEST_MI,     /* test <qual> [base+disp], imm */
    MI_X64_TEST_MI_IDX, /* test <qual> [base + idx*scale + disp], imm */
    MI_X64_BT_RR,       /* bt bit_base(r32/64), bit_idx(r32/64) -> sets CF */
    MI_X64_SETCC,       /* set<cc> dst8; movzx dst32, dst8 */
    MI_X64_CMOVCC,      /* cmov<cc> dst, src */

    /* x86-64 Atomics & Fences */
    MI_X64_MFENCE,
    MI_X64_ATOMIC_RMW,  /* xchg / lock xadd / lock cmpxchg loop */
    MI_X64_ATOMIC_CAS,  /* lock cmpxchg [ptr], des + sete dst_ok (rax=exp/old) */

    /* x86-64 SSE2 Scalar Floating-Point & Conversions */
    MI_X64_MOVX_RR,     /* movaps dst, src */
    MI_X64_MOVX_RM,     /* movss/movsd/movups dst, [base + disp] */
    MI_X64_MOVX_RM_IDX, /* movss/movsd/movups dst, [base + idx*scale + disp] */
    MI_X64_MOVX_MR,     /* movss/movsd/movups [base + disp], src */
    MI_X64_MOVX_MR_IDX, /* movss/movsd/movups [base + idx*scale + disp], src */
    MI_X64_MOVX_RI,     /* xorps (0) or RIP-relative .rodata movss/movsd dst, [rip+LFP] */
    MI_X64_FP_RM,       /* aux_id=ADD/SUB/MUL/DIV/UCOMI[SS/SD]: op xmm, [base+disp] */
    MI_X64_FP_RM_IDX,   /* aux_id=FP op: op xmm, [base + idx*scale + disp] */
    MI_X64_ANDPS,       /* andps xmm, xmm (FP domain) */
    MI_X64_XORPS,       /* xorps xmm, xmm (FP domain; 1-op = zero idiom) */
    MI_X64_MOV_G2X,     /* movd/movq xmm, gp */
    MI_X64_MOV_X2G,     /* movd/movq gp, xmm */
    MI_X64_ADDSS,
    MI_X64_ADDSD,
    MI_X64_SUBSS,
    MI_X64_SUBSD,
    MI_X64_MULSS,
    MI_X64_MULSD,
    MI_X64_DIVSS,
    MI_X64_DIVSD,
    MI_X64_SQRTSS,
    MI_X64_SQRTSD,
    MI_X64_ROUNDSS,     /* [v]roundss dst, [src,] src, imm8 (aux_width=imm8: 9=floor, 10=ceil, 11=trunc) */
    MI_X64_ROUNDSD,     /* [v]roundsd dst, [src,] src, imm8 (aux_width=imm8: 9=floor, 10=ceil, 11=trunc) */
    MI_X64_UCOMISS,
    MI_X64_UCOMISD,
    MI_X64_CVTSS2SD,
    MI_X64_CVTSD2SS,
    MI_X64_CVTSI2SS,
    MI_X64_CVTSI2SD,
    MI_X64_CVTTSS2SI,
    MI_X64_CVTTSD2SI,

    /* x86-64 SSE2 Vector Ops (2-address: ops[0] is defuse except pshufd/cvt) */
    MI_X64_PADDB,
    MI_X64_PADDW,
    MI_X64_PADDD,
    MI_X64_PADDQ,
    MI_X64_PSUBB,
    MI_X64_PSUBW,
    MI_X64_PSUBD,
    MI_X64_PSUBQ,
    MI_X64_PSUBUSB,     /* [v]psubusb dst, src (width=16/32/64) */
    MI_X64_PSUBUSW,     /* [v]psubusw dst, src (width=16/32/64) */
    MI_X64_PMULLW,
    MI_X64_PMULHW,      /* [v]pmulhw dst, src (width=16/32/64) */
    MI_X64_PMULHUW,     /* [v]pmulhuw dst, src (width=16/32/64) */
    MI_X64_PMADDWD,     /* [v]pmaddwd dst, src (width=16/32/64) */
    MI_X64_VPMULLD,
    MI_X64_VPMULLQ,     /* vpmullq zmm, zmm, zmm (AVX-512DQ) */
    MI_X64_VPOPCNT,     /* vpopcnt{d,q} dst, src (width 16/32/64, aux_width=4 or 8; AVX-512VPOPCNTDQ) */
    MI_X64_VPBROADCAST,
    MI_X64_VFMADD213,       /* vfm{add,sub,nmadd,nsub}{213,231,132}{ss,sd,ps,pd} dst, src1, src2 (aux_id=(form<<2)|sign) */
    MI_X64_VFMADD213_RM,    /* FMA3 with [base+disp] or [rip+sym+disp] or MOP_SLOT (aux_id=(form<<2)|sign) */
    MI_X64_VFMADD213_RM_IDX,/* FMA3 with [base+idx*scale+disp] (aux_width=eb, aux_lane2=scale, aux_id=(form<<2)|sign) */
    MI_X64_VPSLLV,      /* vpsllv{d,q} dst, src, cnt (width=16/32/64, aux_width=4/8) */
    MI_X64_VPSRLV,      /* vpsrlv{d,q} dst, src, cnt (width=16/32/64, aux_width=4/8) */
    MI_X64_VPSRAV,      /* vpsrav{d,q} dst, src, cnt (width=16/32/64, aux_width=4/8) */
    MI_X64_PAND,
    MI_X64_POR,
    MI_X64_PXOR,
    MI_X64_PANDN,
    MI_X64_ADDPS,
    MI_X64_ADDPD,
    MI_X64_SUBPS,
    MI_X64_SUBPD,
    MI_X64_MULPS,
    MI_X64_MULPD,
    MI_X64_DIVPS,
    MI_X64_DIVPD,
    MI_X64_PCMPEQB,
    MI_X64_PCMPEQW,
    MI_X64_PCMPEQD,
    MI_X64_PCMPEQQ,     /* vpcmpeqq ymm, ymm, ymm (AVX2) */
    MI_X64_PCMPGTB,
    MI_X64_PCMPGTW,
    MI_X64_PCMPGTD,
    MI_X64_PCMPGTQ,     /* vpcmpgtq ymm, ymm, ymm (AVX2) */
    MI_X64_CMPPS,
    MI_X64_CMPPD,
    MI_X64_VPCMP_MASK,  /* AVX-512 compare to k1 + vpmovm2{b,w,d,q} zmm, k1 (aux_id=kind, aux_width=pred) */
    MI_X64_PSHUFD,
    MI_X64_SHUFPS,      /* [v]shufps dst, src, imm8 (aux_width=imm8, width=16/32) */
    MI_X64_UNPCKLPS,    /* [v]unpcklps dst, src */
    MI_X64_UNPCKHPS,    /* [v]unpckhps dst, src */
    MI_X64_VPSHUFLW,    /* [v]pshuflw dst, src, imm8 (width=16/32/64, aux_width=imm8) */
    MI_X64_VPSHUFHW,    /* [v]pshufhw dst, src, imm8 (width=16/32/64, aux_width=imm8) */
    MI_X64_VPMOVX,      /* vpmov{zx,sx}{bw,wd,dq,bd,wq,bq} dst, src (width=16/32/64, aux_id=0..11) */
    MI_X64_VPMOV_TRUNC, /* AVX-512 vpmov{wb,dw,qd,db,qw,qb} dst, src (width=64, aux_id=0..5) */
    MI_X64_PACKSSWB,    /* [v]packsswb dst, src (width=16/32/64) */
    MI_X64_PACKSSDW,    /* [v]packssdw dst, src (width=16/32/64) */
    MI_X64_VPERM2I128,  /* vperm2i128 ymm, ymm, ymm, imm8 (aux_width=imm8) */
    MI_X64_VPERMQ,      /* vpermq {ymm,zmm}, {ymm,zmm}, imm8 (aux_width=imm8) */
    MI_X64_VSHUFI64X2,  /* vshufi64x2 zmm, zmm, zmm, imm8 (aux_width=imm8) */
    MI_X64_PUNPCKLBW,
    MI_X64_PUNPCKLWD,
    MI_X64_PUNPCKHWD,   /* [v]punpckhwd dst, src (width=16/32/64) */
    MI_X64_PUNPCKLDQ,
    MI_X64_PUNPCKLQDQ,
    MI_X64_PUNPCKHQDQ,
    MI_X64_CVTDQ2PS,
    MI_X64_CVTTPS2DQ,
    MI_X64_PMAXUB,      /* [v]pmaxub dst, src (width=16/32/64) */
    MI_X64_PMINUB,      /* [v]pminub dst, src (width=16/32/64) */
    MI_X64_PMAXUW,      /* [v]pmaxuw dst, src (width=16/32/64; SSE4.1/AVX2) */
    MI_X64_PMINUW,      /* [v]pminuw dst, src (width=16/32/64; SSE4.1/AVX2) */
    MI_X64_PMAXUD,      /* [v]pmaxud dst, src (width=16/32/64; SSE4.1/AVX2) */
    MI_X64_PMINUD,      /* [v]pminud dst, src (width=16/32/64; SSE4.1/AVX2) */
    MI_X64_PMINSB,      /* [v]pminsb dst, src (width=16/32/64; SSE4.1/AVX2/AVX-512BW) */
    MI_X64_PMAXSB,      /* [v]pmaxsb dst, src (width=16/32/64; SSE4.1/AVX2/AVX-512BW) */
    MI_X64_PMINSW,      /* [v]pminsw dst, src (width=16/32/64; SSE2/AVX2/AVX-512BW) */
    MI_X64_PMAXSW,      /* [v]pmaxsw dst, src (width=16/32/64; SSE2/AVX2/AVX-512BW) */
    MI_X64_PMINSD,      /* [v]pminsd dst, src (width=16/32/64; SSE4.1/AVX2/AVX-512F) */
    MI_X64_PMAXSD,      /* [v]pmaxsd dst, src (width=16/32/64; SSE4.1/AVX2/AVX-512F) */
    MI_X64_MINPS,       /* [v]minps dst, src (width=16/32/64; SSE/AVX/AVX-512F) */
    MI_X64_MAXPS,       /* [v]maxps dst, src (width=16/32/64; SSE/AVX/AVX-512F) */
    MI_X64_MINPD,       /* [v]minpd dst, src (width=16/32/64; SSE2/AVX/AVX-512F) */
    MI_X64_MAXPD,       /* [v]maxpd dst, src (width=16/32/64; SSE2/AVX/AVX-512F) */
    MI_X64_PBLENDVB,    /* vpblendvb dst, fv, tv, mask (width=16/32; VEX AVX/AVX2) */
    MI_X64_VEXTRACTI128,/* vextracti128 xmm, ymm, imm8 (aux_width=imm8) */
    MI_X64_VINSERTI128, /* vinserti128 ymm, ymm, xmm, imm8 (aux_width=imm8) */
    MI_X64_VPINSR,      /* vpinsr{b,w,d,q} xmm, xmm, gp, imm8 (aux_width=imm8, aux_lane2=1/2/4/8) */
    MI_X64_VPBLENDD,    /* vpblendd dst, src1, src2, imm8 (width=16/32, aux_width=imm8) */
    MI_X64_PSLLW_I,     /* [v]psllw dst, imm8 (aux_width=imm8, width=16/32/64) */
    MI_X64_PSLLD_I,     /* [v]pslld dst, imm8 (aux_width=imm8, width=16/32/64) */
    MI_X64_PSLLQ_I,     /* [v]psllq dst, imm8 (aux_width=imm8, width=16/32/64) */
    MI_X64_PSRLW_I,     /* [v]psrlw dst, imm8 (aux_width=imm8, width=16/32/64) */
    MI_X64_PSRLD_I,     /* [v]psrld dst, imm8 (aux_width=imm8, width=16/32/64) */
    MI_X64_PSRLQ_I,     /* [v]psrlq dst, imm8 (aux_width=imm8, width=16/32/64) */
    MI_X64_PSRAW_I,     /* [v]psraw dst, imm8 (aux_width=imm8, width=16/32/64) */
    MI_X64_PSRAD_I,     /* [v]psrad dst, imm8 (aux_width=imm8, width=16/32/64) */
    MI_X64_VZEROUPPER,  /* vzeroupper (clears upper YMM/ZMM bits before SSE/ABI transitions) */

    /* x86-64 Control Flow */
    MI_X64_JMP,
    MI_X64_JCC,
    MI_X64_CALL,
    MI_X64_CALL_IND,
    MI_X64_SWITCH_TBL,
    MI_X64_RET,
    MI_X64_TAIL_JMP,
    MI_X64_TAIL_JMP_IND,
    MI_X64_UD2,

    /* RISC-V 32-bit (RV32IMAFD) Data Movement, Memory & Addressing */
    MI_RV32_LI,             /* li dst, imm32 */
    MI_RV32_MV,             /* mv dst, src */
    MI_RV32_SYM_ADDR,       /* lla/la dst, sym */
    MI_RV32_TLS_ADDR,       /* TLS address materialization */
    MI_RV32_LD,             /* lb/lbu/lh/lhu/lw dst, imm12(base) (width 1/2/4, is_signed) */
    MI_RV32_ST,             /* sb/sh/sw src, imm12(base) (width 1/2/4) */
    MI_RV32_FLD,            /* flw/fld dst_fp, imm12(base) (width 4/8) */
    MI_RV32_FST,            /* fsw/fsd src_fp, imm12(base) (width 4/8) */
    MI_RV32_MOV_SP,         /* aux_id=0: mv dst, sp; aux_id=1: mv sp, src */

    /* RV32IM Integer ALU (3-address) */
    MI_RV32_ADD,
    MI_RV32_ADDI,
    MI_RV32_SUB,
    MI_RV32_MUL,
    MI_RV32_MULH,
    MI_RV32_MULHU,
    MI_RV32_DIV,
    MI_RV32_DIVU,
    MI_RV32_REM,
    MI_RV32_REMU,
    MI_RV32_AND,
    MI_RV32_ANDI,
    MI_RV32_OR,
    MI_RV32_ORI,
    MI_RV32_XOR,
    MI_RV32_XORI,
    MI_RV32_SLL,
    MI_RV32_SLLI,
    MI_RV32_SRL,
    MI_RV32_SRLI,
    MI_RV32_SRA,
    MI_RV32_SRAI,
    MI_RV32_SLT,
    MI_RV32_SLTI,
    MI_RV32_SLTU,
    MI_RV32_SLTIU,
    MI_RV32_SEQZ,
    MI_RV32_SNEZ,

    /* RV32A Atomics & Fences */
    MI_RV32_FENCE,
    MI_RV32_ATOMIC_RMW,     /* dst_old, ptr, val (width=1/2/4, aux_id=rmw_op, aux_id2=order) */
    MI_RV32_ATOMIC_CAS,     /* dst_old, dst_ok, ptr, exp, des (width=1/2/4, aux_id=succ, aux_id2=fail) */

    /* RV32FD Floating-Point */
    MI_RV32_FMV_RR,         /* fmv.s / fmv.d dst, src (width 4/8) */
    MI_RV32_FMV_W_X,        /* fmv.w.x dst_fp, src_gp */
    MI_RV32_FMV_X_W,        /* fmv.x.w dst_gp, src_fp */
    MI_RV32_LOAD_IMM_F64,   /* dst_fp, imm64 (const pool / fcvt.d.w zero) */
    MI_RV32_FADD,           /* fadd.s / fadd.d */
    MI_RV32_FSUB,           /* fsub.s / fsub.d */
    MI_RV32_FMUL,           /* fmul.s / fmul.d */
    MI_RV32_FDIV,           /* fdiv.s / fdiv.d */
    MI_RV32_FNEG,           /* fneg.s / fneg.d */
    MI_RV32_FABS,           /* fabs.s / fabs.d */
    MI_RV32_FSQRT,          /* fsqrt.s / fsqrt.d */
    MI_RV32_FEQ,            /* feq.s / feq.d dst_gp, f1, f2 */
    MI_RV32_FLT,            /* flt.s / flt.d dst_gp, f1, f2 */
    MI_RV32_FLE,            /* fle.s / fle.d dst_gp, f1, f2 */
    MI_RV32_FCVT_S_D,       /* fcvt.s.d dst_f32, src_f64 */
    MI_RV32_FCVT_D_S,       /* fcvt.d.s dst_f64, src_f32 */
    MI_RV32_FCVT_F_W,       /* fcvt.s.w / fcvt.d.w dst_fp, src_gp */
    MI_RV32_FCVT_F_WU,      /* fcvt.s.wu / fcvt.d.wu dst_fp, src_gp */
    MI_RV32_FCVT_W_F,       /* fcvt.w.s / fcvt.w.d dst_gp, src_fp, rtz */
    MI_RV32_FCVT_WU_F,      /* fcvt.wu.s / fcvt.wu.d dst_gp, src_fp, rtz */

    /* RV32 Control Flow */
    MI_RV32_J,              /* j target_blk */
    MI_RV32_BCC,            /* b<cond> rs1, rs2, target_blk */
    MI_RV32_CALL,           /* call sym */
    MI_RV32_CALL_IND,       /* jalr ra, 0(rs) */
    MI_RV32_SWITCH_TBL,     /* PC-relative jump table dispatch */
    MI_RV32_RET,            /* epilogue marker before frame pass */
    MI_RV32_UNIMP,          /* unimp (deterministic trap) */

    /* PowerPC 32-bit (SysV SVR4 Big-Endian) Data Movement, Memory & Addressing */
    MI_PPC_LI,              /* li/lis+ori dst, imm32 */
    MI_PPC_MR,              /* mr dst, src */
    MI_PPC_SYM_ADDR,        /* lis dst, sym@ha; addi dst, dst, sym@l */
    MI_PPC_TLS_ADDR,        /* addis dst, 2, sym@tprel@ha; addi dst, dst, sym@tprel@l */
    MI_PPC_LD,              /* lbz(+extsb)/lhz/lha/lwz dst, disp16(base) */
    MI_PPC_ST,              /* stb/sth/stw src, disp16(base) */
    MI_PPC_STWU,            /* stwu 1, disp16(1) */
    MI_PPC_FLD,             /* lfs/lfd dst_fp, disp16(base) */
    MI_PPC_FST,             /* stfs/stfd src_fp, disp16(base) */
    MI_PPC_MOV_SP,          /* aux_id=0: mr dst, 1; aux_id=1: mr 1, src */
    MI_PPC_MFLR,            /* mflr dst */
    MI_PPC_MTLR,            /* mtlr src */

    /* PPC32 Integer ALU */
    MI_PPC_ADD,
    MI_PPC_ADDI,
    MI_PPC_SUB,             /* sub dst, lhs, rhs (subf dst, rhs, lhs) */
    MI_PPC_NEG,             /* neg dst, src */
    MI_PPC_MULLW,
    MI_PPC_MULLI,           /* mulli dst, lhs, simm16 */
    MI_PPC_MULHW,
    MI_PPC_MULHWU,
    MI_PPC_DIVW,
    MI_PPC_DIVWU,
    MI_PPC_AND,
    MI_PPC_ANDI,            /* andi. dst, src, uimm16 */
    MI_PPC_OR,
    MI_PPC_ORI,             /* ori dst, src, uimm16 */
    MI_PPC_XOR,
    MI_PPC_XORI,            /* xori dst, src, uimm16 */
    MI_PPC_NOR,             /* nor dst, lhs, rhs */
    MI_PPC_SLW,
    MI_PPC_SLWI,
    MI_PPC_SRW,
    MI_PPC_SRWI,
    MI_PPC_SRAW,
    MI_PPC_SRAWI,
    MI_PPC_EXTSB,
    MI_PPC_EXTSH,
    MI_PPC_CMPW,
    MI_PPC_CMPWI,
    MI_PPC_CMPLW,
    MI_PPC_CMPLWI,
    MI_PPC_CROR,            /* cror bt, ba, bb (aux_id = (bt<<16)|(ba<<8)|bb) */
    MI_PPC_SETCC,           /* extract CR0 bit into 0/1 in dst_gp */
    MI_PPC_ISEL,            /* isel dst, tv, fv, crbit (POWER8; aux_id = crbit 0..3) */

    /* PPC32 Atomics & Fences */
    MI_PPC_SYNC,
    MI_PPC_ATOMIC_RMW,      /* dst_old, ptr, val (width=1/2/4, aux_id=rmw_op) */
    MI_PPC_ATOMIC_CAS,      /* dst_old, dst_ok, ptr, exp, des (width=1/2/4) */

    /* PPC32 Floating-Point */
    MI_PPC_FMR,
    MI_PPC_LOAD_IMM_FP,     /* dst_fp, imm (width=4/8 via .rodata pool) */
    MI_PPC_FADD,
    MI_PPC_FSUB,
    MI_PPC_FMUL,
    MI_PPC_FDIV,
    MI_PPC_FNEG,
    MI_PPC_FABS,
    MI_PPC_FSQRT,
    MI_PPC_FRSP,
    MI_PPC_FCMPU,
    MI_PPC_FCTIWZ,

    /* PPC32 Control Flow */
    MI_PPC_B,
    MI_PPC_BC,
    MI_PPC_CALL,            /* bl sym (aux_id=1 emits creqv 6,6,6) */
    MI_PPC_CALL_IND,        /* mtctr rs; bctrl (aux_id=1 emits creqv 6,6,6) */
    MI_PPC_SWITCH_TBL,      /* jump table dispatch */
    MI_PPC_RET,             /* blr (epilogue marker before frame pass) */
    MI_PPC_TRAP,            /* trap (tw 31,0,0) */

    /* AVR 16-bit Register-Pair Data Movement, Memory & Stack */
    MI_AVR_LI,              /* dst = imm16 */
    MI_AVR_MOV,             /* dst = src (movw) */
    MI_AVR_SYM_ADDR,        /* dst = data lo8/hi8 or func pm_lo8/pm_hi8 */
    MI_AVR_LD,              /* dst = *(T*)(base + disp) (width=1/2, is_signed) */
    MI_AVR_ST,              /* *(T*)(base + disp) = src (width=1/2) */
    MI_AVR_LD_IDX,          /* dst = *(T*)(base + idx) (PIC24 MOV [Wb+Ws], Wd; width=1/2, is_signed) */
    MI_AVR_ST_IDX,          /* *(T*)(base + idx) = src (PIC24 MOV Ws, [Wb+Wi]; width=1/2) */
    MI_AVR_PUSH,            /* push lo; push hi */
    MI_AVR_POP,             /* pop hi; pop lo */
    MI_AVR_IN_SP,           /* dst = SP (SPL/SPH) */
    MI_AVR_OUT_SP,          /* SP = src (interrupt-safe SREG/cli) */
    MI_AVR_ADJ_SP,          /* SP += signed imm16 (interrupt-safe) */

    /* AVR Integer ALU (16-bit pairs, width 1 or 2) */
    MI_AVR_ADD,
    MI_AVR_ADDI,
    MI_AVR_SUB,
    MI_AVR_MUL,             /* 8x8->8 or 16x16->16 low product (restores r1=0) */
    MI_AVR_MUL_WIDE,        /* 16x16->32 (dst_lo, dst_hi, lhs, rhs; is_signed) */
    MI_AVR_UDIV,            /* STM8 hardware div/rem (dst, lhs, rhs; aux_id=0 quot, 1 rem; width=1|2) */
    MI_AVR_ADD32,           /* 32-bit chained add (dlo, dhi, alo, ahi, blo, bhi) */
    MI_AVR_AND,
    MI_AVR_ANDI,
    MI_AVR_OR,
    MI_AVR_ORI,
    MI_AVR_XOR,
    MI_AVR_XORI,
    MI_AVR_SHL,
    MI_AVR_SHLI,
    MI_AVR_SHR,
    MI_AVR_SHRI,
    MI_AVR_SAR,
    MI_AVR_SARI,
    MI_AVR_FSHR16I,         /* dst = (a >> k) | (b << (16-k)); ops: dst, b(hi), a(lo), imm_k(1..15) */
    MI_AVR_ADD_CY,          /* dst = h0 +- (ca <u cb ? 1 : 0); ops: dst, h0, ca, cb; is_signed=sub */
    MI_AVR_SEXT8,
    MI_AVR_ZEXT8,
    MI_AVR_BITOP,           /* PIC24 native bitops/rot (aux_id: 0=CLZ, 1=CTZ, 2=BSWAP, 3=POPCNT, 4=ROTL, 5=ROTR, 6=ROTLI, 7=ROTRI) */
    MI_AVR_CMP_SET,         /* dst = (lhs <cond> rhs) ? 1 : 0 (width=1/2) */
    MI_AVR_SELECT,          /* dst = (cond != 0) ? tv : fv */

    /* AVR Single-Core Interrupt-Masked Atomics */
    MI_AVR_ATOMIC_LD,       /* dst = atomic_load(ptr) (width=1/2) */
    MI_AVR_ATOMIC_ST,       /* atomic_store(val, ptr) (width=1/2) */
    MI_AVR_ATOMIC_RMW,      /* dst_old, ptr, val (width=1/2, aux_id=PirRmwOp) */
    MI_AVR_ATOMIC_CAS,      /* dst_old, dst_ok, ptr, exp, des (width=1/2) */

    /* AVR Control Flow */
    MI_AVR_JMP,             /* jmp target_blk */
    MI_AVR_BR_NZ,           /* if (reg != 0) jmp target_blk */
    MI_AVR_BR_Z,            /* if (reg == 0) jmp target_blk */
    MI_AVR_BR_CMP,          /* if (lhs <cond> rhs) jmp target_blk (width=1/2) */
    MI_AVR_CALL,            /* call sym */
    MI_AVR_ICALL,           /* movw Z, fn; icall */
    MI_AVR_SWITCH_TBL,      /* Flash jump table dispatch */
    MI_AVR_RET,             /* ret (epilogue marker before frame pass) */
    MI_AVR_TRAP,            /* call __pir_avr_trap (exits with code 132) */

    /* ARM Thumb-2 (ARMv7E-M + VFPv5-D16) Data Movement, Memory & Stack */
    MI_T2_LI,               /* dst = imm32 (mov/mvn/movw+movt) */
    MI_T2_MOV,              /* dst = src */
    MI_T2_SYM_ADDR,         /* dst = sym (+ offset) via movw :lower16: / movt :upper16: */
    MI_T2_LD,               /* dst = *(T*)(base + disp) (width=1/2/4, is_signed) */
    MI_T2_ST,               /* *(T*)(base + disp) = src (width=1/2/4) */
    MI_T2_LD_IDX,           /* dst = *(T*)(base + (idx << shift)) (width=1/2/4, is_signed) */
    MI_T2_ST_IDX,           /* *(T*)(base + (idx << shift)) = src (width=1/2/4) */
    MI_T2_PUSH,             /* push.w {regmask} */
    MI_T2_POP,              /* pop.w  {regmask} */
    MI_T2_VPUSH,            /* vpush  {d_first .. d_first+cnt-1} */
    MI_T2_VPOP,             /* vpop   {d_first .. d_first+cnt-1} */
    MI_T2_ADJ_SP,           /* sp += signed imm32 */

    /* ARM Thumb-2 Integer ALU & Bitops */
    MI_T2_ADD,
    MI_T2_ADDI,
    MI_T2_SUB,
    MI_T2_NEG,              /* dst = -src (rsbs / rsb #0) */
    MI_T2_MUL,
    MI_T2_MLA,              /* dst = a * b + acc (Thumb-2 / ARM32) */
    MI_T2_MLS,              /* dst = acc - a * b (Thumb-2 / ARM32) */
    MI_T2_MUL_WIDE,         /* dst_lo, dst_hi, lhs, rhs (is_signed: smull/umull) */
    MI_T2_DIV,              /* dst, lhs, rhs (is_signed: sdiv/udiv) */
    MI_T2_AND,
    MI_T2_ANDI,
    MI_T2_OR,
    MI_T2_ORI,
    MI_T2_XOR,
    MI_T2_XORI,
    MI_T2_SHL,
    MI_T2_SHLI,
    MI_T2_LSR,
    MI_T2_LSRI,
    MI_T2_ASR,
    MI_T2_ASRI,
    MI_T2_EXT,              /* sxtb/uxtb/sxth/uxth (width=1/2, is_signed) */
    MI_T2_BITOP,            /* aux_id: 0=clz, 1=ctz, 2=bswap, 3=bitrev, 4=ctpop */
    MI_T2_CMP_SET,          /* dst = (lhs <cond> rhs) ? 1 : 0 via IT predication */
    MI_T2_CMPI_SET,         /* dst = (lhs <cond> imm32) ? 1 : 0 via cmp/cmn + IT */
    MI_T2_SELECT,           /* dst = (cond != 0) ? tv : fv via ITE */
    MI_T2_CMP_SELECT,       /* dst = (lhs <cond> rhs/imm) ? tv : fv (aux_id=MCond, <=3 GP uses) */

    /* ARM Thumb-2 VFPv5-D16 Floating-Point */
    MI_T2_VLD,              /* vldr.32 / vldr.64 */
    MI_T2_VST,              /* vstr.32 / vstr.64 */
    MI_T2_VMOV_F,           /* vmov.f32 / vmov.f64 */
    MI_T2_LOAD_IMM_FP,      /* materialize f32/f64 imm64 bits into d-reg */
    MI_T2_VMOV_G2S,         /* vmov s(2d), r */
    MI_T2_VMOV_S2G,         /* vmov r, s(2d) */
    MI_T2_VMOV_G2D,         /* vmov d, rlo, rhi */
    MI_T2_VMOV_D2G,         /* vmov rlo, rhi, d */
    MI_T2_PACK_S2,          /* pack lo=s(2*a), hi=s(2*b) into d-reg s(2*d), s(2*d+1) */
    MI_T2_UNPACK_S,         /* extract s(2*src + aux_width) into s(2*dst) */
    MI_T2_FADD,
    MI_T2_FSUB,
    MI_T2_FMUL,
    MI_T2_FMADD,            /* dst(defuse acc), a, b (aux_id: 0=fma a*b+acc, 1=fms -a*b+acc, 2=fnma -a*b-acc, 3=fnms a*b-acc) */
    MI_T2_FDIV,
    MI_T2_FNEG,
    MI_T2_FABS,
    MI_T2_FSQRT,
    MI_T2_FCVT_F2F,         /* width=4->8 (vcvt.f64.f32) or 8->4 (vcvt.f32.f64) */
    MI_T2_FCVT_I2F,         /* GP i32/u32 -> f32/f64 (is_signed, width=4/8) */
    MI_T2_FCVT_F2I,         /* f32/f64 -> GP i32/u32 (is_signed, width=4/8, aux_id=sat) */
    MI_T2_FCMP_SET,         /* vcmp + vmrs APSR_nzcv, FPSCR + IT (aux_id=unord_true) */
    MI_T2_FSELECT,          /* cmp cond, #0 + ite ne + vmovne/vmoveq */

    /* ARM Thumb-2 Hardware LL/SC Atomics */
    MI_T2_DMB,              /* dmb ish */
    MI_T2_ATOMIC_LD,        /* ldr* + dmb ish */
    MI_T2_ATOMIC_ST,        /* dmb ish + str* + dmb ish */
    MI_T2_ATOMIC_RMW,       /* ldrex+op+strex loop (width=1/2/4, aux_id=PirRmwOp) */
    MI_T2_ATOMIC_CAS,       /* ldrex+cmp+strex loop (width=1/2/4) */

    /* ARM Thumb-2 Control Flow */
    MI_T2_B,                /* b.w target_blk */
    MI_T2_BC,               /* cmp lhs, rhs; b<cc>.w target_blk */
    MI_T2_BCI,              /* cmp/cmn lhs, #imm; b<cc>.w target_blk */
    MI_T2_FBC,              /* vcmp lhs, rhs; vmrs; b<cc>.w target_blk */
    MI_T2_TST_BR,           /* tst lhs, rhs/#imm; beq/bne.w target_blk */
    MI_T2_BR_NZ,            /* cmp reg, #0; bne.w target_blk */
    MI_T2_BR_Z,             /* cmp reg, #0; beq.w target_blk */
    MI_T2_CALL,             /* bl sym */
    MI_T2_CALL_IND,         /* blx reg */
    MI_T2_SWITCH_TBL,       /* PC-relative jump table dispatch */
    MI_T2_RET,              /* epilogue marker before frame pass */
    MI_T2_TRAP,             /* bl __pir_t2_trap (exits with code 132) */

    /* Target-independent 128-bit Vector SIMD MIR opcodes (shared across PPC64 VSX,
     * s390x z13 VX, LoongArch64 LSX, RV64 RVV, and MIPS64 MSA).
     * All vector vregs use MREG_CLASS_FP with byte_size == 16u so width == 16u on
     * MI_COPY / MI_LOAD_SLOT / MI_STORE_SLOT unambiguously denotes a vector reg. */
    MI_VEC_LD,              /* dst_v, base_gp, imm_disp (width = 8|16, arr = MVecArr) */
    MI_VEC_ST,              /* src_v, base_gp, imm_disp (width = 8|16, arr = MVecArr) */
    MI_VEC_ZERO,            /* dst_v (width = 16) */
    MI_VEC_SPLAT,           /* dst_v, src_gp_or_fp (width = 16, arr, aux_id = is_fp_src) */
    MI_VEC_EXTRACT,         /* dst_gp_or_fp, src_v, imm_lane (width = 16, arr, is_signed, aux_id = is_fp_dst) */
    MI_VEC_INSERT,          /* dst_v, src_v, elem_gp_or_fp, imm_lane (width = 16, arr, aux_id = is_fp_src) */
    MI_VEC_SHUFFLE,         /* dst_v, va, vb, imm_lo8, imm_hi8 (width = 16, arr; 16 byte indices 0..31) */
    MI_VEC_ADD,             /* dst_v, lhs_v, rhs_v (arr) */
    MI_VEC_SUB,             /* dst_v, lhs_v, rhs_v (arr) */
    MI_VEC_MUL,             /* dst_v, lhs_v, rhs_v (arr) */
    MI_VEC_NEG,             /* dst_v, src_v (arr) */
    MI_VEC_AND,             /* dst_v, lhs_v, rhs_v (width = 16) */
    MI_VEC_OR,              /* dst_v, lhs_v, rhs_v (width = 16) */
    MI_VEC_XOR,             /* dst_v, lhs_v, rhs_v (width = 16) */
    MI_VEC_SHL,             /* dst_v, lhs_v, rhs_v (arr; masked mod elem_bits) */
    MI_VEC_SHR,             /* dst_v, lhs_v, rhs_v (arr; logical right shift, masked) */
    MI_VEC_SAR,             /* dst_v, lhs_v, rhs_v (arr; arithmetic right shift, masked) */
    MI_VEC_CMP,             /* dst_v, lhs_v, rhs_v, cond (arr; all-1s / all-0s per lane) */
    MI_VEC_SELECT,          /* dst_v, mask_v, tv_v, fv_v (arr; bit/lane select, mask is all-1s/0s) */
    MI_VEC_FADD,            /* dst_v, lhs_v, rhs_v (arr = 2S|4S|2D) */
    MI_VEC_FSUB,            /* dst_v, lhs_v, rhs_v (arr = 2S|4S|2D) */
    MI_VEC_FMUL,            /* dst_v, lhs_v, rhs_v (arr = 2S|4S|2D|8S|4D|16S|8D) */
    MI_VEC_FMA,             /* dst_v (defuse acc), a_v, b_v (dst = a * b + dst) */
    MI_VEC_WMACC,           /* dst_v (defuse acc wide), a_v (narrow), b_v (narrow), is_signed (vwmacc/vwmaccu) */
    MI_VEC_FDIV,            /* dst_v, lhs_v, rhs_v (arr = 2S|4S|2D|8S|4D|16S|8D) */
    MI_VEC_FNEG,            /* dst_v, src_v (arr = 2S|4S|2D) */
    MI_VEC_FABS,            /* dst_v, src_v (arr = 2S|4S|2D) */
    MI_VEC_FSQRT,           /* dst_v, src_v (arr = 2S|4S|2D) */
    MI_VEC_FCMP,            /* dst_v, lhs_v, rhs_v, cond (arr = 2S|4S|2D; aux_id = is_unord) */
    MI_VEC_CVT,             /* dst_v, src_v (aux_id = PirVecCvtKind, arr = dst arr) */
    MI_VEC_FROM_GP,         /* dst_v, lo_gp [, hi_gp] (width = 8|16, arr) */
    MI_VEC_TO_GP,           /* dst_gp, src_v, imm_word (width = 8|16, arr) */
    MI_VEC_ABI_COPY         /* dst_v or src_v (aux_id = fixed ABI vec reg 0..31, aux_width = 0:abi->v / 1:v->abi) */
} MOpcode;

static inline bool mopcode_is_uncond_jmp(MOpcode op) {
    return op == MI_A64_B || op == MI_X64_JMP || op == MI_RV32_J ||
           op == MI_PPC_B || op == MI_AVR_JMP || op == MI_T2_B;
}

static inline bool mopcode_is_ret(MOpcode op) {
    return op == MI_A64_RET || op == MI_X64_RET || op == MI_RV32_RET ||
           op == MI_PPC_RET || op == MI_AVR_RET || op == MI_T2_RET ||
           op == MI_A64_TAIL_B || op == MI_A64_TAIL_BR ||
           op == MI_X64_TAIL_JMP || op == MI_X64_TAIL_JMP_IND;
}

static inline bool mopcode_is_trap(MOpcode op) {
    return op == MI_A64_UDF || op == MI_X64_UD2 || op == MI_RV32_UNIMP ||
           op == MI_PPC_TRAP || op == MI_AVR_TRAP || op == MI_T2_TRAP;
}

static inline bool mopcode_is_switch_tbl(MOpcode op) {
    return op == MI_A64_SWITCH_TBL || op == MI_X64_SWITCH_TBL ||
           op == MI_RV32_SWITCH_TBL || op == MI_PPC_SWITCH_TBL ||
           op == MI_AVR_SWITCH_TBL || op == MI_T2_SWITCH_TBL;
}

static inline bool mopcode_is_uncond_term(MOpcode op) {
    return mopcode_is_uncond_jmp(op) || mopcode_is_ret(op) ||
           mopcode_is_trap(op) || mopcode_is_switch_tbl(op);
}

/* =========================================================================
 * 3. Operands, Parallel Copies, Stack Slots, Jump Tables, Instructions
 * ========================================================================= */

typedef enum {
    MOP_NONE = 0,
    MOP_VREG,
    MOP_PREG,
    MOP_IMM,
    MOP_SYM,
    MOP_BLOCK,
    MOP_SLOT,
    MOP_JTABLE,
    MOP_COND
} MOperandKind;

typedef struct {
    MOperandKind kind;
    bool         is_def;
    bool         is_use;
    bool         is_early_clobber;
    union {
        MVReg       vreg;
        MPReg       preg;
        int64_t     imm;
        uint32_t    block_id;
        uint32_t    slot_id;
        uint32_t    jtable_id;
        MCond       cond;
        struct {
            const char *name;
            int64_t     offset;
            bool        is_func;
            bool        is_tls;
            bool        use_got; /* extern or weak symbol -> GOT on Mach-O/ELF */
        } sym;
    } u;
} MOperand;

#define MINST_MAX_OPS 6u

typedef struct {
    MOpcode    op;
    uint8_t    width;        /* Primary width in bytes: 1, 2, 4, 8, or 16 */
    uint8_t    aux_width;    /* Secondary width / shift / lane index */
    uint8_t    aux_lane2;    /* Second lane index (for VINS_LANE) */
    MVecArr    arr;          /* NEON arrangement */
    MAddrMode  addr_mode;    /* Offset / pre-index / post-index */
    bool       is_signed;    /* Signed load/ext if true */
    bool       is_call;      /* Clobbers caller-saved registers */
    bool       is_volatile;  /* Volatile / atomic memory barrier (do not reorder) */
    uint32_t   aux_id;       /* PCopy bundle index / RMW op / mem order */
    uint32_t   aux_id2;      /* Second order (cmpxchg fail_order) */
    uint32_t   loc_idx;      /* PIR source debug location index (0 = none) */
    uint8_t    op_count;
    MOperand   ops[MINST_MAX_OPS];
} MInst;

typedef struct {
    MVReg      dst;          /* Destination virtual register */
    bool       src_is_imm;   /* If true, copy immediate instead of vreg */
    MVReg      src;          /* Source virtual register (when !src_is_imm) */
    uint64_t   imm_bits;     /* Immediate bits (when src_is_imm) */
    MRegClass  rclass;
    uint8_t    byte_size;
} MPCopyEntry;

typedef struct {
    MPCopyEntry *entries;
    uint32_t     count;
} MPCopyBundle;

typedef struct {
    MRegClass  rclass;
    uint8_t    byte_size;    /* 4, 8, or 16 (GP: 4 or 8; FP: 4, 8, or 16) */
    MPReg      fixed_preg;   /* MREG_NONE if unpinned */
    MPReg      hint_preg;    /* Preferred preg (MREG_NONE if none) */
    MPReg      assigned_preg;/* Filled by regalloc (MREG_NONE if spilled) */
    int32_t    spill_slot;   /* Stack slot ID if spilled, else -1 */
} MVRegInfo;

typedef struct {
    uint64_t   size;
    uint32_t   align;
    int64_t    fp_offset;    /* Negative offset from x29 (filled by frame pass) */
    bool       is_spill;
} MStackSlot;

typedef struct {
    int64_t    min_val;
    uint32_t   num_entries;
    uint32_t  *targets;      /* Array of MBlock IDs */
    uint32_t   default_blk;
    bool       skip_bounds_check; /* True when switch index is provably in [0, num_entries-1] */
} MJTable;

typedef struct {
    uint8_t    bytes[64];
    uint8_t    nbytes;       /* 32 or 64 byte shuffle index table */
} MVecShufMask;

typedef enum {
    MVAR_LOC_NONE = 0,
    MVAR_LOC_SLOT,
    MVAR_LOC_VREG,
    MVAR_LOC_IMM
} MVarLocKind;

typedef struct {
    PirDbgId      dbg_var;
    MVarLocKind   kind;
    uint32_t      slot_id;
    int64_t       disp;
    MVReg         vreg;
    int64_t       imm;
    bool          is_deref;   /* true if MVAR_LOC_VREG holds pointer to var (dbg_declare fallback) */
    PirDbgExprOp *exprs;
    uint32_t      expr_count;
} MVarBinding;

typedef PIR_VEC(MVarBinding) MVarBindingVec;

typedef PIR_VEC(MInst) MInstVec;

typedef struct {
    uint32_t       id;
    const char    *label;    /* Original PIR label or generated name */
    MInstVec       insts;
    PIR_VEC(uint32_t) succs;
    PIR_VEC(uint32_t) preds;
} MBlock;

typedef struct {
    PirArena              arena;
    const PirModule      *pir_mod;
    const PirFunction    *pir_fn;
    uint32_t              fn_index;
    const PirTargetSpec  *target;

    PIR_VEC(MVRegInfo)    vregs;
    PIR_VEC(MBlock)       blocks;
    PIR_VEC(MStackSlot)   slots;
    PIR_VEC(MPCopyBundle) pcopies;
    PIR_VEC(MJTable)      jtables;
    PIR_VEC(MVecShufMask) vec_shuf_masks;
    MVarBindingVec        dbg_vars;

    /* Frame & ABI metadata */
    bool                  omit_fp;
    bool                  has_calls;
    bool                  has_returns_twice_call; /* Calls setjmp/vfork/getcontext/returns_twice */
    bool                  has_alloca_dyn;
    bool                  has_vec;
    bool                  x64_uses_wide_vec;    /* Function emits 256-bit YMM or 512-bit ZMM ops */
    bool                  x64_ret_wide_vec;     /* Function returns a 256/512-bit vector in YMM0/ZMM0 */
    bool                  is_variadic;
    uint32_t              va_fixed_gp;
    uint32_t              va_fixed_fp;
    uint64_t              va_fixed_stack_bytes; /* Offset of first vararg on stack */
    uint64_t              max_out_args_bytes;   /* Max outgoing stack arg bytes across calls */
    uint32_t              max_out_args_align;   /* Max outgoing stack arg alignment (>16 requires RSP realignment) */

    /* Filled by regalloc */
    uint32_t              used_callee_gp_mask;  /* Bitmask of GP regs 19..28 */
    uint32_t              used_callee_fp_mask;  /* Bitmask of FP regs 8..15 (d8..d15) */

    /* Filled by arm64_frame / x64_frame */
    uint64_t              local_frame_size;     /* 16-byte aligned sub sp size */
    uint32_t              x64_prologue_blk;     /* Block holding x64 prologue (0 or shrink-wrapped) */
    int64_t               linux_gr_top_off;     /* Negative fp offset for Linux ARM64 va_start */
    int64_t               linux_vr_top_off;
    int64_t               x64_reg_save_off;     /* Negative rbp offset for SysV x64 va_start */
    int64_t               ppc_reg_save_off;     /* Negative r31 offset for SysV PPC32 va_start (96B) */
} MFunc;

/* =========================================================================
 * 4. MFunc Construction Helpers
 * ========================================================================= */

void     mfunc_init(MFunc *mf, const PirFunction *pir_fn, uint32_t fn_index,
                    const PirTargetSpec *target);
void     mfunc_destroy(MFunc *mf);

MVReg    mfunc_new_vreg(MFunc *mf, MRegClass rc, uint8_t byte_size);
uint32_t mfunc_new_block(MFunc *mf, const char *label);
uint32_t mfunc_add_slot(MFunc *mf, uint64_t size, uint32_t align, bool is_spill);
uint32_t mfunc_add_pcopy(MFunc *mf, const MPCopyEntry *entries, uint32_t count);
uint32_t mfunc_add_jtable(MFunc *mf, int64_t min_val, uint32_t num_entries,
                          const uint32_t *targets, uint32_t default_blk);
uint32_t mfunc_add_vec_shuf_mask(MFunc *mf, const uint8_t *bytes, uint8_t nbytes);
void     mfunc_add_dbg_var(MFunc *mf, MVarBinding binding);
void     mfunc_add_edge(MFunc *mf, uint32_t from_blk, uint32_t to_blk);
void     mblock_push(MBlock *blk, MInst inst);

/* Build cycle-safe, path-compressed trampoline block redirection table.
 * When jmp_op == MI_NOP, matches any unconditional jump (mopcode_is_uncond_jmp).
 * When skip_nops is true, ignores MI_NOP instructions when identifying single-jump blocks. */
void     mfunc_build_blk_redir(const MFunc *mf, MOpcode jmp_op, bool skip_nops,
                               uint32_t **out_redir);

/* Returns true if symbol `name` (or its alias target / declaration in `mod`) is a
 * returns_twice function such as setjmp, _setjmp, sigsetjmp, vfork, or getcontext. */
bool     pir_sym_is_returns_twice(const PirModule *mod, const char *name);

/* Operand & Instruction constructors */
MInst    minst_make(MOpcode op, uint8_t width, uint32_t loc_idx);
MOperand mop_vreg_def(MVReg v);
MOperand mop_vreg_use(MVReg v);
MOperand mop_vreg_def_ec(MVReg v);
MOperand mop_vreg_defuse(MVReg v);
MOperand mop_preg_def(MPReg p);
MOperand mop_preg_use(MPReg p);
MOperand mop_preg_defuse(MPReg p);
MOperand mop_imm(int64_t val);
MOperand mop_sym(const char *name, int64_t off, bool is_func, bool is_tls, bool use_got);
MOperand mop_block(uint32_t blk_id);
MOperand mop_slot(uint32_t slot_id);
MOperand mop_jtable(uint32_t jt_id);
MOperand mop_cond(MCond c);

static inline MInst minst_make_1(MOpcode op, uint8_t width, uint32_t loc, MOperand o0) {
    MInst mi = minst_make(op, width, loc);
    mi.op_count = 1u;
    mi.ops[0]   = o0;
    return mi;
}

static inline MInst minst_make_2(MOpcode op, uint8_t width, uint32_t loc,
                                 MOperand o0, MOperand o1) {
    MInst mi = minst_make(op, width, loc);
    mi.op_count = 2u;
    mi.ops[0]   = o0;
    mi.ops[1]   = o1;
    return mi;
}

static inline MInst minst_make_3(MOpcode op, uint8_t width, uint32_t loc,
                                 MOperand o0, MOperand o1, MOperand o2) {
    MInst mi = minst_make(op, width, loc);
    mi.op_count = 3u;
    mi.ops[0]   = o0;
    mi.ops[1]   = o1;
    mi.ops[2]   = o2;
    return mi;
}

static inline MInst minst_make_4(MOpcode op, uint8_t width, uint32_t loc,
                                 MOperand o0, MOperand o1, MOperand o2, MOperand o3) {
    MInst mi = minst_make(op, width, loc);
    mi.op_count = 4u;
    mi.ops[0]   = o0;
    mi.ops[1]   = o1;
    mi.ops[2]   = o2;
    mi.ops[3]   = o3;
    return mi;
}

static inline MInst minst_make_5(MOpcode op, uint8_t width, uint32_t loc,
                                 MOperand o0, MOperand o1, MOperand o2, MOperand o3, MOperand o4) {
    MInst mi = minst_make(op, width, loc);
    mi.op_count = 5u;
    mi.ops[0]   = o0;
    mi.ops[1]   = o1;
    mi.ops[2]   = o2;
    mi.ops[3]   = o3;
    mi.ops[4]   = o4;
    return mi;
}

#endif /* PIR_BACKEND_MIR_H */

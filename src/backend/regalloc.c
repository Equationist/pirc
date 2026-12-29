/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

#include "backend/backend.h"
#include "backend/isel_common.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>

/* =========================================================================
 * ARM64 Physical Register Pools
 * =========================================================================
 * GP:
 *   Caller-saved allocatable: x0..x14 (15 regs)
 *   Callee-saved allocatable: x19..x28 (10 regs)
 *   Reserved: x15, x16, x17 (scratch), x18 (Darwin platform), x29 (FP), x30 (LR), sp/xzr
 *
 * FP/SIMD:
 *   Caller-saved allocatable: v0..v7, v16..v28 (21 regs)
 *   Callee-saved (low 64b d8..d15 ONLY!): v8..v15 (8 regs)
 *   Reserved: v29, v30, v31 (scratch)
 */

static const MPReg A64_GP_REGS[] = {
    /* Caller-saved first */
    A64_GP(0),  A64_GP(1),  A64_GP(2),  A64_GP(3),  A64_GP(4),
    A64_GP(5),  A64_GP(6),  A64_GP(7),  A64_GP(8),  A64_GP(9),
    A64_GP(10), A64_GP(11), A64_GP(12), A64_GP(13), A64_GP(14),
    /* Callee-saved */
    A64_GP(19), A64_GP(20), A64_GP(21), A64_GP(22), A64_GP(23),
    A64_GP(24), A64_GP(25), A64_GP(26), A64_GP(27), A64_GP(28)
};
#define NUM_A64_GP_REGS ((uint32_t)(sizeof(A64_GP_REGS) / sizeof(A64_GP_REGS[0])))

static const MPReg A64_FP_REGS[] = {
    /* Caller-saved first */
    A64_FP(0),  A64_FP(1),  A64_FP(2),  A64_FP(3),  A64_FP(4),
    A64_FP(5),  A64_FP(6),  A64_FP(7),
    A64_FP(16), A64_FP(17), A64_FP(18), A64_FP(19), A64_FP(20),
    A64_FP(21), A64_FP(22), A64_FP(23), A64_FP(24), A64_FP(25),
    A64_FP(26), A64_FP(27), A64_FP(28),
    /* Callee-saved (d8..d15 only) */
    A64_FP(8),  A64_FP(9),  A64_FP(10), A64_FP(11), A64_FP(12),
    A64_FP(13), A64_FP(14), A64_FP(15)
};
#define NUM_A64_FP_REGS ((uint32_t)(sizeof(A64_FP_REGS) / sizeof(A64_FP_REGS[0])))

static const MPReg X64_GP_REGS[] = {
    /* Caller-saved first: non-fixed-constraint regs before rax/rdx/rcx (r10, r11 scratch) */
    X64_R8, X64_R9, X64_RSI, X64_RDI, X64_RAX, X64_RDX, X64_RCX,
    /* All 5 SysV callee-saved GP registers (r15 reclaimed via 2-scratch indexed-mem lowering) */
    X64_RBX, X64_R12, X64_R13, X64_R14, X64_R15
};
#define NUM_X64_GP_REGS ((uint32_t)(sizeof(X64_GP_REGS) / sizeof(X64_GP_REGS[0])))

static const MPReg X64_WIN_GP_REGS[] = {
    /* Win64 caller-saved first (r10, r11 reserved scratch) */
    X64_R8, X64_R9, X64_RAX, X64_RDX, X64_RCX,
    /* Win64 callee-saved (rdi, rsi, rbx, r12..r15) */
    X64_RBX, X64_RSI, X64_RDI, X64_R12, X64_R13, X64_R14, X64_R15
};
#define NUM_X64_WIN_GP_REGS ((uint32_t)(sizeof(X64_WIN_GP_REGS) / sizeof(X64_WIN_GP_REGS[0])))

static const MPReg X64_FP_REGS[] = {
    /* xmm0..xmm13 allocatable (xmm14..xmm15 reserved scratch) */
    X64_XMM(0), X64_XMM(1), X64_XMM(2),  X64_XMM(3),  X64_XMM(4),
    X64_XMM(5), X64_XMM(6), X64_XMM(7),  X64_XMM(8),  X64_XMM(9),
    X64_XMM(10), X64_XMM(11), X64_XMM(12), X64_XMM(13)
};
#define NUM_X64_FP_REGS ((uint32_t)(sizeof(X64_FP_REGS) / sizeof(X64_FP_REGS[0])))

static const MPReg X64_FP_REGS_AVX512[] = {
    /* SysV AVX-512: all 30 allocatable XMM/YMM/ZMM regs are caller-saved (xmm14..15 scratch).
     * Keep xmm0..xmm13 first for shorter 2/3-byte VEX on 128/256-bit ops, then xmm16..xmm31. */
    X64_XMM(0),  X64_XMM(1),  X64_XMM(2),  X64_XMM(3),  X64_XMM(4),
    X64_XMM(5),  X64_XMM(6),  X64_XMM(7),  X64_XMM(8),  X64_XMM(9),
    X64_XMM(10), X64_XMM(11), X64_XMM(12), X64_XMM(13),
    X64_XMM(16), X64_XMM(17), X64_XMM(18), X64_XMM(19), X64_XMM(20),
    X64_XMM(21), X64_XMM(22), X64_XMM(23), X64_XMM(24), X64_XMM(25),
    X64_XMM(26), X64_XMM(27), X64_XMM(28), X64_XMM(29), X64_XMM(30),
    X64_XMM(31)
};
#define NUM_X64_FP_REGS_AVX512 ((uint32_t)(sizeof(X64_FP_REGS_AVX512) / sizeof(X64_FP_REGS_AVX512[0])))

static const MPReg X64_WIN_FP_REGS_AVX512[] = {
    /* Win64 AVX-512: caller-saved xmm0..5 and xmm16..31 first (zero prologue save cost),
     * then callee-saved xmm6..13 (xmm14..15 reserved scratch). */
    X64_XMM(0),  X64_XMM(1),  X64_XMM(2),  X64_XMM(3),  X64_XMM(4),  X64_XMM(5),
    X64_XMM(16), X64_XMM(17), X64_XMM(18), X64_XMM(19), X64_XMM(20),
    X64_XMM(21), X64_XMM(22), X64_XMM(23), X64_XMM(24), X64_XMM(25),
    X64_XMM(26), X64_XMM(27), X64_XMM(28), X64_XMM(29), X64_XMM(30),
    X64_XMM(31),
    X64_XMM(6),  X64_XMM(7),  X64_XMM(8),  X64_XMM(9),
    X64_XMM(10), X64_XMM(11), X64_XMM(12), X64_XMM(13)
};
#define NUM_X64_WIN_FP_REGS_AVX512 ((uint32_t)(sizeof(X64_WIN_FP_REGS_AVX512) / sizeof(X64_WIN_FP_REGS_AVX512[0])))

static const MPReg RV32_GP_REGS[] = {
    /* Caller-saved first: a0..a7, t0..t3 (t4, t5, t6 reserved scratch) */
    RV32_A0, RV32_A1, RV32_A2, RV32_A3, RV32_A4, RV32_A5, RV32_A6, RV32_A7,
    RV32_T0, RV32_T1, RV32_T2, RV32_T3,
    /* Callee-saved: s1..s11 (s0/x8 reserved as FP) */
    RV32_S1,
    RV32_GP(18), RV32_GP(19), RV32_GP(20), RV32_GP(21), RV32_GP(22),
    RV32_GP(23), RV32_GP(24), RV32_GP(25), RV32_GP(26), RV32_GP(27)
};
#define NUM_RV32_GP_REGS ((uint32_t)(sizeof(RV32_GP_REGS) / sizeof(RV32_GP_REGS[0])))

static const MPReg RV32_GP_REGS_S0[] = {
    /* Frameless RV32: caller-saved a0..a7, t0..t3; callee-saved s0..s11 (24 GP regs) */
    RV32_A0, RV32_A1, RV32_A2, RV32_A3, RV32_A4, RV32_A5, RV32_A6, RV32_A7,
    RV32_T0, RV32_T1, RV32_T2, RV32_T3,
    RV32_S0, RV32_S1,
    RV32_GP(18), RV32_GP(19), RV32_GP(20), RV32_GP(21), RV32_GP(22),
    RV32_GP(23), RV32_GP(24), RV32_GP(25), RV32_GP(26), RV32_GP(27)
};
#define NUM_RV32_GP_REGS_S0 ((uint32_t)(sizeof(RV32_GP_REGS_S0) / sizeof(RV32_GP_REGS_S0[0])))

static const MPReg RV32EC_GP_REGS[] = {
    /* RV32E x0..x15: all 7 allocatable regs in RVC x8..x15 (t0..t2 reserved scratch, s0 FP) */
    RV32_A0, RV32_A1, RV32_A2, RV32_A3, RV32_A4, RV32_A5,
    RV32_S1
};
#define NUM_RV32EC_GP_REGS ((uint32_t)(sizeof(RV32EC_GP_REGS) / sizeof(RV32EC_GP_REGS[0])))

static const MPReg RV32EC_GP_REGS_S0[] = {
    /* Frameless RV32E/EC: all 8 RVC prime regs (a0..a5, s0, s1) */
    RV32_A0, RV32_A1, RV32_A2, RV32_A3, RV32_A4, RV32_A5,
    RV32_S0, RV32_S1
};
#define NUM_RV32EC_GP_REGS_S0 ((uint32_t)(sizeof(RV32EC_GP_REGS_S0) / sizeof(RV32EC_GP_REGS_S0[0])))

static const MPReg RV32_FP_REGS[] = {
    /* Caller-saved first: fa0..fa7, ft0..ft8 (ft9..ft11 reserved scratch) */
    RV32_FP(10), RV32_FP(11), RV32_FP(12), RV32_FP(13),
    RV32_FP(14), RV32_FP(15), RV32_FP(16), RV32_FP(17),
    RV32_FP(0),  RV32_FP(1),  RV32_FP(2),  RV32_FP(3),
    RV32_FP(4),  RV32_FP(5),  RV32_FP(6),  RV32_FP(7),  RV32_FP(28),
    /* Callee-saved: fs0..fs11 (f8..f9, f18..f27) */
    RV32_FP(8),  RV32_FP(9),
    RV32_FP(18), RV32_FP(19), RV32_FP(20), RV32_FP(21), RV32_FP(22),
    RV32_FP(23), RV32_FP(24), RV32_FP(25), RV32_FP(26), RV32_FP(27)
};
#define NUM_RV32_FP_REGS ((uint32_t)(sizeof(RV32_FP_REGS) / sizeof(RV32_FP_REGS[0])))

static const MPReg LA64_GP_REGS[] = {
    /* LoongArch64 LP64D: caller-saved a0..a7, t0..t3; callee-saved s0..s8 (9 regs, omits RV s10..s11) */
    RV32_A0, RV32_A1, RV32_A2, RV32_A3, RV32_A4, RV32_A5, RV32_A6, RV32_A7,
    RV32_T0, RV32_T1, RV32_T2, RV32_T3,
    RV32_S1,
    RV32_GP(18), RV32_GP(19), RV32_GP(20), RV32_GP(21), RV32_GP(22),
    RV32_GP(23), RV32_GP(24), RV32_GP(25)
};
#define NUM_LA64_GP_REGS ((uint32_t)(sizeof(LA64_GP_REGS) / sizeof(LA64_GP_REGS[0])))

static const MPReg LA64_FP_REGS[] = {
    /* LoongArch64 LP64D: caller-saved fa0..fa7, ft0..ft8; callee-saved fs0..fs7 (8 regs) */
    RV32_FP(10), RV32_FP(11), RV32_FP(12), RV32_FP(13),
    RV32_FP(14), RV32_FP(15), RV32_FP(16), RV32_FP(17),
    RV32_FP(0),  RV32_FP(1),  RV32_FP(2),  RV32_FP(3),
    RV32_FP(4),  RV32_FP(5),  RV32_FP(6),  RV32_FP(7),  RV32_FP(28),
    RV32_FP(8),  RV32_FP(9),
    RV32_FP(18), RV32_FP(19), RV32_FP(20), RV32_FP(21), RV32_FP(22), RV32_FP(23)
};
#define NUM_LA64_FP_REGS ((uint32_t)(sizeof(LA64_FP_REGS) / sizeof(LA64_FP_REGS[0])))

static const MPReg PPC_GP_REGS[] = {
    /* Caller-saved first: r3..r10 (r0=non-base, r1=sp, r2=tp, r11/r12=scratch, r13=sda) */
    PPC_R3, PPC_R4, PPC_R5, PPC_R6, PPC_R7, PPC_R8, PPC_R9, PPC_R10,
    /* Callee-saved: r14..r29 (r30=scratch2, r31=fp) */
    PPC_GP(14), PPC_GP(15), PPC_GP(16), PPC_GP(17), PPC_GP(18), PPC_GP(19),
    PPC_GP(20), PPC_GP(21), PPC_GP(22), PPC_GP(23), PPC_GP(24), PPC_GP(25),
    PPC_GP(26), PPC_GP(27), PPC_GP(28), PPC_GP(29)
};
#define NUM_PPC_GP_REGS ((uint32_t)(sizeof(PPC_GP_REGS) / sizeof(PPC_GP_REGS[0])))

static const MPReg PPC_FP_REGS[] = {
    /* Caller-saved first: f1..f10 (f0=asm tmp, f11..f13=scratch) */
    PPC_FP(1),  PPC_FP(2),  PPC_FP(3),  PPC_FP(4),  PPC_FP(5),
    PPC_FP(6),  PPC_FP(7),  PPC_FP(8),  PPC_FP(9),  PPC_FP(10),
    /* Callee-saved: f14..f31 */
    PPC_FP(14), PPC_FP(15), PPC_FP(16), PPC_FP(17), PPC_FP(18), PPC_FP(19),
    PPC_FP(20), PPC_FP(21), PPC_FP(22), PPC_FP(23), PPC_FP(24), PPC_FP(25),
    PPC_FP(26), PPC_FP(27), PPC_FP(28), PPC_FP(29), PPC_FP(30), PPC_FP(31)
};
#define NUM_PPC_FP_REGS ((uint32_t)(sizeof(PPC_FP_REGS) / sizeof(PPC_FP_REGS[0])))

static const MPReg PPC64_FP_REGS[] = {
    /* ELFv2: caller-saved f1..f13 (up to 13 FP arg regs; f0=asm tmp) */
    PPC_FP(1),  PPC_FP(2),  PPC_FP(3),  PPC_FP(4),  PPC_FP(5),
    PPC_FP(6),  PPC_FP(7),  PPC_FP(8),  PPC_FP(9),  PPC_FP(10),
    PPC_FP(11), PPC_FP(12), PPC_FP(13),
    /* Callee-saved: f14..f28 (f29..f31 reserved callee-saved scratches) */
    PPC_FP(14), PPC_FP(15), PPC_FP(16), PPC_FP(17), PPC_FP(18), PPC_FP(19),
    PPC_FP(20), PPC_FP(21), PPC_FP(22), PPC_FP(23), PPC_FP(24), PPC_FP(25),
    PPC_FP(26), PPC_FP(27), PPC_FP(28)
};
#define NUM_PPC64_FP_REGS ((uint32_t)(sizeof(PPC64_FP_REGS) / sizeof(PPC64_FP_REGS[0])))

static const MPReg AVR_GP_REGS[] = {
    /* Caller-saved first: r24:r25, r22:r23, r20:r21, r18:r19
     * (r0:r1 reserved, X=r26:r27 scratch0, Y=r28:r29 fp, Z=r30:r31 scratch1, r16:r17 scratch2) */
    AVR_R24R25, AVR_R22R23, AVR_R20R21, AVR_R18R19,
    /* Callee-saved: r2:r3 .. r14:r15 */
    AVR_PAIR(1), AVR_PAIR(2), AVR_PAIR(3), AVR_PAIR(4),
    AVR_PAIR(5), AVR_PAIR(6), AVR_PAIR(7)
};
#define NUM_AVR_GP_REGS ((uint32_t)(sizeof(AVR_GP_REGS) / sizeof(AVR_GP_REGS[0])))

static const MPReg MSP_GP_REGS[] = {
    /* Caller-saved first: r12..r15 (r11=scratch0) */
    MSP_R12, MSP_R13, MSP_R14, MSP_R15,
    /* Callee-saved: r5..r8 (r4=fp, r9=scratch2, r10=scratch1) */
    MSP_R5, MSP_R6, MSP_R7, MSP_R8
};
#define NUM_MSP_GP_REGS ((uint32_t)(sizeof(MSP_GP_REGS) / sizeof(MSP_GP_REGS[0])))

static const MPReg PIC_GP_REGS[] = {
    /* Caller-saved first: r0..r3 (arg/ret pairs); callee-saved: r4..r7 (t0..t2 reserved scratches) */
    PIC_R0, PIC_R1, PIC_R2, PIC_R3,
    PIC_R4, PIC_R5, PIC_R6, PIC_R7
};
#define NUM_PIC_GP_REGS ((uint32_t)(sizeof(PIC_GP_REGS) / sizeof(PIC_GP_REGS[0])))

static const MPReg T2_GP_REGS[] = {
    /* ARM32 / 3-scratch pool (r12, r11, r10 reserved): caller-saved r0..r3, callee-saved r4..r6, r8..r9 */
    T2_R0, T2_R1, T2_R2, T2_R3,
    T2_R4, T2_R5, T2_R6, T2_R8, T2_R9
};
#define NUM_T2_GP_REGS ((uint32_t)(sizeof(T2_GP_REGS) / sizeof(T2_GP_REGS[0])))

static const MPReg T2_GP_REGS_T2[] = {
    /* Thumb-2 2-scratch pool (r12=scratch0, r11=scratch1; r10 reclaimed!): r0..r6, r8..r10 */
    T2_R0, T2_R1, T2_R2, T2_R3,
    T2_R4, T2_R5, T2_R6, T2_R8, T2_R9, T2_R10
};
#define NUM_T2_GP_REGS_T2 ((uint32_t)(sizeof(T2_GP_REGS_T2) / sizeof(T2_GP_REGS_T2[0])))

static const MPReg T1_GP_REGS[] = {
    /* ARMv6-M Thumb-1 low registers only (with FP r7 reserved): caller-saved r0..r3, callee-saved r4..r6
     * (r7=FP, r10..r12 reserved high-reg spill scratches marshaled in thumb1_asm.c) */
    T2_R0, T2_R1, T2_R2, T2_R3,
    T2_R4, T2_R5, T2_R6
};
#define NUM_T1_GP_REGS ((uint32_t)(sizeof(T1_GP_REGS) / sizeof(T1_GP_REGS[0])))

static const MPReg T1_SPILL_GP_REGS[] = {
    /* ARMv6-M Thumb-1 secondary high-register spill pool (r8..r10):
     * 1-cycle 16-bit mov hi/lo instead of 4-cycle stack spills (r11=GP1, r12=GP0). */
    T2_R8, T2_R9, T2_R10
};
#define NUM_T1_SPILL_GP_REGS ((uint32_t)(sizeof(T1_SPILL_GP_REGS) / sizeof(T1_SPILL_GP_REGS[0])))

static const MPReg XT_GP_REGS[] = {
    /* Xtensa Call0 ABI: caller-saved a2..a7; callee-saved a12..a14
     * (a0=RA, a1=SP, a8=asm tmp, a9..a11=caller-saved scratches, a15=FP) */
    XT_A2, XT_A3, XT_A4, XT_A5, XT_A6, XT_A7,
    XT_A12, XT_A13, XT_A14
};
#define NUM_XT_GP_REGS ((uint32_t)(sizeof(XT_GP_REGS) / sizeof(XT_GP_REGS[0])))

static const MPReg I8051_GP_REGS[] = {
    /* Intel 8051 / MCS-51: caller-saved Bank 0 r0..r3 + IRAM r10 first;
     * callee-saved bit-addressable IRAM r4..r9 (11 allocatable 16-bit pairs!) */
    I8051_R0, I8051_R1, I8051_R2, I8051_R3, I8051_R10,
    I8051_R4, I8051_R5, I8051_R6, I8051_R7, I8051_R8, I8051_R9
};
#define NUM_I8051_GP_REGS ((uint32_t)(sizeof(I8051_GP_REGS) / sizeof(I8051_GP_REGS[0])))

static const MPReg STM8_GP_REGS[] = {
    /* STMicroelectronics STM8: caller-saved ZP r0..r3 + r10 first;
     * callee-saved ZP r4..r9 (11 allocatable 16-bit zero-page pairs) */
    STM8_R0, STM8_R1, STM8_R2, STM8_R3, STM8_R10,
    STM8_R4, STM8_R5, STM8_R6, STM8_R7, STM8_R8, STM8_R9
};
#define NUM_STM8_GP_REGS ((uint32_t)(sizeof(STM8_GP_REGS) / sizeof(STM8_GP_REGS[0])))

static const MPReg Z80_GP_REGS[] = {
    /* Zilog Z80: hardware DE (r0) and BC (r1) first, then caller-saved RAM r2..r3,
     * then callee-saved RAM r4..r9 (10 allocatable 16-bit pairs; HL/A/IY are free workhorses). */
    Z80_R0, Z80_R1, Z80_R2, Z80_R3,
    Z80_R4, Z80_R5, Z80_R6, Z80_R7, Z80_R8, Z80_R9
};
#define NUM_Z80_GP_REGS ((uint32_t)(sizeof(Z80_GP_REGS) / sizeof(Z80_GP_REGS[0])))

static const MPReg MOS65_GP_REGS[] = {
    /* MOS 6502 / 65C02 / 65816: caller-saved ZP r0..r3 + r10 first,
     * then callee-saved ZP r4..r9 (11 allocatable 16-bit Zero Page pairs). */
    MOS65_R0, MOS65_R1, MOS65_R2, MOS65_R3, MOS65_R10,
    MOS65_R4, MOS65_R5, MOS65_R6, MOS65_R7, MOS65_R8, MOS65_R9
};
#define NUM_MOS65_GP_REGS ((uint32_t)(sizeof(MOS65_GP_REGS) / sizeof(MOS65_GP_REGS[0])))

static const MPReg T2_FP_REGS[] = {
    /* Caller-saved first: d0..d7 (overlay s0..s15) */
    T2_D(0), T2_D(1), T2_D(2), T2_D(3), T2_D(4), T2_D(5), T2_D(6), T2_D(7),
    /* Callee-saved: d8..d12 (d13..d15 reserved scratch for ARM32) */
    T2_D(8), T2_D(9), T2_D(10), T2_D(11), T2_D(12)
};
#define NUM_T2_FP_REGS ((uint32_t)(sizeof(T2_FP_REGS) / sizeof(T2_FP_REGS[0])))

static const MPReg T2_FP_REGS_T2[] = {
    /* Thumb-2 f64 pool: caller-saved d0..d7, then callee-saved d8..d13
     * (d14..d15 reserved as 2 f64 scratches; d13 is freed for allocation). */
    T2_D(0), T2_D(1), T2_D(2), T2_D(3), T2_D(4), T2_D(5), T2_D(6), T2_D(7),
    T2_D(8), T2_D(9), T2_D(10), T2_D(11), T2_D(12), T2_D(13)
};
#define NUM_T2_FP_REGS_T2 ((uint32_t)(sizeof(T2_FP_REGS_T2) / sizeof(T2_FP_REGS_T2[0])))

static const MPReg T2_FP_REGS_F32[] = {
    /* Packed f32-only Thumb-2 pool: all 16 caller-saved s0..s15 first (32..39=even, 48..55=odd),
     * then 12 callee-saved s16..s27 (40..45=even, 56..61=odd; d14..d15 = s28..s31 reserved scratch). */
    T2_D(0),  (MPReg)48u, T2_D(1),  (MPReg)49u, T2_D(2),  (MPReg)50u, T2_D(3),  (MPReg)51u,
    T2_D(4),  (MPReg)52u, T2_D(5),  (MPReg)53u, T2_D(6),  (MPReg)54u, T2_D(7),  (MPReg)55u,
    T2_D(8),  (MPReg)56u, T2_D(9),  (MPReg)57u, T2_D(10), (MPReg)58u, T2_D(11), (MPReg)59u,
    T2_D(12), (MPReg)60u, T2_D(13), (MPReg)61u
};
#define NUM_T2_FP_REGS_F32 ((uint32_t)(sizeof(T2_FP_REGS_F32) / sizeof(T2_FP_REGS_F32[0])))

static const MPReg I386_GP_REGS[] = {
    /* Caller-saved first: eax, ecx, edx; callee-saved: ebx
     * (all 4 have 8-bit subregs al/cl/dl/bl; esi/edi reserved scratch, esp/ebp stack/frame) */
    X64_RAX, X64_RCX, X64_RDX, X64_RBX
};
#define NUM_I386_GP_REGS ((uint32_t)(sizeof(I386_GP_REGS) / sizeof(I386_GP_REGS[0])))

static const MPReg I8086_GP_REGS[] = {
    /* Caller-saved first: ax, dx, cx; callee-saved: bx
     * (all 4 have 8-bit subregs al/ah..bl/bh; si/di reserved scratch, sp/bp stack/frame) */
    I8086_AX, I8086_DX, I8086_CX, I8086_BX
};
#define NUM_I8086_GP_REGS ((uint32_t)(sizeof(I8086_GP_REGS) / sizeof(I8086_GP_REGS[0])))

static const MPReg PIC24_GP_REGS[] = {
    /* Caller-saved first: W0..W5 (args/rets W0..W3 + temps W4..W5);
     * Callee-saved: W8..W11 (W6, W7, W12 scratches; W13=FP, W14=SP, W15=HWSP). */
    PIC24_W0, PIC24_W1, PIC24_W2, PIC24_W3, PIC24_W4, PIC24_W5,
    PIC24_W8, PIC24_W9, PIC24_W10, PIC24_W11
};
#define NUM_PIC24_GP_REGS ((uint32_t)(sizeof(PIC24_GP_REGS) / sizeof(PIC24_GP_REGS[0])))

static const MPReg I386_FP_REGS[] = {
    /* All xmm0..xmm4 caller-saved on SysV i386 (xmm5..xmm7 reserved scratch) */
    X64_XMM(0), X64_XMM(1), X64_XMM(2), X64_XMM(3), X64_XMM(4)
};
#define NUM_I386_FP_REGS ((uint32_t)(sizeof(I386_FP_REGS) / sizeof(I386_FP_REGS[0])))

static const MPReg M68K_GP_REGS[] = {
    /* Caller-saved first: d0..d1; callee-saved: d2..d4 (d5..d7 reserved scratch) */
    M68K_D0, M68K_D1, M68K_D2, M68K_D3, M68K_D4
};
#define NUM_M68K_GP_REGS ((uint32_t)(sizeof(M68K_GP_REGS) / sizeof(M68K_GP_REGS[0])))

static const MPReg M68K_FP_REGS[] = {
    /* Caller-saved first: fp0..fp1; callee-saved: fp2..fp4 (fp5..fp7 reserved scratch) */
    M68K_FP(0), M68K_FP(1), M68K_FP(2), M68K_FP(3), M68K_FP(4)
};
#define NUM_M68K_FP_REGS ((uint32_t)(sizeof(M68K_FP_REGS) / sizeof(M68K_FP_REGS[0])))

static const MPReg SPARC_GP_REGS[] = {
    /* Caller-saved first: %o0..%o5; window-saved (survive calls): %l0..%l4, %i0..%i5
     * (%g0=0, %g1..%g4=asm temps, %l5..%l7=window-saved scratches, %o6=%sp, %i6=%fp) */
    SPARC_O(0), SPARC_O(1), SPARC_O(2), SPARC_O(3), SPARC_O(4), SPARC_O(5),
    SPARC_L(0), SPARC_L(1), SPARC_L(2), SPARC_L(3), SPARC_L(4),
    SPARC_I(0), SPARC_I(1), SPARC_I(2), SPARC_I(3), SPARC_I(4), SPARC_I(5)
};
#define NUM_SPARC_GP_REGS ((uint32_t)(sizeof(SPARC_GP_REGS) / sizeof(SPARC_GP_REGS[0])))

static const MPReg SPARC_FP_REGS[] = {
    /* Even FP pairs %f0, %f2, ..., %f24 (all caller-saved; %f26,%f28,%f30 reserved scratch) */
    SPARC_F(0),  SPARC_F(2),  SPARC_F(4),  SPARC_F(6),
    SPARC_F(8),  SPARC_F(10), SPARC_F(12), SPARC_F(14),
    SPARC_F(16), SPARC_F(18), SPARC_F(20), SPARC_F(22), SPARC_F(24)
};
#define NUM_SPARC_FP_REGS ((uint32_t)(sizeof(SPARC_FP_REGS) / sizeof(SPARC_FP_REGS[0])))

static const MPReg MIPS32_GP_REGS[] = {
    /* Caller-saved first: $v0..$v1, $a0..$a3, $t0..$t5; callee-saved: $s0..$s6
     * ($1=at, $14..$15=GP0/GP1, $23=s7=GP2, $24..$25=t8..t9 asm tmps, $28=gp, $29=sp, $30=fp, $31=ra) */
    MIPS_V0, MIPS_V1, MIPS_A0, MIPS_A1, MIPS_A2, MIPS_A3,
    MIPS_T0, MIPS_T1, MIPS_T2, MIPS_T3, MIPS_T4, MIPS_T5,
    MIPS_GP(16), MIPS_GP(17), MIPS_GP(18), MIPS_GP(19),
    MIPS_GP(20), MIPS_GP(21), MIPS_GP(22)
};
#define NUM_MIPS32_GP_REGS ((uint32_t)(sizeof(MIPS32_GP_REGS) / sizeof(MIPS32_GP_REGS[0])))

static const MPReg MIPS32_FP_REGS[] = {
    /* Even FP pairs (O32): caller-saved $f0,$f2,$f4,$f6,$f8,$f12,$f14; callee-saved $f20..$f30
     * ($f10, $f16, $f18 reserved caller-saved scratches) */
    MIPS_FP(0),  MIPS_FP(2),  MIPS_FP(4),  MIPS_FP(6),
    MIPS_FP(8),  MIPS_FP(12), MIPS_FP(14),
    MIPS_FP(20), MIPS_FP(22), MIPS_FP(24), MIPS_FP(26), MIPS_FP(28), MIPS_FP(30)
};
#define NUM_MIPS32_FP_REGS ((uint32_t)(sizeof(MIPS32_FP_REGS) / sizeof(MIPS32_FP_REGS[0])))

static const MPReg MIPS64_FP_REGS[] = {
    /* N64 (FR=1): caller-saved $f0..$f19 ($f20..$f22 scratches, $f23 asm tmp); callee-saved $f24..$f31 */
    MIPS_FP(0),  MIPS_FP(2),  MIPS_FP(1),  MIPS_FP(3),
    MIPS_FP(4),  MIPS_FP(5),  MIPS_FP(6),  MIPS_FP(7),
    MIPS_FP(8),  MIPS_FP(9),  MIPS_FP(10), MIPS_FP(11),
    MIPS_FP(12), MIPS_FP(13), MIPS_FP(14), MIPS_FP(15),
    MIPS_FP(16), MIPS_FP(17), MIPS_FP(18), MIPS_FP(19),
    MIPS_FP(24), MIPS_FP(25), MIPS_FP(26), MIPS_FP(27),
    MIPS_FP(28), MIPS_FP(29), MIPS_FP(30), MIPS_FP(31)
};
#define NUM_MIPS64_FP_REGS ((uint32_t)(sizeof(MIPS64_FP_REGS) / sizeof(MIPS64_FP_REGS[0])))

static const MPReg S390_GP_REGS[] = {
    /* Caller-saved first: %r2..%r5; callee-saved: %r6..%r10
     * (%r0,%r1=asm tmps, %r11=FP when needed, %r12=GP1, %r13=GP0, %r14=LR, %r15=SP) */
    S390_R2, S390_R3, S390_R4, S390_R5,
    S390_R6, S390_GP(7u), S390_GP(8u), S390_GP(9u), S390_R10
};
#define NUM_S390_GP_REGS ((uint32_t)(sizeof(S390_GP_REGS) / sizeof(S390_GP_REGS[0])))

static const MPReg S390_FP_REGS[] = {
    /* Caller-saved first: %f0..%f7; callee-saved: %f8..%f12 (%f13..%f15 scratches) */
    S390_FP(0u), S390_FP(2u), S390_FP(4u), S390_FP(6u),
    S390_FP(1u), S390_FP(3u), S390_FP(5u), S390_FP(7u),
    S390_FP(8u), S390_FP(9u), S390_FP(10u), S390_FP(11u), S390_FP(12u)
};
#define NUM_S390_FP_REGS ((uint32_t)(sizeof(S390_FP_REGS) / sizeof(S390_FP_REGS[0])))

/* =========================================================================
 * Declarative Per-Architecture Register Allocation Descriptors
 * ========================================================================= */

#define REG_BIT(p)            (UINT64_C(1) << (unsigned)(p))
#define REG_RANGE(lo, hi)     (((UINT64_C(1) << ((unsigned)(hi) - (unsigned)(lo) + 1u)) - UINT64_C(1)) << (unsigned)(lo))
#define REG_EVEN_MASK(lo, hi) (REG_RANGE((lo), (hi)) & UINT64_C(0x5555555555555555))

typedef enum {
    IMM_LOAD_A64 = 0,       /* ARM64 MOVZ/MOVN/MOVK sequence */
    IMM_LOAD_OP_U32_OR_64,  /* x86-64: w<=4 ? zero-ext 32b (width 4) : 64b (width 8) */
    IMM_LOAD_OP_U32,        /* i386: zero-ext 32b (width 4) */
    IMM_LOAD_OP_SEXT32_64,  /* 64-bit RISC/CISC: w<=4 ? sext32 : val (width 8) */
    IMM_LOAD_OP_SEXT32,     /* 32-bit RISC/CISC: sext32 (width 4) */
    IMM_LOAD_OP_U16         /* 16-bit AVR/MSP430: zero-ext 16b (width 2) */
} ImmLoadKind;

typedef enum {
    FP_IMM_G2F = 0,         /* GP load + g2f_op (ARM64, x64, RV64, LA64, MIPS64) */
    FP_IMM_DIRECT,          /* Direct fp_imm_op for both f32 and f64 */
    FP_IMM_DIRECT_F64_ONLY  /* Direct fp_imm_op for f64; GP load + g2f_op for f32 (RV32, MIPS32) */
} FpImmKind;

typedef enum {
    FP_OMIT_NONE = 0,
    FP_OMIT_X64,        /* pir_x64_can_omit_fp(mf) -> append fp_reclaim_reg + CS */
    FP_OMIT_PPC,        /* ppc_can_omit_fp_safe(mf) -> append fp_reclaim_reg + CS */
    FP_OMIT_MIPS64,     /* !dyn && !va && !mips64_has_reg_byval_home(mf) -> append fp_reclaim_reg + CS */
    FP_OMIT_NO_DYN_VA,  /* !dyn && !va -> append fp_reclaim_reg + CS */
    FP_OMIT_RV32_SMALL, /* !dyn && !va && est <= 1800 -> gp_pool_nofp */
    FP_OMIT_ARM_T2      /* ARM32/Thumb-2 dynamic r7/lr insertion (+ Thumb-2 f32-only FP pool) */
} FpOmitRule;

typedef enum {
    REMAT_IMM_NONE = 0,
    REMAT_IMM_A64,      /* ARM64 MI_A64_MOVZ / MI_A64_MOVN */
    REMAT_IMM_X64,      /* x86-64 MI_X64_MOV_RI (cost2 for 64-bit movabs) */
    REMAT_IMM_ANY,      /* Any imm matching desc->imm_op */
    REMAT_IMM_MIPS,     /* MIPS32/64 MI_RV32_LI: s16/u16 or shifted hi16 */
    REMAT_IMM_RV,       /* RV32/32EC/64 MI_RV32_LI: s32 (cost2 if non-s12 & lo12!=0) */
    REMAT_IMM_S12,      /* LoongArch64/Xtensa MI_RV32_LI: [-2048, 2047] */
    REMAT_IMM_U8,       /* Thumb-1 MI_T2_LI: u32 <= 255 */
    REMAT_IMM_T2,       /* Thumb-2/ARM32 MI_T2_LI: u16 or >= 0xFFFFFF00 */
    REMAT_IMM_S390X,    /* s390x MI_T2_LI: s32 or u32 */
    REMAT_IMM_SPARC32,  /* SPARC32 MI_T2_LI: s13 or sethi */
    REMAT_IMM_SPARC64,  /* SPARC64 MI_T2_LI: s13 or u32 sethi */
    REMAT_IMM_PPC       /* PPC32/64 MI_PPC_LI: s16 or shifted hi16 */
} RematImmRule;

typedef enum {
    FP_ALIAS_NONE = 0,
    FP_ALIAS_EVEN_PAIR, /* SPARC32/64, MIPS32: even/odd pair aliasing (a & ~1u) */
    FP_ALIAS_LOW16      /* Thumb-2/ARM32: sN/dN low-16 aliasing (a & 15u) */
} FpAliasMode;

#define SLOT_DIR_NO_DYN_OVERALIGN 0x01u
#define SLOT_DIR_NO_DYN_VA_255    0x02u
#define SLOT_DIR_NO_FP_VEC16      0x04u
#define SLOT_DIR_XTENSA_SUBW      0x08u

typedef struct {
    const MPReg *gp_pool;
    uint32_t     gp_pool_len;
    const MPReg *gp_pool_nofp;
    uint32_t     gp_pool_nofp_len;
    const MPReg *fp_pool;
    uint32_t     fp_pool_len;
    MPReg        fp_reclaim_reg;
    FpOmitRule   fp_omit;

    uint64_t     callee_saved_gp_mask;  /* Raw MPReg bitmask */
    uint64_t     callee_saved_fp_mask;  /* Raw MPReg bitmask */
    uint64_t     call_clobber_mask;     /* Raw MPReg bitmask of GP+FP regs clobbered by calls */
    uint64_t     valid_preg_mask;       /* Valid raw MPReg bitmask for MIR verifier */

    MPReg        gp_scratch[3];
    uint8_t      gp_scratch_count;
    MPReg        fp_scratch[3];
    MPReg        addr_tmp_gp;
    MPReg        pcopy_cyc_gp;
    MPReg        pcopy_slot_gp;
    MPReg        pcopy_cyc_fp;
    MPReg        pcopy_slot_fp;

    ImmLoadKind  imm_kind;
    MOpcode      imm_op;
    FpImmKind    fp_imm_kind;
    MOpcode      fp_imm_op;
    MOpcode      g2f_op;

    uint8_t      min_spill_size;
    uint8_t      min_gp_spill_bytes;        /* 8 for PPC64; 0 => natural vi->byte_size */
    uint8_t      fixed_spill_align;         /* 0 => natural alignment (== spill size) */
    uint8_t      cs_fp_max_preserved_bytes; /* Max FP reg bytes preserved across calls (8=AAPCS64/FP64, 16=Win64 x64, 0=none) */
    uint32_t     direct_slot_disp_max;      /* Max est frame bytes for direct GP spill load/store without scratch clobber */
    uint32_t     direct_fp_slot_disp_max;   /* Max est frame bytes for direct FP spill load/store without GP scratch clobber */
    uint32_t     direct_subword_disp_max;   /* Tighter direct disp limit for width < 4 (0 = none) */
    uint8_t      slot_direct_flags;         /* SLOT_DIR_* flags */
    FpAliasMode  fp_alias_mode;
    uint8_t      prime_cs_prefix;           /* Leading compressed caller-saved GP tier (6=RVC, 4=Thumb-2, 0=none) */

    /* Declarative per-architecture register-capacity & rematerialization tunings */
    RematImmRule imm_remat_rule;
    MOpcode      sym_addr_remat_op;         /* MI_NOP => no SYM_ADDR remat */
    int32_t      sym_addr_remat_off_max;    /* <0 => any offset, 0 => zero only, >0 => [-(max+1), max] */
    bool         allow_fp_imm_remat;
    bool         fp_imm_remat_cost2;
    uint8_t      sym_addr_remat_use_max;        /* Max uses for SYM_ADDR remat (0 = unlimited) */
    uint16_t     frame_addr_cost2_lim;          /* Est frame bytes above which MI_FRAME_ADDR remat is cost 2 (0 = never) */
    bool         sym_addr_remat_cost2;          /* True if SYM_ADDR remat is 2-insn/mem (cost 2); false if 1-insn (e.g. s390x larl) */
    bool         preserve_hoisted_cost2_remat;  /* True on ample-GP ISAs (>8 GP regs): keep hoisted cost-2 remats at cost 0 */
    bool         allow_cold_call_split;         /* True on wide 64-bit ISAs with ample caller-saved regs */

    /* Optional secondary GP spill-register pool for split-regfile ISAs (e.g. Thumb-1 r8..r10). */
    const MPReg *spill_gp_regs;
    uint32_t     spill_gp_regs_len;
} ArchRegDesc;

static const ArchRegDesc DESC_ARM64 = {
    .gp_pool = A64_GP_REGS, .gp_pool_len = NUM_A64_GP_REGS,
    .fp_pool = A64_FP_REGS, .fp_pool_len = NUM_A64_FP_REGS,
    .fp_reclaim_reg = MREG_NONE,
    .callee_saved_gp_mask = REG_RANGE(A64_GP(19), A64_GP(28)),
    .callee_saved_fp_mask = REG_RANGE(A64_FP(8), A64_FP(15)),
    .call_clobber_mask = REG_RANGE(A64_GP(0), A64_GP(15)) | REG_RANGE(A64_FP(0), A64_FP(7)) | REG_RANGE(A64_FP(16), A64_FP(31)),
    .valid_preg_mask = UINT64_MAX,
    .gp_scratch = { A64_SCRATCH_GP0, A64_SCRATCH_GP1, A64_SCRATCH_GP2 }, .gp_scratch_count = 3u,
    .fp_scratch = { A64_SCRATCH_FP0, A64_SCRATCH_FP1, A64_SCRATCH_FP2 },
    .addr_tmp_gp = A64_SCRATCH_GP1, .pcopy_cyc_gp = A64_SCRATCH_GP0, .pcopy_slot_gp = A64_SCRATCH_GP2,
    .pcopy_cyc_fp = A64_SCRATCH_FP2, .pcopy_slot_fp = A64_SCRATCH_FP1,
    .imm_kind = IMM_LOAD_A64, .imm_op = MI_NOP, .fp_imm_kind = FP_IMM_G2F, .fp_imm_op = MI_A64_FMOV_IMM, .g2f_op = MI_A64_FMOV_G2F,
    .min_spill_size = 4u, .cs_fp_max_preserved_bytes = 8u,
    .direct_slot_disp_max = 15800u, .direct_fp_slot_disp_max = 15800u,
    .direct_subword_disp_max = 3700u, .slot_direct_flags = SLOT_DIR_NO_DYN_OVERALIGN,
    .imm_remat_rule = REMAT_IMM_A64, .sym_addr_remat_op = MI_A64_SYM_ADDR,
    .allow_fp_imm_remat = true, .sym_addr_remat_use_max = 8u, .sym_addr_remat_cost2 = true,
    .preserve_hoisted_cost2_remat = true, .allow_cold_call_split = true
};

static const ArchRegDesc DESC_X64_SYSV = {
    .gp_pool = X64_GP_REGS, .gp_pool_len = NUM_X64_GP_REGS,
    .fp_pool = X64_FP_REGS, .fp_pool_len = NUM_X64_FP_REGS,
    .fp_reclaim_reg = X64_RBP, .fp_omit = FP_OMIT_X64,
    .callee_saved_gp_mask = REG_BIT(X64_RBX) | REG_RANGE(X64_R12, X64_R15),
    .call_clobber_mask = REG_BIT(X64_RAX) | REG_BIT(X64_RCX) | REG_BIT(X64_RDX) | REG_BIT(X64_RSI) | REG_BIT(X64_RDI) |
        REG_RANGE(X64_R8, X64_R11) | REG_RANGE(X64_XMM(0), X64_XMM(15)),
    .valid_preg_mask = REG_RANGE(0, 15) | REG_RANGE(32, 47),
    .gp_scratch = { X64_SCRATCH_GP0, X64_SCRATCH_GP1, MREG_NONE }, .gp_scratch_count = 2u,
    .fp_scratch = { X64_SCRATCH_FP1, X64_SCRATCH_FP2, MREG_NONE },
    .addr_tmp_gp = X64_SCRATCH_GP1, .pcopy_cyc_gp = X64_SCRATCH_GP1, .pcopy_slot_gp = X64_SCRATCH_GP0,
    .pcopy_cyc_fp = X64_SCRATCH_FP2, .pcopy_slot_fp = X64_SCRATCH_FP1,
    .imm_kind = IMM_LOAD_OP_U32_OR_64, .imm_op = MI_X64_MOV_RI, .fp_imm_kind = FP_IMM_DIRECT, .fp_imm_op = MI_X64_MOVX_RI,
    .min_spill_size = 4u, .direct_slot_disp_max = UINT32_MAX, .direct_fp_slot_disp_max = UINT32_MAX,
    .imm_remat_rule = REMAT_IMM_X64, .sym_addr_remat_op = MI_X64_SYM_ADDR, .sym_addr_remat_off_max = -1,
    .allow_fp_imm_remat = true, .fp_imm_remat_cost2 = true,
    .sym_addr_remat_use_max = 8u, .sym_addr_remat_cost2 = true,
    .preserve_hoisted_cost2_remat = true, .allow_cold_call_split = true
};

static const ArchRegDesc DESC_X64_WIN = {
    .gp_pool = X64_WIN_GP_REGS, .gp_pool_len = NUM_X64_WIN_GP_REGS,
    .fp_pool = X64_FP_REGS, .fp_pool_len = NUM_X64_FP_REGS,
    .fp_reclaim_reg = X64_RBP, .fp_omit = FP_OMIT_X64,
    .callee_saved_gp_mask = REG_BIT(X64_RBX) | REG_BIT(X64_RSI) | REG_BIT(X64_RDI) | REG_RANGE(X64_R12, X64_R15),
    .callee_saved_fp_mask = REG_RANGE(X64_XMM(6), X64_XMM(15)),
    .call_clobber_mask = REG_BIT(X64_RAX) | REG_BIT(X64_RCX) | REG_BIT(X64_RDX) |
        REG_RANGE(X64_R8, X64_R11) | REG_RANGE(X64_XMM(0), X64_XMM(5)),
    .valid_preg_mask = REG_RANGE(0, 15) | REG_RANGE(32, 47),
    .gp_scratch = { X64_SCRATCH_GP0, X64_SCRATCH_GP1, MREG_NONE }, .gp_scratch_count = 2u,
    .fp_scratch = { X64_SCRATCH_FP1, X64_SCRATCH_FP2, MREG_NONE },
    .addr_tmp_gp = X64_SCRATCH_GP1, .pcopy_cyc_gp = X64_SCRATCH_GP1, .pcopy_slot_gp = X64_SCRATCH_GP0,
    .pcopy_cyc_fp = X64_SCRATCH_FP2, .pcopy_slot_fp = X64_SCRATCH_FP1,
    .imm_kind = IMM_LOAD_OP_U32_OR_64, .imm_op = MI_X64_MOV_RI, .fp_imm_kind = FP_IMM_DIRECT, .fp_imm_op = MI_X64_MOVX_RI,
    .min_spill_size = 4u, .cs_fp_max_preserved_bytes = 16u,
    .direct_slot_disp_max = UINT32_MAX, .direct_fp_slot_disp_max = UINT32_MAX,
    .imm_remat_rule = REMAT_IMM_X64, .sym_addr_remat_op = MI_X64_SYM_ADDR, .sym_addr_remat_off_max = -1,
    .allow_fp_imm_remat = true, .fp_imm_remat_cost2 = true,
    .sym_addr_remat_use_max = 8u, .sym_addr_remat_cost2 = true,
    .preserve_hoisted_cost2_remat = true, .allow_cold_call_split = true
};

static const ArchRegDesc DESC_X64_SYSV_AVX512 = {
    .gp_pool = X64_GP_REGS, .gp_pool_len = NUM_X64_GP_REGS,
    .fp_pool = X64_FP_REGS_AVX512, .fp_pool_len = NUM_X64_FP_REGS_AVX512,
    .fp_reclaim_reg = X64_RBP, .fp_omit = FP_OMIT_X64,
    .callee_saved_gp_mask = REG_BIT(X64_RBX) | REG_RANGE(X64_R12, X64_R15),
    .call_clobber_mask = REG_BIT(X64_RAX) | REG_BIT(X64_RCX) | REG_BIT(X64_RDX) | REG_BIT(X64_RSI) | REG_BIT(X64_RDI) |
        REG_RANGE(X64_R8, X64_R11) | REG_RANGE(X64_XMM(0), X64_XMM(31)),
    .valid_preg_mask = REG_RANGE(0, 15) | REG_RANGE(32, 63),
    .gp_scratch = { X64_SCRATCH_GP0, X64_SCRATCH_GP1, MREG_NONE }, .gp_scratch_count = 2u,
    .fp_scratch = { X64_SCRATCH_FP1, X64_SCRATCH_FP2, MREG_NONE },
    .addr_tmp_gp = X64_SCRATCH_GP1, .pcopy_cyc_gp = X64_SCRATCH_GP1, .pcopy_slot_gp = X64_SCRATCH_GP0,
    .pcopy_cyc_fp = X64_SCRATCH_FP2, .pcopy_slot_fp = X64_SCRATCH_FP1,
    .imm_kind = IMM_LOAD_OP_U32_OR_64, .imm_op = MI_X64_MOV_RI, .fp_imm_kind = FP_IMM_DIRECT, .fp_imm_op = MI_X64_MOVX_RI,
    .min_spill_size = 4u, .direct_slot_disp_max = UINT32_MAX, .direct_fp_slot_disp_max = UINT32_MAX,
    .imm_remat_rule = REMAT_IMM_X64, .sym_addr_remat_op = MI_X64_SYM_ADDR, .sym_addr_remat_off_max = -1,
    .allow_fp_imm_remat = true, .fp_imm_remat_cost2 = true,
    .sym_addr_remat_use_max = 8u, .sym_addr_remat_cost2 = true,
    .preserve_hoisted_cost2_remat = true, .allow_cold_call_split = true
};

static const ArchRegDesc DESC_X64_WIN_AVX512 = {
    .gp_pool = X64_WIN_GP_REGS, .gp_pool_len = NUM_X64_WIN_GP_REGS,
    .fp_pool = X64_WIN_FP_REGS_AVX512, .fp_pool_len = NUM_X64_WIN_FP_REGS_AVX512,
    .fp_reclaim_reg = X64_RBP, .fp_omit = FP_OMIT_X64,
    .callee_saved_gp_mask = REG_BIT(X64_RBX) | REG_BIT(X64_RSI) | REG_BIT(X64_RDI) | REG_RANGE(X64_R12, X64_R15),
    .callee_saved_fp_mask = REG_RANGE(X64_XMM(6), X64_XMM(15)),
    .call_clobber_mask = REG_BIT(X64_RAX) | REG_BIT(X64_RCX) | REG_BIT(X64_RDX) |
        REG_RANGE(X64_R8, X64_R11) | REG_RANGE(X64_XMM(0), X64_XMM(5)) | REG_RANGE(X64_XMM(16), X64_XMM(31)),
    .valid_preg_mask = REG_RANGE(0, 15) | REG_RANGE(32, 63),
    .gp_scratch = { X64_SCRATCH_GP0, X64_SCRATCH_GP1, MREG_NONE }, .gp_scratch_count = 2u,
    .fp_scratch = { X64_SCRATCH_FP1, X64_SCRATCH_FP2, MREG_NONE },
    .addr_tmp_gp = X64_SCRATCH_GP1, .pcopy_cyc_gp = X64_SCRATCH_GP1, .pcopy_slot_gp = X64_SCRATCH_GP0,
    .pcopy_cyc_fp = X64_SCRATCH_FP2, .pcopy_slot_fp = X64_SCRATCH_FP1,
    .imm_kind = IMM_LOAD_OP_U32_OR_64, .imm_op = MI_X64_MOV_RI, .fp_imm_kind = FP_IMM_DIRECT, .fp_imm_op = MI_X64_MOVX_RI,
    .min_spill_size = 4u, .cs_fp_max_preserved_bytes = 16u,
    .direct_slot_disp_max = UINT32_MAX, .direct_fp_slot_disp_max = UINT32_MAX,
    .imm_remat_rule = REMAT_IMM_X64, .sym_addr_remat_op = MI_X64_SYM_ADDR, .sym_addr_remat_off_max = -1,
    .allow_fp_imm_remat = true, .fp_imm_remat_cost2 = true,
    .sym_addr_remat_use_max = 8u, .sym_addr_remat_cost2 = true,
    .preserve_hoisted_cost2_remat = true, .allow_cold_call_split = true
};

static const ArchRegDesc DESC_I386 = {
    .gp_pool = I386_GP_REGS, .gp_pool_len = NUM_I386_GP_REGS,
    .fp_pool = I386_FP_REGS, .fp_pool_len = NUM_I386_FP_REGS,
    .fp_reclaim_reg = MREG_NONE,
    .callee_saved_gp_mask = REG_BIT(X64_RBX) | REG_BIT(X64_RSI) | REG_BIT(X64_RDI),
    .call_clobber_mask = REG_BIT(X64_RAX) | REG_BIT(X64_RCX) | REG_BIT(X64_RDX) | REG_RANGE(X64_XMM(0), X64_XMM(7)),
    .valid_preg_mask = REG_RANGE(0, 7) | REG_RANGE(32, 39),
    .gp_scratch = { I386_SCRATCH_GP0, I386_SCRATCH_GP1, MREG_NONE }, .gp_scratch_count = 2u,
    .fp_scratch = { I386_SCRATCH_FP0, I386_SCRATCH_FP1, I386_SCRATCH_FP2 },
    .addr_tmp_gp = I386_SCRATCH_GP1, .pcopy_cyc_gp = I386_SCRATCH_GP0, .pcopy_slot_gp = I386_SCRATCH_GP1,
    .pcopy_cyc_fp = I386_SCRATCH_FP2, .pcopy_slot_fp = I386_SCRATCH_FP1,
    .imm_kind = IMM_LOAD_OP_U32, .imm_op = MI_X64_MOV_RI, .fp_imm_kind = FP_IMM_DIRECT, .fp_imm_op = MI_RV32_LOAD_IMM_F64,
    .min_spill_size = 4u, .direct_slot_disp_max = UINT32_MAX, .direct_fp_slot_disp_max = UINT32_MAX,
    .imm_remat_rule = REMAT_IMM_ANY, .sym_addr_remat_op = MI_X64_SYM_ADDR, .sym_addr_remat_off_max = -1,
    .sym_addr_remat_cost2 = true
};

static const ArchRegDesc DESC_RV32 = {
    .gp_pool = RV32_GP_REGS, .gp_pool_len = NUM_RV32_GP_REGS,
    .gp_pool_nofp = RV32_GP_REGS_S0, .gp_pool_nofp_len = NUM_RV32_GP_REGS_S0,
    .fp_pool = RV32_FP_REGS, .fp_pool_len = NUM_RV32_FP_REGS,
    .fp_reclaim_reg = RV32_S0, .fp_omit = FP_OMIT_RV32_SMALL,
    .callee_saved_gp_mask = REG_BIT(RV32_S0) | REG_BIT(RV32_S1) | REG_RANGE(RV32_GP(18), RV32_GP(27)),
    .callee_saved_fp_mask = REG_BIT(RV32_FP(8)) | REG_BIT(RV32_FP(9)) | REG_RANGE(RV32_FP(18), RV32_FP(27)),
    .call_clobber_mask = REG_BIT(RV32_RA) | REG_RANGE(RV32_T0, RV32_T2) | REG_RANGE(RV32_A0, RV32_A7) | REG_RANGE(RV32_T3, RV32_T6) |
        REG_RANGE(RV32_FP(0), RV32_FP(7)) | REG_RANGE(RV32_FP(10), RV32_FP(17)) | REG_RANGE(RV32_FP(28), RV32_FP(31)),
    .valid_preg_mask = UINT64_MAX,
    .gp_scratch = { RV32_SCRATCH_GP0, RV32_SCRATCH_GP1, RV32_SCRATCH_GP2 }, .gp_scratch_count = 3u,
    .fp_scratch = { RV32_SCRATCH_FP0, RV32_SCRATCH_FP1, RV32_SCRATCH_FP2 },
    .addr_tmp_gp = RV32_SCRATCH_GP1, .pcopy_cyc_gp = RV32_SCRATCH_GP0, .pcopy_slot_gp = RV32_SCRATCH_GP2,
    .pcopy_cyc_fp = RV32_SCRATCH_FP2, .pcopy_slot_fp = RV32_SCRATCH_FP1,
    .imm_kind = IMM_LOAD_OP_SEXT32, .imm_op = MI_RV32_LI,
    .fp_imm_kind = FP_IMM_DIRECT_F64_ONLY, .fp_imm_op = MI_RV32_LOAD_IMM_F64, .g2f_op = MI_RV32_FMV_W_X,
    .min_spill_size = 4u, .cs_fp_max_preserved_bytes = 8u,
    .direct_slot_disp_max = 1800u, .direct_fp_slot_disp_max = 1800u, .prime_cs_prefix = 6u,
    .imm_remat_rule = REMAT_IMM_RV, .sym_addr_remat_op = MI_RV32_SYM_ADDR,
    .sym_addr_remat_use_max = 8u, .frame_addr_cost2_lim = 2000u,
    .sym_addr_remat_cost2 = true, .preserve_hoisted_cost2_remat = true, .allow_cold_call_split = true
};

static const ArchRegDesc DESC_RV32EC = {
    .gp_pool = RV32EC_GP_REGS, .gp_pool_len = NUM_RV32EC_GP_REGS,
    .gp_pool_nofp = RV32EC_GP_REGS_S0, .gp_pool_nofp_len = NUM_RV32EC_GP_REGS_S0,
    .fp_reclaim_reg = RV32_S0, .fp_omit = FP_OMIT_RV32_SMALL,
    .callee_saved_gp_mask = REG_BIT(RV32_S0) | REG_BIT(RV32_S1),
    .call_clobber_mask = REG_BIT(RV32_RA) | REG_RANGE(RV32_T0, RV32_T2) | REG_RANGE(RV32_A0, RV32_A5),
    .valid_preg_mask = REG_RANGE(0, 15),
    .gp_scratch = { RV32_T0, RV32_T1, RV32_T2 }, .gp_scratch_count = 3u,
    .fp_scratch = { MREG_NONE, MREG_NONE, MREG_NONE },
    .addr_tmp_gp = RV32_T1, .pcopy_cyc_gp = RV32_T0, .pcopy_slot_gp = RV32_T2,
    .pcopy_cyc_fp = MREG_NONE, .pcopy_slot_fp = MREG_NONE,
    .imm_kind = IMM_LOAD_OP_SEXT32, .imm_op = MI_RV32_LI,
    .min_spill_size = 4u, .direct_slot_disp_max = 1950u,
    .imm_remat_rule = REMAT_IMM_RV, .sym_addr_remat_op = MI_RV32_SYM_ADDR,
    .sym_addr_remat_use_max = 8u, .frame_addr_cost2_lim = 2000u, .sym_addr_remat_cost2 = true
};

static const ArchRegDesc DESC_RV64 = {
    .gp_pool = RV32_GP_REGS, .gp_pool_len = NUM_RV32_GP_REGS,
    .fp_pool = RV32_FP_REGS, .fp_pool_len = NUM_RV32_FP_REGS,
    .fp_reclaim_reg = MREG_NONE,
    .callee_saved_gp_mask = REG_BIT(RV32_S1) | REG_RANGE(RV32_GP(18), RV32_GP(27)),
    .callee_saved_fp_mask = REG_BIT(RV32_FP(8)) | REG_BIT(RV32_FP(9)) | REG_RANGE(RV32_FP(18), RV32_FP(27)),
    .call_clobber_mask = REG_BIT(RV32_RA) | REG_RANGE(RV32_T0, RV32_T2) | REG_RANGE(RV32_A0, RV32_A7) | REG_RANGE(RV32_T3, RV32_T6) |
        REG_RANGE(RV32_FP(0), RV32_FP(7)) | REG_RANGE(RV32_FP(10), RV32_FP(17)) | REG_RANGE(RV32_FP(28), RV32_FP(31)),
    .valid_preg_mask = UINT64_MAX,
    .gp_scratch = { RV32_SCRATCH_GP0, RV32_SCRATCH_GP1, RV32_SCRATCH_GP2 }, .gp_scratch_count = 3u,
    .fp_scratch = { RV32_SCRATCH_FP0, RV32_SCRATCH_FP1, RV32_SCRATCH_FP2 },
    .addr_tmp_gp = RV32_SCRATCH_GP1, .pcopy_cyc_gp = RV32_SCRATCH_GP0, .pcopy_slot_gp = RV32_SCRATCH_GP2,
    .pcopy_cyc_fp = RV32_SCRATCH_FP2, .pcopy_slot_fp = RV32_SCRATCH_FP1,
    .imm_kind = IMM_LOAD_OP_SEXT32_64, .imm_op = MI_RV32_LI, .g2f_op = MI_RV32_FMV_W_X,
    .min_spill_size = 4u, .cs_fp_max_preserved_bytes = 8u,
    .direct_slot_disp_max = 1700u, .direct_fp_slot_disp_max = 1700u, .prime_cs_prefix = 6u,
    .imm_remat_rule = REMAT_IMM_RV, .sym_addr_remat_op = MI_RV32_SYM_ADDR,
    .sym_addr_remat_use_max = 8u, .sym_addr_remat_cost2 = true,
    .preserve_hoisted_cost2_remat = true, .allow_cold_call_split = true
};

static const ArchRegDesc DESC_LOONGARCH64 = {
    .gp_pool = LA64_GP_REGS, .gp_pool_len = NUM_LA64_GP_REGS,
    .fp_pool = LA64_FP_REGS, .fp_pool_len = NUM_LA64_FP_REGS,
    .fp_reclaim_reg = MREG_NONE,
    .callee_saved_gp_mask = REG_BIT(RV32_S1) | REG_RANGE(RV32_GP(18), RV32_GP(25)),
    .callee_saved_fp_mask = REG_BIT(RV32_FP(8)) | REG_BIT(RV32_FP(9)) | REG_RANGE(RV32_FP(18), RV32_FP(23)),
    .call_clobber_mask = REG_BIT(RV32_RA) | REG_RANGE(RV32_T0, RV32_T2) | REG_RANGE(RV32_A0, RV32_A7) | REG_RANGE(RV32_T3, RV32_T6) |
        REG_RANGE(RV32_FP(0), RV32_FP(7)) | REG_RANGE(RV32_FP(10), RV32_FP(17)) | REG_RANGE(RV32_FP(28), RV32_FP(31)),
    .valid_preg_mask = UINT64_MAX,
    .gp_scratch = { RV32_SCRATCH_GP0, RV32_SCRATCH_GP1, RV32_SCRATCH_GP2 }, .gp_scratch_count = 3u,
    .fp_scratch = { RV32_SCRATCH_FP0, RV32_SCRATCH_FP1, RV32_SCRATCH_FP2 },
    .addr_tmp_gp = RV32_SCRATCH_GP1, .pcopy_cyc_gp = RV32_SCRATCH_GP0, .pcopy_slot_gp = RV32_SCRATCH_GP2,
    .pcopy_cyc_fp = RV32_SCRATCH_FP2, .pcopy_slot_fp = RV32_SCRATCH_FP1,
    .imm_kind = IMM_LOAD_OP_SEXT32_64, .imm_op = MI_RV32_LI, .g2f_op = MI_RV32_FMV_W_X,
    .min_spill_size = 4u, .cs_fp_max_preserved_bytes = 8u,
    .direct_slot_disp_max = 1700u, .direct_fp_slot_disp_max = 1700u,
    .imm_remat_rule = REMAT_IMM_S12,
    .sym_addr_remat_cost2 = true, .preserve_hoisted_cost2_remat = true, .allow_cold_call_split = true
};

static const ArchRegDesc DESC_PPC32 = {
    .gp_pool = PPC_GP_REGS, .gp_pool_len = NUM_PPC_GP_REGS,
    .fp_pool = PPC_FP_REGS, .fp_pool_len = NUM_PPC_FP_REGS,
    .fp_reclaim_reg = PPC_FP_REG, .fp_omit = FP_OMIT_PPC,
    .callee_saved_gp_mask = REG_RANGE(PPC_GP(14), PPC_GP(30)),
    .callee_saved_fp_mask = REG_RANGE(PPC_FP(14), PPC_FP(31)),
    .call_clobber_mask = REG_BIT(PPC_R0) | REG_RANGE(PPC_R3, PPC_R12) | REG_RANGE(PPC_FP(0), PPC_FP(13)),
    .valid_preg_mask = UINT64_MAX,
    .gp_scratch = { PPC_SCRATCH_GP0, PPC_SCRATCH_GP1, PPC_SCRATCH_GP2 }, .gp_scratch_count = 3u,
    .fp_scratch = { PPC_SCRATCH_FP0, PPC_SCRATCH_FP1, PPC_SCRATCH_FP2 },
    .addr_tmp_gp = PPC_SCRATCH_GP1, .pcopy_cyc_gp = PPC_SCRATCH_GP0, .pcopy_slot_gp = PPC_SCRATCH_GP1,
    .pcopy_cyc_fp = PPC_SCRATCH_FP2, .pcopy_slot_fp = PPC_SCRATCH_FP1,
    .imm_kind = IMM_LOAD_OP_SEXT32, .imm_op = MI_PPC_LI, .fp_imm_kind = FP_IMM_DIRECT, .fp_imm_op = MI_PPC_LOAD_IMM_FP,
    .min_spill_size = 4u, .cs_fp_max_preserved_bytes = 8u,
    .direct_slot_disp_max = 32000u, .direct_fp_slot_disp_max = 32000u,
    .imm_remat_rule = REMAT_IMM_PPC, .preserve_hoisted_cost2_remat = true
};

static const ArchRegDesc DESC_PPC64 = {
    .gp_pool = PPC_GP_REGS, .gp_pool_len = NUM_PPC_GP_REGS,
    .fp_pool = PPC64_FP_REGS, .fp_pool_len = NUM_PPC64_FP_REGS,
    .fp_reclaim_reg = PPC_FP_REG, .fp_omit = FP_OMIT_PPC,
    .callee_saved_gp_mask = REG_RANGE(PPC_GP(14), PPC_GP(30)),
    .callee_saved_fp_mask = REG_RANGE(PPC_FP(14), PPC_FP(31)),
    .call_clobber_mask = REG_BIT(PPC_R0) | REG_RANGE(PPC_R3, PPC_R12) | REG_RANGE(PPC_FP(0), PPC_FP(13)),
    .valid_preg_mask = UINT64_MAX,
    .gp_scratch = { PPC_SCRATCH_GP0, PPC_SCRATCH_GP1, PPC_SCRATCH_GP2 }, .gp_scratch_count = 3u,
    .fp_scratch = { PPC64_SCRATCH_FP0, PPC64_SCRATCH_FP1, PPC64_SCRATCH_FP2 },
    .addr_tmp_gp = PPC_SCRATCH_GP1, .pcopy_cyc_gp = PPC_SCRATCH_GP0, .pcopy_slot_gp = PPC_SCRATCH_GP1,
    .pcopy_cyc_fp = PPC64_SCRATCH_FP2, .pcopy_slot_fp = PPC64_SCRATCH_FP1,
    .imm_kind = IMM_LOAD_OP_SEXT32_64, .imm_op = MI_PPC_LI, .fp_imm_kind = FP_IMM_DIRECT, .fp_imm_op = MI_PPC_LOAD_IMM_FP,
    .min_spill_size = 4u, .min_gp_spill_bytes = 8u, .cs_fp_max_preserved_bytes = 8u,
    .direct_slot_disp_max = 32000u, .direct_fp_slot_disp_max = 32000u, .slot_direct_flags = SLOT_DIR_NO_FP_VEC16,
    .imm_remat_rule = REMAT_IMM_PPC, .preserve_hoisted_cost2_remat = true, .allow_cold_call_split = true
};

static const ArchRegDesc DESC_AVR = {
    .gp_pool = AVR_GP_REGS, .gp_pool_len = NUM_AVR_GP_REGS, .fp_reclaim_reg = MREG_NONE,
    .callee_saved_gp_mask = REG_RANGE(AVR_PAIR(1), AVR_PAIR(8)),
    .call_clobber_mask = REG_BIT(AVR_R0R1) | REG_RANGE(AVR_R18R19, AVR_R24R25) | REG_BIT(AVR_X) | REG_BIT(AVR_Z),
    .valid_preg_mask = REG_RANGE(0, 15),
    .gp_scratch = { AVR_SCRATCH_GP0, AVR_SCRATCH_GP1, AVR_SCRATCH_GP2 }, .gp_scratch_count = 3u,
    .fp_scratch = { MREG_NONE, MREG_NONE, MREG_NONE },
    .addr_tmp_gp = AVR_SCRATCH_GP1, .pcopy_cyc_gp = AVR_SCRATCH_GP0, .pcopy_slot_gp = AVR_SCRATCH_GP1,
    .pcopy_cyc_fp = MREG_NONE, .pcopy_slot_fp = MREG_NONE,
    .imm_kind = IMM_LOAD_OP_U16, .imm_op = MI_AVR_LI,
    .min_spill_size = 2u, .fixed_spill_align = 1u, .direct_slot_disp_max = 60u,
    .imm_remat_rule = REMAT_IMM_ANY
};

static const ArchRegDesc DESC_MSP430 = {
    .gp_pool = MSP_GP_REGS, .gp_pool_len = NUM_MSP_GP_REGS, .fp_reclaim_reg = MREG_NONE,
    .callee_saved_gp_mask = REG_RANGE(MSP_R5, MSP_R10),
    .call_clobber_mask = REG_RANGE(MSP_R11, MSP_R15),
    .valid_preg_mask = REG_RANGE(0, 15),
    .gp_scratch = { MSP_SCRATCH_GP0, MSP_SCRATCH_GP1, MSP_SCRATCH_GP2 }, .gp_scratch_count = 3u,
    .fp_scratch = { MREG_NONE, MREG_NONE, MREG_NONE },
    .addr_tmp_gp = MSP_SCRATCH_GP1, .pcopy_cyc_gp = MSP_SCRATCH_GP0, .pcopy_slot_gp = MSP_SCRATCH_GP1,
    .pcopy_cyc_fp = MREG_NONE, .pcopy_slot_fp = MREG_NONE,
    .imm_kind = IMM_LOAD_OP_U16, .imm_op = MI_AVR_LI,
    .min_spill_size = 2u, .fixed_spill_align = 2u, .direct_slot_disp_max = UINT32_MAX,
    .imm_remat_rule = REMAT_IMM_ANY
};

static const ArchRegDesc DESC_M68K = {
    .gp_pool = M68K_GP_REGS, .gp_pool_len = NUM_M68K_GP_REGS,
    .fp_pool = M68K_FP_REGS, .fp_pool_len = NUM_M68K_FP_REGS, .fp_reclaim_reg = MREG_NONE,
    .callee_saved_gp_mask = REG_RANGE(M68K_D2, M68K_D7),
    .callee_saved_fp_mask = REG_RANGE(M68K_FP(2), M68K_FP(7)),
    .call_clobber_mask = REG_BIT(M68K_D0) | REG_BIT(M68K_D1) | REG_BIT(M68K_A0) | REG_BIT(M68K_A1) |
        REG_BIT(M68K_FP(0)) | REG_BIT(M68K_FP(1)),
    .valid_preg_mask = REG_RANGE(0, 15) | REG_RANGE(32, 39),
    .gp_scratch = { M68K_SCRATCH_GP0, M68K_SCRATCH_GP1, M68K_SCRATCH_GP2 }, .gp_scratch_count = 3u,
    .fp_scratch = { M68K_SCRATCH_FP0, M68K_SCRATCH_FP1, M68K_SCRATCH_FP2 },
    .addr_tmp_gp = M68K_SCRATCH_GP1, .pcopy_cyc_gp = M68K_SCRATCH_GP0, .pcopy_slot_gp = M68K_SCRATCH_GP1,
    .pcopy_cyc_fp = M68K_SCRATCH_FP2, .pcopy_slot_fp = M68K_SCRATCH_FP1,
    .imm_kind = IMM_LOAD_OP_SEXT32, .imm_op = MI_T2_LI, .fp_imm_kind = FP_IMM_DIRECT, .fp_imm_op = MI_T2_LOAD_IMM_FP,
    .min_spill_size = 4u, .cs_fp_max_preserved_bytes = 8u,
    .direct_slot_disp_max = 32000u, .direct_fp_slot_disp_max = 32000u,
    .imm_remat_rule = REMAT_IMM_ANY
};

static const ArchRegDesc DESC_SPARC32 = {
    .gp_pool = SPARC_GP_REGS, .gp_pool_len = NUM_SPARC_GP_REGS,
    .fp_pool = SPARC_FP_REGS, .fp_pool_len = NUM_SPARC_FP_REGS, .fp_reclaim_reg = MREG_NONE,
    .call_clobber_mask = REG_RANGE(SPARC_G1, SPARC_G4) | REG_RANGE(SPARC_O(0), SPARC_O(5)) | REG_BIT(SPARC_O7) |
        REG_EVEN_MASK(SPARC_F(0), SPARC_F(30)),
    .valid_preg_mask = UINT64_MAX,
    .gp_scratch = { SPARC_SCRATCH_GP0, SPARC_SCRATCH_GP1, SPARC_SCRATCH_GP2 }, .gp_scratch_count = 3u,
    .fp_scratch = { SPARC_SCRATCH_FP0, SPARC_SCRATCH_FP1, SPARC_SCRATCH_FP2 },
    .addr_tmp_gp = SPARC_SCRATCH_GP1, .pcopy_cyc_gp = SPARC_SCRATCH_GP0, .pcopy_slot_gp = SPARC_SCRATCH_GP1,
    .pcopy_cyc_fp = SPARC_SCRATCH_FP2, .pcopy_slot_fp = SPARC_SCRATCH_FP1,
    .imm_kind = IMM_LOAD_OP_SEXT32, .imm_op = MI_T2_LI, .fp_imm_kind = FP_IMM_DIRECT, .fp_imm_op = MI_T2_LOAD_IMM_FP,
    .min_spill_size = 4u, .direct_slot_disp_max = 3900u, .direct_fp_slot_disp_max = 3900u,
    .fp_alias_mode = FP_ALIAS_EVEN_PAIR,
    .imm_remat_rule = REMAT_IMM_SPARC32, .preserve_hoisted_cost2_remat = true
};

static const ArchRegDesc DESC_SPARC64 = {
    .gp_pool = SPARC_GP_REGS, .gp_pool_len = NUM_SPARC_GP_REGS,
    .fp_pool = SPARC_FP_REGS, .fp_pool_len = NUM_SPARC_FP_REGS, .fp_reclaim_reg = MREG_NONE,
    .call_clobber_mask = REG_RANGE(SPARC_G1, SPARC_G4) | REG_RANGE(SPARC_O(0), SPARC_O(5)) | REG_BIT(SPARC_O7) |
        REG_EVEN_MASK(SPARC_F(0), SPARC_F(30)),
    .valid_preg_mask = UINT64_MAX,
    .gp_scratch = { SPARC_SCRATCH_GP0, SPARC_SCRATCH_GP1, SPARC_SCRATCH_GP2 }, .gp_scratch_count = 3u,
    .fp_scratch = { SPARC_SCRATCH_FP0, SPARC_SCRATCH_FP1, SPARC_SCRATCH_FP2 },
    .addr_tmp_gp = SPARC_SCRATCH_GP1, .pcopy_cyc_gp = SPARC_SCRATCH_GP0, .pcopy_slot_gp = SPARC_SCRATCH_GP1,
    .pcopy_cyc_fp = SPARC_SCRATCH_FP2, .pcopy_slot_fp = SPARC_SCRATCH_FP1,
    .imm_kind = IMM_LOAD_OP_SEXT32_64, .imm_op = MI_T2_LI, .fp_imm_kind = FP_IMM_DIRECT, .fp_imm_op = MI_T2_LOAD_IMM_FP,
    .min_spill_size = 4u, .direct_slot_disp_max = 1800u, .direct_fp_slot_disp_max = 1800u,
    .fp_alias_mode = FP_ALIAS_EVEN_PAIR,
    .imm_remat_rule = REMAT_IMM_SPARC64, .preserve_hoisted_cost2_remat = true, .allow_cold_call_split = true
};

static const ArchRegDesc DESC_MIPS32 = {
    .gp_pool = MIPS32_GP_REGS, .gp_pool_len = NUM_MIPS32_GP_REGS,
    .fp_pool = MIPS32_FP_REGS, .fp_pool_len = NUM_MIPS32_FP_REGS, .fp_reclaim_reg = MREG_NONE,
    .callee_saved_gp_mask = REG_RANGE(MIPS_GP(16), MIPS_GP(23)),
    .callee_saved_fp_mask = REG_RANGE(MIPS_FP(20), MIPS_FP(30)),
    .call_clobber_mask = REG_BIT(MIPS_AT) | REG_RANGE(MIPS_V0, MIPS_SCRATCH_GP1) | REG_BIT(MIPS_T8) | REG_BIT(MIPS_T9) |
        REG_BIT(MIPS_RA) | REG_EVEN_MASK(MIPS_FP(0), MIPS_FP(18)),
    .valid_preg_mask = UINT64_MAX,
    .gp_scratch = { MIPS_SCRATCH_GP0, MIPS_SCRATCH_GP1, MIPS_SCRATCH_GP2 }, .gp_scratch_count = 3u,
    .fp_scratch = { MIPS_SCRATCH_FP0, MIPS_SCRATCH_FP1, MIPS_SCRATCH_FP2 },
    .addr_tmp_gp = MIPS_SCRATCH_GP1, .pcopy_cyc_gp = MIPS_SCRATCH_GP0, .pcopy_slot_gp = MIPS_SCRATCH_GP1,
    .pcopy_cyc_fp = MIPS_SCRATCH_FP2, .pcopy_slot_fp = MIPS_SCRATCH_FP1,
    .imm_kind = IMM_LOAD_OP_SEXT32, .imm_op = MI_RV32_LI,
    .fp_imm_kind = FP_IMM_DIRECT_F64_ONLY, .fp_imm_op = MI_RV32_LOAD_IMM_F64, .g2f_op = MI_RV32_FMV_W_X,
    .min_spill_size = 4u, .cs_fp_max_preserved_bytes = 8u,
    .direct_slot_disp_max = 32000u, .direct_fp_slot_disp_max = 32000u,
    .fp_alias_mode = FP_ALIAS_EVEN_PAIR,
    .imm_remat_rule = REMAT_IMM_MIPS, .preserve_hoisted_cost2_remat = true
};

static const ArchRegDesc DESC_MIPS64 = {
    .gp_pool = MIPS32_GP_REGS, .gp_pool_len = NUM_MIPS32_GP_REGS,
    .fp_pool = MIPS64_FP_REGS, .fp_pool_len = NUM_MIPS64_FP_REGS,
    .fp_reclaim_reg = MIPS_FP_REG, .fp_omit = FP_OMIT_MIPS64,
    .callee_saved_gp_mask = REG_RANGE(MIPS_GP(16), MIPS_GP(23)),
    .callee_saved_fp_mask = REG_RANGE(MIPS_FP(24), MIPS_FP(31)),
    .call_clobber_mask = REG_BIT(MIPS_AT) | REG_RANGE(MIPS_V0, MIPS_SCRATCH_GP1) | REG_BIT(MIPS_T8) | REG_BIT(MIPS_T9) |
        REG_BIT(MIPS_RA) | REG_RANGE(MIPS_FP(0), MIPS_FP(23)),
    .valid_preg_mask = UINT64_MAX,
    .gp_scratch = { MIPS_SCRATCH_GP0, MIPS_SCRATCH_GP1, MIPS_SCRATCH_GP2 }, .gp_scratch_count = 3u,
    .fp_scratch = { MIPS64_SCRATCH_FP0, MIPS64_SCRATCH_FP1, MIPS64_SCRATCH_FP2 },
    .addr_tmp_gp = MIPS_SCRATCH_GP1, .pcopy_cyc_gp = MIPS_SCRATCH_GP0, .pcopy_slot_gp = MIPS_SCRATCH_GP1,
    .pcopy_cyc_fp = MIPS64_SCRATCH_FP2, .pcopy_slot_fp = MIPS64_SCRATCH_FP1,
    .imm_kind = IMM_LOAD_OP_SEXT32_64, .imm_op = MI_RV32_LI, .g2f_op = MI_RV32_FMV_W_X,
    .min_spill_size = 4u, .cs_fp_max_preserved_bytes = 8u,
    .direct_slot_disp_max = 32000u, .direct_fp_slot_disp_max = 3700u,
    .imm_remat_rule = REMAT_IMM_MIPS, .preserve_hoisted_cost2_remat = true, .allow_cold_call_split = true
};

static const ArchRegDesc DESC_S390X = {
    .gp_pool = S390_GP_REGS, .gp_pool_len = NUM_S390_GP_REGS,
    .fp_pool = S390_FP_REGS, .fp_pool_len = NUM_S390_FP_REGS,
    .fp_reclaim_reg = S390_FP_REG, .fp_omit = FP_OMIT_NO_DYN_VA,
    .callee_saved_gp_mask = REG_RANGE(S390_GP(6), S390_GP(13)),
    .callee_saved_fp_mask = REG_RANGE(S390_FP(8), S390_FP(15)),
    .call_clobber_mask = REG_RANGE(S390_R0, S390_R5) | REG_BIT(S390_LR) | REG_RANGE(S390_FP(0), S390_FP(7)),
    .valid_preg_mask = REG_RANGE(0, 15) | REG_RANGE(32, 47),
    .gp_scratch = { S390_SCRATCH_GP0, S390_SCRATCH_GP1, MREG_NONE }, .gp_scratch_count = 2u,
    .fp_scratch = { S390_SCRATCH_FP0, S390_SCRATCH_FP1, S390_SCRATCH_FP2 },
    .addr_tmp_gp = S390_SCRATCH_GP1, .pcopy_cyc_gp = S390_SCRATCH_GP0, .pcopy_slot_gp = S390_SCRATCH_GP1,
    .pcopy_cyc_fp = S390_SCRATCH_FP2, .pcopy_slot_fp = S390_SCRATCH_FP1,
    .imm_kind = IMM_LOAD_OP_SEXT32_64, .imm_op = MI_T2_LI, .fp_imm_kind = FP_IMM_DIRECT, .fp_imm_op = MI_T2_LOAD_IMM_FP,
    .min_spill_size = 4u, .cs_fp_max_preserved_bytes = 8u,
    .direct_slot_disp_max = 524000u, .direct_fp_slot_disp_max = 3800u,
    .imm_remat_rule = REMAT_IMM_S390X, .sym_addr_remat_op = MI_T2_SYM_ADDR, .sym_addr_remat_off_max = -1,
    .preserve_hoisted_cost2_remat = true
};

static const ArchRegDesc DESC_THUMB2 = {
    .gp_pool = T2_GP_REGS_T2, .gp_pool_len = NUM_T2_GP_REGS_T2,
    .fp_pool = T2_FP_REGS_T2, .fp_pool_len = NUM_T2_FP_REGS_T2,
    .fp_reclaim_reg = T2_FP_REG, .fp_omit = FP_OMIT_ARM_T2,
    .callee_saved_gp_mask = REG_RANGE(T2_R4, T2_R11) | REG_BIT(T2_LR),
    .callee_saved_fp_mask = REG_RANGE(T2_D(8), T2_D(15)) | REG_RANGE(56, 63),
    .call_clobber_mask = REG_RANGE(T2_R0, T2_R3) | REG_BIT(T2_R12) | REG_BIT(T2_LR) |
        REG_RANGE(T2_D(0), T2_D(7)) | REG_RANGE(48, 55),
    .valid_preg_mask = REG_RANGE(0, 15) | REG_RANGE(32, 63),
    .gp_scratch = { T2_SCRATCH_GP0, T2_SCRATCH_GP1, MREG_NONE }, .gp_scratch_count = 2u,
    .fp_scratch = { T2_SCRATCH_FP1, T2_SCRATCH_FP2, MREG_NONE },
    .addr_tmp_gp = T2_SCRATCH_GP0, .pcopy_cyc_gp = T2_SCRATCH_GP0, .pcopy_slot_gp = T2_SCRATCH_GP1,
    .pcopy_cyc_fp = T2_SCRATCH_FP2, .pcopy_slot_fp = T2_SCRATCH_FP1,
    .imm_kind = IMM_LOAD_OP_SEXT32, .imm_op = MI_T2_LI, .fp_imm_kind = FP_IMM_DIRECT, .fp_imm_op = MI_T2_LOAD_IMM_FP,
    .min_spill_size = 4u, .cs_fp_max_preserved_bytes = 8u,
    .direct_slot_disp_max = 4095u, .direct_fp_slot_disp_max = 1020u,
    .slot_direct_flags = SLOT_DIR_NO_DYN_VA_255, .fp_alias_mode = FP_ALIAS_LOW16, .prime_cs_prefix = 4u,
    .imm_remat_rule = REMAT_IMM_T2, .sym_addr_remat_op = MI_T2_SYM_ADDR, .sym_addr_remat_off_max = 32767,
    .allow_fp_imm_remat = true, .sym_addr_remat_use_max = 4u, .frame_addr_cost2_lim = 1000u,
    .sym_addr_remat_cost2 = true, .preserve_hoisted_cost2_remat = true, .allow_cold_call_split = true
};

static const ArchRegDesc DESC_ARM32 = {
    .gp_pool = T2_GP_REGS, .gp_pool_len = NUM_T2_GP_REGS,
    .fp_pool = T2_FP_REGS, .fp_pool_len = NUM_T2_FP_REGS,
    .fp_reclaim_reg = T2_FP_REG, .fp_omit = FP_OMIT_ARM_T2,
    .callee_saved_gp_mask = REG_RANGE(T2_R4, T2_R11) | REG_BIT(T2_LR),
    .callee_saved_fp_mask = REG_RANGE(T2_D(8), T2_D(15)),
    .call_clobber_mask = REG_RANGE(T2_R0, T2_R3) | REG_BIT(T2_R12) | REG_BIT(T2_LR) | REG_RANGE(T2_D(0), T2_D(7)),
    .valid_preg_mask = REG_RANGE(0, 15) | REG_RANGE(32, 47),
    .gp_scratch = { T2_SCRATCH_GP0, T2_SCRATCH_GP1, T2_SCRATCH_GP2 }, .gp_scratch_count = 3u,
    .fp_scratch = { T2_SCRATCH_FP0, T2_SCRATCH_FP1, T2_SCRATCH_FP2 },
    .addr_tmp_gp = T2_SCRATCH_GP0, .pcopy_cyc_gp = T2_SCRATCH_GP1, .pcopy_slot_gp = T2_SCRATCH_GP2,
    .pcopy_cyc_fp = T2_SCRATCH_FP2, .pcopy_slot_fp = T2_SCRATCH_FP1,
    .imm_kind = IMM_LOAD_OP_SEXT32, .imm_op = MI_T2_LI, .fp_imm_kind = FP_IMM_DIRECT, .fp_imm_op = MI_T2_LOAD_IMM_FP,
    .min_spill_size = 4u, .cs_fp_max_preserved_bytes = 8u,
    .direct_slot_disp_max = 4095u, .direct_fp_slot_disp_max = 1020u,
    .direct_subword_disp_max = 255u, .fp_alias_mode = FP_ALIAS_LOW16,
    .imm_remat_rule = REMAT_IMM_T2, .allow_fp_imm_remat = true, .fp_imm_remat_cost2 = true,
    .sym_addr_remat_cost2 = true, .preserve_hoisted_cost2_remat = true
};

static const ArchRegDesc DESC_THUMB1 = {
    .gp_pool = T1_GP_REGS, .gp_pool_len = NUM_T1_GP_REGS,
    .fp_reclaim_reg = T2_FP_REG, .fp_omit = FP_OMIT_NO_DYN_VA,
    .callee_saved_gp_mask = REG_RANGE(T2_R4, T2_R11),
    .call_clobber_mask = REG_RANGE(T2_R0, T2_R3) | REG_BIT(T2_R12),
    .valid_preg_mask = REG_RANGE(0, 15),
    .gp_scratch = { T2_SCRATCH_GP0, T2_SCRATCH_GP1, MREG_NONE }, .gp_scratch_count = 2u,
    .fp_scratch = { MREG_NONE, MREG_NONE, MREG_NONE },
    .addr_tmp_gp = T2_SCRATCH_GP0, .pcopy_cyc_gp = T2_SCRATCH_GP0, .pcopy_slot_gp = T2_SCRATCH_GP1,
    .pcopy_cyc_fp = MREG_NONE, .pcopy_slot_fp = MREG_NONE,
    .imm_kind = IMM_LOAD_OP_SEXT32, .imm_op = MI_T2_LI, .fp_imm_kind = FP_IMM_DIRECT, .fp_imm_op = MI_T2_LOAD_IMM_FP,
    .min_spill_size = 4u,
    .imm_remat_rule = REMAT_IMM_U8, .sym_addr_remat_op = MI_T2_SYM_ADDR, .sym_addr_remat_off_max = 32767,
    .sym_addr_remat_use_max = 8u, .frame_addr_cost2_lim = 1000u, .sym_addr_remat_cost2 = true,
    .preserve_hoisted_cost2_remat = true,
    .spill_gp_regs = T1_SPILL_GP_REGS, .spill_gp_regs_len = NUM_T1_SPILL_GP_REGS
};

static const ArchRegDesc DESC_XTENSA = {
    .gp_pool = XT_GP_REGS, .gp_pool_len = NUM_XT_GP_REGS,
    .fp_reclaim_reg = XT_FP, .fp_omit = FP_OMIT_NO_DYN_VA,
    .callee_saved_gp_mask = REG_RANGE(XT_A12, XT_A14),
    .call_clobber_mask = REG_BIT(XT_RA) | REG_RANGE(XT_A2, XT_SCRATCH_GP2),
    .valid_preg_mask = REG_RANGE(0, 15),
    .gp_scratch = { XT_SCRATCH_GP0, XT_SCRATCH_GP1, XT_SCRATCH_GP2 }, .gp_scratch_count = 3u,
    .fp_scratch = { MREG_NONE, MREG_NONE, MREG_NONE },
    .addr_tmp_gp = XT_SCRATCH_GP1, .pcopy_cyc_gp = XT_SCRATCH_GP0, .pcopy_slot_gp = XT_SCRATCH_GP2,
    .pcopy_cyc_fp = MREG_NONE, .pcopy_slot_fp = MREG_NONE,
    .imm_kind = IMM_LOAD_OP_SEXT32, .imm_op = MI_RV32_LI,
    .min_spill_size = 4u, .direct_slot_disp_max = 960u,
    .direct_subword_disp_max = 450u, .slot_direct_flags = SLOT_DIR_XTENSA_SUBW,
    .imm_remat_rule = REMAT_IMM_S12, .preserve_hoisted_cost2_remat = true
};

static const ArchRegDesc DESC_PIC = {
    .gp_pool = PIC_GP_REGS, .gp_pool_len = NUM_PIC_GP_REGS, .fp_reclaim_reg = MREG_NONE,
    .callee_saved_gp_mask = REG_RANGE(PIC_R4, PIC_R7),
    .call_clobber_mask = REG_RANGE(PIC_R0, PIC_R3) | REG_RANGE(PIC_T0, PIC_T2),
    .valid_preg_mask = REG_RANGE(0, 15),
    .gp_scratch = { PIC_SCRATCH_GP0, PIC_SCRATCH_GP1, PIC_SCRATCH_GP2 }, .gp_scratch_count = 3u,
    .fp_scratch = { MREG_NONE, MREG_NONE, MREG_NONE },
    .addr_tmp_gp = PIC_SCRATCH_GP1, .pcopy_cyc_gp = PIC_SCRATCH_GP0, .pcopy_slot_gp = PIC_SCRATCH_GP2,
    .pcopy_cyc_fp = MREG_NONE, .pcopy_slot_fp = MREG_NONE,
    .imm_kind = IMM_LOAD_OP_U16, .imm_op = MI_AVR_LI,
    .min_spill_size = 2u, .fixed_spill_align = 2u, .imm_remat_rule = REMAT_IMM_ANY
};

static const ArchRegDesc DESC_I8051 = {
    .gp_pool = I8051_GP_REGS, .gp_pool_len = NUM_I8051_GP_REGS, .fp_reclaim_reg = MREG_NONE,
    .callee_saved_gp_mask = REG_RANGE(I8051_R4, I8051_R9) | REG_BIT(I8051_R13),
    .call_clobber_mask = REG_RANGE(I8051_R0, I8051_R3) | REG_RANGE(I8051_R10, I8051_R12),
    .valid_preg_mask = REG_RANGE(0, 15),
    .gp_scratch = { I8051_SCRATCH_GP0, I8051_SCRATCH_GP1, I8051_SCRATCH_GP2 }, .gp_scratch_count = 3u,
    .fp_scratch = { MREG_NONE, MREG_NONE, MREG_NONE },
    .addr_tmp_gp = I8051_SCRATCH_GP1, .pcopy_cyc_gp = I8051_SCRATCH_GP0, .pcopy_slot_gp = I8051_SCRATCH_GP1,
    .pcopy_cyc_fp = MREG_NONE, .pcopy_slot_fp = MREG_NONE,
    .imm_kind = IMM_LOAD_OP_U16, .imm_op = MI_AVR_LI,
    .min_spill_size = 2u, .fixed_spill_align = 2u, .imm_remat_rule = REMAT_IMM_ANY
};

static const ArchRegDesc DESC_Z80 = {
    .gp_pool = Z80_GP_REGS, .gp_pool_len = NUM_Z80_GP_REGS, .fp_reclaim_reg = MREG_NONE,
    .callee_saved_gp_mask = REG_RANGE(Z80_R4, Z80_R9),
    .call_clobber_mask = REG_RANGE(Z80_R0, Z80_R3) | REG_RANGE(Z80_T0, Z80_T2),
    .valid_preg_mask = REG_RANGE(0, 14),
    .gp_scratch = { Z80_SCRATCH_GP0, Z80_SCRATCH_GP1, Z80_SCRATCH_GP2 }, .gp_scratch_count = 3u,
    .fp_scratch = { MREG_NONE, MREG_NONE, MREG_NONE },
    .addr_tmp_gp = Z80_SCRATCH_GP1, .pcopy_cyc_gp = Z80_SCRATCH_GP0, .pcopy_slot_gp = Z80_SCRATCH_GP2,
    .pcopy_cyc_fp = MREG_NONE, .pcopy_slot_fp = MREG_NONE,
    .imm_kind = IMM_LOAD_OP_U16, .imm_op = MI_AVR_LI,
    .min_spill_size = 2u, .fixed_spill_align = 2u, .imm_remat_rule = REMAT_IMM_ANY
};

static const ArchRegDesc DESC_STM8 = {
    .gp_pool = STM8_GP_REGS, .gp_pool_len = NUM_STM8_GP_REGS, .fp_reclaim_reg = MREG_NONE,
    .callee_saved_gp_mask = REG_RANGE(STM8_R4, STM8_R9) | REG_BIT(STM8_R13),
    .call_clobber_mask = REG_RANGE(STM8_R0, STM8_R3) | REG_RANGE(STM8_R10, STM8_R12),
    .valid_preg_mask = REG_RANGE(0, 15),
    .gp_scratch = { STM8_SCRATCH_GP0, STM8_SCRATCH_GP1, STM8_SCRATCH_GP2 }, .gp_scratch_count = 3u,
    .fp_scratch = { MREG_NONE, MREG_NONE, MREG_NONE },
    .addr_tmp_gp = STM8_SCRATCH_GP1, .pcopy_cyc_gp = STM8_SCRATCH_GP0, .pcopy_slot_gp = STM8_SCRATCH_GP1,
    .pcopy_cyc_fp = MREG_NONE, .pcopy_slot_fp = MREG_NONE,
    .imm_kind = IMM_LOAD_OP_U16, .imm_op = MI_AVR_LI,
    .min_spill_size = 2u, .fixed_spill_align = 2u, .imm_remat_rule = REMAT_IMM_ANY
};

static const ArchRegDesc DESC_MOS65 = {
    .gp_pool = MOS65_GP_REGS, .gp_pool_len = NUM_MOS65_GP_REGS, .fp_reclaim_reg = MREG_NONE,
    .callee_saved_gp_mask = REG_RANGE(MOS65_R4, MOS65_R9),
    .call_clobber_mask = REG_RANGE(MOS65_R0, MOS65_R3) | REG_BIT(MOS65_R10) | REG_RANGE(MOS65_T0, MOS65_T2),
    .valid_preg_mask = REG_RANGE(0, 15),
    .gp_scratch = { MOS65_SCRATCH_GP0, MOS65_SCRATCH_GP1, MOS65_SCRATCH_GP2 }, .gp_scratch_count = 3u,
    .fp_scratch = { MREG_NONE, MREG_NONE, MREG_NONE },
    .addr_tmp_gp = MOS65_SCRATCH_GP1, .pcopy_cyc_gp = MOS65_SCRATCH_GP0, .pcopy_slot_gp = MOS65_SCRATCH_GP2,
    .pcopy_cyc_fp = MREG_NONE, .pcopy_slot_fp = MREG_NONE,
    .imm_kind = IMM_LOAD_OP_U16, .imm_op = MI_AVR_LI,
    .min_spill_size = 2u, .fixed_spill_align = 2u, .imm_remat_rule = REMAT_IMM_ANY
};

static const ArchRegDesc DESC_I8086 = {
    .gp_pool = I8086_GP_REGS, .gp_pool_len = NUM_I8086_GP_REGS, .fp_reclaim_reg = MREG_NONE,
    .callee_saved_gp_mask = REG_BIT(I8086_BX) | REG_BIT(I8086_SI) | REG_BIT(I8086_DI),
    .call_clobber_mask = REG_BIT(I8086_AX) | REG_BIT(I8086_CX) | REG_BIT(I8086_DX),
    .valid_preg_mask = REG_RANGE(0, 7),
    .gp_scratch = { I8086_SCRATCH_GP0, I8086_SCRATCH_GP1, MREG_NONE }, .gp_scratch_count = 2u,
    .fp_scratch = { MREG_NONE, MREG_NONE, MREG_NONE },
    .addr_tmp_gp = I8086_SCRATCH_GP1, .pcopy_cyc_gp = I8086_SCRATCH_GP0, .pcopy_slot_gp = I8086_SCRATCH_GP1,
    .pcopy_cyc_fp = MREG_NONE, .pcopy_slot_fp = MREG_NONE,
    .imm_kind = IMM_LOAD_OP_U16, .imm_op = MI_X64_MOV_RI,
    .min_spill_size = 2u, .fixed_spill_align = 2u, .direct_slot_disp_max = UINT32_MAX,
    .imm_remat_rule = REMAT_IMM_ANY, .sym_addr_remat_op = MI_X64_SYM_ADDR, .sym_addr_remat_off_max = -1
};

static const ArchRegDesc DESC_PIC24 = {
    .gp_pool = PIC24_GP_REGS, .gp_pool_len = NUM_PIC24_GP_REGS, .fp_reclaim_reg = MREG_NONE,
    .callee_saved_gp_mask = REG_RANGE(PIC24_W8, PIC24_W12),
    .call_clobber_mask = REG_RANGE(PIC24_W0, PIC24_W7),
    .valid_preg_mask = REG_RANGE(0, 15),
    .gp_scratch = { PIC24_SCRATCH_GP0, PIC24_SCRATCH_GP1, PIC24_SCRATCH_GP2 }, .gp_scratch_count = 3u,
    .fp_scratch = { MREG_NONE, MREG_NONE, MREG_NONE },
    .addr_tmp_gp = PIC24_SCRATCH_GP1, .pcopy_cyc_gp = PIC24_SCRATCH_GP0, .pcopy_slot_gp = PIC24_SCRATCH_GP2,
    .pcopy_cyc_fp = MREG_NONE, .pcopy_slot_fp = MREG_NONE,
    .imm_kind = IMM_LOAD_OP_U16, .imm_op = MI_AVR_LI,
    .min_spill_size = 2u, .fixed_spill_align = 2u,
    .imm_remat_rule = REMAT_IMM_ANY, .sym_addr_remat_op = MI_AVR_SYM_ADDR, .sym_addr_remat_off_max = -1,
    .preserve_hoisted_cost2_remat = true
};

static const ArchRegDesc *const ARCH_REG_DESC_TABLE[] = {
    [PIR_ARCH_UNKNOWN]     = &DESC_ARM64,
    [PIR_ARCH_ARM64]       = &DESC_ARM64,
    [PIR_ARCH_X86_64]      = &DESC_X64_SYSV,
    [PIR_ARCH_I386]        = &DESC_I386,
    [PIR_ARCH_RV32]        = &DESC_RV32,
    [PIR_ARCH_RV32EC]      = &DESC_RV32EC,
    [PIR_ARCH_RV64]        = &DESC_RV64,
    [PIR_ARCH_LOONGARCH64] = &DESC_LOONGARCH64,
    [PIR_ARCH_PPC32]       = &DESC_PPC32,
    [PIR_ARCH_PPC64]       = &DESC_PPC64,
    [PIR_ARCH_AVR]         = &DESC_AVR,
    [PIR_ARCH_MSP430]      = &DESC_MSP430,
    [PIR_ARCH_M68K]        = &DESC_M68K,
    [PIR_ARCH_SPARC32]     = &DESC_SPARC32,
    [PIR_ARCH_SPARC64]     = &DESC_SPARC64,
    [PIR_ARCH_MIPS32]      = &DESC_MIPS32,
    [PIR_ARCH_MIPS64]      = &DESC_MIPS64,
    [PIR_ARCH_S390X]       = &DESC_S390X,
    [PIR_ARCH_THUMB2]      = &DESC_THUMB2,
    [PIR_ARCH_ARM32]       = &DESC_ARM32,
    [PIR_ARCH_THUMB1]      = &DESC_THUMB1,
    [PIR_ARCH_XTENSA]      = &DESC_XTENSA,
    [PIR_ARCH_PIC18]       = &DESC_PIC,
    [PIR_ARCH_PIC16]       = &DESC_PIC,
    [PIR_ARCH_I8051]       = &DESC_I8051,
    [PIR_ARCH_Z80]         = &DESC_Z80,
    [PIR_ARCH_STM8]        = &DESC_STM8,
    [PIR_ARCH_MOS6502]     = &DESC_MOS65,
    [PIR_ARCH_MOS65C02]    = &DESC_MOS65,
    [PIR_ARCH_MOS65816]    = &DESC_MOS65,
    [PIR_ARCH_I8086]       = &DESC_I8086,
    [PIR_ARCH_PIC24]       = &DESC_PIC24
};

static const ArchRegDesc *get_base_arch_reg_desc(const MFunc *mf) {
    const PirTargetSpec *target = mf ? mf->target : NULL;
    if (!target) return &DESC_ARM64;
    if (target->arch == PIR_ARCH_X86_64) {
        bool avx512 = (target->caps.max_simd_bits >= 512u && target->caps.has_avx512_vl);
        if (pir_os_is_win_abi(target->os)) {
            return avx512 ? &DESC_X64_WIN_AVX512 : &DESC_X64_WIN;
        }
        return avx512 ? &DESC_X64_SYSV_AVX512 : &DESC_X64_SYSV;
    }
    size_t idx = (size_t)target->arch;
    if (idx < sizeof(ARCH_REG_DESC_TABLE) / sizeof(ARCH_REG_DESC_TABLE[0]) &&
        ARCH_REG_DESC_TABLE[idx] != NULL) {
        return ARCH_REG_DESC_TABLE[idx];
    }
    return &DESC_ARM64;
}

static bool ppc_can_omit_fp_safe(const MFunc *mf) {
    if (!mf || mf->has_alloca_dyn || mf->is_variadic) return false;
    /* ppc{32,64}_frame.c falls back to r31 FP if total_frame > 32700B; reserve
     * generous headroom for callee-saved GP/FP/VR, frame header, and worst-case spills. */
    uint64_t out_est = (mf->max_out_args_bytes < 64u) ? 64u : mf->max_out_args_bytes;
    uint64_t est = out_est + 640u + (uint64_t)mf->vregs.len * 16u;
    for (uint32_t s = 0u; s < mf->slots.len && est <= 30000u; ++s) {
        est += mf->slots.data[s].size + 16u;
    }
    return est <= 30000u;
}

static bool mips64_has_reg_byval_home(const MFunc *mf) {
    if (!mf) return false;
    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const MInst *ins = &blk->insts.data[j];
            if (ins->op == MI_INARG_ADDR && ins->op_count >= 2u &&
                ins->ops[1].kind == MOP_IMM && ins->ops[1].u.imm < 0) {
                return true;
            }
        }
    }
    return false;
}

static bool t2_is_f32_only(const MFunc *mf) {
    if (!mf || !mf->target || mf->target->arch != PIR_ARCH_THUMB2 ||
        !mf->target->caps.has_hw_fp) {
        return false;
    }
    bool has_fp = false;
    for (uint32_t v = 0u; v < mf->vregs.len; ++v) {
        if (mf->vregs.data[v].rclass == MREG_CLASS_FP) {
            if (mf->vregs.data[v].byte_size != 4u) return false;
            has_fp = true;
        }
    }
    if (!has_fp) return false;
    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const MInst *ins = &blk->insts.data[j];
            if (ins->op == MI_T2_PACK_S2 || ins->op == MI_T2_UNPACK_S ||
                ins->op == MI_T2_FCVT_F2F || ins->op == MI_T2_VMOV_G2D ||
                ins->op == MI_T2_VMOV_D2G || ins->width == 8u) {
                return false;
            }
        }
    }
    return true;
}

static void resolve_arch_reg_desc(const MFunc *mf, ArchRegDesc *eff, MPReg gp_pool_buf[32]) {
    *eff = *get_base_arch_reg_desc(mf);
    if (eff->prime_cs_prefix == 6u && !(mf && mf->target && mf->target->caps.has_rvc)) {
        eff->prime_cs_prefix = 0u;
    }
    if (!mf) return;

    bool append_reclaim = false;
    switch (eff->fp_omit) {
        case FP_OMIT_NONE:
            break;
        case FP_OMIT_X64:
            append_reclaim = pir_x64_can_omit_fp(mf);
            break;
        case FP_OMIT_PPC:
            append_reclaim = ppc_can_omit_fp_safe(mf);
            break;
        case FP_OMIT_MIPS64:
            append_reclaim = !mf->has_alloca_dyn && !mf->is_variadic && !mips64_has_reg_byval_home(mf);
            break;
        case FP_OMIT_NO_DYN_VA:
            append_reclaim = !mf->has_alloca_dyn && !mf->is_variadic;
            break;
        case FP_OMIT_RV32_SMALL:
            if (!mf->has_alloca_dyn && !mf->is_variadic && eff->gp_pool_nofp != NULL) {
                uint64_t est = mf->max_out_args_bytes + 64u;
                for (uint32_t s = 0u; s < mf->slots.len && est <= 1800u; ++s) {
                    est += mf->slots.data[s].size + 8u;
                }
                if (est <= 1800u) {
                    eff->gp_pool     = eff->gp_pool_nofp;
                    eff->gp_pool_len = eff->gp_pool_nofp_len;
                }
            }
            break;
        case FP_OMIT_ARM_T2: {
            bool can_r7 = !mf->has_alloca_dyn && !mf->is_variadic;
            bool can_lr = !mf->is_variadic;
            if (can_r7 || can_lr) {
                uint32_t n = 0u;
                for (uint32_t i = 0u; i < 4u; ++i) gp_pool_buf[n++] = eff->gp_pool[i];
                if (can_lr && mf->has_calls) gp_pool_buf[n++] = T2_LR;
                for (uint32_t i = 4u; i < 7u; ++i) gp_pool_buf[n++] = eff->gp_pool[i];
                if (can_r7) gp_pool_buf[n++] = T2_FP_REG;
                for (uint32_t i = 7u; i < eff->gp_pool_len; ++i) gp_pool_buf[n++] = eff->gp_pool[i];
                if (can_lr && !mf->has_calls) gp_pool_buf[n++] = T2_LR;
                eff->gp_pool     = gp_pool_buf;
                eff->gp_pool_len = n;
            }
            if (t2_is_f32_only(mf)) {
                eff->fp_pool     = T2_FP_REGS_F32;
                eff->fp_pool_len = NUM_T2_FP_REGS_F32;
            }
            break;
        }
    }

    if (append_reclaim && eff->fp_reclaim_reg != MREG_NONE && eff->gp_pool_len < 32u) {
        memcpy(gp_pool_buf, eff->gp_pool, (size_t)eff->gp_pool_len * sizeof(MPReg));
        gp_pool_buf[eff->gp_pool_len] = eff->fp_reclaim_reg;
        eff->gp_pool     = gp_pool_buf;
        eff->gp_pool_len = eff->gp_pool_len + 1u;
        eff->callee_saved_gp_mask |= REG_BIT(eff->fp_reclaim_reg);
    }
}

static inline bool is_callee_saved_gp(const ArchRegDesc *desc, MPReg p) {
    return p < 64u && (desc->callee_saved_gp_mask & REG_BIT(p)) != 0u;
}

static inline bool is_callee_saved_fp(const ArchRegDesc *desc, MPReg p) {
    return p < 64u && (desc->callee_saved_fp_mask & REG_BIT(p)) != 0u;
}

static inline bool is_callee_saved_rc(const ArchRegDesc *desc, MRegClass rc, MPReg p) {
    return (rc == MREG_CLASS_GP) ? is_callee_saved_gp(desc, p)
                                 : is_callee_saved_fp(desc, p);
}

static inline uint32_t callee_fp_bit_num(const MFunc *mf, MPReg p) {
    if (mf->target && mf->target->arch == PIR_ARCH_THUMB2 && p >= 48u) {
        return (uint32_t)(p - 48u);
    }
    return mreg_num(p);
}

static inline void record_callee_saved_use(MFunc *mf, const ArchRegDesc *desc, MPReg p) {
    if (is_callee_saved_gp(desc, p)) {
        mf->used_callee_gp_mask |= (1u << mreg_num(p));
    } else if (is_callee_saved_fp(desc, p)) {
        mf->used_callee_fp_mask |= (1u << callee_fp_bit_num(mf, p));
    }
}

/* =========================================================================
 * Live Ranges & Intervals (Wimmer-Franz 2010 with Lifetime Holes)
 * ========================================================================= */

typedef struct {
    uint32_t start;
    uint32_t end;   /* Half-open [start, end) */
} LiveRange;

typedef struct {
    MVReg      vreg;
    MRegClass  rclass;
    uint8_t    byte_size;
    LiveRange *ranges;
    uint32_t   len;
    uint32_t   cap;
    uint32_t   start_pos;
    uint32_t   end_pos;
    uint32_t   seg_len;
    uint32_t   max_bw;
    uint32_t   def_bw;
    uint64_t   spill_weight;
    uint64_t   alu_weight;
    uint64_t   spill_score;
    MPReg      assigned;
    bool       spilled;
    bool       cold_split; /* Allocated caller-saved reg; saved/reloaded around cold calls */
    bool       gap_split;  /* Outer vreg carved across live-through natural loop(s) */
    bool       is_global;  /* Live across block boundary or participates in MI_PCOPY */
    bool       crosses_call; /* Live across at least one call instruction */
    uint8_t    remat_cost; /* 0 = none, 1 = 1-insn cheap imm, 2 = 2-insn sym/frame addr */
    uint8_t    use_cnt;    /* Saturated use count (0..255) across MI_PCOPY and normal insts */
    bool       is_remat_const; /* True whenever remat_ok[v] is set (before any cost override) */
    bool       remat_is_zero;  /* True for 1-insn trivial zero immediate (remat_cost == 1) */
    bool       split_gp_low_boost; /* Split-GP (Thumb-1) inner-loop header IV or [base, idx] operand */
} LiveInterval;

typedef struct {
    bool      enabled;
    uint8_t  *can_cold_split; /* [nv] 1 if vreg may use caller-saved reg across cold calls */
    int32_t  *cold_slot;      /* [nv] dedicated spill slot for cold-split vreg, else -1 */
    uint32_t  num_cold_split; /* count of vregs allocated via cold-call splitting */
    uint64_t *b_out;          /* [nb * words] exact per-block live-out bitsets */
    uint32_t  words;
} ColdCallCtx;

static void iv_add_range(LiveInterval *iv, uint32_t start, uint32_t end) {
    if (start >= end) return;
    /* Insert keeping sorted & merged. */
    uint32_t i = 0u;
    while (i < iv->len && iv->ranges[i].end < start) {
        i++;
    }
    if (i < iv->len && iv->ranges[i].start <= end) {
        if (start < iv->ranges[i].start) iv->ranges[i].start = start;
        if (end > iv->ranges[i].end) iv->ranges[i].end = end;
        /* Merge with subsequent overlapping/adjacent ranges. */
        while (i + 1u < iv->len && iv->ranges[i + 1u].start <= iv->ranges[i].end) {
            if (iv->ranges[i + 1u].end > iv->ranges[i].end) {
                iv->ranges[i].end = iv->ranges[i + 1u].end;
            }
            memmove(&iv->ranges[i + 1u], &iv->ranges[i + 2u],
                    (size_t)(iv->len - i - 2u) * sizeof(LiveRange));
            iv->len--;
        }
        return;
    }
    if (iv->len == iv->cap) {
        uint32_t ncap = iv->cap ? iv->cap * 2u : 4u;
        iv->ranges = (LiveRange *)realloc(iv->ranges, (size_t)ncap * sizeof(LiveRange));
        if (!iv->ranges) abort();
        iv->cap = ncap;
    }
    if (i < iv->len) {
        memmove(&iv->ranges[i + 1u], &iv->ranges[i], (size_t)(iv->len - i) * sizeof(LiveRange));
    }
    iv->ranges[i].start = start;
    iv->ranges[i].end   = end;
    iv->len++;
}

/* Descending-order interval builder for the backward liveness walk:
 * ranges[0] has the largest start, ranges[len-1] has the smallest start.
 * Almost all backward insertions append at the tail in O(1) with zero memmoves. */
static void iv_add_range_desc(LiveInterval *iv, uint32_t start, uint32_t end) {
    if (start >= end) return;
    if (iv->len == 0u || end < iv->ranges[iv->len - 1u].start) {
        if (iv->len == iv->cap) {
            uint32_t ncap = iv->cap ? iv->cap * 2u : 4u;
            iv->ranges = (LiveRange *)realloc(iv->ranges, (size_t)ncap * sizeof(LiveRange));
            if (!iv->ranges) abort();
            iv->cap = ncap;
        }
        iv->ranges[iv->len].start = start;
        iv->ranges[iv->len].end   = end;
        iv->len++;
        return;
    }
    uint32_t i = iv->len;
    while (i > 0u && iv->ranges[i - 1u].start <= end) {
        i--;
    }
    uint32_t j = i;
    while (j < iv->len && iv->ranges[j].end >= start) {
        if (iv->ranges[j].start < start) start = iv->ranges[j].start;
        if (iv->ranges[j].end > end)     end   = iv->ranges[j].end;
        j++;
    }
    if (j > i) {
        iv->ranges[i].start = start;
        iv->ranges[i].end   = end;
        uint32_t rem = iv->len - j;
        if (rem > 0u && j > i + 1u) {
            memmove(&iv->ranges[i + 1u], &iv->ranges[j], (size_t)rem * sizeof(LiveRange));
        }
        iv->len -= (j - i - 1u);
        return;
    }
    if (iv->len == iv->cap) {
        uint32_t ncap = iv->cap ? iv->cap * 2u : 4u;
        iv->ranges = (LiveRange *)realloc(iv->ranges, (size_t)ncap * sizeof(LiveRange));
        if (!iv->ranges) abort();
        iv->cap = ncap;
    }
    if (i < iv->len) {
        memmove(&iv->ranges[i + 1u], &iv->ranges[i], (size_t)(iv->len - i) * sizeof(LiveRange));
    }
    iv->ranges[i].start = start;
    iv->ranges[i].end   = end;
    iv->len++;
}

static void iv_trim_start_desc(LiveInterval *iv, uint32_t pos) {
    /* Def at pos in descending-order interval: trim [s, e) with s <= pos < e to [pos, e). */
    for (uint32_t i = iv->len; i-- > 0u; ) {
        if (iv->ranges[i].start > pos) break;
        if (pos < iv->ranges[i].end) {
            iv->ranges[i].start = pos;
            return;
        }
    }
    iv_add_range_desc(iv, pos, pos + 1u);
}

static void iv_reverse(LiveInterval *iv) {
    uint32_t l = 0u, r = iv->len;
    while (l + 1u < r) {
        LiveRange tmp = iv->ranges[l];
        iv->ranges[l] = iv->ranges[r - 1u];
        iv->ranges[r - 1u] = tmp;
        l++;
        r--;
    }
}

static uint32_t ra_ctz64(uint64_t w) {
    uint32_t n = 0u;
    if ((w & UINT64_C(0xFFFFFFFF)) == 0u) { n += 32u; w >>= 32u; }
    if ((w & UINT64_C(0x0000FFFF)) == 0u) { n += 16u; w >>= 16u; }
    if ((w & UINT64_C(0x000000FF)) == 0u) { n += 8u;  w >>= 8u;  }
    if ((w & UINT64_C(0x0000000F)) == 0u) { n += 4u;  w >>= 4u;  }
    if ((w & UINT64_C(0x00000003)) == 0u) { n += 2u;  w >>= 2u;  }
    if ((w & UINT64_C(0x00000001)) == 0u) { n += 1u; }
    return n;
}

static uint32_t iv_start(const LiveInterval *iv) {
    return iv->len > 0u ? iv->ranges[0].start : UINT32_MAX;
}

static uint32_t iv_end(const LiveInterval *iv) {
    return iv->len > 0u ? iv->ranges[iv->len - 1u].end : 0u;
}

/* First position >= 0 where intervals a and b intersect, or UINT32_MAX if disjoint. */
static uint32_t iv_next_intersect(const LiveInterval *a, const LiveInterval *b) {
    uint32_t i = 0u, j = 0u;
    while (i < a->len && j < b->len) {
        uint32_t s = a->ranges[i].start > b->ranges[j].start ? a->ranges[i].start : b->ranges[j].start;
        uint32_t e = a->ranges[i].end   < b->ranges[j].end   ? a->ranges[i].end   : b->ranges[j].end;
        if (s < e) return s;
        if (a->ranges[i].end <= b->ranges[j].end) i++;
        else j++;
    }
    return UINT32_MAX;
}

/* Fast O(|shorter| * log |longer|) intersection test with bounding-box early out. */
static bool iv_intersects_fast(const LiveInterval *a, const LiveInterval *b) {
    uint32_t alen = a->len;
    uint32_t blen = b->len;
    if (alen == 0u || blen == 0u) return false;
    const LiveRange *ar = a->ranges;
    const LiveRange *br = b->ranges;
    if (ar[alen - 1u].end <= br[0].start || br[blen - 1u].end <= ar[0].start) {
        return false;
    }
    if (alen == 1u && blen == 1u) {
        return true;
    }
    if (alen > blen) {
        const LiveRange *tr = ar; ar = br; br = tr;
        uint32_t tl = alen; alen = blen; blen = tl;
    }
    uint32_t i = 0u, j = 0u;
    if (blen > 8u) {
        uint32_t a0 = ar[0].start;
        uint32_t lo = 0u, hi = blen;
        while (lo < hi) {
            uint32_t mid = lo + ((hi - lo) >> 1u);
            if (br[mid].end <= a0) lo = mid + 1u;
            else hi = mid;
        }
        j = lo;
    }
    while (i < alen && j < blen) {
        uint32_t s = ar[i].start > br[j].start ? ar[i].start : br[j].start;
        uint32_t e = ar[i].end   < br[j].end   ? ar[i].end   : br[j].end;
        if (s < e) return true;
        if (ar[i].end <= br[j].end) {
            i++;
            if (i < alen && blen - j > 16u && br[j].end <= ar[i].start) {
                uint32_t ai = ar[i].start;
                uint32_t lo = j, hi = blen;
                while (lo < hi) {
                    uint32_t mid = lo + ((hi - lo) >> 1u);
                    if (br[mid].end <= ai) lo = mid + 1u;
                    else hi = mid;
                }
                j = lo;
            }
        } else {
            j++;
        }
    }
    return false;
}

static bool iv_overlap_closed(const LiveInterval *a, const LiveInterval *b) {
    uint32_t i = 0u, j = 0u;
    while (i < a->len && j < b->len) {
        if (a->ranges[i].start <= b->ranges[j].end && b->ranges[j].start <= a->ranges[i].end) {
            return true;
        }
        if (a->ranges[i].end <= b->ranges[j].end) i++;
        else j++;
    }
    return false;
}

static bool iv_covers_pos(const LiveInterval *iv, uint32_t pos) {
    uint32_t lo = 0u, hi = iv->len;
    while (lo < hi) {
        uint32_t mid = lo + ((hi - lo) >> 1u);
        if (iv->ranges[mid].end <= pos) lo = mid + 1u;
        else hi = mid;
    }
    return lo < iv->len && iv->ranges[lo].start <= pos && pos < iv->ranges[lo].end;
}

static bool iv_covers(const LiveInterval *outer, const LiveInterval *inner) {
    if (inner->len == 0u || outer->len == 0u) return false;
    uint32_t oi = 0u;
    for (uint32_t ii = 0u; ii < inner->len; ++ii) {
        uint32_t s = inner->ranges[ii].start;
        uint32_t e = inner->ranges[ii].end;
        while (oi < outer->len && outer->ranges[oi].end < e) {
            oi++;
        }
        if (oi >= outer->len || outer->ranges[oi].start > s || outer->ranges[oi].end < e) {
            return false;
        }
    }
    return true;
}

/* =========================================================================
 * Bitset Helpers for Liveness Analysis
 * ========================================================================= */

static void bs_set(uint64_t *bs, uint32_t bit) {
    bs[bit >> 6u] |= ((uint64_t)1u << (bit & 63u));
}

static void bs_clear(uint64_t *bs, uint32_t bit) {
    bs[bit >> 6u] &= ~((uint64_t)1u << (bit & 63u));
}

static bool bs_test(const uint64_t *bs, uint32_t bit) {
    return (bs[bit >> 6u] & ((uint64_t)1u << (bit & 63u))) != 0u;
}

static bool is_cold_split_unsafe_call(const MInst *ins) {
    if (ins->op == MI_A64_TAIL_B || ins->op == MI_A64_TAIL_BR ||
        ins->op == MI_X64_TAIL_JMP || ins->op == MI_X64_TAIL_JMP_IND) {
        return true;
    }
    if ((ins->op == MI_A64_BL || ins->op == MI_A64_BLR ||
         ins->op == MI_X64_CALL || ins->op == MI_X64_CALL_IND) &&
        ins->aux_id != 0u) {
        return true; /* Unwinding invoke: exception edge skips post-call reload */
    }
    return false;
}

static bool mblk_is_cold_sink(const MBlock *blk) {
    if (blk->succs.len != 0u || blk->insts.len == 0u) return false;
    MOpcode last = blk->insts.data[blk->insts.len - 1u].op;
    if (mopcode_is_trap(last)) return true;
    if (mopcode_is_ret(last) || mopcode_is_switch_tbl(last)) return false;
    /* 0-successor block with a call and no return/tailcall is a noreturn error sink. */
    for (uint32_t j = 0u; j < blk->insts.len; ++j) {
        if (blk->insts.data[j].is_call) return true;
    }
    return false;
}

static bool mblk_calls_noreturn_sym(const MBlock *blk) {
    for (uint32_t j = 0u; j < blk->insts.len; ++j) {
        const MInst *ins = &blk->insts.data[j];
        if (!ins->is_call || ins->op_count == 0u || ins->ops[0].kind != MOP_SYM) continue;
        const char *name = ins->ops[0].u.sym.name;
        if (!name) continue;
        if (pir_sym_is_raw(name)) name++;
        if (strcmp(name, "abort") == 0 ||
            strcmp(name, "exit") == 0 ||
            strcmp(name, "_exit") == 0 ||
            strcmp(name, "_Exit") == 0 ||
            strcmp(name, "__assert_fail") == 0 ||
            strcmp(name, "__assert_rtn") == 0 ||
            strcmp(name, "__stack_chk_fail") == 0) {
            return true;
        }
    }
    return false;
}

/* =========================================================================
 * Block Loop-Depth Weight Estimator (Natural Loops + SCCs on MFunc CFG)
 * ========================================================================= */

static bool mblk_has_vec_op(const MFunc *mf, const MBlock *blk) {
    uint32_t nv = mf->vregs.len;
    for (uint32_t j = 0u; j < blk->insts.len; ++j) {
        const MInst *ins = &blk->insts.data[j];
        if (ins->op == MI_COPY || ins->op == MI_PCOPY ||
            ins->op == MI_LOAD_SLOT || ins->op == MI_STORE_SLOT) {
            continue;
        }
        if (ins->arr != MARR_NONE || ins->width >= 16u ||
            (ins->op >= MI_VEC_LD && ins->op <= MI_VEC_ABI_COPY)) {
            return true;
        }
        for (uint8_t k = 0u; k < ins->op_count; ++k) {
            if (ins->ops[k].kind == MOP_VREG) {
                MVReg v = ins->ops[k].u.vreg;
                if (v < nv && mf->vregs.data[v].rclass == MREG_CLASS_FP &&
                    mf->vregs.data[v].byte_size >= 16u) {
                    return true;
                }
            }
        }
    }
    return false;
}

static void compute_block_weights(const MFunc *mf, uint32_t *blk_weight) {
    uint32_t nb = mf->blocks.len;
    if (nb == 0u) return;

    /* Acyclic fast path: if no block h has a predecessor b >= h, no cycle exists. */
    bool has_backedge = false;
    for (uint32_t h = 0u; h < nb && !has_backedge; ++h) {
        const MBlock *hblk = &mf->blocks.data[h];
        for (uint32_t pi_h = 0u; pi_h < hblk->preds.len; ++pi_h) {
            uint32_t b = hblk->preds.data[pi_h];
            if (b >= h && b < nb) {
                has_backedge = true;
                break;
            }
        }
    }
    if (!has_backedge) {
        for (uint32_t b = 0u; b < nb; ++b) blk_weight[b] = 1u;
        return;
    }

    uint8_t  *reach    = (uint8_t *)calloc(nb, sizeof(uint8_t));
    uint8_t  *in_loop  = (uint8_t *)calloc(nb, sizeof(uint8_t));
    uint8_t  *tmp_loop = (uint8_t *)calloc(nb, sizeof(uint8_t));
    uint8_t  *depth    = (uint8_t *)calloc(nb, sizeof(uint8_t));
    uint32_t *stack    = (uint32_t *)malloc((size_t)nb * sizeof(uint32_t));
    uint32_t *dfs_si   = (uint32_t *)malloc((size_t)nb * sizeof(uint32_t));
    uint32_t *tin      = (uint32_t *)calloc(nb, sizeof(uint32_t));
    uint32_t *tout     = (uint32_t *)calloc(nb, sizeof(uint32_t));
    if (!reach || !in_loop || !tmp_loop || !depth || !stack || !dfs_si || !tin || !tout) abort();

    /* Iterative DFS from entry block 0 for reachability and exact ancestor (tin/tout)
     * backedge detection regardless of block numbering. */
    uint32_t sp = 0u;
    uint32_t dfs_timer = 0u;
    reach[0]   = 1u;
    tin[0]     = ++dfs_timer;
    stack[0]   = 0u;
    dfs_si[0]  = 0u;
    sp         = 1u;
    while (sp > 0u) {
        uint32_t b = stack[sp - 1u];
        const MBlock *blk = &mf->blocks.data[b];
        if (dfs_si[sp - 1u] < blk->succs.len) {
            uint32_t s = blk->succs.data[dfs_si[sp - 1u]++];
            if (s < nb && !reach[s]) {
                reach[s]   = 1u;
                tin[s]     = ++dfs_timer;
                stack[sp]  = s;
                dfs_si[sp] = 0u;
                sp++;
            }
        } else {
            tout[b] = dfs_timer;
            sp--;
        }
    }
    free(dfs_si);

    /* Group backedges by natural-loop header h: union all valid backedges b -> h
     * (where h is a DFS ancestor and dominates b) into a single natural loop so
     * multi-continue / multi-latch loops increment depth[k] exactly ONCE and nested
     * loops are discovered regardless of block ordering. Collect all natural loops
     * first and process them strictly outer-to-inner by descending body size. */
    uint8_t *wstep = depth; /* half-step scale 0..8 -> POW8[0..8] (1..16777216) */
    uint32_t max_rec_loops = 256u;
    uint32_t n_rec_loops   = 0u;
    uint32_t *rec_hdr      = (uint32_t *)malloc((size_t)max_rec_loops * sizeof(uint32_t));
    uint32_t *rec_size     = (uint32_t *)malloc((size_t)max_rec_loops * sizeof(uint32_t));
    uint32_t *rec_enc      = (uint32_t *)malloc((size_t)max_rec_loops * sizeof(uint32_t));
    uint8_t  *rec_body     = (uint8_t *)malloc((size_t)max_rec_loops * (size_t)nb * sizeof(uint8_t));
    uint8_t  *can_reach_h  = (uint8_t *)malloc((size_t)nb * sizeof(uint8_t));
    uint8_t  *byp_fwd      = (uint8_t *)malloc((size_t)nb * sizeof(uint8_t));
    uint8_t  *byp_bwd      = (uint8_t *)malloc((size_t)nb * sizeof(uint8_t));
    uint8_t  *is_loop_exit = (uint8_t *)malloc((size_t)nb * sizeof(uint8_t));
    if (!rec_hdr || !rec_size || !rec_enc || !rec_body ||
        !can_reach_h || !byp_fwd || !byp_bwd || !is_loop_exit) abort();

    for (uint32_t h = 0u; h < nb; ++h) {
        if (!reach[h]) continue;
        const MBlock *hblk = &mf->blocks.data[h];
        bool has_loop = false;
        memset(in_loop, 0, nb);
        for (uint32_t pi_h = 0u; pi_h < hblk->preds.len; ++pi_h) {
            uint32_t b = hblk->preds.data[pi_h];
            if (b >= nb || !reach[b]) continue;
            if (b == 0u && h != 0u) continue;
            if (!(tin[h] <= tin[b] && tout[b] <= tout[h])) continue;
            memset(tmp_loop, 0, nb);
            tmp_loop[h] = 1u;
            sp = 0u;
            if (!tmp_loop[b]) {
                tmp_loop[b] = 1u;
                stack[sp++] = b;
            }
            bool bad = false;
            while (sp > 0u) {
                uint32_t cur = stack[--sp];
                const MBlock *cblk = &mf->blocks.data[cur];
                for (uint32_t pi = 0u; pi < cblk->preds.len; ++pi) {
                    uint32_t p = cblk->preds.data[pi];
                    if (p >= nb || !reach[p]) continue;
                    if (!tmp_loop[p]) {
                        if (p == 0u && h != 0u) { bad = true; break; }
                        tmp_loop[p] = 1u;
                        stack[sp++] = p;
                    }
                }
                if (bad) break;
            }
            if (!bad) {
                has_loop = true;
                for (uint32_t k = 0u; k < nb; ++k) {
                    if (tmp_loop[k]) in_loop[k] = 1u;
                }
            }
        }
        if (has_loop) {
            uint32_t lsz = 0u;
            for (uint32_t k = 0u; k < nb; ++k) {
                if (in_loop[k]) lsz++;
            }
            if (n_rec_loops < max_rec_loops) {
                rec_hdr[n_rec_loops]  = h;
                rec_size[n_rec_loops] = lsz;
                rec_enc[n_rec_loops]  = UINT32_MAX;
                memcpy(&rec_body[(size_t)n_rec_loops * nb], in_loop, nb);
                n_rec_loops++;
            } else {
                for (uint32_t k = 0u; k < nb; ++k) {
                    if (in_loop[k]) {
                        uint8_t nw = (uint8_t)(wstep[k] + 2u);
                        wstep[k] = (nw <= 8u) ? nw : 8u;
                    }
                }
            }
        }
    }
    free(tin);
    free(tout);

    /* Process recorded natural loops strictly outer-to-inner (descending body size,
     * tie-breaking by ascending header id) so enclosing loops always precede inner loops. */
    uint32_t loop_order[256];
    for (uint32_t i = 0u; i < n_rec_loops; ++i) loop_order[i] = i;
    for (uint32_t i = 1u; i < n_rec_loops; ++i) {
        uint32_t key = loop_order[i];
        uint32_t ks  = rec_size[key];
        uint32_t kh  = rec_hdr[key];
        uint32_t j   = i;
        while (j > 0u) {
            uint32_t prev = loop_order[j - 1u];
            if (rec_size[prev] > ks || (rec_size[prev] == ks && rec_hdr[prev] < kh)) break;
            loop_order[j] = prev;
            j--;
        }
        loop_order[j] = key;
    }

    for (uint32_t oi = 0u; oi < n_rec_loops; ++oi) {
        uint32_t li = loop_order[oi];
        uint32_t h  = rec_hdr[li];
        uint32_t lsz = rec_size[li];
        const MBlock *hblk = &mf->blocks.data[h];
        const uint8_t *lbody = &rec_body[(size_t)li * nb];

        /* Find smallest already-processed enclosing loop containing h. */
        uint32_t enc_idx = UINT32_MAX;
        for (uint32_t oj = 0u; oj < oi; ++oj) {
            uint32_t lj = loop_order[oj];
            if (rec_body[(size_t)lj * nb + h] &&
                (rec_size[lj] > lsz || (rec_size[lj] == lsz && rec_hdr[lj] != h)) &&
                (enc_idx == UINT32_MAX || rec_size[lj] < rec_size[enc_idx])) {
                enc_idx = lj;
            }
        }
        rec_enc[li] = enc_idx;

        uint8_t inc = 2u;
        if (enc_idx != UINT32_MAX) {
            uint32_t h_out = rec_hdr[enc_idx];
            const uint8_t *ebody = &rec_body[(size_t)enc_idx * nb];
            /* 1. Forward reachability from h_out inside ebody without entering h. */
            memset(byp_fwd, 0, nb);
            sp = 0u;
            byp_fwd[h_out] = 1u;
            stack[sp++] = h_out;
            while (sp > 0u) {
                uint32_t cur = stack[--sp];
                const MBlock *cblk = &mf->blocks.data[cur];
                for (uint32_t si = 0u; si < cblk->succs.len; ++si) {
                    uint32_t s = cblk->succs.data[si];
                    if (s < nb && s != h && ebody[s] && !byp_fwd[s]) {
                        byp_fwd[s] = 1u;
                        stack[sp++] = s;
                    }
                }
            }
            /* 2. Backward reachability from latches of h_out inside ebody without h. */
            memset(byp_bwd, 0, nb);
            sp = 0u;
            const MBlock *oblk = &mf->blocks.data[h_out];
            for (uint32_t pi = 0u; pi < oblk->preds.len; ++pi) {
                uint32_t l = oblk->preds.data[pi];
                if (l < nb && l != h && ebody[l] && byp_fwd[l] && !byp_bwd[l]) {
                    byp_bwd[l] = 1u;
                    stack[sp++] = l;
                }
            }
            while (sp > 0u) {
                uint32_t cur = stack[--sp];
                if (cur == h_out) continue;
                const MBlock *cblk = &mf->blocks.data[cur];
                for (uint32_t pi = 0u; pi < cblk->preds.len; ++pi) {
                    uint32_t p = cblk->preds.data[pi];
                    if (p < nb && p != h && ebody[p] && byp_fwd[p] && !byp_bwd[p]) {
                        byp_bwd[p] = 1u;
                        stack[sp++] = p;
                    }
                }
            }
            if (byp_bwd[h_out]) {
                /* Mark direct exit targets of lbody and count non-loop entry preds of h
                 * so a standard for/while loop's own zero-trip entry guard is not miscounted
                 * as an enclosing conditional branch. */
                memset(is_loop_exit, 0, nb);
                for (uint32_t k = 0u; k < nb; ++k) {
                    if (!lbody[k]) continue;
                    const MBlock *kblk = &mf->blocks.data[k];
                    for (uint32_t si = 0u; si < kblk->succs.len; ++si) {
                        uint32_t s = kblk->succs.data[si];
                        if (s < nb && !lbody[s]) is_loop_exit[s] = 1u;
                    }
                }
                uint32_t n_entry_preds = 0u;
                for (uint32_t pi = 0u; pi < hblk->preds.len; ++pi) {
                    uint32_t p = hblk->preds.data[pi];
                    if (p < nb && reach[p] && !lbody[p]) n_entry_preds++;
                }

                /* Loop h is bypassable inside h_out; count genuine guarding branches. */
                memset(can_reach_h, 0, nb);
                sp = 0u;
                for (uint32_t pi = 0u; pi < hblk->preds.len; ++pi) {
                    uint32_t p = hblk->preds.data[pi];
                    if (p < nb && ebody[p] && !lbody[p] && !can_reach_h[p]) {
                        can_reach_h[p] = 1u;
                        stack[sp++] = p;
                    }
                }
                while (sp > 0u) {
                    uint32_t cur = stack[--sp];
                    if (cur == h_out) continue;
                    const MBlock *cblk = &mf->blocks.data[cur];
                    for (uint32_t pi = 0u; pi < cblk->preds.len; ++pi) {
                        uint32_t p = cblk->preds.data[pi];
                        if (p < nb && ebody[p] && !lbody[p] && !can_reach_h[p]) {
                            can_reach_h[p] = 1u;
                            stack[sp++] = p;
                        }
                    }
                }
                uint32_t guard_cnt = 0u;
                for (uint32_t u = 0u; u < nb; ++u) {
                    if (!can_reach_h[u] || !byp_fwd[u] || u == h) continue;
                    const MBlock *ublk = &mf->blocks.data[u];
                    if (ublk->succs.len < 2u) continue;
                    bool to_h = false, to_byp = false;
                    for (uint32_t si = 0u; si < ublk->succs.len; ++si) {
                        uint32_t s = ublk->succs.data[si];
                        if (s >= nb) continue;
                        if (s == h || can_reach_h[s]) to_h = true;
                        if (s != h && byp_bwd[s])     to_byp = true;
                    }
                    if (!to_h || !to_byp) continue;
                    /* Exclude the loop's own zero-trip guard (2-succ branch straight to h
                     * or its sole 1-succ preheader vs a direct exit of lbody). */
                    if (ublk->succs.len == 2u && n_entry_preds == 1u) {
                        uint32_t s0 = ublk->succs.data[0];
                        uint32_t s1 = ublk->succs.data[1];
                        bool s0_ent = (s0 == h) ||
                                      (s0 < nb && !lbody[s0] &&
                                       mf->blocks.data[s0].succs.len == 1u &&
                                       mf->blocks.data[s0].succs.data[0] == h);
                        bool s1_ent = (s1 == h) ||
                                      (s1 < nb && !lbody[s1] &&
                                       mf->blocks.data[s1].succs.len == 1u &&
                                       mf->blocks.data[s1].succs.data[0] == h);
                        if ((s0_ent && s1 < nb && is_loop_exit[s1]) ||
                            (s1_ent && s0 < nb && is_loop_exit[s0])) {
                            continue;
                        }
                    }
                    guard_cnt++;
                }
                if (guard_cnt >= 2u && wstep[h] >= 5u) {
                    inc = 0u;
                } else if (guard_cnt >= 1u) {
                    inc = 1u;
                }
            }
        }
        if (inc > 0u) {
            for (uint32_t k = 0u; k < nb; ++k) {
                if (lbody[k]) {
                    uint8_t nw = (uint8_t)(wstep[k] + inc);
                    wstep[k] = (nw <= 8u) ? nw : 8u;
                }
            }
        }
    }
    free(is_loop_exit);

    /* Iterative Tarjan SCC pass on reachable CFG (O(V + E), zero recursion):
     * Assigns irreducible multi-entry loops (e.g. goto state machines) minimum
     * loop depth 1 (wstep = 2 -> weight 64) and lifts reducible inner loops
     * inside an irreducible outer SCC by a half-step (+1 -> 8x ratio instead of
     * 64x) so outer state-machine pointers are never evicted by cold inner loops. */
    {
        uint32_t *t_disc   = (uint32_t *)calloc(nb, sizeof(uint32_t));
        uint32_t *t_low    = (uint32_t *)malloc((size_t)nb * sizeof(uint32_t));
        uint32_t *t_scc    = (uint32_t *)malloc((size_t)nb * sizeof(uint32_t));
        uint32_t *t_scc_sz = (uint32_t *)calloc(nb, sizeof(uint32_t));
        uint32_t *t_st     = (uint32_t *)malloc((size_t)nb * sizeof(uint32_t));
        uint32_t *t_dfs_u  = stack; /* Reuse stack buffer */
        uint32_t *t_dfs_si = (uint32_t *)malloc((size_t)nb * sizeof(uint32_t));
        uint8_t  *t_on_st  = (uint8_t *)calloc(nb, sizeof(uint8_t));
        uint8_t  *t_self   = (uint8_t *)calloc(nb, sizeof(uint8_t));
        if (!t_disc || !t_low || !t_scc || !t_scc_sz || !t_st ||
            !t_dfs_si || !t_on_st || !t_self) {
            abort();
        }
        for (uint32_t b = 0u; b < nb; ++b) t_scc[b] = UINT32_MAX;

        uint32_t t_timer  = 0u;
        uint32_t t_sp     = 0u;
        uint32_t num_scc  = 0u;
        uint32_t dfs_sp   = 0u;
        t_disc[0]         = ++t_timer;
        t_low[0]          = t_disc[0];
        t_st[t_sp++]      = 0u;
        t_on_st[0]        = 1u;
        t_dfs_u[0]        = 0u;
        t_dfs_si[0]       = 0u;
        dfs_sp            = 1u;

        while (dfs_sp > 0u) {
            uint32_t u = t_dfs_u[dfs_sp - 1u];
            const MBlock *ublk = &mf->blocks.data[u];
            uint32_t si = t_dfs_si[dfs_sp - 1u];
            if (si < ublk->succs.len) {
                t_dfs_si[dfs_sp - 1u] = si + 1u;
                uint32_t v = ublk->succs.data[si];
                if (v >= nb) continue;
                if (v == u) t_self[u] = 1u;
                if (t_disc[v] == 0u) {
                    t_disc[v]       = ++t_timer;
                    t_low[v]        = t_disc[v];
                    t_st[t_sp++]    = v;
                    t_on_st[v]      = 1u;
                    t_dfs_u[dfs_sp] = v;
                    t_dfs_si[dfs_sp] = 0u;
                    dfs_sp++;
                } else if (t_on_st[v]) {
                    if (t_disc[v] < t_low[u]) t_low[u] = t_disc[v];
                }
            } else {
                dfs_sp--;
                if (dfs_sp > 0u) {
                    uint32_t par = t_dfs_u[dfs_sp - 1u];
                    if (t_low[u] < t_low[par]) t_low[par] = t_low[u];
                }
                if (t_low[u] == t_disc[u]) {
                    uint32_t cid = num_scc++;
                    uint32_t cnt = 0u;
                    for (;;) {
                        uint32_t w = t_st[--t_sp];
                        t_on_st[w] = 0u;
                        t_scc[w]   = cid;
                        cnt++;
                        if (w == u) break;
                    }
                    t_scc_sz[cid] = cnt;
                }
            }
        }

        if (num_scc > 0u) {
            uint8_t *scc_has_zero = (uint8_t *)calloc(num_scc, sizeof(uint8_t));
            if (!scc_has_zero) abort();
            bool any_irred = false;
            for (uint32_t b = 0u; b < nb; ++b) {
                uint32_t cid = t_scc[b];
                if (cid == UINT32_MAX) continue;
                if ((t_scc_sz[cid] >= 2u || t_self[b]) && wstep[b] == 0u) {
                    scc_has_zero[cid] = 1u;
                    any_irred = true;
                }
            }
            if (any_irred) {
                for (uint32_t b = 0u; b < nb; ++b) {
                    uint32_t cid = t_scc[b];
                    if (cid == UINT32_MAX || !scc_has_zero[cid]) continue;
                    if (wstep[b] == 0u) {
                        wstep[b] = 2u;
                    } else if (wstep[b] < 8u) {
                        wstep[b] = (uint8_t)(wstep[b] + 1u);
                    }
                }
            }
            free(scc_has_zero);
        }

        free(t_disc);
        free(t_low);
        free(t_scc);
        free(t_scc_sz);
        free(t_st);
        free(t_dfs_si);
        free(t_on_st);
        free(t_self);
    }

    static const uint32_t POW8[9] = {
        1u, 8u, 64u, 512u, 4096u, 32768u, 262144u, 2097152u, 16777216u
    };
    for (uint32_t b = 0u; b < nb; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        if (mblk_is_cold_sink(blk) || mblk_calls_noreturn_sym(blk)) {
            blk_weight[b] = 1u;
        } else {
            blk_weight[b] = POW8[wstep[b] <= 8u ? wstep[b] : 8u];
        }
    }

    /* Scale down bypassable cold call side-arms inside natural loops that have a
     * call-free hot iteration cycle (e.g. unlikely edge-case / memmove / error arms
     * inside hot decompression or VM loops). Keeping call-arm weights 8x colder than
     * their enclosing call-free cycle stops cold call-setup temps from evicting hot
     * loop state and unlocks cold-call live-range splitting for hot loop variables. */
    if (n_rec_loops >= 1u && mf->has_calls) {
        uint8_t  *c_has_call = (uint8_t *)calloc(nb, sizeof(uint8_t));
        uint32_t *inner_lp   = (uint32_t *)malloc((size_t)nb * sizeof(uint32_t));
        if (!c_has_call || !inner_lp) abort();
        for (uint32_t b = 0u; b < nb; ++b) {
            inner_lp[b] = UINT32_MAX;
            if (!reach[b] || wstep[b] == 0u) continue;
            const MBlock *blk = &mf->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                if (blk->insts.data[j].is_call) {
                    c_has_call[b] = 1u;
                    break;
                }
            }
        }
        for (uint32_t li = 0u; li < n_rec_loops; ++li) {
            const uint8_t *lbody = &rec_body[(size_t)li * nb];
            for (uint32_t b = 0u; b < nb; ++b) {
                if (!lbody[b]) continue;
                if (inner_lp[b] == UINT32_MAX || rec_size[li] < rec_size[inner_lp[b]]) {
                    inner_lp[b] = li;
                }
            }
        }
        for (uint32_t li = 0u; li < n_rec_loops; ++li) {
            uint32_t h = rec_hdr[li];
            if (h >= nb || c_has_call[h]) continue;
            const uint8_t *lbody = &rec_body[(size_t)li * nb];
            bool any_body_call = false;
            for (uint32_t u = 0u; u < nb; ++u) {
                if (lbody[u] && u != h && c_has_call[u]) {
                    any_body_call = true;
                    break;
                }
            }
            if (!any_body_call) continue;

            /* 1. Forward reachability from h inside lbody avoiding all call blocks. */
            memset(byp_fwd, 0, nb);
            sp = 0u;
            byp_fwd[h] = 1u;
            stack[sp++] = h;
            while (sp > 0u) {
                uint32_t cur = stack[--sp];
                const MBlock *cblk = &mf->blocks.data[cur];
                for (uint32_t si = 0u; si < cblk->succs.len; ++si) {
                    uint32_t s = cblk->succs.data[si];
                    if (s < nb && lbody[s] && !c_has_call[s] && !byp_fwd[s]) {
                        byp_fwd[s] = 1u;
                        stack[sp++] = s;
                    }
                }
            }
            /* 2. Backward reachability from call-free latches of h inside lbody. */
            memset(byp_bwd, 0, nb);
            sp = 0u;
            const MBlock *hblk = &mf->blocks.data[h];
            for (uint32_t pi = 0u; pi < hblk->preds.len; ++pi) {
                uint32_t l = hblk->preds.data[pi];
                if (l < nb && lbody[l] && !c_has_call[l] && byp_fwd[l] && !byp_bwd[l]) {
                    byp_bwd[l] = 1u;
                    stack[sp++] = l;
                }
            }
            while (sp > 0u) {
                uint32_t cur = stack[--sp];
                if (cur == h) continue;
                const MBlock *cblk = &mf->blocks.data[cur];
                for (uint32_t pi = 0u; pi < cblk->preds.len; ++pi) {
                    uint32_t p = cblk->preds.data[pi];
                    if (p < nb && lbody[p] && !c_has_call[p] && byp_fwd[p] && !byp_bwd[p]) {
                        byp_bwd[p] = 1u;
                        stack[sp++] = p;
                    }
                }
            }
            if (byp_bwd[h]) {
                for (uint32_t u = 0u; u < nb; ++u) {
                    if (lbody[u] && u != h && !byp_bwd[u] && inner_lp[u] == li) {
                        blk_weight[u] = (blk_weight[u] >= 8u) ? (blk_weight[u] >> 3u) : 1u;
                    }
                }
            }
        }
        free(c_has_call);
        free(inner_lp);
    }

    /* Deprioritize small scalar epilogue / remainder loops sibling to a vector
     * SIMD loop at the same nesting level so 1..3-iteration scalar cleanup temps
     * never evict main vector-loop or outer-loop invariants. */
    if (n_rec_loops >= 2u) {
        uint8_t *blk_has_vec  = (uint8_t *)calloc(nb, sizeof(uint8_t));
        uint8_t *blk_has_call = (uint8_t *)calloc(nb, sizeof(uint8_t));
        uint8_t *rec_inner    = (uint8_t *)malloc((size_t)n_rec_loops * sizeof(uint8_t));
        uint8_t *rec_vec      = (uint8_t *)calloc(n_rec_loops, sizeof(uint8_t));
        uint8_t *rec_call     = (uint8_t *)calloc(n_rec_loops, sizeof(uint8_t));
        if (!blk_has_vec || !blk_has_call || !rec_inner || !rec_vec || !rec_call) abort();
        memset(rec_inner, 1, n_rec_loops);

        for (uint32_t li = 0u; li < n_rec_loops; ++li) {
            if (rec_enc[li] < n_rec_loops) rec_inner[rec_enc[li]] = 0u;
        }
        bool any_vec_loop = false;
        for (uint32_t b = 0u; b < nb; ++b) {
            if (!reach[b] || wstep[b] == 0u) continue;
            const MBlock *blk = &mf->blocks.data[b];
            if (mblk_has_vec_op(mf, blk)) blk_has_vec[b] = 1u;
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                if (blk->insts.data[j].is_call) { blk_has_call[b] = 1u; break; }
            }
        }
        for (uint32_t li = 0u; li < n_rec_loops; ++li) {
            const uint8_t *lbody = &rec_body[(size_t)li * nb];
            for (uint32_t b = 0u; b < nb; ++b) {
                if (!lbody[b]) continue;
                if (blk_has_vec[b])  rec_vec[li]  = 1u;
                if (blk_has_call[b]) rec_call[li] = 1u;
            }
            if (rec_vec[li]) any_vec_loop = true;
        }
        if (any_vec_loop) {
            uint8_t *blk_in_vec = (uint8_t *)calloc(nb, sizeof(uint8_t));
            uint8_t *blk_scaled = (uint8_t *)calloc(nb, sizeof(uint8_t));
            if (!blk_in_vec || !blk_scaled) abort();
            for (uint32_t li = 0u; li < n_rec_loops; ++li) {
                if (!rec_inner[li] || !rec_vec[li]) continue;
                const uint8_t *lbody = &rec_body[(size_t)li * nb];
                for (uint32_t b = 0u; b < nb; ++b) {
                    if (lbody[b]) blk_in_vec[b] = 1u;
                }
            }
            for (uint32_t li = 0u; li < n_rec_loops; ++li) {
                if (!rec_inner[li] || rec_vec[li] || rec_call[li] || rec_size[li] > 2u) {
                    continue;
                }
                bool has_vec_sibling = false;
                for (uint32_t lj = 0u; lj < n_rec_loops; ++lj) {
                    if (lj != li && rec_enc[lj] == rec_enc[li] && rec_vec[lj]) {
                        has_vec_sibling = true;
                        break;
                    }
                }
                if (!has_vec_sibling) continue;
                const uint8_t *lbody = &rec_body[(size_t)li * nb];
                for (uint32_t b = 0u; b < nb; ++b) {
                    if (lbody[b] && !blk_in_vec[b] && !blk_scaled[b] && blk_weight[b] >= 16u) {
                        blk_weight[b] >>= 1u;
                        blk_scaled[b] = 1u;
                    }
                }
            }
            free(blk_in_vec);
            free(blk_scaled);
        }
        free(blk_has_vec);
        free(blk_has_call);
        free(rec_inner);
        free(rec_vec);
        free(rec_call);
    }

    free(byp_bwd);
    free(byp_fwd);
    free(can_reach_h);
    free(rec_body);
    free(rec_enc);
    free(rec_size);
    free(rec_hdr);
    free(reach);
    free(in_loop);
    free(tmp_loop);
    free(depth);
    free(stack);
}

static void add_spill_weight(LiveInterval *iv, uint32_t w) {
    uint64_t cap = UINT64_MAX >> 18u;
    uint64_t w64 = (uint64_t)w;
    if (iv->spill_weight >= cap - w64) iv->spill_weight = cap;
    else iv->spill_weight += w64;
}

static void add_alu_weight(LiveInterval *iv, uint32_t w) {
    uint64_t cap = UINT64_MAX >> 18u;
    uint64_t w64 = (uint64_t)w;
    if (iv->alu_weight >= cap - w64) iv->alu_weight = cap;
    else iv->alu_weight += w64;
}

/* =========================================================================
 * Liveness & Interval Construction
 * ========================================================================= */

static void compute_intervals(const MFunc *mf, const ArchRegDesc *desc,
                              const uint32_t *blk_weight,
                              const uint8_t *remat_ok, const uint32_t *max_use_bw,
                              LiveInterval *v_ivs,
                              LiveInterval *fixed_ivs, LiveInterval *explicit_fixed_ivs,
                              LiveInterval *call_iv, ColdCallCtx *cold) {
    uint32_t nb = mf->blocks.len;
    uint32_t nv = mf->vregs.len;
    if (nb == 0u) return;
    uint32_t words = (nv + 63u) / 64u;
    if (words == 0u) words = 1u;

    uint32_t *blk_start = (uint32_t *)calloc((size_t)nb + 1u, sizeof(uint32_t));
    uint32_t *blk_end   = (uint32_t *)calloc((size_t)nb + 1u, sizeof(uint32_t));
    uint64_t *b_use     = (uint64_t *)calloc((size_t)nb * words, sizeof(uint64_t));
    uint64_t *b_def     = (uint64_t *)calloc((size_t)nb * words, sizeof(uint64_t));
    uint64_t *b_in      = (uint64_t *)calloc((size_t)nb * words, sizeof(uint64_t));
    uint64_t *b_out     = (uint64_t *)calloc((size_t)nb * words, sizeof(uint64_t));
    if (!blk_start || !blk_end || !b_use || !b_def || !b_in || !b_out) abort();

    bool track_cold = (cold != NULL && cold->enabled && explicit_fixed_ivs != NULL);
    bool pair_fp_explicit  = track_cold && desc->fp_alias_mode == FP_ALIAS_EVEN_PAIR;
    bool low16_fp_explicit = track_cold && desc->fp_alias_mode == FP_ALIAS_LOW16 &&
                             desc->fp_pool != T2_FP_REGS_F32;
    uint64_t *cur_live         = NULL;
    uint8_t  *v_call_cnt       = NULL;
    uint8_t  *v_call_unsafe    = NULL;
    uint32_t *v_max_call_bw    = NULL;
    uint64_t *v_call_bw_sum    = NULL;
    uint8_t  *v_has_hot_call   = NULL;
    uint8_t  *v_has_cold_call  = NULL;
    uint8_t  *is_cold_call_blk = NULL;
    if (track_cold) {
        cur_live         = (uint64_t *)calloc((size_t)words, sizeof(uint64_t));
        v_call_cnt       = (uint8_t *)calloc((size_t)nv + 1u, sizeof(uint8_t));
        v_call_unsafe    = (uint8_t *)calloc((size_t)nv + 1u, sizeof(uint8_t));
        v_max_call_bw    = (uint32_t *)calloc((size_t)nv + 1u, sizeof(uint32_t));
        v_call_bw_sum    = (uint64_t *)calloc((size_t)nv + 1u, sizeof(uint64_t));
        v_has_hot_call   = (uint8_t *)calloc((size_t)nv + 1u, sizeof(uint8_t));
        v_has_cold_call  = (uint8_t *)calloc((size_t)nv + 1u, sizeof(uint8_t));
        is_cold_call_blk = (uint8_t *)calloc((size_t)nb, sizeof(uint8_t));
        uint8_t *blk_has_call = (uint8_t *)calloc((size_t)nb, sizeof(uint8_t));
        if (!cur_live || !v_call_cnt || !v_call_unsafe || !v_max_call_bw ||
            !v_call_bw_sum || !v_has_hot_call || !v_has_cold_call ||
            !is_cold_call_blk || !blk_has_call) abort();
        for (uint32_t bi_c = 0u; bi_c < nb; ++bi_c) {
            const MBlock *cblk = &mf->blocks.data[bi_c];
            for (uint32_t j_c = 0u; j_c < cblk->insts.len; ++j_c) {
                if (cblk->insts.data[j_c].is_call) {
                    blk_has_call[bi_c] = 1u;
                    break;
                }
            }
        }
        /* Identify 1-predecessor error / cold switch call arms that do not dominate
         * any loop latch (returning/exiting arms, multi-way switch cases, or conditional
         * arms with a call-free sibling bypass at >= loop weight). */
        for (uint32_t bi_c = 0u; bi_c < nb; ++bi_c) {
            if (!blk_has_call[bi_c]) continue;
            const MBlock *cblk = &mf->blocks.data[bi_c];
            uint32_t arm_b = bi_c;
            for (uint32_t hop = 0u; hop < 2u; ++hop) {
                if (mf->blocks.data[arm_b].preds.len != 1u) break;
                uint32_t up = mf->blocks.data[arm_b].preds.data[0];
                if (up >= nb || up == arm_b || up == bi_c) break;
                if (mf->blocks.data[up].succs.len != 1u) break;
                arm_b = up;
            }
            if (mf->blocks.data[arm_b].preds.len != 1u) continue;
            uint32_t par_b = mf->blocks.data[arm_b].preds.data[0];
            if (par_b >= nb || par_b == arm_b || par_b == bi_c) continue;
            const MBlock *pblk = &mf->blocks.data[par_b];
            if (pblk->succs.len < 2u) continue;
            bool exits_loop = true;
            for (uint32_t si_c = 0u; si_c < cblk->succs.len; ++si_c) {
                uint32_t sb_c = cblk->succs.data[si_c];
                if (sb_c >= nb || blk_weight[sb_c] >= blk_weight[bi_c]) {
                    exits_loop = false;
                    break;
                }
            }
            bool is_switch_arm = (pblk->succs.len >= 3u);
            bool has_callfree_bypass = false;
            if (!exits_loop && !is_switch_arm) {
                for (uint32_t si_c = 0u; si_c < pblk->succs.len; ++si_c) {
                    uint32_t other_s = pblk->succs.data[si_c];
                    if (other_s >= nb || other_s == arm_b || other_s == bi_c) continue;
                    if (mf->blocks.data[other_s].succs.len == 0u) continue;
                    if (blk_weight[other_s] > blk_weight[bi_c] ||
                        (blk_weight[other_s] == blk_weight[bi_c] && !blk_has_call[other_s])) {
                        has_callfree_bypass = true;
                        break;
                    }
                }
            }
            if (exits_loop || is_switch_arm || has_callfree_bypass) {
                is_cold_call_blk[bi_c] = 1u;
            }
        }
        free(blk_has_call);
    }

    bool track_split_gp = (desc->spill_gp_regs_len > 0u);
    uint8_t  *is_loop_hdr  = NULL;
    uint32_t *v_hdr_phi_bw = NULL;
    uint32_t  max_fn_bw    = 1u;
    if (track_split_gp) {
        is_loop_hdr  = (uint8_t *)calloc((size_t)nb, sizeof(uint8_t));
        v_hdr_phi_bw = (uint32_t *)calloc((size_t)nv + 1u, sizeof(uint32_t));
        if (!is_loop_hdr || !v_hdr_phi_bw) abort();
        for (uint32_t b = 0u; b < nb; ++b) {
            if (blk_weight[b] > max_fn_bw) max_fn_bw = blk_weight[b];
        }
        for (uint32_t h = 0u; h < nb; ++h) {
            if (blk_weight[h] < 8u) continue;
            const MBlock *hblk = &mf->blocks.data[h];
            if (hblk->preds.len < 2u) continue;
            bool has_outer_pred = false;
            bool has_loop_pred  = false;
            for (uint32_t pi_h = 0u; pi_h < hblk->preds.len; ++pi_h) {
                uint32_t pb = hblk->preds.data[pi_h];
                if (pb >= nb) continue;
                if (blk_weight[pb] < blk_weight[h]) has_outer_pred = true;
                else has_loop_pred = true;
            }
            if (has_outer_pred && has_loop_pred) is_loop_hdr[h] = 1u;
        }
    }

    /* 1. Assign dense even instruction positions across blocks.
     * Reserve 2 entry slots [bs, bs+2) before j==0 so uses at j==0 span [bs, bs+2)
     * while defs at j==0 start at pos = bs+2 (strictly disjoint from uses!). */
    uint32_t cur_pos = 2u;
    for (uint32_t b = 0u; b < nb; ++b) {
        blk_start[b] = cur_pos;
        cur_pos += 2u + mf->blocks.data[b].insts.len * 2u;
        blk_end[b] = cur_pos;
    }

    /* 2. Compute per-block use/def sets and loop-weighted spill costs. */
    for (uint32_t b = 0u; b < nb; ++b) {
        uint64_t *use_s = &b_use[(size_t)b * words];
        uint64_t *def_s = &b_def[(size_t)b * words];
        uint32_t bw = blk_weight[b];
        const MBlock *blk = &mf->blocks.data[b];
        uint32_t hdr_feed_bw = 0u;
        if (track_split_gp && bw >= 8u) {
            for (uint32_t si = 0u; si < blk->succs.len; ++si) {
                uint32_t sb = blk->succs.data[si];
                if (sb < nb && is_loop_hdr[sb] && blk_weight[sb] <= bw &&
                    (blk_weight[sb] >= 64u || blk_weight[sb] == max_fn_bw) &&
                    blk_weight[sb] > hdr_feed_bw) {
                    hdr_feed_bw = blk_weight[sb];
                }
            }
        }
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const MInst *ins = &blk->insts.data[j];
            if (ins->op == MI_PCOPY) {
                const MPCopyBundle *pc = &mf->pcopies.data[ins->aux_id];
                for (uint32_t k = 0u; k < pc->count; ++k) {
                    if (!pc->entries[k].src_is_imm) {
                        MVReg sv = pc->entries[k].src;
                        if (sv < nv) {
                            if (!bs_test(def_s, sv)) bs_set(use_s, sv);
                            add_spill_weight(&v_ivs[sv], bw);
                            if (bw > v_ivs[sv].max_bw) v_ivs[sv].max_bw = bw;
                            v_ivs[sv].is_global = true;
                        }
                    }
                }
                for (uint32_t k = 0u; k < pc->count; ++k) {
                    MVReg dv = pc->entries[k].dst;
                    if (dv < nv) {
                        bs_set(def_s, dv);
                        add_spill_weight(&v_ivs[dv], bw);
                        if (bw > v_ivs[dv].max_bw) v_ivs[dv].max_bw = bw;
                        v_ivs[dv].is_global = true;
                        if (v_hdr_phi_bw && hdr_feed_bw > v_hdr_phi_bw[dv]) {
                            v_hdr_phi_bw[dv] = hdr_feed_bw;
                        }
                    }
                }
                continue;
            }
            if (track_split_gp && bw >= 8u &&
                (ins->op == MI_T2_LD_IDX || ins->op == MI_T2_ST_IDX) &&
                ins->op_count >= 3u) {
                for (uint8_t k = 1u; k <= 2u; ++k) {
                    if (ins->ops[k].kind == MOP_VREG && ins->ops[k].is_use &&
                        ins->ops[k].u.vreg < nv) {
                        v_ivs[ins->ops[k].u.vreg].split_gp_low_boost = true;
                    }
                }
            }
            bool is_copy_op = (ins->op == MI_COPY || ins->op == MI_RV32_FMV_RR);
            /* Uses first */
            for (uint8_t k = 0u; k < ins->op_count; ++k) {
                if (ins->ops[k].kind == MOP_VREG && ins->ops[k].is_use) {
                    MVReg v = ins->ops[k].u.vreg;
                    if (v < nv) {
                        if (!bs_test(def_s, v)) bs_set(use_s, v);
                        add_spill_weight(&v_ivs[v], bw);
                        if (!is_copy_op) add_alu_weight(&v_ivs[v], bw);
                        if (bw > v_ivs[v].max_bw) v_ivs[v].max_bw = bw;
                    }
                }
            }
            /* Defs second */
            for (uint8_t k = 0u; k < ins->op_count; ++k) {
                if (ins->ops[k].kind == MOP_VREG && ins->ops[k].is_def) {
                    MVReg v = ins->ops[k].u.vreg;
                    if (v < nv) {
                        bs_set(def_s, v);
                        add_spill_weight(&v_ivs[v], bw);
                        if (!is_copy_op) add_alu_weight(&v_ivs[v], bw);
                        if (bw > v_ivs[v].max_bw) v_ivs[v].max_bw = bw;
                    }
                }
            }
        }
    }
    if (track_split_gp) {
        for (uint32_t v = 0u; v < nv; ++v) {
            if (v_hdr_phi_bw[v] > 0u && v_ivs[v].alu_weight >= (uint64_t)v_hdr_phi_bw[v]) {
                v_ivs[v].split_gp_low_boost = true;
            }
        }
        free(is_loop_hdr);
        free(v_hdr_phi_bw);
    }

    /* 3. Backward liveness fixed point. */
    bool changed = true;
    while (changed) {
        changed = false;
        for (uint32_t bi = nb; bi-- > 0u; ) {
            uint64_t *out_s = &b_out[(size_t)bi * words];
            uint64_t *in_s  = &b_in[(size_t)bi * words];
            const uint64_t *use_s = &b_use[(size_t)bi * words];
            const uint64_t *def_s = &b_def[(size_t)bi * words];
            const MBlock *blk = &mf->blocks.data[bi];

            for (uint32_t si = 0u; si < blk->succs.len; ++si) {
                uint32_t sb = blk->succs.data[si];
                const uint64_t *sin = &b_in[(size_t)sb * words];
                for (uint32_t w = 0u; w < words; ++w) {
                    uint64_t nv_bits = out_s[w] | sin[w];
                    if (nv_bits != out_s[w]) {
                        out_s[w] = nv_bits;
                        changed = true;
                    }
                }
            }
            for (uint32_t w = 0u; w < words; ++w) {
                uint64_t nv_in = use_s[w] | (out_s[w] & ~def_s[w]);
                if (nv_in != in_s[w]) {
                    in_s[w] = nv_in;
                    changed = true;
                }
            }
        }
    }

    /* 4. Build Wimmer-Franz intervals by walking blocks in reverse order. */
    for (uint32_t bi = nb; bi-- > 0u; ) {
        const MBlock *blk = &mf->blocks.data[bi];
        uint32_t bs = blk_start[bi];
        uint32_t be = blk_end[bi];
        const uint64_t *out_s = &b_out[(size_t)bi * words];

        if (track_cold) {
            memcpy(cur_live, out_s, (size_t)words * sizeof(uint64_t));
        }

        for (uint32_t wi = 0u; wi < words; ++wi) {
            uint64_t bits = out_s[wi];
            uint32_t base = wi << 6u;
            while (bits != 0u) {
                uint32_t v = base + ra_ctz64(bits);
                if (v < nv) {
                    iv_add_range_desc(&v_ivs[v], bs, be);
                    v_ivs[v].is_global = true;
                }
                bits &= bits - 1u;
            }
        }

        /* Track intra-block live physical registers backward so fixed preg ranges span
         * continuously from def to use with zero holes. */
        uint64_t preg_live = 0u;
        uint32_t preg_use_end[64];
        memset(preg_use_end, 0, sizeof(preg_use_end));

        for (uint32_t j = blk->insts.len; j-- > 0u; ) {
            const MInst *ins = &blk->insts.data[j];
            uint32_t pos = bs + 2u + j * 2u;

            if (ins->op == MI_PCOPY) {
                const MPCopyBundle *pc = &mf->pcopies.data[ins->aux_id];
                /* Defs start at pos (strictly disjoint from uses [bs, pos)). */
                for (uint32_t k = 0u; k < pc->count; ++k) {
                    MVReg dv = pc->entries[k].dst;
                    if (dv < nv) {
                        iv_trim_start_desc(&v_ivs[dv], pos);
                        if (track_cold) bs_clear(cur_live, dv);
                    }
                }
                /* Uses live up to pos. */
                for (uint32_t k = 0u; k < pc->count; ++k) {
                    if (!pc->entries[k].src_is_imm) {
                        MVReg sv = pc->entries[k].src;
                        if (sv < nv) {
                            iv_add_range_desc(&v_ivs[sv], bs, pos);
                            if (track_cold) bs_set(cur_live, sv);
                        }
                    }
                }
                continue;
            }

            /* Call clobbers: target-specific caller-saved GP & FP registers at [pos, pos+1). */
            if (ins->is_call) {
                iv_add_range_desc(call_iv, pos, pos + 1u);
                if (track_cold) {
                    bool unsafe_call = is_cold_split_unsafe_call(ins);
                    uint32_t raw_cbw = blk_weight[bi];
                    bool     cold_cb = (is_cold_call_blk[bi] != 0u);
                    uint32_t cbw     = cold_cb ? ((raw_cbw >= 8u) ? (raw_cbw >> 3u) : 1u) : raw_cbw;
                    for (uint32_t wi = 0u; wi < words; ++wi) {
                        uint64_t bits = cur_live[wi];
                        uint32_t base = wi << 6u;
                        while (bits != 0u) {
                            uint32_t lv = base + ra_ctz64(bits);
                            bits &= bits - 1u;
                            if (lv >= nv) continue;
                            bool def_by_call = false;
                            for (uint8_t dk = 0u; dk < ins->op_count; ++dk) {
                                if (ins->ops[dk].kind == MOP_VREG && ins->ops[dk].is_def &&
                                    ins->ops[dk].u.vreg == lv) {
                                    def_by_call = true;
                                    break;
                                }
                            }
                            if (def_by_call || unsafe_call) {
                                v_call_unsafe[lv] = 1u;
                            } else {
                                if (v_call_cnt[lv] < 255u) v_call_cnt[lv]++;
                                if (cold_cb) v_has_cold_call[lv] = 1u;
                                else if (raw_cbw >= 8u) v_has_hot_call[lv] = 1u;
                                if (cbw > v_max_call_bw[lv]) v_max_call_bw[lv] = cbw;
                                if (v_call_bw_sum[lv] <= UINT64_MAX - (uint64_t)cbw) {
                                    v_call_bw_sum[lv] += (uint64_t)cbw;
                                } else {
                                    v_call_bw_sum[lv] = UINT64_MAX;
                                }
                            }
                        }
                    }
                }
                uint64_t cmask = desc->call_clobber_mask;
                while (cmask != 0u) {
                    uint32_t p = ra_ctz64(cmask);
                    cmask &= cmask - 1u;
                    if ((preg_live & (UINT64_C(1) << p)) != 0u) {
                        uint32_t end_p = preg_use_end[p] > pos ? preg_use_end[p] : (pos + 1u);
                        iv_add_range_desc(&fixed_ivs[p], pos, end_p);
                        if (track_cold) {
                            iv_add_range_desc(&explicit_fixed_ivs[p], pos, end_p);
                            if (pair_fp_explicit && p >= 32u) {
                                iv_add_range_desc(&explicit_fixed_ivs[p & ~1u], pos, end_p);
                            }
                            if (low16_fp_explicit && p >= 48u) {
                                iv_add_range_desc(&explicit_fixed_ivs[p - 16u], pos, end_p);
                            }
                        }
                        preg_live &= ~(UINT64_C(1) << p);
                    } else {
                        iv_add_range_desc(&fixed_ivs[p], pos, pos + 1u);
                    }
                }
                if (pair_fp_explicit) {
                    /* Drain odd FP return regs (e.g. SPARC64 %f1) into their even double pair. */
                    uint64_t odd_fp = preg_live & UINT64_C(0xAAAAAAAA00000000);
                    while (odd_fp != 0u) {
                        uint32_t p = ra_ctz64(odd_fp);
                        odd_fp &= odd_fp - 1u;
                        uint32_t end_p = preg_use_end[p] > pos ? preg_use_end[p] : (pos + 1u);
                        iv_add_range_desc(&explicit_fixed_ivs[p], pos, end_p);
                        iv_add_range_desc(&explicit_fixed_ivs[p & ~1u], pos, end_p);
                        preg_live &= ~(UINT64_C(1) << p);
                    }
                }
            }

            /* Defs (and explicit fixed preg defs) */
            for (uint8_t k = 0u; k < ins->op_count; ++k) {
                if (ins->ops[k].kind == MOP_VREG && ins->ops[k].is_def) {
                    MVReg v = ins->ops[k].u.vreg;
                    if (v < nv) {
                        uint32_t def_pos = ins->ops[k].is_early_clobber ? (pos - 1u) : pos;
                        iv_trim_start_desc(&v_ivs[v], def_pos);
                        if (ins->ops[k].is_early_clobber) {
                            /* Cover [pos-1, pos+1) so early-clobber conflicts with uses [bs, pos). */
                            iv_add_range_desc(&v_ivs[v], def_pos, pos + 1u);
                        }
                        if (track_cold) bs_clear(cur_live, v);
                    }
                } else if (ins->ops[k].kind == MOP_PREG && ins->ops[k].is_def) {
                    MPReg p = ins->ops[k].u.preg;
                    if (p < 64u) {
                        uint32_t def_pos = ins->ops[k].is_early_clobber ? (pos - 1u) : pos;
                        uint32_t end_p = ((preg_live & (UINT64_C(1) << p)) != 0u && preg_use_end[p] > pos)
                                         ? preg_use_end[p] : (pos + 1u);
                        iv_add_range_desc(&fixed_ivs[p], def_pos, end_p);
                        if (track_cold) {
                            iv_add_range_desc(&explicit_fixed_ivs[p], def_pos, end_p);
                            if (pair_fp_explicit && p >= 32u) {
                                iv_add_range_desc(&explicit_fixed_ivs[p & ~1u], def_pos, end_p);
                            }
                            if (low16_fp_explicit && p >= 48u) {
                                iv_add_range_desc(&explicit_fixed_ivs[p - 16u], def_pos, end_p);
                            }
                        }
                        preg_live &= ~(UINT64_C(1) << p);
                    }
                }
            }

            /* Uses (and explicit fixed preg uses) */
            for (uint8_t k = 0u; k < ins->op_count; ++k) {
                if (ins->ops[k].kind == MOP_VREG && ins->ops[k].is_use) {
                    MVReg v = ins->ops[k].u.vreg;
                    if (v < nv) {
                        iv_add_range_desc(&v_ivs[v], bs, pos);
                        if (track_cold) bs_set(cur_live, v);
                    }
                } else if (ins->ops[k].kind == MOP_PREG && ins->ops[k].is_use) {
                    MPReg p = ins->ops[k].u.preg;
                    if (p < 64u) {
                        iv_add_range_desc(&fixed_ivs[p], pos - 1u, pos);
                        if (track_cold) {
                            iv_add_range_desc(&explicit_fixed_ivs[p], pos - 1u, pos);
                            if (pair_fp_explicit && p >= 32u) {
                                iv_add_range_desc(&explicit_fixed_ivs[p & ~1u], pos - 1u, pos);
                            }
                            if (low16_fp_explicit && p >= 48u) {
                                iv_add_range_desc(&explicit_fixed_ivs[p - 16u], pos - 1u, pos);
                            }
                        }
                        if ((preg_live & (UINT64_C(1) << p)) == 0u) {
                            preg_live |= (UINT64_C(1) << p);
                            preg_use_end[p] = pos;
                        }
                    }
                }
            }
        }

        /* Any preg live into the top of this block (e.g. ABI args at entry) spans [bs, use_end). */
        while (preg_live != 0u) {
            uint32_t p = ra_ctz64(preg_live);
            preg_live &= preg_live - 1u;
            uint32_t end_p = preg_use_end[p] > bs ? preg_use_end[p] : (bs + 1u);
            iv_add_range_desc(&fixed_ivs[p], bs, end_p);
            if (track_cold) {
                iv_add_range_desc(&explicit_fixed_ivs[p], bs, end_p);
                if (pair_fp_explicit && p >= 32u) {
                    iv_add_range_desc(&explicit_fixed_ivs[p & ~1u], bs, end_p);
                }
                if (low16_fp_explicit && p >= 48u) {
                    iv_add_range_desc(&explicit_fixed_ivs[p - 16u], bs, end_p);
                }
            }
        }
    }

    /* Reverse descending intervals into ascending sorted order. */
    for (uint32_t v = 0u; v < nv; ++v) iv_reverse(&v_ivs[v]);
    for (uint32_t p = 0u; p < 64u; ++p) iv_reverse(&fixed_ivs[p]);
    if (track_cold) {
        for (uint32_t p = 0u; p < 64u; ++p) iv_reverse(&explicit_fixed_ivs[p]);
    }
    iv_reverse(call_iv);

    /* Forward arg-window pass: span explicit_fixed_ivs[p] continuously from any
     * argument-setup def (MI_COPY preg_def / MI_PCOPY fixed_preg dst) through the
     * subsequent call position [def_pos, call_pos + 1) so no cold-split vreg can ever
     * be assigned a register that carries an argument into a call it crosses. */
    if (track_cold) {
        for (uint32_t bi = 0u; bi < nb; ++bi) {
            const MBlock *blk = &mf->blocks.data[bi];
            uint32_t bs = blk_start[bi];
            uint32_t arg_def_pos[64];
            memset(arg_def_pos, 0, sizeof(arg_def_pos));
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                const MInst *ins = &blk->insts.data[j];
                uint32_t pos = bs + 2u + j * 2u;
                if (ins->op == MI_PCOPY) {
                    const MPCopyBundle *pc = &mf->pcopies.data[ins->aux_id];
                    for (uint32_t k = 0u; k < pc->count; ++k) {
                        MVReg dv = pc->entries[k].dst;
                        if (dv < nv) {
                            MPReg fp = mf->vregs.data[dv].fixed_preg;
                            if (fp != MREG_NONE && fp < 64u) {
                                arg_def_pos[fp] = pos;
                                if (pair_fp_explicit && fp >= 32u) {
                                    arg_def_pos[fp & ~1u] = pos;
                                }
                                if (low16_fp_explicit && fp >= 48u) {
                                    arg_def_pos[fp - 16u] = pos;
                                }
                            }
                        }
                    }
                    continue;
                }
                if (ins->is_call) {
                    for (uint32_t p = 0u; p < 64u; ++p) {
                        if (arg_def_pos[p] != 0u) {
                            iv_add_range(&explicit_fixed_ivs[p], arg_def_pos[p], pos + 1u);
                            arg_def_pos[p] = 0u;
                        }
                    }
                }
                for (uint8_t k = 0u; k < ins->op_count; ++k) {
                    if (ins->ops[k].kind == MOP_PREG && ins->ops[k].is_use && !ins->is_call) {
                        MPReg p = ins->ops[k].u.preg;
                        if (p < 64u) {
                            arg_def_pos[p] = 0u;
                            if (pair_fp_explicit && p >= 32u) arg_def_pos[p & ~1u] = 0u;
                            if (low16_fp_explicit && p >= 48u) arg_def_pos[p - 16u] = 0u;
                        }
                    }
                }
                for (uint8_t k = 0u; k < ins->op_count; ++k) {
                    if (ins->ops[k].kind == MOP_PREG && ins->ops[k].is_def) {
                        MPReg p = ins->ops[k].u.preg;
                        if (p < 64u) {
                            arg_def_pos[p] = pos;
                            if (pair_fp_explicit && p >= 32u) arg_def_pos[p & ~1u] = pos;
                            if (low16_fp_explicit && p >= 48u) arg_def_pos[p - 16u] = pos;
                        }
                    }
                }
            }
        }
    }

    /* Precolored virtual registers reserve their fixed physical register. */
    for (uint32_t v = 0u; v < nv; ++v) {
        MPReg fp = mf->vregs.data[v].fixed_preg;
        if (fp != MREG_NONE && fp < 64u) {
            for (uint32_t r = 0u; r < v_ivs[v].len; ++r) {
                iv_add_range(&fixed_ivs[fp], v_ivs[v].ranges[r].start, v_ivs[v].ranges[r].end);
                if (track_cold) {
                    iv_add_range(&explicit_fixed_ivs[fp], v_ivs[v].ranges[r].start, v_ivs[v].ranges[r].end);
                    if (pair_fp_explicit && fp >= 32u) {
                        iv_add_range(&explicit_fixed_ivs[fp & ~1u], v_ivs[v].ranges[r].start, v_ivs[v].ranges[r].end);
                    }
                    if (low16_fp_explicit && fp >= 48u) {
                        iv_add_range(&explicit_fixed_ivs[fp - 16u], v_ivs[v].ranges[r].start, v_ivs[v].ranges[r].end);
                    }
                }
            }
        }
    }

    /* Finalize per-vreg cold-call splitting eligibility and preserve exact b_out sets:
     * Allow caller-saved live-range splitting whenever every crossed call is >= 8x
     * colder than max use (including bypassable cold call arms inside hot loops and
     * outer-loop calls relative to inner loops) AND total weighted save/reload cost
     * around crossed calls is strictly cheaper than spilling v at its uses/defs. */
    if (track_cold) {
        for (uint32_t v = 0u; v < nv; ++v) {
            uint32_t max_cc = v_has_hot_call[v] ? 4u : (v_has_cold_call[v] ? 24u : 16u);
            if (mf->vregs.data[v].fixed_preg == MREG_NONE &&
                !remat_ok[v] &&
                !v_call_unsafe[v] &&
                v_call_cnt[v] >= 1u && v_call_cnt[v] <= max_cc &&
                v_max_call_bw[v] > 0u &&
                (uint64_t)v_max_call_bw[v] * UINT64_C(8) <= (uint64_t)max_use_bw[v] &&
                v_call_bw_sum[v] <= (UINT64_MAX >> 1u) &&
                v_call_bw_sum[v] * UINT64_C(2) < (uint64_t)v_ivs[v].spill_weight) {
                cold->can_cold_split[v] = 1u;
            }
        }
        cold->b_out = b_out;
        cold->words = words;
        b_out = NULL; /* Ownership transferred to cold */
        free(cur_live);
        free(v_call_cnt);
        free(v_call_unsafe);
        free(v_max_call_bw);
        free(v_call_bw_sum);
        free(v_has_hot_call);
        free(v_has_cold_call);
        free(is_cold_call_blk);
    }

    free(blk_start);
    free(blk_end);
    free(b_use);
    free(b_def);
    free(b_in);
    free(b_out);
}

/* =========================================================================
 * Linear Scan Core (Per Register Class)
 * ========================================================================= */

typedef struct {
    MVReg    partner[8];
    uint32_t weight[8];
    uint8_t  count;
} CopyHints;

static void add_copy_hint(CopyHints *h, MVReg partner, uint32_t w) {
    uint32_t cap = UINT32_MAX / 2u;
    for (uint8_t i = 0u; i < h->count; ++i) {
        if (h->partner[i] == partner) {
            h->weight[i] = (h->weight[i] >= cap - w) ? cap : (h->weight[i] + w);
            return;
        }
    }
    if (h->count < 8u) {
        h->partner[h->count] = partner;
        h->weight[h->count]  = w;
        h->count++;
    } else {
        uint8_t min_i = 0u;
        for (uint8_t i = 1u; i < 8u; ++i) {
            if (h->weight[i] < h->weight[min_i]) min_i = i;
        }
        if (w > h->weight[min_i]) {
            h->partner[min_i] = partner;
            h->weight[min_i]  = w;
        }
    }
}

static bool has_copy_hint(const CopyHints *h, MVReg partner) {
    for (uint8_t i = 0u; i < h->count; ++i) {
        if (h->partner[i] == partner) return true;
    }
    return false;
}

static void remove_copy_hint(CopyHints *h, MVReg partner) {
    for (uint8_t i = 0u; i < h->count; ++i) {
        if (h->partner[i] == partner) {
            uint8_t last = (uint8_t)(h->count - 1u);
            h->partner[i] = h->partner[last];
            h->weight[i]  = h->weight[last];
            h->count = last;
            return;
        }
    }
}

static uint64_t iv_eff_spill_weight(const LiveInterval *iv, bool split_gp) {
    uint64_t w = iv->spill_weight;
    if (split_gp && iv->split_gp_low_boost && !iv->is_remat_const && iv->remat_cost == 0u) {
        uint64_t add = w >> 1u;
        uint64_t cap = UINT64_MAX >> 18u;
        w = (w >= cap - add) ? cap : (w + add);
    }
    return w;
}

static uint64_t iv_compute_spill_score(const LiveInterval *iv, uint32_t seg_len, bool split_gp) {
    if (iv->remat_is_zero) return 0u;
    uint64_t w = iv_eff_spill_weight(iv, split_gp);
    uint64_t span = (seg_len > 0u) ? (uint64_t)seg_len : UINT64_C(1);
    /* Sublinear (isqrt) span penalty: short temporaries (span 1..4) still strongly
     * beat long sparse same-depth spans (e.g. unrolled SHA-256 / Ascon / AES), while
     * loop-hot values (POW8 weight) beat colder lower-depth temporaries. */
    uint64_t r = UINT64_C(1);
    if (span > UINT64_C(1)) {
        uint64_t x = span;
        while ((r << 1u) * (r << 1u) <= x && r < UINT64_C(65536)) r <<= 1u;
        r = (r + x / r) >> 1u;
        r = (r + x / r) >> 1u;
        if (r == 0u) r = UINT64_C(1);
    }
    /* Cap span penalty for real loop-hot values and high-use depth-0 state (e.g. large
     * dispatch/match functions) so short temporaries do not evict core state. */
    if (!iv->is_remat_const && iv->remat_cost == 0u) {
        if (iv->max_bw >= 8u) {
            uint64_t r_cap = (iv->use_cnt >= 4u) ? UINT64_C(8) : UINT64_C(16);
            if (r > r_cap) r = r_cap;
        } else if (iv->use_cnt >= 6u) {
            if (r > UINT64_C(8)) r = UINT64_C(8);
        }
    }
    if (iv->remat_cost == 1u) {
        if (w <= 8u) return 0u;
        uint64_t sc = (w << 9u) / r;
        return sc > 0u ? sc : 1u;
    }
    if (iv->remat_cost == 2u || iv->is_remat_const) {
        if (w <= 4u) return 0u;
        uint64_t sc = (w << 13u) / r;
        return sc > 0u ? sc : 1u;
    }
    uint64_t sc = (w << 16u) / r;
    return sc > 0u ? sc : 1u;
}

static uint32_t iv_eff_bw(const LiveInterval *iv, bool fp_remat_keep_loop) {
    if (iv->remat_is_zero) return 0u;
    uint32_t bw = iv->max_bw > 0u ? iv->max_bw : 1u;
    if (iv->remat_cost > 0u || iv->is_remat_const) {
        /* Cap ALL rematerializable constants strictly below real loop values (max_bw >= 8)
         * so cold deep-nested constants can never pop before or displace real loop state. */
        if (iv->remat_cost == 1u) {
            if (fp_remat_keep_loop && iv->rclass == MREG_CLASS_FP && bw >= 8u) {
                uint32_t eb = bw >> 3u;
                if (eb < 2u) eb = 2u;
                return eb > 4u ? 4u : eb;
            }
            if (bw < 8u) return 0u;
            uint32_t eb = bw >> 4u;
            if (eb < 1u) eb = 1u;
            return eb > 2u ? 2u : eb;
        }
        if (bw < 8u) return 1u;
        uint32_t eb = bw >> 3u;
        if (eb < 2u) eb = 2u;
        return eb > 4u ? 4u : eb;
    }
    return bw;
}

/* Strict total priority order for greedy allocation:
 *   1. Effective loop-depth heat (inner loops before outer code; real before remat).
 *   2. Rematerialization tier (real values before 2-insn remats before 1-insn remats).
 *   3. Ascending start_pos (optimal interval-graph packing on straight-line code and
 *      tight loop bodies — zero hole fragmentation — while loop-header PHIs still
 *      allocate first at the top of each loop tier), then lower vreg for determinism. */
static bool iv_heap_gt(const LiveInterval *v_ivs, bool fp_remat_keep_loop,
                       bool split_gp_prio, uint32_t a, uint32_t b) {
    const LiveInterval *ia = &v_ivs[a];
    const LiveInterval *ib = &v_ivs[b];
    uint32_t ea = iv_eff_bw(ia, fp_remat_keep_loop);
    uint32_t eb = iv_eff_bw(ib, fp_remat_keep_loop);
    if (ea != eb) return ea > eb;
    if (ia->remat_cost != ib->remat_cost) {
        uint8_t ra = (ia->remat_cost == 0u) ? 2u : (ia->remat_cost == 2u ? 1u : 0u);
        uint8_t rb = (ib->remat_cost == 0u) ? 2u : (ib->remat_cost == 2u ? 1u : 0u);
        if (ra != rb) return ra > rb;
    }
    (void)split_gp_prio;
    if (ia->start_pos != ib->start_pos) return ia->start_pos < ib->start_pos;
    return a < b;
}

static void heap_push(uint32_t *heap, uint32_t *heap_len,
                      const LiveInterval *v_ivs, bool fp_remat_keep_loop,
                      bool split_gp_prio, uint32_t v) {
    uint32_t idx = (*heap_len)++;
    heap[idx] = v;
    while (idx > 0u) {
        uint32_t par = (idx - 1u) >> 1u;
        if (!iv_heap_gt(v_ivs, fp_remat_keep_loop, split_gp_prio, heap[idx], heap[par])) break;
        uint32_t tmp = heap[par];
        heap[par] = heap[idx];
        heap[idx] = tmp;
        idx = par;
    }
}

static uint32_t heap_pop(uint32_t *heap, uint32_t *heap_len,
                         const LiveInterval *v_ivs, bool fp_remat_keep_loop,
                         bool split_gp_prio) {
    uint32_t top = heap[0];
    uint32_t n = --(*heap_len);
    if (n > 0u) {
        heap[0] = heap[n];
        uint32_t idx = 0u;
        for (;;) {
            uint32_t l = (idx << 1u) + 1u;
            if (l >= n) break;
            uint32_t r = l + 1u;
            uint32_t best = (r < n && iv_heap_gt(v_ivs, fp_remat_keep_loop, split_gp_prio, heap[r], heap[l])) ? r : l;
            if (!iv_heap_gt(v_ivs, fp_remat_keep_loop, split_gp_prio, heap[best], heap[idx])) break;
            uint32_t tmp = heap[idx];
            heap[idx] = heap[best];
            heap[best] = tmp;
            idx = best;
        }
    }
    return top;
}

/* =========================================================================
 * Live-Range Gap Splitting Around Live-Through Natural Loops
 * =========================================================================
 * Discovers clean single-entry contiguous natural loops L (single clean
 * preheader, dedicated outside exits, no unwind/switch-table ambiguity) so
 * Pass 2.5 in run_linear_scan_class can carve L out of a live-through outer
 * vreg u, freeing u's physical register p for hotter inner-loop vregs while
 * emitting a single spill store in L's preheader and reloads at live exits. */

enum {
    MAX_GAP_LOOPS  = 32,
    MAX_GAP_SPLITS = 32
};

typedef struct {
    uint32_t  hdr;
    uint32_t  pre_blk;
    uint32_t  b_lo;
    uint32_t  b_hi;
    uint32_t  start;       /* blk_start[b_lo] */
    uint32_t  end;         /* blk_end[b_hi] */
    uint32_t *exits;       /* Dedicated outside exit blocks */
    uint32_t  nexits;
    uint32_t  hdr_weight;
} GapLoop;

typedef struct {
    MVReg    vreg;
    MPReg    preg;
    uint32_t loop_idx;
    bool     active;
} GapSplitRec;

typedef struct {
    GapLoop      loops[MAX_GAP_LOOPS];
    uint32_t     nloops;
    uint32_t    *blk_start;       /* [nb] */
    uint32_t    *blk_end;         /* [nb] */
    uint32_t    *v_touched_mask;  /* [nv] bit li set if v has any def/use in loop li */
    uint32_t    *v_pre_pcopy_def; /* [nv] bit li set if v is a dst in loop li pre_blk MI_PCOPY */
    uint32_t    *v_gap_mask;      /* [nv] bit li set if v currently has active gap split on loop li */
    int32_t     *gap_slot;        /* [nv] dedicated/colored spill slot for gap-split vreg, else -1 */
    GapSplitRec  splits[MAX_GAP_SPLITS];
    uint32_t     nsplits;
    MVReg       *pre_vregs;
    uint32_t    *pre_off;         /* [nb + 1] CSR offsets into pre_vregs */
    MVReg       *exit_vregs;
    uint32_t    *exit_off;        /* [nb + 1] CSR offsets into exit_vregs */
    uint32_t     total_active;
} GapSplitCtx;

static bool preheader_is_clean(const MFunc *mf, uint32_t prehdr, uint32_t hdr);

static void gap_split_ctx_free(GapSplitCtx *gap) {
    if (!gap) return;
    for (uint32_t li = 0u; li < gap->nloops; ++li) {
        free(gap->loops[li].exits);
    }
    free(gap->blk_start);
    free(gap->blk_end);
    free(gap->v_touched_mask);
    free(gap->v_pre_pcopy_def);
    free(gap->v_gap_mask);
    free(gap->gap_slot);
    free(gap->pre_vregs);
    free(gap->pre_off);
    free(gap->exit_vregs);
    free(gap->exit_off);
    memset(gap, 0, sizeof(*gap));
}

static bool iv_intersects_range(const LiveInterval *iv, uint32_t rs, uint32_t re) {
    if (iv->len == 0u || rs >= re) return false;
    if (iv->ranges[iv->len - 1u].end <= rs || re <= iv->ranges[0].start) return false;
    for (uint32_t i = 0u; i < iv->len; ++i) {
        if (iv->ranges[i].start >= re) break;
        if (iv->ranges[i].end > rs) return true;
    }
    return false;
}

/* Exact intersection test between intervals a and b ignoring any sub-intervals
 * covered by pairwise-disjoint carved loops in gap_mask. */
static bool iv_intersects_outside_gaps(const LiveInterval *a, const LiveInterval *b,
                                       uint32_t gap_mask, const GapLoop *loops) {
    if (!iv_intersects_fast(a, b)) return false;
    if (gap_mask == 0u || loops == NULL) return true;
    uint32_t i = 0u, j = 0u;
    while (i < a->len && j < b->len) {
        uint32_t s = a->ranges[i].start > b->ranges[j].start ? a->ranges[i].start : b->ranges[j].start;
        uint32_t e = a->ranges[i].end   < b->ranges[j].end   ? a->ranges[i].end   : b->ranges[j].end;
        if (s < e) {
            uint32_t pos = s;
            while (pos < e) {
                uint32_t m = gap_mask;
                bool covered = false;
                while (m != 0u) {
                    uint32_t li = ra_ctz64((uint64_t)m);
                    m &= m - 1u;
                    if (loops[li].start <= pos && pos < loops[li].end) {
                        pos = loops[li].end;
                        covered = true;
                        break;
                    }
                }
                if (!covered) return true;
            }
        }
        if (a->ranges[i].end <= b->ranges[j].end) i++;
        else j++;
    }
    return false;
}

static uint64_t gap_loop_split_cost(const GapSplitCtx *gap,
                                    const uint32_t *blk_weight,
                                    const LiveInterval *uiv,
                                    uint32_t li,
                                    uint32_t *out_live_exits) {
    const GapLoop *gl = &gap->loops[li];
    uint64_t cost = (uint64_t)blk_weight[gl->pre_blk];
    uint32_t nlive = 0u;
    for (uint32_t ei = 0u; ei < gl->nexits; ++ei) {
        uint32_t eb = gl->exits[ei];
        if (iv_covers_pos(uiv, gap->blk_start[eb])) {
            uint64_t ew = (uint64_t)blk_weight[eb];
            cost = (cost <= UINT64_MAX - ew) ? (cost + ew) : UINT64_MAX;
            nlive++;
        }
    }
    if (out_live_exits) *out_live_exits = nlive;
    return cost;
}

static int cmp_gap_loop_cand(const void *pa, const void *pb) {
    const GapLoop *a = (const GapLoop *)pa;
    const GapLoop *b = (const GapLoop *)pb;
    if (a->hdr_weight > b->hdr_weight) return -1;
    if (a->hdr_weight < b->hdr_weight) return 1;
    uint32_t sa = a->b_hi - a->b_lo;
    uint32_t sb = b->b_hi - b->b_lo;
    if (sa < sb) return -1;
    if (sa > sb) return 1;
    if (a->hdr < b->hdr) return -1;
    if (a->hdr > b->hdr) return 1;
    return 0;
}

static void discover_gap_loops(const MFunc *mf, const uint32_t *blk_weight,
                               GapSplitCtx *gap) {
    memset(gap, 0, sizeof(*gap));
    uint32_t nb = mf->blocks.len;
    uint32_t nv = mf->vregs.len;
    if (nb < 3u || nb > 512u || nv == 0u ||
        mf->has_returns_twice_call || mf->has_alloca_dyn ||
        (mf->pir_fn && (mf->pir_fn->attrs & PIR_FATTR_RETURNS_TWICE) != 0u)) {
        return;
    }
    bool any_loop_bw = false;
    for (uint32_t b = 0u; b < nb; ++b) {
        if (blk_weight[b] > 1u) { any_loop_bw = true; break; }
    }
    if (!any_loop_bw) return;

    uint32_t *blk_start  = (uint32_t *)malloc((size_t)nb * sizeof(uint32_t));
    uint32_t *blk_end    = (uint32_t *)malloc((size_t)nb * sizeof(uint32_t));
    uint8_t  *reach      = (uint8_t *)calloc((size_t)nb, sizeof(uint8_t));
    uint8_t  *jtable_tgt = (uint8_t *)calloc((size_t)nb, sizeof(uint8_t));
    uint32_t *tin        = (uint32_t *)calloc((size_t)nb, sizeof(uint32_t));
    uint32_t *tout       = (uint32_t *)calloc((size_t)nb, sizeof(uint32_t));
    uint32_t *dfs_blk    = (uint32_t *)malloc((size_t)nb * sizeof(uint32_t));
    uint32_t *dfs_si     = (uint32_t *)malloc((size_t)nb * sizeof(uint32_t));
    uint8_t  *in_loop    = (uint8_t *)malloc((size_t)nb * sizeof(uint8_t));
    uint8_t  *tmp_loop   = (uint8_t *)malloc((size_t)nb * sizeof(uint8_t));
    uint8_t  *exit_mark  = (uint8_t *)malloc((size_t)nb * sizeof(uint8_t));
    if (!blk_start || !blk_end || !reach || !jtable_tgt || !tin || !tout ||
        !dfs_blk || !dfs_si || !in_loop || !tmp_loop || !exit_mark) abort();

    uint32_t cur_pos = 2u;
    for (uint32_t b = 0u; b < nb; ++b) {
        blk_start[b] = cur_pos;
        cur_pos += 2u + mf->blocks.data[b].insts.len * 2u;
        blk_end[b] = cur_pos;
    }
    for (uint32_t ji = 0u; ji < mf->jtables.len; ++ji) {
        const MJTable *jt = &mf->jtables.data[ji];
        if (jt->default_blk < nb) jtable_tgt[jt->default_blk] = 1u;
        for (uint32_t e = 0u; e < jt->num_entries; ++e) {
            if (jt->targets[e] < nb) jtable_tgt[jt->targets[e]] = 1u;
        }
    }

    uint32_t timer  = 0u;
    uint32_t dfs_sp = 0u;
    reach[0]        = 1u;
    tin[0]          = ++timer;
    dfs_blk[dfs_sp] = 0u;
    dfs_si[dfs_sp]  = 0u;
    dfs_sp++;
    while (dfs_sp > 0u) {
        uint32_t cur = dfs_blk[dfs_sp - 1u];
        const MBlock *cblk = &mf->blocks.data[cur];
        if (dfs_si[dfs_sp - 1u] < cblk->succs.len) {
            uint32_t s = cblk->succs.data[dfs_si[dfs_sp - 1u]++];
            if (s < nb && !reach[s]) {
                reach[s]        = 1u;
                tin[s]          = ++timer;
                dfs_blk[dfs_sp] = s;
                dfs_si[dfs_sp]  = 0u;
                dfs_sp++;
            }
        } else {
            tout[cur] = timer;
            dfs_sp--;
        }
    }
    free(dfs_si);

    enum { MAX_GAP_CANDS = 256 };
    GapLoop *cands = (GapLoop *)calloc((size_t)MAX_GAP_CANDS, sizeof(GapLoop));
    if (!cands) abort();
    uint32_t ncands = 0u;
    uint32_t *bstack = dfs_blk;

    for (uint32_t h = 1u; h < nb && ncands < (uint32_t)MAX_GAP_CANDS; ++h) {
        if (!reach[h] || jtable_tgt[h]) continue;
        const MBlock *hblk = &mf->blocks.data[h];
        if (hblk->preds.len < 2u) continue;

        bool has_dfs_back = false;
        for (uint32_t pi_h = 0u; pi_h < hblk->preds.len; ++pi_h) {
            uint32_t bp = hblk->preds.data[pi_h];
            if (bp < nb && reach[bp] && tin[h] <= tin[bp] && tout[bp] <= tout[h]) {
                has_dfs_back = true;
                break;
            }
        }
        if (!has_dfs_back) continue;

        memset(in_loop, 0, nb);
        bool has_valid = false;
        for (uint32_t pi_h = 0u; pi_h < hblk->preds.len; ++pi_h) {
            uint32_t bp = hblk->preds.data[pi_h];
            if (bp >= nb || !reach[bp] || !(tin[h] <= tin[bp] && tout[bp] <= tout[h])) continue;
            memset(tmp_loop, 0, nb);
            tmp_loop[h] = 1u;
            uint32_t sp = 0u;
            if (!tmp_loop[bp]) {
                tmp_loop[bp] = 1u;
                bstack[sp++] = bp;
            }
            bool bad = false;
            while (sp > 0u) {
                uint32_t cur = bstack[--sp];
                const MBlock *cblk = &mf->blocks.data[cur];
                for (uint32_t pi = 0u; pi < cblk->preds.len; ++pi) {
                    uint32_t pr = cblk->preds.data[pi];
                    if (pr >= nb || !reach[pr]) continue;
                    if (!tmp_loop[pr]) {
                        if (pr == 0u) { bad = true; break; }
                        tmp_loop[pr] = 1u;
                        bstack[sp++] = pr;
                    }
                }
                if (bad) break;
            }
            if (!bad) {
                has_valid = true;
                for (uint32_t k = 0u; k < nb; ++k) {
                    if (tmp_loop[k]) in_loop[k] = 1u;
                }
            }
        }
        if (!has_valid) continue;

        /* Verify strict single-entry, contiguous block span [b_lo, b_hi], and no jtable/fallthrough entry. */
        bool loop_ok = true;
        uint32_t b_lo = nb, b_hi = 0u, lcnt = 0u;
        for (uint32_t k = 0u; k < nb && loop_ok; ++k) {
            if (!in_loop[k]) continue;
            if (k < b_lo) b_lo = k;
            if (k > b_hi) b_hi = k;
            lcnt++;
            if (jtable_tgt[k]) { loop_ok = false; break; }
            if (k != h) {
                const MBlock *kblk = &mf->blocks.data[k];
                for (uint32_t pi = 0u; pi < kblk->preds.len; ++pi) {
                    uint32_t pr = kblk->preds.data[pi];
                    if (pr >= nb || !in_loop[pr]) { loop_ok = false; break; }
                }
                if (loop_ok && k > 0u && !in_loop[k - 1u]) {
                    const MBlock *prev = &mf->blocks.data[k - 1u];
                    if (prev->insts.len == 0u ||
                        !mopcode_is_uncond_term(prev->insts.data[prev->insts.len - 1u].op)) {
                        loop_ok = false;
                    }
                }
            }
        }
        if (!loop_ok || lcnt == 0u || lcnt != (b_hi - b_lo + 1u)) continue;

        /* Verify unique clean preheader outside L with no unwind/invoke calls. */
        uint32_t pre_blk = MBLOCK_NONE;
        bool pre_ok = true;
        for (uint32_t pi_h = 0u; pi_h < hblk->preds.len; ++pi_h) {
            uint32_t pr = hblk->preds.data[pi_h];
            if (pr >= nb) { pre_ok = false; break; }
            if (in_loop[pr]) continue;
            if (!reach[pr]) { pre_ok = false; break; }
            if (pre_blk == MBLOCK_NONE) pre_blk = pr;
            else if (pre_blk != pr) { pre_ok = false; break; }
        }
        if (!pre_ok || pre_blk == MBLOCK_NONE || pre_blk == h ||
            in_loop[pre_blk] || !preheader_is_clean(mf, pre_blk, h)) {
            continue;
        }
        {
            const MBlock *pblk = &mf->blocks.data[pre_blk];
            for (uint32_t j = 0u; j < pblk->insts.len; ++j) {
                if (pblk->insts.data[j].is_call &&
                    is_cold_split_unsafe_call(&pblk->insts.data[j])) {
                    pre_ok = false;
                    break;
                }
            }
        }
        if (!pre_ok) continue;

        /* Reject loops with unwind/invoke calls or switch-table ambiguity. */
        for (uint32_t k = b_lo; k <= b_hi && loop_ok; ++k) {
            const MBlock *kblk = &mf->blocks.data[k];
            for (uint32_t j = 0u; j < kblk->insts.len; ++j) {
                const MInst *ins = &kblk->insts.data[j];
                if ((ins->is_call && is_cold_split_unsafe_call(ins)) ||
                    mopcode_is_switch_tbl(ins->op)) {
                    loop_ok = false;
                    break;
                }
                for (uint8_t oi = 0u; oi < ins->op_count; ++oi) {
                    if (ins->ops[oi].kind == MOP_JTABLE) { loop_ok = false; break; }
                }
                if (!loop_ok) break;
            }
        }
        if (!loop_ok) continue;

        /* Collect distinct outside exits and enforce strict dedicated-exit invariant. */
        memset(exit_mark, 0, nb);
        uint32_t nexits = 0u;
        bool ded_exits = true;
        for (uint32_t k = b_lo; k <= b_hi && ded_exits; ++k) {
            const MBlock *kblk = &mf->blocks.data[k];
            for (uint32_t si = 0u; si < kblk->succs.len; ++si) {
                uint32_t sb = kblk->succs.data[si];
                if (sb >= nb) { ded_exits = false; break; }
                if (in_loop[sb] || exit_mark[sb]) continue;
                exit_mark[sb] = 1u;
                nexits++;
                if (sb == 0u || sb == pre_blk || jtable_tgt[sb]) {
                    ded_exits = false;
                    break;
                }
                const MBlock *eblk = &mf->blocks.data[sb];
                for (uint32_t epi = 0u; epi < eblk->preds.len; ++epi) {
                    uint32_t epr = eblk->preds.data[epi];
                    if (epr >= nb || !in_loop[epr]) { ded_exits = false; break; }
                }
                if (ded_exits && sb > 0u && !in_loop[sb - 1u]) {
                    const MBlock *eprev = &mf->blocks.data[sb - 1u];
                    if (eprev->insts.len == 0u ||
                        !mopcode_is_uncond_term(eprev->insts.data[eprev->insts.len - 1u].op)) {
                        ded_exits = false;
                        break;
                    }
                }
                if (!ded_exits) break;
            }
        }
        if (!ded_exits || nexits == 0u) continue;

        GapLoop *gl = &cands[ncands++];
        gl->hdr        = h;
        gl->pre_blk    = pre_blk;
        gl->b_lo       = b_lo;
        gl->b_hi       = b_hi;
        gl->start      = blk_start[b_lo];
        gl->end        = blk_end[b_hi];
        gl->hdr_weight = blk_weight[h];
        gl->exits      = (uint32_t *)malloc((size_t)nexits * sizeof(uint32_t));
        if (!gl->exits) abort();
        uint32_t ei = 0u;
        for (uint32_t k = 0u; k < nb; ++k) {
            if (exit_mark[k]) gl->exits[ei++] = k;
        }
        gl->nexits = ei;
    }

    free(exit_mark);
    free(tmp_loop);
    free(in_loop);
    free(dfs_blk);
    free(tout);
    free(tin);
    free(jtable_tgt);
    free(reach);

    if (ncands == 0u) {
        free(cands);
        free(blk_start);
        free(blk_end);
        return;
    }
    if (ncands > (uint32_t)MAX_GAP_LOOPS) {
        qsort(cands, ncands, sizeof(GapLoop), cmp_gap_loop_cand);
        for (uint32_t ci = (uint32_t)MAX_GAP_LOOPS; ci < ncands; ++ci) {
            free(cands[ci].exits);
        }
        ncands = (uint32_t)MAX_GAP_LOOPS;
    }
    for (uint32_t li = 0u; li < ncands; ++li) {
        gap->loops[li] = cands[li];
    }
    gap->nloops    = ncands;
    gap->blk_start = blk_start;
    gap->blk_end   = blk_end;
    free(cands);

    gap->v_touched_mask  = (uint32_t *)calloc((size_t)nv + 1u, sizeof(uint32_t));
    gap->v_pre_pcopy_def = (uint32_t *)calloc((size_t)nv + 1u, sizeof(uint32_t));
    gap->v_gap_mask      = (uint32_t *)calloc((size_t)nv + 1u, sizeof(uint32_t));
    gap->gap_slot        = (int32_t *)malloc(((size_t)nv + 1u) * sizeof(int32_t));
    if (!gap->v_touched_mask || !gap->v_pre_pcopy_def ||
        !gap->v_gap_mask || !gap->gap_slot) abort();
    for (uint32_t v = 0u; v <= nv; ++v) gap->gap_slot[v] = -1;

    /* Precompute exact per-loop vreg touch masks (all defs/uses including backedge MI_PCOPY)
     * and preheader MI_PCOPY def masks so Pass 2.5 checks live-through gaps in O(1). */
    for (uint32_t li = 0u; li < gap->nloops; ++li) {
        const GapLoop *gl = &gap->loops[li];
        uint32_t lbit = UINT32_C(1) << li;
        for (uint32_t b = gl->b_lo; b <= gl->b_hi; ++b) {
            const MBlock *blk = &mf->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                const MInst *ins = &blk->insts.data[j];
                if (ins->op == MI_PCOPY) {
                    const MPCopyBundle *pc = &mf->pcopies.data[ins->aux_id];
                    for (uint32_t k = 0u; k < pc->count; ++k) {
                        if (pc->entries[k].dst < nv) {
                            gap->v_touched_mask[pc->entries[k].dst] |= lbit;
                        }
                        if (!pc->entries[k].src_is_imm && pc->entries[k].src < nv) {
                            gap->v_touched_mask[pc->entries[k].src] |= lbit;
                        }
                    }
                    continue;
                }
                for (uint8_t k = 0u; k < ins->op_count; ++k) {
                    if (ins->ops[k].kind == MOP_VREG && ins->ops[k].u.vreg < nv) {
                        gap->v_touched_mask[ins->ops[k].u.vreg] |= lbit;
                    }
                }
            }
        }
        const MBlock *pblk = &mf->blocks.data[gl->pre_blk];
        for (uint32_t j = 0u; j < pblk->insts.len; ++j) {
            const MInst *ins = &pblk->insts.data[j];
            if (ins->op != MI_PCOPY) continue;
            const MPCopyBundle *pc = &mf->pcopies.data[ins->aux_id];
            for (uint32_t k = 0u; k < pc->count; ++k) {
                if (pc->entries[k].dst < nv) {
                    gap->v_pre_pcopy_def[pc->entries[k].dst] |= lbit;
                }
            }
        }
    }
}

static void gap_split_build_plan(const MFunc *mf, const LiveInterval *v_ivs,
                                 GapSplitCtx *gap) {
    if (!gap || gap->nloops == 0u || gap->nsplits == 0u) return;
    uint32_t nb = mf->blocks.len;
    uint32_t active_cnt = 0u;
    for (uint32_t si = 0u; si < gap->nsplits; ++si) {
        const GapSplitRec *rec = &gap->splits[si];
        if (!rec->active) continue;
        MVReg u = rec->vreg;
        if (mf->vregs.data[u].assigned_preg != rec->preg || gap->gap_slot[u] < 0) continue;
        active_cnt++;
    }
    if (active_cnt == 0u) return;

    gap->pre_off  = (uint32_t *)calloc((size_t)nb + 1u, sizeof(uint32_t));
    gap->exit_off = (uint32_t *)calloc((size_t)nb + 1u, sizeof(uint32_t));
    if (!gap->pre_off || !gap->exit_off) abort();

    for (uint32_t si = 0u; si < gap->nsplits; ++si) {
        const GapSplitRec *rec = &gap->splits[si];
        if (!rec->active) continue;
        MVReg u = rec->vreg;
        if (mf->vregs.data[u].assigned_preg != rec->preg || gap->gap_slot[u] < 0) continue;
        const GapLoop *gl = &gap->loops[rec->loop_idx];
        gap->pre_off[gl->pre_blk + 1u]++;
        for (uint32_t ei = 0u; ei < gl->nexits; ++ei) {
            uint32_t eb = gl->exits[ei];
            if (iv_covers_pos(&v_ivs[u], gap->blk_start[eb])) {
                gap->exit_off[eb + 1u]++;
            }
        }
    }
    for (uint32_t b = 0u; b < nb; ++b) {
        gap->pre_off[b + 1u]  += gap->pre_off[b];
        gap->exit_off[b + 1u] += gap->exit_off[b];
    }
    uint32_t total_pre  = gap->pre_off[nb];
    uint32_t total_exit = gap->exit_off[nb];
    gap->pre_vregs  = (MVReg *)malloc(((size_t)total_pre + 1u) * sizeof(MVReg));
    gap->exit_vregs = (MVReg *)malloc(((size_t)total_exit + 1u) * sizeof(MVReg));
    uint32_t *pre_cur  = (uint32_t *)malloc((size_t)nb * sizeof(uint32_t));
    uint32_t *exit_cur = (uint32_t *)malloc((size_t)nb * sizeof(uint32_t));
    if (!gap->pre_vregs || !gap->exit_vregs || !pre_cur || !exit_cur) abort();
    memcpy(pre_cur,  gap->pre_off,  (size_t)nb * sizeof(uint32_t));
    memcpy(exit_cur, gap->exit_off, (size_t)nb * sizeof(uint32_t));

    for (uint32_t si = 0u; si < gap->nsplits; ++si) {
        const GapSplitRec *rec = &gap->splits[si];
        if (!rec->active) continue;
        MVReg u = rec->vreg;
        if (mf->vregs.data[u].assigned_preg != rec->preg || gap->gap_slot[u] < 0) continue;
        const GapLoop *gl = &gap->loops[rec->loop_idx];
        gap->pre_vregs[pre_cur[gl->pre_blk]++] = u;
        for (uint32_t ei = 0u; ei < gl->nexits; ++ei) {
            uint32_t eb = gl->exits[ei];
            if (iv_covers_pos(&v_ivs[u], gap->blk_start[eb])) {
                gap->exit_vregs[exit_cur[eb]++] = u;
            }
        }
    }
    free(pre_cur);
    free(exit_cur);
    gap->total_active = active_cnt;
}

/* Flat sorted per-physical-register interval list for cache-friendly exact hole reuse. */
typedef struct {
    uint32_t start;
    uint32_t end;
    uint32_t v;
} RegEntry;

typedef struct {
    RegEntry *data;
    uint32_t  len;
    uint32_t  cap;
    uint32_t  max_end;
} RegList;

static void reg_list_insert(RegList *rl, uint32_t start, uint32_t end, uint32_t v) {
    if (rl->len == rl->cap) {
        uint32_t ncap = rl->cap ? rl->cap * 2u : 8u;
        rl->data = (RegEntry *)realloc(rl->data, (size_t)ncap * sizeof(RegEntry));
        if (!rl->data) abort();
        rl->cap = ncap;
    }
    uint32_t lo = 0u, hi = rl->len;
    while (lo < hi) {
        uint32_t mid = lo + ((hi - lo) >> 1u);
        if (rl->data[mid].start < start ||
            (rl->data[mid].start == start && rl->data[mid].v < v)) {
            lo = mid + 1u;
        } else {
            hi = mid;
        }
    }
    if (lo < rl->len) {
        memmove(&rl->data[lo + 1u], &rl->data[lo],
                (size_t)(rl->len - lo) * sizeof(RegEntry));
    }
    rl->data[lo].start = start;
    rl->data[lo].end   = end;
    rl->data[lo].v     = v;
    rl->len++;
    if (end > rl->max_end) rl->max_end = end;
}

static void reg_list_remove_v(RegList *rl, uint32_t start, uint32_t v) {
    uint32_t lo = 0u, hi = rl->len;
    while (lo < hi) {
        uint32_t mid = lo + ((hi - lo) >> 1u);
        if (rl->data[mid].start < start ||
            (rl->data[mid].start == start && rl->data[mid].v < v)) {
            lo = mid + 1u;
        } else {
            hi = mid;
        }
    }
    if (lo >= rl->len || rl->data[lo].v != v) return;
    uint32_t rem_end = rl->data[lo].end;
    if (lo + 1u < rl->len) {
        memmove(&rl->data[lo], &rl->data[lo + 1u],
                (size_t)(rl->len - lo - 1u) * sizeof(RegEntry));
    }
    rl->len--;
    if (rem_end == rl->max_end) {
        uint32_t me = 0u;
        for (uint32_t idx = 0u; idx < rl->len; ++idx) {
            if (rl->data[idx].end > me) me = rl->data[idx].end;
        }
        rl->max_end = me;
    }
}

static bool reg_list_clashes_except(const RegList *rl, const LiveInterval *v_ivs,
                                    const LiveInterval *cur,
                                    uint32_t cur_s, uint32_t cur_e, uint32_t skip_v,
                                    const uint32_t *v_gap_mask,
                                    const GapLoop *gap_loops) {
    if (rl->len == 0u || cur_s >= rl->max_end || cur_e <= rl->data[0].start) {
        return false;
    }
    for (uint32_t idx = 0u; idx < rl->len; ++idx) {
        const RegEntry *e = &rl->data[idx];
        if (e->start >= cur_e) break;
        if (e->end <= cur_s || e->v == skip_v) continue;
        uint32_t gm = v_gap_mask ? v_gap_mask[e->v] : 0u;
        if (iv_intersects_outside_gaps(cur, &v_ivs[e->v], gm, gap_loops)) return true;
    }
    return false;
}

static uint64_t eval_recolor_hint_score(const MFunc *mf, const LiveInterval *v_ivs,
                                        const CopyHints *hints, uint32_t v, MPReg p) {
    uint64_t sc = (mf->vregs.data[v].hint_preg == p) ? UINT64_C(1) : UINT64_C(0);
    for (uint8_t hi = 0u; hi < hints[v].count; ++hi) {
        if (v_ivs[hints[v].partner[hi]].assigned == p) {
            sc += (uint64_t)hints[v].weight[hi];
        }
    }
    return sc;
}

static const uint32_t *g_recolor_w = NULL;

static int cmp_recolor_order(const void *pa, const void *pb) {
    uint32_t a = *(const uint32_t *)pa;
    uint32_t b = *(const uint32_t *)pb;
    if (g_recolor_w[a] > g_recolor_w[b]) return -1;
    if (g_recolor_w[a] < g_recolor_w[b]) return 1;
    if (a < b) return -1;
    if (a > b) return 1;
    return 0;
}

static const LiveInterval *g_sc_ivs      = NULL;
static bool                g_sc_split_gp = false;

static int cmp_second_chance_order(const void *pa, const void *pb) {
    uint32_t a = *(const uint32_t *)pa;
    uint32_t b = *(const uint32_t *)pb;
    uint64_t wa = iv_eff_spill_weight(&g_sc_ivs[a], g_sc_split_gp);
    uint64_t wb = iv_eff_spill_weight(&g_sc_ivs[b], g_sc_split_gp);
    if (wa > wb) return -1;
    if (wa < wb) return 1;
    if (a < b) return -1;
    if (a > b) return 1;
    return 0;
}

static bool is_rv64_rvv_m2_vreg(const MFunc *mf, MRegClass rc, uint8_t byte_size) {
    return rc == MREG_CLASS_FP && byte_size == 32u &&
           mf != NULL && mf->target != NULL &&
           mf->target->arch == PIR_ARCH_RV64 &&
           mf->target->caps.max_simd_bits == 128u;
}

static bool is_rv64_rvv_m2_pair_base(const ArchRegDesc *desc, uint64_t pool_mask, MPReg p) {
    if (p < 32u || p >= 63u) return false;
    uint32_t fn = (uint32_t)(p - 32u);
    /* rv64_vnum(p) = (fn + 1) & 31 must be even -> fn must be odd (f1->v2, f3->v4, ..., f27->v28). */
    if ((fn & 1u) == 0u) return false;
    MPReg p2 = (MPReg)(p + 1u);
    if ((pool_mask & REG_BIT(p)) == 0u || (pool_mask & REG_BIT(p2)) == 0u) return false;
    return is_callee_saved_fp(desc, p) == is_callee_saved_fp(desc, p2);
}

static void run_linear_scan_class(MFunc *mf, const ArchRegDesc *desc, MRegClass rc,
                                  const uint32_t *blk_weight,
                                  LiveInterval *v_ivs,
                                  const LiveInterval *fixed_ivs,
                                  const LiveInterval *explicit_fixed_ivs,
                                  const LiveInterval *call_iv,
                                  const ColdCallCtx *cold,
                                  GapSplitCtx *gap_ctx) {
    const MPReg *pool     = (rc == MREG_CLASS_GP) ? desc->gp_pool : desc->fp_pool;
    uint32_t     pool_len = (rc == MREG_CLASS_GP) ? desc->gp_pool_len : desc->fp_pool_len;
    if (pool_len == 0u) return;
    if (pool_len > 64u) pool_len = 64u;
    uint32_t nv = mf->vregs.len;
    bool use_cold = (cold != NULL && cold->enabled && explicit_fixed_ivs != NULL);
    bool split_gp_prio = (rc == MREG_CLASS_GP && desc->spill_gp_regs_len > 0u);
    const uint32_t *v_gap_mask = (gap_ctx != NULL && gap_ctx->nloops > 0u)
                                 ? gap_ctx->v_gap_mask : NULL;
    const GapLoop  *gap_loops  = (gap_ctx != NULL && gap_ctx->nloops > 0u)
                                 ? gap_ctx->loops : NULL;

    uint64_t pool_mask = 0u;
    uint8_t  preg_to_idx[64];
    memset(preg_to_idx, 0xFF, sizeof(preg_to_idx));
    for (uint32_t pi = 0u; pi < pool_len; ++pi) {
        MPReg p = pool[pi];
        if (p < 64u) {
            pool_mask |= REG_BIT(p);
            preg_to_idx[p] = (uint8_t)pi;
        }
    }

    uint32_t *order = (uint32_t *)malloc(((size_t)nv + 1u) * sizeof(uint32_t));
    if (!order) abort();

    uint32_t norder = 0u;
    for (uint32_t v = 0u; v < nv; ++v) {
        if (mf->vregs.data[v].rclass != rc) continue;
        LiveInterval *iv = &v_ivs[v];
        if (iv->len > 0u) {
            iv->start_pos    = iv->ranges[0].start;
            iv->end_pos      = iv->ranges[iv->len - 1u].end;
            iv->crosses_call = mf->has_calls && iv_intersects_fast(iv, call_iv);
            uint32_t sl = 0u;
            for (uint32_t r = 0u; r < iv->len; ++r) {
                if (iv->ranges[r].end > iv->ranges[r].start) {
                    uint32_t d = iv->ranges[r].end - iv->ranges[r].start;
                    sl = (sl <= UINT32_MAX - d) ? (sl + d) : UINT32_MAX;
                }
            }
            iv->seg_len     = sl;
            iv->spill_score = iv_compute_spill_score(iv, sl, split_gp_prio);
        } else {
            iv->start_pos    = UINT32_MAX;
            iv->end_pos      = 0u;
            iv->crosses_call = false;
            iv->seg_len      = 0u;
            iv->spill_score  = 0u;
        }
        if (mf->vregs.data[v].fixed_preg != MREG_NONE) {
            MPReg fp = mf->vregs.data[v].fixed_preg;
            iv->assigned = fp;
            continue;
        }
        if (iv->len == 0u) {
            /* Unused dead vreg: assign first caller-saved register harmlessly (even-pair for RVV m2). */
            if (is_rv64_rvv_m2_vreg(mf, rc, iv->byte_size)) {
                MPReg dp = pool[0];
                for (uint32_t pi = 0u; pi < pool_len; ++pi) {
                    if (is_rv64_rvv_m2_pair_base(desc, pool_mask, pool[pi])) {
                        dp = pool[pi];
                        break;
                    }
                }
                iv->assigned = dp;
            } else {
                iv->assigned = pool[0];
            }
            continue;
        }
        order[norder++] = v;
    }

    if (norder == 0u) {
        free(order);
        return;
    }

    RegList reg_lists[64];
    memset(reg_lists, 0, sizeof(reg_lists));

    uint32_t  *heap      = (uint32_t *)malloc(((size_t)norder + 1u) * sizeof(uint32_t));
    uint8_t   *evict_cnt = (uint8_t *)calloc((size_t)nv + 1u, sizeof(uint8_t));
    CopyHints *hints     = NULL;
    if (!heap || !evict_cnt) abort();

    if (norder > 1u) {
        hints = (CopyHints *)calloc((size_t)nv + 1u, sizeof(CopyHints));
        if (!hints) abort();

        /* Collect MI_PCOPY, MI_COPY, MI_RV32_FMV_RR, and SELECT coalescing affinities. */
        for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
            const MBlock *blk = &mf->blocks.data[b];
            uint32_t bw = blk_weight[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                const MInst *ins = &blk->insts.data[j];
                if (ins->op == MI_PCOPY) {
                    const MPCopyBundle *pc = &mf->pcopies.data[ins->aux_id];
                    uint32_t pw = (bw <= UINT32_MAX / 2u) ? (bw * 2u) : bw;
                    for (uint32_t k = 0u; k < pc->count; ++k) {
                        if (pc->entries[k].src_is_imm) continue;
                        MVReg dv = pc->entries[k].dst;
                        MVReg sv = pc->entries[k].src;
                        if (dv < nv && sv < nv && dv != sv &&
                            mf->vregs.data[dv].rclass == rc &&
                            mf->vregs.data[sv].rclass == rc) {
                            add_copy_hint(&hints[dv], sv, pw);
                            add_copy_hint(&hints[sv], dv, pw);
                        }
                    }
                } else if ((ins->op == MI_COPY || ins->op == MI_RV32_FMV_RR) &&
                           ins->op_count == 2u &&
                           ins->ops[0].kind == MOP_VREG && ins->ops[1].kind == MOP_VREG) {
                    MVReg dv = ins->ops[0].u.vreg;
                    MVReg sv = ins->ops[1].u.vreg;
                    if (dv < nv && sv < nv && dv != sv &&
                        mf->vregs.data[dv].rclass == rc &&
                        mf->vregs.data[sv].rclass == rc) {
                        add_copy_hint(&hints[dv], sv, bw);
                        add_copy_hint(&hints[sv], dv, bw);
                    }
                } else if (((ins->op == MI_T2_SELECT || ins->op == MI_T2_FSELECT ||
                             ins->op == MI_T2_CMP_SELECT) && ins->op_count >= 4u) ||
                           (ins->op == MI_PPC_ISEL && ins->op_count >= 3u)) {
                    if (ins->ops[0].kind == MOP_VREG) {
                        MVReg dv = ins->ops[0].u.vreg;
                        uint32_t sw = (bw > 1u) ? (bw / 2u) : 1u;
                        uint8_t arm0 = (ins->op == MI_T2_CMP_SELECT) ? 3u
                                     : (ins->op == MI_PPC_ISEL)      ? 1u : 2u;
                        for (uint8_t k = arm0; k < arm0 + 2u && k < ins->op_count; ++k) {
                            if (ins->ops[k].kind != MOP_VREG) continue;
                            MVReg sv = ins->ops[k].u.vreg;
                            if (dv < nv && sv < nv && dv != sv &&
                                mf->vregs.data[dv].rclass == rc &&
                                mf->vregs.data[sv].rclass == rc) {
                                add_copy_hint(&hints[dv], sv, sw);
                                add_copy_hint(&hints[sv], dv, sw);
                            }
                        }
                    }
                }
            }
        }
    }

    bool fp_remat_keep_loop = (rc == MREG_CLASS_FP && desc->fp_pool_len >= 16u);
    uint32_t heap_len = 0u;
    for (uint32_t oi = 0u; oi < norder; ++oi) {
        heap_push(heap, &heap_len, v_ivs, fp_remat_keep_loop, split_gp_prio, order[oi]);
    }

    /* Count leading caller-saved prefix in pool. */
    uint32_t cs_prefix = 0u;
    while (cs_prefix < pool_len && !is_callee_saved_rc(desc, rc, pool[cs_prefix])) {
        cs_prefix++;
    }
    uint32_t prime_cs_prefix = (rc == MREG_CLASS_GP && desc->prime_cs_prefix != 0u &&
                                cs_prefix > (uint32_t)desc->prime_cs_prefix)
                               ? (uint32_t)desc->prime_cs_prefix : 0u;

    /* Break back-to-back WAW/WAR hazards for local temps using a tiny 2-reg anti-hazard
     * window while keeping the rest of the register file tightly packed for globals. */
    MPReg last_local_p1 = MREG_NONE;
    MPReg last_local_p2 = MREG_NONE;
    uint32_t evict_budget = (norder <= UINT32_MAX / 4u - 64u) ? (norder * 4u + 64u) : UINT32_MAX;

    bool rvv_m2_class = (rc == MREG_CLASS_FP && mf->target != NULL &&
                         mf->target->arch == PIR_ARCH_RV64 &&
                         mf->target->caps.max_simd_bits == 128u);

    while (heap_len > 0u) {
        uint32_t cur_v = heap_pop(heap, &heap_len, v_ivs, fp_remat_keep_loop, split_gp_prio);
        LiveInterval *cur = &v_ivs[cur_v];
        uint32_t cur_s = cur->start_pos;
        uint32_t cur_e = cur->end_pos;
        uint64_t cur_score = cur->spill_score;
        bool cur_m2 = rvv_m2_class && cur->byte_size == 32u;
        bool cur_is_remat = (cur->remat_cost > 0u || cur->is_remat_const);
        /* Never open a brand-new callee-saved reg for a trivial zero constant,
         * and gate rematerializable constants so cold constants never bloat CSR saves. */
        bool allow_new_cs = !cur->remat_is_zero &&
                            ((!cur_is_remat) ||
                             (cur->remat_cost == 2u && (cur->max_bw >= 8u || cur->use_cnt >= 3u)) ||
                             (cur->remat_cost == 1u &&
                              ((cur->max_bw > cur->def_bw && cur->max_bw >= 8u) ||
                               (cur->max_bw >= 8u && cur->use_cnt >= 6u))));

        bool cur_cold_ok = use_cold && !cur_m2 && cold->can_cold_split[cur_v] != 0u;
        bool wide_cs_fp_clob = (rc == MREG_CLASS_FP &&
                                desc->callee_saved_fp_mask != 0u &&
                                cur->byte_size > desc->cs_fp_max_preserved_bytes);
        bool crosses_call_wide = wide_cs_fp_clob && cur->crosses_call;

        /* Accumulate direct + 1-hop transitive copy-hint scores per physical register. */
        uint64_t hint_sc[64];
        bool     any_hint = false;
        MPReg    fhint = mf->vregs.data[cur_v].hint_preg;
        bool     has_fhint = (fhint != MREG_NONE && fhint < 64u &&
                              (pool_mask & REG_BIT(fhint)) != 0u);
        bool     has_chints = (hints != NULL && hints[cur_v].count > 0u);
        if (has_fhint || has_chints) {
            memset(hint_sc, 0, sizeof(hint_sc));
            if (has_fhint) {
                uint64_t fw = cur->def_bw > 0u ? (uint64_t)cur->def_bw : UINT64_C(1);
                hint_sc[fhint] += fw;
                any_hint = true;
            }
            if (has_chints) {
                for (uint8_t hi = 0u; hi < hints[cur_v].count; ++hi) {
                    MVReg pv = hints[cur_v].partner[hi];
                    uint32_t pw = hints[cur_v].weight[hi];
                    MPReg pp = v_ivs[pv].assigned;
                    if (pp != MREG_NONE && pp < 64u && (pool_mask & REG_BIT(pp)) != 0u) {
                        hint_sc[pp] += (uint64_t)pw;
                        any_hint = true;
                    } else if (pp == MREG_NONE && hints[pv].count > 0u) {
                        /* 1-hop lookahead through unallocated copy partner pv. */
                        uint32_t tw = (pw >= 4u) ? (pw >> 2u) : 1u;
                        MPReg ph = mf->vregs.data[pv].hint_preg;
                        if (ph != MREG_NONE && ph < 64u && (pool_mask & REG_BIT(ph)) != 0u) {
                            hint_sc[ph] += (uint64_t)tw;
                            any_hint = true;
                        }
                        for (uint8_t hj = 0u; hj < hints[pv].count; ++hj) {
                            MVReg qv = hints[pv].partner[hj];
                            if (qv == cur_v) continue;
                            MPReg qp = v_ivs[qv].assigned;
                            if (qp != MREG_NONE && qp < 64u && (pool_mask & REG_BIT(qp)) != 0u) {
                                uint32_t qw = hints[pv].weight[hj];
                                uint32_t bw2 = (pw < qw ? pw : qw);
                                uint32_t b2 = (bw2 >= 4u) ? (bw2 >> 2u) : 1u;
                                hint_sc[qp] += (uint64_t)b2;
                                any_hint = true;
                            }
                        }
                    }
                }
            }
        }

        /* Pass 1: Evaluate all physical registers in pool for conflict-free normal allocation. */
        uint8_t  fixed_clash[64];
        uint8_t  free_mask_arr[64];
        uint32_t free_prime_cnt  = 0u;
        uint32_t free_caller_cnt = 0u;
        uint32_t free_zero_cnt   = 0u;

        MPReg    best_hint_p      = MREG_NONE;
        uint64_t best_hint_sc     = 0u;
        bool     best_hint_caller = false;
        bool     best_hint_zero   = false;

        for (uint32_t pi = 0u; pi < pool_len; ++pi) {
            MPReg p = pool[pi];
            fixed_clash[pi]   = 0u;
            free_mask_arr[pi] = 0u;
            if (p >= 64u) { fixed_clash[pi] = 1u; continue; }
            if (cur->remat_is_zero && pi >= cs_prefix) {
                /* Trivial zero constants must never occupy callee-saved registers;
                 * if no caller-saved register is free, rematerialize at use. */
                fixed_clash[pi] = 1u;
                continue;
            }
            if (cur_m2 && !is_rv64_rvv_m2_pair_base(desc, pool_mask, p)) {
                fixed_clash[pi] = 1u;
                continue;
            }
            if (iv_intersects_fast(cur, &fixed_ivs[p]) ||
                (crosses_call_wide && is_callee_saved_fp(desc, p))) {
                fixed_clash[pi] = 1u;
                continue;
            }
            if (cur_m2) {
                MPReg p2 = (MPReg)(p + 1u);
                if (iv_intersects_fast(cur, &fixed_ivs[p2]) ||
                    (crosses_call_wide && is_callee_saved_fp(desc, p2))) {
                    fixed_clash[pi] = 1u;
                    continue;
                }
                if (reg_list_clashes_except(&reg_lists[p2], v_ivs, cur, cur_s, cur_e,
                                            UINT32_MAX, v_gap_mask, gap_loops)) {
                    continue;
                }
            }
            if (reg_list_clashes_except(&reg_lists[p], v_ivs, cur, cur_s, cur_e,
                                        UINT32_MAX, v_gap_mask, gap_loops)) {
                continue;
            }
            free_mask_arr[pi] = 1u;
            bool is_caller = (pi < cs_prefix);
            bool is_zero   = is_caller || (reg_lists[p].len > 0u) || (fixed_ivs[p].len > 0u);
            if (cur_m2 && is_zero && !is_caller) {
                MPReg p2 = (MPReg)(p + 1u);
                if (reg_lists[p2].len == 0u && fixed_ivs[p2].len == 0u) {
                    is_zero = false;
                }
            }
            if (is_caller) free_caller_cnt++;
            if (is_zero)   free_zero_cnt++;
            if (pi < prime_cs_prefix) free_prime_cnt++;

            if (any_hint && hint_sc[p] > 0u) {
                /* Never open a brand-new callee-saved reg solely for a hint when any
                 * caller-saved reg is free (especially in leaf functions), or for a tiny
                 * cold hint / cheap remat_cost==1 value; non-call-crossing remat constants
                 * strongly prefer any free caller-saved reg over touching a CSR. */
                uint64_t eff_sc = ((!is_zero && (free_caller_cnt > 0u || !allow_new_cs ||
                                                 hint_sc[p] < UINT64_C(4))) ||
                                   (cur_is_remat && !cur->crosses_call && !is_caller && free_caller_cnt > 0u))
                                  ? UINT64_C(0) : hint_sc[p];
                if (eff_sc > best_hint_sc ||
                    (eff_sc > 0u && eff_sc == best_hint_sc &&
                     ((is_caller && !best_hint_caller) ||
                      (is_caller == best_hint_caller && is_zero && !best_hint_zero)))) {
                    best_hint_sc     = eff_sc;
                    best_hint_p      = p;
                    best_hint_caller = is_caller;
                    best_hint_zero   = is_zero;
                }
            }
        }

        MPReg chosen = best_hint_p;
        if (chosen == MREG_NONE) {
            if (!cur->is_global) {
                /* Local single-block temp: prefer prime/caller-saved zero-cost reg avoiding
                 * the two most recent local assignments (breaks 1-2 cycle WAW/WAR hazards
                 * without scattering across the whole register file). */
                uint32_t lim = (prime_cs_prefix >= 2u && free_prime_cnt >= 2u)
                               ? prime_cs_prefix : cs_prefix;
                for (uint32_t pass = 0u; pass < 2u && chosen == MREG_NONE; ++pass) {
                    for (uint32_t pi = 0u; pi < lim; ++pi) {
                        if (!free_mask_arr[pi]) continue;
                        MPReg p = pool[pi];
                        if (pass == 0u && (p == last_local_p1 || p == last_local_p2)) continue;
                        chosen = p;
                        break;
                    }
                }
                if (chosen == MREG_NONE && free_zero_cnt > 0u) {
                    for (uint32_t pi = 0u; pi < pool_len; ++pi) {
                        if (!free_mask_arr[pi]) continue;
                        MPReg p = pool[pi];
                        bool is_zero = (pi < cs_prefix) ||
                                       (reg_lists[p].len > 0u) || (fixed_ivs[p].len > 0u);
                        if (is_zero) { chosen = p; break; }
                    }
                }
                if (chosen == MREG_NONE && allow_new_cs) {
                    for (uint32_t pi = cs_prefix; pi < pool_len; ++pi) {
                        if (free_mask_arr[pi]) { chosen = pool[pi]; break; }
                    }
                }
            } else {
                /* Global / multi-block / PHI interval: tight first-fit packing with strict
                 * caller-saved preference (0..cs_prefix-1 checked before callee-saved) so
                 * disjoint loops reuse registers and leaf functions avoid prologue saves. */
                if (free_zero_cnt > 0u) {
                    for (uint32_t pi = 0u; pi < pool_len; ++pi) {
                        if (!free_mask_arr[pi]) continue;
                        MPReg p = pool[pi];
                        bool is_zero = (pi < cs_prefix) ||
                                       (reg_lists[p].len > 0u) || (fixed_ivs[p].len > 0u);
                        if (is_zero) { chosen = p; break; }
                    }
                }
                if (chosen == MREG_NONE && allow_new_cs) {
                    for (uint32_t pi = cs_prefix; pi < pool_len; ++pi) {
                        if (free_mask_arr[pi]) { chosen = pool[pi]; break; }
                    }
                }
            }
        }

        if (chosen != MREG_NONE) {
            cur->assigned   = chosen;
            cur->spilled    = false;
            cur->cold_split = false;
            reg_list_insert(&reg_lists[chosen], cur_s, cur_e, cur_v);
            if (cur_m2) {
                MPReg p2 = (MPReg)(chosen + 1u);
                reg_list_insert(&reg_lists[p2], cur_s, cur_e, cur_v);
            }
            if (!cur->is_global) {
                last_local_p2 = last_local_p1;
                last_local_p1 = chosen;
            }
            continue;
        }

        /* Pass 2: Cold-call live-range splitting (conflict-free caller-saved register). */
        uint8_t explicit_clash[64];
        if (cur_cold_ok) {
            MPReg    cold_p        = MREG_NONE;
            uint64_t cold_best_hsc = 0u;
            uint32_t cold_best_fl  = UINT32_MAX;
            for (uint32_t pi = 0u; pi < pool_len; ++pi) {
                MPReg p = pool[pi];
                explicit_clash[pi] = 1u;
                if (p >= 64u || is_callee_saved_rc(desc, rc, p) ||
                    (desc->call_clobber_mask & REG_BIT(p)) == 0u) {
                    continue;
                }
                if (iv_intersects_fast(cur, &explicit_fixed_ivs[p])) continue;
                explicit_clash[pi] = 0u;
                if (reg_list_clashes_except(&reg_lists[p], v_ivs, cur, cur_s, cur_e,
                                            UINT32_MAX, v_gap_mask, gap_loops)) {
                    continue;
                }
                uint64_t hsc = any_hint ? hint_sc[p] : UINT64_C(0);
                uint32_t fl  = explicit_fixed_ivs[p].len;
                if (cold_p == MREG_NONE ||
                    hsc > cold_best_hsc ||
                    (hsc == cold_best_hsc && fl < cold_best_fl)) {
                    cold_p        = p;
                    cold_best_hsc = hsc;
                    cold_best_fl  = fl;
                }
            }
            if (cold_p != MREG_NONE) {
                cur->assigned   = cold_p;
                cur->spilled    = false;
                cur->cold_split = true;
                reg_list_insert(&reg_lists[cold_p], cur_s, cur_e, cur_v);
                continue;
            }
        }

        /* Pass 2.5: Live-range gap splitting around live-through natural loops.
         * If cur is a hot loop-local interval whose clashing occupants on p are all
         * live-through outer vregs with zero defs/uses inside enclosing clean loop(s),
         * carve those loops out of the outer vregs (spill at preheader, reload at live
         * exits) and assign p to cur without evicting or spilling either value. */
        if (gap_ctx != NULL && gap_ctx->nloops > 0u &&
            !cur_m2 && !cur_is_remat && cur->spill_weight > UINT64_C(2)) {
            bool cur_hits_loop = false;
            for (uint32_t gli = 0u; gli < gap_ctx->nloops; ++gli) {
                if (cur_s < gap_ctx->loops[gli].end && cur_e > gap_ctx->loops[gli].start) {
                    cur_hits_loop = true;
                    break;
                }
            }
            uint32_t cur_active_splits = 0u;
            if (cur_hits_loop) {
                for (uint32_t si = 0u; si < gap_ctx->nsplits; ++si) {
                    if (gap_ctx->splits[si].active) cur_active_splits++;
                }
            }
            if (cur_hits_loop && cur_active_splits < (uint32_t)MAX_GAP_SPLITS) {
                MPReg    best_gs_p      = MREG_NONE;
                uint64_t best_gs_gain   = 0u;
                uint64_t best_gs_hsc    = 0u;
                bool     best_gs_caller = false;
                uint32_t best_gs_n      = 0u;
                uint32_t best_gs_u[4];
                uint32_t best_gs_li[4];

                for (uint32_t pi = 0u; pi < pool_len; ++pi) {
                    MPReg p = pool[pi];
                    if (p >= 64u || fixed_clash[pi]) continue;
                    const RegList *rl = &reg_lists[p];
                    if (rl->len == 0u || cur_s >= rl->max_end || cur_e <= rl->data[0].start) {
                        continue;
                    }
                    bool p_is_caller = (pi < cs_prefix);
                    bool p_is_opened = p_is_caller || (rl->len > 0u) || (fixed_ivs[p].len > 0u);

                    uint32_t cand_u[4];
                    uint32_t cand_li[4];
                    uint32_t cand_n = 0u;
                    uint64_t split_cost = 0u;
                    bool     gs_ok = true;

                    for (uint32_t idx = 0u; idx < rl->len; ++idx) {
                        const RegEntry *e = &rl->data[idx];
                        if (e->start >= cur_e) break;
                        if (e->end <= cur_s) continue;
                        uint32_t u = e->v;
                        uint32_t u_gm = gap_ctx->v_gap_mask[u];
                        if (!iv_intersects_outside_gaps(cur, &v_ivs[u], u_gm, gap_loops)) {
                            continue;
                        }
                        if (cand_n >= 4u ||
                            mf->vregs.data[u].fixed_preg != MREG_NONE ||
                            v_ivs[u].cold_split ||
                            v_ivs[u].is_remat_const || v_ivs[u].remat_cost > 0u ||
                            (rvv_m2_class && v_ivs[u].byte_size == 32u)) {
                            gs_ok = false;
                            break;
                        }
                        uint32_t best_u_li   = UINT32_MAX;
                        uint64_t best_u_cost = UINT64_MAX;
                        uint32_t best_u_span = 0u;
                        for (uint32_t li = 0u; li < gap_ctx->nloops; ++li) {
                            const GapLoop *gl = &gap_ctx->loops[li];
                            if (cur_s >= gl->end || cur_e <= gl->start) continue;
                            uint32_t lbit = UINT32_C(1) << li;
                            if ((gap_ctx->v_touched_mask[u] & lbit) != 0u) continue;
                            if ((gap_ctx->v_pre_pcopy_def[u] & lbit) != 0u) continue;
                            if (!iv_covers_pos(&v_ivs[u], gap_ctx->blk_start[gl->hdr])) continue;
                            bool ov_existing = false;
                            uint32_t em = u_gm;
                            while (em != 0u) {
                                uint32_t eli = ra_ctz64((uint64_t)em);
                                em &= em - 1u;
                                if (gap_ctx->loops[eli].b_lo <= gl->b_hi &&
                                    gl->b_lo <= gap_ctx->loops[eli].b_hi) {
                                    ov_existing = true;
                                    break;
                                }
                            }
                            if (ov_existing) continue;
                            bool dup_li = false;
                            for (uint32_t pk = 0u; pk < cand_n; ++pk) {
                                if (cand_li[pk] == li) { dup_li = true; break; }
                            }
                            if (dup_li) continue;
                            if (iv_intersects_outside_gaps(cur, &v_ivs[u], u_gm | lbit, gap_loops)) {
                                continue;
                            }
                            uint32_t nlive_ex = 0u;
                            uint64_t u_cost = gap_loop_split_cost(gap_ctx, blk_weight,
                                                                  &v_ivs[u], li, &nlive_ex);
                            if (nlive_ex == 0u) continue;
                            uint32_t span = gl->end - gl->start;
                            if (best_u_li == UINT32_MAX ||
                                u_cost < best_u_cost ||
                                (u_cost == best_u_cost && span > best_u_span)) {
                                best_u_li   = li;
                                best_u_cost = u_cost;
                                best_u_span = span;
                            }
                        }
                        if (best_u_li == UINT32_MAX) {
                            gs_ok = false;
                            break;
                        }
                        if (best_u_cost > UINT64_MAX - split_cost) {
                            gs_ok = false;
                            break;
                        }
                        split_cost += best_u_cost;
                        cand_u[cand_n]  = u;
                        cand_li[cand_n] = best_u_li;
                        cand_n++;
                    }
                    if (!gs_ok || cand_n == 0u) continue;
                    if (cur_active_splits + cand_n > (uint32_t)MAX_GAP_SPLITS) continue;
                    if (split_cost > (UINT64_MAX >> 2u)) continue;
                    uint64_t thresh = split_cost * UINT64_C(2) + (p_is_opened ? UINT64_C(0) : UINT64_C(4));
                    if (cur->spill_weight <= thresh) continue;
                    uint64_t gain = cur->spill_weight - split_cost * UINT64_C(2);
                    uint64_t hsc  = any_hint ? hint_sc[p] : UINT64_C(0);
                    if (best_gs_p == MREG_NONE ||
                        gain > best_gs_gain ||
                        (gain == best_gs_gain && hsc > best_gs_hsc) ||
                        (gain == best_gs_gain && hsc == best_gs_hsc &&
                         p_is_caller && !best_gs_caller) ||
                        (gain == best_gs_gain && hsc == best_gs_hsc &&
                         p_is_caller == best_gs_caller && cand_n < best_gs_n)) {
                        best_gs_p      = p;
                        best_gs_gain   = gain;
                        best_gs_hsc    = hsc;
                        best_gs_caller = p_is_caller;
                        best_gs_n      = cand_n;
                        for (uint32_t ck = 0u; ck < cand_n; ++ck) {
                            best_gs_u[ck]  = cand_u[ck];
                            best_gs_li[ck] = cand_li[ck];
                        }
                    }
                }

                if (best_gs_p != MREG_NONE) {
                    for (uint32_t ck = 0u; ck < best_gs_n; ++ck) {
                        uint32_t dst_si = UINT32_MAX;
                        for (uint32_t si = 0u; si < gap_ctx->nsplits; ++si) {
                            if (!gap_ctx->splits[si].active) { dst_si = si; break; }
                        }
                        if (dst_si == UINT32_MAX && gap_ctx->nsplits < (uint32_t)MAX_GAP_SPLITS) {
                            dst_si = gap_ctx->nsplits++;
                        }
                        if (dst_si != UINT32_MAX) {
                            gap_ctx->splits[dst_si].vreg     = best_gs_u[ck];
                            gap_ctx->splits[dst_si].preg     = best_gs_p;
                            gap_ctx->splits[dst_si].loop_idx = best_gs_li[ck];
                            gap_ctx->splits[dst_si].active   = true;
                            gap_ctx->v_gap_mask[best_gs_u[ck]] |= (UINT32_C(1) << best_gs_li[ck]);
                        }
                    }
                    cur->assigned   = best_gs_p;
                    cur->spilled    = false;
                    cur->cold_split = false;
                    reg_list_insert(&reg_lists[best_gs_p], cur_s, cur_e, cur_v);
                    if (!cur->is_global) {
                        last_local_p2 = last_local_p1;
                        last_local_p1 = best_gs_p;
                    }
                    continue;
                }
            }
        }

        /* Pass 3: Bounded eviction of strictly lower-spill-score overlapping intervals
         * with re-queuing into the priority heap (eliminates priority inversions). */
        MPReg    evict_p   = MREG_NONE;
        bool     evict_cs  = false;
        uint64_t best_sum  = UINT64_MAX;
        uint64_t best_ehsc = 0u;
        uint32_t best_ncl  = UINT32_MAX;

        if (!cur_m2 && evict_budget > 0u && cur_score > 0u) {
            uint32_t cur_eff_bw = iv_eff_bw(cur, fp_remat_keep_loop);
            uint64_t cur_eff_w  = iv_eff_spill_weight(cur, split_gp_prio);
            uint32_t ev_passes = cur_cold_ok ? 2u : 1u;
            for (uint32_t ev_pass = 0u; ev_pass < ev_passes && evict_p == MREG_NONE; ++ev_pass) {
                bool allow_cold_ev = (ev_pass == 1u);
                uint64_t score_lim = allow_cold_ev ? (cur_score >> 1u) : cur_score;
                if (score_lim == 0u) continue;
                for (uint32_t pi = 0u; pi < pool_len; ++pi) {
                    MPReg p = pool[pi];
                    if (p >= 64u) continue;
                    if (!allow_cold_ev) {
                        if (fixed_clash[pi]) continue;
                    } else {
                        if (explicit_clash[pi]) continue;
                    }
                    const RegList *rl = &reg_lists[p];
                    if (rl->len == 0u || cur_s >= rl->max_end) continue;
                    bool p_is_cs = (pi >= cs_prefix);

                    uint64_t sum_sc = 0u;
                    uint64_t sum_rw = 0u;
                    uint32_t ncl    = 0u;
                    bool     any_loop_cc_victim      = false;
                    bool     any_hotter_real_victim  = false;
                    bool     any_deeper_real_victim  = false;
                    bool     all_strong_dom          = !cur_is_remat;
                    bool     any_score_override      = false;
                    bool     ok     = true;
                    for (uint32_t idx = 0u; idx < rl->len; ++idx) {
                        const RegEntry *e = &rl->data[idx];
                        if (e->start >= cur_e) break;
                        if (e->end <= cur_s) continue;
                        uint32_t u = e->v;
                        uint32_t u_gm = v_gap_mask ? v_gap_mask[u] : 0u;
                        if (!iv_intersects_outside_gaps(cur, &v_ivs[u], u_gm, gap_loops)) continue;
                        if ((rvv_m2_class && v_ivs[u].byte_size == 32u) || evict_cnt[u] >= 8u) {
                            ok = false;
                            break;
                        }
                        bool u_is_remat = (v_ivs[u].remat_cost > 0u || v_ivs[u].is_remat_const);
                        uint64_t u_eff_w = iv_eff_spill_weight(&v_ivs[u], split_gp_prio);
                        /* Antisymmetric heavy-state protection: a low-use (<= 8) interval
                         * never evicts a real interval with >= 4x higher spill_weight. */
                        if (!cur_is_remat && !u_is_remat && cur->use_cnt <= 8u &&
                            cur_eff_w <= (UINT64_MAX >> 2u) &&
                            u_eff_w >= cur_eff_w * UINT64_C(4)) {
                            ok = false;
                            break;
                        }
                        bool strong_dom_u = !cur_is_remat &&
                            (u_is_remat ||
                             (v_ivs[u].use_cnt <= 8u &&
                              u_eff_w <= (UINT64_MAX >> 2u) &&
                              cur_eff_w >= u_eff_w * UINT64_C(4)));
                        if (!strong_dom_u) all_strong_dom = false;
                        if (v_ivs[u].spill_score >= score_lim) {
                            if (!strong_dom_u) {
                                ok = false;
                                break;
                            }
                            any_score_override = true;
                        }
                        /* A rematerializable constant must never evict a real loop value. */
                        if (cur_is_remat && !u_is_remat && v_ivs[u].max_bw >= 8u) {
                            ok = false;
                            break;
                        }
                        /* Depth veto: never block eviction of any rematerializable constant by
                         * a real value. Between real intervals, hard-block non-loop code from
                         * evicting loop code; for two real loop intervals, allow eviction only
                         * when cur's aggregate spill_weight strictly beats the victims (by >2x
                         * when the victim lives in a strictly deeper loop). */
                        uint32_t u_eff_bw = iv_eff_bw(&v_ivs[u], fp_remat_keep_loop);
                        if (!u_is_remat && u_eff_bw > cur_eff_bw) {
                            if (cur_is_remat || cur->max_bw < 8u) {
                                ok = false;
                                break;
                            }
                            any_hotter_real_victim = true;
                            if ((uint64_t)u_eff_bw >= (uint64_t)cur_eff_bw * UINT64_C(8)) {
                                any_deeper_real_victim = true;
                            }
                        }
                        /* Protect call-crossing real values in callee-saved regs from eviction
                         * by non-call-crossing temps (e.g. call arg-setup temps) unless cur has
                         * >2x higher weighted spill cost. On split-regfile GP ISAs (Thumb-1),
                         * a hotter inner-loop vreg may freely evict a colder outer-loop value
                         * from r4..r7 because r8..r10 provide a callee-saved spill tier. */
                        bool allow_split_cs_ev = split_gp_prio && !cur_is_remat &&
                                                 cur->max_bw > v_ivs[u].max_bw;
                        if (!cur->crosses_call && v_ivs[u].crosses_call &&
                            !u_is_remat && p_is_cs && !allow_split_cs_ev &&
                            cur_eff_w <= u_eff_w * UINT64_C(2)) {
                            ok = false;
                            break;
                        }
                        if (v_ivs[u].crosses_call && !u_is_remat &&
                            v_ivs[u].max_bw >= 8u && !allow_split_cs_ev) {
                            any_loop_cc_victim = true;
                        }
                        if (v_ivs[u].spill_score > UINT64_MAX - sum_sc) {
                            ok = false;
                            break;
                        }
                        sum_sc += v_ivs[u].spill_score;
                        sum_rw = (u_eff_w > UINT64_MAX - sum_rw) ? UINT64_MAX : (sum_rw + u_eff_w);
                        ncl++;
                        if (sum_sc >= score_lim) {
                            if (!all_strong_dom) {
                                ok = false;
                                break;
                            }
                            any_score_override = true;
                        }
                    }
                    if (!ok || ncl == 0u) continue;
                    if (any_score_override) {
                        uint64_t dom_mult = allow_cold_ev ? UINT64_C(8) : UINT64_C(4);
                        if (sum_rw > (UINT64_MAX >> 3u) || cur_eff_w < sum_rw * dom_mult) {
                            continue;
                        }
                    }
                    if ((ncl > 1u || any_loop_cc_victim) && sum_rw > cur_eff_w) {
                        continue;
                    }
                    if (any_hotter_real_victim && sum_rw >= cur_eff_w) {
                        continue;
                    }
                    if (any_deeper_real_victim &&
                        (sum_rw > (UINT64_MAX >> 1u) || sum_rw * UINT64_C(2) >= cur_eff_w)) {
                        continue;
                    }

                    uint64_t ehsc = any_hint ? hint_sc[p] : UINT64_C(0);
                    if (evict_p == MREG_NONE ||
                        sum_sc < best_sum ||
                        (sum_sc == best_sum && ehsc > best_ehsc) ||
                        (sum_sc == best_sum && ehsc == best_ehsc && ncl < best_ncl)) {
                        evict_p   = p;
                        evict_cs  = allow_cold_ev;
                        best_sum  = sum_sc;
                        best_ehsc = ehsc;
                        best_ncl  = ncl;
                    }
                }
            }
        }

        if (evict_p != MREG_NONE) {
            /* Collect clashing victims from reg_lists[evict_p], remove them, and re-queue. */
            RegList *rl = &reg_lists[evict_p];
            uint32_t write_idx = 0u;
            uint32_t new_max_end = 0u;
            for (uint32_t idx = 0u; idx < rl->len; ++idx) {
                RegEntry e = rl->data[idx];
                uint32_t e_gm = v_gap_mask ? v_gap_mask[e.v] : 0u;
                if (e.start < cur_e && e.end > cur_s &&
                    iv_intersects_outside_gaps(cur, &v_ivs[e.v], e_gm, gap_loops)) {
                    uint32_t u = e.v;
                    if (v_gap_mask != NULL && gap_ctx->v_gap_mask[u] != 0u) {
                        gap_ctx->v_gap_mask[u] = 0u;
                        for (uint32_t si = 0u; si < gap_ctx->nsplits; ++si) {
                            if (gap_ctx->splits[si].active && gap_ctx->splits[si].vreg == u) {
                                gap_ctx->splits[si].active = false;
                            }
                        }
                    }
                    v_ivs[u].assigned   = MREG_NONE;
                    v_ivs[u].spilled    = false;
                    v_ivs[u].cold_split = false;
                    evict_cnt[u]++;
                    heap_push(heap, &heap_len, v_ivs, fp_remat_keep_loop, split_gp_prio, u);
                } else {
                    rl->data[write_idx++] = e;
                    if (e.end > new_max_end) new_max_end = e.end;
                }
            }
            rl->len     = write_idx;
            rl->max_end = new_max_end;
            evict_budget--;

            cur->assigned   = evict_p;
            cur->spilled    = false;
            cur->cold_split = evict_cs;
            reg_list_insert(rl, cur_s, cur_e, cur_v);
        } else {
            cur->assigned   = MREG_NONE;
            cur->spilled    = true;
            cur->cold_split = false;
        }
    }

    /* Post-RA copy-partner recoloring with 1-hop evacuation & 2-way swapping:
     * eliminates remaining MI_PCOPY/MI_COPY moves and swap cycles by moving v
     * (and optionally evacuating up to 3 low-hint blockers) into its partner's reg. */
    if (norder > 1u && hints != NULL) {
        uint32_t *rc_list = (uint32_t *)malloc(((size_t)norder + 1u) * sizeof(uint32_t));
        uint32_t *rc_maxw = (uint32_t *)calloc((size_t)nv + 1u, sizeof(uint32_t));
        if (!rc_list || !rc_maxw) abort();
        uint32_t nrc = 0u;
        for (uint32_t oi = 0u; oi < norder; ++oi) {
            uint32_t v = order[oi];
            if (v_ivs[v].assigned == MREG_NONE || v_ivs[v].cold_split) continue;
            if (v_gap_mask != NULL && v_gap_mask[v] != 0u) continue;
            if (rvv_m2_class && v_ivs[v].byte_size == 32u) continue;
            uint32_t mw = (mf->vregs.data[v].hint_preg != MREG_NONE) ? 1u : 0u;
            for (uint8_t hi = 0u; hi < hints[v].count; ++hi) {
                if (hints[v].weight[hi] > mw) mw = hints[v].weight[hi];
            }
            if (mw > 0u) {
                rc_maxw[v] = mw;
                rc_list[nrc++] = v;
            }
        }
        if (nrc > 1u) {
            g_recolor_w = rc_maxw;
            qsort(rc_list, nrc, sizeof(uint32_t), cmp_recolor_order);
            g_recolor_w = NULL;
        }

        for (uint32_t pass = 0u; pass < 3u; ++pass) {
            bool any_recolored = false;
            for (uint32_t ri = 0u; ri < nrc; ++ri) {
                uint32_t v = rc_list[ri];
                MPReg cur_p = v_ivs[v].assigned;
                if (cur_p == MREG_NONE || cur_p >= 64u || v_ivs[v].cold_split) continue;

                const LiveInterval *viv = &v_ivs[v];
                uint32_t vs = viv->start_pos;
                uint32_t ve = viv->end_pos;
                uint64_t cur_score = eval_recolor_hint_score(mf, v_ivs, hints, v, cur_p);

                bool wide_cs_fp_clob = (rc == MREG_CLASS_FP &&
                                        desc->callee_saved_fp_mask != 0u &&
                                        viv->byte_size > desc->cs_fp_max_preserved_bytes);
                bool crosses_call_wide = wide_cs_fp_clob && viv->crosses_call;

                /* Collect unique candidate registers from copy partners and hint_preg. */
                MPReg cand_regs[10];
                uint32_t ncand = 0u;
                for (uint8_t hi = 0u; hi < hints[v].count; ++hi) {
                    MPReg cp = v_ivs[hints[v].partner[hi]].assigned;
                    if (cp == MREG_NONE || cp >= 64u || cp == cur_p) continue;
                    if ((pool_mask & REG_BIT(cp)) == 0u) continue;
                    bool dup = false;
                    for (uint32_t ci = 0u; ci < ncand; ++ci) {
                        if (cand_regs[ci] == cp) { dup = true; break; }
                    }
                    if (!dup && ncand < 10u) cand_regs[ncand++] = cp;
                }
                MPReg hp = mf->vregs.data[v].hint_preg;
                if (hp != MREG_NONE && hp < 64u && hp != cur_p &&
                    (pool_mask & REG_BIT(hp)) != 0u && ncand < 10u) {
                    bool dup = false;
                    for (uint32_t ci = 0u; ci < ncand; ++ci) {
                        if (cand_regs[ci] == hp) { dup = true; break; }
                    }
                    if (!dup) cand_regs[ncand++] = hp;
                }

                MPReg    best_p          = MREG_NONE;
                int64_t  best_gain       = 0;
                uint32_t best_nevac      = 0u;
                uint32_t best_evac_v[3];
                MPReg    best_evac_p[3];

                bool allow_new_cs_v = mf->has_calls &&
                                      !viv->remat_is_zero &&
                                      ((viv->remat_cost != 1u) ||
                                       (viv->max_bw > viv->def_bw && viv->max_bw >= 8u) ||
                                       (viv->max_bw >= 8u && viv->use_cnt >= 6u));
                for (uint32_t ci = 0u; ci < ncand; ++ci) {
                    MPReg cand_p = cand_regs[ci];
                    uint8_t cpi = preg_to_idx[cand_p];
                    if (viv->remat_is_zero && cpi >= cs_prefix) continue;
                    bool cand_zero = (cpi < cs_prefix) ||
                                     (reg_lists[cand_p].len > 0u) || (fixed_ivs[cand_p].len > 0u);
                    if (!cand_zero && !allow_new_cs_v) continue;
                    uint64_t cand_score = eval_recolor_hint_score(mf, v_ivs, hints, v, cand_p);
                    if (cand_score <= cur_score) continue;
                    uint64_t raw_gain = cand_score - cur_score;

                    if (iv_intersects_fast(viv, &fixed_ivs[cand_p])) continue;
                    if (crosses_call_wide && is_callee_saved_fp(desc, cand_p)) continue;

                    /* Find up to 3 clashing intervals in reg_lists[cand_p]. */
                    uint32_t clash_v[3];
                    uint32_t ncl = 0u;
                    bool too_many = false;
                    const RegList *crl = &reg_lists[cand_p];
                    if (crl->len > 0u && vs < crl->max_end && ve > crl->data[0].start) {
                        for (uint32_t idx = 0u; idx < crl->len; ++idx) {
                            const RegEntry *e = &crl->data[idx];
                            if (e->start >= ve) break;
                            if (e->end <= vs) continue;
                            uint32_t egm = v_gap_mask ? v_gap_mask[e->v] : 0u;
                            if (!iv_intersects_outside_gaps(viv, &v_ivs[e->v], egm, gap_loops)) continue;
                            if (ncl >= 3u || v_ivs[e->v].cold_split || egm != 0u ||
                                (rvv_m2_class && v_ivs[e->v].byte_size == 32u) ||
                                mf->vregs.data[e->v].fixed_preg != MREG_NONE) {
                                too_many = true;
                                break;
                            }
                            clash_v[ncl++] = e->v;
                        }
                    }
                    if (too_many) continue;

                    if (ncl == 0u) {
                        if (!cand_zero && raw_gain < UINT64_C(4)) continue;
                        if ((int64_t)raw_gain > best_gain) {
                            best_p     = cand_p;
                            best_gain  = (int64_t)raw_gain;
                            best_nevac = 0u;
                        }
                        continue;
                    }

                    /* Try evacuating each blocker u_k to a zero-cost alt_p != cand_p
                     * (including cur_p, which acts as a direct 2-way swap!). */
                    MPReg   evac_p[3];
                    int64_t evac_delta = 0;
                    bool    evac_ok    = true;
                    for (uint32_t ek = 0u; ek < ncl; ++ek) {
                        uint32_t u = clash_v[ek];
                        const LiveInterval *uiv = &v_ivs[u];
                        uint32_t us = uiv->start_pos;
                        uint32_t ue = uiv->end_pos;
                        uint64_t u_old = eval_recolor_hint_score(mf, v_ivs, hints, u, cand_p);
                        bool u_wide_fp = (rc == MREG_CLASS_FP &&
                                          desc->callee_saved_fp_mask != 0u &&
                                          uiv->byte_size > desc->cs_fp_max_preserved_bytes);
                        bool u_call_wide = u_wide_fp && uiv->crosses_call;

                        MPReg    alt_best    = MREG_NONE;
                        uint64_t alt_best_sc = 0u;
                        for (uint32_t pi = 0u; pi < pool_len; ++pi) {
                            MPReg ap = pool[pi];
                            if (ap >= 64u || ap == cand_p) continue;
                            if (uiv->remat_is_zero && pi >= cs_prefix) continue;
                            bool ap_zero = (pi < cs_prefix) ||
                                           (reg_lists[ap].len > 0u) || (fixed_ivs[ap].len > 0u);
                            if (!ap_zero) continue;
                            if (iv_intersects_fast(uiv, &fixed_ivs[ap])) continue;
                            if (u_call_wide && is_callee_saved_fp(desc, ap)) continue;
                            uint32_t skip = (ap == cur_p) ? v : UINT32_MAX;
                            if (reg_list_clashes_except(&reg_lists[ap], v_ivs, uiv, us, ue, skip,
                                                        v_gap_mask, gap_loops)) {
                                continue;
                            }
                            bool prev_clash = false;
                            for (uint32_t pe = 0u; pe < ek; ++pe) {
                                if (evac_p[pe] == ap && iv_intersects_fast(uiv, &v_ivs[clash_v[pe]])) {
                                    prev_clash = true;
                                    break;
                                }
                            }
                            if (prev_clash) continue;
                            uint64_t asc = eval_recolor_hint_score(mf, v_ivs, hints, u, ap);
                            if (alt_best == MREG_NONE || asc > alt_best_sc) {
                                alt_best    = ap;
                                alt_best_sc = asc;
                            }
                        }
                        if (alt_best == MREG_NONE) {
                            evac_ok = false;
                            break;
                        }
                        evac_p[ek] = alt_best;
                        evac_delta += (int64_t)alt_best_sc - (int64_t)u_old;
                    }
                    if (!evac_ok) continue;
                    int64_t net_gain = (int64_t)raw_gain + evac_delta;
                    if (!cand_zero && net_gain < 4) continue;
                    if (net_gain > best_gain) {
                        best_p     = cand_p;
                        best_gain  = net_gain;
                        best_nevac = ncl;
                        for (uint32_t ek = 0u; ek < ncl; ++ek) {
                            best_evac_v[ek] = clash_v[ek];
                            best_evac_p[ek] = evac_p[ek];
                        }
                    }
                }

                if (best_p != MREG_NONE) {
                    reg_list_remove_v(&reg_lists[cur_p], vs, v);
                    for (uint32_t ek = 0u; ek < best_nevac; ++ek) {
                        uint32_t u = best_evac_v[ek];
                        reg_list_remove_v(&reg_lists[best_p], v_ivs[u].start_pos, u);
                    }
                    reg_list_insert(&reg_lists[best_p], vs, ve, v);
                    v_ivs[v].assigned = best_p;
                    for (uint32_t ek = 0u; ek < best_nevac; ++ek) {
                        uint32_t u = best_evac_v[ek];
                        MPReg ap = best_evac_p[ek];
                        reg_list_insert(&reg_lists[ap], v_ivs[u].start_pos, v_ivs[u].end_pos, u);
                        v_ivs[u].assigned = ap;
                    }
                    any_recolored = true;
                }
            }
            if (!any_recolored) break;
        }
        free(rc_list);
        free(rc_maxw);
    }

    /* Post-RA callee-saved register vacating: if every interval in a callee-saved reg
     * can relocate cleanly into free caller-saved regs (strictly preferred, especially in
     * leaf functions) or another already-occupied callee-saved reg without breaking hot
     * copy coalescing, vacate it to eliminate prologue/epilogue save/restore pairs. */
    if (cs_prefix < pool_len) {
        int64_t max_loss = mf->has_calls ? 1 : 2;
        for (uint32_t pi = pool_len; pi > cs_prefix; --pi) {
            MPReg p_cs = pool[pi - 1u];
            if (p_cs >= 64u || reg_lists[p_cs].len == 0u || fixed_ivs[p_cs].len > 0u) {
                continue;
            }
            uint32_t kcnt = reg_lists[p_cs].len;

            /* Fast path: relocate the entire reg_lists[p_cs] together into ONE free
             * caller-saved register ap. Preserves 100% of internal PHI/copy coalescing
             * between intervals currently sharing p_cs (even when kcnt > 32). */
            bool all_movable = true;
            for (uint32_t ki = 0u; ki < kcnt; ++ki) {
                uint32_t u = reg_lists[p_cs].data[ki].v;
                const LiveInterval *uiv = &v_ivs[u];
                if (uiv->cold_split || mf->vregs.data[u].fixed_preg != MREG_NONE ||
                    (v_gap_mask != NULL && v_gap_mask[u] != 0u) ||
                    (rvv_m2_class && uiv->byte_size == 32u)) {
                    all_movable = false;
                    break;
                }
            }
            if (!all_movable) continue;

            MPReg   whole_ap   = MREG_NONE;
            int64_t whole_loss = INT64_MAX;
            for (uint32_t ti = 0u; ti < cs_prefix; ++ti) {
                MPReg ap = pool[ti];
                if (ap >= 64u || ap == p_cs) continue;
                bool fits = true;
                int64_t ext_loss = 0;
                for (uint32_t ki = 0u; ki < kcnt; ++ki) {
                    uint32_t u = reg_lists[p_cs].data[ki].v;
                    const LiveInterval *uiv = &v_ivs[u];
                    if (iv_intersects_fast(uiv, &fixed_ivs[ap]) ||
                        reg_list_clashes_except(&reg_lists[ap], v_ivs, uiv,
                                                uiv->start_pos, uiv->end_pos, UINT32_MAX,
                                                v_gap_mask, gap_loops)) {
                        fits = false;
                        break;
                    }
                    /* External hint delta (internal partners in p_cs move with u -> 0 loss). */
                    if (mf->vregs.data[u].hint_preg == p_cs) ext_loss += 1;
                    if (mf->vregs.data[u].hint_preg == ap)   ext_loss -= 1;
                    if (hints != NULL) {
                        for (uint8_t hi = 0u; hi < hints[u].count; ++hi) {
                            MPReg pp = v_ivs[hints[u].partner[hi]].assigned;
                            if (pp == ap) ext_loss -= (int64_t)hints[u].weight[hi];
                        }
                    }
                }
                if (fits && ext_loss <= max_loss && ext_loss < whole_loss) {
                    whole_ap   = ap;
                    whole_loss = ext_loss;
                }
            }
            if (whole_ap != MREG_NONE) {
                for (uint32_t ki = 0u; ki < kcnt; ++ki) {
                    uint32_t u = reg_lists[p_cs].data[ki].v;
                    v_ivs[u].assigned = whole_ap;
                    reg_list_insert(&reg_lists[whole_ap], v_ivs[u].start_pos, v_ivs[u].end_pos, u);
                }
                reg_lists[p_cs].len     = 0u;
                reg_lists[p_cs].max_end = 0u;
                continue;
            }

            if (kcnt > 32u) continue;
            uint32_t vac_v[32];
            MPReg    vac_dst[32];
            bool     can_vac = true;
            int64_t  net_loss = 0;

            for (uint32_t ki = 0u; ki < kcnt; ++ki) {
                uint32_t u = reg_lists[p_cs].data[ki].v;
                const LiveInterval *uiv = &v_ivs[u];
                vac_v[ki] = u;
                uint32_t us = uiv->start_pos;
                uint32_t ue = uiv->end_pos;
                uint64_t u_old = (hints != NULL)
                    ? eval_recolor_hint_score(mf, v_ivs, hints, u, p_cs)
                    : ((mf->vregs.data[u].hint_preg == p_cs) ? UINT64_C(1) : UINT64_C(0));
                bool u_wide_fp = (rc == MREG_CLASS_FP &&
                                  desc->callee_saved_fp_mask != 0u &&
                                  uiv->byte_size > desc->cs_fp_max_preserved_bytes);
                bool u_call_wide = u_wide_fp && uiv->crosses_call;

                MPReg    best_ap     = MREG_NONE;
                uint64_t best_ap_sc  = 0u;
                bool     best_ap_cs0 = false;
                for (uint32_t ti = 0u; ti < pool_len; ++ti) {
                    MPReg ap = pool[ti];
                    if (ap >= 64u || ap == p_cs) continue;
                    bool ap_caller = (ti < cs_prefix);
                    if (!ap_caller && reg_lists[ap].len == 0u && fixed_ivs[ap].len == 0u) {
                        continue; /* Never open another brand-new callee-saved reg */
                    }
                    if (iv_intersects_fast(uiv, &fixed_ivs[ap])) continue;
                    if (u_call_wide && is_callee_saved_fp(desc, ap)) continue;
                    if (reg_list_clashes_except(&reg_lists[ap], v_ivs, uiv, us, ue, UINT32_MAX,
                                                v_gap_mask, gap_loops)) {
                        continue;
                    }
                    bool prev_clash = false;
                    for (uint32_t pj = 0u; pj < ki; ++pj) {
                        if (vac_dst[pj] == ap && iv_intersects_fast(uiv, &v_ivs[vac_v[pj]])) {
                            prev_clash = true;
                            break;
                        }
                    }
                    if (prev_clash) continue;
                    uint64_t asc = (hints != NULL)
                        ? eval_recolor_hint_score(mf, v_ivs, hints, u, ap)
                        : ((mf->vregs.data[u].hint_preg == ap) ? UINT64_C(1) : UINT64_C(0));
                    if (best_ap == MREG_NONE ||
                        asc > best_ap_sc ||
                        (asc == best_ap_sc && ap_caller && !best_ap_cs0)) {
                        best_ap     = ap;
                        best_ap_sc  = asc;
                        best_ap_cs0 = ap_caller;
                    }
                }
                if (best_ap == MREG_NONE) {
                    can_vac = false;
                    break;
                }
                vac_dst[ki] = best_ap;
                net_loss += (int64_t)u_old - (int64_t)best_ap_sc;
            }
            if (can_vac && net_loss <= max_loss) {
                reg_lists[p_cs].len     = 0u;
                reg_lists[p_cs].max_end = 0u;
                for (uint32_t ki = 0u; ki < kcnt; ++ki) {
                    uint32_t u = vac_v[ki];
                    MPReg ap = vac_dst[ki];
                    v_ivs[u].assigned = ap;
                    reg_list_insert(&reg_lists[ap], v_ivs[u].start_pos, v_ivs[u].end_pos, u);
                }
            }
        }
    }

    /* Second-chance register allocation for remaining spilled intervals:
     * Evictions, copy-partner recoloring, and CSR vacating can open up conflict-free
     * slots in reg_lists[]. Rescue remaining non-remat spilled intervals in descending
     * effective spill-weight order without perturbing already-allocated intervals. */
    {
        uint32_t nsp = 0u;
        for (uint32_t oi = 0u; oi < norder; ++oi) {
            uint32_t sv = order[oi];
            const LiveInterval *siv = &v_ivs[sv];
            if (!siv->spilled || siv->assigned != MREG_NONE) continue;
            if (siv->remat_cost > 0u || siv->is_remat_const) continue;
            if (mf->vregs.data[sv].fixed_preg != MREG_NONE) continue;
            nsp++;
        }
        if (nsp > 0u) {
            uint32_t *sc_list = (uint32_t *)malloc((size_t)nsp * sizeof(uint32_t));
            if (!sc_list) abort();
            uint32_t sc_n = 0u;
            for (uint32_t oi = 0u; oi < norder; ++oi) {
                uint32_t sv = order[oi];
                const LiveInterval *siv = &v_ivs[sv];
                if (!siv->spilled || siv->assigned != MREG_NONE) continue;
                if (siv->remat_cost > 0u || siv->is_remat_const) continue;
                if (mf->vregs.data[sv].fixed_preg != MREG_NONE) continue;
                sc_list[sc_n++] = sv;
            }
            if (sc_n > 1u) {
                g_sc_ivs      = v_ivs;
                g_sc_split_gp = split_gp_prio;
                qsort(sc_list, sc_n, sizeof(uint32_t), cmp_second_chance_order);
                g_sc_ivs      = NULL;
                g_sc_split_gp = false;
            }
            for (uint32_t si = 0u; si < sc_n; ++si) {
                uint32_t sv = sc_list[si];
                LiveInterval *siv = &v_ivs[sv];
                uint32_t sc_s = siv->start_pos;
                uint32_t sc_e = siv->end_pos;
                bool sc_m2 = rvv_m2_class && siv->byte_size == 32u;
                bool sc_wide_fp = (rc == MREG_CLASS_FP &&
                                   desc->callee_saved_fp_mask != 0u &&
                                   siv->byte_size > desc->cs_fp_max_preserved_bytes);
                bool sc_call_wide = sc_wide_fp && siv->crosses_call;
                bool sc_allow_new_cs = !siv->remat_is_zero && siv->spill_weight >= 4u;

                MPReg    best_hz_p      = MREG_NONE;
                uint64_t best_hz_sc     = 0u;
                bool     best_hz_caller = false;
                MPReg    best_hn_p      = MREG_NONE;
                uint64_t best_hn_sc     = 0u;
                MPReg    best_caller_p  = MREG_NONE;
                MPReg    best_open_cs_p = MREG_NONE;
                MPReg    best_new_cs_p  = MREG_NONE;

                for (uint32_t pi = 0u; pi < pool_len; ++pi) {
                    MPReg p = pool[pi];
                    if (p >= 64u) continue;
                    if (siv->remat_is_zero && pi >= cs_prefix) continue;
                    if (sc_m2 && !is_rv64_rvv_m2_pair_base(desc, pool_mask, p)) continue;
                    if (iv_intersects_fast(siv, &fixed_ivs[p])) continue;
                    if (sc_call_wide && is_callee_saved_fp(desc, p)) continue;
                    if (sc_m2) {
                        MPReg p2 = (MPReg)(p + 1u);
                        if (iv_intersects_fast(siv, &fixed_ivs[p2]) ||
                            (sc_call_wide && is_callee_saved_fp(desc, p2)) ||
                            reg_list_clashes_except(&reg_lists[p2], v_ivs, siv,
                                                    sc_s, sc_e, UINT32_MAX,
                                                    v_gap_mask, gap_loops)) {
                            continue;
                        }
                    }
                    if (reg_list_clashes_except(&reg_lists[p], v_ivs, siv,
                                                sc_s, sc_e, UINT32_MAX,
                                                v_gap_mask, gap_loops)) {
                        continue;
                    }

                    bool is_caller = (pi < cs_prefix);
                    bool is_opened = !is_caller &&
                                     (reg_lists[p].len > 0u || fixed_ivs[p].len > 0u);
                    if (sc_m2 && is_opened) {
                        MPReg p2 = (MPReg)(p + 1u);
                        if (reg_lists[p2].len == 0u && fixed_ivs[p2].len == 0u) {
                            is_opened = false;
                        }
                    }
                    bool is_zero = is_caller || is_opened;
                    if (!is_zero && !sc_allow_new_cs) continue;

                    uint64_t hsc = (hints != NULL)
                        ? eval_recolor_hint_score(mf, v_ivs, hints, sv, p)
                        : ((mf->vregs.data[sv].hint_preg == p) ? UINT64_C(1) : UINT64_C(0));
                    if (hsc > 0u) {
                        if (is_zero) {
                            if (best_hz_p == MREG_NONE || hsc > best_hz_sc ||
                                (hsc == best_hz_sc && is_caller && !best_hz_caller)) {
                                best_hz_p      = p;
                                best_hz_sc     = hsc;
                                best_hz_caller = is_caller;
                            }
                        } else if (best_hn_p == MREG_NONE || hsc > best_hn_sc) {
                            best_hn_p  = p;
                            best_hn_sc = hsc;
                        }
                    }
                    if (is_caller) {
                        if (best_caller_p == MREG_NONE) best_caller_p = p;
                    } else if (is_opened) {
                        if (best_open_cs_p == MREG_NONE) best_open_cs_p = p;
                    } else if (best_new_cs_p == MREG_NONE) {
                        best_new_cs_p = p;
                    }
                }

                MPReg rescued = (best_hz_p != MREG_NONE)      ? best_hz_p
                              : (best_caller_p != MREG_NONE)  ? best_caller_p
                              : (best_open_cs_p != MREG_NONE) ? best_open_cs_p
                              : (best_hn_p != MREG_NONE)      ? best_hn_p
                              : best_new_cs_p;
                if (rescued != MREG_NONE) {
                    siv->assigned   = rescued;
                    siv->spilled    = false;
                    siv->cold_split = false;
                    reg_list_insert(&reg_lists[rescued], sc_s, sc_e, sv);
                    if (sc_m2) {
                        MPReg p2 = (MPReg)(rescued + 1u);
                        reg_list_insert(&reg_lists[p2], sc_s, sc_e, sv);
                    }
                }
            }
            free(sc_list);
        }
    }

    /* Prune any gap splits whose carved loop window ended up unused on p
     * (e.g. if the inner-loop beneficiary was later evicted or recolored away),
     * and propagate active gap_split flags onto LiveInterval. */
    if (gap_ctx != NULL && gap_ctx->nloops > 0u) {
        for (uint32_t si = 0u; si < gap_ctx->nsplits; ++si) {
            GapSplitRec *rec = &gap_ctx->splits[si];
            if (!rec->active || mf->vregs.data[rec->vreg].rclass != rc) continue;
            MVReg u = rec->vreg;
            MPReg p = rec->preg;
            const GapLoop *gl = &gap_ctx->loops[rec->loop_idx];
            bool used_in_gap = false;
            if (v_ivs[u].assigned == p && !v_ivs[u].spilled && p < 64u) {
                const RegList *rl = &reg_lists[p];
                for (uint32_t idx = 0u; idx < rl->len; ++idx) {
                    const RegEntry *e = &rl->data[idx];
                    if (e->start >= gl->end) break;
                    if (e->end <= gl->start || e->v == u) continue;
                    if (iv_intersects_range(&v_ivs[e->v], gl->start, gl->end)) {
                        used_in_gap = true;
                        break;
                    }
                }
            }
            if (!used_in_gap) {
                rec->active = false;
                gap_ctx->v_gap_mask[u] &= ~(UINT32_C(1) << rec->loop_idx);
            }
        }
        for (uint32_t oi = 0u; oi < norder; ++oi) {
            uint32_t v = order[oi];
            v_ivs[v].gap_split = (gap_ctx->v_gap_mask[v] != 0u);
        }
    }

    for (uint32_t r = 0u; r < 64u; ++r) free(reg_lists[r].data);
    free(heap);
    free(evict_cnt);
    free(order);
    free(hints);
}

/* =========================================================================
 * Parallel Copy Sequentializer (Cycle-Safe with Dedicated Scratch Regs)
 * ========================================================================= */

typedef enum {
    PC_LOC_REG = 0,
    PC_LOC_SLOT
} PCLocKind;

typedef struct {
    PCLocKind kind;
    MPReg     preg;
    uint32_t  slot_id;
    MRegClass rclass;
    uint8_t   byte_size;
} PCLoc;

static bool pcloc_eq(PCLoc a, PCLoc b) {
    if (a.kind != b.kind) return false;
    if (a.kind == PC_LOC_REG) return a.preg == b.preg;
    return a.slot_id == b.slot_id;
}

static inline uint8_t vreg_spill_bytes(const ArchRegDesc *desc, const MVRegInfo *vi) {
    /* On PPC64, i8/i16/i32 GP vregs have byte_size == 4u but carry 64-bit
     * sign/zero-extended values; always spill/reload at min_gp_spill_bytes (8u). */
    if (vi->rclass == MREG_CLASS_GP && desc->min_gp_spill_bytes > vi->byte_size) {
        return desc->min_gp_spill_bytes;
    }
    return vi->byte_size;
}

static PCLoc vreg_to_pcloc(const MFunc *mf, const ArchRegDesc *desc,
                           const MPReg *spill_preg, MVReg v) {
    const MVRegInfo *vi = &mf->vregs.data[v];
    PCLoc loc;
    memset(&loc, 0, sizeof(loc));
    loc.rclass    = vi->rclass;
    loc.byte_size = vreg_spill_bytes(desc, vi);
    if (vi->assigned_preg != MREG_NONE) {
        loc.kind = PC_LOC_REG;
        loc.preg = vi->assigned_preg;
    } else if (spill_preg && spill_preg[v] != MREG_NONE) {
        loc.kind = PC_LOC_REG;
        loc.preg = spill_preg[v];
    } else {
        loc.kind    = PC_LOC_SLOT;
        loc.slot_id = (uint32_t)vi->spill_slot;
    }
    return loc;
}

static void emit_mov_imm64(const ArchRegDesc *desc, MInstVec *out, MPReg dst, uint64_t val, uint8_t width, uint32_t loc) {
    if (desc->imm_kind != IMM_LOAD_A64) {
        uint8_t inst_w = 4u;
        int64_t imm_val = 0;
        switch (desc->imm_kind) {
            case IMM_LOAD_OP_U32_OR_64:
                inst_w  = (width <= 4u) ? 4u : 8u;
                imm_val = (int64_t)((width <= 4u) ? (val & 0xFFFFFFFFu) : val);
                break;
            case IMM_LOAD_OP_U32:
                inst_w  = 4u;
                imm_val = (int64_t)(uint32_t)(val & 0xFFFFFFFFu);
                break;
            case IMM_LOAD_OP_SEXT32_64:
                inst_w  = 8u;
                imm_val = (int64_t)((width <= 4u) ? (uint64_t)(int64_t)(int32_t)(uint32_t)val : val);
                break;
            case IMM_LOAD_OP_SEXT32:
                inst_w  = 4u;
                imm_val = (int64_t)(int32_t)(uint32_t)(val & 0xFFFFFFFFu);
                break;
            case IMM_LOAD_OP_U16:
                inst_w  = 2u;
                imm_val = (int64_t)(uint16_t)(val & 0xFFFFu);
                break;
            case IMM_LOAD_A64:
                break;
        }
        PIR_VEC_PUSH(out, minst_make_2(desc->imm_op, inst_w, loc, mop_preg_def(dst), mop_imm(imm_val)));
        return;
    }
    pir_a64_emit_mov_imm(out, mop_preg_def(dst), mop_preg_defuse(dst), val, width, loc);
}

static void emit_pcloc_move(MInstVec *out, PCLoc dst, PCLoc src,
                            MPReg slot_tmp_gp, MPReg slot_tmp_fp, uint32_t loc) {
    if (pcloc_eq(dst, src)) return;
    uint8_t w = dst.byte_size;
    if (dst.kind == PC_LOC_REG && src.kind == PC_LOC_REG) {
        PIR_VEC_PUSH(out, minst_make_2(MI_COPY, w, loc, mop_preg_def(dst.preg), mop_preg_use(src.preg)));
    } else if (dst.kind == PC_LOC_REG && src.kind == PC_LOC_SLOT) {
        PIR_VEC_PUSH(out, minst_make_2(MI_LOAD_SLOT, w, loc, mop_preg_def(dst.preg), mop_slot(src.slot_id)));
    } else if (dst.kind == PC_LOC_SLOT && src.kind == PC_LOC_REG) {
        PIR_VEC_PUSH(out, minst_make_2(MI_STORE_SLOT, w, loc, mop_preg_use(src.preg), mop_slot(dst.slot_id)));
    } else {
        /* Slot -> Slot via second scratch register (never clobbers cycle-breaker tmp!) */
        MPReg tmp = (dst.rclass == MREG_CLASS_GP) ? slot_tmp_gp : slot_tmp_fp;
        PIR_VEC_PUSH(out, minst_make_2(MI_LOAD_SLOT, w, loc, mop_preg_def(tmp), mop_slot(src.slot_id)));
        PIR_VEC_PUSH(out, minst_make_2(MI_STORE_SLOT, w, loc, mop_preg_use(tmp), mop_slot(dst.slot_id)));
    }
}

typedef struct {
    PCLoc dst;
    PCLoc src;
    bool  done;
} PendingCopy;

static void lower_pcopy_bundle(const MFunc *mf, const ArchRegDesc *desc,
                               const MPCopyBundle *pc, const uint8_t *remat_ok,
                               const MInst *remat_inst, const MPReg *spill_preg,
                               uint32_t loc, MInstVec *out) {
    if (pc->count == 0u) return;
    MPReg cyc_gp  = desc->pcopy_cyc_gp;
    MPReg slot_gp = desc->pcopy_slot_gp;
    MPReg cyc_fp  = desc->pcopy_cyc_fp;
    MPReg slot_fp = desc->pcopy_slot_fp;
    uint32_t nv   = mf->vregs.len;

    PendingCopy *copies = (PendingCopy *)calloc(pc->count, sizeof(PendingCopy));
    if (!copies) abort();
    uint32_t ncopies = 0u;

    for (uint32_t i = 0u; i < pc->count; ++i) {
        if (pc->entries[i].src_is_imm) continue;
        MVReg sv = pc->entries[i].src;
        if (sv < nv && remat_ok && remat_ok[sv] &&
            mf->vregs.data[sv].assigned_preg == MREG_NONE) {
            continue; /* Emitted directly below after reg/slot copies */
        }
        PCLoc d = vreg_to_pcloc(mf, desc, spill_preg, pc->entries[i].dst);
        PCLoc s = vreg_to_pcloc(mf, desc, spill_preg, sv);
        if (pcloc_eq(d, s)) continue;
        copies[ncopies].dst  = d;
        copies[ncopies].src  = s;
        copies[ncopies].done = false;
        ncopies++;
    }

    uint32_t remaining = ncopies;
    while (remaining > 0u) {
        bool progressed = false;
        for (uint32_t i = 0u; i < ncopies; ++i) {
            if (copies[i].done) continue;
            bool dst_is_read = false;
            for (uint32_t j = 0u; j < ncopies; ++j) {
                if (!copies[j].done && pcloc_eq(copies[j].src, copies[i].dst)) {
                    dst_is_read = true;
                    break;
                }
            }
            if (!dst_is_read) {
                MPReg eff_slot_fp = is_rv64_rvv_m2_vreg(mf, copies[i].dst.rclass, copies[i].dst.byte_size)
                                    ? desc->fp_scratch[0] : slot_fp;
#ifdef PIR_VERIFY_ALL
                if (copies[i].dst.kind == PC_LOC_SLOT && copies[i].src.kind == PC_LOC_SLOT) {
                    MPReg stmp = (copies[i].dst.rclass == MREG_CLASS_GP) ? slot_gp : eff_slot_fp;
                    for (uint32_t j = 0u; j < ncopies; ++j) {
                        if ((copies[j].dst.kind == PC_LOC_REG && copies[j].dst.preg == stmp) ||
                            (!copies[j].done && copies[j].src.kind == PC_LOC_REG && copies[j].src.preg == stmp)) {
                            fprintf(stderr, "regalloc: MI_PCOPY slot copy clobbers pinned/live reg %u\n",
                                    (unsigned)stmp);
                            abort();
                        }
                    }
                }
#endif
                emit_pcloc_move(out, copies[i].dst, copies[i].src,
                                slot_gp, eff_slot_fp, loc);
                copies[i].done = true;
                remaining--;
                progressed = true;
            }
        }
        if (!progressed) {
            /* All remaining copies form pure cycles: break the first cycle via scratch reg. */
            uint32_t k = 0u;
            while (k < ncopies && copies[k].done) k++;
            PCLoc old_src = copies[k].src;
            PCLoc tmp;
            memset(&tmp, 0, sizeof(tmp));
            tmp.kind      = PC_LOC_REG;
            tmp.rclass    = old_src.rclass;
            tmp.byte_size = old_src.byte_size;
            tmp.preg      = (old_src.rclass == MREG_CLASS_GP) ? cyc_gp
                          : is_rv64_rvv_m2_vreg(mf, old_src.rclass, old_src.byte_size) ? desc->fp_scratch[0]
                          : cyc_fp;

#ifdef PIR_VERIFY_ALL
            for (uint32_t j = 0u; j < ncopies; ++j) {
                if ((copies[j].dst.kind == PC_LOC_REG && copies[j].dst.preg == tmp.preg) ||
                    (!copies[j].done && copies[j].src.kind == PC_LOC_REG && copies[j].src.preg == tmp.preg)) {
                    fprintf(stderr, "regalloc: MI_PCOPY cycle break clobbers pinned/live reg %u\n",
                            (unsigned)tmp.preg);
                    abort();
                }
            }
#endif
            emit_pcloc_move(out, tmp, old_src, slot_gp, slot_fp, loc);
            for (uint32_t j = 0u; j < ncopies; ++j) {
                if (!copies[j].done && pcloc_eq(copies[j].src, old_src)) {
                    copies[j].src = tmp;
                }
            }
        }
    }
    free(copies);

    /* Emit immediate-source & spilled-remat-source copies LAST (they read no live
     * regs/slots, so they cannot clobber any reg/slot copy source). */
    for (uint32_t i = 0u; i < pc->count; ++i) {
        if (!pc->entries[i].src_is_imm) {
            MVReg sv = pc->entries[i].src;
            if (sv < nv && remat_ok && remat_ok[sv] &&
                mf->vregs.data[sv].assigned_preg == MREG_NONE) {
                PCLoc d = vreg_to_pcloc(mf, desc, spill_preg, pc->entries[i].dst);
                MPReg target_reg = (d.kind == PC_LOC_REG) ? d.preg
                                 : (d.rclass == MREG_CLASS_FP ? cyc_fp : cyc_gp);
                MInst rm = remat_inst[sv];
                rm.loc_idx = loc;
                rm.ops[0]  = mop_preg_def(target_reg);
                PIR_VEC_PUSH(out, rm);
                if (d.kind == PC_LOC_SLOT) {
                    PIR_VEC_PUSH(out, minst_make_2(MI_STORE_SLOT, d.byte_size, loc,
                        mop_preg_use(target_reg), mop_slot(d.slot_id)));
                }
            }
            continue;
        }
        PCLoc d = vreg_to_pcloc(mf, desc, spill_preg, pc->entries[i].dst);
        uint64_t bits = pc->entries[i].imm_bits;
        if (d.rclass == MREG_CLASS_GP) {
            MPReg target_reg = (d.kind == PC_LOC_REG) ? d.preg : cyc_gp;
            emit_mov_imm64(desc, out, target_reg, bits, d.byte_size, loc);
            if (d.kind == PC_LOC_SLOT) {
                PIR_VEC_PUSH(out, minst_make_2(MI_STORE_SLOT, d.byte_size, loc,
                    mop_preg_use(target_reg), mop_slot(d.slot_id)));
            }
        } else {
            /* Float scalar immediate (f32 or f64) */
            MPReg fp_t = (d.kind == PC_LOC_REG) ? d.preg : cyc_fp;
            bool use_direct = (desc->fp_imm_kind == FP_IMM_DIRECT) ||
                              (desc->fp_imm_kind == FP_IMM_DIRECT_F64_ONLY && d.byte_size == 8u);
            if (use_direct) {
                PIR_VEC_PUSH(out, minst_make_2(desc->fp_imm_op, d.byte_size, loc,
                    mop_preg_def(fp_t), mop_imm((int64_t)bits)));
            } else {
                MPReg gp_t = cyc_gp;
                emit_mov_imm64(desc, out, gp_t, bits, d.byte_size, loc);
                PIR_VEC_PUSH(out, minst_make_2(desc->g2f_op, d.byte_size, loc,
                    mop_preg_def(fp_t), mop_preg_use(gp_t)));
            }
            if (d.kind == PC_LOC_SLOT) {
                PIR_VEC_PUSH(out, minst_make_2(MI_STORE_SLOT, d.byte_size, loc,
                    mop_preg_use(fp_t), mop_slot(d.slot_id)));
            }
        }
    }
}

/* =========================================================================
 * Post-Allocation Rewriting (Spill Reloads/Stores + VReg -> PReg)
 * ========================================================================= */

static void emit_spill_reload(MInstVec *out, const MFunc *mf, const ArchRegDesc *desc,
                              const uint8_t *remat_ok, const MInst *remat_inst,
                              const MPReg *spill_preg, MVReg v, MPReg dst, uint32_t loc) {
    const MVRegInfo *vi = &mf->vregs.data[v];
    if (remat_ok && remat_ok[v]) {
        MInst rm = remat_inst[v];
        if (rm.op == MI_COPY && rm.op_count == 2u &&
            rm.ops[1].kind == MOP_PREG && rm.ops[1].u.preg == dst) {
            return;
        }
        rm.loc_idx = loc;
        rm.ops[0]  = mop_preg_def(dst);
        PIR_VEC_PUSH(out, rm);
    } else if (spill_preg && spill_preg[v] != MREG_NONE) {
        if (dst != spill_preg[v]) {
            PIR_VEC_PUSH(out, minst_make_2(MI_COPY, vreg_spill_bytes(desc, vi), loc,
                mop_preg_def(dst), mop_preg_use(spill_preg[v])));
        }
    } else {
        uint8_t w = (vi->rclass == MREG_CLASS_FP) ? vi->byte_size : vreg_spill_bytes(desc, vi);
        PIR_VEC_PUSH(out, minst_make_2(MI_LOAD_SLOT, w, loc,
            mop_preg_def(dst), mop_slot((uint32_t)vi->spill_slot)));
    }
}

static void emit_spill_store(MInstVec *out, const MFunc *mf, const ArchRegDesc *desc,
                             const MPReg *spill_preg, MVReg v, MPReg src, uint32_t loc) {
    const MVRegInfo *vi = &mf->vregs.data[v];
    if (spill_preg && spill_preg[v] != MREG_NONE) {
        if (src != spill_preg[v]) {
            PIR_VEC_PUSH(out, minst_make_2(MI_COPY, vreg_spill_bytes(desc, vi), loc,
                mop_preg_def(spill_preg[v]), mop_preg_use(src)));
        }
    } else {
        uint8_t w = (vi->rclass == MREG_CLASS_FP) ? vi->byte_size : vreg_spill_bytes(desc, vi);
        PIR_VEC_PUSH(out, minst_make_2(MI_STORE_SLOT, w, loc,
            mop_preg_use(src), mop_slot((uint32_t)vi->spill_slot)));
    }
}

static uint32_t count_distinct_spilled_vregs(const MFunc *mf, const MInst *ins,
                                             const uint8_t *idx, uint32_t count) {
    MVReg seen[MINST_MAX_OPS];
    uint32_t nsp = 0u;
    for (uint32_t ci = 0u; ci < count; ++ci) {
        uint8_t k = idx[ci];
        if (ins->ops[k].kind != MOP_VREG) continue;
        MVReg uv = ins->ops[k].u.vreg;
        if (mf->vregs.data[uv].assigned_preg != MREG_NONE) continue;
        bool dup = false;
        for (uint32_t q = 0u; q < nsp; ++q) {
            if (seen[q] == uv) { dup = true; break; }
        }
        if (!dup) seen[nsp++] = uv;
    }
    return nsp;
}

static void t2_emit_branchless_select_spilled(MFunc *mf, const ArchRegDesc *desc,
                                              const uint8_t *remat_ok, const MInst *remat_inst,
                                              const MPReg *spill_preg,
                                              MVReg v_dst, MVReg v_tv, MVReg v_fv,
                                              MPReg s0, MPReg s1, uint8_t ptr_w, uint32_t loc,
                                              MInstVec *out, uint32_t *tmp_slot_io) {
    uint8_t dsz = mf->vregs.data[v_dst].byte_size;
    uint32_t dslot;
    if (spill_preg && spill_preg[v_dst] != MREG_NONE) {
        if (*tmp_slot_io == UINT32_MAX) *tmp_slot_io = mfunc_add_slot(mf, ptr_w, ptr_w, true);
        dslot = *tmp_slot_io;
    } else {
        dslot = (uint32_t)mf->vregs.data[v_dst].spill_slot;
    }
    PIR_VEC_PUSH(out, minst_make_2(MI_T2_NEG, ptr_w, loc, mop_preg_def(s0), mop_preg_use(s0)));
    emit_spill_reload(out, mf, desc, remat_ok, remat_inst, spill_preg, v_tv, s1, loc);
    PIR_VEC_PUSH(out, minst_make_3(MI_T2_AND, ptr_w, loc,
        mop_preg_def(s1), mop_preg_use(s1), mop_preg_use(s0)));
    PIR_VEC_PUSH(out, minst_make_2(MI_STORE_SLOT, dsz, loc, mop_preg_use(s1), mop_slot(dslot)));
    PIR_VEC_PUSH(out, minst_make_3(MI_T2_XORI, ptr_w, loc,
        mop_preg_def(s0), mop_preg_use(s0), mop_imm(-1)));
    emit_spill_reload(out, mf, desc, remat_ok, remat_inst, spill_preg, v_fv, s1, loc);
    PIR_VEC_PUSH(out, minst_make_3(MI_T2_AND, ptr_w, loc,
        mop_preg_def(s0), mop_preg_use(s1), mop_preg_use(s0)));
    PIR_VEC_PUSH(out, minst_make_2(MI_LOAD_SLOT, dsz, loc, mop_preg_def(s1), mop_slot(dslot)));
    PIR_VEC_PUSH(out, minst_make_3(MI_T2_OR, ptr_w, loc,
        mop_preg_def(s0), mop_preg_use(s0), mop_preg_use(s1)));
    emit_spill_store(out, mf, desc, spill_preg, v_dst, s0, loc);
}

/* Thumb-2 / Thumb-1 / s390x 2-scratch support (r12=s0, r11=s1):
 * lowers any 3-or-4-GP-use instruction (ST_IDX, MLA/MLS, SELECT, CMP_SELECT, 64-bit ADD/SUB/BC)
 * when >= 3 distinct GP use operands are spilled. */
static bool t2_try_lower_2scratch(MFunc *mf, const ArchRegDesc *desc,
                                  const uint8_t *remat_ok, const MInst *remat_inst,
                                  const MPReg *spill_preg,
                                  const MInst *ins, MInstVec *out, uint32_t *tmp_slot_io) {
    if (!mf->target ||
        (mf->target->arch != PIR_ARCH_THUMB2 && mf->target->arch != PIR_ARCH_THUMB1 &&
         mf->target->arch != PIR_ARCH_S390X)) {
        return false;
    }
    if (desc->gp_scratch_count != 2u) {
        return false;
    }
    uint8_t ptr_w = (mf->target->ptr_bytes == 8u) ? 8u : 4u;
    MPReg s0 = desc->gp_scratch[0];
    MPReg s1 = desc->gp_scratch[1];
    uint32_t loc = ins->loc_idx;

    /* Thumb-2 reserves 2 f64 scratch pairs (d14=s28/s29, d15=s30/s31). When a 3-operand
     * MI_T2_FMADD has all 3 distinct operands spilled, use s28, s29 (62u), s30 for f32,
     * or temporarily spill d13 for f64. */
    if (mf->target->arch == PIR_ARCH_THUMB2 && ins->op == MI_T2_FMADD &&
        (ins->width == 4u || ins->width == 8u) && ins->op_count == 3u &&
        ins->ops[0].kind == MOP_VREG && ins->ops[1].kind == MOP_VREG &&
        ins->ops[2].kind == MOP_VREG) {
        MVReg v0 = ins->ops[0].u.vreg, v1 = ins->ops[1].u.vreg, v2 = ins->ops[2].u.vreg;
        if (v0 != v1 && v0 != v2 && v1 != v2 &&
            mf->vregs.data[v0].assigned_preg == MREG_NONE &&
            mf->vregs.data[v1].assigned_preg == MREG_NONE &&
            mf->vregs.data[v2].assigned_preg == MREG_NONE) {
            MPReg f0 = T2_SCRATCH_FP1; /* s28 / d14 */
            MPReg f1 = (ins->width == 4u) ? (MPReg)62u : T2_SCRATCH_FP2; /* s29 / d15 */
            MPReg f2 = (ins->width == 4u) ? T2_SCRATCH_FP2 : T2_D(13);   /* s30 / d13 */
            uint32_t save_slot = 0u;
            record_callee_saved_use(mf, desc, T2_SCRATCH_FP1);
            record_callee_saved_use(mf, desc, T2_SCRATCH_FP2);
            if (ins->width == 8u) {
                record_callee_saved_use(mf, desc, f2);
                save_slot = mfunc_add_slot(mf, 8u, 8u, true);
                PIR_VEC_PUSH(out, minst_make_2(MI_STORE_SLOT, 8u, loc, mop_preg_use(f2), mop_slot(save_slot)));
            }
            emit_spill_reload(out, mf, desc, remat_ok, remat_inst, spill_preg, v0, f0, loc);
            emit_spill_reload(out, mf, desc, remat_ok, remat_inst, spill_preg, v1, f1, loc);
            emit_spill_reload(out, mf, desc, remat_ok, remat_inst, spill_preg, v2, f2, loc);
            MInst fm = *ins;
            fm.ops[0] = mop_preg_defuse(f0);
            fm.ops[1] = mop_preg_use(f1);
            fm.ops[2] = mop_preg_use(f2);
            PIR_VEC_PUSH(out, fm);
            emit_spill_store(out, mf, desc, spill_preg, v0, f0, loc);
            if (ins->width == 8u) {
                PIR_VEC_PUSH(out, minst_make_2(MI_LOAD_SLOT, 8u, loc, mop_preg_def(f2), mop_slot(save_slot)));
            }
            return true;
        }
    }

    if (ins->op == MI_T2_ST_IDX && ins->op_count == 4u &&
        ins->ops[0].kind == MOP_VREG && ins->ops[1].kind == MOP_VREG &&
        ins->ops[2].kind == MOP_VREG) {
        MVReg v_src  = ins->ops[0].u.vreg;
        MVReg v_base = ins->ops[1].u.vreg;
        MVReg v_idx  = ins->ops[2].u.vreg;
        if (v_src == v_base || v_src == v_idx || v_base == v_idx ||
            mf->vregs.data[v_src].assigned_preg != MREG_NONE ||
            mf->vregs.data[v_base].assigned_preg != MREG_NONE ||
            mf->vregs.data[v_idx].assigned_preg != MREG_NONE) {
            return false;
        }
        record_callee_saved_use(mf, desc, s0);
        record_callee_saved_use(mf, desc, s1);
        emit_spill_reload(out, mf, desc, remat_ok, remat_inst, spill_preg, v_base, s0, loc);
        emit_spill_reload(out, mf, desc, remat_ok, remat_inst, spill_preg, v_idx,  s1, loc);
        uint32_t sh = (uint32_t)ins->ops[3].u.imm;
        if (mf->target->arch == PIR_ARCH_S390X || mf->target->arch == PIR_ARCH_THUMB1) {
            if (sh > 0u) {
                PIR_VEC_PUSH(out, minst_make_3(MI_T2_SHLI, ptr_w, loc,
                    mop_preg_def(s1), mop_preg_use(s1), mop_imm((int64_t)sh)));
            }
            PIR_VEC_PUSH(out, minst_make_3(MI_T2_ADD, ptr_w, loc,
                mop_preg_def(s0), mop_preg_use(s0), mop_preg_use(s1)));
        } else {
            MInst add = minst_make_3(MI_T2_ADD, ptr_w, loc,
                mop_preg_def(s0), mop_preg_use(s0), mop_preg_use(s1));
            if (sh > 0u) {
                add.aux_id    = 1u; /* lsl */
                add.aux_width = (uint8_t)sh;
            }
            PIR_VEC_PUSH(out, add);
        }
        emit_spill_reload(out, mf, desc, remat_ok, remat_inst, spill_preg, v_src, s1, loc);
        PIR_VEC_PUSH(out, minst_make_3(MI_T2_ST, ins->width, loc,
            mop_preg_use(s1), mop_preg_use(s0), mop_imm(0)));
        return true;
    }

    if ((ins->op == MI_T2_MLA || ins->op == MI_T2_MLS) && ins->op_count == 4u &&
        ins->ops[0].kind == MOP_VREG && ins->ops[1].kind == MOP_VREG &&
        ins->ops[2].kind == MOP_VREG && ins->ops[3].kind == MOP_VREG) {
        MVReg v_dst = ins->ops[0].u.vreg;
        MVReg v_a   = ins->ops[1].u.vreg;
        MVReg v_b   = ins->ops[2].u.vreg;
        MVReg v_acc = ins->ops[3].u.vreg;
        if (v_a == v_b || v_a == v_acc || v_b == v_acc ||
            mf->vregs.data[v_a].assigned_preg != MREG_NONE ||
            mf->vregs.data[v_b].assigned_preg != MREG_NONE ||
            mf->vregs.data[v_acc].assigned_preg != MREG_NONE) {
            return false;
        }
        record_callee_saved_use(mf, desc, s0);
        record_callee_saved_use(mf, desc, s1);
        emit_spill_reload(out, mf, desc, remat_ok, remat_inst, spill_preg, v_a, s0, loc);
        emit_spill_reload(out, mf, desc, remat_ok, remat_inst, spill_preg, v_b, s1, loc);
        if (ins->op == MI_T2_MLA && ins->aux_id == 1u) {
            /* smlabb multiplies sign-extended low 16 bits of a and b, ignoring upper 16 bits. */
            MInst ea = minst_make_2(MI_T2_EXT, 2u, loc, mop_preg_def(s0), mop_preg_use(s0));
            ea.is_signed = true;
            PIR_VEC_PUSH(out, ea);
            MInst eb = minst_make_2(MI_T2_EXT, 2u, loc, mop_preg_def(s1), mop_preg_use(s1));
            eb.is_signed = true;
            PIR_VEC_PUSH(out, eb);
        }
        PIR_VEC_PUSH(out, minst_make_3(MI_T2_MUL, ptr_w, loc,
            mop_preg_def(s0), mop_preg_use(s0), mop_preg_use(s1)));
        emit_spill_reload(out, mf, desc, remat_ok, remat_inst, spill_preg, v_acc, s1, loc);
        MPReg dp = mf->vregs.data[v_dst].assigned_preg;
        MPReg out_r = (dp != MREG_NONE) ? dp : s0;
        PIR_VEC_PUSH(out, minst_make_3(ins->op == MI_T2_MLA ? MI_T2_ADD : MI_T2_SUB, ptr_w, loc,
            mop_preg_def(out_r), mop_preg_use(s1), mop_preg_use(s0)));
        if (dp == MREG_NONE) {
            emit_spill_store(out, mf, desc, spill_preg, v_dst, s0, loc);
        }
        return true;
    }

    if (ins->op == MI_T2_SELECT && ins->op_count == 4u &&
        ins->ops[0].kind == MOP_VREG && ins->ops[1].kind == MOP_VREG &&
        ins->ops[2].kind == MOP_VREG && ins->ops[3].kind == MOP_VREG) {
        MVReg v_dst  = ins->ops[0].u.vreg;
        MVReg v_cond = ins->ops[1].u.vreg;
        MVReg v_tv   = ins->ops[2].u.vreg;
        MVReg v_fv   = ins->ops[3].u.vreg;
        if (v_cond == v_tv || v_cond == v_fv || v_tv == v_fv ||
            mf->vregs.data[v_cond].assigned_preg != MREG_NONE ||
            mf->vregs.data[v_tv].assigned_preg != MREG_NONE ||
            mf->vregs.data[v_fv].assigned_preg != MREG_NONE) {
            return false;
        }
        record_callee_saved_use(mf, desc, s0);
        record_callee_saved_use(mf, desc, s1);
        MPReg dp = mf->vregs.data[v_dst].assigned_preg;
        if (dp != MREG_NONE) {
            emit_spill_reload(out, mf, desc, remat_ok, remat_inst, spill_preg, v_fv,   dp, loc);
            emit_spill_reload(out, mf, desc, remat_ok, remat_inst, spill_preg, v_cond, s0, loc);
            emit_spill_reload(out, mf, desc, remat_ok, remat_inst, spill_preg, v_tv,   s1, loc);
            PIR_VEC_PUSH(out, minst_make_4(MI_T2_SELECT, ptr_w, loc,
                mop_preg_def(dp), mop_preg_use(s0), mop_preg_use(s1), mop_preg_use(dp)));
        } else {
            emit_spill_reload(out, mf, desc, remat_ok, remat_inst, spill_preg, v_cond, s0, loc);
            if (mf->target->arch == PIR_ARCH_S390X) {
                /* Mask off dirty upper 56 bits from elided i8 trunc, matching tmll r, 255. */
                PIR_VEC_PUSH(out, minst_make_3(MI_T2_ANDI, ptr_w, loc,
                    mop_preg_def(s0), mop_preg_use(s0), mop_imm(255)));
            }
            PIR_VEC_PUSH(out, minst_make_4(MI_T2_CMPI_SET, ptr_w, loc,
                mop_preg_def(s0), mop_preg_use(s0), mop_imm(0), mop_cond(MCOND_NE)));
            t2_emit_branchless_select_spilled(mf, desc, remat_ok, remat_inst, spill_preg,
                                              v_dst, v_tv, v_fv, s0, s1, ptr_w, loc,
                                              out, tmp_slot_io);
        }
        return true;
    }

    if (ins->op == MI_T2_CMP_SELECT && ins->aux_id2 == 0u && ins->op_count == 5u &&
        ins->ops[0].kind == MOP_VREG && ins->ops[1].kind == MOP_VREG &&
        (ins->ops[3].kind == MOP_VREG || ins->ops[3].kind == MOP_IMM) &&
        (ins->ops[4].kind == MOP_VREG || ins->ops[4].kind == MOP_IMM)) {
        const uint8_t check_idx[4] = { 1u, 2u, 3u, 4u };
        if (count_distinct_spilled_vregs(mf, ins, check_idx, 4u) < 3u) return false;

        record_callee_saved_use(mf, desc, s0);
        record_callee_saved_use(mf, desc, s1);
        MCond cc = (MCond)ins->aux_id;
        MVReg v_dst = ins->ops[0].u.vreg;
        MVReg v_lhs = ins->ops[1].u.vreg;
        MPReg lp = mf->vregs.data[v_lhs].assigned_preg;
        if (lp == MREG_NONE) {
            emit_spill_reload(out, mf, desc, remat_ok, remat_inst, spill_preg, v_lhs, s0, loc);
            lp = s0;
        }
        if (ins->ops[2].kind == MOP_IMM) {
            PIR_VEC_PUSH(out, minst_make_4(MI_T2_CMPI_SET, ins->width, loc,
                mop_preg_def(s0), mop_preg_use(lp), ins->ops[2], mop_cond(cc)));
        } else {
            MVReg v_rhs = ins->ops[2].u.vreg;
            MPReg rp = mf->vregs.data[v_rhs].assigned_preg;
            if (rp == MREG_NONE) {
                if (v_rhs == v_lhs) {
                    rp = lp;
                } else {
                    emit_spill_reload(out, mf, desc, remat_ok, remat_inst, spill_preg, v_rhs, s1, loc);
                    rp = s1;
                }
            }
            PIR_VEC_PUSH(out, minst_make_4(MI_T2_CMP_SET, ins->width, loc,
                mop_preg_def(s0), mop_preg_use(lp), mop_preg_use(rp), mop_cond(cc)));
        }

        if (ins->ops[3].kind == MOP_IMM || ins->ops[4].kind == MOP_IMM) {
            /* At most one of tv/fv is a spilled GP vreg (so s1 suffices), while s0 holds 0/1. */
            MOperand tv_op = ins->ops[3];
            MOperand fv_op = ins->ops[4];
            if (tv_op.kind == MOP_VREG) {
                MVReg v_tv = tv_op.u.vreg;
                MPReg tp = mf->vregs.data[v_tv].assigned_preg;
                if (tp == MREG_NONE) {
                    emit_spill_reload(out, mf, desc, remat_ok, remat_inst, spill_preg, v_tv, s1, loc);
                    tp = s1;
                }
                tv_op = mop_preg_use(tp);
            }
            if (fv_op.kind == MOP_VREG) {
                MVReg v_fv = fv_op.u.vreg;
                MPReg fp = mf->vregs.data[v_fv].assigned_preg;
                if (fp == MREG_NONE) {
                    emit_spill_reload(out, mf, desc, remat_ok, remat_inst, spill_preg, v_fv, s1, loc);
                    fp = s1;
                }
                fv_op = mop_preg_use(fp);
            }
            MPReg dp = mf->vregs.data[v_dst].assigned_preg;
            MPReg out_r = (dp != MREG_NONE) ? dp : s0;
            MInst cs = minst_make(MI_T2_CMP_SELECT, ptr_w, loc);
            cs.op_count = 5u;
            cs.aux_id   = (uint32_t)MCOND_NE;
            cs.ops[0]   = mop_preg_def(out_r);
            cs.ops[1]   = mop_preg_use(s0);
            cs.ops[2]   = mop_imm(0);
            cs.ops[3]   = tv_op;
            cs.ops[4]   = fv_op;
            PIR_VEC_PUSH(out, cs);
            if (dp == MREG_NONE) {
                emit_spill_store(out, mf, desc, spill_preg, v_dst, s0, loc);
            }
            return true;
        }

        MVReg v_tv = ins->ops[3].u.vreg;
        MVReg v_fv = ins->ops[4].u.vreg;
        MPReg tp = mf->vregs.data[v_tv].assigned_preg;
        MPReg fp = mf->vregs.data[v_fv].assigned_preg;
        MPReg dp = mf->vregs.data[v_dst].assigned_preg;

        if (tp != MREG_NONE || fp != MREG_NONE || v_tv == v_fv) {
            if (tp == MREG_NONE) {
                emit_spill_reload(out, mf, desc, remat_ok, remat_inst, spill_preg, v_tv, s1, loc);
                tp = s1;
            }
            if (fp == MREG_NONE) {
                if (v_fv == v_tv) {
                    fp = tp;
                } else {
                    emit_spill_reload(out, mf, desc, remat_ok, remat_inst, spill_preg, v_fv, s1, loc);
                    fp = s1;
                }
            }
            MPReg out_r = (dp != MREG_NONE) ? dp : s0;
            PIR_VEC_PUSH(out, minst_make_4(MI_T2_SELECT, ptr_w, loc,
                mop_preg_def(out_r), mop_preg_use(s0), mop_preg_use(tp), mop_preg_use(fp)));
            if (dp == MREG_NONE) {
                emit_spill_store(out, mf, desc, spill_preg, v_dst, s0, loc);
            }
        } else if (dp != MREG_NONE) {
            emit_spill_reload(out, mf, desc, remat_ok, remat_inst, spill_preg, v_fv, dp, loc);
            emit_spill_reload(out, mf, desc, remat_ok, remat_inst, spill_preg, v_tv, s1, loc);
            PIR_VEC_PUSH(out, minst_make_4(MI_T2_SELECT, ptr_w, loc,
                mop_preg_def(dp), mop_preg_use(s0), mop_preg_use(s1), mop_preg_use(dp)));
        } else {
            t2_emit_branchless_select_spilled(mf, desc, remat_ok, remat_inst, spill_preg,
                                              v_dst, v_tv, v_fv, s0, s1, ptr_w, loc,
                                              out, tmp_slot_io);
        }
        return true;
    }

    if (mf->target->arch == PIR_ARCH_S390X &&
        ins->op == MI_T2_ATOMIC_CAS && ins->op_count == 5u &&
        ins->ops[0].kind == MOP_VREG && ins->ops[1].kind == MOP_VREG &&
        ins->ops[2].kind == MOP_VREG && ins->ops[3].kind == MOP_VREG &&
        ins->ops[4].kind == MOP_VREG) {
        MVReg v_old = ins->ops[0].u.vreg;
        MVReg v_ok  = ins->ops[1].u.vreg;
        MVReg v_ptr = ins->ops[2].u.vreg;
        MVReg v_exp = ins->ops[3].u.vreg;
        MVReg v_des = ins->ops[4].u.vreg;
        if (v_old == v_ok ||
            v_ptr == v_exp || v_ptr == v_des || v_exp == v_des ||
            mf->vregs.data[v_ptr].assigned_preg != MREG_NONE ||
            mf->vregs.data[v_exp].assigned_preg != MREG_NONE ||
            mf->vregs.data[v_des].assigned_preg != MREG_NONE) {
            return false;
        }
        record_callee_saved_use(mf, desc, s0);
        record_callee_saved_use(mf, desc, s1);
        /* Load ptr -> s0 (%r13), des -> s1 (%r12), exp -> %r0 (last, so no frame load
         * can clobber %r0; s390x cs/csg reads %r0 directly via lgr %r0, exp). */
        emit_spill_reload(out, mf, desc, remat_ok, remat_inst, spill_preg, v_ptr, s0, loc);
        emit_spill_reload(out, mf, desc, remat_ok, remat_inst, spill_preg, v_des, s1, loc);
        emit_spill_reload(out, mf, desc, remat_ok, remat_inst, spill_preg, v_exp, S390_R0, loc);
        MPReg dp_old = mf->vregs.data[v_old].assigned_preg;
        MPReg dp_ok  = mf->vregs.data[v_ok].assigned_preg;
        MPReg old_r  = (dp_old != MREG_NONE) ? dp_old : s0;
        MPReg ok_r   = (dp_ok  != MREG_NONE) ? dp_ok  : ((old_r == s0) ? s1 : s0);
        MInst cas = *ins;
        cas.ops[0] = mop_preg_def(old_r);
        cas.ops[1] = mop_preg_def(ok_r);
        cas.ops[2] = mop_preg_use(s0);
        cas.ops[3] = mop_preg_use(S390_R0);
        cas.ops[4] = mop_preg_use(s1);
        PIR_VEC_PUSH(out, cas);
        if (dp_old == MREG_NONE) {
            emit_spill_store(out, mf, desc, spill_preg, v_old, old_r, loc);
        }
        if (dp_ok == MREG_NONE) {
            emit_spill_store(out, mf, desc, spill_preg, v_ok, ok_r, loc);
        }
        return true;
    }

    if ((ins->op == MI_T2_ADD || ins->op == MI_T2_SUB) && ins->aux_id == 6u &&
        ins->op_count == 6u &&
        ins->ops[0].kind == MOP_VREG && ins->ops[1].kind == MOP_VREG &&
        ins->ops[2].kind == MOP_VREG &&
        (ins->ops[3].kind == MOP_VREG || ins->ops[3].kind == MOP_IMM) &&
        ins->ops[4].kind == MOP_VREG) {
        /* 64-bit ADDC64/SUBC64: ops[0]=def_ec(dlo), ops[1]=def(dhi),
         * ops[2]=use(alo), ops[3]=use(blo)|imm, ops[4]=use(ahi), ops[5]=use(bhi)|imm(0). */
        const uint8_t check_idx[5] = { 0u, 2u, 3u, 4u, 5u };
        if (count_distinct_spilled_vregs(mf, ins, check_idx, 5u) <= desc->gp_scratch_count) {
            return false;
        }

        record_callee_saved_use(mf, desc, s1);
        if (*tmp_slot_io == UINT32_MAX) *tmp_slot_io = mfunc_add_slot(mf, 4u, 4u, true);
        uint32_t tmp_slot = *tmp_slot_io;
        bool is_add = (ins->op == MI_T2_ADD);
        MVReg v_dlo = ins->ops[0].u.vreg, v_dhi = ins->ops[1].u.vreg;
        MVReg v_alo = ins->ops[2].u.vreg;
        bool blo_is_reg = (ins->ops[3].kind == MOP_VREG);
        MVReg v_blo = blo_is_reg ? ins->ops[3].u.vreg : MVREG_NONE;
        MVReg v_ahi = ins->ops[4].u.vreg;
        MPReg dp_lo = mf->vregs.data[v_dlo].assigned_preg;
        MPReg dp_hi = mf->vregs.data[v_dhi].assigned_preg;
        MPReg ap_lo = mf->vregs.data[v_alo].assigned_preg;
        MPReg bp_lo = blo_is_reg ? mf->vregs.data[v_blo].assigned_preg : MREG_NONE;
        MPReg al = (ap_lo != MREG_NONE) ? ap_lo : s0;
        if (ap_lo == MREG_NONE) emit_spill_reload(out, mf, desc, remat_ok, remat_inst, spill_preg, v_alo, s0, loc);
        MPReg bl;
        if (!blo_is_reg) {
            bl = s1;
            PIR_VEC_PUSH(out, minst_make_2(MI_T2_LI, 4u, loc, mop_preg_def(s1), ins->ops[3]));
        } else {
            bl = (bp_lo != MREG_NONE) ? bp_lo : ((v_blo == v_alo) ? al : s1);
            if (bp_lo == MREG_NONE && v_blo != v_alo) {
                emit_spill_reload(out, mf, desc, remat_ok, remat_inst, spill_preg, v_blo, s1, loc);
            }
        }
        if (!is_add) {
            PIR_VEC_PUSH(out, minst_make_4(MI_T2_CMP_SET, 4u, loc,
                mop_preg_def(s0), mop_preg_use(al), mop_preg_use(bl), mop_cond(MCOND_CC)));
            PIR_VEC_PUSH(out, minst_make_2(MI_STORE_SLOT, 4u, loc, mop_preg_use(s0), mop_slot(tmp_slot)));
            if (ap_lo == MREG_NONE) {
                emit_spill_reload(out, mf, desc, remat_ok, remat_inst, spill_preg, v_alo, s0, loc);
                al = s0;
                if (v_blo == v_alo) bl = s0;
            }
            MPReg lo_dst = (dp_lo != MREG_NONE) ? dp_lo : s0;
            PIR_VEC_PUSH(out, minst_make_3(MI_T2_SUB, 4u, loc,
                mop_preg_def(lo_dst), mop_preg_use(al), mop_preg_use(bl)));
            if (dp_lo == MREG_NONE) {
                emit_spill_store(out, mf, desc, spill_preg, v_dlo, s0, loc);
            }
        } else {
            MPReg lo_dst = (dp_lo != MREG_NONE) ? dp_lo : s0;
            PIR_VEC_PUSH(out, minst_make_3(MI_T2_ADD, 4u, loc,
                mop_preg_def(lo_dst), mop_preg_use(al), mop_preg_use(bl)));
            if (dp_lo == MREG_NONE) {
                emit_spill_store(out, mf, desc, spill_preg, v_dlo, s0, loc);
            }
            MPReg al2 = (ap_lo != MREG_NONE) ? ap_lo : s1;
            if (ap_lo == MREG_NONE) {
                emit_spill_reload(out, mf, desc, remat_ok, remat_inst, spill_preg, v_alo, s1, loc);
            }
            PIR_VEC_PUSH(out, minst_make_4(MI_T2_CMP_SET, 4u, loc,
                mop_preg_def(s0), mop_preg_use(lo_dst), mop_preg_use(al2), mop_cond(MCOND_CC)));
            PIR_VEC_PUSH(out, minst_make_2(MI_STORE_SLOT, 4u, loc, mop_preg_use(s0), mop_slot(tmp_slot)));
        }
        MPReg ap_hi = mf->vregs.data[v_ahi].assigned_preg;
        MPReg ah = (ap_hi != MREG_NONE) ? ap_hi : s0;
        if (ap_hi == MREG_NONE) emit_spill_reload(out, mf, desc, remat_ok, remat_inst, spill_preg, v_ahi, s0, loc);
        if (ins->ops[5].kind == MOP_VREG) {
            MVReg v_bhi = ins->ops[5].u.vreg;
            MPReg bp_hi = mf->vregs.data[v_bhi].assigned_preg;
            MPReg bh = (bp_hi != MREG_NONE) ? bp_hi : ((v_bhi == v_ahi) ? ah : s1);
            if (bp_hi == MREG_NONE && v_bhi != v_ahi) {
                emit_spill_reload(out, mf, desc, remat_ok, remat_inst, spill_preg, v_bhi, s1, loc);
            }
            PIR_VEC_PUSH(out, minst_make_3(is_add ? MI_T2_ADD : MI_T2_SUB, 4u, loc,
                mop_preg_def(s0), mop_preg_use(ah), mop_preg_use(bh)));
        } else if (ah != s0) {
            PIR_VEC_PUSH(out, minst_make_2(MI_COPY, 4u, loc, mop_preg_def(s0), mop_preg_use(ah)));
        }
        PIR_VEC_PUSH(out, minst_make_2(MI_LOAD_SLOT, 4u, loc, mop_preg_def(s1), mop_slot(tmp_slot)));
        MPReg hi_dst = (dp_hi != MREG_NONE) ? dp_hi : s0;
        PIR_VEC_PUSH(out, minst_make_3(is_add ? MI_T2_ADD : MI_T2_SUB, 4u, loc,
            mop_preg_def(hi_dst), mop_preg_use(s0), mop_preg_use(s1)));
        if (dp_hi == MREG_NONE) {
            emit_spill_store(out, mf, desc, spill_preg, v_dhi, s0, loc);
        }
        return true;
    }

    if (ins->op == MI_T2_BC && (ins->aux_id == 1u || ins->aux_id == 2u) &&
        ins->op_count == 6u &&
        ins->ops[0].kind == MOP_VREG &&
        (ins->ops[1].kind == MOP_VREG || ins->ops[1].kind == MOP_IMM) &&
        ins->ops[4].kind == MOP_VREG &&
        (ins->ops[5].kind == MOP_VREG || ins->ops[5].kind == MOP_IMM)) {
        const uint8_t check_idx[4] = { 0u, 1u, 4u, 5u };
        if (count_distinct_spilled_vregs(mf, ins, check_idx, 4u) <= desc->gp_scratch_count) {
            return false;
        }

        record_callee_saved_use(mf, desc, s1);
        if (*tmp_slot_io == UINT32_MAX) *tmp_slot_io = mfunc_add_slot(mf, 4u, 4u, true);
        uint32_t tmp_slot = *tmp_slot_io;
        MVReg v_alo = ins->ops[0].u.vreg;
        bool blo_is_reg = (ins->ops[1].kind == MOP_VREG);
        MVReg v_blo = blo_is_reg ? ins->ops[1].u.vreg : MVREG_NONE;
        MVReg v_ahi = ins->ops[4].u.vreg;
        bool bhi_is_reg = (ins->ops[5].kind == MOP_VREG);
        MVReg v_bhi = bhi_is_reg ? ins->ops[5].u.vreg : MVREG_NONE;
        MCond cc = ins->ops[2].u.cond;
        MOperand tgt = ins->ops[3];

        MPReg ap_lo = mf->vregs.data[v_alo].assigned_preg;
        MPReg bp_lo = blo_is_reg ? mf->vregs.data[v_blo].assigned_preg : MREG_NONE;
        MPReg al = (ap_lo != MREG_NONE) ? ap_lo : s0;
        if (ap_lo == MREG_NONE) emit_spill_reload(out, mf, desc, remat_ok, remat_inst, spill_preg, v_alo, s0, loc);
        MPReg bl;
        if (!blo_is_reg) {
            bl = s1;
            PIR_VEC_PUSH(out, minst_make_2(MI_T2_LI, 4u, loc, mop_preg_def(s1), ins->ops[1]));
        } else {
            bl = (bp_lo != MREG_NONE) ? bp_lo : ((v_blo == v_alo) ? al : s1);
            if (bp_lo == MREG_NONE && v_blo != v_alo) {
                emit_spill_reload(out, mf, desc, remat_ok, remat_inst, spill_preg, v_blo, s1, loc);
            }
        }

        MCond lo_cc = (cc == MCOND_LT) ? MCOND_CC : (cc == MCOND_GE) ? MCOND_CS : cc;
        PIR_VEC_PUSH(out, minst_make_4(MI_T2_CMP_SET, 4u, loc,
            mop_preg_def(s0), mop_preg_use(al), mop_preg_use(bl), mop_cond(lo_cc)));
        PIR_VEC_PUSH(out, minst_make_2(MI_STORE_SLOT, 4u, loc, mop_preg_use(s0), mop_slot(tmp_slot)));

        MPReg ap_hi = mf->vregs.data[v_ahi].assigned_preg;
        MPReg bp_hi = bhi_is_reg ? mf->vregs.data[v_bhi].assigned_preg : MREG_NONE;
        MPReg ah = (ap_hi != MREG_NONE) ? ap_hi : s0;
        if (ap_hi == MREG_NONE) emit_spill_reload(out, mf, desc, remat_ok, remat_inst, spill_preg, v_ahi, s0, loc);
        MPReg bh;
        if (!bhi_is_reg) {
            bh = s1;
            PIR_VEC_PUSH(out, minst_make_2(MI_T2_LI, 4u, loc, mop_preg_def(s1), ins->ops[5]));
        } else {
            bh = (bp_hi != MREG_NONE) ? bp_hi : ((v_bhi == v_ahi) ? ah : s1);
            if (bp_hi == MREG_NONE && v_bhi != v_ahi) {
                emit_spill_reload(out, mf, desc, remat_ok, remat_inst, spill_preg, v_bhi, s1, loc);
            }
        }

        if (cc == MCOND_EQ || cc == MCOND_NE) {
            PIR_VEC_PUSH(out, minst_make_4(MI_T2_CMP_SET, 4u, loc,
                mop_preg_def(s0), mop_preg_use(ah), mop_preg_use(bh), mop_cond(cc)));
            PIR_VEC_PUSH(out, minst_make_2(MI_LOAD_SLOT, 4u, loc, mop_preg_def(s1), mop_slot(tmp_slot)));
            PIR_VEC_PUSH(out, minst_make_3((cc == MCOND_EQ) ? MI_T2_AND : MI_T2_OR, 4u, loc,
                mop_preg_def(s0), mop_preg_use(s0), mop_preg_use(s1)));
        } else {
            MCond hi_strict = (cc == MCOND_CC || cc == MCOND_LS) ? MCOND_CC
                            : (cc == MCOND_HI || cc == MCOND_CS) ? MCOND_HI
                            : (cc == MCOND_LT) ? MCOND_LT : MCOND_GT;
            PIR_VEC_PUSH(out, minst_make_4(MI_T2_CMP_SET, 4u, loc,
                mop_preg_def(s0), mop_preg_use(ah), mop_preg_use(bh), mop_cond(MCOND_EQ)));
            PIR_VEC_PUSH(out, minst_make_2(MI_LOAD_SLOT, 4u, loc, mop_preg_def(s1), mop_slot(tmp_slot)));
            PIR_VEC_PUSH(out, minst_make_3(MI_T2_AND, 4u, loc,
                mop_preg_def(s0), mop_preg_use(s0), mop_preg_use(s1)));
            PIR_VEC_PUSH(out, minst_make_2(MI_STORE_SLOT, 4u, loc, mop_preg_use(s0), mop_slot(tmp_slot)));
            ah = (ap_hi != MREG_NONE) ? ap_hi : s0;
            if (ap_hi == MREG_NONE) emit_spill_reload(out, mf, desc, remat_ok, remat_inst, spill_preg, v_ahi, s0, loc);
            if (!bhi_is_reg) {
                bh = s1;
                PIR_VEC_PUSH(out, minst_make_2(MI_T2_LI, 4u, loc, mop_preg_def(s1), ins->ops[5]));
            } else {
                bh = (bp_hi != MREG_NONE) ? bp_hi : ((v_bhi == v_ahi) ? ah : s1);
                if (bp_hi == MREG_NONE && v_bhi != v_ahi) {
                    emit_spill_reload(out, mf, desc, remat_ok, remat_inst, spill_preg, v_bhi, s1, loc);
                }
            }
            PIR_VEC_PUSH(out, minst_make_4(MI_T2_CMP_SET, 4u, loc,
                mop_preg_def(s0), mop_preg_use(ah), mop_preg_use(bh), mop_cond(hi_strict)));
            PIR_VEC_PUSH(out, minst_make_2(MI_LOAD_SLOT, 4u, loc, mop_preg_def(s1), mop_slot(tmp_slot)));
            PIR_VEC_PUSH(out, minst_make_3(MI_T2_OR, 4u, loc,
                mop_preg_def(s0), mop_preg_use(s0), mop_preg_use(s1)));
        }
        PIR_VEC_PUSH(out, minst_make_2(MI_T2_BR_NZ, 4u, loc, mop_preg_use(s0), tgt));
        return true;
    }

    return false;
}

static bool t2_ra_is_mod_imm(uint32_t v) {
    if (v <= 0xFFu) return true;
    if ((v & 0xFF00FF00u) == 0u && (v & 0xFFu) == ((v >> 16u) & 0xFFu)) return true;
    if ((v & 0x00FF00FFu) == 0u && ((v >> 8u) & 0xFFu) == ((v >> 24u) & 0xFFu)) return true;
    uint32_t b = v & 0xFFu;
    if (v == (b | (b << 8u) | (b << 16u) | (b << 24u))) return true;
    uint32_t clz = 0u;
    for (uint32_t bit = 31u; bit > 0u; --bit) {
        if ((v & (UINT32_C(1) << bit)) != 0u) break;
        clz++;
    }
    return clz <= 23u && (v & ~(UINT32_C(0xFF000000) >> clz)) == 0u;
}

static bool t2_ra_inst_may_clobber_scratch(const MInst *mi, bool small_gp_frame, bool small_fp_frame) {
    switch ((unsigned)mi->op) {
        case MI_LOAD_SLOT:
        case MI_STORE_SLOT: {
            bool is_fp = (mi->ops[0].kind == MOP_PREG && mi->ops[0].u.preg >= 32u);
            if (!(is_fp ? small_fp_frame : small_gp_frame)) return true;
            if (mi->op_count == 2u) return false;
            if (mi->op_count == 3u && mi->ops[2].kind == MOP_IMM) {
                int64_t off = mi->ops[2].u.imm;
                return !(off >= 0 && off <= (is_fp ? 256 : 1024));
            }
            return true;
        }
        case MI_FRAME_ADDR:
            if (!small_gp_frame) return true;
            if (mi->op_count == 2u) return false;
            return !(mi->op_count == 3u && mi->ops[2].kind == MOP_IMM &&
                     mi->ops[2].u.imm >= 0 && mi->ops[2].u.imm <= 1024);
        case MI_INARG_ADDR:
        case MI_LOAD_INARG:
            return !(small_gp_frame && mi->ops[0].kind == MOP_PREG && mi->ops[0].u.preg < 32u &&
                     mi->ops[1].kind == MOP_IMM && mi->ops[1].u.imm >= 0 && mi->ops[1].u.imm <= 1024);
        case MI_STORE_OUTARG: {
            bool is_fp = (mi->ops[0].kind == MOP_PREG && mi->ops[0].u.preg >= 32u);
            int64_t off = mi->ops[1].u.imm;
            if (is_fp) return !(off >= 0 && off <= 1020 && (off & 3) == 0);
            return !(off >= 0 && off <= 4095);
        }
        case MI_T2_LD:
        case MI_T2_ST:
            return !(mi->ops[2].kind == MOP_IMM && mi->ops[2].u.imm >= -255 && mi->ops[2].u.imm <= 4095);
        case MI_T2_VLD:
        case MI_T2_VST:
            return !(mi->ops[2].kind == MOP_IMM && mi->ops[2].u.imm >= -1020 &&
                     mi->ops[2].u.imm <= 1020 && (mi->ops[2].u.imm & 3) == 0);
        case MI_T2_ADDI: {
            if (mi->aux_id == 1u) return false; /* rsb.w #mod_imm */
            int32_t s32 = (int32_t)mi->ops[2].u.imm;
            if (s32 >= -4095 && s32 <= 4095) return false;
            uint32_t mag = (s32 < 0) ? (uint32_t)(-(int64_t)s32) : (uint32_t)s32;
            return !t2_ra_is_mod_imm(mag);
        }
        case MI_T2_ANDI: {
            uint32_t imm = (uint32_t)mi->ops[2].u.imm;
            if (imm == 0xFFu || imm == 0xFFFFu || t2_ra_is_mod_imm(imm) || t2_ra_is_mod_imm(~imm)) {
                return false;
            }
            if (imm > 0u && imm != 0xFFFFFFFFu && (imm & (imm + 1u)) == 0u) return false;
            return true;
        }
        case MI_T2_ORI: {
            uint32_t imm = (uint32_t)mi->ops[2].u.imm;
            return !(t2_ra_is_mod_imm(imm) || t2_ra_is_mod_imm(~imm));
        }
        case MI_T2_XORI: {
            uint32_t imm = (uint32_t)mi->ops[2].u.imm;
            return !(imm == 0xFFFFFFFFu || t2_ra_is_mod_imm(imm));
        }
        case MI_T2_CMPI_SET:
        case MI_T2_BCI: {
            uint32_t imm = (uint32_t)mi->ops[1].u.imm;
            if (mi->op == MI_T2_CMPI_SET) imm = (uint32_t)mi->ops[2].u.imm;
            return !(t2_ra_is_mod_imm(imm) || (imm != 0u && t2_ra_is_mod_imm(0u - imm)));
        }
        case MI_T2_CMP_SELECT: {
            if (mi->ops[2].kind != MOP_IMM) return false;
            uint32_t imm = (uint32_t)mi->ops[2].u.imm;
            return !(t2_ra_is_mod_imm(imm) || (imm != 0u && t2_ra_is_mod_imm(0u - imm)));
        }
        case MI_T2_TST_BR: {
            if (mi->ops[1].kind != MOP_IMM) return false;
            return !t2_ra_is_mod_imm((uint32_t)mi->ops[1].u.imm);
        }
        case MI_T2_MUL_WIDE:
            return mi->ops[0].kind == MOP_PREG && mi->ops[1].kind == MOP_PREG &&
                   mi->ops[0].u.preg == mi->ops[1].u.preg;
        case MI_T2_BC:
            return mi->aux_id == 2u; /* signed 64-bit sbcs.w r12 clobbers r12 */
        case MI_T2_SYM_ADDR:
            return mi->op_count >= 2u && mi->ops[1].kind == MOP_SYM &&
                   (mi->ops[1].u.sym.is_tls ||
                    mi->ops[1].u.sym.offset < -32768 || mi->ops[1].u.sym.offset > 32767);
        case MI_T2_ADJ_SP:
            return true;
        default:
            return false;
    }
}

static bool minst_invalidates_spill_cache(const MInst *mi, PirArch arch) {
    if (mi->is_call) return true;
    if (mi->op >= MI_VEC_LD && mi->op <= MI_VEC_ABI_COPY) return true;
    switch ((unsigned)mi->op) {
        case MI_A64_BL: case MI_A64_BLR: case MI_A64_TLS_ADDR:
        case MI_A64_MOV_SP: case MI_A64_SWITCH_TBL:
        case MI_A64_ATOMIC_RMW: case MI_A64_ATOMIC_CAS:
        case MI_X64_CALL: case MI_X64_CALL_IND: case MI_X64_TLS_ADDR:
        case MI_X64_MOV_RSP: case MI_X64_SWITCH_TBL:
        case MI_RV32_CALL: case MI_RV32_CALL_IND: case MI_RV32_TLS_ADDR:
        case MI_RV32_ATOMIC_RMW: case MI_RV32_ATOMIC_CAS: case MI_RV32_SWITCH_TBL:
        case MI_T2_CALL: case MI_T2_CALL_IND:
        case MI_T2_ATOMIC_RMW: case MI_T2_ATOMIC_CAS: case MI_T2_SWITCH_TBL:
        case MI_T2_BITOP: case MI_T2_LOAD_IMM_FP:
        case MI_T2_FCVT_I2F: case MI_T2_FCVT_F2I: case MI_T2_PACK_S2:
        case MI_PPC_CALL: case MI_PPC_CALL_IND: case MI_PPC_TLS_ADDR:
        case MI_PPC_ATOMIC_RMW: case MI_PPC_ATOMIC_CAS: case MI_PPC_SWITCH_TBL:
        case MI_PPC_LOAD_IMM_FP:
        case MI_AVR_CALL: case MI_AVR_ICALL:
        case MI_AVR_ATOMIC_RMW: case MI_AVR_ATOMIC_CAS: case MI_AVR_SWITCH_TBL:
        case MI_COPY_OUTARG_MEM: case MI_VA_START:
        case MI_CALL_ADJ_DOWN: case MI_CALL_ADJ_UP:
            return true;
        case MI_RV32_LOAD_IMM_F64:
            return (arch == PIR_ARCH_X86_64 || arch == PIR_ARCH_I386);
        case MI_RV32_FCVT_W_F: case MI_RV32_FCVT_WU_F:
        case MI_RV32_FCVT_F_W: case MI_RV32_FCVT_F_WU:
            return (arch == PIR_ARCH_MIPS32 || arch == PIR_ARCH_MIPS64 ||
                    arch == PIR_ARCH_LOONGARCH64);
        default:
            return false;
    }
}

static bool slot_access_is_direct(const MFunc *mf, const ArchRegDesc *desc,
                                  uint64_t frame_est, bool has_overaligned_slot,
                                  bool is_fp, uint8_t width);

static bool nonspill_slot_op_clobbers_scratches(const MFunc *mf, const ArchRegDesc *desc,
                                                const MInst *mi, uint64_t frame_est,
                                                bool has_overaligned_slot) {
    if (!mf->target) return true;
    PirArch arch = mf->target->arch;
    if (arch == PIR_ARCH_ARM64) {
        if (mi->op == MI_FRAME_ADDR) {
            /* arm64_frame.c always computes MI_FRAME_ADDR using dst itself as scratch. */
            return false;
        }
        if (mi->op == MI_LOAD_SLOT && mi->op_count >= 2u &&
            mi->ops[0].kind == MOP_PREG && mi->ops[0].u.preg < 32u) {
            /* arm64_frame.c uses dst itself as scratch for GP MI_LOAD_SLOT. */
            return false;
        }
        if ((mi->op == MI_LOAD_SLOT || mi->op == MI_STORE_SLOT) &&
            mi->op_count >= 2u && mi->ops[1].kind == MOP_SLOT &&
            mi->ops[1].u.slot_id < mf->slots.len) {
            if (mf->has_alloca_dyn || has_overaligned_slot) return true;
            int64_t extra = (mi->op_count >= 3u && mi->ops[2].kind == MOP_IMM) ? mi->ops[2].u.imm : 0;
            if (extra < 0 || extra > 4095) return true;
            uint64_t total_est = frame_est + (uint64_t)extra;
            /* Unscaled ldur/stur handles [-256, 255] regardless of alignment; reserve
             * 160B headroom for worst-case callee-saved GP (80B) + FP (64B) + alignment. */
            if (!mf->is_variadic && total_est <= 95u) return false;
            bool is_fp = (mi->ops[0].kind == MOP_PREG && mi->ops[0].u.preg >= 32u);
            uint32_t w = (mi->width > 0u) ? (uint32_t)mi->width : 1u;
            uint32_t sl_al = mf->slots.data[mi->ops[1].u.slot_id].align;
            if (w <= 16u && sl_al >= w && (extra % (int64_t)w) == 0 &&
                slot_access_is_direct(mf, desc, total_est, has_overaligned_slot, is_fp, mi->width)) {
                return false;
            }
        }
        return true;
    }
    if (arch == PIR_ARCH_RV64 || arch == PIR_ARCH_RV32 ||
        arch == PIR_ARCH_RV32EC || arch == PIR_ARCH_LOONGARCH64) {
        if (mi->width >= 16u || mi->arr != MARR_NONE) return true;
        if (mf->has_alloca_dyn || mf->is_variadic || has_overaligned_slot) return true;
        int64_t extra = (mi->op_count >= 3u && mi->ops[2].kind == MOP_IMM) ? mi->ops[2].u.imm : 0;
        if (extra < -2048 || extra > 2047) return true;
        uint64_t extra_abs = (extra < 0) ? (uint64_t)(-extra) : (uint64_t)extra;
        bool is_fp = (mi->op != MI_FRAME_ADDR && mi->ops[0].kind == MOP_PREG && mi->ops[0].u.preg >= 32u);
        uint8_t check_w = (mi->op == MI_FRAME_ADDR) ? 4u : mi->width;
        return !slot_access_is_direct(mf, desc, frame_est + extra_abs, has_overaligned_slot,
                                      is_fp, check_w);
    }
    return true;
}

static bool minst_clobbers_scratches(const MFunc *mf, const ArchRegDesc *desc,
                                     const MInst *mi, const PirTargetSpec *target,
                                     uint64_t frame_est, bool has_overaligned_slot,
                                     bool t2_small_gp_frame, bool t2_small_fp_frame) {
    PirArch arch = target->arch;
    if (arch == PIR_ARCH_X86_64 || arch == PIR_ARCH_I386 || arch == PIR_ARCH_I8086) return false;
    if (arch == PIR_ARCH_THUMB2) {
        return t2_ra_inst_may_clobber_scratch(mi, t2_small_gp_frame, t2_small_fp_frame);
    }
    switch ((unsigned)mi->op) {
        case MI_LOAD_SLOT: case MI_STORE_SLOT: case MI_FRAME_ADDR:
            return nonspill_slot_op_clobbers_scratches(mf, desc, mi, frame_est, has_overaligned_slot);
        case MI_LOAD_INARG: case MI_INARG_ADDR: case MI_STORE_OUTARG:
        case MI_RV32_LOAD_IMM_F64: case MI_RV32_SYM_ADDR:
        case MI_T2_LD: case MI_T2_ST: case MI_T2_LD_IDX: case MI_T2_ST_IDX:
        case MI_T2_VLD: case MI_T2_VST:
        case MI_T2_ADDI: case MI_T2_ANDI: case MI_T2_ORI: case MI_T2_XORI:
        case MI_T2_CMPI_SET: case MI_T2_CMP_SELECT: case MI_T2_MUL_WIDE:
        case MI_T2_SYM_ADDR: case MI_T2_BC: case MI_T2_BCI: case MI_T2_TST_BR:
        case MI_T2_ADJ_SP:
        case MI_AVR_LD: case MI_AVR_ST: case MI_AVR_LD_IDX: case MI_AVR_ST_IDX:
        case MI_AVR_LI: case MI_AVR_SYM_ADDR: case MI_AVR_BITOP:
        case MI_AVR_ADDI: case MI_AVR_SUB: case MI_AVR_MUL: case MI_AVR_MUL_WIDE: case MI_AVR_UDIV:
        case MI_AVR_ANDI: case MI_AVR_ORI: case MI_AVR_XORI:
        case MI_AVR_SHL: case MI_AVR_SHR: case MI_AVR_SAR: case MI_AVR_SHRI: case MI_AVR_SARI:
        case MI_AVR_CMP_SET: case MI_AVR_BR_CMP: case MI_AVR_ADJ_SP:
            return true;
        case MI_T2_MUL:
        case MI_T2_MLA:
            return arch == PIR_ARCH_ARM32 && mi->aux_id != 1u && !pir_arm_has_sxt_uxt(target) &&
                   mi->op_count >= 3u && mi->ops[0].kind == MOP_PREG &&
                   mi->ops[1].kind == MOP_PREG && mi->ops[2].kind == MOP_PREG &&
                   mi->ops[0].u.preg == mi->ops[1].u.preg &&
                   mi->ops[0].u.preg == mi->ops[2].u.preg;
        case MI_T2_BITOP:
            return arch == PIR_ARCH_ARM32 && mi->aux_id == 1u && !pir_arm_has_rbit(target);
        default:
            return false;
    }
}

static bool spill_cache_regs_overlap(FpAliasMode mode, MPReg a, MPReg b) {
    if (a == b) return true;
    if (a >= 32u && b >= 32u) {
        if (mode == FP_ALIAS_EVEN_PAIR) return (a & ~1u) == (b & ~1u);
        if (mode == FP_ALIAS_LOW16)     return (a & 15u) == (b & 15u);
    }
    return false;
}

static bool slot_access_is_direct(const MFunc *mf, const ArchRegDesc *desc,
                                  uint64_t frame_est, bool has_overaligned_slot,
                                  bool is_fp, uint8_t width) {
    uint32_t lim = is_fp ? desc->direct_fp_slot_disp_max : desc->direct_slot_disp_max;
    if (lim == UINT32_MAX) return true;
    if (lim == 0u) return false;
    if ((desc->slot_direct_flags & SLOT_DIR_NO_DYN_OVERALIGN) != 0u &&
        (mf->has_alloca_dyn || has_overaligned_slot)) {
        return false;
    }
    if ((desc->slot_direct_flags & SLOT_DIR_NO_FP_VEC16) != 0u && is_fp && width == 16u) {
        return false;
    }
    if ((desc->slot_direct_flags & SLOT_DIR_NO_DYN_VA_255) != 0u &&
        !is_fp && (mf->has_alloca_dyn || mf->is_variadic)) {
        lim = 255u;
    }
    if (width < 4u && desc->direct_subword_disp_max != 0u) {
        if ((desc->slot_direct_flags & SLOT_DIR_XTENSA_SUBW) != 0u) {
            lim = (width == 2u) ? desc->direct_subword_disp_max : 200u;
        } else if (!is_fp || (desc->slot_direct_flags & SLOT_DIR_NO_DYN_OVERALIGN) != 0u) {
            if (lim > desc->direct_subword_disp_max) lim = desc->direct_subword_disp_max;
        }
    }
    return frame_est <= (uint64_t)lim;
}

/* =========================================================================
 * Post-Allocation Loop-Boundary Spill Promotion (RO & RW Live-Range Split)
 * =========================================================================
 * Promotes spilled, non-rematerializable vregs across clean single-entry
 * natural loops L into a physical register p that is completely free across L
 * and at any required boundary (preheader exit for live-in values, dedicated
 * exit block entries for modified live-out values). */

typedef struct {
    MVReg vreg;
    MPReg preg;
} LoopPromoEntry;

typedef struct {
    LoopPromoEntry *blk_entries;
    uint32_t       *blk_off;      /* [nb + 1] CSR offsets into blk_entries */
    LoopPromoEntry *pre_entries;
    uint32_t       *pre_off;      /* [nb + 1] CSR offsets into pre_entries */
    LoopPromoEntry *exit_entries;
    uint32_t       *exit_off;     /* [nb + 1] CSR offsets into exit_entries */
    uint32_t        total_promos;
} LoopPromoPlan;

static void loop_promo_free(LoopPromoPlan *promo) {
    if (!promo) return;
    free(promo->blk_entries);
    free(promo->blk_off);
    free(promo->pre_entries);
    free(promo->pre_off);
    free(promo->exit_entries);
    free(promo->exit_off);
    memset(promo, 0, sizeof(*promo));
}

typedef struct {
    uint32_t     hdr;
    uint32_t     prehdr;          /* MBLOCK_NONE if no unique clean preheader */
    uint32_t    *blks;
    uint32_t     nblks;
    uint32_t    *exits;           /* Distinct outside successor blocks */
    uint32_t     nexits;
    bool         has_ded_exits;   /* Every exit e != 0 has all reachable preds in L */
    bool         has_call;
    bool         has_unwind_call;
    LiveInterval loop_iv;
} PromoLoop;

typedef struct {
    uint32_t loop_idx;
    uint32_t hdr;
    MVReg    vreg;
    uint64_t net_gain;
    uint64_t uses_w;
    uint64_t bound_w;
    uint32_t raw_uses;
    bool     is_rw;
    bool     need_pre_reload;
} PromoCand;

typedef struct {
    uint32_t loop_idx;
    MVReg    vreg;
    MPReg    preg;
    bool     is_rw;
    bool     need_pre_reload;
} AcceptedPromo;

static int cmp_promo_cand(const void *pa, const void *pb) {
    const PromoCand *a = (const PromoCand *)pa;
    const PromoCand *b = (const PromoCand *)pb;
    if (a->net_gain > b->net_gain) return -1;
    if (a->net_gain < b->net_gain) return 1;
    if (a->uses_w > b->uses_w)     return -1;
    if (a->uses_w < b->uses_w)     return 1;
    if (a->raw_uses > b->raw_uses) return -1;
    if (a->raw_uses < b->raw_uses) return 1;
    if (a->vreg < b->vreg)         return -1;
    if (a->vreg > b->vreg)         return 1;
    if (a->hdr < b->hdr)           return -1;
    if (a->hdr > b->hdr)           return 1;
    return 0;
}

static bool preheader_is_clean(const MFunc *mf, uint32_t prehdr, uint32_t hdr) {
    const MBlock *pblk = &mf->blocks.data[prehdr];
    if (pblk->succs.len != 1u || pblk->succs.data[0] != hdr) return false;
    uint32_t ins_idx = pblk->insts.len;
    if (pblk->insts.len > 0u &&
        mopcode_is_uncond_jmp(pblk->insts.data[pblk->insts.len - 1u].op)) {
        const MInst *last = &pblk->insts.data[pblk->insts.len - 1u];
        if (last->op_count < 1u || last->ops[0].kind != MOP_BLOCK ||
            last->ops[0].u.block_id != hdr) {
            return false;
        }
        ins_idx = pblk->insts.len - 1u;
    } else if (hdr != prehdr + 1u) {
        return false;
    }
    for (uint32_t j = 0u; j < ins_idx; ++j) {
        const MInst *ins = &pblk->insts.data[j];
        if (mopcode_is_uncond_term(ins->op)) return false;
        if (ins->op == MI_PCOPY) continue;
        for (uint8_t k = 0u; k < ins->op_count; ++k) {
            if (ins->ops[k].kind == MOP_BLOCK || ins->ops[k].kind == MOP_JTABLE) {
                return false;
            }
        }
    }
    return true;
}

static void run_loop_spill_promotion(MFunc *mf, const ArchRegDesc *desc,
                                     const uint32_t *blk_weight,
                                     const uint8_t *remat_ok,
                                     const uint8_t *no_rw_promo,
                                     const MPReg *spill_preg,
                                     const LiveInterval *v_ivs,
                                     const LiveInterval *fixed_ivs,
                                     LoopPromoPlan *promo) {
    memset(promo, 0, sizeof(*promo));
    uint32_t nb = mf->blocks.len;
    uint32_t nv = mf->vregs.len;
    if (nb < 2u || nv == 0u || mf->has_alloca_dyn || mf->has_returns_twice_call ||
        (mf->pir_fn && (mf->pir_fn->attrs & PIR_FATTR_RETURNS_TWICE) != 0u)) {
        return;
    }

    bool any_loop_bw = false;
    for (uint32_t b = 0u; b < nb; ++b) {
        if (blk_weight[b] > 1u) { any_loop_bw = true; break; }
    }
    if (!any_loop_bw) return;

    uint8_t *is_cand = (uint8_t *)calloc((size_t)nv, sizeof(uint8_t));
    if (!is_cand) abort();
    uint32_t ncand_v = 0u;
    for (uint32_t v = 0u; v < nv; ++v) {
        const MVRegInfo *vi = &mf->vregs.data[v];
        if (vi->assigned_preg != MREG_NONE || vi->fixed_preg != MREG_NONE) continue;
        if (v_ivs[v].len == 0u) continue;
        if (is_rv64_rvv_m2_vreg(mf, vi->rclass, vi->byte_size)) continue;
        if (remat_ok[v]) {
            /* Also allow read-only cost-2 remat constants (e.g. 2-insn RV lui+addiw / lla)
             * to be hoisted into free loop registers by loop spill promotion! */
            if (!desc->preserve_hoisted_cost2_remat || v_ivs[v].remat_cost == 1u) continue;
        } else if (vi->spill_slot < 0 && !(spill_preg && spill_preg[v] != MREG_NONE)) {
            continue;
        }
        uint32_t plen = (vi->rclass == MREG_CLASS_GP) ? desc->gp_pool_len : desc->fp_pool_len;
        if (plen == 0u) continue;
        is_cand[v] = 1u;
        ncand_v++;
    }
    if (ncand_v == 0u) {
        free(is_cand);
        return;
    }

    /* 1. Recompute exact per-block instruction position spans matching compute_intervals. */
    uint32_t *blk_start = (uint32_t *)malloc((size_t)nb * sizeof(uint32_t));
    uint32_t *blk_end   = (uint32_t *)malloc((size_t)nb * sizeof(uint32_t));
    uint8_t  *reach     = (uint8_t *)calloc((size_t)nb, sizeof(uint8_t));
    uint32_t *tin       = (uint32_t *)calloc((size_t)nb, sizeof(uint32_t));
    uint32_t *tout      = (uint32_t *)calloc((size_t)nb, sizeof(uint32_t));
    uint32_t *dfs_blk   = (uint32_t *)malloc((size_t)nb * sizeof(uint32_t));
    uint32_t *dfs_si    = (uint32_t *)malloc((size_t)nb * sizeof(uint32_t));
    if (!blk_start || !blk_end || !reach || !tin || !tout || !dfs_blk || !dfs_si) abort();

    uint32_t cur_pos = 2u;
    for (uint32_t b = 0u; b < nb; ++b) {
        blk_start[b] = cur_pos;
        cur_pos += 2u + mf->blocks.data[b].insts.len * 2u;
        blk_end[b] = cur_pos;
    }

    /* Iterative DFS from block 0 for reachability and exact DFS-ancestor backedge filter. */
    uint32_t timer  = 0u;
    uint32_t dfs_sp = 0u;
    reach[0]        = 1u;
    tin[0]          = ++timer;
    dfs_blk[dfs_sp] = 0u;
    dfs_si[dfs_sp]  = 0u;
    dfs_sp++;
    while (dfs_sp > 0u) {
        uint32_t cur = dfs_blk[dfs_sp - 1u];
        const MBlock *cblk = &mf->blocks.data[cur];
        if (dfs_si[dfs_sp - 1u] < cblk->succs.len) {
            uint32_t s = cblk->succs.data[dfs_si[dfs_sp - 1u]++];
            if (s < nb && !reach[s]) {
                reach[s]        = 1u;
                tin[s]          = ++timer;
                dfs_blk[dfs_sp] = s;
                dfs_si[dfs_sp]  = 0u;
                dfs_sp++;
            }
        } else {
            tout[cur] = timer;
            dfs_sp--;
        }
    }
    free(dfs_si);

    /* 2. Exact single-entry natural loop + preheader + dedicated-exit discovery. */
    enum { MAX_PROMO_LOOPS = 256 };
    PromoLoop *loops     = (PromoLoop *)calloc((size_t)MAX_PROMO_LOOPS, sizeof(PromoLoop));
    uint8_t   *in_loop   = (uint8_t *)malloc((size_t)nb * sizeof(uint8_t));
    uint8_t   *tmp_loop  = (uint8_t *)malloc((size_t)nb * sizeof(uint8_t));
    uint8_t   *exit_mark = (uint8_t *)malloc((size_t)nb * sizeof(uint8_t));
    uint32_t  *bstack    = dfs_blk; /* Reuse dfs_blk buffer as backward DFS stack */
    if (!loops || !in_loop || !tmp_loop || !exit_mark) abort();

    uint32_t nloops = 0u;
    for (uint32_t h = 1u; h < nb && nloops < (uint32_t)MAX_PROMO_LOOPS; ++h) {
        if (!reach[h]) continue;
        const MBlock *hblk = &mf->blocks.data[h];
        if (hblk->preds.len < 2u) continue;

        bool has_dfs_back = false;
        for (uint32_t pi_h = 0u; pi_h < hblk->preds.len; ++pi_h) {
            uint32_t bp = hblk->preds.data[pi_h];
            if (bp < nb && reach[bp] && tin[h] <= tin[bp] && tout[bp] <= tout[h]) {
                has_dfs_back = true;
                break;
            }
        }
        if (!has_dfs_back) continue;

        memset(in_loop, 0, nb);
        bool has_valid = false;
        for (uint32_t pi_h = 0u; pi_h < hblk->preds.len; ++pi_h) {
            uint32_t bp = hblk->preds.data[pi_h];
            if (bp >= nb || !reach[bp] || !(tin[h] <= tin[bp] && tout[bp] <= tout[h])) continue;
            memset(tmp_loop, 0, nb);
            tmp_loop[h] = 1u;
            uint32_t sp = 0u;
            if (!tmp_loop[bp]) {
                tmp_loop[bp] = 1u;
                bstack[sp++] = bp;
            }
            bool bad = false;
            while (sp > 0u) {
                uint32_t cur = bstack[--sp];
                const MBlock *cblk = &mf->blocks.data[cur];
                for (uint32_t pi = 0u; pi < cblk->preds.len; ++pi) {
                    uint32_t pr = cblk->preds.data[pi];
                    if (pr >= nb || !reach[pr]) continue;
                    if (!tmp_loop[pr]) {
                        if (pr == 0u) { bad = true; break; }
                        tmp_loop[pr] = 1u;
                        bstack[sp++] = pr;
                    }
                }
                if (bad) break;
            }
            if (!bad) {
                has_valid = true;
                for (uint32_t k = 0u; k < nb; ++k) {
                    if (tmp_loop[k]) in_loop[k] = 1u;
                }
            }
        }
        if (!has_valid) continue;

        /* Verify strict single-entry property for all non-header blocks in L. */
        bool single_entry = true;
        uint32_t lcnt = 0u;
        for (uint32_t k = 0u; k < nb; ++k) {
            if (!in_loop[k]) continue;
            lcnt++;
            if (k == h) continue;
            const MBlock *kblk = &mf->blocks.data[k];
            for (uint32_t pi = 0u; pi < kblk->preds.len; ++pi) {
                uint32_t pr = kblk->preds.data[pi];
                if (pr >= nb || !in_loop[pr]) { single_entry = false; break; }
            }
            if (!single_entry) break;
        }
        if (!single_entry || lcnt == 0u) continue;

        /* Check for a unique reachable outside predecessor P that cleanly enters h. */
        uint32_t prehdr = MBLOCK_NONE;
        bool pre_ok = true;
        for (uint32_t pi_h = 0u; pi_h < hblk->preds.len; ++pi_h) {
            uint32_t pr = hblk->preds.data[pi_h];
            if (pr >= nb) { pre_ok = false; break; }
            if (in_loop[pr]) continue;
            if (!reach[pr]) { pre_ok = false; break; }
            if (prehdr == MBLOCK_NONE) prehdr = pr;
            else if (prehdr != pr) { pre_ok = false; break; }
        }
        if (!pre_ok || prehdr == h ||
            (prehdr != MBLOCK_NONE && !preheader_is_clean(mf, prehdr, h))) {
            prehdr = MBLOCK_NONE;
        }

        /* Collect all distinct outside successor blocks and verify dedicated-exit property. */
        memset(exit_mark, 0, nb);
        uint32_t nexits = 0u;
        bool ded_exits = true;
        for (uint32_t k = 0u; k < nb; ++k) {
            if (!in_loop[k]) continue;
            const MBlock *kblk = &mf->blocks.data[k];
            for (uint32_t si = 0u; si < kblk->succs.len; ++si) {
                uint32_t sb = kblk->succs.data[si];
                if (sb >= nb) { ded_exits = false; continue; }
                if (in_loop[sb] || exit_mark[sb]) continue;
                exit_mark[sb] = 1u;
                nexits++;
                if (sb == 0u) {
                    ded_exits = false;
                } else {
                    const MBlock *eblk = &mf->blocks.data[sb];
                    for (uint32_t epi = 0u; epi < eblk->preds.len; ++epi) {
                        uint32_t epr = eblk->preds.data[epi];
                        if (epr >= nb || (reach[epr] && !in_loop[epr])) {
                            ded_exits = false;
                            break;
                        }
                    }
                }
            }
        }

        PromoLoop *L = &loops[nloops++];
        L->hdr           = h;
        L->prehdr        = prehdr;
        L->has_ded_exits = ded_exits;
        L->blks          = (uint32_t *)malloc((size_t)lcnt * sizeof(uint32_t));
        if (!L->blks) abort();
        uint32_t bi = 0u;
        for (uint32_t k = 0u; k < nb; ++k) {
            if (!in_loop[k]) continue;
            L->blks[bi++] = k;
            iv_add_range(&L->loop_iv, blk_start[k], blk_end[k]);
        }
        L->nblks = bi;
        if (nexits > 0u) {
            L->exits = (uint32_t *)malloc((size_t)nexits * sizeof(uint32_t));
            if (!L->exits) abort();
            uint32_t ei = 0u;
            for (uint32_t k = 0u; k < nb; ++k) {
                if (exit_mark[k]) L->exits[ei++] = k;
            }
            L->nexits = ei;
        }
    }

    free(exit_mark);
    free(in_loop);
    free(tmp_loop);
    free(reach);
    free(tin);
    free(tout);
    free(dfs_blk);

    if (nloops == 0u) {
        free(loops);
        free(blk_start);
        free(blk_end);
        free(is_cand);
        return;
    }

    /* 3. Collect RO & RW spilled candidates across each loop in O(insts in loop). */
    uint8_t  *v_state  = (uint8_t *)calloc((size_t)nv, sizeof(uint8_t));
    uint64_t *v_op_w   = (uint64_t *)calloc((size_t)nv, sizeof(uint64_t));
    uint32_t *v_op_cnt = (uint32_t *)calloc((size_t)nv, sizeof(uint32_t));
    uint32_t *touched  = (uint32_t *)malloc((size_t)nv * sizeof(uint32_t));
    if (!v_state || !v_op_w || !v_op_cnt || !touched) abort();

    PromoCand *cands     = NULL;
    uint32_t   ncands    = 0u;
    uint32_t   cands_cap = 0u;

    for (uint32_t li = 0u; li < nloops; ++li) {
        PromoLoop *L = &loops[li];
        uint32_t ntouched = 0u;
        for (uint32_t bi = 0u; bi < L->nblks; ++bi) {
            uint32_t b = L->blks[bi];
            const MBlock *blk = &mf->blocks.data[b];
            uint64_t bw = (uint64_t)blk_weight[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                const MInst *ins = &blk->insts.data[j];
                if (ins->is_call) {
                    L->has_call = true;
                    if (is_cold_split_unsafe_call(ins)) L->has_unwind_call = true;
                }
                if (ins->op == MI_PCOPY) {
                    const MPCopyBundle *pc = &mf->pcopies.data[ins->aux_id];
                    for (uint32_t k = 0u; k < pc->count; ++k) {
                        MVReg dv = pc->entries[k].dst;
                        if (dv < nv && is_cand[dv]) {
                            if (v_state[dv] == 0u) touched[ntouched++] = dv;
                            v_state[dv] |= 2u;
                            v_op_cnt[dv]++;
                            v_op_w[dv] += bw;
                        }
                        if (!pc->entries[k].src_is_imm) {
                            MVReg sv = pc->entries[k].src;
                            if (sv < nv && is_cand[sv]) {
                                if (v_state[sv] == 0u) touched[ntouched++] = sv;
                                v_state[sv] |= 1u;
                                v_op_cnt[sv]++;
                                v_op_w[sv] += bw;
                            }
                        }
                    }
                    continue;
                }
                for (uint8_t k = 0u; k < ins->op_count; ++k) {
                    if (ins->ops[k].kind != MOP_VREG) continue;
                    MVReg v = ins->ops[k].u.vreg;
                    if (v >= nv || !is_cand[v]) continue;
                    if (ins->ops[k].is_def) {
                        if (v_state[v] == 0u) touched[ntouched++] = v;
                        v_state[v] |= 2u;
                        v_op_cnt[v]++;
                        v_op_w[v] += bw;
                    }
                    if (ins->ops[k].is_use) {
                        if (v_state[v] == 0u) touched[ntouched++] = v;
                        v_state[v] |= 1u;
                        v_op_cnt[v]++;
                        v_op_w[v] += bw;
                    }
                }
            }
        }
        for (uint32_t ti = 0u; ti < ntouched; ++ti) {
            uint32_t v = touched[ti];
            bool is_rw = ((v_state[v] & 2u) != 0u);
            uint64_t in_w = v_op_w[v];
            uint32_t raw_ops = v_op_cnt[v];
            bool ok_cand = false;
            bool need_pre = false;
            uint64_t bound_w = 0u;
            uint64_t gain = 0u;

            if (!is_rw) {
                if (raw_ops > 0u && L->prehdr != MBLOCK_NONE) {
                    need_pre = true;
                    bound_w  = (uint64_t)blk_weight[L->prehdr];
                    if (remat_ok[v]) {
                        if (in_w > bound_w) {
                            gain    = in_w - bound_w;
                            ok_cand = true;
                        }
                    } else {
                        gain    = (in_w > bound_w) ? (in_w - bound_w) : UINT64_C(1);
                        ok_cand = true;
                    }
                }
            } else if (!remat_ok[v] && !(no_rw_promo && no_rw_promo[v]) &&
                       raw_ops > 0u && !L->has_unwind_call) {
                bool live_in_hdr = iv_covers_pos(&v_ivs[v], blk_start[L->hdr]);
                if (!live_in_hdr || L->prehdr != MBLOCK_NONE) {
                    bool any_live_exit = false;
                    uint64_t exit_w_sum = 0u;
                    for (uint32_t ei = 0u; ei < L->nexits; ++ei) {
                        uint32_t eb = L->exits[ei];
                        if (iv_covers_pos(&v_ivs[v], blk_start[eb])) {
                            any_live_exit = true;
                            exit_w_sum += (uint64_t)blk_weight[eb];
                        }
                    }
                    if (!any_live_exit || L->has_ded_exits) {
                        need_pre = live_in_hdr;
                        bound_w  = (live_in_hdr ? (uint64_t)blk_weight[L->prehdr] : UINT64_C(0)) + exit_w_sum;
                        if (in_w > bound_w) {
                            gain    = in_w - bound_w;
                            ok_cand = true;
                        }
                    }
                }
            }

            if (ok_cand) {
                if (ncands == cands_cap) {
                    uint32_t ncap = cands_cap ? cands_cap * 2u : 32u;
                    cands = (PromoCand *)realloc(cands, (size_t)ncap * sizeof(PromoCand));
                    if (!cands) abort();
                    cands_cap = ncap;
                }
                cands[ncands].loop_idx        = li;
                cands[ncands].hdr             = L->hdr;
                cands[ncands].vreg            = v;
                cands[ncands].net_gain        = gain;
                cands[ncands].uses_w          = in_w;
                cands[ncands].bound_w         = bound_w;
                cands[ncands].raw_uses        = raw_ops;
                cands[ncands].is_rw           = is_rw;
                cands[ncands].need_pre_reload = need_pre;
                ncands++;
            }
            v_state[v]  = 0u;
            v_op_w[v]   = 0u;
            v_op_cnt[v] = 0u;
        }
    }
    free(v_state);
    free(v_op_w);
    free(v_op_cnt);
    free(touched);
    free(is_cand);

    if (ncands == 0u) {
        for (uint32_t li = 0u; li < nloops; ++li) {
            free(loops[li].blks);
            free(loops[li].exits);
            free(loops[li].loop_iv.ranges);
        }
        free(loops);
        free(blk_start);
        free(blk_end);
        free(cands);
        return;
    }

    if (ncands > 1u) {
        qsort(cands, ncands, sizeof(PromoCand), cmp_promo_cand);
    }

    /* 4. Build per-preg occupancy index and greedily promote highest-gain candidates. */
    RegList alloc_reg_lists[64];
    LiveInterval promo_claimed_iv[64];
    memset(alloc_reg_lists, 0, sizeof(alloc_reg_lists));
    memset(promo_claimed_iv, 0, sizeof(promo_claimed_iv));

    uint64_t used_preg_mask = 0u;
    for (uint32_t u = 0u; u < nv; ++u) {
        MPReg ap = mf->vregs.data[u].assigned_preg;
        if (ap < 64u) {
            used_preg_mask |= REG_BIT(ap);
            if (v_ivs[u].len > 0u) {
                reg_list_insert(&alloc_reg_lists[ap], iv_start(&v_ivs[u]), iv_end(&v_ivs[u]), u);
            }
            if (is_rv64_rvv_m2_vreg(mf, mf->vregs.data[u].rclass, mf->vregs.data[u].byte_size) &&
                ap + 1u < 64u) {
                used_preg_mask |= REG_BIT(ap + 1u);
                if (v_ivs[u].len > 0u) {
                    reg_list_insert(&alloc_reg_lists[ap + 1u], iv_start(&v_ivs[u]), iv_end(&v_ivs[u]), u);
                }
            }
        }
    }
    for (uint32_t r = 0u; r < 64u; ++r) {
        if (fixed_ivs[r].len > 0u) used_preg_mask |= REG_BIT(r);
        if (is_callee_saved_gp(desc, (MPReg)r) &&
            (mf->used_callee_gp_mask & (1u << mreg_num((MPReg)r))) != 0u) {
            used_preg_mask |= REG_BIT(r);
        } else if (is_callee_saved_fp(desc, (MPReg)r) &&
                   (mf->used_callee_fp_mask & (1u << callee_fp_bit_num(mf, (MPReg)r))) != 0u) {
            used_preg_mask |= REG_BIT(r);
        }
    }

    AcceptedPromo *acc     = NULL;
    uint32_t       nacc    = 0u;
    uint32_t       acc_cap = 0u;
    uint32_t      *v_acc_head = (uint32_t *)malloc((size_t)nv * sizeof(uint32_t));
    uint32_t      *acc_next   = NULL;
    if (!v_acc_head) abort();
    for (uint32_t v = 0u; v < nv; ++v) v_acc_head[v] = UINT32_MAX;

    bool t2_packed_f32 = (desc->fp_pool == T2_FP_REGS_F32);

    for (uint32_t ci = 0u; ci < ncands; ++ci) {
        const PromoCand *c = &cands[ci];
        const PromoLoop *L = &loops[c->loop_idx];
        MVReg v = c->vreg;
        const MVRegInfo *vi = &mf->vregs.data[v];
        MRegClass rc = vi->rclass;

        /* Skip if v is already promoted in any loop overlapping L (e.g. an enclosing loop). */
        bool already_covered = false;
        for (uint32_t ai = v_acc_head[v]; ai != UINT32_MAX; ai = acc_next[ai]) {
            if (iv_intersects_fast(&L->loop_iv, &loops[acc[ai].loop_idx].loop_iv)) {
                already_covered = true;
                break;
            }
        }
        if (already_covered) continue;

        const MPReg *pool     = (rc == MREG_CLASS_GP) ? desc->gp_pool : desc->fp_pool;
        uint32_t     pool_len = (rc == MREG_CLASS_GP) ? desc->gp_pool_len : desc->fp_pool_len;
        if (pool_len > 64u) pool_len = 64u;

        bool wide_cs_fp_clob = (rc == MREG_CLASS_FP &&
                                desc->callee_saved_fp_mask != 0u &&
                                vi->byte_size > desc->cs_fp_max_preserved_bytes &&
                                L->has_call);
        bool allow_new_cs = (c->net_gain >= UINT64_C(8) &&
                             (c->uses_w >= c->bound_w * UINT64_C(2) ||
                              c->raw_uses >= 2u));

        uint32_t loop_s = iv_start(&L->loop_iv);
        uint32_t loop_e = iv_end(&L->loop_iv);
        LiveRange pre_rng = { 0u, 0u };
        LiveInterval pre_iv;
        memset(&pre_iv, 0, sizeof(pre_iv));
        if (c->need_pre_reload) {
            pre_rng.start = blk_end[L->prehdr] - 1u;
            pre_rng.end   = blk_end[L->prehdr];
            pre_iv.ranges = &pre_rng;
            pre_iv.len    = 1u;
        }

        MPReg chosen = MREG_NONE;
        uint32_t npasses = allow_new_cs ? 2u : 1u;
        for (uint32_t pass = 0u; pass < npasses && chosen == MREG_NONE; ++pass) {
            for (uint32_t pi = 0u; pi < pool_len; ++pi) {
                MPReg p = pool[pi];
                if (p >= 64u) continue;
                bool is_tier0 = !is_callee_saved_rc(desc, rc, p) ||
                                ((used_preg_mask & REG_BIT(p)) != 0u);
                if ((pass == 0u) != is_tier0) continue;
                if (wide_cs_fp_clob && is_callee_saved_fp(desc, p)) continue;
                if (iv_intersects_fast(&L->loop_iv, &fixed_ivs[p])) continue;
                if (c->need_pre_reload && iv_intersects_fast(&pre_iv, &fixed_ivs[p])) continue;
                if (rc == MREG_CLASS_FP && desc->fp_alias_mode == FP_ALIAS_EVEN_PAIR &&
                    (p ^ 1u) < 64u &&
                    (iv_intersects_fast(&L->loop_iv, &fixed_ivs[p ^ 1u]) ||
                     (c->need_pre_reload && iv_intersects_fast(&pre_iv, &fixed_ivs[p ^ 1u])))) {
                    continue;
                }
                if (rc == MREG_CLASS_FP && desc->fp_alias_mode == FP_ALIAS_LOW16 &&
                    !t2_packed_f32 && p >= 32u && p < 48u &&
                    (iv_intersects_fast(&L->loop_iv, &fixed_ivs[p + 16u]) ||
                     (c->need_pre_reload && iv_intersects_fast(&pre_iv, &fixed_ivs[p + 16u])))) {
                    continue;
                }
                if (reg_list_clashes_except(&alloc_reg_lists[p], v_ivs, &L->loop_iv,
                                            loop_s, loop_e, UINT32_MAX, NULL, NULL)) {
                    continue;
                }
                if (c->need_pre_reload &&
                    reg_list_clashes_except(&alloc_reg_lists[p], v_ivs, &pre_iv,
                                            pre_rng.start, pre_rng.end, UINT32_MAX, NULL, NULL)) {
                    continue;
                }
                if (iv_intersects_fast(&L->loop_iv, &promo_claimed_iv[p])) continue;
                if (c->need_pre_reload && iv_intersects_fast(&pre_iv, &promo_claimed_iv[p])) continue;

                bool exit_clash = false;
                if (c->is_rw && L->nexits > 0u) {
                    for (uint32_t ei = 0u; ei < L->nexits; ++ei) {
                        uint32_t eb = L->exits[ei];
                        if (!iv_covers_pos(&v_ivs[v], blk_start[eb])) continue;
                        LiveRange ex_rng;
                        ex_rng.start = blk_start[eb];
                        ex_rng.end   = blk_start[eb] + 1u;
                        LiveInterval ex_iv;
                        memset(&ex_iv, 0, sizeof(ex_iv));
                        ex_iv.ranges = &ex_rng;
                        ex_iv.len    = 1u;
                        if (iv_intersects_fast(&ex_iv, &fixed_ivs[p]) ||
                            (rc == MREG_CLASS_FP && desc->fp_alias_mode == FP_ALIAS_EVEN_PAIR &&
                             (p ^ 1u) < 64u && iv_intersects_fast(&ex_iv, &fixed_ivs[p ^ 1u])) ||
                            (rc == MREG_CLASS_FP && desc->fp_alias_mode == FP_ALIAS_LOW16 &&
                             !t2_packed_f32 && p >= 32u && p < 48u &&
                             iv_intersects_fast(&ex_iv, &fixed_ivs[p + 16u])) ||
                            reg_list_clashes_except(&alloc_reg_lists[p], v_ivs, &ex_iv,
                                                    ex_rng.start, ex_rng.end, UINT32_MAX, NULL, NULL) ||
                            iv_intersects_fast(&ex_iv, &promo_claimed_iv[p])) {
                            exit_clash = true;
                            break;
                        }
                    }
                }
                if (exit_clash) continue;

                chosen = p;
                break;
            }
        }

        if (chosen != MREG_NONE) {
            if (nacc == acc_cap) {
                uint32_t ncap = acc_cap ? acc_cap * 2u : 16u;
                acc      = (AcceptedPromo *)realloc(acc, (size_t)ncap * sizeof(AcceptedPromo));
                acc_next = (uint32_t *)realloc(acc_next, (size_t)ncap * sizeof(uint32_t));
                if (!acc || !acc_next) abort();
                acc_cap = ncap;
            }
            acc[nacc].loop_idx        = c->loop_idx;
            acc[nacc].vreg            = v;
            acc[nacc].preg            = chosen;
            acc[nacc].is_rw           = c->is_rw;
            acc[nacc].need_pre_reload = c->need_pre_reload;
            acc_next[nacc]            = v_acc_head[v];
            v_acc_head[v]             = nacc;
            nacc++;

            for (uint32_t r = 0u; r < L->loop_iv.len; ++r) {
                iv_add_range(&promo_claimed_iv[chosen],
                             L->loop_iv.ranges[r].start, L->loop_iv.ranges[r].end);
            }
            if (c->need_pre_reload) {
                iv_add_range(&promo_claimed_iv[chosen], pre_rng.start, pre_rng.end);
            }
            if (c->is_rw) {
                for (uint32_t ei = 0u; ei < L->nexits; ++ei) {
                    uint32_t eb = L->exits[ei];
                    if (iv_covers_pos(&v_ivs[v], blk_start[eb])) {
                        iv_add_range(&promo_claimed_iv[chosen], blk_start[eb], blk_start[eb] + 1u);
                    }
                }
            }
            used_preg_mask |= REG_BIT(chosen);
            record_callee_saved_use(mf, desc, chosen);
        }
    }

    for (uint32_t r = 0u; r < 64u; ++r) {
        free(alloc_reg_lists[r].data);
        free(promo_claimed_iv[r].ranges);
    }
    free(v_acc_head);
    free(acc_next);
    free(cands);

    /* 5. Materialize compact CSR per-block substitution, preheader reload, & exit store tables. */
    if (nacc > 0u) {
        promo->blk_off  = (uint32_t *)calloc((size_t)nb + 1u, sizeof(uint32_t));
        promo->pre_off  = (uint32_t *)calloc((size_t)nb + 1u, sizeof(uint32_t));
        promo->exit_off = (uint32_t *)calloc((size_t)nb + 1u, sizeof(uint32_t));
        if (!promo->blk_off || !promo->pre_off || !promo->exit_off) abort();

        for (uint32_t ai = 0u; ai < nacc; ++ai) {
            const PromoLoop *L = &loops[acc[ai].loop_idx];
            if (acc[ai].need_pre_reload) {
                promo->pre_off[L->prehdr + 1u]++;
            }
            if (acc[ai].is_rw) {
                for (uint32_t ei = 0u; ei < L->nexits; ++ei) {
                    uint32_t eb = L->exits[ei];
                    if (iv_covers_pos(&v_ivs[acc[ai].vreg], blk_start[eb])) {
                        promo->exit_off[eb + 1u]++;
                    }
                }
            }
            for (uint32_t bi = 0u; bi < L->nblks; ++bi) {
                promo->blk_off[L->blks[bi] + 1u]++;
            }
        }
        for (uint32_t b = 0u; b < nb; ++b) {
            promo->blk_off[b + 1u]  += promo->blk_off[b];
            promo->pre_off[b + 1u]  += promo->pre_off[b];
            promo->exit_off[b + 1u] += promo->exit_off[b];
        }
        uint32_t total_blk  = promo->blk_off[nb];
        uint32_t total_pre  = promo->pre_off[nb];
        uint32_t total_exit = promo->exit_off[nb];
        promo->blk_entries  = (LoopPromoEntry *)malloc(((size_t)total_blk + 1u) * sizeof(LoopPromoEntry));
        promo->pre_entries  = (LoopPromoEntry *)malloc(((size_t)total_pre + 1u) * sizeof(LoopPromoEntry));
        promo->exit_entries = (LoopPromoEntry *)malloc(((size_t)total_exit + 1u) * sizeof(LoopPromoEntry));
        uint32_t *blk_cur   = (uint32_t *)malloc((size_t)nb * sizeof(uint32_t));
        uint32_t *pre_cur   = (uint32_t *)malloc((size_t)nb * sizeof(uint32_t));
        uint32_t *exit_cur  = (uint32_t *)malloc((size_t)nb * sizeof(uint32_t));
        if (!promo->blk_entries || !promo->pre_entries || !promo->exit_entries ||
            !blk_cur || !pre_cur || !exit_cur) abort();
        memcpy(blk_cur,  promo->blk_off,  (size_t)nb * sizeof(uint32_t));
        memcpy(pre_cur,  promo->pre_off,  (size_t)nb * sizeof(uint32_t));
        memcpy(exit_cur, promo->exit_off, (size_t)nb * sizeof(uint32_t));

        for (uint32_t ai = 0u; ai < nacc; ++ai) {
            const PromoLoop *L = &loops[acc[ai].loop_idx];
            LoopPromoEntry ent;
            ent.vreg = acc[ai].vreg;
            ent.preg = acc[ai].preg;
            if (acc[ai].need_pre_reload) {
                promo->pre_entries[pre_cur[L->prehdr]++] = ent;
            }
            if (acc[ai].is_rw) {
                for (uint32_t ei = 0u; ei < L->nexits; ++ei) {
                    uint32_t eb = L->exits[ei];
                    if (iv_covers_pos(&v_ivs[acc[ai].vreg], blk_start[eb])) {
                        promo->exit_entries[exit_cur[eb]++] = ent;
                    }
                }
            }
            for (uint32_t bi = 0u; bi < L->nblks; ++bi) {
                uint32_t b = L->blks[bi];
                promo->blk_entries[blk_cur[b]++] = ent;
            }
        }
        free(blk_cur);
        free(pre_cur);
        free(exit_cur);
        promo->total_promos = nacc;
    }

    free(blk_start);
    free(blk_end);
    free(acc);
    for (uint32_t li = 0u; li < nloops; ++li) {
        free(loops[li].blks);
        free(loops[li].exits);
        free(loops[li].loop_iv.ranges);
    }
    free(loops);
}

static void update_gp_sc_hint(const MFunc *mf, const ArchRegDesc *desc,
                              const MInstVec *out, uint32_t from_idx,
                              uint64_t frame_est, bool has_overaligned_slot,
                              bool t2_small_gp_frame, bool t2_small_fp_frame,
                              int32_t gp_sc_slot[3], uint8_t gp_sc_width[3]) {
    if (!mf->target || mf->target->arch == PIR_ARCH_UNKNOWN) return;
    PirArch fw_arch = mf->target->arch;
    uint32_t n_gp_sc = (uint32_t)desc->gp_scratch_count;
    if (n_gp_sc > 3u) n_gp_sc = 3u;
    for (uint32_t i = from_idx; i < out->len; ++i) {
        const MInst *mi = &out->data[i];
        if (mi->op == MI_LOAD_SLOT && mi->op_count == 2u && !mi->is_signed &&
            mi->ops[0].kind == MOP_PREG && mi->ops[1].kind == MOP_SLOT &&
            mi->ops[1].u.slot_id < mf->slots.len &&
            mf->slots.data[mi->ops[1].u.slot_id].is_spill) {
            MPReg dst = mi->ops[0].u.preg;
            bool dst_is_fp = (dst >= 32u && dst < 64u);
            bool safe_ld = slot_access_is_direct(mf, desc, frame_est,
                                                 has_overaligned_slot, dst_is_fp, mi->width);
            if (!safe_ld) {
                gp_sc_slot[0] = gp_sc_slot[1] = gp_sc_slot[2] = -1;
            }
            for (uint32_t s = 0u; s < n_gp_sc; ++s) {
                if (desc->gp_scratch[s] == dst) {
                    gp_sc_slot[s]  = (int32_t)mi->ops[1].u.slot_id;
                    gp_sc_width[s] = mi->width;
                }
            }
            continue;
        }
        if (mi->op == MI_STORE_SLOT && mi->op_count == 2u &&
            mi->ops[0].kind == MOP_PREG && mi->ops[1].kind == MOP_SLOT &&
            mi->ops[1].u.slot_id < mf->slots.len &&
            mf->slots.data[mi->ops[1].u.slot_id].is_spill) {
            MPReg src = mi->ops[0].u.preg;
            bool src_is_fp = (src >= 32u && src < 64u);
            bool safe_st = slot_access_is_direct(mf, desc, frame_est,
                                                 has_overaligned_slot, src_is_fp, mi->width);
            int32_t sid = (int32_t)mi->ops[1].u.slot_id;
            for (uint32_t s = 0u; s < n_gp_sc; ++s) {
                if (desc->gp_scratch[s] == src) {
                    gp_sc_slot[s]  = sid;
                    gp_sc_width[s] = mi->width;
                } else if (!safe_st || gp_sc_slot[s] == sid) {
                    gp_sc_slot[s] = -1;
                }
            }
            continue;
        }
        if (minst_invalidates_spill_cache(mi, fw_arch) ||
            minst_clobbers_scratches(mf, desc, mi, mf->target, frame_est,
                                     has_overaligned_slot, t2_small_gp_frame,
                                     t2_small_fp_frame)) {
            gp_sc_slot[0] = gp_sc_slot[1] = gp_sc_slot[2] = -1;
            continue;
        }
        for (uint8_t k = 0u; k < mi->op_count; ++k) {
            if (mi->ops[k].kind == MOP_PREG && mi->ops[k].is_def) {
                MPReg dp = mi->ops[k].u.preg;
                for (uint32_t s = 0u; s < n_gp_sc; ++s) {
                    if (desc->gp_scratch[s] == dp) gp_sc_slot[s] = -1;
                }
            }
        }
    }
}

typedef struct {
    uint32_t inst_idx;
    MVReg    vreg;
} ColdCallSave;

typedef struct {
    bool     valid;
    uint32_t slot_id;
    MPReg    reg;
    uint8_t  width;
    uint32_t stamp;
    uint32_t load_idx;
} SpillCacheEntry;

static bool is_ra_scratch_reg(const ArchRegDesc *desc, MPReg r) {
    uint32_t ngp = (uint32_t)desc->gp_scratch_count;
    if (ngp > 3u) ngp = 3u;
    for (uint32_t s = 0u; s < ngp; ++s) {
        if (desc->gp_scratch[s] == r) return true;
    }
    for (uint32_t s = 0u; s < 3u; ++s) {
        if (desc->fp_scratch[s] != MREG_NONE && desc->fp_scratch[s] == r) return true;
    }
    return false;
}

static bool arch_copy_preserves_flags(PirArch arch) {
    return arch == PIR_ARCH_ARM64 || arch == PIR_ARCH_X86_64 || arch == PIR_ARCH_I386 ||
           arch == PIR_ARCH_RV64  || arch == PIR_ARCH_RV32   || arch == PIR_ARCH_RV32EC ||
           arch == PIR_ARCH_THUMB2 || arch == PIR_ARCH_ARM32 ||
           arch == PIR_ARCH_PPC64 || arch == PIR_ARCH_PPC32  ||
           arch == PIR_ARCH_MIPS64 || arch == PIR_ARCH_MIPS32 ||
           arch == PIR_ARCH_SPARC64 || arch == PIR_ARCH_LOONGARCH64 ||
           arch == PIR_ARCH_S390X || arch == PIR_ARCH_XTENSA;
}

static bool arch_allows_cross_blk_gp_scratch_sc(PirArch arch) {
    /* Only propagate GP scratch spill-cache entries across clean single-predecessor
     * edges on architectures whose frame/peephole/encoder passes NEVER assume GP
     * scratch registers are dead at block exit (excludes ARM64, x86-64/i386,
     * Thumb-1, m68k, SPARC64, i8086, AVR, and emb16). */
    return arch == PIR_ARCH_THUMB2 || arch == PIR_ARCH_ARM32 ||
           arch == PIR_ARCH_RV64   || arch == PIR_ARCH_RV32  ||
           arch == PIR_ARCH_RV32EC || arch == PIR_ARCH_LOONGARCH64;
}

static bool minst_has_implicit_reg_touch(const MInst *mi, PirArch arch, MPReg reg) {
    if (arch != PIR_ARCH_X86_64 && arch != PIR_ARCH_I386) return false;
    switch ((unsigned)mi->op) {
        case MI_X64_MUL_1:
        case MI_X64_IMUL_1:
        case MI_X64_CQO:
        case MI_X64_IDIV:
        case MI_X64_DIV:
            return reg == X64_RAX || reg == X64_RDX;
        case MI_X64_SHL_CL:
        case MI_X64_SHR_CL:
        case MI_X64_SAR_CL:
        case MI_X64_ROL_CL:
        case MI_X64_ROR_CL:
            return reg == X64_RCX;
        case MI_X64_ATOMIC_RMW:
        case MI_X64_ATOMIC_CAS:
            return true;
        default:
            return false;
    }
}

typedef struct {
    bool     valid;
    uint32_t slot_id;
    MPReg    reg;
    uint8_t  width;
    uint32_t clob_idx;
} EvictedSpillEntry;

static void record_evicted_sc(EvictedSpillEntry ev[4], uint32_t *ev_next,
                              const SpillCacheEntry *e, uint32_t clob_idx) {
    uint32_t tgt = UINT32_MAX;
    for (uint32_t q = 0u; q < 4u; ++q) {
        if (ev[q].valid && ev[q].slot_id == e->slot_id) {
            tgt = q;
            break;
        }
    }
    if (tgt == UINT32_MAX) {
        for (uint32_t q = 0u; q < 4u; ++q) {
            if (!ev[q].valid) { tgt = q; break; }
        }
    }
    if (tgt == UINT32_MAX) {
        tgt = *ev_next;
        *ev_next = (*ev_next + 1u) & 3u;
    }
    ev[tgt].valid    = true;
    ev[tgt].slot_id  = e->slot_id;
    ev[tgt].reg      = e->reg;
    ev[tgt].width    = e->width;
    ev[tgt].clob_idx = clob_idx;
}

static bool rewrite_blocks(MFunc *mf, const ArchRegDesc *desc,
                           const LiveInterval *v_ivs,
                           const uint8_t *remat_ok, const MInst *remat_inst,
                           const uint8_t *elide_def,
                           const MPReg *spill_preg,
                           const ColdCallCtx *cold,
                           const GapSplitCtx *gap,
                           const LoopPromoPlan *promo, PirDiag *diag) {
    const MPReg *GP_SCRATCH = desc->gp_scratch;
    const MPReg *FP_SCRATCH = desc->fp_scratch;
    uint64_t     gp_pool_mask = 0u;
    for (uint32_t pi = 0u; pi < desc->gp_pool_len; ++pi) {
        if (desc->gp_pool[pi] < 64u) gp_pool_mask |= REG_BIT(desc->gp_pool[pi]);
    }
    MPReg addr_tmp_gp       = desc->addr_tmp_gp;
    uint32_t t2_tmp_slot    = UINT32_MAX;
    bool track_cs           = (desc->callee_saved_gp_mask != 0u || desc->callee_saved_fp_mask != 0u);

    bool do_cold_split = (cold != NULL && cold->num_cold_split > 0u && cold->b_out != NULL);
    uint64_t     *cs_live    = NULL;
    ColdCallSave *csaves     = NULL;
    uint32_t      csaves_cap = 0u;
    if (do_cold_split) {
        cs_live = (uint64_t *)calloc((size_t)cold->words, sizeof(uint64_t));
        if (!cs_live) abort();
    }

    uint64_t frame_est = mf->max_out_args_bytes + 32u;
    bool has_overaligned_slot = false;
    uint64_t min_pad = (desc->min_spill_size > 0u) ? (uint64_t)desc->min_spill_size : 4u;
    if (min_pad < 8u && desc->min_spill_size >= 4u) min_pad = 8u;
    for (uint32_t s = 0u; s < mf->slots.len; ++s) {
        uint64_t sz = mf->slots.data[s].size > 0u ? mf->slots.data[s].size : 1u;
        uint64_t al = mf->slots.data[s].align > 0u ? (uint64_t)mf->slots.data[s].align : 1u;
        if (al > 16u) has_overaligned_slot = true;
        uint64_t pad = (al > min_pad) ? al : min_pad;
        frame_est += sz + pad;
    }

    bool t2_small_gp_frame = false;
    bool t2_small_fp_frame = false;
    if (mf->target && mf->target->arch == PIR_ARCH_THUMB2 &&
        !mf->has_alloca_dyn && !mf->is_variadic) {
        uint64_t est = mf->max_out_args_bytes + 8u;
        for (uint32_t s = 0u; s < mf->slots.len; ++s) {
            uint64_t sz = mf->slots.data[s].size > 0u ? mf->slots.data[s].size : 1u;
            est += sz + 8u;
        }
        /* Leave 32B headroom for a lazy 2-scratch temp slot if ever allocated. */
        t2_small_gp_frame = (est <= 2016u);
        t2_small_fp_frame = (est <= 668u);
    }

    uint32_t nb = mf->blocks.len;
    bool enable_pred_sc = (mf->target && mf->target->arch != PIR_ARCH_UNKNOWN &&
                           nb > 1u && !mf->has_returns_twice_call &&
                           !(mf->pir_fn && (mf->pir_fn->attrs & PIR_FATTR_RETURNS_TWICE) != 0u));
    uint8_t  *pred_cnt      = NULL;
    uint32_t *sole_pred     = NULL;
    uint8_t  *blk_sc_out_ok = NULL;
    SpillCacheEntry (*blk_sc_out)[8] = NULL;
    if (enable_pred_sc) {
        pred_cnt      = (uint8_t *)calloc((size_t)nb, sizeof(uint8_t));
        sole_pred     = (uint32_t *)malloc((size_t)nb * sizeof(uint32_t));
        blk_sc_out_ok = (uint8_t *)calloc((size_t)nb, sizeof(uint8_t));
        blk_sc_out    = (SpillCacheEntry (*)[8])calloc((size_t)nb, sizeof(*blk_sc_out));
        if (!pred_cnt || !sole_pred || !blk_sc_out_ok || !blk_sc_out) abort();
        for (uint32_t bi = 0u; bi < nb; ++bi) sole_pred[bi] = MBLOCK_NONE;
        pred_cnt[0] = 2u; /* Function entry block never inherits */
        for (uint32_t u = 0u; u < nb; ++u) {
            const MBlock *ublk = &mf->blocks.data[u];
            for (uint32_t si = 0u; si < ublk->succs.len; ++si) {
                uint32_t s = ublk->succs.data[si];
                if (s < nb && sole_pred[s] != u) {
                    if (pred_cnt[s] < 2u) pred_cnt[s]++;
                    sole_pred[s] = u;
                }
            }
            for (uint32_t j = 0u; j < ublk->insts.len; ++j) {
                const MInst *ins = &ublk->insts.data[j];
                if (ins->op == MI_PCOPY) continue;
                for (uint8_t k = 0u; k < ins->op_count; ++k) {
                    if (ins->ops[k].kind == MOP_BLOCK) {
                        uint32_t s = ins->ops[k].u.block_id;
                        if (s < nb && sole_pred[s] != u) {
                            if (pred_cnt[s] < 2u) pred_cnt[s]++;
                            sole_pred[s] = u;
                        }
                    }
                }
            }
            bool ends_uncond = (ublk->insts.len > 0u &&
                                mopcode_is_uncond_term(ublk->insts.data[ublk->insts.len - 1u].op));
            if (!ends_uncond && u + 1u < nb && sole_pred[u + 1u] != u) {
                if (pred_cnt[u + 1u] < 2u) pred_cnt[u + 1u]++;
                sole_pred[u + 1u] = u;
            }
        }
        for (uint32_t ji = 0u; ji < mf->jtables.len; ++ji) {
            const MJTable *jt = &mf->jtables.data[ji];
            if (jt->default_blk < nb) pred_cnt[jt->default_blk] = 2u;
            for (uint32_t e = 0u; e < jt->num_entries; ++e) {
                if (jt->targets[e] < nb) pred_cnt[jt->targets[e]] = 2u;
            }
        }
    }

    bool allow_pred_gp_scratch_sc = enable_pred_sc && mf->target != NULL &&
                                    arch_allows_cross_blk_gp_scratch_sc(mf->target->arch);
    bool allow_pred_a64_x15_sc    = enable_pred_sc && mf->target != NULL &&
                                    mf->target->arch == PIR_ARCH_ARM64;

    for (uint32_t b = 0u; b < nb; ++b) {
        MBlock *blk = &mf->blocks.data[b];
        MInstVec out = {0};

        uint32_t p_lo    = (promo && promo->total_promos > 0u) ? promo->blk_off[b] : 0u;
        uint32_t p_hi    = (promo && promo->total_promos > 0u) ? promo->blk_off[b + 1u] : 0u;
        uint32_t pre_lo  = (promo && promo->total_promos > 0u) ? promo->pre_off[b] : 0u;
        uint32_t pre_hi  = (promo && promo->total_promos > 0u) ? promo->pre_off[b + 1u] : 0u;
        uint32_t exit_lo     = (promo && promo->total_promos > 0u && promo->exit_off) ? promo->exit_off[b] : 0u;
        uint32_t exit_hi     = (promo && promo->total_promos > 0u && promo->exit_off) ? promo->exit_off[b + 1u] : 0u;
        uint32_t gap_pre_lo  = (gap && gap->total_active > 0u && gap->pre_off)  ? gap->pre_off[b]      : 0u;
        uint32_t gap_pre_hi  = (gap && gap->total_active > 0u && gap->pre_off)  ? gap->pre_off[b + 1u] : 0u;
        uint32_t gap_exit_lo = (gap && gap->total_active > 0u && gap->exit_off) ? gap->exit_off[b]     : 0u;
        uint32_t gap_exit_hi = (gap && gap->total_active > 0u && gap->exit_off) ? gap->exit_off[b + 1u] : 0u;
        for (uint32_t pi = p_lo; pi < p_hi; ++pi) {
            mf->vregs.data[promo->blk_entries[pi].vreg].assigned_preg = promo->blk_entries[pi].preg;
        }
        if (exit_lo < exit_hi) {
            uint32_t exit_loc = (blk->insts.len > 0u) ? blk->insts.data[0].loc_idx : 0u;
            for (uint32_t ei = exit_lo; ei < exit_hi; ++ei) {
                emit_spill_store(&out, mf, desc, spill_preg,
                                 promo->exit_entries[ei].vreg, promo->exit_entries[ei].preg,
                                 exit_loc);
            }
        }
        if (gap_exit_lo < gap_exit_hi) {
            uint32_t gex_loc = (blk->insts.len > 0u) ? blk->insts.data[0].loc_idx : 0u;
            for (uint32_t gi = gap_exit_lo; gi < gap_exit_hi; ++gi) {
                MVReg gv = gap->exit_vregs[gi];
                const MVRegInfo *gvi = &mf->vregs.data[gv];
                uint8_t gw = (gvi->rclass == MREG_CLASS_GP)
                             ? vreg_spill_bytes(desc, gvi) : gvi->byte_size;
                PIR_VEC_PUSH(&out, minst_make_2(MI_LOAD_SLOT, gw, gex_loc,
                    mop_preg_def(gvi->assigned_preg),
                    mop_slot((uint32_t)gap->gap_slot[gv])));
            }
        }
        int32_t  gp_sc_slot[3]  = { -1, -1, -1 };
        uint8_t  gp_sc_width[3] = { 0u, 0u, 0u };
        if ((allow_pred_gp_scratch_sc || allow_pred_a64_x15_sc) &&
            exit_lo == exit_hi && gap_exit_lo == gap_exit_hi &&
            blk_sc_out && pred_cnt[b] == 1u &&
            sole_pred[b] < b && blk_sc_out_ok[sole_pred[b]]) {
            uint32_t sp_b = sole_pred[b];
            uint32_t n_gp_sc = (uint32_t)desc->gp_scratch_count;
            if (n_gp_sc > 3u) n_gp_sc = 3u;
            for (uint32_t u = 0u; u < 8u; ++u) {
                if (!blk_sc_out[sp_b][u].valid || blk_sc_out[sp_b][u].reg >= 32u) continue;
                for (uint32_t s = 0u; s < n_gp_sc; ++s) {
                    if (desc->gp_scratch[s] == blk_sc_out[sp_b][u].reg) {
                        gp_sc_slot[s]  = (int32_t)blk_sc_out[sp_b][u].slot_id;
                        gp_sc_width[s] = blk_sc_out[sp_b][u].width;
                        break;
                    }
                }
            }
        }
        uint32_t gp_sc_synced   = 0u;
        uint32_t reload_insert_idx = UINT32_MAX;
        uint32_t reload_loc        = 0u;
        if (pre_lo < pre_hi || gap_pre_lo < gap_pre_hi) {
            if (blk->insts.len > 0u) {
                reload_loc = blk->insts.data[blk->insts.len - 1u].loc_idx;
                reload_insert_idx = mopcode_is_uncond_jmp(blk->insts.data[blk->insts.len - 1u].op)
                                    ? (blk->insts.len - 1u) : blk->insts.len;
            } else {
                reload_insert_idx = 0u;
            }
        }

        uint32_t csaves_len = 0u;
        if (do_cold_split) {
            bool blk_has_call = false;
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                if (blk->insts.data[j].is_call) { blk_has_call = true; break; }
            }
            if (blk_has_call) {
                uint32_t nv_c = mf->vregs.len;
                memcpy(cs_live, &cold->b_out[(size_t)b * cold->words],
                       (size_t)cold->words * sizeof(uint64_t));
                for (uint32_t j = blk->insts.len; j-- > 0u; ) {
                    const MInst *cins = &blk->insts.data[j];
                    if (cins->op == MI_PCOPY) {
                        const MPCopyBundle *pc = &mf->pcopies.data[cins->aux_id];
                        for (uint32_t k = 0u; k < pc->count; ++k) {
                            if (pc->entries[k].dst < nv_c) bs_clear(cs_live, pc->entries[k].dst);
                        }
                        for (uint32_t k = 0u; k < pc->count; ++k) {
                            if (!pc->entries[k].src_is_imm && pc->entries[k].src < nv_c) {
                                bs_set(cs_live, pc->entries[k].src);
                            }
                        }
                        continue;
                    }
                    if (cins->is_call) {
                        for (uint32_t wi = 0u; wi < cold->words; ++wi) {
                            uint64_t bits = cs_live[wi];
                            uint32_t base = wi << 6u;
                            while (bits != 0u) {
                                uint32_t lv = base + ra_ctz64(bits);
                                bits &= bits - 1u;
                                if (lv >= nv_c || cold->cold_slot[lv] < 0) continue;
                                if (mf->vregs.data[lv].assigned_preg == MREG_NONE) continue;
                                bool def_here = false;
                                for (uint8_t dk = 0u; dk < cins->op_count; ++dk) {
                                    if (cins->ops[dk].kind == MOP_VREG && cins->ops[dk].is_def &&
                                        cins->ops[dk].u.vreg == lv) {
                                        def_here = true;
                                        break;
                                    }
                                }
                                if (def_here) continue;
                                if (csaves_len == csaves_cap) {
                                    uint32_t ncap = csaves_cap ? csaves_cap * 2u : 16u;
                                    csaves = (ColdCallSave *)realloc(csaves, (size_t)ncap * sizeof(ColdCallSave));
                                    if (!csaves) abort();
                                    csaves_cap = ncap;
                                }
                                csaves[csaves_len].inst_idx = j;
                                csaves[csaves_len].vreg     = lv;
                                csaves_len++;
                            }
                        }
                    }
                    for (uint8_t k = 0u; k < cins->op_count; ++k) {
                        if (cins->ops[k].kind == MOP_VREG && cins->ops[k].is_def &&
                            cins->ops[k].u.vreg < nv_c) {
                            bs_clear(cs_live, cins->ops[k].u.vreg);
                        }
                    }
                    for (uint8_t k = 0u; k < cins->op_count; ++k) {
                        if (cins->ops[k].kind == MOP_VREG && cins->ops[k].is_use &&
                            cins->ops[k].u.vreg < nv_c) {
                            bs_set(cs_live, cins->ops[k].u.vreg);
                        }
                    }
                }
            }
        }
        uint32_t cs_cur = csaves_len;

        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            if (j == reload_insert_idx) {
                for (uint32_t gi = gap_pre_lo; gi < gap_pre_hi; ++gi) {
                    MVReg gv = gap->pre_vregs[gi];
                    const MVRegInfo *gvi = &mf->vregs.data[gv];
                    uint8_t gw = (gvi->rclass == MREG_CLASS_GP)
                                 ? vreg_spill_bytes(desc, gvi) : gvi->byte_size;
                    PIR_VEC_PUSH(&out, minst_make_2(MI_STORE_SLOT, gw, reload_loc,
                        mop_preg_use(gvi->assigned_preg),
                        mop_slot((uint32_t)gap->gap_slot[gv])));
                }
                for (uint32_t ri = pre_lo; ri < pre_hi; ++ri) {
                    emit_spill_reload(&out, mf, desc, remat_ok, remat_inst, spill_preg,
                                      promo->pre_entries[ri].vreg, promo->pre_entries[ri].preg,
                                      reload_loc);
                }
            }
            MInst ins = blk->insts.data[j];
            if (ins.op == MI_PCOPY) {
                lower_pcopy_bundle(mf, desc, &mf->pcopies.data[ins.aux_id],
                                   remat_ok, remat_inst, spill_preg, ins.loc_idx, &out);
                continue;
            }
            /* Drop dead zero-use pure immediate loads across ISAs. */
            if ((ins.op == MI_T2_LI || ins.op == MI_A64_MOVZ || ins.op == MI_A64_MOVN ||
                 ins.op == MI_X64_MOV_RI || ins.op == MI_RV32_LI) &&
                ins.op_count == 2u &&
                ins.ops[0].kind == MOP_VREG && ins.ops[0].is_def && !ins.ops[0].is_use &&
                ins.ops[1].kind == MOP_IMM) {
                MVReg dv = ins.ops[0].u.vreg;
                if (dv < mf->vregs.len && mf->vregs.data[dv].fixed_preg == MREG_NONE &&
                    v_ivs[dv].use_cnt == 0u) {
                    continue;
                }
            }
            /* Skip the original defining instruction of a spilled rematerializable or
             * home-aliased zext/copy vreg. */
            if (ins.op_count >= 2u && ins.ops[0].kind == MOP_VREG &&
                ins.ops[0].is_def && !ins.ops[0].is_use) {
                MVReg dv = ins.ops[0].u.vreg;
                if (dv < mf->vregs.len && mf->vregs.data[dv].assigned_preg == MREG_NONE &&
                    ((elide_def && elide_def[dv]) ||
                     (remat_ok[dv] && (ins.op == remat_inst[dv].op || ins.op == MI_COPY)))) {
                    continue;
                }
            }

            /* x86-64 2-scratch support: if an indexed memory op has 3 distinct spilled GP vregs
             * (ops[0], base=ops[1], idx=ops[2]), precompute [base + idx*scale + disp] into GP0
             * via LEA_IDX and downgrade to the non-indexed memory form using GP0! */
            if (desc->gp_scratch_count == 2u &&
                (ins.op == MI_X64_MOV_MR_IDX || ins.op == MI_X64_ALU_RM_IDX ||
                 ins.op == MI_X64_CMP_RM_IDX) &&
                ins.op_count == 4u &&
                ins.ops[0].kind == MOP_VREG && ins.ops[1].kind == MOP_VREG &&
                ins.ops[2].kind == MOP_VREG) {
                MVReg v0 = ins.ops[0].u.vreg;
                MVReg v1 = ins.ops[1].u.vreg;
                MVReg v2 = ins.ops[2].u.vreg;
                if (v0 != v1 && v0 != v2 && v1 != v2 &&
                    mf->vregs.data[v0].assigned_preg == MREG_NONE &&
                    mf->vregs.data[v1].assigned_preg == MREG_NONE &&
                    mf->vregs.data[v2].assigned_preg == MREG_NONE) {
                    MPReg s0 = GP_SCRATCH[0];
                    MPReg s1 = GP_SCRATCH[1];
                    emit_spill_reload(&out, mf, desc, remat_ok, remat_inst, spill_preg, v1, s0, ins.loc_idx);
                    emit_spill_reload(&out, mf, desc, remat_ok, remat_inst, spill_preg, v2, s1, ins.loc_idx);
                    MInst lea = minst_make_4(MI_X64_LEA_IDX, mf->target ? mf->target->ptr_bytes : 8u, ins.loc_idx,
                        mop_preg_def(s0), mop_preg_use(s0), mop_preg_use(s1), ins.ops[3]);
                    lea.aux_width = ins.aux_width;
                    PIR_VEC_PUSH(&out, lea);
                    /* Downgrade ins to non-indexed form using s0 as base (now only v0 needs s1!). */
                    ins.op       = (ins.op == MI_X64_MOV_MR_IDX) ? MI_X64_MOV_MR
                                 : (ins.op == MI_X64_ALU_RM_IDX) ? MI_X64_ALU_RM : MI_X64_CMP_RM;
                    ins.op_count = 3u;
                    ins.ops[1]   = mop_preg_use(s0);
                    ins.ops[2]   = mop_imm(0);
                    emit_spill_reload(&out, mf, desc, remat_ok, remat_inst, spill_preg, v0, s1, ins.loc_idx);
                    bool need_st = ins.ops[0].is_def;
                    ins.ops[0].kind   = MOP_PREG;
                    ins.ops[0].u.preg = s1;
                    PIR_VEC_PUSH(&out, ins);
                    if (need_st) {
                        emit_spill_store(&out, mf, desc, spill_preg, v0, s1, ins.loc_idx);
                    }
                    continue;
                }
            }

            if (mf->target && mf->target->arch == PIR_ARCH_X86_64 &&
                ins.op == MI_X64_VFMADD213 && ins.op_count == 3u &&
                ins.ops[0].kind == MOP_VREG && ins.ops[1].kind == MOP_VREG &&
                ins.ops[2].kind == MOP_VREG) {
                MVReg v0 = ins.ops[0].u.vreg, v1 = ins.ops[1].u.vreg, v2 = ins.ops[2].u.vreg;
                if (v0 != v1 && v0 != v2 && v1 != v2 &&
                    mf->vregs.data[v0].assigned_preg == MREG_NONE &&
                    mf->vregs.data[v1].assigned_preg == MREG_NONE &&
                    mf->vregs.data[v2].assigned_preg == MREG_NONE) {
                    /* All 3 distinct FP operands are spilled: use VFMADD213_RM with slot(v2)
                     * so only the 2 reserved x64 FP scratches (xmm14, xmm15) are needed! */
                    MPReg f0 = FP_SCRATCH[0];
                    MPReg f1 = FP_SCRATCH[1];
                    record_callee_saved_use(mf, desc, f0);
                    record_callee_saved_use(mf, desc, f1);
                    uint32_t c_slot = (uint32_t)mf->vregs.data[v2].spill_slot;
                    if (remat_ok[v2]) {
                        if (t2_tmp_slot == UINT32_MAX) {
                            t2_tmp_slot = mfunc_add_slot(mf, 8u, 8u, true);
                        }
                        c_slot = t2_tmp_slot;
                        emit_spill_reload(&out, mf, desc, remat_ok, remat_inst, spill_preg, v2, f1, ins.loc_idx);
                        PIR_VEC_PUSH(&out, minst_make_2(MI_STORE_SLOT, mf->vregs.data[v2].byte_size,
                            ins.loc_idx, mop_preg_use(f1), mop_slot(c_slot)));
                    }
                    emit_spill_reload(&out, mf, desc, remat_ok, remat_inst, spill_preg, v0, f0, ins.loc_idx);
                    emit_spill_reload(&out, mf, desc, remat_ok, remat_inst, spill_preg, v1, f1, ins.loc_idx);
                    MInst fma_m = minst_make_4(MI_X64_VFMADD213_RM, ins.width, ins.loc_idx,
                        mop_preg_defuse(f0), mop_preg_use(f1), mop_slot(c_slot), mop_imm(0));
                    fma_m.aux_width = ins.aux_width;
                    fma_m.aux_id    = ins.aux_id;
                    PIR_VEC_PUSH(&out, fma_m);
                    emit_spill_store(&out, mf, desc, spill_preg, v0, f0, ins.loc_idx);
                    continue;
                }
            }

            if (t2_try_lower_2scratch(mf, desc, remat_ok, remat_inst, spill_preg,
                                      &ins, &out, &t2_tmp_slot)) {
                continue;
            }

            /* Drop no-op MI_COPY between two spilled vregs sharing the exact same home. */
            if (ins.op == MI_COPY && ins.op_count == 2u &&
                ins.ops[0].kind == MOP_VREG && ins.ops[0].is_def && !ins.ops[0].is_use &&
                ins.ops[1].kind == MOP_VREG && ins.ops[1].is_use && !ins.ops[1].is_def) {
                MVReg dv = ins.ops[0].u.vreg;
                MVReg sv = ins.ops[1].u.vreg;
                const MVRegInfo *dvi = &mf->vregs.data[dv];
                const MVRegInfo *svi = &mf->vregs.data[sv];
                if (dvi->assigned_preg == MREG_NONE && svi->assigned_preg == MREG_NONE &&
                    !remat_ok[dv] && !remat_ok[sv] &&
                    dvi->rclass == svi->rclass && dvi->byte_size == svi->byte_size) {
                    bool same_sp_reg = (spill_preg && spill_preg[dv] != MREG_NONE &&
                                        spill_preg[dv] == spill_preg[sv]);
                    bool same_slot   = (!(spill_preg && (spill_preg[dv] != MREG_NONE ||
                                                         spill_preg[sv] != MREG_NONE)) &&
                                        dvi->spill_slot >= 0 && dvi->spill_slot == svi->spill_slot);
                    if (same_sp_reg || same_slot) {
                        continue;
                    }
                }
            }

            /* Direct spill-reload / remat folding for MI_COPY dst_{preg|alloc_vreg}, spilled_vreg. */
            if (ins.op == MI_COPY && ins.op_count == 2u &&
                (ins.ops[0].kind == MOP_PREG || ins.ops[0].kind == MOP_VREG) &&
                ins.ops[0].is_def && !ins.ops[0].is_use &&
                ins.ops[1].kind == MOP_VREG && ins.ops[1].is_use && !ins.ops[1].is_def) {
                MVReg v = ins.ops[1].u.vreg;
                const MVRegInfo *vi = &mf->vregs.data[v];
                if (vi->assigned_preg == MREG_NONE) {
                    MPReg dst = MREG_NONE;
                    bool  dst_rc_ok = true;
                    uint8_t dst_vbytes = 0u;
                    if (ins.ops[0].kind == MOP_PREG) {
                        dst = ins.ops[0].u.preg;
                    } else {
                        const MVRegInfo *dvi = &mf->vregs.data[ins.ops[0].u.vreg];
                        if (dvi->assigned_preg != MREG_NONE) {
                            dst = dvi->assigned_preg;
                            dst_rc_ok  = (dvi->rclass == vi->rclass);
                            dst_vbytes = dvi->byte_size;
                        }
                    }
                    if (dst != MREG_NONE && dst_rc_ok) {
                        bool dst_is_fp = (dst >= 32u);
                        bool v_is_fp   = (vi->rclass == MREG_CLASS_FP);
                        if (dst_is_fp == v_is_fp) {
                            bool dst_ok = v_is_fp
                                ? (dst < 64u && (desc->valid_preg_mask & REG_BIT(dst)) != 0u)
                                : (dst < 64u && (gp_pool_mask & REG_BIT(dst)) != 0u);
                            uint8_t load_w = v_is_fp ? vi->byte_size : vreg_spill_bytes(desc, vi);
                            bool fp_vsz_ok = (!v_is_fp || ins.ops[0].kind == MOP_PREG ||
                                              dst_vbytes == (remat_ok[v] ? remat_inst[v].width : load_w));
                            bool width_ok = fp_vsz_ok && (remat_ok[v]
                                ? (v_is_fp ? (ins.width == remat_inst[v].width)
                                           : (ins.width >= remat_inst[v].width))
                                : (v_is_fp ? (ins.width == load_w)
                                           : (ins.width >= load_w)));
                            if (dst_ok && width_ok) {
                                emit_spill_reload(&out, mf, desc, remat_ok, remat_inst, spill_preg,
                                                  v, dst, ins.loc_idx);
                                continue;
                            }
                        }
                    }
                }
            }

            /* Direct spill-store folding for MI_COPY spilled_vreg, src_{preg|alloc_vreg}. */
            if (ins.op == MI_COPY && ins.op_count == 2u &&
                ins.ops[0].kind == MOP_VREG && ins.ops[0].is_def && !ins.ops[0].is_use &&
                (ins.ops[1].kind == MOP_PREG || ins.ops[1].kind == MOP_VREG) &&
                ins.ops[1].is_use && !ins.ops[1].is_def) {
                MVReg v = ins.ops[0].u.vreg;
                const MVRegInfo *vi = &mf->vregs.data[v];
                bool has_home = (vi->spill_slot >= 0) || (spill_preg && spill_preg[v] != MREG_NONE);
                if (vi->assigned_preg == MREG_NONE && !remat_ok[v] && has_home) {
                    MPReg src = MREG_NONE;
                    bool  src_rc_ok = true;
                    uint8_t src_vbytes = 0u;
                    if (ins.ops[1].kind == MOP_PREG) {
                        src = ins.ops[1].u.preg;
                    } else {
                        const MVRegInfo *svi = &mf->vregs.data[ins.ops[1].u.vreg];
                        if (svi->assigned_preg != MREG_NONE) {
                            src = svi->assigned_preg;
                            src_rc_ok  = (svi->rclass == vi->rclass);
                            src_vbytes = svi->byte_size;
                        }
                    }
                    if (src != MREG_NONE && src_rc_ok) {
                        bool src_is_fp = (src >= 32u);
                        bool v_is_fp   = (vi->rclass == MREG_CLASS_FP);
                        if (src_is_fp == v_is_fp) {
                            bool src_ok = v_is_fp
                                ? (src < 64u && (desc->valid_preg_mask & REG_BIT(src)) != 0u)
                                : (src < 64u && (gp_pool_mask & REG_BIT(src)) != 0u);
                            uint8_t store_w = v_is_fp ? vi->byte_size : vreg_spill_bytes(desc, vi);
                            bool fp_vsz_ok = (!v_is_fp || ins.ops[1].kind == MOP_PREG ||
                                              src_vbytes == store_w);
                            bool width_ok = fp_vsz_ok &&
                                            (v_is_fp ? (ins.width == store_w) : (ins.width >= store_w));
                            if (src_ok && width_ok) {
                                emit_spill_store(&out, mf, desc, spill_preg, v, src, ins.loc_idx);
                                continue;
                            }
                        }
                    }
                }
            }

            /* Collect unique spilled vregs in this instruction; duplicate vregs share one scratch. */
            MVReg mapped_v[MINST_MAX_OPS];
            MPReg mapped_p[MINST_MAX_OPS];
            bool  mapped_need_load[MINST_MAX_OPS];
            bool  mapped_need_store[MINST_MAX_OPS];
            bool  mapped_ec[MINST_MAX_OPS];
            uint32_t nmapped = 0u;

            for (uint8_t k = 0u; k < ins.op_count; ++k) {
                if (ins.ops[k].kind != MOP_VREG) continue;
                MVReg v = ins.ops[k].u.vreg;
                const MVRegInfo *vi = &mf->vregs.data[v];
                if (vi->assigned_preg != MREG_NONE) continue;

                uint32_t found = UINT32_MAX;
                for (uint32_t m = 0u; m < nmapped; ++m) {
                    if (mapped_v[m] == v) { found = m; break; }
                }
                if (found == UINT32_MAX) {
                    found = nmapped++;
                    mapped_v[found]          = v;
                    mapped_p[found]          = MREG_NONE;
                    mapped_need_load[found]  = false;
                    mapped_need_store[found] = false;
                    mapped_ec[found]         = false;
                }
                if (ins.ops[k].is_use)           mapped_need_load[found]  = true;
                if (ins.ops[k].is_def)           mapped_need_store[found] = true;
                if (ins.ops[k].is_early_clobber) mapped_ec[found]         = true;
            }

            /* Assign distinct scratch regs without modulo aliasing:
             * Pre-claim: spill-cache-aware GP scratch matching so cached slots hit instead
             *            of clobbering GP0 and reloading with a store-forwarding stall.
             * Pass 0: spilled defs/defuses that are uses or early-clobber defs get GP0/GP1 first
             *         so on ARM64 GP2 (x17) is never a spilled def (kept free as large-offset store tmp).
             * Pass 1: remaining pure uses take next free scratch.
             * Pass 2: pure non-early-clobber defs take a free scratch or reuse a pure-use scratch. */
            uint32_t gp_taken_mask = 0u, fp_used = 0u;
            uint32_t gp_def_mask = 0u, fp_def_mask = 0u;
            uint32_t gp_max_sc = (uint32_t)desc->gp_scratch_count;
            if (gp_max_sc > 3u) gp_max_sc = 3u;
            if (nmapped > 0u && out.len > gp_sc_synced) {
                update_gp_sc_hint(mf, desc, &out, gp_sc_synced, frame_est,
                                  has_overaligned_slot, t2_small_gp_frame,
                                  t2_small_fp_frame, gp_sc_slot, gp_sc_width);
                gp_sc_synced = out.len;
            }
            uint32_t gp_p0_rem = 0u;
            for (uint32_t m = 0u; m < nmapped; ++m) {
                const MVRegInfo *vi = &mf->vregs.data[mapped_v[m]];
                if (vi->rclass == MREG_CLASS_GP &&
                    (mapped_need_load[m] || mapped_ec[m]) && mapped_need_store[m]) {
                    gp_p0_rem++;
                }
            }
            for (uint32_t cpass = 0u; cpass < 2u; ++cpass) {
                for (uint32_t m = 0u; m < nmapped; ++m) {
                    if (mapped_p[m] != MREG_NONE || !mapped_need_load[m]) continue;
                    bool is_p0 = mapped_need_store[m];
                    if ((cpass == 0u) != is_p0) continue;
                    MVReg mv = mapped_v[m];
                    const MVRegInfo *vi = &mf->vregs.data[mv];
                    if (vi->rclass != MREG_CLASS_GP || remat_ok[mv] || vi->spill_slot < 0 ||
                        (spill_preg && spill_preg[mv] != MREG_NONE)) {
                        continue;
                    }
                    uint8_t mw = vreg_spill_bytes(desc, vi);
                    uint32_t slim = (is_p0 && gp_max_sc > 2u) ? 2u : gp_max_sc;
                    for (uint32_t s = 0u; s < slim; ++s) {
                        if ((gp_taken_mask & (1u << s)) != 0u) continue;
                        if (gp_sc_slot[s] != vi->spill_slot || gp_sc_width[s] != mw) continue;
                        if (!is_p0 && s < 2u && gp_max_sc > 2u && gp_p0_rem > 0u) {
                            uint32_t free_lo2 = (((gp_taken_mask & 1u) == 0u) ? 1u : 0u) +
                                                (((gp_taken_mask & 2u) == 0u) ? 1u : 0u);
                            if (free_lo2 <= gp_p0_rem) continue;
                        }
                        gp_taken_mask |= (1u << s);
                        if (mapped_need_store[m] || mapped_ec[m]) {
                            gp_def_mask |= (1u << s);
                        }
                        if (is_p0 && gp_p0_rem > 0u) gp_p0_rem--;
                        mapped_p[m] = GP_SCRATCH[s];
                        record_callee_saved_use(mf, desc, mapped_p[m]);
                        break;
                    }
                }
            }
            /* Pre-assign any spilled RV64 RVV LMUL=m2 vreg to FP_SCRATCH[0] (f29 -> v30..v31)
             * and reserve FP_SCRATCH[1] (f30 -> v31) as its pair partner. */
            for (uint32_t m = 0u; m < nmapped; ++m) {
                if (mapped_p[m] != MREG_NONE) continue;
                const MVRegInfo *vi = &mf->vregs.data[mapped_v[m]];
                if (is_rv64_rvv_m2_vreg(mf, vi->rclass, vi->byte_size) && fp_used == 0u) {
                    mapped_p[m] = FP_SCRATCH[0];
                    fp_used = 2u;
                    if (mapped_need_store[m] || mapped_ec[m]) {
                        fp_def_mask |= 3u;
                    }
                    record_callee_saved_use(mf, desc, FP_SCRATCH[0]);
                    break;
                }
            }
            for (uint32_t pass = 0u; pass < 3u; ++pass) {
                for (uint32_t m = 0u; m < nmapped; ++m) {
                    if (mapped_p[m] != MREG_NONE) continue;
                    bool is_p1 = mapped_need_load[m] || mapped_ec[m];
                    bool want = (pass == 0u) ? (is_p1 && mapped_need_store[m])
                              : (pass == 1u) ? (is_p1 && !mapped_need_store[m])
                                             : (!is_p1);
                    if (!want) continue;
                    const MVRegInfo *vi = &mf->vregs.data[mapped_v[m]];
                    bool is_gp = (vi->rclass == MREG_CLASS_GP);
                    uint32_t *def_mask = is_gp ? &gp_def_mask : &fp_def_mask;
                    const MPReg *pool  = is_gp ? GP_SCRATCH : FP_SCRATCH;

                    uint32_t fp_max_sc = (desc->fp_scratch[2] == MREG_NONE) ? 2u : 3u;
                    uint32_t max_sc = is_gp ? gp_max_sc : fp_max_sc;
                    uint32_t sidx = UINT32_MAX;
                    if (pass == 2u) {
                        /* Prefer GP0/GP1 (index < 2) for pure defs so GP2 (x17) stays free as tmp. */
                        for (uint32_t s = 0u; s < max_sc; ++s) {
                            if ((*def_mask & (1u << s)) == 0u) {
                                sidx = s;
                                break;
                            }
                        }
                        if (sidx < max_sc) {
                            if (is_gp) gp_taken_mask |= (1u << sidx);
                            else if (sidx >= fp_used) fp_used = sidx + 1u;
                        }
                    } else if (is_gp) {
                        for (uint32_t s = 0u; s < max_sc; ++s) {
                            if ((gp_taken_mask & (1u << s)) == 0u) {
                                sidx = s;
                                gp_taken_mask |= (1u << s);
                                break;
                            }
                        }
                    } else if (fp_used < max_sc) {
                        sidx = fp_used++;
                    }
                    if (sidx == UINT32_MAX) {
                        for (uint32_t pi = p_lo; pi < p_hi; ++pi) {
                            mf->vregs.data[promo->blk_entries[pi].vreg].assigned_preg = MREG_NONE;
                        }
                        pir_diag_error(diag, 0u, 0u,
                                       "register allocator: instruction requires >%u %s scratch registers",
                                       max_sc, is_gp ? "GP" : "FP");
                        PIR_VEC_FREE(&out);
                        free(cs_live);
                        free(csaves);
                        free(pred_cnt);
                        free(sole_pred);
                        free(blk_sc_out_ok);
                        free(blk_sc_out);
                        return false;
                    }
                    if (mapped_need_store[m] || mapped_ec[m]) {
                        *def_mask |= (1u << sidx);
                    }
                    mapped_p[m] = pool[sidx];
                    record_callee_saved_use(mf, desc, mapped_p[m]);
                }
            }

            /* Rewrite operands from VREG to PREG. */
            for (uint8_t k = 0u; k < ins.op_count; ++k) {
                if (ins.ops[k].kind != MOP_VREG) continue;
                MVReg v = ins.ops[k].u.vreg;
                const MVRegInfo *vi = &mf->vregs.data[v];
                if (vi->assigned_preg != MREG_NONE) {
                    ins.ops[k].kind   = MOP_PREG;
                    ins.ops[k].u.preg = vi->assigned_preg;
                } else {
                    for (uint32_t m = 0u; m < nmapped; ++m) {
                        if (mapped_v[m] == v) {
                            ins.ops[k].kind   = MOP_PREG;
                            ins.ops[k].u.preg = mapped_p[m];
                            break;
                        }
                    }
                }
            }

            /* Save cold-call-split caller-saved registers live across this call
             * BEFORE emitting any spill reloads for the call instruction itself. */
            uint32_t cs_lo = cs_cur;
            if (ins.is_call && cs_cur > 0u && csaves[cs_cur - 1u].inst_idx == j) {
                while (cs_lo > 0u && csaves[cs_lo - 1u].inst_idx == j) cs_lo--;
                for (uint32_t ci = cs_lo; ci < cs_cur; ++ci) {
                    MVReg sv = csaves[ci].vreg;
                    const MVRegInfo *svi = &mf->vregs.data[sv];
                    uint8_t sw = (svi->rclass == MREG_CLASS_GP)
                                 ? vreg_spill_bytes(desc, svi) : svi->byte_size;
                    PIR_VEC_PUSH(&out, minst_make_2(MI_STORE_SLOT, sw, ins.loc_idx,
                        mop_preg_use(svi->assigned_preg),
                        mop_slot((uint32_t)cold->cold_slot[sv])));
                }
            }

            /* Emit FP reloads BEFORE GP reloads so frame pass has GP scratch free for FP slot addr!
             * Among GP reloads, emit addr_tmp_gp (x16 / r11) LAST so large-offset frame lowering
             * of earlier reloads cannot clobber an already-reloaded addr_tmp_gp. */
            for (uint32_t m = 0u; m < nmapped; ++m) {
                MVReg mv = mapped_v[m];
                if (mapped_need_load[m] && mf->vregs.data[mv].rclass == MREG_CLASS_FP) {
                    emit_spill_reload(&out, mf, desc, remat_ok, remat_inst, spill_preg,
                                      mv, mapped_p[m], ins.loc_idx);
                }
            }
            for (uint32_t phase = 0u; phase < 2u; ++phase) {
                for (uint32_t m = 0u; m < nmapped; ++m) {
                    MVReg mv = mapped_v[m];
                    if (!mapped_need_load[m] || mf->vregs.data[mv].rclass != MREG_CLASS_GP) continue;
                    bool is_addr_tmp = (mapped_p[m] == addr_tmp_gp);
                    if ((phase == 1u) != is_addr_tmp) continue;
                    emit_spill_reload(&out, mf, desc, remat_ok, remat_inst, spill_preg,
                                      mv, mapped_p[m], ins.loc_idx);
                }
            }

            /* Drop trivial self-copy */
            if (!(ins.op == MI_COPY && ins.op_count == 2u &&
                  ins.ops[0].kind == MOP_PREG && ins.ops[1].kind == MOP_PREG &&
                  ins.ops[0].u.preg == ins.ops[1].u.preg)) {
                PIR_VEC_PUSH(&out, ins);
            }

            /* Emit stores for spilled defs: GP stores first (with addr_tmp_gp FIRST so subsequent
             * large-offset frame lowering cannot clobber it), then FP stores. */
            for (uint32_t phase = 0u; phase < 2u; ++phase) {
                for (uint32_t m = 0u; m < nmapped; ++m) {
                    if (!mapped_need_store[m] || mf->vregs.data[mapped_v[m]].rclass != MREG_CLASS_GP) continue;
                    bool is_addr_tmp = (mapped_p[m] == addr_tmp_gp);
                    if ((phase == 0u) != is_addr_tmp) continue;
                    emit_spill_store(&out, mf, desc, spill_preg, mapped_v[m], mapped_p[m], ins.loc_idx);
                }
            }
            for (uint32_t m = 0u; m < nmapped; ++m) {
                if (mapped_need_store[m] && mf->vregs.data[mapped_v[m]].rclass == MREG_CLASS_FP) {
                    emit_spill_store(&out, mf, desc, spill_preg, mapped_v[m], mapped_p[m], ins.loc_idx);
                }
            }

            /* Restore cold-call-split caller-saved registers immediately after this call. */
            if (cs_lo < cs_cur) {
                for (uint32_t ci = cs_lo; ci < cs_cur; ++ci) {
                    MVReg sv = csaves[ci].vreg;
                    const MVRegInfo *svi = &mf->vregs.data[sv];
                    uint8_t sw = (svi->rclass == MREG_CLASS_GP)
                                 ? vreg_spill_bytes(desc, svi) : svi->byte_size;
                    PIR_VEC_PUSH(&out, minst_make_2(MI_LOAD_SLOT, sw, ins.loc_idx,
                        mop_preg_def(svi->assigned_preg),
                        mop_slot((uint32_t)cold->cold_slot[sv])));
                }
                cs_cur = cs_lo;
            }
        }

        if (reload_insert_idx == blk->insts.len && (pre_lo < pre_hi || gap_pre_lo < gap_pre_hi)) {
            for (uint32_t gi = gap_pre_lo; gi < gap_pre_hi; ++gi) {
                MVReg gv = gap->pre_vregs[gi];
                const MVRegInfo *gvi = &mf->vregs.data[gv];
                uint8_t gw = (gvi->rclass == MREG_CLASS_GP)
                             ? vreg_spill_bytes(desc, gvi) : gvi->byte_size;
                PIR_VEC_PUSH(&out, minst_make_2(MI_STORE_SLOT, gw, reload_loc,
                    mop_preg_use(gvi->assigned_preg),
                    mop_slot((uint32_t)gap->gap_slot[gv])));
            }
            for (uint32_t ri = pre_lo; ri < pre_hi; ++ri) {
                emit_spill_reload(&out, mf, desc, remat_ok, remat_inst, spill_preg,
                                  promo->pre_entries[ri].vreg, promo->pre_entries[ri].preg,
                                  reload_loc);
            }
        }
        for (uint32_t pi = p_lo; pi < p_hi; ++pi) {
            mf->vregs.data[promo->blk_entries[pi].vreg].assigned_preg = MREG_NONE;
        }

        /* Unified intra-block spill-slot reload caching, same-slot identity store
         * elimination (with dead-reload cleanup), dead-spill-store elimination,
         * MI_COPY slot-cache propagation, and explicit callee-saved def tracking. */
        if (mf->target && mf->target->arch != PIR_ARCH_UNKNOWN) {
            PirArch fw_arch = mf->target->arch;
            FpAliasMode fp_alias = desc->fp_alias_mode;
            bool allow_evict_hoist = arch_copy_preserves_flags(fw_arch);
            enum { SC_CAP = 8 };
            uint32_t sc_cap = (uint32_t)SC_CAP;
            SpillCacheEntry sc[SC_CAP];
            EvictedSpillEntry ev[4];
            struct { bool valid; uint32_t slot_id; uint32_t inst_idx; uint8_t width; } pst[4];
            uint32_t dead_cand[8];
            uint32_t n_dead_cand = 0u;
            memset(sc, 0, sizeof(sc));
            memset(ev, 0, sizeof(ev));
            memset(pst, 0, sizeof(pst));
            uint32_t pst_next = 0u;
            uint32_t ev_next  = 0u;
            if (blk_sc_out && pred_cnt[b] == 1u && sole_pred[b] < b &&
                blk_sc_out_ok[sole_pred[b]]) {
                uint32_t sp_b = sole_pred[b];
                for (uint32_t u = 0u; u < sc_cap; ++u) {
                    if (blk_sc_out[sp_b][u].valid &&
                        (!is_ra_scratch_reg(desc, blk_sc_out[sp_b][u].reg) ||
                         (allow_pred_gp_scratch_sc && blk_sc_out[sp_b][u].reg < 32u) ||
                         (allow_pred_a64_x15_sc && blk_sc_out[sp_b][u].reg == A64_SCRATCH_GP0))) {
                        sc[u]          = blk_sc_out[sp_b][u];
                        sc[u].stamp    = 0u;
                        sc[u].load_idx = UINT32_MAX;
                    }
                }
            }
            bool seen_branch = false;
            bool clean_exit  = true;
            for (uint32_t i = 0u; i < out.len; ++i) {
                MInst *mi = &out.data[i];
                if (mi->op == MI_LOAD_SLOT && mi->op_count == 2u &&
                    !mi->is_signed && !mi->is_volatile &&
                    mi->ops[0].kind == MOP_PREG && mi->ops[1].kind == MOP_SLOT &&
                    mi->ops[1].u.slot_id < mf->slots.len &&
                    mf->slots.data[mi->ops[1].u.slot_id].is_spill) {
                    if (seen_branch) clean_exit = false;
                    uint32_t sid = mi->ops[1].u.slot_id;
                    MPReg dst = mi->ops[0].u.preg;
                    uint32_t exact_e = UINT32_MAX;
                    uint32_t copy_e  = UINT32_MAX;
                    for (uint32_t e = 0u; e < sc_cap; ++e) {
                        if (!sc[e].valid || sc[e].slot_id != sid || sc[e].width != mi->width) continue;
                        bool same_rc = ((dst >= 32u && dst < 64u) == (sc[e].reg >= 32u && sc[e].reg < 64u));
                        if (sc[e].reg == dst) {
                            exact_e = e;
                            break;
                        } else if (same_rc && (copy_e == UINT32_MAX || sc[e].stamp > sc[copy_e].stamp)) {
                            copy_e = e;
                        }
                    }
                    if (exact_e != UINT32_MAX) {
                        mi->op = MI_NOP;
                        mi->op_count = 0u;
                        sc[exact_e].stamp = i + 1u;
                        continue;
                    }
                    if (copy_e != UINT32_MAX) {
                        MPReg src = sc[copy_e].reg;
                        *mi = minst_make_2(MI_COPY, mi->width, mi->loc_idx,
                            mop_preg_def(dst), mop_preg_use(src));
                        if (track_cs) record_callee_saved_use(mf, desc, dst);
                        sc[copy_e].stamp = i + 1u;
                        for (uint32_t u = 0u; u < sc_cap; ++u) {
                            if (sc[u].valid && spill_cache_regs_overlap(fp_alias, sc[u].reg, dst)) {
                                if (allow_evict_hoist) record_evicted_sc(ev, &ev_next, &sc[u], i);
                                sc[u].valid = false;
                            }
                        }
                        uint32_t ctgt = UINT32_MAX;
                        for (uint32_t u = 0u; u < sc_cap; ++u) {
                            if (!sc[u].valid) { ctgt = u; break; }
                        }
                        if (ctgt == UINT32_MAX) {
                            for (uint32_t u = 0u; u < sc_cap; ++u) {
                                if (u == copy_e) continue;
                                if (ctgt == UINT32_MAX || sc[u].stamp < sc[ctgt].stamp) ctgt = u;
                            }
                        }
                        if (ctgt != UINT32_MAX) {
                            sc[ctgt].valid    = true;
                            sc[ctgt].slot_id  = sid;
                            sc[ctgt].reg      = dst;
                            sc[ctgt].width    = mi->width;
                            sc[ctgt].stamp    = i + 1u;
                            sc[ctgt].load_idx = UINT32_MAX;
                        }
                        continue;
                    }
                    /* Store/load-to-reload forwarding across a recent clobber of the cached
                     * source reg R: e.g. `str w0, [sp]; mov w0, #1; ldr w15, [sp]` ->
                     * `str w0, [sp]; mov w15, w0; mov w0, #1` when dst (w15) is untouched
                     * across [clob_idx, i). */
                    if (allow_evict_hoist) {
                        uint32_t best_ev = UINT32_MAX;
                        bool dst_is_gp_sc = (dst < 32u && is_ra_scratch_reg(desc, dst));
                        for (uint32_t eq = 0u; eq < 4u; ++eq) {
                            if (!ev[eq].valid || ev[eq].slot_id != sid ||
                                ev[eq].width != mi->width || ev[eq].clob_idx >= i ||
                                (i - ev[eq].clob_idx) > 6u) {
                                continue;
                            }
                            MPReg esrc = ev[eq].reg;
                            bool same_rc = ((dst >= 32u && dst < 64u) == (esrc >= 32u && esrc < 64u));
                            if (!same_rc || spill_cache_regs_overlap(fp_alias, dst, esrc)) continue;
                            if (best_ev != UINT32_MAX && ev[eq].clob_idx <= ev[best_ev].clob_idx) {
                                continue;
                            }
                            bool ok_hoist = true;
                            for (uint32_t m = ev[eq].clob_idx; m < i; ++m) {
                                const MInst *mk = &out.data[m];
                                if (mk->op == MI_NOP) continue;
                                if (mk->is_call || mk->is_volatile || mopcode_is_ret(mk->op) ||
                                    minst_invalidates_spill_cache(mk, fw_arch) ||
                                    minst_has_implicit_reg_touch(mk, fw_arch, dst)) {
                                    ok_hoist = false;
                                    break;
                                }
                                if (dst_is_gp_sc) {
                                    if (minst_clobbers_scratches(mf, desc, mk, mf->target, frame_est,
                                                                 has_overaligned_slot, t2_small_gp_frame,
                                                                 t2_small_fp_frame)) {
                                        ok_hoist = false;
                                        break;
                                    }
                                    if ((mk->op == MI_LOAD_SLOT || mk->op == MI_STORE_SLOT) &&
                                        mk->op_count >= 2u && mk->ops[0].kind == MOP_PREG) {
                                        bool mk_fp = (mk->ops[0].u.preg >= 32u && mk->ops[0].u.preg < 64u);
                                        if (!slot_access_is_direct(mf, desc, frame_est,
                                                                   has_overaligned_slot, mk_fp, mk->width)) {
                                            ok_hoist = false;
                                            break;
                                        }
                                    }
                                }
                                for (uint8_t oi = 0u; oi < mk->op_count; ++oi) {
                                    MOperandKind okind = mk->ops[oi].kind;
                                    if (okind == MOP_BLOCK || okind == MOP_JTABLE) {
                                        ok_hoist = false;
                                        break;
                                    }
                                    if (okind == MOP_SLOT && mk->op == MI_STORE_SLOT &&
                                        mk->ops[oi].u.slot_id == sid) {
                                        ok_hoist = false;
                                        break;
                                    }
                                    if (okind == MOP_PREG &&
                                        spill_cache_regs_overlap(fp_alias, mk->ops[oi].u.preg, dst)) {
                                        ok_hoist = false;
                                        break;
                                    }
                                }
                                if (!ok_hoist) break;
                            }
                            if (ok_hoist) best_ev = eq;
                        }
                        if (best_ev != UINT32_MAX) {
                            uint32_t cidx = ev[best_ev].clob_idx;
                            MPReg    esrc = ev[best_ev].reg;
                            uint8_t  hw   = mi->width;
                            uint32_t hloc = mi->loc_idx;
                            memmove(&out.data[cidx + 1u], &out.data[cidx],
                                    (size_t)(i - cidx) * sizeof(MInst));
                            out.data[cidx] = minst_make_2(MI_COPY, hw, hloc,
                                mop_preg_def(dst), mop_preg_use(esrc));
                            for (uint32_t p = 0u; p < 4u; ++p) {
                                if (pst[p].valid && pst[p].inst_idx >= cidx && pst[p].inst_idx < i) {
                                    pst[p].inst_idx++;
                                }
                            }
                            for (uint32_t u = 0u; u < sc_cap; ++u) {
                                if (sc[u].valid && sc[u].load_idx != UINT32_MAX &&
                                    sc[u].load_idx >= cidx && sc[u].load_idx < i) {
                                    sc[u].load_idx++;
                                }
                            }
                            for (uint32_t dc = 0u; dc < n_dead_cand; ++dc) {
                                if (dead_cand[dc] >= cidx && dead_cand[dc] < i) {
                                    dead_cand[dc]++;
                                }
                            }
                            ev[best_ev].valid = false;
                            for (uint32_t eq = 0u; eq < 4u; ++eq) {
                                if (!ev[eq].valid) continue;
                                if (spill_cache_regs_overlap(fp_alias, ev[eq].reg, dst)) {
                                    ev[eq].valid = false;
                                } else if (ev[eq].clob_idx >= cidx && ev[eq].clob_idx < i) {
                                    ev[eq].clob_idx++;
                                }
                            }
                            if (track_cs) record_callee_saved_use(mf, desc, dst);
                            for (uint32_t u = 0u; u < sc_cap; ++u) {
                                if (sc[u].valid && spill_cache_regs_overlap(fp_alias, sc[u].reg, dst)) {
                                    sc[u].valid = false;
                                }
                            }
                            uint32_t htgt = UINT32_MAX;
                            for (uint32_t u = 0u; u < sc_cap; ++u) {
                                if (!sc[u].valid) { htgt = u; break; }
                            }
                            if (htgt == UINT32_MAX) {
                                htgt = 0u;
                                for (uint32_t u = 1u; u < sc_cap; ++u) {
                                    if (sc[u].stamp < sc[htgt].stamp) htgt = u;
                                }
                            }
                            sc[htgt].valid    = true;
                            sc[htgt].slot_id  = sid;
                            sc[htgt].reg      = dst;
                            sc[htgt].width    = hw;
                            sc[htgt].stamp    = i + 1u;
                            sc[htgt].load_idx = UINT32_MAX;
                            continue;
                        }
                    }
                    if (track_cs) record_callee_saved_use(mf, desc, dst);
                    for (uint32_t p = 0u; p < 4u; ++p) {
                        if (pst[p].valid && pst[p].slot_id == sid) pst[p].valid = false;
                    }
                    bool dst_is_fp = (dst >= 32u && dst < 64u);
                    bool safe_ld = slot_access_is_direct(mf, desc, frame_est,
                                                         has_overaligned_slot, dst_is_fp, mi->width);
                    for (uint32_t u = 0u; u < sc_cap; ++u) {
                        if (sc[u].valid &&
                            (spill_cache_regs_overlap(fp_alias, sc[u].reg, dst) ||
                             (!safe_ld &&
                              (sc[u].reg == GP_SCRATCH[0] || sc[u].reg == GP_SCRATCH[1] ||
                               sc[u].reg == GP_SCRATCH[2])))) {
                            if (allow_evict_hoist) record_evicted_sc(ev, &ev_next, &sc[u], i);
                            sc[u].valid = false;
                        }
                    }
                    uint32_t tgt = UINT32_MAX;
                    for (uint32_t u = 0u; u < sc_cap; ++u) {
                        if (!sc[u].valid) { tgt = u; break; }
                    }
                    if (tgt == UINT32_MAX) {
                        tgt = 0u;
                        for (uint32_t u = 1u; u < sc_cap; ++u) {
                            if (sc[u].stamp < sc[tgt].stamp) tgt = u;
                        }
                    }
                    sc[tgt].valid    = true;
                    sc[tgt].slot_id  = sid;
                    sc[tgt].reg      = dst;
                    sc[tgt].width    = mi->width;
                    sc[tgt].stamp    = i + 1u;
                    sc[tgt].load_idx = i;
                    continue;
                }
                if (mi->op == MI_STORE_SLOT && mi->op_count == 2u && !mi->is_volatile &&
                    mi->ops[0].kind == MOP_PREG && mi->ops[1].kind == MOP_SLOT &&
                    mi->ops[1].u.slot_id < mf->slots.len &&
                    mf->slots.data[mi->ops[1].u.slot_id].is_spill) {
                    if (seen_branch) clean_exit = false;
                    uint32_t sid = mi->ops[1].u.slot_id;
                    MPReg src = mi->ops[0].u.preg;

                    /* Same-slot identity store elimination: if src already holds the exact
                     * unmodified contents of spill slot sid (same width), this store is a no-op. */
                    uint32_t id_e = UINT32_MAX;
                    for (uint32_t e = 0u; e < sc_cap; ++e) {
                        if (sc[e].valid && sc[e].slot_id == sid &&
                            sc[e].reg == src && sc[e].width == mi->width) {
                            id_e = e;
                            break;
                        }
                    }
                    if (id_e != UINT32_MAX) {
                        mi->op       = MI_NOP;
                        mi->op_count = 0u;
                        sc[id_e].stamp = i + 1u;
                        if (sc[id_e].load_idx != UINT32_MAX && n_dead_cand < 8u) {
                            bool dup_dc = false;
                            for (uint32_t dc = 0u; dc < n_dead_cand; ++dc) {
                                if (dead_cand[dc] == sc[id_e].load_idx) { dup_dc = true; break; }
                            }
                            if (!dup_dc) dead_cand[n_dead_cand++] = sc[id_e].load_idx;
                        }
                        continue;
                    }

                    uint32_t ptgt = UINT32_MAX;
                    for (uint32_t p = 0u; p < 4u; ++p) {
                        if (pst[p].valid && pst[p].slot_id == sid) {
                            if (mi->width >= pst[p].width) {
                                out.data[pst[p].inst_idx].op       = MI_NOP;
                                out.data[pst[p].inst_idx].op_count = 0u;
                            }
                            ptgt = p;
                            break;
                        }
                    }
                    if (ptgt == UINT32_MAX) {
                        for (uint32_t p = 0u; p < 4u; ++p) {
                            if (!pst[p].valid) { ptgt = p; break; }
                        }
                        if (ptgt == UINT32_MAX) {
                            ptgt = pst_next;
                            pst_next = (pst_next + 1u) & 3u;
                        }
                    }
                    pst[ptgt].valid    = true;
                    pst[ptgt].slot_id  = sid;
                    pst[ptgt].inst_idx = i;
                    pst[ptgt].width    = mi->width;
                    for (uint32_t eq = 0u; eq < 4u; ++eq) {
                        if (ev[eq].valid && ev[eq].slot_id == sid) ev[eq].valid = false;
                    }

                    bool src_is_fp = (src >= 32u && src < 64u);
                    bool safe_st = slot_access_is_direct(mf, desc, frame_est,
                                                         has_overaligned_slot, src_is_fp, mi->width);
                    if (!safe_st) {
                        for (uint32_t u = 0u; u < sc_cap; ++u) {
                            if (sc[u].valid && sc[u].reg != src &&
                                (sc[u].reg == GP_SCRATCH[0] || sc[u].reg == GP_SCRATCH[1] ||
                                 sc[u].reg == GP_SCRATCH[2])) {
                                sc[u].valid = false;
                            }
                        }
                    }
                    uint32_t tgt = UINT32_MAX;
                    for (uint32_t u = 0u; u < sc_cap; ++u) {
                        if (sc[u].valid && sc[u].slot_id == sid) {
                            if (tgt == UINT32_MAX) tgt = u;
                            else sc[u].valid = false;
                        }
                    }
                    if (tgt == UINT32_MAX) {
                        for (uint32_t u = 0u; u < sc_cap; ++u) {
                            if (!sc[u].valid) { tgt = u; break; }
                        }
                        if (tgt == UINT32_MAX) {
                            tgt = 0u;
                            for (uint32_t u = 1u; u < sc_cap; ++u) {
                                if (sc[u].stamp < sc[tgt].stamp) tgt = u;
                            }
                        }
                    }
                    sc[tgt].valid    = true;
                    sc[tgt].slot_id  = sid;
                    sc[tgt].reg      = src;
                    sc[tgt].width    = mi->width;
                    sc[tgt].stamp    = i + 1u;
                    sc[tgt].load_idx = UINT32_MAX;
                    continue;
                }
                bool has_cf_op  = false;
                bool has_def_op = false;
                for (uint8_t k = 0u; k < mi->op_count; ++k) {
                    if (mi->ops[k].kind == MOP_SLOT) {
                        uint32_t rsid = mi->ops[k].u.slot_id;
                        for (uint32_t p = 0u; p < 4u; ++p) {
                            if (pst[p].valid && pst[p].slot_id == rsid) pst[p].valid = false;
                        }
                        if (mi->op == MI_STORE_SLOT) {
                            for (uint32_t u = 0u; u < sc_cap; ++u) {
                                if (sc[u].valid && sc[u].slot_id == rsid) sc[u].valid = false;
                            }
                            for (uint32_t eq = 0u; eq < 4u; ++eq) {
                                if (ev[eq].valid && ev[eq].slot_id == rsid) ev[eq].valid = false;
                            }
                        }
                    } else if (mi->ops[k].kind == MOP_BLOCK || mi->ops[k].kind == MOP_JTABLE) {
                        has_cf_op = true;
                    } else if (mi->ops[k].kind == MOP_PREG && mi->ops[k].is_def) {
                        has_def_op = true;
                        if (track_cs) record_callee_saved_use(mf, desc, mi->ops[k].u.preg);
                    }
                }
                bool inv_sc = mi->is_volatile || minst_invalidates_spill_cache(mi, fw_arch);
                bool clob_sc = minst_clobbers_scratches(mf, desc, mi, mf->target, frame_est,
                                                        has_overaligned_slot, t2_small_gp_frame,
                                                        t2_small_fp_frame);
                if (seen_branch && (has_def_op || mi->is_call || inv_sc || clob_sc ||
                                    mi->op == MI_LOAD_SLOT || mi->op == MI_STORE_SLOT)) {
                    clean_exit = false;
                }
                if (has_cf_op || mopcode_is_ret(mi->op)) {
                    seen_branch = true;
                }
                if (mi->is_call || has_cf_op || inv_sc) {
                    for (uint32_t p = 0u; p < 4u; ++p) pst[p].valid = false;
                    for (uint32_t eq = 0u; eq < 4u; ++eq) ev[eq].valid = false;
                }
                if (mopcode_is_ret(mi->op)) {
                    for (uint32_t eq = 0u; eq < 4u; ++eq) ev[eq].valid = false;
                }
                if (inv_sc) {
                    for (uint32_t u = 0u; u < sc_cap; ++u) sc[u].valid = false;
                    continue;
                }
                if (clob_sc) {
                    for (uint32_t u = 0u; u < sc_cap; ++u) {
                        if (sc[u].valid &&
                            (sc[u].reg == GP_SCRATCH[0] || sc[u].reg == GP_SCRATCH[1] ||
                             sc[u].reg == GP_SCRATCH[2])) {
                            if (allow_evict_hoist) record_evicted_sc(ev, &ev_next, &sc[u], i);
                            sc[u].valid = false;
                        }
                    }
                }
                /* Propagate cached spill-slot provenance through pure MI_COPY dst, src. */
                if (mi->op == MI_COPY && mi->op_count == 2u &&
                    mi->ops[0].kind == MOP_PREG && mi->ops[0].is_def && !mi->ops[0].is_use &&
                    mi->ops[1].kind == MOP_PREG && mi->ops[1].is_use && !mi->ops[1].is_def) {
                    MPReg cdst = mi->ops[0].u.preg;
                    MPReg csrc = mi->ops[1].u.preg;
                    uint32_t src_e = UINT32_MAX;
                    if (cdst != csrc &&
                        ((cdst >= 32u && cdst < 64u) == (csrc >= 32u && csrc < 64u))) {
                        for (uint32_t u = 0u; u < sc_cap; ++u) {
                            if (sc[u].valid && sc[u].reg == csrc && sc[u].width == mi->width &&
                                (src_e == UINT32_MAX || sc[u].stamp > sc[src_e].stamp)) {
                                src_e = u;
                            }
                        }
                    }
                    uint32_t src_sid = (src_e != UINT32_MAX) ? sc[src_e].slot_id : 0u;
                    for (uint32_t u = 0u; u < sc_cap; ++u) {
                        if (sc[u].valid && spill_cache_regs_overlap(fp_alias, sc[u].reg, cdst)) {
                            if (allow_evict_hoist) record_evicted_sc(ev, &ev_next, &sc[u], i);
                            sc[u].valid = false;
                        }
                    }
                    if (src_e != UINT32_MAX && !spill_cache_regs_overlap(fp_alias, cdst, csrc)) {
                        uint32_t ctgt = UINT32_MAX;
                        for (uint32_t u = 0u; u < sc_cap; ++u) {
                            if (!sc[u].valid) { ctgt = u; break; }
                        }
                        if (ctgt == UINT32_MAX) {
                            for (uint32_t u = 0u; u < sc_cap; ++u) {
                                if (u == src_e) continue;
                                if (ctgt == UINT32_MAX || sc[u].stamp < sc[ctgt].stamp) ctgt = u;
                            }
                        }
                        if (ctgt != UINT32_MAX) {
                            sc[ctgt].valid    = true;
                            sc[ctgt].slot_id  = src_sid;
                            sc[ctgt].reg      = cdst;
                            sc[ctgt].width    = mi->width;
                            sc[ctgt].stamp    = i + 1u;
                            sc[ctgt].load_idx = UINT32_MAX;
                        }
                    }
                    continue;
                }
                for (uint8_t k = 0u; k < mi->op_count; ++k) {
                    if (mi->ops[k].kind == MOP_PREG && mi->ops[k].is_def) {
                        MPReg dp = mi->ops[k].u.preg;
                        for (uint32_t u = 0u; u < sc_cap; ++u) {
                            if (sc[u].valid && spill_cache_regs_overlap(fp_alias, sc[u].reg, dp)) {
                                if (allow_evict_hoist) record_evicted_sc(ev, &ev_next, &sc[u], i);
                                sc[u].valid = false;
                            }
                        }
                    }
                }
            }
            /* Dead-reload cleanup for reloads whose matching identity store was eliminated. */
            for (uint32_t dc = 0u; dc < n_dead_cand; ++dc) {
                uint32_t li = dead_cand[dc];
                if (li >= out.len) continue;
                MInst *ld = &out.data[li];
                if (ld->op != MI_LOAD_SLOT || ld->op_count != 2u ||
                    ld->ops[0].kind != MOP_PREG || ld->ops[1].kind != MOP_SLOT) {
                    continue;
                }
                MPReg r = ld->ops[0].u.preg;
                uint8_t lw = ld->width;
                bool r_is_scratch = is_ra_scratch_reg(desc, r);
                bool r_dead  = false;
                bool blocked = false;
                for (uint32_t k = li + 1u; k < out.len; ++k) {
                    const MInst *nk = &out.data[k];
                    if (nk->op == MI_NOP) continue;
                    bool uses_r = false;
                    bool pure_def_r = false;
                    for (uint8_t oi = 0u; oi < nk->op_count; ++oi) {
                        if (nk->ops[oi].kind == MOP_PREG) {
                            MPReg op_r = nk->ops[oi].u.preg;
                            if (nk->ops[oi].is_use && spill_cache_regs_overlap(fp_alias, op_r, r)) {
                                uses_r = true;
                            }
                            if (nk->ops[oi].is_def && !nk->ops[oi].is_use && op_r == r) {
                                pure_def_r = true;
                            }
                        }
                    }
                    if (uses_r || nk->is_call || nk->is_volatile || mopcode_is_ret(nk->op) ||
                        minst_invalidates_spill_cache(nk, fw_arch)) {
                        blocked = true;
                        break;
                    }
                    if (pure_def_r && nk->width >= lw) {
                        r_dead = true;
                        break;
                    }
                    if (!r_is_scratch &&
                        nk->op != MI_LOAD_SLOT && nk->op != MI_STORE_SLOT && nk->op != MI_COPY) {
                        blocked = true;
                        break;
                    }
                }
                if (!r_dead && !blocked && r_is_scratch) {
                    r_dead = true;
                }
                if (r_dead) {
                    ld->op       = MI_NOP;
                    ld->op_count = 0u;
                    for (uint32_t u = 0u; u < sc_cap; ++u) {
                        if (sc[u].valid && sc[u].load_idx == li) sc[u].valid = false;
                    }
                }
            }
            if (blk_sc_out && clean_exit) {
                for (uint32_t u = 0u; u < sc_cap; ++u) {
                    if (!sc[u].valid) continue;
                    bool keep_out = !is_ra_scratch_reg(desc, sc[u].reg) ||
                                    (allow_pred_gp_scratch_sc && sc[u].reg < 32u);
                    if (!keep_out && allow_pred_a64_x15_sc && b > 0u &&
                        sc[u].reg == A64_SCRATCH_GP0 && sc[u].load_idx != UINT32_MAX) {
                        /* On ARM64, x15 from MI_LOAD_SLOT is never clobbered by frame
                         * lowering or branch veneers (which only use x16/x17); ensure no
                         * trailing MI_COPY/MOV_RR reads x15 so arm64_frame Pass 5a-1 cannot
                         * retarget the load away from x15. */
                        keep_out = true;
                        for (uint32_t k_a = sc[u].load_idx + 1u; k_a < out.len; ++k_a) {
                            const MInst *nka = &out.data[k_a];
                            if ((nka->op == MI_COPY || nka->op == MI_A64_MOV_RR) &&
                                nka->op_count == 2u &&
                                nka->ops[1].kind == MOP_PREG &&
                                nka->ops[1].u.preg == A64_SCRATCH_GP0) {
                                keep_out = false;
                                break;
                            }
                        }
                    }
                    if (keep_out) {
                        blk_sc_out[b][u] = sc[u];
                    }
                }
                blk_sc_out_ok[b] = 1u;
            }
        } else if (track_cs) {
            for (uint32_t i = 0u; i < out.len; ++i) {
                const MInst *mi = &out.data[i];
                for (uint8_t k = 0u; k < mi->op_count; ++k) {
                    if (mi->ops[k].kind == MOP_PREG && mi->ops[k].is_def) {
                        record_callee_saved_use(mf, desc, mi->ops[k].u.preg);
                    }
                }
            }
        }

        PIR_VEC_FREE(&blk->insts);
        blk->insts = out;
    }
    free(cs_live);
    free(csaves);
    free(pred_cnt);
    free(sole_pred);
    free(blk_sc_out_ok);
    free(blk_sc_out);
    return true;
}

#ifdef PIR_VERIFY_ALL
static bool verify_mir_common(const MFunc *mf, bool post_ra, PirDiag *diag) {
    const ArchRegDesc *vdesc = get_base_arch_reg_desc(mf);
    uint32_t nb = mf->blocks.len;
    uint32_t nv = mf->vregs.len;
    uint32_t ns = mf->slots.len;
    uint32_t nj = mf->jtables.len;
    uint32_t np = mf->pcopies.len;

    for (uint32_t b = 0u; b < nb; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t s = 0u; s < blk->succs.len; ++s) {
            if (blk->succs.data[s] >= nb) {
                pir_diag_error(diag, 0u, 0u, "MIR verifier: invalid succ block %u", blk->succs.data[s]);
                return false;
            }
        }
        for (uint32_t p = 0u; p < blk->preds.len; ++p) {
            if (blk->preds.data[p] >= nb) {
                pir_diag_error(diag, 0u, 0u, "MIR verifier: invalid pred block %u", blk->preds.data[p]);
                return false;
            }
        }
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const MInst *ins = &blk->insts.data[j];
            if (ins->op_count > MINST_MAX_OPS) {
                pir_diag_error(diag, 0u, 0u, "MIR verifier: op_count %u exceeds max", (unsigned)ins->op_count);
                return false;
            }
            if (ins->op == MI_PCOPY) {
                if (post_ra) {
                    pir_diag_error(diag, 0u, 0u, "MIR verifier (post-RA): MI_PCOPY survived regalloc");
                    return false;
                }
                if (ins->aux_id >= np) {
                    pir_diag_error(diag, 0u, 0u, "MIR verifier: invalid pcopy bundle %u", ins->aux_id);
                    return false;
                }
                const MPCopyBundle *pc = &mf->pcopies.data[ins->aux_id];
                for (uint32_t k = 0u; k < pc->count; ++k) {
                    if (pc->entries[k].dst >= nv ||
                        (!pc->entries[k].src_is_imm && pc->entries[k].src >= nv)) {
                        pir_diag_error(diag, 0u, 0u, "MIR verifier: out-of-range vreg in MI_PCOPY");
                        return false;
                    }
                    for (uint32_t m = 0u; m < k; ++m) {
                        if (pc->entries[m].dst == pc->entries[k].dst) {
                            pir_diag_error(diag, 0u, 0u, "MIR verifier: duplicate dst vreg in MI_PCOPY");
                            return false;
                        }
                    }
                }
                continue;
            }
            for (uint8_t k = 0u; k < ins->op_count; ++k) {
                const MOperand *op = &ins->ops[k];
                switch (op->kind) {
                    case MOP_NONE:
                    case MOP_IMM:
                    case MOP_SYM:
                    case MOP_COND:
                        break;
                    case MOP_VREG:
                        if (post_ra) {
                            pir_diag_error(diag, 0u, 0u, "MIR verifier (post-RA): MOP_VREG survived regalloc");
                            return false;
                        }
                        if (op->u.vreg >= nv) {
                            pir_diag_error(diag, 0u, 0u, "MIR verifier: vreg %u out of range", op->u.vreg);
                            return false;
                        }
                        break;
                    case MOP_PREG: {
                        if (op->u.preg >= 64u || (vdesc->valid_preg_mask & REG_BIT(op->u.preg)) == 0u) {
                            pir_diag_error(diag, 0u, 0u, "MIR verifier: preg %u out of range", (unsigned)op->u.preg);
                            return false;
                        }
                        break;
                    }
                    case MOP_BLOCK:
                        if (op->u.block_id >= nb) {
                            pir_diag_error(diag, 0u, 0u, "MIR verifier: block %u out of range", op->u.block_id);
                            return false;
                        }
                        break;
                    case MOP_SLOT:
                        if (op->u.slot_id >= ns) {
                            pir_diag_error(diag, 0u, 0u, "MIR verifier: slot %u out of range", op->u.slot_id);
                            return false;
                        }
                        break;
                    case MOP_JTABLE:
                        if (op->u.jtable_id >= nj) {
                            pir_diag_error(diag, 0u, 0u, "MIR verifier: jtable %u out of range", op->u.jtable_id);
                            return false;
                        }
                        break;
                }
            }
        }
    }
    for (uint32_t j = 0u; j < nj; ++j) {
        const MJTable *jt = &mf->jtables.data[j];
        if (jt->default_blk >= nb) {
            pir_diag_error(diag, 0u, 0u, "MIR verifier: jtable default block %u out of range",
                           jt->default_blk);
            return false;
        }
        for (uint32_t k = 0u; k < jt->num_entries; ++k) {
            if (jt->targets[k] >= nb) {
                pir_diag_error(diag, 0u, 0u, "MIR verifier: jtable target block %u out of range",
                               jt->targets[k]);
                return false;
            }
        }
    }
    return true;
}

bool pir_mir_verify_pre_ra(const MFunc *mf, PirDiag *diag) {
    return verify_mir_common(mf, false, diag);
}

bool pir_mir_verify_post_ra(const MFunc *mf, PirDiag *diag) {
    return verify_mir_common(mf, true, diag);
}
#endif

/* =========================================================================
 * Public Entry Point
 * ========================================================================= */

static bool t2_is_vfp_imm32(uint64_t bits) {
    switch ((uint32_t)(bits & 0xFFFFFFFFu)) {
        case 0x3F800000u: case 0xBF800000u: /*  1.0, -1.0 */
        case 0x40000000u: case 0xC0000000u: /*  2.0, -2.0 */
        case 0x3F000000u: case 0xBF000000u: /*  0.5, -0.5 */
        case 0x40400000u: case 0xC0400000u: /*  3.0, -3.0 */
        case 0x40800000u: case 0xC0800000u: /*  4.0, -4.0 */
        case 0x3E800000u: case 0xBE800000u: /* 0.25,-0.25 */
            return true;
        default:
            return false;
    }
}

static bool minst_is_call_op(const MInst *ins) {
    if (ins->is_call) return true;
    MOpcode op = ins->op;
    return op == MI_A64_BL || op == MI_A64_BLR ||
           op == MI_X64_CALL || op == MI_X64_CALL_IND ||
           op == MI_RV32_CALL || op == MI_RV32_CALL_IND ||
           op == MI_PPC_CALL || op == MI_PPC_CALL_IND ||
           op == MI_AVR_CALL || op == MI_AVR_ICALL ||
           op == MI_T2_CALL || op == MI_T2_CALL_IND;
}

static MOpcode mblk_last_non_nop_op(const MBlock *blk) {
    for (uint32_t j = blk->insts.len; j > 0u; --j) {
        MOpcode op = blk->insts.data[j - 1u].op;
        if (op != MI_NOP) return op;
    }
    return MI_NOP;
}

static bool layout_dom_dominates(const uint32_t *idom, const uint32_t *rpo_num,
                                 uint32_t a, uint32_t b) {
    uint32_t cur = b;
    while (rpo_num[cur] > rpo_num[a]) {
        uint32_t next = idom[cur];
        if (next == cur || next == UINT32_MAX) return false;
        cur = next;
    }
    return cur == a;
}

/* Post-RA block layout:
 *   1. Exit post-dominance outlining: seed trap/noreturn/cold-sink blocks and expand
 *      to fixed point whenever all successors of a block are in exit.
 *   2. Static branch likelihood in backward postorder (blDEFAULT < blCALL < blRET < blEXIT),
 *      preferring loop-stay edges for 2-succ blocks inside loops, else smaller certain/local.
 *   3. Go-style topological fallthrough ordering starting at entry block 0 (unscheduled
 *      likely succ -> zerodegree LIFO -> succs LIFO -> remaining non-exit -> exit last).
 *   4. Post-RA general loop rotation (innermost-first, skipping irreducible loops) placing
 *      an in-loop single-succ latch immediately before its header when sound. */
static void mfunc_layout_blocks(MFunc *mf) {
    uint32_t nb = mf->blocks.len;
    if (nb < 3u) return;

    /* Guard against implicit fallthroughs on any target: every non-final block with
     * successors must end in an explicit unconditional terminator before permuting. */
    for (uint32_t b = 0u; b + 1u < nb; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        if (blk->succs.len == 0u) continue;
        if (!mopcode_is_uncond_term(mblk_last_non_nop_op(blk))) return;
    }

    /* 1. Iterative DFS from entry block 0: reachability, postorder, tin/tout. */
    uint8_t  *reach   = (uint8_t *)calloc((size_t)nb, sizeof(uint8_t));
    uint32_t *po      = (uint32_t *)malloc((size_t)nb * sizeof(uint32_t));
    uint32_t *rpo_num = (uint32_t *)malloc((size_t)nb * sizeof(uint32_t));
    uint32_t *tin     = (uint32_t *)calloc((size_t)nb, sizeof(uint32_t));
    uint32_t *tout    = (uint32_t *)calloc((size_t)nb, sizeof(uint32_t));
    uint32_t *stk     = (uint32_t *)malloc((size_t)nb * sizeof(uint32_t));
    uint32_t *stk_si  = (uint32_t *)malloc((size_t)nb * sizeof(uint32_t));
    if (!reach || !po || !rpo_num || !tin || !tout || !stk || !stk_si) abort();

    uint32_t po_len = 0u, sp = 0u, dfs_timer = 0u;
    reach[0] = 1u;
    tin[0]   = ++dfs_timer;
    stk[0]   = 0u;
    stk_si[0] = 0u;
    sp = 1u;
    while (sp > 0u) {
        uint32_t b = stk[sp - 1u];
        const MBlock *blk = &mf->blocks.data[b];
        if (stk_si[sp - 1u] < blk->succs.len) {
            uint32_t s = blk->succs.data[stk_si[sp - 1u]++];
            if (s < nb && !reach[s]) {
                reach[s]   = 1u;
                tin[s]     = ++dfs_timer;
                stk[sp]    = s;
                stk_si[sp] = 0u;
                sp++;
            }
        } else {
            tout[b] = dfs_timer;
            po[po_len++] = b;
            sp--;
        }
    }
    free(stk_si);
    if (po_len < 2u) {
        free(reach); free(po); free(rpo_num); free(tin); free(tout); free(stk);
        return;
    }

    for (uint32_t b = 0u; b < nb; ++b) rpo_num[b] = UINT32_MAX;
    for (uint32_t i = 0u; i < po_len; ++i) rpo_num[po[po_len - 1u - i]] = i;

    /* 2. Cooper-Harvey-Kennedy iterative dominators + natural loops + irreducibility. */
    uint32_t *idom = (uint32_t *)malloc((size_t)nb * sizeof(uint32_t));
    uint32_t *b2l  = (uint32_t *)malloc((size_t)nb * sizeof(uint32_t));
    if (!idom || !b2l) abort();
    for (uint32_t b = 0u; b < nb; ++b) {
        idom[b] = UINT32_MAX;
        b2l[b]  = UINT32_MAX;
    }
    idom[0] = 0u;
    for (bool changed = true; changed; ) {
        changed = false;
        for (uint32_t idx = po_len - 1u; idx > 0u; --idx) {
            uint32_t b = po[idx - 1u];
            if (b == 0u) continue;
            const MBlock *blk = &mf->blocks.data[b];
            uint32_t new_idom = UINT32_MAX;
            for (uint32_t pi = 0u; pi < blk->preds.len; ++pi) {
                uint32_t p = blk->preds.data[pi];
                if (p >= nb || !reach[p] || idom[p] == UINT32_MAX) continue;
                if (new_idom == UINT32_MAX) {
                    new_idom = p;
                } else {
                    uint32_t f1 = p, f2 = new_idom;
                    while (f1 != f2) {
                        while (rpo_num[f1] > rpo_num[f2]) f1 = idom[f1];
                        while (rpo_num[f2] > rpo_num[f1]) f2 = idom[f2];
                    }
                    new_idom = f1;
                }
            }
            if (new_idom != UINT32_MAX && idom[b] != new_idom) {
                idom[b] = new_idom;
                changed = true;
            }
        }
    }

    enum { MAX_LAYOUT_LOOPS = 256u };
    bool      has_irreducible = false;
    uint32_t  n_loops = 0u;
    uint32_t  loop_hdr[MAX_LAYOUT_LOOPS];
    uint32_t  loop_sz[MAX_LAYOUT_LOOPS];
    uint32_t  loop_outer[MAX_LAYOUT_LOOPS];
    uint32_t *hdr_to_loop = (uint32_t *)malloc((size_t)nb * sizeof(uint32_t));
    uint8_t  *loop_body   = NULL;
    if (!hdr_to_loop) abort();
    for (uint32_t b = 0u; b < nb; ++b) hdr_to_loop[b] = UINT32_MAX;

    /* Detect DFS retreating edges: non-dominating retreating edge implies irreducible loop. */
    for (uint32_t i = 0u; i < po_len; ++i) {
        uint32_t u = po[i];
        const MBlock *ublk = &mf->blocks.data[u];
        for (uint32_t si = 0u; si < ublk->succs.len; ++si) {
            uint32_t v = ublk->succs.data[si];
            if (v >= nb || !reach[v]) continue;
            bool is_dom = layout_dom_dominates(idom, rpo_num, v, u);
            if (!is_dom) {
                if (tin[v] <= tin[u] && tout[u] <= tout[v]) has_irreducible = true;
                continue;
            }
            uint32_t li = hdr_to_loop[v];
            if (li == UINT32_MAX) {
                if (n_loops >= MAX_LAYOUT_LOOPS) {
                    has_irreducible = true;
                    continue;
                }
                if (!loop_body) {
                    loop_body = (uint8_t *)calloc((size_t)MAX_LAYOUT_LOOPS * (size_t)nb, sizeof(uint8_t));
                    if (!loop_body) abort();
                }
                li = n_loops++;
                hdr_to_loop[v] = li;
                loop_hdr[li]   = v;
                loop_sz[li]    = 0u;
                loop_outer[li] = UINT32_MAX;
                loop_body[(size_t)li * nb + v] = 1u;
            }
            uint8_t *lb = &loop_body[(size_t)li * nb];
            sp = 0u;
            if (!lb[u]) {
                lb[u] = 1u;
                stk[sp++] = u;
            }
            while (sp > 0u) {
                uint32_t cur = stk[--sp];
                const MBlock *cblk = &mf->blocks.data[cur];
                for (uint32_t pi = 0u; pi < cblk->preds.len; ++pi) {
                    uint32_t p = cblk->preds.data[pi];
                    if (p < nb && reach[p] && !lb[p]) {
                        lb[p] = 1u;
                        stk[sp++] = p;
                    }
                }
            }
        }
    }
    free(tin);
    free(tout);
    free(idom);
    free(rpo_num);
    free(hdr_to_loop);

    /* Order loops outer-to-inner (descending size), compute loop_outer and b2l. */
    uint32_t lorder[MAX_LAYOUT_LOOPS];
    for (uint32_t li = 0u; li < n_loops; ++li) {
        const uint8_t *lb = &loop_body[(size_t)li * nb];
        uint32_t sz = 0u;
        for (uint32_t b = 0u; b < nb; ++b) {
            if (lb[b]) sz++;
        }
        loop_sz[li] = sz;
        lorder[li]  = li;
    }
    for (uint32_t i = 1u; i < n_loops; ++i) {
        uint32_t key = lorder[i];
        uint32_t j = i;
        while (j > 0u) {
            uint32_t prev = lorder[j - 1u];
            if (loop_sz[prev] > loop_sz[key] ||
                (loop_sz[prev] == loop_sz[key] && loop_hdr[prev] < loop_hdr[key])) {
                break;
            }
            lorder[j] = prev;
            j--;
        }
        lorder[j] = key;
    }
    for (uint32_t oi = 0u; oi < n_loops; ++oi) {
        uint32_t li = lorder[oi];
        uint32_t h  = loop_hdr[li];
        uint32_t enc = UINT32_MAX;
        for (uint32_t oj = 0u; oj < oi; ++oj) {
            uint32_t lj = lorder[oj];
            if (loop_body[(size_t)lj * nb + h] &&
                (enc == UINT32_MAX || loop_sz[lj] < loop_sz[enc])) {
                enc = lj;
            }
        }
        loop_outer[li] = enc;
        const uint8_t *lb = &loop_body[(size_t)li * nb];
        for (uint32_t b = 0u; b < nb; ++b) {
            if (lb[b]) b2l[b] = li;
        }
    }
    free(loop_body);

    /* 3. Exit post-dominance set: seed trap/noreturn/cold-sink blocks and expand to fixed point. */
    uint8_t *is_exit = (uint8_t *)calloc((size_t)nb, sizeof(uint8_t));
    if (!is_exit) abort();
    for (uint32_t b = 1u; b < nb; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        if (mblk_is_cold_sink(blk) || mblk_calls_noreturn_sym(blk) ||
            mopcode_is_trap(mblk_last_non_nop_op(blk))) {
            is_exit[b] = 1u;
        }
    }
    for (bool changed = true; changed; ) {
        changed = false;
        for (uint32_t b = 1u; b < nb; ++b) {
            if (is_exit[b]) continue;
            const MBlock *blk = &mf->blocks.data[b];
            if (blk->succs.len == 0u) continue;
            bool all_exit = true;
            for (uint32_t si = 0u; si < blk->succs.len; ++si) {
                uint32_t s = blk->succs.data[si];
                if (s >= nb || !is_exit[s]) { all_exit = false; break; }
            }
            if (all_exit) {
                is_exit[b] = 1u;
                changed = true;
            }
        }
    }

    /* 4. Static branch likelihood in backward postorder (Go likelyadjust.go). */
    enum { BL_DEFAULT = 0u, BL_CALL = 1u, BL_RET = 2u, BL_EXIT = 3u };
    uint8_t  *local_bl    = (uint8_t *)calloc((size_t)nb, sizeof(uint8_t));
    uint8_t  *certain_bl  = (uint8_t *)calloc((size_t)nb, sizeof(uint8_t));
    uint32_t *likely_succ = (uint32_t *)malloc((size_t)nb * sizeof(uint32_t));
    if (!local_bl || !certain_bl || !likely_succ) abort();
    for (uint32_t b = 0u; b < nb; ++b) likely_succ[b] = UINT32_MAX;

    for (uint32_t i = 0u; i < po_len; ++i) {
        uint32_t b = po[i];
        const MBlock *blk = &mf->blocks.data[b];
        if (is_exit[b]) {
            local_bl[b]   = (uint8_t)BL_EXIT;
            certain_bl[b] = (uint8_t)BL_EXIT;
            continue;
        }
        if (blk->succs.len == 0u) {
            local_bl[b]   = (uint8_t)BL_RET;
            certain_bl[b] = (uint8_t)BL_RET;
            continue;
        }
        if (blk->succs.len == 1u) {
            uint32_t s0 = blk->succs.data[0];
            certain_bl[b] = (s0 < nb) ? certain_bl[s0] : (uint8_t)BL_DEFAULT;
        } else if (blk->succs.len == 2u) {
            uint32_t s0 = blk->succs.data[0];
            uint32_t s1 = blk->succs.data[1];
            if (s0 < nb && s1 < nb) {
                certain_bl[b] = (certain_bl[s0] < certain_bl[s1]) ? certain_bl[s0] : certain_bl[s1];
                uint32_t lb = b2l[b], l0 = b2l[s0], l1 = b2l[s1];
                if (lb != UINT32_MAX && l0 != l1) {
                    if (l1 == UINT32_MAX)      likely_succ[b] = s0;
                    else if (l0 == UINT32_MAX) likely_succ[b] = s1;
                    else if (lb == l0)         likely_succ[b] = s0;
                    else if (lb == l1)         likely_succ[b] = s1;
                }
                if (likely_succ[b] == UINT32_MAX) {
                    if (certain_bl[s1] > certain_bl[s0])      likely_succ[b] = s0;
                    else if (certain_bl[s0] > certain_bl[s1]) likely_succ[b] = s1;
                    else if (local_bl[s1] > local_bl[s0])     likely_succ[b] = s0;
                    else if (local_bl[s0] > local_bl[s1])     likely_succ[b] = s1;
                }
            }
        } else {
            uint8_t min_c = (uint8_t)BL_EXIT;
            for (uint32_t si = 0u; si < blk->succs.len; ++si) {
                uint32_t s = blk->succs.data[si];
                if (s < nb && certain_bl[s] < min_c) min_c = certain_bl[s];
            }
            certain_bl[b] = min_c;
        }
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            if (minst_is_call_op(&blk->insts.data[j])) {
                local_bl[b] = (uint8_t)BL_CALL;
                if (certain_bl[b] < (uint8_t)BL_CALL) certain_bl[b] = (uint8_t)BL_CALL;
                break;
            }
        }
    }
    free(local_bl);
    free(certain_bl);
    free(po);

    /* 5. Go-style topological fallthrough ordering starting at entry block 0. */
    uint32_t total_edges = 0u;
    int32_t  *indegree  = (int32_t *)calloc((size_t)nb, sizeof(int32_t));
    uint8_t  *scheduled = (uint8_t *)calloc((size_t)nb, sizeof(uint8_t));
    uint32_t *order     = (uint32_t *)malloc((size_t)nb * sizeof(uint32_t));
    uint32_t *zd_stk    = (uint32_t *)malloc((size_t)nb * sizeof(uint32_t));
    if (!indegree || !scheduled || !order || !zd_stk) abort();

    for (uint32_t b = 0u; b < nb; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        total_edges += blk->succs.len;
        if (!reach[b]) continue;
        for (uint32_t si = 0u; si < blk->succs.len; ++si) {
            uint32_t s = blk->succs.data[si];
            if (s < nb && !is_exit[s]) indegree[s]++;
        }
    }
    uint32_t *ss_stk = (uint32_t *)malloc(((size_t)total_edges + 1u) * sizeof(uint32_t));
    if (!ss_stk) abort();

    uint32_t zd_len = 0u, ss_len = 0u;
    for (uint32_t b = 1u; b < nb; ++b) {
        if (!is_exit[b] && reach[b] && indegree[b] == 0) {
            zd_stk[zd_len++] = b;
        }
    }

    uint32_t out_n = 0u, pos_cur = 0u, exit_cur = 0u, bid = 0u;
    while (out_n < nb) {
        order[out_n++] = bid;
        scheduled[bid] = 1u;
        if (out_n == nb) break;

        const MBlock *blk = &mf->blocks.data[bid];
        if (!is_exit[bid]) {
            /* Push succs[0] (conditional branch target) before succs[1] (unconditional
             * fallthrough edge) onto the LIFO stacks so tie-breaks pop the existing
             * fallthrough edge first instead of inverting every 2-succ block. */
            for (uint32_t si = 0u; si < blk->succs.len; ++si) {
                uint32_t c = blk->succs.data[si];
                if (c >= nb || scheduled[c] || is_exit[c]) continue;
                indegree[c]--;
                if (indegree[c] == 0) zd_stk[zd_len++] = c;
                else                  ss_stk[ss_len++] = c;
            }
            uint32_t ls = likely_succ[bid];
            if (ls < nb && !scheduled[ls] && !is_exit[ls]) {
                bid = ls;
                continue;
            }
        } else {
            /* Keep outlined error-prep chains contiguous with fallthrough. */
            bool picked_exit = false;
            for (uint32_t si = 0u; si < blk->succs.len; ++si) {
                uint32_t c = blk->succs.data[si];
                if (c < nb && !scheduled[c] && is_exit[c]) {
                    bid = c;
                    picked_exit = true;
                    break;
                }
            }
            if (picked_exit) continue;
        }

        bool found = false;
        while (zd_len > 0u) {
            uint32_t cid = zd_stk[--zd_len];
            if (!scheduled[cid]) { bid = cid; found = true; break; }
        }
        if (found) continue;
        while (ss_len > 0u) {
            uint32_t cid = ss_stk[--ss_len];
            if (!scheduled[cid]) { bid = cid; found = true; break; }
        }
        if (found) continue;
        while (pos_cur < nb) {
            uint32_t cid = pos_cur++;
            if (!scheduled[cid] && !is_exit[cid]) { bid = cid; found = true; break; }
        }
        if (found) continue;
        while (exit_cur < nb) {
            uint32_t cid = exit_cur++;
            if (!scheduled[cid]) { bid = cid; found = true; break; }
        }
        if (!found) break;
    }
    free(reach);
    free(is_exit);
    free(likely_succ);
    free(indegree);
    free(scheduled);
    free(zd_stk);
    free(ss_stk);

    /* 6. Post-RA general loop rotation (Go looprotate.go, innermost-first, reducible only). */
    if (!has_irreducible && n_loops > 0u && out_n == nb) {
        uint32_t *redir = NULL;
        mfunc_build_blk_redir(mf, MI_NOP, true, &redir);

        uint32_t *id_to_idx  = (uint32_t *)malloc((size_t)nb * sizeof(uint32_t));
        uint32_t *tops       = (uint32_t *)malloc((size_t)nb * sizeof(uint32_t));
        uint32_t *after_head = (uint32_t *)malloc((size_t)nb * sizeof(uint32_t));
        uint32_t *after_tail = (uint32_t *)malloc((size_t)nb * sizeof(uint32_t));
        uint32_t *after_next = (uint32_t *)malloc((size_t)nb * sizeof(uint32_t));
        uint8_t  *moved      = (uint8_t *)calloc((size_t)nb, sizeof(uint8_t));
        if (!id_to_idx || !tops || !after_head || !after_tail || !after_next || !moved) abort();

        for (uint32_t i = 0u; i < nb; ++i) {
            id_to_idx[order[i]] = i;
            tops[i]       = UINT32_MAX;
            after_head[i] = UINT32_MAX;
            after_tail[i] = UINT32_MAX;
            after_next[i] = UINT32_MAX;
        }

        /* Process loops innermost-first (reverse of outer-to-inner lorder[]). */
        bool any_rot = false;
        for (uint32_t oi = n_loops; oi > 0u; --oi) {
            uint32_t li = lorder[oi - 1u];
            uint32_t h  = loop_hdr[li];
            if (h == 0u || redir[h] != h) continue;
            const MBlock *hblk = &mf->blocks.data[h];

            /* Find an in-loop single-succ plain latch p targeting h (direct or via forwarding block). */
            uint32_t p = UINT32_MAX;
            for (uint32_t pi = 0u; pi < hblk->preds.len; ++pi) {
                uint32_t cand = hblk->preds.data[pi];
                if (cand == 0u || cand >= nb || redir[cand] != cand || b2l[cand] != li) continue;
                const MBlock *pblk = &mf->blocks.data[cand];
                if (pblk->succs.len == 1u && pblk->succs.data[0] == h &&
                    mopcode_is_uncond_jmp(mblk_last_non_nop_op(pblk))) {
                    p = cand;
                }
            }
            if (p == UINT32_MAX) {
                for (uint32_t pi = 0u; pi < hblk->preds.len && p == UINT32_MAX; ++pi) {
                    uint32_t f = hblk->preds.data[pi];
                    if (f == 0u || f >= nb || redir[f] != h || b2l[f] != li) continue;
                    const MBlock *fblk = &mf->blocks.data[f];
                    for (uint32_t fi = 0u; fi < fblk->preds.len; ++fi) {
                        uint32_t cand = fblk->preds.data[fi];
                        if (cand == 0u || cand >= nb || redir[cand] != cand || b2l[cand] != li) continue;
                        const MBlock *pblk = &mf->blocks.data[cand];
                        if (pblk->succs.len == 1u && pblk->succs.data[0] == f &&
                            mopcode_is_uncond_jmp(mblk_last_non_nop_op(pblk))) {
                            p = cand;
                            break;
                        }
                    }
                }
            }
            /* Also match multi-block loops with a unique 2-succ conditional latch
             * p -> {h, exit} where h has a conditional fast-continue edge to p:
             * placing p immediately before h makes the backedge a 0-cycle fallthrough. */
            if (p == UINT32_MAX && hblk->succs.len == 2u) {
                uint32_t back_cnt = 0u;
                uint32_t sole_latch = UINT32_MAX;
                for (uint32_t pi = 0u; pi < hblk->preds.len; ++pi) {
                    uint32_t raw_p = hblk->preds.data[pi];
                    if (raw_p >= nb || b2l[raw_p] != li) continue;
                    if (redir[raw_p] == raw_p) {
                        back_cnt++;
                        sole_latch = raw_p;
                    } else if (redir[raw_p] == h) {
                        const MBlock *fblk = &mf->blocks.data[raw_p];
                        for (uint32_t fi = 0u; fi < fblk->preds.len; ++fi) {
                            uint32_t fp = fblk->preds.data[fi];
                            if (fp < nb && b2l[fp] == li && redir[fp] == fp) {
                                back_cnt++;
                                sole_latch = fp;
                            }
                        }
                    }
                }
                if (back_cnt == 1u && sole_latch != UINT32_MAX && sole_latch != 0u &&
                    sole_latch != h && id_to_idx[sole_latch] > id_to_idx[h]) {
                    const MBlock *lblk = &mf->blocks.data[sole_latch];
                    if (lblk->succs.len == 2u) {
                        uint32_t s0 = lblk->succs.data[0], s1 = lblk->succs.data[1];
                        uint32_t r0 = (s0 < nb) ? redir[s0] : s0;
                        uint32_t r1 = (s1 < nb) ? redir[s1] : s1;
                        uint32_t other = UINT32_MAX;
                        if (r0 == h && r1 < nb && b2l[r1] != li)      other = r1;
                        else if (r1 == h && r0 < nb && b2l[r0] != li) other = r0;
                        if (other != UINT32_MAX) {
                            bool hdr_jumps_latch = false;
                            for (uint32_t si = 0u; si < hblk->succs.len; ++si) {
                                uint32_t hs = hblk->succs.data[si];
                                if (hs < nb && redir[hs] == sole_latch) {
                                    hdr_jumps_latch = true;
                                    break;
                                }
                            }
                            bool has_body = false;
                            for (uint32_t k = id_to_idx[h] + 1u; k < id_to_idx[sole_latch]; ++k) {
                                uint32_t mb = order[k];
                                if (redir[mb] == mb) { has_body = true; break; }
                            }
                            if (hdr_jumps_latch && has_body) {
                                p = sole_latch;
                            }
                        }
                    }
                }
            }
            if (p == UINT32_MAX) continue;
            tops[h] = p;
            if (p == h) continue;
            if (id_to_idx[p] <= id_to_idx[h] || moved[h] || moved[p] ||
                after_head[p] != UINT32_MAX) {
                continue;
            }

            /* Record after[p] = [h, ...in-loop blocks between h and p...]. */
            after_head[p] = h;
            after_tail[p] = h;
            moved[h]      = 1u;
            for (uint32_t idx = id_to_idx[h] + 1u; idx < nb; ++idx) {
                uint32_t nextb = order[idx];
                if (nextb == p) break;
                if (moved[nextb]) continue;
                uint32_t bl = b2l[nextb];
                if (bl == UINT32_MAX) continue;
                bool take = (bl == li) ||
                            (loop_outer[bl] == li && tops[loop_hdr[bl]] == nextb);
                if (!take && tops[loop_hdr[bl]] == UINT32_MAX) {
                    for (uint32_t anc = loop_outer[bl]; anc != UINT32_MAX; anc = loop_outer[anc]) {
                        if (anc == li) { take = true; break; }
                    }
                }
                if (take) {
                    after_next[after_tail[p]] = nextb;
                    after_tail[p] = nextb;
                    moved[nextb]  = 1u;
                }
            }

            /* Swap h and p in order[] so p precedes h in the final single-pass walk. */
            uint32_t ih = id_to_idx[h];
            uint32_t ip = id_to_idx[p];
            order[ih] = p;
            order[ip] = h;
            id_to_idx[p] = ih;
            id_to_idx[h] = ip;
            any_rot = true;
        }

        if (any_rot) {
            uint32_t *old_ord = (uint32_t *)malloc((size_t)nb * sizeof(uint32_t));
            if (!old_ord) abort();
            memcpy(old_ord, order, (size_t)nb * sizeof(uint32_t));
            uint32_t new_n = 0u;
            for (uint32_t i = 0u; i < nb; ++i) {
                uint32_t root = old_ord[i];
                if (moved[root]) continue;
                uint32_t sp_e = 0u;
                uint32_t cur = root;
                for (;;) {
                    order[new_n++] = cur;
                    if (after_head[cur] != UINT32_MAX) {
                        if (cur != root && after_next[cur] != UINT32_MAX) {
                            stk[sp_e++] = after_next[cur];
                        }
                        cur = after_head[cur];
                    } else if (cur != root && after_next[cur] != UINT32_MAX) {
                        cur = after_next[cur];
                    } else if (sp_e > 0u) {
                        cur = stk[--sp_e];
                    } else {
                        break;
                    }
                }
            }
            if (new_n != nb || order[0] != 0u) {
                memcpy(order, old_ord, (size_t)nb * sizeof(uint32_t));
            }
            free(old_ord);
        }

        free(redir);
        free(id_to_idx);
        free(tops);
        free(after_head);
        free(after_tail);
        free(after_next);
        free(moved);
    }
    free(b2l);
    free(stk);

    /* Validate permutation (block 0 pinned at index 0) and check against identity. */
    if (out_n != nb || order[0] != 0u) {
        free(order);
        return;
    }
    bool identity = true;
    for (uint32_t i = 0u; i < nb; ++i) {
        if (order[i] != i) { identity = false; break; }
    }
    if (!identity) {
        uint32_t *old_to_new = (uint32_t *)malloc((size_t)nb * sizeof(uint32_t));
        MBlock   *new_blks   = (MBlock *)malloc((size_t)nb * sizeof(MBlock));
        if (!old_to_new || !new_blks) abort();
        for (uint32_t ni = 0u; ni < nb; ++ni) {
            old_to_new[order[ni]] = ni;
            new_blks[ni]          = mf->blocks.data[order[ni]];
            new_blks[ni].id       = ni;
        }
        memcpy(mf->blocks.data, new_blks, (size_t)nb * sizeof(MBlock));
        free(new_blks);

        for (uint32_t b = 0u; b < nb; ++b) {
            MBlock *blk = &mf->blocks.data[b];
            for (uint32_t s = 0u; s < blk->succs.len; ++s) {
                if (blk->succs.data[s] < nb) blk->succs.data[s] = old_to_new[blk->succs.data[s]];
            }
            for (uint32_t p = 0u; p < blk->preds.len; ++p) {
                if (blk->preds.data[p] < nb) blk->preds.data[p] = old_to_new[blk->preds.data[p]];
            }
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                MInst *ins = &blk->insts.data[j];
                for (uint8_t k = 0u; k < ins->op_count; ++k) {
                    if (ins->ops[k].kind == MOP_BLOCK && ins->ops[k].u.block_id < nb) {
                        ins->ops[k].u.block_id = old_to_new[ins->ops[k].u.block_id];
                    }
                }
            }
        }
        for (uint32_t jt = 0u; jt < mf->jtables.len; ++jt) {
            MJTable *tbl = &mf->jtables.data[jt];
            if (tbl->default_blk < nb) tbl->default_blk = old_to_new[tbl->default_blk];
            for (uint32_t e = 0u; e < tbl->num_entries; ++e) {
                if (tbl->targets[e] < nb) tbl->targets[e] = old_to_new[tbl->targets[e]];
            }
        }
        free(old_to_new);
    }

    free(order);
}

static bool remat_imm_matches(const ArchRegDesc *desc, PirArch arch, const MInst *ins) {
    if (ins->op_count != 2u || ins->ops[1].kind != MOP_IMM) return false;
    if (desc->allow_fp_imm_remat && ins->op == desc->fp_imm_op) {
        if (ins->op == MI_T2_LOAD_IMM_FP) {
            return ins->width == 4u && t2_is_vfp_imm32((uint64_t)ins->ops[1].u.imm);
        }
        return true;
    }
    if (desc->imm_remat_rule == REMAT_IMM_A64) {
        return ins->op == MI_A64_MOVZ || ins->op == MI_A64_MOVN;
    }
    if (desc->imm_remat_rule == REMAT_IMM_NONE || ins->op != desc->imm_op) {
        return false;
    }
    int64_t siv = ins->ops[1].u.imm;
    uint32_t u32 = (uint32_t)siv;
    switch (desc->imm_remat_rule) {
        case REMAT_IMM_NONE:
        case REMAT_IMM_A64:
            return false;
        case REMAT_IMM_ANY:
        case REMAT_IMM_X64:
            return true;
        case REMAT_IMM_MIPS:
            return (siv >= -32768 && siv <= 65535) ||
                   ((siv & 0xFFFF) == 0 && siv >= INT32_MIN && siv <= INT32_MAX);
        case REMAT_IMM_RV:
            return siv >= -2147483648LL && siv <= 2147483647LL;
        case REMAT_IMM_S12:
            return siv >= -2048 && siv <= 2047;
        case REMAT_IMM_U8:
            return u32 <= 255u;
        case REMAT_IMM_T2:
            return u32 <= 65535u || u32 >= 0xFFFFFF00u ||
                   (arch == PIR_ARCH_THUMB2 && (t2_ra_is_mod_imm(u32) || t2_ra_is_mod_imm(~u32)));
        case REMAT_IMM_S390X:
            return (siv >= INT32_MIN && siv <= INT32_MAX) || ((uint64_t)siv <= 0xFFFFFFFFULL);
        case REMAT_IMM_SPARC32:
            return (siv >= -4096 && siv <= 4095) || ((u32 & 0x3FFu) == 0u);
        case REMAT_IMM_SPARC64:
            return (siv >= -4096 && siv <= 4095) ||
                   ((uint64_t)siv <= 0xFFFFFFFFULL && ((uint64_t)siv & 0x3FFULL) == 0u);
        case REMAT_IMM_PPC:
            return (siv >= -32768 && siv <= 32767) ||
                   ((siv & 0xFFFF) == 0 && siv >= INT32_MIN && siv <= INT32_MAX);
    }
    return false;
}

static bool remat_sym_matches(const ArchRegDesc *desc, const MInst *ins) {
    if (desc->sym_addr_remat_op == MI_NOP || ins->op != desc->sym_addr_remat_op ||
        ins->op_count != 2u || ins->ops[1].kind != MOP_SYM) {
        return false;
    }
    if (ins->ops[1].u.sym.use_got || ins->ops[1].u.sym.is_tls) return false;
    if (desc->sym_addr_remat_off_max < 0) return true;
    int64_t off = ins->ops[1].u.sym.offset;
    if (desc->sym_addr_remat_off_max == 0) return off == 0;
    return off >= -((int64_t)desc->sym_addr_remat_off_max + 1) &&
           off <= (int64_t)desc->sym_addr_remat_off_max;
}

static bool remat_is_cost2(const ArchRegDesc *desc, const MInst *ins, bool large_frame_remat) {
    if (ins->op == MI_FRAME_ADDR) return large_frame_remat;
    if (desc->sym_addr_remat_op != MI_NOP && ins->op == desc->sym_addr_remat_op) {
        return desc->sym_addr_remat_cost2;
    }
    if (desc->allow_fp_imm_remat && ins->op == desc->fp_imm_op) {
        return desc->fp_imm_remat_cost2;
    }
    if (desc->imm_remat_rule == REMAT_IMM_RV && ins->op == desc->imm_op) {
        int64_t iv = ins->ops[1].u.imm;
        return !(iv >= -2048 && iv <= 2047) && (iv & 0xFFF) != 0;
    }
    if (desc->imm_remat_rule == REMAT_IMM_X64 && ins->op == desc->imm_op) {
        int64_t iv = ins->ops[1].u.imm;
        return ins->width == 8u && (iv < INT32_MIN || iv > (int64_t)UINT32_MAX);
    }
    return false;
}

static bool remat_is_zero_imm(const ArchRegDesc *desc, const MInst *ins) {
    if (ins->op_count != 2u || ins->ops[1].kind != MOP_IMM) return false;
    if (ins->ops[1].u.imm != 0) return false;
    if (ins->op == MI_FRAME_ADDR) return false;
    if (desc->sym_addr_remat_op != MI_NOP && ins->op == desc->sym_addr_remat_op) return false;
    if (desc->imm_remat_rule == REMAT_IMM_A64 && ins->op == MI_A64_MOVZ) {
        return true; /* movz dst, #0 (any lsl) == 0; movn dst, #0 == ~0 != 0 */
    }
    if (desc->imm_remat_rule != REMAT_IMM_NONE && desc->imm_op != MI_NOP &&
        ins->op == desc->imm_op) {
        return true;
    }
    if (desc->allow_fp_imm_remat && desc->fp_imm_op != MI_NOP && ins->op == desc->fp_imm_op) {
        return true; /* +0.0 bit pattern == 0 */
    }
    return false;
}

/* Returns 1 or 2 if `ins` guarantees all upper GP bits above 8 or 16 bits are zero. */
static uint8_t minst_zext_width_produced(const MInst *ins) {
    MOpcode op = ins->op;
    if (op == MI_T2_LD || op == MI_T2_LD_IDX ||
        op == MI_A64_LDR || op == MI_A64_LDR_REG ||
        op == MI_RV32_LD || op == MI_PPC_LD ||
        op == MI_X64_MOV_RM || op == MI_X64_MOV_RM_IDX) {
        if (!ins->is_signed && (ins->width == 1u || ins->width == 2u)) {
            return ins->width;
        }
        return 0u;
    }
    if (op == MI_T2_EXT) {
        return (!ins->is_signed && (ins->width == 1u || ins->width == 2u)) ? ins->width : 0u;
    }
    if (op == MI_A64_UXTB) return 1u;
    if (op == MI_A64_UXTH) return 2u;
    if (op == MI_X64_MOVZX) {
        return (ins->aux_width == 1u || ins->aux_width == 2u) ? ins->aux_width : 0u;
    }
    if ((op == MI_RV32_ANDI || op == MI_A64_AND_RI || op == MI_T2_ANDI || op == MI_X64_AND_RI) &&
        ins->op_count == 3u && ins->ops[2].kind == MOP_IMM) {
        int64_t m = ins->ops[2].u.imm;
        if (m >= 0 && m <= 0xFF)   return 1u;
        if (m >= 0 && m <= 0xFFFF) return 2u;
    }
    return 0u;
}

enum {
    REMAT_ZEXT_COPY = 0u,
    REMAT_ZEXT_ALU  = 0xFFu
};

static bool a64_ra_is_bitmask_imm(uint64_t val, uint32_t reg_bits) {
    if (reg_bits == 32u) {
        val &= 0xFFFFFFFFu;
        if (val == 0u || val == 0xFFFFFFFFu) return false;
        val |= (val << 32u);
    } else {
        if (val == 0u || val == UINT64_MAX) return false;
    }
    uint32_t esize = 64u;
    for (uint32_t sz = 2u; sz <= 64u; sz <<= 1u) {
        uint64_t mask = (sz == 64u) ? UINT64_MAX : ((UINT64_C(1) << sz) - 1u);
        uint64_t pat  = val & mask;
        uint64_t rep  = pat;
        for (uint32_t s = sz; s < 64u; s += sz) rep |= (pat << s);
        if (rep == val) { esize = sz; break; }
    }
    uint64_t emask = (esize == 64u) ? UINT64_MAX : ((UINT64_C(1) << esize) - 1u);
    uint64_t elem  = val & emask;
    uint32_t ones  = 0u;
    for (uint32_t i = 0u; i < esize; ++i) {
        if ((elem >> i) & 1u) ones++;
    }
    if (ones == 0u || ones == esize) return false;
    uint64_t base = (ones == 64u) ? UINT64_MAX : ((UINT64_C(1) << ones) - 1u);
    for (uint32_t r = 0u; r < esize; ++r) {
        uint64_t rv = (r == 0u) ? base : (((base >> r) | (base << (esize - r))) & emask);
        if (rv == elem) return true;
    }
    return false;
}

/* Matches 1-instruction, strictly flag-preserving, scratch-free unary / reg+imm ALU,
 * zero-extension, or GP copy of a single source vreg (rematerializable if dst spills). */
static bool minst_is_remat_zext_or_copy(const MInst *ins, PirArch arch,
                                        MVReg *out_src, uint8_t *out_zext_w) {
    if (ins->is_call || ins->is_volatile || ins->op_count < 2u ||
        ins->ops[0].kind != MOP_VREG || !ins->ops[0].is_def || ins->ops[0].is_use ||
        ins->ops[0].is_early_clobber ||
        ins->ops[1].kind != MOP_VREG || !ins->ops[1].is_use || ins->ops[1].is_def) {
        return false;
    }
    MOpcode op = ins->op;
    if (op == MI_T2_EXT && ins->op_count == 2u && !ins->is_signed &&
        (ins->width == 1u || ins->width == 2u)) {
        *out_src    = ins->ops[1].u.vreg;
        *out_zext_w = ins->width;
        return true;
    }
    if ((op == MI_A64_UXTB || op == MI_A64_UXTH) && ins->op_count == 2u) {
        *out_src    = ins->ops[1].u.vreg;
        *out_zext_w = (op == MI_A64_UXTB) ? 1u : 2u;
        return true;
    }
    if (op == MI_X64_MOVZX && ins->op_count == 2u &&
        (ins->aux_width == 1u || ins->aux_width == 2u)) {
        *out_src    = ins->ops[1].u.vreg;
        *out_zext_w = ins->aux_width;
        return true;
    }
    if ((op == MI_RV32_ANDI || op == MI_A64_AND_RI) && ins->op_count == 3u &&
        ins->ops[2].kind == MOP_IMM && ins->aux_id == 0u &&
        (ins->ops[2].u.imm == 0xFF ||
         (op == MI_A64_AND_RI && ins->ops[2].u.imm == 0xFFFF))) {
        *out_src    = ins->ops[1].u.vreg;
        *out_zext_w = (ins->ops[2].u.imm == 0xFF) ? 1u : 2u;
        return true;
    }
    if (op == MI_COPY && ins->op_count == 2u && arch_copy_preserves_flags(arch)) {
        *out_src    = ins->ops[1].u.vreg;
        *out_zext_w = (uint8_t)REMAT_ZEXT_COPY;
        return true;
    }

    /* Pressure-aware reg+imm and unary ALU rematerialization (verified flag-preserving,
     * scratch-free, single-instruction encodings per target). */
    if (arch == PIR_ARCH_ARM64) {
        if ((op == MI_A64_ADD_RI || op == MI_A64_SUB_RI) && ins->op_count == 3u &&
            ins->ops[2].kind == MOP_IMM && ins->aux_id == 0u) {
            int64_t imm = ins->ops[2].u.imm;
            uint64_t u = (imm < 0) ? (0u - (uint64_t)imm) : (uint64_t)imm;
            if (u <= 0xFFFu || ((u & 0xFFFu) == 0u && (u >> 12u) <= 0xFFFu)) {
                *out_src    = ins->ops[1].u.vreg;
                *out_zext_w = (uint8_t)REMAT_ZEXT_ALU;
                return true;
            }
        } else if ((op == MI_A64_AND_RI || op == MI_A64_ORR_RI || op == MI_A64_EOR_RI) &&
                   ins->op_count == 3u && ins->ops[2].kind == MOP_IMM && ins->aux_id == 0u) {
            uint32_t rbits = (ins->width > 4u) ? 64u : 32u;
            if (a64_ra_is_bitmask_imm((uint64_t)ins->ops[2].u.imm, rbits)) {
                *out_src    = ins->ops[1].u.vreg;
                *out_zext_w = (uint8_t)REMAT_ZEXT_ALU;
                return true;
            }
        } else if ((op == MI_A64_LSL_RI || op == MI_A64_LSR_RI ||
                    op == MI_A64_ASR_RI || op == MI_A64_ROR_RI) &&
                   ins->op_count == 3u && ins->ops[2].kind == MOP_IMM && ins->aux_id == 0u) {
            int64_t sh = ins->ops[2].u.imm;
            int64_t wbits = (ins->width > 4u) ? 64 : 32;
            if (sh >= 0 && sh < wbits) {
                *out_src    = ins->ops[1].u.vreg;
                *out_zext_w = (uint8_t)REMAT_ZEXT_ALU;
                return true;
            }
        } else if ((op == MI_A64_SXTB || op == MI_A64_SXTH || op == MI_A64_SXTW ||
                    op == MI_A64_CLZ || op == MI_A64_RBIT ||
                    op == MI_A64_REV || op == MI_A64_REV16) &&
                   ins->op_count == 2u && ins->aux_id == 0u) {
            *out_src    = ins->ops[1].u.vreg;
            *out_zext_w = (uint8_t)REMAT_ZEXT_ALU;
            return true;
        } else if (op == MI_A64_UBFX && ins->op_count == 2u &&
                   ins->aux_id <= 1u && ins->aux_lane2 > 0u) {
            *out_src    = ins->ops[1].u.vreg;
            *out_zext_w = (uint8_t)REMAT_ZEXT_ALU;
            return true;
        }
    } else if (arch == PIR_ARCH_RV64 || arch == PIR_ARCH_RV32 ||
               arch == PIR_ARCH_RV32EC || arch == PIR_ARCH_LOONGARCH64) {
        if (ins->op_count == 3u && ins->ops[2].kind == MOP_IMM && ins->aux_id == 0u) {
            int64_t imm = ins->ops[2].u.imm;
            if (op == MI_RV32_ADDI && imm >= -2048 && imm <= 2047) {
                *out_src    = ins->ops[1].u.vreg;
                *out_zext_w = (uint8_t)REMAT_ZEXT_ALU;
                return true;
            }
            if (op == MI_RV32_ANDI || op == MI_RV32_ORI || op == MI_RV32_XORI) {
                /* LoongArch64 logical immediates are unsigned 12-bit [0, 4095];
                 * out-of-range immediates clobber LA_T7 scratch. */
                bool imm_ok = (arch == PIR_ARCH_LOONGARCH64)
                              ? (imm >= 0 && imm <= 4095)
                              : (imm >= -2048 && imm <= 2047);
                if (imm_ok) {
                    *out_src    = ins->ops[1].u.vreg;
                    *out_zext_w = (uint8_t)REMAT_ZEXT_ALU;
                    return true;
                }
            }
            if (op == MI_RV32_SLLI || op == MI_RV32_SRLI || op == MI_RV32_SRAI) {
                int64_t wbits = ((arch == PIR_ARCH_RV64 || arch == PIR_ARCH_LOONGARCH64) &&
                                 ins->width > 4u) ? 64 : 32;
                if (imm >= 0 && imm < wbits) {
                    *out_src    = ins->ops[1].u.vreg;
                    *out_zext_w = (uint8_t)REMAT_ZEXT_ALU;
                    return true;
                }
            }
        } else if (arch != PIR_ARCH_LOONGARCH64 &&
                   (op == MI_RV32_SEQZ || op == MI_RV32_SNEZ) &&
                   ins->op_count == 2u && ins->aux_id == 0u) {
            *out_src    = ins->ops[1].u.vreg;
            *out_zext_w = (uint8_t)REMAT_ZEXT_ALU;
            return true;
        }
    } else if (arch == PIR_ARCH_X86_64 || arch == PIR_ARCH_I386) {
        /* LEA with single base vreg + disp32 preserves EFLAGS and is non-destructive.
         * (MI_X64_NOT is 1-op in-place 2-address and excluded by !ops[0].is_use.) */
        if (op == MI_X64_LEA && ins->op_count == 3u && ins->aux_id == 0u &&
            ins->ops[2].kind == MOP_IMM &&
            ins->ops[2].u.imm >= INT32_MIN && ins->ops[2].u.imm <= INT32_MAX) {
            *out_src    = ins->ops[1].u.vreg;
            *out_zext_w = (uint8_t)REMAT_ZEXT_ALU;
            return true;
        }
    } else if (arch == PIR_ARCH_THUMB2) {
        /* Thumb-2 only (Thumb-1 excluded): whitelist encodings guaranteed S=0 and scratch-free. */
        if (op == MI_T2_EXT && ins->op_count == 2u && ins->aux_id == 0u &&
            (ins->width == 1u || ins->width == 2u)) {
            *out_src    = ins->ops[1].u.vreg;
            *out_zext_w = (uint8_t)REMAT_ZEXT_ALU;
            return true;
        }
        if (ins->op_count == 3u && ins->ops[2].kind == MOP_IMM) {
            if (op == MI_T2_ADDI) {
                int64_t imm = ins->ops[2].u.imm;
                if (ins->aux_id == 1u && t2_ra_is_mod_imm((uint32_t)imm)) {
                    *out_src    = ins->ops[1].u.vreg;
                    *out_zext_w = (uint8_t)REMAT_ZEXT_ALU;
                    return true;
                }
                /* Exclude |s32| in [1, 255] because thumb2 emit/encode emits 16-bit
                 * flag-setting adds/subs for low regs; |s32| >= 256 emits addw/subw/add.w (S=0). */
                if (ins->aux_id == 0u && imm >= (int64_t)INT32_MIN + 1 && imm <= INT32_MAX) {
                    int32_t s32 = (int32_t)imm;
                    uint32_t mag = (s32 < 0) ? (uint32_t)(-s32) : (uint32_t)s32;
                    if (s32 == 0 || (mag >= 256u && mag <= 4095u) ||
                        (mag > 4095u && t2_ra_is_mod_imm(mag))) {
                        *out_src    = ins->ops[1].u.vreg;
                        *out_zext_w = (uint8_t)REMAT_ZEXT_ALU;
                        return true;
                    }
                }
            } else if (ins->aux_id == 0u) {
                uint32_t u32 = (uint32_t)ins->ops[2].u.imm;
                if (op == MI_T2_ANDI &&
                    (u32 == 0xFFu || u32 == 0xFFFFu ||
                     t2_ra_is_mod_imm(u32) || t2_ra_is_mod_imm(~u32) ||
                     (u32 > 0u && u32 != 0xFFFFFFFFu && (u32 & (u32 + 1u)) == 0u))) {
                    *out_src    = ins->ops[1].u.vreg;
                    *out_zext_w = (uint8_t)REMAT_ZEXT_ALU;
                    return true;
                }
                if (op == MI_T2_ORI && (t2_ra_is_mod_imm(u32) || t2_ra_is_mod_imm(~u32))) {
                    *out_src    = ins->ops[1].u.vreg;
                    *out_zext_w = (uint8_t)REMAT_ZEXT_ALU;
                    return true;
                }
                /* Exclude 0xFFFFFFFF for XORI because thumb2 emits 16-bit flag-setting mvns. */
                if (op == MI_T2_XORI && u32 != 0xFFFFFFFFu && t2_ra_is_mod_imm(u32)) {
                    *out_src    = ins->ops[1].u.vreg;
                    *out_zext_w = (uint8_t)REMAT_ZEXT_ALU;
                    return true;
                }
            }
        }
    }
    return false;
}

typedef struct {
    uint32_t vreg;
    uint64_t total_w;
    int32_t  slot[4];
    uint64_t slot_w[4];
    uint32_t slot_cnt[4];
    uint8_t  nslots;
    MVReg    partners[8];
    uint8_t  npartners;
} FwdPhiInfo;

static void fwd_phi_add_conn(FwdPhiInfo *fi, const MFunc *mf, const uint8_t *remat_ok,
                             MVReg v, MVReg partner, uint64_t bw) {
    uint32_t nv = mf->vregs.len;
    if (partner >= nv || partner == v) return;
    const MVRegInfo *vi = &mf->vregs.data[v];
    const MVRegInfo *pi = &mf->vregs.data[partner];
    if (pi->assigned_preg != MREG_NONE || pi->spill_slot < 0 || remat_ok[partner]) return;
    if (pi->rclass != vi->rclass || pi->byte_size != vi->byte_size) return;

    bool seen_p = false;
    for (uint8_t i = 0u; i < fi->npartners; ++i) {
        if (fi->partners[i] == partner) { seen_p = true; break; }
    }
    if (!seen_p && fi->npartners < 8u) {
        fi->partners[fi->npartners++] = partner;
    }

    int32_t ps = pi->spill_slot;
    for (uint8_t i = 0u; i < fi->nslots; ++i) {
        if (fi->slot[i] == ps) {
            fi->slot_w[i] += bw;
            fi->slot_cnt[i]++;
            return;
        }
    }
    if (fi->nslots < 4u) {
        uint8_t idx = fi->nslots++;
        fi->slot[idx]     = ps;
        fi->slot_w[idx]   = bw;
        fi->slot_cnt[idx] = 1u;
    } else {
        uint8_t min_i = 0u;
        for (uint8_t i = 1u; i < 4u; ++i) {
            if (fi->slot_w[i] < fi->slot_w[min_i]) min_i = i;
        }
        if (bw > fi->slot_w[min_i]) {
            fi->slot[min_i]     = ps;
            fi->slot_w[min_i]   = bw;
            fi->slot_cnt[min_i] = 1u;
        }
    }
}

static bool pir_fn_has_rt_sig_direct_call(const PirModule *mod, const PirFunction *fn) {
    if (!mod || !fn) return false;
    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            if (ins->op != PIR_OP_CALL && ins->op != PIR_OP_INVOKE &&
                ins->op != PIR_OP_TAILCALL) {
                continue;
            }
            if (ins->sig_id < mod->sigs.len &&
                (mod->sigs.data[ins->sig_id].attrs & PIR_FATTR_RETURNS_TWICE) != 0u) {
                return true;
            }
        }
    }
    return false;
}

static bool pir_fn_sym_has_rt_sig_call(const PirModule *mod, const PirFunction *fn,
                                       const char *name) {
    if (!mod || !fn || !name) return false;
    const char *raw_name = pir_sym_is_raw(name) ? (name + 1) : name;
    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            if (ins->op != PIR_OP_CALL && ins->op != PIR_OP_INVOKE &&
                ins->op != PIR_OP_TAILCALL) {
                continue;
            }
            if (ins->sig_id >= mod->sigs.len ||
                (mod->sigs.data[ins->sig_id].attrs & PIR_FATTR_RETURNS_TWICE) == 0u) {
                continue;
            }
            if (ins->operand_count >= 1u && ins->operands[0].kind == PIR_OPER_SYM &&
                ins->operands[0].u.sym.name) {
                const char *cname = ins->operands[0].u.sym.name;
                const char *craw  = pir_sym_is_raw(cname) ? (cname + 1) : cname;
                if (strcmp(cname, name) == 0 || strcmp(craw, raw_name) == 0) {
                    return true;
                }
            }
        }
    }
    return false;
}

/* For functions calling returns_twice (setjmp/vfork/getcontext), mark every vreg whose
 * live-interval bounding span [iv_start, iv_end] covers any returns_twice call (or any
 * indirect call) so it receives an unshared dedicated spill slot. If no matching call
 * site is found in MIR, fall back conservatively by disabling spill-slot reuse. */
static uint8_t *build_returns_twice_pin(const MFunc *mf, const LiveInterval *v_ivs,
                                        uint32_t nv, bool *reuse_spill_slots_io) {
    uint32_t nb = mf->blocks.len;
    bool has_sig_rt = pir_fn_has_rt_sig_direct_call(mf->pir_mod, mf->pir_fn);
    uint32_t *rt_pos = NULL;
    uint32_t  rt_len = 0u;
    uint32_t  rt_cap = 0u;

    uint32_t cur_pos = 2u;
    for (uint32_t b = 0u; b < nb; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        uint32_t bs = cur_pos;
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const MInst *ins = &blk->insts.data[j];
            if (!minst_is_call_op(ins)) continue;
            bool has_sym = false;
            bool is_rt   = false;
            for (uint8_t k = 0u; k < ins->op_count; ++k) {
                if (ins->ops[k].kind == MOP_SYM) {
                    has_sym = true;
                    const char *sname = ins->ops[k].u.sym.name;
                    if (pir_sym_is_returns_twice(mf->pir_mod, sname) ||
                        (has_sig_rt && pir_fn_sym_has_rt_sig_call(mf->pir_mod, mf->pir_fn, sname))) {
                        is_rt = true;
                        break;
                    }
                }
            }
            if (!has_sym) {
                /* Indirect call: conservatively treat as returns_twice. */
                is_rt = true;
            }
            if (is_rt) {
                uint32_t pos = bs + 2u + j * 2u;
                if (rt_len == rt_cap) {
                    uint32_t ncap = rt_cap ? rt_cap * 2u : 8u;
                    rt_pos = (uint32_t *)realloc(rt_pos, (size_t)ncap * sizeof(uint32_t));
                    if (!rt_pos) abort();
                    rt_cap = ncap;
                }
                rt_pos[rt_len++] = pos;
            }
        }
        cur_pos += 2u + blk->insts.len * 2u;
    }

    if (rt_len == 0u) {
        free(rt_pos);
        *reuse_spill_slots_io = false;
        return NULL;
    }

    uint8_t *rt_pin = (uint8_t *)calloc((size_t)nv, sizeof(uint8_t));
    if (!rt_pin) abort();

    for (uint32_t v = 0u; v < nv; ++v) {
        if (v_ivs[v].len == 0u) continue;
        uint32_t vs = iv_start(&v_ivs[v]);
        uint32_t ve = iv_end(&v_ivs[v]);
        uint32_t lo = 0u, hi = rt_len;
        while (lo < hi) {
            uint32_t mid = lo + ((hi - lo) >> 1u);
            if (rt_pos[mid] < vs) lo = mid + 1u;
            else hi = mid;
        }
        if (lo < rt_len && rt_pos[lo] <= ve) {
            rt_pin[v] = 1u;
        }
    }

    free(rt_pos);
    return rt_pin;
}

/* Post-allocation pass-through / forwarding PHI spill-slot coalescing:
 * Moves pure forwarding vregs (only def'd by MI_PCOPY and only used by MI_PCOPY/MI_COPY)
 * from a physical reg onto their dominant spilled partner's slot S when non-interfering
 * and strictly reducing weighted memory traffic, eliminating latch reload/store ping-pong
 * and freeing registers before loop spill promotion. */
static void coalesce_forwarding_phi_slots(MFunc *mf, const ArchRegDesc *desc,
                                          const uint32_t *blk_weight,
                                          const uint8_t *remat_ok,
                                          const uint8_t *rt_pin,
                                          const MPReg *spill_preg,
                                          LiveInterval *v_ivs,
                                          const uint32_t *spill_slot_ids,
                                          const uint32_t *spill_slot_sz,
                                          const uint32_t *spill_slot_al,
                                          uint32_t *spill_slot_head,
                                          uint32_t *spill_slot_min_start,
                                          uint32_t *spill_slot_max_end,
                                          uint32_t *spill_v_next,
                                          uint32_t num_spill_slots) {
    uint32_t nv = mf->vregs.len;
    uint32_t nb = mf->blocks.len;
    if (nv == 0u || nb == 0u || num_spill_slots == 0u) return;

    uint8_t *fwd_state = (uint8_t *)calloc((size_t)nv, sizeof(uint8_t));
    if (!fwd_state) abort();
    for (uint32_t v = 0u; v < nv; ++v) {
        const MVRegInfo *vi = &mf->vregs.data[v];
        if (vi->assigned_preg != MREG_NONE && vi->fixed_preg == MREG_NONE &&
            !remat_ok[v] && !(rt_pin && rt_pin[v]) &&
            !v_ivs[v].cold_split && !v_ivs[v].gap_split && v_ivs[v].len > 0u) {
            fwd_state[v] = 1u;
        }
    }

    for (uint32_t b = 0u; b < nb; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const MInst *ins = &blk->insts.data[j];
            if (ins->op == MI_PCOPY) {
                const MPCopyBundle *pc = &mf->pcopies.data[ins->aux_id];
                for (uint32_t k = 0u; k < pc->count; ++k) {
                    MVReg dv = pc->entries[k].dst;
                    if (dv < nv) fwd_state[dv] |= 2u;
                }
                continue;
            }
            if (ins->op == MI_COPY && ins->op_count == 2u &&
                ins->ops[0].kind == MOP_VREG && ins->ops[0].is_def && !ins->ops[0].is_use &&
                ins->ops[1].kind == MOP_VREG && ins->ops[1].is_use && !ins->ops[1].is_def) {
                MVReg dv = ins->ops[0].u.vreg;
                if (dv < nv) fwd_state[dv] |= 4u;
                continue;
            }
            for (uint8_t k = 0u; k < ins->op_count; ++k) {
                if (ins->ops[k].kind == MOP_VREG) {
                    MVReg v = ins->ops[k].u.vreg;
                    if (v < nv) fwd_state[v] |= 4u;
                }
            }
        }
    }

    uint32_t nfwd = 0u;
    for (uint32_t v = 0u; v < nv; ++v) {
        if (fwd_state[v] == 3u) nfwd++;
    }
    if (nfwd == 0u) {
        free(fwd_state);
        return;
    }

    uint32_t *fwd_id = (uint32_t *)malloc((size_t)nv * sizeof(uint32_t));
    FwdPhiInfo *finfo = (FwdPhiInfo *)calloc((size_t)nfwd, sizeof(FwdPhiInfo));
    uint32_t nslots_total = mf->slots.len;
    uint32_t *slot_to_sidx = (uint32_t *)malloc(((size_t)nslots_total + 1u) * sizeof(uint32_t));
    if (!fwd_id || !finfo || !slot_to_sidx) abort();

    uint32_t fi_cur = 0u;
    for (uint32_t v = 0u; v < nv; ++v) {
        if (fwd_state[v] == 3u) {
            fwd_id[v] = fi_cur;
            finfo[fi_cur].vreg = v;
            fi_cur++;
        } else {
            fwd_id[v] = UINT32_MAX;
        }
    }
    free(fwd_state);

    for (uint32_t s = 0u; s < nslots_total; ++s) slot_to_sidx[s] = UINT32_MAX;
    for (uint32_t s = 0u; s < num_spill_slots; ++s) {
        if (spill_slot_ids[s] < nslots_total) {
            slot_to_sidx[spill_slot_ids[s]] = s;
        }
    }

    for (uint32_t b = 0u; b < nb; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        uint64_t bw = (uint64_t)blk_weight[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const MInst *ins = &blk->insts.data[j];
            if (ins->op == MI_PCOPY) {
                const MPCopyBundle *pc = &mf->pcopies.data[ins->aux_id];
                for (uint32_t k = 0u; k < pc->count; ++k) {
                    MVReg dv = pc->entries[k].dst;
                    if (!pc->entries[k].src_is_imm && dv == pc->entries[k].src) continue;
                    if (dv < nv && fwd_id[dv] != UINT32_MAX) {
                        FwdPhiInfo *fi = &finfo[fwd_id[dv]];
                        fi->total_w += bw;
                        if (!pc->entries[k].src_is_imm) {
                            fwd_phi_add_conn(fi, mf, remat_ok, dv, pc->entries[k].src, bw);
                        }
                    }
                    if (!pc->entries[k].src_is_imm) {
                        MVReg sv = pc->entries[k].src;
                        if (sv < nv && fwd_id[sv] != UINT32_MAX) {
                            FwdPhiInfo *fi = &finfo[fwd_id[sv]];
                            fi->total_w += bw;
                            fwd_phi_add_conn(fi, mf, remat_ok, sv, dv, bw);
                        }
                    }
                }
                continue;
            }
            if (ins->op == MI_COPY && ins->op_count == 2u &&
                ins->ops[0].kind == MOP_VREG && ins->ops[0].is_def && !ins->ops[0].is_use &&
                ins->ops[1].kind == MOP_VREG && ins->ops[1].is_use && !ins->ops[1].is_def) {
                MVReg dv = ins->ops[0].u.vreg;
                MVReg sv = ins->ops[1].u.vreg;
                if (sv != dv && sv < nv && fwd_id[sv] != UINT32_MAX) {
                    FwdPhiInfo *fi = &finfo[fwd_id[sv]];
                    fi->total_w += bw;
                    fwd_phi_add_conn(fi, mf, remat_ok, sv, dv, bw);
                }
            }
        }
    }

    bool any_coalesced = false;
    uint32_t min_sz = (uint32_t)desc->min_spill_size;
    for (uint32_t fi_i = 0u; fi_i < nfwd; ++fi_i) {
        const FwdPhiInfo *fi = &finfo[fi_i];
        if (fi->nslots == 0u) continue;
        uint8_t best_i = 0u;
        for (uint8_t i = 1u; i < fi->nslots; ++i) {
            if (fi->slot_w[i] > fi->slot_w[best_i] ||
                (fi->slot_w[i] == fi->slot_w[best_i] && fi->slot[i] < fi->slot[best_i])) {
                best_i = i;
            }
        }
        uint64_t bw_hit = fi->slot_w[best_i];
        uint64_t bw_rem = fi->total_w - bw_hit;
        if (bw_hit <= bw_rem) continue;

        int32_t target_slot = fi->slot[best_i];
        if (target_slot < 0 || (uint32_t)target_slot >= nslots_total) continue;
        uint32_t s_idx = slot_to_sidx[(uint32_t)target_slot];
        if (s_idx == UINT32_MAX) continue;

        uint32_t v = fi->vreg;
        MVRegInfo *vi = &mf->vregs.data[v];
        uint32_t vbytes = (uint32_t)vreg_spill_bytes(desc, vi);
        uint32_t sz = vbytes >= min_sz ? vbytes : min_sz;
        uint32_t al = (desc->fixed_spill_align != 0u) ? (uint32_t)desc->fixed_spill_align : sz;
        if (spill_slot_sz[s_idx] != sz || spill_slot_al[s_idx] != al) continue;

        uint32_t v_start = iv_start(&v_ivs[v]);
        uint32_t v_end   = iv_end(&v_ivs[v]);
        bool clash = false;
        if (!(v_end < spill_slot_min_start[s_idx] || v_start > spill_slot_max_end[s_idx])) {
            for (uint32_t occ = spill_slot_head[s_idx]; occ != UINT32_MAX; occ = spill_v_next[occ]) {
                bool is_partner = false;
                for (uint8_t pi = 0u; pi < fi->npartners; ++pi) {
                    if (fi->partners[pi] == occ) { is_partner = true; break; }
                }
                if (is_partner) {
                    if (iv_intersects_fast(&v_ivs[v], &v_ivs[occ])) { clash = true; break; }
                } else {
                    if (iv_overlap_closed(&v_ivs[v], &v_ivs[occ])) { clash = true; break; }
                }
            }
        }
        if (clash) continue;

        vi->assigned_preg   = MREG_NONE;
        vi->spill_slot      = target_slot;
        v_ivs[v].assigned   = MREG_NONE;
        v_ivs[v].spilled    = true;
        spill_v_next[v]     = spill_slot_head[s_idx];
        spill_slot_head[s_idx] = v;
        if (v_start < spill_slot_min_start[s_idx]) spill_slot_min_start[s_idx] = v_start;
        if (v_end > spill_slot_max_end[s_idx])     spill_slot_max_end[s_idx]   = v_end;
        any_coalesced = true;
    }

    if (any_coalesced) {
        mf->used_callee_gp_mask = 0u;
        mf->used_callee_fp_mask = 0u;
        for (uint32_t v = 0u; v < nv; ++v) {
            const MVRegInfo *vi = &mf->vregs.data[v];
            if (vi->assigned_preg != MREG_NONE) {
                record_callee_saved_use(mf, desc, vi->assigned_preg);
            } else if (spill_preg && spill_preg[v] != MREG_NONE) {
                record_callee_saved_use(mf, desc, spill_preg[v]);
            }
        }
    }

    free(fwd_id);
    free(finfo);
    free(slot_to_sidx);
}

bool pir_regalloc_run(MFunc *mf, PirDiag *diag) {
    /* Resolve effective ArchRegDesc + dynamic GP/FP pools ONCE before regalloc adds spill slots. */
    ArchRegDesc eff;
    MPReg gp_pool_buf[32];
    resolve_arch_reg_desc(mf, &eff, gp_pool_buf);
    const ArchRegDesc *desc = &eff;

    uint32_t nv = mf->vregs.len;
    uint32_t nb = mf->blocks.len;
    LiveInterval *v_ivs = (LiveInterval *)calloc((size_t)nv + 1u, sizeof(LiveInterval));
    uint32_t *blk_weight = (uint32_t *)calloc((size_t)nb + 1u, sizeof(uint32_t));
    uint8_t  *remat_ok      = (uint8_t *)calloc((size_t)nv + 1u, sizeof(uint8_t));
    MInst    *remat_inst    = (MInst *)calloc((size_t)nv + 1u, sizeof(MInst));
    uint8_t  *fb_remat_kind = (uint8_t *)calloc((size_t)nv + 1u, sizeof(uint8_t));
    uint8_t  *def_cnt       = (uint8_t *)calloc((size_t)nv + 1u, sizeof(uint8_t));
    uint8_t  *use_cnt       = (uint8_t *)calloc((size_t)nv + 1u, sizeof(uint8_t));
    uint8_t  *in_pcopy      = (uint8_t *)calloc((size_t)nv + 1u, sizeof(uint8_t));
    uint8_t  *used_in_pcopy = (uint8_t *)calloc((size_t)nv + 1u, sizeof(uint8_t));
    uint32_t *def_bw        = (uint32_t *)calloc((size_t)nv + 1u, sizeof(uint32_t));
    uint32_t *max_use_bw    = (uint32_t *)calloc((size_t)nv + 1u, sizeof(uint32_t));
    uint64_t *use_bw_sum    = (uint64_t *)calloc((size_t)nv + 1u, sizeof(uint64_t));
    uint32_t *def_pos       = (uint32_t *)calloc((size_t)nv + 1u, sizeof(uint32_t));
    uint8_t  *v_zext_prod   = (uint8_t *)calloc((size_t)nv + 1u, sizeof(uint8_t));
    MVReg    *zext_src      = (MVReg *)malloc(((size_t)nv + 1u) * sizeof(MVReg));
    uint8_t  *zext_w        = (uint8_t *)calloc((size_t)nv + 1u, sizeof(uint8_t));
    uint8_t  *elide_def     = (uint8_t *)calloc((size_t)nv + 1u, sizeof(uint8_t));
    uint8_t  *no_rw_promo   = (uint8_t *)calloc((size_t)nv + 1u, sizeof(uint8_t));
    LiveInterval fixed_ivs[64];
    LiveInterval explicit_fixed_ivs[64];
    LiveInterval call_iv;
    memset(fixed_ivs, 0, sizeof(fixed_ivs));
    memset(explicit_fixed_ivs, 0, sizeof(explicit_fixed_ivs));
    memset(&call_iv, 0, sizeof(call_iv));
    if (!v_ivs || !blk_weight || !remat_ok || !remat_inst || !fb_remat_kind ||
        !def_cnt || !use_cnt || !in_pcopy || !used_in_pcopy || !def_bw ||
        !max_use_bw || !use_bw_sum || !def_pos || !v_zext_prod ||
        !zext_src || !zext_w || !elide_def || !no_rw_promo) abort();
    for (uint32_t v = 0u; v <= nv; ++v) zext_src[v] = MVREG_NONE;

    compute_block_weights(mf, blk_weight);

    /* Identify single-def constant/symbol/frame-addr materializations (including
     * single-def MI_COPY chains such as inttoptr 0 / bitcast const) that are not
     * MI_PCOPY dsts so they can be rematerialized cheaply if spilled. */
    MVReg   *copy_src = (MVReg *)malloc(((size_t)nv + 1u) * sizeof(MVReg));
    uint8_t *copy_w   = (uint8_t *)calloc((size_t)nv + 1u, sizeof(uint8_t));
    if (!copy_src || !copy_w) abort();
    for (uint32_t v = 0u; v <= nv; ++v) copy_src[v] = MVREG_NONE;

    PirArch ra_arch = mf->target ? mf->target->arch : PIR_ARCH_UNKNOWN;
    bool allow_frame_remat = (ra_arch != PIR_ARCH_UNKNOWN);
    uint32_t scan_pos = 2u;
    for (uint32_t b = 0u; b < nb; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        uint32_t bw = blk_weight[b];
        uint32_t bs = scan_pos;
        scan_pos += 2u + blk->insts.len * 2u;
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const MInst *ins = &blk->insts.data[j];
            uint32_t pos = bs + 2u + j * 2u;
            if (ins->op == MI_PCOPY) {
                const MPCopyBundle *pc = &mf->pcopies.data[ins->aux_id];
                for (uint32_t k = 0u; k < pc->count; ++k) {
                    if (pc->entries[k].dst < nv) in_pcopy[pc->entries[k].dst] = 1u;
                    if (!pc->entries[k].src_is_imm && pc->entries[k].src < nv) {
                        MVReg sv = pc->entries[k].src;
                        used_in_pcopy[sv] = 1u;
                        if (use_cnt[sv] < 255u) use_cnt[sv]++;
                        if (bw > max_use_bw[sv]) max_use_bw[sv] = bw;
                        use_bw_sum[sv] = (use_bw_sum[sv] <= UINT64_MAX - (uint64_t)bw)
                                         ? (use_bw_sum[sv] + (uint64_t)bw) : UINT64_MAX;
                    }
                }
                continue;
            }
            for (uint8_t k = 0u; k < ins->op_count; ++k) {
                if (ins->ops[k].kind == MOP_VREG && ins->ops[k].is_use) {
                    MVReg uv = ins->ops[k].u.vreg;
                    if (uv < nv) {
                        if (use_cnt[uv] < 255u) use_cnt[uv]++;
                        if (bw > max_use_bw[uv]) max_use_bw[uv] = bw;
                        use_bw_sum[uv] = (use_bw_sum[uv] <= UINT64_MAX - (uint64_t)bw)
                                         ? (use_bw_sum[uv] + (uint64_t)bw) : UINT64_MAX;
                    }
                }
                if (ins->ops[k].kind == MOP_VREG && ins->ops[k].is_def) {
                    MVReg v = ins->ops[k].u.vreg;
                    if (v < nv && def_cnt[v] < 2u) {
                        def_cnt[v]++;
                        if (def_cnt[v] == 1u) {
                            def_bw[v]  = bw;
                            def_pos[v] = ins->ops[k].is_early_clobber ? 0u : pos;
                            if (k == 0u && !ins->ops[0].is_use && !ins->ops[0].is_early_clobber) {
                                v_zext_prod[v] = minst_zext_width_produced(ins);
                            }
                        } else {
                            def_pos[v]     = 0u;
                            v_zext_prod[v] = 0u;
                        }
                        bool can_remat = false;
                        if (def_cnt[v] == 1u && k == 0u && !ins->ops[0].is_use) {
                            can_remat = remat_imm_matches(desc, ra_arch, ins) ||
                                        remat_sym_matches(desc, ins) ||
                                        (allow_frame_remat && ins->op == MI_FRAME_ADDR &&
                                         ins->op_count >= 2u && ins->op_count <= 3u &&
                                         ins->ops[1].kind == MOP_SLOT &&
                                         (ins->op_count == 2u || ins->ops[2].kind == MOP_IMM));
                        }
                        if (can_remat) {
                            remat_ok[v]   = 1u;
                            remat_inst[v] = *ins;
                            /* Ensure rematerialized x64 MOV_RI preserves EFLAGS (never xor!). */
                            if (ins->op == MI_X64_MOV_RI) remat_inst[v].aux_id = 0u;
                        } else {
                            remat_ok[v]      = 0u;
                            fb_remat_kind[v] = 0u;
                            zext_src[v]      = MVREG_NONE;
                            if (def_cnt[v] == 1u && k == 0u && !ins->ops[0].is_use) {
                                if (ins->op == MI_COPY && ins->op_count == 2u &&
                                    ins->ops[1].kind == MOP_VREG && ins->ops[1].is_use &&
                                    !ins->ops[1].is_def && ins->ops[1].u.vreg < nv &&
                                    ins->ops[1].u.vreg != v) {
                                    copy_src[v] = ins->ops[1].u.vreg;
                                    copy_w[v]   = ins->width;
                                }
                                if ((ra_arch == PIR_ARCH_THUMB2 || ra_arch == PIR_ARCH_ARM32 ||
                                     ra_arch == PIR_ARCH_THUMB1) &&
                                    ins->op == MI_T2_LI && ins->op_count == 2u &&
                                    ins->ops[1].kind == MOP_IMM) {
                                    fb_remat_kind[v] = 1u;
                                    remat_inst[v]    = *ins;
                                } else {
                                    MVReg zs = MVREG_NONE;
                                    uint8_t zw = 0u;
                                    if (minst_is_remat_zext_or_copy(ins, ra_arch, &zs, &zw) &&
                                        zs < nv && zs != v) {
                                        fb_remat_kind[v] = 2u;
                                        remat_inst[v]    = *ins;
                                        zext_src[v]      = zs;
                                        zext_w[v]        = zw;
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    bool large_frame_remat = false;
    if (desc->frame_addr_cost2_lim != 0u) {
        uint64_t est = mf->max_out_args_bytes;
        for (uint32_t s = 0u; s < mf->slots.len; ++s) {
            est += mf->slots.data[s].size + 8u;
        }
        large_frame_remat = (est > (uint64_t)desc->frame_addr_cost2_lim);
    }

    for (uint32_t v = 0u; v < nv; ++v) {
        bool fp_remat = (remat_ok[v] && desc->allow_fp_imm_remat &&
                         remat_inst[v].op == desc->fp_imm_op);
        if (def_cnt[v] != 1u || in_pcopy[v] ||
            mf->vregs.data[v].fixed_preg != MREG_NONE ||
            (mf->vregs.data[v].rclass != MREG_CLASS_GP && !fp_remat)) {
            remat_ok[v]      = 0u;
            fb_remat_kind[v] = 0u;
            zext_src[v]      = MVREG_NONE;
        }
        if (fb_remat_kind[v] != 0u && mf->vregs.data[v].rclass != MREG_CLASS_GP) {
            fb_remat_kind[v] = 0u;
            zext_src[v]      = MVREG_NONE;
        }
        bool is_sym_addr_remat = (desc->sym_addr_remat_op != MI_NOP &&
                                  remat_inst[v].op == desc->sym_addr_remat_op);
        if (remat_ok[v] && desc->sym_addr_remat_use_max != 0u &&
            is_sym_addr_remat && use_cnt[v] > desc->sym_addr_remat_use_max) {
            /* Keep SYM_ADDR in remat_inst[v] as a pressure-aware fallback if RA still spills v. */
            remat_ok[v]      = 0u;
            fb_remat_kind[v] = 1u;
            zext_src[v]      = MVREG_NONE;
        }
    }

    /* Propagate rematerializability through single-def MI_COPY chains (e.g. inttoptr 0). */
    for (uint32_t prop_it = 0u; prop_it < 4u; ++prop_it) {
        bool prop_changed = false;
        for (uint32_t v = 0u; v < nv; ++v) {
            if (remat_ok[v] || def_cnt[v] != 1u || in_pcopy[v] ||
                mf->vregs.data[v].fixed_preg != MREG_NONE) {
                continue;
            }
            MVReg u = copy_src[v];
            if (u == MVREG_NONE || u >= nv || !remat_ok[u]) continue;
            const MVRegInfo *vi = &mf->vregs.data[v];
            const MVRegInfo *ui = &mf->vregs.data[u];
            if (vi->rclass != ui->rclass || vi->byte_size != ui->byte_size) continue;
            bool w_ok = (vi->rclass == MREG_CLASS_FP)
                        ? (copy_w[v] == remat_inst[u].width)
                        : (copy_w[v] >= remat_inst[u].width);
            if (!w_ok) continue;
            bool is_sym = (desc->sym_addr_remat_op != MI_NOP &&
                           remat_inst[u].op == desc->sym_addr_remat_op);
            if (is_sym && desc->sym_addr_remat_use_max != 0u &&
                use_cnt[v] > desc->sym_addr_remat_use_max) {
                continue;
            }
            remat_ok[v]      = 1u;
            remat_inst[v]    = remat_inst[u];
            fb_remat_kind[v] = 0u;
            zext_src[v]      = MVREG_NONE;
            prop_changed     = true;
        }
        if (!prop_changed) break;
    }

    /* Keep hoisted cost-2 remats (SYM_ADDR, 2-insn LI, large FRAME_ADDR, Thumb-1 literal
     * [pc] loads) and loop-hot non-zero FP immediates (e.g. AArch64 FMOV_IMM) as normal
     * register candidates with unconditional fallback remat if they lose register pressure. */
    for (uint32_t v = 0u; v < nv; ++v) {
        if (!remat_ok[v]) continue;
        bool is_c2 = remat_is_cost2(desc, &remat_inst[v], large_frame_remat);
        bool is_fp_imm = (desc->allow_fp_imm_remat &&
                          remat_inst[v].op == desc->fp_imm_op);
        if (is_c2 && max_use_bw[v] >= 8u &&
            (def_bw[v] < max_use_bw[v] || use_cnt[v] >= 2u)) {
            remat_ok[v]      = 0u;
            fb_remat_kind[v] = 3u;
            zext_src[v]      = MVREG_NONE;
        } else if (is_fp_imm && max_use_bw[v] >= 8u &&
                   !remat_is_zero_imm(desc, &remat_inst[v]) &&
                   (def_bw[v] < max_use_bw[v] || use_cnt[v] >= 2u)) {
            remat_ok[v]      = 0u;
            fb_remat_kind[v] = 3u;
            zext_src[v]      = MVREG_NONE;
        }
    }

    for (uint32_t v = 0u; v < nv; ++v) {
        v_ivs[v].vreg      = v;
        v_ivs[v].rclass    = mf->vregs.data[v].rclass;
        v_ivs[v].byte_size = mf->vregs.data[v].byte_size;
        v_ivs[v].def_bw    = def_bw[v];
        v_ivs[v].use_cnt   = use_cnt[v];
        v_ivs[v].assigned  = MREG_NONE;
        if (remat_ok[v]) {
            v_ivs[v].is_remat_const = true;
            if (remat_is_cost2(desc, &remat_inst[v], large_frame_remat)) {
                v_ivs[v].remat_cost = 2u;
            } else {
                v_ivs[v].remat_cost    = 1u;
                v_ivs[v].remat_is_zero = remat_is_zero_imm(desc, &remat_inst[v]);
            }
        } else {
            v_ivs[v].remat_cost = 0u;
        }
    }
    free(copy_src);
    free(copy_w);
    free(use_cnt);
    free(def_bw);

    ColdCallCtx cold;
    memset(&cold, 0, sizeof(cold));
    cold.enabled = desc->allow_cold_call_split &&
                   mf->has_calls &&
                   !mf->has_alloca_dyn &&
                   !mf->has_returns_twice_call &&
                   !(mf->pir_fn && (mf->pir_fn->attrs & PIR_FATTR_RETURNS_TWICE) != 0u);
    if (cold.enabled) {
        cold.can_cold_split = (uint8_t *)calloc((size_t)nv + 1u, sizeof(uint8_t));
        cold.cold_slot      = (int32_t *)malloc(((size_t)nv + 1u) * sizeof(int32_t));
        if (!cold.can_cold_split || !cold.cold_slot) abort();
        for (uint32_t v = 0u; v <= nv; ++v) cold.cold_slot[v] = -1;
    }

    compute_intervals(mf, desc, blk_weight, remat_ok, max_use_bw,
                      v_ivs, fixed_ivs, explicit_fixed_ivs, &call_iv, &cold);

    GapSplitCtx gap;
    discover_gap_loops(mf, blk_weight, &gap);

    run_linear_scan_class(mf, desc, MREG_CLASS_GP, blk_weight,
                          v_ivs, fixed_ivs, explicit_fixed_ivs, &call_iv, &cold, &gap);
    run_linear_scan_class(mf, desc, MREG_CLASS_FP, blk_weight,
                          v_ivs, fixed_ivs, explicit_fixed_ivs, &call_iv, &cold, &gap);

    /* Commit assignments & allocate spill slots, coloring non-overlapping spill intervals
     * on all targets. When mf->has_returns_twice_call is set, any vreg whose bounding
     * interval [iv_start, iv_end] spans a returns_twice (or indirect) call is pinned to
     * its own unshared stack slot so longjmp can never observe clobbered spill memory. */
    bool reuse_spill_slots = (ra_arch != PIR_ARCH_UNKNOWN) &&
                             !(mf->pir_fn && (mf->pir_fn->attrs & PIR_FATTR_RETURNS_TWICE) != 0u);
    uint8_t *rt_pin = NULL;
    if (reuse_spill_slots && mf->has_returns_twice_call && nv > 0u) {
        rt_pin = build_returns_twice_pin(mf, v_ivs, nv, &reuse_spill_slots);
    }
    uint32_t *spill_slot_ids       = NULL;
    uint32_t *spill_slot_sz        = NULL;
    uint32_t *spill_slot_al        = NULL;
    uint32_t *spill_slot_head      = NULL;
    uint32_t *spill_slot_min_start = NULL;
    uint32_t *spill_slot_max_end   = NULL;
    uint32_t *spill_v_next         = NULL;
    uint32_t  num_spill_slots      = 0u;
    if (reuse_spill_slots && nv > 0u) {
        spill_slot_ids       = (uint32_t *)malloc((size_t)nv * sizeof(uint32_t));
        spill_slot_sz        = (uint32_t *)malloc((size_t)nv * sizeof(uint32_t));
        spill_slot_al        = (uint32_t *)malloc((size_t)nv * sizeof(uint32_t));
        spill_slot_head      = (uint32_t *)malloc((size_t)nv * sizeof(uint32_t));
        spill_slot_min_start = (uint32_t *)malloc((size_t)nv * sizeof(uint32_t));
        spill_slot_max_end   = (uint32_t *)malloc((size_t)nv * sizeof(uint32_t));
        spill_v_next         = (uint32_t *)malloc((size_t)nv * sizeof(uint32_t));
        if (!spill_slot_ids || !spill_slot_sz || !spill_slot_al || !spill_slot_head ||
            !spill_slot_min_start || !spill_slot_max_end || !spill_v_next) abort();
        for (uint32_t i = 0u; i < nv; ++i) spill_v_next[i] = UINT32_MAX;
    }

    /* Secondary GP spill-register promotion for split-regfile ISAs (e.g. Thumb-1 r8..r10).
     * Keep gated on !mf->has_returns_twice_call since registers are not preserved if clobbered
     * before longjmp, whereas stack slots are. */
    MPReg *spill_preg = NULL;
    if (desc->spill_gp_regs_len > 0u && nv > 0u && reuse_spill_slots && !mf->has_returns_twice_call) {
        uint32_t max_gp_bytes = mf->target ? mf->target->ptr_bytes : 4u;
        uint32_t *cands = (uint32_t *)malloc((size_t)nv * sizeof(uint32_t));
        uint32_t  ncands = 0u;
        if (!cands) abort();
        for (uint32_t v = 0u; v < nv; ++v) {
            const MVRegInfo *vi = &mf->vregs.data[v];
            if (!(v_ivs[v].spilled || v_ivs[v].assigned == MREG_NONE)) continue;
            if (remat_ok[v] || vi->rclass != MREG_CLASS_GP || vi->fixed_preg != MREG_NONE) continue;
            if (v_ivs[v].len == 0u || v_ivs[v].spill_weight == 0u) continue;
            if ((uint32_t)vreg_spill_bytes(desc, vi) > max_gp_bytes) continue;
            cands[ncands++] = v;
        }
        if (ncands > 0u) {
            for (uint32_t i = 1u; i < ncands; ++i) {
                uint32_t key = cands[i];
                uint64_t kw  = iv_eff_spill_weight(&v_ivs[key], true);
                uint32_t j   = i;
                while (j > 0u) {
                    uint64_t pw = iv_eff_spill_weight(&v_ivs[cands[j - 1u]], true);
                    if (pw > kw || (pw == kw && cands[j - 1u] < key)) break;
                    cands[j] = cands[j - 1u];
                    j--;
                }
                cands[j] = key;
            }
            spill_preg = (MPReg *)malloc(((size_t)nv + 1u) * sizeof(MPReg));
            uint32_t nsp_regs = desc->spill_gp_regs_len;
            uint32_t *sp_head = (uint32_t *)malloc((size_t)nsp_regs * sizeof(uint32_t));
            uint64_t *sp_wsum = (uint64_t *)calloc((size_t)nsp_regs, sizeof(uint64_t));
            uint32_t *sp_next = (uint32_t *)malloc((size_t)nv * sizeof(uint32_t));
            if (!spill_preg || !sp_head || !sp_wsum || !sp_next) abort();
            for (uint32_t i = 0u; i <= nv; ++i) spill_preg[i] = MREG_NONE;
            for (uint32_t r = 0u; r < nsp_regs; ++r) sp_head[r] = UINT32_MAX;
            for (uint32_t i = 0u; i < nv; ++i) sp_next[i] = UINT32_MAX;

            for (uint32_t ci = 0u; ci < ncands; ++ci) {
                uint32_t v = cands[ci];
                uint32_t chosen = UINT32_MAX;
                for (uint32_t pass = 0u; pass < 2u && chosen == UINT32_MAX; ++pass) {
                    for (uint32_t ri = 0u; ri < nsp_regs; ++ri) {
                        bool opened = (sp_head[ri] != UINT32_MAX);
                        if ((pass == 0u) != opened) continue;
                        MPReg sp_r = desc->spill_gp_regs[ri];
                        if (sp_r >= 64u) continue;
                        if (iv_next_intersect(&v_ivs[v], &fixed_ivs[sp_r]) != UINT32_MAX) continue;
                        if (!is_callee_saved_gp(desc, sp_r) &&
                            iv_next_intersect(&v_ivs[v], &call_iv) != UINT32_MAX) {
                            continue;
                        }
                        bool clash = false;
                        for (uint32_t u = sp_head[ri]; u != UINT32_MAX; u = sp_next[u]) {
                            if (iv_overlap_closed(&v_ivs[v], &v_ivs[u])) {
                                clash = true;
                                break;
                            }
                        }
                        if (!clash) {
                            chosen = ri;
                            break;
                        }
                    }
                }
                if (chosen != UINT32_MAX) {
                    sp_next[v]      = sp_head[chosen];
                    sp_head[chosen] = v;
                    sp_wsum[chosen] += (uint64_t)v_ivs[v].spill_weight;
                }
            }

            bool any_promoted = false;
            for (uint32_t ri = 0u; ri < nsp_regs; ++ri) {
                if (sp_head[ri] == UINT32_MAX) continue;
                MPReg sp_r = desc->spill_gp_regs[ri];
                uint64_t min_w = is_callee_saved_gp(desc, sp_r) ? 4u : 1u;
                if (sp_wsum[ri] < min_w) continue;
                for (uint32_t u = sp_head[ri]; u != UINT32_MAX; u = sp_next[u]) {
                    spill_preg[u] = sp_r;
                    any_promoted = true;
                }
            }
            free(sp_head);
            free(sp_wsum);
            free(sp_next);
            if (!any_promoted) {
                free(spill_preg);
                spill_preg = NULL;
            }
        }
        free(cands);
    }

    /* Post-RA pressure-aware rematerialization & duplicate narrow/zext spill avoidance:
     * 1. Spilled 2-insn SYM_ADDR / MI_T2_LI constants that lost register competition are
     *    rematerialized instead of stack-spilled when reloaded at <= def loop depth.
     * 2. Spilled pure 1-insn zext/copy v_ext whose source v_src lives in a physical reg
     *    covering v_ext (and is never redefined while v_ext is live) rematerializes from
     *    v_src's register with 0 stack slot and 0 spill store.
     * 3. Spilled zext/copy v_ext whose source v_src is also spilled and already zero-extended
     *    to <= zext_w shares v_src's exact spill home and elides its defining instruction. */
    uint8_t *alias_assigned = NULL;
    if (nv > 0u) {
        for (uint32_t v = 0u; v < nv; ++v) {
            if (!(v_ivs[v].spilled || v_ivs[v].assigned == MREG_NONE)) continue;
            if (remat_ok[v] || (spill_preg && spill_preg[v] != MREG_NONE) || v_ivs[v].len == 0u) {
                continue;
            }
            if (fb_remat_kind[v] == 3u) {
                remat_ok[v]             = 1u;
                v_ivs[v].remat_cost     = remat_is_cost2(desc, &remat_inst[v], large_frame_remat) ? 2u : 1u;
                v_ivs[v].is_remat_const = true;
            } else if (fb_remat_kind[v] == 1u) {
                uint8_t max_u = (ra_arch == PIR_ARCH_THUMB1 && remat_inst[v].op == MI_T2_LI) ? 4u : 16u;
                if (use_bw_sum[v] <= (uint64_t)v_ivs[v].def_bw ||
                    (max_use_bw[v] <= v_ivs[v].def_bw && v_ivs[v].use_cnt <= max_u)) {
                    remat_ok[v]             = 1u;
                    v_ivs[v].remat_cost     = 2u;
                    v_ivs[v].is_remat_const = true;
                }
            } else if (fb_remat_kind[v] == 2u && !used_in_pcopy[v] && !mf->has_returns_twice_call &&
                       !(ra_arch == PIR_ARCH_I386 && remat_inst[v].op == MI_X64_MOVZX &&
                         remat_inst[v].aux_width == 1u)) {
                MVReg u = zext_src[v];
                bool is_zext = (zext_w[v] == 1u || zext_w[v] == 2u);
                bool is_alu  = (zext_w[v] == (uint8_t)REMAT_ZEXT_ALU);
                if (u < nv && u != v && def_cnt[u] == 1u && !in_pcopy[u] && def_pos[u] != 0u &&
                    mf->vregs.data[u].rclass == MREG_CLASS_GP &&
                    mf->vregs.data[u].fixed_preg == MREG_NONE &&
                    v_ivs[u].assigned != MREG_NONE && !v_ivs[u].spilled &&
                    !v_ivs[u].cold_split && !v_ivs[u].gap_split &&
                    (is_zext || is_alu ||
                     (mf->vregs.data[v].byte_size == mf->vregs.data[u].byte_size &&
                      remat_inst[v].width >= mf->vregs.data[v].byte_size)) &&
                    iv_covers(&v_ivs[u], &v_ivs[v]) &&
                    !iv_covers_pos(&v_ivs[v], def_pos[u])) {
                    MPReg p_u = v_ivs[u].assigned;
                    if (is_zext && v_zext_prod[u] != 0u && v_zext_prod[u] <= zext_w[v] &&
                        mf->vregs.data[v].byte_size == mf->vregs.data[u].byte_size &&
                        arch_copy_preserves_flags(ra_arch)) {
                        remat_inst[v] = minst_make_2(MI_COPY,
                            vreg_spill_bytes(desc, &mf->vregs.data[v]), 0u,
                            mop_preg_def(MREG_NONE), mop_preg_use(p_u));
                        elide_def[v] = 1u;
                    } else {
                        remat_inst[v].ops[1] = mop_preg_use(p_u);
                    }
                    remat_ok[v]             = 1u;
                    v_ivs[v].remat_cost     = 1u;
                    v_ivs[v].is_remat_const = true;
                }
            }
        }

        if (reuse_spill_slots) {
            /* Share spill_preg when v_src is in spill_preg covering v_ext and already zext. */
            if (spill_preg != NULL) {
                for (uint32_t v = 0u; v < nv; ++v) {
                    if (!(v_ivs[v].spilled || v_ivs[v].assigned == MREG_NONE)) continue;
                    if (remat_ok[v] || spill_preg[v] != MREG_NONE || v_ivs[v].len == 0u) continue;
                    if (fb_remat_kind[v] != 2u || (rt_pin && rt_pin[v])) continue;
                    MVReg u = zext_src[v];
                    if (u >= nv || u == v || spill_preg[u] == MREG_NONE) continue;
                    if (def_cnt[u] != 1u || in_pcopy[u] || def_pos[u] == 0u) continue;
                    const MVRegInfo *dvi = &mf->vregs.data[v];
                    const MVRegInfo *svi = &mf->vregs.data[u];
                    if (svi->rclass != MREG_CLASS_GP || svi->fixed_preg != MREG_NONE) continue;
                    if (dvi->byte_size != svi->byte_size ||
                        vreg_spill_bytes(desc, dvi) != vreg_spill_bytes(desc, svi)) continue;
                    bool same_val = (zext_w[v] == (uint8_t)REMAT_ZEXT_COPY &&
                                     remat_inst[v].width >= dvi->byte_size) ||
                                    ((zext_w[v] == 1u || zext_w[v] == 2u) &&
                                     v_zext_prod[u] != 0u && v_zext_prod[u] <= zext_w[v]);
                    if (!same_val) continue;
                    if (!iv_covers(&v_ivs[u], &v_ivs[v]) || iv_covers_pos(&v_ivs[v], def_pos[u])) {
                        continue;
                    }
                    spill_preg[v]  = spill_preg[u];
                    elide_def[v]   = 1u;
                    no_rw_promo[u] = 1u;
                    no_rw_promo[v] = 1u;
                }
            }

            /* Share stack spill slot when both v_src and v_ext are stack-spilled and equal. */
            MVReg   *spill_alias     = (MVReg *)malloc((size_t)nv * sizeof(MVReg));
            uint8_t *has_alias_child = (uint8_t *)calloc((size_t)nv, sizeof(uint8_t));
            alias_assigned           = (uint8_t *)calloc((size_t)nv, sizeof(uint8_t));
            if (!spill_alias || !has_alias_child || !alias_assigned) abort();
            for (uint32_t v = 0u; v < nv; ++v) spill_alias[v] = MVREG_NONE;

            for (uint32_t v = 0u; v < nv; ++v) {
                if (!(v_ivs[v].spilled || v_ivs[v].assigned == MREG_NONE)) continue;
                if (remat_ok[v] || (spill_preg && spill_preg[v] != MREG_NONE) ||
                    (rt_pin && rt_pin[v]) || v_ivs[v].len == 0u || fb_remat_kind[v] != 2u) {
                    continue;
                }
                MVReg u = zext_src[v];
                if (u >= nv || u == v) continue;
                if (!(v_ivs[u].spilled || v_ivs[u].assigned == MREG_NONE)) continue;
                if (remat_ok[u] || (spill_preg && spill_preg[u] != MREG_NONE) ||
                    (rt_pin && rt_pin[u]) || v_ivs[u].len == 0u) {
                    continue;
                }
                if (def_cnt[u] != 1u || in_pcopy[u] || def_pos[u] == 0u) continue;
                const MVRegInfo *dvi = &mf->vregs.data[v];
                const MVRegInfo *svi = &mf->vregs.data[u];
                if (svi->rclass != MREG_CLASS_GP || svi->fixed_preg != MREG_NONE) continue;
                if (dvi->byte_size != svi->byte_size ||
                    vreg_spill_bytes(desc, dvi) != vreg_spill_bytes(desc, svi)) continue;
                bool same_val = (zext_w[v] == (uint8_t)REMAT_ZEXT_COPY &&
                                 remat_inst[v].width >= dvi->byte_size) ||
                                ((zext_w[v] == 1u || zext_w[v] == 2u) &&
                                 v_zext_prod[u] != 0u && v_zext_prod[u] <= zext_w[v]);
                if (!same_val) continue;
                if (iv_covers_pos(&v_ivs[v], def_pos[u])) continue;
                spill_alias[v] = u;
            }

            /* Flatten chains to root and verify root is never redefined while child is live. */
            bool any_alias = false;
            for (uint32_t v = 0u; v < nv; ++v) {
                if (spill_alias[v] == MVREG_NONE) continue;
                MVReg r = spill_alias[v];
                for (uint32_t hop = 0u; hop < 4u && spill_alias[r] != MVREG_NONE; ++hop) {
                    MVReg nr = spill_alias[r];
                    if (nr == v || nr == r) { r = MVREG_NONE; break; }
                    r = nr;
                }
                if (r == MVREG_NONE || spill_alias[r] != MVREG_NONE ||
                    iv_covers_pos(&v_ivs[v], def_pos[r])) {
                    spill_alias[v] = MVREG_NONE;
                } else {
                    spill_alias[v]     = r;
                    has_alias_child[r] = 1u;
                    any_alias          = true;
                }
            }

            if (any_alias) {
                uint32_t min_sz = (uint32_t)desc->min_spill_size;
                for (uint32_t r = 0u; r < nv; ++r) {
                    if (!has_alias_child[r]) continue;
                    MVRegInfo *ri = &mf->vregs.data[r];
                    uint32_t vbytes = (uint32_t)vreg_spill_bytes(desc, ri);
                    uint32_t sz = vbytes >= min_sz ? vbytes : min_sz;
                    uint32_t al = (desc->fixed_spill_align != 0u) ? (uint32_t)desc->fixed_spill_align : sz;
                    uint32_t grp_s = iv_start(&v_ivs[r]);
                    uint32_t grp_e = iv_end(&v_ivs[r]);
                    for (uint32_t v = 0u; v < nv; ++v) {
                        if (spill_alias[v] != r) continue;
                        uint32_t vs = iv_start(&v_ivs[v]);
                        uint32_t ve = iv_end(&v_ivs[v]);
                        if (vs < grp_s) grp_s = vs;
                        if (ve > grp_e) grp_e = ve;
                    }
                    uint32_t chosen_sidx = UINT32_MAX;
                    for (uint32_t s = 0u; s < num_spill_slots; ++s) {
                        if (spill_slot_sz[s] != sz || spill_slot_al[s] != al) continue;
                        bool clash = false;
                        if (!(grp_e < spill_slot_min_start[s] || grp_s > spill_slot_max_end[s])) {
                            for (uint32_t occ = spill_slot_head[s]; occ != UINT32_MAX && !clash; occ = spill_v_next[occ]) {
                                if (iv_overlap_closed(&v_ivs[r], &v_ivs[occ])) {
                                    clash = true;
                                    break;
                                }
                                for (uint32_t v = 0u; v < nv; ++v) {
                                    if (spill_alias[v] == r && iv_overlap_closed(&v_ivs[v], &v_ivs[occ])) {
                                        clash = true;
                                        break;
                                    }
                                }
                            }
                        }
                        if (!clash) {
                            chosen_sidx = s;
                            break;
                        }
                    }
                    if (chosen_sidx == UINT32_MAX) {
                        uint32_t sid = mfunc_add_slot(mf, sz, al, true);
                        chosen_sidx = num_spill_slots++;
                        spill_slot_ids[chosen_sidx]       = sid;
                        spill_slot_sz[chosen_sidx]        = sz;
                        spill_slot_al[chosen_sidx]        = al;
                        spill_slot_head[chosen_sidx]      = UINT32_MAX;
                        spill_slot_min_start[chosen_sidx] = grp_s;
                        spill_slot_max_end[chosen_sidx]   = grp_e;
                    } else {
                        if (grp_s < spill_slot_min_start[chosen_sidx]) spill_slot_min_start[chosen_sidx] = grp_s;
                        if (grp_e > spill_slot_max_end[chosen_sidx])   spill_slot_max_end[chosen_sidx]   = grp_e;
                    }
                    int32_t sid = (int32_t)spill_slot_ids[chosen_sidx];
                    ri->spill_slot               = sid;
                    spill_v_next[r]              = spill_slot_head[chosen_sidx];
                    spill_slot_head[chosen_sidx] = r;
                    alias_assigned[r]            = 1u;
                    no_rw_promo[r]               = 1u;
                    for (uint32_t v = 0u; v < nv; ++v) {
                        if (spill_alias[v] != r) continue;
                        mf->vregs.data[v].spill_slot = sid;
                        spill_v_next[v]              = spill_slot_head[chosen_sidx];
                        spill_slot_head[chosen_sidx] = v;
                        alias_assigned[v]            = 1u;
                        elide_def[v]                 = 1u;
                        no_rw_promo[v]               = 1u;
                    }
                }
            }
            free(spill_alias);
            free(has_alias_child);
        }
    }
    free(def_cnt);
    free(in_pcopy);
    free(used_in_pcopy);
    free(max_use_bw);
    free(use_bw_sum);
    free(def_pos);
    free(v_zext_prod);
    free(zext_w);

    /* Pre-collect PHI / MI_COPY spill-slot coalescing affinities between eligible
     * spilled vregs so stack-to-stack PHI moves coalesce into the same stack slot. */
    uint8_t   *sp_elig   = NULL;
    CopyHints *sp_hints  = NULL;
    uint32_t  *sp_order  = NULL;
    uint32_t  *sp_slot_i = NULL;
    uint32_t   n_sp_elig = 0u;
    if (reuse_spill_slots && nv > 0u) {
        sp_elig = (uint8_t *)calloc((size_t)nv, sizeof(uint8_t));
        if (!sp_elig) abort();
        for (uint32_t v = 0u; v < nv; ++v) {
            if ((v_ivs[v].spilled || v_ivs[v].assigned == MREG_NONE) &&
                !remat_ok[v] &&
                !(spill_preg && spill_preg[v] != MREG_NONE) &&
                !(alias_assigned && alias_assigned[v]) &&
                !(rt_pin && rt_pin[v]) &&
                v_ivs[v].len > 0u) {
                sp_elig[v] = 1u;
                n_sp_elig++;
            }
        }
        if (n_sp_elig >= 2u) {
            sp_hints  = (CopyHints *)calloc((size_t)nv, sizeof(CopyHints));
            sp_order  = (uint32_t *)malloc((size_t)n_sp_elig * sizeof(uint32_t));
            sp_slot_i = (uint32_t *)malloc((size_t)nv * sizeof(uint32_t));
            uint32_t *sp_maxw = (uint32_t *)calloc((size_t)nv, sizeof(uint32_t));
            if (!sp_hints || !sp_order || !sp_slot_i || !sp_maxw) abort();
            for (uint32_t v = 0u; v < nv; ++v) sp_slot_i[v] = UINT32_MAX;

            for (uint32_t b = 0u; b < nb; ++b) {
                const MBlock *blk = &mf->blocks.data[b];
                uint32_t bw = blk_weight[b];
                for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                    const MInst *ins = &blk->insts.data[j];
                    if (ins->op == MI_PCOPY) {
                        const MPCopyBundle *pc = &mf->pcopies.data[ins->aux_id];
                        uint32_t pw = (bw <= UINT32_MAX / 2u) ? (bw * 2u) : bw;
                        for (uint32_t k = 0u; k < pc->count; ++k) {
                            if (pc->entries[k].src_is_imm) continue;
                            MVReg dv = pc->entries[k].dst;
                            MVReg sv = pc->entries[k].src;
                            if (dv >= nv || sv >= nv || dv == sv || !sp_elig[dv] || !sp_elig[sv]) {
                                continue;
                            }
                            const MVRegInfo *dvi = &mf->vregs.data[dv];
                            const MVRegInfo *svi = &mf->vregs.data[sv];
                            if (dvi->rclass != svi->rclass || dvi->byte_size != svi->byte_size) {
                                continue;
                            }
                            if (iv_intersects_fast(&v_ivs[dv], &v_ivs[sv])) continue;
                            add_copy_hint(&sp_hints[dv], sv, pw);
                            add_copy_hint(&sp_hints[sv], dv, pw);
                        }
                    } else if (ins->op == MI_COPY && ins->op_count == 2u &&
                               ins->ops[0].kind == MOP_VREG && ins->ops[0].is_def &&
                               !ins->ops[0].is_use &&
                               ins->ops[1].kind == MOP_VREG && ins->ops[1].is_use &&
                               !ins->ops[1].is_def) {
                        MVReg dv = ins->ops[0].u.vreg;
                        MVReg sv = ins->ops[1].u.vreg;
                        if (dv < nv && sv < nv && dv != sv && sp_elig[dv] && sp_elig[sv]) {
                            const MVRegInfo *dvi = &mf->vregs.data[dv];
                            const MVRegInfo *svi = &mf->vregs.data[sv];
                            if (dvi->rclass == svi->rclass && dvi->byte_size == svi->byte_size &&
                                !iv_intersects_fast(&v_ivs[dv], &v_ivs[sv])) {
                                add_copy_hint(&sp_hints[dv], sv, bw);
                                add_copy_hint(&sp_hints[sv], dv, bw);
                            }
                        }
                    }
                }
            }
            /* Also coalesce spill slots across non-interfering pure zext defs (dead-after src). */
            for (uint32_t dv = 0u; dv < nv; ++dv) {
                if (!sp_elig[dv] || fb_remat_kind[dv] != 2u) continue;
                MVReg sv = zext_src[dv];
                if (sv >= nv || sv == dv || !sp_elig[sv]) continue;
                const MVRegInfo *dvi = &mf->vregs.data[dv];
                const MVRegInfo *svi = &mf->vregs.data[sv];
                if (dvi->rclass == svi->rclass && dvi->byte_size == svi->byte_size &&
                    !iv_intersects_fast(&v_ivs[dv], &v_ivs[sv])) {
                    uint32_t zw_bw = v_ivs[dv].def_bw > 0u ? v_ivs[dv].def_bw : 1u;
                    add_copy_hint(&sp_hints[dv], sv, zw_bw);
                    add_copy_hint(&sp_hints[sv], dv, zw_bw);
                }
            }
            /* Exclude def/use pairs from 2-scratch ops that write dst's spill slot
             * before finishing all reloads of src operands. */
            if (desc->gp_scratch_count == 2u) {
                for (uint32_t b = 0u; b < nb; ++b) {
                    const MBlock *blk = &mf->blocks.data[b];
                    for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                        const MInst *ins = &blk->insts.data[j];
                        if (ins->op != MI_T2_SELECT && ins->op != MI_T2_CMP_SELECT &&
                            !((ins->op == MI_T2_ADD || ins->op == MI_T2_SUB) && ins->aux_id == 6u)) {
                            continue;
                        }
                        for (uint8_t dk = 0u; dk < ins->op_count; ++dk) {
                            if (ins->ops[dk].kind != MOP_VREG || !ins->ops[dk].is_def) continue;
                            MVReg dv = ins->ops[dk].u.vreg;
                            if (dv >= nv || !sp_elig[dv] || sp_hints[dv].count == 0u) continue;
                            for (uint8_t uk = 0u; uk < ins->op_count; ++uk) {
                                if (ins->ops[uk].kind != MOP_VREG || !ins->ops[uk].is_use) continue;
                                MVReg uv = ins->ops[uk].u.vreg;
                                if (uv < nv && uv != dv && sp_elig[uv]) {
                                    remove_copy_hint(&sp_hints[dv], uv);
                                    remove_copy_hint(&sp_hints[uv], dv);
                                }
                            }
                        }
                    }
                }
            }

            uint32_t n_ord = 0u;
            for (uint32_t v = 0u; v < nv; ++v) {
                if (!sp_elig[v]) continue;
                uint32_t mw = 0u;
                for (uint8_t hi = 0u; hi < sp_hints[v].count; ++hi) {
                    if (sp_hints[v].weight[hi] > mw) mw = sp_hints[v].weight[hi];
                }
                sp_maxw[v] = mw;
                sp_order[n_ord++] = v;
            }
            if (n_ord > 1u) {
                g_recolor_w = sp_maxw;
                qsort(sp_order, n_ord, sizeof(uint32_t), cmp_recolor_order);
                g_recolor_w = NULL;
            }
            free(sp_maxw);
        }
    }

    mf->used_callee_gp_mask = 0u;
    mf->used_callee_fp_mask = 0u;
    for (uint32_t v = 0u; v < nv; ++v) {
        MVRegInfo *vi = &mf->vregs.data[v];
        if (v_ivs[v].spilled || v_ivs[v].assigned == MREG_NONE) {
            vi->assigned_preg = MREG_NONE;
            if (remat_ok[v]) {
                vi->spill_slot = -1;
            } else if (spill_preg && spill_preg[v] != MREG_NONE) {
                vi->spill_slot = -1;
                record_callee_saved_use(mf, desc, spill_preg[v]);
            } else if (alias_assigned && alias_assigned[v]) {
                /* Already assigned a shared spill slot above. */
            } else if (sp_hints != NULL && sp_elig[v]) {
                vi->spill_slot = -1; /* Assigned in affinity order below */
            } else {
                uint32_t min_sz = (uint32_t)desc->min_spill_size;
                uint32_t vbytes = (uint32_t)vreg_spill_bytes(desc, vi);
                uint32_t sz = vbytes >= min_sz ? vbytes : min_sz;
                uint32_t al = (desc->fixed_spill_align != 0u) ? (uint32_t)desc->fixed_spill_align : sz;
                int32_t chosen_slot = -1;
                if (reuse_spill_slots && !(rt_pin && rt_pin[v]) && v_ivs[v].len > 0u) {
                    uint32_t v_start = iv_start(&v_ivs[v]);
                    uint32_t v_end   = iv_end(&v_ivs[v]);
                    for (uint32_t s = 0u; s < num_spill_slots; ++s) {
                        if (spill_slot_sz[s] != sz || spill_slot_al[s] != al) continue;
                        bool clash = false;
                        if (!(v_end < spill_slot_min_start[s] || v_start > spill_slot_max_end[s])) {
                            for (uint32_t u = spill_slot_head[s]; u != UINT32_MAX; u = spill_v_next[u]) {
                                if (iv_overlap_closed(&v_ivs[v], &v_ivs[u])) {
                                    clash = true;
                                    break;
                                }
                            }
                        }
                        if (!clash) {
                            chosen_slot = (int32_t)spill_slot_ids[s];
                            spill_v_next[v] = spill_slot_head[s];
                            spill_slot_head[s] = v;
                            if (v_start < spill_slot_min_start[s]) spill_slot_min_start[s] = v_start;
                            if (v_end > spill_slot_max_end[s])     spill_slot_max_end[s]   = v_end;
                            break;
                        }
                    }
                    if (chosen_slot < 0) {
                        uint32_t sid = mfunc_add_slot(mf, sz, al, true);
                        chosen_slot = (int32_t)sid;
                        spill_slot_ids[num_spill_slots]       = sid;
                        spill_slot_sz[num_spill_slots]        = sz;
                        spill_slot_al[num_spill_slots]        = al;
                        spill_slot_head[num_spill_slots]      = v;
                        spill_slot_min_start[num_spill_slots] = v_start;
                        spill_slot_max_end[num_spill_slots]   = v_end;
                        spill_v_next[v] = UINT32_MAX;
                        num_spill_slots++;
                    }
                } else {
                    chosen_slot = (int32_t)mfunc_add_slot(mf, sz, al, true);
                }
                vi->spill_slot = chosen_slot;
            }
        } else {
            vi->assigned_preg = v_ivs[v].assigned;
            vi->spill_slot    = -1;
            record_callee_saved_use(mf, desc, vi->assigned_preg);
            if (is_rv64_rvv_m2_vreg(mf, vi->rclass, vi->byte_size) &&
                vi->assigned_preg + 1u < 64u) {
                record_callee_saved_use(mf, desc, (MPReg)(vi->assigned_preg + 1u));
            }
            if (cold.enabled && v_ivs[v].cold_split) {
                uint32_t min_sz = (uint32_t)desc->min_spill_size;
                uint32_t vbytes = (vi->rclass == MREG_CLASS_GP)
                                  ? (uint32_t)vreg_spill_bytes(desc, vi) : (uint32_t)vi->byte_size;
                uint32_t sz = vbytes >= min_sz ? vbytes : min_sz;
                uint32_t al = (desc->fixed_spill_align != 0u) ? (uint32_t)desc->fixed_spill_align : sz;
                int32_t chosen_cslot = -1;
                if (reuse_spill_slots && !(rt_pin && rt_pin[v]) && v_ivs[v].len > 0u) {
                    uint32_t v_start = iv_start(&v_ivs[v]);
                    uint32_t v_end   = iv_end(&v_ivs[v]);
                    for (uint32_t s = 0u; s < num_spill_slots; ++s) {
                        if (spill_slot_sz[s] != sz || spill_slot_al[s] != al) continue;
                        bool clash = false;
                        if (!(v_end < spill_slot_min_start[s] || v_start > spill_slot_max_end[s])) {
                            for (uint32_t u = spill_slot_head[s]; u != UINT32_MAX; u = spill_v_next[u]) {
                                if (iv_overlap_closed(&v_ivs[v], &v_ivs[u])) {
                                    clash = true;
                                    break;
                                }
                            }
                        }
                        if (!clash) {
                            chosen_cslot = (int32_t)spill_slot_ids[s];
                            spill_v_next[v] = spill_slot_head[s];
                            spill_slot_head[s] = v;
                            if (v_start < spill_slot_min_start[s]) spill_slot_min_start[s] = v_start;
                            if (v_end > spill_slot_max_end[s])     spill_slot_max_end[s]   = v_end;
                            break;
                        }
                    }
                    if (chosen_cslot < 0) {
                        uint32_t sid = mfunc_add_slot(mf, sz, al, true);
                        chosen_cslot = (int32_t)sid;
                        spill_slot_ids[num_spill_slots]       = sid;
                        spill_slot_sz[num_spill_slots]        = sz;
                        spill_slot_al[num_spill_slots]        = al;
                        spill_slot_head[num_spill_slots]      = v;
                        spill_slot_min_start[num_spill_slots] = v_start;
                        spill_slot_max_end[num_spill_slots]   = v_end;
                        spill_v_next[v] = UINT32_MAX;
                        num_spill_slots++;
                    }
                } else {
                    chosen_cslot = (int32_t)mfunc_add_slot(mf, sz, al, true);
                }
                cold.cold_slot[v] = chosen_cslot;
                cold.num_cold_split++;
            } else if (gap.nloops > 0u && v_ivs[v].gap_split) {
                uint32_t min_sz = (uint32_t)desc->min_spill_size;
                uint32_t vbytes = (vi->rclass == MREG_CLASS_GP)
                                  ? (uint32_t)vreg_spill_bytes(desc, vi) : (uint32_t)vi->byte_size;
                uint32_t sz = vbytes >= min_sz ? vbytes : min_sz;
                uint32_t al = (desc->fixed_spill_align != 0u) ? (uint32_t)desc->fixed_spill_align : sz;
                int32_t chosen_gslot = -1;
                if (reuse_spill_slots && !(rt_pin && rt_pin[v]) && v_ivs[v].len > 0u) {
                    uint32_t v_start = iv_start(&v_ivs[v]);
                    uint32_t v_end   = iv_end(&v_ivs[v]);
                    for (uint32_t s = 0u; s < num_spill_slots; ++s) {
                        if (spill_slot_sz[s] != sz || spill_slot_al[s] != al) continue;
                        bool clash = false;
                        if (!(v_end < spill_slot_min_start[s] || v_start > spill_slot_max_end[s])) {
                            for (uint32_t u = spill_slot_head[s]; u != UINT32_MAX; u = spill_v_next[u]) {
                                if (iv_overlap_closed(&v_ivs[v], &v_ivs[u])) {
                                    clash = true;
                                    break;
                                }
                            }
                        }
                        if (!clash) {
                            chosen_gslot = (int32_t)spill_slot_ids[s];
                            spill_v_next[v] = spill_slot_head[s];
                            spill_slot_head[s] = v;
                            if (v_start < spill_slot_min_start[s]) spill_slot_min_start[s] = v_start;
                            if (v_end > spill_slot_max_end[s])     spill_slot_max_end[s]   = v_end;
                            break;
                        }
                    }
                    if (chosen_gslot < 0) {
                        uint32_t sid = mfunc_add_slot(mf, sz, al, true);
                        chosen_gslot = (int32_t)sid;
                        spill_slot_ids[num_spill_slots]       = sid;
                        spill_slot_sz[num_spill_slots]        = sz;
                        spill_slot_al[num_spill_slots]        = al;
                        spill_slot_head[num_spill_slots]      = v;
                        spill_slot_min_start[num_spill_slots] = v_start;
                        spill_slot_max_end[num_spill_slots]   = v_end;
                        spill_v_next[v] = UINT32_MAX;
                        num_spill_slots++;
                    }
                } else {
                    chosen_gslot = (int32_t)mfunc_add_slot(mf, sz, al, true);
                }
                gap.gap_slot[v] = chosen_gslot;
            }
        }
    }
    if (sp_hints != NULL) {
        uint32_t min_sz = (uint32_t)desc->min_spill_size;
        for (uint32_t oi = 0u; oi < n_sp_elig; ++oi) {
            uint32_t v = sp_order[oi];
            MVRegInfo *vi = &mf->vregs.data[v];
            uint32_t vbytes = (uint32_t)vreg_spill_bytes(desc, vi);
            uint32_t sz = vbytes >= min_sz ? vbytes : min_sz;
            uint32_t al = (desc->fixed_spill_align != 0u) ? (uint32_t)desc->fixed_spill_align : sz;
            uint32_t v_start = iv_start(&v_ivs[v]);
            uint32_t v_end   = iv_end(&v_ivs[v]);
            uint32_t chosen_sidx = UINT32_MAX;

            /* Pass A: Try already-assigned spill slots of PHI/copy partners (highest weight first). */
            if (sp_hints[v].count > 0u) {
                uint32_t pref_s[8];
                uint32_t pref_w[8];
                uint32_t npref = 0u;
                for (uint8_t hi = 0u; hi < sp_hints[v].count; ++hi) {
                    MVReg pv = sp_hints[v].partner[hi];
                    uint32_t ps = sp_slot_i[pv];
                    if (ps == UINT32_MAX) continue;
                    if (spill_slot_sz[ps] != sz || spill_slot_al[ps] != al) continue;
                    bool found_ps = false;
                    for (uint32_t pi = 0u; pi < npref; ++pi) {
                        if (pref_s[pi] == ps) {
                            uint32_t cap = UINT32_MAX / 2u;
                            uint32_t pw = sp_hints[v].weight[hi];
                            pref_w[pi] = (pref_w[pi] >= cap - pw) ? cap : (pref_w[pi] + pw);
                            found_ps = true;
                            break;
                        }
                    }
                    if (!found_ps && npref < 8u) {
                        pref_s[npref] = ps;
                        pref_w[npref] = sp_hints[v].weight[hi];
                        npref++;
                    }
                }
                for (uint32_t a = 0u; a < npref; ++a) {
                    uint32_t best_a = a;
                    for (uint32_t c = a + 1u; c < npref; ++c) {
                        if (pref_w[c] > pref_w[best_a] ||
                            (pref_w[c] == pref_w[best_a] && pref_s[c] < pref_s[best_a])) {
                            best_a = c;
                        }
                    }
                    if (best_a != a) {
                        uint32_t ts = pref_s[a]; pref_s[a] = pref_s[best_a]; pref_s[best_a] = ts;
                        uint32_t tw = pref_w[a]; pref_w[a] = pref_w[best_a]; pref_w[best_a] = tw;
                    }
                    uint32_t s = pref_s[a];
                    bool clash = false;
                    if (!(v_end < spill_slot_min_start[s] || v_start > spill_slot_max_end[s])) {
                        for (uint32_t u = spill_slot_head[s]; u != UINT32_MAX; u = spill_v_next[u]) {
                            bool is_p = has_copy_hint(&sp_hints[v], u);
                            if (is_p ? iv_intersects_fast(&v_ivs[v], &v_ivs[u])
                                     : iv_overlap_closed(&v_ivs[v], &v_ivs[u])) {
                                clash = true;
                                break;
                            }
                        }
                    }
                    if (!clash) {
                        chosen_sidx = s;
                        break;
                    }
                }
            }

            /* Pass B: First-fit reuse of any non-clashing compatible spill slot. */
            if (chosen_sidx == UINT32_MAX) {
                for (uint32_t s = 0u; s < num_spill_slots; ++s) {
                    if (spill_slot_sz[s] != sz || spill_slot_al[s] != al) continue;
                    bool clash = false;
                    if (!(v_end < spill_slot_min_start[s] || v_start > spill_slot_max_end[s])) {
                        for (uint32_t u = spill_slot_head[s]; u != UINT32_MAX; u = spill_v_next[u]) {
                            bool is_p = (sp_hints[v].count > 0u) && has_copy_hint(&sp_hints[v], u);
                            if (is_p ? iv_intersects_fast(&v_ivs[v], &v_ivs[u])
                                     : iv_overlap_closed(&v_ivs[v], &v_ivs[u])) {
                                clash = true;
                                break;
                            }
                        }
                    }
                    if (!clash) {
                        chosen_sidx = s;
                        break;
                    }
                }
            }

            if (chosen_sidx != UINT32_MAX) {
                vi->spill_slot = (int32_t)spill_slot_ids[chosen_sidx];
                sp_slot_i[v]   = chosen_sidx;
                spill_v_next[v] = spill_slot_head[chosen_sidx];
                spill_slot_head[chosen_sidx] = v;
                if (v_start < spill_slot_min_start[chosen_sidx]) spill_slot_min_start[chosen_sidx] = v_start;
                if (v_end > spill_slot_max_end[chosen_sidx])     spill_slot_max_end[chosen_sidx]   = v_end;
            } else {
                uint32_t sid = mfunc_add_slot(mf, sz, al, true);
                vi->spill_slot = (int32_t)sid;
                sp_slot_i[v]   = num_spill_slots;
                spill_slot_ids[num_spill_slots]       = sid;
                spill_slot_sz[num_spill_slots]        = sz;
                spill_slot_al[num_spill_slots]        = al;
                spill_slot_head[num_spill_slots]      = v;
                spill_slot_min_start[num_spill_slots] = v_start;
                spill_slot_max_end[num_spill_slots]   = v_end;
                spill_v_next[v] = UINT32_MAX;
                num_spill_slots++;
            }
        }
        free(sp_hints);
        free(sp_order);
        free(sp_slot_i);
    }
    free(alias_assigned);
    free(fb_remat_kind);
    free(zext_src);
    free(sp_elig);
    if (reuse_spill_slots && num_spill_slots > 0u) {
        coalesce_forwarding_phi_slots(mf, desc, blk_weight, remat_ok, rt_pin, spill_preg, v_ivs,
                                      spill_slot_ids, spill_slot_sz, spill_slot_al,
                                      spill_slot_head, spill_slot_min_start, spill_slot_max_end,
                                      spill_v_next, num_spill_slots);
    }

    free(rt_pin);
    free(spill_slot_ids);
    free(spill_slot_sz);
    free(spill_slot_al);
    free(spill_slot_head);
    free(spill_slot_min_start);
    free(spill_slot_max_end);
    free(spill_v_next);

    if (cold.num_cold_split == 0u && cold.b_out != NULL) {
        free(cold.b_out);
        cold.b_out = NULL;
    }

    gap_split_build_plan(mf, v_ivs, &gap);

    LoopPromoPlan promo;
    run_loop_spill_promotion(mf, desc, blk_weight, remat_ok, no_rw_promo, spill_preg,
                             v_ivs, fixed_ivs, &promo);

    bool ok = rewrite_blocks(mf, desc, v_ivs, remat_ok, remat_inst, elide_def,
                             spill_preg, &cold, &gap, &promo, diag);
    gap_split_ctx_free(&gap);
    loop_promo_free(&promo);
    free(spill_preg);
    free(no_rw_promo);
    free(elide_def);

    if (ok) {
        mfunc_layout_blocks(mf);
    }

    for (uint32_t v = 0u; v < nv; ++v) free(v_ivs[v].ranges);
    for (uint32_t r = 0u; r < 64u; ++r) {
        free(fixed_ivs[r].ranges);
        free(explicit_fixed_ivs[r].ranges);
    }
    free(call_iv.ranges);
    free(cold.can_cold_split);
    free(cold.cold_slot);
    free(cold.b_out);
    free(v_ivs);
    free(blk_weight);
    free(remat_ok);
    free(remat_inst);
    return ok;
}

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

static const MPReg X64_GP_REGS_NOFP[] = {
    /* Frameless SysV x86-64: rbp reclaimed as 6th callee-saved GP register (13 GPRs total!) */
    X64_R8, X64_R9, X64_RSI, X64_RDI, X64_RAX, X64_RDX, X64_RCX,
    X64_RBX, X64_R12, X64_R13, X64_R14, X64_R15, X64_RBP
};
#define NUM_X64_GP_REGS_NOFP ((uint32_t)(sizeof(X64_GP_REGS_NOFP) / sizeof(X64_GP_REGS_NOFP[0])))

static const MPReg X64_WIN_GP_REGS[] = {
    /* Win64 caller-saved first (r10, r11 reserved scratch) */
    X64_R8, X64_R9, X64_RAX, X64_RDX, X64_RCX,
    /* Win64 callee-saved (rdi, rsi, rbx, r12..r15) */
    X64_RBX, X64_RSI, X64_RDI, X64_R12, X64_R13, X64_R14, X64_R15
};
#define NUM_X64_WIN_GP_REGS ((uint32_t)(sizeof(X64_WIN_GP_REGS) / sizeof(X64_WIN_GP_REGS[0])))

static const MPReg X64_WIN_GP_REGS_NOFP[] = {
    /* Frameless Win64 x86-64: rbp reclaimed as 8th callee-saved GP register (13 GPRs total!) */
    X64_R8, X64_R9, X64_RAX, X64_RDX, X64_RCX,
    X64_RBX, X64_RSI, X64_RDI, X64_R12, X64_R13, X64_R14, X64_R15, X64_RBP
};
#define NUM_X64_WIN_GP_REGS_NOFP ((uint32_t)(sizeof(X64_WIN_GP_REGS_NOFP) / sizeof(X64_WIN_GP_REGS_NOFP[0])))

static const MPReg X64_FP_REGS[] = {
    /* xmm0..xmm13 allocatable (xmm14..xmm15 reserved scratch) */
    X64_XMM(0), X64_XMM(1), X64_XMM(2),  X64_XMM(3),  X64_XMM(4),
    X64_XMM(5), X64_XMM(6), X64_XMM(7),  X64_XMM(8),  X64_XMM(9),
    X64_XMM(10), X64_XMM(11), X64_XMM(12), X64_XMM(13)
};
#define NUM_X64_FP_REGS ((uint32_t)(sizeof(X64_FP_REGS) / sizeof(X64_FP_REGS[0])))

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

static const MPReg PPC_GP_REGS_NOFP[] = {
    /* Frameless PPC32/PPC64: caller-saved r3..r10; callee-saved r14..r29, r31 (FP reclaimed, 25 GP regs) */
    PPC_R3, PPC_R4, PPC_R5, PPC_R6, PPC_R7, PPC_R8, PPC_R9, PPC_R10,
    PPC_GP(14), PPC_GP(15), PPC_GP(16), PPC_GP(17), PPC_GP(18), PPC_GP(19),
    PPC_GP(20), PPC_GP(21), PPC_GP(22), PPC_GP(23), PPC_GP(24), PPC_GP(25),
    PPC_GP(26), PPC_GP(27), PPC_GP(28), PPC_GP(29), PPC_FP_REG
};
#define NUM_PPC_GP_REGS_NOFP ((uint32_t)(sizeof(PPC_GP_REGS_NOFP) / sizeof(PPC_GP_REGS_NOFP[0])))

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

static const MPReg ARM32_GP_REGS_R7[] = {
    T2_R0, T2_R1, T2_R2, T2_R3,
    T2_R4, T2_R5, T2_R6, T2_FP_REG, T2_R8, T2_R9
};
#define NUM_ARM32_GP_REGS_R7 ((uint32_t)(sizeof(ARM32_GP_REGS_R7) / sizeof(ARM32_GP_REGS_R7[0])))

static const MPReg ARM32_GP_REGS_LR[] = {
    T2_R0, T2_R1, T2_R2, T2_R3,
    T2_R4, T2_R5, T2_R6, T2_R8, T2_R9, T2_LR
};
#define NUM_ARM32_GP_REGS_LR ((uint32_t)(sizeof(ARM32_GP_REGS_LR) / sizeof(ARM32_GP_REGS_LR[0])))

static const MPReg ARM32_GP_REGS_R7_LR[] = {
    /* ARM32 leaf without FP: r0..r9, lr (11 GP regs; r10..r12 scratch) */
    T2_R0, T2_R1, T2_R2, T2_R3,
    T2_R4, T2_R5, T2_R6, T2_FP_REG, T2_R8, T2_R9, T2_LR
};
#define NUM_ARM32_GP_REGS_R7_LR ((uint32_t)(sizeof(ARM32_GP_REGS_R7_LR) / sizeof(ARM32_GP_REGS_R7_LR[0])))

static const MPReg ARM32_GP_REGS_CALL_LR[] = {
    T2_R0, T2_R1, T2_R2, T2_R3, T2_LR,
    T2_R4, T2_R5, T2_R6, T2_R8, T2_R9
};
#define NUM_ARM32_GP_REGS_CALL_LR ((uint32_t)(sizeof(ARM32_GP_REGS_CALL_LR) / sizeof(ARM32_GP_REGS_CALL_LR[0])))

static const MPReg ARM32_GP_REGS_CALL_R7_LR[] = {
    /* ARM32 non-leaf without FP: caller-saved r0..r3, lr first, then r4..r9 (11 GP regs!) */
    T2_R0, T2_R1, T2_R2, T2_R3, T2_LR,
    T2_R4, T2_R5, T2_R6, T2_FP_REG, T2_R8, T2_R9
};
#define NUM_ARM32_GP_REGS_CALL_R7_LR ((uint32_t)(sizeof(ARM32_GP_REGS_CALL_R7_LR) / sizeof(ARM32_GP_REGS_CALL_R7_LR[0])))

static const MPReg T2_GP_REGS_T2[] = {
    /* Thumb-2 2-scratch pool (r12=scratch0, r11=scratch1; r10 reclaimed!): r0..r6, r8..r10 */
    T2_R0, T2_R1, T2_R2, T2_R3,
    T2_R4, T2_R5, T2_R6, T2_R8, T2_R9, T2_R10
};
#define NUM_T2_GP_REGS_T2 ((uint32_t)(sizeof(T2_GP_REGS_T2) / sizeof(T2_GP_REGS_T2[0])))

static const MPReg T2_GP_REGS_R7[] = {
    /* Low regs r0..r7 first for maximum 16-bit Thumb-2 density, then r8..r10 (11 GP regs) */
    T2_R0, T2_R1, T2_R2, T2_R3,
    T2_R4, T2_R5, T2_R6, T2_FP_REG, T2_R8, T2_R9, T2_R10
};
#define NUM_T2_GP_REGS_R7 ((uint32_t)(sizeof(T2_GP_REGS_R7) / sizeof(T2_GP_REGS_R7[0])))

static const MPReg T2_GP_REGS_LR[] = {
    /* Leaf function with FP (r7 reserved): r0..r6, r8..r10, lr (11 GP regs) */
    T2_R0, T2_R1, T2_R2, T2_R3,
    T2_R4, T2_R5, T2_R6, T2_R8, T2_R9, T2_R10, T2_LR
};
#define NUM_T2_GP_REGS_LR ((uint32_t)(sizeof(T2_GP_REGS_LR) / sizeof(T2_GP_REGS_LR[0])))

static const MPReg T2_GP_REGS_R7_LR[] = {
    /* Leaf function without FP: all 8 low regs r0..r7 first, then r8..r10, lr (12 GP regs!) */
    T2_R0, T2_R1, T2_R2, T2_R3,
    T2_R4, T2_R5, T2_R6, T2_FP_REG, T2_R8, T2_R9, T2_R10, T2_LR
};
#define NUM_T2_GP_REGS_R7_LR ((uint32_t)(sizeof(T2_GP_REGS_R7_LR) / sizeof(T2_GP_REGS_R7_LR[0])))

static const MPReg T2_GP_REGS_CALL_LR[] = {
    /* Non-leaf function with FP: caller-saved r0..r3, lr (already pushed!), then r4..r6, r8..r10 */
    T2_R0, T2_R1, T2_R2, T2_R3, T2_LR,
    T2_R4, T2_R5, T2_R6, T2_R8, T2_R9, T2_R10
};
#define NUM_T2_GP_REGS_CALL_LR ((uint32_t)(sizeof(T2_GP_REGS_CALL_LR) / sizeof(T2_GP_REGS_CALL_LR[0])))

static const MPReg T2_GP_REGS_CALL_R7_LR[] = {
    /* Non-leaf function without FP: caller-saved r0..r3, lr first, then callee-saved r4..r10 (12 GP regs!) */
    T2_R0, T2_R1, T2_R2, T2_R3, T2_LR,
    T2_R4, T2_R5, T2_R6, T2_FP_REG, T2_R8, T2_R9, T2_R10
};
#define NUM_T2_GP_REGS_CALL_R7_LR ((uint32_t)(sizeof(T2_GP_REGS_CALL_R7_LR) / sizeof(T2_GP_REGS_CALL_R7_LR[0])))

static const MPReg T1_GP_REGS[] = {
    /* ARMv6-M Thumb-1 low registers only (with FP r7 reserved): caller-saved r0..r3, callee-saved r4..r6
     * (r7=FP, r10..r12 reserved high-reg spill scratches marshaled in thumb1_asm.c) */
    T2_R0, T2_R1, T2_R2, T2_R3,
    T2_R4, T2_R5, T2_R6
};
#define NUM_T1_GP_REGS ((uint32_t)(sizeof(T1_GP_REGS) / sizeof(T1_GP_REGS[0])))

static const MPReg T1_GP_REGS_R7[] = {
    /* ARMv6-M Thumb-1 frameless pool (all 8 low regs r0..r7!) */
    T2_R0, T2_R1, T2_R2, T2_R3,
    T2_R4, T2_R5, T2_R6, T2_FP_REG
};
#define NUM_T1_GP_REGS_R7 ((uint32_t)(sizeof(T1_GP_REGS_R7) / sizeof(T1_GP_REGS_R7[0])))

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

static const MPReg XT_GP_REGS_NOFP[] = {
    /* Frameless Xtensa Call0 (!has_alloca_dyn && !is_variadic): a15 (FP) reclaimed (10 GP regs). */
    XT_A2, XT_A3, XT_A4, XT_A5, XT_A6, XT_A7,
    XT_A12, XT_A13, XT_A14, XT_FP
};
#define NUM_XT_GP_REGS_NOFP ((uint32_t)(sizeof(XT_GP_REGS_NOFP) / sizeof(XT_GP_REGS_NOFP[0])))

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

static const MPReg MIPS64_GP_REGS_NOFP[] = {
    /* Frameless MIPS64 N64 (!has_alloca_dyn && !is_variadic && !has_reg_byval_home): $30 (FP) reclaimed (20 GP regs). */
    MIPS_V0, MIPS_V1, MIPS_A0, MIPS_A1, MIPS_A2, MIPS_A3,
    MIPS_T0, MIPS_T1, MIPS_T2, MIPS_T3, MIPS_T4, MIPS_T5,
    MIPS_GP(16), MIPS_GP(17), MIPS_GP(18), MIPS_GP(19),
    MIPS_GP(20), MIPS_GP(21), MIPS_GP(22), MIPS_FP_REG
};
#define NUM_MIPS64_GP_REGS_NOFP ((uint32_t)(sizeof(MIPS64_GP_REGS_NOFP) / sizeof(MIPS64_GP_REGS_NOFP[0])))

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

static const MPReg S390_GP_REGS_NOFP[] = {
    /* When !has_alloca_dyn && !is_variadic, %r11 (FP) is also free for GP allocation (10 GP regs). */
    S390_R2, S390_R3, S390_R4, S390_R5,
    S390_R6, S390_GP(7u), S390_GP(8u), S390_GP(9u), S390_R10, S390_FP_REG
};
#define NUM_S390_GP_REGS_NOFP ((uint32_t)(sizeof(S390_GP_REGS_NOFP) / sizeof(S390_GP_REGS_NOFP[0])))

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

typedef struct {
    const MPReg *gp_pool;
    uint32_t     gp_pool_len;
    const MPReg *fp_pool;
    uint32_t     fp_pool_len;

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
    uint8_t      fixed_spill_align;         /* 0 => natural alignment (== spill size) */
    uint8_t      cs_fp_max_preserved_bytes; /* Max FP reg bytes preserved across calls (8=AAPCS64/FP64, 16=Win64 x64, 0=none) */
    uint32_t     direct_slot_disp_max;      /* Max est frame bytes for direct GP spill load/store without scratch clobber (UINT32_MAX=always, 0=never) */
    uint32_t     direct_fp_slot_disp_max;   /* Max est frame bytes for direct FP spill load/store without GP scratch clobber (UINT32_MAX=always, 0=never) */

    /* Declarative per-architecture register-capacity & rematerialization tunings */
    uint8_t      sym_addr_remat_use_max;        /* Max uses for SYM_ADDR remat (0 = unlimited) */
    uint16_t     frame_addr_cost2_lim;          /* Est frame bytes above which MI_FRAME_ADDR remat is cost 2 (0 = never) */
    bool         sym_addr_remat_cost2;          /* True if SYM_ADDR remat is 2-insn/mem (cost 2); false if 1-insn (e.g. s390x larl) */
    bool         preserve_hoisted_cost2_remat;  /* True on ample-GP ISAs (>8 GP regs): keep hoisted cost-2 remats at cost 0 */
    bool         allow_cold_call_split;         /* True on wide 64-bit ISAs with ample caller-saved regs */

    /* Optional secondary GP spill-register pool for split-regfile ISAs (e.g. Thumb-1 r8..r10).
     * Non-overlapping spilled GP intervals are promoted into these registers via 1-cycle MI_COPY
     * before falling back to stack slots. */
    const MPReg *spill_gp_regs;
    uint32_t     spill_gp_regs_len;
} ArchRegDesc;

static const ArchRegDesc DESC_ARM64 = {
    A64_GP_REGS, NUM_A64_GP_REGS, A64_FP_REGS, NUM_A64_FP_REGS,
    REG_RANGE(A64_GP(19), A64_GP(28)),
    REG_RANGE(A64_FP(8), A64_FP(15)),
    REG_RANGE(A64_GP(0), A64_GP(15)) | REG_RANGE(A64_FP(0), A64_FP(7)) | REG_RANGE(A64_FP(16), A64_FP(31)),
    UINT64_MAX,
    { A64_SCRATCH_GP0, A64_SCRATCH_GP1, A64_SCRATCH_GP2 }, 3u,
    { A64_SCRATCH_FP0, A64_SCRATCH_FP1, A64_SCRATCH_FP2 },
    A64_SCRATCH_GP1, A64_SCRATCH_GP0, A64_SCRATCH_GP2, A64_SCRATCH_FP2, A64_SCRATCH_FP1,
    IMM_LOAD_A64, MI_NOP, FP_IMM_G2F, MI_NOP, MI_A64_FMOV_G2F,
    4u, 0u, 8u, 15800u, 15800u,
    0u, 0u, false, true, true,
    NULL, 0u
};

static const ArchRegDesc DESC_X64_SYSV = {
    X64_GP_REGS, NUM_X64_GP_REGS, X64_FP_REGS, NUM_X64_FP_REGS,
    REG_BIT(X64_RBX) | REG_RANGE(X64_R12, X64_R15),
    0u,
    REG_BIT(X64_RAX) | REG_BIT(X64_RCX) | REG_BIT(X64_RDX) | REG_BIT(X64_RSI) | REG_BIT(X64_RDI) |
        REG_RANGE(X64_R8, X64_R11) | REG_RANGE(X64_XMM(0), X64_XMM(15)),
    REG_RANGE(0, 15) | REG_RANGE(32, 47),
    { X64_SCRATCH_GP0, X64_SCRATCH_GP1, MREG_NONE }, 2u,
    { X64_SCRATCH_FP1, X64_SCRATCH_FP2, MREG_NONE },
    X64_SCRATCH_GP1, X64_SCRATCH_GP1, X64_SCRATCH_GP0, X64_SCRATCH_FP2, X64_SCRATCH_FP1,
    IMM_LOAD_OP_U32_OR_64, MI_X64_MOV_RI, FP_IMM_DIRECT, MI_X64_MOVX_RI, MI_NOP,
    4u, 0u, 0u, UINT32_MAX, UINT32_MAX,
    0u, 0u, true, true, true,
    NULL, 0u
};

static const ArchRegDesc DESC_X64_SYSV_NOFP = {
    X64_GP_REGS_NOFP, NUM_X64_GP_REGS_NOFP, X64_FP_REGS, NUM_X64_FP_REGS,
    REG_BIT(X64_RBX) | REG_BIT(X64_RBP) | REG_RANGE(X64_R12, X64_R15),
    0u,
    REG_BIT(X64_RAX) | REG_BIT(X64_RCX) | REG_BIT(X64_RDX) | REG_BIT(X64_RSI) | REG_BIT(X64_RDI) |
        REG_RANGE(X64_R8, X64_R11) | REG_RANGE(X64_XMM(0), X64_XMM(15)),
    REG_RANGE(0, 15) | REG_RANGE(32, 47),
    { X64_SCRATCH_GP0, X64_SCRATCH_GP1, MREG_NONE }, 2u,
    { X64_SCRATCH_FP1, X64_SCRATCH_FP2, MREG_NONE },
    X64_SCRATCH_GP1, X64_SCRATCH_GP1, X64_SCRATCH_GP0, X64_SCRATCH_FP2, X64_SCRATCH_FP1,
    IMM_LOAD_OP_U32_OR_64, MI_X64_MOV_RI, FP_IMM_DIRECT, MI_X64_MOVX_RI, MI_NOP,
    4u, 0u, 0u, UINT32_MAX, UINT32_MAX,
    0u, 0u, true, true, true,
    NULL, 0u
};

static const ArchRegDesc DESC_X64_WIN = {
    X64_WIN_GP_REGS, NUM_X64_WIN_GP_REGS, X64_FP_REGS, NUM_X64_FP_REGS,
    REG_BIT(X64_RBX) | REG_BIT(X64_RSI) | REG_BIT(X64_RDI) | REG_RANGE(X64_R12, X64_R15),
    REG_RANGE(X64_XMM(6), X64_XMM(15)),
    REG_BIT(X64_RAX) | REG_BIT(X64_RCX) | REG_BIT(X64_RDX) |
        REG_RANGE(X64_R8, X64_R11) | REG_RANGE(X64_XMM(0), X64_XMM(5)),
    REG_RANGE(0, 15) | REG_RANGE(32, 47),
    { X64_SCRATCH_GP0, X64_SCRATCH_GP1, MREG_NONE }, 2u,
    { X64_SCRATCH_FP1, X64_SCRATCH_FP2, MREG_NONE },
    X64_SCRATCH_GP1, X64_SCRATCH_GP1, X64_SCRATCH_GP0, X64_SCRATCH_FP2, X64_SCRATCH_FP1,
    IMM_LOAD_OP_U32_OR_64, MI_X64_MOV_RI, FP_IMM_DIRECT, MI_X64_MOVX_RI, MI_NOP,
    4u, 0u, 16u, UINT32_MAX, UINT32_MAX,
    0u, 0u, true, true, true,
    NULL, 0u
};

static const ArchRegDesc DESC_X64_WIN_NOFP = {
    X64_WIN_GP_REGS_NOFP, NUM_X64_WIN_GP_REGS_NOFP, X64_FP_REGS, NUM_X64_FP_REGS,
    REG_BIT(X64_RBX) | REG_BIT(X64_RBP) | REG_BIT(X64_RSI) | REG_BIT(X64_RDI) | REG_RANGE(X64_R12, X64_R15),
    REG_RANGE(X64_XMM(6), X64_XMM(15)),
    REG_BIT(X64_RAX) | REG_BIT(X64_RCX) | REG_BIT(X64_RDX) |
        REG_RANGE(X64_R8, X64_R11) | REG_RANGE(X64_XMM(0), X64_XMM(5)),
    REG_RANGE(0, 15) | REG_RANGE(32, 47),
    { X64_SCRATCH_GP0, X64_SCRATCH_GP1, MREG_NONE }, 2u,
    { X64_SCRATCH_FP1, X64_SCRATCH_FP2, MREG_NONE },
    X64_SCRATCH_GP1, X64_SCRATCH_GP1, X64_SCRATCH_GP0, X64_SCRATCH_FP2, X64_SCRATCH_FP1,
    IMM_LOAD_OP_U32_OR_64, MI_X64_MOV_RI, FP_IMM_DIRECT, MI_X64_MOVX_RI, MI_NOP,
    4u, 0u, 16u, UINT32_MAX, UINT32_MAX,
    0u, 0u, true, true, true,
    NULL, 0u
};

static const ArchRegDesc DESC_I386 = {
    I386_GP_REGS, NUM_I386_GP_REGS, I386_FP_REGS, NUM_I386_FP_REGS,
    REG_BIT(X64_RBX) | REG_BIT(X64_RSI) | REG_BIT(X64_RDI),
    0u,
    REG_BIT(X64_RAX) | REG_BIT(X64_RCX) | REG_BIT(X64_RDX) | REG_RANGE(X64_XMM(0), X64_XMM(7)),
    REG_RANGE(0, 7) | REG_RANGE(32, 39),
    { I386_SCRATCH_GP0, I386_SCRATCH_GP1, MREG_NONE }, 2u,
    { I386_SCRATCH_FP0, I386_SCRATCH_FP1, I386_SCRATCH_FP2 },
    I386_SCRATCH_GP1, I386_SCRATCH_GP0, I386_SCRATCH_GP1, I386_SCRATCH_FP2, I386_SCRATCH_FP1,
    IMM_LOAD_OP_U32, MI_X64_MOV_RI, FP_IMM_DIRECT, MI_RV32_LOAD_IMM_F64, MI_NOP,
    4u, 0u, 0u, UINT32_MAX, UINT32_MAX,
    0u, 0u, true, false, false,
    NULL, 0u
};

static const ArchRegDesc DESC_RV32 = {
    RV32_GP_REGS, NUM_RV32_GP_REGS, RV32_FP_REGS, NUM_RV32_FP_REGS,
    REG_BIT(RV32_S0) | REG_BIT(RV32_S1) | REG_RANGE(RV32_GP(18), RV32_GP(27)),
    REG_BIT(RV32_FP(8)) | REG_BIT(RV32_FP(9)) | REG_RANGE(RV32_FP(18), RV32_FP(27)),
    REG_BIT(RV32_RA) | REG_RANGE(RV32_T0, RV32_T2) | REG_RANGE(RV32_A0, RV32_A7) | REG_RANGE(RV32_T3, RV32_T6) |
        REG_RANGE(RV32_FP(0), RV32_FP(7)) | REG_RANGE(RV32_FP(10), RV32_FP(17)) | REG_RANGE(RV32_FP(28), RV32_FP(31)),
    UINT64_MAX,
    { RV32_SCRATCH_GP0, RV32_SCRATCH_GP1, RV32_SCRATCH_GP2 }, 3u,
    { RV32_SCRATCH_FP0, RV32_SCRATCH_FP1, RV32_SCRATCH_FP2 },
    RV32_SCRATCH_GP1, RV32_SCRATCH_GP0, RV32_SCRATCH_GP2, RV32_SCRATCH_FP2, RV32_SCRATCH_FP1,
    IMM_LOAD_OP_SEXT32, MI_RV32_LI, FP_IMM_DIRECT_F64_ONLY, MI_RV32_LOAD_IMM_F64, MI_RV32_FMV_W_X,
    4u, 0u, 8u, 1800u, 1800u,
    8u, 2000u, true, true, false,
    NULL, 0u
};

static const ArchRegDesc DESC_RV32EC = {
    RV32EC_GP_REGS, NUM_RV32EC_GP_REGS, NULL, 0u,
    REG_BIT(RV32_S0) | REG_BIT(RV32_S1),
    0u,
    REG_BIT(RV32_RA) | REG_RANGE(RV32_T0, RV32_T2) | REG_RANGE(RV32_A0, RV32_A5),
    REG_RANGE(0, 15),
    { RV32_T0, RV32_T1, RV32_T2 }, 3u,
    { MREG_NONE, MREG_NONE, MREG_NONE },
    RV32_T1, RV32_T0, RV32_T2, MREG_NONE, MREG_NONE,
    IMM_LOAD_OP_SEXT32, MI_RV32_LI, FP_IMM_G2F, MI_NOP, MI_NOP,
    4u, 0u, 0u, 1950u, 0u,
    8u, 2000u, true, false, false,
    NULL, 0u
};

static const ArchRegDesc DESC_RV64 = {
    RV32_GP_REGS, NUM_RV32_GP_REGS, RV32_FP_REGS, NUM_RV32_FP_REGS,
    REG_BIT(RV32_S1) | REG_RANGE(RV32_GP(18), RV32_GP(27)),
    REG_BIT(RV32_FP(8)) | REG_BIT(RV32_FP(9)) | REG_RANGE(RV32_FP(18), RV32_FP(27)),
    REG_BIT(RV32_RA) | REG_RANGE(RV32_T0, RV32_T2) | REG_RANGE(RV32_A0, RV32_A7) | REG_RANGE(RV32_T3, RV32_T6) |
        REG_RANGE(RV32_FP(0), RV32_FP(7)) | REG_RANGE(RV32_FP(10), RV32_FP(17)) | REG_RANGE(RV32_FP(28), RV32_FP(31)),
    UINT64_MAX,
    { RV32_SCRATCH_GP0, RV32_SCRATCH_GP1, RV32_SCRATCH_GP2 }, 3u,
    { RV32_SCRATCH_FP0, RV32_SCRATCH_FP1, RV32_SCRATCH_FP2 },
    RV32_SCRATCH_GP1, RV32_SCRATCH_GP0, RV32_SCRATCH_GP2, RV32_SCRATCH_FP2, RV32_SCRATCH_FP1,
    IMM_LOAD_OP_SEXT32_64, MI_RV32_LI, FP_IMM_G2F, MI_NOP, MI_RV32_FMV_W_X,
    4u, 0u, 8u, 1700u, 1700u,
    8u, 0u, true, true, true,
    NULL, 0u
};

static const ArchRegDesc DESC_LOONGARCH64 = {
    LA64_GP_REGS, NUM_LA64_GP_REGS, LA64_FP_REGS, NUM_LA64_FP_REGS,
    REG_BIT(RV32_S1) | REG_RANGE(RV32_GP(18), RV32_GP(25)),
    REG_BIT(RV32_FP(8)) | REG_BIT(RV32_FP(9)) | REG_RANGE(RV32_FP(18), RV32_FP(23)),
    REG_BIT(RV32_RA) | REG_RANGE(RV32_T0, RV32_T2) | REG_RANGE(RV32_A0, RV32_A7) | REG_RANGE(RV32_T3, RV32_T6) |
        REG_RANGE(RV32_FP(0), RV32_FP(7)) | REG_RANGE(RV32_FP(10), RV32_FP(17)) | REG_RANGE(RV32_FP(28), RV32_FP(31)),
    UINT64_MAX,
    { RV32_SCRATCH_GP0, RV32_SCRATCH_GP1, RV32_SCRATCH_GP2 }, 3u,
    { RV32_SCRATCH_FP0, RV32_SCRATCH_FP1, RV32_SCRATCH_FP2 },
    RV32_SCRATCH_GP1, RV32_SCRATCH_GP0, RV32_SCRATCH_GP2, RV32_SCRATCH_FP2, RV32_SCRATCH_FP1,
    IMM_LOAD_OP_SEXT32_64, MI_RV32_LI, FP_IMM_G2F, MI_NOP, MI_RV32_FMV_W_X,
    4u, 0u, 8u, 1700u, 1700u,
    0u, 0u, true, true, true,
    NULL, 0u
};

static const ArchRegDesc DESC_PPC32 = {
    PPC_GP_REGS, NUM_PPC_GP_REGS, PPC_FP_REGS, NUM_PPC_FP_REGS,
    REG_RANGE(PPC_GP(14), PPC_GP(30)),
    REG_RANGE(PPC_FP(14), PPC_FP(31)),
    REG_BIT(PPC_R0) | REG_RANGE(PPC_R3, PPC_R12) | REG_RANGE(PPC_FP(0), PPC_FP(13)),
    UINT64_MAX,
    { PPC_SCRATCH_GP0, PPC_SCRATCH_GP1, PPC_SCRATCH_GP2 }, 3u,
    { PPC_SCRATCH_FP0, PPC_SCRATCH_FP1, PPC_SCRATCH_FP2 },
    PPC_SCRATCH_GP1, PPC_SCRATCH_GP0, PPC_SCRATCH_GP1, PPC_SCRATCH_FP2, PPC_SCRATCH_FP1,
    IMM_LOAD_OP_SEXT32, MI_PPC_LI, FP_IMM_DIRECT, MI_PPC_LOAD_IMM_FP, MI_NOP,
    4u, 0u, 8u, 32000u, 32000u,
    0u, 0u, false, true, false,
    NULL, 0u
};

static const ArchRegDesc DESC_PPC32_NOFP = {
    PPC_GP_REGS_NOFP, NUM_PPC_GP_REGS_NOFP, PPC_FP_REGS, NUM_PPC_FP_REGS,
    REG_RANGE(PPC_GP(14), PPC_FP_REG),
    REG_RANGE(PPC_FP(14), PPC_FP(31)),
    REG_BIT(PPC_R0) | REG_RANGE(PPC_R3, PPC_R12) | REG_RANGE(PPC_FP(0), PPC_FP(13)),
    UINT64_MAX,
    { PPC_SCRATCH_GP0, PPC_SCRATCH_GP1, PPC_SCRATCH_GP2 }, 3u,
    { PPC_SCRATCH_FP0, PPC_SCRATCH_FP1, PPC_SCRATCH_FP2 },
    PPC_SCRATCH_GP1, PPC_SCRATCH_GP0, PPC_SCRATCH_GP1, PPC_SCRATCH_FP2, PPC_SCRATCH_FP1,
    IMM_LOAD_OP_SEXT32, MI_PPC_LI, FP_IMM_DIRECT, MI_PPC_LOAD_IMM_FP, MI_NOP,
    4u, 0u, 8u, 32000u, 32000u,
    0u, 0u, false, true, false,
    NULL, 0u
};

static const ArchRegDesc DESC_PPC64 = {
    PPC_GP_REGS, NUM_PPC_GP_REGS, PPC64_FP_REGS, NUM_PPC64_FP_REGS,
    REG_RANGE(PPC_GP(14), PPC_GP(30)),
    REG_RANGE(PPC_FP(14), PPC_FP(31)),
    REG_BIT(PPC_R0) | REG_RANGE(PPC_R3, PPC_R12) | REG_RANGE(PPC_FP(0), PPC_FP(13)),
    UINT64_MAX,
    { PPC_SCRATCH_GP0, PPC_SCRATCH_GP1, PPC_SCRATCH_GP2 }, 3u,
    { PPC64_SCRATCH_FP0, PPC64_SCRATCH_FP1, PPC64_SCRATCH_FP2 },
    PPC_SCRATCH_GP1, PPC_SCRATCH_GP0, PPC_SCRATCH_GP1, PPC64_SCRATCH_FP2, PPC64_SCRATCH_FP1,
    IMM_LOAD_OP_SEXT32_64, MI_PPC_LI, FP_IMM_DIRECT, MI_PPC_LOAD_IMM_FP, MI_NOP,
    4u, 0u, 8u, 32000u, 32000u,
    0u, 0u, false, true, true,
    NULL, 0u
};

static const ArchRegDesc DESC_PPC64_NOFP = {
    PPC_GP_REGS_NOFP, NUM_PPC_GP_REGS_NOFP, PPC64_FP_REGS, NUM_PPC64_FP_REGS,
    REG_RANGE(PPC_GP(14), PPC_FP_REG),
    REG_RANGE(PPC_FP(14), PPC_FP(31)),
    REG_BIT(PPC_R0) | REG_RANGE(PPC_R3, PPC_R12) | REG_RANGE(PPC_FP(0), PPC_FP(13)),
    UINT64_MAX,
    { PPC_SCRATCH_GP0, PPC_SCRATCH_GP1, PPC_SCRATCH_GP2 }, 3u,
    { PPC64_SCRATCH_FP0, PPC64_SCRATCH_FP1, PPC64_SCRATCH_FP2 },
    PPC_SCRATCH_GP1, PPC_SCRATCH_GP0, PPC_SCRATCH_GP1, PPC64_SCRATCH_FP2, PPC64_SCRATCH_FP1,
    IMM_LOAD_OP_SEXT32_64, MI_PPC_LI, FP_IMM_DIRECT, MI_PPC_LOAD_IMM_FP, MI_NOP,
    4u, 0u, 8u, 32000u, 32000u,
    0u, 0u, false, true, true,
    NULL, 0u
};

static const ArchRegDesc DESC_AVR = {
    AVR_GP_REGS, NUM_AVR_GP_REGS, NULL, 0u,
    REG_RANGE(AVR_PAIR(1), AVR_PAIR(8)),
    0u,
    REG_BIT(AVR_R0R1) | REG_RANGE(AVR_R18R19, AVR_R24R25) | REG_BIT(AVR_X) | REG_BIT(AVR_Z),
    REG_RANGE(0, 15),
    { AVR_SCRATCH_GP0, AVR_SCRATCH_GP1, AVR_SCRATCH_GP2 }, 3u,
    { MREG_NONE, MREG_NONE, MREG_NONE },
    AVR_SCRATCH_GP1, AVR_SCRATCH_GP0, AVR_SCRATCH_GP1, MREG_NONE, MREG_NONE,
    IMM_LOAD_OP_U16, MI_AVR_LI, FP_IMM_G2F, MI_NOP, MI_NOP,
    2u, 1u, 0u, 60u, 0u,
    0u, 0u, false, false, false,
    NULL, 0u
};

static const ArchRegDesc DESC_MSP430 = {
    MSP_GP_REGS, NUM_MSP_GP_REGS, NULL, 0u,
    REG_RANGE(MSP_R5, MSP_R10),
    0u,
    REG_RANGE(MSP_R11, MSP_R15),
    REG_RANGE(0, 15),
    { MSP_SCRATCH_GP0, MSP_SCRATCH_GP1, MSP_SCRATCH_GP2 }, 3u,
    { MREG_NONE, MREG_NONE, MREG_NONE },
    MSP_SCRATCH_GP1, MSP_SCRATCH_GP0, MSP_SCRATCH_GP1, MREG_NONE, MREG_NONE,
    IMM_LOAD_OP_U16, MI_AVR_LI, FP_IMM_G2F, MI_NOP, MI_NOP,
    2u, 2u, 0u, UINT32_MAX, 0u,
    0u, 0u, false, false, false,
    NULL, 0u
};

static const ArchRegDesc DESC_M68K = {
    M68K_GP_REGS, NUM_M68K_GP_REGS, M68K_FP_REGS, NUM_M68K_FP_REGS,
    REG_RANGE(M68K_D2, M68K_D7),
    REG_RANGE(M68K_FP(2), M68K_FP(7)),
    REG_BIT(M68K_D0) | REG_BIT(M68K_D1) | REG_BIT(M68K_A0) | REG_BIT(M68K_A1) |
        REG_BIT(M68K_FP(0)) | REG_BIT(M68K_FP(1)),
    REG_RANGE(0, 15) | REG_RANGE(32, 39),
    { M68K_SCRATCH_GP0, M68K_SCRATCH_GP1, M68K_SCRATCH_GP2 }, 3u,
    { M68K_SCRATCH_FP0, M68K_SCRATCH_FP1, M68K_SCRATCH_FP2 },
    M68K_SCRATCH_GP1, M68K_SCRATCH_GP0, M68K_SCRATCH_GP1, M68K_SCRATCH_FP2, M68K_SCRATCH_FP1,
    IMM_LOAD_OP_SEXT32, MI_T2_LI, FP_IMM_DIRECT, MI_T2_LOAD_IMM_FP, MI_NOP,
    4u, 0u, 8u, 32000u, 32000u,
    0u, 0u, false, false, false,
    NULL, 0u
};

static const ArchRegDesc DESC_SPARC32 = {
    SPARC_GP_REGS, NUM_SPARC_GP_REGS, SPARC_FP_REGS, NUM_SPARC_FP_REGS,
    0u, /* Register windows save %l* and %i* automatically via save/restore */
    0u,
    REG_RANGE(SPARC_G1, SPARC_G4) | REG_RANGE(SPARC_O(0), SPARC_O(5)) | REG_BIT(SPARC_O7) |
        REG_EVEN_MASK(SPARC_F(0), SPARC_F(30)),
    UINT64_MAX,
    { SPARC_SCRATCH_GP0, SPARC_SCRATCH_GP1, SPARC_SCRATCH_GP2 }, 3u,
    { SPARC_SCRATCH_FP0, SPARC_SCRATCH_FP1, SPARC_SCRATCH_FP2 },
    SPARC_SCRATCH_GP1, SPARC_SCRATCH_GP0, SPARC_SCRATCH_GP1, SPARC_SCRATCH_FP2, SPARC_SCRATCH_FP1,
    IMM_LOAD_OP_SEXT32, MI_T2_LI, FP_IMM_DIRECT, MI_T2_LOAD_IMM_FP, MI_NOP,
    4u, 0u, 0u, 3900u, 3900u,
    0u, 0u, false, true, false,
    NULL, 0u
};

static const ArchRegDesc DESC_SPARC64 = {
    SPARC_GP_REGS, NUM_SPARC_GP_REGS, SPARC_FP_REGS, NUM_SPARC_FP_REGS,
    0u,
    0u,
    REG_RANGE(SPARC_G1, SPARC_G4) | REG_RANGE(SPARC_O(0), SPARC_O(5)) | REG_BIT(SPARC_O7) |
        REG_EVEN_MASK(SPARC_F(0), SPARC_F(30)),
    UINT64_MAX,
    { SPARC_SCRATCH_GP0, SPARC_SCRATCH_GP1, SPARC_SCRATCH_GP2 }, 3u,
    { SPARC_SCRATCH_FP0, SPARC_SCRATCH_FP1, SPARC_SCRATCH_FP2 },
    SPARC_SCRATCH_GP1, SPARC_SCRATCH_GP0, SPARC_SCRATCH_GP1, SPARC_SCRATCH_FP2, SPARC_SCRATCH_FP1,
    IMM_LOAD_OP_SEXT32_64, MI_T2_LI, FP_IMM_DIRECT, MI_T2_LOAD_IMM_FP, MI_NOP,
    4u, 0u, 0u, 1800u, 1800u,
    0u, 0u, false, true, true,
    NULL, 0u
};

static const ArchRegDesc DESC_MIPS32 = {
    MIPS32_GP_REGS, NUM_MIPS32_GP_REGS, MIPS32_FP_REGS, NUM_MIPS32_FP_REGS,
    REG_RANGE(MIPS_GP(16), MIPS_GP(23)),
    REG_RANGE(MIPS_FP(20), MIPS_FP(30)),
    REG_BIT(MIPS_AT) | REG_RANGE(MIPS_V0, MIPS_SCRATCH_GP1) | REG_BIT(MIPS_T8) | REG_BIT(MIPS_T9) |
        REG_BIT(MIPS_RA) | REG_EVEN_MASK(MIPS_FP(0), MIPS_FP(18)),
    UINT64_MAX,
    { MIPS_SCRATCH_GP0, MIPS_SCRATCH_GP1, MIPS_SCRATCH_GP2 }, 3u,
    { MIPS_SCRATCH_FP0, MIPS_SCRATCH_FP1, MIPS_SCRATCH_FP2 },
    MIPS_SCRATCH_GP1, MIPS_SCRATCH_GP0, MIPS_SCRATCH_GP1, MIPS_SCRATCH_FP2, MIPS_SCRATCH_FP1,
    IMM_LOAD_OP_SEXT32, MI_RV32_LI, FP_IMM_DIRECT_F64_ONLY, MI_RV32_LOAD_IMM_F64, MI_RV32_FMV_W_X,
    4u, 0u, 8u, 32000u, 32000u,
    0u, 0u, false, true, false,
    NULL, 0u
};

static const ArchRegDesc DESC_MIPS64 = {
    MIPS32_GP_REGS, NUM_MIPS32_GP_REGS, MIPS64_FP_REGS, NUM_MIPS64_FP_REGS,
    REG_RANGE(MIPS_GP(16), MIPS_GP(23)),
    REG_RANGE(MIPS_FP(24), MIPS_FP(31)),
    REG_BIT(MIPS_AT) | REG_RANGE(MIPS_V0, MIPS_SCRATCH_GP1) | REG_BIT(MIPS_T8) | REG_BIT(MIPS_T9) |
        REG_BIT(MIPS_RA) | REG_RANGE(MIPS_FP(0), MIPS_FP(23)),
    UINT64_MAX,
    { MIPS_SCRATCH_GP0, MIPS_SCRATCH_GP1, MIPS_SCRATCH_GP2 }, 3u,
    { MIPS64_SCRATCH_FP0, MIPS64_SCRATCH_FP1, MIPS64_SCRATCH_FP2 },
    MIPS_SCRATCH_GP1, MIPS_SCRATCH_GP0, MIPS_SCRATCH_GP1, MIPS64_SCRATCH_FP2, MIPS64_SCRATCH_FP1,
    IMM_LOAD_OP_SEXT32_64, MI_RV32_LI, FP_IMM_G2F, MI_NOP, MI_RV32_FMV_W_X,
    4u, 0u, 8u, 32000u, 3700u,
    0u, 0u, false, true, true,
    NULL, 0u
};

static const ArchRegDesc DESC_MIPS64_NOFP = {
    MIPS64_GP_REGS_NOFP, NUM_MIPS64_GP_REGS_NOFP, MIPS64_FP_REGS, NUM_MIPS64_FP_REGS,
    REG_RANGE(MIPS_GP(16), MIPS_GP(23)) | REG_BIT(MIPS_FP_REG),
    REG_RANGE(MIPS_FP(24), MIPS_FP(31)),
    REG_BIT(MIPS_AT) | REG_RANGE(MIPS_V0, MIPS_SCRATCH_GP1) | REG_BIT(MIPS_T8) | REG_BIT(MIPS_T9) |
        REG_BIT(MIPS_RA) | REG_RANGE(MIPS_FP(0), MIPS_FP(23)),
    UINT64_MAX,
    { MIPS_SCRATCH_GP0, MIPS_SCRATCH_GP1, MIPS_SCRATCH_GP2 }, 3u,
    { MIPS64_SCRATCH_FP0, MIPS64_SCRATCH_FP1, MIPS64_SCRATCH_FP2 },
    MIPS_SCRATCH_GP1, MIPS_SCRATCH_GP0, MIPS_SCRATCH_GP1, MIPS64_SCRATCH_FP2, MIPS64_SCRATCH_FP1,
    IMM_LOAD_OP_SEXT32_64, MI_RV32_LI, FP_IMM_G2F, MI_NOP, MI_RV32_FMV_W_X,
    4u, 0u, 8u, 32000u, 3700u,
    0u, 0u, false, true, true,
    NULL, 0u
};

static const ArchRegDesc DESC_S390X = {
    S390_GP_REGS, NUM_S390_GP_REGS, S390_FP_REGS, NUM_S390_FP_REGS,
    REG_RANGE(S390_GP(6), S390_GP(13)),
    REG_RANGE(S390_FP(8), S390_FP(15)),
    REG_RANGE(S390_R0, S390_R5) | REG_BIT(S390_LR) | REG_RANGE(S390_FP(0), S390_FP(7)),
    REG_RANGE(0, 15) | REG_RANGE(32, 47),
    { S390_SCRATCH_GP0, S390_SCRATCH_GP1, MREG_NONE }, 2u,
    { S390_SCRATCH_FP0, S390_SCRATCH_FP1, S390_SCRATCH_FP2 },
    S390_SCRATCH_GP1, S390_SCRATCH_GP0, S390_SCRATCH_GP1, S390_SCRATCH_FP2, S390_SCRATCH_FP1,
    IMM_LOAD_OP_SEXT32_64, MI_T2_LI, FP_IMM_DIRECT, MI_T2_LOAD_IMM_FP, MI_NOP,
    4u, 0u, 8u, 524000u, 3800u,
    0u, 0u, false, true, false,
    NULL, 0u
};

static const ArchRegDesc DESC_S390X_NOFP = {
    S390_GP_REGS_NOFP, NUM_S390_GP_REGS_NOFP, S390_FP_REGS, NUM_S390_FP_REGS,
    REG_RANGE(S390_GP(6), S390_GP(13)),
    REG_RANGE(S390_FP(8), S390_FP(15)),
    REG_RANGE(S390_R0, S390_R5) | REG_BIT(S390_LR) | REG_RANGE(S390_FP(0), S390_FP(7)),
    REG_RANGE(0, 15) | REG_RANGE(32, 47),
    { S390_SCRATCH_GP0, S390_SCRATCH_GP1, MREG_NONE }, 2u,
    { S390_SCRATCH_FP0, S390_SCRATCH_FP1, S390_SCRATCH_FP2 },
    S390_SCRATCH_GP1, S390_SCRATCH_GP0, S390_SCRATCH_GP1, S390_SCRATCH_FP2, S390_SCRATCH_FP1,
    IMM_LOAD_OP_SEXT32_64, MI_T2_LI, FP_IMM_DIRECT, MI_T2_LOAD_IMM_FP, MI_NOP,
    4u, 0u, 8u, 524000u, 3800u,
    0u, 0u, false, true, false,
    NULL, 0u
};

static const ArchRegDesc DESC_THUMB2 = {
    T2_GP_REGS_T2, NUM_T2_GP_REGS_T2, T2_FP_REGS_T2, NUM_T2_FP_REGS_T2,
    REG_RANGE(T2_R4, T2_R11) | REG_BIT(T2_LR),
    REG_RANGE(T2_D(8), T2_D(15)) | REG_RANGE(56, 63),
    REG_RANGE(T2_R0, T2_R3) | REG_BIT(T2_R12) | REG_BIT(T2_LR) |
        REG_RANGE(T2_D(0), T2_D(7)) | REG_RANGE(48, 55),
    REG_RANGE(0, 15) | REG_RANGE(32, 63),
    { T2_SCRATCH_GP0, T2_SCRATCH_GP1, MREG_NONE }, 2u,
    { T2_SCRATCH_FP1, T2_SCRATCH_FP2, MREG_NONE },
    T2_SCRATCH_GP0, T2_SCRATCH_GP0, T2_SCRATCH_GP1, T2_SCRATCH_FP2, T2_SCRATCH_FP1,
    IMM_LOAD_OP_SEXT32, MI_T2_LI, FP_IMM_DIRECT, MI_T2_LOAD_IMM_FP, MI_NOP,
    4u, 0u, 8u, 4095u, 1020u,
    4u, 1000u, true, true, false,
    NULL, 0u
};

static const ArchRegDesc DESC_ARM32 = {
    T2_GP_REGS, NUM_T2_GP_REGS, T2_FP_REGS, NUM_T2_FP_REGS,
    REG_RANGE(T2_R4, T2_R11) | REG_BIT(T2_LR),
    REG_RANGE(T2_D(8), T2_D(15)),
    REG_RANGE(T2_R0, T2_R3) | REG_BIT(T2_R12) | REG_BIT(T2_LR) | REG_RANGE(T2_D(0), T2_D(7)),
    REG_RANGE(0, 15) | REG_RANGE(32, 47),
    { T2_SCRATCH_GP0, T2_SCRATCH_GP1, T2_SCRATCH_GP2 }, 3u,
    { T2_SCRATCH_FP0, T2_SCRATCH_FP1, T2_SCRATCH_FP2 },
    T2_SCRATCH_GP0, T2_SCRATCH_GP1, T2_SCRATCH_GP2, T2_SCRATCH_FP2, T2_SCRATCH_FP1,
    IMM_LOAD_OP_SEXT32, MI_T2_LI, FP_IMM_DIRECT, MI_T2_LOAD_IMM_FP, MI_NOP,
    4u, 0u, 8u, 4095u, 1020u,
    0u, 0u, true, true, false,
    NULL, 0u
};

static const ArchRegDesc DESC_THUMB1 = {
    T1_GP_REGS, NUM_T1_GP_REGS, NULL, 0u,
    REG_RANGE(T2_R4, T2_R11),
    0u,
    REG_RANGE(T2_R0, T2_R3) | REG_BIT(T2_R12),
    REG_RANGE(0, 15),
    { T2_SCRATCH_GP0, T2_SCRATCH_GP1, MREG_NONE }, 2u,
    { MREG_NONE, MREG_NONE, MREG_NONE },
    T2_SCRATCH_GP0, T2_SCRATCH_GP0, T2_SCRATCH_GP1, MREG_NONE, MREG_NONE,
    IMM_LOAD_OP_SEXT32, MI_T2_LI, FP_IMM_DIRECT, MI_T2_LOAD_IMM_FP, MI_NOP,
    4u, 0u, 0u, 0u, 0u,
    8u, 1000u, true, false, false,
    T1_SPILL_GP_REGS, NUM_T1_SPILL_GP_REGS
};

static const ArchRegDesc DESC_XTENSA = {
    XT_GP_REGS, NUM_XT_GP_REGS, NULL, 0u,
    REG_RANGE(XT_A12, XT_A14),
    0u,
    REG_BIT(XT_RA) | REG_RANGE(XT_A2, XT_SCRATCH_GP2),
    REG_RANGE(0, 15),
    { XT_SCRATCH_GP0, XT_SCRATCH_GP1, XT_SCRATCH_GP2 }, 3u,
    { MREG_NONE, MREG_NONE, MREG_NONE },
    XT_SCRATCH_GP1, XT_SCRATCH_GP0, XT_SCRATCH_GP2, MREG_NONE, MREG_NONE,
    IMM_LOAD_OP_SEXT32, MI_RV32_LI, FP_IMM_G2F, MI_NOP, MI_NOP,
    4u, 0u, 0u, 960u, 0u,
    0u, 0u, false, true, false,
    NULL, 0u
};

static const ArchRegDesc DESC_XTENSA_NOFP = {
    XT_GP_REGS_NOFP, NUM_XT_GP_REGS_NOFP, NULL, 0u,
    REG_RANGE(XT_A12, XT_FP),
    0u,
    REG_BIT(XT_RA) | REG_RANGE(XT_A2, XT_SCRATCH_GP2),
    REG_RANGE(0, 15),
    { XT_SCRATCH_GP0, XT_SCRATCH_GP1, XT_SCRATCH_GP2 }, 3u,
    { MREG_NONE, MREG_NONE, MREG_NONE },
    XT_SCRATCH_GP1, XT_SCRATCH_GP0, XT_SCRATCH_GP2, MREG_NONE, MREG_NONE,
    IMM_LOAD_OP_SEXT32, MI_RV32_LI, FP_IMM_G2F, MI_NOP, MI_NOP,
    4u, 0u, 0u, 960u, 0u,
    0u, 0u, false, true, false,
    NULL, 0u
};

static const ArchRegDesc DESC_PIC = {
    PIC_GP_REGS, NUM_PIC_GP_REGS, NULL, 0u,
    REG_RANGE(PIC_R4, PIC_R7),
    0u,
    REG_RANGE(PIC_R0, PIC_R3) | REG_RANGE(PIC_T0, PIC_T2),
    REG_RANGE(0, 15),
    { PIC_SCRATCH_GP0, PIC_SCRATCH_GP1, PIC_SCRATCH_GP2 }, 3u,
    { MREG_NONE, MREG_NONE, MREG_NONE },
    PIC_SCRATCH_GP1, PIC_SCRATCH_GP0, PIC_SCRATCH_GP2, MREG_NONE, MREG_NONE,
    IMM_LOAD_OP_U16, MI_AVR_LI, FP_IMM_G2F, MI_NOP, MI_NOP,
    2u, 2u, 0u, 0u, 0u,
    0u, 0u, false, false, false,
    NULL, 0u
};

static const ArchRegDesc DESC_I8051 = {
    I8051_GP_REGS, NUM_I8051_GP_REGS, NULL, 0u,
    REG_RANGE(I8051_R4, I8051_R9) | REG_BIT(I8051_R13),
    0u,
    REG_RANGE(I8051_R0, I8051_R3) | REG_RANGE(I8051_R10, I8051_R12),
    REG_RANGE(0, 15),
    { I8051_SCRATCH_GP0, I8051_SCRATCH_GP1, I8051_SCRATCH_GP2 }, 3u,
    { MREG_NONE, MREG_NONE, MREG_NONE },
    I8051_SCRATCH_GP1, I8051_SCRATCH_GP0, I8051_SCRATCH_GP1, MREG_NONE, MREG_NONE,
    IMM_LOAD_OP_U16, MI_AVR_LI, FP_IMM_G2F, MI_NOP, MI_NOP,
    2u, 2u, 0u, 0u, 0u,
    0u, 0u, false, false, false,
    NULL, 0u
};

static const ArchRegDesc DESC_Z80 = {
    Z80_GP_REGS, NUM_Z80_GP_REGS, NULL, 0u,
    REG_RANGE(Z80_R4, Z80_R9),
    0u,
    REG_RANGE(Z80_R0, Z80_R3) | REG_RANGE(Z80_T0, Z80_T2),
    REG_RANGE(0, 14),
    { Z80_SCRATCH_GP0, Z80_SCRATCH_GP1, Z80_SCRATCH_GP2 }, 3u,
    { MREG_NONE, MREG_NONE, MREG_NONE },
    Z80_SCRATCH_GP1, Z80_SCRATCH_GP0, Z80_SCRATCH_GP2, MREG_NONE, MREG_NONE,
    IMM_LOAD_OP_U16, MI_AVR_LI, FP_IMM_G2F, MI_NOP, MI_NOP,
    2u, 2u, 0u, 0u, 0u,
    0u, 0u, false, false, false,
    NULL, 0u
};

static const ArchRegDesc DESC_STM8 = {
    STM8_GP_REGS, NUM_STM8_GP_REGS, NULL, 0u,
    REG_RANGE(STM8_R4, STM8_R9) | REG_BIT(STM8_R13),
    0u,
    REG_RANGE(STM8_R0, STM8_R3) | REG_RANGE(STM8_R10, STM8_R12),
    REG_RANGE(0, 15),
    { STM8_SCRATCH_GP0, STM8_SCRATCH_GP1, STM8_SCRATCH_GP2 }, 3u,
    { MREG_NONE, MREG_NONE, MREG_NONE },
    STM8_SCRATCH_GP1, STM8_SCRATCH_GP0, STM8_SCRATCH_GP1, MREG_NONE, MREG_NONE,
    IMM_LOAD_OP_U16, MI_AVR_LI, FP_IMM_G2F, MI_NOP, MI_NOP,
    2u, 2u, 0u, 0u, 0u,
    0u, 0u, false, false, false,
    NULL, 0u
};

static const ArchRegDesc DESC_MOS65 = {
    MOS65_GP_REGS, NUM_MOS65_GP_REGS, NULL, 0u,
    REG_RANGE(MOS65_R4, MOS65_R9),
    0u,
    REG_RANGE(MOS65_R0, MOS65_R3) | REG_BIT(MOS65_R10) | REG_RANGE(MOS65_T0, MOS65_T2),
    REG_RANGE(0, 15),
    { MOS65_SCRATCH_GP0, MOS65_SCRATCH_GP1, MOS65_SCRATCH_GP2 }, 3u,
    { MREG_NONE, MREG_NONE, MREG_NONE },
    MOS65_SCRATCH_GP1, MOS65_SCRATCH_GP0, MOS65_SCRATCH_GP2, MREG_NONE, MREG_NONE,
    IMM_LOAD_OP_U16, MI_AVR_LI, FP_IMM_G2F, MI_NOP, MI_NOP,
    2u, 2u, 0u, 0u, 0u,
    0u, 0u, false, false, false,
    NULL, 0u
};

static const ArchRegDesc DESC_I8086 = {
    I8086_GP_REGS, NUM_I8086_GP_REGS, NULL, 0u,
    REG_BIT(I8086_BX) | REG_BIT(I8086_SI) | REG_BIT(I8086_DI),
    0u,
    REG_BIT(I8086_AX) | REG_BIT(I8086_CX) | REG_BIT(I8086_DX),
    REG_RANGE(0, 7),
    { I8086_SCRATCH_GP0, I8086_SCRATCH_GP1, MREG_NONE }, 2u,
    { MREG_NONE, MREG_NONE, MREG_NONE },
    I8086_SCRATCH_GP1, I8086_SCRATCH_GP0, I8086_SCRATCH_GP1, MREG_NONE, MREG_NONE,
    IMM_LOAD_OP_U16, MI_X64_MOV_RI, FP_IMM_G2F, MI_NOP, MI_NOP,
    2u, 2u, 0u, UINT32_MAX, 0u,
    0u, 0u, false, false, false,
    NULL, 0u
};

static const ArchRegDesc DESC_PIC24 = {
    PIC24_GP_REGS, NUM_PIC24_GP_REGS, NULL, 0u,
    REG_RANGE(PIC24_W8, PIC24_W12),
    0u,
    REG_RANGE(PIC24_W0, PIC24_W7),
    REG_RANGE(0, 15),
    { PIC24_SCRATCH_GP0, PIC24_SCRATCH_GP1, PIC24_SCRATCH_GP2 }, 3u,
    { MREG_NONE, MREG_NONE, MREG_NONE },
    PIC24_SCRATCH_GP1, PIC24_SCRATCH_GP0, PIC24_SCRATCH_GP2, MREG_NONE, MREG_NONE,
    IMM_LOAD_OP_U16, MI_AVR_LI, FP_IMM_G2F, MI_NOP, MI_NOP,
    2u, 2u, 0u, 0u, 0u,
    0u, 0u, false, true, false,
    NULL, 0u
};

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

static const ArchRegDesc *get_arch_reg_desc(const MFunc *mf) {
    const PirTargetSpec *target = mf ? mf->target : NULL;
    if (!target) return &DESC_ARM64;
    switch (target->arch) {
        case PIR_ARCH_ARM64:       return &DESC_ARM64;
        case PIR_ARCH_X86_64: {
            bool nofp = pir_x64_can_omit_fp(mf);
            if (pir_os_is_win_abi(target->os)) return nofp ? &DESC_X64_WIN_NOFP : &DESC_X64_WIN;
            return nofp ? &DESC_X64_SYSV_NOFP : &DESC_X64_SYSV;
        }
        case PIR_ARCH_I386:        return &DESC_I386;
        case PIR_ARCH_RV32:        return &DESC_RV32;
        case PIR_ARCH_RV32EC:      return &DESC_RV32EC;
        case PIR_ARCH_RV64:        return &DESC_RV64;
        case PIR_ARCH_LOONGARCH64: return &DESC_LOONGARCH64;
        case PIR_ARCH_PPC32:       return ppc_can_omit_fp_safe(mf) ? &DESC_PPC32_NOFP : &DESC_PPC32;
        case PIR_ARCH_PPC64:       return ppc_can_omit_fp_safe(mf) ? &DESC_PPC64_NOFP : &DESC_PPC64;
        case PIR_ARCH_AVR:         return &DESC_AVR;
        case PIR_ARCH_MSP430:      return &DESC_MSP430;
        case PIR_ARCH_M68K:        return &DESC_M68K;
        case PIR_ARCH_SPARC32:     return &DESC_SPARC32;
        case PIR_ARCH_SPARC64:     return &DESC_SPARC64;
        case PIR_ARCH_MIPS32:      return &DESC_MIPS32;
        case PIR_ARCH_MIPS64:      return (mf && !mf->has_alloca_dyn && !mf->is_variadic &&
                                           !mips64_has_reg_byval_home(mf))
                                          ? &DESC_MIPS64_NOFP : &DESC_MIPS64;
        case PIR_ARCH_S390X:       return (mf && !mf->has_alloca_dyn && !mf->is_variadic) ? &DESC_S390X_NOFP : &DESC_S390X;
        case PIR_ARCH_THUMB2:      return &DESC_THUMB2;
        case PIR_ARCH_ARM32:       return &DESC_ARM32;
        case PIR_ARCH_THUMB1:      return &DESC_THUMB1;
        case PIR_ARCH_XTENSA:      return (mf && !mf->has_alloca_dyn && !mf->is_variadic) ? &DESC_XTENSA_NOFP : &DESC_XTENSA;
        case PIR_ARCH_PIC18:
        case PIR_ARCH_PIC16:       return &DESC_PIC;
        case PIR_ARCH_I8051:       return &DESC_I8051;
        case PIR_ARCH_Z80:         return &DESC_Z80;
        case PIR_ARCH_STM8:        return &DESC_STM8;
        case PIR_ARCH_MOS6502:
        case PIR_ARCH_MOS65C02:
        case PIR_ARCH_MOS65816:    return &DESC_MOS65;
        case PIR_ARCH_I8086:       return &DESC_I8086;
        case PIR_ARCH_PIC24:       return &DESC_PIC24;
        case PIR_ARCH_UNKNOWN:     return &DESC_ARM64;
    }
    return &DESC_ARM64;
}

static inline bool is_callee_saved_gp(const ArchRegDesc *desc, MPReg p) {
    return p < 64u && (desc->callee_saved_gp_mask & REG_BIT(p)) != 0u;
}

static inline bool is_callee_saved_fp(const ArchRegDesc *desc, MPReg p) {
    return p < 64u && (desc->callee_saved_fp_mask & REG_BIT(p)) != 0u;
}

static inline uint32_t callee_fp_bit_num(const MFunc *mf, MPReg p) {
    if (mf->target && mf->target->arch == PIR_ARCH_THUMB2 && p >= 48u) {
        return (uint32_t)(p - 48u);
    }
    return mreg_num(p);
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

static inline void get_reg_pool(const MFunc *mf, const ArchRegDesc *desc, MRegClass rc,
                                const MPReg **out_pool, uint32_t *out_len) {
    if (mf && mf->target && mf->target->arch == PIR_ARCH_THUMB2) {
        if (rc == MREG_CLASS_GP) {
            bool can_r7 = !mf->has_alloca_dyn && !mf->is_variadic;
            bool can_lr = !mf->is_variadic;
            if (can_r7 && can_lr) {
                if (mf->has_calls) {
                    *out_pool = T2_GP_REGS_CALL_R7_LR;
                    *out_len  = NUM_T2_GP_REGS_CALL_R7_LR;
                } else {
                    *out_pool = T2_GP_REGS_R7_LR;
                    *out_len  = NUM_T2_GP_REGS_R7_LR;
                }
                return;
            }
            if (can_lr) {
                if (mf->has_calls) {
                    *out_pool = T2_GP_REGS_CALL_LR;
                    *out_len  = NUM_T2_GP_REGS_CALL_LR;
                } else {
                    *out_pool = T2_GP_REGS_LR;
                    *out_len  = NUM_T2_GP_REGS_LR;
                }
                return;
            }
            if (can_r7) {
                *out_pool = T2_GP_REGS_R7;
                *out_len  = NUM_T2_GP_REGS_R7;
                return;
            }
        } else if (t2_is_f32_only(mf)) {
            *out_pool = T2_FP_REGS_F32;
            *out_len  = NUM_T2_FP_REGS_F32;
            return;
        }
    }
    if (mf && mf->target && mf->target->arch == PIR_ARCH_THUMB1 && rc == MREG_CLASS_GP) {
        if (!mf->has_alloca_dyn && !mf->is_variadic) {
            *out_pool = T1_GP_REGS_R7;
            *out_len  = NUM_T1_GP_REGS_R7;
            return;
        }
    }
    if (mf && mf->target && rc == MREG_CLASS_GP && !mf->has_alloca_dyn && !mf->is_variadic &&
        (mf->target->arch == PIR_ARCH_RV32 || mf->target->arch == PIR_ARCH_RV32EC)) {
        /* Only reclaim s0 (FP) when local slots fit within 12-bit sp-relative offsets (<= 2047B);
         * otherwise keeping s0 as FP keeps spill slots reachable in a single lw/sw off(s0). */
        uint64_t est = mf->max_out_args_bytes + 64u;
        for (uint32_t s = 0u; s < mf->slots.len && est <= 1800u; ++s) {
            est += mf->slots.data[s].size + 8u;
        }
        if (est <= 1800u) {
            if (mf->target->arch == PIR_ARCH_RV32) {
                *out_pool = RV32_GP_REGS_S0;
                *out_len  = NUM_RV32_GP_REGS_S0;
            } else {
                *out_pool = RV32EC_GP_REGS_S0;
                *out_len  = NUM_RV32EC_GP_REGS_S0;
            }
            return;
        }
    }
    if (mf && mf->target && mf->target->arch == PIR_ARCH_ARM32 && rc == MREG_CLASS_GP) {
        bool can_r7 = !mf->has_alloca_dyn && !mf->is_variadic;
        bool can_lr = !mf->is_variadic;
        if (can_r7 && can_lr) {
            if (mf->has_calls) {
                *out_pool = ARM32_GP_REGS_CALL_R7_LR;
                *out_len  = NUM_ARM32_GP_REGS_CALL_R7_LR;
            } else {
                *out_pool = ARM32_GP_REGS_R7_LR;
                *out_len  = NUM_ARM32_GP_REGS_R7_LR;
            }
            return;
        }
        if (can_lr) {
            if (mf->has_calls) {
                *out_pool = ARM32_GP_REGS_CALL_LR;
                *out_len  = NUM_ARM32_GP_REGS_CALL_LR;
            } else {
                *out_pool = ARM32_GP_REGS_LR;
                *out_len  = NUM_ARM32_GP_REGS_LR;
            }
            return;
        }
        if (can_r7) {
            *out_pool = ARM32_GP_REGS_R7;
            *out_len  = NUM_ARM32_GP_REGS_R7;
            return;
        }
    }
    if (rc == MREG_CLASS_GP) {
        *out_pool = desc->gp_pool;
        *out_len  = desc->gp_pool_len;
    } else {
        *out_pool = desc->fp_pool;
        *out_len  = desc->fp_pool_len;
    }
}

static bool is_preg_in_pool(const MPReg *pool, uint32_t len, MPReg p) {
    for (uint32_t i = 0u; i < len; ++i) {
        if (pool[i] == p) return true;
    }
    return false;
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
    uint32_t   spill_weight;
    MPReg      assigned;
    bool       spilled;
    bool       cold_split; /* Allocated caller-saved reg; saved/reloaded around cold calls */
    uint8_t    remat_cost; /* 0 = none, 1 = 1-insn cheap imm, 2 = 2-insn sym/frame addr */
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

static bool iv_covers(const LiveInterval *iv, uint32_t pos) {
    for (uint32_t i = 0u; i < iv->len; ++i) {
        if (pos < iv->ranges[i].start) return false;
        if (pos < iv->ranges[i].end)   return true;
    }
    return false;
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

/* Same as iv_next_intersect, advancing monotonic cursor *b_cursor past b-ranges <= a->ranges[0].start. */
static uint32_t iv_next_intersect_from(const LiveInterval *a, const LiveInterval *b,
                                       uint32_t *b_cursor) {
    if (a->len == 0u || b->len == 0u) return UINT32_MAX;
    uint32_t a0 = a->ranges[0].start;
    uint32_t j = *b_cursor;
    while (j < b->len && b->ranges[j].end <= a0) j++;
    *b_cursor = j;
    uint32_t i = 0u;
    while (i < a->len && j < b->len) {
        uint32_t s = a->ranges[i].start > b->ranges[j].start ? a->ranges[i].start : b->ranges[j].start;
        uint32_t e = a->ranges[i].end   < b->ranges[j].end   ? a->ranges[i].end   : b->ranges[j].end;
        if (s < e) return s;
        if (a->ranges[i].end <= b->ranges[j].end) i++;
        else j++;
    }
    return UINT32_MAX;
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

/* =========================================================================
 * Block Loop-Depth Weight Estimator (Natural Loops on MFunc CFG)
 * ========================================================================= */

static void compute_block_weights(const MFunc *mf, uint32_t *blk_weight) {
    uint32_t nb = mf->blocks.len;
    if (nb == 0u) return;

    uint8_t  *reach    = (uint8_t *)calloc(nb, sizeof(uint8_t));
    uint8_t  *in_loop  = (uint8_t *)calloc(nb, sizeof(uint8_t));
    uint8_t  *tmp_loop = (uint8_t *)calloc(nb, sizeof(uint8_t));
    uint8_t  *depth    = (uint8_t *)calloc(nb, sizeof(uint8_t));
    uint32_t *stack    = (uint32_t *)malloc((size_t)nb * sizeof(uint32_t));
    if (!reach || !in_loop || !tmp_loop || !depth || !stack) abort();

    /* BFS/DFS reachability from entry block 0. */
    uint32_t sp = 0u;
    reach[0] = 1u;
    stack[sp++] = 0u;
    while (sp > 0u) {
        uint32_t b = stack[--sp];
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t si = 0u; si < blk->succs.len; ++si) {
            uint32_t s = blk->succs.data[si];
            if (s < nb && !reach[s]) {
                reach[s] = 1u;
                stack[sp++] = s;
            }
        }
    }

    /* Group backedges by natural-loop header h: union all valid backedges b -> h (b >= h)
     * into a single natural loop so multi-continue / multi-latch loops increment depth[k]
     * exactly ONCE instead of saturating outer loops to the same depth as inner loops.
     * Track discovered natural loops so conditionally-guarded inner loops (bypassable by
     * >=2 branches inside an already-nested enclosing loop, e.g. match-extension loops)
     * do not out-weigh their enclosing search loop by 64x and evict hot loop registers. */
    uint8_t *wstep = depth; /* half-step scale 0..8 -> POW8[0..8] (1..16777216) */
    uint32_t max_rec_loops = 64u;
    uint32_t n_rec_loops   = 0u;
    uint32_t *rec_hdr      = (uint32_t *)malloc((size_t)max_rec_loops * sizeof(uint32_t));
    uint32_t *rec_size     = (uint32_t *)malloc((size_t)max_rec_loops * sizeof(uint32_t));
    uint8_t  *rec_body     = (uint8_t *)malloc((size_t)max_rec_loops * (size_t)nb * sizeof(uint8_t));
    uint8_t  *can_reach_h  = (uint8_t *)malloc((size_t)nb * sizeof(uint8_t));
    uint8_t  *byp_fwd      = (uint8_t *)malloc((size_t)nb * sizeof(uint8_t));
    uint8_t  *byp_bwd      = (uint8_t *)malloc((size_t)nb * sizeof(uint8_t));
    if (!rec_hdr || !rec_size || !rec_body || !can_reach_h || !byp_fwd || !byp_bwd) abort();

    for (uint32_t h = 0u; h < nb; ++h) {
        if (!reach[h]) continue;
        const MBlock *hblk = &mf->blocks.data[h];
        bool has_loop = false;
        memset(in_loop, 0, nb);
        for (uint32_t pi_h = 0u; pi_h < hblk->preds.len; ++pi_h) {
            uint32_t b = hblk->preds.data[pi_h];
            if (b < h || b >= nb || !reach[b]) continue;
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
            /* Find smallest already-recorded enclosing loop containing h. */
            uint32_t enc_idx = UINT32_MAX;
            for (uint32_t li = 0u; li < n_rec_loops; ++li) {
                if (rec_hdr[li] < h && rec_body[(size_t)li * nb + h] &&
                    (enc_idx == UINT32_MAX || rec_size[li] < rec_size[enc_idx])) {
                    enc_idx = li;
                }
            }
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
                    /* Loop h is bypassable inside h_out; count guarding branches. */
                    memset(can_reach_h, 0, nb);
                    sp = 0u;
                    for (uint32_t pi = 0u; pi < hblk->preds.len; ++pi) {
                        uint32_t p = hblk->preds.data[pi];
                        if (p < nb && ebody[p] && !in_loop[p] && !can_reach_h[p]) {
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
                            if (p < nb && ebody[p] && !in_loop[p] && !can_reach_h[p]) {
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
                        if (to_h && to_byp) guard_cnt++;
                    }
                    if (guard_cnt >= 2u && wstep[h] >= 5u) {
                        inc = 0u;
                    } else if (guard_cnt >= 1u) {
                        inc = 1u;
                    }
                }
            }
            if (n_rec_loops < max_rec_loops) {
                rec_hdr[n_rec_loops]  = h;
                rec_size[n_rec_loops] = lsz;
                memcpy(&rec_body[(size_t)n_rec_loops * nb], in_loop, nb);
                n_rec_loops++;
            }
            if (inc > 0u) {
                for (uint32_t k = 0u; k < nb; ++k) {
                    if (in_loop[k]) {
                        uint8_t nw = (uint8_t)(wstep[k] + inc);
                        wstep[k] = (nw <= 8u) ? nw : 8u;
                    }
                }
            }
        }
    }

    static const uint32_t POW8[9] = {
        1u, 8u, 64u, 512u, 4096u, 32768u, 262144u, 2097152u, 16777216u
    };
    for (uint32_t b = 0u; b < nb; ++b) {
        blk_weight[b] = POW8[wstep[b] <= 8u ? wstep[b] : 8u];
    }

    free(byp_bwd);
    free(byp_fwd);
    free(can_reach_h);
    free(rec_body);
    free(rec_size);
    free(rec_hdr);
    free(reach);
    free(in_loop);
    free(tmp_loop);
    free(depth);
    free(stack);
}

static void add_spill_weight(LiveInterval *iv, uint32_t w) {
    uint32_t cap = UINT32_MAX / 2u;
    if (iv->spill_weight >= cap - w) iv->spill_weight = cap;
    else iv->spill_weight += w;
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
    bool pair_fp_explicit = track_cold && mf->target &&
                            (mf->target->arch == PIR_ARCH_SPARC64 ||
                             mf->target->arch == PIR_ARCH_SPARC32 ||
                             mf->target->arch == PIR_ARCH_MIPS32);
    uint64_t *cur_live      = NULL;
    uint8_t  *v_call_cnt    = NULL;
    uint8_t  *v_call_unsafe = NULL;
    uint32_t *v_max_call_bw = NULL;
    if (track_cold) {
        cur_live      = (uint64_t *)calloc((size_t)words, sizeof(uint64_t));
        v_call_cnt    = (uint8_t *)calloc((size_t)nv + 1u, sizeof(uint8_t));
        v_call_unsafe = (uint8_t *)calloc((size_t)nv + 1u, sizeof(uint8_t));
        v_max_call_bw = (uint32_t *)calloc((size_t)nv + 1u, sizeof(uint32_t));
        if (!cur_live || !v_call_cnt || !v_call_unsafe || !v_max_call_bw) abort();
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
                        }
                    }
                }
                for (uint32_t k = 0u; k < pc->count; ++k) {
                    MVReg dv = pc->entries[k].dst;
                    if (dv < nv) {
                        bs_set(def_s, dv);
                        add_spill_weight(&v_ivs[dv], bw);
                    }
                }
                continue;
            }
            /* Uses first */
            for (uint8_t k = 0u; k < ins->op_count; ++k) {
                if (ins->ops[k].kind == MOP_VREG && ins->ops[k].is_use) {
                    MVReg v = ins->ops[k].u.vreg;
                    if (v < nv) {
                        if (!bs_test(def_s, v)) bs_set(use_s, v);
                        add_spill_weight(&v_ivs[v], bw);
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
                    }
                }
            }
        }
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
                if (v < nv) iv_add_range_desc(&v_ivs[v], bs, be);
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
                    uint32_t cbw = blk_weight[bi];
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
                                if (cbw > v_max_call_bw[lv]) v_max_call_bw[lv] = cbw;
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
                        }
                    }
                }
                for (uint8_t k = 0u; k < ins->op_count; ++k) {
                    if (ins->ops[k].kind == MOP_PREG && ins->ops[k].is_def) {
                        MPReg p = ins->ops[k].u.preg;
                        if (p < 64u) {
                            arg_def_pos[p] = pos;
                            if (pair_fp_explicit && p >= 32u) arg_def_pos[p & ~1u] = pos;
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
                }
            }
        }
    }

    /* Finalize per-vreg cold-call splitting eligibility and preserve exact b_out sets. */
    if (track_cold) {
        for (uint32_t v = 0u; v < nv; ++v) {
            if (mf->vregs.data[v].fixed_preg == MREG_NONE &&
                !remat_ok[v] &&
                !v_call_unsafe[v] &&
                v_call_cnt[v] >= 1u && v_call_cnt[v] <= 8u &&
                v_max_call_bw[v] > 0u && v_max_call_bw[v] < 10u &&
                (uint64_t)v_max_call_bw[v] * 8u <= (uint64_t)max_use_bw[v]) {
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

static const LiveInterval *g_sort_ivs = NULL;

static int cmp_iv_order(const void *pa, const void *pb) {
    uint32_t a = *(const uint32_t *)pa;
    uint32_t b = *(const uint32_t *)pb;
    uint32_t sa = iv_start(&g_sort_ivs[a]);
    uint32_t sb = iv_start(&g_sort_ivs[b]);
    if (sa < sb) return -1;
    if (sa > sb) return 1;
    if (a < b) return -1;
    if (a > b) return 1;
    return 0;
}

static uint64_t iv_spill_score(const LiveInterval *iv) {
    uint64_t w = (uint64_t)iv->spill_weight;
    uint32_t s = iv_start(iv);
    uint32_t e = iv_end(iv);
    uint64_t span = (e > s) ? (uint64_t)(e - s) : 1u;
    /* Sublinear (sqrt) span penalty: short temporaries (span 1..4) still strongly
     * beat long same-depth variables (e.g. unrolled SHA-256), while outer-depth
     * loop-hot variables (POW64 weight) beat short lower-depth temps. */
    uint64_t r = 1u;
    if (span > 1u) {
        uint64_t x = span;
        r = 1u;
        while ((r << 1u) * (r << 1u) <= x && r < 65536u) r <<= 1u;
        r = (r + x / r) >> 1u;
        r = (r + x / r) >> 1u;
        if (r == 0u) r = 1u;
    }
    if (iv->remat_cost == 1u) {
        /* 1-instruction rematerializable immediates yield to same-depth live values (1/128)
         * and remat_cost==2 values (1/4), while deep inner-loop constants still beat much
         * colder outer-loop variables instead of being crushed by linear function span. */
        if (w <= 8u) return 0u;
        uint64_t sc = (w << 9u) / r;
        return sc > 0u ? sc : 1u;
    }
    if (iv->remat_cost == 2u) {
        /* 2-instruction or memory/RIP-relative rematerializable values (movw+movt, lla,
         * x64 sym lea, FP const-pool load, Thumb-1 ldr =sym, large sp+off, RV32/64 32-bit li):
         * yield gently (1/2) to same-depth live values; hoisted loop-invariant values carry
         * remat_cost == 0 so they are never unfairly evicted into deeper inner loops. */
        if (w <= 4u) return 0u;
        uint64_t sc = (w << 13u) / r;
        return sc > 0u ? sc : 1u;
    }
    uint64_t sc = (w << 16u) / r;
    return sc > 0u ? sc : 1u;
}

static void run_linear_scan_class(MFunc *mf, const ArchRegDesc *desc, MRegClass rc,
                                  const uint32_t *blk_weight,
                                  LiveInterval *v_ivs,
                                  const LiveInterval *fixed_ivs,
                                  const LiveInterval *explicit_fixed_ivs,
                                  const LiveInterval *call_iv,
                                  const ColdCallCtx *cold) {
    const MPReg *pool = NULL;
    uint32_t pool_len = 0u;
    get_reg_pool(mf, desc, rc, &pool, &pool_len);
    if (pool_len == 0u) return;
    uint32_t nv = mf->vregs.len;
    bool use_cold = (cold != NULL && cold->enabled && explicit_fixed_ivs != NULL);

    uint32_t  *order    = (uint32_t *)malloc(((size_t)nv + 1u) * sizeof(uint32_t));
    uint32_t  *active   = (uint32_t *)malloc(((size_t)nv + 1u) * sizeof(uint32_t));
    uint32_t  *inactive = (uint32_t *)malloc(((size_t)nv + 1u) * sizeof(uint32_t));
    CopyHints *hints    = (CopyHints *)calloc((size_t)nv + 1u, sizeof(CopyHints));
    if (!order || !active || !inactive || !hints) abort();

    /* Collect MI_PCOPY and MI_COPY coalescing affinities for this register class. */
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
            } else if (ins->op == MI_COPY && ins->op_count == 2u &&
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
                /* Coalescing dst with either select arm eliminates a copy across all SELECT
                 * backends (Thumb-2/ARM32 `ite`->`it`, SPARC32/64, s390x, MIPS32/64, M68k, PPC64 isel). */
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

    uint32_t norder = 0u;
    uint64_t used_pool_mask = 0u;
    for (uint32_t v = 0u; v < nv; ++v) {
        if (mf->vregs.data[v].rclass != rc) continue;
        if (mf->vregs.data[v].fixed_preg != MREG_NONE) {
            MPReg fp = mf->vregs.data[v].fixed_preg;
            v_ivs[v].assigned = fp;
            for (uint32_t pi = 0u; pi < pool_len && pi < 64u; ++pi) {
                if (pool[pi] == fp) { used_pool_mask |= (UINT64_C(1) << pi); break; }
            }
            continue;
        }
        if (v_ivs[v].len == 0u) {
            /* Unused dead vreg: assign first caller-saved register harmlessly. */
            v_ivs[v].assigned = pool[0];
            continue;
        }
        order[norder++] = v;
    }

    g_sort_ivs = v_ivs;
    qsort(order, norder, sizeof(uint32_t), cmp_iv_order);
    g_sort_ivs = NULL;

    uint32_t nactive = 0u, ninactive = 0u;
    uint32_t fixed_cursor[64];
    uint32_t explicit_fixed_cursor[64];
    memset(fixed_cursor, 0, sizeof(fixed_cursor));
    memset(explicit_fixed_cursor, 0, sizeof(explicit_fixed_cursor));
    uint32_t call_cursor = 0u;

    /* Count leading caller-saved prefix in pool for round-robin temp allocation
     * (breaks artificial WAR/WAW register reuse so post-RA scheduling can pipeline
     * consecutive loads/multiplies without touching extra callee-saved registers).
     * On compressed ISAs (RV32C/RV64C and Thumb-2), track the leading compressed-reg
     * caller-saved tier (`a0..a5` on RVC, `r0..r3` on Thumb-2) so we rotate within
     * compact encodings first whenever enough compressed caller-saved regs are free. */
    uint32_t cs_prefix = 0u;
    while (cs_prefix < pool_len) {
        MPReg p = pool[cs_prefix];
        bool is_cs = (rc == MREG_CLASS_GP) ? is_callee_saved_gp(desc, p)
                                           : is_callee_saved_fp(desc, p);
        if (is_cs) break;
        cs_prefix++;
    }
    uint32_t prime_cs_prefix = 0u;
    if (rc == MREG_CLASS_GP && mf->target) {
        PirArch arch = mf->target->arch;
        if ((arch == PIR_ARCH_RV32 || arch == PIR_ARCH_RV64) &&
            mf->target->caps.has_rvc && cs_prefix > 6u) {
            prime_cs_prefix = 6u; /* a0..a5 (x10..x15): RVC prime caller-saved regs */
        } else if (arch == PIR_ARCH_THUMB2 && cs_prefix > 4u) {
            prime_cs_prefix = 4u; /* r0..r3: 16-bit Thumb-2 low caller-saved regs */
        }
    }
    uint32_t rr_cursor = 0u;

    for (uint32_t oi = 0u; oi < norder; ++oi) {
        uint32_t cur_v = order[oi];
        LiveInterval *cur = &v_ivs[cur_v];
        uint32_t cur_s = iv_start(cur);
        uint32_t cur_e = iv_end(cur);

        /* 1. Move expired / hole intervals out of active. */
        for (uint32_t i = 0u; i < nactive; ) {
            uint32_t av = active[i];
            if (iv_end(&v_ivs[av]) <= cur_s) {
                active[i] = active[--nactive];
            } else if (!iv_covers(&v_ivs[av], cur_s)) {
                inactive[ninactive++] = av;
                active[i] = active[--nactive];
            } else {
                i++;
            }
        }

        /* 2. Move expired / reactivated intervals out of inactive. */
        for (uint32_t i = 0u; i < ninactive; ) {
            uint32_t iv_v = inactive[i];
            if (iv_end(&v_ivs[iv_v]) <= cur_s) {
                inactive[i] = inactive[--ninactive];
            } else if (iv_covers(&v_ivs[iv_v], cur_s)) {
                active[nactive++] = iv_v;
                inactive[i] = inactive[--ninactive];
            } else {
                i++;
            }
        }

        /* 3. Compute free_until_pos for every register in pool. */
        uint32_t free_until[64];
        for (uint32_t r = 0u; r < 64u; ++r) free_until[r] = UINT32_MAX;

        for (uint32_t i = 0u; i < nactive; ++i) {
            MPReg p = v_ivs[active[i]].assigned;
            if (p < 64u) free_until[p] = 0u;
        }
        for (uint32_t i = 0u; i < ninactive; ++i) {
            uint32_t iv_v = inactive[i];
            MPReg p = v_ivs[iv_v].assigned;
            if (p < 64u) {
                uint32_t inter = iv_next_intersect(cur, &v_ivs[iv_v]);
                if (inter < free_until[p]) free_until[p] = inter;
            }
        }
        uint32_t reg_free_until[64];
        bool cur_cold_ok = use_cold && cold->can_cold_split[cur_v] != 0u;
        if (cur_cold_ok) {
            memcpy(reg_free_until, free_until, sizeof(reg_free_until));
        }
        bool wide_cs_fp_clob = (rc == MREG_CLASS_FP &&
                                desc->callee_saved_fp_mask != 0u &&
                                cur->byte_size > desc->cs_fp_max_preserved_bytes);
        uint32_t call_inter = wide_cs_fp_clob
                              ? iv_next_intersect_from(cur, call_iv, &call_cursor)
                              : UINT32_MAX;

        uint32_t fixed_inter[64];
        for (uint32_t pi = 0u; pi < pool_len; ++pi) {
            MPReg p = pool[pi];
            uint32_t inter = iv_next_intersect_from(cur, &fixed_ivs[p], &fixed_cursor[p]);
            fixed_inter[p] = inter;
            if (inter < free_until[p]) free_until[p] = inter;
            /* Callee-saved FP regs only preserve cs_fp_max_preserved_bytes across calls
             * (e.g. AAPCS64 d8..d15 = 8B -> 16B NEON clobbered; Win64 xmm6..xmm15 = 16B -> 32B AVX2 clobbered). */
            if (wide_cs_fp_clob && is_callee_saved_fp(desc, p) && call_inter < free_until[p]) {
                free_until[p] = call_inter;
            }
        }

        /* 4. Try fixed hint register, then highest-weight already-allocated copy/phi partner,
         *    then first free register in pool order (caller-saved first). */
        MPReg chosen = MREG_NONE;
        MPReg hint = mf->vregs.data[cur_v].hint_preg;
        if (hint != MREG_NONE && is_preg_in_pool(pool, pool_len, hint) && free_until[hint] >= cur_e) {
            chosen = hint;
        }
        if (chosen == MREG_NONE && hints[cur_v].count > 0u) {
            uint32_t best_w = 0u;
            for (uint8_t hi = 0u; hi < hints[cur_v].count; ++hi) {
                MVReg pv = hints[cur_v].partner[hi];
                uint32_t pw = hints[cur_v].weight[hi];
                MPReg p = v_ivs[pv].assigned;
                if (p != MREG_NONE && pw > best_w &&
                    is_preg_in_pool(pool, pool_len, p) && free_until[p] >= cur_e) {
                    best_w = pw;
                    chosen = p;
                }
            }
        }
        if (chosen == MREG_NONE) {
            /* Rotate strictly within compressed caller-saved tier first when ample
             * compressed caller-saved registers are free (preserves 16-bit RVC/Thumb-2
             * density while still breaking WAR/WAW chains). Otherwise rotate across
             * all free caller-saved regs (if >= 2 free), or the unified zero-cost ring
             * (caller-saved + already-dirty callee-saved) without waking fresh callee-saved. */
            if (prime_cs_prefix >= 2u) {
                uint32_t free_prime = 0u;
                for (uint32_t pi = 0u; pi < prime_cs_prefix; ++pi) {
                    if (free_until[pool[pi]] >= cur_e) free_prime++;
                }
                uint32_t min_prime = (prime_cs_prefix >= 6u) ? 3u : 2u;
                if (free_prime >= min_prime) {
                    uint32_t start = rr_cursor % prime_cs_prefix;
                    for (uint32_t k = 0u; k < prime_cs_prefix; ++k) {
                        uint32_t pi = (start + k) % prime_cs_prefix;
                        MPReg p = pool[pi];
                        if (free_until[p] >= cur_e) {
                            chosen = p;
                            rr_cursor = (pi + 1u) % prime_cs_prefix;
                            break;
                        }
                    }
                }
            }
            if (chosen == MREG_NONE) {
                uint32_t free_cs = 0u;
                for (uint32_t pi = 0u; pi < cs_prefix; ++pi) {
                    if (free_until[pool[pi]] >= cur_e) free_cs++;
                }
                if (free_cs >= 2u) {
                    uint32_t start = rr_cursor % cs_prefix;
                    for (uint32_t k = 0u; k < cs_prefix; ++k) {
                        uint32_t pi = (start + k) % cs_prefix;
                        MPReg p = pool[pi];
                        if (free_until[p] >= cur_e) {
                            chosen = p;
                            rr_cursor = (pi + 1u) % cs_prefix;
                            break;
                        }
                    }
                } else {
                    for (uint32_t k = 0u; k < pool_len; ++k) {
                        uint32_t pi = (rr_cursor + k) % pool_len;
                        bool zero_cost = (pi < cs_prefix) ||
                                         (pi < 64u && (used_pool_mask & (UINT64_C(1) << pi)) != 0u);
                        if (!zero_cost) continue;
                        MPReg p = pool[pi];
                        if (free_until[p] >= cur_e) {
                            chosen = p;
                            rr_cursor = (pi + 1u) % pool_len;
                            break;
                        }
                    }
                }
            }
            /* Fallback: push a fresh callee-saved register only when no zero-cost register is free. */
            for (uint32_t pi = cs_prefix; chosen == MREG_NONE && pi < pool_len; ++pi) {
                MPReg p = pool[pi];
                if (free_until[p] >= cur_e) {
                    chosen = p;
                    rr_cursor = (pi + 1u) % pool_len;
                    break;
                }
            }
        }

        if (chosen != MREG_NONE) {
            cur->assigned   = chosen;
            cur->cold_split = false;
            for (uint32_t pi = 0u; pi < pool_len && pi < 64u; ++pi) {
                if (pool[pi] == chosen) { used_pool_mask |= (UINT64_C(1) << pi); break; }
            }
            active[nactive++] = cur_v;
            continue;
        }

        /* 4b. Cold-call live-range splitting: when no callee-saved register is free for a
         *     hot interval that only crosses infrequent cold calls, allocate a free caller-saved
         *     register (disjoint from all active/inactive intervals and explicit fixed arg/ret
         *     windows) and save/reload it around those cold calls instead of spilling in the
         *     hot loop or evicting another hot register. */
        uint32_t explicit_inter[64];
        if (cur_cold_ok) {
            for (uint32_t pi = 0u; pi < pool_len; ++pi) {
                MPReg p = pool[pi];
                bool is_cs = (rc == MREG_CLASS_GP) ? is_callee_saved_gp(desc, p)
                                                   : is_callee_saved_fp(desc, p);
                if (!is_cs && (desc->call_clobber_mask & REG_BIT(p)) != 0u) {
                    explicit_inter[p] = iv_next_intersect_from(cur, &explicit_fixed_ivs[p],
                                                               &explicit_fixed_cursor[p]);
                } else {
                    explicit_inter[p] = 0u;
                }
            }
            MPReg cold_p = MREG_NONE;
            if (hint != MREG_NONE && is_preg_in_pool(pool, pool_len, hint)) {
                bool is_cs_h = (rc == MREG_CLASS_GP) ? is_callee_saved_gp(desc, hint)
                                                     : is_callee_saved_fp(desc, hint);
                if (!is_cs_h && (desc->call_clobber_mask & REG_BIT(hint)) != 0u &&
                    reg_free_until[hint] >= cur_e && explicit_inter[hint] >= cur_e) {
                    cold_p = hint;
                }
            }
            if (cold_p == MREG_NONE && hints[cur_v].count > 0u) {
                uint32_t best_hw = 0u;
                for (uint8_t hi = 0u; hi < hints[cur_v].count; ++hi) {
                    MVReg pv = hints[cur_v].partner[hi];
                    uint32_t pw = hints[cur_v].weight[hi];
                    MPReg p = v_ivs[pv].assigned;
                    if (p == MREG_NONE || pw <= best_hw || !is_preg_in_pool(pool, pool_len, p)) continue;
                    bool is_cs_p = (rc == MREG_CLASS_GP) ? is_callee_saved_gp(desc, p)
                                                         : is_callee_saved_fp(desc, p);
                    if (!is_cs_p && (desc->call_clobber_mask & REG_BIT(p)) != 0u &&
                        reg_free_until[p] >= cur_e && explicit_inter[p] >= cur_e) {
                        best_hw = pw;
                        cold_p  = p;
                    }
                }
            }
            if (cold_p == MREG_NONE) {
                /* Prefer the caller-saved reg with fewest explicit fixed-reg constraints
                 * across the function (automatically avoids arg/ret/idiv regs on all ISAs). */
                uint32_t best_fixed_len = UINT32_MAX;
                for (uint32_t pi = 0u; pi < pool_len; ++pi) {
                    MPReg p = pool[pi];
                    bool is_cs_p = (rc == MREG_CLASS_GP) ? is_callee_saved_gp(desc, p)
                                                         : is_callee_saved_fp(desc, p);
                    if (is_cs_p || (desc->call_clobber_mask & REG_BIT(p)) == 0u) continue;
                    if (reg_free_until[p] >= cur_e && explicit_inter[p] >= cur_e) {
                        uint32_t flen = explicit_fixed_ivs[p].len;
                        if (flen < best_fixed_len) {
                            best_fixed_len = flen;
                            cold_p = p;
                        }
                    }
                }
            }
            if (cold_p != MREG_NONE) {
                cur->assigned   = cold_p;
                cur->cold_split = true;
                for (uint32_t pi = 0u; pi < pool_len && pi < 64u; ++pi) {
                    if (pool[pi] == cold_p) { used_pool_mask |= (UINT64_C(1) << pi); break; }
                }
                active[nactive++] = cur_v;
                continue;
            }
        }

        /* 5. No register free for full interval: pick the register p in pool whose total
         *    evicted spill-density (clashing active + inactive intervals on p) is minimal
         *    and strictly cheaper than cur (or equal for a single interval ending strictly
         *    later). Evicting inactive intervals in lifetime holes prevents cold outer-scope
         *    variables from starving hot loop variables. */
        uint64_t cur_w     = iv_spill_score(cur);
        MPReg    evict_p   = MREG_NONE;
        bool     evict_cs  = false;
        uint64_t best_w    = UINT64_MAX;
        uint32_t best_end  = 0u;
        for (uint32_t ev_pass = 0u; ev_pass < (cur_cold_ok ? 2u : 1u) && evict_p == MREG_NONE; ++ev_pass) {
            bool allow_cold_evict = (ev_pass == 1u);
            for (uint32_t pi = 0u; pi < pool_len; ++pi) {
                MPReg p = pool[pi];
                if (p >= 64u) continue;
                bool is_cs_p = (rc == MREG_CLASS_GP) ? is_callee_saved_gp(desc, p)
                                                     : is_callee_saved_fp(desc, p);
                if (!allow_cold_evict) {
                    if (fixed_inter[p] < cur_e) continue;
                    if (wide_cs_fp_clob && is_callee_saved_fp(desc, p) && call_inter < cur_e) continue;
                } else {
                    if (is_cs_p || (desc->call_clobber_mask & REG_BIT(p)) == 0u) continue;
                    if (explicit_inter[p] < cur_e) continue;
                }

                uint64_t total_w     = 0u;
                uint64_t total_raw_w = 0u;
                uint32_t max_end     = 0u;
                uint32_t n_clash     = 0u;
                bool     over        = false;
                for (uint32_t i = 0u; i < nactive; ++i) {
                    uint32_t av = active[i];
                    if (v_ivs[av].assigned != p) continue;
                    uint64_t w = iv_spill_score(&v_ivs[av]);
                    uint32_t e = iv_end(&v_ivs[av]);
                    if (w > UINT64_MAX - total_w) { over = true; break; }
                    total_w     += w;
                    total_raw_w += (uint64_t)v_ivs[av].spill_weight;
                    if (e > max_end) max_end = e;
                    n_clash++;
                }
                if (!over) {
                    for (uint32_t k = 0u; k < ninactive; ++k) {
                        uint32_t iv_v = inactive[k];
                        if (v_ivs[iv_v].assigned != p) continue;
                        if (iv_next_intersect(cur, &v_ivs[iv_v]) >= cur_e) continue;
                        uint64_t w = iv_spill_score(&v_ivs[iv_v]);
                        uint32_t e = iv_end(&v_ivs[iv_v]);
                        if (w > UINT64_MAX - total_w) { over = true; break; }
                        total_w     += w;
                        total_raw_w += (uint64_t)v_ivs[iv_v].spill_weight;
                        if (e > max_end) max_end = e;
                        n_clash++;
                    }
                }
                if (over || n_clash == 0u) continue;
                if (n_clash > 1u && total_raw_w > (uint64_t)cur->spill_weight) continue;
                if (allow_cold_evict) {
                    if (total_w > cur_w / 2u) continue;
                } else {
                    if (total_w > cur_w) continue;
                    if (total_w == cur_w && (n_clash > 1u || max_end <= cur_e)) continue;
                }
                if (evict_p != MREG_NONE) {
                    if (total_w > best_w) continue;
                    if (total_w == best_w && max_end <= best_end) continue;
                }
                best_w   = total_w;
                best_end = max_end;
                evict_p  = p;
                evict_cs = allow_cold_evict;
            }
        }

        if (evict_p != MREG_NONE) {
            for (uint32_t i = 0u; i < nactive; ) {
                uint32_t av = active[i];
                if (v_ivs[av].assigned == evict_p) {
                    v_ivs[av].assigned   = MREG_NONE;
                    v_ivs[av].spilled    = true;
                    v_ivs[av].cold_split = false;
                    active[i] = active[--nactive];
                } else {
                    i++;
                }
            }
            for (uint32_t k = 0u; k < ninactive; ) {
                uint32_t iv_v = inactive[k];
                if (v_ivs[iv_v].assigned == evict_p &&
                    iv_next_intersect(cur, &v_ivs[iv_v]) < cur_e) {
                    v_ivs[iv_v].assigned   = MREG_NONE;
                    v_ivs[iv_v].spilled    = true;
                    v_ivs[iv_v].cold_split = false;
                    inactive[k] = inactive[--ninactive];
                } else {
                    k++;
                }
            }
            cur->assigned   = evict_p;
            cur->cold_split = evict_cs;
            active[nactive++] = cur_v;
        } else {
            cur->assigned   = MREG_NONE;
            cur->spilled    = true;
            cur->cold_split = false;
        }
    }

    /* Post-RA copy-partner recoloring: eliminate high-weight MI_PCOPY/MI_COPY moves
     * caused by linear scan allocating an earlier caller-saved partner before a later
     * call-crossing callee-saved partner (e.g. loop-header phi vs body phi across cold call).
     * Only moves to registers ALREADY assigned to a copy partner (zero extra callee-saved
     * prologue spills) and strictly increases total coalesced copy weight. */
    if (norder > 1u) {
        uint32_t reg_head[64];
        for (uint32_t r = 0u; r < 64u; ++r) reg_head[r] = UINT32_MAX;
        uint32_t *reg_next = (uint32_t *)malloc(((size_t)nv + 1u) * sizeof(uint32_t));
        if (!reg_next) abort();
        for (uint32_t v = 0u; v < nv; ++v) reg_next[v] = UINT32_MAX;

        for (uint32_t oi = 0u; oi < norder; ++oi) {
            uint32_t v = order[oi];
            MPReg p = v_ivs[v].assigned;
            if (p != MREG_NONE && p < 64u) {
                reg_next[v] = reg_head[p];
                reg_head[p] = v;
            }
        }

        for (uint32_t pass = 0u; pass < 2u; ++pass) {
            bool any_recolored = false;
            for (uint32_t oi = 0u; oi < norder; ++oi) {
                uint32_t v = order[oi];
                MPReg cur_p = v_ivs[v].assigned;
                if (cur_p == MREG_NONE || cur_p >= 64u || hints[v].count == 0u ||
                    v_ivs[v].cold_split) {
                    continue;
                }

                const LiveInterval *viv = &v_ivs[v];
                uint64_t cur_score = (mf->vregs.data[v].hint_preg == cur_p) ? 1u : 0u;
                for (uint8_t hi = 0u; hi < hints[v].count; ++hi) {
                    if (v_ivs[hints[v].partner[hi]].assigned == cur_p) {
                        cur_score += hints[v].weight[hi];
                    }
                }

                bool wide_cs_fp_clob = (rc == MREG_CLASS_FP &&
                                        desc->callee_saved_fp_mask != 0u &&
                                        viv->byte_size > desc->cs_fp_max_preserved_bytes);
                uint32_t call_inter = wide_cs_fp_clob ? iv_next_intersect(viv, call_iv) : UINT32_MAX;

                MPReg best_p = MREG_NONE;
                uint64_t best_score = cur_score;
                for (uint8_t hi = 0u; hi < hints[v].count; ++hi) {
                    MPReg cand_p = v_ivs[hints[v].partner[hi]].assigned;
                    if (cand_p == MREG_NONE || cand_p >= 64u || cand_p == cur_p) continue;
                    if (!is_preg_in_pool(pool, pool_len, cand_p)) continue;

                    uint64_t cand_score = (mf->vregs.data[v].hint_preg == cand_p) ? 1u : 0u;
                    for (uint8_t hj = 0u; hj < hints[v].count; ++hj) {
                        if (v_ivs[hints[v].partner[hj]].assigned == cand_p) {
                            cand_score += hints[v].weight[hj];
                        }
                    }
                    if (cand_score <= best_score) continue;

                    /* Verify cand_p is 100% conflict-free for v. */
                    if (iv_next_intersect(viv, &fixed_ivs[cand_p]) != UINT32_MAX) continue;
                    if (wide_cs_fp_clob &&
                        is_callee_saved_fp(desc, cand_p) && call_inter != UINT32_MAX) {
                        continue;
                    }
                    bool clash = false;
                    for (uint32_t u = reg_head[cand_p]; u != UINT32_MAX; u = reg_next[u]) {
                        if (iv_next_intersect(viv, &v_ivs[u]) != UINT32_MAX) {
                            clash = true;
                            break;
                        }
                    }
                    if (!clash) {
                        best_score = cand_score;
                        best_p = cand_p;
                    }
                }

                if (best_p != MREG_NONE) {
                    /* Unlink v from reg_head[cur_p] and prepend to reg_head[best_p]. */
                    uint32_t *pp = &reg_head[cur_p];
                    while (*pp != UINT32_MAX) {
                        if (*pp == v) { *pp = reg_next[v]; break; }
                        pp = &reg_next[*pp];
                    }
                    reg_next[v] = reg_head[best_p];
                    reg_head[best_p] = v;
                    v_ivs[v].assigned = best_p;
                    any_recolored = true;
                }
            }
            if (!any_recolored) break;
        }
        free(reg_next);
    }

    free(order);
    free(active);
    free(inactive);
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

static inline uint8_t vreg_spill_bytes(const MFunc *mf, const MVRegInfo *vi) {
    /* On PPC64, i8/i16/i32 GP vregs have byte_size == 4u but carry 64-bit
     * sign/zero-extended values (and may alias elided sext.i64/zext.i64);
     * always spill/reload and materialize PCOPY imms at full 64-bit width. */
    if (vi->rclass == MREG_CLASS_GP && mf->target && mf->target->arch == PIR_ARCH_PPC64) {
        return 8u;
    }
    return vi->byte_size;
}

static PCLoc vreg_to_pcloc(const MFunc *mf, const MPReg *spill_preg, MVReg v) {
    const MVRegInfo *vi = &mf->vregs.data[v];
    PCLoc loc;
    memset(&loc, 0, sizeof(loc));
    loc.rclass    = vi->rclass;
    loc.byte_size = vreg_spill_bytes(mf, vi);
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
        PCLoc d = vreg_to_pcloc(mf, spill_preg, pc->entries[i].dst);
        PCLoc s = vreg_to_pcloc(mf, spill_preg, sv);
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
#ifdef PIR_VERIFY_ALL
                if (copies[i].dst.kind == PC_LOC_SLOT && copies[i].src.kind == PC_LOC_SLOT) {
                    MPReg stmp = (copies[i].dst.rclass == MREG_CLASS_GP) ? slot_gp : slot_fp;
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
                                slot_gp, slot_fp, loc);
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
            tmp.preg      = (old_src.rclass == MREG_CLASS_GP) ? cyc_gp : cyc_fp;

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
                PCLoc d = vreg_to_pcloc(mf, spill_preg, pc->entries[i].dst);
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
        PCLoc d = vreg_to_pcloc(mf, spill_preg, pc->entries[i].dst);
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

static void emit_spill_reload(MInstVec *out, const MFunc *mf,
                              const uint8_t *remat_ok, const MInst *remat_inst,
                              const MPReg *spill_preg, MVReg v, MPReg dst, uint32_t loc) {
    const MVRegInfo *vi = &mf->vregs.data[v];
    if (remat_ok && remat_ok[v]) {
        MInst rm = remat_inst[v];
        rm.loc_idx = loc;
        rm.ops[0]  = mop_preg_def(dst);
        PIR_VEC_PUSH(out, rm);
    } else if (spill_preg && spill_preg[v] != MREG_NONE) {
        if (dst != spill_preg[v]) {
            PIR_VEC_PUSH(out, minst_make_2(MI_COPY, vreg_spill_bytes(mf, vi), loc,
                mop_preg_def(dst), mop_preg_use(spill_preg[v])));
        }
    } else {
        uint8_t w = (vi->rclass == MREG_CLASS_FP) ? vi->byte_size : vreg_spill_bytes(mf, vi);
        PIR_VEC_PUSH(out, minst_make_2(MI_LOAD_SLOT, w, loc,
            mop_preg_def(dst), mop_slot((uint32_t)vi->spill_slot)));
    }
}

static void emit_spill_store(MInstVec *out, const MFunc *mf,
                             const MPReg *spill_preg, MVReg v, MPReg src, uint32_t loc) {
    const MVRegInfo *vi = &mf->vregs.data[v];
    if (spill_preg && spill_preg[v] != MREG_NONE) {
        if (src != spill_preg[v]) {
            PIR_VEC_PUSH(out, minst_make_2(MI_COPY, vreg_spill_bytes(mf, vi), loc,
                mop_preg_def(spill_preg[v]), mop_preg_use(src)));
        }
    } else {
        uint8_t w = (vi->rclass == MREG_CLASS_FP) ? vi->byte_size : vreg_spill_bytes(mf, vi);
        PIR_VEC_PUSH(out, minst_make_2(MI_STORE_SLOT, w, loc,
            mop_preg_use(src), mop_slot((uint32_t)vi->spill_slot)));
    }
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
            if (is_callee_saved_fp(desc, T2_SCRATCH_FP1)) mf->used_callee_fp_mask |= (1u << callee_fp_bit_num(mf, T2_SCRATCH_FP1));
            if (is_callee_saved_fp(desc, T2_SCRATCH_FP2)) mf->used_callee_fp_mask |= (1u << callee_fp_bit_num(mf, T2_SCRATCH_FP2));
            if (ins->width == 8u) {
                if (is_callee_saved_fp(desc, f2)) mf->used_callee_fp_mask |= (1u << callee_fp_bit_num(mf, f2));
                save_slot = mfunc_add_slot(mf, 8u, 8u, true);
                PIR_VEC_PUSH(out, minst_make_2(MI_STORE_SLOT, 8u, loc, mop_preg_use(f2), mop_slot(save_slot)));
            }
            emit_spill_reload(out, mf, remat_ok, remat_inst, spill_preg, v0, f0, loc);
            emit_spill_reload(out, mf, remat_ok, remat_inst, spill_preg, v1, f1, loc);
            emit_spill_reload(out, mf, remat_ok, remat_inst, spill_preg, v2, f2, loc);
            MInst fm = *ins;
            fm.ops[0] = mop_preg_defuse(f0);
            fm.ops[1] = mop_preg_use(f1);
            fm.ops[2] = mop_preg_use(f2);
            PIR_VEC_PUSH(out, fm);
            emit_spill_store(out, mf, spill_preg, v0, f0, loc);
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
        if (is_callee_saved_gp(desc, s0)) mf->used_callee_gp_mask |= (1u << mreg_num(s0));
        if (is_callee_saved_gp(desc, s1)) mf->used_callee_gp_mask |= (1u << mreg_num(s1));
        emit_spill_reload(out, mf, remat_ok, remat_inst, spill_preg, v_base, s0, loc);
        emit_spill_reload(out, mf, remat_ok, remat_inst, spill_preg, v_idx,  s1, loc);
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
        emit_spill_reload(out, mf, remat_ok, remat_inst, spill_preg, v_src, s1, loc);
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
        if (is_callee_saved_gp(desc, s0)) mf->used_callee_gp_mask |= (1u << mreg_num(s0));
        if (is_callee_saved_gp(desc, s1)) mf->used_callee_gp_mask |= (1u << mreg_num(s1));
        emit_spill_reload(out, mf, remat_ok, remat_inst, spill_preg, v_a, s0, loc);
        emit_spill_reload(out, mf, remat_ok, remat_inst, spill_preg, v_b, s1, loc);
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
        emit_spill_reload(out, mf, remat_ok, remat_inst, spill_preg, v_acc, s1, loc);
        MPReg dp = mf->vregs.data[v_dst].assigned_preg;
        MPReg out_r = (dp != MREG_NONE) ? dp : s0;
        PIR_VEC_PUSH(out, minst_make_3(ins->op == MI_T2_MLA ? MI_T2_ADD : MI_T2_SUB, ptr_w, loc,
            mop_preg_def(out_r), mop_preg_use(s1), mop_preg_use(s0)));
        if (dp == MREG_NONE) {
            emit_spill_store(out, mf, spill_preg, v_dst, s0, loc);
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
        if (is_callee_saved_gp(desc, s0)) mf->used_callee_gp_mask |= (1u << mreg_num(s0));
        if (is_callee_saved_gp(desc, s1)) mf->used_callee_gp_mask |= (1u << mreg_num(s1));
        MPReg dp = mf->vregs.data[v_dst].assigned_preg;
        if (dp != MREG_NONE) {
            emit_spill_reload(out, mf, remat_ok, remat_inst, spill_preg, v_fv,   dp, loc);
            emit_spill_reload(out, mf, remat_ok, remat_inst, spill_preg, v_cond, s0, loc);
            emit_spill_reload(out, mf, remat_ok, remat_inst, spill_preg, v_tv,   s1, loc);
            PIR_VEC_PUSH(out, minst_make_4(MI_T2_SELECT, ptr_w, loc,
                mop_preg_def(dp), mop_preg_use(s0), mop_preg_use(s1), mop_preg_use(dp)));
        } else {
            uint8_t dsz = mf->vregs.data[v_dst].byte_size;
            uint32_t dslot;
            if (spill_preg && spill_preg[v_dst] != MREG_NONE) {
                if (*tmp_slot_io == UINT32_MAX) *tmp_slot_io = mfunc_add_slot(mf, ptr_w, ptr_w, true);
                dslot = *tmp_slot_io;
            } else {
                dslot = (uint32_t)mf->vregs.data[v_dst].spill_slot;
            }
            emit_spill_reload(out, mf, remat_ok, remat_inst, spill_preg, v_cond, s0, loc);
            if (mf->target->arch == PIR_ARCH_S390X) {
                /* Mask off dirty upper 56 bits from elided i8 trunc, matching tmll r, 255. */
                PIR_VEC_PUSH(out, minst_make_3(MI_T2_ANDI, ptr_w, loc,
                    mop_preg_def(s0), mop_preg_use(s0), mop_imm(255)));
            }
            PIR_VEC_PUSH(out, minst_make_4(MI_T2_CMPI_SET, ptr_w, loc,
                mop_preg_def(s0), mop_preg_use(s0), mop_imm(0), mop_cond(MCOND_NE)));
            PIR_VEC_PUSH(out, minst_make_2(MI_T2_NEG, ptr_w, loc, mop_preg_def(s0), mop_preg_use(s0)));
            emit_spill_reload(out, mf, remat_ok, remat_inst, spill_preg, v_tv, s1, loc);
            PIR_VEC_PUSH(out, minst_make_3(MI_T2_AND, ptr_w, loc,
                mop_preg_def(s1), mop_preg_use(s1), mop_preg_use(s0)));
            PIR_VEC_PUSH(out, minst_make_2(MI_STORE_SLOT, dsz, loc, mop_preg_use(s1), mop_slot(dslot)));
            PIR_VEC_PUSH(out, minst_make_3(MI_T2_XORI, ptr_w, loc,
                mop_preg_def(s0), mop_preg_use(s0), mop_imm(-1)));
            emit_spill_reload(out, mf, remat_ok, remat_inst, spill_preg, v_fv, s1, loc);
            PIR_VEC_PUSH(out, minst_make_3(MI_T2_AND, ptr_w, loc,
                mop_preg_def(s0), mop_preg_use(s1), mop_preg_use(s0)));
            PIR_VEC_PUSH(out, minst_make_2(MI_LOAD_SLOT, dsz, loc, mop_preg_def(s1), mop_slot(dslot)));
            PIR_VEC_PUSH(out, minst_make_3(MI_T2_OR, ptr_w, loc,
                mop_preg_def(s0), mop_preg_use(s0), mop_preg_use(s1)));
            emit_spill_store(out, mf, spill_preg, v_dst, s0, loc);
        }
        return true;
    }

    if (ins->op == MI_T2_CMP_SELECT && ins->aux_id2 == 0u && ins->op_count == 5u &&
        ins->ops[0].kind == MOP_VREG && ins->ops[1].kind == MOP_VREG &&
        (ins->ops[3].kind == MOP_VREG || ins->ops[3].kind == MOP_IMM) &&
        (ins->ops[4].kind == MOP_VREG || ins->ops[4].kind == MOP_IMM)) {
        MVReg seen[4];
        uint32_t nsp = 0u;
        for (uint8_t k = 1u; k < 5u; ++k) {
            if (ins->ops[k].kind != MOP_VREG) continue;
            MVReg uv = ins->ops[k].u.vreg;
            if (mf->vregs.data[uv].assigned_preg != MREG_NONE) continue;
            bool dup = false;
            for (uint32_t q = 0u; q < nsp; ++q) {
                if (seen[q] == uv) { dup = true; break; }
            }
            if (!dup) seen[nsp++] = uv;
        }
        if (nsp < 3u) return false;

        if (is_callee_saved_gp(desc, s0)) mf->used_callee_gp_mask |= (1u << mreg_num(s0));
        if (is_callee_saved_gp(desc, s1)) mf->used_callee_gp_mask |= (1u << mreg_num(s1));
        MCond cc = (MCond)ins->aux_id;
        MVReg v_dst = ins->ops[0].u.vreg;
        MVReg v_lhs = ins->ops[1].u.vreg;
        MPReg lp = mf->vregs.data[v_lhs].assigned_preg;
        if (lp == MREG_NONE) {
            emit_spill_reload(out, mf, remat_ok, remat_inst, spill_preg, v_lhs, s0, loc);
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
                    emit_spill_reload(out, mf, remat_ok, remat_inst, spill_preg, v_rhs, s1, loc);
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
                    emit_spill_reload(out, mf, remat_ok, remat_inst, spill_preg, v_tv, s1, loc);
                    tp = s1;
                }
                tv_op = mop_preg_use(tp);
            }
            if (fv_op.kind == MOP_VREG) {
                MVReg v_fv = fv_op.u.vreg;
                MPReg fp = mf->vregs.data[v_fv].assigned_preg;
                if (fp == MREG_NONE) {
                    emit_spill_reload(out, mf, remat_ok, remat_inst, spill_preg, v_fv, s1, loc);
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
                emit_spill_store(out, mf, spill_preg, v_dst, s0, loc);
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
                emit_spill_reload(out, mf, remat_ok, remat_inst, spill_preg, v_tv, s1, loc);
                tp = s1;
            }
            if (fp == MREG_NONE) {
                if (v_fv == v_tv) {
                    fp = tp;
                } else {
                    emit_spill_reload(out, mf, remat_ok, remat_inst, spill_preg, v_fv, s1, loc);
                    fp = s1;
                }
            }
            MPReg out_r = (dp != MREG_NONE) ? dp : s0;
            PIR_VEC_PUSH(out, minst_make_4(MI_T2_SELECT, ptr_w, loc,
                mop_preg_def(out_r), mop_preg_use(s0), mop_preg_use(tp), mop_preg_use(fp)));
            if (dp == MREG_NONE) {
                emit_spill_store(out, mf, spill_preg, v_dst, s0, loc);
            }
        } else if (dp != MREG_NONE) {
            emit_spill_reload(out, mf, remat_ok, remat_inst, spill_preg, v_fv, dp, loc);
            emit_spill_reload(out, mf, remat_ok, remat_inst, spill_preg, v_tv, s1, loc);
            PIR_VEC_PUSH(out, minst_make_4(MI_T2_SELECT, ptr_w, loc,
                mop_preg_def(dp), mop_preg_use(s0), mop_preg_use(s1), mop_preg_use(dp)));
        } else {
            uint8_t dsz = mf->vregs.data[v_dst].byte_size;
            uint32_t dslot;
            if (spill_preg && spill_preg[v_dst] != MREG_NONE) {
                if (*tmp_slot_io == UINT32_MAX) *tmp_slot_io = mfunc_add_slot(mf, ptr_w, ptr_w, true);
                dslot = *tmp_slot_io;
            } else {
                dslot = (uint32_t)mf->vregs.data[v_dst].spill_slot;
            }
            PIR_VEC_PUSH(out, minst_make_2(MI_T2_NEG, ptr_w, loc, mop_preg_def(s0), mop_preg_use(s0)));
            emit_spill_reload(out, mf, remat_ok, remat_inst, spill_preg, v_tv, s1, loc);
            PIR_VEC_PUSH(out, minst_make_3(MI_T2_AND, ptr_w, loc,
                mop_preg_def(s1), mop_preg_use(s1), mop_preg_use(s0)));
            PIR_VEC_PUSH(out, minst_make_2(MI_STORE_SLOT, dsz, loc, mop_preg_use(s1), mop_slot(dslot)));
            PIR_VEC_PUSH(out, minst_make_3(MI_T2_XORI, ptr_w, loc,
                mop_preg_def(s0), mop_preg_use(s0), mop_imm(-1)));
            emit_spill_reload(out, mf, remat_ok, remat_inst, spill_preg, v_fv, s1, loc);
            PIR_VEC_PUSH(out, minst_make_3(MI_T2_AND, ptr_w, loc,
                mop_preg_def(s0), mop_preg_use(s1), mop_preg_use(s0)));
            PIR_VEC_PUSH(out, minst_make_2(MI_LOAD_SLOT, dsz, loc, mop_preg_def(s1), mop_slot(dslot)));
            PIR_VEC_PUSH(out, minst_make_3(MI_T2_OR, ptr_w, loc,
                mop_preg_def(s0), mop_preg_use(s0), mop_preg_use(s1)));
            emit_spill_store(out, mf, spill_preg, v_dst, s0, loc);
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
        if (is_callee_saved_gp(desc, s0)) mf->used_callee_gp_mask |= (1u << mreg_num(s0));
        if (is_callee_saved_gp(desc, s1)) mf->used_callee_gp_mask |= (1u << mreg_num(s1));
        /* Load ptr -> s0 (%r13), des -> s1 (%r12), exp -> %r0 (last, so no frame load
         * can clobber %r0; s390x cs/csg reads %r0 directly via lgr %r0, exp). */
        emit_spill_reload(out, mf, remat_ok, remat_inst, spill_preg, v_ptr, s0, loc);
        emit_spill_reload(out, mf, remat_ok, remat_inst, spill_preg, v_des, s1, loc);
        emit_spill_reload(out, mf, remat_ok, remat_inst, spill_preg, v_exp, S390_R0, loc);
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
            emit_spill_store(out, mf, spill_preg, v_old, old_r, loc);
        }
        if (dp_ok == MREG_NONE) {
            emit_spill_store(out, mf, spill_preg, v_ok, ok_r, loc);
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
        MVReg seen[6];
        uint32_t nsp = 0u;
        const uint8_t check_idx[5] = { 0u, 2u, 3u, 4u, 5u };
        for (uint32_t ci = 0u; ci < 5u; ++ci) {
            uint8_t k = check_idx[ci];
            if (ins->ops[k].kind != MOP_VREG) continue;
            MVReg uv = ins->ops[k].u.vreg;
            if (mf->vregs.data[uv].assigned_preg != MREG_NONE) continue;
            bool dup = false;
            for (uint32_t q = 0u; q < nsp; ++q) {
                if (seen[q] == uv) { dup = true; break; }
            }
            if (!dup) seen[nsp++] = uv;
        }
        if (nsp <= desc->gp_scratch_count) return false;

        if (is_callee_saved_gp(desc, s1)) mf->used_callee_gp_mask |= (1u << mreg_num(s1));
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
        if (ap_lo == MREG_NONE) emit_spill_reload(out, mf, remat_ok, remat_inst, spill_preg, v_alo, s0, loc);
        MPReg bl;
        if (!blo_is_reg) {
            bl = s1;
            PIR_VEC_PUSH(out, minst_make_2(MI_T2_LI, 4u, loc, mop_preg_def(s1), ins->ops[3]));
        } else {
            bl = (bp_lo != MREG_NONE) ? bp_lo : ((v_blo == v_alo) ? al : s1);
            if (bp_lo == MREG_NONE && v_blo != v_alo) {
                emit_spill_reload(out, mf, remat_ok, remat_inst, spill_preg, v_blo, s1, loc);
            }
        }
        if (!is_add) {
            PIR_VEC_PUSH(out, minst_make_4(MI_T2_CMP_SET, 4u, loc,
                mop_preg_def(s0), mop_preg_use(al), mop_preg_use(bl), mop_cond(MCOND_CC)));
            PIR_VEC_PUSH(out, minst_make_2(MI_STORE_SLOT, 4u, loc, mop_preg_use(s0), mop_slot(tmp_slot)));
            if (ap_lo == MREG_NONE) {
                emit_spill_reload(out, mf, remat_ok, remat_inst, spill_preg, v_alo, s0, loc);
                al = s0;
                if (v_blo == v_alo) bl = s0;
            }
            MPReg lo_dst = (dp_lo != MREG_NONE) ? dp_lo : s0;
            PIR_VEC_PUSH(out, minst_make_3(MI_T2_SUB, 4u, loc,
                mop_preg_def(lo_dst), mop_preg_use(al), mop_preg_use(bl)));
            if (dp_lo == MREG_NONE) {
                emit_spill_store(out, mf, spill_preg, v_dlo, s0, loc);
            }
        } else {
            MPReg lo_dst = (dp_lo != MREG_NONE) ? dp_lo : s0;
            PIR_VEC_PUSH(out, minst_make_3(MI_T2_ADD, 4u, loc,
                mop_preg_def(lo_dst), mop_preg_use(al), mop_preg_use(bl)));
            if (dp_lo == MREG_NONE) {
                emit_spill_store(out, mf, spill_preg, v_dlo, s0, loc);
            }
            MPReg al2 = (ap_lo != MREG_NONE) ? ap_lo : s1;
            if (ap_lo == MREG_NONE) {
                emit_spill_reload(out, mf, remat_ok, remat_inst, spill_preg, v_alo, s1, loc);
            }
            PIR_VEC_PUSH(out, minst_make_4(MI_T2_CMP_SET, 4u, loc,
                mop_preg_def(s0), mop_preg_use(lo_dst), mop_preg_use(al2), mop_cond(MCOND_CC)));
            PIR_VEC_PUSH(out, minst_make_2(MI_STORE_SLOT, 4u, loc, mop_preg_use(s0), mop_slot(tmp_slot)));
        }
        MPReg ap_hi = mf->vregs.data[v_ahi].assigned_preg;
        MPReg ah = (ap_hi != MREG_NONE) ? ap_hi : s0;
        if (ap_hi == MREG_NONE) emit_spill_reload(out, mf, remat_ok, remat_inst, spill_preg, v_ahi, s0, loc);
        if (ins->ops[5].kind == MOP_VREG) {
            MVReg v_bhi = ins->ops[5].u.vreg;
            MPReg bp_hi = mf->vregs.data[v_bhi].assigned_preg;
            MPReg bh = (bp_hi != MREG_NONE) ? bp_hi : ((v_bhi == v_ahi) ? ah : s1);
            if (bp_hi == MREG_NONE && v_bhi != v_ahi) {
                emit_spill_reload(out, mf, remat_ok, remat_inst, spill_preg, v_bhi, s1, loc);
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
            emit_spill_store(out, mf, spill_preg, v_dhi, s0, loc);
        }
        return true;
    }

    if (ins->op == MI_T2_BC && (ins->aux_id == 1u || ins->aux_id == 2u) &&
        ins->op_count == 6u &&
        ins->ops[0].kind == MOP_VREG &&
        (ins->ops[1].kind == MOP_VREG || ins->ops[1].kind == MOP_IMM) &&
        ins->ops[4].kind == MOP_VREG &&
        (ins->ops[5].kind == MOP_VREG || ins->ops[5].kind == MOP_IMM)) {
        MVReg seen[4];
        uint32_t nsp = 0u;
        const uint8_t check_idx[4] = { 0u, 1u, 4u, 5u };
        for (uint32_t ci = 0u; ci < 4u; ++ci) {
            if (ins->ops[check_idx[ci]].kind != MOP_VREG) continue;
            MVReg uv = ins->ops[check_idx[ci]].u.vreg;
            if (mf->vregs.data[uv].assigned_preg != MREG_NONE) continue;
            bool dup = false;
            for (uint32_t q = 0u; q < nsp; ++q) {
                if (seen[q] == uv) { dup = true; break; }
            }
            if (!dup) seen[nsp++] = uv;
        }
        if (nsp <= desc->gp_scratch_count) return false;

        if (is_callee_saved_gp(desc, s1)) mf->used_callee_gp_mask |= (1u << mreg_num(s1));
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
        if (ap_lo == MREG_NONE) emit_spill_reload(out, mf, remat_ok, remat_inst, spill_preg, v_alo, s0, loc);
        MPReg bl;
        if (!blo_is_reg) {
            bl = s1;
            PIR_VEC_PUSH(out, minst_make_2(MI_T2_LI, 4u, loc, mop_preg_def(s1), ins->ops[1]));
        } else {
            bl = (bp_lo != MREG_NONE) ? bp_lo : ((v_blo == v_alo) ? al : s1);
            if (bp_lo == MREG_NONE && v_blo != v_alo) {
                emit_spill_reload(out, mf, remat_ok, remat_inst, spill_preg, v_blo, s1, loc);
            }
        }

        MCond lo_cc = (cc == MCOND_LT) ? MCOND_CC : (cc == MCOND_GE) ? MCOND_CS : cc;
        PIR_VEC_PUSH(out, minst_make_4(MI_T2_CMP_SET, 4u, loc,
            mop_preg_def(s0), mop_preg_use(al), mop_preg_use(bl), mop_cond(lo_cc)));
        PIR_VEC_PUSH(out, minst_make_2(MI_STORE_SLOT, 4u, loc, mop_preg_use(s0), mop_slot(tmp_slot)));

        MPReg ap_hi = mf->vregs.data[v_ahi].assigned_preg;
        MPReg bp_hi = bhi_is_reg ? mf->vregs.data[v_bhi].assigned_preg : MREG_NONE;
        MPReg ah = (ap_hi != MREG_NONE) ? ap_hi : s0;
        if (ap_hi == MREG_NONE) emit_spill_reload(out, mf, remat_ok, remat_inst, spill_preg, v_ahi, s0, loc);
        MPReg bh;
        if (!bhi_is_reg) {
            bh = s1;
            PIR_VEC_PUSH(out, minst_make_2(MI_T2_LI, 4u, loc, mop_preg_def(s1), ins->ops[5]));
        } else {
            bh = (bp_hi != MREG_NONE) ? bp_hi : ((v_bhi == v_ahi) ? ah : s1);
            if (bp_hi == MREG_NONE && v_bhi != v_ahi) {
                emit_spill_reload(out, mf, remat_ok, remat_inst, spill_preg, v_bhi, s1, loc);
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
            if (ap_hi == MREG_NONE) emit_spill_reload(out, mf, remat_ok, remat_inst, spill_preg, v_ahi, s0, loc);
            if (!bhi_is_reg) {
                bh = s1;
                PIR_VEC_PUSH(out, minst_make_2(MI_T2_LI, 4u, loc, mop_preg_def(s1), ins->ops[5]));
            } else {
                bh = (bp_hi != MREG_NONE) ? bp_hi : ((v_bhi == v_ahi) ? ah : s1);
                if (bp_hi == MREG_NONE && v_bhi != v_ahi) {
                    emit_spill_reload(out, mf, remat_ok, remat_inst, spill_preg, v_bhi, s1, loc);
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

static bool minst_clobbers_scratches(const MInst *mi, const PirTargetSpec *target,
                                     bool t2_small_gp_frame, bool t2_small_fp_frame) {
    PirArch arch = target->arch;
    if (arch == PIR_ARCH_X86_64 || arch == PIR_ARCH_I386 || arch == PIR_ARCH_I8086) return false;
    if (arch == PIR_ARCH_THUMB2) {
        return t2_ra_inst_may_clobber_scratch(mi, t2_small_gp_frame, t2_small_fp_frame);
    }
    switch ((unsigned)mi->op) {
        case MI_LOAD_SLOT: case MI_STORE_SLOT: case MI_FRAME_ADDR:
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

static bool spill_cache_regs_overlap(PirArch arch, MPReg a, MPReg b) {
    if (a == b) return true;
    if (a >= 32u && b >= 32u) {
        if (arch == PIR_ARCH_SPARC32 || arch == PIR_ARCH_SPARC64 || arch == PIR_ARCH_MIPS32) {
            return (a & ~1u) == (b & ~1u);
        }
        if (arch == PIR_ARCH_THUMB2 || arch == PIR_ARCH_ARM32) {
            return (a & 15u) == (b & 15u);
        }
    }
    return false;
}

static bool slot_access_is_direct(const MFunc *mf, const ArchRegDesc *desc,
                                  uint64_t frame_est, bool has_overaligned_slot,
                                  bool is_fp, uint8_t width) {
    uint32_t lim = is_fp ? desc->direct_fp_slot_disp_max : desc->direct_slot_disp_max;
    if (lim == UINT32_MAX) return true;
    if (lim == 0u) return false;
    PirArch arch = mf->target ? mf->target->arch : PIR_ARCH_UNKNOWN;
    if (arch == PIR_ARCH_ARM64) {
        if (mf->has_alloca_dyn || has_overaligned_slot) return false;
        if (width < 4u && lim > 3700u) lim = 3700u;
    } else if (arch == PIR_ARCH_THUMB2) {
        if (!is_fp && (mf->has_alloca_dyn || mf->is_variadic)) lim = 255u;
    } else if (arch == PIR_ARCH_ARM32) {
        if (!is_fp && width < 4u) lim = 255u;
    } else if (arch == PIR_ARCH_PPC64) {
        if (is_fp && width == 16u) return false;
    } else if (arch == PIR_ARCH_XTENSA) {
        if (width < 4u) lim = (width == 2u) ? 450u : 200u;
    }
    return frame_est <= (uint64_t)lim;
}

typedef struct {
    uint32_t inst_idx;
    MVReg    vreg;
} ColdCallSave;

static bool rewrite_blocks(MFunc *mf, const ArchRegDesc *desc,
                           const LiveInterval *v_ivs,
                           const uint8_t *remat_ok, const MInst *remat_inst,
                           const MPReg *spill_preg,
                           const ColdCallCtx *cold, PirDiag *diag) {
    const MPReg *GP_SCRATCH = desc->gp_scratch;
    const MPReg *FP_SCRATCH = desc->fp_scratch;
    const MPReg *gp_pool    = NULL;
    uint32_t     gp_pool_len = 0u;
    get_reg_pool(mf, desc, MREG_CLASS_GP, &gp_pool, &gp_pool_len);
    MPReg addr_tmp_gp       = desc->addr_tmp_gp;
    uint32_t t2_tmp_slot    = UINT32_MAX;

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

    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        MBlock *blk = &mf->blocks.data[b];
        MInstVec out = {0};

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
            MInst ins = blk->insts.data[j];
            if (ins.op == MI_PCOPY) {
                lower_pcopy_bundle(mf, desc, &mf->pcopies.data[ins.aux_id],
                                   remat_ok, remat_inst, spill_preg, ins.loc_idx, &out);
                continue;
            }
            /* Drop dead pure MI_T2_LI defs on Thumb-2 (zero-use immediate loads). */
            if (mf->target && mf->target->arch == PIR_ARCH_THUMB2 &&
                ins.op == MI_T2_LI && ins.op_count == 2u &&
                ins.ops[0].kind == MOP_VREG && ins.ops[0].is_def && !ins.ops[0].is_use) {
                MVReg dv = ins.ops[0].u.vreg;
                if (dv < mf->vregs.len && mf->vregs.data[dv].fixed_preg == MREG_NONE &&
                    v_ivs[dv].len == 0u) {
                    continue;
                }
            }
            /* Skip the original defining instruction of a spilled rematerializable vreg. */
            if ((ins.op == MI_A64_MOVZ || ins.op == MI_A64_MOVN ||
                 ins.op == MI_FRAME_ADDR ||
                 ins.op == MI_X64_MOV_RI || ins.op == MI_X64_SYM_ADDR || ins.op == MI_X64_MOVX_RI ||
                 ins.op == MI_RV32_LI || ins.op == MI_RV32_SYM_ADDR ||
                 ins.op == MI_T2_LI || ins.op == MI_T2_SYM_ADDR || ins.op == MI_T2_LOAD_IMM_FP ||
                 ins.op == MI_PPC_LI || ins.op == MI_AVR_LI || ins.op == MI_AVR_SYM_ADDR) &&
                ins.op_count >= 2u && ins.ops[0].kind == MOP_VREG &&
                ins.ops[0].is_def && !ins.ops[0].is_use) {
                MVReg dv = ins.ops[0].u.vreg;
                if (dv < mf->vregs.len && remat_ok[dv] &&
                    mf->vregs.data[dv].assigned_preg == MREG_NONE) {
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
                    /* Load base -> s0, idx -> s1 (remat if possible). */
                    if (remat_ok[v1]) {
                        MInst rm = remat_inst[v1];
                        rm.loc_idx = ins.loc_idx;
                        rm.ops[0]  = mop_preg_def(s0);
                        PIR_VEC_PUSH(&out, rm);
                    } else {
                        PIR_VEC_PUSH(&out, minst_make_2(MI_LOAD_SLOT, mf->vregs.data[v1].byte_size,
                            ins.loc_idx, mop_preg_def(s0), mop_slot((uint32_t)mf->vregs.data[v1].spill_slot)));
                    }
                    if (remat_ok[v2]) {
                        MInst rm = remat_inst[v2];
                        rm.loc_idx = ins.loc_idx;
                        rm.ops[0]  = mop_preg_def(s1);
                        PIR_VEC_PUSH(&out, rm);
                    } else {
                        PIR_VEC_PUSH(&out, minst_make_2(MI_LOAD_SLOT, mf->vregs.data[v2].byte_size,
                            ins.loc_idx, mop_preg_def(s1), mop_slot((uint32_t)mf->vregs.data[v2].spill_slot)));
                    }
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
                    /* Reload v0 into s1 directly so s0 (address) is never clobbered! */
                    if (remat_ok[v0]) {
                        MInst rm = remat_inst[v0];
                        rm.loc_idx = ins.loc_idx;
                        rm.ops[0]  = mop_preg_def(s1);
                        PIR_VEC_PUSH(&out, rm);
                    } else {
                        PIR_VEC_PUSH(&out, minst_make_2(MI_LOAD_SLOT, mf->vregs.data[v0].byte_size,
                            ins.loc_idx, mop_preg_def(s1), mop_slot((uint32_t)mf->vregs.data[v0].spill_slot)));
                    }
                    bool need_st = ins.ops[0].is_def;
                    ins.ops[0].kind   = MOP_PREG;
                    ins.ops[0].u.preg = s1;
                    PIR_VEC_PUSH(&out, ins);
                    if (need_st) {
                        PIR_VEC_PUSH(&out, minst_make_2(MI_STORE_SLOT, mf->vregs.data[v0].byte_size,
                            ins.loc_idx, mop_preg_use(s1), mop_slot((uint32_t)mf->vregs.data[v0].spill_slot)));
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
                    if (is_callee_saved_fp(desc, f0)) mf->used_callee_fp_mask |= (1u << callee_fp_bit_num(mf, f0));
                    if (is_callee_saved_fp(desc, f1)) mf->used_callee_fp_mask |= (1u << callee_fp_bit_num(mf, f1));
                    uint32_t c_slot = (uint32_t)mf->vregs.data[v2].spill_slot;
                    if (remat_ok[v2]) {
                        if (t2_tmp_slot == UINT32_MAX) {
                            t2_tmp_slot = mfunc_add_slot(mf, 8u, 8u, true);
                        }
                        c_slot = t2_tmp_slot;
                        MInst rm2 = remat_inst[v2];
                        rm2.loc_idx = ins.loc_idx;
                        rm2.ops[0]  = mop_preg_def(f1);
                        PIR_VEC_PUSH(&out, rm2);
                        PIR_VEC_PUSH(&out, minst_make_2(MI_STORE_SLOT, mf->vregs.data[v2].byte_size,
                            ins.loc_idx, mop_preg_use(f1), mop_slot(c_slot)));
                    }
                    PIR_VEC_PUSH(&out, minst_make_2(MI_LOAD_SLOT, mf->vregs.data[v0].byte_size,
                        ins.loc_idx, mop_preg_def(f0), mop_slot((uint32_t)mf->vregs.data[v0].spill_slot)));
                    if (remat_ok[v1]) {
                        MInst rm1 = remat_inst[v1];
                        rm1.loc_idx = ins.loc_idx;
                        rm1.ops[0]  = mop_preg_def(f1);
                        PIR_VEC_PUSH(&out, rm1);
                    } else {
                        PIR_VEC_PUSH(&out, minst_make_2(MI_LOAD_SLOT, mf->vregs.data[v1].byte_size,
                            ins.loc_idx, mop_preg_def(f1), mop_slot((uint32_t)mf->vregs.data[v1].spill_slot)));
                    }
                    MInst fma_m = minst_make_4(MI_X64_VFMADD213_RM, ins.width, ins.loc_idx,
                        mop_preg_defuse(f0), mop_preg_use(f1), mop_slot(c_slot), mop_imm(0));
                    fma_m.aux_width = ins.aux_width;
                    fma_m.aux_id    = ins.aux_id;
                    PIR_VEC_PUSH(&out, fma_m);
                    PIR_VEC_PUSH(&out, minst_make_2(MI_STORE_SLOT, mf->vregs.data[v0].byte_size,
                        ins.loc_idx, mop_preg_use(f0), mop_slot((uint32_t)mf->vregs.data[v0].spill_slot)));
                    continue;
                }
            }

            if (t2_try_lower_2scratch(mf, desc, remat_ok, remat_inst, spill_preg,
                                      &ins, &out, &t2_tmp_slot)) {
                continue;
            }

            /* Direct spill-reload / remat folding for MI_COPY dst_preg, spilled_vreg:
             * Reload (or rematerialize) directly into dst_preg instead of staging through
             * a scratch register and copying. Eliminates a copy on every architecture and
             * prevents FP scratch clobbering of ABI arg registers (e.g. SPARC64 %f26 = arg 13). */
            if (ins.op == MI_COPY && ins.op_count == 2u &&
                ins.ops[0].kind == MOP_PREG && ins.ops[0].is_def && !ins.ops[0].is_use &&
                ins.ops[1].kind == MOP_VREG && ins.ops[1].is_use && !ins.ops[1].is_def) {
                MVReg v = ins.ops[1].u.vreg;
                const MVRegInfo *vi = &mf->vregs.data[v];
                if (vi->assigned_preg == MREG_NONE) {
                    MPReg dst = ins.ops[0].u.preg;
                    bool dst_is_fp = (dst >= 32u);
                    bool v_is_fp   = (vi->rclass == MREG_CLASS_FP);
                    if (dst_is_fp == v_is_fp) {
                        bool dst_ok = v_is_fp
                            ? (dst < 64u && (desc->valid_preg_mask & (UINT64_C(1) << dst)) != 0u)
                            : is_preg_in_pool(gp_pool, gp_pool_len, dst);
                        uint8_t load_w = v_is_fp ? vi->byte_size : vreg_spill_bytes(mf, vi);
                        bool width_ok = remat_ok[v]
                            ? (v_is_fp ? (ins.width == remat_inst[v].width)
                                       : (ins.width >= remat_inst[v].width))
                            : (v_is_fp ? (ins.width == load_w)
                                       : (ins.width >= load_w));
                        if (dst_ok && width_ok) {
                            emit_spill_reload(&out, mf, remat_ok, remat_inst, spill_preg,
                                              v, dst, ins.loc_idx);
                            continue;
                        }
                    }
                }
            }

            /* Direct spill-store folding for MI_COPY spilled_vreg, src_preg:
             * Store directly from src_preg into the spill slot/reg without clobbering a scratch
             * register (critical on SPARC64 callee entry when >= 14 FP params occupy %f26..%f30). */
            if (ins.op == MI_COPY && ins.op_count == 2u &&
                ins.ops[0].kind == MOP_VREG && ins.ops[0].is_def && !ins.ops[0].is_use &&
                ins.ops[1].kind == MOP_PREG && ins.ops[1].is_use && !ins.ops[1].is_def) {
                MVReg v = ins.ops[0].u.vreg;
                const MVRegInfo *vi = &mf->vregs.data[v];
                bool has_home = (vi->spill_slot >= 0) || (spill_preg && spill_preg[v] != MREG_NONE);
                if (vi->assigned_preg == MREG_NONE && !remat_ok[v] && has_home) {
                    MPReg src = ins.ops[1].u.preg;
                    bool src_is_fp = (src >= 32u);
                    bool v_is_fp   = (vi->rclass == MREG_CLASS_FP);
                    if (src_is_fp == v_is_fp) {
                        bool src_ok = v_is_fp
                            ? (src < 64u && (desc->valid_preg_mask & (UINT64_C(1) << src)) != 0u)
                            : is_preg_in_pool(gp_pool, gp_pool_len, src);
                        uint8_t store_w = v_is_fp ? vi->byte_size : vreg_spill_bytes(mf, vi);
                        bool width_ok = v_is_fp ? (ins.width == store_w) : (ins.width >= store_w);
                        if (src_ok && width_ok) {
                            emit_spill_store(&out, mf, spill_preg, v, src, ins.loc_idx);
                            continue;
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
             * Pass 0: spilled defs/defuses that are uses or early-clobber defs get GP0/GP1 first
             *         so on ARM64 GP2 (x17) is never a spilled def (kept free as large-offset store tmp).
             * Pass 1: remaining pure uses take next free scratch.
             * Pass 2: pure non-early-clobber defs take a free scratch or reuse a pure-use scratch. */
            uint32_t gp_used = 0u, fp_used = 0u;
            uint32_t gp_def_mask = 0u, fp_def_mask = 0u;
            for (uint32_t pass = 0u; pass < 3u; ++pass) {
                for (uint32_t m = 0u; m < nmapped; ++m) {
                    bool is_p1 = mapped_need_load[m] || mapped_ec[m];
                    bool want = (pass == 0u) ? (is_p1 && mapped_need_store[m])
                              : (pass == 1u) ? (is_p1 && !mapped_need_store[m])
                                             : (!is_p1);
                    if (!want) continue;
                    const MVRegInfo *vi = &mf->vregs.data[mapped_v[m]];
                    bool is_gp = (vi->rclass == MREG_CLASS_GP);
                    uint32_t *used_cnt = is_gp ? &gp_used : &fp_used;
                    uint32_t *def_mask = is_gp ? &gp_def_mask : &fp_def_mask;
                    const MPReg *pool  = is_gp ? GP_SCRATCH : FP_SCRATCH;

                    uint32_t fp_max_sc = (desc->fp_scratch[2] == MREG_NONE) ? 2u : 3u;
                    uint32_t max_sc = is_gp ? (uint32_t)desc->gp_scratch_count : fp_max_sc;
                    uint32_t sidx = UINT32_MAX;
                    if (pass == 2u) {
                        /* Prefer GP0/GP1 (index < 2) for pure defs so GP2 (x17) stays free as tmp. */
                        for (uint32_t s = 0u; s < max_sc; ++s) {
                            if ((*def_mask & (1u << s)) == 0u) {
                                sidx = s;
                                break;
                            }
                        }
                        if (sidx >= *used_cnt && sidx < max_sc) *used_cnt = sidx + 1u;
                    } else if (*used_cnt < max_sc) {
                        sidx = (*used_cnt)++;
                    }
                    if (sidx == UINT32_MAX) {
                        pir_diag_error(diag, 0u, 0u,
                                       "register allocator: instruction requires >%u %s scratch registers",
                                       max_sc, is_gp ? "GP" : "FP");
                        PIR_VEC_FREE(&out);
                        free(cs_live);
                        free(csaves);
                        return false;
                    }
                    if (mapped_need_store[m] || mapped_ec[m]) {
                        *def_mask |= (1u << sidx);
                    }
                    mapped_p[m] = pool[sidx];
                    if (is_callee_saved_gp(desc, mapped_p[m])) {
                        mf->used_callee_gp_mask |= (1u << mreg_num(mapped_p[m]));
                    } else if (is_callee_saved_fp(desc, mapped_p[m])) {
                        mf->used_callee_fp_mask |= (1u << callee_fp_bit_num(mf, mapped_p[m]));
                    }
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
                                 ? vreg_spill_bytes(mf, svi) : svi->byte_size;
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
                const MVRegInfo *vi = &mf->vregs.data[mv];
                if (mapped_need_load[m] && vi->rclass == MREG_CLASS_FP) {
                    if (remat_ok[mv]) {
                        MInst rm = remat_inst[mv];
                        rm.loc_idx = ins.loc_idx;
                        rm.ops[0]  = mop_preg_def(mapped_p[m]);
                        PIR_VEC_PUSH(&out, rm);
                    } else {
                        PIR_VEC_PUSH(&out, minst_make_2(MI_LOAD_SLOT, vi->byte_size, ins.loc_idx,
                            mop_preg_def(mapped_p[m]), mop_slot((uint32_t)vi->spill_slot)));
                    }
                }
            }
            for (uint32_t phase = 0u; phase < 2u; ++phase) {
                for (uint32_t m = 0u; m < nmapped; ++m) {
                    MVReg mv = mapped_v[m];
                    const MVRegInfo *vi = &mf->vregs.data[mv];
                    if (!mapped_need_load[m] || vi->rclass != MREG_CLASS_GP) continue;
                    bool is_addr_tmp = (mapped_p[m] == addr_tmp_gp);
                    if ((phase == 1u) != is_addr_tmp) continue;
                    emit_spill_reload(&out, mf, remat_ok, remat_inst, spill_preg,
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
                    const MVRegInfo *vi = &mf->vregs.data[mapped_v[m]];
                    if (!mapped_need_store[m] || vi->rclass != MREG_CLASS_GP) continue;
                    bool is_addr_tmp = (mapped_p[m] == addr_tmp_gp);
                    if ((phase == 0u) != is_addr_tmp) continue;
                    emit_spill_store(&out, mf, spill_preg, mapped_v[m], mapped_p[m], ins.loc_idx);
                }
            }
            for (uint32_t m = 0u; m < nmapped; ++m) {
                const MVRegInfo *vi = &mf->vregs.data[mapped_v[m]];
                if (mapped_need_store[m] && vi->rclass == MREG_CLASS_FP) {
                    PIR_VEC_PUSH(&out, minst_make_2(MI_STORE_SLOT, vi->byte_size, ins.loc_idx,
                        mop_preg_use(mapped_p[m]), mop_slot((uint32_t)vi->spill_slot)));
                }
            }

            /* Restore cold-call-split caller-saved registers immediately after this call. */
            if (cs_lo < cs_cur) {
                for (uint32_t ci = cs_lo; ci < cs_cur; ++ci) {
                    MVReg sv = csaves[ci].vreg;
                    const MVRegInfo *svi = &mf->vregs.data[sv];
                    uint8_t sw = (svi->rclass == MREG_CLASS_GP)
                                 ? vreg_spill_bytes(mf, svi) : svi->byte_size;
                    PIR_VEC_PUSH(&out, minst_make_2(MI_LOAD_SLOT, sw, ins.loc_idx,
                        mop_preg_def(svi->assigned_preg),
                        mop_slot((uint32_t)cold->cold_slot[sv])));
                }
                cs_cur = cs_lo;
            }
        }

        /* Unified intra-block spill-slot store-to-reload forwarding cache and dead-spill-store
         * elimination: eliminates redundant spill reloads (and STLF stalls) as well as dead
         * intermediate stores to non-address-taken spill slots (e.g. two-address copy+op). */
        if (mf->target && mf->target->arch != PIR_ARCH_UNKNOWN) {
            PirArch fw_arch = mf->target->arch;
            bool is_x86 = (fw_arch == PIR_ARCH_X86_64 || fw_arch == PIR_ARCH_I386 || fw_arch == PIR_ARCH_I8086);
            struct { bool valid; uint32_t slot_id; MPReg reg; uint8_t width; } sc[2];
            struct { bool valid; uint32_t slot_id; uint32_t inst_idx; uint8_t width; } pst[4];
            memset(sc, 0, sizeof(sc));
            memset(pst, 0, sizeof(pst));
            uint32_t sc_next = 0u;
            uint32_t pst_next = 0u;
            for (uint32_t i = 0u; i < out.len; ++i) {
                MInst *mi = &out.data[i];
                if (mi->op == MI_LOAD_SLOT && mi->op_count == 2u && !mi->is_signed &&
                    mi->ops[0].kind == MOP_PREG && mi->ops[1].kind == MOP_SLOT &&
                    mi->ops[1].u.slot_id < mf->slots.len &&
                    mf->slots.data[mi->ops[1].u.slot_id].is_spill) {
                    uint32_t sid = mi->ops[1].u.slot_id;
                    MPReg dst = mi->ops[0].u.preg;
                    bool hit = false;
                    for (uint32_t e = 0u; e < 2u; ++e) {
                        if (sc[e].valid && sc[e].slot_id == sid && sc[e].width == mi->width) {
                            bool same_rc = is_x86 ? (x64_is_fp_preg(dst) == x64_is_fp_preg(sc[e].reg))
                                                  : ((dst >= 32u) == (sc[e].reg >= 32u));
                            if (sc[e].reg == dst) {
                                mi->op = MI_NOP;
                                mi->op_count = 0u;
                                hit = true;
                                break;
                            } else if (same_rc) {
                                MPReg src = sc[e].reg;
                                *mi = minst_make_2(MI_COPY, mi->width, mi->loc_idx,
                                    mop_preg_def(dst), mop_preg_use(src));
                                for (uint32_t u = 0u; u < 2u; ++u) {
                                    if (sc[u].valid && spill_cache_regs_overlap(fw_arch, sc[u].reg, dst)) {
                                        sc[u].valid = false;
                                    }
                                }
                                hit = true;
                                break;
                            }
                        }
                    }
                    if (hit) continue;
                    /* Cache miss: this load actually reads memory from sid, so any earlier
                     * pending store to sid is live and must not be eliminated. */
                    for (uint32_t p = 0u; p < 4u; ++p) {
                        if (pst[p].valid && pst[p].slot_id == sid) pst[p].valid = false;
                    }
                    /* Large-offset MI_LOAD_SLOT in RISC frame lowering may clobber GP scratches. */
                    bool dst_is_fp = is_x86 ? x64_is_fp_preg(dst) : (dst >= 32u);
                    bool safe_ld = slot_access_is_direct(mf, desc, frame_est,
                                                         has_overaligned_slot, dst_is_fp, mi->width);
                    for (uint32_t u = 0u; u < 2u; ++u) {
                        if (sc[u].valid &&
                            (spill_cache_regs_overlap(fw_arch, sc[u].reg, dst) ||
                             (!safe_ld &&
                              (sc[u].reg == GP_SCRATCH[0] || sc[u].reg == GP_SCRATCH[1] ||
                               sc[u].reg == GP_SCRATCH[2])))) {
                            sc[u].valid = false;
                        }
                    }
                    sc[sc_next].valid   = true;
                    sc[sc_next].slot_id = sid;
                    sc[sc_next].reg     = dst;
                    sc[sc_next].width   = mi->width;
                    sc_next ^= 1u;
                    continue;
                }
                if (mi->op == MI_STORE_SLOT && mi->op_count == 2u &&
                    mi->ops[0].kind == MOP_PREG && mi->ops[1].kind == MOP_SLOT &&
                    mi->ops[1].u.slot_id < mf->slots.len &&
                    mf->slots.data[mi->ops[1].u.slot_id].is_spill) {
                    uint32_t sid = mi->ops[1].u.slot_id;
                    MPReg src = mi->ops[0].u.preg;
                    /* If an earlier store to the same non-address-taken spill slot was never
                     * read from memory before being completely overwritten here, kill it! */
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

                    bool src_is_fp = is_x86 ? x64_is_fp_preg(src) : (src >= 32u);
                    bool safe_st = slot_access_is_direct(mf, desc, frame_est,
                                                         has_overaligned_slot, src_is_fp, mi->width);
                    if (!safe_st) {
                        for (uint32_t u = 0u; u < 2u; ++u) {
                            if (sc[u].valid && sc[u].reg != src &&
                                (sc[u].reg == GP_SCRATCH[0] || sc[u].reg == GP_SCRATCH[1] ||
                                 sc[u].reg == GP_SCRATCH[2])) {
                                sc[u].valid = false;
                            }
                        }
                    }
                    uint32_t tgt = UINT32_MAX;
                    for (uint32_t u = 0u; u < 2u; ++u) {
                        if (sc[u].valid && sc[u].slot_id == sid) { tgt = u; break; }
                    }
                    if (tgt == UINT32_MAX) {
                        tgt = sc_next;
                        sc_next ^= 1u;
                    }
                    sc[tgt].valid   = true;
                    sc[tgt].slot_id = sid;
                    sc[tgt].reg     = src;
                    sc[tgt].width   = mi->width;
                    continue;
                }
                /* Any other instruction referencing MOP_SLOT (e.g. VFMADD213_RM, signed load)
                 * may read that spill slot from memory -> mark any pending store live.
                 * Any branch/jump/jtable instruction clears all pending stores defensively. */
                bool has_cf_op = false;
                for (uint8_t k = 0u; k < mi->op_count; ++k) {
                    if (mi->ops[k].kind == MOP_SLOT) {
                        uint32_t rsid = mi->ops[k].u.slot_id;
                        for (uint32_t p = 0u; p < 4u; ++p) {
                            if (pst[p].valid && pst[p].slot_id == rsid) pst[p].valid = false;
                        }
                    } else if (mi->ops[k].kind == MOP_BLOCK || mi->ops[k].kind == MOP_JTABLE) {
                        has_cf_op = true;
                    }
                }
                if (mi->is_call || has_cf_op || minst_invalidates_spill_cache(mi, fw_arch)) {
                    for (uint32_t p = 0u; p < 4u; ++p) pst[p].valid = false;
                }
                if (minst_invalidates_spill_cache(mi, fw_arch)) {
                    sc[0].valid = false;
                    sc[1].valid = false;
                    continue;
                }
                if (minst_clobbers_scratches(mi, mf->target, t2_small_gp_frame, t2_small_fp_frame)) {
                    for (uint32_t u = 0u; u < 2u; ++u) {
                        if (sc[u].valid &&
                            (sc[u].reg == GP_SCRATCH[0] || sc[u].reg == GP_SCRATCH[1] ||
                             sc[u].reg == GP_SCRATCH[2])) {
                            sc[u].valid = false;
                        }
                    }
                }
                for (uint8_t k = 0u; k < mi->op_count; ++k) {
                    if (mi->ops[k].kind == MOP_PREG && mi->ops[k].is_def) {
                        MPReg dp = mi->ops[k].u.preg;
                        for (uint32_t u = 0u; u < 2u; ++u) {
                            if (sc[u].valid && spill_cache_regs_overlap(fw_arch, sc[u].reg, dp)) {
                                sc[u].valid = false;
                            }
                        }
                    }
                }
            }
        }

        PIR_VEC_FREE(&blk->insts);
        blk->insts = out;
    }
    free(cs_live);
    free(csaves);
    return true;
}

#ifdef PIR_VERIFY_ALL
static bool verify_mir_common(const MFunc *mf, bool post_ra, PirDiag *diag) {
    const ArchRegDesc *vdesc = get_arch_reg_desc(mf);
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

static bool mblk_is_cold_trap(const MBlock *blk) {
    if (blk->succs.len != 0u || blk->insts.len == 0u) return false;
    MOpcode op = blk->insts.data[blk->insts.len - 1u].op;
    return op == MI_A64_UDF || op == MI_X64_UD2 || op == MI_RV32_UNIMP ||
           op == MI_PPC_TRAP || op == MI_AVR_TRAP || op == MI_T2_TRAP;
}

static bool mblk_uncond_fwd_target(const MBlock *blk, uint32_t *out_dst) {
    const MInst *only = NULL;
    for (uint32_t j = 0u; j < blk->insts.len; ++j) {
        const MInst *ins = &blk->insts.data[j];
        if (ins->op == MI_NOP) continue;
        if (only != NULL) return false;
        only = ins;
    }
    if (!only || only->op_count < 1u || only->ops[0].kind != MOP_BLOCK) return false;
    MOpcode op = only->op;
    if (op == MI_A64_B || op == MI_X64_JMP || op == MI_RV32_J ||
        op == MI_PPC_B || op == MI_AVR_JMP || op == MI_T2_B) {
        *out_dst = only->ops[0].u.block_id;
        return true;
    }
    return false;
}

/* Post-RA block layout:
 *   1. Latch-before-header placement for multi-block natural loops that have a direct
 *      header->latch fast-continue edge (following single-jump forwarding blocks) and
 *      a conditional latch->(header, exit) branch, so latch falls through into header.
 *   2. Cold trap-block sinking so hot checks fall through cleanly. */
static void mfunc_layout_blocks(MFunc *mf) {
    uint32_t nb = mf->blocks.len;
    if (nb < 3u) return;

    uint32_t *order      = (uint32_t *)malloc((size_t)nb * sizeof(uint32_t));
    uint8_t  *placed     = (uint8_t *)calloc((size_t)nb, sizeof(uint8_t));
    uint8_t  *is_hdr     = (uint8_t *)calloc((size_t)nb, sizeof(uint8_t));
    uint32_t *pre_hdr    = (uint32_t *)malloc((size_t)nb * sizeof(uint32_t));
    uint8_t  *is_cold    = (uint8_t *)calloc((size_t)nb, sizeof(uint8_t));
    uint32_t *redir      = (uint32_t *)malloc((size_t)nb * sizeof(uint32_t));
    uint32_t *vis_mark   = (uint32_t *)calloc((size_t)nb, sizeof(uint32_t));
    uint32_t *back_preds = (uint32_t *)calloc((size_t)nb, sizeof(uint32_t));
    if (!order || !placed || !is_hdr || !pre_hdr || !is_cold ||
        !redir || !vis_mark || !back_preds) abort();
    for (uint32_t b = 0u; b < nb; ++b) {
        pre_hdr[b] = UINT32_MAX;
        redir[b]   = b;
    }

    /* Resolve single-jump empty forwarding blocks (created by edge-splitting/copy coalescing)
     * so loop headers, backedges, and header->latch edges are visible before asm/encode redir. */
    for (uint32_t b = 1u; b < nb; ++b) {
        uint32_t dst = 0u;
        if (mblk_uncond_fwd_target(&mf->blocks.data[b], &dst) && dst < nb && dst != b) {
            redir[b] = dst;
        }
    }
    for (uint32_t b = 1u; b < nb; ++b) {
        uint32_t cur = b;
        while (cur < nb && redir[cur] != cur) {
            if (vis_mark[cur] == b) { redir[cur] = cur; break; }
            if (vis_mark[cur] != 0u) break;
            vis_mark[cur] = b;
            cur = redir[cur];
        }
    }
    free(vis_mark);
    for (uint32_t b = 1u; b < nb; ++b) {
        uint32_t cur = redir[b];
        while (cur < nb && redir[cur] != cur) cur = redir[cur];
        redir[b] = (cur < nb) ? cur : b;
    }

    /* Identify loop headers and count distinct live backedge predecessors via resolved targets. */
    for (uint32_t b = 1u; b < nb; ++b) {
        if (redir[b] != b) continue;
        const MBlock *blk = &mf->blocks.data[b];
        if (mblk_is_cold_trap(blk)) is_cold[b] = 1u;
        for (uint32_t si = 0u; si < blk->succs.len; ++si) {
            uint32_t raw_s = blk->succs.data[si];
            uint32_t h = (raw_s < nb) ? redir[raw_s] : raw_s;
            if (h > 0u && h <= b) {
                bool dup = false;
                for (uint32_t prev = 0u; prev < si; ++prev) {
                    uint32_t ps = blk->succs.data[prev];
                    if (((ps < nb) ? redir[ps] : ps) == h) { dup = true; break; }
                }
                if (!dup) {
                    is_hdr[h] = 1u;
                    back_preds[h]++;
                }
            }
        }
    }

    /* Find multi-block loops where live latch (b > h) has 2 succs resolving to {h, exit}
     * and h targets latch (directly or via forwarding block); schedule latch immediately before h. */
    bool any_move = false;
    for (uint32_t b = 1u; b < nb; ++b) {
        if (redir[b] != b || is_hdr[b] || is_cold[b]) continue;
        const MBlock *lblk = &mf->blocks.data[b];
        if (lblk->succs.len != 2u) continue;
        uint32_t s0 = lblk->succs.data[0];
        uint32_t s1 = lblk->succs.data[1];
        uint32_t r0 = (s0 < nb) ? redir[s0] : s0;
        uint32_t r1 = (s1 < nb) ? redir[s1] : s1;
        uint32_t h = UINT32_MAX;
        if (r0 > 0u && r0 < b && r1 > b)      h = r0;
        else if (r1 > 0u && r1 < b && r0 > b) h = r1;
        if (h == UINT32_MAX || pre_hdr[h] != UINT32_MAX) continue;
        /* Require at least one live block strictly between h and b (true multi-block loop). */
        bool has_body = false;
        for (uint32_t k = h + 1u; k < b; ++k) {
            if (redir[k] == k && !is_cold[k]) { has_body = true; break; }
        }
        if (!has_body) continue;
        /* Require header h to have a conditional edge to latch b (fast-continue). */
        const MBlock *hblk = &mf->blocks.data[h];
        bool hdr_jumps_latch = false;
        if (hblk->succs.len == 2u) {
            for (uint32_t si = 0u; si < hblk->succs.len; ++si) {
                uint32_t hs = hblk->succs.data[si];
                if (((hs < nb) ? redir[hs] : hs) == b) hdr_jumps_latch = true;
            }
        }
        if (!hdr_jumps_latch) continue;
        /* Require h to have only one backedge (from b) so latch is unique. */
        if (back_preds[h] != 1u) continue;
        pre_hdr[h] = b;
        placed[b]  = 2u; /* Reserved to emit immediately before h */
        any_move   = true;
    }

    uint32_t cold_cnt = 0u;
    for (uint32_t b = 1u; b < nb; ++b) {
        if (is_cold[b]) cold_cnt++;
    }
    if (!any_move && (cold_cnt == 0u || cold_cnt >= nb - 1u)) {
        free(order); free(placed); free(is_hdr); free(pre_hdr); free(is_cold);
        free(redir); free(back_preds);
        return;
    }

    uint32_t out_n = 0u;
    order[out_n++] = 0u;
    placed[0] = 1u;
    for (uint32_t b = 1u; b < nb; ++b) {
        if (is_cold[b] || placed[b] != 0u) continue;
        if (pre_hdr[b] != UINT32_MAX) {
            order[out_n++] = pre_hdr[b];
            placed[pre_hdr[b]] = 1u;
        }
        order[out_n++] = b;
        placed[b] = 1u;
    }
    for (uint32_t b = 1u; b < nb; ++b) {
        if (placed[b] != 1u) {
            order[out_n++] = b;
            placed[b] = 1u;
        }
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
    free(placed);
    free(is_hdr);
    free(pre_hdr);
    free(is_cold);
    free(redir);
    free(back_preds);
}

bool pir_regalloc_run(MFunc *mf, PirDiag *diag) {
    /* Resolve ArchRegDesc ONCE before regalloc adds spill slots (ensures consistent
     * FP reclamation / callee-saved masks across interval building, scan, and rewrite). */
    const ArchRegDesc *desc = get_arch_reg_desc(mf);
    uint32_t nv = mf->vregs.len;
    uint32_t nb = mf->blocks.len;
    LiveInterval *v_ivs = (LiveInterval *)calloc((size_t)nv + 1u, sizeof(LiveInterval));
    uint32_t *blk_weight = (uint32_t *)calloc((size_t)nb + 1u, sizeof(uint32_t));
    uint8_t  *remat_ok   = (uint8_t *)calloc((size_t)nv + 1u, sizeof(uint8_t));
    MInst    *remat_inst = (MInst *)calloc((size_t)nv + 1u, sizeof(MInst));
    uint8_t  *def_cnt    = (uint8_t *)calloc((size_t)nv + 1u, sizeof(uint8_t));
    uint8_t  *use_cnt    = (uint8_t *)calloc((size_t)nv + 1u, sizeof(uint8_t));
    uint8_t  *in_pcopy   = (uint8_t *)calloc((size_t)nv + 1u, sizeof(uint8_t));
    uint32_t *def_bw     = (uint32_t *)calloc((size_t)nv + 1u, sizeof(uint32_t));
    uint32_t *max_use_bw = (uint32_t *)calloc((size_t)nv + 1u, sizeof(uint32_t));
    LiveInterval fixed_ivs[64];
    LiveInterval explicit_fixed_ivs[64];
    LiveInterval call_iv;
    memset(fixed_ivs, 0, sizeof(fixed_ivs));
    memset(explicit_fixed_ivs, 0, sizeof(explicit_fixed_ivs));
    memset(&call_iv, 0, sizeof(call_iv));
    if (!v_ivs || !blk_weight || !remat_ok || !remat_inst || !def_cnt || !use_cnt ||
        !in_pcopy || !def_bw || !max_use_bw) abort();

    compute_block_weights(mf, blk_weight);

    /* Identify single-def constant/symbol/frame-addr materializations that are not
     * MI_PCOPY dsts so they can be rematerialized cheaply if spilled (including as MI_PCOPY srcs). */
    PirArch ra_arch = mf->target ? mf->target->arch : PIR_ARCH_UNKNOWN;
    bool allow_frame_remat = (ra_arch != PIR_ARCH_UNKNOWN);
    bool allow_rv_li_remat = (ra_arch == PIR_ARCH_RV32 || ra_arch == PIR_ARCH_RV32EC ||
                              ra_arch == PIR_ARCH_RV64 ||
                              ra_arch == PIR_ARCH_LOONGARCH64 ||
                              ra_arch == PIR_ARCH_MIPS32 || ra_arch == PIR_ARCH_MIPS64 ||
                              ra_arch == PIR_ARCH_XTENSA);
    bool allow_t2_li_remat = (ra_arch == PIR_ARCH_THUMB2 || ra_arch == PIR_ARCH_ARM32 ||
                              ra_arch == PIR_ARCH_THUMB1 ||
                              ra_arch == PIR_ARCH_S390X ||
                              ra_arch == PIR_ARCH_SPARC32 || ra_arch == PIR_ARCH_SPARC64 ||
                              ra_arch == PIR_ARCH_M68K);
    bool allow_ppc_li_remat = (ra_arch == PIR_ARCH_PPC32 || ra_arch == PIR_ARCH_PPC64);
    bool allow_avr_li_remat = (ra_arch == PIR_ARCH_MSP430 || ra_arch == PIR_ARCH_AVR ||
                               ra_arch == PIR_ARCH_PIC18 || ra_arch == PIR_ARCH_PIC16 ||
                               ra_arch == PIR_ARCH_PIC24 ||
                               ra_arch == PIR_ARCH_I8051 || ra_arch == PIR_ARCH_Z80 ||
                               ra_arch == PIR_ARCH_STM8 || pir_arch_is_mos65(ra_arch));
    for (uint32_t b = 0u; b < nb; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        uint32_t bw = blk_weight[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const MInst *ins = &blk->insts.data[j];
            if (ins->op == MI_PCOPY) {
                const MPCopyBundle *pc = &mf->pcopies.data[ins->aux_id];
                for (uint32_t k = 0u; k < pc->count; ++k) {
                    if (pc->entries[k].dst < nv) in_pcopy[pc->entries[k].dst] = 1u;
                    if (!pc->entries[k].src_is_imm && pc->entries[k].src < nv) {
                        MVReg sv = pc->entries[k].src;
                        if (use_cnt[sv] < 255u) use_cnt[sv]++;
                        if (bw > max_use_bw[sv]) max_use_bw[sv] = bw;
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
                    }
                }
                if (ins->ops[k].kind == MOP_VREG && ins->ops[k].is_def) {
                    MVReg v = ins->ops[k].u.vreg;
                    if (v < nv && def_cnt[v] < 2u) {
                        def_cnt[v]++;
                        if (def_cnt[v] == 1u) def_bw[v] = bw;
                        bool is_mov_imm = ((ins->op == MI_A64_MOVZ || ins->op == MI_A64_MOVN ||
                                            ins->op == MI_X64_MOV_RI || ins->op == MI_X64_MOVX_RI) &&
                                           ins->op_count == 2u && k == 0u && !ins->ops[0].is_use &&
                                           ins->ops[1].kind == MOP_IMM);
                        if (!is_mov_imm && allow_rv_li_remat && ins->op == MI_RV32_LI &&
                            ins->op_count == 2u && k == 0u && !ins->ops[0].is_use &&
                            ins->ops[1].kind == MOP_IMM) {
                            int64_t iv = ins->ops[1].u.imm;
                            if (ra_arch == PIR_ARCH_MIPS32 || ra_arch == PIR_ARCH_MIPS64) {
                                is_mov_imm = (iv >= -32768 && iv <= 65535) ||
                                             ((iv & 0xFFFF) == 0 && iv >= INT32_MIN && iv <= INT32_MAX);
                            } else if (ra_arch == PIR_ARCH_RV32 || ra_arch == PIR_ARCH_RV32EC ||
                                       ra_arch == PIR_ARCH_RV64) {
                                is_mov_imm = (iv >= -2147483648LL && iv <= 2147483647LL);
                            } else {
                                is_mov_imm = (iv >= -2048 && iv <= 2047);
                            }
                        }
                        if (!is_mov_imm &&
                            (ra_arch == PIR_ARCH_THUMB2 || ra_arch == PIR_ARCH_ARM32) &&
                            ins->op == MI_T2_LOAD_IMM_FP && ins->width == 4u &&
                            ins->op_count == 2u && k == 0u && !ins->ops[0].is_use &&
                            ins->ops[1].kind == MOP_IMM &&
                            t2_is_vfp_imm32((uint64_t)ins->ops[1].u.imm)) {
                            is_mov_imm = true;
                        }
                        if (!is_mov_imm && allow_t2_li_remat && ins->op == MI_T2_LI &&
                            ins->op_count == 2u && k == 0u && !ins->ops[0].is_use &&
                            ins->ops[1].kind == MOP_IMM) {
                            int64_t siv = ins->ops[1].u.imm;
                            uint32_t iv = (uint32_t)siv;
                            if (ra_arch == PIR_ARCH_THUMB1) {
                                is_mov_imm = (iv <= 255u);
                            } else if (ra_arch == PIR_ARCH_THUMB2 || ra_arch == PIR_ARCH_ARM32) {
                                is_mov_imm = (iv <= 65535u || iv >= 0xFFFFFF00u);
                            } else if (ra_arch == PIR_ARCH_S390X) {
                                is_mov_imm = (siv >= INT32_MIN && siv <= INT32_MAX) ||
                                             ((uint64_t)siv <= 0xFFFFFFFFULL);
                            } else if (ra_arch == PIR_ARCH_SPARC32) {
                                is_mov_imm = (siv >= -4096 && siv <= 4095) || ((iv & 0x3FFu) == 0u);
                            } else if (ra_arch == PIR_ARCH_SPARC64) {
                                is_mov_imm = (siv >= -4096 && siv <= 4095) ||
                                             ((uint64_t)siv <= 0xFFFFFFFFULL &&
                                              ((uint64_t)siv & 0x3FFULL) == 0u);
                            } else if (ra_arch == PIR_ARCH_M68K) {
                                is_mov_imm = true; /* moveq #s8 or 1-insn move.l #imm32, dN (0 scratches) */
                            }
                        }
                        if (!is_mov_imm && allow_ppc_li_remat && ins->op == MI_PPC_LI &&
                            ins->op_count == 2u && k == 0u && !ins->ops[0].is_use &&
                            ins->ops[1].kind == MOP_IMM) {
                            int64_t iv = ins->ops[1].u.imm;
                            is_mov_imm = (iv >= -32768 && iv <= 32767) ||
                                         ((iv & 0xFFFF) == 0 && iv >= INT32_MIN && iv <= INT32_MAX);
                        }
                        if (!is_mov_imm && allow_avr_li_remat && ins->op == MI_AVR_LI &&
                            ins->op_count == 2u && k == 0u && !ins->ops[0].is_use &&
                            ins->ops[1].kind == MOP_IMM) {
                            is_mov_imm = true;
                        }
                        bool is_sym_lea = ((ins->op == MI_X64_SYM_ADDR &&
                                            ins->op_count == 2u && k == 0u && !ins->ops[0].is_use &&
                                            ins->ops[1].kind == MOP_SYM && !ins->ops[1].u.sym.use_got) ||
                                           ((ra_arch == PIR_ARCH_THUMB2 || ra_arch == PIR_ARCH_THUMB1) &&
                                            ins->op == MI_T2_SYM_ADDR &&
                                            ins->op_count == 2u && k == 0u && !ins->ops[0].is_use &&
                                            ins->ops[1].kind == MOP_SYM &&
                                            !ins->ops[1].u.sym.is_tls && !ins->ops[1].u.sym.use_got &&
                                            ins->ops[1].u.sym.offset >= -32768 &&
                                            ins->ops[1].u.sym.offset <= 32767) ||
                                           (ra_arch == PIR_ARCH_S390X &&
                                            ins->op == MI_T2_SYM_ADDR &&
                                            ins->op_count == 2u && k == 0u && !ins->ops[0].is_use &&
                                            ins->ops[1].kind == MOP_SYM &&
                                            !ins->ops[1].u.sym.is_tls && !ins->ops[1].u.sym.use_got) ||
                                           ((ra_arch == PIR_ARCH_RV32 || ra_arch == PIR_ARCH_RV32EC ||
                                             ra_arch == PIR_ARCH_RV64) &&
                                            ins->op == MI_RV32_SYM_ADDR &&
                                            ins->op_count == 2u && k == 0u && !ins->ops[0].is_use &&
                                            ins->ops[1].kind == MOP_SYM &&
                                            !ins->ops[1].u.sym.is_tls && !ins->ops[1].u.sym.use_got &&
                                            ins->ops[1].u.sym.offset == 0) ||
                                           (ra_arch == PIR_ARCH_PIC24 &&
                                            ins->op == MI_AVR_SYM_ADDR &&
                                            ins->op_count == 2u && k == 0u && !ins->ops[0].is_use &&
                                            ins->ops[1].kind == MOP_SYM &&
                                            !ins->ops[1].u.sym.is_tls && !ins->ops[1].u.sym.use_got));
                        bool is_faddr   = (allow_frame_remat && ins->op == MI_FRAME_ADDR &&
                                           ins->op_count >= 2u && ins->op_count <= 3u &&
                                           k == 0u && !ins->ops[0].is_use &&
                                           ins->ops[1].kind == MOP_SLOT &&
                                           (ins->op_count == 2u || ins->ops[2].kind == MOP_IMM));
                        if (def_cnt[v] == 1u && (is_mov_imm || is_sym_lea || is_faddr)) {
                            remat_ok[v]   = 1u;
                            remat_inst[v] = *ins;
                            /* Ensure rematerialized x64 MOV_RI preserves EFLAGS (never xor!). */
                            if (ins->op == MI_X64_MOV_RI) remat_inst[v].aux_id = 0u;
                        } else {
                            remat_ok[v] = 0u;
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
        bool fp_remat = (remat_ok[v] &&
                         (remat_inst[v].op == MI_X64_MOVX_RI ||
                          ((ra_arch == PIR_ARCH_THUMB2 || ra_arch == PIR_ARCH_ARM32) &&
                           remat_inst[v].op == MI_T2_LOAD_IMM_FP)));
        if (def_cnt[v] != 1u || in_pcopy[v] ||
            mf->vregs.data[v].fixed_preg != MREG_NONE ||
            (mf->vregs.data[v].rclass != MREG_CLASS_GP && !fp_remat)) {
            remat_ok[v] = 0u;
        }
        bool is_sym_addr_remat = (remat_inst[v].op == MI_T2_SYM_ADDR ||
                                  remat_inst[v].op == MI_RV32_SYM_ADDR ||
                                  remat_inst[v].op == MI_X64_SYM_ADDR ||
                                  remat_inst[v].op == MI_AVR_SYM_ADDR);
        /* Cap SYM_ADDR rematerialization per ArchRegDesc (e.g. Thumb-2 <= 4, Thumb-1/RV <= 8)
         * so heavily reused symbol addresses stay in a single stack slot instead of bloating code. */
        if (remat_ok[v] && desc->sym_addr_remat_use_max != 0u &&
            is_sym_addr_remat && use_cnt[v] > desc->sym_addr_remat_use_max) {
            remat_ok[v] = 0u;
        }
        v_ivs[v].vreg      = v;
        v_ivs[v].rclass    = mf->vregs.data[v].rclass;
        v_ivs[v].byte_size = mf->vregs.data[v].byte_size;
        v_ivs[v].assigned  = MREG_NONE;
        if (remat_ok[v]) {
            bool large_frame = (remat_inst[v].op == MI_FRAME_ADDR) && large_frame_remat;
            bool rv_li_cost2 = ((ra_arch == PIR_ARCH_RV32 || ra_arch == PIR_ARCH_RV32EC ||
                                 ra_arch == PIR_ARCH_RV64) &&
                                remat_inst[v].op == MI_RV32_LI &&
                                !(remat_inst[v].ops[1].u.imm >= -2048 &&
                                  remat_inst[v].ops[1].u.imm <= 2047) &&
                                (remat_inst[v].ops[1].u.imm & 0xFFF) != 0);
            bool x64_movabs_cost2 = (ra_arch == PIR_ARCH_X86_64 &&
                                     remat_inst[v].op == MI_X64_MOV_RI &&
                                     remat_inst[v].width == 8u &&
                                     (remat_inst[v].ops[1].u.imm < INT32_MIN ||
                                      remat_inst[v].ops[1].u.imm > (int64_t)UINT32_MAX));
            bool cost2 = ((desc->sym_addr_remat_cost2 && is_sym_addr_remat) ||
                          remat_inst[v].op == MI_X64_MOVX_RI ||
                          (ra_arch == PIR_ARCH_ARM32 && remat_inst[v].op == MI_T2_LOAD_IMM_FP) ||
                          rv_li_cost2 ||
                          x64_movabs_cost2 ||
                          large_frame);
            if (cost2) {
                /* Declarative per-ISA register-capacity policy: on ample-GP ISAs (> 8 GP regs),
                 * keep hoisted cost-2 remats at cost 0; on tight-register ISAs (<= 8 GP regs),
                 * let them yield to live loop-carried values to avoid spilling real variables. */
                v_ivs[v].remat_cost = (desc->preserve_hoisted_cost2_remat &&
                                       max_use_bw[v] > def_bw[v]) ? 0u : 2u;
            } else {
                v_ivs[v].remat_cost = 1u;
            }
        } else {
            v_ivs[v].remat_cost = 0u;
        }
    }
    free(def_cnt);
    free(use_cnt);
    free(in_pcopy);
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
    free(max_use_bw);

    run_linear_scan_class(mf, desc, MREG_CLASS_GP, blk_weight,
                          v_ivs, fixed_ivs, explicit_fixed_ivs, &call_iv, &cold);
    run_linear_scan_class(mf, desc, MREG_CLASS_FP, blk_weight,
                          v_ivs, fixed_ivs, explicit_fixed_ivs, &call_iv, &cold);

    /* Commit assignments & allocate spill slots, coloring non-overlapping spill intervals
     * on all targets when returns_twice / setjmp / vfork / getcontext is absent to shrink
     * stack frames and keep slots within short-offset load/store ranges. */
    bool reuse_spill_slots = (ra_arch != PIR_ARCH_UNKNOWN) &&
                             !mf->has_returns_twice_call &&
                             !(mf->pir_fn && (mf->pir_fn->attrs & PIR_FATTR_RETURNS_TWICE) != 0u);
    uint32_t *spill_slot_ids  = NULL;
    uint32_t *spill_slot_sz   = NULL;
    uint32_t *spill_slot_al   = NULL;
    uint32_t *spill_slot_head = NULL;
    uint32_t *spill_v_next    = NULL;
    uint32_t  num_spill_slots = 0u;
    if (reuse_spill_slots && nv > 0u) {
        spill_slot_ids  = (uint32_t *)malloc((size_t)nv * sizeof(uint32_t));
        spill_slot_sz   = (uint32_t *)malloc((size_t)nv * sizeof(uint32_t));
        spill_slot_al   = (uint32_t *)malloc((size_t)nv * sizeof(uint32_t));
        spill_slot_head = (uint32_t *)malloc((size_t)nv * sizeof(uint32_t));
        spill_v_next    = (uint32_t *)malloc((size_t)nv * sizeof(uint32_t));
        if (!spill_slot_ids || !spill_slot_sz || !spill_slot_al || !spill_slot_head || !spill_v_next) abort();
        for (uint32_t i = 0u; i < nv; ++i) spill_v_next[i] = UINT32_MAX;
    }

    /* Secondary GP spill-register promotion for split-regfile ISAs (e.g. Thumb-1 r8..r10):
     * Greedily color highest-weight spilled non-remat GP intervals into desc->spill_gp_regs
     * before allocating stack slots, paying prologue save/restore only when profitable. */
    MPReg *spill_preg = NULL;
    if (desc->spill_gp_regs_len > 0u && nv > 0u && reuse_spill_slots) {
        uint32_t max_gp_bytes = mf->target ? mf->target->ptr_bytes : 4u;
        uint32_t *cands = (uint32_t *)malloc((size_t)nv * sizeof(uint32_t));
        uint32_t  ncands = 0u;
        if (!cands) abort();
        for (uint32_t v = 0u; v < nv; ++v) {
            const MVRegInfo *vi = &mf->vregs.data[v];
            if (!(v_ivs[v].spilled || v_ivs[v].assigned == MREG_NONE)) continue;
            if (remat_ok[v] || vi->rclass != MREG_CLASS_GP || vi->fixed_preg != MREG_NONE) continue;
            if (v_ivs[v].len == 0u || v_ivs[v].spill_weight == 0u) continue;
            if ((uint32_t)vreg_spill_bytes(mf, vi) > max_gp_bytes) continue;
            cands[ncands++] = v;
        }
        if (ncands > 0u) {
            /* Deterministic descending sort by spill_weight (tie-break by ascending vreg). */
            for (uint32_t i = 1u; i < ncands; ++i) {
                uint32_t key = cands[i];
                uint32_t kw  = v_ivs[key].spill_weight;
                uint32_t j   = i;
                while (j > 0u && (v_ivs[cands[j - 1u]].spill_weight < kw ||
                                  (v_ivs[cands[j - 1u]].spill_weight == kw && cands[j - 1u] > key))) {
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
                /* Prefer packing into an already-opened secondary spill reg first. */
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
                if (is_callee_saved_gp(desc, spill_preg[v])) {
                    mf->used_callee_gp_mask |= (1u << mreg_num(spill_preg[v]));
                }
            } else {
                uint32_t min_sz = (uint32_t)desc->min_spill_size;
                uint32_t vbytes = (uint32_t)vreg_spill_bytes(mf, vi);
                uint32_t sz = vbytes >= min_sz ? vbytes : min_sz;
                uint32_t al = (desc->fixed_spill_align != 0u) ? (uint32_t)desc->fixed_spill_align : sz;
                int32_t chosen_slot = -1;
                if (reuse_spill_slots && v_ivs[v].len > 0u) {
                    for (uint32_t s = 0u; s < num_spill_slots; ++s) {
                        if (spill_slot_sz[s] != sz || spill_slot_al[s] != al) continue;
                        bool clash = false;
                        for (uint32_t u = spill_slot_head[s]; u != UINT32_MAX; u = spill_v_next[u]) {
                            if (iv_overlap_closed(&v_ivs[v], &v_ivs[u])) {
                                clash = true;
                                break;
                            }
                        }
                        if (!clash) {
                            chosen_slot = (int32_t)spill_slot_ids[s];
                            spill_v_next[v] = spill_slot_head[s];
                            spill_slot_head[s] = v;
                            break;
                        }
                    }
                    if (chosen_slot < 0) {
                        uint32_t sid = mfunc_add_slot(mf, sz, al, true);
                        chosen_slot = (int32_t)sid;
                        spill_slot_ids[num_spill_slots]  = sid;
                        spill_slot_sz[num_spill_slots]   = sz;
                        spill_slot_al[num_spill_slots]   = al;
                        spill_slot_head[num_spill_slots] = v;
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
            if (is_callee_saved_gp(desc, vi->assigned_preg)) {
                mf->used_callee_gp_mask |= (1u << mreg_num(vi->assigned_preg));
            } else if (is_callee_saved_fp(desc, vi->assigned_preg)) {
                mf->used_callee_fp_mask |= (1u << callee_fp_bit_num(mf, vi->assigned_preg));
            }
            if (cold.enabled && v_ivs[v].cold_split) {
                uint32_t min_sz = (uint32_t)desc->min_spill_size;
                uint32_t vbytes = (vi->rclass == MREG_CLASS_GP)
                                  ? (uint32_t)vreg_spill_bytes(mf, vi) : (uint32_t)vi->byte_size;
                uint32_t sz = vbytes >= min_sz ? vbytes : min_sz;
                uint32_t al = (desc->fixed_spill_align != 0u) ? (uint32_t)desc->fixed_spill_align : sz;
                cold.cold_slot[v] = (int32_t)mfunc_add_slot(mf, sz, al, true);
                cold.num_cold_split++;
            }
        }
    }
    free(spill_slot_ids);
    free(spill_slot_sz);
    free(spill_slot_al);
    free(spill_slot_head);
    free(spill_v_next);

    if (cold.num_cold_split == 0u && cold.b_out != NULL) {
        free(cold.b_out);
        cold.b_out = NULL;
    }

    bool ok = rewrite_blocks(mf, desc, v_ivs, remat_ok, remat_inst, spill_preg, &cold, diag);
    free(spill_preg);

    /* Ensure any explicit callee-saved physical register defs (e.g. AVR call args in r8..r17,
     * Thumb-2/M68k/s390x/Win64/MIPS callee-saved scratch regs) are recorded for frame lowering. */
    if (ok && (desc->callee_saved_gp_mask != 0u || desc->callee_saved_fp_mask != 0u)) {
        for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
            const MBlock *blk = &mf->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                const MInst *ins = &blk->insts.data[j];
                for (uint8_t k = 0u; k < ins->op_count; ++k) {
                    if (ins->ops[k].kind == MOP_PREG && ins->ops[k].is_def) {
                        MPReg p = ins->ops[k].u.preg;
                        if (is_callee_saved_gp(desc, p)) {
                            mf->used_callee_gp_mask |= (1u << mreg_num(p));
                        } else if (is_callee_saved_fp(desc, p)) {
                            mf->used_callee_fp_mask |= (1u << callee_fp_bit_num(mf, p));
                        }
                    }
                }
            }
        }
    }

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

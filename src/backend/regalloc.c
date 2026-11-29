/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "backend/backend.h"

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
    /* Caller-saved first (r10, r11 reserved scratch) */
    X64_RAX, X64_RCX, X64_RDX, X64_RSI, X64_RDI, X64_R8, X64_R9,
    /* Callee-saved (r15 reserved as 3rd spill scratch) */
    X64_RBX, X64_R12, X64_R13, X64_R14
};
#define NUM_X64_GP_REGS ((uint32_t)(sizeof(X64_GP_REGS) / sizeof(X64_GP_REGS[0])))

static const MPReg X64_WIN_GP_REGS[] = {
    /* Win64 caller-saved first (r10, r11 reserved scratch) */
    X64_RAX, X64_RCX, X64_RDX, X64_R8, X64_R9,
    /* Win64 callee-saved (rdi, rsi are callee-saved; r15 reserved as 3rd spill scratch) */
    X64_RBX, X64_RSI, X64_RDI, X64_R12, X64_R13, X64_R14
};
#define NUM_X64_WIN_GP_REGS ((uint32_t)(sizeof(X64_WIN_GP_REGS) / sizeof(X64_WIN_GP_REGS[0])))

static const MPReg X64_FP_REGS[] = {
    /* All xmm0..xmm12 are caller-saved on SysV AMD64 (xmm13..xmm15 reserved scratch) */
    X64_XMM(0), X64_XMM(1), X64_XMM(2),  X64_XMM(3),  X64_XMM(4),
    X64_XMM(5), X64_XMM(6), X64_XMM(7),  X64_XMM(8),  X64_XMM(9),
    X64_XMM(10), X64_XMM(11), X64_XMM(12)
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

static const MPReg T2_GP_REGS[] = {
    /* Caller-saved first: r0..r3 (r12=scratch0) */
    T2_R0, T2_R1, T2_R2, T2_R3,
    /* Callee-saved: r4..r6, r8..r9 (r7=FP, r10=scratch2, r11=scratch1) */
    T2_R4, T2_R5, T2_R6, T2_R8, T2_R9
};
#define NUM_T2_GP_REGS ((uint32_t)(sizeof(T2_GP_REGS) / sizeof(T2_GP_REGS[0])))

static const MPReg T1_GP_REGS[] = {
    /* ARMv6-M Thumb-1 low registers only: caller-saved r0..r3, callee-saved r4..r6
     * (r7=FP, r10..r12 reserved high-reg spill scratches marshaled in thumb1_asm.c) */
    T2_R0, T2_R1, T2_R2, T2_R3,
    T2_R4, T2_R5, T2_R6
};
#define NUM_T1_GP_REGS ((uint32_t)(sizeof(T1_GP_REGS) / sizeof(T1_GP_REGS[0])))

static const MPReg XT_GP_REGS[] = {
    /* Xtensa Call0 ABI: caller-saved a2..a7; callee-saved a12..a14
     * (a0=RA, a1=SP, a8=asm tmp, a9..a11=caller-saved scratches, a15=FP) */
    XT_A2, XT_A3, XT_A4, XT_A5, XT_A6, XT_A7,
    XT_A12, XT_A13, XT_A14
};
#define NUM_XT_GP_REGS ((uint32_t)(sizeof(XT_GP_REGS) / sizeof(XT_GP_REGS[0])))

static const MPReg T2_FP_REGS[] = {
    /* Caller-saved first: d0..d7 (overlay s0..s15) */
    T2_D(0), T2_D(1), T2_D(2), T2_D(3), T2_D(4), T2_D(5), T2_D(6), T2_D(7),
    /* Callee-saved: d8..d12 (d13..d15 reserved scratch) */
    T2_D(8), T2_D(9), T2_D(10), T2_D(11), T2_D(12)
};
#define NUM_T2_FP_REGS ((uint32_t)(sizeof(T2_FP_REGS) / sizeof(T2_FP_REGS[0])))

static const MPReg I386_GP_REGS[] = {
    /* Caller-saved first: eax, ecx, edx; callee-saved: ebx
     * (all 4 have 8-bit subregs al/cl/dl/bl; esi/edi reserved scratch, esp/ebp stack/frame) */
    X64_RAX, X64_RCX, X64_RDX, X64_RBX
};
#define NUM_I386_GP_REGS ((uint32_t)(sizeof(I386_GP_REGS) / sizeof(I386_GP_REGS[0])))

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
    /* Caller-saved first: %r2..%r5; callee-saved: %r6..%r9
     * (%r0,%r1=asm tmps, %r10=GP2, %r11=FP, %r12=GP1, %r13=GP0, %r14=LR, %r15=SP) */
    S390_R2, S390_R3, S390_R4, S390_R5,
    S390_R6, S390_GP(7u), S390_GP(8u), S390_GP(9u)
};
#define NUM_S390_GP_REGS ((uint32_t)(sizeof(S390_GP_REGS) / sizeof(S390_GP_REGS[0])))

static const MPReg S390_FP_REGS[] = {
    /* Caller-saved first: %f0..%f7; callee-saved: %f8..%f12 (%f13..%f15 scratches) */
    S390_FP(0u), S390_FP(2u), S390_FP(4u), S390_FP(6u),
    S390_FP(1u), S390_FP(3u), S390_FP(5u), S390_FP(7u),
    S390_FP(8u), S390_FP(9u), S390_FP(10u), S390_FP(11u), S390_FP(12u)
};
#define NUM_S390_FP_REGS ((uint32_t)(sizeof(S390_FP_REGS) / sizeof(S390_FP_REGS[0])))

static bool is_callee_saved_gp(const PirTargetSpec *target, MPReg p) {
    PirArch arch = target->arch;
    if (arch == PIR_ARCH_SPARC32 || arch == PIR_ARCH_SPARC64) {
        return false; /* Register windows save %l* and %i* automatically via save/restore */
    }
    if (arch == PIR_ARCH_MIPS32 || arch == PIR_ARCH_MIPS64) {
        return p >= MIPS_GP(16) && p <= MIPS_GP(23);
    }
    if (arch == PIR_ARCH_S390X) {
        return p >= S390_GP(6u) && p <= S390_GP(13u);
    }
    if (arch == PIR_ARCH_X86_64) {
        if (target->os == PIR_OS_WINDOWS) {
            return p == X64_RBX || p == X64_RSI || p == X64_RDI ||
                   p == X64_R12 || p == X64_R13 || p == X64_R14 || p == X64_R15;
        }
        return p == X64_RBX || p == X64_R12 || p == X64_R13 || p == X64_R14 || p == X64_R15;
    }
    if (arch == PIR_ARCH_I386) {
        return p == X64_RBX || p == X64_RSI || p == X64_RDI;
    }
    if (arch == PIR_ARCH_M68K) {
        return p >= M68K_D2 && p <= M68K_D7;
    }
    if (arch == PIR_ARCH_RV32 || arch == PIR_ARCH_RV64 || arch == PIR_ARCH_LOONGARCH64) {
        return p == RV32_S1 || (p >= RV32_GP(18) && p <= RV32_GP(27));
    }
    if (arch == PIR_ARCH_PPC32 || arch == PIR_ARCH_PPC64) {
        return p >= PPC_GP(14) && p <= PPC_GP(30);
    }
    if (arch == PIR_ARCH_AVR) {
        return p >= AVR_PAIR(1) && p <= AVR_PAIR(8);
    }
    if (arch == PIR_ARCH_MSP430) {
        return p >= MSP_R5 && p <= MSP_R10;
    }
    if (arch == PIR_ARCH_THUMB2 || arch == PIR_ARCH_THUMB1 || arch == PIR_ARCH_ARM32) {
        return (p >= T2_R4 && p <= T2_R6) || (p >= T2_R8 && p <= T2_R11);
    }
    if (arch == PIR_ARCH_XTENSA) {
        return p >= XT_A12 && p <= XT_FP;
    }
    return p >= A64_GP(19) && p <= A64_GP(28);
}

static bool is_callee_saved_fp(const PirTargetSpec *target, MPReg p) {
    PirArch arch = target->arch;
    if (arch == PIR_ARCH_X86_64) {
        if (target->os == PIR_OS_WINDOWS) {
            return p >= X64_XMM(6) && p <= X64_XMM(15);
        }
        return false;
    }
    if (arch == PIR_ARCH_I386 ||
        arch == PIR_ARCH_AVR || arch == PIR_ARCH_MSP430 ||
        arch == PIR_ARCH_THUMB1 || arch == PIR_ARCH_XTENSA ||
        arch == PIR_ARCH_SPARC32 || arch == PIR_ARCH_SPARC64) {
        return false;
    }
    if (arch == PIR_ARCH_M68K) {
        return p >= M68K_FP(2) && p <= M68K_FP(7);
    }
    if (arch == PIR_ARCH_MIPS32) {
        return p >= MIPS_FP(20) && p <= MIPS_FP(30);
    }
    if (arch == PIR_ARCH_MIPS64) {
        return p >= MIPS_FP(24) && p <= MIPS_FP(31);
    }
    if (arch == PIR_ARCH_S390X) {
        return p >= S390_FP(8u) && p <= S390_FP(15u);
    }
    if (arch == PIR_ARCH_RV32 || arch == PIR_ARCH_RV64 || arch == PIR_ARCH_LOONGARCH64) {
        return p == RV32_FP(8) || p == RV32_FP(9) ||
               (p >= RV32_FP(18) && p <= RV32_FP(27));
    }
    if (arch == PIR_ARCH_PPC32 || arch == PIR_ARCH_PPC64) {
        return p >= PPC_FP(14) && p <= PPC_FP(31);
    }
    if (arch == PIR_ARCH_THUMB2 || arch == PIR_ARCH_ARM32) {
        return p >= T2_D(8) && p <= T2_D(15);
    }
    return p >= A64_FP(8) && p <= A64_FP(15);
}

static void get_reg_pool(const PirTargetSpec *target, MRegClass rc, const MPReg **out_pool, uint32_t *out_len) {
    PirArch arch = target->arch;
    if (arch == PIR_ARCH_X86_64) {
        if (target->os == PIR_OS_WINDOWS) {
            *out_pool = (rc == MREG_CLASS_GP) ? X64_WIN_GP_REGS : X64_FP_REGS;
            *out_len  = (rc == MREG_CLASS_GP) ? NUM_X64_WIN_GP_REGS : NUM_X64_FP_REGS;
        } else {
            *out_pool = (rc == MREG_CLASS_GP) ? X64_GP_REGS : X64_FP_REGS;
            *out_len  = (rc == MREG_CLASS_GP) ? NUM_X64_GP_REGS : NUM_X64_FP_REGS;
        }
    } else if (arch == PIR_ARCH_I386) {
        *out_pool = (rc == MREG_CLASS_GP) ? I386_GP_REGS : I386_FP_REGS;
        *out_len  = (rc == MREG_CLASS_GP) ? NUM_I386_GP_REGS : NUM_I386_FP_REGS;
    } else if (arch == PIR_ARCH_M68K) {
        *out_pool = (rc == MREG_CLASS_GP) ? M68K_GP_REGS : M68K_FP_REGS;
        *out_len  = (rc == MREG_CLASS_GP) ? NUM_M68K_GP_REGS : NUM_M68K_FP_REGS;
    } else if (arch == PIR_ARCH_SPARC32 || arch == PIR_ARCH_SPARC64) {
        *out_pool = (rc == MREG_CLASS_GP) ? SPARC_GP_REGS : SPARC_FP_REGS;
        *out_len  = (rc == MREG_CLASS_GP) ? NUM_SPARC_GP_REGS : NUM_SPARC_FP_REGS;
    } else if (arch == PIR_ARCH_MIPS32) {
        *out_pool = (rc == MREG_CLASS_GP) ? MIPS32_GP_REGS : MIPS32_FP_REGS;
        *out_len  = (rc == MREG_CLASS_GP) ? NUM_MIPS32_GP_REGS : NUM_MIPS32_FP_REGS;
    } else if (arch == PIR_ARCH_MIPS64) {
        *out_pool = (rc == MREG_CLASS_GP) ? MIPS32_GP_REGS : MIPS64_FP_REGS;
        *out_len  = (rc == MREG_CLASS_GP) ? NUM_MIPS32_GP_REGS : NUM_MIPS64_FP_REGS;
    } else if (arch == PIR_ARCH_S390X) {
        *out_pool = (rc == MREG_CLASS_GP) ? S390_GP_REGS : S390_FP_REGS;
        *out_len  = (rc == MREG_CLASS_GP) ? NUM_S390_GP_REGS : NUM_S390_FP_REGS;
    } else if (arch == PIR_ARCH_RV32 || arch == PIR_ARCH_RV64) {
        *out_pool = (rc == MREG_CLASS_GP) ? RV32_GP_REGS : RV32_FP_REGS;
        *out_len  = (rc == MREG_CLASS_GP) ? NUM_RV32_GP_REGS : NUM_RV32_FP_REGS;
    } else if (arch == PIR_ARCH_LOONGARCH64) {
        *out_pool = (rc == MREG_CLASS_GP) ? LA64_GP_REGS : LA64_FP_REGS;
        *out_len  = (rc == MREG_CLASS_GP) ? NUM_LA64_GP_REGS : NUM_LA64_FP_REGS;
    } else if (arch == PIR_ARCH_PPC32) {
        *out_pool = (rc == MREG_CLASS_GP) ? PPC_GP_REGS : PPC_FP_REGS;
        *out_len  = (rc == MREG_CLASS_GP) ? NUM_PPC_GP_REGS : NUM_PPC_FP_REGS;
    } else if (arch == PIR_ARCH_PPC64) {
        *out_pool = (rc == MREG_CLASS_GP) ? PPC_GP_REGS : PPC64_FP_REGS;
        *out_len  = (rc == MREG_CLASS_GP) ? NUM_PPC_GP_REGS : NUM_PPC64_FP_REGS;
    } else if (arch == PIR_ARCH_AVR) {
        *out_pool = (rc == MREG_CLASS_GP) ? AVR_GP_REGS : NULL;
        *out_len  = (rc == MREG_CLASS_GP) ? NUM_AVR_GP_REGS : 0u;
    } else if (arch == PIR_ARCH_MSP430) {
        *out_pool = (rc == MREG_CLASS_GP) ? MSP_GP_REGS : NULL;
        *out_len  = (rc == MREG_CLASS_GP) ? NUM_MSP_GP_REGS : 0u;
    } else if (arch == PIR_ARCH_THUMB1) {
        *out_pool = (rc == MREG_CLASS_GP) ? T1_GP_REGS : NULL;
        *out_len  = (rc == MREG_CLASS_GP) ? NUM_T1_GP_REGS : 0u;
    } else if (arch == PIR_ARCH_XTENSA) {
        *out_pool = (rc == MREG_CLASS_GP) ? XT_GP_REGS : NULL;
        *out_len  = (rc == MREG_CLASS_GP) ? NUM_XT_GP_REGS : 0u;
    } else if (arch == PIR_ARCH_THUMB2 || arch == PIR_ARCH_ARM32) {
        *out_pool = (rc == MREG_CLASS_GP) ? T2_GP_REGS : T2_FP_REGS;
        *out_len  = (rc == MREG_CLASS_GP) ? NUM_T2_GP_REGS : NUM_T2_FP_REGS;
    } else {
        *out_pool = (rc == MREG_CLASS_GP) ? A64_GP_REGS : A64_FP_REGS;
        *out_len  = (rc == MREG_CLASS_GP) ? NUM_A64_GP_REGS : NUM_A64_FP_REGS;
    }
}

static bool is_allocatable_preg(const PirTargetSpec *target, MRegClass rc, MPReg p) {
    const MPReg *pool = NULL;
    uint32_t len = 0u;
    get_reg_pool(target, rc, &pool, &len);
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
    MPReg      assigned;
    bool       spilled;
} LiveInterval;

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

static void iv_trim_start(LiveInterval *iv, uint32_t pos) {
    /* Def at pos: trim any range [s, e) with s < pos < e to [pos, e).
     * If no range covers pos, add [pos, pos + 1). */
    for (uint32_t i = 0u; i < iv->len; ++i) {
        if (iv->ranges[i].start <= pos && pos < iv->ranges[i].end) {
            iv->ranges[i].start = pos;
            return;
        }
    }
    iv_add_range(iv, pos, pos + 1u);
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

/* =========================================================================
 * Bitset Helpers for Liveness Analysis
 * ========================================================================= */

static void bs_set(uint64_t *bs, uint32_t bit) {
    bs[bit >> 6u] |= ((uint64_t)1u << (bit & 63u));
}

static bool bs_test(const uint64_t *bs, uint32_t bit) {
    return (bs[bit >> 6u] & ((uint64_t)1u << (bit & 63u))) != 0u;
}

/* =========================================================================
 * Liveness & Interval Construction
 * ========================================================================= */

static void compute_intervals(const MFunc *mf, LiveInterval *v_ivs,
                              LiveInterval *fixed_ivs, LiveInterval *call_iv) {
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

    /* 1. Assign dense even instruction positions across blocks. */
    uint32_t cur_pos = 2u;
    for (uint32_t b = 0u; b < nb; ++b) {
        blk_start[b] = cur_pos;
        cur_pos += mf->blocks.data[b].insts.len * 2u;
        if (mf->blocks.data[b].insts.len == 0u) cur_pos += 2u;
        blk_end[b] = cur_pos;
    }

    /* 2. Compute per-block use/def sets. */
    for (uint32_t b = 0u; b < nb; ++b) {
        uint64_t *use_s = &b_use[(size_t)b * words];
        uint64_t *def_s = &b_def[(size_t)b * words];
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const MInst *ins = &blk->insts.data[j];
            if (ins->op == MI_PCOPY) {
                const MPCopyBundle *pc = &mf->pcopies.data[ins->aux_id];
                for (uint32_t k = 0u; k < pc->count; ++k) {
                    if (!pc->entries[k].src_is_imm) {
                        MVReg sv = pc->entries[k].src;
                        if (sv < nv && !bs_test(def_s, sv)) bs_set(use_s, sv);
                    }
                }
                for (uint32_t k = 0u; k < pc->count; ++k) {
                    MVReg dv = pc->entries[k].dst;
                    if (dv < nv) bs_set(def_s, dv);
                }
                continue;
            }
            /* Uses first */
            for (uint8_t k = 0u; k < ins->op_count; ++k) {
                if (ins->ops[k].kind == MOP_VREG && ins->ops[k].is_use) {
                    MVReg v = ins->ops[k].u.vreg;
                    if (v < nv && !bs_test(def_s, v)) bs_set(use_s, v);
                }
            }
            /* Defs second */
            for (uint8_t k = 0u; k < ins->op_count; ++k) {
                if (ins->ops[k].kind == MOP_VREG && ins->ops[k].is_def) {
                    MVReg v = ins->ops[k].u.vreg;
                    if (v < nv) bs_set(def_s, v);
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

        for (uint32_t v = 0u; v < nv; ++v) {
            if (bs_test(out_s, v)) {
                iv_add_range(&v_ivs[v], bs, be);
            }
        }

        /* Track intra-block live physical registers backward so fixed preg ranges span
         * continuously from def to use with zero holes. */
        uint64_t preg_live = 0u;
        uint32_t preg_use_end[64];
        memset(preg_use_end, 0, sizeof(preg_use_end));

        for (uint32_t j = blk->insts.len; j-- > 0u; ) {
            const MInst *ins = &blk->insts.data[j];
            uint32_t pos = bs + j * 2u;

            if (ins->op == MI_PCOPY) {
                const MPCopyBundle *pc = &mf->pcopies.data[ins->aux_id];
                /* Defs at pos */
                for (uint32_t k = 0u; k < pc->count; ++k) {
                    MVReg dv = pc->entries[k].dst;
                    if (dv < nv) iv_trim_start(&v_ivs[dv], pos);
                }
                /* Uses up to pos */
                for (uint32_t k = 0u; k < pc->count; ++k) {
                    if (!pc->entries[k].src_is_imm) {
                        MVReg sv = pc->entries[k].src;
                        if (sv < nv) iv_add_range(&v_ivs[sv], bs, pos > bs ? pos : pos + 1u);
                    }
                }
                continue;
            }

            /* Call clobbers: target-specific caller-saved GP & FP registers at [pos, pos+1). */
            if (ins->is_call) {
                iv_add_range(call_iv, pos, pos + 1u);
                if (mf->target->arch == PIR_ARCH_X86_64) {
                    static const MPReg X64_SYSV_CLOB_GP[] = {
                        X64_RAX, X64_RCX, X64_RDX, X64_RSI, X64_RDI,
                        X64_R8,  X64_R9,  X64_R10, X64_R11
                    };
                    static const MPReg X64_WIN_CLOB_GP[] = {
                        X64_RAX, X64_RCX, X64_RDX,
                        X64_R8,  X64_R9,  X64_R10, X64_R11
                    };
                    bool is_win = (mf->target->os == PIR_OS_WINDOWS);
                    const MPReg *clob_gp = is_win ? X64_WIN_CLOB_GP : X64_SYSV_CLOB_GP;
                    uint32_t clob_gp_n   = is_win ? 7u : 9u;
                    for (uint32_t ci = 0u; ci < clob_gp_n; ++ci) {
                        MPReg p = clob_gp[ci];
                        if ((preg_live & (UINT64_C(1) << p)) != 0u) {
                            uint32_t end_p = preg_use_end[p] > pos ? preg_use_end[p] : (pos + 1u);
                            iv_add_range(&fixed_ivs[p], pos, end_p);
                            preg_live &= ~(UINT64_C(1) << p);
                        } else {
                            iv_add_range(&fixed_ivs[p], pos, pos + 1u);
                        }
                    }
                    uint32_t clob_xmm_n = is_win ? 6u : 16u;
                    for (uint32_t r = 0u; r < clob_xmm_n; ++r) {
                        MPReg p = X64_XMM(r);
                        if ((preg_live & (UINT64_C(1) << p)) != 0u) {
                            uint32_t end_p = preg_use_end[p] > pos ? preg_use_end[p] : (pos + 1u);
                            iv_add_range(&fixed_ivs[p], pos, end_p);
                            preg_live &= ~(UINT64_C(1) << p);
                        } else {
                            iv_add_range(&fixed_ivs[p], pos, pos + 1u);
                        }
                    }
                } else if (mf->target->arch == PIR_ARCH_I386) {
                    static const MPReg I386_CALL_CLOB_GP[] = { X64_RAX, X64_RCX, X64_RDX };
                    for (uint32_t ci = 0u; ci < 3u; ++ci) {
                        MPReg p = I386_CALL_CLOB_GP[ci];
                        if ((preg_live & (UINT64_C(1) << p)) != 0u) {
                            uint32_t end_p = preg_use_end[p] > pos ? preg_use_end[p] : (pos + 1u);
                            iv_add_range(&fixed_ivs[p], pos, end_p);
                            preg_live &= ~(UINT64_C(1) << p);
                        } else {
                            iv_add_range(&fixed_ivs[p], pos, pos + 1u);
                        }
                    }
                    for (uint32_t r = 0u; r < 8u; ++r) {
                        MPReg p = X64_XMM(r);
                        if ((preg_live & (UINT64_C(1) << p)) != 0u) {
                            uint32_t end_p = preg_use_end[p] > pos ? preg_use_end[p] : (pos + 1u);
                            iv_add_range(&fixed_ivs[p], pos, end_p);
                            preg_live &= ~(UINT64_C(1) << p);
                        } else {
                            iv_add_range(&fixed_ivs[p], pos, pos + 1u);
                        }
                    }
                } else if (mf->target->arch == PIR_ARCH_RV32 || mf->target->arch == PIR_ARCH_RV64 ||
                           mf->target->arch == PIR_ARCH_LOONGARCH64) {
                    static const MPReg RV32_CALL_CLOB_GP[] = {
                        RV32_RA, RV32_T0, RV32_T1, RV32_T2,
                        RV32_A0, RV32_A1, RV32_A2, RV32_A3,
                        RV32_A4, RV32_A5, RV32_A6, RV32_A7,
                        RV32_T3, RV32_T4, RV32_T5, RV32_T6
                    };
                    for (uint32_t ci = 0u; ci < sizeof(RV32_CALL_CLOB_GP) / sizeof(RV32_CALL_CLOB_GP[0]); ++ci) {
                        MPReg p = RV32_CALL_CLOB_GP[ci];
                        if ((preg_live & (UINT64_C(1) << p)) != 0u) {
                            uint32_t end_p = preg_use_end[p] > pos ? preg_use_end[p] : (pos + 1u);
                            iv_add_range(&fixed_ivs[p], pos, end_p);
                            preg_live &= ~(UINT64_C(1) << p);
                        } else {
                            iv_add_range(&fixed_ivs[p], pos, pos + 1u);
                        }
                    }
                    static const MPReg RV32_CALL_CLOB_FP[] = {
                        RV32_FP(0),  RV32_FP(1),  RV32_FP(2),  RV32_FP(3),
                        RV32_FP(4),  RV32_FP(5),  RV32_FP(6),  RV32_FP(7),
                        RV32_FP(10), RV32_FP(11), RV32_FP(12), RV32_FP(13),
                        RV32_FP(14), RV32_FP(15), RV32_FP(16), RV32_FP(17),
                        RV32_FP(28), RV32_FP(29), RV32_FP(30), RV32_FP(31)
                    };
                    for (uint32_t ci = 0u; ci < sizeof(RV32_CALL_CLOB_FP) / sizeof(RV32_CALL_CLOB_FP[0]); ++ci) {
                        MPReg p = RV32_CALL_CLOB_FP[ci];
                        if ((preg_live & (UINT64_C(1) << p)) != 0u) {
                            uint32_t end_p = preg_use_end[p] > pos ? preg_use_end[p] : (pos + 1u);
                            iv_add_range(&fixed_ivs[p], pos, end_p);
                            preg_live &= ~(UINT64_C(1) << p);
                        } else {
                            iv_add_range(&fixed_ivs[p], pos, pos + 1u);
                        }
                    }
                } else if (mf->target->arch == PIR_ARCH_PPC32 || mf->target->arch == PIR_ARCH_PPC64) {
                    static const MPReg PPC_CALL_CLOB_GP[] = {
                        PPC_R0, PPC_R3, PPC_R4, PPC_R5, PPC_R6, PPC_R7,
                        PPC_R8, PPC_R9, PPC_R10, PPC_R11, PPC_R12
                    };
                    for (uint32_t ci = 0u; ci < sizeof(PPC_CALL_CLOB_GP) / sizeof(PPC_CALL_CLOB_GP[0]); ++ci) {
                        MPReg p = PPC_CALL_CLOB_GP[ci];
                        if ((preg_live & (UINT64_C(1) << p)) != 0u) {
                            uint32_t end_p = preg_use_end[p] > pos ? preg_use_end[p] : (pos + 1u);
                            iv_add_range(&fixed_ivs[p], pos, end_p);
                            preg_live &= ~(UINT64_C(1) << p);
                        } else {
                            iv_add_range(&fixed_ivs[p], pos, pos + 1u);
                        }
                    }
                    static const MPReg PPC_CALL_CLOB_FP[] = {
                        PPC_FP(0),  PPC_FP(1),  PPC_FP(2),  PPC_FP(3),  PPC_FP(4),
                        PPC_FP(5),  PPC_FP(6),  PPC_FP(7),  PPC_FP(8),  PPC_FP(9),
                        PPC_FP(10), PPC_FP(11), PPC_FP(12), PPC_FP(13)
                    };
                    for (uint32_t ci = 0u; ci < sizeof(PPC_CALL_CLOB_FP) / sizeof(PPC_CALL_CLOB_FP[0]); ++ci) {
                        MPReg p = PPC_CALL_CLOB_FP[ci];
                        if ((preg_live & (UINT64_C(1) << p)) != 0u) {
                            uint32_t end_p = preg_use_end[p] > pos ? preg_use_end[p] : (pos + 1u);
                            iv_add_range(&fixed_ivs[p], pos, end_p);
                            preg_live &= ~(UINT64_C(1) << p);
                        } else {
                            iv_add_range(&fixed_ivs[p], pos, pos + 1u);
                        }
                    }
                } else if (mf->target->arch == PIR_ARCH_AVR) {
                    static const MPReg AVR_CALL_CLOB_GP[] = {
                        AVR_R0R1, AVR_R18R19, AVR_R20R21, AVR_R22R23, AVR_R24R25,
                        AVR_X, AVR_Z
                    };
                    for (uint32_t ci = 0u; ci < sizeof(AVR_CALL_CLOB_GP) / sizeof(AVR_CALL_CLOB_GP[0]); ++ci) {
                        MPReg p = AVR_CALL_CLOB_GP[ci];
                        if ((preg_live & (UINT64_C(1) << p)) != 0u) {
                            uint32_t end_p = preg_use_end[p] > pos ? preg_use_end[p] : (pos + 1u);
                            iv_add_range(&fixed_ivs[p], pos, end_p);
                            preg_live &= ~(UINT64_C(1) << p);
                        } else {
                            iv_add_range(&fixed_ivs[p], pos, pos + 1u);
                        }
                    }
                } else if (mf->target->arch == PIR_ARCH_MSP430) {
                    static const MPReg MSP_CALL_CLOB_GP[] = {
                        MSP_R11, MSP_R12, MSP_R13, MSP_R14, MSP_R15
                    };
                    for (uint32_t ci = 0u; ci < sizeof(MSP_CALL_CLOB_GP) / sizeof(MSP_CALL_CLOB_GP[0]); ++ci) {
                        MPReg p = MSP_CALL_CLOB_GP[ci];
                        if ((preg_live & (UINT64_C(1) << p)) != 0u) {
                            uint32_t end_p = preg_use_end[p] > pos ? preg_use_end[p] : (pos + 1u);
                            iv_add_range(&fixed_ivs[p], pos, end_p);
                            preg_live &= ~(UINT64_C(1) << p);
                        } else {
                            iv_add_range(&fixed_ivs[p], pos, pos + 1u);
                        }
                    }
                } else if (mf->target->arch == PIR_ARCH_M68K) {
                    static const MPReg M68K_CALL_CLOB[] = {
                        M68K_D0, M68K_D1, M68K_A0, M68K_A1, M68K_FP(0), M68K_FP(1)
                    };
                    for (uint32_t ci = 0u; ci < sizeof(M68K_CALL_CLOB) / sizeof(M68K_CALL_CLOB[0]); ++ci) {
                        MPReg p = M68K_CALL_CLOB[ci];
                        if ((preg_live & (UINT64_C(1) << p)) != 0u) {
                            uint32_t end_p = preg_use_end[p] > pos ? preg_use_end[p] : (pos + 1u);
                            iv_add_range(&fixed_ivs[p], pos, end_p);
                            preg_live &= ~(UINT64_C(1) << p);
                        } else {
                            iv_add_range(&fixed_ivs[p], pos, pos + 1u);
                        }
                    }
                } else if (mf->target->arch == PIR_ARCH_SPARC32 || mf->target->arch == PIR_ARCH_SPARC64) {
                    static const MPReg SPARC_CALL_CLOB_GP[] = {
                        SPARC_G1, SPARC_G2, SPARC_G3, SPARC_G4,
                        SPARC_O(0), SPARC_O(1), SPARC_O(2), SPARC_O(3), SPARC_O(4), SPARC_O(5), SPARC_O7
                    };
                    for (uint32_t ci = 0u; ci < sizeof(SPARC_CALL_CLOB_GP) / sizeof(SPARC_CALL_CLOB_GP[0]); ++ci) {
                        MPReg p = SPARC_CALL_CLOB_GP[ci];
                        if ((preg_live & (UINT64_C(1) << p)) != 0u) {
                            uint32_t end_p = preg_use_end[p] > pos ? preg_use_end[p] : (pos + 1u);
                            iv_add_range(&fixed_ivs[p], pos, end_p);
                            preg_live &= ~(UINT64_C(1) << p);
                        } else {
                            iv_add_range(&fixed_ivs[p], pos, pos + 1u);
                        }
                    }
                    for (uint32_t r = 0u; r < 32u; r += 2u) {
                        MPReg p = SPARC_F(r);
                        if ((preg_live & (UINT64_C(1) << p)) != 0u) {
                            uint32_t end_p = preg_use_end[p] > pos ? preg_use_end[p] : (pos + 1u);
                            iv_add_range(&fixed_ivs[p], pos, end_p);
                            preg_live &= ~(UINT64_C(1) << p);
                        } else {
                            iv_add_range(&fixed_ivs[p], pos, pos + 1u);
                        }
                    }
                } else if (mf->target->arch == PIR_ARCH_MIPS32 || mf->target->arch == PIR_ARCH_MIPS64) {
                    static const MPReg MIPS_CALL_CLOB_GP[] = {
                        MIPS_AT, MIPS_V0, MIPS_V1,
                        MIPS_A0, MIPS_A1, MIPS_A2, MIPS_A3,
                        MIPS_T0, MIPS_T1, MIPS_T2, MIPS_T3, MIPS_T4, MIPS_T5,
                        MIPS_SCRATCH_GP0, MIPS_SCRATCH_GP1, MIPS_T8, MIPS_T9, MIPS_RA
                    };
                    for (uint32_t ci = 0u; ci < sizeof(MIPS_CALL_CLOB_GP) / sizeof(MIPS_CALL_CLOB_GP[0]); ++ci) {
                        MPReg p = MIPS_CALL_CLOB_GP[ci];
                        if ((preg_live & (UINT64_C(1) << p)) != 0u) {
                            uint32_t end_p = preg_use_end[p] > pos ? preg_use_end[p] : (pos + 1u);
                            iv_add_range(&fixed_ivs[p], pos, end_p);
                            preg_live &= ~(UINT64_C(1) << p);
                        } else {
                            iv_add_range(&fixed_ivs[p], pos, pos + 1u);
                        }
                    }
                    if (mf->target->arch == PIR_ARCH_MIPS32) {
                        static const MPReg MIPS32_CALL_CLOB_FP[] = {
                            MIPS_FP(0),  MIPS_FP(2),  MIPS_FP(4),  MIPS_FP(6),
                            MIPS_FP(8),  MIPS_FP(10), MIPS_FP(12), MIPS_FP(14),
                            MIPS_FP(16), MIPS_FP(18)
                        };
                        for (uint32_t ci = 0u; ci < sizeof(MIPS32_CALL_CLOB_FP) / sizeof(MIPS32_CALL_CLOB_FP[0]); ++ci) {
                            MPReg p = MIPS32_CALL_CLOB_FP[ci];
                            if ((preg_live & (UINT64_C(1) << p)) != 0u) {
                                uint32_t end_p = preg_use_end[p] > pos ? preg_use_end[p] : (pos + 1u);
                                iv_add_range(&fixed_ivs[p], pos, end_p);
                                preg_live &= ~(UINT64_C(1) << p);
                            } else {
                                iv_add_range(&fixed_ivs[p], pos, pos + 1u);
                            }
                        }
                    } else {
                        for (uint32_t r = 0u; r < 24u; ++r) {
                            MPReg p = MIPS_FP(r);
                            if ((preg_live & (UINT64_C(1) << p)) != 0u) {
                                uint32_t end_p = preg_use_end[p] > pos ? preg_use_end[p] : (pos + 1u);
                                iv_add_range(&fixed_ivs[p], pos, end_p);
                                preg_live &= ~(UINT64_C(1) << p);
                            } else {
                                iv_add_range(&fixed_ivs[p], pos, pos + 1u);
                            }
                        }
                    }
                } else if (mf->target->arch == PIR_ARCH_S390X) {
                    static const MPReg S390_CALL_CLOB_GP[] = {
                        S390_R0, S390_R1, S390_R2, S390_R3, S390_R4, S390_R5, S390_LR
                    };
                    for (uint32_t ci = 0u; ci < sizeof(S390_CALL_CLOB_GP) / sizeof(S390_CALL_CLOB_GP[0]); ++ci) {
                        MPReg p = S390_CALL_CLOB_GP[ci];
                        if ((preg_live & (UINT64_C(1) << p)) != 0u) {
                            uint32_t end_p = preg_use_end[p] > pos ? preg_use_end[p] : (pos + 1u);
                            iv_add_range(&fixed_ivs[p], pos, end_p);
                            preg_live &= ~(UINT64_C(1) << p);
                        } else {
                            iv_add_range(&fixed_ivs[p], pos, pos + 1u);
                        }
                    }
                    for (uint32_t r = 0u; r <= 7u; ++r) {
                        MPReg p = S390_FP(r);
                        if ((preg_live & (UINT64_C(1) << p)) != 0u) {
                            uint32_t end_p = preg_use_end[p] > pos ? preg_use_end[p] : (pos + 1u);
                            iv_add_range(&fixed_ivs[p], pos, end_p);
                            preg_live &= ~(UINT64_C(1) << p);
                        } else {
                            iv_add_range(&fixed_ivs[p], pos, pos + 1u);
                        }
                    }
                } else if (mf->target->arch == PIR_ARCH_XTENSA) {
                    static const MPReg XT_CALL_CLOB_GP[] = {
                        XT_RA, XT_A2, XT_A3, XT_A4, XT_A5, XT_A6, XT_A7,
                        XT_ASM_TMP, XT_SCRATCH_GP0, XT_SCRATCH_GP1, XT_SCRATCH_GP2
                    };
                    for (uint32_t ci = 0u; ci < sizeof(XT_CALL_CLOB_GP) / sizeof(XT_CALL_CLOB_GP[0]); ++ci) {
                        MPReg p = XT_CALL_CLOB_GP[ci];
                        if ((preg_live & (UINT64_C(1) << p)) != 0u) {
                            uint32_t end_p = preg_use_end[p] > pos ? preg_use_end[p] : (pos + 1u);
                            iv_add_range(&fixed_ivs[p], pos, end_p);
                            preg_live &= ~(UINT64_C(1) << p);
                        } else {
                            iv_add_range(&fixed_ivs[p], pos, pos + 1u);
                        }
                    }
                } else if (mf->target->arch == PIR_ARCH_THUMB2 ||
                           mf->target->arch == PIR_ARCH_THUMB1 ||
                           mf->target->arch == PIR_ARCH_ARM32) {
                    static const MPReg T2_CALL_CLOB_GP[] = {
                        T2_R0, T2_R1, T2_R2, T2_R3, T2_R12
                    };
                    for (uint32_t ci = 0u; ci < sizeof(T2_CALL_CLOB_GP) / sizeof(T2_CALL_CLOB_GP[0]); ++ci) {
                        MPReg p = T2_CALL_CLOB_GP[ci];
                        if ((preg_live & (UINT64_C(1) << p)) != 0u) {
                            uint32_t end_p = preg_use_end[p] > pos ? preg_use_end[p] : (pos + 1u);
                            iv_add_range(&fixed_ivs[p], pos, end_p);
                            preg_live &= ~(UINT64_C(1) << p);
                        } else {
                            iv_add_range(&fixed_ivs[p], pos, pos + 1u);
                        }
                    }
                    for (uint32_t r = 0u; r <= 7u; ++r) {
                        MPReg p = T2_D(r);
                        if ((preg_live & (UINT64_C(1) << p)) != 0u) {
                            uint32_t end_p = preg_use_end[p] > pos ? preg_use_end[p] : (pos + 1u);
                            iv_add_range(&fixed_ivs[p], pos, end_p);
                            preg_live &= ~(UINT64_C(1) << p);
                        } else {
                            iv_add_range(&fixed_ivs[p], pos, pos + 1u);
                        }
                    }
                } else {
                    for (uint32_t r = 0u; r <= 15u; ++r) {
                        MPReg p = A64_GP(r);
                        if ((preg_live & (UINT64_C(1) << p)) != 0u) {
                            uint32_t end_p = preg_use_end[p] > pos ? preg_use_end[p] : (pos + 1u);
                            iv_add_range(&fixed_ivs[p], pos, end_p);
                            preg_live &= ~(UINT64_C(1) << p);
                        } else {
                            iv_add_range(&fixed_ivs[p], pos, pos + 1u);
                        }
                    }
                    for (uint32_t r = 0u; r <= 7u; ++r) {
                        MPReg p = A64_FP(r);
                        if ((preg_live & (UINT64_C(1) << p)) != 0u) {
                            uint32_t end_p = preg_use_end[p] > pos ? preg_use_end[p] : (pos + 1u);
                            iv_add_range(&fixed_ivs[p], pos, end_p);
                            preg_live &= ~(UINT64_C(1) << p);
                        } else {
                            iv_add_range(&fixed_ivs[p], pos, pos + 1u);
                        }
                    }
                    for (uint32_t r = 16u; r <= 31u; ++r) {
                        MPReg p = A64_FP(r);
                        if ((preg_live & (UINT64_C(1) << p)) != 0u) {
                            uint32_t end_p = preg_use_end[p] > pos ? preg_use_end[p] : (pos + 1u);
                            iv_add_range(&fixed_ivs[p], pos, end_p);
                            preg_live &= ~(UINT64_C(1) << p);
                        } else {
                            iv_add_range(&fixed_ivs[p], pos, pos + 1u);
                        }
                    }
                }
            }

            /* Defs (and explicit fixed preg defs) */
            for (uint8_t k = 0u; k < ins->op_count; ++k) {
                if (ins->ops[k].kind == MOP_VREG && ins->ops[k].is_def) {
                    MVReg v = ins->ops[k].u.vreg;
                    if (v < nv) {
                        uint32_t def_pos = ins->ops[k].is_early_clobber ? (pos - 1u) : pos;
                        iv_trim_start(&v_ivs[v], def_pos);
                        if (ins->ops[k].is_early_clobber) {
                            /* Cover both [pos-1, pos) and [pos, pos+1) so even a dead
                             * early-clobber def at j==0 (pos==bs) conflicts with uses [bs, bs+1). */
                            iv_add_range(&v_ivs[v], def_pos, pos + 1u);
                        }
                    }
                } else if (ins->ops[k].kind == MOP_PREG && ins->ops[k].is_def) {
                    MPReg p = ins->ops[k].u.preg;
                    if (p < 64u) {
                        if ((preg_live & (UINT64_C(1) << p)) != 0u) {
                            uint32_t end_p = preg_use_end[p] > pos ? preg_use_end[p] : (pos + 1u);
                            iv_add_range(&fixed_ivs[p], pos, end_p);
                            preg_live &= ~(UINT64_C(1) << p);
                        } else {
                            iv_add_range(&fixed_ivs[p], pos, pos + 1u);
                        }
                    }
                }
            }

            /* Uses (and explicit fixed preg uses) */
            for (uint8_t k = 0u; k < ins->op_count; ++k) {
                if (ins->ops[k].kind == MOP_VREG && ins->ops[k].is_use) {
                    MVReg v = ins->ops[k].u.vreg;
                    if (v < nv) {
                        /* For single-instruction defuse or normal use, live from block start to pos.
                         * If pos == bs (first inst of block), add [bs, bs+1) so interval is non-empty! */
                        uint32_t end_p = (pos > bs) ? pos : (pos + 1u);
                        iv_add_range(&v_ivs[v], bs, end_p);
                    }
                } else if (ins->ops[k].kind == MOP_PREG && ins->ops[k].is_use) {
                    MPReg p = ins->ops[k].u.preg;
                    if (p < 64u) {
                        iv_add_range(&fixed_ivs[p], pos - 1u, pos);
                        if ((preg_live & (UINT64_C(1) << p)) == 0u) {
                            preg_live |= (UINT64_C(1) << p);
                            preg_use_end[p] = pos;
                        }
                    }
                }
            }
        }

        /* Any preg live into the top of this block (e.g. ABI args at entry) spans [bs, use_end). */
        if (preg_live != 0u) {
            for (uint32_t p = 0u; p < 64u; ++p) {
                if ((preg_live & (UINT64_C(1) << p)) != 0u) {
                    uint32_t end_p = preg_use_end[p] > bs ? preg_use_end[p] : (bs + 1u);
                    iv_add_range(&fixed_ivs[p], bs, end_p);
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
            }
        }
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

static void run_linear_scan_class(MFunc *mf, MRegClass rc, LiveInterval *v_ivs,
                                  const LiveInterval *fixed_ivs, const LiveInterval *call_iv) {
    PirArch arch = mf->target->arch;
    const MPReg *pool = NULL;
    uint32_t pool_len = 0u;
    get_reg_pool(mf->target, rc, &pool, &pool_len);
    if (pool_len == 0u) return;
    uint32_t nv = mf->vregs.len;

    uint32_t *order = (uint32_t *)malloc(((size_t)nv + 1u) * sizeof(uint32_t));
    uint32_t *active = (uint32_t *)malloc(((size_t)nv + 1u) * sizeof(uint32_t));
    uint32_t *inactive = (uint32_t *)malloc(((size_t)nv + 1u) * sizeof(uint32_t));
    if (!order || !active || !inactive) abort();

    uint32_t norder = 0u;
    for (uint32_t v = 0u; v < nv; ++v) {
        if (mf->vregs.data[v].rclass != rc) continue;
        if (mf->vregs.data[v].fixed_preg != MREG_NONE) {
            v_ivs[v].assigned = mf->vregs.data[v].fixed_preg;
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
        bool is_128_vec = (rc == MREG_CLASS_FP && cur->byte_size == 16u);
        uint32_t call_inter = is_128_vec ? iv_next_intersect(cur, call_iv) : UINT32_MAX;

        for (uint32_t pi = 0u; pi < pool_len; ++pi) {
            MPReg p = pool[pi];
            uint32_t inter = iv_next_intersect(cur, &fixed_ivs[p]);
            if (inter < free_until[p]) free_until[p] = inter;
            /* On AAPCS64, d8..d15 only preserve low 64 bits across calls!
             * 128-bit NEON vectors CANNOT survive calls in v8..v15. */
            if (is_128_vec && arch == PIR_ARCH_ARM64 && is_callee_saved_fp(mf->target, p) && call_inter < free_until[p]) {
                free_until[p] = call_inter;
            }
        }

        /* 4. Try hint register first, then first free register in pool order (caller-saved first). */
        MPReg chosen = MREG_NONE;
        MPReg hint = mf->vregs.data[cur_v].hint_preg;
        if (hint != MREG_NONE && is_allocatable_preg(mf->target, rc, hint) && free_until[hint] >= cur_e) {
            chosen = hint;
        }
        if (chosen == MREG_NONE) {
            for (uint32_t pi = 0u; pi < pool_len; ++pi) {
                MPReg p = pool[pi];
                if (free_until[p] >= cur_e) {
                    chosen = p;
                    break;
                }
            }
        }

        if (chosen != MREG_NONE) {
            cur->assigned = chosen;
            active[nactive++] = cur_v;
            continue;
        }

        /* 5. No register free for full interval: try evicting the furthest-ending active
         *    interval whose register has no fixed/inactive conflict with cur. */
        uint32_t evict_idx = UINT32_MAX;
        uint32_t max_end   = cur_e;
        for (uint32_t i = 0u; i < nactive; ++i) {
            uint32_t av = active[i];
            MPReg p = v_ivs[av].assigned;
            if (p >= 64u) continue;
            uint32_t av_end = iv_end(&v_ivs[av]);
            if (av_end <= max_end) continue;
            /* Verify p has no fixed/inactive conflict with cur */
            if (iv_next_intersect(cur, &fixed_ivs[p]) < cur_e) continue;
            if (is_128_vec && arch == PIR_ARCH_ARM64 && is_callee_saved_fp(mf->target, p) && call_inter < cur_e) continue;
            bool clash = false;
            for (uint32_t k = 0u; k < ninactive; ++k) {
                if (v_ivs[inactive[k]].assigned == p &&
                    iv_next_intersect(cur, &v_ivs[inactive[k]]) < cur_e) {
                    clash = true;
                    break;
                }
            }
            if (!clash) {
                max_end   = av_end;
                evict_idx = i;
            }
        }

        if (evict_idx != UINT32_MAX) {
            uint32_t ev = active[evict_idx];
            MPReg p = v_ivs[ev].assigned;
            v_ivs[ev].assigned = MREG_NONE;
            v_ivs[ev].spilled  = true;
            cur->assigned = p;
            active[evict_idx] = cur_v;
        } else {
            cur->assigned = MREG_NONE;
            cur->spilled  = true;
        }
    }

    free(order);
    free(active);
    free(inactive);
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

static PCLoc vreg_to_pcloc(const MFunc *mf, MVReg v) {
    const MVRegInfo *vi = &mf->vregs.data[v];
    PCLoc loc;
    memset(&loc, 0, sizeof(loc));
    loc.rclass    = vi->rclass;
    loc.byte_size = vi->byte_size;
    if (vi->assigned_preg != MREG_NONE) {
        loc.kind = PC_LOC_REG;
        loc.preg = vi->assigned_preg;
    } else {
        loc.kind    = PC_LOC_SLOT;
        loc.slot_id = (uint32_t)vi->spill_slot;
    }
    return loc;
}

static void emit_mov_imm64(PirArch arch, MInstVec *out, MPReg dst, uint64_t val, uint8_t width, uint32_t loc) {
    if (arch == PIR_ARCH_X86_64) {
        MInst m = minst_make(MI_X64_MOV_RI, width <= 4u ? 4u : 8u, loc);
        m.op_count = 2u;
        m.ops[0]   = mop_preg_def(dst);
        m.ops[1]   = mop_imm((int64_t)(width <= 4u ? (val & 0xFFFFFFFFu) : val));
        PIR_VEC_PUSH(out, m);
        return;
    }
    if (arch == PIR_ARCH_I386) {
        MInst m = minst_make(MI_X64_MOV_RI, 4u, loc);
        m.op_count = 2u;
        m.ops[0]   = mop_preg_def(dst);
        m.ops[1]   = mop_imm((int64_t)(uint32_t)(val & 0xFFFFFFFFu));
        PIR_VEC_PUSH(out, m);
        return;
    }
    if (arch == PIR_ARCH_RV64 || arch == PIR_ARCH_LOONGARCH64 || arch == PIR_ARCH_MIPS64) {
        MInst m = minst_make(MI_RV32_LI, 8u, loc);
        m.op_count = 2u;
        m.ops[0]   = mop_preg_def(dst);
        m.ops[1]   = mop_imm((int64_t)((width <= 4u) ? (uint64_t)(int64_t)(int32_t)(uint32_t)val : val));
        PIR_VEC_PUSH(out, m);
        return;
    }
    if (arch == PIR_ARCH_PPC64) {
        MInst m = minst_make(MI_PPC_LI, 8u, loc);
        m.op_count = 2u;
        m.ops[0]   = mop_preg_def(dst);
        m.ops[1]   = mop_imm((int64_t)((width <= 4u) ? (uint64_t)(int64_t)(int32_t)(uint32_t)val : val));
        PIR_VEC_PUSH(out, m);
        return;
    }
    if (arch == PIR_ARCH_SPARC64 || arch == PIR_ARCH_S390X) {
        MInst m = minst_make(MI_T2_LI, 8u, loc);
        m.op_count = 2u;
        m.ops[0]   = mop_preg_def(dst);
        m.ops[1]   = mop_imm((int64_t)((width <= 4u) ? (uint64_t)(int64_t)(int32_t)(uint32_t)val : val));
        PIR_VEC_PUSH(out, m);
        return;
    }
    if (arch == PIR_ARCH_RV32 || arch == PIR_ARCH_PPC32 ||
        arch == PIR_ARCH_THUMB2 || arch == PIR_ARCH_THUMB1 || arch == PIR_ARCH_ARM32 ||
        arch == PIR_ARCH_M68K || arch == PIR_ARCH_SPARC32 ||
        arch == PIR_ARCH_MIPS32 || arch == PIR_ARCH_XTENSA) {
        MOpcode op = (arch == PIR_ARCH_PPC32)  ? MI_PPC_LI
                   : (arch == PIR_ARCH_THUMB2 || arch == PIR_ARCH_THUMB1 || arch == PIR_ARCH_ARM32 ||
                      arch == PIR_ARCH_M68K || arch == PIR_ARCH_SPARC32)
                     ? MI_T2_LI : MI_RV32_LI;
        MInst m = minst_make(op, 4u, loc);
        m.op_count = 2u;
        m.ops[0]   = mop_preg_def(dst);
        m.ops[1]   = mop_imm((int64_t)(int32_t)(uint32_t)(val & 0xFFFFFFFFu));
        PIR_VEC_PUSH(out, m);
        return;
    }
    if (arch == PIR_ARCH_AVR || arch == PIR_ARCH_MSP430) {
        MInst m = minst_make(MI_AVR_LI, 2u, loc);
        m.op_count = 2u;
        m.ops[0]   = mop_preg_def(dst);
        m.ops[1]   = mop_imm((int64_t)(uint16_t)(val & 0xFFFFu));
        PIR_VEC_PUSH(out, m);
        return;
    }
    if (width <= 4u) {
        val &= 0xFFFFFFFFu;
        uint16_t lo = (uint16_t)(val & 0xFFFFu);
        uint16_t hi = (uint16_t)((val >> 16u) & 0xFFFFu);
        MInst m = minst_make(MI_A64_MOVZ, 4u, loc);
        m.aux_width = 0u;
        m.op_count = 2u; m.ops[0] = mop_preg_def(dst); m.ops[1] = mop_imm(lo);
        PIR_VEC_PUSH(out, m);
        if (hi != 0u) {
            MInst k = minst_make(MI_A64_MOVK, 4u, loc);
            k.aux_width = 16u;
            k.op_count = 2u; k.ops[0] = mop_preg_defuse(dst); k.ops[1] = mop_imm(hi);
            PIR_VEC_PUSH(out, k);
        }
        return;
    }
    /* 64-bit immediate */
    uint16_t chunks[4] = {
        (uint16_t)(val & 0xFFFFu),
        (uint16_t)((val >> 16u) & 0xFFFFu),
        (uint16_t)((val >> 32u) & 0xFFFFu),
        (uint16_t)((val >> 48u) & 0xFFFFu)
    };
    uint32_t zcnt = 0u, fcnt = 0u;
    for (uint32_t i = 0u; i < 4u; ++i) {
        if (chunks[i] == 0u) zcnt++;
        if (chunks[i] == 0xFFFFu) fcnt++;
    }
    bool first = true;
    if (fcnt > zcnt) {
        for (uint32_t i = 0u; i < 4u; ++i) {
            if (chunks[i] == 0xFFFFu && !(first && i == 3u)) continue;
            if (first) {
                MInst m = minst_make(MI_A64_MOVN, 8u, loc);
                m.aux_width = (uint8_t)(i * 16u);
                m.op_count = 2u; m.ops[0] = mop_preg_def(dst); m.ops[1] = mop_imm((uint16_t)(~chunks[i]));
                PIR_VEC_PUSH(out, m);
                first = false;
            } else {
                MInst k = minst_make(MI_A64_MOVK, 8u, loc);
                k.aux_width = (uint8_t)(i * 16u);
                k.op_count = 2u; k.ops[0] = mop_preg_defuse(dst); k.ops[1] = mop_imm(chunks[i]);
                PIR_VEC_PUSH(out, k);
            }
        }
    } else {
        for (uint32_t i = 0u; i < 4u; ++i) {
            if (chunks[i] == 0u && !(first && i == 3u)) continue;
            if (first) {
                MInst m = minst_make(MI_A64_MOVZ, 8u, loc);
                m.aux_width = (uint8_t)(i * 16u);
                m.op_count = 2u; m.ops[0] = mop_preg_def(dst); m.ops[1] = mop_imm(chunks[i]);
                PIR_VEC_PUSH(out, m);
                first = false;
            } else {
                MInst k = minst_make(MI_A64_MOVK, 8u, loc);
                k.aux_width = (uint8_t)(i * 16u);
                k.op_count = 2u; k.ops[0] = mop_preg_defuse(dst); k.ops[1] = mop_imm(chunks[i]);
                PIR_VEC_PUSH(out, k);
            }
        }
    }
}

static void emit_pcloc_move(MInstVec *out, PCLoc dst, PCLoc src,
                            MPReg slot_tmp_gp, MPReg slot_tmp_fp, uint32_t loc) {
    if (pcloc_eq(dst, src)) return;
    uint8_t w = dst.byte_size;
    if (dst.kind == PC_LOC_REG && src.kind == PC_LOC_REG) {
        MInst c = minst_make(MI_COPY, w, loc);
        c.op_count = 2u;
        c.ops[0] = mop_preg_def(dst.preg);
        c.ops[1] = mop_preg_use(src.preg);
        PIR_VEC_PUSH(out, c);
    } else if (dst.kind == PC_LOC_REG && src.kind == PC_LOC_SLOT) {
        MInst ld = minst_make(MI_LOAD_SLOT, w, loc);
        ld.op_count = 2u;
        ld.ops[0] = mop_preg_def(dst.preg);
        ld.ops[1] = mop_slot(src.slot_id);
        PIR_VEC_PUSH(out, ld);
    } else if (dst.kind == PC_LOC_SLOT && src.kind == PC_LOC_REG) {
        MInst st = minst_make(MI_STORE_SLOT, w, loc);
        st.op_count = 2u;
        st.ops[0] = mop_preg_use(src.preg);
        st.ops[1] = mop_slot(dst.slot_id);
        PIR_VEC_PUSH(out, st);
    } else {
        /* Slot -> Slot via second scratch register (never clobbers cycle-breaker tmp!) */
        MPReg tmp = (dst.rclass == MREG_CLASS_GP) ? slot_tmp_gp : slot_tmp_fp;
        MInst ld = minst_make(MI_LOAD_SLOT, w, loc);
        ld.op_count = 2u; ld.ops[0] = mop_preg_def(tmp); ld.ops[1] = mop_slot(src.slot_id);
        PIR_VEC_PUSH(out, ld);
        MInst st = minst_make(MI_STORE_SLOT, w, loc);
        st.op_count = 2u; st.ops[0] = mop_preg_use(tmp); st.ops[1] = mop_slot(dst.slot_id);
        PIR_VEC_PUSH(out, st);
    }
}

typedef struct {
    PCLoc dst;
    PCLoc src;
    bool  done;
} PendingCopy;

static void lower_pcopy_bundle(const MFunc *mf, const MPCopyBundle *pc,
                               uint32_t loc, MInstVec *out) {
    if (pc->count == 0u) return;
    PirArch arch = mf->target->arch;
    MPReg cyc_gp  = (arch == PIR_ARCH_X86_64) ? X64_SCRATCH_GP1
                  : (arch == PIR_ARCH_I386)   ? I386_SCRATCH_GP0
                  : (arch == PIR_ARCH_M68K)   ? M68K_SCRATCH_GP0
                  : (arch == PIR_ARCH_SPARC32 || arch == PIR_ARCH_SPARC64) ? SPARC_SCRATCH_GP0
                  : (arch == PIR_ARCH_MIPS32 || arch == PIR_ARCH_MIPS64) ? MIPS_SCRATCH_GP0
                  : (arch == PIR_ARCH_S390X)  ? S390_SCRATCH_GP0
                  : (arch == PIR_ARCH_RV32 || arch == PIR_ARCH_RV64 || arch == PIR_ARCH_LOONGARCH64) ? RV32_SCRATCH_GP0
                  : (arch == PIR_ARCH_PPC32 || arch == PIR_ARCH_PPC64) ? PPC_SCRATCH_GP0
                  : (arch == PIR_ARCH_AVR)    ? AVR_SCRATCH_GP0
                  : (arch == PIR_ARCH_MSP430) ? MSP_SCRATCH_GP0
                  : (arch == PIR_ARCH_XTENSA) ? XT_SCRATCH_GP0
                  : (arch == PIR_ARCH_THUMB2 || arch == PIR_ARCH_THUMB1 || arch == PIR_ARCH_ARM32) ? T2_SCRATCH_GP0 : A64_SCRATCH_GP0;
    MPReg slot_gp = (arch == PIR_ARCH_X86_64) ? X64_SCRATCH_GP0
                  : (arch == PIR_ARCH_I386)   ? I386_SCRATCH_GP1
                  : (arch == PIR_ARCH_M68K)   ? M68K_SCRATCH_GP1
                  : (arch == PIR_ARCH_SPARC32 || arch == PIR_ARCH_SPARC64) ? SPARC_SCRATCH_GP1
                  : (arch == PIR_ARCH_MIPS32 || arch == PIR_ARCH_MIPS64) ? MIPS_SCRATCH_GP1
                  : (arch == PIR_ARCH_S390X)  ? S390_SCRATCH_GP1
                  : (arch == PIR_ARCH_RV32 || arch == PIR_ARCH_RV64 || arch == PIR_ARCH_LOONGARCH64) ? RV32_SCRATCH_GP2
                  : (arch == PIR_ARCH_PPC32 || arch == PIR_ARCH_PPC64) ? PPC_SCRATCH_GP1
                  : (arch == PIR_ARCH_AVR)    ? AVR_SCRATCH_GP1
                  : (arch == PIR_ARCH_MSP430) ? MSP_SCRATCH_GP1
                  : (arch == PIR_ARCH_XTENSA) ? XT_SCRATCH_GP2
                  : (arch == PIR_ARCH_THUMB2 || arch == PIR_ARCH_THUMB1 || arch == PIR_ARCH_ARM32) ? T2_SCRATCH_GP2 : A64_SCRATCH_GP2;
    MPReg cyc_fp  = (arch == PIR_ARCH_X86_64) ? X64_SCRATCH_FP2
                  : (arch == PIR_ARCH_I386)   ? I386_SCRATCH_FP2
                  : (arch == PIR_ARCH_M68K)   ? M68K_SCRATCH_FP2
                  : (arch == PIR_ARCH_SPARC32 || arch == PIR_ARCH_SPARC64) ? SPARC_SCRATCH_FP2
                  : (arch == PIR_ARCH_MIPS32) ? MIPS_SCRATCH_FP2
                  : (arch == PIR_ARCH_MIPS64) ? MIPS64_SCRATCH_FP2
                  : (arch == PIR_ARCH_S390X)  ? S390_SCRATCH_FP2
                  : (arch == PIR_ARCH_RV32 || arch == PIR_ARCH_RV64 || arch == PIR_ARCH_LOONGARCH64) ? RV32_SCRATCH_FP2
                  : (arch == PIR_ARCH_PPC32)  ? PPC_SCRATCH_FP2
                  : (arch == PIR_ARCH_PPC64)  ? PPC64_SCRATCH_FP2
                  : (arch == PIR_ARCH_THUMB2 || arch == PIR_ARCH_THUMB1 || arch == PIR_ARCH_ARM32) ? T2_SCRATCH_FP2 : A64_SCRATCH_FP2;
    MPReg slot_fp = (arch == PIR_ARCH_X86_64) ? X64_SCRATCH_FP1
                  : (arch == PIR_ARCH_I386)   ? I386_SCRATCH_FP1
                  : (arch == PIR_ARCH_M68K)   ? M68K_SCRATCH_FP1
                  : (arch == PIR_ARCH_SPARC32 || arch == PIR_ARCH_SPARC64) ? SPARC_SCRATCH_FP1
                  : (arch == PIR_ARCH_MIPS32) ? MIPS_SCRATCH_FP1
                  : (arch == PIR_ARCH_MIPS64) ? MIPS64_SCRATCH_FP1
                  : (arch == PIR_ARCH_S390X)  ? S390_SCRATCH_FP1
                  : (arch == PIR_ARCH_RV32 || arch == PIR_ARCH_RV64 || arch == PIR_ARCH_LOONGARCH64) ? RV32_SCRATCH_FP1
                  : (arch == PIR_ARCH_PPC32)  ? PPC_SCRATCH_FP1
                  : (arch == PIR_ARCH_PPC64)  ? PPC64_SCRATCH_FP1
                  : (arch == PIR_ARCH_THUMB2 || arch == PIR_ARCH_THUMB1 || arch == PIR_ARCH_ARM32) ? T2_SCRATCH_FP1 : A64_SCRATCH_FP1;

    PendingCopy *copies = (PendingCopy *)calloc(pc->count, sizeof(PendingCopy));
    if (!copies) abort();
    uint32_t ncopies = 0u;

    for (uint32_t i = 0u; i < pc->count; ++i) {
        if (pc->entries[i].src_is_imm) continue;
        PCLoc d = vreg_to_pcloc(mf, pc->entries[i].dst);
        PCLoc s = vreg_to_pcloc(mf, pc->entries[i].src);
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

            emit_pcloc_move(out, tmp, old_src, slot_gp, slot_fp, loc);
            for (uint32_t j = 0u; j < ncopies; ++j) {
                if (!copies[j].done && pcloc_eq(copies[j].src, old_src)) {
                    copies[j].src = tmp;
                }
            }
        }
    }
    free(copies);

    /* Emit immediate-source copies LAST (they read no locations, so cannot clobber any src). */
    for (uint32_t i = 0u; i < pc->count; ++i) {
        if (!pc->entries[i].src_is_imm) continue;
        PCLoc d = vreg_to_pcloc(mf, pc->entries[i].dst);
        uint64_t bits = pc->entries[i].imm_bits;
        if (d.rclass == MREG_CLASS_GP) {
            MPReg target_reg = (d.kind == PC_LOC_REG) ? d.preg : cyc_gp;
            emit_mov_imm64(arch, out, target_reg, bits, d.byte_size, loc);
            if (d.kind == PC_LOC_SLOT) {
                MInst st = minst_make(MI_STORE_SLOT, d.byte_size, loc);
                st.op_count = 2u; st.ops[0] = mop_preg_use(target_reg); st.ops[1] = mop_slot(d.slot_id);
                PIR_VEC_PUSH(out, st);
            }
        } else {
            /* Float scalar immediate (f32 or f64) */
            MPReg fp_t = (d.kind == PC_LOC_REG) ? d.preg : cyc_fp;
            if (arch == PIR_ARCH_PPC32 || arch == PIR_ARCH_THUMB2 ||
                arch == PIR_ARCH_ARM32 || arch == PIR_ARCH_M68K ||
                arch == PIR_ARCH_SPARC32 || arch == PIR_ARCH_SPARC64 ||
                arch == PIR_ARCH_S390X) {
                MInst lf = minst_make((arch == PIR_ARCH_THUMB2 || arch == PIR_ARCH_ARM32 ||
                                       arch == PIR_ARCH_M68K ||
                                       arch == PIR_ARCH_SPARC32 || arch == PIR_ARCH_SPARC64 ||
                                       arch == PIR_ARCH_S390X)
                                      ? MI_T2_LOAD_IMM_FP : MI_PPC_LOAD_IMM_FP,
                                      d.byte_size, loc);
                lf.op_count = 2u; lf.ops[0] = mop_preg_def(fp_t); lf.ops[1] = mop_imm((int64_t)bits);
                PIR_VEC_PUSH(out, lf);
            } else if (((arch == PIR_ARCH_RV32 || arch == PIR_ARCH_MIPS32) && d.byte_size == 8u) || arch == PIR_ARCH_I386) {
                MInst lf = minst_make(MI_RV32_LOAD_IMM_F64, d.byte_size, loc);
                lf.op_count = 2u; lf.ops[0] = mop_preg_def(fp_t); lf.ops[1] = mop_imm((int64_t)bits);
                PIR_VEC_PUSH(out, lf);
            } else {
                MPReg gp_t = cyc_gp;
                emit_mov_imm64(arch, out, gp_t, bits, d.byte_size, loc);
                MOpcode fmov_op = (arch == PIR_ARCH_X86_64) ? MI_X64_MOV_G2X
                                : (arch == PIR_ARCH_RV32 || arch == PIR_ARCH_RV64 || arch == PIR_ARCH_LOONGARCH64 || arch == PIR_ARCH_MIPS32 || arch == PIR_ARCH_MIPS64) ? MI_RV32_FMV_W_X : MI_A64_FMOV_G2F;
                MInst fm = minst_make(fmov_op, d.byte_size, loc);
                fm.op_count = 2u; fm.ops[0] = mop_preg_def(fp_t); fm.ops[1] = mop_preg_use(gp_t);
                PIR_VEC_PUSH(out, fm);
            }
            if (d.kind == PC_LOC_SLOT) {
                MInst st = minst_make(MI_STORE_SLOT, d.byte_size, loc);
                st.op_count = 2u; st.ops[0] = mop_preg_use(fp_t); st.ops[1] = mop_slot(d.slot_id);
                PIR_VEC_PUSH(out, st);
            }
        }
    }
}

/* =========================================================================
 * Post-Allocation Rewriting (Spill Reloads/Stores + VReg -> PReg)
 * ========================================================================= */

static bool rewrite_blocks(MFunc *mf, PirDiag *diag) {
    static const MPReg A64_GP_SCRATCH[3]  = { A64_SCRATCH_GP0, A64_SCRATCH_GP1, A64_SCRATCH_GP2 };
    static const MPReg A64_FP_SCRATCH[3]  = { A64_SCRATCH_FP0, A64_SCRATCH_FP1, A64_SCRATCH_FP2 };
    static const MPReg X64_GP_SCRATCH[3]  = { X64_SCRATCH_GP0, X64_SCRATCH_GP1, X64_SCRATCH_GP2 };
    static const MPReg X64_FP_SCRATCH[3]  = { X64_SCRATCH_FP0, X64_SCRATCH_FP1, X64_SCRATCH_FP2 };
    static const MPReg RV32_GP_SCRATCH[3] = { RV32_SCRATCH_GP0, RV32_SCRATCH_GP1, RV32_SCRATCH_GP2 };
    static const MPReg RV32_FP_SCRATCH[3] = { RV32_SCRATCH_FP0, RV32_SCRATCH_FP1, RV32_SCRATCH_FP2 };
    static const MPReg PPC_GP_SCRATCH[3]  = { PPC_SCRATCH_GP0,  PPC_SCRATCH_GP1,  PPC_SCRATCH_GP2  };
    static const MPReg PPC_FP_SCRATCH[3]  = { PPC_SCRATCH_FP0,  PPC_SCRATCH_FP1,  PPC_SCRATCH_FP2  };
    static const MPReg PPC64_FP_SCRATCH[3] = { PPC64_SCRATCH_FP0, PPC64_SCRATCH_FP1, PPC64_SCRATCH_FP2 };
    static const MPReg AVR_GP_SCRATCH[3]  = { AVR_SCRATCH_GP0,  AVR_SCRATCH_GP1,  AVR_SCRATCH_GP2  };
    static const MPReg MSP_GP_SCRATCH[3]  = { MSP_SCRATCH_GP0,  MSP_SCRATCH_GP1,  MSP_SCRATCH_GP2  };
    static const MPReg T2_GP_SCRATCH[3]   = { T2_SCRATCH_GP0,   T2_SCRATCH_GP1,   T2_SCRATCH_GP2   };
    static const MPReg T2_FP_SCRATCH[3]   = { T2_SCRATCH_FP0,   T2_SCRATCH_FP1,   T2_SCRATCH_FP2   };
    static const MPReg XT_GP_SCRATCH[3]   = { XT_SCRATCH_GP0,   XT_SCRATCH_GP1,   XT_SCRATCH_GP2   };
    static const MPReg I386_GP_SCRATCH[3] = { I386_SCRATCH_GP0, I386_SCRATCH_GP1, MREG_NONE        };
    static const MPReg I386_FP_SCRATCH[3] = { I386_SCRATCH_FP0, I386_SCRATCH_FP1, I386_SCRATCH_FP2 };
    static const MPReg M68K_GP_SCRATCH[3] = { M68K_SCRATCH_GP0, M68K_SCRATCH_GP1, M68K_SCRATCH_GP2 };
    static const MPReg M68K_FP_SCRATCH[3] = { M68K_SCRATCH_FP0, M68K_SCRATCH_FP1, M68K_SCRATCH_FP2 };
    static const MPReg SPARC_GP_SCRATCH[3] = { SPARC_SCRATCH_GP0, SPARC_SCRATCH_GP1, SPARC_SCRATCH_GP2 };
    static const MPReg SPARC_FP_SCRATCH[3] = { SPARC_SCRATCH_FP0, SPARC_SCRATCH_FP1, SPARC_SCRATCH_FP2 };
    static const MPReg MIPS_GP_SCRATCH[3]   = { MIPS_SCRATCH_GP0,   MIPS_SCRATCH_GP1,   MIPS_SCRATCH_GP2   };
    static const MPReg MIPS_FP_SCRATCH[3]   = { MIPS_SCRATCH_FP0,   MIPS_SCRATCH_FP1,   MIPS_SCRATCH_FP2   };
    static const MPReg MIPS64_FP_SCRATCH[3] = { MIPS64_SCRATCH_FP0, MIPS64_SCRATCH_FP1, MIPS64_SCRATCH_FP2 };
    static const MPReg S390_GP_SCRATCH[3]   = { S390_SCRATCH_GP0,   S390_SCRATCH_GP1,   S390_SCRATCH_GP2   };
    static const MPReg S390_FP_SCRATCH[3]   = { S390_SCRATCH_FP0,   S390_SCRATCH_FP1,   S390_SCRATCH_FP2   };
    bool is_x64    = (mf->target->arch == PIR_ARCH_X86_64);
    bool is_i386   = (mf->target->arch == PIR_ARCH_I386);
    bool is_m68k   = (mf->target->arch == PIR_ARCH_M68K);
    bool is_sparc  = (mf->target->arch == PIR_ARCH_SPARC32 || mf->target->arch == PIR_ARCH_SPARC64);
    bool is_mips   = (mf->target->arch == PIR_ARCH_MIPS32 || mf->target->arch == PIR_ARCH_MIPS64);
    bool is_mips64 = (mf->target->arch == PIR_ARCH_MIPS64);
    bool is_s390x  = (mf->target->arch == PIR_ARCH_S390X);
    bool is_rv32   = (mf->target->arch == PIR_ARCH_RV32 || mf->target->arch == PIR_ARCH_RV64 ||
                      mf->target->arch == PIR_ARCH_LOONGARCH64);
    bool is_ppc32  = (mf->target->arch == PIR_ARCH_PPC32 || mf->target->arch == PIR_ARCH_PPC64);
    bool is_ppc64  = (mf->target->arch == PIR_ARCH_PPC64);
    bool is_avr    = (mf->target->arch == PIR_ARCH_AVR);
    bool is_msp    = (mf->target->arch == PIR_ARCH_MSP430);
    bool is_t2     = (mf->target->arch == PIR_ARCH_THUMB2 || mf->target->arch == PIR_ARCH_THUMB1 ||
                      mf->target->arch == PIR_ARCH_ARM32);
    bool is_xtensa = (mf->target->arch == PIR_ARCH_XTENSA);
    const MPReg *GP_SCRATCH = is_x64 ? X64_GP_SCRATCH
                            : is_i386 ? I386_GP_SCRATCH
                            : is_m68k ? M68K_GP_SCRATCH
                            : is_sparc ? SPARC_GP_SCRATCH
                            : is_mips ? MIPS_GP_SCRATCH
                            : is_s390x ? S390_GP_SCRATCH
                            : is_rv32 ? RV32_GP_SCRATCH
                            : is_ppc32 ? PPC_GP_SCRATCH
                            : is_avr ? AVR_GP_SCRATCH
                            : is_msp ? MSP_GP_SCRATCH
                            : is_xtensa ? XT_GP_SCRATCH
                            : is_t2 ? T2_GP_SCRATCH : A64_GP_SCRATCH;
    const MPReg *FP_SCRATCH = is_x64 ? X64_FP_SCRATCH
                            : is_i386 ? I386_FP_SCRATCH
                            : is_m68k ? M68K_FP_SCRATCH
                            : is_sparc ? SPARC_FP_SCRATCH
                            : is_mips64 ? MIPS64_FP_SCRATCH
                            : is_mips ? MIPS_FP_SCRATCH
                            : is_s390x ? S390_FP_SCRATCH
                            : is_rv32 ? RV32_FP_SCRATCH
                            : is_ppc64 ? PPC64_FP_SCRATCH
                            : is_ppc32 ? PPC_FP_SCRATCH
                            : is_t2 ? T2_FP_SCRATCH : A64_FP_SCRATCH;
    MPReg addr_tmp_gp = is_x64 ? X64_SCRATCH_GP1
                      : is_i386 ? I386_SCRATCH_GP1
                      : is_m68k ? M68K_SCRATCH_GP1
                      : is_sparc ? SPARC_SCRATCH_GP1
                      : is_mips ? MIPS_SCRATCH_GP1
                      : is_s390x ? S390_SCRATCH_GP1
                      : is_rv32 ? RV32_SCRATCH_GP1
                      : is_ppc32 ? PPC_SCRATCH_GP1
                      : is_avr ? AVR_SCRATCH_GP1
                      : is_msp ? MSP_SCRATCH_GP1
                      : is_xtensa ? XT_SCRATCH_GP1
                      : is_t2 ? T2_SCRATCH_GP1 : A64_SCRATCH_GP1;

    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        MBlock *blk = &mf->blocks.data[b];
        MInstVec out = {0};

        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            MInst ins = blk->insts.data[j];
            if (ins.op == MI_PCOPY) {
                lower_pcopy_bundle(mf, &mf->pcopies.data[ins.aux_id], ins.loc_idx, &out);
                continue;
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

                    uint32_t max_sc = (is_i386 && is_gp) ? 2u : 3u;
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
                        return false;
                    }
                    if (mapped_need_store[m] || mapped_ec[m]) {
                        *def_mask |= (1u << sidx);
                    }
                    mapped_p[m] = pool[sidx];
                    if (((is_x64 || is_ppc32 || is_avr) && is_gp && sidx == 2u) ||
                        ((is_i386 || is_s390x) && is_gp)) {
                        mf->used_callee_gp_mask |= (1u << mreg_num(mapped_p[m]));
                    }
                    if ((is_ppc64 || is_s390x || (is_x64 && mf->target->os == PIR_OS_WINDOWS)) && !is_gp) {
                        mf->used_callee_fp_mask |= (1u << mreg_num(mapped_p[m]));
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

            /* Emit FP reloads BEFORE GP reloads so frame pass has GP scratch free for FP slot addr!
             * Among GP reloads, emit addr_tmp_gp (x16 / r11) LAST so large-offset frame lowering
             * of earlier reloads cannot clobber an already-reloaded addr_tmp_gp. */
            for (uint32_t m = 0u; m < nmapped; ++m) {
                const MVRegInfo *vi = &mf->vregs.data[mapped_v[m]];
                if (mapped_need_load[m] && vi->rclass == MREG_CLASS_FP) {
                    MInst ld = minst_make(MI_LOAD_SLOT, vi->byte_size, ins.loc_idx);
                    ld.op_count = 2u;
                    ld.ops[0] = mop_preg_def(mapped_p[m]);
                    ld.ops[1] = mop_slot((uint32_t)vi->spill_slot);
                    PIR_VEC_PUSH(&out, ld);
                }
            }
            for (uint32_t phase = 0u; phase < 2u; ++phase) {
                for (uint32_t m = 0u; m < nmapped; ++m) {
                    const MVRegInfo *vi = &mf->vregs.data[mapped_v[m]];
                    if (!mapped_need_load[m] || vi->rclass != MREG_CLASS_GP) continue;
                    bool is_addr_tmp = (mapped_p[m] == addr_tmp_gp);
                    if ((phase == 1u) != is_addr_tmp) continue;
                    MInst ld = minst_make(MI_LOAD_SLOT, vi->byte_size, ins.loc_idx);
                    ld.op_count = 2u;
                    ld.ops[0] = mop_preg_def(mapped_p[m]);
                    ld.ops[1] = mop_slot((uint32_t)vi->spill_slot);
                    PIR_VEC_PUSH(&out, ld);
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
                    MInst st = minst_make(MI_STORE_SLOT, vi->byte_size, ins.loc_idx);
                    st.op_count = 2u;
                    st.ops[0] = mop_preg_use(mapped_p[m]);
                    st.ops[1] = mop_slot((uint32_t)vi->spill_slot);
                    PIR_VEC_PUSH(&out, st);
                }
            }
            for (uint32_t m = 0u; m < nmapped; ++m) {
                const MVRegInfo *vi = &mf->vregs.data[mapped_v[m]];
                if (mapped_need_store[m] && vi->rclass == MREG_CLASS_FP) {
                    MInst st = minst_make(MI_STORE_SLOT, vi->byte_size, ins.loc_idx);
                    st.op_count = 2u;
                    st.ops[0] = mop_preg_use(mapped_p[m]);
                    st.ops[1] = mop_slot((uint32_t)vi->spill_slot);
                    PIR_VEC_PUSH(&out, st);
                }
            }
        }

        PIR_VEC_FREE(&blk->insts);
        blk->insts = out;
    }
    return true;
}

#ifdef PIR_VERIFY_ALL
static bool verify_mir_common(const MFunc *mf, bool post_ra, PirDiag *diag) {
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
                    case MOP_PREG:
                        if (op->u.preg >= 64u ||
                            (mf->target && (mf->target->arch == PIR_ARCH_X86_64 ||
                                            mf->target->arch == PIR_ARCH_THUMB2 ||
                                            mf->target->arch == PIR_ARCH_ARM32 ||
                                            mf->target->arch == PIR_ARCH_S390X) &&
                             ((op->u.preg >= 16u && op->u.preg < 32u) || op->u.preg >= 48u)) ||
                            (mf->target && mf->target->arch == PIR_ARCH_I386 &&
                             ((op->u.preg >= 8u && op->u.preg < 32u) || op->u.preg >= 40u)) ||
                            (mf->target && mf->target->arch == PIR_ARCH_M68K &&
                             ((op->u.preg >= 16u && op->u.preg < 32u) || op->u.preg >= 40u)) ||
                            (mf->target && (mf->target->arch == PIR_ARCH_AVR ||
                                            mf->target->arch == PIR_ARCH_MSP430 ||
                                            mf->target->arch == PIR_ARCH_THUMB1 ||
                                            mf->target->arch == PIR_ARCH_XTENSA) && op->u.preg >= 16u)) {
                            pir_diag_error(diag, 0u, 0u, "MIR verifier: preg %u out of range", (unsigned)op->u.preg);
                            return false;
                        }
                        break;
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

bool pir_regalloc_run(MFunc *mf, PirDiag *diag) {
    uint32_t nv = mf->vregs.len;
    LiveInterval *v_ivs = (LiveInterval *)calloc((size_t)nv + 1u, sizeof(LiveInterval));
    LiveInterval fixed_ivs[64];
    LiveInterval call_iv;
    memset(fixed_ivs, 0, sizeof(fixed_ivs));
    memset(&call_iv, 0, sizeof(call_iv));
    if (!v_ivs) abort();

    for (uint32_t v = 0u; v < nv; ++v) {
        v_ivs[v].vreg      = v;
        v_ivs[v].rclass    = mf->vregs.data[v].rclass;
        v_ivs[v].byte_size = mf->vregs.data[v].byte_size;
        v_ivs[v].assigned  = MREG_NONE;
    }

    compute_intervals(mf, v_ivs, fixed_ivs, &call_iv);

    run_linear_scan_class(mf, MREG_CLASS_GP, v_ivs, fixed_ivs, &call_iv);
    run_linear_scan_class(mf, MREG_CLASS_FP, v_ivs, fixed_ivs, &call_iv);

    /* Commit assignments & allocate unique spill slots per spilled vreg (safe for setjmp/longjmp). */
    mf->used_callee_gp_mask = 0u;
    mf->used_callee_fp_mask = 0u;
    bool is_avr_arch = (mf->target && mf->target->arch == PIR_ARCH_AVR);
    bool is_msp_arch = (mf->target && mf->target->arch == PIR_ARCH_MSP430);
    for (uint32_t v = 0u; v < nv; ++v) {
        MVRegInfo *vi = &mf->vregs.data[v];
        if (v_ivs[v].spilled || v_ivs[v].assigned == MREG_NONE) {
            vi->assigned_preg = MREG_NONE;
            uint32_t min_sz = (is_avr_arch || is_msp_arch) ? 2u : 4u;
            uint32_t sz = vi->byte_size >= min_sz ? vi->byte_size : min_sz;
            uint32_t al = is_avr_arch ? 1u : is_msp_arch ? 2u : sz;
            vi->spill_slot = (int32_t)mfunc_add_slot(mf, sz, al, true);
        } else {
            vi->assigned_preg = v_ivs[v].assigned;
            vi->spill_slot    = -1;
            if (is_callee_saved_gp(mf->target, vi->assigned_preg)) {
                mf->used_callee_gp_mask |= (1u << mreg_num(vi->assigned_preg));
            } else if (is_callee_saved_fp(mf->target, vi->assigned_preg)) {
                mf->used_callee_fp_mask |= (1u << mreg_num(vi->assigned_preg));
            }
        }
    }

    bool ok = rewrite_blocks(mf, diag);

    /* Ensure any explicit callee-saved physical register defs (AVR call args in r8..r17,
     * Thumb-2/M68k/s390x/Win64 callee-saved scratch regs) are recorded so the frame pass saves them. */
    bool is_t2_arch = (mf->target && (mf->target->arch == PIR_ARCH_THUMB2 ||
                                      mf->target->arch == PIR_ARCH_THUMB1 ||
                                      mf->target->arch == PIR_ARCH_ARM32 ||
                                      mf->target->arch == PIR_ARCH_M68K ||
                                      mf->target->arch == PIR_ARCH_S390X ||
                                      (mf->target->arch == PIR_ARCH_X86_64 && mf->target->os == PIR_OS_WINDOWS)));
    if (ok && (is_avr_arch || is_t2_arch)) {
        for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
            const MBlock *blk = &mf->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                const MInst *ins = &blk->insts.data[j];
                for (uint8_t k = 0u; k < ins->op_count; ++k) {
                    if (ins->ops[k].kind == MOP_PREG && ins->ops[k].is_def) {
                        MPReg p = ins->ops[k].u.preg;
                        if (is_callee_saved_gp(mf->target, p)) {
                            mf->used_callee_gp_mask |= (1u << mreg_num(p));
                        } else if (is_callee_saved_fp(mf->target, p)) {
                            mf->used_callee_fp_mask |= (1u << mreg_num(p));
                        }
                    }
                }
            }
        }
    }

    for (uint32_t v = 0u; v < nv; ++v) free(v_ivs[v].ranges);
    for (uint32_t r = 0u; r < 64u; ++r) free(fixed_ivs[r].ranges);
    free(call_iv.ranges);
    free(v_ivs);
    return ok;
}

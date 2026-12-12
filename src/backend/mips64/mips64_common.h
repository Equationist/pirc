/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

#ifndef PIR_BACKEND_MIPS64_COMMON_H
#define PIR_BACKEND_MIPS64_COMMON_H

#include "backend/mir.h"

#include <stdbool.h>
#include <stdint.h>

/* Conservative word threshold for relaxing 16-bit PC-relative branches to 26-bit jumps. */
#define MIPS64_BRANCH_RELAX_WORDS 24000u

static inline uint32_t mips64_msa_arr_df(MVecArr arr) {
    switch (arr) {
        case MARR_8B:  case MARR_16B: case MARR_32B: case MARR_64B: return 0u;
        case MARR_4H:  case MARR_8H:  case MARR_16H: case MARR_32H: return 1u;
        case MARR_2S:  case MARR_4S:  case MARR_8S:  case MARR_16S: return 2u;
        case MARR_2D:  case MARR_4D:  case MARR_8D:                 return 3u;
        case MARR_NONE:                                             return 2u;
    }
    return 2u;
}

static inline bool mips64_msa_mi10_fits(int64_t disp, uint32_t df) {
    int64_t scale = (int64_t)1 << df;
    if ((disp & (scale - 1)) != 0) return false;
    int64_t scaled = disp / scale;
    return scaled >= -512 && scaled <= 511;
}

/* Unaligned 8-byte MIPS64r2 ldl/ldr & sdl/sdr access both `disp` and `disp + 7`. */
static inline bool mips64_unaligned_8b_disp_fits(int64_t disp) {
    return disp >= -32768 && disp <= 32760;
}

/* Single source of truth for Big-Endian vs Little-Endian ldl/ldr & sdl/sdr byte offsets.
 *   BE: MSB is at disp+0 (left), LSB is at disp+7 (right).
 *   LE: MSB is at disp+7 (left), LSB is at disp+0 (right). */
static inline void mips64_unaligned_8b_offsets(bool is_big_endian, int64_t disp,
                                               int64_t *out_l_off, int64_t *out_r_off) {
    if (is_big_endian) {
        *out_l_off = disp;
        *out_r_off = disp + 7;
    } else {
        *out_l_off = disp + 7;
        *out_r_off = disp;
    }
}

static inline uint64_t mips64_preg_bit(MPReg p) {
    if (mips_is_fp_preg(p)) return UINT64_C(1) << (32u + (mips_reg_num(p) & 31u));
    uint32_t r = mips_reg_num(p) & 31u;
    return (r == 0u) ? 0u : (UINT64_C(1) << r);
}

static inline uint32_t mips64_max_inst_words(const MInst *ins) {
    if (ins->op == MI_RV32_ATOMIC_CAS) return 36u;
    if (ins->op == MI_RV32_ATOMIC_RMW) return 30u;
    if (ins->op == MI_RV32_SWITCH_TBL) return 28u;
    if (ins->op == MI_RV32_FCVT_F_WU || ins->op == MI_RV32_FCVT_WU_F) return 18u;
    if (ins->op == MI_VEC_SHUFFLE) return 18u;
    if (ins->op == MI_VEC_LD || ins->op == MI_VEC_ST) return 14u;
    if (ins->op == MI_RV32_LI || ins->op == MI_RV32_LOAD_IMM_F64) return 8u;
    if (ins->op == MI_RV32_BCC || ins->op == MI_T2_BCI || ins->op == MI_T2_FBC ||
        ins->op == MI_RV32_CALL ||
        ins->op == MI_RV32_SYM_ADDR || ins->op == MI_RV32_TLS_ADDR ||
        (ins->op >= MI_VEC_LD && ins->op <= MI_VEC_ABI_COPY)) return 6u;
    if (ins->op == MI_RV32_FEQ || ins->op == MI_RV32_FLT || ins->op == MI_RV32_FLE) return 4u;
    return 3u;
}

typedef enum {
    MIPS64_FCMP_EQ = 0,  /* c.eq  (fn 0x32) */
    MIPS64_FCMP_UEQ,     /* c.ueq (fn 0x33) */
    MIPS64_FCMP_OLT,     /* c.olt (fn 0x34) */
    MIPS64_FCMP_OLE      /* c.ole (fn 0x36) */
} Mips64FcmpOp;

typedef struct {
    Mips64FcmpOp op;
    bool         swap;
    bool         on_true;
} Mips64FbcPlan;

static inline Mips64FbcPlan mips64_plan_fbc(MCond mc, bool unord) {
    Mips64FbcPlan p = { MIPS64_FCMP_EQ, false, true };
    if (mc == MCOND_EQ) {
        p.op = unord ? MIPS64_FCMP_UEQ : MIPS64_FCMP_EQ;
        p.on_true = true;
    } else if (mc == MCOND_NE) {
        p.op = unord ? MIPS64_FCMP_EQ : MIPS64_FCMP_UEQ;
        p.on_true = false;
    } else if (mc == MCOND_LT) {
        if (unord) { p.op = MIPS64_FCMP_OLE; p.swap = true;  p.on_true = false; }
        else       { p.op = MIPS64_FCMP_OLT; p.swap = false; p.on_true = true;  }
    } else if (mc == MCOND_LE) {
        if (unord) { p.op = MIPS64_FCMP_OLT; p.swap = true;  p.on_true = false; }
        else       { p.op = MIPS64_FCMP_OLE; p.swap = false; p.on_true = true;  }
    } else if (mc == MCOND_GT) {
        if (unord) { p.op = MIPS64_FCMP_OLE; p.swap = false; p.on_true = false; }
        else       { p.op = MIPS64_FCMP_OLT; p.swap = true;  p.on_true = true;  }
    } else { /* MCOND_GE */
        if (unord) { p.op = MIPS64_FCMP_OLT; p.swap = false; p.on_true = false; }
        else       { p.op = MIPS64_FCMP_OLE; p.swap = true;  p.on_true = true;  }
    }
    return p;
}

typedef enum {
    MIPS64_VFCMP_CEQ = 0, /* fceq  (sub4=2, fn=0x1A) */
    MIPS64_VFCMP_CUEQ,    /* fcueq (sub4=3, fn=0x1A) */
    MIPS64_VFCMP_CNE,     /* fcne  (sub4=3, fn=0x1C) */
    MIPS64_VFCMP_CUNE,    /* fcune (sub4=2, fn=0x1C) */
    MIPS64_VFCMP_CLT,     /* fclt  (sub4=4, fn=0x1A) */
    MIPS64_VFCMP_CULT,    /* fcult (sub4=5, fn=0x1A) */
    MIPS64_VFCMP_CLE,     /* fcle  (sub4=6, fn=0x1A) */
    MIPS64_VFCMP_CULE     /* fcule (sub4=7, fn=0x1A) */
} Mips64VecFcmpOp;

typedef struct {
    Mips64VecFcmpOp op;
    bool            swap;
} Mips64VecFcmpPlan;

static inline Mips64VecFcmpPlan mips64_plan_vec_fcmp(MCond mc, bool unord) {
    Mips64VecFcmpPlan p = { MIPS64_VFCMP_CEQ, false };
    switch ((unsigned)mc) {
        case MCOND_EQ: p.op = unord ? MIPS64_VFCMP_CUEQ : MIPS64_VFCMP_CEQ;  break;
        case MCOND_NE: p.op = unord ? MIPS64_VFCMP_CUNE : MIPS64_VFCMP_CNE;  break;
        case MCOND_LT: p.op = unord ? MIPS64_VFCMP_CULT : MIPS64_VFCMP_CLT;  break;
        case MCOND_LE: p.op = unord ? MIPS64_VFCMP_CULE : MIPS64_VFCMP_CLE;  break;
        case MCOND_GT: p.op = unord ? MIPS64_VFCMP_CULT : MIPS64_VFCMP_CLT;  p.swap = true; break;
        case MCOND_GE: p.op = unord ? MIPS64_VFCMP_CULE : MIPS64_VFCMP_CLE;  p.swap = true; break;
        default: break;
    }
    return p;
}

#endif /* PIR_BACKEND_MIPS64_COMMON_H */

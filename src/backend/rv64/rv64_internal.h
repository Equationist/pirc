/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * Shared internal helpers for RV64 assembly emitter and direct ELF64 encoder.
 * Single source of truth for RVV register mapping, scratch selection, and
 * conservative instruction word-count estimation for branch relaxation.
 */

#ifndef PIR_BACKEND_RV64_INTERNAL_H
#define PIR_BACKEND_RV64_INTERNAL_H

#include "backend/mir.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>

/* RVV 1.0 vtype.vlmul 3-bit encodings (shared by vstate, asm, and ELF encoder). */
#define RV64_LMUL_M1  ((uint8_t)0u)
#define RV64_LMUL_M2  ((uint8_t)1u)
#define RV64_LMUL_M4  ((uint8_t)2u)
#define RV64_LMUL_M8  ((uint8_t)3u)
#define RV64_LMUL_MF8 ((uint8_t)5u)
#define RV64_LMUL_MF4 ((uint8_t)6u)
#define RV64_LMUL_MF2 ((uint8_t)7u)

static inline const char *rv64_lmul_name(uint8_t lmul) {
    switch (lmul & 7u) {
        case 0u: return "m1";
        case 1u: return "m2";
        case 2u: return "m4";
        case 3u: return "m8";
        case 5u: return "mf8";
        case 6u: return "mf4";
        case 7u: return "mf2";
        default: return "m1";
    }
}

static inline uint32_t rv64_lmul_x8(uint8_t lmul) {
    switch (lmul & 7u) {
        case 0u: return 8u;
        case 1u: return 16u;
        case 2u: return 32u;
        case 3u: return 64u;
        case 5u: return 1u;
        case 6u: return 2u;
        case 7u: return 4u;
        default: return 8u;
    }
}

typedef struct {
    bool     valid;
    uint32_t vl;
    uint32_t sew_bits;
    uint8_t  lmul;
    bool     mu;
} Rv64VState;

static inline void rv64_vstate_reset(Rv64VState *st) {
    st->valid    = false;
    st->vl       = 0u;
    st->sew_bits = 0u;
    st->lmul     = RV64_LMUL_M1;
    st->mu       = false;
}

static inline bool rv64_vstate_eq(const Rv64VState *a, const Rv64VState *b) {
    return a->valid && b->valid &&
           a->vl == b->vl && a->sew_bits == b->sew_bits &&
           a->lmul == b->lmul && a->mu == b->mu;
}

static inline bool rv64_vstate_need_emit(Rv64VState *st, uint32_t vl, uint32_t sew_bits,
                                         uint8_t lmul, bool mu) {
    if (st->valid && st->vl == vl && st->sew_bits == sew_bits &&
        st->lmul == lmul && st->mu == mu) {
        return false;
    }
    st->valid    = true;
    st->vl       = vl;
    st->sew_bits = sew_bits;
    st->lmul     = lmul;
    st->mu       = mu;
    return true;
}

/* True when a 32-byte (256-bit) MIR vector instruction runs on RV64 --caps=rvv (max_simd_bits == 128),
 * where 256-bit vectors are represented as even-aligned LMUL=m2 register pairs (v2k..v2k+1).
 * Works identically on VLEN=128 (4 lanes/reg x 2 regs) and VLEN=512 (8 lanes in v2k). */
static inline bool rv64_is_lmul2_arr(const MFunc *mf, MVecArr arr, uint8_t width) {
    if (!mf || !mf->target || mf->target->caps.max_simd_bits != 128u) return false;
    if (width == 32u) return true;
    return arr != MARR_NONE && pir_isel_vec_arr_mem_bytes(arr) == 32u;
}

/* Check whether active RVV vstate can transfer `nb` bytes in a single unmasked
 * EMUL=m1 (or EMUL=m2 when `is_lmul2`) vle/vse instruction without changing vtype or vl
 * (zero vsetivli thrashing, and exact `nb`-byte transfer across VLEN=128/256/512). */
static inline bool rv64_vstate_try_reuse_spill(const Rv64VState *st, uint32_t nb,
                                               bool is_lmul2, uint32_t *out_width_f3) {
    if (!st->valid || st->vl == 0u || nb == 0u || (nb % st->vl) != 0u) return false;
    uint32_t eew_b = nb / st->vl;
    if (is_lmul2) {
        if (eew_b != 4u) return false; /* keep LMUL=m2 spill/reload strictly vle32.v/vse32.v (vl=8) */
    } else if (eew_b != 1u && eew_b != 2u && eew_b != 4u && eew_b != 8u) {
        return false;
    }
    uint32_t lmul_x8 = rv64_lmul_x8(st->lmul);
    uint32_t target_emul_x8 = is_lmul2 ? 16u : 8u;
    if ((eew_b * 8u) * lmul_x8 != st->sew_bits * target_emul_x8) return false;
    if (out_width_f3) {
        *out_width_f3 = (eew_b == 1u) ? 0u : (eew_b == 2u) ? 5u : (eew_b == 4u) ? 6u : 7u;
    }
    return true;
}

/* Shared element-width / vtype selection for MI_VEC_LD and MI_VEC_ST.
 * When ins->aux_width in {2, 4, 8} (aligned to element size), use vle16/32/64.v
 * so vtype matches subsequent arithmetic ops (zero vsetvli thrashing).
 * When ins->aux_width == 0xFEu on v8i8/v4i16 loads feeding vsext/vzext.vf2, use
 * SEW = 2*EEW, LMUL=m1 (EMUL=mf2, legal RVV 1.0) to match subsequent vsext.vf2!
 * When ins->aux_width == 0xFDu on LMUL=m2 MARR_8S loads feeding a (vl=8, e16, m1)
 * widening loop, use SEW=16, LMUL=m1 with vle32.v (EMUL=(32/16)*1=m2, 32B exact)!
 * When ins->aux_width == 0xFFu (RV64 spill/reload), prefer ins->arr's natural
 * element width when falling back from vstate reuse. */
static inline void rv64_vec_ldst_cfg(const MFunc *mf, const MInst *ins, uint32_t *out_vl,
                                     uint32_t *out_sew, uint8_t *out_lmul,
                                     uint32_t *out_width_f3) {
    if (ins->op_count < 4u && rv64_is_lmul2_arr(mf, ins->arr, ins->width)) {
        if (ins->op == MI_VEC_LD && ins->aux_width == 0xFDu) {
            *out_vl       = 8u;
            *out_sew      = 16u;
            *out_lmul     = RV64_LMUL_M1;
            *out_width_f3 = 6u; /* vle32.v: EEW=32, SEW=16, LMUL=m1 => EMUL=m2 (32B exact) */
        } else {
            *out_vl       = 8u;
            *out_sew      = 32u;
            *out_lmul     = RV64_LMUL_M2;
            *out_width_f3 = 6u; /* vle32.v / vse32.v (32B exact on VLEN=128/256/512) */
        }
        return;
    }
    if (ins->op_count >= 4u) {
        /* Strided vector load/store (vlse/vsse): EEW == element size, vl == lane count. */
        uint8_t eb  = pir_isel_vec_arr_elem_bytes(ins->arr);
        uint32_t vl = pir_isel_vec_arr_lanes(ins->arr);
        if (eb == 0u) eb = 1u;
        if (vl == 0u) vl = 1u;
        *out_vl       = vl;
        if (ins->op == MI_VEC_LD && eb == 1u && vl == 8u) {
            /* EEW=8 with SEW=16, LMUL=m1 => EMUL=mf2 (legal RVV 1.0), matching subsequent vsext.vf2! */
            *out_sew  = 16u;
            *out_lmul = RV64_LMUL_M1;
        } else {
            *out_sew  = (uint32_t)eb * 8u;
            *out_lmul = ((uint32_t)eb * vl == 8u) ? RV64_LMUL_MF2 : RV64_LMUL_M1;
        }
        *out_width_f3 = (eb == 1u) ? 0u : (eb == 2u) ? 5u : (eb == 4u) ? 6u : 7u;
        return;
    }
    uint8_t aw = ins->aux_width;
    if (ins->op == MI_VEC_LD && aw == 0xFEu &&
        (ins->arr == MARR_8B || ins->arr == MARR_4H)) {
        uint8_t eb = pir_isel_vec_arr_elem_bytes(ins->arr);
        *out_vl       = pir_isel_vec_arr_lanes(ins->arr);
        *out_sew      = (uint32_t)eb * 16u;
        *out_lmul     = RV64_LMUL_M1;
        *out_width_f3 = (eb == 1u) ? 0u : 5u;
        return;
    }
    if (aw == 0xFFu) {
        uint8_t nbytes = (ins->width == 8u || ins->width == 16u ||
                          ins->width == 32u || ins->width == 64u)
                         ? ins->width : pir_isel_vec_arr_mem_bytes(ins->arr);
        if (ins->arr != MARR_NONE && pir_isel_vec_arr_mem_bytes(ins->arr) == nbytes) {
            uint8_t eb = pir_isel_vec_arr_elem_bytes(ins->arr);
            uint32_t vl = pir_isel_vec_arr_lanes(ins->arr);
            if ((eb == 1u || eb == 2u || eb == 4u || eb == 8u) && vl > 0u) {
                *out_vl       = vl;
                *out_sew      = (uint32_t)eb * 8u;
                *out_lmul     = RV64_LMUL_M1;
                *out_width_f3 = (eb == 1u) ? 0u : (eb == 2u) ? 5u : (eb == 4u) ? 6u : 7u;
                return;
            }
        }
        *out_vl       = (uint32_t)nbytes;
        *out_sew      = 8u;
        *out_lmul     = RV64_LMUL_M1;
        *out_width_f3 = 0u;
        return;
    }
    if ((aw == 2u || aw == 4u || aw == 8u) &&
        pir_isel_vec_arr_elem_bytes(ins->arr) == aw &&
        pir_isel_vec_arr_lanes(ins->arr) > 0u) {
        uint32_t vl = pir_isel_vec_arr_lanes(ins->arr);
        *out_vl       = vl;
        *out_sew      = (uint32_t)aw * 8u;
        *out_lmul     = (aw == 2u && vl == 4u) ? RV64_LMUL_MF2 : RV64_LMUL_M1;
        *out_width_f3 = (aw == 2u) ? 5u : (aw == 4u) ? 6u : 7u;
        return;
    }
    uint8_t nbytes = (ins->width == 8u || ins->width == 16u ||
                      ins->width == 32u || ins->width == 64u)
                     ? ins->width : pir_isel_vec_arr_mem_bytes(ins->arr);
    *out_vl       = (uint32_t)nbytes;
    *out_sew      = 8u;
    *out_lmul     = (nbytes == 8u && ins->arr == MARR_8B) ? RV64_LMUL_MF2 : RV64_LMUL_M1;
    *out_width_f3 = 0u;
}

static inline void rv64_vec_ldst_resolve(const MFunc *mf, const MInst *ins, const Rv64VState *st,
                                         bool *out_reused, uint32_t *out_vl,
                                         uint32_t *out_sew, uint8_t *out_lmul,
                                         uint32_t *out_width_f3) {
    if (ins->aux_width == 0xFFu && ins->op_count < 4u) {
        uint32_t nb = (ins->width == 8u || ins->width == 16u ||
                       ins->width == 32u || ins->width == 64u)
                      ? (uint32_t)ins->width : (uint32_t)pir_isel_vec_arr_mem_bytes(ins->arr);
        bool is_m2 = rv64_is_lmul2_arr(mf, ins->arr, ins->width);
        if (rv64_vstate_try_reuse_spill(st, nb, is_m2, out_width_f3)) {
            *out_reused = true;
            *out_vl     = st->vl;
            *out_sew    = st->sew_bits;
            *out_lmul   = st->lmul;
            return;
        }
    }
    *out_reused = false;
    rv64_vec_ldst_cfg(mf, ins, out_vl, out_sew, out_lmul, out_width_f3);
}

static inline bool rv64_vec_op_is_imm(const MInst *ins) {
    return ins->op_count >= 3u && ins->ops[2].kind == MOP_IMM;
}

static inline bool rv64_vec_op_is_vx(const MInst *ins) {
    return ins->op_count >= 3u && ins->ops[2].kind == MOP_PREG &&
           !rv32_is_fp_preg(ins->ops[2].u.preg);
}

/* Simulate the final RVV vtype/vl state after emitting `ins`. Conservative on complex
 * multi-step shuffles/selects so cross-block CSE is always 100% sound. */
static inline void rv64_vstate_step_inst(const MFunc *mf, const MInst *ins, Rv64VState *st) {
    switch ((unsigned)ins->op) {
        case MI_RV32_CALL:
        case MI_RV32_CALL_IND:
        case MI_RV32_FENCE:
        case MI_RV32_ATOMIC_RMW:
        case MI_RV32_ATOMIC_CAS:
            rv64_vstate_reset(st);
            return;
        case MI_VEC_LD:
        case MI_VEC_ST: {
            uint32_t vl = 0u, sew = 0u, wf3 = 0u;
            uint8_t lmul = RV64_LMUL_M1;
            bool reused = false;
            rv64_vec_ldst_resolve(mf, ins, st, &reused, &vl, &sew, &lmul, &wf3);
            if (!reused) {
                (void)rv64_vstate_need_emit(st, vl, sew, lmul, false);
            }
            return;
        }
        case MI_VEC_ZERO: {
            if (rv64_is_lmul2_arr(mf, ins->arr, ins->width)) {
                (void)rv64_vstate_need_emit(st, 8u, 32u, RV64_LMUL_M2, false);
                return;
            }
            uint32_t nb = (ins->width >= 16u) ? (uint32_t)ins->width : 16u;
            (void)rv64_vstate_need_emit(st, nb, 8u, RV64_LMUL_M1, false);
            return;
        }
        case MI_VEC_AND:
        case MI_VEC_OR:
        case MI_VEC_XOR: {
            if (rv64_vec_op_is_imm(ins) || rv64_vec_op_is_vx(ins)) {
                uint32_t vl  = pir_isel_vec_arr_lanes(ins->arr);
                uint32_t sew = (uint32_t)pir_isel_vec_arr_elem_bytes(ins->arr) * 8u;
                (void)rv64_vstate_need_emit(st, vl, sew, RV64_LMUL_M1, false);
            } else {
                uint32_t nb = (ins->width >= 16u) ? (uint32_t)ins->width : 16u;
                (void)rv64_vstate_need_emit(st, nb, 8u, RV64_LMUL_M1, false);
            }
            return;
        }
        case MI_VEC_SPLAT: {
            uint32_t vl  = pir_isel_vec_arr_lanes(ins->arr);
            uint32_t sew = (uint32_t)pir_isel_vec_arr_elem_bytes(ins->arr) * 8u;
            uint8_t lmul = rv64_is_lmul2_arr(mf, ins->arr, ins->width) ? RV64_LMUL_M2 : RV64_LMUL_M1;
            (void)rv64_vstate_need_emit(st, vl, sew, lmul, false);
            return;
        }
        case MI_VEC_EXTRACT:
        case MI_VEC_INSERT:
        case MI_VEC_FMA:
        case MI_VEC_ADD:  case MI_VEC_SUB:  case MI_VEC_MUL:  case MI_VEC_NEG:
        case MI_VEC_SHL:  case MI_VEC_SHR:  case MI_VEC_SAR:
        case MI_VEC_FADD: case MI_VEC_FSUB: case MI_VEC_FMUL: case MI_VEC_FDIV:
        case MI_VEC_FNEG: case MI_VEC_FABS: case MI_VEC_FSQRT:
        case MI_VEC_CMP: {
            uint32_t vl  = pir_isel_vec_arr_lanes(ins->arr);
            uint32_t sew = (uint32_t)pir_isel_vec_arr_elem_bytes(ins->arr) * 8u;
            (void)rv64_vstate_need_emit(st, vl, sew, RV64_LMUL_M1, false);
            return;
        }
        case MI_VEC_FCMP: {
            uint32_t vl  = pir_isel_vec_arr_lanes(ins->arr);
            uint32_t eb  = pir_isel_vec_arr_elem_bytes(ins->arr);
            uint32_t sew = eb * 8u;
            uint32_t nb  = (ins->width >= 16u) ? (uint32_t)ins->width : 16u;
            MCond cc     = ins->ops[3].u.cond;
            bool unord   = (ins->aux_id != 0u);
            if (((!unord && cc == MCOND_NE) || (unord && cc == MCOND_EQ)) &&
                vl * eb != nb && ins->ops[0].kind == MOP_PREG &&
                ins->ops[1].kind == MOP_PREG && ins->ops[2].kind == MOP_PREG) {
                uint32_t vd  = (rv32_reg_num(ins->ops[0].u.preg) + 1u) & 31u;
                uint32_t lhs = (rv32_reg_num(ins->ops[1].u.preg) + 1u) & 31u;
                uint32_t rhs = (rv32_reg_num(ins->ops[2].u.preg) + 1u) & 31u;
                if (lhs != rhs && (vd == lhs || vd == rhs) &&
                    (31u == lhs || 31u == rhs) && (30u == lhs || 30u == rhs)) {
                    (void)rv64_vstate_need_emit(st, nb, 8u, RV64_LMUL_M1, false);
                    return;
                }
            }
            (void)rv64_vstate_need_emit(st, vl, sew, RV64_LMUL_M1, false);
            return;
        }
        case MI_VEC_WMACC: {
            uint32_t vl  = pir_isel_vec_arr_lanes(ins->arr);
            uint32_t sew = (uint32_t)pir_isel_vec_arr_elem_bytes(ins->arr) * 4u;
            uint8_t lmul = rv64_is_lmul2_arr(mf, ins->arr, ins->width) ? RV64_LMUL_M1 : RV64_LMUL_MF2;
            (void)rv64_vstate_need_emit(st, vl, sew, lmul, false);
            return;
        }
        case MI_VEC_CVT: {
            uint32_t vl = pir_isel_vec_arr_lanes(ins->arr);
            PirVecCvtKind ck = (PirVecCvtKind)ins->aux_id;
            switch (ck) {
                case PIR_VCVT_NONE: return;
                case PIR_VCVT_SEXT_B2H: case PIR_VCVT_ZEXT_B2H:
                    (void)rv64_vstate_need_emit(st, vl, 16u, RV64_LMUL_M1, false); return;
                case PIR_VCVT_SEXT_H2W: case PIR_VCVT_ZEXT_H2W:
                case PIR_VCVT_SITOFP_W2S: case PIR_VCVT_UITOFP_W2S:
                case PIR_VCVT_FPTOSI_S2W: case PIR_VCVT_FPTOUI_S2W:
                    (void)rv64_vstate_need_emit(st, vl, 32u, RV64_LMUL_M1, false); return;
                case PIR_VCVT_SEXT_W2D: case PIR_VCVT_ZEXT_W2D:
                case PIR_VCVT_SITOFP_D2D: case PIR_VCVT_UITOFP_D2D:
                case PIR_VCVT_FPTOSI_D2D: case PIR_VCVT_FPTOUI_D2D:
                    (void)rv64_vstate_need_emit(st, vl, 64u, RV64_LMUL_M1, false); return;
                case PIR_VCVT_TRUNC_H2B:
                    (void)rv64_vstate_need_emit(st, vl, 8u, RV64_LMUL_MF2, false); return;
                case PIR_VCVT_TRUNC_W2H:
                    (void)rv64_vstate_need_emit(st, vl, 16u, RV64_LMUL_MF2, false); return;
                case PIR_VCVT_TRUNC_D2W:
                case PIR_VCVT_FPEXT_S2D:
                case PIR_VCVT_FPTRUNC_D2S:
                    (void)rv64_vstate_need_emit(st, vl, 32u, RV64_LMUL_MF2, false); return;
            }
            rv64_vstate_reset(st);
            return;
        }
        case MI_VEC_FROM_GP: {
            uint32_t vl = (ins->op_count < 3u || ins->width == 8u) ? 1u : 2u;
            (void)rv64_vstate_need_emit(st, vl, 64u, RV64_LMUL_M1, false);
            return;
        }
        case MI_VEC_TO_GP: {
            int64_t word = (ins->op_count >= 3u) ? ins->ops[2].u.imm : 0;
            uint32_t vl = (word == 0) ? 1u : 2u;
            (void)rv64_vstate_need_emit(st, vl, 64u, RV64_LMUL_M1, false);
            return;
        }
        case MI_VEC_SHUFFLE:
            if (ins->aux_width > 0u) {
                if (ins->aux_id == 2u) {
                    (void)rv64_vstate_need_emit(st, 8u, 32u, RV64_LMUL_M2, false);
                } else if (ins->aux_id == 3u && ins->aux_width == 1u) {
                    /* Pure vmv1r.v low-half extract: preserves vstate unchanged. */
                } else if (ins->aux_id == 3u && ins->aux_width == 4u) {
                    (void)rv64_vstate_need_emit(st, 4u, 32u, RV64_LMUL_M2, false);
                } else {
                    uint32_t vl  = pir_isel_vec_arr_lanes(ins->arr);
                    uint32_t sew = (uint32_t)pir_isel_vec_arr_elem_bytes(ins->arr) * 8u;
                    (void)rv64_vstate_need_emit(st, vl, sew, RV64_LMUL_M1, false);
                }
            } else {
                rv64_vstate_reset(st);
            }
            return;
        case MI_VEC_SELECT:
            if (ins->aux_id >= 1u && ins->aux_id <= 5u) {
                uint32_t vl  = pir_isel_vec_arr_lanes(ins->arr);
                uint32_t eb  = pir_isel_vec_arr_elem_bytes(ins->arr);
                uint32_t sew = eb * 8u;
                uint8_t lmul = (eb * vl == 8u) ? RV64_LMUL_MF2 : RV64_LMUL_M1;
                (void)rv64_vstate_need_emit(st, vl, sew, lmul, false);
            } else {
                rv64_vstate_reset(st);
            }
            return;
        default:
            return;
    }
}

/* Compute uniform-predecessor RVV vtype/vl entry state for every block in `mf`.
 * Shared verbatim by rv64_asm.c and rv64_encode.c so .s and .o stay 100% identical. */
static inline Rv64VState *rv64_vstate_compute_entry(const MFunc *mf, const uint32_t *blk_redir) {
    uint32_t nb = mf->blocks.len;
    if (nb == 0u) return NULL;
    Rv64VState *in_st  = (Rv64VState *)calloc(nb, sizeof(Rv64VState));
    Rv64VState *out_st = (Rv64VState *)calloc(nb, sizeof(Rv64VState));
    uint8_t    *in_init = (uint8_t *)calloc(nb, sizeof(uint8_t));
    uint8_t    *pinned_bot = (uint8_t *)calloc(nb, sizeof(uint8_t));
    if (!in_st || !out_st || !in_init || !pinned_bot) abort();

    pinned_bot[0] = 1u;
    in_init[0]    = 1u;
    for (uint32_t j = 0u; j < mf->jtables.len; ++j) {
        const MJTable *jt = &mf->jtables.data[j];
        if (jt->default_blk < nb) {
            uint32_t db = blk_redir ? blk_redir[jt->default_blk] : jt->default_blk;
            if (db < nb) { pinned_bot[db] = 1u; in_init[db] = 1u; }
        }
        for (uint32_t e = 0u; e < jt->num_entries; ++e) {
            uint32_t tb = jt->targets[e];
            if (tb < nb) {
                if (blk_redir) tb = blk_redir[tb];
                if (tb < nb) { pinned_bot[tb] = 1u; in_init[tb] = 1u; }
            }
        }
    }

    for (uint32_t iter = 0u; iter < nb * 2u + 4u; ++iter) {
        bool changed = false;
        for (uint32_t b = 0u; b < nb; ++b) {
            if (!in_init[b]) continue;
            Rv64VState st = in_st[b];
            const MBlock *blk = &mf->blocks.data[b];
            bool fallthrough = true;
            uint32_t succs[4];
            uint32_t nsucc = 0u;
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                const MInst *ins = &blk->insts.data[j];
                rv64_vstate_step_inst(mf, ins, &st);
                if (ins->op == MI_RV32_J) {
                    uint32_t tb = ins->ops[0].u.block_id;
                    if (blk_redir && tb < nb) tb = blk_redir[tb];
                    if (tb < nb && nsucc < 4u) succs[nsucc++] = tb;
                    fallthrough = false;
                } else if (ins->op == MI_RV32_BCC) {
                    uint32_t tb = ins->ops[3].u.block_id;
                    if (blk_redir && tb < nb) tb = blk_redir[tb];
                    if (tb < nb && nsucc < 4u) succs[nsucc++] = tb;
                } else if (ins->op == MI_RV32_RET || ins->op == MI_RV32_UNIMP ||
                           ins->op == MI_RV32_SWITCH_TBL) {
                    fallthrough = false;
                }
            }
            if (fallthrough && b + 1u < nb && nsucc < 4u) {
                uint32_t fb = blk_redir ? blk_redir[b + 1u] : (b + 1u);
                if (fb < nb) succs[nsucc++] = fb;
            }
            out_st[b] = st;
            for (uint32_t s = 0u; s < nsucc; ++s) {
                uint32_t tb = succs[s];
                if (pinned_bot[tb]) continue;
                if (!in_init[tb]) {
                    in_init[tb] = 1u;
                    in_st[tb]   = st;
                    changed     = true;
                } else if (in_st[tb].valid) {
                    if (!rv64_vstate_eq(&in_st[tb], &st)) {
                        rv64_vstate_reset(&in_st[tb]);
                        changed = true;
                    }
                }
            }
        }
        if (!changed) break;
    }

    for (uint32_t b = 0u; b < nb; ++b) {
        if (!in_init[b] || pinned_bot[b]) rv64_vstate_reset(&in_st[b]);
    }
    free(out_st);
    free(in_init);
    free(pinned_bot);
    return in_st;
}

#define RV64_BRANCH_RELAX_THRESHOLD 900u

/* Sound per-branch relaxation decision using conservative prefix-sum word offsets
 * blk_est_word[0..nb]. Uses identical logic in both rv64_asm.c and rv64_encode.c. */
static inline bool rv64_branch_needs_relax(const uint64_t *blk_est_word, uint32_t nb,
                                           uint32_t cur_blk, uint32_t tgt_blk,
                                           bool force_all) {
    if (force_all || !blk_est_word || cur_blk >= nb || tgt_blk >= nb) return true;
    uint64_t dist = (tgt_blk > cur_blk)
        ? (blk_est_word[tgt_blk] - blk_est_word[cur_blk])
        : (blk_est_word[cur_blk + 1u] - blk_est_word[tgt_blk]);
    return dist > RV64_BRANCH_RELAX_THRESHOLD;
}

/* RVV vector register mapping:
 *   RV32_FP(0..28) -> v1..v29 (allocatable vector regs, never v0)
 *   RV32_SCRATCH_FP0 (f29) -> v30
 *   RV32_SCRATCH_FP1 (f30) -> v31
 *   RV32_SCRATCH_FP2 (f31) -> v0 (dedicated RVV mask register) */
static inline uint32_t rv64_vnum(MPReg r) {
    return (rv32_reg_num(r) + 1u) & 31u;
}

static inline MPReg rv64_pick_gp_tmp(MPReg avoid0, MPReg avoid1) {
    if (RV32_SCRATCH_GP2 != avoid0 && RV32_SCRATCH_GP2 != avoid1) return RV32_SCRATCH_GP2;
    if (RV32_SCRATCH_GP1 != avoid0 && RV32_SCRATCH_GP1 != avoid1) return RV32_SCRATCH_GP1;
    return RV32_SCRATCH_GP0;
}

static inline bool rv64_inst_is_vec(const MInst *ins) {
    if (ins->op >= MI_VEC_LD && ins->op <= MI_VEC_ABI_COPY) return true;
    if ((ins->op == MI_COPY || ins->op == MI_RV32_FMV_RR) && ins->width >= 16u) return true;
    return false;
}

/* Pick t_res != {0, va, vb} and t_idx != {0, va, vb, t_res} for RVV vrgather.vv shuffle. */
static inline void rv64_pick_shuffle_tmps(uint32_t dst, uint32_t va, uint32_t vb,
                                          uint32_t *out_t_res, uint32_t *out_t_idx,
                                          bool *out_save_res, bool *out_save_idx) {
    uint32_t t_res = 0u, t_idx = 0u;
    bool save_res = false, save_idx = false;
    if (dst != 0u && dst != va && dst != vb) {
        t_res = dst;
    } else if (30u != va && 30u != vb) {
        t_res = 30u;
    } else if (31u != va && 31u != vb) {
        t_res = 31u;
    } else {
        for (uint32_t r = 1u; r < 30u; ++r) {
            if (r != dst && r != va && r != vb) { t_res = r; save_res = true; break; }
        }
    }
    if (31u != va && 31u != vb && 31u != t_res) {
        t_idx = 31u;
    } else if (30u != va && 30u != vb && 30u != t_res) {
        t_idx = 30u;
    } else {
        for (uint32_t r = 1u; r < 30u; ++r) {
            if (r != dst && r != va && r != vb && r != t_res) { t_idx = r; save_idx = true; break; }
        }
    }
    *out_t_res    = t_res;
    *out_t_idx    = t_idx;
    *out_save_res = save_res;
    *out_save_idx = save_idx;
}

/* Match 2-source interleave/deinterleave shuffle masks for register-only RVV lowering:
 *   kind 1 = uzp1 ([0,2,4,...]), 2 = uzp2 ([1,3,5,...]),
 *   kind 3 = zip1 ([0,n,1,n+1,...]), 4 = zip2 ([n/2,n+n/2,...]).
 * Handles eb in {1,2,4} at any VLEN (16/32/64B) and eb==8 at 16B (2 lanes). */
static inline bool rv64_match_interleave_shuffle(const MFunc *mf, const MInst *ins,
                                                 uint32_t *out_kind, uint32_t *out_eb,
                                                 uint32_t *out_lanes, bool *out_swap) {
    uint32_t nb     = (ins->width > 16u) ? (uint32_t)ins->width : 16u;
    uint32_t vbytes = pir_isel_vec_arr_mem_bytes(ins->arr);
    uint32_t lanes  = pir_isel_vec_arr_lanes(ins->arr);
    uint32_t eb     = pir_isel_vec_arr_elem_bytes(ins->arr);
    if (vbytes != nb || lanes < 2u || (lanes & 1u) != 0u || lanes > 64u) return false;
    if (eb != 1u && eb != 2u && eb != 4u && !(eb == 8u && lanes == 2u)) return false;

    uint8_t bmask[64];
    if (nb <= 16u) {
        uint64_t lo = (uint64_t)ins->ops[3].u.imm;
        uint64_t hi = (uint64_t)ins->ops[4].u.imm;
        for (uint32_t b = 0u; b < 8u; ++b) {
            bmask[b]      = (uint8_t)((lo >> (b * 8u)) & 0xFFu);
            bmask[8u + b] = (uint8_t)((hi >> (b * 8u)) & 0xFFu);
        }
    } else {
        const MVecShufMask *sm = &mf->vec_shuf_masks.data[ins->aux_id];
        for (uint32_t b = 0u; b < nb; ++b) bmask[b] = sm->bytes[b];
    }

    uint8_t lmask[64];
    for (uint32_t l = 0u; l < lanes; ++l) {
        uint8_t b0 = bmask[l * eb];
        uint32_t src_l = 0u;
        if (b0 < nb) {
            if ((b0 % eb) != 0u) return false;
            src_l = b0 / eb;
        } else if (b0 < 2u * nb) {
            if (((b0 - nb) % eb) != 0u) return false;
            src_l = lanes + (b0 - nb) / eb;
        } else {
            return false;
        }
        for (uint32_t k = 1u; k < eb; ++k) {
            if (bmask[l * eb + k] != (uint8_t)(b0 + k)) return false;
        }
        lmask[l] = (uint8_t)src_l;
    }

    uint32_t half = lanes >> 1u;
    bool uzp1_ab = true, uzp1_ba = true, uzp2_ab = true, uzp2_ba = true;
    bool zip1_ab = true, zip1_ba = true, zip2_ab = true, zip2_ba = true;
    for (uint32_t l = 0u; l < lanes; ++l) {
        uint8_t m = lmask[l];
        uint32_t u1  = 2u * l;
        uint32_t u1s = (u1 < lanes) ? (lanes + u1) : (u1 - lanes);
        uint32_t u2  = 2u * l + 1u;
        uint32_t u2s = (u2 < lanes) ? (lanes + u2) : (u2 - lanes);
        uint32_t k   = l >> 1u;
        uint32_t z1  = ((l & 1u) == 0u) ? k : (lanes + k);
        uint32_t z1s = ((l & 1u) == 0u) ? (lanes + k) : k;
        uint32_t z2  = ((l & 1u) == 0u) ? (half + k) : (lanes + half + k);
        uint32_t z2s = ((l & 1u) == 0u) ? (lanes + half + k) : (half + k);
        if (m != u1)  uzp1_ab = false;
        if (m != u1s) uzp1_ba = false;
        if (m != u2)  uzp2_ab = false;
        if (m != u2s) uzp2_ba = false;
        if (m != z1)  zip1_ab = false;
        if (m != z1s) zip1_ba = false;
        if (m != z2)  zip2_ab = false;
        if (m != z2s) zip2_ba = false;
    }

    uint32_t kind = 0u;
    bool swap = false;
    if (uzp1_ab || uzp1_ba)      { kind = 1u; swap = !uzp1_ab; }
    else if (uzp2_ab || uzp2_ba) { kind = 2u; swap = !uzp2_ab; }
    else if (zip1_ab || zip1_ba) { kind = 3u; swap = !zip1_ab; }
    else if (zip2_ab || zip2_ba) { kind = 4u; swap = !zip2_ab; }
    if (kind == 0u) return false;
    *out_kind  = kind;
    *out_eb    = eb;
    *out_lanes = lanes;
    *out_swap  = swap;
    return true;
}

/* Match register-only RVV slide/rotate/broadcast/identity shuffles:
 *   kind 1 = identity copy (sa = va or vb)
 *   kind 2 = single-lane broadcast/splat [c, c, ..., c] (sa, k = lane index)
 *   kind 3 = cyclic rotate or 2-source concat-slide [a[k..N-1], b[0..k-1]]
 *            (sa, sb, k in 1..N-1; e.g. [2,3,0,1], [1,2,3,0], [1,0], [4,5,6,7,0,1,2,3]).
 * Handles both full-width vectors (vbytes == nb) and 64-bit sub-vectors (vbytes == 8, nb == 16). */
static inline bool rv64_match_slide_shuffle(const MFunc *mf, const MInst *ins,
                                            uint32_t *out_kind, uint32_t *out_eb,
                                            uint32_t *out_lanes, uint32_t *out_k,
                                            bool *out_a_is_vb, bool *out_b_is_vb) {
    uint32_t nb     = (ins->width > 16u) ? (uint32_t)ins->width : 16u;
    uint32_t vbytes = pir_isel_vec_arr_mem_bytes(ins->arr);
    uint32_t lanes  = pir_isel_vec_arr_lanes(ins->arr);
    uint32_t eb     = pir_isel_vec_arr_elem_bytes(ins->arr);
    if (!(vbytes == nb || (vbytes == 8u && nb == 16u))) return false;
    if (lanes < 2u || lanes > 64u) return false;
    if (eb != 1u && eb != 2u && eb != 4u && eb != 8u) return false;

    uint8_t bmask[64];
    if (nb <= 16u) {
        uint64_t lo = (uint64_t)ins->ops[3].u.imm;
        uint64_t hi = (uint64_t)ins->ops[4].u.imm;
        for (uint32_t b = 0u; b < 8u; ++b) {
            bmask[b]      = (uint8_t)((lo >> (b * 8u)) & 0xFFu);
            bmask[8u + b] = (uint8_t)((hi >> (b * 8u)) & 0xFFu);
        }
    } else {
        const MVecShufMask *sm = &mf->vec_shuf_masks.data[ins->aux_id];
        for (uint32_t b = 0u; b < nb; ++b) bmask[b] = sm->bytes[b];
    }

    uint8_t lmask[64];
    for (uint32_t l = 0u; l < lanes; ++l) {
        uint8_t b0 = bmask[l * eb];
        uint32_t src_l = 0u;
        if (b0 < vbytes) {
            if ((b0 % eb) != 0u) return false;
            src_l = b0 / eb;
        } else if (b0 >= nb && b0 < nb + vbytes) {
            if (((b0 - nb) % eb) != 0u) return false;
            src_l = lanes + (b0 - nb) / eb;
        } else {
            return false;
        }
        for (uint32_t j = 1u; j < eb; ++j) {
            if (bmask[l * eb + j] != (uint8_t)(b0 + j)) return false;
        }
        lmask[l] = (uint8_t)src_l;
    }

    /* Kind 1: identity copy of va or vb */
    bool id_a = true, id_b = true;
    for (uint32_t l = 0u; l < lanes; ++l) {
        if (lmask[l] != l) id_a = false;
        if (lmask[l] != lanes + l) id_b = false;
    }
    if (id_a || id_b) {
        *out_kind    = 1u;
        *out_eb      = eb;
        *out_lanes   = lanes;
        *out_k       = 0u;
        *out_a_is_vb = id_b;
        *out_b_is_vb = id_b;
        return true;
    }

    /* Kind 2: single-lane broadcast/splat [c, c, ..., c] */
    bool all_eq = true;
    for (uint32_t l = 1u; l < lanes; ++l) {
        if (lmask[l] != lmask[0]) { all_eq = false; break; }
    }
    if (all_eq) {
        bool is_vb = (lmask[0] >= lanes);
        *out_kind    = 2u;
        *out_eb      = eb;
        *out_lanes   = lanes;
        *out_k       = is_vb ? ((uint32_t)lmask[0] - lanes) : (uint32_t)lmask[0];
        *out_a_is_vb = is_vb;
        *out_b_is_vb = is_vb;
        return true;
    }

    /* Kind 3: cyclic rotation or 2-source concat-slide [sa[k..N-1], sb[0..k-1]] */
    uint32_t k = (uint32_t)lmask[0] % lanes;
    if (k > 0u && k < lanes) {
        bool a_is_vb = (lmask[0] >= lanes);
        uint32_t base_a = a_is_vb ? lanes : 0u;
        bool b_is_vb = (lmask[lanes - k] >= lanes);
        uint32_t base_b = b_is_vb ? lanes : 0u;
        bool ok = true;
        for (uint32_t l = 0u; l < lanes - k; ++l) {
            if (lmask[l] != base_a + k + l) { ok = false; break; }
        }
        for (uint32_t l = lanes - k; ok && l < lanes; ++l) {
            if (lmask[l] != base_b + (l - (lanes - k))) { ok = false; break; }
        }
        if (ok) {
            *out_kind    = 3u;
            *out_eb      = eb;
            *out_lanes   = lanes;
            *out_k       = k;
            *out_a_is_vb = a_is_vb;
            *out_b_is_vb = b_is_vb;
            return true;
        }
    }

    return false;
}

/* Conservative upper bound on 32-bit instruction words emitted for `ins`. */
static inline uint32_t rv64_max_inst_words(const MInst *ins) {
    switch ((unsigned)ins->op) {
        case MI_NOP:
            return 0u;
        case MI_RV32_ATOMIC_RMW:
        case MI_RV32_ATOMIC_CAS:
            return 32u;
        case MI_RV32_SWITCH_TBL:
            return 12u;
        case MI_RV32_LI: {
            int64_t v = ins->ops[1].u.imm;
            if (v >= -2048 && v <= 2047) return 1u;
            if (v >= INT32_MIN && v <= INT32_MAX) return 2u;
            return 8u;
        }
        case MI_RV32_SYM_ADDR: {
            int64_t off = ins->ops[1].u.sym.offset;
            if (off == 0) return 2u;
            if (off >= -2048 && off <= 2047) return 3u;
            return 11u;
        }
        case MI_RV32_TLS_ADDR:
        case MI_RV32_CALL:
            return 3u;
        case MI_RV32_MV:
            return (ins->op_count == 5u) ? 9u : 1u;
        case MI_RV32_BCC:
            return 2u;
        case MI_VEC_LD:
        case MI_VEC_ST: {
            int64_t d = ins->ops[2].u.imm;
            uint32_t base_w = (d == 0) ? 3u : (d >= -2048 && d <= 2047) ? 4u : 12u;
            if (ins->op_count >= 4u) base_w += 9u; /* li64 stride */
            return base_w;
        }
        case MI_VEC_SHUFFLE:
            return 28u;
        case MI_VEC_FCMP:
            return 16u;
        case MI_VEC_INSERT:
            return 12u;
        case MI_VEC_EXTRACT:
            return 8u;
        case MI_VEC_CMP:
        case MI_VEC_SELECT:
            return 6u;
        case MI_VEC_CVT:
        case MI_VEC_WMACC:
        case MI_VEC_FROM_GP:
        case MI_VEC_TO_GP:
            return 5u;
        case MI_VEC_ZERO:
        case MI_VEC_SPLAT:
        case MI_VEC_ADD:  case MI_VEC_SUB:  case MI_VEC_MUL:  case MI_VEC_NEG:
        case MI_VEC_AND:  case MI_VEC_OR:   case MI_VEC_XOR:
        case MI_VEC_SHL:  case MI_VEC_SHR:  case MI_VEC_SAR:
        case MI_VEC_FADD: case MI_VEC_FSUB: case MI_VEC_FMUL: case MI_VEC_FMA:
        case MI_VEC_FDIV: case MI_VEC_FNEG: case MI_VEC_FABS: case MI_VEC_FSQRT:
            return 3u;
        default:
            return 1u;
    }
}

/* ---- Shared RVV 1.0 Binop / Compare Descriptor Tables ---- */

typedef struct {
    const char *mnem;
    uint8_t     f6;
    uint8_t     f3;
} Rv64VecBinopDesc;

static inline Rv64VecBinopDesc rv64_vec_binop_desc(MOpcode op) {
    switch ((unsigned)op) {
        case MI_VEC_ADD:  return (Rv64VecBinopDesc){ "vadd.vv",  0x00u, 0u };
        case MI_VEC_SUB:  return (Rv64VecBinopDesc){ "vsub.vv",  0x02u, 0u };
        case MI_VEC_MUL:  return (Rv64VecBinopDesc){ "vmul.vv",  0x25u, 2u };
        case MI_VEC_AND:  return (Rv64VecBinopDesc){ "vand.vv",  0x09u, 0u };
        case MI_VEC_OR:   return (Rv64VecBinopDesc){ "vor.vv",   0x0Au, 0u };
        case MI_VEC_XOR:  return (Rv64VecBinopDesc){ "vxor.vv",  0x0Bu, 0u };
        case MI_VEC_SHL:  return (Rv64VecBinopDesc){ "vsll.vv",  0x25u, 0u };
        case MI_VEC_SHR:  return (Rv64VecBinopDesc){ "vsrl.vv",  0x28u, 0u };
        case MI_VEC_SAR:  return (Rv64VecBinopDesc){ "vsra.vv",  0x29u, 0u };
        case MI_VEC_FADD: return (Rv64VecBinopDesc){ "vfadd.vv", 0x00u, 1u };
        case MI_VEC_FSUB: return (Rv64VecBinopDesc){ "vfsub.vv", 0x02u, 1u };
        case MI_VEC_FMUL: return (Rv64VecBinopDesc){ "vfmul.vv", 0x24u, 1u };
        default:          return (Rv64VecBinopDesc){ "vfdiv.vv", 0x20u, 1u };
    }
}

static inline Rv64VecBinopDesc rv64_vec_int_vx_desc(MOpcode op, uint32_t aux_id) {
    switch ((unsigned)op) {
        case MI_VEC_ADD: return (Rv64VecBinopDesc){ "vadd.vx",  0x00u, 4u };
        case MI_VEC_SUB: return (aux_id == 1u)
                              ? (Rv64VecBinopDesc){ "vrsub.vx", 0x03u, 4u }
                              : (Rv64VecBinopDesc){ "vsub.vx",  0x02u, 4u };
        case MI_VEC_MUL: return (Rv64VecBinopDesc){ "vmul.vx",  0x25u, 6u };
        case MI_VEC_AND: return (Rv64VecBinopDesc){ "vand.vx",  0x09u, 4u };
        case MI_VEC_OR:  return (Rv64VecBinopDesc){ "vor.vx",   0x0Au, 4u };
        case MI_VEC_XOR: return (Rv64VecBinopDesc){ "vxor.vx",  0x0Bu, 4u };
        case MI_VEC_SHL: return (Rv64VecBinopDesc){ "vsll.vx",  0x25u, 4u };
        case MI_VEC_SHR: return (Rv64VecBinopDesc){ "vsrl.vx",  0x28u, 4u };
        default:         return (Rv64VecBinopDesc){ "vsra.vx",  0x29u, 4u };
    }
}

static inline Rv64VecBinopDesc rv64_vec_int_vi_desc(MOpcode op, uint32_t aux_id, bool *out_uimm) {
    if (out_uimm) *out_uimm = false;
    switch ((unsigned)op) {
        case MI_VEC_ADD: return (Rv64VecBinopDesc){ "vadd.vi",  0x00u, 3u };
        case MI_VEC_SUB: (void)aux_id; return (Rv64VecBinopDesc){ "vrsub.vi", 0x03u, 3u };
        case MI_VEC_AND: return (Rv64VecBinopDesc){ "vand.vi",  0x09u, 3u };
        case MI_VEC_OR:  return (Rv64VecBinopDesc){ "vor.vi",   0x0Au, 3u };
        case MI_VEC_XOR: return (Rv64VecBinopDesc){ "vxor.vi",  0x0Bu, 3u };
        case MI_VEC_SHL: if (out_uimm) *out_uimm = true; return (Rv64VecBinopDesc){ "vsll.vi", 0x25u, 3u };
        case MI_VEC_SHR: if (out_uimm) *out_uimm = true; return (Rv64VecBinopDesc){ "vsrl.vi", 0x28u, 3u };
        default:         if (out_uimm) *out_uimm = true; return (Rv64VecBinopDesc){ "vsra.vi", 0x29u, 3u };
    }
}

typedef struct {
    const char *mnem;
    uint8_t     f6;
    bool        swap;
    bool        inv;
} Rv64VecCmpDesc;

static inline Rv64VecCmpDesc rv64_vec_icmp_desc(MCond cc) {
    switch ((unsigned)cc) {
        case MCOND_EQ: return (Rv64VecCmpDesc){ "vmseq.vv",  0x18u, false, false };
        case MCOND_NE: return (Rv64VecCmpDesc){ "vmsne.vv",  0x19u, false, false };
        case MCOND_LT: return (Rv64VecCmpDesc){ "vmslt.vv",  0x1Bu, false, false };
        case MCOND_LE: return (Rv64VecCmpDesc){ "vmsle.vv",  0x1Du, false, false };
        case MCOND_GT: return (Rv64VecCmpDesc){ "vmslt.vv",  0x1Bu, true,  false };
        case MCOND_GE: return (Rv64VecCmpDesc){ "vmsle.vv",  0x1Du, true,  false };
        case MCOND_CC: return (Rv64VecCmpDesc){ "vmsltu.vv", 0x1Au, false, false };
        case MCOND_LS: return (Rv64VecCmpDesc){ "vmsleu.vv", 0x1Cu, false, false };
        case MCOND_HI: return (Rv64VecCmpDesc){ "vmsltu.vv", 0x1Au, true,  false };
        case MCOND_CS: return (Rv64VecCmpDesc){ "vmsleu.vv", 0x1Cu, true,  false };
        default:       return (Rv64VecCmpDesc){ "vmseq.vv",  0x18u, false, false };
    }
}

static inline Rv64VecCmpDesc rv64_vec_fcmp_desc(MCond cc, bool unord) {
    if (!unord) {
        switch ((unsigned)cc) {
            case MCOND_EQ: return (Rv64VecCmpDesc){ "vmfeq.vv", 0x18u, false, false };
            case MCOND_LT: return (Rv64VecCmpDesc){ "vmflt.vv", 0x1Bu, false, false };
            case MCOND_LE: return (Rv64VecCmpDesc){ "vmfle.vv", 0x19u, false, false };
            case MCOND_GT: return (Rv64VecCmpDesc){ "vmflt.vv", 0x1Bu, true,  false };
            case MCOND_GE: return (Rv64VecCmpDesc){ "vmfle.vv", 0x19u, true,  false };
            default:       return (Rv64VecCmpDesc){ "vmfeq.vv", 0x18u, false, false };
        }
    }
    switch ((unsigned)cc) {
        case MCOND_NE: return (Rv64VecCmpDesc){ "vmfne.vv", 0x1Cu, false, false };
        case MCOND_LT: return (Rv64VecCmpDesc){ "vmfle.vv", 0x19u, true,  true  }; /* !OGE */
        case MCOND_LE: return (Rv64VecCmpDesc){ "vmflt.vv", 0x1Bu, true,  true  }; /* !OGT */
        case MCOND_GT: return (Rv64VecCmpDesc){ "vmfle.vv", 0x19u, false, true  }; /* !OLE */
        case MCOND_GE: return (Rv64VecCmpDesc){ "vmflt.vv", 0x1Bu, false, true  }; /* !OLT */
        default:       return (Rv64VecCmpDesc){ "vmfne.vv", 0x1Cu, false, false };
    }
}

#endif /* PIR_BACKEND_RV64_INTERNAL_H */

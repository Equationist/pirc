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
        case MI_RV32_BCC:
            return 2u;
        case MI_VEC_LD:
        case MI_VEC_ST: {
            int64_t d = ins->ops[2].u.imm;
            if (d == 0) return 3u;
            if (d >= -2048 && d <= 2047) return 4u;
            return 12u;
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
            return 5u;
        case MI_VEC_CVT:
        case MI_VEC_FROM_GP:
        case MI_VEC_TO_GP:
            return 4u;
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

#endif /* PIR_BACKEND_RV64_INTERNAL_H */

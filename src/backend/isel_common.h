/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

#ifndef PIR_BACKEND_ISEL_COMMON_H
#define PIR_BACKEND_ISEL_COMMON_H

#include <stdbool.h>
#include <stdint.h>

#include "backend/mir.h"
#include "ir/ir.h"

/* =========================================================================
 * Immediate Evaluation
 * ========================================================================= */

uint64_t pir_isel_eval_imm_u64(const PirOperand *op);

static inline uint32_t pir_isel_eval_imm_u32(const PirOperand *op) {
    return (uint32_t)(pir_isel_eval_imm_u64(op) & 0xFFFFFFFFu);
}

static inline uint16_t pir_isel_eval_imm_u16(const PirOperand *op) {
    return (uint16_t)(pir_isel_eval_imm_u64(op) & 0xFFFFu);
}

/* =========================================================================
 * Float-to-Integer Mode & Exact IEEE-754 f64 Bounds (Single Source of Truth)
 * ========================================================================= */

typedef enum {
    PIR_FPTOI_SAT = 0,    /* Default (flagless or [sat]): NaN->0, clamp to [sat_min, sat_max] */
    PIR_FPTOI_TRAP,       /* [trap]: trap on NaN or truncated value outside [min, max] */
    PIR_FPTOI_UNSAFE      /* [unsafe]: raw hardware conversion */
} PirFptoiMode;

typedef struct {
    uint64_t lo_f64_bits; /* Exact IEEE-754 f64 lower bound (excl if !lo_use_lt, incl if lo_use_lt) */
    uint64_t hi_f64_bits; /* Exact IEEE-754 f64 exclusive upper bound (out-of-range when x >= hi) */
    bool     lo_use_lt;   /* true => out-of-range when x < lo (signed i64 -2^63); false => x <= lo */
    uint64_t sat_min;     /* Sign-extended saturated minimum (0 for unsigned) */
    uint64_t sat_max;     /* Saturated maximum */
} PirFptoiBounds;

PirFptoiMode   pir_isel_fptoi_mode(uint32_t inst_flags);
PirFptoiBounds pir_isel_fptoi_bounds(bool is_signed, uint8_t dst_width);

/* =========================================================================
 * Comparison Opcode -> MCond Tables
 * ========================================================================= */

MCond pir_isel_icmp_to_mcond(PirOpcode op);
/* Maps PIR_OP_FCMP_* to (MCond, *out_unord: 0 = ordered, 1 = unordered). */
MCond pir_isel_fcmp_to_mcond(PirOpcode op, uint32_t *out_unord);

/* =========================================================================
 * Call Signature & Multi-Return Helpers
 * ========================================================================= */

typedef struct {
    bool                  is_ind;
    uint32_t              nargs;
    bool                  is_variadic;
    uint32_t              fixed_count;
    const PirParamDecl   *params;
    uint32_t              param_count;
    const PirCabiRetInfo *cabi_ret;
    const PirFunction    *callee_fn;
} PirCallSigInfo;

void     pir_isel_collect_call_sig(const PirModule *mod, const PirInst *inst,
                                   PirCallSigInfo *out);
uint64_t pir_isel_compute_multi_ret_offsets(const PirCabiRetInfo *cr,
                                            uint8_t ptr_bytes,
                                            uint64_t out_offs[8]);

/* =========================================================================
 * Parallel-Copy Branch Argument Lowering
 * ========================================================================= */

typedef MVReg (*PirIselMatOpFn)(void *ctx, const PirOperand *op, uint32_t loc);

void     pir_isel_emit_branch_pcopy(MFunc *mf, const PirFunction *fn, uint32_t cur_mblk,
                                    const MVReg *val_vreg, const PirBranchTarget *bt,
                                    uint32_t loc, PirIselMatOpFn mat_op, void *mat_ctx);

uint32_t pir_isel_resolve_edge_target(MFunc *mf, const PirFunction *fn,
                                      const uint32_t *blk_map, uint32_t *cur_mblk,
                                      const MVReg *val_vreg, const PirBranchTarget *bt,
                                      MOpcode jmp_op, uint32_t loc,
                                      PirIselMatOpFn mat_op, void *mat_ctx);

/* =========================================================================
 * Shared Frame Lowering Utilities
 * ========================================================================= */

static inline uint64_t pir_frame_align_up_u64(uint64_t v, uint64_t a) {
    if (a <= 1u) return v;
    return (v + (a - 1u)) & ~(a - 1u);
}

static inline uint32_t pir_frame_popcount_u32(uint32_t x) {
    uint32_t c = 0u;
    while (x != 0u) {
        c += (x & 1u);
        x >>= 1u;
    }
    return c;
}

void pir_frame_layout_slots_neg(MFunc *mf, uint64_t *cur_depth);

#endif /* PIR_BACKEND_ISEL_COMMON_H */

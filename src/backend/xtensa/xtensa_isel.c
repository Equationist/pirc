/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

/*
 * Xtensa (32-bit Little-Endian, Call0 ABI, soft-float) Instruction Selection (LIR -> MIR).
 *
 * Reuses MI_RV32_* integer/branch/call/atomic MIR opcodes with Xtensa physical registers
 * (XT_A2..XT_A7 args/rets, XT_A12..XT_A14 callee-saved, XT_FP=a15, XT_SP=a1, XT_RA=a0).
 *
 * Preconditions enforced by middle-end lowering & LIR verifier:
 *   - ptr_bytes == 4, max_int_bits == 32, max_simd_bits == 0, has_hw_fp == false
 *   - No f32/f64, no i64, no i128, no vectors, no aggregates, no HIR ops
 *   - Bitops, mul_wide, ovf ops, add_carry/sub_borrow already legalized
 */

#include "analysis/cfg.h"
#include "backend/backend.h"
#include "backend/isel_common.h"
#include "lower/lower.h"
#include "opt/opt.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>

#define XT_MAX_LOOP_SR_PTRS 4u

typedef struct {
    PirInstId  ptr_iid;     /* PIR_OP_PTR_ADD instruction being strength-reduced */
    PirInstId  mul_iid;     /* optional PIR_OP_MUL(iv, inv) if single-use */
    PirInstId  shl_iid;     /* optional PIR_OP_SHL(..., sh) if single-use */
    PirOperand base_op;     /* loop-invariant base pointer */
    bool       has_mul_inv; /* stride = inv << sh (else stride = 1 << sh) */
    PirOperand inv_op;      /* loop-invariant multiplier */
    uint8_t    shift;       /* 0..3 */
    MVReg      ptr_vreg;    /* loop-carried pointer IV vreg */
    MVReg      stride_vreg; /* loop-invariant stride vreg (if has_mul_inv) */
} XtPtrSR;

typedef struct {
    bool       active;
    uint32_t   hdr_blk;
    uint32_t   back_blk;      /* hdr_blk itself, or 1-inst trampoline block */
    bool       exit_on_true;  /* true if BR jumps to exit on cond==true */
    uint32_t   iv_param_idx;  /* index in hdr_blk->params */
    PirValueId iv_val;
    PirInstId  inc_iid;       /* add(iv, 1) */
    PirInstId  ext_iid;       /* optional zext(trunc(inc)) */
    PirInstId  trunc_iid;     /* optional trunc(inc) */
    PirInstId  cmp_iid;       /* loop exit cmp */
    PirInstId  br_iid;        /* loop exit br */
    bool       countdown;     /* true if iv replaced by countdown rem = bound - 1 */
    PirOperand bound_op;
    MVReg      rem_vreg;      /* loop-carried countdown register */
    uint32_t   num_ptrs;
    XtPtrSR    ptrs[XT_MAX_LOOP_SR_PTRS];
} XtLoopSR;

typedef struct {
    const PirModule     *mod;
    const PirFunction   *fn;
    const PirTargetSpec *target;
    MFunc               *mf;
    PirDiag             *diag;
    bool                 ok;

    MVReg    *val_vreg;
    uint32_t *alloca_slot;
    uint32_t *blk_map;
    uint32_t  cur_mblk;
    uint32_t  cur_pblk;
    MVReg     multi_ret_vreg;

    /* O(N) fusion & value-use metadata */
    PirInstId *val_def_inst;
    uint32_t  *val_def_blk;
    uint32_t  *val_uses;
    uint8_t   *inst_fused;
    uint8_t   *is_fusion_root;
    uint8_t   *load_signed_ext;

    /* Demand-width, range, bool, rotr32, select-bit, and loop-SR metadata */
    uint8_t    *val_demand_bytes;
    uint8_t    *val_nonneg;
    uint8_t    *val_is_bool;
    uint8_t    *or_rotr_sh;
    PirValueId *or_rotr_src;
    uint8_t    *sel_bit_k;     /* 1 + bit_idx (0..31) if SELECT(CMP_NE/EQ(AND(x, 1<<k), 0), ...) */
    uint8_t    *sel_bit_inv;   /* 1 if CMP_EQ (swap tv/fv) */
    PirValueId *sel_bit_x;
    uint8_t    *sel_xor_opt;   /* 1 if tv == XOR(fv, C) */
    PirOperand *sel_xor_c;
    XtLoopSR   *blk_sr;        /* [fn->blocks.len] */
    uint8_t    *inst_sr_ptr;   /* 1 + idx in blk_sr[b].ptrs if PTR_ADD is strength-reduced */

    /* Per-block div/rem deduplication & quotient reuse */
    uint32_t   div_chk_blk;
    PirValueId div_chk_val;
    uint32_t   last_div_blk;
    PirValueId last_div_a;
    PirValueId last_div_b;
    MVReg      last_div_q;
    uint8_t    last_div_w;
    bool       last_div_signed;
} XtISelCtx;

static uint8_t xt_val_width(PirType ty) {
    if (ty.kind == PIR_TYPE_SCALAR) {
        switch (ty.u.scalar) {
            case PIR_SCALAR_I8:  return 1u;
            case PIR_SCALAR_I16: return 2u;
            case PIR_SCALAR_I32: case PIR_SCALAR_F32: case PIR_SCALAR_PTR:
            case PIR_SCALAR_VOID: case PIR_SCALAR_I64: case PIR_SCALAR_I128:
            case PIR_SCALAR_F64: case PIR_SCALAR_IPTR: case PIR_SCALAR_F16: case PIR_SCALAR_VALIST:
                return 4u;
        }
    }
    return 4u;
}

static void emit(XtISelCtx *c, MInst ins) {
    mblock_push(&c->mf->blocks.data[c->cur_mblk], ins);
}

static MVReg new_gp(XtISelCtx *c) {
    return mfunc_new_vreg(c->mf, MREG_CLASS_GP, 4u);
}

static void emit_li(XtISelCtx *c, MVReg dst, uint32_t val, uint32_t loc) {
    emit(c, minst_make_2(MI_RV32_LI, 4u, loc, mop_vreg_def(dst), mop_imm((int64_t)(int32_t)val)));
}

static void emit_copy(XtISelCtx *c, MVReg dst, MVReg src, uint32_t loc) {
    emit(c, minst_make_2(MI_COPY, 4u, loc, mop_vreg_def(dst), mop_vreg_use(src)));
}

static void emit_bin(XtISelCtx *c, MOpcode op, MVReg d, MVReg a, MVReg b, uint32_t loc) {
    emit(c, minst_make_3(op, 4u, loc, mop_vreg_def(d), mop_vreg_use(a), mop_vreg_use(b)));
}

static void emit_shi(XtISelCtx *c, MOpcode op, MVReg d, MVReg a, int64_t sh, uint32_t loc) {
    emit(c, minst_make_3(op, 4u, loc, mop_vreg_def(d), mop_vreg_use(a), mop_imm(sh)));
}

static bool xt_is_extui_mask(uint32_t mask) {
    return mask >= 1u && mask <= 0xFFFFu && (mask & (mask + 1u)) == 0u;
}

static bool xt_mem_disp_fits(int32_t disp, uint8_t w) {
    if (disp < 0) return false;
    if (w == 1u) return disp <= 255;
    if (w == 2u) return disp <= 510 && (disp & 1) == 0;
    return disp <= 1020 && (disp & 3) == 0;
}

static bool xt_op_is_zero_for_w(const PirOperand *op, uint8_t w) {
    if (op->kind != PIR_OPER_IMM_INT) return false;
    uint32_t v = pir_isel_eval_imm_u32(op);
    if (w == 1u) v &= 0xFFu;
    else if (w == 2u) v &= 0xFFFFu;
    return v == 0u;
}

static void emit_ext(XtISelCtx *c, MVReg dst, MVReg src, uint8_t from_w, bool is_signed, uint32_t loc) {
    if (from_w >= 4u) {
        emit_copy(c, dst, src, loc);
        return;
    }
    int64_t sh = (from_w == 1u) ? 24 : 16;
    if (is_signed) {
        MVReg t = new_gp(c);
        emit_shi(c, MI_RV32_SLLI, t, src, sh, loc);
        emit_shi(c, MI_RV32_SRAI, dst, t, sh, loc);
    } else {
        uint32_t mask = (from_w == 1u) ? 0xFFu : 0xFFFFu;
        emit_shi(c, MI_RV32_ANDI, dst, src, (int64_t)(uint64_t)mask, loc);
    }
}

static void lookup_symbol_meta(const PirModule *mod, const char *name,
                               bool *out_is_func, bool *out_is_tls) {
    PirSymMeta sm = pir_isel_lookup_sym(mod, name);
    *out_is_func = sm.is_func; *out_is_tls = sm.is_tls;
}

static void emit_sym_addr(XtISelCtx *c, MVReg dst, const char *name, int64_t offset, uint32_t loc) {
    bool is_func = false, is_tls = false;
    lookup_symbol_meta(c->mod, name, &is_func, &is_tls);
    MVReg base = (is_func && offset != 0) ? new_gp(c) : dst;
    emit(c, minst_make_2(MI_RV32_SYM_ADDR, 4u, loc,
        mop_vreg_def(base), mop_sym(name, is_func ? 0 : offset, is_func, is_tls, false)));
    if (is_func && offset != 0) {
        emit_shi(c, MI_RV32_ADDI, dst, base, offset, loc);
    }
}

static bool xt_is_already_zext_subword(const XtISelCtx *c, const PirOperand *op, uint8_t w) {
    if (w != 1u && w != 2u) return false;
    uint32_t mask = (w == 1u) ? 0xFFu : 0xFFFFu;
    if (op->kind == PIR_OPER_IMM_INT) {
        return pir_isel_eval_imm_u32(op) <= mask;
    }
    if (op->kind != PIR_OPER_VAL || !c->val_def_inst) return false;
    PirInstId diid = c->val_def_inst[op->u.val];
    if (diid == PIR_INVALID_ID) return false;
    const PirInst *d = &c->fn->insts.data[diid];
    switch ((unsigned)d->op) {
        case PIR_OP_LOAD:
            return xt_val_width(d->ty) <= w && (!c->load_signed_ext || !c->load_signed_ext[diid]);
        case PIR_OP_ATOMIC_LOAD:
            return xt_val_width(d->ty) <= w;
        case PIR_OP_CMP_EQ:   case PIR_OP_CMP_NE:
        case PIR_OP_CMP_LT_S: case PIR_OP_CMP_LE_S: case PIR_OP_CMP_GT_S: case PIR_OP_CMP_GE_S:
        case PIR_OP_CMP_LT_U: case PIR_OP_CMP_LE_U: case PIR_OP_CMP_GT_U: case PIR_OP_CMP_GE_U:
            return true;
        case PIR_OP_ZEXT:
            return xt_val_width(d->operands[0].type) <= w;
        case PIR_OP_AND:
            if (d->operands[1].kind == PIR_OPER_IMM_INT &&
                pir_isel_eval_imm_u32(&d->operands[1]) <= mask) {
                return true;
            }
            if (d->operands[0].kind == PIR_OPER_IMM_INT &&
                pir_isel_eval_imm_u32(&d->operands[0]) <= mask) {
                return true;
            }
            return false;
        case PIR_OP_CONST:
            return d->operands[0].kind == PIR_OPER_IMM_INT &&
                   pir_isel_eval_imm_u32(&d->operands[0]) <= mask;
        default:
            return false;
    }
}

static bool xt_is_already_sext_subword(const XtISelCtx *c, const PirOperand *op, uint8_t w) {
    if (w != 1u && w != 2u) return false;
    if (op->kind != PIR_OPER_VAL || !c->val_def_inst || !c->load_signed_ext) return false;
    PirInstId diid = c->val_def_inst[op->u.val];
    if (diid == PIR_INVALID_ID) return false;
    const PirInst *d = &c->fn->insts.data[diid];
    return d->op == PIR_OP_LOAD && c->load_signed_ext[diid] != 0u && xt_val_width(d->ty) == w;
}

static bool xt_resolve_mem_addr(const XtISelCtx *c, const PirOperand *ptr_op, uint8_t w,
                                uint32_t *out_slot, const PirOperand **out_base_op,
                                int64_t *out_disp) {
    *out_slot    = UINT32_MAX;
    *out_base_op = ptr_op;
    *out_disp    = 0;
    if (ptr_op->kind != PIR_OPER_VAL || !c->val_def_inst) return false;
    PirInstId diid = c->val_def_inst[ptr_op->u.val];
    if (diid == PIR_INVALID_ID) return false;
    const PirInst *d = &c->fn->insts.data[diid];
    if (d->op == PIR_OP_ALLOCA_PTR && c->alloca_slot && c->alloca_slot[diid] != UINT32_MAX) {
        *out_slot = c->alloca_slot[diid];
        *out_disp = 0;
        return true;
    }
    if (d->op == PIR_OP_PTR_ADD && d->operands[0].kind == PIR_OPER_VAL &&
        d->operands[1].kind == PIR_OPER_IMM_INT) {
        int32_t imm = (int32_t)pir_isel_eval_imm_u32(&d->operands[1]);
        if (xt_mem_disp_fits(imm, w)) {
            PirInstId biid = c->val_def_inst[d->operands[0].u.val];
            if (biid != PIR_INVALID_ID && c->fn->insts.data[biid].op == PIR_OP_ALLOCA_PTR &&
                c->alloca_slot && c->alloca_slot[biid] != UINT32_MAX) {
                *out_slot = c->alloca_slot[biid];
                *out_disp = (int64_t)imm;
                return true;
            }
            *out_base_op = &d->operands[0];
            *out_disp    = (int64_t)imm;
            return true;
        }
    }
    return false;
}

static bool xt_eval_const_u32(const XtISelCtx *c, const PirOperand *op, uint32_t *out) {
    if (op->kind == PIR_OPER_IMM_INT) {
        *out = pir_isel_eval_imm_u32(op);
        return true;
    }
    if (op->kind == PIR_OPER_VAL && c->val_def_inst && op->u.val < c->fn->values.len) {
        PirInstId diid = c->val_def_inst[op->u.val];
        if (diid != PIR_INVALID_ID) {
            const PirInst *d = &c->fn->insts.data[diid];
            if (d->op == PIR_OP_CONST && d->operands[0].kind == PIR_OPER_IMM_INT) {
                *out = pir_isel_eval_imm_u32(&d->operands[0]);
                return true;
            }
        }
    }
    return false;
}

static bool xt_op_is_nonneg_i32(const XtISelCtx *c, const PirOperand *op) {
    uint32_t cv = 0u;
    if (xt_eval_const_u32(c, op, &cv)) return cv <= 0x7FFFFFFFu;
    if (op->kind == PIR_OPER_VAL && c->val_nonneg && op->u.val < c->fn->values.len) {
        return c->val_nonneg[op->u.val] != 0u;
    }
    return false;
}

static bool xt_op_fits_uwidth(const XtISelCtx *c, const PirOperand *op, uint8_t w) {
    if (w >= 4u) return xt_op_is_nonneg_i32(c, op);
    uint32_t mask = (w == 1u) ? 0xFFu : 0xFFFFu;
    uint32_t cv = 0u;
    if (xt_eval_const_u32(c, op, &cv)) return cv <= mask;
    return xt_is_already_zext_subword(c, op, w);
}

static void xt_demand_add(uint8_t *dem, uint32_t nv, const PirOperand *op, uint8_t need, bool *changed) {
    if (op->kind == PIR_OPER_VAL && op->u.val < nv && need > dem[op->u.val]) {
        dem[op->u.val] = need;
        *changed = true;
    }
}

static void xt_analyze_demand_and_ranges(XtISelCtx *c) {
    const PirFunction *fn = c->fn;
    uint32_t nv = fn->values.len;
    uint32_t nb = fn->blocks.len;

    c->val_demand_bytes = (uint8_t *)calloc((size_t)nv + 1u, sizeof(uint8_t));
    c->val_nonneg       = (uint8_t *)calloc((size_t)nv + 1u, sizeof(uint8_t));
    c->val_is_bool      = (uint8_t *)calloc((size_t)nv + 1u, sizeof(uint8_t));
    if (!c->val_demand_bytes || !c->val_nonneg || !c->val_is_bool) abort();

    /* 1. Forward pass for val_nonneg and val_is_bool. */
    for (uint32_t b = 0u; b < nb; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            const PirInst *inst = &fn->insts.data[iid];
            if (inst->results[0] == PIR_INVALID_ID || inst->results[0] >= nv) continue;
            PirValueId rv = inst->results[0];
            switch ((unsigned)inst->op) {
                case PIR_OP_CONST: {
                    uint32_t cv = 0u;
                    if (inst->operands[0].kind == PIR_OPER_IMM_INT) {
                        cv = pir_isel_eval_imm_u32(&inst->operands[0]);
                        if (cv <= 0x7FFFFFFFu) c->val_nonneg[rv] = 1u;
                        if (cv <= 1u) c->val_is_bool[rv] = 1u;
                    }
                    break;
                }
                case PIR_OP_ZEXT:
                    if (xt_val_width(inst->operands[0].type) < 4u) c->val_nonneg[rv] = 1u;
                    break;
                case PIR_OP_LOAD:
                case PIR_OP_ATOMIC_LOAD:
                    if (xt_val_width(inst->ty) < 4u && (!c->load_signed_ext || !c->load_signed_ext[iid])) {
                        c->val_nonneg[rv] = 1u;
                    }
                    break;
                case PIR_OP_AND: {
                    uint32_t m0 = 0u, m1 = 0u;
                    if (xt_eval_const_u32(c, &inst->operands[1], &m1)) {
                        if (m1 <= 0x7FFFFFFFu) c->val_nonneg[rv] = 1u;
                        if (m1 <= 1u) c->val_is_bool[rv] = 1u;
                    } else if (xt_eval_const_u32(c, &inst->operands[0], &m0)) {
                        if (m0 <= 0x7FFFFFFFu) c->val_nonneg[rv] = 1u;
                        if (m0 <= 1u) c->val_is_bool[rv] = 1u;
                    }
                    break;
                }
                case PIR_OP_SHR: {
                    uint32_t sh = 0u;
                    if (xt_eval_const_u32(c, &inst->operands[1], &sh) && (sh & 31u) >= 1u) {
                        c->val_nonneg[rv] = 1u;
                        if ((sh & 31u) == 31u) c->val_is_bool[rv] = 1u;
                    }
                    break;
                }
                case PIR_OP_CMP_EQ:   case PIR_OP_CMP_NE:
                case PIR_OP_CMP_LT_S: case PIR_OP_CMP_LE_S: case PIR_OP_CMP_GT_S: case PIR_OP_CMP_GE_S:
                case PIR_OP_CMP_LT_U: case PIR_OP_CMP_LE_U: case PIR_OP_CMP_GT_U: case PIR_OP_CMP_GE_U:
                    c->val_nonneg[rv]  = 1u;
                    c->val_is_bool[rv] = 1u;
                    break;
                default:
                    break;
            }
        }
    }

    /* 2. Backward fixed-point demand-bytes analysis (1, 2, or 4). */
    bool changed = true;
    for (uint32_t iter = 0u; iter < 16u && changed; ++iter) {
        changed = false;
        for (uint32_t b = 0u; b < nb; ++b) {
            const PirBlock *blk = &fn->blocks.data[b];
            for (uint32_t j = blk->insts.len; j-- > 0u; ) {
                PirInstId iid = blk->insts.data[j];
                const PirInst *inst = &fn->insts.data[iid];
                uint8_t d = (inst->results[0] != PIR_INVALID_ID && inst->results[0] < nv)
                            ? c->val_demand_bytes[inst->results[0]] : 4u;
                uint8_t w = xt_val_width(inst->ty);

                switch ((unsigned)inst->op) {
                    case PIR_OP_STORE:
                    case PIR_OP_ATOMIC_STORE:
                        xt_demand_add(c->val_demand_bytes, nv, &inst->operands[0], w, &changed);
                        xt_demand_add(c->val_demand_bytes, nv, &inst->operands[1], 4u, &changed);
                        break;
                    case PIR_OP_LOAD:
                    case PIR_OP_ATOMIC_LOAD:
                        xt_demand_add(c->val_demand_bytes, nv, &inst->operands[0], 4u, &changed);
                        break;
                    case PIR_OP_TRUNC: {
                        uint8_t need = (d < w) ? d : w;
                        xt_demand_add(c->val_demand_bytes, nv, &inst->operands[0], need, &changed);
                        break;
                    }
                    case PIR_OP_ZEXT:
                    case PIR_OP_SEXT: {
                        uint8_t sw = xt_val_width(inst->operands[0].type);
                        uint8_t need = (d < sw) ? d : sw;
                        xt_demand_add(c->val_demand_bytes, nv, &inst->operands[0], need, &changed);
                        break;
                    }
                    case PIR_OP_ADD:
                    case PIR_OP_SUB:
                    case PIR_OP_MUL: {
                        bool trap = ((inst->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u);
                        uint8_t need = trap ? w : ((d < w) ? d : w);
                        xt_demand_add(c->val_demand_bytes, nv, &inst->operands[0], need, &changed);
                        xt_demand_add(c->val_demand_bytes, nv, &inst->operands[1], need, &changed);
                        break;
                    }
                    case PIR_OP_AND: {
                        uint8_t need = (d < w) ? d : w;
                        uint32_t m = 0u;
                        if (xt_eval_const_u32(c, &inst->operands[1], &m)) {
                            if (m <= 0xFFu && need > 1u) need = 1u;
                            else if (m <= 0xFFFFu && need > 2u) need = 2u;
                        } else if (xt_eval_const_u32(c, &inst->operands[0], &m)) {
                            if (m <= 0xFFu && need > 1u) need = 1u;
                            else if (m <= 0xFFFFu && need > 2u) need = 2u;
                        }
                        xt_demand_add(c->val_demand_bytes, nv, &inst->operands[0], need, &changed);
                        xt_demand_add(c->val_demand_bytes, nv, &inst->operands[1], need, &changed);
                        break;
                    }
                    case PIR_OP_OR:
                    case PIR_OP_XOR: {
                        uint8_t need = (d < w) ? d : w;
                        xt_demand_add(c->val_demand_bytes, nv, &inst->operands[0], need, &changed);
                        xt_demand_add(c->val_demand_bytes, nv, &inst->operands[1], need, &changed);
                        break;
                    }
                    case PIR_OP_SHL: {
                        uint8_t need = (d < w) ? d : w;
                        xt_demand_add(c->val_demand_bytes, nv, &inst->operands[0], need, &changed);
                        xt_demand_add(c->val_demand_bytes, nv, &inst->operands[1], 4u, &changed);
                        break;
                    }
                    case PIR_OP_SELECT:
                        xt_demand_add(c->val_demand_bytes, nv, &inst->operands[0], 1u, &changed);
                        xt_demand_add(c->val_demand_bytes, nv, &inst->operands[1], d, &changed);
                        xt_demand_add(c->val_demand_bytes, nv, &inst->operands[2], d, &changed);
                        break;
                    case PIR_OP_RET:
                        if (inst->operand_count >= 1u) {
                            uint8_t rw = xt_val_width(fn->ret_type);
                            xt_demand_add(c->val_demand_bytes, nv, &inst->operands[0], rw, &changed);
                        }
                        break;
                    case PIR_OP_JMP:
                    case PIR_OP_BR:
                    case PIR_OP_SWITCH: {
                        if (inst->op == PIR_OP_BR) {
                            xt_demand_add(c->val_demand_bytes, nv, &inst->operands[0], 1u, &changed);
                        } else if (inst->op == PIR_OP_SWITCH) {
                            xt_demand_add(c->val_demand_bytes, nv, &inst->operands[0], w, &changed);
                        }
                        uint32_t nt = (inst->op == PIR_OP_BR) ? 2u : 1u;
                        for (uint32_t t = 0u; t < nt; ++t) {
                            const PirBranchTarget *bt = &inst->targets[t];
                            if (bt->target >= nb) continue;
                            const PirBlock *tb = &fn->blocks.data[bt->target];
                            for (uint32_t a = 0u; a < bt->arg_count && a < tb->params.len; ++a) {
                                PirValueId pv = tb->params.data[a];
                                uint8_t pd = (pv < nv) ? c->val_demand_bytes[pv] : 4u;
                                xt_demand_add(c->val_demand_bytes, nv, &bt->args[a], pd, &changed);
                            }
                        }
                        for (uint32_t k = 0u; k < inst->switch_case_count; ++k) {
                            const PirBranchTarget *bt = &inst->switch_cases[k].target;
                            if (bt->target >= nb) continue;
                            const PirBlock *tb = &fn->blocks.data[bt->target];
                            for (uint32_t a = 0u; a < bt->arg_count && a < tb->params.len; ++a) {
                                PirValueId pv = tb->params.data[a];
                                uint8_t pd = (pv < nv) ? c->val_demand_bytes[pv] : 4u;
                                xt_demand_add(c->val_demand_bytes, nv, &bt->args[a], pd, &changed);
                            }
                        }
                        break;
                    }
                    default:
                        for (uint32_t k = 0u; k < inst->operand_count; ++k) {
                            xt_demand_add(c->val_demand_bytes, nv, &inst->operands[k], 4u, &changed);
                        }
                        break;
                }
            }
        }
    }
}

static bool xt_is_loop_inv_op(const XtISelCtx *c, const PirOperand *op, uint32_t loop_blk) {
    if (op->kind != PIR_OPER_VAL) return true;
    PirValueId v = op->u.val;
    if (v >= c->fn->values.len) return false;
    if (c->val_def_blk[v] == loop_blk) return false;
    const PirBlock *blk = &c->fn->blocks.data[loop_blk];
    for (uint32_t p = 0u; p < blk->params.len; ++p) {
        if (blk->params.data[p] == v) return false;
    }
    return true;
}

static bool xt_trace_iv_inc(const XtISelCtx *c, uint32_t loop_blk, PirValueId iv_val,
                            PirValueId cand, PirInstId *out_inc, PirInstId *out_trunc,
                            PirInstId *out_ext, uint8_t *out_trunc_w) {
    *out_inc = PIR_INVALID_ID;
    *out_trunc = PIR_INVALID_ID;
    *out_ext = PIR_INVALID_ID;
    *out_trunc_w = 4u;
    PirValueId cur = cand;
    if (cur >= c->fn->values.len || c->val_def_blk[cur] != loop_blk) return false;
    PirInstId di = c->val_def_inst[cur];
    if (di == PIR_INVALID_ID) return false;
    const PirInst *d = &c->fn->insts.data[di];
    if (d->op == PIR_OP_ZEXT && d->operands[0].kind == PIR_OPER_VAL) {
        *out_ext = di;
        *out_trunc_w = xt_val_width(d->operands[0].type);
        cur = d->operands[0].u.val;
        if (cur >= c->fn->values.len || c->val_def_blk[cur] != loop_blk) return false;
        di = c->val_def_inst[cur];
        if (di == PIR_INVALID_ID) return false;
        d = &c->fn->insts.data[di];
    }
    if (d->op == PIR_OP_TRUNC && d->operands[0].kind == PIR_OPER_VAL) {
        *out_trunc = di;
        uint8_t tw = xt_val_width(d->ty);
        if (tw < *out_trunc_w) *out_trunc_w = tw;
        cur = d->operands[0].u.val;
        if (cur >= c->fn->values.len || c->val_def_blk[cur] != loop_blk) return false;
        di = c->val_def_inst[cur];
        if (di == PIR_INVALID_ID) return false;
        d = &c->fn->insts.data[di];
    }
    if (d->op == PIR_OP_ADD && (d->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) == 0u) {
        uint32_t cv = 0u;
        if (d->operands[0].kind == PIR_OPER_VAL && d->operands[0].u.val == iv_val &&
            xt_eval_const_u32(c, &d->operands[1], &cv) && cv == 1u) {
            *out_inc = di;
            return true;
        }
        if (d->operands[1].kind == PIR_OPER_VAL && d->operands[1].u.val == iv_val &&
            xt_eval_const_u32(c, &d->operands[0], &cv) && cv == 1u) {
            *out_inc = di;
            return true;
        }
    }
    return false;
}

static void xt_analyze_loop_sr(XtISelCtx *c) {
    const PirFunction *fn = c->fn;
    uint32_t nb = fn->blocks.len;
    uint32_t ni = fn->insts.len;
    uint32_t nv = fn->values.len;

    c->blk_sr      = nb ? (XtLoopSR *)calloc(nb, sizeof(XtLoopSR)) : NULL;
    c->inst_sr_ptr = (uint8_t *)calloc((size_t)ni + 1u, sizeof(uint8_t));
    if ((nb && !c->blk_sr) || !c->inst_sr_ptr) abort();

    for (uint32_t b = 0u; b < nb; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        if (blk->insts.len < 2u || blk->params.len == 0u) continue;
        PirInstId br_iid = blk->insts.data[blk->insts.len - 1u];
        const PirInst *br = &fn->insts.data[br_iid];
        if (br->op != PIR_OP_BR || br->operands[0].kind != PIR_OPER_VAL) continue;

        /* Identify self-loop backedge (direct or via 1-inst JMP trampoline). */
        int back_side = -1;
        uint32_t back_blk = b;
        const PirBranchTarget *back_bt = NULL;
        for (int side = 0; side < 2; ++side) {
            uint32_t tgt = br->targets[side].target;
            if (tgt == b) {
                back_side = side;
                back_blk  = b;
                back_bt   = &br->targets[side];
                break;
            }
            if (tgt < nb && br->targets[side].arg_count == 0u) {
                const PirBlock *tb = &fn->blocks.data[tgt];
                if (tb->insts.len == 1u) {
                    const PirInst *tj = &fn->insts.data[tb->insts.data[0]];
                    if (tj->op == PIR_OP_JMP && tj->targets[0].target == b) {
                        back_side = side;
                        back_blk  = tgt;
                        back_bt   = &tj->targets[0];
                        break;
                    }
                }
            }
        }
        if (back_side < 0 || !back_bt || back_bt->arg_count != blk->params.len) continue;

        /* Require fused CMP feeding BR in block b. */
        PirValueId cond_v = br->operands[0].u.val;
        PirInstId cmp_iid = (cond_v < nv) ? c->val_def_inst[cond_v] : PIR_INVALID_ID;
        if (cmp_iid == PIR_INVALID_ID || c->val_def_blk[cond_v] != b || c->val_uses[cond_v] != 1u) continue;
        const PirInst *cmp = &fn->insts.data[cmp_iid];
        if (cmp->op < PIR_OP_CMP_EQ || cmp->op > PIR_OP_CMP_GE_U) continue;
        if (xt_val_width(cmp->ty) != 4u) continue;

        bool exit_on_true = (back_side == 1);
        /* Loop continues on cont_op: cmp(lhs, rhs) holds for continuing the loop. */
        PirOpcode cont_op = exit_on_true ? (PirOpcode)0 : cmp->op;
        if (exit_on_true) {
            switch ((unsigned)cmp->op) {
                case PIR_OP_CMP_GE_S: cont_op = PIR_OP_CMP_LT_S; break;
                case PIR_OP_CMP_LE_S: cont_op = PIR_OP_CMP_GT_S; break;
                case PIR_OP_CMP_GE_U: cont_op = PIR_OP_CMP_LT_U; break;
                case PIR_OP_CMP_LE_U: cont_op = PIR_OP_CMP_GT_U; break;
                case PIR_OP_CMP_EQ:   cont_op = PIR_OP_CMP_NE;   break;
                case PIR_OP_CMP_NE:   cont_op = PIR_OP_CMP_EQ;   break;
                default: continue;
            }
        }
        if (cont_op != PIR_OP_CMP_LT_S && cont_op != PIR_OP_CMP_LT_U &&
            cont_op != PIR_OP_CMP_GT_S && cont_op != PIR_OP_CMP_GT_U) continue;

        /* Find the induction variable parameter matching the loop condition. */
        int iv_p = -1;
        PirInstId inc_iid = PIR_INVALID_ID, trunc_iid = PIR_INVALID_ID, ext_iid = PIR_INVALID_ID;
        PirOperand bound_op;
        memset(&bound_op, 0, sizeof(bound_op));

        for (uint32_t p = 0u; p < blk->params.len; ++p) {
            PirValueId pval = blk->params.data[p];
            if (back_bt->args[p].kind != PIR_OPER_VAL) continue;
            PirValueId bval = back_bt->args[p].u.val;
            PirInstId ii = PIR_INVALID_ID, ti = PIR_INVALID_ID, ei = PIR_INVALID_ID;
            uint8_t tw = 4u;
            if (!xt_trace_iv_inc(c, b, pval, bval, &ii, &ti, &ei, &tw)) continue;

            /* Check if cmp compares bval (or inc/trunc) against a loop-invariant bound. */
            bool is_lt = (cont_op == PIR_OP_CMP_LT_S || cont_op == PIR_OP_CMP_LT_U);
            const PirOperand *iv_side = is_lt ? &cmp->operands[0] : &cmp->operands[1];
            const PirOperand *bd_side = is_lt ? &cmp->operands[1] : &cmp->operands[0];
            if (iv_side->kind != PIR_OPER_VAL || iv_side->u.val != bval) continue;
            if (!xt_is_loop_inv_op(c, bd_side, b)) continue;
            if (!xt_op_is_nonneg_i32(c, bd_side)) continue;
            if (tw < 4u && !xt_op_fits_uwidth(c, bd_side, tw)) continue;

            /* Verify every non-backedge incoming edge to b initializes param p to 0. */
            bool all_zero = true;
            uint32_t ext_in = 0u;
            for (uint32_t ob = 0u; ob < nb && all_zero; ++ob) {
                if (ob == back_blk) continue;
                const PirBlock *oblk = &fn->blocks.data[ob];
                for (uint32_t j = 0u; j < oblk->insts.len && all_zero; ++j) {
                    const PirInst *oi = &fn->insts.data[oblk->insts.data[j]];
                    uint32_t nt = (oi->op == PIR_OP_BR) ? 2u
                                : (oi->op == PIR_OP_JMP || oi->op == PIR_OP_SWITCH) ? 1u : 0u;
                    for (uint32_t t = 0u; t < nt; ++t) {
                        if (oi->targets[t].target == b) {
                            ext_in++;
                            uint32_t cv = 0u;
                            if (p >= oi->targets[t].arg_count ||
                                !xt_eval_const_u32(c, &oi->targets[t].args[p], &cv) || cv != 0u) {
                                all_zero = false;
                            }
                        }
                    }
                    for (uint32_t k = 0u; k < oi->switch_case_count; ++k) {
                        if (oi->switch_cases[k].target.target == b) {
                            ext_in++;
                            all_zero = false;
                        }
                    }
                }
            }
            if (!all_zero || ext_in == 0u) continue;

            iv_p = (int)p;
            inc_iid = ii; trunc_iid = ti; ext_iid = ei;
            bound_op = *bd_side;
            break;
        }
        if (iv_p < 0) continue;

        PirValueId iv_val = blk->params.data[(uint32_t)iv_p];
        PirValueId bval   = back_bt->args[(uint32_t)iv_p].u.val;

        /* Find strength-reducible PTR_ADD(base, offset(iv)) in block b. */
        XtLoopSR sr;
        memset(&sr, 0, sizeof(sr));
        sr.hdr_blk      = b;
        sr.back_blk     = back_blk;
        sr.exit_on_true = exit_on_true;
        sr.iv_param_idx = (uint32_t)iv_p;
        sr.iv_val       = iv_val;
        sr.inc_iid      = inc_iid;
        sr.trunc_iid    = trunc_iid;
        sr.ext_iid      = ext_iid;
        sr.cmp_iid      = cmp_iid;
        sr.br_iid       = br_iid;
        sr.bound_op     = bound_op;

        uint32_t iv_sr_uses = 0u;
        for (uint32_t j = 0u; j < blk->insts.len && sr.num_ptrs < XT_MAX_LOOP_SR_PTRS; ++j) {
            PirInstId piid = blk->insts.data[j];
            const PirInst *pi = &fn->insts.data[piid];
            if (pi->op != PIR_OP_PTR_ADD || c->inst_fused[piid]) continue;
            if (!xt_is_loop_inv_op(c, &pi->operands[0], b)) continue;
            if (pi->operands[1].kind != PIR_OPER_VAL) continue;

            PirValueId off_v = pi->operands[1].u.val;
            PirInstId shl_iid = PIR_INVALID_ID, mul_iid = PIR_INVALID_ID;
            uint8_t sh = 0u;
            bool has_mul = false;
            PirOperand inv_op;
            memset(&inv_op, 0, sizeof(inv_op));

            bool matched = false;
            if (off_v == iv_val) {
                matched = true;
            } else if (c->val_def_blk[off_v] == b && c->val_def_inst[off_v] != PIR_INVALID_ID) {
                PirInstId di = c->val_def_inst[off_v];
                const PirInst *d = &fn->insts.data[di];
                PirValueId cur = off_v;
                if (d->op == PIR_OP_SHL && d->operands[0].kind == PIR_OPER_VAL &&
                    (d->flags & PIR_FLAG_TRAP) == 0u) {
                    uint32_t sc = 0u;
                    if (xt_eval_const_u32(c, &d->operands[1], &sc) && sc >= 1u && sc <= 3u) {
                        sh = (uint8_t)sc;
                        shl_iid = di;
                        cur = d->operands[0].u.val;
                    }
                }
                if (cur == iv_val) {
                    matched = true;
                } else if (c->val_def_blk[cur] == b && c->val_def_inst[cur] != PIR_INVALID_ID) {
                    PirInstId mi = c->val_def_inst[cur];
                    const PirInst *m = &fn->insts.data[mi];
                    if (m->op == PIR_OP_MUL && (m->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) == 0u) {
                        if (m->operands[0].kind == PIR_OPER_VAL && m->operands[0].u.val == iv_val &&
                            xt_is_loop_inv_op(c, &m->operands[1], b)) {
                            has_mul = true; inv_op = m->operands[1]; mul_iid = mi; matched = true;
                        } else if (m->operands[1].kind == PIR_OPER_VAL && m->operands[1].u.val == iv_val &&
                                   xt_is_loop_inv_op(c, &m->operands[0], b)) {
                            has_mul = true; inv_op = m->operands[0]; mul_iid = mi; matched = true;
                        }
                    }
                }
            }
            if (!matched) continue;

            XtPtrSR *ps = &sr.ptrs[sr.num_ptrs++];
            ps->ptr_iid     = piid;
            ps->shl_iid     = shl_iid;
            ps->mul_iid     = mul_iid;
            ps->base_op     = pi->operands[0];
            ps->has_mul_inv = has_mul;
            ps->inv_op      = inv_op;
            ps->shift       = sh;
            ps->ptr_vreg    = new_gp(c);
            ps->stride_vreg = has_mul ? new_gp(c) : MVREG_NONE;
        }

        /* Count how many uses of iv_val are consumed solely by the SR'd PTR_ADDs + inc_iid. */
        uint32_t *shl_sr_uses = (uint32_t *)calloc(sr.num_ptrs + 1u, sizeof(uint32_t));
        uint32_t *mul_sr_uses = (uint32_t *)calloc(sr.num_ptrs + 1u, sizeof(uint32_t));
        if (!shl_sr_uses || !mul_sr_uses) abort();
        for (uint32_t k = 0u; k < sr.num_ptrs; ++k) {
            if (sr.ptrs[k].shl_iid != PIR_INVALID_ID) {
                for (uint32_t m = 0u; m < sr.num_ptrs; ++m) {
                    if (sr.ptrs[m].shl_iid == sr.ptrs[k].shl_iid) shl_sr_uses[k]++;
                }
            }
            if (sr.ptrs[k].mul_iid != PIR_INVALID_ID) {
                for (uint32_t m = 0u; m < sr.num_ptrs; ++m) {
                    if (sr.ptrs[m].mul_iid == sr.ptrs[k].mul_iid) mul_sr_uses[k]++;
                }
            }
        }
        /* Fuse single-use (or all-SR-used) shl/mul and track iv_val uses eliminated. */
        for (uint32_t k = 0u; k < sr.num_ptrs; ++k) {
            c->inst_sr_ptr[sr.ptrs[k].ptr_iid] = (uint8_t)(k + 1u);
            PirInstId si = sr.ptrs[k].shl_iid;
            PirInstId mi = sr.ptrs[k].mul_iid;
            if (si == PIR_INVALID_ID && mi == PIR_INVALID_ID) {
                iv_sr_uses++;
            } else if (si != PIR_INVALID_ID && mi == PIR_INVALID_ID) {
                PirValueId sv = fn->insts.data[si].results[0];
                if (sv != PIR_INVALID_ID && c->val_uses[sv] == shl_sr_uses[k] && !c->inst_fused[si]) {
                    c->inst_fused[si] = 1u;
                    iv_sr_uses++;
                }
            } else if (mi != PIR_INVALID_ID) {
                bool shl_gone = (si == PIR_INVALID_ID);
                if (si != PIR_INVALID_ID) {
                    PirValueId sv = fn->insts.data[si].results[0];
                    if (sv != PIR_INVALID_ID && c->val_uses[sv] == shl_sr_uses[k]) {
                        c->inst_fused[si] = 1u;
                        shl_gone = true;
                    }
                }
                if (shl_gone) {
                    PirValueId mv = fn->insts.data[mi].results[0];
                    if (mv != PIR_INVALID_ID && c->val_uses[mv] == mul_sr_uses[k] && !c->inst_fused[mi]) {
                        c->inst_fused[mi] = 1u;
                        iv_sr_uses++;
                    }
                }
            }
        }
        free(shl_sr_uses);
        free(mul_sr_uses);

        /* Can we convert iv_val -> countdown rem = bound - 1; rem -= 1; bgez rem, loop?
         * Only if iv_val has NO remaining uses (all uses are inc_iid + SR'd ptrs) AND
         * the chain inc -> trunc -> ext has NO uses outside cmp_iid + back_bt! */
        bool iv_dead = (c->val_uses[iv_val] == iv_sr_uses + 1u);
        if (iv_dead) {
            PirValueId inc_v = fn->insts.data[inc_iid].results[0];
            bool chain_ok = true;
            if (trunc_iid != PIR_INVALID_ID) {
                if (c->val_uses[inc_v] != 1u) chain_ok = false;
                PirValueId tr_v = fn->insts.data[trunc_iid].results[0];
                if (ext_iid != PIR_INVALID_ID) {
                    if (c->val_uses[tr_v] != 1u) chain_ok = false;
                } else {
                    if (tr_v != bval || c->val_uses[tr_v] != 2u) chain_ok = false;
                }
            } else if (ext_iid != PIR_INVALID_ID) {
                if (c->val_uses[inc_v] != 1u) chain_ok = false;
            }
            if (bval != PIR_INVALID_ID && c->val_uses[bval] != 2u) chain_ok = false;

            if (chain_ok) {
                sr.countdown = true;
                sr.rem_vreg  = new_gp(c);
                c->inst_fused[inc_iid] = 1u;
                if (trunc_iid != PIR_INVALID_ID) c->inst_fused[trunc_iid] = 1u;
                if (ext_iid != PIR_INVALID_ID)   c->inst_fused[ext_iid]   = 1u;
            }
        }

        if (sr.num_ptrs > 0u || sr.countdown) {
            sr.active = true;
            c->blk_sr[b] = sr;
        }
    }
}

static void xt_analyze_fusion(XtISelCtx *c) {
    const PirFunction *fn = c->fn;
    uint32_t nv = fn->values.len;
    uint32_t ni = fn->insts.len;
    uint32_t nb = fn->blocks.len;

    c->val_def_inst    = (PirInstId *)malloc(((size_t)nv + 1u) * sizeof(PirInstId));
    c->val_def_blk     = (uint32_t *)malloc(((size_t)nv + 1u) * sizeof(uint32_t));
    c->val_uses        = (uint32_t *)calloc((size_t)nv + 1u, sizeof(uint32_t));
    c->inst_fused      = (uint8_t *)calloc((size_t)ni + 1u, sizeof(uint8_t));
    c->is_fusion_root  = (uint8_t *)calloc((size_t)ni + 1u, sizeof(uint8_t));
    c->load_signed_ext = (uint8_t *)calloc((size_t)ni + 1u, sizeof(uint8_t));
    c->or_rotr_sh      = (uint8_t *)calloc((size_t)ni + 1u, sizeof(uint8_t));
    c->or_rotr_src     = (PirValueId *)malloc(((size_t)ni + 1u) * sizeof(PirValueId));
    c->sel_bit_k       = (uint8_t *)calloc((size_t)ni + 1u, sizeof(uint8_t));
    c->sel_bit_inv     = (uint8_t *)calloc((size_t)ni + 1u, sizeof(uint8_t));
    c->sel_bit_x       = (PirValueId *)malloc(((size_t)ni + 1u) * sizeof(PirValueId));
    c->sel_xor_opt     = (uint8_t *)calloc((size_t)ni + 1u, sizeof(uint8_t));
    c->sel_xor_c       = (PirOperand *)calloc((size_t)ni + 1u, sizeof(PirOperand));
    uint32_t *ptr_folded = (uint32_t *)calloc((size_t)ni + 1u, sizeof(uint32_t));
    if (!c->val_def_inst || !c->val_def_blk || !c->val_uses ||
        !c->inst_fused || !c->is_fusion_root || !c->load_signed_ext ||
        !c->or_rotr_sh || !c->or_rotr_src || !c->sel_bit_k || !c->sel_bit_inv ||
        !c->sel_bit_x || !c->sel_xor_opt || !c->sel_xor_c || !ptr_folded) abort();

    for (uint32_t v = 0u; v <= nv; ++v) {
        c->val_def_inst[v] = PIR_INVALID_ID;
        c->val_def_blk[v]  = UINT32_MAX;
    }
    for (uint32_t i = 0u; i <= ni; ++i) {
        c->or_rotr_src[i] = PIR_INVALID_ID;
        c->sel_bit_x[i]   = PIR_INVALID_ID;
    }

    /* Pass 1: record def inst/block and total use count for every value. */
    for (uint32_t b = 0u; b < nb; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            const PirInst *inst = &fn->insts.data[iid];
            for (uint32_t r = 0u; r < 2u; ++r) {
                if (inst->results[r] != PIR_INVALID_ID && inst->results[r] < nv) {
                    c->val_def_inst[inst->results[r]] = iid;
                    c->val_def_blk[inst->results[r]]  = b;
                }
            }
            for (uint32_t k = 0u; k < inst->operand_count; ++k) {
                if (inst->operands[k].kind == PIR_OPER_VAL && inst->operands[k].u.val < nv) {
                    c->val_uses[inst->operands[k].u.val]++;
                }
            }
            uint32_t nt = (inst->op == PIR_OP_BR) ? 2u
                        : (inst->op == PIR_OP_JMP || inst->op == PIR_OP_SWITCH) ? 1u : 0u;
            for (uint32_t t = 0u; t < nt; ++t) {
                for (uint32_t a = 0u; a < inst->targets[t].arg_count; ++a) {
                    if (inst->targets[t].args[a].kind == PIR_OPER_VAL &&
                        inst->targets[t].args[a].u.val < nv) {
                        c->val_uses[inst->targets[t].args[a].u.val]++;
                    }
                }
            }
            for (uint32_t k = 0u; k < inst->switch_case_count; ++k) {
                const PirBranchTarget *bt = &inst->switch_cases[k].target;
                for (uint32_t a = 0u; a < bt->arg_count; ++a) {
                    if (bt->args[a].kind == PIR_OPER_VAL && bt->args[a].u.val < nv) {
                        c->val_uses[bt->args[a].u.val]++;
                    }
                }
            }
        }
    }

    /* Pass 2a: sext(load i8/i16), aligned alloca/ptr_add folding, cmp+br, rotr32, select-bit. */
    for (uint32_t b = 0u; b < nb; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            const PirInst *inst = &fn->insts.data[iid];

            if (inst->op == PIR_OP_SEXT && inst->operand_count == 1u &&
                inst->operands[0].kind == PIR_OPER_VAL) {
                PirValueId lv = inst->operands[0].u.val;
                PirInstId liid = c->val_def_inst[lv];
                if (liid != PIR_INVALID_ID && c->val_uses[lv] == 1u && !c->is_fusion_root[liid]) {
                    const PirInst *ld = &fn->insts.data[liid];
                    if (ld->op == PIR_OP_LOAD &&
                        (ld->ty.u.scalar == PIR_SCALAR_I8 || ld->ty.u.scalar == PIR_SCALAR_I16)) {
                        uint8_t lw = xt_val_width(ld->ty);
                        if (ld->align == 0u || ld->align >= lw) {
                            c->load_signed_ext[liid] = 1u;
                        }
                    }
                }
            }

            if (inst->op == PIR_OP_LOAD || inst->op == PIR_OP_STORE) {
                uint8_t mw = xt_val_width(inst->ty);
                bool aligned = (inst->align == 0u || inst->align >= mw || mw <= 1u);
                if (aligned) {
                    const PirOperand *pop = (inst->op == PIR_OP_LOAD)
                                            ? &inst->operands[0] : &inst->operands[1];
                    if (pop->kind == PIR_OPER_VAL) {
                        PirInstId piid = c->val_def_inst[pop->u.val];
                        if (piid != PIR_INVALID_ID) {
                            const PirInst *pi = &fn->insts.data[piid];
                            if (pi->op == PIR_OP_ALLOCA_PTR && c->alloca_slot &&
                                c->alloca_slot[piid] != UINT32_MAX) {
                                ptr_folded[piid]++;
                            } else if (pi->op == PIR_OP_PTR_ADD &&
                                       pi->operands[0].kind == PIR_OPER_VAL &&
                                       pi->operands[1].kind == PIR_OPER_IMM_INT) {
                                int32_t disp = (int32_t)pir_isel_eval_imm_u32(&pi->operands[1]);
                                if (xt_mem_disp_fits(disp, mw)) {
                                    ptr_folded[piid]++;
                                }
                            }
                        }
                    }
                }
            }

            /* Recognize 32-bit rotr: OR(SHR(x, n), SHL(x, 32-n)). */
            if (inst->op == PIR_OP_OR && xt_val_width(inst->ty) == 4u &&
                inst->operands[0].kind == PIR_OPER_VAL && inst->operands[1].kind == PIR_OPER_VAL) {
                PirValueId v0 = inst->operands[0].u.val;
                PirValueId v1 = inst->operands[1].u.val;
                PirInstId i0 = c->val_def_inst[v0], i1 = c->val_def_inst[v1];
                if (i0 != PIR_INVALID_ID && i1 != PIR_INVALID_ID && i0 != i1 &&
                    c->val_def_blk[v0] == b && c->val_def_blk[v1] == b &&
                    c->val_uses[v0] == 1u && c->val_uses[v1] == 1u &&
                    !c->inst_fused[i0] && !c->inst_fused[i1]) {
                    const PirInst *a0 = &fn->insts.data[i0];
                    const PirInst *a1 = &fn->insts.data[i1];
                    const PirInst *sr_i = NULL, *sl_i = NULL;
                    if (a0->op == PIR_OP_SHR && a1->op == PIR_OP_SHL) { sr_i = a0; sl_i = a1; }
                    else if (a1->op == PIR_OP_SHR && a0->op == PIR_OP_SHL) { sr_i = a1; sl_i = a0; }
                    if (sr_i && sl_i && xt_val_width(sr_i->ty) == 4u && xt_val_width(sl_i->ty) == 4u &&
                        (sr_i->flags & PIR_FLAG_TRAP) == 0u && (sl_i->flags & PIR_FLAG_TRAP) == 0u &&
                        sr_i->operands[0].kind == PIR_OPER_VAL && sl_i->operands[0].kind == PIR_OPER_VAL &&
                        sr_i->operands[0].u.val == sl_i->operands[0].u.val) {
                        uint32_t rsh = 0u, lsh = 0u;
                        if (xt_eval_const_u32(c, &sr_i->operands[1], &rsh) &&
                            xt_eval_const_u32(c, &sl_i->operands[1], &lsh) &&
                            rsh >= 1u && rsh <= 31u && rsh + lsh == 32u) {
                            c->inst_fused[i0]  = 1u;
                            c->inst_fused[i1]  = 1u;
                            c->or_rotr_sh[iid] = (uint8_t)rsh;
                            c->or_rotr_src[iid] = sr_i->operands[0].u.val;
                        }
                    }
                }
            }

            /* Recognize single-bit SELECT: SELECT(CMP_NE/EQ(AND(x, 1<<k), 0), tv, fv). */
            if (inst->op == PIR_OP_SELECT && inst->operands[0].kind == PIR_OPER_VAL) {
                PirValueId cv = inst->operands[0].u.val;
                PirInstId ciid = c->val_def_inst[cv];
                if (ciid != PIR_INVALID_ID && c->val_def_blk[cv] == b && c->val_uses[cv] == 1u &&
                    !c->inst_fused[ciid]) {
                    const PirInst *cmp = &fn->insts.data[ciid];
                    uint8_t cw = xt_val_width(cmp->ty);
                    if (cmp->op == PIR_OP_CMP_NE || cmp->op == PIR_OP_CMP_EQ) {
                        const PirOperand *nz_op = NULL;
                        if (xt_op_is_zero_for_w(&cmp->operands[1], cw)) nz_op = &cmp->operands[0];
                        else if (xt_op_is_zero_for_w(&cmp->operands[0], cw)) nz_op = &cmp->operands[1];
                        if (nz_op && nz_op->kind == PIR_OPER_VAL) {
                            PirValueId av = nz_op->u.val;
                            PirInstId aiid = c->val_def_inst[av];
                            if (aiid != PIR_INVALID_ID && c->val_def_blk[av] == b &&
                                c->val_uses[av] == 1u && !c->inst_fused[aiid]) {
                                const PirInst *ai = &fn->insts.data[aiid];
                                if (ai->op == PIR_OP_AND) {
                                    uint32_t m = 0u;
                                    const PirOperand *xop = NULL;
                                    if (xt_eval_const_u32(c, &ai->operands[1], &m)) xop = &ai->operands[0];
                                    else if (xt_eval_const_u32(c, &ai->operands[0], &m)) xop = &ai->operands[1];
                                    if (xop && xop->kind == PIR_OPER_VAL && m != 0u && (m & (m - 1u)) == 0u) {
                                        uint8_t bit = 0u;
                                        while ((m >> bit) > 1u) bit++;
                                        if (bit < (uint8_t)(cw * 8u)) {
                                            c->inst_fused[ciid]  = 1u;
                                            c->inst_fused[aiid]  = 1u;
                                            c->sel_bit_k[iid]    = (uint8_t)(bit + 1u);
                                            c->sel_bit_inv[iid]  = (cmp->op == PIR_OP_CMP_EQ) ? 1u : 0u;
                                            c->sel_bit_x[iid]    = xop->u.val;
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
                /* Also check if tv == XOR(fv, C) (or fv == XOR(tv, C) when inverted) to fuse XOR! */
                const PirOperand *t_op = c->sel_bit_inv[iid] ? &inst->operands[2] : &inst->operands[1];
                const PirOperand *f_op = c->sel_bit_inv[iid] ? &inst->operands[1] : &inst->operands[2];
                if (t_op->kind == PIR_OPER_VAL && f_op->kind == PIR_OPER_VAL) {
                    PirValueId tv = t_op->u.val;
                    PirValueId fv = f_op->u.val;
                    PirInstId tiid = c->val_def_inst[tv];
                    if (tiid != PIR_INVALID_ID && c->val_def_blk[tv] == b && !c->inst_fused[tiid]) {
                        const PirInst *ti = &fn->insts.data[tiid];
                        if (ti->op == PIR_OP_XOR) {
                            if (ti->operands[0].kind == PIR_OPER_VAL && ti->operands[0].u.val == fv) {
                                c->sel_xor_opt[iid] = 1u;
                                c->sel_xor_c[iid]   = ti->operands[1];
                                if (c->val_uses[tv] == 1u) c->inst_fused[tiid] = 1u;
                            } else if (ti->operands[1].kind == PIR_OPER_VAL && ti->operands[1].u.val == fv) {
                                c->sel_xor_opt[iid] = 1u;
                                c->sel_xor_c[iid]   = ti->operands[0];
                                if (c->val_uses[tv] == 1u) c->inst_fused[tiid] = 1u;
                            }
                        }
                    }
                }
            }

            if (inst->op == PIR_OP_BR && inst->operands[0].kind == PIR_OPER_VAL) {
                PirValueId cv = inst->operands[0].u.val;
                PirInstId ciid = c->val_def_inst[cv];
                if (ciid != PIR_INVALID_ID && c->val_def_blk[cv] == b &&
                    c->val_uses[cv] == 1u && !c->inst_fused[ciid] && !c->is_fusion_root[ciid]) {
                    const PirInst *cmp = &fn->insts.data[ciid];
                    if (cmp->op >= PIR_OP_CMP_EQ && cmp->op <= PIR_OP_CMP_GE_U) {
                        c->inst_fused[ciid]    = 1u;
                        c->is_fusion_root[iid] = 1u;
                    }
                }
            }
        }
    }

    /* Pass 2b: suppress PTR_ADD whose every use folded into LOAD/STORE, then ALLOCA_PTR. */
    for (uint32_t iid = 0u; iid < ni; ++iid) {
        const PirInst *inst = &fn->insts.data[iid];
        if (inst->op == PIR_OP_PTR_ADD && inst->results[0] != PIR_INVALID_ID &&
            c->val_uses[inst->results[0]] > 0u &&
            ptr_folded[iid] == c->val_uses[inst->results[0]]) {
            c->inst_fused[iid] = 1u;
            if (inst->operands[0].kind == PIR_OPER_VAL) {
                PirInstId biid = c->val_def_inst[inst->operands[0].u.val];
                if (biid != PIR_INVALID_ID && fn->insts.data[biid].op == PIR_OP_ALLOCA_PTR) {
                    ptr_folded[biid]++;
                }
            }
        }
    }
    for (uint32_t iid = 0u; iid < ni; ++iid) {
        const PirInst *inst = &fn->insts.data[iid];
        if (inst->op == PIR_OP_ALLOCA_PTR && inst->results[0] != PIR_INVALID_ID &&
            c->val_uses[inst->results[0]] > 0u &&
            ptr_folded[iid] == c->val_uses[inst->results[0]]) {
            c->inst_fused[iid] = 1u;
        }
    }

    free(ptr_folded);

    /* Pass 3: demand-width & range analysis, then self-loop IV strength reduction. */
    xt_analyze_demand_and_ranges(c);
    xt_analyze_loop_sr(c);
}

static MVReg mat_op(XtISelCtx *c, const PirOperand *op, uint32_t loc) {
    switch (op->kind) {
        case PIR_OPER_VAL:
            return c->val_vreg[op->u.val];
        case PIR_OPER_IMM_INT: {
            MVReg r = new_gp(c);
            emit_li(c, r, pir_isel_eval_imm_u32(op), loc);
            return r;
        }
        case PIR_OPER_IMM_FLOAT: {
            MVReg r = new_gp(c);
            emit_li(c, r, (uint32_t)(op->u.imm_float.bits & 0xFFFFFFFFu), loc);
            return r;
        }
        case PIR_OPER_SYM: {
            MVReg r = new_gp(c);
            emit_sym_addr(c, r, op->u.sym.name, op->u.sym.offset, loc);
            return r;
        }
        case PIR_OPER_UNDEF: {
            PirOperand z = pir_isel_undef_to_zero_op(op);
            return mat_op(c, &z, loc);
        }
        case PIR_OPER_INVOKE_RET:
        case PIR_OPER_INVOKE_EXN: {
            MVReg r = new_gp(c);
            emit_li(c, r, 0u, loc);
            return r;
        }
    }
    MVReg r = new_gp(c);
    emit_li(c, r, 0u, loc);
    return r;
}

static MVReg mat_ext(XtISelCtx *c, const PirOperand *op, uint8_t w, bool is_signed, uint32_t loc) {
    if (w < 4u) {
        if (op->kind == PIR_OPER_IMM_INT) {
            uint32_t raw = pir_isel_eval_imm_u32(op);
            uint32_t ext = (w == 1u)
                           ? (is_signed ? (uint32_t)(int32_t)(int8_t)raw  : (uint32_t)(uint8_t)raw)
                           : (is_signed ? (uint32_t)(int32_t)(int16_t)raw : (uint32_t)(uint16_t)raw);
            MVReg r = new_gp(c);
            emit_li(c, r, ext, loc);
            return r;
        }
        if (!is_signed && xt_is_already_zext_subword(c, op, w)) {
            return mat_op(c, op, loc);
        }
        if (is_signed && xt_is_already_sext_subword(c, op, w)) {
            return mat_op(c, op, loc);
        }
    }
    MVReg raw = mat_op(c, op, loc);
    if (w >= 4u) return raw;
    MVReg ex = new_gp(c);
    emit_ext(c, ex, raw, w, is_signed, loc);
    return ex;
}

/* Branchless select: dst = (cond != 0) ? tv : fv. If cond_is_bool, cond is already 0 or 1. */
static void emit_select_ex(XtISelCtx *c, MVReg dst, MVReg cond, bool cond_is_bool,
                           MVReg tv, MVReg fv, uint32_t loc) {
    MVReg nz = cond;
    if (!cond_is_bool) {
        nz = new_gp(c);
        emit(c, minst_make_2(MI_RV32_SNEZ, 4u, loc, mop_vreg_def(nz), mop_vreg_use(cond)));
    }
    MVReg z = new_gp(c); emit_li(c, z, 0u, loc);
    MVReg mask = new_gp(c); emit_bin(c, MI_RV32_SUB, mask, z, nz, loc);
    MVReg diff = new_gp(c); emit_bin(c, MI_RV32_XOR, diff, tv, fv, loc);
    MVReg part = new_gp(c); emit_bin(c, MI_RV32_AND, part, diff, mask, loc);
    emit_bin(c, MI_RV32_XOR, dst, fv, part, loc);
}

static void emit_cmp_set(XtISelCtx *c, PirOpcode op, MVReg dst, MVReg a, MVReg b, uint32_t loc) {
    if (op == PIR_OP_CMP_EQ || op == PIR_OP_CMP_NE) {
        MVReg t = new_gp(c);
        emit_bin(c, MI_RV32_XOR, t, a, b, loc);
        emit(c, minst_make_2((op == PIR_OP_CMP_EQ) ? MI_RV32_SEQZ : MI_RV32_SNEZ, 4u, loc,
            mop_vreg_def(dst), mop_vreg_use(t)));
    } else if (op == PIR_OP_CMP_LT_S) {
        emit_bin(c, MI_RV32_SLT, dst, a, b, loc);
    } else if (op == PIR_OP_CMP_GT_S) {
        emit_bin(c, MI_RV32_SLT, dst, b, a, loc);
    } else if (op == PIR_OP_CMP_LE_S || op == PIR_OP_CMP_GE_S) {
        MVReg t = new_gp(c);
        emit_bin(c, MI_RV32_SLT, t, (op == PIR_OP_CMP_LE_S) ? b : a, (op == PIR_OP_CMP_LE_S) ? a : b, loc);
        emit(c, minst_make_2(MI_RV32_SEQZ, 4u, loc, mop_vreg_def(dst), mop_vreg_use(t)));
    } else if (op == PIR_OP_CMP_LT_U) {
        emit_bin(c, MI_RV32_SLTU, dst, a, b, loc);
    } else if (op == PIR_OP_CMP_GT_U) {
        emit_bin(c, MI_RV32_SLTU, dst, b, a, loc);
    } else if (op == PIR_OP_CMP_LE_U || op == PIR_OP_CMP_GE_U) {
        MVReg t = new_gp(c);
        emit_bin(c, MI_RV32_SLTU, t, (op == PIR_OP_CMP_LE_U) ? b : a, (op == PIR_OP_CMP_LE_U) ? a : b, loc);
        emit(c, minst_make_2(MI_RV32_SEQZ, 4u, loc, mop_vreg_def(dst), mop_vreg_use(t)));
    } else {
        emit_li(c, dst, 0u, loc);
    }
}

/* =========================================================================
 * Branch Argument Parallel Copies & Edge Splitting
 * ========================================================================= */

static MVReg mat_op_cb(void *ctx, const PirOperand *op, uint32_t loc) {
    return mat_op((XtISelCtx *)ctx, op, loc);
}

static void xt_emit_sr_preheader_init(XtISelCtx *c, const XtLoopSR *sr, uint32_t loc) {
    for (uint32_t k = 0u; k < sr->num_ptrs; ++k) {
        const XtPtrSR *ps = &sr->ptrs[k];
        MVReg bv = mat_op(c, &ps->base_op, loc);
        emit_copy(c, ps->ptr_vreg, bv, loc);
        if (ps->has_mul_inv) {
            MVReg iv = mat_op(c, &ps->inv_op, loc);
            if (ps->shift > 0u) {
                emit_shi(c, MI_RV32_SLLI, ps->stride_vreg, iv, (int64_t)ps->shift, loc);
            } else {
                emit_copy(c, ps->stride_vreg, iv, loc);
            }
        }
    }
    if (sr->countdown) {
        uint32_t bc = 0u;
        if (xt_eval_const_u32(c, &sr->bound_op, &bc)) {
            emit_li(c, sr->rem_vreg, bc - 1u, loc);
        } else {
            MVReg bv = mat_op(c, &sr->bound_op, loc);
            emit_shi(c, MI_RV32_ADDI, sr->rem_vreg, bv, -1, loc);
        }
    }
}

static void emit_branch_pcopy(XtISelCtx *c, const PirBranchTarget *bt, uint32_t loc) {
    const XtLoopSR *sr = (c->blk_sr && bt->target < c->fn->blocks.len && c->blk_sr[bt->target].active)
                         ? &c->blk_sr[bt->target] : NULL;
    if (sr && c->cur_pblk != sr->back_blk) {
        xt_emit_sr_preheader_init(c, sr, loc);
    }
    if (!sr || !sr->countdown) {
        pir_isel_emit_branch_pcopy(c->mf, c->fn, c->cur_mblk, c->val_vreg, bt, loc, mat_op_cb, c);
        return;
    }
    /* Skip the eliminated IV parameter in parallel copy. */
    const PirBlock *tb = &c->fn->blocks.data[bt->target];
    uint32_t n = bt->arg_count;
    if (n > tb->params.len) n = tb->params.len;
    if (n == 0u) return;
    MPCopyEntry *ents = (MPCopyEntry *)calloc(n, sizeof(MPCopyEntry));
    if (!ents) abort();
    uint32_t ne = 0u;
    for (uint32_t i = 0u; i < n; ++i) {
        if (i == sr->iv_param_idx) continue;
        MVReg dst = c->val_vreg[tb->params.data[i]];
        const PirOperand *arg = &bt->args[i];
        ents[ne].dst        = dst;
        ents[ne].src_is_imm = false;
        ents[ne].src        = mat_op(c, arg, loc);
        ents[ne].rclass     = MREG_CLASS_GP;
        ents[ne].byte_size  = 4u;
        ne++;
    }
    if (ne > 0u) {
        uint32_t pid = mfunc_add_pcopy(c->mf, ents, ne);
        MInst pc = minst_make(MI_PCOPY, 4u, loc);
        pc.aux_id = pid;
        emit(c, pc);
    }
    free(ents);
}

static uint32_t resolve_edge_target(XtISelCtx *c, const PirBranchTarget *bt, uint32_t loc) {
    const XtLoopSR *sr = (c->blk_sr && bt->target < c->fn->blocks.len && c->blk_sr[bt->target].active)
                         ? &c->blk_sr[bt->target] : NULL;
    bool need_sr_init = (sr != NULL && c->cur_pblk != sr->back_blk);
    if (!need_sr_init && (!sr || !sr->countdown)) {
        return pir_isel_resolve_edge_target(c->mf, c->fn, c->blk_map, &c->cur_mblk,
                                            c->val_vreg, bt, MI_RV32_J, loc, mat_op_cb, c);
    }
    bool has_live_args = false;
    for (uint32_t i = 0u; i < bt->arg_count; ++i) {
        if (sr && sr->countdown && i == sr->iv_param_idx) continue;
        has_live_args = true;
        break;
    }
    uint32_t dst_mb = c->blk_map[bt->target];
    if (!need_sr_init && !has_live_args) return dst_mb;
    uint32_t saved_mb = c->cur_mblk;
    uint32_t tramp_mb = mfunc_new_block(c->mf, NULL);
    c->cur_mblk = tramp_mb;
    emit_branch_pcopy(c, bt, loc);
    emit(c, minst_make_1(MI_RV32_J, 4u, loc, mop_block(dst_mb)));
    mfunc_add_edge(c->mf, tramp_mb, dst_mb);
    c->cur_mblk = saved_mb;
    return tramp_mb;
}

/* =========================================================================
 * Xtensa Call0 ABI Argument Planner (6 GP regs a2..a7, 4B slots, 8B align)
 * ========================================================================= */

typedef struct {
    bool     in_reg;
    uint8_t  reg_idx; /* 0..5 -> a2..a7 */
    uint64_t stk_off;
} XtArgLoc;

static uint64_t xt_plan_args(uint32_t n, const uint32_t *aligns, const bool *force_stack,
                             XtArgLoc *out, uint32_t *out_gp_used) {
    uint32_t gp = 0u;
    uint64_t stk = 0u;
    for (uint32_t i = 0u; i < n; ++i) {
        uint32_t al = (aligns && aligns[i] >= 8u) ? 8u : 4u;
        bool fs = (force_stack && force_stack[i]);
        if (!fs && al >= 8u && gp < 6u && (gp & 1u) != 0u) gp++;
        if (!fs && gp < 6u) {
            out[i].in_reg  = true;
            out[i].reg_idx = (uint8_t)gp;
            out[i].stk_off = 0u;
            gp++;
        } else {
            gp = 6u;
            stk = pir_frame_align_up_u64(stk, al);
            out[i].in_reg  = false;
            out[i].reg_idx = 0u;
            out[i].stk_off = stk;
            stk += 4u;
        }
    }
    if (out_gp_used) *out_gp_used = gp;
    return stk;
}

static void isel_call(XtISelCtx *c, const PirInst *inst, uint32_t loc) {
    bool is_ind = (inst->op == PIR_OP_CALL_INDIRECT);
    c->mf->has_calls = true;

    MVReg ind_v = MVREG_NONE;
    if (is_ind) ind_v = mat_op(c, &inst->operands[0], loc);

    PirCallSigInfo csig;
    pir_isel_collect_call_sig(c->mod, inst, &csig);
    PirCabiRetInfo cabi_ret           = csig.cabi_ret;
    const PirParamDecl *callee_params = csig.params;
    uint32_t callee_param_count       = csig.param_count;

    uint32_t first_arg = 1u;
    MVReg multi_ret_buf = MVREG_NONE;
    if (cabi_ret.kind == PIR_CABI_RET_MULTI_REG && inst->operand_count >= 2u) {
        multi_ret_buf = mat_op(c, &inst->operands[1], loc);
        first_arg = 2u;
    }

    uint32_t nargs = (inst->operand_count > first_arg) ? (inst->operand_count - first_arg) : 0u;
    MVReg    *arg_v  = nargs ? (MVReg *)calloc(nargs, sizeof(MVReg)) : NULL;
    uint32_t *arg_al = nargs ? (uint32_t *)calloc(nargs, sizeof(uint32_t)) : NULL;
    bool     *arg_fs = nargs ? (bool *)calloc(nargs, sizeof(bool)) : NULL;
    XtArgLoc *locs   = nargs ? (XtArgLoc *)calloc(nargs, sizeof(XtArgLoc)) : NULL;
    if (nargs && (!arg_v || !arg_al || !arg_fs || !locs)) abort();

    for (uint32_t i = 0u; i < nargs; ++i) {
        const PirOperand *aop = &inst->operands[first_arg + i];
        arg_v[i] = mat_op(c, aop, loc);
        uint8_t aw = xt_val_width(aop->type);
        uint32_t pi = (first_arg - 1u) + i;

        uint32_t al = aop->call_stack_align;
        if (al == 0u && callee_params && pi < callee_param_count) al = callee_params[pi].abi_stack_align;
        arg_al[i] = al;

        bool fs = aop->call_force_stack ||
                  (callee_params && pi < callee_param_count && callee_params[pi].abi_force_stack);
        arg_fs[i] = fs;

        if (aw < 4u) {
            bool sext = (callee_params && pi < callee_param_count &&
                         (callee_params[pi].attrs & PIR_PATTR_SIGNEXT) != 0u);
            MVReg wv = new_gp(c);
            emit_ext(c, wv, arg_v[i], aw, sext, loc);
            arg_v[i] = wv;
        }
    }

    uint64_t out_bytes = xt_plan_args(nargs, arg_al, arg_fs, locs, NULL);
    uint64_t out_aligned = pir_frame_align_up_u64(out_bytes, 16u);
    if (c->mf->has_alloca_dyn) {
        if (out_aligned > 0u) {
            emit(c, minst_make_1(MI_CALL_ADJ_DOWN, 4u, loc, mop_imm((int64_t)out_aligned)));
        }
    } else if (out_aligned > c->mf->max_out_args_bytes) {
        c->mf->max_out_args_bytes = out_aligned;
    }

    for (uint32_t i = 0u; i < nargs; ++i) {
        if (!locs[i].in_reg) {
            emit(c, minst_make_2(MI_STORE_OUTARG, 4u, loc,
                mop_vreg_use(arg_v[i]), mop_imm((int64_t)locs[i].stk_off)));
        }
    }

    MPCopyEntry *ents = (MPCopyEntry *)calloc(nargs + 2u, sizeof(MPCopyEntry));
    if (!ents) abort();
    uint32_t nents = 0u;
    for (uint32_t i = 0u; i < nargs; ++i) {
        if (locs[i].in_reg) {
            MVReg p = new_gp(c);
            c->mf->vregs.data[p].fixed_preg = XT_A(2u + locs[i].reg_idx);
            ents[nents].dst        = p;
            ents[nents].src_is_imm = false;
            ents[nents].src        = arg_v[i];
            ents[nents].rclass     = MREG_CLASS_GP;
            ents[nents].byte_size  = 4u;
            nents++;
        }
    }
    if (is_ind) {
        MVReg t = new_gp(c);
        c->mf->vregs.data[t].fixed_preg = XT_SCRATCH_GP0;
        ents[nents].dst        = t;
        ents[nents].src_is_imm = false;
        ents[nents].src        = ind_v;
        ents[nents].rclass     = MREG_CLASS_GP;
        ents[nents].byte_size  = 4u;
        nents++;
        ind_v = t;
    }
    if (nents > 0u) {
        uint32_t pid = mfunc_add_pcopy(c->mf, ents, nents);
        MInst pc = minst_make(MI_PCOPY, 4u, loc);
        pc.aux_id = pid;
        emit(c, pc);
    }
    free(ents);

    if (is_ind) {
        MInst ci = minst_make_1(MI_RV32_CALL_IND, 4u, loc, mop_vreg_use(ind_v));
        ci.is_call  = true;
        emit(c, ci);
    } else {
        MInst cl = minst_make_1(MI_RV32_CALL, 4u, loc,
            mop_sym(inst->operands[0].u.sym.name, 0, true, false, false));
        cl.is_call  = true;
        emit(c, cl);
    }

    if (cabi_ret.kind == PIR_CABI_RET_MULTI_REG && multi_ret_buf != MVREG_NONE) {
        uint32_t rc = cabi_ret.reg_count;
        if (rc > 4u) rc = 4u;
        MVReg rvs[4];
        for (uint32_t k = 0u; k < rc; ++k) {
            rvs[k] = new_gp(c);
            emit(c, minst_make_2(MI_COPY, 4u, loc, mop_vreg_def(rvs[k]), mop_preg_use(XT_A(2u + k))));
        }
        uint32_t total_sz = cabi_ret.agg_size ? (uint32_t)cabi_ret.agg_size : (rc * 4u);
        bool unaligned = (cabi_ret.agg_align > 0u && cabi_ret.agg_align < 4u);
        for (uint32_t k = 0u; k < rc; ++k) {
            uint32_t off0 = k * 4u;
            uint32_t chunk = (total_sz > off0) ? (total_sz - off0) : 0u;
            if (chunk > 4u) chunk = 4u;
            if (!unaligned && chunk == 4u) {
                MInst st = minst_make_3(MI_RV32_ST, 4u, loc,
                    mop_vreg_use(rvs[k]), mop_vreg_use(multi_ret_buf), mop_imm((int64_t)off0));
                emit(c, st);
            } else {
                for (uint32_t b = 0u; b < chunk; ++b) {
                    MVReg bk = rvs[k];
                    if (b > 0u) {
                        bk = new_gp(c);
                        emit_shi(c, MI_RV32_SRLI, bk, rvs[k], (int64_t)(b * 8u), loc);
                    }
                    emit(c, minst_make_3(MI_RV32_ST, 1u, loc,
                        mop_vreg_use(bk), mop_vreg_use(multi_ret_buf), mop_imm((int64_t)(off0 + b))));
                }
            }
        }
    } else if (inst->results[0] != PIR_INVALID_ID) {
        MVReg dst = c->val_vreg[inst->results[0]];
        if (c->mf->vregs.data[dst].hint_preg == MREG_NONE) {
            c->mf->vregs.data[dst].hint_preg = XT_A2;
        }
        emit(c, minst_make_2(MI_COPY, 4u, loc, mop_vreg_def(dst), mop_preg_use(XT_A2)));
    }

    if (c->mf->has_alloca_dyn && out_aligned > 0u) {
        emit(c, minst_make_1(MI_CALL_ADJ_UP, 4u, loc, mop_imm((int64_t)out_aligned)));
    }

    free(arg_v); free(arg_al); free(arg_fs); free(locs);
}

/* =========================================================================
 * Trap, Overflow-Mul, & Div/Rem Helpers
 * ========================================================================= */

static void emit_trap_if_cmp(XtISelCtx *c, MCond cc, MVReg a, MVReg b, uint32_t loc) {
    uint32_t trap_mb = mfunc_new_block(c->mf, NULL);
    uint32_t cont_mb = mfunc_new_block(c->mf, NULL);

    MOperand rb = (b == MVREG_NONE) ? mop_imm(0) : mop_vreg_use(b);
    emit(c, minst_make_4(MI_RV32_BCC, 4u, loc,
        mop_cond(cc), mop_vreg_use(a), rb, mop_block(trap_mb)));

    emit(c, minst_make_1(MI_RV32_J, 4u, loc, mop_block(cont_mb)));
    mfunc_add_edge(c->mf, c->cur_mblk, trap_mb);
    mfunc_add_edge(c->mf, c->cur_mblk, cont_mb);

    c->cur_mblk = trap_mb;
    emit(c, minst_make(MI_RV32_UNIMP, 4u, loc));

    c->cur_mblk = cont_mb;
}

/* Compute high 32 bits of 32x32 -> 64 multiply using 16-bit splits (no muluh/mulsh required). */
static MVReg emit_mul_hi32(XtISelCtx *c, MVReg a, MVReg b, bool is_signed, uint32_t loc) {
    MVReg al = new_gp(c); emit_shi(c, MI_RV32_ANDI, al, a, 0xFFFF, loc);
    MVReg ah = new_gp(c); emit_shi(c, MI_RV32_SRLI, ah, a, 16, loc);
    MVReg bl = new_gp(c); emit_shi(c, MI_RV32_ANDI, bl, b, 0xFFFF, loc);
    MVReg bh = new_gp(c); emit_shi(c, MI_RV32_SRLI, bh, b, 16, loc);

    MVReg p0 = new_gp(c); emit_bin(c, MI_RV32_MUL, p0, al, bl, loc);
    MVReg p1 = new_gp(c); emit_bin(c, MI_RV32_MUL, p1, al, bh, loc);
    MVReg p2 = new_gp(c); emit_bin(c, MI_RV32_MUL, p2, ah, bl, loc);
    MVReg p3 = new_gp(c); emit_bin(c, MI_RV32_MUL, p3, ah, bh, loc);

    MVReg p0h = new_gp(c); emit_shi(c, MI_RV32_SRLI, p0h, p0, 16, loc);
    MVReg p1l = new_gp(c); emit_shi(c, MI_RV32_ANDI, p1l, p1, 0xFFFF, loc);
    MVReg p2l = new_gp(c); emit_shi(c, MI_RV32_ANDI, p2l, p2, 0xFFFF, loc);
    MVReg m0  = new_gp(c); emit_bin(c, MI_RV32_ADD,  m0,  p0h, p1l, loc);
    MVReg mid = new_gp(c); emit_bin(c, MI_RV32_ADD,  mid, m0,  p2l, loc);

    MVReg p1h  = new_gp(c); emit_shi(c, MI_RV32_SRLI, p1h,  p1,  16, loc);
    MVReg p2h  = new_gp(c); emit_shi(c, MI_RV32_SRLI, p2h,  p2,  16, loc);
    MVReg midh = new_gp(c); emit_shi(c, MI_RV32_SRLI, midh, mid, 16, loc);

    MVReg h0  = new_gp(c); emit_bin(c, MI_RV32_ADD, h0, p3, p1h, loc);
    MVReg h1  = new_gp(c); emit_bin(c, MI_RV32_ADD, h1, h0, p2h, loc);
    MVReg hiu = new_gp(c); emit_bin(c, MI_RV32_ADD, hiu, h1, midh, loc);

    if (!is_signed) return hiu;
    MVReg sa  = new_gp(c); emit_shi(c, MI_RV32_SRAI, sa, a, 31, loc);
    MVReg sb  = new_gp(c); emit_shi(c, MI_RV32_SRAI, sb, b, 31, loc);
    MVReg ca  = new_gp(c); emit_bin(c, MI_RV32_AND, ca, sa, b, loc);
    MVReg cb  = new_gp(c); emit_bin(c, MI_RV32_AND, cb, sb, a, loc);
    MVReg hs0 = new_gp(c); emit_bin(c, MI_RV32_SUB, hs0, hiu, ca, loc);
    MVReg his = new_gp(c); emit_bin(c, MI_RV32_SUB, his, hs0, cb, loc);
    return his;
}

static void isel_divrem(XtISelCtx *c, const PirInst *inst, uint32_t loc) {
    bool is_s   = (inst->op == PIR_OP_DIV_S || inst->op == PIR_OP_REM_S);
    bool is_rem = (inst->op == PIR_OP_REM_S || inst->op == PIR_OP_REM_U);
    uint8_t w   = xt_val_width(inst->ty);
    MVReg dst   = c->val_vreg[inst->results[0]];
    MVReg a     = mat_ext(c, &inst->operands[0], w, is_s, loc);
    MVReg b     = mat_ext(c, &inst->operands[1], w, is_s, loc);

    bool b_is_const = false;
    uint32_t b_cval = 0u;
    if (xt_eval_const_u32(c, &inst->operands[1], &b_cval)) {
        b_is_const = true;
        if (w == 1u) b_cval = is_s ? (uint32_t)(int32_t)(int8_t)b_cval : (b_cval & 0xFFu);
        else if (w == 2u) b_cval = is_s ? (uint32_t)(int32_t)(int16_t)b_cval : (b_cval & 0xFFFFu);
    }

    bool skip_div0 = (b_is_const && b_cval != 0u) ||
                     (inst->operands[1].kind == PIR_OPER_VAL &&
                      c->div_chk_blk == c->cur_pblk &&
                      c->div_chk_val == inst->operands[1].u.val);
    if (!skip_div0) {
        emit_trap_if_cmp(c, MCOND_EQ, b, MVREG_NONE, loc);
        if (inst->operands[1].kind == PIR_OPER_VAL) {
            c->div_chk_blk = c->cur_pblk;
            c->div_chk_val = inst->operands[1].u.val;
        }
    }

    /* Reuse quotient from an earlier same-block div(a, b): rem = a - q * b (4 cyc vs rems 8 cyc!). */
    if (is_rem && inst->operands[0].kind == PIR_OPER_VAL && inst->operands[1].kind == PIR_OPER_VAL &&
        c->last_div_blk == c->cur_pblk &&
        c->last_div_a == inst->operands[0].u.val &&
        c->last_div_b == inst->operands[1].u.val &&
        c->last_div_w == w && c->last_div_signed == is_s &&
        c->last_div_q != MVREG_NONE) {
        MVReg prod = new_gp(c);
        emit_bin(c, MI_RV32_MUL, prod, c->last_div_q, b, loc);
        emit_bin(c, MI_RV32_SUB, dst, a, prod, loc);
        return;
    }

    /* Skip impossible INT_MIN / -1 guard if a >= 0, b >= 0, or b is const != -1. */
    bool need_ovf_chk = is_s;
    if (need_ovf_chk) {
        if (b_is_const && b_cval != 0xFFFFFFFFu) need_ovf_chk = false;
        else if (w == 4u && (xt_op_is_nonneg_i32(c, &inst->operands[0]) ||
                             xt_op_is_nonneg_i32(c, &inst->operands[1]))) {
            need_ovf_chk = false;
        }
    }

    MVReg is_min_m1 = MVREG_NONE;
    MVReg call_b = b;
    if (need_ovf_chk) {
        uint32_t min_v = (w == 1u) ? 0xFFFFFF80u : (w == 2u) ? 0xFFFF8000u : 0x80000000u;
        MVReg min_r = new_gp(c); emit_li(c, min_r, min_v, loc);
        MVReg m1_r  = new_gp(c); emit_li(c, m1_r, 0xFFFFFFFFu, loc);

        MVReg eq_min = new_gp(c); emit_cmp_set(c, PIR_OP_CMP_EQ, eq_min, a, min_r, loc);
        MVReg eq_m1  = new_gp(c); emit_cmp_set(c, PIR_OP_CMP_EQ, eq_m1, b, m1_r, loc);

        is_min_m1 = new_gp(c);
        emit_bin(c, MI_RV32_AND, is_min_m1, eq_min, eq_m1, loc);

        if (inst->flags & PIR_FLAG_WRAP) {
            MVReg one_r = new_gp(c); emit_li(c, one_r, 1u, loc);
            call_b = new_gp(c);
            emit_select_ex(c, call_b, is_min_m1, true, one_r, b, loc);
        } else {
            emit_trap_if_cmp(c, MCOND_NE, is_min_m1, MVREG_NONE, loc);
        }
    }

    MVReg raw = (need_ovf_chk && (inst->flags & PIR_FLAG_WRAP)) ? new_gp(c) : dst;
    MOpcode dop = is_rem ? (is_s ? MI_RV32_REM : MI_RV32_REMU)
                         : (is_s ? MI_RV32_DIV : MI_RV32_DIVU);
    emit_bin(c, dop, raw, a, call_b, loc);

    if (need_ovf_chk && (inst->flags & PIR_FLAG_WRAP) && is_min_m1 != MVREG_NONE) {
        uint32_t wv_imm = is_rem ? 0u : ((w == 1u) ? 0xFFFFFF80u : (w == 2u) ? 0xFFFF8000u : 0x80000000u);
        MVReg wv = new_gp(c); emit_li(c, wv, wv_imm, loc);
        emit_select_ex(c, dst, is_min_m1, true, wv, raw, loc);
    }

    if (!is_rem && !need_ovf_chk &&
        inst->operands[0].kind == PIR_OPER_VAL && inst->operands[1].kind == PIR_OPER_VAL) {
        c->last_div_blk    = c->cur_pblk;
        c->last_div_a      = inst->operands[0].u.val;
        c->last_div_b      = inst->operands[1].u.val;
        c->last_div_q      = dst;
        c->last_div_w      = w;
        c->last_div_signed = is_s;
    }
}

/* =========================================================================
 * Main Instruction Selection
 * ========================================================================= */

static void isel_inst(XtISelCtx *c, PirInstId iid, const PirInst *inst) {
    if (c->inst_fused && c->inst_fused[iid]) return;
    uint32_t loc = inst->loc_idx;

    switch (inst->op) {
        case PIR_OP_CONST: {
            MVReg dst = c->val_vreg[inst->results[0]];
            if (inst->operands[0].kind == PIR_OPER_SYM) {
                emit_sym_addr(c, dst, inst->operands[0].u.sym.name, inst->operands[0].u.sym.offset, loc);
            } else {
                emit_li(c, dst, pir_isel_eval_imm_u32(&inst->operands[0]), loc);
            }
            return;
        }

        case PIR_OP_ADDR: {
            MVReg dst = c->val_vreg[inst->results[0]];
            emit_sym_addr(c, dst, inst->operands[0].u.sym.name, inst->operands[0].u.sym.offset, loc);
            return;
        }

        case PIR_OP_ALLOCA_PTR: {
            MVReg dst = c->val_vreg[inst->results[0]];
            emit(c, minst_make_3(MI_FRAME_ADDR, 4u, loc,
                mop_vreg_def(dst), mop_slot(c->alloca_slot[iid]), mop_imm(0)));
            return;
        }

        case PIR_OP_ALLOCA_DYN: {
            c->mf->has_alloca_dyn = true;
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg sz  = mat_op(c, &inst->operands[0], loc);
            uint32_t al = (inst->align > 16u) ? inst->align : 16u;
            if ((al & (al - 1u)) != 0u) al = 16u;

            MVReg adj = new_gp(c);
            emit_shi(c, MI_RV32_ADDI, adj, sz, (int64_t)(al - 1u), loc);

            MVReg mk = new_gp(c); emit_li(c, mk, (uint32_t)(0u - al), loc);
            MVReg rsz = new_gp(c); emit_bin(c, MI_RV32_AND, rsz, adj, mk, loc);

            MVReg cur_sp = new_gp(c);
            emit(c, minst_make_2(MI_COPY, 4u, loc, mop_vreg_def(cur_sp), mop_preg_use(XT_SP)));

            MVReg nsp = new_gp(c);
            emit_bin(c, MI_RV32_SUB, nsp, cur_sp, rsz, loc);
            if (al > 16u) {
                MVReg asp = new_gp(c);
                emit_bin(c, MI_RV32_AND, asp, nsp, mk, loc);
                nsp = asp;
            }
            emit(c, minst_make_2(MI_RV32_MOV_SP, 4u, loc, mop_preg_def(XT_SP), mop_vreg_use(nsp)));
            emit_copy(c, dst, nsp, loc);
            return;
        }

        case PIR_OP_STACKSAVE: {
            MVReg dst = c->val_vreg[inst->results[0]];
            emit(c, minst_make_2(MI_COPY, 4u, loc, mop_vreg_def(dst), mop_preg_use(XT_SP)));
            return;
        }

        case PIR_OP_STACKRESTORE: {
            MVReg s = mat_op(c, &inst->operands[0], loc);
            emit(c, minst_make_2(MI_RV32_MOV_SP, 4u, loc, mop_preg_def(XT_SP), mop_vreg_use(s)));
            return;
        }

        case PIR_OP_VA_START: {
            MVReg ap = mat_op(c, &inst->operands[0], loc);
            emit(c, minst_make_1(MI_VA_START, 4u, loc, mop_vreg_use(ap)));
            return;
        }

        case PIR_OP_VA_END:
            return;

        case PIR_OP_PTR_ADD: {
            MVReg dst  = c->val_vreg[inst->results[0]];
            if (c->inst_sr_ptr && c->inst_sr_ptr[iid] != 0u && c->blk_sr &&
                c->blk_sr[c->cur_pblk].active) {
                uint32_t pi = (uint32_t)c->inst_sr_ptr[iid] - 1u;
                emit_copy(c, dst, c->blk_sr[c->cur_pblk].ptrs[pi].ptr_vreg, loc);
                return;
            }
            MVReg base = mat_op(c, &inst->operands[0], loc);
            if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                int32_t off = (int32_t)pir_isel_eval_imm_u32(&inst->operands[1]);
                if (off == 0) emit_copy(c, dst, base, loc);
                else          emit_shi(c, MI_RV32_ADDI, dst, base, off, loc);
            } else {
                MVReg idx = mat_op(c, &inst->operands[1], loc);
                emit_bin(c, MI_RV32_ADD, dst, base, idx, loc);
            }
            return;
        }

        case PIR_OP_LOAD: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t w = xt_val_width(inst->ty);
            if (inst->align > 0u && inst->align < w && w > 1u) {
                MVReg ptr = mat_op(c, &inst->operands[0], loc);
                MVReg acc = new_gp(c);
                MInst l0 = minst_make_3(MI_RV32_LD, 1u, loc, mop_vreg_def(acc), mop_vreg_use(ptr), mop_imm(0));
                l0.is_signed = false;
                emit(c, l0);
                for (uint8_t k = 1u; k < w; ++k) {
                    MVReg bk = new_gp(c);
                    MInst lk = minst_make_3(MI_RV32_LD, 1u, loc,
                        mop_vreg_def(bk), mop_vreg_use(ptr), mop_imm((int64_t)k));
                    lk.is_signed = false;
                    emit(c, lk);

                    MVReg sh = new_gp(c);
                    emit_shi(c, MI_RV32_SLLI, sh, bk, (int64_t)(k * 8u), loc);

                    MVReg nxt = (k + 1u == w) ? dst : new_gp(c);
                    emit_bin(c, MI_RV32_OR, nxt, acc, sh, loc);
                    acc = nxt;
                }
            } else {
                bool is_s = (c->load_signed_ext && c->load_signed_ext[iid] != 0u);
                if (w == 1u && is_s && c->val_demand_bytes &&
                    inst->results[0] < c->fn->values.len &&
                    c->val_demand_bytes[inst->results[0]] <= 1u) {
                    is_s = false;
                }
                uint32_t slot = UINT32_MAX;
                const PirOperand *base_op = &inst->operands[0];
                int64_t disp = 0;
                xt_resolve_mem_addr(c, &inst->operands[0], w, &slot, &base_op, &disp);
                if (slot != UINT32_MAX) {
                    MInst ld = minst_make_3(MI_LOAD_SLOT, w, loc,
                        mop_vreg_def(dst), mop_slot(slot), mop_imm(disp));
                    ld.is_signed = is_s;
                    emit(c, ld);
                    return;
                }
                MVReg ptr = mat_op(c, base_op, loc);
                MInst ld = minst_make_3(MI_RV32_LD, w, loc,
                    mop_vreg_def(dst), mop_vreg_use(ptr), mop_imm(disp));
                ld.is_signed = is_s;
                emit(c, ld);
            }
            return;
        }

        case PIR_OP_STORE: {
            MVReg val = mat_op(c, &inst->operands[0], loc);
            uint8_t w = xt_val_width(inst->ty);
            if (inst->align > 0u && inst->align < w && w > 1u) {
                MVReg ptr = mat_op(c, &inst->operands[1], loc);
                for (uint8_t k = 0u; k < w; ++k) {
                    MVReg bk = val;
                    if (k > 0u) {
                        bk = new_gp(c);
                        emit_shi(c, MI_RV32_SRLI, bk, val, (int64_t)(k * 8u), loc);
                    }
                    emit(c, minst_make_3(MI_RV32_ST, 1u, loc,
                        mop_vreg_use(bk), mop_vreg_use(ptr), mop_imm((int64_t)k)));
                }
            } else {
                uint32_t slot = UINT32_MAX;
                const PirOperand *base_op = &inst->operands[1];
                int64_t disp = 0;
                xt_resolve_mem_addr(c, &inst->operands[1], w, &slot, &base_op, &disp);
                if (slot != UINT32_MAX) {
                    emit(c, minst_make_3(MI_STORE_SLOT, w, loc,
                        mop_vreg_use(val), mop_slot(slot), mop_imm(disp)));
                    return;
                }
                MVReg ptr = mat_op(c, base_op, loc);
                emit(c, minst_make_3(MI_RV32_ST, w, loc,
                    mop_vreg_use(val), mop_vreg_use(ptr), mop_imm(disp)));
            }
            return;
        }

        case PIR_OP_ADD:
        case PIR_OP_SUB: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t w = xt_val_width(inst->ty);
            bool trap_s = (inst->flags & PIR_FLAG_TRAP_S) != 0u;
            bool trap_u = (inst->flags & PIR_FLAG_TRAP_U) != 0u;
            bool is_add = (inst->op == PIR_OP_ADD);

            if (!trap_s && !trap_u) {
                if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                    int32_t imm = (int32_t)pir_isel_eval_imm_u32(&inst->operands[1]);
                    int32_t adj = is_add ? imm : (int32_t)(0u - (uint32_t)imm);
                    /* Post-increment cancellation: (x + c1) + c2 -> x when (c1 + c2) == 0 (mod w). */
                    if (inst->operands[0].kind == PIR_OPER_VAL && c->val_def_inst) {
                        PirValueId lv = inst->operands[0].u.val;
                        PirInstId di = (lv < c->fn->values.len) ? c->val_def_inst[lv] : PIR_INVALID_ID;
                        /* Peel optional TRUNC of same or wider width. */
                        while (di != PIR_INVALID_ID && c->fn->insts.data[di].op == PIR_OP_TRUNC &&
                               c->fn->insts.data[di].operands[0].kind == PIR_OPER_VAL) {
                            lv = c->fn->insts.data[di].operands[0].u.val;
                            di = (lv < c->fn->values.len) ? c->val_def_inst[lv] : PIR_INVALID_ID;
                        }
                        if (di != PIR_INVALID_ID) {
                            const PirInst *d = &c->fn->insts.data[di];
                            if ((d->op == PIR_OP_ADD || d->op == PIR_OP_SUB) &&
                                (d->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) == 0u &&
                                d->operands[0].kind == PIR_OPER_VAL &&
                                d->operands[1].kind == PIR_OPER_IMM_INT) {
                                int32_t imm1 = (int32_t)pir_isel_eval_imm_u32(&d->operands[1]);
                                int32_t adj1 = (d->op == PIR_OP_ADD) ? imm1 : (int32_t)(0u - (uint32_t)imm1);
                                uint32_t sum = (uint32_t)adj1 + (uint32_t)adj;
                                uint32_t wmask = (w == 1u) ? 0xFFu : (w == 2u) ? 0xFFFFu : 0xFFFFFFFFu;
                                if ((sum & wmask) == 0u) {
                                    MVReg orig = mat_op(c, &d->operands[0], loc);
                                    emit_copy(c, dst, orig, loc);
                                    return;
                                }
                            }
                        }
                    }
                    MVReg lhs = mat_op(c, &inst->operands[0], loc);
                    if (adj == 0) emit_copy(c, dst, lhs, loc);
                    else          emit_shi(c, MI_RV32_ADDI, dst, lhs, (int64_t)adj, loc);
                    return;
                }
                if (is_add && inst->operands[0].kind == PIR_OPER_IMM_INT) {
                    MVReg rhs = mat_op(c, &inst->operands[1], loc);
                    int32_t imm = (int32_t)pir_isel_eval_imm_u32(&inst->operands[0]);
                    if (imm == 0) emit_copy(c, dst, rhs, loc);
                    else          emit_shi(c, MI_RV32_ADDI, dst, rhs, (int64_t)imm, loc);
                    return;
                }
                MVReg lhs = mat_op(c, &inst->operands[0], loc);
                MVReg rhs = mat_op(c, &inst->operands[1], loc);
                emit_bin(c, is_add ? MI_RV32_ADD : MI_RV32_SUB, dst, lhs, rhs, loc);
                return;
            }

            MVReg lhs = mat_ext(c, &inst->operands[0], w, trap_s, loc);
            MVReg rhs = mat_ext(c, &inst->operands[1], w, trap_s, loc);
            MVReg raw = new_gp(c);
            emit_bin(c, is_add ? MI_RV32_ADD : MI_RV32_SUB, raw, lhs, rhs, loc);
            if (w < 4u) {
                MVReg ext_r = new_gp(c);
                emit_ext(c, ext_r, raw, w, trap_s, loc);
                emit_trap_if_cmp(c, MCOND_NE, raw, ext_r, loc);
            } else if (trap_u) {
                emit_trap_if_cmp(c, MCOND_CC, is_add ? raw : lhs, is_add ? lhs : rhs, loc);
            } else {
                MVReg x1 = new_gp(c), x2 = new_gp(c), ov = new_gp(c);
                emit_bin(c, MI_RV32_XOR, x1, is_add ? raw : lhs, is_add ? lhs : rhs, loc);
                emit_bin(c, MI_RV32_XOR, x2, raw, is_add ? rhs : lhs, loc);
                emit_bin(c, MI_RV32_AND, ov, x1, x2, loc);
                emit_trap_if_cmp(c, MCOND_LT, ov, MVREG_NONE, loc);
            }
            emit_copy(c, dst, raw, loc);
            return;
        }

        case PIR_OP_MUL: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t w = xt_val_width(inst->ty);
            bool trap_s = (inst->flags & PIR_FLAG_TRAP_S) != 0u;
            bool trap_u = (inst->flags & PIR_FLAG_TRAP_U) != 0u;

            if (!trap_s && !trap_u) {
                uint32_t cv = 0u;
                const PirOperand *rop = NULL;
                if (xt_eval_const_u32(c, &inst->operands[1], &cv)) rop = &inst->operands[0];
                else if (xt_eval_const_u32(c, &inst->operands[0], &cv)) rop = &inst->operands[1];
                if (rop) {
                    if (cv == 0u) { emit_li(c, dst, 0u, loc); return; }
                    MVReg v = mat_op(c, rop, loc);
                    if (cv == 1u) { emit_copy(c, dst, v, loc); return; }
                    if (cv == 0xFFFFFFFFu) {
                        MVReg z = new_gp(c); emit_li(c, z, 0u, loc);
                        emit_bin(c, MI_RV32_SUB, dst, z, v, loc);
                        return;
                    }
                    if ((cv & (cv - 1u)) == 0u) {
                        uint32_t sh = 0u;
                        while ((cv >> sh) > 1u) sh++;
                        emit_shi(c, MI_RV32_SLLI, dst, v, (int64_t)sh, loc);
                        return;
                    }
                    if (cv == 3u || cv == 5u || cv == 9u) {
                        uint32_t sh = (cv == 3u) ? 1u : (cv == 5u) ? 2u : 3u;
                        MVReg t = new_gp(c);
                        emit_shi(c, MI_RV32_SLLI, t, v, (int64_t)sh, loc);
                        emit_bin(c, MI_RV32_ADD, dst, t, v, loc);
                        return;
                    }
                    if (cv == 7u) {
                        MVReg t = new_gp(c);
                        emit_shi(c, MI_RV32_SLLI, t, v, 3, loc);
                        emit_bin(c, MI_RV32_SUB, dst, t, v, loc);
                        return;
                    }
                }
                MVReg lhs = mat_op(c, &inst->operands[0], loc);
                MVReg rhs = mat_op(c, &inst->operands[1], loc);
                emit_bin(c, MI_RV32_MUL, dst, lhs, rhs, loc);
                return;
            }
            MVReg lhs = mat_ext(c, &inst->operands[0], w, trap_s, loc);
            MVReg rhs = mat_ext(c, &inst->operands[1], w, trap_s, loc);
            MVReg lo  = new_gp(c);
            emit_bin(c, MI_RV32_MUL, lo, lhs, rhs, loc);
            if (w < 4u) {
                MVReg ext_r = new_gp(c);
                emit_ext(c, ext_r, lo, w, trap_s, loc);
                emit_trap_if_cmp(c, MCOND_NE, lo, ext_r, loc);
            } else {
                MVReg hi = emit_mul_hi32(c, lhs, rhs, trap_s, loc);
                if (trap_u) {
                    emit_trap_if_cmp(c, MCOND_NE, hi, MVREG_NONE, loc);
                } else {
                    MVReg sgn = new_gp(c);
                    emit_shi(c, MI_RV32_SRAI, sgn, lo, 31, loc);
                    emit_trap_if_cmp(c, MCOND_NE, hi, sgn, loc);
                }
            }
            emit_copy(c, dst, lo, loc);
            return;
        }

        case PIR_OP_DIV_S:
        case PIR_OP_DIV_U:
        case PIR_OP_REM_S:
        case PIR_OP_REM_U:
            isel_divrem(c, inst, loc);
            return;

        case PIR_OP_AND:
        case PIR_OP_OR:
        case PIR_OP_XOR: {
            MVReg dst = c->val_vreg[inst->results[0]];
            if (inst->op == PIR_OP_OR && c->or_rotr_sh && c->or_rotr_sh[iid] != 0u) {
                MVReg src = c->val_vreg[c->or_rotr_src[iid]];
                MInst rr = minst_make_3(MI_RV32_SRLI, 4u, loc,
                    mop_vreg_def(dst), mop_vreg_use(src), mop_imm((int64_t)c->or_rotr_sh[iid]));
                rr.aux_id = 1u; /* 32-bit rotr */
                emit(c, rr);
                return;
            }
            if (inst->op == PIR_OP_AND) {
                const PirOperand *imm_op = NULL;
                const PirOperand *reg_op = NULL;
                if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                    reg_op = &inst->operands[0]; imm_op = &inst->operands[1];
                } else if (inst->operands[0].kind == PIR_OPER_IMM_INT) {
                    reg_op = &inst->operands[1]; imm_op = &inst->operands[0];
                }
                if (imm_op) {
                    uint32_t mask = pir_isel_eval_imm_u32(imm_op);
                    if (mask == 0u) {
                        emit_li(c, dst, 0u, loc);
                        return;
                    }
                    if (mask == 0xFFFFFFFFu) {
                        MVReg src = mat_op(c, reg_op, loc);
                        emit_copy(c, dst, src, loc);
                        return;
                    }
                    if (xt_is_extui_mask(mask)) {
                        MVReg src = mat_op(c, reg_op, loc);
                        emit_shi(c, MI_RV32_ANDI, dst, src, (int64_t)(uint64_t)mask, loc);
                        return;
                    }
                }
            }
            MVReg a = mat_op(c, &inst->operands[0], loc);
            MVReg b = mat_op(c, &inst->operands[1], loc);
            MOpcode mop = (inst->op == PIR_OP_AND) ? MI_RV32_AND
                        : (inst->op == PIR_OP_OR)  ? MI_RV32_OR : MI_RV32_XOR;
            emit_bin(c, mop, dst, a, b, loc);
            return;
        }

        case PIR_OP_SHL:
        case PIR_OP_SHR:
        case PIR_OP_SAR: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t w = xt_val_width(inst->ty);
            uint32_t bits = (uint32_t)w * 8u;
            bool is_sar = (inst->op == PIR_OP_SAR);
            bool is_shr = (inst->op == PIR_OP_SHR || is_sar);
            MVReg lhs = is_shr ? mat_ext(c, &inst->operands[0], w, is_sar, loc)
                               : mat_op(c, &inst->operands[0], loc);
            if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                uint32_t sh = pir_isel_eval_imm_u32(&inst->operands[1]);
                if (inst->flags & PIR_FLAG_TRAP) {
                    if (sh >= bits) { emit(c, minst_make(MI_RV32_UNIMP, 4u, loc)); return; }
                } else {
                    sh &= (bits - 1u);
                }
                if (sh == 0u) { emit_copy(c, dst, lhs, loc); return; }
                MOpcode mop = (inst->op == PIR_OP_SHL) ? MI_RV32_SLLI
                            : is_sar ? MI_RV32_SRAI : MI_RV32_SRLI;
                emit_shi(c, mop, dst, lhs, (int64_t)sh, loc);
            } else {
                MVReg rhs = mat_ext(c, &inst->operands[1], w, false, loc);
                if (inst->flags & PIR_FLAG_TRAP) {
                    MVReg lim = new_gp(c); emit_li(c, lim, bits, loc);
                    emit_trap_if_cmp(c, MCOND_CS, rhs, lim, loc);
                }
                MVReg shv = rhs;
                if (bits < 32u) {
                    shv = new_gp(c);
                    emit_shi(c, MI_RV32_ANDI, shv, rhs, (int64_t)(bits - 1u), loc);
                }
                MOpcode mop = (inst->op == PIR_OP_SHL) ? MI_RV32_SLL
                            : is_sar ? MI_RV32_SRA : MI_RV32_SRL;
                emit_bin(c, mop, dst, lhs, shv, loc);
            }
            return;
        }

        case PIR_OP_TRUNC:
        case PIR_OP_PTRTOINT:
        case PIR_OP_INTTOPTR:
        case PIR_OP_ADDRSPACECAST:
        case PIR_OP_BITCAST: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg src = mat_op(c, &inst->operands[0], loc);
            emit_copy(c, dst, src, loc);
            return;
        }

        case PIR_OP_ZEXT:
        case PIR_OP_SEXT: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t sw = xt_val_width(inst->operands[0].type);
            bool is_sext = (inst->op == PIR_OP_SEXT);
            if (c->val_demand_bytes && inst->results[0] < c->fn->values.len &&
                c->val_demand_bytes[inst->results[0]] <= sw) {
                MVReg src = mat_op(c, &inst->operands[0], loc);
                emit_copy(c, dst, src, loc);
                return;
            }
            if (sw < 4u &&
                ((!is_sext && xt_is_already_zext_subword(c, &inst->operands[0], sw)) ||
                 (is_sext && xt_is_already_sext_subword(c, &inst->operands[0], sw)))) {
                MVReg src = mat_op(c, &inst->operands[0], loc);
                emit_copy(c, dst, src, loc);
                return;
            }
            MVReg src = mat_op(c, &inst->operands[0], loc);
            emit_ext(c, dst, src, sw, is_sext, loc);
            return;
        }

        case PIR_OP_CMP_EQ:
        case PIR_OP_CMP_NE:
        case PIR_OP_CMP_LT_S:
        case PIR_OP_CMP_LE_S:
        case PIR_OP_CMP_GT_S:
        case PIR_OP_CMP_GE_S:
        case PIR_OP_CMP_LT_U:
        case PIR_OP_CMP_LE_U:
        case PIR_OP_CMP_GT_U:
        case PIR_OP_CMP_GE_U: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t w = xt_val_width(inst->ty);
            bool is_s = (inst->op == PIR_OP_CMP_LT_S || inst->op == PIR_OP_CMP_LE_S ||
                         inst->op == PIR_OP_CMP_GT_S || inst->op == PIR_OP_CMP_GE_S);
            if (inst->op == PIR_OP_CMP_EQ || inst->op == PIR_OP_CMP_NE) {
                MOpcode zop = (inst->op == PIR_OP_CMP_EQ) ? MI_RV32_SEQZ : MI_RV32_SNEZ;
                if (xt_op_is_zero_for_w(&inst->operands[1], w)) {
                    MVReg a = mat_ext(c, &inst->operands[0], w, false, loc);
                    emit(c, minst_make_2(zop, 4u, loc, mop_vreg_def(dst), mop_vreg_use(a)));
                    return;
                }
                if (xt_op_is_zero_for_w(&inst->operands[0], w)) {
                    MVReg b = mat_ext(c, &inst->operands[1], w, false, loc);
                    emit(c, minst_make_2(zop, 4u, loc, mop_vreg_def(dst), mop_vreg_use(b)));
                    return;
                }
            }
            MVReg a = mat_ext(c, &inst->operands[0], w, is_s, loc);
            MVReg b = mat_ext(c, &inst->operands[1], w, is_s, loc);
            emit_cmp_set(c, inst->op, dst, a, b, loc);
            return;
        }

        case PIR_OP_SELECT: {
            MVReg dst = c->val_vreg[inst->results[0]];
            bool inv = (c->sel_bit_inv && c->sel_bit_inv[iid] != 0u);
            const PirOperand *t_op = inv ? &inst->operands[2] : &inst->operands[1];
            const PirOperand *f_op = inv ? &inst->operands[1] : &inst->operands[2];
            MVReg mask = MVREG_NONE;
            if (c->sel_bit_k && c->sel_bit_k[iid] != 0u) {
                uint8_t bit = (uint8_t)(c->sel_bit_k[iid] - 1u);
                MVReg xv = c->val_vreg[c->sel_bit_x[iid]];
                mask = new_gp(c);
                if (bit == 31u) {
                    emit_shi(c, MI_RV32_SRAI, mask, xv, 31, loc);
                } else {
                    MVReg t = new_gp(c);
                    emit_shi(c, MI_RV32_SLLI, t, xv, (int64_t)(31u - bit), loc);
                    emit_shi(c, MI_RV32_SRAI, mask, t, 31, loc);
                }
            } else {
                bool is_bool = (inst->operands[0].kind == PIR_OPER_VAL && c->val_is_bool &&
                                inst->operands[0].u.val < c->fn->values.len &&
                                c->val_is_bool[inst->operands[0].u.val] != 0u);
                MVReg cond = is_bool ? mat_op(c, &inst->operands[0], loc)
                                     : mat_ext(c, &inst->operands[0], 1u, false, loc);
                MVReg nz = cond;
                if (!is_bool) {
                    nz = new_gp(c);
                    emit(c, minst_make_2(MI_RV32_SNEZ, 4u, loc, mop_vreg_def(nz), mop_vreg_use(cond)));
                }
                MVReg z = new_gp(c); emit_li(c, z, 0u, loc);
                mask = new_gp(c); emit_bin(c, MI_RV32_SUB, mask, z, nz, loc);
            }
            if (c->sel_xor_opt && c->sel_xor_opt[iid] != 0u) {
                MVReg fv = mat_op(c, f_op, loc);
                MVReg cv = mat_op(c, &c->sel_xor_c[iid], loc);
                MVReg part = new_gp(c);
                emit_bin(c, MI_RV32_AND, part, cv, mask, loc);
                emit_bin(c, MI_RV32_XOR, dst, fv, part, loc);
                return;
            }
            uint32_t f_imm = 0u;
            if (xt_eval_const_u32(c, f_op, &f_imm) && f_imm == 0u) {
                MVReg tv = mat_op(c, t_op, loc);
                emit_bin(c, MI_RV32_AND, dst, tv, mask, loc);
                return;
            }
            MVReg tv = mat_op(c, t_op, loc);
            MVReg fv = mat_op(c, f_op, loc);
            MVReg diff = new_gp(c); emit_bin(c, MI_RV32_XOR, diff, tv, fv, loc);
            MVReg part = new_gp(c); emit_bin(c, MI_RV32_AND, part, diff, mask, loc);
            emit_bin(c, MI_RV32_XOR, dst, fv, part, loc);
            return;
        }

        case PIR_OP_FENCE:
            emit(c, minst_make(MI_RV32_FENCE, 4u, loc));
            return;

        case PIR_OP_ATOMIC_LOAD: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg ptr = mat_op(c, &inst->operands[0], loc);
            MInst ld = minst_make_3(MI_RV32_LD, xt_val_width(inst->ty), loc,
                mop_vreg_def(dst), mop_vreg_use(ptr), mop_imm(0));
            ld.is_signed = false;
            emit(c, ld);
            emit(c, minst_make(MI_RV32_FENCE, 4u, loc));
            return;
        }

        case PIR_OP_ATOMIC_STORE: {
            MVReg val = mat_op(c, &inst->operands[0], loc);
            MVReg ptr = mat_op(c, &inst->operands[1], loc);
            emit(c, minst_make(MI_RV32_FENCE, 4u, loc));
            emit(c, minst_make_3(MI_RV32_ST, xt_val_width(inst->ty), loc,
                mop_vreg_use(val), mop_vreg_use(ptr), mop_imm(0)));
            emit(c, minst_make(MI_RV32_FENCE, 4u, loc));
            return;
        }

        case PIR_OP_ATOMIC_RMW: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg ptr = mat_op(c, &inst->operands[0], loc);
            MVReg val = mat_op(c, &inst->operands[1], loc);
            MInst ar = minst_make_3(MI_RV32_ATOMIC_RMW, xt_val_width(inst->ty), loc,
                mop_vreg_def_ec(dst), mop_vreg_use(ptr), mop_vreg_use(val));
            ar.aux_id   = (uint32_t)inst->rmw_op;
            emit(c, ar);
            return;
        }

        case PIR_OP_ATOMIC_CMPXCHG: {
            MVReg d_old = c->val_vreg[inst->results[0]];
            MVReg d_ok  = c->val_vreg[inst->results[1]];
            uint8_t w = xt_val_width(inst->ty);
            MVReg ptr = mat_op(c, &inst->operands[0], loc);
            MVReg exp = mat_ext(c, &inst->operands[1], w, false, loc);
            MVReg des = mat_op(c, &inst->operands[2], loc);

            MVReg p_old = new_gp(c); c->mf->vregs.data[p_old].fixed_preg = XT_A2;
            MVReg p_ok  = new_gp(c); c->mf->vregs.data[p_ok].fixed_preg  = XT_A3;
            MVReg p_ptr = new_gp(c); c->mf->vregs.data[p_ptr].fixed_preg = XT_A4;
            MVReg p_exp = new_gp(c); c->mf->vregs.data[p_exp].fixed_preg = XT_A5;
            MVReg p_des = new_gp(c); c->mf->vregs.data[p_des].fixed_preg = XT_A6;
            MPCopyEntry ents[3];
            ents[0].dst = p_ptr; ents[0].src_is_imm = false; ents[0].src = ptr; ents[0].rclass = MREG_CLASS_GP; ents[0].byte_size = 4u;
            ents[1].dst = p_exp; ents[1].src_is_imm = false; ents[1].src = exp; ents[1].rclass = MREG_CLASS_GP; ents[1].byte_size = 4u;
            ents[2].dst = p_des; ents[2].src_is_imm = false; ents[2].src = des; ents[2].rclass = MREG_CLASS_GP; ents[2].byte_size = 4u;
            uint32_t pid = mfunc_add_pcopy(c->mf, ents, 3u);
            MInst pc = minst_make(MI_PCOPY, 4u, loc); pc.aux_id = pid; emit(c, pc);

            MInst ac = minst_make(MI_RV32_ATOMIC_CAS, w, loc);
            ac.op_count = 5u;
            ac.ops[0] = mop_vreg_def_ec(p_old);
            ac.ops[1] = mop_vreg_def_ec(p_ok);
            ac.ops[2] = mop_vreg_use(p_ptr);
            ac.ops[3] = mop_vreg_use(p_exp);
            ac.ops[4] = mop_vreg_use(p_des);
            emit(c, ac);
            emit_copy(c, d_old, p_old, loc);
            emit_copy(c, d_ok,  p_ok,  loc);
            return;
        }

        case PIR_OP_CALL:
        case PIR_OP_CALL_INDIRECT:
            isel_call(c, inst, loc);
            return;

        case PIR_OP_JMP: {
            emit_branch_pcopy(c, &inst->targets[0], loc);
            uint32_t dst_mb = c->blk_map[inst->targets[0].target];
            emit(c, minst_make_1(MI_RV32_J, 4u, loc, mop_block(dst_mb)));
            mfunc_add_edge(c->mf, c->cur_mblk, dst_mb);
            return;
        }

        case PIR_OP_BR: {
            const XtLoopSR *sr = (c->blk_sr && c->cur_pblk < c->fn->blocks.len &&
                                  c->blk_sr[c->cur_pblk].active &&
                                  c->blk_sr[c->cur_pblk].br_iid == iid)
                                 ? &c->blk_sr[c->cur_pblk] : NULL;
            if (sr) {
                /* Emit strength-reduced pointer IV increments before the loop branch. */
                for (uint32_t k = 0u; k < sr->num_ptrs; ++k) {
                    const XtPtrSR *ps = &sr->ptrs[k];
                    if (ps->has_mul_inv) {
                        emit_bin(c, MI_RV32_ADD, ps->ptr_vreg, ps->ptr_vreg, ps->stride_vreg, loc);
                    } else {
                        emit_shi(c, MI_RV32_ADDI, ps->ptr_vreg, ps->ptr_vreg,
                                 (int64_t)(1u << ps->shift), loc);
                    }
                }
            }

            uint32_t t_mb = resolve_edge_target(c, &inst->targets[0], loc);
            uint32_t f_mb = resolve_edge_target(c, &inst->targets[1], loc);

            if (sr && sr->countdown) {
                emit_shi(c, MI_RV32_ADDI, sr->rem_vreg, sr->rem_vreg, -1, loc);
                MCond cc = sr->exit_on_true ? MCOND_LT : MCOND_GE;
                emit(c, minst_make_4(MI_RV32_BCC, 4u, loc,
                    mop_cond(cc), mop_vreg_use(sr->rem_vreg), mop_imm(0), mop_block(t_mb)));
                emit(c, minst_make_1(MI_RV32_J, 4u, loc, mop_block(f_mb)));
                mfunc_add_edge(c->mf, c->cur_mblk, t_mb);
                mfunc_add_edge(c->mf, c->cur_mblk, f_mb);
                return;
            }

            if (c->is_fusion_root && c->is_fusion_root[iid] && inst->operands[0].kind == PIR_OPER_VAL) {
                PirInstId ciid = c->val_def_inst[inst->operands[0].u.val];
                const PirInst *cmp = &c->fn->insts.data[ciid];
                uint8_t cw = xt_val_width(cmp->ty);
                bool is_s = (cmp->op == PIR_OP_CMP_LT_S || cmp->op == PIR_OP_CMP_LE_S ||
                             cmp->op == PIR_OP_CMP_GT_S || cmp->op == PIR_OP_CMP_GE_S);
                MCond cc = pir_isel_icmp_to_mcond(cmp->op);
                bool lhs_zero = xt_op_is_zero_for_w(&cmp->operands[0], cw);
                bool rhs_zero = xt_op_is_zero_for_w(&cmp->operands[1], cw);
                MOperand lo, ro;
                if (rhs_zero) {
                    lo = mop_vreg_use(mat_ext(c, &cmp->operands[0], cw, is_s, loc));
                    ro = mop_imm(0);
                } else if (lhs_zero) {
                    lo = mop_imm(0);
                    ro = mop_vreg_use(mat_ext(c, &cmp->operands[1], cw, is_s, loc));
                } else {
                    lo = mop_vreg_use(mat_ext(c, &cmp->operands[0], cw, is_s, loc));
                    ro = mop_vreg_use(mat_ext(c, &cmp->operands[1], cw, is_s, loc));
                }
                emit(c, minst_make_4(MI_RV32_BCC, 4u, loc, mop_cond(cc), lo, ro, mop_block(t_mb)));
                emit(c, minst_make_1(MI_RV32_J, 4u, loc, mop_block(f_mb)));
                mfunc_add_edge(c->mf, c->cur_mblk, t_mb);
                mfunc_add_edge(c->mf, c->cur_mblk, f_mb);
                return;
            }

            MVReg cond = mat_ext(c, &inst->operands[0], 1u, false, loc);
            emit(c, minst_make_4(MI_RV32_BCC, 4u, loc,
                mop_cond(MCOND_NE), mop_vreg_use(cond), mop_imm(0), mop_block(t_mb)));

            emit(c, minst_make_1(MI_RV32_J, 4u, loc, mop_block(f_mb)));
            mfunc_add_edge(c->mf, c->cur_mblk, t_mb);
            mfunc_add_edge(c->mf, c->cur_mblk, f_mb);
            return;
        }

        case PIR_OP_SWITCH: {
            uint8_t w = xt_val_width(inst->ty);
            MVReg val = mat_ext(c, &inst->operands[0], w, true, loc);
            uint32_t nc = inst->switch_case_count;
            uint32_t def_mb = resolve_edge_target(c, &inst->targets[0], loc);
            PirSwitchPlan plan = pir_isel_plan_switch(inst, false, 256u, 4u, 0u);

            if (plan.use_jtable) {
                uint32_t *cmblks = (uint32_t *)malloc((size_t)nc * sizeof(uint32_t));
                if (!cmblks) abort();
                for (uint32_t k = 0u; k < nc; ++k) {
                    cmblks[k] = resolve_edge_target(c, &inst->switch_cases[k].target, loc);
                }
                uint32_t jtid = pir_isel_build_jtable(c->mf, inst, &plan, def_mb, cmblks);
                free(cmblks);
                MVReg idx = val;
                if (plan.min_val != 0) {
                    idx = new_gp(c);
                    emit_shi(c, MI_RV32_ADDI, idx, val, -plan.min_val, loc);
                }
                emit(c, minst_make_2(MI_RV32_SWITCH_TBL, 4u, loc, mop_vreg_use(idx), mop_jtable(jtid)));
                mfunc_add_edge(c->mf, c->cur_mblk, def_mb);
                const MJTable *jt = &c->mf->jtables.data[jtid];
                for (uint32_t s = 0u; s < jt->num_entries; ++s) {
                    if (jt->targets[s] != def_mb) mfunc_add_edge(c->mf, c->cur_mblk, jt->targets[s]);
                }
            } else {
                for (uint32_t k = 0u; k < nc; ++k) {
                    uint32_t cv = (uint32_t)pir_isel_switch_case_s64(&inst->switch_cases[k], inst->ty);
                    uint32_t tgt = resolve_edge_target(c, &inst->switch_cases[k].target, loc);
                    if (cv == 0u) {
                        emit(c, minst_make_4(MI_RV32_BCC, 4u, loc,
                            mop_cond(MCOND_EQ), mop_vreg_use(val), mop_imm(0), mop_block(tgt)));
                    } else {
                        MVReg kv = new_gp(c); emit_li(c, kv, cv, loc);
                        emit(c, minst_make_4(MI_RV32_BCC, 4u, loc,
                            mop_cond(MCOND_EQ), mop_vreg_use(val), mop_vreg_use(kv), mop_block(tgt)));
                    }
                    mfunc_add_edge(c->mf, c->cur_mblk, tgt);
                }
                emit(c, minst_make_1(MI_RV32_J, 4u, loc, mop_block(def_mb)));
                mfunc_add_edge(c->mf, c->cur_mblk, def_mb);
            }
            return;
        }

        case PIR_OP_RET: {
            if (c->fn->cabi_ret.kind == PIR_CABI_RET_MULTI_REG && c->multi_ret_vreg != MVREG_NONE) {
                uint32_t rc = c->fn->cabi_ret.reg_count;
                if (rc > 4u) rc = 4u;
                MVReg gvs[4];
                for (uint32_t k = 0u; k < rc; ++k) {
                    gvs[k] = new_gp(c);
                    emit(c, minst_make_3(MI_RV32_LD, 4u, loc,
                        mop_vreg_def(gvs[k]), mop_vreg_use(c->multi_ret_vreg), mop_imm((int64_t)(k * 4u))));
                }
                for (uint32_t k = 0u; k < rc; ++k) {
                    emit(c, minst_make_2(MI_COPY, 4u, loc, mop_preg_def(XT_A(2u + k)), mop_vreg_use(gvs[k])));
                }
            } else if (inst->operand_count >= 1u) {
                uint8_t rw = xt_val_width(c->fn->ret_type);
                bool sext = (c->fn->attrs & PIR_FATTR_RET_SIGNEXT) != 0u;
                MVReg rv = mat_ext(c, &inst->operands[0], rw, sext, loc);
                emit(c, minst_make_2(MI_COPY, 4u, loc, mop_preg_def(XT_A2), mop_vreg_use(rv)));
            }
            emit(c, minst_make(MI_RV32_RET, 4u, loc));
            return;
        }

        case PIR_OP_ASSUME:
        case PIR_OP_DBG_DECLARE:
        case PIR_OP_DBG_VALUE:
            return;

        case PIR_OP_TRAP:
        case PIR_OP_UNREACHABLE:
            emit(c, minst_make(MI_RV32_UNIMP, 4u, loc));
            return;

        case PIR_OP_MUL_WIDE_U: case PIR_OP_MUL_WIDE_S:
        case PIR_OP_CLZ: case PIR_OP_CTZ: case PIR_OP_BSWAP: case PIR_OP_POPCNT:
        case PIR_OP_FADD: case PIR_OP_FSUB: case PIR_OP_FMUL: case PIR_OP_FDIV: case PIR_OP_FNEG:
        case PIR_OP_FPEXT: case PIR_OP_FPTRUNC:
        case PIR_OP_SITOFP: case PIR_OP_UITOFP: case PIR_OP_FPTOSI: case PIR_OP_FPTOUI:
        case PIR_OP_FCMP_OEQ: case PIR_OP_FCMP_ONE:
        case PIR_OP_FCMP_OLT: case PIR_OP_FCMP_OLE: case PIR_OP_FCMP_OGT: case PIR_OP_FCMP_OGE:
        case PIR_OP_FCMP_UEQ: case PIR_OP_FCMP_UNE:
        case PIR_OP_FCMP_ULT: case PIR_OP_FCMP_ULE: case PIR_OP_FCMP_UGT: case PIR_OP_FCMP_UGE:
        case PIR_OP_ADD_OVF_S: case PIR_OP_ADD_OVF_U:
        case PIR_OP_SUB_OVF_S: case PIR_OP_SUB_OVF_U:
        case PIR_OP_MUL_OVF_S: case PIR_OP_MUL_OVF_U:
        case PIR_OP_ADD_CARRY: case PIR_OP_SUB_BORROW:
        case PIR_OP_SPLAT: case PIR_OP_EXTRACT: case PIR_OP_INSERT: case PIR_OP_SHUFFLE:
        case PIR_OP_TRAP_IF: case PIR_OP_TAILCALL: case PIR_OP_TAILCALL_INDIRECT:
        case PIR_OP_NEG: case PIR_OP_NOT: case PIR_OP_ABS:
        case PIR_OP_MIN_S: case PIR_OP_MIN_U: case PIR_OP_MAX_S: case PIR_OP_MAX_U:
        case PIR_OP_ADD_SAT_S: case PIR_OP_ADD_SAT_U: case PIR_OP_SUB_SAT_S: case PIR_OP_SUB_SAT_U:
        case PIR_OP_ROTL: case PIR_OP_ROTR: case PIR_OP_BITREV:
        case PIR_OP_FABS: case PIR_OP_FMIN: case PIR_OP_FMAX: case PIR_OP_FSQRT: case PIR_OP_FMA:
        case PIR_OP_FLOOR: case PIR_OP_CEIL: case PIR_OP_FTRUNC: case PIR_OP_ROUND:
        case PIR_OP_ALLOCA: case PIR_OP_FIELD_PTR: case PIR_OP_ELEM_PTR:
        case PIR_OP_MEMCPY: case PIR_OP_MEMMOVE: case PIR_OP_MEMSET:
        case PIR_OP_VA_COPY: case PIR_OP_VA_ARG: case PIR_OP_VA_ARG_BUF:
        case PIR_OP_INVOKE: case PIR_OP_INVOKE_INDIRECT: case PIR_OP_RESUME:
            pir_diag_error(c->diag, inst->src_line, 0u,
                           "Xtensa ISel: unsupported LIR opcode %u", (unsigned)inst->op);
            c->ok = false;
            return;
    }
}

static void xtensa_vreg_spec(PirType ty, MRegClass *out_rc, uint8_t *out_bytes) {
    (void)ty;
    *out_rc    = MREG_CLASS_GP;
    *out_bytes = 4u;
}

bool pir_xtensa_isel_func(const PirModule *mod, const PirFunction *fn, uint32_t fn_index,
                          const PirTargetSpec *target, MFunc *out_mf, PirDiag *diag) {
    mfunc_init(out_mf, fn, fn_index, target);

    XtISelCtx c;
    memset(&c, 0, sizeof(c));
    c.mod            = mod;
    c.fn             = fn;
    c.target         = target;
    c.mf             = out_mf;
    c.diag           = diag;
    c.ok             = true;
    c.multi_ret_vreg = MVREG_NONE;
    c.div_chk_blk    = UINT32_MAX;
    c.div_chk_val    = PIR_INVALID_ID;
    c.last_div_blk   = UINT32_MAX;
    c.last_div_a     = PIR_INVALID_ID;
    c.last_div_b     = PIR_INVALID_ID;
    c.last_div_q     = MVREG_NONE;

    uint32_t nb = fn->blocks.len;
    PirIselFuncMaps maps;
    pir_isel_init_func_maps(out_mf, fn, xtensa_vreg_spec, true, PIR_ISEL_ALLOCA_BY_INST, 4u, &maps);
    c.val_vreg    = maps.val_vreg;
    c.alloca_slot = maps.alloca_slot;
    c.blk_map     = maps.blk_map;
    xt_analyze_fusion(&c);

    if (nb > 0u) {
        c.cur_mblk = c.blk_map[0];
        uint32_t start_p = 0u;
        if (fn->cabi_ret.kind == PIR_CABI_RET_MULTI_REG && fn->param_count > 0u) {
            uint64_t rsz = fn->cabi_ret.agg_size ? pir_frame_align_up_u64(fn->cabi_ret.agg_size, 4u) : 16u;
            uint32_t ral = fn->cabi_ret.agg_align >= 4u ? fn->cabi_ret.agg_align : 4u;
            uint32_t slot = mfunc_add_slot(out_mf, rsz, ral, false);
            c.multi_ret_vreg = c.val_vreg[fn->params[0].val_id];
            emit(&c, minst_make_3(MI_FRAME_ADDR, 4u, 0u,
                mop_vreg_def(c.multi_ret_vreg), mop_slot(slot), mop_imm(0)));
            start_p = 1u;
        }

        uint32_t np = (fn->param_count > start_p) ? (fn->param_count - start_p) : 0u;
        uint32_t *p_al = np ? (uint32_t *)calloc(np, sizeof(uint32_t)) : NULL;
        bool     *p_fs = np ? (bool *)calloc(np, sizeof(bool)) : NULL;
        XtArgLoc *ploc = np ? (XtArgLoc *)calloc(np, sizeof(XtArgLoc)) : NULL;
        if (np && (!p_al || !p_fs || !ploc)) abort();

        for (uint32_t i = 0u; i < np; ++i) {
            const PirParamDecl *pd = &fn->params[start_p + i];
            p_al[i] = pd->abi_stack_align;
            p_fs[i] = pd->abi_force_stack;
        }
        uint32_t gp_used = 0u;
        uint64_t fixed_stk = xt_plan_args(np, p_al, p_fs, ploc, &gp_used);
        out_mf->is_variadic          = fn->is_variadic;
        out_mf->va_fixed_gp          = gp_used;
        out_mf->va_fixed_stack_bytes = (uint32_t)fixed_stk;

        for (uint32_t i = 0u; i < np; ++i) {
            PirValueId pvid = fn->params[start_p + i].val_id;
            if (pvid == PIR_INVALID_ID) continue;
            MVReg dst = c.val_vreg[pvid];
            if (ploc[i].in_reg) {
                MPReg src_p = XT_A(2u + ploc[i].reg_idx);
                out_mf->vregs.data[dst].hint_preg = src_p;
                emit(&c, minst_make_2(MI_COPY, 4u, 0u,
                    mop_vreg_def(dst), mop_preg_use(src_p)));
            } else {
                emit(&c, minst_make_2(MI_LOAD_INARG, 4u, 0u,
                    mop_vreg_def(dst), mop_imm((int64_t)ploc[i].stk_off)));
            }
        }
        free(p_al); free(p_fs); free(ploc);
    }

    for (uint32_t i = 0u; i < maps.blk_order_len && c.ok; ++i) {
        uint32_t pb = maps.blk_order[i];
        c.cur_pblk = pb;
        c.cur_mblk = c.blk_map[pb];
        const PirBlock *blk = &fn->blocks.data[pb];
        for (uint32_t j = 0u; j < blk->insts.len && c.ok; ++j) {
            PirInstId iid = blk->insts.data[j];
            isel_inst(&c, iid, &fn->insts.data[iid]);
        }
    }

    free(c.val_def_inst);
    free(c.val_def_blk);
    free(c.val_uses);
    free(c.inst_fused);
    free(c.is_fusion_root);
    free(c.load_signed_ext);
    free(c.val_demand_bytes);
    free(c.val_nonneg);
    free(c.val_is_bool);
    free(c.or_rotr_sh);
    free(c.or_rotr_src);
    free(c.sel_bit_k);
    free(c.sel_bit_inv);
    free(c.sel_bit_x);
    free(c.sel_xor_opt);
    free(c.sel_xor_c);
    free(c.blk_sr);
    free(c.inst_sr_ptr);
    pir_isel_free_func_maps(&maps);
    return c.ok;
}

/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * ARM Thumb-2 (ARMv7E-M, Cortex-M7 FPv5-D16 / Cortex-M3/M4) Instruction Selection (LIR -> MIR).
 *
 * All LIR values after i64 (+ optional soft-float) legalization are i8, i16, i32, ptr, f32, or f64.
 * GP vregs hold 32-bit values in r0..r12; FP vregs hold f32 (low lane s(2*k)) or f64 in d0..d15.
 */

#include "analysis/alias.h"
#include "analysis/cfg.h"
#include "backend/asm_common.h"
#include "backend/backend.h"
#include "backend/isel_common.h"
#include "backend/thumb2/arm_common.h"
#include "lower/lower.h"
#include "opt/opt.h"
#include "target/target.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>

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

    /* O(N) fusion & value-use metadata */
    PirInstId *val_def_inst;
    uint32_t  *val_def_blk;
    uint32_t  *val_uses;
    uint8_t   *inst_fused;
    uint8_t   *is_fusion_root;
    uint8_t   *load_signed_ext;
    uint8_t   *rot_or_amt;   /* Thumb-2: PIR_OP_OR recognized as rotr(x, k) (1..31) */
    uint8_t   *alu_sh_op;    /* Thumb-2/ARM32: 1..4=lsl/lsr/asr/ror, 5=bic, 6..9=bic+sh, 10=xor+disjoint-shift-or */
    uint8_t   *alu_sh_amt;   /* Thumb-2: shift/rot amount 1..31 */
    uint8_t   *alu_sh_side;  /* Thumb-2: operand index (0 or 1) holding fused producer */
    uint8_t   *i64_kind;     /* Thumb-2: 1=ADDC64, 2=SUBC64, 3=CMP64_BR_U, 4=CMP64_BR_S */
    PirInstId *i64_lo_inst;  /* Thumb-2: lo ADD/SUB inst for ADDC64/SUBC64 root */
    PirInstId *i64_h0_inst;  /* Thumb-2: h0 ADD/SUB inst (or PIR_INVALID_ID if bhi==0) */
    uint8_t   *val_zext_mask;/* GFP bitmask per value: bit 0=zext8, bit 1=zext16 */

    /* Thumb-1 only: intra-block constant materialization cache (invalidated at calls/blocks) */
    uint32_t   t1_const_mblk;
    uint32_t   t1_const_cnt;
    uint32_t   t1_const_val[4];
    MVReg      t1_const_vreg[4];

    /* Thumb-1 only: intra-block __aeabi_{i,u}divmod (q, r) CSE cache */
    uint32_t   t1_dm_mblk;
    bool       t1_dm_valid;
    bool       t1_dm_is_s;
    uint8_t    t1_dm_w;
    uint32_t   t1_dm_flags;
    PirValueId t1_dm_a;
    PirValueId t1_dm_b;
    MVReg      t1_dm_q;
    MVReg      t1_dm_r;

    /* ARM32 & Thumb-1 only: canonical single-block counted-loop LSR + countdown metadata.
     * NEVER populated on Thumb-2 (n_lsr_loops == 0 always on PIR_ARCH_THUMB2). */
    uint32_t   cur_pir_blk;
    uint32_t   n_lsr_loops;
    struct {
        uint32_t   loop_blk;
        uint32_t   pre_blk;
        uint32_t   back_blk;
        uint32_t   exit_blk;
        uint32_t   iv_pi;
        uint32_t   back_target_idx;
        bool       limit_is_imm;
        uint32_t   limit_imm;
        PirOperand limit_op;
        MVReg      cnt_vreg;
        uint32_t   n_pivs;
        struct {
            PirValueId ptr_val;
            uint32_t   ptr_inst;
            PirOperand base_op;
            bool       is_const_step;
            int32_t    const_step;
            PirOperand stride_op;
            uint8_t    stride_sh;
            uint32_t   mem_inst;
            MVReg      piv_vreg;
            MVReg      stride_vreg;
        } pivs[3];
    } lsr_loops[8];
} T2ISelCtx;

static uint8_t t2_val_width(PirType ty) {
    if (ty.kind == PIR_TYPE_SCALAR) {
        switch (ty.u.scalar) {
            case PIR_SCALAR_I8:  return 1u;
            case PIR_SCALAR_I16: return 2u;
            case PIR_SCALAR_F64: return 8u;
            case PIR_SCALAR_I32: case PIR_SCALAR_F32: case PIR_SCALAR_PTR:
            case PIR_SCALAR_VOID: case PIR_SCALAR_I64: case PIR_SCALAR_I128:
            case PIR_SCALAR_IPTR: case PIR_SCALAR_F16: case PIR_SCALAR_VALIST:
                return 4u;
        }
    }
    return 4u;
}

static void emit(T2ISelCtx *c, MInst ins) {
    mblock_push(&c->mf->blocks.data[c->cur_mblk], ins);
}

static MVReg new_gp(T2ISelCtx *c) {
    return mfunc_new_vreg(c->mf, MREG_CLASS_GP, 4u);
}

static MVReg new_fp(T2ISelCtx *c, uint8_t bytes) {
    return mfunc_new_vreg(c->mf, MREG_CLASS_FP, bytes);
}

static void emit_li(T2ISelCtx *c, MVReg dst, uint32_t val, uint32_t loc) {
    emit(c, minst_make_2(MI_T2_LI, 4u, loc, mop_vreg_def(dst), mop_imm((int64_t)(int32_t)val)));
}

static void t1_const_cache_inv(T2ISelCtx *c) {
    c->t1_const_cnt = 0u;
}

static MVReg mat_t1_imm(T2ISelCtx *c, uint32_t val, uint32_t loc) {
    if (c->t1_const_mblk != c->cur_mblk) {
        c->t1_const_mblk = c->cur_mblk;
        c->t1_const_cnt  = 0u;
    }
    for (uint32_t i = 0u; i < c->t1_const_cnt; ++i) {
        if (c->t1_const_val[i] == val) {
            return c->t1_const_vreg[i];
        }
    }
    MVReg r = new_gp(c);
    emit_li(c, r, val, loc);
    if (c->t1_const_cnt < 4u) {
        c->t1_const_val[c->t1_const_cnt]  = val;
        c->t1_const_vreg[c->t1_const_cnt] = r;
        c->t1_const_cnt++;
    } else {
        for (uint32_t i = 0u; i < 3u; ++i) {
            c->t1_const_val[i]  = c->t1_const_val[i + 1u];
            c->t1_const_vreg[i] = c->t1_const_vreg[i + 1u];
        }
        c->t1_const_val[3]  = val;
        c->t1_const_vreg[3] = r;
    }
    return r;
}

static void emit_copy(T2ISelCtx *c, MVReg dst, MVReg src, uint8_t w, uint32_t loc) {
    emit(c, minst_make_2(MI_COPY, w, loc, mop_vreg_def(dst), mop_vreg_use(src)));
}

static void emit_ext(T2ISelCtx *c, MVReg dst, MVReg src, uint8_t from_w, bool is_signed, uint32_t loc) {
    if (from_w >= 4u) {
        emit_copy(c, dst, src, 4u, loc);
        return;
    }
    MInst e = minst_make_2(MI_T2_EXT, from_w, loc, mop_vreg_def(dst), mop_vreg_use(src));
    e.is_signed = is_signed;
    emit(c, e);
}

static void lookup_symbol_meta(const PirModule *mod, const char *name,
                               bool *out_is_func, bool *out_is_tls) {
    PirSymMeta sm = pir_isel_lookup_sym(mod, name);
    *out_is_func = sm.is_func; *out_is_tls = sm.is_tls;
}

static void emit_sym_addr(T2ISelCtx *c, MVReg dst, const char *name, int64_t offset, uint32_t loc) {
    bool is_func = false, is_tls = false;
    lookup_symbol_meta(c->mod, name, &is_func, &is_tls);
    if (is_tls && !pir_target_has_native_tls(c->target)) {
        is_tls = false;
    }
    emit(c, minst_make_2(MI_T2_SYM_ADDR, 4u, loc,
        mop_vreg_def(dst), mop_sym(name, is_func ? 0 : offset, is_func, is_tls, false)));
    if (is_func && offset != 0) {
        MVReg t = new_gp(c);
        emit_copy(c, t, dst, 4u, loc);
        emit(c, minst_make_3(MI_T2_ADDI, 4u, loc, mop_vreg_def(dst), mop_vreg_use(t), mop_imm(offset)));
    }
}

static void emit_load_imm_fp(T2ISelCtx *c, MVReg dst, uint64_t bits, uint8_t w, uint32_t loc) {
    emit(c, minst_make_2(MI_T2_LOAD_IMM_FP, w, loc, mop_vreg_def(dst), mop_imm((int64_t)bits)));
}

static MVReg mat_op(T2ISelCtx *c, const PirOperand *op, uint32_t loc) {
    switch (op->kind) {
        case PIR_OPER_VAL:
            return c->val_vreg[op->u.val];
        case PIR_OPER_IMM_INT: {
            MVReg r = new_gp(c);
            emit_li(c, r, pir_isel_eval_imm_u32(op), loc);
            return r;
        }
        case PIR_OPER_IMM_FLOAT: {
            uint8_t w = (op->type.kind == PIR_TYPE_SCALAR && op->type.u.scalar == PIR_SCALAR_F64) ? 8u : 4u;
            MVReg r = new_fp(c, w);
            emit_load_imm_fp(c, r, op->u.imm_float.bits, w, loc);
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
        case PIR_OPER_INVOKE_EXN:
            break;
    }
    return new_gp(c);
}

static bool t2_has_dsp(const PirTargetSpec *target) {
    return target && target->arch == PIR_ARCH_THUMB2 &&
           target->caps.has_hw_fp &&
           pir_arm_effective_isa(target) == PIR_ARM_ISA_V7EM;
}

static bool t2_can_inline_cmp_imm(const PirTargetSpec *target, uint32_t imm) {
    if (target->arch == PIR_ARCH_THUMB2) {
        return t2_is_mod_imm(imm) || (imm != 0u && t2_is_mod_imm(0u - imm));
    }
    if (target->arch == PIR_ARCH_ARM32) {
        return arm32_is_imm12(imm) || (imm != 0u && arm32_is_imm12(0u - imm));
    }
    return true; /* Thumb-1 emit_t1_cmp_imm explicitly avoids d/tv/fv */
}

static bool t2_eval_const_u32_rec(const T2ISelCtx *c, const PirOperand *op,
                                  uint32_t *out, uint32_t depth) {
    if (depth > 4u) return false;
    if (op->kind == PIR_OPER_IMM_INT) {
        *out = pir_isel_eval_imm_u32(op);
        return true;
    }
    if (op->kind == PIR_OPER_VAL && c->val_def_inst) {
        PirInstId diid = c->val_def_inst[op->u.val];
        if (diid != PIR_INVALID_ID) {
            const PirInst *d = &c->fn->insts.data[diid];
            if (d->op == PIR_OP_CONST && d->operand_count >= 1u &&
                d->operands[0].kind == PIR_OPER_IMM_INT) {
                *out = pir_isel_eval_imm_u32(&d->operands[0]);
                return true;
            }
            if ((d->op == PIR_OP_COPY || d->op == PIR_OP_ADDRSPACECAST ||
                 d->op == PIR_OP_PTRTOINT ||
                 (d->op == PIR_OP_BITCAST && !pir_isel_is_fp_type(d->ty) &&
                  !pir_isel_is_fp_type(d->operands[0].type))) &&
                d->operand_count >= 1u) {
                return t2_eval_const_u32_rec(c, &d->operands[0], out, depth + 1u);
            }
            if (d->op == PIR_OP_INTTOPTR && d->operand_count == 1u) {
                uint32_t iv = 0u;
                if (t2_eval_const_u32_rec(c, &d->operands[0], &iv, depth + 1u)) {
                    uint8_t sw = t2_val_width(d->operands[0].type);
                    if (sw == 1u) iv &= 0xFFu;
                    else if (sw == 2u) iv &= 0xFFFFu;
                    *out = iv;
                    return true;
                }
            }
        }
    }
    return false;
}

static bool t2_eval_const_u32(const T2ISelCtx *c, const PirOperand *op, uint32_t *out) {
    return t2_eval_const_u32_rec(c, op, out, 0u);
}

static bool t2_op_is_zero_int(const T2ISelCtx *c, const PirOperand *op) {
    uint32_t zv = 1u;
    return t2_eval_const_u32(c, op, &zv) && zv == 0u;
}

static bool t2_only_uses_low_bits(const T2ISelCtx *c, uint32_t cur_blk,
                                  PirValueId vid, uint8_t w, unsigned depth);
static bool t2_try_eval_const_u32(const T2ISelCtx *c, const PirOperand *op, uint32_t *out);

static uint8_t t2_zext_mask_of_op(const T2ISelCtx *c, const uint8_t *zm, const PirOperand *op) {
    if (op->kind == PIR_OPER_IMM_INT) {
        uint32_t u = pir_isel_eval_imm_u32(op);
        return (u <= 0xFFu) ? 3u : (u <= 0xFFFFu) ? 2u : 0u;
    }
    if (op->kind == PIR_OPER_VAL && op->u.val < c->fn->values.len) {
        return zm[op->u.val];
    }
    return 0u;
}

static uint8_t t2_zext_inst_mask(const T2ISelCtx *c, const uint8_t *zm,
                                 const PirInst *d, PirValueId rv) {
    switch ((unsigned)d->op) {
        case PIR_OP_COPY:
            return t2_zext_mask_of_op(c, zm, &d->operands[0]);
        case PIR_OP_LOAD: {
            if (pir_isel_is_fp_type(d->ty)) return 0u;
            PirInstId diid = c->val_def_inst[rv];
            if (diid != PIR_INVALID_ID && c->load_signed_ext && c->load_signed_ext[diid]) {
                return 0u;
            }
            uint8_t lw = t2_val_width(d->ty);
            return (lw == 1u) ? 3u : (lw == 2u) ? 2u : 0u;
        }
        case PIR_OP_ATOMIC_LOAD: {
            uint8_t lw = t2_val_width(d->ty);
            return (lw == 1u) ? 3u : (lw == 2u) ? 2u : 0u;
        }
        case PIR_OP_CLZ:
        case PIR_OP_CTZ:
        case PIR_OP_POPCNT:
            return 3u;
        case PIR_OP_BSWAP:
            return (t2_val_width(d->ty) == 2u) ? 2u : 0u;
        case PIR_OP_DIV_U: {
            uint8_t dw = t2_val_width(d->ty);
            return (dw == 1u) ? 3u : (dw == 2u) ? 2u : 0u;
        }
        case PIR_OP_REM_U: {
            uint8_t dw = t2_val_width(d->ty);
            uint8_t m = (dw == 1u) ? 3u : (dw == 2u) ? 2u : 0u;
            uint32_t rk = 0u;
            if (t2_try_eval_const_u32(c, &d->operands[1], &rk) && rk >= 1u) {
                if (rk - 1u <= 0xFFu) m |= 3u;
                else if (rk - 1u <= 0xFFFFu) m |= 2u;
            }
            return m;
        }
        case PIR_OP_CMP_EQ:   case PIR_OP_CMP_NE:
        case PIR_OP_CMP_LT_S: case PIR_OP_CMP_LE_S: case PIR_OP_CMP_GT_S: case PIR_OP_CMP_GE_S:
        case PIR_OP_CMP_LT_U: case PIR_OP_CMP_LE_U: case PIR_OP_CMP_GT_U: case PIR_OP_CMP_GE_U:
        case PIR_OP_FCMP_OEQ: case PIR_OP_FCMP_ONE:
        case PIR_OP_FCMP_OLT: case PIR_OP_FCMP_OLE: case PIR_OP_FCMP_OGT: case PIR_OP_FCMP_OGE:
        case PIR_OP_FCMP_UEQ: case PIR_OP_FCMP_UNE:
        case PIR_OP_FCMP_ULT: case PIR_OP_FCMP_ULE: case PIR_OP_FCMP_UGT: case PIR_OP_FCMP_UGE:
            return 3u;
        case PIR_OP_ZEXT: {
            uint8_t zw = t2_val_width(d->operands[0].type);
            uint8_t in_m = t2_zext_mask_of_op(c, zm, &d->operands[0]);
            if (zw < 4u && d->results[0] != PIR_INVALID_ID && c->val_def_blk &&
                t2_only_uses_low_bits(c, c->val_def_blk[d->results[0]], d->results[0], zw, 4u)) {
                return in_m;
            }
            uint8_t nat = (zw == 1u) ? 3u : (zw == 2u) ? 2u : 0u;
            return (uint8_t)(nat | in_m);
        }
        case PIR_OP_AND:
            return (uint8_t)(t2_zext_mask_of_op(c, zm, &d->operands[0]) |
                             t2_zext_mask_of_op(c, zm, &d->operands[1]));
        case PIR_OP_SHL: {
            uint32_t sh = 0u;
            if (t2_try_eval_const_u32(c, &d->operands[1], &sh) && sh <= 8u &&
                (t2_zext_mask_of_op(c, zm, &d->operands[0]) & 1u) != 0u) {
                return 2u;
            }
            return 0u;
        }
        case PIR_OP_SHR: {
            uint8_t sw = t2_val_width(d->ty);
            uint8_t m = (sw == 1u) ? 3u : (sw == 2u) ? 2u : 0u;
            m |= t2_zext_mask_of_op(c, zm, &d->operands[0]);
            uint32_t sh = 0u;
            if (t2_try_eval_const_u32(c, &d->operands[1], &sh)) {
                if (sw == 2u && (sh & 15u) >= 8u) m |= 3u;
                if (sw == 4u) {
                    sh &= 31u;
                    if (sh >= 24u) m |= 3u;
                    else if (sh >= 16u) m |= 2u;
                }
            }
            return m;
        }
        case PIR_OP_OR:
        case PIR_OP_XOR:
            return (uint8_t)(t2_zext_mask_of_op(c, zm, &d->operands[0]) &
                             t2_zext_mask_of_op(c, zm, &d->operands[1]));
        case PIR_OP_SELECT:
            return (uint8_t)(t2_zext_mask_of_op(c, zm, &d->operands[1]) &
                             t2_zext_mask_of_op(c, zm, &d->operands[2]));
        case PIR_OP_TRUNC:
            return t2_zext_mask_of_op(c, zm, &d->operands[0]);
        case PIR_OP_ADD_OVF_S: case PIR_OP_ADD_OVF_U:
        case PIR_OP_SUB_OVF_S: case PIR_OP_SUB_OVF_U:
        case PIR_OP_MUL_OVF_S: case PIR_OP_MUL_OVF_U:
            return (rv == d->results[1]) ? 3u : 0u;
        case PIR_OP_CONST:
            return (d->operands[0].kind == PIR_OPER_IMM_INT)
                   ? t2_zext_mask_of_op(c, zm, &d->operands[0]) : 0u;
        default:
            return 0u;
    }
}

/* Greatest-fixed-point propagation of known zero-extended subword (8/16-bit) values across
 * all instructions and block-parameter PHIs (JMP/BR/SWITCH). Monotone decreasing from 0x3. */
static void t2_compute_zext_masks(T2ISelCtx *c) {
    const PirFunction *fn = c->fn;
    uint32_t nv = fn->values.len;
    uint32_t nb = fn->blocks.len;
    if (nv == 0u || nb == 0u) return;

    uint8_t *zm      = (uint8_t *)calloc((size_t)nv + 1u, sizeof(uint8_t));
    uint8_t *bp_mask = (uint8_t *)malloc((size_t)nv + 1u);
    uint8_t *bp_seen = (uint8_t *)malloc((size_t)nv + 1u);
    if (!zm || !bp_mask || !bp_seen) abort();

    /* Optimistically seed block parameters (pb > 0) and propagating instruction results to 0x3. */
    for (uint32_t b = 1u; b < nb; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t k = 0u; k < blk->params.len; ++k) {
            PirValueId pv = blk->params.data[k];
            if (pv < nv) zm[pv] = 3u;
        }
    }
    for (uint32_t b = 0u; b < nb; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *d = &fn->insts.data[blk->insts.data[j]];
            uint32_t rc = pir_inst_result_count(d);
            for (uint32_t r = 0u; r < rc; ++r) {
                PirValueId rv = pir_inst_result(d, r);
                if (rv != PIR_INVALID_ID && rv < nv) {
                    zm[rv] = 3u;
                }
            }
        }
    }

    bool changed = true;
    uint32_t iter = 0u;
    while (changed && iter < 64u) {
        changed = false;
        iter++;

        /* 1. Recompute all block-parameter incoming intersections across JMP/BR/SWITCH edges. */
        memset(bp_mask, 3, (size_t)nv + 1u);
        memset(bp_seen, 0, (size_t)nv + 1u);
        for (uint32_t bi = 0u; bi < nb; ++bi) {
            const PirBlock *blk = &fn->blocks.data[bi];
            if (blk->insts.len == 0u) continue;
            const PirInst *term = &fn->insts.data[blk->insts.data[blk->insts.len - 1u]];
            uint32_t nt = (term->op == PIR_OP_BR) ? 2u
                        : (term->op == PIR_OP_JMP || term->op == PIR_OP_SWITCH) ? 1u : 0u;
            for (uint32_t t = 0u; t < nt; ++t) {
                const PirBranchTarget *bt = &term->targets[t];
                if (bt->target == 0u || bt->target >= nb) continue;
                const PirBlock *dst_b = &fn->blocks.data[bt->target];
                for (uint32_t k = 0u; k < dst_b->params.len; ++k) {
                    PirValueId pv = dst_b->params.data[k];
                    if (pv >= nv) continue;
                    bp_seen[pv] = 1u;
                    if (k < bt->arg_count) {
                        bp_mask[pv] &= t2_zext_mask_of_op(c, zm, &bt->args[k]);
                    } else {
                        bp_mask[pv] = 0u;
                    }
                }
            }
            if (term->op == PIR_OP_SWITCH) {
                for (uint32_t sc = 0u; sc < term->switch_case_count; ++sc) {
                    const PirBranchTarget *bt = &term->switch_cases[sc].target;
                    if (bt->target == 0u || bt->target >= nb) continue;
                    const PirBlock *dst_b = &fn->blocks.data[bt->target];
                    for (uint32_t k = 0u; k < dst_b->params.len; ++k) {
                        PirValueId pv = dst_b->params.data[k];
                        if (pv >= nv) continue;
                        bp_seen[pv] = 1u;
                        if (k < bt->arg_count) {
                            bp_mask[pv] &= t2_zext_mask_of_op(c, zm, &bt->args[k]);
                        } else {
                            bp_mask[pv] = 0u;
                        }
                    }
                }
            }
        }
        for (uint32_t b = 1u; b < nb; ++b) {
            const PirBlock *blk = &fn->blocks.data[b];
            for (uint32_t k = 0u; k < blk->params.len; ++k) {
                PirValueId pv = blk->params.data[k];
                if (pv >= nv) continue;
                uint8_t nm = bp_seen[pv] ? (uint8_t)(zm[pv] & bp_mask[pv]) : 0u;
                if (nm != zm[pv]) {
                    zm[pv] = nm;
                    changed = true;
                }
            }
        }

        /* 2. Recompute all instruction results. */
        for (uint32_t b = 0u; b < nb; ++b) {
            const PirBlock *blk = &fn->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                const PirInst *d = &fn->insts.data[blk->insts.data[j]];
                uint32_t rc = pir_inst_result_count(d);
                for (uint32_t r = 0u; r < rc; ++r) {
                    PirValueId rv = pir_inst_result(d, r);
                    if (rv == PIR_INVALID_ID || rv >= nv || zm[rv] == 0u) continue;
                    uint8_t nm = (uint8_t)(zm[rv] & t2_zext_inst_mask(c, zm, d, rv));
                    if (nm != zm[rv]) {
                        zm[rv] = nm;
                        changed = true;
                    }
                }
            }
        }
    }

    if (changed) {
        /* Sound fallback if monotone GFP did not converge within 64 iterations. */
        memset(zm, 0, (size_t)nv + 1u);
    }

    free(bp_mask);
    free(bp_seen);
    c->val_zext_mask = zm;
}

static bool t2_is_already_zext_subword(const T2ISelCtx *c, const PirOperand *op, uint8_t w) {
    if (w != 1u && w != 2u) return false;
    uint32_t mask = (w == 1u) ? 0xFFu : 0xFFFFu;
    if (op->kind == PIR_OPER_IMM_INT) {
        return pir_isel_eval_imm_u32(op) <= mask;
    }
    if (op->kind != PIR_OPER_VAL) return false;
    PirValueId v = op->u.val;
    uint8_t bit = (w == 1u) ? 1u : 2u;
    if (c->val_zext_mask && v < c->fn->values.len && (c->val_zext_mask[v] & bit) != 0u) {
        return true;
    }
    if (c->val_def_inst && c->is_fusion_root) {
        PirInstId diid = c->val_def_inst[v];
        if (diid != PIR_INVALID_ID && c->fn->insts.data[diid].op == PIR_OP_SELECT &&
            c->is_fusion_root[diid] == 2u && t2_val_width(c->fn->insts.data[diid].ty) <= w) {
            return true;
        }
    }
    return false;
}

static bool t2_is_sext_i16(const T2ISelCtx *c, const PirOperand *op) {
    if (op->kind == PIR_OPER_IMM_INT) {
        int32_t sv = (int32_t)pir_isel_eval_imm_u32(op);
        return sv >= -32768 && sv <= 32767;
    }
    if (op->kind != PIR_OPER_VAL || !c->val_def_inst) return false;
    PirInstId diid = c->val_def_inst[op->u.val];
    if (diid == PIR_INVALID_ID) return false;
    const PirInst *d = &c->fn->insts.data[diid];
    switch ((unsigned)d->op) {
        case PIR_OP_SEXT:
            return t2_val_width(d->operands[0].type) <= 2u;
        case PIR_OP_ZEXT:
            return t2_val_width(d->operands[0].type) == 1u;
        case PIR_OP_LOAD:
            if (pir_isel_is_fp_type(d->ty)) return false;
            if (t2_val_width(d->ty) == 1u) return true;
            return t2_val_width(d->ty) == 2u && c->load_signed_ext && c->load_signed_ext[diid] != 0u;
        case PIR_OP_CONST:
            if (d->operands[0].kind == PIR_OPER_IMM_INT) {
                int32_t sv = (int32_t)pir_isel_eval_imm_u32(&d->operands[0]);
                return sv >= -32768 && sv <= 32767;
            }
            return false;
        default:
            return false;
    }
}

static bool t2_try_mod_imm_select_arm(const T2ISelCtx *c, const PirOperand *op, uint32_t *out_imm) {
    if (c->target->arch != PIR_ARCH_THUMB2 && c->target->arch != PIR_ARCH_ARM32) return false;
    uint32_t imm = 0u;
    if (!t2_eval_const_u32(c, op, &imm)) return false;
    if (c->target->arch == PIR_ARCH_ARM32) {
        if (!arm32_is_imm12(imm) && !arm32_is_imm12(~imm)) return false;
    } else {
        if (!t2_is_mod_imm(imm)) return false;
    }
    if (out_imm) *out_imm = imm;
    return true;
}

static bool t2_match_and_shr_bit1(const T2ISelCtx *c, const PirInst *an,
                                  PirOperand *out_x, uint32_t *out_bit, PirInstId *out_sh_iid) {
    if ((c->target->arch != PIR_ARCH_THUMB2 && c->target->arch != PIR_ARCH_ARM32) || !c->val_def_inst ||
        an->op != PIR_OP_AND || t2_val_width(an->ty) != 4u || an->operand_count != 2u) {
        return false;
    }
    uint32_t mask = 0u;
    PirOperand sh_op;
    bool ok = false;
    if (an->operands[0].kind == PIR_OPER_VAL && t2_eval_const_u32(c, &an->operands[1], &mask)) {
        sh_op = an->operands[0]; ok = true;
    } else if (an->operands[1].kind == PIR_OPER_VAL && t2_eval_const_u32(c, &an->operands[0], &mask)) {
        sh_op = an->operands[1]; ok = true;
    }
    if (!ok || mask != 1u) return false;
    PirInstId siid = c->val_def_inst[sh_op.u.val];
    if (siid == PIR_INVALID_ID) return false;
    const PirInst *sh = &c->fn->insts.data[siid];
    uint32_t lsb = 0u;
    if ((sh->op == PIR_OP_SHR || sh->op == PIR_OP_SAR) &&
        !(sh->flags & PIR_FLAG_TRAP) && t2_val_width(sh->ty) == 4u &&
        sh->operand_count == 2u && t2_eval_const_u32(c, &sh->operands[1], &lsb) &&
        lsb >= 1u && lsb <= 31u &&
        (c->target->arch == PIR_ARCH_ARM32 ? arm32_is_imm12(1u << lsb)
                                           : t2_is_mod_imm(1u << lsb))) {
        if (out_x)      *out_x      = sh->operands[0];
        if (out_bit)    *out_bit    = lsb;
        if (out_sh_iid) *out_sh_iid = siid;
        return true;
    }
    return false;
}

/* Match ARMv7-M / ARM32 ubfx rd, rn, #lsb, #width:
 *   1) and.i32(shr.i32(x, lsb), (1<<w)-1)
 *   2) zext.i32(trunc.i8/i16(shr.i32(x, lsb)))
 *   3) shr.i8/i16(x, k) when x is not already zero-extended -> ubfx dst, x, #k, #(bits - k)
 *   4) shr.i32(zext.i8/i16(x), k) when zext is single-use and x not already zext -> ubfx dst, x, #k, #(sw*8 - k) */
static bool t2_match_ubfx(const T2ISelCtx *c, const PirInst *inst,
                          PirOperand *src_out, uint32_t *lsb_out, uint32_t *w_out,
                          PirInstId *shr_iid_out, PirInstId *trunc_iid_out) {
    if (!pir_arm_has_ubfx(c->target) || !c->val_def_inst) return false;
    *shr_iid_out   = PIR_INVALID_ID;
    *trunc_iid_out = PIR_INVALID_ID;
    if (inst->op == PIR_OP_SHR && !(inst->flags & PIR_FLAG_TRAP) && inst->operand_count == 2u) {
        uint8_t dw = t2_val_width(inst->ty);
        uint32_t lsb = 0u;
        if (!t2_eval_const_u32(c, &inst->operands[1], &lsb)) return false;
        if (dw == 1u || dw == 2u) {
            uint32_t bits = (uint32_t)dw * 8u;
            lsb &= (bits - 1u);
            if (lsb >= 1u && lsb < bits && !t2_is_already_zext_subword(c, &inst->operands[0], dw)) {
                *src_out = inst->operands[0];
                *lsb_out = lsb;
                *w_out   = bits - lsb;
                return true;
            }
            return false;
        }
        if (dw == 4u && inst->operands[0].kind == PIR_OPER_VAL) {
            lsb &= 31u;
            PirValueId zv = inst->operands[0].u.val;
            PirInstId ziid = c->val_def_inst[zv];
            if (ziid != PIR_INVALID_ID && c->val_uses && c->val_uses[zv] == 1u &&
                !c->is_fusion_root[ziid]) {
                const PirInst *ze = &c->fn->insts.data[ziid];
                if (ze->op == PIR_OP_ZEXT && ze->operand_count == 1u) {
                    uint8_t sw = t2_val_width(ze->operands[0].type);
                    uint32_t bits = (uint32_t)sw * 8u;
                    if ((sw == 1u || sw == 2u) && lsb >= 1u && lsb < bits &&
                        !t2_is_already_zext_subword(c, &ze->operands[0], sw)) {
                        *src_out       = ze->operands[0];
                        *lsb_out       = lsb;
                        *w_out         = bits - lsb;
                        *trunc_iid_out = ziid;
                        return true;
                    }
                }
            }
        }
        return false;
    }
    if (inst->op == PIR_OP_AND && t2_val_width(inst->ty) == 4u && inst->operand_count == 2u) {
        uint32_t mask = 0u;
        PirOperand sh_op;
        bool ok = false;
        if (inst->operands[0].kind == PIR_OPER_VAL && t2_eval_const_u32(c, &inst->operands[1], &mask)) {
            sh_op = inst->operands[0]; ok = true;
        } else if (inst->operands[1].kind == PIR_OPER_VAL && t2_eval_const_u32(c, &inst->operands[0], &mask)) {
            sh_op = inst->operands[1]; ok = true;
        }
        if (!ok || mask == 0u || mask == 0xFFFFFFFFu || (mask & (mask + 1u)) != 0u) return false;
        uint32_t w = 0u;
        uint32_t m = mask;
        while (m) { w++; m >>= 1u; }
        PirInstId siid = c->val_def_inst[sh_op.u.val];
        if (siid == PIR_INVALID_ID) return false;
        const PirInst *sh = &c->fn->insts.data[siid];
        uint32_t lsb = 0u;
        if ((sh->op == PIR_OP_SHR || sh->op == PIR_OP_SAR) &&
            t2_val_width(sh->ty) == 4u && sh->operand_count == 2u &&
            t2_eval_const_u32(c, &sh->operands[1], &lsb) &&
            lsb >= 1u && lsb <= 30u && w >= 1u && lsb + w <= 32u) {
            *src_out     = sh->operands[0];
            *lsb_out     = lsb;
            *w_out       = w;
            *shr_iid_out = siid;
            return true;
        }
    } else if (inst->op == PIR_OP_ZEXT && t2_val_width(inst->ty) == 4u &&
               inst->operand_count == 1u && inst->operands[0].kind == PIR_OPER_VAL) {
        uint8_t sw = t2_val_width(inst->operands[0].type);
        if (sw != 1u && sw != 2u) return false;
        uint32_t w = (uint32_t)sw * 8u;
        PirInstId tiid = c->val_def_inst[inst->operands[0].u.val];
        if (tiid == PIR_INVALID_ID) return false;
        const PirInst *tr = &c->fn->insts.data[tiid];
        if (tr->op != PIR_OP_TRUNC || tr->operand_count != 1u ||
            tr->operands[0].kind != PIR_OPER_VAL || t2_val_width(tr->operands[0].type) != 4u) {
            return false;
        }
        PirInstId siid = c->val_def_inst[tr->operands[0].u.val];
        if (siid == PIR_INVALID_ID) return false;
        const PirInst *sh = &c->fn->insts.data[siid];
        uint32_t lsb = 0u;
        if ((sh->op == PIR_OP_SHR || sh->op == PIR_OP_SAR) &&
            t2_val_width(sh->ty) == 4u && sh->operand_count == 2u &&
            t2_eval_const_u32(c, &sh->operands[1], &lsb) &&
            lsb >= 1u && lsb + w <= 32u) {
            *src_out       = sh->operands[0];
            *lsb_out       = lsb;
            *w_out         = w;
            *shr_iid_out   = siid;
            *trunc_iid_out = tiid;
            return true;
        }
    }
    return false;
}

/* Match Thumb-1 bitfield shift-left idioms for 32-bit `shl`:
 *   1) `(x & ((1u << W) - 1u)) << S` (1 <= W <= 31, 1 <= S <= 31):
 *      - `W + S >= 32` -> single 16-bit `lsls dst, x, #S` (mask is redundant!)
 *      - `W + S < 32` and `W != 8 && W != 16` -> 2-insn `lsls #(32-W); lsrs #(32-W-S)`
 *        (0 extra registers, 0 literal pool!)
 *   2) `zext.i32(x_i8/i16) << S` when `W + S >= 32` -> single `lsls dst, x, #S`. */
static bool t1_match_bitfield_shl(const T2ISelCtx *c, const PirInst *inst,
                                  PirOperand *out_x, uint32_t *out_w, uint32_t *out_s,
                                  PirInstId *out_inner_iid) {
    if (c->target->arch != PIR_ARCH_THUMB1 || !c->val_def_inst ||
        inst->op != PIR_OP_SHL || t2_val_width(inst->ty) != 4u ||
        inst->operand_count != 2u || inst->operands[0].kind != PIR_OPER_VAL) {
        return false;
    }
    uint32_t raw_s = 0u;
    if (!t2_eval_const_u32(c, &inst->operands[1], &raw_s)) return false;
    if ((inst->flags & PIR_FLAG_TRAP) != 0u && raw_s >= 32u) return false;
    uint32_t s = ((inst->flags & PIR_FLAG_TRAP) != 0u) ? raw_s : (raw_s & 31u);
    if (s == 0u || s >= 32u) return false;

    PirValueId av = inst->operands[0].u.val;
    PirInstId aiid = c->val_def_inst[av];
    if (aiid == PIR_INVALID_ID) return false;
    const PirInst *inner = &c->fn->insts.data[aiid];

    if (inner->op == PIR_OP_AND && t2_val_width(inner->ty) == 4u && inner->operand_count == 2u) {
        uint32_t mask = 0u;
        PirOperand x_op;
        bool has_mask = false;
        if (t2_eval_const_u32(c, &inner->operands[1], &mask)) {
            x_op = inner->operands[0];
            has_mask = true;
        } else if (t2_eval_const_u32(c, &inner->operands[0], &mask)) {
            x_op = inner->operands[1];
            has_mask = true;
        }
        if (!has_mask || mask == 0u || mask == 0xFFFFFFFFu || (mask & (mask + 1u)) != 0u) {
            return false;
        }
        uint32_t w = 0u;
        uint32_t mv = mask;
        while (mv != 0u) { w++; mv >>= 1u; }
        if (w == 0u || w >= 32u) return false;
        if (w + s < 32u && (w == 8u || w == 16u)) return false;
        if (out_x)         *out_x         = x_op;
        if (out_w)         *out_w         = w;
        if (out_s)         *out_s         = s;
        if (out_inner_iid) *out_inner_iid = aiid;
        return true;
    }

    if (inner->op == PIR_OP_ZEXT && t2_val_width(inner->ty) == 4u && inner->operand_count == 1u) {
        uint8_t sw = t2_val_width(inner->operands[0].type);
        if (sw == 1u || sw == 2u) {
            uint32_t w = (uint32_t)sw * 8u;
            if (w + s >= 32u) {
                if (out_x)         *out_x         = inner->operands[0];
                if (out_w)         *out_w         = w;
                if (out_s)         *out_s         = s;
                if (out_inner_iid) *out_inner_iid = aiid;
                return true;
            }
        }
    }
    return false;
}

/* Classify a signed-bound select(cmp(x, imm), t_val, f_val):
 *   returns 1 if clamping low to 0 (sets *pass_op to the non-zero arm),
 *   returns 2 if clamping high to M = (1<<sat)-1 (sets *hi_mask_out = M, *pass_op to other arm),
 *   returns 0 otherwise. */
static int t2_classify_usat_select(const T2ISelCtx *c, const PirInst *sel,
                                   PirValueId *x_out, PirInstId *cmp_out,
                                   PirOperand *pass_out, uint32_t *hi_mask_out) {
    if (sel->op != PIR_OP_SELECT || sel->operand_count != 3u ||
        pir_isel_is_fp_type(sel->ty) || sel->operands[0].kind != PIR_OPER_VAL) {
        return 0;
    }
    PirInstId cid = c->val_def_inst[sel->operands[0].u.val];
    if (cid == PIR_INVALID_ID) return 0;
    const PirInst *cmp = &c->fn->insts.data[cid];
    if (cmp->operand_count != 2u || t2_val_width(cmp->ty) != 4u ||
        cmp->operands[0].kind != PIR_OPER_VAL) {
        return 0;
    }
    uint32_t rhs = 0u;
    if (!t2_eval_const_u32(c, &cmp->operands[1], &rhs)) return 0;
    int32_t srhs = (int32_t)rhs;

    /* Try both arms: arm 1 selected when cmp is true, arm 2 selected when cmp is false. */
    for (uint32_t clamp_arm = 1u; clamp_arm <= 2u; ++clamp_arm) {
        uint32_t kval = 0u;
        if (!t2_eval_const_u32(c, &sel->operands[clamp_arm], &kval)) continue;
        const PirOperand *other = &sel->operands[3u - clamp_arm];
        PirOpcode op = cmp->op;
        if (clamp_arm == 2u) {
            /* Invert condition so `op` means "take clamp_arm". */
            if      (op == PIR_OP_CMP_LT_S) op = PIR_OP_CMP_GE_S;
            else if (op == PIR_OP_CMP_GE_S) op = PIR_OP_CMP_LT_S;
            else if (op == PIR_OP_CMP_GT_S) op = PIR_OP_CMP_LE_S;
            else if (op == PIR_OP_CMP_LE_S) op = PIR_OP_CMP_GT_S;
            else continue;
        }
        /* Low clamp to 0: x <s 0 or x <=s -1 */
        if (kval == 0u &&
            ((op == PIR_OP_CMP_LT_S && srhs == 0) ||
             (op == PIR_OP_CMP_LE_S && srhs == -1))) {
            *x_out    = cmp->operands[0].u.val;
            *cmp_out  = cid;
            *pass_out = *other;
            return 1;
        }
        /* High clamp to M = (1<<sat)-1: x >s M or x >=s M+1 (with 1 <= M <= 65535) */
        if (kval >= 1u && kval <= 65535u && (kval & (kval + 1u)) == 0u &&
            ((op == PIR_OP_CMP_GT_S && srhs == (int32_t)kval) ||
             (op == PIR_OP_CMP_GE_S && srhs == (int32_t)(kval + 1u)))) {
            *x_out       = cmp->operands[0].u.val;
            *cmp_out     = cid;
            *pass_out    = *other;
            *hi_mask_out = kval;
            return 2;
        }
    }
    return 0;
}

/* Match ARMv7-M unsigned saturation clamp `usat rd, #sat, rn`:
 *   clamp_lo_0(clamp_hi_M(x)) or clamp_hi_M(clamp_lo_0(x)), with optional trunc(x). */
static bool t2_match_usat(const T2ISelCtx *c, const PirInst *inst,
                          PirOperand *src_out, uint32_t *sat_out,
                          PirInstId *c1_out, PirInstId *s2_out,
                          PirInstId *c2_out, PirInstId *tr_out) {
    if (!pir_arm_has_usat(c->target) || !c->val_def_inst) return false;
    PirValueId x1 = PIR_INVALID_ID, x2 = PIR_INVALID_ID;
    PirInstId c1_id = PIR_INVALID_ID, c2_id = PIR_INVALID_ID;
    PirOperand pass1, base_op;
    uint32_t hi_mask = 0u;
    int k1 = t2_classify_usat_select(c, inst, &x1, &c1_id, &pass1, &hi_mask);
    if (k1 == 0 || pass1.kind != PIR_OPER_VAL) return false;

    PirInstId s2_id = c->val_def_inst[pass1.u.val];
    if (s2_id == PIR_INVALID_ID) return false;
    const PirInst *s2 = &c->fn->insts.data[s2_id];
    int k2 = t2_classify_usat_select(c, s2, &x2, &c2_id, &base_op, &hi_mask);
    if (k2 == 0 || k1 == k2 || x1 != x2) return false;

    uint32_t sat = 0u;
    uint32_t m = hi_mask;
    while (m) { sat++; m >>= 1u; }
    uint32_t dst_bits = (uint32_t)t2_val_width(inst->ty) * 8u;
    if (sat < 1u || sat > 16u || sat > dst_bits) return false;

    /* Verify base_op is x1, trunc(x1), or trunc(sext_src) where x1 = sext(sext_src). */
    PirInstId tr_id = PIR_INVALID_ID;
    bool base_matches = (base_op.kind == PIR_OPER_VAL && base_op.u.val == x1);
    if (!base_matches && base_op.kind == PIR_OPER_VAL) {
        PirInstId td = c->val_def_inst[base_op.u.val];
        if (td != PIR_INVALID_ID && c->fn->insts.data[td].op == PIR_OP_TRUNC &&
            c->fn->insts.data[td].operand_count == 1u &&
            c->fn->insts.data[td].operands[0].kind == PIR_OPER_VAL) {
            PirValueId tsrc = c->fn->insts.data[td].operands[0].u.val;
            if (tsrc == x1) {
                base_matches = true;
                tr_id = td;
            } else {
                PirInstId xd = c->val_def_inst[x1];
                if (xd != PIR_INVALID_ID && c->fn->insts.data[xd].op == PIR_OP_SEXT &&
                    c->fn->insts.data[xd].operand_count == 1u &&
                    c->fn->insts.data[xd].operands[0].kind == PIR_OPER_VAL &&
                    c->fn->insts.data[xd].operands[0].u.val == tsrc) {
                    base_matches = true;
                    tr_id = td;
                }
            }
        }
    }
    if (!base_matches) return false;

    *src_out = c->fn->insts.data[c1_id].operands[0];
    *sat_out = sat;
    *c1_out  = c1_id;
    *s2_out  = s2_id;
    *c2_out  = c2_id;
    *tr_out  = tr_id;
    return true;
}

/* Classify a signed-bound select(cmp(x, imm), t_val, f_val) for Thumb-2 `ssat`:
 *   returns 1 if clamping low to -mag  (mag = 1<<(sat-1), 2 <= sat <= 31),
 *   returns 2 if clamping high to mag-1,
 *   returns 0 otherwise. */
static int t2_classify_ssat_select(const T2ISelCtx *c, const PirInst *sel,
                                   PirValueId *x_out, PirInstId *cmp_out,
                                   PirOperand *pass_out, uint32_t *mag_out) {
    if (sel->op != PIR_OP_SELECT || sel->operand_count != 3u ||
        pir_isel_is_fp_type(sel->ty) || sel->operands[0].kind != PIR_OPER_VAL) {
        return 0;
    }
    uint8_t dw = t2_val_width(sel->ty);
    if (dw != 1u && dw != 2u && dw != 4u) return 0;

    PirInstId cid = c->val_def_inst[sel->operands[0].u.val];
    if (cid == PIR_INVALID_ID) return 0;
    const PirInst *cmp = &c->fn->insts.data[cid];
    if (cmp->operand_count != 2u || t2_val_width(cmp->ty) != 4u ||
        cmp->operands[0].kind != PIR_OPER_VAL) {
        return 0;
    }
    uint32_t rhs = 0u;
    if (!t2_eval_const_u32(c, &cmp->operands[1], &rhs)) return 0;
    int32_t srhs = (int32_t)rhs;

    for (uint32_t clamp_arm = 1u; clamp_arm <= 2u; ++clamp_arm) {
        uint32_t kval = 0u;
        if (!t2_eval_const_u32(c, &sel->operands[clamp_arm], &kval)) continue;
        int32_t skval = (dw == 1u) ? (int32_t)(int8_t)kval
                      : (dw == 2u) ? (int32_t)(int16_t)kval
                                   : (int32_t)kval;
        const PirOperand *other = &sel->operands[3u - clamp_arm];
        PirOpcode op = cmp->op;
        if (clamp_arm == 2u) {
            if      (op == PIR_OP_CMP_LT_S) op = PIR_OP_CMP_GE_S;
            else if (op == PIR_OP_CMP_GE_S) op = PIR_OP_CMP_LT_S;
            else if (op == PIR_OP_CMP_GT_S) op = PIR_OP_CMP_LE_S;
            else if (op == PIR_OP_CMP_LE_S) op = PIR_OP_CMP_GT_S;
            else continue;
        }
        /* Low clamp to -mag (mag = 1<<(sat-1), 2 <= sat <= 31): x <s -mag or x <=s -mag-1 */
        if (skval < 0 && skval > INT32_MIN) {
            uint32_t mag = (uint32_t)(-(int64_t)skval);
            if (mag >= 2u && (mag & (mag - 1u)) == 0u &&
                ((op == PIR_OP_CMP_LT_S && srhs == skval) ||
                 (op == PIR_OP_CMP_LE_S && srhs == skval - 1))) {
                *x_out    = cmp->operands[0].u.val;
                *cmp_out  = cid;
                *pass_out = *other;
                *mag_out  = mag;
                return 1;
            }
        }
        /* High clamp to mag-1 (mag = 1<<(sat-1), 2 <= sat <= 31): x >s mag-1 or x >=s mag */
        if (skval >= 1 && skval < INT32_MAX) {
            uint32_t mag = (uint32_t)skval + 1u;
            if (mag >= 2u && (mag & (mag - 1u)) == 0u &&
                ((op == PIR_OP_CMP_GT_S && srhs == skval) ||
                 (op == PIR_OP_CMP_GE_S && srhs == (int32_t)mag))) {
                *x_out    = cmp->operands[0].u.val;
                *cmp_out  = cid;
                *pass_out = *other;
                *mag_out  = mag;
                return 2;
            }
        }
    }
    return 0;
}

/* Match Thumb-2 signed saturation clamp `ssat rd, #sat, rn[, asr #sh]`:
 *   clamp_lo(-mag, clamp_hi(mag-1, x)) or clamp_hi(mag-1, clamp_lo(-mag, x)),
 *   with optional trunc(x) and optional single-use inner asr(y, #sh). */
static bool t2_match_ssat(const T2ISelCtx *c, uint32_t cur_blk, const PirInst *inst,
                          bool allow_fused_asr,
                          PirOperand *src_out, uint32_t *sat_out, uint32_t *asr_sh_out,
                          PirInstId *c1_out, PirInstId *s2_out,
                          PirInstId *c2_out, PirInstId *tr_out, PirInstId *asr_out) {
    if ((c->target->arch != PIR_ARCH_THUMB2 && c->target->arch != PIR_ARCH_ARM32) ||
        !pir_arm_has_usat(c->target) || !c->val_def_inst) {
        return false;
    }
    PirValueId x1 = PIR_INVALID_ID, x2 = PIR_INVALID_ID;
    PirInstId c1_id = PIR_INVALID_ID, c2_id = PIR_INVALID_ID;
    PirOperand pass1, base_op;
    uint32_t mag1 = 0u, mag2 = 0u;
    int k1 = t2_classify_ssat_select(c, inst, &x1, &c1_id, &pass1, &mag1);
    if (k1 == 0 || pass1.kind != PIR_OPER_VAL) return false;

    PirInstId s2_id = c->val_def_inst[pass1.u.val];
    if (s2_id == PIR_INVALID_ID) return false;
    const PirInst *s2 = &c->fn->insts.data[s2_id];
    int k2 = t2_classify_ssat_select(c, s2, &x2, &c2_id, &base_op, &mag2);
    if (k2 == 0 || k1 == k2 || x1 != x2 || mag1 != mag2) return false;

    uint32_t sat = 1u;
    uint32_t m = mag1;
    while (m > 1u) { sat++; m >>= 1u; }
    uint32_t dst_bits = (uint32_t)t2_val_width(inst->ty) * 8u;
    if (sat < 2u || sat > 31u || sat > dst_bits) return false;

    PirInstId tr_id = PIR_INVALID_ID;
    bool base_matches = (base_op.kind == PIR_OPER_VAL && base_op.u.val == x1);
    if (!base_matches && base_op.kind == PIR_OPER_VAL) {
        PirInstId td = c->val_def_inst[base_op.u.val];
        if (td != PIR_INVALID_ID && c->fn->insts.data[td].op == PIR_OP_TRUNC &&
            c->fn->insts.data[td].operand_count == 1u &&
            c->fn->insts.data[td].operands[0].kind == PIR_OPER_VAL &&
            c->fn->insts.data[td].operands[0].u.val == x1) {
            base_matches = true;
            tr_id = td;
        }
    }
    if (!base_matches) return false;

    PirOperand src_op = c->fn->insts.data[c1_id].operands[0];
    uint32_t asr_sh = 0u;
    PirInstId asr_id = PIR_INVALID_ID;
    /* Optionally fold single-use inner `x1 = sar.i32 y, #1..31` into `ssat rd, #sat, y, asr #sh`. */
    PirInstId xd = c->val_def_inst[x1];
    if (xd != PIR_INVALID_ID && c->val_def_blk && c->val_def_blk[x1] == cur_blk &&
        !c->is_fusion_root[xd] && (allow_fused_asr ? (c->inst_fused[xd] != 0u) : (c->inst_fused[xd] == 0u))) {
        const PirInst *xi = &c->fn->insts.data[xd];
        if (xi->op == PIR_OP_SAR && t2_val_width(xi->ty) == 4u &&
            !(xi->flags & PIR_FLAG_TRAP) &&
            c->val_uses && c->val_uses[x1] == 3u) {
            uint32_t shv = 0u;
            if (t2_eval_const_u32(c, &xi->operands[1], &shv)) {
                shv &= 31u;
                if (shv >= 1u && shv <= 31u) {
                    src_op = xi->operands[0];
                    asr_sh = shv;
                    asr_id = xd;
                }
            }
        }
    }

    *src_out    = src_op;
    *sat_out    = sat;
    *asr_sh_out = asr_sh;
    *c1_out     = c1_id;
    *s2_out     = s2_id;
    *c2_out     = c2_id;
    *tr_out     = tr_id;
    *asr_out    = asr_id;
    return true;
}

static bool t2_fcmp_to_mcond(PirOpcode op, bool invert, MCond *out_cc) {
    if (invert) {
        switch ((unsigned)op) {
            case PIR_OP_FCMP_OEQ: op = PIR_OP_FCMP_UNE; break;
            case PIR_OP_FCMP_UNE: op = PIR_OP_FCMP_OEQ; break;
            case PIR_OP_FCMP_OLT: op = PIR_OP_FCMP_UGE; break;
            case PIR_OP_FCMP_UGE: op = PIR_OP_FCMP_OLT; break;
            case PIR_OP_FCMP_OLE: op = PIR_OP_FCMP_UGT; break;
            case PIR_OP_FCMP_UGT: op = PIR_OP_FCMP_OLE; break;
            case PIR_OP_FCMP_OGT: op = PIR_OP_FCMP_ULE; break;
            case PIR_OP_FCMP_ULE: op = PIR_OP_FCMP_OGT; break;
            case PIR_OP_FCMP_OGE: op = PIR_OP_FCMP_ULT; break;
            case PIR_OP_FCMP_ULT: op = PIR_OP_FCMP_OGE; break;
            default: return false;
        }
    }
    switch ((unsigned)op) {
        case PIR_OP_FCMP_OEQ: *out_cc = MCOND_EQ; return true;
        case PIR_OP_FCMP_OLT: *out_cc = MCOND_MI; return true;
        case PIR_OP_FCMP_OLE: *out_cc = MCOND_LS; return true;
        case PIR_OP_FCMP_OGT: *out_cc = MCOND_GT; return true;
        case PIR_OP_FCMP_OGE: *out_cc = MCOND_GE; return true;
        case PIR_OP_FCMP_UNE: *out_cc = MCOND_NE; return true;
        case PIR_OP_FCMP_ULT: *out_cc = MCOND_LT; return true;
        case PIR_OP_FCMP_ULE: *out_cc = MCOND_LE; return true;
        case PIR_OP_FCMP_UGT: *out_cc = MCOND_HI; return true;
        case PIR_OP_FCMP_UGE: *out_cc = MCOND_PL; return true;
        default: return false;
    }
}

/* Match `cmp_eq/ne(and(x, mask), 0)` inside `MI_T2_CMP_SELECT` (Thumb-2 & Thumb-1).
 * Also performs shift-through equivalence `(x & m) != 0 <=> ((x << k) & (m << k)) != 0`
 * when `tv` or `fv` is `(trunc) shl(x, k)` and no set bits of `m` are shifted out,
 * reducing distinct GP uses to <= 2 so `aux_id2=1` never exceeds 2 GP scratches in regalloc! */
static bool t2_match_tst_cmp_select(const T2ISelCtx *c, uint32_t cur_blk,
                                    const PirInst *sel, const PirInst *cmp,
                                    bool check_unfused,
                                    PirInstId *out_and_iid,
                                    PirInstId *out_shr_iid,
                                    PirOperand *out_lhs_op,
                                    bool *out_rhs_is_imm,
                                    uint32_t *out_mask_imm,
                                    PirOperand *out_rhs_op) {
    if (c->target->arch != PIR_ARCH_THUMB2 && c->target->arch != PIR_ARCH_ARM32 &&
        c->target->arch != PIR_ARCH_THUMB1) return false;
    if ((cmp->op != PIR_OP_CMP_EQ && cmp->op != PIR_OP_CMP_NE) ||
        !t2_op_is_zero_int(c, &cmp->operands[1]) ||
        cmp->operands[0].kind != PIR_OPER_VAL || !c->val_def_inst) {
        return false;
    }
    PirValueId av = cmp->operands[0].u.val;
    PirInstId aiid = c->val_def_inst[av];
    if (aiid == PIR_INVALID_ID || c->val_def_blk[av] != cur_blk || c->val_uses[av] != 1u) {
        return false;
    }
    if (check_unfused) {
        if (c->inst_fused[aiid] || c->is_fusion_root[aiid]) return false;
    } else {
        if (!c->inst_fused[aiid]) return false;
    }
    const PirInst *an = &c->fn->insts.data[aiid];
    if (an->op != PIR_OP_AND || an->operand_count != 2u) return false;

    uint8_t cw = t2_val_width(cmp->ty);
    uint32_t wmask = (cw == 1u) ? 0xFFu : (cw == 2u) ? 0xFFFFu : 0xFFFFFFFFu;

    PirOperand x_op;
    PirOperand m_op;
    uint32_t m_imm = 0u;
    bool m_is_const = false;
    if (t2_try_eval_const_u32(c, &an->operands[1], &m_imm) && an->operands[0].kind == PIR_OPER_VAL) {
        x_op = an->operands[0];
        m_op = an->operands[1];
        m_is_const = true;
    } else if (t2_try_eval_const_u32(c, &an->operands[0], &m_imm) && an->operands[1].kind == PIR_OPER_VAL) {
        x_op = an->operands[1];
        m_op = an->operands[0];
        m_is_const = true;
    } else if (an->operands[0].kind == PIR_OPER_VAL && an->operands[1].kind == PIR_OPER_VAL) {
        x_op = an->operands[0];
        m_op = an->operands[1];
        m_is_const = false;
    } else {
        return false;
    }

    if (cw < 4u && (!m_is_const || m_imm > wmask)) return false;

    /* Try shift-through rewrite against tv/fv (directly or through no-op PIR_OP_TRUNC),
     * or bit-test `((x >> k) & 1) == 0` <=> `(x & (1 << k)) == 0`. */
    PirOperand lhs_op = x_op;
    uint32_t final_imm = m_imm;
    bool use_imm = m_is_const;
    PirInstId shr_iid = PIR_INVALID_ID;
    PirOperand bit_x;
    uint32_t bit_k = 0u;
    if (cw == 4u && t2_match_and_shr_bit1(c, an, &bit_x, &bit_k, &shr_iid)) {
        lhs_op    = bit_x;
        final_imm = 1u << bit_k;
        use_imm   = true;
    } else if (m_is_const && m_imm != 0u && x_op.kind == PIR_OPER_VAL) {
        PirValueId xval = x_op.u.val;
        for (uint32_t arm = 1u; arm <= 2u; ++arm) {
            const PirOperand *arm_op = &sel->operands[arm];
            if (arm_op->kind != PIR_OPER_VAL) continue;
            PirValueId av2 = arm_op->u.val;
            PirInstId di = c->val_def_inst[av2];
            if (di != PIR_INVALID_ID && c->fn->insts.data[di].op == PIR_OP_TRUNC &&
                c->fn->insts.data[di].operand_count == 1u &&
                c->fn->insts.data[di].operands[0].kind == PIR_OPER_VAL) {
                av2 = c->fn->insts.data[di].operands[0].u.val;
                di  = c->val_def_inst[av2];
            }
            if (di == PIR_INVALID_ID) continue;
            const PirInst *sh = &c->fn->insts.data[di];
            uint32_t sh_k = 0u;
            if (sh->op == PIR_OP_SHL && t2_val_width(sh->ty) == 4u &&
                !(sh->flags & PIR_FLAG_TRAP) &&
                sh->operands[0].kind == PIR_OPER_VAL && sh->operands[0].u.val == xval &&
                t2_try_eval_const_u32(c, &sh->operands[1], &sh_k)) {
                sh_k &= 31u;
                if (sh_k >= 1u && sh_k <= 31u &&
                    (m_imm & (~0u << (32u - sh_k))) == 0u) {
                    uint32_t nm = m_imm << sh_k;
                    bool nm_ok = (c->target->arch == PIR_ARCH_THUMB2)
                                 ? t2_is_mod_imm(nm)
                                 : (c->target->arch == PIR_ARCH_ARM32)
                                   ? arm32_is_imm12(nm)
                                   : ((nm & (nm - 1u)) == 0u || nm <= 255u);
                    if (nm_ok) {
                        lhs_op    = *arm_op;
                        final_imm = nm;
                        use_imm   = true;
                        break;
                    }
                }
            }
        }
    }

    if (c->target->arch == PIR_ARCH_THUMB2) {
        if (!use_imm || !t2_is_mod_imm(final_imm)) return false;
    } else if (c->target->arch == PIR_ARCH_ARM32) {
        if (use_imm && !arm32_is_imm12(final_imm)) return false;
    } else {
        /* Thumb-1: inline immediate only if single-bit power-of-2 (1-insn lsls->N) or <= 255. */
        if (use_imm && final_imm > 255u && !(final_imm != 0u && (final_imm & (final_imm - 1u)) == 0u)) {
            use_imm = false;
            if (m_op.kind != PIR_OPER_VAL || lhs_op.u.val != x_op.u.val) return false;
        }
    }

    /* Count distinct GP uses (each non-VAL immediate arm counts as 1 fresh GP vreg).
     * Hard cap <= 2 on Thumb-2 (regalloc has 2 GP scratches and skips 3-use rewrite when aux_id2!=0)
     * and <= 3 on Thumb-1 (DESC_THUMB1 has 3 GP scratches). */
    PirValueId seen[4];
    uint32_t nseen = 0u;
    uint32_t nimm_arms = 0u;
    PirOperand all_ops[4];
    uint32_t nops = 0u;
    all_ops[nops++] = lhs_op;
    if (!use_imm) all_ops[nops++] = m_op;
    uint32_t arm_start = nops;
    all_ops[nops++] = sel->operands[1];
    all_ops[nops++] = sel->operands[2];
    for (uint32_t i = 0u; i < nops; ++i) {
        if (i >= arm_start && t2_try_mod_imm_select_arm(c, &all_ops[i], NULL)) {
            continue;
        }
        if (all_ops[i].kind != PIR_OPER_VAL) {
            nimm_arms++;
            continue;
        }
        bool dup = false;
        for (uint32_t k = 0u; k < nseen; ++k) {
            if (seen[k] == all_ops[i].u.val) { dup = true; break; }
        }
        if (!dup && nseen < 4u) seen[nseen++] = all_ops[i].u.val;
    }
    uint32_t max_uses = (c->target->arch == PIR_ARCH_THUMB2) ? 2u : 3u;
    if (nseen + nimm_arms > max_uses) return false;

    if (out_and_iid)    *out_and_iid    = aiid;
    if (out_shr_iid)    *out_shr_iid    = shr_iid;
    if (out_lhs_op)     *out_lhs_op     = lhs_op;
    if (out_rhs_is_imm) *out_rhs_is_imm = use_imm;
    if (out_mask_imm)   *out_mask_imm   = final_imm;
    if (out_rhs_op)     *out_rhs_op     = m_op;
    return true;
}

/* Match branchless scalar i32 abs(d) idiom (Thumb-1 / Thumb-2 / ARM32):
 *   select(cmp_lt_s/le_s(d, 0), sub(0, d), d)
 *   select(cmp_gt_s/ge_s(d, 0), d, sub(0, d))
 * (plus mirrored 0 vs d comparisons). */
static bool t2_match_abs_select(const T2ISelCtx *c, const PirInst *sel,
                                PirInstId *out_cmp, PirInstId *out_sub,
                                PirOperand *out_d, PirValueId *out_neg_val) {
    if (!c->val_def_inst || sel->op != PIR_OP_SELECT ||
        sel->ty.kind != PIR_TYPE_SCALAR || sel->ty.u.scalar != PIR_SCALAR_I32) {
        return false;
    }
    if (sel->operands[0].kind != PIR_OPER_VAL ||
        sel->operands[1].kind != PIR_OPER_VAL ||
        sel->operands[2].kind != PIR_OPER_VAL) {
        return false;
    }
    PirValueId cv = sel->operands[0].u.val;
    PirInstId ciid = c->val_def_inst[cv];
    if (ciid == PIR_INVALID_ID) return false;
    const PirInst *cmp = &c->fn->insts.data[ciid];
    if (cmp->ty.kind != PIR_TYPE_SCALAR || cmp->ty.u.scalar != PIR_SCALAR_I32) {
        return false;
    }

    PirValueId d_cmp = PIR_INVALID_ID;
    bool neg_on_true = false;
    uint32_t zv = 0u;
    if (cmp->operands[0].kind == PIR_OPER_VAL &&
        t2_eval_const_u32(c, &cmp->operands[1], &zv) && zv == 0u) {
        d_cmp = cmp->operands[0].u.val;
        if (cmp->op == PIR_OP_CMP_LT_S || cmp->op == PIR_OP_CMP_LE_S) {
            neg_on_true = true;
        } else if (cmp->op == PIR_OP_CMP_GT_S || cmp->op == PIR_OP_CMP_GE_S) {
            neg_on_true = false;
        } else {
            return false;
        }
    } else if (cmp->operands[1].kind == PIR_OPER_VAL &&
               t2_eval_const_u32(c, &cmp->operands[0], &zv) && zv == 0u) {
        d_cmp = cmp->operands[1].u.val;
        if (cmp->op == PIR_OP_CMP_GT_S || cmp->op == PIR_OP_CMP_GE_S) {
            neg_on_true = true;
        } else if (cmp->op == PIR_OP_CMP_LT_S || cmp->op == PIR_OP_CMP_LE_S) {
            neg_on_true = false;
        } else {
            return false;
        }
    } else {
        return false;
    }

    PirValueId neg_v = neg_on_true ? sel->operands[1].u.val : sel->operands[2].u.val;
    PirValueId pos_v = neg_on_true ? sel->operands[2].u.val : sel->operands[1].u.val;
    if (c->val_vreg[pos_v] != c->val_vreg[d_cmp]) return false;

    PirInstId siid = c->val_def_inst[neg_v];
    if (siid == PIR_INVALID_ID) return false;
    const PirInst *sub = &c->fn->insts.data[siid];
    if (sub->op != PIR_OP_SUB || (sub->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u ||
        sub->ty.kind != PIR_TYPE_SCALAR || sub->ty.u.scalar != PIR_SCALAR_I32) {
        return false;
    }
    if (!t2_eval_const_u32(c, &sub->operands[0], &zv) || zv != 0u ||
        sub->operands[1].kind != PIR_OPER_VAL ||
        c->val_vreg[sub->operands[1].u.val] != c->val_vreg[d_cmp]) {
        return false;
    }

    if (out_cmp)     *out_cmp     = ciid;
    if (out_sub)     *out_sub     = siid;
    if (out_d)       *out_d       = neg_on_true ? sel->operands[2] : sel->operands[1];
    if (out_neg_val) *out_neg_val = neg_v;
    return true;
}

static PirValueId t2_canon_val(const PirValueId *alias, PirValueId v) {
    while (alias[v] != v) v = alias[v];
    return v;
}

/* Prune zero-operand mul_wide / mul (e.g. upper 64-bit halves of mul.i128(zext, zext))
 * and collapse their dead carry-addition chains (add(x, 0) -> x, cmp_lt_u(x, x) -> 0). */
static void t2_prune_zero_mul_chains(T2ISelCtx *c) {
    const PirFunction *fn = c->fn;
    uint32_t nv = fn->values.len;
    uint32_t ni = fn->insts.len;
    uint32_t nb = fn->blocks.len;

    PirValueId *alias       = (PirValueId *)malloc(((size_t)nv + 1u) * sizeof(PirValueId));
    uint8_t    *val_is_zero = (uint8_t *)calloc((size_t)nv + 1u, sizeof(uint8_t));
    uint8_t    *zero_prod   = (uint8_t *)calloc((size_t)ni + 1u, sizeof(uint8_t));
    if (!alias || !val_is_zero || !zero_prod) abort();
    for (uint32_t v = 0u; v <= nv; ++v) alias[v] = v;

    bool any_folded = false;
    for (uint32_t zpass = 0u; zpass < 4u; ++zpass) {
        bool zchanged = false;
        for (uint32_t b = 0u; b < nb; ++b) {
            const PirBlock *blk = &fn->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                PirInstId iid = blk->insts.data[j];
                if (c->inst_fused[iid] || zero_prod[iid]) continue;
                const PirInst *inst = &fn->insts.data[iid];
                if (inst->ty.kind != PIR_TYPE_SCALAR || pir_isel_is_fp_type(inst->ty)) continue;
                PirValueId r0 = inst->results[0];
                if (r0 == PIR_INVALID_ID || r0 >= nv) continue;

                if (inst->op == PIR_OP_CONST && inst->operand_count >= 1u &&
                    inst->operands[0].kind == PIR_OPER_IMM_INT &&
                    pir_isel_eval_imm_u32(&inst->operands[0]) == 0u) {
                    if (!val_is_zero[r0]) {
                        val_is_zero[r0] = 1u;
                        zchanged = true;
                    }
                    continue;
                }

                if (inst->op == PIR_OP_MUL_WIDE_U || inst->op == PIR_OP_MUL_WIDE_S) {
                    const PirOperand *op0 = &inst->operands[0];
                    const PirOperand *op1 = &inst->operands[1];
                    bool z0 = (op0->kind == PIR_OPER_IMM_INT && pir_isel_eval_imm_u32(op0) == 0u) ||
                              (op0->kind == PIR_OPER_VAL && op0->u.val < nv &&
                               val_is_zero[t2_canon_val(alias, op0->u.val)] != 0u);
                    bool z1 = (op1->kind == PIR_OPER_IMM_INT && pir_isel_eval_imm_u32(op1) == 0u) ||
                              (op1->kind == PIR_OPER_VAL && op1->u.val < nv &&
                               val_is_zero[t2_canon_val(alias, op1->u.val)] != 0u);
                    if (z0 || z1) {
                        val_is_zero[r0] = 1u;
                        if (inst->results[1] != PIR_INVALID_ID && inst->results[1] < nv) {
                            val_is_zero[inst->results[1]] = 1u;
                        }
                        zero_prod[iid] = 1u;
                        any_folded = true;
                        zchanged = true;
                    }
                    continue;
                }

                if (inst->op == PIR_OP_MUL &&
                    (inst->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) == 0u) {
                    const PirOperand *op0 = &inst->operands[0];
                    const PirOperand *op1 = &inst->operands[1];
                    bool z0 = (op0->kind == PIR_OPER_IMM_INT && pir_isel_eval_imm_u32(op0) == 0u) ||
                              (op0->kind == PIR_OPER_VAL && op0->u.val < nv &&
                               val_is_zero[t2_canon_val(alias, op0->u.val)] != 0u);
                    bool z1 = (op1->kind == PIR_OPER_IMM_INT && pir_isel_eval_imm_u32(op1) == 0u) ||
                              (op1->kind == PIR_OPER_VAL && op1->u.val < nv &&
                               val_is_zero[t2_canon_val(alias, op1->u.val)] != 0u);
                    if (z0 || z1) {
                        val_is_zero[r0] = 1u;
                        zero_prod[iid] = 1u;
                        any_folded = true;
                        zchanged = true;
                    }
                    continue;
                }

                if ((inst->op == PIR_OP_ADD || inst->op == PIR_OP_SUB ||
                     inst->op == PIR_OP_OR || inst->op == PIR_OP_XOR) &&
                    (inst->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) == 0u) {
                    const PirOperand *op0 = &inst->operands[0];
                    const PirOperand *op1 = &inst->operands[1];
                    bool z0 = (op0->kind == PIR_OPER_IMM_INT && pir_isel_eval_imm_u32(op0) == 0u) ||
                              (op0->kind == PIR_OPER_VAL && op0->u.val < nv &&
                               val_is_zero[t2_canon_val(alias, op0->u.val)] != 0u);
                    bool z1 = (op1->kind == PIR_OPER_IMM_INT && pir_isel_eval_imm_u32(op1) == 0u) ||
                              (op1->kind == PIR_OPER_VAL && op1->u.val < nv &&
                               val_is_zero[t2_canon_val(alias, op1->u.val)] != 0u);
                    const PirOperand *keep = NULL;
                    if (z1) {
                        keep = op0;
                    } else if (z0 && inst->op != PIR_OP_SUB) {
                        keep = op1;
                    }
                    if (keep != NULL) {
                        if (z0 && z1) {
                            val_is_zero[r0] = 1u;
                            zero_prod[iid] = 1u;
                            any_folded = true;
                            zchanged = true;
                        } else if (keep->kind == PIR_OPER_VAL && keep->u.val < nv &&
                                   keep->type.kind == PIR_TYPE_SCALAR &&
                                   keep->type.u.scalar == inst->ty.u.scalar) {
                            PirValueId src = t2_canon_val(alias, keep->u.val);
                            if (src != r0) {
                                alias[r0] = src;
                                c->inst_fused[iid] = 1u;
                                any_folded = true;
                                zchanged = true;
                            }
                        }
                    }
                    continue;
                }

                if (inst->op == PIR_OP_CMP_LT_U) {
                    const PirOperand *op0 = &inst->operands[0];
                    const PirOperand *op1 = &inst->operands[1];
                    bool z1 = (op1->kind == PIR_OPER_IMM_INT && pir_isel_eval_imm_u32(op1) == 0u) ||
                              (op1->kind == PIR_OPER_VAL && op1->u.val < nv &&
                               val_is_zero[t2_canon_val(alias, op1->u.val)] != 0u);
                    bool same = (op0->kind == PIR_OPER_VAL && op1->kind == PIR_OPER_VAL &&
                                 op0->u.val < nv && op1->u.val < nv &&
                                 t2_canon_val(alias, op0->u.val) == t2_canon_val(alias, op1->u.val));
                    if (z1 || same) {
                        val_is_zero[r0] = 1u;
                        zero_prod[iid] = 1u;
                        any_folded = true;
                        zchanged = true;
                    }
                    continue;
                }

                if ((inst->op == PIR_OP_ZEXT || inst->op == PIR_OP_SEXT || inst->op == PIR_OP_TRUNC) &&
                    inst->operand_count == 1u) {
                    const PirOperand *op0 = &inst->operands[0];
                    bool z0 = (op0->kind == PIR_OPER_IMM_INT && pir_isel_eval_imm_u32(op0) == 0u) ||
                              (op0->kind == PIR_OPER_VAL && op0->u.val < nv &&
                               val_is_zero[t2_canon_val(alias, op0->u.val)] != 0u);
                    if (z0) {
                        val_is_zero[r0] = 1u;
                        zero_prod[iid] = 1u;
                        any_folded = true;
                        zchanged = true;
                    }
                    continue;
                }
            }
        }
        if (!zchanged) break;
    }

    if (any_folded) {
        for (uint32_t v = 0u; v < nv; ++v) {
            PirValueId r = t2_canon_val(alias, v);
            if (r != v) {
                c->val_vreg[v] = c->val_vreg[r];
            }
        }
        for (uint32_t pass = 0u; pass < 6u; ++pass) {
            memset(c->val_uses, 0, ((size_t)nv + 1u) * sizeof(uint32_t));
            for (uint32_t b = 0u; b < nb; ++b) {
                const PirBlock *blk = &fn->blocks.data[b];
                for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                    PirInstId iid = blk->insts.data[j];
                    if (c->inst_fused[iid]) continue;
                    const PirInst *inst = &fn->insts.data[iid];
                    for (uint32_t k = 0u; k < inst->operand_count; ++k) {
                        if (inst->operands[k].kind == PIR_OPER_VAL && inst->operands[k].u.val < nv) {
                            c->val_uses[t2_canon_val(alias, inst->operands[k].u.val)]++;
                        }
                    }
                    uint32_t nt = (inst->op == PIR_OP_BR) ? 2u
                                : (inst->op == PIR_OP_JMP || inst->op == PIR_OP_SWITCH) ? 1u : 0u;
                    for (uint32_t t = 0u; t < nt; ++t) {
                        for (uint32_t a = 0u; a < inst->targets[t].arg_count; ++a) {
                            if (inst->targets[t].args[a].kind == PIR_OPER_VAL &&
                                inst->targets[t].args[a].u.val < nv) {
                                c->val_uses[t2_canon_val(alias, inst->targets[t].args[a].u.val)]++;
                            }
                        }
                    }
                    for (uint32_t k = 0u; k < inst->switch_case_count; ++k) {
                        const PirBranchTarget *bt = &inst->switch_cases[k].target;
                        for (uint32_t a = 0u; a < bt->arg_count; ++a) {
                            if (bt->args[a].kind == PIR_OPER_VAL && bt->args[a].u.val < nv) {
                                c->val_uses[t2_canon_val(alias, bt->args[a].u.val)]++;
                            }
                        }
                    }
                }
            }
            bool any_dce = false;
            for (uint32_t iid = 0u; iid < ni; ++iid) {
                if (c->inst_fused[iid]) continue;
                const PirInst *inst = &fn->insts.data[iid];
                PirValueId r0 = inst->results[0];
                if (r0 == PIR_INVALID_ID || r0 >= nv) continue;
                if (c->val_uses[t2_canon_val(alias, r0)] > 0u) continue;
                if (inst->op == PIR_OP_MUL_WIDE_U || inst->op == PIR_OP_MUL_WIDE_S) {
                    if (zero_prod[iid] &&
                        (inst->results[1] == PIR_INVALID_ID || inst->results[1] >= nv ||
                         c->val_uses[t2_canon_val(alias, inst->results[1])] == 0u)) {
                        c->inst_fused[iid] = 1u;
                        any_dce = true;
                    }
                } else if (zero_prod[iid] || (inst->op == PIR_OP_CONST && val_is_zero[r0])) {
                    c->inst_fused[iid] = 1u;
                    any_dce = true;
                }
            }
            if (!any_dce) break;
        }
    }

    free(alias);
    free(val_is_zero);
    free(zero_prod);
}

static bool t2_shift_amt_known_lt32(const T2ISelCtx *c, const PirOperand *op) {
    uint32_t cv = 0u;
    if (t2_eval_const_u32(c, op, &cv)) {
        return cv < 32u;
    }
    if (op->kind != PIR_OPER_VAL || !c->val_def_inst) return false;
    PirInstId diid = c->val_def_inst[op->u.val];
    if (diid == PIR_INVALID_ID) return false;
    const PirInst *d = &c->fn->insts.data[diid];
    if (d->op == PIR_OP_AND && d->operand_count == 2u) {
        if ((t2_eval_const_u32(c, &d->operands[1], &cv) && cv <= 31u) ||
            (t2_eval_const_u32(c, &d->operands[0], &cv) && cv <= 31u)) {
            return true;
        }
    } else if (d->op == PIR_OP_SUB && d->operand_count == 2u &&
               t2_eval_const_u32(c, &d->operands[0], &cv) && cv <= 31u &&
               d->operands[1].kind == PIR_OPER_VAL) {
        PirInstId riid = c->val_def_inst[d->operands[1].u.val];
        if (riid != PIR_INVALID_ID && c->fn->insts.data[riid].op == PIR_OP_AND) {
            const PirInst *an = &c->fn->insts.data[riid];
            uint32_t mv = 0u;
            if ((t2_eval_const_u32(c, &an->operands[1], &mv) && mv <= cv) ||
                (t2_eval_const_u32(c, &an->operands[0], &mv) && mv <= cv)) {
                return true;
            }
        }
    } else if (d->op == PIR_OP_SHR && d->operand_count == 2u &&
               t2_eval_const_u32(c, &d->operands[1], &cv)) {
        uint32_t k = cv & 31u;
        if (t2_val_width(d->ty) == 4u && k >= 27u) return true;
        if (k >= 3u && t2_is_already_zext_subword(c, &d->operands[0], 1u)) return true;
        if (k >= 11u && t2_is_already_zext_subword(c, &d->operands[0], 2u)) return true;
    } else if (d->op == PIR_OP_ZEXT && d->operand_count == 1u) {
        if (d->operands[0].kind == PIR_OPER_VAL) {
            PirInstId ziid = c->val_def_inst[d->operands[0].u.val];
            if (ziid != PIR_INVALID_ID && c->fn->insts.data[ziid].op == PIR_OP_AND) {
                const PirInst *an = &c->fn->insts.data[ziid];
                if ((t2_eval_const_u32(c, &an->operands[1], &cv) && cv <= 31u) ||
                    (t2_eval_const_u32(c, &an->operands[0], &cv) && cv <= 31u)) {
                    return true;
                }
            }
        }
    }
    return false;
}

static MVReg mat_ext(T2ISelCtx *c, const PirOperand *op, uint8_t w, bool is_signed, uint32_t loc) {
    if (w < 4u && op->kind == PIR_OPER_IMM_INT) {
        uint32_t raw = pir_isel_eval_imm_u32(op);
        uint32_t v = (w == 1u) ? (is_signed ? (uint32_t)(int32_t)(int8_t)raw : (raw & 0xFFu))
                               : (is_signed ? (uint32_t)(int32_t)(int16_t)raw : (raw & 0xFFFFu));
        MVReg r = new_gp(c);
        emit_li(c, r, v, loc);
        return r;
    }
    if (w < 4u && !is_signed && t2_is_already_zext_subword(c, op, w)) {
        return mat_op(c, op, loc);
    }
    if (w < 4u && is_signed && op->kind == PIR_OPER_VAL && c->val_def_inst) {
        PirInstId diid = c->val_def_inst[op->u.val];
        if (diid != PIR_INVALID_ID && c->fn->insts.data[diid].op == PIR_OP_LOAD &&
            c->load_signed_ext[diid] && t2_val_width(c->fn->insts.data[diid].ty) == w) {
            return mat_op(c, op, loc);
        }
    }
    MVReg v = mat_op(c, op, loc);
    if (w >= 4u) return v;
    MVReg e = new_gp(c);
    emit_ext(c, e, v, w, is_signed, loc);
    return e;
}

static bool t2_imm_disp_fits(const T2ISelCtx *c, bool is_fp, uint8_t w, bool is_signed, int64_t disp) {
    if (is_fp) {
        return disp >= -1020 && disp <= 1020 && (disp & 3) == 0;
    }
    if (c->target->arch == PIR_ARCH_THUMB1) {
        if (disp < 0) return false;
        if (w == 4u) return disp <= 124 && (disp & 3) == 0;
        if (w == 2u) return disp <= 62  && (disp & 1) == 0;
        return disp <= 31;
    }
    if (c->target->arch == PIR_ARCH_ARM32) {
        int64_t lim = (w == 2u || (w == 1u && is_signed)) ? 255 : 4095;
        return disp >= -lim && disp <= lim;
    }
    return disp >= -255 && disp <= 4095;
}

typedef struct {
    const T2ISelCtx *c;
    bool             is_fp;
    uint8_t          w;
    bool             is_signed;
} T2PtrDispCtx;

static bool t2_ptr_disp_fits_cb(int64_t disp, void *user) {
    const T2PtrDispCtx *tc = (const T2PtrDispCtx *)user;
    return t2_imm_disp_fits(tc->c, tc->is_fp, tc->w, tc->is_signed, disp);
}

static bool t2_trace_const_ptr_addr(const T2ISelCtx *c, PirValueId pv,
                                    bool is_fp, uint8_t w, bool is_signed,
                                    PirIselConstPtrChain *out) {
    T2PtrDispCtx tc = { c, is_fp, w, is_signed };
    pir_isel_trace_const_ptr_chain(c->fn, NULL, c->val_def_inst, pv,
                                   -4095, 4095, NULL, t2_ptr_disp_fits_cb, &tc, out);
    return out->steps > 0u;
}

static bool t2_idx_shift_allowed(const T2ISelCtx *c, uint8_t w, bool is_signed, uint32_t sh) {
    if (sh > 3u) return false;
    if (c->target->arch == PIR_ARCH_THUMB1) return sh == 0u;
    if (c->target->arch == PIR_ARCH_ARM32 && sh > 0u) {
        /* ARM32 ldrh/ldrsh/ldrsb/strh do not support shifted register index. */
        if (w == 2u || (w == 1u && is_signed)) return false;
    }
    return true;
}

static bool t2_try_match_idx_ptr_add(const T2ISelCtx *c, PirInstId paiid, uint8_t w, bool is_signed,
                                     const PirOperand **out_base, const PirOperand **out_idx,
                                     uint32_t *out_sh, PirInstId *out_shl_iid) {
    const PirInst *pa = &c->fn->insts.data[paiid];
    if (pa->op != PIR_OP_PTR_ADD || pa->operands[0].kind != PIR_OPER_VAL ||
        pa->operands[1].kind != PIR_OPER_VAL) {
        return false;
    }
    *out_base    = &pa->operands[0];
    *out_idx     = &pa->operands[1];
    *out_sh      = 0u;
    *out_shl_iid = PIR_INVALID_ID;
    PirValueId iv = pa->operands[1].u.val;
    PirInstId siid = c->val_def_inst[iv];
    if (siid != PIR_INVALID_ID && c->fn->insts.data[siid].op == PIR_OP_SHL &&
        c->fn->insts.data[siid].operands[0].kind == PIR_OPER_VAL &&
        c->fn->insts.data[siid].operands[1].kind == PIR_OPER_IMM_INT &&
        t2_val_width(c->fn->insts.data[siid].ty) == 4u &&
        !(c->fn->insts.data[siid].flags & PIR_FLAG_TRAP)) {
        uint32_t sh = pir_isel_eval_imm_u32(&c->fn->insts.data[siid].operands[1]) & 31u;
        if (sh >= 1u && sh <= 3u && t2_idx_shift_allowed(c, w, is_signed, sh)) {
            *out_idx     = &c->fn->insts.data[siid].operands[0];
            *out_sh      = sh;
            *out_shl_iid = siid;
            return true;
        }
    }
    return t2_idx_shift_allowed(c, w, is_signed, 0u);
}

static uint32_t t2_count_distinct_gp_uses(const PirOperand *ops, uint32_t n) {
    PirValueId seen[4];
    uint32_t nseen = 0u;
    for (uint32_t i = 0u; i < n; ++i) {
        if (ops[i].kind != PIR_OPER_VAL) {
            /* A non-imm operand like sym or materialised imm creates a fresh vreg. */
            if (ops[i].kind != PIR_OPER_IMM_INT) nseen++;
            else nseen++;
            continue;
        }
        bool dup = false;
        for (uint32_t j = 0u; j < nseen && j < 4u; ++j) {
            if (seen[j] == ops[i].u.val) { dup = true; break; }
        }
        if (!dup) {
            if (nseen < 4u) seen[nseen] = ops[i].u.val;
            nseen++;
        }
    }
    return nseen;
}

static bool t2_can_fuse_cmp_select(const T2ISelCtx *c, const PirInst *sel, const PirInst *cmp) {
    if (pir_isel_is_fp_type(sel->ty)) return false;
    if (cmp->op < PIR_OP_CMP_EQ || cmp->op > PIR_OP_CMP_GE_U) return false;
    /* Thumb-2 regalloc lowers 3/4-spilled-use MI_T2_CMP_SELECT via 2-scratch expansion,
     * so all integer cmp+select patterns (including 4-vreg bsearch updates & subword cmps) fuse! */
    if (c->target->arch == PIR_ARCH_THUMB2) return true;
    /* ARM32 / Thumb-1: distinct GP vregs used by MI_T2_CMP_SELECT MUST be <= 3.
     * On ARM32, non-imm12 immediates are materialized into a vreg so emit_cmp_imm32
     * never clobbers spilled tv/fv in r12/r11, so count them as a GP use. */
    uint8_t cw = t2_val_width(cmp->ty);
    bool is_s = (cmp->op == PIR_OP_CMP_LT_S || cmp->op == PIR_OP_CMP_LE_S ||
                 cmp->op == PIR_OP_CMP_GT_S || cmp->op == PIR_OP_CMP_GE_S);
    bool rhs_imm = false;
    bool lhs_imm = false;
    uint32_t raw_cmp_c = 0u;
    if (t2_eval_const_u32(c, &cmp->operands[1], &raw_cmp_c)) {
        uint32_t imm = (cw == 1u) ? (is_s ? (uint32_t)(int32_t)(int8_t)raw_cmp_c  : (raw_cmp_c & 0xFFu))
                     : (cw == 2u) ? (is_s ? (uint32_t)(int32_t)(int16_t)raw_cmp_c : (raw_cmp_c & 0xFFFFu))
                                  : raw_cmp_c;
        rhs_imm = t2_can_inline_cmp_imm(c->target, imm);
    } else if (t2_eval_const_u32(c, &cmp->operands[0], &raw_cmp_c)) {
        uint32_t imm = (cw == 1u) ? (is_s ? (uint32_t)(int32_t)(int8_t)raw_cmp_c  : (raw_cmp_c & 0xFFu))
                     : (cw == 2u) ? (is_s ? (uint32_t)(int32_t)(int16_t)raw_cmp_c : (raw_cmp_c & 0xFFFFu))
                                  : raw_cmp_c;
        lhs_imm = t2_can_inline_cmp_imm(c->target, imm);
    }
    PirOperand ops[4];
    uint32_t n = 0u;
    if (!lhs_imm) ops[n++] = cmp->operands[0];
    if (!rhs_imm) ops[n++] = cmp->operands[1];
    if (!t2_try_mod_imm_select_arm(c, &sel->operands[1], NULL)) ops[n++] = sel->operands[1];
    if (!t2_try_mod_imm_select_arm(c, &sel->operands[2], NULL)) ops[n++] = sel->operands[2];
    /* If sub-word cmp needs extension into a fresh vreg, conservatively add 1. */
    if (cw < 4u) {
        if (!lhs_imm && (is_s || !t2_is_already_zext_subword(c, &cmp->operands[0], cw))) return false;
        if (!rhs_imm && (is_s || !t2_is_already_zext_subword(c, &cmp->operands[1], cw))) return false;
    }
    return t2_count_distinct_gp_uses(ops, n) <= 3u;
}

static bool t2_try_eval_const_u32(const T2ISelCtx *c, const PirOperand *op, uint32_t *out) {
    return t2_eval_const_u32(c, op, out);
}

static const PirOperand *t2_not_src_op(const T2ISelCtx *c, PirInstId xiid) {
    const PirInst *xi = &c->fn->insts.data[xiid];
    if (xi->op == PIR_OP_NOT) return &xi->operands[0];
    uint8_t w = t2_val_width(xi->ty);
    uint32_t full = (w == 1u) ? 0xFFu : (w == 2u) ? 0xFFFFu : 0xFFFFFFFFu;
    if (xi->operands[1].kind == PIR_OPER_IMM_INT) {
        uint32_t v = pir_isel_eval_imm_u32(&xi->operands[1]);
        if (v == 0xFFFFFFFFu || (v & full) == full) return &xi->operands[0];
    }
    return &xi->operands[1];
}

typedef struct {
    PirInstId  fused_iids[16];
    uint32_t   nfused;
    PirInstId  ptr_add_iids[8];
    uint32_t   nptr_add;
    PirOperand base_op;
    int64_t    base_disp;
    bool       is_be;
} T2LoadB32Match;

static bool t2_peel_byte_ptr(const T2ISelCtx *c, const PirOperand *ptr_op,
                             PirValueId *out_base_v, PirValueId *out_idx_v,
                             int64_t *out_off, PirInstId *out_pa1, PirInstId *out_pa2) {
    *out_base_v = PIR_INVALID_ID;
    *out_idx_v  = PIR_INVALID_ID;
    *out_off    = 0;
    *out_pa1    = PIR_INVALID_ID;
    *out_pa2    = PIR_INVALID_ID;
    if (ptr_op->kind != PIR_OPER_VAL || !c->val_def_inst) return false;
    PirValueId cur = ptr_op->u.val;
    int64_t off = 0;
    for (uint32_t step = 0u; step < 2u; ++step) {
        PirInstId pi = c->val_def_inst[cur];
        if (pi == PIR_INVALID_ID) break;
        const PirInst *pa = &c->fn->insts.data[pi];
        if (pa->op != PIR_OP_PTR_ADD || pa->operand_count != 2u ||
            pa->operands[0].kind != PIR_OPER_VAL) break;
        uint32_t k = 0u;
        if (t2_eval_const_u32(c, &pa->operands[1], &k)) {
            off += (int64_t)(int32_t)k;
            if (step == 0u) *out_pa1 = pi;
            else            *out_pa2 = pi;
            cur = pa->operands[0].u.val;
            continue;
        }
        if (step == 0u && pa->operands[1].kind == PIR_OPER_VAL) {
            PirValueId iv = pa->operands[1].u.val;
            PirInstId ii = c->val_def_inst[iv];
            if (ii != PIR_INVALID_ID) {
                const PirInst *ai = &c->fn->insts.data[ii];
                if ((ai->op == PIR_OP_ADD || ai->op == PIR_OP_SUB) &&
                    ai->operand_count == 2u && ai->operands[0].kind == PIR_OPER_VAL &&
                    t2_eval_const_u32(c, &ai->operands[1], &k)) {
                    int64_t dk = (ai->op == PIR_OP_ADD) ? (int64_t)(int32_t)k : -(int64_t)(int32_t)k;
                    *out_base_v = pa->operands[0].u.val;
                    *out_idx_v  = ai->operands[0].u.val;
                    *out_off    = off + dk;
                    return true;
                }
                if (ai->op == PIR_OP_ADD && ai->operand_count == 2u &&
                    ai->operands[1].kind == PIR_OPER_VAL &&
                    t2_eval_const_u32(c, &ai->operands[0], &k)) {
                    *out_base_v = pa->operands[0].u.val;
                    *out_idx_v  = ai->operands[1].u.val;
                    *out_off    = off + (int64_t)(int32_t)k;
                    return true;
                }
            }
            *out_base_v = pa->operands[0].u.val;
            *out_idx_v  = iv;
            *out_off    = off;
            return true;
        }
        break;
    }
    *out_base_v = cur;
    *out_off    = off;
    return true;
}

static bool t2_collect_or_leaves(const T2ISelCtx *c, uint32_t cur_blk, PirInstId root_iid,
                                 bool allow_fused, PirOperand *leaves, uint32_t *nleaves,
                                 PirInstId *inner_ors, uint32_t *nors) {
    const PirInst *ins = &c->fn->insts.data[root_iid];
    for (uint32_t k = 0u; k < 2u; ++k) {
        const PirOperand *op = &ins->operands[k];
        if (op->kind == PIR_OPER_VAL && c->val_def_inst) {
            PirValueId v = op->u.val;
            PirInstId di = c->val_def_inst[v];
            if (di != PIR_INVALID_ID && c->val_def_blk[v] == cur_blk &&
                c->val_uses[v] == 1u && !c->is_fusion_root[di] &&
                (allow_fused ? (c->inst_fused[di] != 0u) : (c->inst_fused[di] == 0u)) &&
                c->fn->insts.data[di].op == PIR_OP_OR &&
                t2_val_width(c->fn->insts.data[di].ty) == 4u && *nors < 2u) {
                inner_ors[(*nors)++] = di;
                if (!t2_collect_or_leaves(c, cur_blk, di, allow_fused, leaves, nleaves, inner_ors, nors)) {
                    return false;
                }
                continue;
            }
        }
        if (*nleaves >= 4u) return false;
        leaves[(*nleaves)++] = *op;
    }
    return true;
}

/* Recognize 4-byte contiguous big-endian (`ldr + rev`) or little-endian (`ldr`) load from
 * an OR tree of 4 shifted `zext.i32(load.i8(...))` byte loads in the same basic block. */
static bool t2_match_load_b32(const T2ISelCtx *c, uint32_t cur_blk, uint32_t root_blk_pos,
                              PirInstId root_iid, bool allow_fused, T2LoadB32Match *out) {
    if (!pir_arm_has_unaligned(c->target) || !c->val_def_inst || !c->val_uses) return false;
    const PirInst *root = &c->fn->insts.data[root_iid];
    if (root->op != PIR_OP_OR || t2_val_width(root->ty) != 4u) return false;

    PirOperand leaves[4];
    uint32_t nleaves = 0u;
    PirInstId inner_ors[2];
    uint32_t nors = 0u;
    if (!t2_collect_or_leaves(c, cur_blk, root_iid, allow_fused, leaves, &nleaves, inner_ors, &nors)) {
        return false;
    }
    if (nleaves != 4u || nors != 2u) return false;

    memset(out, 0, sizeof(*out));
    out->fused_iids[out->nfused++] = inner_ors[0];
    out->fused_iids[out->nfused++] = inner_ors[1];

    bool seen_sh[4] = { false, false, false, false };
    PirValueId base_v = PIR_INVALID_ID, idx_v = PIR_INVALID_ID;
    int64_t offs[4] = { 0, 0, 0, 0 };
    PirInstId ld_iids[4] = { PIR_INVALID_ID, PIR_INVALID_ID, PIR_INVALID_ID, PIR_INVALID_ID };
    PirOperand raw_ptrs[4];
    PirInstId pa1s[4] = { PIR_INVALID_ID, PIR_INVALID_ID, PIR_INVALID_ID, PIR_INVALID_ID };
    PirInstId pa2s[4] = { PIR_INVALID_ID, PIR_INVALID_ID, PIR_INVALID_ID, PIR_INVALID_ID };

    for (uint32_t i = 0u; i < 4u; ++i) {
        if (leaves[i].kind != PIR_OPER_VAL) return false;
        PirValueId lv = leaves[i].u.val;
        PirInstId li = c->val_def_inst[lv];
        if (li == PIR_INVALID_ID || c->val_def_blk[lv] != cur_blk ||
            c->val_uses[lv] != 1u || c->is_fusion_root[li] ||
            (allow_fused ? !c->inst_fused[li] : c->inst_fused[li])) {
            return false;
        }
        const PirInst *cur = &c->fn->insts.data[li];
        uint32_t sh_idx = 0u;
        if (cur->op == PIR_OP_SHL && !(cur->flags & PIR_FLAG_TRAP) &&
            t2_val_width(cur->ty) == 4u && cur->operands[0].kind == PIR_OPER_VAL) {
            uint32_t sh = 0u;
            if (!t2_eval_const_u32(c, &cur->operands[1], &sh)) return false;
            sh &= 31u;
            if (sh != 8u && sh != 16u && sh != 24u) return false;
            sh_idx = sh / 8u;
            out->fused_iids[out->nfused++] = li;
            lv = cur->operands[0].u.val;
            li = c->val_def_inst[lv];
            if (li == PIR_INVALID_ID || c->val_def_blk[lv] != cur_blk ||
                c->val_uses[lv] != 1u || c->is_fusion_root[li] ||
                (allow_fused ? !c->inst_fused[li] : c->inst_fused[li])) {
                return false;
            }
            cur = &c->fn->insts.data[li];
        }
        if (seen_sh[sh_idx]) return false;
        seen_sh[sh_idx] = true;

        if (cur->op != PIR_OP_ZEXT || cur->operand_count != 1u ||
            t2_val_width(cur->operands[0].type) != 1u || cur->operands[0].kind != PIR_OPER_VAL) {
            return false;
        }
        out->fused_iids[out->nfused++] = li;
        PirValueId bv = cur->operands[0].u.val;
        PirInstId ldi = c->val_def_inst[bv];
        if (ldi == PIR_INVALID_ID || c->val_def_blk[bv] != cur_blk ||
            c->val_uses[bv] != 1u || c->is_fusion_root[ldi] ||
            (allow_fused ? !c->inst_fused[ldi] : c->inst_fused[ldi])) {
            return false;
        }
        const PirInst *ld = &c->fn->insts.data[ldi];
        if (ld->op != PIR_OP_LOAD || (ld->flags & PIR_FLAG_VOLATILE) != 0u ||
            pir_isel_is_fp_type(ld->ty) || t2_val_width(ld->ty) != 1u ||
            (c->load_signed_ext && c->load_signed_ext[ldi] != 0u)) {
            return false;
        }
        out->fused_iids[out->nfused++] = ldi;
        ld_iids[sh_idx] = ldi;
        raw_ptrs[sh_idx] = ld->operands[0];

        PirValueId bv2 = PIR_INVALID_ID, iv2 = PIR_INVALID_ID;
        int64_t off2 = 0;
        PirInstId p1 = PIR_INVALID_ID, p2 = PIR_INVALID_ID;
        if (!t2_peel_byte_ptr(c, &ld->operands[0], &bv2, &iv2, &off2, &p1, &p2)) return false;
        if (i == 0u) {
            base_v = bv2;
            idx_v  = iv2;
        } else if (bv2 != base_v || iv2 != idx_v) {
            return false;
        }
        offs[sh_idx] = off2;
        pa1s[sh_idx] = p1;
        pa2s[sh_idx] = p2;
    }
    if (!seen_sh[0] || !seen_sh[1] || !seen_sh[2] || !seen_sh[3]) return false;

    bool is_be = (offs[3] + 1 == offs[2] && offs[2] + 1 == offs[1] && offs[1] + 1 == offs[0]);
    bool is_le = (offs[0] + 1 == offs[1] && offs[1] + 1 == offs[2] && offs[2] + 1 == offs[3]);
    if (!is_be && !is_le) return false;
    if (is_be && !pir_arm_has_rev(c->target)) return false;

    /* Memory ordering safety: reject if any store/call/atomic/fence lies between earliest load and root OR. */
    if (!allow_fused) {
        const PirBlock *blk = &c->fn->blocks.data[cur_blk];
        uint32_t min_pos = root_blk_pos;
        for (uint32_t j = 0u; j < root_blk_pos; ++j) {
            PirInstId bi = blk->insts.data[j];
            if (bi == ld_iids[0] || bi == ld_iids[1] || bi == ld_iids[2] || bi == ld_iids[3]) {
                min_pos = j;
                break;
            }
        }
        for (uint32_t j = min_pos + 1u; j < root_blk_pos; ++j) {
            PirOpcode op = c->fn->insts.data[blk->insts.data[j]].op;
            if (op == PIR_OP_STORE || op == PIR_OP_CALL || op == PIR_OP_CALL_INDIRECT ||
                op == PIR_OP_FENCE || op == PIR_OP_ATOMIC_LOAD || op == PIR_OP_ATOMIC_STORE ||
                op == PIR_OP_ATOMIC_RMW || op == PIR_OP_ATOMIC_CMPXCHG ||
                op == PIR_OP_MEMCPY || op == PIR_OP_MEMMOVE || op == PIR_OP_MEMSET) {
                return false;
            }
        }
    }

    uint32_t min_sh = is_be ? 3u : 0u;
    int64_t min_off = offs[min_sh];
    out->is_be = is_be;
    if (idx_v == PIR_INVALID_ID) {
        out->base_op   = pir_op_val(base_v, pir_type_scalar(PIR_SCALAR_PTR));
        out->base_disp = min_off;
        for (uint32_t s = 0u; s < 4u; ++s) {
            if (pa1s[s] != PIR_INVALID_ID && out->nptr_add < 8u) out->ptr_add_iids[out->nptr_add++] = pa1s[s];
            if (pa2s[s] != PIR_INVALID_ID && out->nptr_add < 8u) out->ptr_add_iids[out->nptr_add++] = pa2s[s];
        }
    } else {
        out->base_op   = raw_ptrs[min_sh];
        out->base_disp = 0;
    }
    return true;
}

static const PirOperand *t2_shifted_src_op(const T2ISelCtx *c, PirInstId siid) {
    const PirInst *sh = &c->fn->insts.data[siid];
    if (sh->op == PIR_OP_OR && c->rot_or_amt && c->rot_or_amt[siid] != 0u) {
        PirInstId s0 = c->val_def_inst[sh->operands[0].u.val];
        return &c->fn->insts.data[s0].operands[0];
    }
    if (sh->op == PIR_OP_AND && sh->operand_count == 2u) {
        for (uint32_t k = 0u; k < 2u; ++k) {
            if (sh->operands[k].kind == PIR_OPER_VAL) {
                PirInstId inner = c->val_def_inst[sh->operands[k].u.val];
                if (inner != PIR_INVALID_ID && c->fn->insts.data[inner].op == PIR_OP_SHL) {
                    return &c->fn->insts.data[inner].operands[0];
                }
            }
        }
    }
    return &sh->operands[0];
}

static bool t2_oper_eq(const PirOperand *a, const PirOperand *b) {
    if (a->kind != b->kind) return false;
    if (a->kind == PIR_OPER_VAL) return a->u.val == b->u.val;
    if (a->kind == PIR_OPER_IMM_INT) return pir_isel_eval_imm_u32(a) == pir_isel_eval_imm_u32(b);
    return false;
}

static bool t2_match_cmp64_order(PirOpcode hi_op, PirOpcode lo_op,
                                 MCond *out_cc, bool *out_signed, bool *out_swap) {
    *out_swap = false;
    if (hi_op == PIR_OP_CMP_LT_U && lo_op == PIR_OP_CMP_LT_U) { *out_cc = MCOND_CC; *out_signed = false; return true; }
    if (hi_op == PIR_OP_CMP_LT_U && lo_op == PIR_OP_CMP_LE_U) { *out_cc = MCOND_LS; *out_signed = false; return true; }
    if (hi_op == PIR_OP_CMP_GT_U && lo_op == PIR_OP_CMP_GT_U) { *out_cc = MCOND_HI; *out_signed = false; return true; }
    if (hi_op == PIR_OP_CMP_GT_U && lo_op == PIR_OP_CMP_GE_U) { *out_cc = MCOND_CS; *out_signed = false; return true; }
    if (hi_op == PIR_OP_CMP_LT_S && lo_op == PIR_OP_CMP_LT_U) { *out_cc = MCOND_LT; *out_signed = true;  return true; }
    if (hi_op == PIR_OP_CMP_GT_S && lo_op == PIR_OP_CMP_GE_U) { *out_cc = MCOND_GE; *out_signed = true;  return true; }
    if (hi_op == PIR_OP_CMP_GT_S && lo_op == PIR_OP_CMP_GT_U) { *out_cc = MCOND_LT; *out_signed = true; *out_swap = true; return true; }
    if (hi_op == PIR_OP_CMP_LT_S && lo_op == PIR_OP_CMP_LE_U) { *out_cc = MCOND_GE; *out_signed = true; *out_swap = true; return true; }
    return false;
}

static bool t2_match_cmp64(T2ISelCtx *c, uint32_t b, PirInstId root_iid, bool commit,
                           PirOperand *out_alo, PirOperand *out_blo,
                           PirOperand *out_ahi, PirOperand *out_bhi,
                           MCond *out_cc, bool *out_signed) {
    const PirFunction *fn = c->fn;
    const PirInst *root = &fn->insts.data[root_iid];
    if (commit && (c->inst_fused[root_iid] || c->is_fusion_root[root_iid])) return false;

    /* 1. EQ: AND(CMP_EQ(a0,b0), CMP_EQ(a1,b1)); NE: OR(CMP_NE(a0,b0), CMP_NE(a1,b1)) */
    if ((root->op == PIR_OP_AND || root->op == PIR_OP_OR) &&
        root->operand_count == 2u &&
        root->operands[0].kind == PIR_OPER_VAL && root->operands[1].kind == PIR_OPER_VAL) {
        PirValueId v0 = root->operands[0].u.val;
        PirValueId v1 = root->operands[1].u.val;
        PirInstId i0 = c->val_def_inst[v0];
        PirInstId i1 = c->val_def_inst[v1];
        if (i0 != PIR_INVALID_ID && i1 != PIR_INVALID_ID && i0 != i1 &&
            c->val_def_blk[v0] == b && c->val_def_blk[v1] == b &&
            (!commit || (c->val_uses[v0] == 1u && c->val_uses[v1] == 1u &&
                         !c->inst_fused[i0] && !c->inst_fused[i1] &&
                         !c->is_fusion_root[i0] && !c->is_fusion_root[i1]))) {
            const PirInst *p0 = &fn->insts.data[i0];
            const PirInst *p1 = &fn->insts.data[i1];
            PirOpcode want = (root->op == PIR_OP_AND) ? PIR_OP_CMP_EQ : PIR_OP_CMP_NE;
            if (p0->op == want && p1->op == want &&
                t2_val_width(p0->ty) == 4u && t2_val_width(p1->ty) == 4u) {
                if (commit) {
                    c->inst_fused[root_iid] = 1u;
                    c->inst_fused[i0] = 1u;
                    c->inst_fused[i1] = 1u;
                }
                bool s0 = (p0->operands[0].kind == PIR_OPER_IMM_INT && p0->operands[1].kind != PIR_OPER_IMM_INT);
                bool s1 = (p1->operands[0].kind == PIR_OPER_IMM_INT && p1->operands[1].kind != PIR_OPER_IMM_INT);
                if (out_alo) *out_alo = s0 ? p0->operands[1] : p0->operands[0];
                if (out_blo) *out_blo = s0 ? p0->operands[0] : p0->operands[1];
                if (out_ahi) *out_ahi = s1 ? p1->operands[1] : p1->operands[0];
                if (out_bhi) *out_bhi = s1 ? p1->operands[0] : p1->operands[1];
                if (out_cc)     *out_cc     = (want == PIR_OP_CMP_EQ) ? MCOND_EQ : MCOND_NE;
                if (out_signed) *out_signed = false;
                return true;
            }
        }
    }

    /* 2. Ordering: OR(hc, AND(he, lc)) or SELECT(he, lc, hc) */
    PirInstId hc_iid = PIR_INVALID_ID, he_iid = PIR_INVALID_ID, lc_iid = PIR_INVALID_ID;
    PirInstId and_iid = PIR_INVALID_ID;
    bool matched_shape = false;
    MCond cc = MCOND_EQ;
    bool is_s = false, swap = false;

    if (root->op == PIR_OP_OR && root->operand_count == 2u &&
        root->operands[0].kind == PIR_OPER_VAL && root->operands[1].kind == PIR_OPER_VAL) {
        for (uint32_t side = 0u; side < 2u && !matched_shape; ++side) {
            PirValueId v_hc  = root->operands[side].u.val;
            PirValueId v_and = root->operands[1u - side].u.val;
            PirInstId i_hc   = c->val_def_inst[v_hc];
            PirInstId i_and  = c->val_def_inst[v_and];
            if (i_hc == PIR_INVALID_ID || i_and == PIR_INVALID_ID || i_hc == i_and ||
                c->val_def_blk[v_hc] != b || c->val_def_blk[v_and] != b) continue;
            if (commit && (c->val_uses[v_hc] != 1u || c->val_uses[v_and] != 1u ||
                           c->inst_fused[i_hc] || c->inst_fused[i_and] ||
                           c->is_fusion_root[i_hc] || c->is_fusion_root[i_and])) continue;
            const PirInst *ai = &fn->insts.data[i_and];
            if (ai->op != PIR_OP_AND || ai->operand_count != 2u ||
                ai->operands[0].kind != PIR_OPER_VAL || ai->operands[1].kind != PIR_OPER_VAL) continue;
            for (uint32_t as = 0u; as < 2u && !matched_shape; ++as) {
                PirValueId v_he = ai->operands[as].u.val;
                PirValueId v_lc = ai->operands[1u - as].u.val;
                PirInstId i_he  = c->val_def_inst[v_he];
                PirInstId i_lc  = c->val_def_inst[v_lc];
                if (i_he == PIR_INVALID_ID || i_lc == PIR_INVALID_ID ||
                    i_he == i_lc || i_he == i_hc || i_lc == i_hc ||
                    c->val_def_blk[v_he] != b || c->val_def_blk[v_lc] != b) continue;
                if (commit && (c->val_uses[v_he] != 1u || c->val_uses[v_lc] != 1u ||
                               c->inst_fused[i_he] || c->inst_fused[i_lc] ||
                               c->is_fusion_root[i_he] || c->is_fusion_root[i_lc])) continue;
                const PirInst *hc = &fn->insts.data[i_hc];
                const PirInst *he = &fn->insts.data[i_he];
                const PirInst *lc = &fn->insts.data[i_lc];
                if (he->op != PIR_OP_CMP_EQ || t2_val_width(he->ty) != 4u ||
                    t2_val_width(hc->ty) != 4u || t2_val_width(lc->ty) != 4u) continue;
                bool hi_same = (t2_oper_eq(&hc->operands[0], &he->operands[0]) &&
                                t2_oper_eq(&hc->operands[1], &he->operands[1])) ||
                               (t2_oper_eq(&hc->operands[0], &he->operands[1]) &&
                                t2_oper_eq(&hc->operands[1], &he->operands[0]));
                if (!hi_same) continue;
                if (t2_match_cmp64_order(hc->op, lc->op, &cc, &is_s, &swap)) {
                    hc_iid = i_hc; he_iid = i_he; lc_iid = i_lc; and_iid = i_and;
                    matched_shape = true;
                }
            }
        }
    } else if (root->op == PIR_OP_SELECT && root->operand_count == 3u &&
               root->operands[0].kind == PIR_OPER_VAL &&
               root->operands[1].kind == PIR_OPER_VAL &&
               root->operands[2].kind == PIR_OPER_VAL) {
        PirValueId v_he = root->operands[0].u.val;
        PirInstId i_he  = c->val_def_inst[v_he];
        bool ne_sel = (i_he != PIR_INVALID_ID && fn->insts.data[i_he].op == PIR_OP_CMP_NE);
        PirValueId v_lc = root->operands[ne_sel ? 2u : 1u].u.val;
        PirValueId v_hc = root->operands[ne_sel ? 1u : 2u].u.val;
        PirInstId i_lc  = c->val_def_inst[v_lc];
        PirInstId i_hc  = c->val_def_inst[v_hc];
        if (i_he != PIR_INVALID_ID && i_lc != PIR_INVALID_ID && i_hc != PIR_INVALID_ID &&
            i_he != i_lc && i_he != i_hc && i_lc != i_hc &&
            c->val_def_blk[v_he] == b && c->val_def_blk[v_lc] == b && c->val_def_blk[v_hc] == b &&
            (!commit || (c->val_uses[v_he] == 1u && c->val_uses[v_lc] == 1u && c->val_uses[v_hc] == 1u &&
                         !c->inst_fused[i_he] && !c->inst_fused[i_lc] && !c->inst_fused[i_hc] &&
                         !c->is_fusion_root[i_he] && !c->is_fusion_root[i_lc] && !c->is_fusion_root[i_hc]))) {
            const PirInst *hc = &fn->insts.data[i_hc];
            const PirInst *he = &fn->insts.data[i_he];
            const PirInst *lc = &fn->insts.data[i_lc];
            if ((he->op == PIR_OP_CMP_EQ || he->op == PIR_OP_CMP_NE) && t2_val_width(he->ty) == 4u &&
                t2_val_width(hc->ty) == 4u && t2_val_width(lc->ty) == 4u) {
                bool hi_same = (t2_oper_eq(&hc->operands[0], &he->operands[0]) &&
                                t2_oper_eq(&hc->operands[1], &he->operands[1])) ||
                               (t2_oper_eq(&hc->operands[0], &he->operands[1]) &&
                                t2_oper_eq(&hc->operands[1], &he->operands[0]));
                if (hi_same && t2_match_cmp64_order(hc->op, lc->op, &cc, &is_s, &swap)) {
                    hc_iid = i_hc; he_iid = i_he; lc_iid = i_lc;
                    matched_shape = true;
                }
            }
        }
    }

    if (!matched_shape) return false;
    if (commit) {
        c->inst_fused[root_iid] = 1u;
        if (and_iid != PIR_INVALID_ID) c->inst_fused[and_iid] = 1u;
        c->inst_fused[hc_iid] = 1u;
        c->inst_fused[he_iid] = 1u;
        c->inst_fused[lc_iid] = 1u;
    }
    const PirInst *hc = &fn->insts.data[hc_iid];
    const PirInst *lc = &fn->insts.data[lc_iid];
    /* Signed a <=s imm  <=>  a <s (imm+1) and a >s imm  <=>  a >=s (imm+1): avoids operand swap
     * so cmp/sbcs can use immediate RHS directly without materializing two constants! */
    if (swap && is_s &&
        lc->operands[1].kind == PIR_OPER_IMM_INT && hc->operands[1].kind == PIR_OPER_IMM_INT) {
        uint32_t lv = pir_isel_eval_imm_u32(&lc->operands[1]);
        uint32_t hv = pir_isel_eval_imm_u32(&hc->operands[1]);
        if (lv < 0xFFFFFFFFu && t2_is_mod_imm(lv + 1u) && t2_is_mod_imm(hv)) {
            if (out_alo) *out_alo = lc->operands[0];
            if (out_blo) *out_blo = pir_op_imm_i((uint64_t)(lv + 1u), false, lc->operands[1].type);
            if (out_ahi) *out_ahi = hc->operands[0];
            if (out_bhi) *out_bhi = hc->operands[1];
            if (out_cc)     *out_cc     = pir_asm_invert_cond(cc);
            if (out_signed) *out_signed = true;
            return true;
        }
    }
    if (out_alo) *out_alo = swap ? lc->operands[1] : lc->operands[0];
    if (out_blo) *out_blo = swap ? lc->operands[0] : lc->operands[1];
    if (out_ahi) *out_ahi = swap ? hc->operands[1] : hc->operands[0];
    if (out_bhi) *out_bhi = swap ? hc->operands[0] : hc->operands[1];
    if (out_cc)     *out_cc     = cc;
    if (out_signed) *out_signed = is_s;
    return true;
}

/* Match a 64-bit compare feeding PIR_OP_BR, unwrapping C-frontend boolean wrappers
 * such as cmp_eq/ne(zext(or(...)), 0) and xor(or(...), 1). */
static bool t2_match_cmp64_br(T2ISelCtx *c, uint32_t b, PirInstId cond_iid, bool commit,
                              PirOperand *out_alo, PirOperand *out_blo,
                              PirOperand *out_ahi, PirOperand *out_bhi,
                              MCond *out_cc, bool *out_signed) {
    const PirFunction *fn = c->fn;
    const PirInst *ci = &fn->insts.data[cond_iid];
    bool has_wrap = false;
    bool invert = false;
    PirValueId v_in = PIR_INVALID_ID;

    if ((ci->op == PIR_OP_CMP_EQ || ci->op == PIR_OP_CMP_NE) && ci->operand_count == 2u) {
        if (ci->operands[0].kind == PIR_OPER_VAL && t2_op_is_zero_int(c, &ci->operands[1])) {
            v_in = ci->operands[0].u.val;
            has_wrap = true;
            invert = (ci->op == PIR_OP_CMP_EQ);
        } else if (ci->operands[1].kind == PIR_OPER_VAL && t2_op_is_zero_int(c, &ci->operands[0])) {
            v_in = ci->operands[1].u.val;
            has_wrap = true;
            invert = (ci->op == PIR_OP_CMP_EQ);
        }
    } else if (ci->op == PIR_OP_XOR && ci->operand_count == 2u) {
        if (ci->operands[0].kind == PIR_OPER_VAL && ci->operands[1].kind == PIR_OPER_IMM_INT &&
            pir_isel_eval_imm_u32(&ci->operands[1]) == 1u) {
            v_in = ci->operands[0].u.val;
            has_wrap = true;
            invert = true;
        } else if (ci->operands[1].kind == PIR_OPER_VAL && ci->operands[0].kind == PIR_OPER_IMM_INT &&
                   pir_isel_eval_imm_u32(&ci->operands[0]) == 1u) {
            v_in = ci->operands[1].u.val;
            has_wrap = true;
            invert = true;
        }
    }

    if (has_wrap) {
        PirInstId mid_iid = c->val_def_inst[v_in];
        if (mid_iid != PIR_INVALID_ID && c->val_def_blk[v_in] == b &&
            (!commit || (c->val_uses[v_in] == 1u && !c->inst_fused[mid_iid] && !c->is_fusion_root[mid_iid]))) {
            PirInstId ext_iid = PIR_INVALID_ID;
            PirInstId root_iid = mid_iid;
            const PirInst *mid = &fn->insts.data[mid_iid];
            if ((mid->op == PIR_OP_ZEXT || mid->op == PIR_OP_SEXT) &&
                mid->operand_count == 1u && mid->operands[0].kind == PIR_OPER_VAL) {
                PirValueId vz = mid->operands[0].u.val;
                PirInstId zi = c->val_def_inst[vz];
                if (zi != PIR_INVALID_ID && c->val_def_blk[vz] == b &&
                    (!commit || (c->val_uses[vz] == 1u && !c->inst_fused[zi] && !c->is_fusion_root[zi]))) {
                    ext_iid = mid_iid;
                    root_iid = zi;
                } else {
                    root_iid = PIR_INVALID_ID;
                }
            }
            if (root_iid != PIR_INVALID_ID &&
                t2_match_cmp64(c, b, root_iid, commit, out_alo, out_blo, out_ahi, out_bhi, out_cc, out_signed)) {
                if (commit) {
                    c->inst_fused[cond_iid] = 1u;
                    if (ext_iid != PIR_INVALID_ID) c->inst_fused[ext_iid] = 1u;
                }
                if (invert && out_cc) *out_cc = pir_asm_invert_cond(*out_cc);
                return true;
            }
        }
        return false;
    }

    return t2_match_cmp64(c, b, cond_iid, commit, out_alo, out_blo, out_ahi, out_bhi, out_cc, out_signed);
}

static bool t2_inst_uses_val(const PirInst *ins, PirValueId v) {
    for (uint32_t k = 0u; k < ins->operand_count; ++k) {
        if (ins->operands[k].kind == PIR_OPER_VAL && ins->operands[k].u.val == v) return true;
    }
    uint32_t nt = (ins->op == PIR_OP_BR) ? 2u
                : (ins->op == PIR_OP_JMP || ins->op == PIR_OP_SWITCH) ? 1u : 0u;
    for (uint32_t t = 0u; t < nt; ++t) {
        for (uint32_t a = 0u; a < ins->targets[t].arg_count; ++a) {
            if (ins->targets[t].args[a].kind == PIR_OPER_VAL && ins->targets[t].args[a].u.val == v) {
                return true;
            }
        }
    }
    return false;
}

static bool t2_and_bit1_prefers_tst(const T2ISelCtx *c, uint32_t blk_id, uint32_t inst_pos,
                                    PirValueId av) {
    if (c->target->arch != PIR_ARCH_THUMB2 || av == PIR_INVALID_ID || c->val_uses[av] != 1u) {
        return false;
    }
    const PirBlock *blk = &c->fn->blocks.data[blk_id];
    for (uint32_t p = inst_pos + 1u; p < blk->insts.len; ++p) {
        PirInstId uiid = blk->insts.data[p];
        const PirInst *u = &c->fn->insts.data[uiid];
        if (!t2_inst_uses_val(u, av)) continue;
        if ((u->op != PIR_OP_CMP_EQ && u->op != PIR_OP_CMP_NE) ||
            !t2_op_is_zero_int(c, &u->operands[1]) ||
            u->operands[0].kind != PIR_OPER_VAL || u->operands[0].u.val != av) {
            return false;
        }
        PirValueId cv = u->results[0];
        if (cv == PIR_INVALID_ID || c->val_uses[cv] != 1u) return false;
        for (uint32_t q = p + 1u; q < blk->insts.len; ++q) {
            const PirInst *cu = &c->fn->insts.data[blk->insts.data[q]];
            if (!t2_inst_uses_val(cu, cv)) continue;
            if (cu->op == PIR_OP_BR && cu->operands[0].kind == PIR_OPER_VAL &&
                cu->operands[0].u.val == cv) {
                return true;
            }
            if (cu->op == PIR_OP_SELECT && !pir_isel_is_fp_type(cu->ty) &&
                cu->operands[0].kind == PIR_OPER_VAL && cu->operands[0].u.val == cv) {
                return t2_match_tst_cmp_select(c, blk_id, cu, u, true,
                                               NULL, NULL, NULL, NULL, NULL, NULL);
            }
            return false;
        }
        return false;
    }
    return false;
}

static bool t2_only_uses_low_bits(const T2ISelCtx *c, uint32_t cur_blk,
                                  PirValueId vid, uint8_t w, unsigned depth) {
    if (depth == 0u || w == 0u || w >= 4u || cur_blk >= c->fn->blocks.len) return false;
    uint32_t total_uses = c->val_uses ? c->val_uses[vid] : 0u;
    if (total_uses == 0u) return false;
    uint32_t mask_lim = (w == 1u) ? 0xFFu : 0xFFFFu;

    const PirBlock *blk = &c->fn->blocks.data[cur_blk];
    uint32_t seen_uses = 0u;
    for (uint32_t j = 0u; j < blk->insts.len; ++j) {
        const PirInst *in = &c->fn->insts.data[blk->insts.data[j]];
        bool uses_here = false;
        uint32_t use_op_mask = 0u;
        for (uint32_t k = 0u; k < in->operand_count; ++k) {
            if (in->operands[k].kind == PIR_OPER_VAL && in->operands[k].u.val == vid) {
                uses_here = true;
                use_op_mask |= (1u << k);
                ++seen_uses;
            }
        }
        uint32_t nt = (in->op == PIR_OP_BR) ? 2u
                    : (in->op == PIR_OP_JMP || in->op == PIR_OP_SWITCH) ? 1u : 0u;
        for (uint32_t t = 0u; t < nt; ++t) {
            for (uint32_t a = 0u; a < in->targets[t].arg_count; ++a) {
                if (in->targets[t].args[a].kind == PIR_OPER_VAL &&
                    in->targets[t].args[a].u.val == vid) {
                    return false;
                }
            }
        }
        if (!uses_here) continue;

        switch ((unsigned)in->op) {
            case PIR_OP_TRUNC:
                if (t2_val_width(in->ty) <= w) break;
                return false;
            case PIR_OP_STORE:
                if (use_op_mask == 1u && t2_val_width(in->ty) <= w) break;
                return false;
            case PIR_OP_AND: {
                uint32_t av = 0u;
                if ((t2_try_eval_const_u32(c, &in->operands[1], &av) && (av & ~mask_lim) == 0u) ||
                    (t2_try_eval_const_u32(c, &in->operands[0], &av) && (av & ~mask_lim) == 0u)) {
                    break;
                }
                if (in->results[0] != PIR_INVALID_ID &&
                    t2_only_uses_low_bits(c, cur_blk, in->results[0], w, depth - 1u)) {
                    break;
                }
                return false;
            }
            case PIR_OP_ADD:
            case PIR_OP_SUB:
            case PIR_OP_MUL:
                if (in->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) return false;
                if (in->results[0] != PIR_INVALID_ID &&
                    t2_only_uses_low_bits(c, cur_blk, in->results[0], w, depth - 1u)) {
                    break;
                }
                return false;
            case PIR_OP_OR:
            case PIR_OP_XOR:
                if (in->results[0] != PIR_INVALID_ID &&
                    t2_only_uses_low_bits(c, cur_blk, in->results[0], w, depth - 1u)) {
                    break;
                }
                return false;
            case PIR_OP_SHL:
                if ((in->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) || use_op_mask != 1u) return false;
                if (in->results[0] != PIR_INVALID_ID &&
                    t2_only_uses_low_bits(c, cur_blk, in->results[0], w, depth - 1u)) {
                    break;
                }
                return false;
            case PIR_OP_SELECT:
                if ((use_op_mask & 1u) != 0u) return false;
                if (in->results[0] != PIR_INVALID_ID &&
                    t2_only_uses_low_bits(c, cur_blk, in->results[0], w, depth - 1u)) {
                    break;
                }
                return false;
            default:
                return false;
        }
    }
    return seen_uses == total_uses;
}

static bool t2_lsr_op_is_val(const PirOperand *op, PirValueId v) {
    return op->kind == PIR_OPER_VAL && op->u.val == v;
}

static bool t2_lsr_eval_const_u32(const T2ISelCtx *c, const PirOperand *op, uint32_t *out) {
    if (op->kind == PIR_OPER_IMM_INT) {
        *out = pir_isel_eval_imm_u32(op);
        return true;
    }
    if (op->kind == PIR_OPER_VAL && c->val_def_inst) {
        PirInstId di = c->val_def_inst[op->u.val];
        if (di != PIR_INVALID_ID && c->fn->insts.data[di].op == PIR_OP_CONST &&
            c->fn->insts.data[di].operands[0].kind == PIR_OPER_IMM_INT) {
            *out = pir_isel_eval_imm_u32(&c->fn->insts.data[di].operands[0]);
            return true;
        }
    }
    return false;
}

/* ARM32 & Thumb-1 only: canonical single-block counted-loop LSR + countdown analysis. */
static void t2_analyze_lsr_loops(T2ISelCtx *c) {
    if (c->target->arch != PIR_ARCH_ARM32 && c->target->arch != PIR_ARCH_THUMB1) return;
    const PirFunction *fn = c->fn;
    uint32_t nb = fn->blocks.len;
    if (nb == 0u) return;
    uint32_t max_pivs = (c->target->arch == PIR_ARCH_THUMB1) ? 2u : 3u;

    uint32_t *pred_cnt = (uint32_t *)calloc((size_t)nb + 1u, sizeof(uint32_t));
    uint32_t *pred_one = (uint32_t *)malloc(((size_t)nb + 1u) * sizeof(uint32_t));
    uint8_t  *blk_used = (uint8_t *)calloc((size_t)nb + 1u, sizeof(uint8_t));
    if (!pred_cnt || !pred_one || !blk_used) abort();
    for (uint32_t b = 0u; b < nb; ++b) pred_one[b] = PIR_INVALID_ID;

    for (uint32_t b = 0u; b < nb; ++b) {
        const PirBlock *pb = &fn->blocks.data[b];
        if (pb->insts.len == 0u) continue;
        const PirInst *term = &fn->insts.data[pb->insts.data[pb->insts.len - 1u]];
        uint32_t nt = (term->op == PIR_OP_BR) ? 2u
                    : (term->op == PIR_OP_JMP || term->op == PIR_OP_SWITCH) ? 1u : 0u;
        for (uint32_t t = 0u; t < nt; ++t) {
            uint32_t dst = term->targets[t].target;
            if (dst < nb) { pred_cnt[dst]++; pred_one[dst] = b; }
        }
        if (term->op == PIR_OP_SWITCH) {
            for (uint32_t k = 0u; k < term->switch_case_count; ++k) {
                uint32_t dst = term->switch_cases[k].target.target;
                if (dst < nb) { pred_cnt[dst]++; pred_one[dst] = b; }
            }
        }
    }

    for (uint32_t L = 0u; L < nb && c->n_lsr_loops < 8u; ++L) {
        if (blk_used[L] || pred_cnt[L] != 2u) continue;
        const PirBlock *lblk = &fn->blocks.data[L];
        if (lblk->params.len == 0u || lblk->insts.len < 2u) continue;
        uint32_t br_ii = lblk->insts.data[lblk->insts.len - 1u];
        const PirInst *br = &fn->insts.data[br_ii];
        if (br->op != PIR_OP_BR || br->operands[0].kind != PIR_OPER_VAL) continue;

        bool has_forbidden = false;
        for (uint32_t j = 0u; j < lblk->insts.len; ++j) {
            const PirInst *in = &fn->insts.data[lblk->insts.data[j]];
            switch ((unsigned)in->op) {
                case PIR_OP_CALL: case PIR_OP_CALL_INDIRECT: case PIR_OP_SWITCH:
                case PIR_OP_MEMCPY: case PIR_OP_MEMMOVE: case PIR_OP_MEMSET:
                case PIR_OP_STACKSAVE: case PIR_OP_STACKRESTORE: case PIR_OP_ALLOCA_DYN:
                case PIR_OP_DIV_S: case PIR_OP_DIV_U: case PIR_OP_REM_S: case PIR_OP_REM_U:
                case PIR_OP_ATOMIC_LOAD: case PIR_OP_ATOMIC_STORE:
                case PIR_OP_ATOMIC_RMW: case PIR_OP_ATOMIC_CMPXCHG:
                case PIR_OP_TRAP: case PIR_OP_UNREACHABLE:
                    has_forbidden = true;
                    break;
                default:
                    break;
            }
            if (has_forbidden) break;
        }
        if (has_forbidden) continue;

        uint32_t back_tidx = UINT32_MAX;
        uint32_t back_blk  = PIR_INVALID_ID;
        const PirBranchTarget *back_bt = NULL;
        for (uint32_t t = 0u; t < 2u; ++t) {
            uint32_t tgt = br->targets[t].target;
            if (tgt == L) {
                back_tidx = t;
                back_blk  = L;
                back_bt   = &br->targets[t];
                break;
            }
            if (tgt < nb && pred_cnt[tgt] == 1u && !blk_used[tgt]) {
                const PirBlock *tb = &fn->blocks.data[tgt];
                if (tb->params.len == 0u && tb->insts.len == 1u) {
                    const PirInst *tj = &fn->insts.data[tb->insts.data[0]];
                    if (tj->op == PIR_OP_JMP && tj->targets[0].target == L) {
                        back_tidx = t;
                        back_blk  = tgt;
                        back_bt   = &tj->targets[0];
                        break;
                    }
                }
            }
        }
        if (back_tidx == UINT32_MAX || !back_bt) continue;
        uint32_t exit_blk = br->targets[1u - back_tidx].target;

        uint32_t pre_blk = PIR_INVALID_ID;
        const PirBranchTarget *pre_bt = NULL;
        for (uint32_t b = 0u; b < nb; ++b) {
            if (b == back_blk) continue;
            const PirBlock *pb = &fn->blocks.data[b];
            if (pb->insts.len == 0u) continue;
            const PirInst *term = &fn->insts.data[pb->insts.data[pb->insts.len - 1u]];
            if (term->op == PIR_OP_JMP && term->targets[0].target == L) {
                if (pre_blk != PIR_INVALID_ID) { pre_blk = PIR_INVALID_ID; break; }
                pre_blk = b;
                pre_bt  = &term->targets[0];
            }
        }
        if (pre_blk == PIR_INVALID_ID || !pre_bt || pre_blk == L || blk_used[pre_blk]) continue;

        PirValueId cmp_val = br->operands[0].u.val;
        PirInstId cmp_ii = c->val_def_inst[cmp_val];
        if (cmp_ii == PIR_INVALID_ID || c->val_def_blk[cmp_val] != L ||
            c->val_uses[cmp_val] != 1u) continue;
        const PirInst *cmp = &fn->insts.data[cmp_ii];
        if (cmp->op < PIR_OP_CMP_EQ || cmp->op > PIR_OP_CMP_GE_U) continue;

        bool matched = false;
        for (uint32_t pi = 0u; pi < lblk->params.len && !matched; ++pi) {
            PirValueId iv_val = lblk->params.data[pi];
            PirType iv_ty = fn->values.data[iv_val].type;
            if (iv_ty.kind != PIR_TYPE_SCALAR || iv_ty.u.scalar != PIR_SCALAR_I32) continue;
            if (pi >= pre_bt->arg_count || pi >= back_bt->arg_count) continue;

            uint32_t init_v = 1u;
            if (!t2_lsr_eval_const_u32(c, &pre_bt->args[pi], &init_v) || init_v != 0u) continue;
            if (back_bt->args[pi].kind != PIR_OPER_VAL) continue;

            PirValueId iv_next = back_bt->args[pi].u.val;
            PirInstId iv_next_ii = c->val_def_inst[iv_next];
            if (iv_next_ii == PIR_INVALID_ID || c->val_def_blk[iv_next] != L ||
                c->val_uses[iv_next] != 2u) continue;

            PirInstId add_ii = PIR_INVALID_ID, tr_ii = PIR_INVALID_ID, zx_ii = PIR_INVALID_ID;
            uint32_t wrap_max = 0x7FFFFFFFu;
            const PirInst *ni = &fn->insts.data[iv_next_ii];
            if (ni->op == PIR_OP_ADD && !(ni->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U))) {
                uint32_t step = 0u;
                if ((t2_lsr_op_is_val(&ni->operands[0], iv_val) &&
                     t2_lsr_eval_const_u32(c, &ni->operands[1], &step) && step == 1u) ||
                    (t2_lsr_op_is_val(&ni->operands[1], iv_val) &&
                     t2_lsr_eval_const_u32(c, &ni->operands[0], &step) && step == 1u)) {
                    add_ii = iv_next_ii;
                }
            } else if (ni->op == PIR_OP_ZEXT && ni->operands[0].kind == PIR_OPER_VAL) {
                PirValueId tv = ni->operands[0].u.val;
                PirInstId ti = c->val_def_inst[tv];
                if (ti != PIR_INVALID_ID && c->val_def_blk[tv] == L && c->val_uses[tv] == 1u) {
                    const PirInst *tr = &fn->insts.data[ti];
                    if (tr->op == PIR_OP_TRUNC && tr->ty.kind == PIR_TYPE_SCALAR &&
                        (tr->ty.u.scalar == PIR_SCALAR_I16 || tr->ty.u.scalar == PIR_SCALAR_I8) &&
                        tr->operands[0].kind == PIR_OPER_VAL) {
                        PirValueId av = tr->operands[0].u.val;
                        PirInstId ai = c->val_def_inst[av];
                        if (ai != PIR_INVALID_ID && c->val_def_blk[av] == L && c->val_uses[av] == 1u) {
                            const PirInst *ad = &fn->insts.data[ai];
                            uint32_t step = 0u;
                            if (ad->op == PIR_OP_ADD && !(ad->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) &&
                                ((t2_lsr_op_is_val(&ad->operands[0], iv_val) &&
                                  t2_lsr_eval_const_u32(c, &ad->operands[1], &step) && step == 1u) ||
                                 (t2_lsr_op_is_val(&ad->operands[1], iv_val) &&
                                  t2_lsr_eval_const_u32(c, &ad->operands[0], &step) && step == 1u))) {
                                add_ii = ai;
                                tr_ii  = ti;
                                zx_ii  = iv_next_ii;
                                wrap_max = (tr->ty.u.scalar == PIR_SCALAR_I8) ? 255u : 65535u;
                            }
                        }
                    }
                }
            }
            if (add_ii == PIR_INVALID_ID) continue;

            bool iv_on_lhs = t2_lsr_op_is_val(&cmp->operands[0], iv_next);
            bool iv_on_rhs = !iv_on_lhs && t2_lsr_op_is_val(&cmp->operands[1], iv_next);
            if (!iv_on_lhs && !iv_on_rhs) continue;
            const PirOperand *lim_op = iv_on_lhs ? &cmp->operands[1] : &cmp->operands[0];

            bool back_on_true = (back_tidx == 0u);
            bool cmp_ok = false;
            if (iv_on_lhs) {
                if (back_on_true) {
                    cmp_ok = (cmp->op == PIR_OP_CMP_LT_S || cmp->op == PIR_OP_CMP_LT_U ||
                              cmp->op == PIR_OP_CMP_NE);
                } else {
                    cmp_ok = (cmp->op == PIR_OP_CMP_GE_S || cmp->op == PIR_OP_CMP_GE_U ||
                              cmp->op == PIR_OP_CMP_EQ);
                }
            } else {
                if (back_on_true) {
                    cmp_ok = (cmp->op == PIR_OP_CMP_GT_S || cmp->op == PIR_OP_CMP_GT_U ||
                              cmp->op == PIR_OP_CMP_NE);
                } else {
                    cmp_ok = (cmp->op == PIR_OP_CMP_LE_S || cmp->op == PIR_OP_CMP_LE_U ||
                              cmp->op == PIR_OP_CMP_EQ);
                }
            }
            if (!cmp_ok) continue;

            bool limit_is_imm = false;
            uint32_t limit_imm = 0u;
            if (t2_lsr_eval_const_u32(c, lim_op, &limit_imm)) {
                if (limit_imm < 1u || limit_imm > wrap_max) continue;
                limit_is_imm = true;
            } else if (lim_op->kind == PIR_OPER_VAL) {
                PirValueId lim_v = lim_op->u.val;
                if (fn->values.data[lim_v].def_block == L) continue;
                PirInstId lim_di = c->val_def_inst[lim_v];
                if (lim_di == PIR_INVALID_ID) continue;
                const PirInst *lim_in = &fn->insts.data[lim_di];
                uint32_t lim_hi = 0xFFFFFFFFu;
                if (lim_in->op == PIR_OP_ZEXT) {
                    uint8_t sw = t2_val_width(lim_in->operands[0].type);
                    if (sw == 1u) lim_hi = 255u;
                    else if (sw == 2u) lim_hi = 65535u;
                } else if (lim_in->op == PIR_OP_AND && lim_in->operands[1].kind == PIR_OPER_IMM_INT) {
                    lim_hi = pir_isel_eval_imm_u32(&lim_in->operands[1]);
                }
                if (lim_hi > wrap_max) continue;
                if (pred_cnt[pre_blk] != 1u || pred_one[pre_blk] == PIR_INVALID_ID) continue;
                uint32_t gb = pred_one[pre_blk];
                const PirBlock *gblk = &fn->blocks.data[gb];
                if (gblk->insts.len == 0u) continue;
                const PirInst *gbr = &fn->insts.data[gblk->insts.data[gblk->insts.len - 1u]];
                if (gbr->op != PIR_OP_BR || gbr->operands[0].kind != PIR_OPER_VAL) continue;
                PirInstId gci = c->val_def_inst[gbr->operands[0].u.val];
                if (gci == PIR_INVALID_ID) continue;
                const PirInst *gc = &fn->insts.data[gci];
                uint32_t zc = 1u;
                bool guard_ok = false;
                if (t2_lsr_op_is_val(&gc->operands[0], lim_v) &&
                    t2_lsr_eval_const_u32(c, &gc->operands[1], &zc) && zc == 0u) {
                    if (gc->op == PIR_OP_CMP_EQ && gbr->targets[1].target == pre_blk) guard_ok = true;
                    if ((gc->op == PIR_OP_CMP_NE || gc->op == PIR_OP_CMP_GT_S ||
                         gc->op == PIR_OP_CMP_GT_U) && gbr->targets[0].target == pre_blk) guard_ok = true;
                    if (gc->op == PIR_OP_CMP_LE_S && gbr->targets[1].target == pre_blk) guard_ok = true;
                }
                if (!guard_ok) continue;
            } else {
                continue;
            }

            uint32_t n_pivs = 0u;
            PirValueId piv_ptr_val[3];
            uint32_t   piv_ptr_inst[3];
            PirOperand piv_base_op[3];
            bool       piv_is_const[3];
            int32_t    piv_cstep[3];
            PirOperand piv_str_op[3];
            uint8_t    piv_str_sh[3];
            uint32_t   piv_mem_inst[3];
            uint32_t   fuse_list[24];
            uint32_t   n_fuse = 0u;
            uint32_t   iv_seen = 0u;
            bool       all_ok = true;

            for (uint32_t j = 0u; j < lblk->insts.len && all_ok; ++j) {
                uint32_t ii = lblk->insts.data[j];
                const PirInst *in = &fn->insts.data[ii];
                bool uses_iv = false;
                for (uint32_t k = 0u; k < in->operand_count; ++k) {
                    if (t2_lsr_op_is_val(&in->operands[k], iv_val)) { uses_iv = true; ++iv_seen; }
                }
                if (!uses_iv || ii == add_ii) continue;

                if (in->op == PIR_OP_PTR_ADD && t2_lsr_op_is_val(&in->operands[1], iv_val) &&
                    in->operands[0].kind == PIR_OPER_VAL &&
                    fn->values.data[in->operands[0].u.val].def_block != L &&
                    n_pivs < max_pivs) {
                    piv_ptr_val[n_pivs]  = in->results[0];
                    piv_ptr_inst[n_pivs] = ii;
                    piv_base_op[n_pivs]  = in->operands[0];
                    piv_is_const[n_pivs] = true;
                    piv_cstep[n_pivs]    = 1;
                    piv_str_sh[n_pivs]   = 0u;
                    piv_mem_inst[n_pivs] = PIR_INVALID_ID;
                    ++n_pivs;
                    if (n_fuse < 24u) fuse_list[n_fuse++] = ii;
                } else if (in->op == PIR_OP_SHL && !(in->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) &&
                           t2_lsr_op_is_val(&in->operands[0], iv_val) &&
                           in->operands[1].kind == PIR_OPER_IMM_INT) {
                    uint32_t sh = pir_isel_eval_imm_u32(&in->operands[1]);
                    if (sh < 1u || sh > 3u) { all_ok = false; break; }
                    PirValueId sh_v = in->results[0];
                    uint32_t sh_seen = 0u;
                    for (uint32_t j2 = 0u; j2 < lblk->insts.len && all_ok; ++j2) {
                        uint32_t ii2 = lblk->insts.data[j2];
                        const PirInst *in2 = &fn->insts.data[ii2];
                        for (uint32_t k2 = 0u; k2 < in2->operand_count; ++k2) {
                            if (!t2_lsr_op_is_val(&in2->operands[k2], sh_v)) continue;
                            ++sh_seen;
                            if (in2->op == PIR_OP_PTR_ADD && k2 == 1u &&
                                in2->operands[0].kind == PIR_OPER_VAL &&
                                fn->values.data[in2->operands[0].u.val].def_block != L &&
                                n_pivs < max_pivs) {
                                piv_ptr_val[n_pivs]  = in2->results[0];
                                piv_ptr_inst[n_pivs] = ii2;
                                piv_base_op[n_pivs]  = in2->operands[0];
                                piv_is_const[n_pivs] = true;
                                piv_cstep[n_pivs]    = (int32_t)(1u << sh);
                                piv_str_sh[n_pivs]   = 0u;
                                piv_mem_inst[n_pivs] = PIR_INVALID_ID;
                                ++n_pivs;
                                if (n_fuse < 24u) fuse_list[n_fuse++] = ii2;
                            } else {
                                all_ok = false;
                            }
                        }
                    }
                    if (sh_seen != c->val_uses[sh_v]) all_ok = false;
                    if (n_fuse < 24u) fuse_list[n_fuse++] = ii;
                } else if (in->op == PIR_OP_MUL && !(in->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U))) {
                    const PirOperand *str_op = t2_lsr_op_is_val(&in->operands[0], iv_val)
                                               ? &in->operands[1] : &in->operands[0];
                    if (str_op->kind == PIR_OPER_VAL && fn->values.data[str_op->u.val].def_block == L) {
                        all_ok = false; break;
                    }
                    PirValueId mul_v = in->results[0];
                    uint32_t mul_seen = 0u;
                    for (uint32_t j2 = 0u; j2 < lblk->insts.len && all_ok; ++j2) {
                        uint32_t ii2 = lblk->insts.data[j2];
                        const PirInst *in2 = &fn->insts.data[ii2];
                        for (uint32_t k2 = 0u; k2 < in2->operand_count; ++k2) {
                            if (!t2_lsr_op_is_val(&in2->operands[k2], mul_v)) continue;
                            ++mul_seen;
                            if (in2->op == PIR_OP_PTR_ADD && k2 == 1u &&
                                in2->operands[0].kind == PIR_OPER_VAL &&
                                fn->values.data[in2->operands[0].u.val].def_block != L &&
                                n_pivs < max_pivs) {
                                piv_ptr_val[n_pivs]  = in2->results[0];
                                piv_ptr_inst[n_pivs] = ii2;
                                piv_base_op[n_pivs]  = in2->operands[0];
                                piv_is_const[n_pivs] = false;
                                piv_cstep[n_pivs]    = 0;
                                piv_str_op[n_pivs]   = *str_op;
                                piv_str_sh[n_pivs]   = 0u;
                                piv_mem_inst[n_pivs] = PIR_INVALID_ID;
                                ++n_pivs;
                                if (n_fuse < 24u) fuse_list[n_fuse++] = ii2;
                            } else if (in2->op == PIR_OP_SHL &&
                                       !(in2->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) &&
                                       k2 == 0u && in2->operands[1].kind == PIR_OPER_IMM_INT) {
                                uint32_t sh = pir_isel_eval_imm_u32(&in2->operands[1]);
                                if (sh < 1u || sh > 3u) { all_ok = false; break; }
                                PirValueId sh_v = in2->results[0];
                                uint32_t sh_seen = 0u;
                                for (uint32_t j3 = 0u; j3 < lblk->insts.len && all_ok; ++j3) {
                                    uint32_t ii3 = lblk->insts.data[j3];
                                    const PirInst *in3 = &fn->insts.data[ii3];
                                    for (uint32_t k3 = 0u; k3 < in3->operand_count; ++k3) {
                                        if (!t2_lsr_op_is_val(&in3->operands[k3], sh_v)) continue;
                                        ++sh_seen;
                                        if (in3->op == PIR_OP_PTR_ADD && k3 == 1u &&
                                            in3->operands[0].kind == PIR_OPER_VAL &&
                                            fn->values.data[in3->operands[0].u.val].def_block != L &&
                                            n_pivs < max_pivs) {
                                            piv_ptr_val[n_pivs]  = in3->results[0];
                                            piv_ptr_inst[n_pivs] = ii3;
                                            piv_base_op[n_pivs]  = in3->operands[0];
                                            piv_is_const[n_pivs] = false;
                                            piv_cstep[n_pivs]    = 0;
                                            piv_str_op[n_pivs]   = *str_op;
                                            piv_str_sh[n_pivs]   = (uint8_t)sh;
                                            piv_mem_inst[n_pivs] = PIR_INVALID_ID;
                                            ++n_pivs;
                                            if (n_fuse < 24u) fuse_list[n_fuse++] = ii3;
                                        } else {
                                            all_ok = false;
                                        }
                                    }
                                }
                                if (sh_seen != c->val_uses[sh_v]) all_ok = false;
                                if (n_fuse < 24u) fuse_list[n_fuse++] = ii2;
                            } else {
                                all_ok = false;
                            }
                        }
                    }
                    if (mul_seen != c->val_uses[mul_v]) all_ok = false;
                    if (n_fuse < 24u) fuse_list[n_fuse++] = ii;
                } else {
                    all_ok = false;
                }
            }
            if (!all_ok || iv_seen != c->val_uses[iv_val]) continue;

            for (uint32_t k = 0u; k < n_pivs && all_ok; ++k) {
                uint32_t seen = 0u;
                uint32_t single_mem = PIR_INVALID_ID;
                for (uint32_t j = 0u; j < lblk->insts.len; ++j) {
                    uint32_t ii = lblk->insts.data[j];
                    const PirInst *in = &fn->insts.data[ii];
                    for (uint32_t oi = 0u; oi < in->operand_count; ++oi) {
                        if (t2_lsr_op_is_val(&in->operands[oi], piv_ptr_val[k])) {
                            ++seen;
                            if ((in->op == PIR_OP_LOAD && oi == 0u) ||
                                (in->op == PIR_OP_STORE && oi == 1u)) {
                                single_mem = ii;
                            } else {
                                single_mem = PIR_INVALID_ID;
                            }
                        }
                    }
                }
                if (seen == 0u || seen != c->val_uses[piv_ptr_val[k]]) {
                    all_ok = false;
                    break;
                }
                if (seen == 1u && single_mem != PIR_INVALID_ID) {
                    const PirInst *mi = &fn->insts.data[single_mem];
                    uint8_t mw = t2_val_width(mi->ty);
                    bool t1_unal = (c->target->arch == PIR_ARCH_THUMB1 &&
                                    mi->align > 0u && mi->align < mw && mw > 1u);
                    if (!pir_isel_is_fp_type(mi->ty) && !t1_unal) {
                        piv_mem_inst[k] = single_mem;
                    }
                }
            }
            if (!all_ok) continue;

            uint32_t li = c->n_lsr_loops++;
            memset(&c->lsr_loops[li], 0, sizeof(c->lsr_loops[li]));
            c->lsr_loops[li].loop_blk        = L;
            c->lsr_loops[li].pre_blk         = pre_blk;
            c->lsr_loops[li].back_blk        = back_blk;
            c->lsr_loops[li].exit_blk        = exit_blk;
            c->lsr_loops[li].iv_pi           = pi;
            c->lsr_loops[li].back_target_idx = back_tidx;
            c->lsr_loops[li].limit_is_imm    = limit_is_imm;
            c->lsr_loops[li].limit_imm       = limit_imm;
            c->lsr_loops[li].limit_op        = *lim_op;
            c->lsr_loops[li].cnt_vreg        = new_gp(c);
            c->lsr_loops[li].n_pivs          = n_pivs;
            for (uint32_t k = 0u; k < n_pivs; ++k) {
                c->lsr_loops[li].pivs[k].ptr_val       = piv_ptr_val[k];
                c->lsr_loops[li].pivs[k].ptr_inst      = piv_ptr_inst[k];
                c->lsr_loops[li].pivs[k].base_op       = piv_base_op[k];
                c->lsr_loops[li].pivs[k].is_const_step = piv_is_const[k];
                c->lsr_loops[li].pivs[k].const_step    = piv_cstep[k];
                c->lsr_loops[li].pivs[k].stride_op     = piv_str_op[k];
                c->lsr_loops[li].pivs[k].stride_sh     = piv_str_sh[k];
                c->lsr_loops[li].pivs[k].mem_inst      = piv_mem_inst[k];
                c->lsr_loops[li].pivs[k].piv_vreg      = new_gp(c);
                c->val_vreg[piv_ptr_val[k]] = c->lsr_loops[li].pivs[k].piv_vreg;
                if (!piv_is_const[k]) {
                    c->lsr_loops[li].pivs[k].stride_vreg = new_gp(c);
                }
            }
            /* Use distinct marker 2u for LSR-fused ops so PIR_OP_LOAD/STORE do not mistake
             * multi-use pointer IV ptr_add ops for base+index folding (which uses marker 1u). */
            c->inst_fused[add_ii] = 2u;
            if (tr_ii != PIR_INVALID_ID) c->inst_fused[tr_ii] = 2u;
            if (zx_ii != PIR_INVALID_ID) c->inst_fused[zx_ii] = 2u;
            c->inst_fused[cmp_ii] = 2u;
            for (uint32_t f = 0u; f < n_fuse; ++f) {
                c->inst_fused[fuse_list[f]] = 2u;
            }
            blk_used[L]        = 1u;
            blk_used[pre_blk]  = 1u;
            blk_used[back_blk] = 1u;
            matched = true;
        }
    }

    free(pred_cnt);
    free(pred_one);
    free(blk_used);
}

static void t2_analyze_fusion(T2ISelCtx *c) {
    const PirFunction *fn = c->fn;
    uint32_t nv = fn->values.len;
    uint32_t ni = fn->insts.len;
    uint32_t nb = fn->blocks.len;
    bool is_t2 = (c->target->arch == PIR_ARCH_THUMB2);
    bool is_t2_or_arm32 = is_t2 || (c->target->arch == PIR_ARCH_ARM32);

    c->val_def_inst    = (PirInstId *)malloc(((size_t)nv + 1u) * sizeof(PirInstId));
    c->val_def_blk     = (uint32_t *)malloc(((size_t)nv + 1u) * sizeof(uint32_t));
    c->val_uses        = (uint32_t *)calloc((size_t)nv + 1u, sizeof(uint32_t));
    c->inst_fused      = (uint8_t *)calloc((size_t)ni + 1u, sizeof(uint8_t));
    c->is_fusion_root  = (uint8_t *)calloc((size_t)ni + 1u, sizeof(uint8_t));
    c->load_signed_ext = (uint8_t *)calloc((size_t)ni + 1u, sizeof(uint8_t));
    c->rot_or_amt      = (uint8_t *)calloc((size_t)ni + 1u, sizeof(uint8_t));
    c->alu_sh_op       = (uint8_t *)calloc((size_t)ni + 1u, sizeof(uint8_t));
    c->alu_sh_amt      = (uint8_t *)calloc((size_t)ni + 1u, sizeof(uint8_t));
    c->alu_sh_side     = (uint8_t *)calloc((size_t)ni + 1u, sizeof(uint8_t));
    c->i64_kind        = (uint8_t *)calloc((size_t)ni + 1u, sizeof(uint8_t));
    c->i64_lo_inst     = (PirInstId *)malloc(((size_t)ni + 1u) * sizeof(PirInstId));
    c->i64_h0_inst     = (PirInstId *)malloc(((size_t)ni + 1u) * sizeof(PirInstId));
    uint32_t *ptr_folded  = (uint32_t *)calloc((size_t)ni + 1u, sizeof(uint32_t));
    uint8_t  *val_is_base = (uint8_t *)calloc((size_t)nv + 1u, sizeof(uint8_t));
    uint32_t *shl_folded  = (uint32_t *)calloc((size_t)ni + 1u, sizeof(uint32_t));
    uint32_t *cmp_sel_cnt = (uint32_t *)calloc((size_t)ni + 1u, sizeof(uint32_t));
    if (!c->val_def_inst || !c->val_def_blk || !c->val_uses ||
        !c->inst_fused || !c->is_fusion_root || !c->load_signed_ext ||
        !c->rot_or_amt || !c->alu_sh_op || !c->alu_sh_amt || !c->alu_sh_side ||
        !c->i64_kind || !c->i64_lo_inst || !c->i64_h0_inst ||
        !ptr_folded || !val_is_base || !shl_folded || !cmp_sel_cnt) abort();
    for (uint32_t i = 0u; i <= ni; ++i) {
        c->i64_lo_inst[i] = PIR_INVALID_ID;
        c->i64_h0_inst[i] = PIR_INVALID_ID;
    }

    for (uint32_t v = 0u; v <= nv; ++v) {
        c->val_def_inst[v] = PIR_INVALID_ID;
        c->val_def_blk[v]  = UINT32_MAX;
    }

    for (uint32_t b = 0u; b < nb; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            const PirInst *inst = &fn->insts.data[iid];
            uint32_t rc = pir_inst_result_count(inst);
            for (uint32_t r = 0u; r < rc; ++r) {
                PirValueId rv = pir_inst_result(inst, r);
                if (rv != PIR_INVALID_ID && rv < nv) {
                    c->val_def_inst[rv] = iid;
                    c->val_def_blk[rv]  = b;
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

    /* Pass 2a.2: prune zero-operand mul_wide / mul and dead carry chains BEFORE LSR analysis
     * so val_uses[] recomputation never skips LSR-fused instructions (inst_fused == 2u). */
    t2_prune_zero_mul_chains(c);

    /* ARM32 & Thumb-1 only: run canonical single-block counted-loop LSR + countdown analysis. */
    if (c->target->arch == PIR_ARCH_ARM32 || c->target->arch == PIR_ARCH_THUMB1) {
        t2_analyze_lsr_loops(c);
    }

    /* Pass 2a: sext/sitofp(load i8/i16) -> ldrsb/ldrsh (must run before mem-addr folding so is_signed is known!). */
    for (uint32_t b = 0u; b < nb; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            const PirInst *inst = &fn->insts.data[iid];
            if ((inst->op == PIR_OP_SEXT ||
                 (inst->op == PIR_OP_SITOFP && c->target->arch != PIR_ARCH_THUMB1)) &&
                inst->operand_count == 1u &&
                inst->operands[0].kind == PIR_OPER_VAL) {
                PirValueId lv = inst->operands[0].u.val;
                PirInstId liid = c->val_def_inst[lv];
                if (liid != PIR_INVALID_ID && c->val_uses[lv] == 1u) {
                    const PirInst *ld = &fn->insts.data[liid];
                    uint8_t lw = t2_val_width(ld->ty);
                    bool t1_unaligned = (!pir_arm_has_unaligned(c->target) &&
                                         ld->align > 0u && ld->align < lw && lw > 1u);
                    bool t1_keep_ldrh = (inst->op == PIR_OP_SEXT &&
                                         c->target->arch == PIR_ARCH_THUMB1 && lw == 2u &&
                                         t2_only_uses_low_bits(c, b, inst->results[0], 2u, 4u));
                    if (ld->op == PIR_OP_LOAD && !pir_isel_is_fp_type(ld->ty) &&
                        lw < 4u && !t1_unaligned && !t1_keep_ldrh) {
                        c->load_signed_ext[liid] = 1u;
                    }
                }
            }
        }
    }

    /* Pass 2a.4: Greatest-fixed-point known zext-8/zext-16 propagation across ops & block-param PHIs. */
    t2_compute_zext_masks(c);

    /* Pass 2a.5 (Thumb-2 & Thumb-1): 64-bit ADD/SUB carry fusion (adds+adc / subs+sbc) BEFORE MLA/ALU fusion. */
    if (is_t2 || c->target->arch == PIR_ARCH_THUMB1) {
        for (uint32_t b = 0u; b < nb; ++b) {
            const PirBlock *blk = &fn->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                PirInstId iid = blk->insts.data[j];
                const PirInst *inst = &fn->insts.data[iid];
                if ((inst->op != PIR_OP_ADD && inst->op != PIR_OP_SUB) ||
                    c->inst_fused[iid] || c->is_fusion_root[iid] ||
                    (inst->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) ||
                    t2_val_width(inst->ty) != 4u ||
                    inst->results[0] == PIR_INVALID_ID || c->val_uses[inst->results[0]] == 0u) {
                    continue;
                }
                bool is_add = (inst->op == PIR_OP_ADD);
                uint32_t nside = is_add ? 2u : 1u; /* SUB carry zext must be RHS (operand 1) */
                for (uint32_t step = 0u; step < nside; ++step) {
                    uint32_t c_side = 1u - step;
                    uint32_t h_side = 1u - c_side;
                    if (inst->operands[c_side].kind != PIR_OPER_VAL) continue;
                    PirValueId z_val = inst->operands[c_side].u.val;
                    PirInstId z_iid = c->val_def_inst[z_val];
                    if (z_iid == PIR_INVALID_ID || c->val_def_blk[z_val] != b ||
                        c->val_uses[z_val] != 1u || c->inst_fused[z_iid] || c->is_fusion_root[z_iid]) {
                        continue;
                    }
                    const PirInst *zi = &fn->insts.data[z_iid];
                    if (zi->op != PIR_OP_ZEXT || zi->operands[0].kind != PIR_OPER_VAL) continue;
                    PirValueId c0_val = zi->operands[0].u.val;
                    PirInstId c0_iid = c->val_def_inst[c0_val];
                    if (c0_iid == PIR_INVALID_ID || c->val_def_blk[c0_val] != b ||
                        c->val_uses[c0_val] != 1u || c->inst_fused[c0_iid] || c->is_fusion_root[c0_iid]) {
                        continue;
                    }
                    const PirInst *c0 = &fn->insts.data[c0_iid];
                    if ((c0->op != PIR_OP_CMP_LT_U && c0->op != PIR_OP_CMP_GT_U) ||
                        t2_val_width(c0->ty) != 4u) {
                        continue;
                    }
                    const PirOperand *cmp_lo_op = (c0->op == PIR_OP_CMP_LT_U) ? &c0->operands[0] : &c0->operands[1];
                    const PirOperand *cmp_hi_op = (c0->op == PIR_OP_CMP_LT_U) ? &c0->operands[1] : &c0->operands[0];

                    PirInstId lo_iid = PIR_INVALID_ID;
                    uint32_t j_lo = UINT32_MAX;
                    if (is_add) {
                        if (cmp_lo_op->kind != PIR_OPER_VAL) continue;
                        PirValueId lo_v = cmp_lo_op->u.val;
                        PirInstId cand = c->val_def_inst[lo_v];
                        if (cand == PIR_INVALID_ID || cand == iid || c->val_def_blk[lo_v] != b ||
                            c->inst_fused[cand] || c->is_fusion_root[cand]) continue;
                        const PirInst *li = &fn->insts.data[cand];
                        if (li->op != PIR_OP_ADD || t2_val_width(li->ty) != 4u ||
                            (li->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U))) continue;
                        if (!t2_oper_eq(cmp_hi_op, &li->operands[0]) &&
                            !t2_oper_eq(cmp_hi_op, &li->operands[1])) continue;
                        for (uint32_t p = j; p-- > 0u; ) {
                            if (blk->insts.data[p] == cand) { j_lo = p; break; }
                        }
                        if (j_lo == UINT32_MAX) continue;
                        lo_iid = cand;
                    } else {
                        /* SUB: find preceding non-trapping SUB(cmp_lo_op, cmp_hi_op) in same block. */
                        uint32_t lo_min = (j >= 12u) ? (j - 12u) : 0u;
                        for (uint32_t p = j; p-- > lo_min; ) {
                            PirInstId cand = blk->insts.data[p];
                            const PirInst *li = &fn->insts.data[cand];
                            if (cand != iid && !c->inst_fused[cand] && !c->is_fusion_root[cand] &&
                                li->op == PIR_OP_SUB && t2_val_width(li->ty) == 4u &&
                                !(li->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) &&
                                li->results[0] != PIR_INVALID_ID &&
                                t2_oper_eq(&li->operands[0], cmp_lo_op) &&
                                t2_oper_eq(&li->operands[1], cmp_hi_op)) {
                                lo_iid = cand;
                                j_lo = p;
                                break;
                            }
                        }
                        if (lo_iid == PIR_INVALID_ID) continue;
                    }

                    /* Optional h0 = ADD/SUB(ahi, bhi); else 4-insn bhi==0 form. */
                    PirInstId h0_iid = PIR_INVALID_ID;
                    if (inst->operands[h_side].kind == PIR_OPER_VAL) {
                        PirValueId h0_v = inst->operands[h_side].u.val;
                        PirInstId cand = c->val_def_inst[h0_v];
                        if (cand != PIR_INVALID_ID && cand != lo_iid && cand != iid &&
                            c->val_def_blk[h0_v] == b && c->val_uses[h0_v] == 1u &&
                            !c->inst_fused[cand] && !c->is_fusion_root[cand] &&
                            fn->insts.data[cand].op == inst->op &&
                            t2_val_width(fn->insts.data[cand].ty) == 4u &&
                            !(fn->insts.data[cand].flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U))) {
                            h0_iid = cand;
                        }
                    }

                    /* Ensure lo result is not used by any unfused instruction strictly between j_lo and j. */
                    PirValueId lo_res = fn->insts.data[lo_iid].results[0];
                    bool lo_used_early = false;
                    for (uint32_t p = j_lo + 1u; p < j; ++p) {
                        PirInstId mid_id = blk->insts.data[p];
                        if (mid_id == c0_iid || mid_id == z_iid) continue;
                        if (t2_inst_uses_val(&fn->insts.data[mid_id], lo_res)) {
                            lo_used_early = true;
                            break;
                        }
                    }
                    if (lo_used_early) continue;
                    /* Also ensure hi does not directly read lo_res (would be cyclic/weird). */
                    if (h0_iid == PIR_INVALID_ID && inst->operands[h_side].kind == PIR_OPER_VAL &&
                        inst->operands[h_side].u.val == lo_res) {
                        continue;
                    }

                    c->inst_fused[lo_iid]  = 1u;
                    c->inst_fused[c0_iid]  = 1u;
                    c->inst_fused[z_iid]   = 1u;
                    if (h0_iid != PIR_INVALID_ID) c->inst_fused[h0_iid] = 1u;
                    c->is_fusion_root[iid] = 1u;
                    c->i64_kind[iid]       = is_add ? 1u : 2u;
                    c->i64_lo_inst[iid]    = lo_iid;
                    c->i64_h0_inst[iid]    = h0_iid;
                    c->alu_sh_side[iid]    = (uint8_t)h_side;
                    break;
                }
            }
        }
    }

    /* Pass 2b: mem address folding, cmp/fcmp/tst+br, cmp+select, and mla/mls fusion. */
    for (uint32_t b = 0u; b < nb; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            const PirInst *inst = &fn->insts.data[iid];

            if (inst->op == PIR_OP_LOAD || inst->op == PIR_OP_STORE) {
                bool is_fp = pir_isel_is_fp_type(inst->ty);
                uint8_t w  = t2_val_width(inst->ty);
                bool is_s  = (!is_fp && inst->op == PIR_OP_LOAD && c->load_signed_ext[iid] != 0u);
                bool fp_unaligned = (is_fp && inst->align > 0u && inst->align < 4u);
                bool t1_unaligned = (!is_fp && !pir_arm_has_unaligned(c->target) &&
                                     inst->align > 0u && inst->align < w && w > 1u);
                if (!fp_unaligned && !t1_unaligned) {
                    const PirOperand *pop = (inst->op == PIR_OP_LOAD) ? &inst->operands[0] : &inst->operands[1];
                    if (pop->kind == PIR_OPER_VAL) {
                        PirInstId piid = c->val_def_inst[pop->u.val];
                        if (piid != PIR_INVALID_ID) {
                            const PirInst *pi = &fn->insts.data[piid];
                            if (pi->op == PIR_OP_ALLOCA_PTR && c->alloca_slot &&
                                c->alloca_slot[piid] != UINT32_MAX) {
                                ptr_folded[piid]++;
                            } else if (pi->op == PIR_OP_PTR_ADD && pi->operands[0].kind == PIR_OPER_VAL &&
                                       pi->operands[1].kind == PIR_OPER_IMM_INT) {
                                PirIselConstPtrChain chain;
                                if (t2_trace_const_ptr_addr(c, pop->u.val, is_fp, w, is_s, &chain)) {
                                    ptr_folded[piid]++;
                                    PirInstId biid = c->val_def_inst[chain.base_val];
                                    bool is_al = (biid != PIR_INVALID_ID &&
                                                  fn->insts.data[biid].op == PIR_OP_ALLOCA_PTR &&
                                                  c->alloca_slot && c->alloca_slot[biid] != UINT32_MAX);
                                    if (!is_al && chain.base_val < nv) val_is_base[chain.base_val] = 1u;
                                }
                            } else if (!is_fp && pi->op == PIR_OP_PTR_ADD &&
                                       pi->operands[0].kind == PIR_OPER_VAL &&
                                       pi->operands[1].kind == PIR_OPER_VAL) {
                                const PirOperand *mb, *mi;
                                uint32_t msh = 0u;
                                PirInstId mshl = PIR_INVALID_ID;
                                if (t2_try_match_idx_ptr_add(c, piid, w, is_s, &mb, &mi, &msh, &mshl)) {
                                    ptr_folded[piid]++;
                                }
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
                    bool is_s64 = false;
                    if ((is_t2 || c->target->arch == PIR_ARCH_THUMB1) &&
                        t2_match_cmp64_br(c, b, ciid, true, NULL, NULL, NULL, NULL, NULL, &is_s64)) {
                        c->is_fusion_root[iid] = 1u;
                        c->i64_kind[iid]       = is_s64 ? 4u : 3u;
                    } else if (cmp->op >= PIR_OP_CMP_EQ && cmp->op <= PIR_OP_CMP_GE_U) {
                        c->inst_fused[ciid]    = 1u;
                        c->is_fusion_root[iid] = 1u;
                        /* Also check CMP_EQ/NE(AND(a, b/#imm), 0) -> MI_T2_TST_BR! */
                        if ((cmp->op == PIR_OP_CMP_EQ || cmp->op == PIR_OP_CMP_NE) &&
                            t2_op_is_zero_int(c, &cmp->operands[1]) &&
                            cmp->operands[0].kind == PIR_OPER_VAL) {
                            PirValueId av = cmp->operands[0].u.val;
                            PirInstId aiid = c->val_def_inst[av];
                            uint8_t cw = t2_val_width(cmp->ty);
                            if (aiid != PIR_INVALID_ID && c->val_def_blk[av] == b &&
                                c->val_uses[av] == 1u && !c->inst_fused[aiid] &&
                                !c->is_fusion_root[aiid] &&
                                fn->insts.data[aiid].op == PIR_OP_AND) {
                                const PirInst *an = &fn->insts.data[aiid];
                                uint32_t mask = (cw == 1u) ? 0xFFu : (cw == 2u) ? 0xFFFFu : 0xFFFFFFFFu;
                                bool safe_w = (cw == 4u) ||
                                              (an->operands[1].kind == PIR_OPER_IMM_INT &&
                                               pir_isel_eval_imm_u32(&an->operands[1]) <= mask);
                                if (safe_w) {
                                    c->inst_fused[aiid] = 1u;
                                    PirInstId sh_iid = PIR_INVALID_ID;
                                    if (cw == 4u && t2_match_and_shr_bit1(c, an, NULL, NULL, &sh_iid) &&
                                        sh_iid != PIR_INVALID_ID) {
                                        PirValueId shv = fn->insts.data[sh_iid].results[0];
                                        if (shv != PIR_INVALID_ID && c->val_def_blk[shv] == b &&
                                            c->val_uses[shv] == 1u && !c->is_fusion_root[sh_iid]) {
                                            c->inst_fused[sh_iid] = 1u;
                                        }
                                    }
                                }
                            } else if (c->target->caps.has_hw_fp &&
                                       aiid != PIR_INVALID_ID && c->val_def_blk[av] == b &&
                                       c->val_uses[av] == 1u && !c->inst_fused[aiid] &&
                                       !c->is_fusion_root[aiid]) {
                                MCond dummy_cc = MCOND_EQ;
                                if (t2_fcmp_to_mcond(fn->insts.data[aiid].op,
                                                     cmp->op == PIR_OP_CMP_EQ, &dummy_cc)) {
                                    c->inst_fused[aiid] = 1u;
                                }
                            }
                        }
                    } else if (c->target->caps.has_hw_fp &&
                               cmp->op >= PIR_OP_FCMP_OEQ && cmp->op <= PIR_OP_FCMP_UGE &&
                               cmp->op != PIR_OP_FCMP_ONE && cmp->op != PIR_OP_FCMP_UEQ) {
                        c->inst_fused[ciid]    = 1u;
                        c->is_fusion_root[iid] = 1u;
                    }
                }
            }

            /* Thumb-2 & ARM32 SSAT fusion (nested signed -2^(sat-1)..2^(sat-1)-1 clamp -> single `ssat` inst). */
            if (is_t2_or_arm32 && inst->op == PIR_OP_SELECT && !c->inst_fused[iid] && !c->is_fusion_root[iid]) {
                PirOperand ss_src;
                uint32_t ss_sat = 0u, ss_asr_sh = 0u;
                PirInstId ss_c1 = PIR_INVALID_ID, ss_s2 = PIR_INVALID_ID;
                PirInstId ss_c2 = PIR_INVALID_ID, ss_tr = PIR_INVALID_ID, ss_asr = PIR_INVALID_ID;
                if (t2_match_ssat(c, b, inst, false, &ss_src, &ss_sat, &ss_asr_sh,
                                  &ss_c1, &ss_s2, &ss_c2, &ss_tr, &ss_asr)) {
                    c->is_fusion_root[iid] = 6u;
                    PirValueId s2v = fn->insts.data[ss_s2].results[0];
                    if (s2v != PIR_INVALID_ID && c->val_uses[s2v] == 1u && !c->is_fusion_root[ss_s2]) {
                        c->inst_fused[ss_s2] = 1u;
                        PirValueId c2v = fn->insts.data[ss_c2].results[0];
                        if (c2v != PIR_INVALID_ID && c->val_uses[c2v] == 1u && !c->is_fusion_root[ss_c2]) {
                            c->inst_fused[ss_c2] = 1u;
                            cmp_sel_cnt[ss_c2]   = 0u;
                        }
                        if (ss_tr != PIR_INVALID_ID) {
                            PirValueId trv = fn->insts.data[ss_tr].results[0];
                            if (trv != PIR_INVALID_ID && c->val_uses[trv] == 1u && !c->is_fusion_root[ss_tr]) {
                                c->inst_fused[ss_tr] = 1u;
                            }
                        }
                    }
                    PirValueId c1v = fn->insts.data[ss_c1].results[0];
                    if (c1v != PIR_INVALID_ID && c->val_uses[c1v] == 1u && !c->is_fusion_root[ss_c1]) {
                        c->inst_fused[ss_c1] = 1u;
                        cmp_sel_cnt[ss_c1]   = 0u;
                    }
                    if (ss_asr != PIR_INVALID_ID && !c->is_fusion_root[ss_asr] &&
                        c->inst_fused[ss_s2] && c->inst_fused[ss_c1] && c->inst_fused[ss_c2] &&
                        (ss_tr == PIR_INVALID_ID || c->inst_fused[ss_tr])) {
                        c->inst_fused[ss_asr] = 1u;
                    }
                }
            }

            /* Thumb-2 & ARM32 USAT fusion (nested signed 0..(1<<sat)-1 clamp -> single `usat` inst). */
            if (is_t2_or_arm32 && inst->op == PIR_OP_SELECT && !c->inst_fused[iid] && !c->is_fusion_root[iid]) {
                PirOperand us_src;
                uint32_t us_sat = 0u;
                PirInstId us_c1 = PIR_INVALID_ID, us_s2 = PIR_INVALID_ID;
                PirInstId us_c2 = PIR_INVALID_ID, us_tr = PIR_INVALID_ID;
                if (t2_match_usat(c, inst, &us_src, &us_sat, &us_c1, &us_s2, &us_c2, &us_tr)) {
                    c->is_fusion_root[iid] = 2u;
                    PirValueId s2v = fn->insts.data[us_s2].results[0];
                    if (s2v != PIR_INVALID_ID && c->val_uses[s2v] == 1u && !c->is_fusion_root[us_s2]) {
                        c->inst_fused[us_s2] = 1u;
                        PirValueId c2v = fn->insts.data[us_c2].results[0];
                        if (c2v != PIR_INVALID_ID && c->val_uses[c2v] == 1u && !c->is_fusion_root[us_c2]) {
                            c->inst_fused[us_c2] = 1u;
                            cmp_sel_cnt[us_c2]   = 0u;
                        }
                        if (us_tr != PIR_INVALID_ID) {
                            PirValueId trv = fn->insts.data[us_tr].results[0];
                            if (trv != PIR_INVALID_ID && c->val_uses[trv] == 1u && !c->is_fusion_root[us_tr]) {
                                c->inst_fused[us_tr] = 1u;
                            }
                        }
                    }
                    PirValueId c1v = fn->insts.data[us_c1].results[0];
                    if (c1v != PIR_INVALID_ID && c->val_uses[c1v] == 1u && !c->is_fusion_root[us_c1]) {
                        c->inst_fused[us_c1] = 1u;
                        cmp_sel_cnt[us_c1]   = 0u;
                    }
                }
            }

            /* Branchless 3-instruction scalar i32 abs(d) fusion (Thumb-1 / Thumb-2 / ARM32). */
            if (inst->op == PIR_OP_SELECT && !c->inst_fused[iid] && !c->is_fusion_root[iid]) {
                PirInstId abs_cmp = PIR_INVALID_ID, abs_sub = PIR_INVALID_ID;
                PirValueId abs_neg_v = PIR_INVALID_ID;
                if (t2_match_abs_select(c, inst, &abs_cmp, &abs_sub, NULL, &abs_neg_v)) {
                    c->is_fusion_root[iid] = 5u;
                    PirValueId cv = inst->operands[0].u.val;
                    if (c->val_def_blk[cv] == b && c->val_uses[cv] == 1u &&
                        !c->inst_fused[abs_cmp] && !c->is_fusion_root[abs_cmp]) {
                        c->inst_fused[abs_cmp] = 1u;
                        cmp_sel_cnt[abs_cmp]   = 0u;
                    }
                    if (c->val_def_blk[abs_neg_v] == b && c->val_uses[abs_neg_v] == 1u &&
                        !c->inst_fused[abs_sub] && !c->is_fusion_root[abs_sub]) {
                        c->inst_fused[abs_sub] = 1u;
                    }
                }
            }

            /* Thumb-2 & ARM32 UBFX fusion: suppress single-use inner shift/trunc/zext consumed by ubfx.
             * Skip 1-bit `and(shr(x, k), 1)` when only consumed by cmp_eq/ne 0 -> br/select so
             * Thumb-2 emits 2-insn `tst.w x, #(1<<k); beq/bne` instead of 3-insn `ubfx+cmp+beq`. */
            if (is_t2_or_arm32 && (inst->op == PIR_OP_AND || inst->op == PIR_OP_ZEXT || inst->op == PIR_OP_SHR) &&
                !c->inst_fused[iid] && !c->is_fusion_root[iid]) {
                PirOperand ub_src;
                uint32_t ub_lsb = 0u, ub_w = 0u;
                PirInstId ub_shr = PIR_INVALID_ID, ub_tr = PIR_INVALID_ID;
                if (t2_match_ubfx(c, inst, &ub_src, &ub_lsb, &ub_w, &ub_shr, &ub_tr) &&
                    !(inst->op == PIR_OP_AND && ub_w == 1u &&
                      (c->target->arch == PIR_ARCH_ARM32 ? arm32_is_imm12(1u << ub_lsb)
                                                         : t2_is_mod_imm(1u << ub_lsb)) &&
                      t2_and_bit1_prefers_tst(c, b, j, inst->results[0]))) {
                    c->is_fusion_root[iid] = 3u;
                    bool tr_ok = true;
                    if (ub_tr != PIR_INVALID_ID) {
                        PirValueId trv = fn->insts.data[ub_tr].results[0];
                        if (trv != PIR_INVALID_ID && c->val_uses[trv] == 1u && !c->is_fusion_root[ub_tr]) {
                            c->inst_fused[ub_tr] = 1u;
                        } else {
                            tr_ok = false;
                        }
                    }
                    if (tr_ok && ub_shr != PIR_INVALID_ID) {
                        PirValueId shv = fn->insts.data[ub_shr].results[0];
                        if (shv != PIR_INVALID_ID && c->val_uses[shv] == 1u && !c->is_fusion_root[ub_shr]) {
                            c->inst_fused[ub_shr] = 1u;
                        }
                    }
                }
            }

            /* Thumb-1 bitfield shift-left fusion: `(x & ((1u<<W)-1u)) << S` or `zext(x) << S`. */
            if (c->target->arch == PIR_ARCH_THUMB1 && inst->op == PIR_OP_SHL &&
                !c->inst_fused[iid] && !c->is_fusion_root[iid]) {
                PirInstId bf_in = PIR_INVALID_ID;
                if (t1_match_bitfield_shl(c, inst, NULL, NULL, NULL, &bf_in) &&
                    bf_in != PIR_INVALID_ID) {
                    PirValueId bv = fn->insts.data[bf_in].results[0];
                    if (bv != PIR_INVALID_ID && c->val_def_blk[bv] == b &&
                        c->val_uses[bv] == 1u && !c->inst_fused[bf_in] && !c->is_fusion_root[bf_in]) {
                        c->is_fusion_root[iid] = 9u;
                        c->inst_fused[bf_in]   = 1u;
                    }
                }
            }

            /* Thumb-2 & ARM32 4-byte contiguous big-endian (`ldr + rev`) / little-endian (`ldr`) load. */
            if (is_t2_or_arm32 && inst->op == PIR_OP_OR &&
                !c->inst_fused[iid] && !c->is_fusion_root[iid]) {
                T2LoadB32Match bm;
                if (t2_match_load_b32(c, b, j, iid, false, &bm)) {
                    c->is_fusion_root[iid] = bm.is_be ? 7u : 8u;
                    for (uint32_t fi = 0u; fi < bm.nfused; ++fi) {
                        c->inst_fused[bm.fused_iids[fi]] = 1u;
                    }
                    if (bm.base_disp == 0 && bm.base_op.kind == PIR_OPER_VAL) {
                        PirInstId mp = c->val_def_inst[bm.base_op.u.val];
                        if (mp != PIR_INVALID_ID && fn->insts.data[mp].op == PIR_OP_PTR_ADD &&
                            ptr_folded[mp] > 0u) {
                            ptr_folded[mp]--;
                        }
                    }
                }
            }

            /* Thumb-2 FMA + FNEG fusion: single-use same-block FNEG feeding PIR_OP_FMA -> vfms/vfnma/vfnms. */
            if (is_t2 && c->target->caps.has_hw_fp && inst->op == PIR_OP_FMA &&
                inst->operand_count == 3u && pir_isel_is_fp_type(inst->ty) &&
                !c->inst_fused[iid] && !c->is_fusion_root[iid]) {
                for (uint32_t fk = 0u; fk < 3u; ++fk) {
                    if (inst->operands[fk].kind != PIR_OPER_VAL) continue;
                    PirValueId fv = inst->operands[fk].u.val;
                    PirInstId niid = c->val_def_inst[fv];
                    if (niid == PIR_INVALID_ID || c->val_def_blk[fv] != b) continue;
                    if (c->val_uses[fv] != 1u || c->inst_fused[niid] || c->is_fusion_root[niid]) continue;
                    const PirInst *fn_inst = &fn->insts.data[niid];
                    if (fn_inst->op == PIR_OP_FNEG && pir_type_eq(fn_inst->ty, inst->ty)) {
                        c->inst_fused[niid]    = 1u;
                        c->is_fusion_root[iid] = 1u;
                    }
                }
            }

            if (inst->op == PIR_OP_SELECT && !c->inst_fused[iid] && !c->is_fusion_root[iid] &&
                inst->operands[0].kind == PIR_OPER_VAL) {
                PirValueId cv = inst->operands[0].u.val;
                PirInstId ciid = c->val_def_inst[cv];
                if (ciid != PIR_INVALID_ID && c->val_def_blk[cv] == b &&
                    !c->inst_fused[ciid] && !c->is_fusion_root[ciid]) {
                    const PirInst *cmp = &fn->insts.data[ciid];
                    if (is_t2_or_arm32) {
                        if (c->val_uses[cv] <= 4u && t2_can_fuse_cmp_select(c, inst, cmp)) {
                            cmp_sel_cnt[ciid]++;
                        }
                    } else if (c->val_uses[cv] == 1u && t2_can_fuse_cmp_select(c, inst, cmp)) {
                        c->inst_fused[ciid]    = 1u;
                        c->is_fusion_root[iid] = 1u;
                        PirInstId tst_and = PIR_INVALID_ID;
                        if (t2_match_tst_cmp_select(c, b, inst, cmp, true,
                                                    &tst_and, NULL, NULL, NULL, NULL, NULL)) {
                            c->inst_fused[tst_and] = 1u;
                        }
                    }
                }
            }

            /* MLA / MLS fusion (MLA on Thumb-2 & ARM32; MLS requires ARMv6T2/v7+). */
            if (c->target->arch != PIR_ARCH_THUMB1 &&
                (inst->op == PIR_OP_ADD || (inst->op == PIR_OP_SUB && pir_arm_has_mls(c->target))) &&
                !(inst->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) &&
                !c->inst_fused[iid] && !c->is_fusion_root[iid]) {
                uint32_t start_k = (inst->op == PIR_OP_ADD) ? 0u : 1u;
                for (uint32_t k = start_k; k < 2u; ++k) {
                    if (inst->operands[k].kind != PIR_OPER_VAL) continue;
                    PirValueId mv = inst->operands[k].u.val;
                    PirInstId miid = c->val_def_inst[mv];
                    if (miid != PIR_INVALID_ID && c->val_def_blk[mv] == b &&
                        c->val_uses[mv] == 1u && !c->inst_fused[miid] && !c->is_fusion_root[miid]) {
                        const PirInst *ml = &fn->insts.data[miid];
                        if (ml->op == PIR_OP_MUL &&
                            !(ml->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U))) {
                            c->inst_fused[miid]    = 1u;
                            c->is_fusion_root[iid] = 1u;
                            /* When ARMv7E-M DSP smlabb will be selected, suppress single-use
                             * sext.i32(i16) operands since smlabb ignores top 16 bits! */
                            if (inst->op == PIR_OP_ADD && t2_has_dsp(c->target) &&
                                t2_is_sext_i16(c, &ml->operands[0]) &&
                                t2_is_sext_i16(c, &ml->operands[1])) {
                                for (uint32_t mk = 0u; mk < 2u; ++mk) {
                                    if (ml->operands[mk].kind == PIR_OPER_VAL) {
                                        PirValueId sv = ml->operands[mk].u.val;
                                        PirInstId si = c->val_def_inst[sv];
                                        if (si != PIR_INVALID_ID && c->val_uses[sv] == 1u &&
                                            fn->insts.data[si].op == PIR_OP_SEXT &&
                                            t2_val_width(fn->insts.data[si].operands[0].type) == 2u) {
                                            c->inst_fused[si] = 1u;
                                        }
                                    }
                                }
                            }
                            break;
                        }
                    }
                    /* ARM32 only: unwrap narrow `add(acc, sext(trunc.i16(mul(a, b))))` -> mla
                     * when add's result only uses low 16 bits (e.g. matmul_i16 inner loop!). */
                    if (c->target->arch == PIR_ARCH_ARM32 && inst->op == PIR_OP_ADD &&
                        inst->results[0] != PIR_INVALID_ID &&
                        t2_only_uses_low_bits(c, b, inst->results[0], 2u, 3u) &&
                        miid != PIR_INVALID_ID && c->val_def_blk[mv] == b &&
                        c->val_uses[mv] == 1u && !c->inst_fused[miid] && !c->is_fusion_root[miid]) {
                        const PirInst *sx = &fn->insts.data[miid];
                        if ((sx->op == PIR_OP_SEXT || sx->op == PIR_OP_ZEXT) &&
                            t2_val_width(sx->operands[0].type) == 2u &&
                            sx->operands[0].kind == PIR_OPER_VAL) {
                            PirValueId tv = sx->operands[0].u.val;
                            PirInstId tiid = c->val_def_inst[tv];
                            if (tiid != PIR_INVALID_ID && c->val_def_blk[tv] == b &&
                                c->val_uses[tv] == 1u && !c->inst_fused[tiid] &&
                                fn->insts.data[tiid].op == PIR_OP_TRUNC &&
                                fn->insts.data[tiid].operands[0].kind == PIR_OPER_VAL) {
                                PirValueId mul_v = fn->insts.data[tiid].operands[0].u.val;
                                PirInstId mul_iid = c->val_def_inst[mul_v];
                                if (mul_iid != PIR_INVALID_ID && c->val_def_blk[mul_v] == b &&
                                    c->val_uses[mul_v] == 1u && !c->inst_fused[mul_iid] &&
                                    !c->is_fusion_root[mul_iid] &&
                                    fn->insts.data[mul_iid].op == PIR_OP_MUL &&
                                    !(fn->insts.data[mul_iid].flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U))) {
                                    c->inst_fused[miid]    = 1u;
                                    c->inst_fused[tiid]    = 1u;
                                    c->inst_fused[mul_iid] = 1u;
                                    c->is_fusion_root[iid] = 4u; /* ARM32 narrow MLA */
                                    break;
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    /* Commit Thumb-2 & ARM32 single- and dual-use CMP -> MI_T2_CMP_SELECT fusions (e.g. bsearch_i32). */
    if (is_t2_or_arm32) {
        for (uint32_t b = 0u; b < nb; ++b) {
            const PirBlock *blk = &fn->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                PirInstId iid = blk->insts.data[j];
                const PirInst *inst = &fn->insts.data[iid];
                if (inst->op != PIR_OP_SELECT || c->is_fusion_root[iid] ||
                    c->inst_fused[iid] || inst->operands[0].kind != PIR_OPER_VAL) continue;
                PirValueId cv = inst->operands[0].u.val;
                PirInstId ciid = c->val_def_inst[cv];
                if (ciid != PIR_INVALID_ID && c->val_def_blk[cv] == b &&
                    cmp_sel_cnt[ciid] > 0u && cmp_sel_cnt[ciid] == c->val_uses[cv]) {
                    c->inst_fused[ciid]    = 1u;
                    c->is_fusion_root[iid] = 1u;
                    if (is_t2_or_arm32) {
                        for (uint32_t arm = 1u; arm <= 2u; ++arm) {
                            if (inst->operands[arm].kind == PIR_OPER_VAL &&
                                t2_try_mod_imm_select_arm(c, &inst->operands[arm], NULL)) {
                                PirValueId av = inst->operands[arm].u.val;
                                PirInstId ai = c->val_def_inst[av];
                                if (ai != PIR_INVALID_ID && c->val_uses[av] == 1u &&
                                    fn->insts.data[ai].op == PIR_OP_CONST &&
                                    !c->is_fusion_root[ai]) {
                                    c->inst_fused[ai] = 1u;
                                }
                            }
                        }
                    }
                    if (is_t2_or_arm32 && c->val_uses[cv] == 1u) {
                        PirInstId tst_and = PIR_INVALID_ID, tst_shr = PIR_INVALID_ID;
                        if (t2_match_tst_cmp_select(c, b, inst, &fn->insts.data[ciid], true,
                                                    &tst_and, &tst_shr, NULL, NULL, NULL, NULL)) {
                            c->inst_fused[tst_and] = 1u;
                            if (tst_shr != PIR_INVALID_ID) {
                                PirValueId shv = fn->insts.data[tst_shr].results[0];
                                if (shv != PIR_INVALID_ID && c->val_def_blk[shv] == b &&
                                    c->val_uses[shv] == 1u && !c->is_fusion_root[tst_shr]) {
                                    c->inst_fused[tst_shr] = 1u;
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    /* Pass 2c: suppress PTR_ADD chain whose every use folded into LOAD/STORE (plus SHL & ALLOCA_PTR).
     * Always iterate live block instructions so dead GVN/DCE instructions left in fn->insts.data
     * cannot inflate folded counts! */
    for (uint32_t pass = 0u; pass < 8u; ++pass) {
        bool prog = false;
        for (uint32_t b = 0u; b < nb; ++b) {
            const PirBlock *blk = &fn->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                PirInstId iid = blk->insts.data[j];
                const PirInst *inst = &fn->insts.data[iid];
                if (inst->op == PIR_OP_PTR_ADD && inst->results[0] != PIR_INVALID_ID &&
                    !c->inst_fused[iid] && !val_is_base[inst->results[0]] &&
                    c->val_uses[inst->results[0]] > 0u &&
                    ptr_folded[iid] == c->val_uses[inst->results[0]]) {
                    c->inst_fused[iid] = 1u;
                    prog = true;
                    if (inst->operands[0].kind == PIR_OPER_VAL &&
                        inst->operands[1].kind == PIR_OPER_IMM_INT) {
                        PirInstId biid = c->val_def_inst[inst->operands[0].u.val];
                        if (biid != PIR_INVALID_ID &&
                            (fn->insts.data[biid].op == PIR_OP_ALLOCA_PTR ||
                             fn->insts.data[biid].op == PIR_OP_PTR_ADD)) {
                            ptr_folded[biid]++;
                        }
                    }
                    if (inst->operands[1].kind == PIR_OPER_VAL) {
                        PirValueId sv = inst->operands[1].u.val;
                        PirInstId siid = c->val_def_inst[sv];
                        if (siid != PIR_INVALID_ID &&
                            fn->insts.data[siid].op == PIR_OP_SHL &&
                            fn->insts.data[siid].operands[0].kind == PIR_OPER_VAL &&
                            fn->insts.data[siid].operands[1].kind == PIR_OPER_IMM_INT &&
                            t2_val_width(fn->insts.data[siid].ty) == 4u &&
                            !(fn->insts.data[siid].flags & PIR_FLAG_TRAP)) {
                            uint32_t sh = pir_isel_eval_imm_u32(&fn->insts.data[siid].operands[1]) & 31u;
                            if (is_t2) {
                                if (sh >= 1u && sh <= 3u) shl_folded[siid]++;
                            } else if (c->target->arch == PIR_ARCH_ARM32 && sh >= 1u && sh <= 3u) {
                                bool all_ok = true;
                                for (uint32_t ub = 0u; ub < nb && all_ok; ++ub) {
                                    const PirBlock *ublk = &fn->blocks.data[ub];
                                    for (uint32_t uj = 0u; uj < ublk->insts.len; ++uj) {
                                        PirInstId u = ublk->insts.data[uj];
                                        const PirInst *ui = &fn->insts.data[u];
                                        if (ui->op != PIR_OP_LOAD && ui->op != PIR_OP_STORE) continue;
                                        const PirOperand *up = (ui->op == PIR_OP_LOAD) ? &ui->operands[0] : &ui->operands[1];
                                        if (up->kind == PIR_OPER_VAL && up->u.val == inst->results[0]) {
                                            uint8_t uw = t2_val_width(ui->ty);
                                            bool us = (ui->op == PIR_OP_LOAD && c->load_signed_ext[u] != 0u);
                                            if (!t2_idx_shift_allowed(c, uw, us, sh)) { all_ok = false; break; }
                                        }
                                    }
                                }
                                if (all_ok) shl_folded[siid]++;
                            }
                        }
                    }
                }
            }
        }
        if (!prog) break;
    }

    /* Thumb-2 & ARM32: also count live non-suppressed PTR_ADD(base, SHL(idx, #1..31)) so shared SHL folds everywhere. */
    if (is_t2_or_arm32) {
        for (uint32_t b = 0u; b < nb; ++b) {
            const PirBlock *blk = &fn->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                PirInstId iid = blk->insts.data[j];
                const PirInst *inst = &fn->insts.data[iid];
                if (inst->op == PIR_OP_PTR_ADD && !c->inst_fused[iid] &&
                    inst->operands[0].kind == PIR_OPER_VAL &&
                    inst->operands[1].kind == PIR_OPER_VAL) {
                    PirValueId sv = inst->operands[1].u.val;
                    PirInstId siid = c->val_def_inst[sv];
                    if (siid != PIR_INVALID_ID &&
                        fn->insts.data[siid].op == PIR_OP_SHL &&
                        fn->insts.data[siid].operands[0].kind == PIR_OPER_VAL &&
                        fn->insts.data[siid].operands[1].kind == PIR_OPER_IMM_INT &&
                        t2_val_width(fn->insts.data[siid].ty) == 4u &&
                        !(fn->insts.data[siid].flags & PIR_FLAG_TRAP)) {
                        uint32_t sh = pir_isel_eval_imm_u32(&fn->insts.data[siid].operands[1]) & 31u;
                        if (sh >= 1u && sh <= 31u) shl_folded[siid]++;
                    }
                }
            }
        }
        for (uint32_t b = 0u; b < nb; ++b) {
            const PirBlock *blk = &fn->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                PirInstId iid = blk->insts.data[j];
                const PirInst *inst = &fn->insts.data[iid];
                if (inst->op == PIR_OP_SHL && inst->results[0] != PIR_INVALID_ID &&
                    !c->inst_fused[iid] && !c->is_fusion_root[iid] &&
                    c->val_uses[inst->results[0]] > 0u &&
                    shl_folded[iid] == c->val_uses[inst->results[0]]) {
                    c->inst_fused[iid] = 1u;
                }
            }
        }
        for (uint32_t b = 0u; b < nb; ++b) {
            const PirBlock *blk = &fn->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                PirInstId iid = blk->insts.data[j];
                const PirInst *inst = &fn->insts.data[iid];
                if (inst->op == PIR_OP_PTR_ADD && !c->inst_fused[iid] &&
                    inst->operands[0].kind == PIR_OPER_VAL &&
                    inst->operands[1].kind == PIR_OPER_VAL) {
                    PirInstId siid = c->val_def_inst[inst->operands[1].u.val];
                    if (siid != PIR_INVALID_ID && c->inst_fused[siid] &&
                        fn->insts.data[siid].op == PIR_OP_SHL &&
                        fn->insts.data[siid].operands[0].kind == PIR_OPER_VAL &&
                        fn->insts.data[siid].operands[1].kind == PIR_OPER_IMM_INT &&
                        t2_val_width(fn->insts.data[siid].ty) == 4u &&
                        !(fn->insts.data[siid].flags & PIR_FLAG_TRAP)) {
                        uint32_t sh = pir_isel_eval_imm_u32(&fn->insts.data[siid].operands[1]) & 31u;
                        if (sh >= 1u && sh <= 31u) {
                            c->alu_sh_op[iid]      = 1u; /* lsl */
                            c->alu_sh_amt[iid]     = (uint8_t)sh;
                            c->alu_sh_side[iid]    = 1u;
                            c->is_fusion_root[iid] = 1u;
                        }
                    }
                }
            }
        }
    }

    for (uint32_t b = 0u; b < nb; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            const PirInst *inst = &fn->insts.data[iid];
            if (inst->op == PIR_OP_ALLOCA_PTR && inst->results[0] != PIR_INVALID_ID &&
                c->val_uses[inst->results[0]] > 0u &&
                ptr_folded[iid] == c->val_uses[inst->results[0]]) {
                c->inst_fused[iid] = 1u;
            }
        }
    }

    /* Pass 2d (Thumb-2 & ARM32): rotate-OR recognition, BIC, and shifted-operand ALU folding. */
    if (is_t2_or_arm32) {
        /* 2d.1: OR(SHR(x, k), SHL(x, 32-k)) -> ROR #k */
        for (uint32_t b = 0u; b < nb; ++b) {
            const PirBlock *blk = &fn->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                PirInstId iid = blk->insts.data[j];
                const PirInst *inst = &fn->insts.data[iid];
                if (inst->op != PIR_OP_OR || c->inst_fused[iid] || c->is_fusion_root[iid] ||
                    t2_val_width(inst->ty) != 4u ||
                    inst->operands[0].kind != PIR_OPER_VAL ||
                    inst->operands[1].kind != PIR_OPER_VAL) {
                    continue;
                }
                PirValueId v0 = inst->operands[0].u.val;
                PirValueId v1 = inst->operands[1].u.val;
                PirInstId i0 = c->val_def_inst[v0];
                PirInstId i1 = c->val_def_inst[v1];
                if (i0 == PIR_INVALID_ID || i1 == PIR_INVALID_ID || i0 == i1 ||
                    c->val_def_blk[v0] != b || c->val_def_blk[v1] != b ||
                    c->val_uses[v0] != 1u || c->val_uses[v1] != 1u ||
                    c->inst_fused[i0] || c->inst_fused[i1] ||
                    c->is_fusion_root[i0] || c->is_fusion_root[i1]) {
                    continue;
                }
                const PirInst *p0 = &fn->insts.data[i0];
                const PirInst *p1 = &fn->insts.data[i1];
                bool match_rl = (p0->op == PIR_OP_SHR && p1->op == PIR_OP_SHL);
                bool match_lr = (p0->op == PIR_OP_SHL && p1->op == PIR_OP_SHR);
                if (!match_rl && !match_lr) continue;
                if (t2_val_width(p0->ty) != 4u || t2_val_width(p1->ty) != 4u ||
                    (p0->flags & PIR_FLAG_TRAP) || (p1->flags & PIR_FLAG_TRAP) ||
                    p0->operands[0].kind != PIR_OPER_VAL ||
                    p1->operands[0].kind != PIR_OPER_VAL ||
                    p0->operands[0].u.val != p1->operands[0].u.val ||
                    p0->operands[1].kind != PIR_OPER_IMM_INT ||
                    p1->operands[1].kind != PIR_OPER_IMM_INT) {
                    continue;
                }
                uint32_t a0 = pir_isel_eval_imm_u32(&p0->operands[1]) & 31u;
                uint32_t a1 = pir_isel_eval_imm_u32(&p1->operands[1]) & 31u;
                uint32_t ror_k = match_rl ? a0 : a1;
                uint32_t lsh_k = match_rl ? a1 : a0;
                if (ror_k >= 1u && ror_k <= 31u && ror_k + lsh_k == 32u) {
                    c->inst_fused[i0] = 1u;
                    c->inst_fused[i1] = 1u;
                    c->rot_or_amt[iid] = (uint8_t)ror_k;
                }
            }
        }

        /* 2d.1b: Disjoint shift-OR into XOR: `z ^ (shr(u, k) | shl(v, m))` with k + m >= 32
         * -> `(z ^ (u >> k)) ^ (v << m)` (2 shifted EORs instead of 3 insts + 1 temp reg!
         * Must run BEFORE 2d.2 so `or` does not greedily fuse `shl` first). */
        for (uint32_t b = 0u; b < nb; ++b) {
            const PirBlock *blk = &fn->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                PirInstId iid = blk->insts.data[j];
                const PirInst *inst = &fn->insts.data[iid];
                if (inst->op != PIR_OP_XOR || c->inst_fused[iid] || c->is_fusion_root[iid] ||
                    t2_val_width(inst->ty) != 4u ||
                    inst->operands[0].kind != PIR_OPER_VAL ||
                    inst->operands[1].kind != PIR_OPER_VAL) {
                    continue;
                }
                for (uint32_t step = 0u; step < 2u; ++step) {
                    uint32_t k = 1u - step;
                    PirIselDisjointOrMatch dm;
                    if (pir_isel_match_disjoint_shift_or(fn, c->val_uses, c->inst_fused,
                                                         c->is_fusion_root, false, b,
                                                         &inst->operands[k], inst->ty, &dm) &&
                        c->rot_or_amt[dm.or_iid] == 0u) {
                        c->inst_fused[dm.or_iid]  = 1u;
                        c->inst_fused[dm.shr_iid] = 1u;
                        c->inst_fused[dm.shl_iid] = 1u;
                        c->is_fusion_root[iid]    = 1u;
                        c->alu_sh_op[iid]         = 10u;
                        c->alu_sh_side[iid]       = (uint8_t)k;
                        break;
                    }
                }
            }
        }

        /* 2d.2: BIC (AND(x, ~y)) and shifted-operand ALU (ADD/SUB/AND/OR/XOR with shift/ror #k). */
        uint32_t *rot_fused_uses = (uint32_t *)calloc((size_t)ni + 1u, sizeof(uint32_t));
        if (!rot_fused_uses) abort();
        for (uint32_t b = 0u; b < nb; ++b) {
            const PirBlock *blk = &fn->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                PirInstId iid = blk->insts.data[j];
                const PirInst *inst = &fn->insts.data[iid];
                bool is_alu = (inst->op == PIR_OP_ADD || inst->op == PIR_OP_SUB ||
                               inst->op == PIR_OP_AND || inst->op == PIR_OP_OR ||
                               inst->op == PIR_OP_XOR);
                uint8_t aw = t2_val_width(inst->ty);
                if (!is_alu || c->inst_fused[iid] || c->is_fusion_root[iid] ||
                    c->rot_or_amt[iid] != 0u ||
                    (inst->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) ||
                    (aw != 1u && aw != 2u && aw != 4u) ||
                    inst->operands[0].kind != PIR_OPER_VAL ||
                    inst->operands[1].kind != PIR_OPER_VAL) {
                    continue;
                }

                /* Try BIC first for PIR_OP_AND(x, NOT(y)) and shifted-BIC AND(x, NOT(SHIFT(y, k))). */
                if (inst->op == PIR_OP_AND) {
                    bool fused_bic = false;
                    for (uint32_t step = 0u; step < 2u; ++step) {
                        uint32_t k = 1u - step;
                        PirInstId xiid = PIR_INVALID_ID;
                        PirOperand not_src;
                        if (pir_isel_match_bitnot_operand(fn, c->val_uses, c->inst_fused,
                                                          c->is_fusion_root, false, b,
                                                          &inst->operands[k], inst->ty,
                                                          &xiid, &not_src) &&
                            c->rot_or_amt[xiid] == 0u) {
                            uint8_t bic_op  = 5u; /* plain bic */
                            uint8_t bic_amt = 0u;
                            if (aw == 4u) {
                                PirIselShiftMatch bsm;
                                if (pir_isel_match_const_shift_operand(
                                        fn, c->val_uses, c->inst_fused, c->is_fusion_root,
                                        false, b, &not_src, inst->ty, 1u,
                                        PIR_ISEL_SH_LSL | PIR_ISEL_SH_LSR |
                                        PIR_ISEL_SH_ASR | PIR_ISEL_SH_ROR, &bsm)) {
                                    c->inst_fused[bsm.shift_iid] = 1u;
                                    bic_op  = (uint8_t)(5u + (uint32_t)bsm.kind); /* 6..9: bic + sh */
                                    bic_amt = bsm.amount;
                                }
                            }
                            c->inst_fused[xiid]    = 1u;
                            c->is_fusion_root[iid] = 1u;
                            c->alu_sh_op[iid]      = bic_op;
                            c->alu_sh_amt[iid]     = bic_amt;
                            c->alu_sh_side[iid]    = (uint8_t)k;
                            fused_bic = true;
                            break;
                        }
                    }
                    if (fused_bic) continue;
                }

                /* Try shifted/rotated second operand (both sides if commutative, RHS only for SUB).
                 * Allow up to 4 uses (including cross-block shifts whose SSA source dominates)
                 * and eliminate the standalone shift/rotate once all uses fuse; revert any
                 * partial multi-use shift/rotate fusion below so we never duplicate shifts. */
                uint32_t ntry = (inst->op == PIR_OP_SUB) ? 1u : 2u;
                for (uint32_t step = 0u; step < ntry; ++step) {
                    uint32_t k = 1u - step;
                    PirValueId sv = inst->operands[k].u.val;
                    PirInstId siid = c->val_def_inst[sv];
                    if (siid == PIR_INVALID_ID ||
                        c->val_uses[sv] == 0u || c->val_uses[sv] > 4u ||
                        c->inst_fused[siid] || c->is_fusion_root[siid]) {
                        continue;
                    }
                    uint8_t sh_kind = 0u;
                    uint32_t sh_amt = 0u;
                    bool is_multi = (c->val_uses[sv] > 1u);
                    PirInstId extra_fuse_iid = PIR_INVALID_ID;
                    if (aw == 4u && c->rot_or_amt[siid] != 0u) {
                        sh_kind = 4u; /* ror */
                        sh_amt  = c->rot_or_amt[siid];
                    } else {
                        const PirInst *sh_in = &fn->insts.data[siid];
                        /* Unwrap redundant mask `and(shl(x, k), mask)` when x is known zext-8/16
                         * and mask covers all shifted bits (e.g. `((uint32_t)b << 8) & 0xff00`). */
                        if (aw == 4u && !is_multi && sh_in->op == PIR_OP_AND &&
                            sh_in->operand_count == 2u && t2_val_width(sh_in->ty) == 4u) {
                            uint32_t mask_v = 0u;
                            PirValueId sh_v = PIR_INVALID_ID;
                            if (sh_in->operands[0].kind == PIR_OPER_VAL &&
                                t2_eval_const_u32(c, &sh_in->operands[1], &mask_v)) {
                                sh_v = sh_in->operands[0].u.val;
                            } else if (sh_in->operands[1].kind == PIR_OPER_VAL &&
                                       t2_eval_const_u32(c, &sh_in->operands[0], &mask_v)) {
                                sh_v = sh_in->operands[1].u.val;
                            }
                            if (sh_v != PIR_INVALID_ID && c->val_uses[sh_v] == 1u) {
                                PirInstId sh2_iid = c->val_def_inst[sh_v];
                                if (sh2_iid != PIR_INVALID_ID && !c->inst_fused[sh2_iid] &&
                                    !c->is_fusion_root[sh2_iid]) {
                                    const PirInst *sh2 = &fn->insts.data[sh2_iid];
                                    uint32_t k_amt = 0u;
                                    if (sh2->op == PIR_OP_SHL && !(sh2->flags & PIR_FLAG_TRAP) &&
                                        t2_val_width(sh2->ty) == 4u &&
                                        sh2->operands[0].kind == PIR_OPER_VAL &&
                                        t2_eval_const_u32(c, &sh2->operands[1], &k_amt)) {
                                        k_amt &= 31u;
                                        bool red_8  = (k_amt >= 1u && k_amt <= 24u &&
                                                       t2_is_already_zext_subword(c, &sh2->operands[0], 1u) &&
                                                       (mask_v & (0xFFu << k_amt)) == (0xFFu << k_amt));
                                        bool red_16 = (k_amt >= 1u && k_amt <= 16u &&
                                                       t2_is_already_zext_subword(c, &sh2->operands[0], 2u) &&
                                                       (mask_v & (0xFFFFu << k_amt)) == (0xFFFFu << k_amt));
                                        if (red_8 || red_16) {
                                            sh_kind        = 1u; /* lsl */
                                            sh_amt         = k_amt;
                                            extra_fuse_iid = sh2_iid;
                                        }
                                    }
                                }
                            }
                        }
                        if (sh_kind == 0u) {
                            uint32_t allowed = (aw == 4u)
                                ? (PIR_ISEL_SH_LSL | PIR_ISEL_SH_LSR | PIR_ISEL_SH_ASR | PIR_ISEL_SH_ROR)
                                : (PIR_ISEL_SH_LSL | PIR_ISEL_SH_LSR);
                            PirIselShiftMatch sm;
                            PirBlockId def_b = c->val_def_blk[sv];
                            if (pir_isel_match_const_shift_operand(fn, c->val_uses, c->inst_fused,
                                                                   c->is_fusion_root, false, def_b,
                                                                   &inst->operands[k], inst->ty,
                                                                   4u, allowed, &sm)) {
                                if (sm.kind == PIR_ISEL_SHIFT_ROR) {
                                    sh_kind = 4u;
                                    sh_amt  = sm.amount;
                                } else if (aw == 4u || sm.kind == PIR_ISEL_SHIFT_LSL ||
                                           (sm.kind == PIR_ISEL_SHIFT_LSR &&
                                            t2_is_already_zext_subword(c, &sm.src_op, aw))) {
                                    sh_kind = (uint8_t)sm.kind;
                                    sh_amt  = sm.amount;
                                }
                            }
                        }
                    }
                    if (sh_kind != 0u) {
                        if (is_multi) {
                            if (inst->operands[1u - k].u.val == sv) continue;
                            rot_fused_uses[siid]++;
                            if (rot_fused_uses[siid] == c->val_uses[sv]) {
                                c->inst_fused[siid] = 1u;
                            }
                        } else {
                            c->inst_fused[siid] = 1u;
                            if (extra_fuse_iid != PIR_INVALID_ID) {
                                c->inst_fused[extra_fuse_iid] = 1u;
                            }
                        }
                        c->is_fusion_root[iid] = 1u;
                        c->alu_sh_op[iid]      = sh_kind;
                        c->alu_sh_amt[iid]     = (uint8_t)sh_amt;
                        c->alu_sh_side[iid]    = (uint8_t)k;
                        break;
                    }
                }
            }
        }
        /* Revert partial multi-use shift/rotate fusions where the standalone producer wasn't eliminated. */
        for (uint32_t iid = 0u; iid < ni; ++iid) {
            if (c->alu_sh_op[iid] < 1u || c->alu_sh_op[iid] > 4u) continue;
            const PirInst *inst = &fn->insts.data[iid];
            if (inst->op == PIR_OP_PTR_ADD) continue;
            PirInstId siid = c->val_def_inst[inst->operands[c->alu_sh_side[iid]].u.val];
            if (siid != PIR_INVALID_ID && !c->inst_fused[siid]) {
                c->alu_sh_op[iid]      = 0u;
                c->alu_sh_amt[iid]     = 0u;
                c->alu_sh_side[iid]    = 0u;
                c->is_fusion_root[iid] = 0u;
            }
        }
        free(rot_fused_uses);
    } else {
        /* Thumb-1 supports native 16-bit `bics Rdn, Rm` for unshifted reg-reg AND(x, ~y). */
        for (uint32_t b = 0u; b < nb; ++b) {
            const PirBlock *blk = &fn->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                PirInstId iid = blk->insts.data[j];
                const PirInst *inst = &fn->insts.data[iid];
                uint8_t aw = t2_val_width(inst->ty);
                if (inst->op != PIR_OP_AND || c->inst_fused[iid] || c->is_fusion_root[iid] ||
                    (aw != 1u && aw != 2u && aw != 4u) ||
                    inst->operands[0].kind != PIR_OPER_VAL ||
                    inst->operands[1].kind != PIR_OPER_VAL) {
                    continue;
                }
                for (uint32_t step = 0u; step < 2u; ++step) {
                    uint32_t k = 1u - step;
                    PirInstId xiid = PIR_INVALID_ID;
                    PirOperand not_src;
                    if (pir_isel_match_bitnot_operand(fn, c->val_uses, c->inst_fused,
                                                      c->is_fusion_root, false, b,
                                                      &inst->operands[k], inst->ty,
                                                      &xiid, &not_src) &&
                        not_src.kind == PIR_OPER_VAL) {
                        c->inst_fused[xiid]    = 1u;
                        c->is_fusion_root[iid] = 1u;
                        c->alu_sh_op[iid]      = 5u;
                        c->alu_sh_amt[iid]     = 0u;
                        c->alu_sh_side[iid]    = (uint8_t)k;
                        break;
                    }
                }
            }
        }
    }

    free(ptr_folded);
    free(val_is_base);
    free(shl_folded);
    free(cmp_sel_cnt);
}

static void emit_trap_if_z(T2ISelCtx *c, MVReg cond, uint32_t loc) {
    uint32_t trap_mb = mfunc_new_block(c->mf, NULL);
    uint32_t cont_mb = mfunc_new_block(c->mf, NULL);
    emit(c, minst_make_2(MI_T2_BR_Z, 4u, loc, mop_vreg_use(cond), mop_block(trap_mb)));
    emit(c, minst_make_1(MI_T2_B, 4u, loc, mop_block(cont_mb)));
    mfunc_add_edge(c->mf, c->cur_mblk, trap_mb);
    mfunc_add_edge(c->mf, c->cur_mblk, cont_mb);
    c->cur_mblk = trap_mb;
    emit(c, minst_make(MI_T2_TRAP, 4u, loc));
    c->cur_mblk = cont_mb;
}

static void emit_trap_if_cmpi(T2ISelCtx *c, MCond cc, MVReg lhs, uint32_t imm, uint32_t loc) {
    uint32_t trap_mb = mfunc_new_block(c->mf, NULL);
    uint32_t cont_mb = mfunc_new_block(c->mf, NULL);
    emit(c, minst_make_4(MI_T2_BCI, 4u, loc,
        mop_vreg_use(lhs), mop_imm((int64_t)(int32_t)imm), mop_cond(cc), mop_block(trap_mb)));
    emit(c, minst_make_1(MI_T2_B, 4u, loc, mop_block(cont_mb)));
    mfunc_add_edge(c->mf, c->cur_mblk, trap_mb);
    mfunc_add_edge(c->mf, c->cur_mblk, cont_mb);
    c->cur_mblk = trap_mb;
    emit(c, minst_make(MI_T2_TRAP, 4u, loc));
    c->cur_mblk = cont_mb;
}

static void emit_trap_if_nz(T2ISelCtx *c, MVReg cond, uint32_t loc) {
    uint32_t trap_mb = mfunc_new_block(c->mf, NULL);
    uint32_t cont_mb = mfunc_new_block(c->mf, NULL);

    emit(c, minst_make_2(MI_T2_BR_NZ, 4u, loc, mop_vreg_use(cond), mop_block(trap_mb)));

    emit(c, minst_make_1(MI_T2_B, 4u, loc, mop_block(cont_mb)));

    mfunc_add_edge(c->mf, c->cur_mblk, trap_mb);
    mfunc_add_edge(c->mf, c->cur_mblk, cont_mb);

    c->cur_mblk = trap_mb;
    emit(c, minst_make(MI_T2_TRAP, 4u, loc));

    c->cur_mblk = cont_mb;
}

static void emit_trap_if_cmp(T2ISelCtx *c, MCond cc, MVReg lhs, MVReg rhs, uint32_t loc) {
    uint32_t trap_mb = mfunc_new_block(c->mf, NULL);
    uint32_t cont_mb = mfunc_new_block(c->mf, NULL);

    emit(c, minst_make_4(MI_T2_BC, 4u, loc,
        mop_vreg_use(lhs), mop_vreg_use(rhs), mop_cond(cc), mop_block(trap_mb)));

    emit(c, minst_make_1(MI_T2_B, 4u, loc, mop_block(cont_mb)));

    mfunc_add_edge(c->mf, c->cur_mblk, trap_mb);
    mfunc_add_edge(c->mf, c->cur_mblk, cont_mb);

    c->cur_mblk = trap_mb;
    emit(c, minst_make(MI_T2_TRAP, 4u, loc));

    c->cur_mblk = cont_mb;
}

/* =========================================================================
 * AAPCS32 / AAPCS32-VFP Argument Placement Planner (Shared: Entry & Calls)
 * ========================================================================= */

typedef struct {
    int8_t  gp_reg;     /* 0..3 if GP arg (or lo word of variadic f64), else -1 */
    int8_t  gp_reg_hi;  /* 1 or 3 for variadic/soft f64 in GP reg pair, else -1 */
    int8_t  vfp_s;      /* 0..15 for hard-float non-variadic f32/f64 (f64 uses even), else -1 */
    int64_t soff;       /* Non-negative stack byte offset if on stack, else -1 */
    uint8_t byte_size;  /* 4 or 8 */
} T2ArgLoc;

static uint64_t t2_plan_args(uint32_t n, bool is_variadic, bool has_hw_fp,
                             const bool *is_fp, const uint8_t *widths,
                             const uint32_t *stk_aligns, const bool *force_stack,
                             const uint8_t *group_words, T2ArgLoc *locs,
                             uint32_t *out_gp_used, uint64_t *out_raw_stk) {
    uint32_t gp_used = 0u;
    uint32_t s_mask  = 0u;
    bool     vfp_spilled = false;
    uint64_t stk_off = 0u;

    for (uint32_t i = 0u; i < n; ) {
        locs[i].gp_reg    = -1;
        locs[i].gp_reg_hi = -1;
        locs[i].vfp_s     = -1;
        locs[i].soff      = -1;
        locs[i].byte_size = (widths[i] == 8u) ? 8u : 4u;

        bool use_vfp = has_hw_fp && !is_variadic && is_fp[i] && (!force_stack || !force_stack[i]);
        if (use_vfp) {
            uint32_t gw = (group_words && group_words[i] >= 2u && i + group_words[i] <= n)
                          ? (uint32_t)group_words[i] : 1u;
            uint32_t slots_per = (widths[i] == 8u) ? 2u : 1u;
            uint32_t tot_slots = gw * slots_per;
            int8_t found_s = -1;
            if (!vfp_spilled && tot_slots <= 16u) {
                uint32_t need = (1u << tot_slots) - 1u;
                for (uint32_t s = 0u; s + tot_slots <= 16u; s += slots_per) {
                    if ((s_mask & (need << s)) == 0u) {
                        s_mask |= (need << s);
                        found_s = (int8_t)s;
                        break;
                    }
                }
            }
            if (found_s >= 0) {
                for (uint32_t k = 0u; k < gw; ++k) {
                    locs[i + k].gp_reg    = -1;
                    locs[i + k].gp_reg_hi = -1;
                    locs[i + k].vfp_s     = (int8_t)((uint32_t)found_s + k * slots_per);
                    locs[i + k].soff      = -1;
                    locs[i + k].byte_size = (widths[i + k] == 8u) ? 8u : 4u;
                }
            } else {
                vfp_spilled = true;
                uint64_t al = (slots_per == 2u) ? 8u : 4u;
                stk_off = (stk_off + al - 1u) & ~(al - 1u);
                for (uint32_t k = 0u; k < gw; ++k) {
                    uint64_t sz = (widths[i + k] == 8u) ? 8u : 4u;
                    locs[i + k].gp_reg    = -1;
                    locs[i + k].gp_reg_hi = -1;
                    locs[i + k].vfp_s     = -1;
                    locs[i + k].soff      = (int64_t)stk_off;
                    locs[i + k].byte_size = (uint8_t)sz;
                    stk_off += sz;
                }
            }
            i += gw;
            continue;
        }

        if (has_hw_fp && is_fp[i] && !is_variadic && force_stack && force_stack[i]) {
            /* Spilled HFA elements forced directly to stack without consuming GP regs.
             * Per AAPCS32-VFP §6.1.2.1, once any CPRC spills to stack, no later FP arg
             * may backfill remaining VFP registers. */
            vfp_spilled = true;
            uint64_t sz = (widths[i] == 8u) ? 8u : 4u;
            uint64_t al = (stk_aligns && stk_aligns[i] >= 8u) ? 8u : sz;
            stk_off = (stk_off + al - 1u) & ~(al - 1u);
            locs[i].soff = (int64_t)stk_off;
            stk_off += sz;
            i++;
            continue;
        }

        /* GP (or variadic/soft-float FP) argument */
        bool need_al8 = (widths[i] == 8u) || (stk_aligns && stk_aligns[i] >= 8u);
        bool fstk = (force_stack && force_stack[i]);

        if (!fstk && widths[i] == 8u) {
            /* 8-byte scalar (variadic f64): even GP pair r0:r1 or r2:r3, else 8B stack */
            if ((gp_used & 1u) != 0u) gp_used++;
            if (gp_used + 2u <= 4u) {
                locs[i].gp_reg    = (int8_t)gp_used;
                locs[i].gp_reg_hi = (int8_t)(gp_used + 1u);
                gp_used += 2u;
                i++;
                continue;
            }
            gp_used = 4u;
        } else if (!fstk) {
            if (need_al8 && (gp_used & 1u) != 0u) gp_used++;
            if (gp_used < 4u) {
                /* For 8B-aligned split i64 (two consecutive i32s where first has stk_align=8),
                 * ensure we never split across r3 + stack (round to stack if gp_used == 3). */
                locs[i].gp_reg = (int8_t)gp_used;
                gp_used++;
                i++;
                continue;
            }
        }

        gp_used = 4u;
        uint64_t sz = (widths[i] == 8u) ? 8u : 4u;
        uint64_t al = need_al8 ? 8u : 4u;
        stk_off = (stk_off + al - 1u) & ~(al - 1u);
        locs[i].soff = (int64_t)stk_off;
        stk_off += sz;
        i++;
    }

    if (out_gp_used) *out_gp_used = gp_used;
    if (out_raw_stk) *out_raw_stk = stk_off;
    return (stk_off + 7u) & ~UINT64_C(7);
}

/* =========================================================================
 * Block-Parameter Parallel Copies & Edge Splitting
 * ========================================================================= */

static MVReg mat_op_cb(void *ctx, const PirOperand *op, uint32_t loc) {
    return mat_op((T2ISelCtx *)ctx, op, loc);
}

static void emit_branch_pcopy(T2ISelCtx *c, const PirBranchTarget *bt, uint32_t loc) {
    pir_isel_emit_branch_pcopy(c->mf, c->fn, c->cur_mblk, c->val_vreg, bt, loc, mat_op_cb, c);
}

static void emit_branch_pcopy_skip(T2ISelCtx *c, const PirBranchTarget *bt,
                                   uint32_t skip_pi, uint32_t loc) {
    const PirBlock *dst_b = &c->fn->blocks.data[bt->target];
    uint32_t n = bt->arg_count;
    if (n == 0u || dst_b->params.len == 0u) return;
    if (skip_pi >= n) {
        emit_branch_pcopy(c, bt, loc);
        return;
    }
    if (n == 1u && skip_pi == 0u) return;
    MPCopyEntry *ents = (MPCopyEntry *)malloc((size_t)n * sizeof(MPCopyEntry));
    if (!ents) abort();
    uint32_t m = 0u;
    for (uint32_t k = 0u; k < n && k < dst_b->params.len; ++k) {
        if (k == skip_pi) continue;
        PirValueId pv = dst_b->params.data[k];
        MVReg dst = c->val_vreg[pv];
        MVReg src = mat_op(c, &bt->args[k], loc);
        if (dst == src) continue;
        memset(&ents[m], 0, sizeof(ents[m]));
        ents[m].dst        = dst;
        ents[m].src_is_imm = false;
        ents[m].src        = src;
        ents[m].rclass     = c->mf->vregs.data[dst].rclass;
        ents[m].byte_size  = c->mf->vregs.data[dst].byte_size;
        ++m;
    }
    if (m > 0u) {
        uint32_t pid = mfunc_add_pcopy(c->mf, ents, m);
        MInst pc = minst_make(MI_PCOPY, 4u, loc);
        pc.aux_id = pid;
        emit(c, pc);
    }
    free(ents);
}

static uint32_t resolve_edge_target(T2ISelCtx *c, const PirBranchTarget *bt, uint32_t loc) {
    return pir_isel_resolve_edge_target(c->mf, c->fn, c->blk_map, &c->cur_mblk,
                                        c->val_vreg, bt, MI_T2_B, loc, mat_op_cb, c);
}

/* =========================================================================
 * Calls (Direct, Indirect, Multi-Reg Returns, VFP s0..s15 Packing)
 * ========================================================================= */

static uint32_t t2_ptr_known_align(const T2ISelCtx *c, const PirOperand *op) {
    PirPtrInfo info = pir_alias_decompose(c->fn, *op, 4u);
    uint32_t base_al = 1u;
    if (info.kind == PIR_PTR_ALLOCA && info.obj_id < c->fn->insts.len) {
        const PirInst *al = &c->fn->insts.data[info.obj_id];
        if (al->op == PIR_OP_ALLOCA_PTR && c->alloca_slot &&
            c->alloca_slot[info.obj_id] != UINT32_MAX) {
            uint32_t sa = c->mf->slots.data[c->alloca_slot[info.obj_id]].align;
            if (sa >= 2u && (sa & (sa - 1u)) == 0u) {
                base_al = (sa > 8u) ? 8u : sa;
            }
        } else if (al->op == PIR_OP_ALLOCA_DYN) {
            base_al = 8u;
        }
    } else if (info.kind == PIR_PTR_GLOBAL && info.global_name && c->mod) {
        uint32_t gid = pir_mod_find_global_by_name(c->mod, info.global_name, info.obj_id, NULL);
        if (gid != PIR_INVALID_ID && gid < c->mod->globals.len) {
            uint32_t ga = c->mod->globals.data[gid].align;
            if (ga >= 2u && (ga & (ga - 1u)) == 0u) {
                base_al = (ga > 8u) ? 8u : ga;
            }
        }
    }
    if (base_al <= 1u) return 1u;
    if (!info.has_offset) {
        if (info.stride <= 1u) return 1u;
        uint64_t sal = info.stride & (UINT64_C(0) - info.stride);
        if (sal < (uint64_t)base_al) base_al = (uint32_t)sal;
    }
    if (info.offset != 0) {
        uint64_t ob  = (uint64_t)info.offset;
        uint64_t oal = ob & (UINT64_C(0) - ob);
        if (oal < (uint64_t)base_al) base_al = (uint32_t)oal;
    }
    return base_al;
}

static bool try_inline_t2_mem_call(T2ISelCtx *c, const PirInst *inst, uint32_t loc) {
    if (inst->op != PIR_OP_CALL || inst->operand_count != 4u ||
        inst->results[1] != PIR_INVALID_ID ||
        inst->operands[0].kind != PIR_OPER_SYM || !inst->operands[0].u.sym.name ||
        inst->operands[0].u.sym.offset != 0) {
        return false;
    }
    const char *name = inst->operands[0].u.sym.name;
    bool is_cpy = (strcmp(name, "memcpy") == 0);
    bool is_mov = (strcmp(name, "memmove") == 0);
    bool is_set = (strcmp(name, "memset") == 0);
    if (!is_cpy && !is_mov && !is_set) return false;
    uint32_t n = 0u;
    if (!t2_eval_const_u32(c, &inst->operands[3], &n)) return false;
    uint32_t fill_v = 0u;
    if (is_set && !t2_eval_const_u32(c, &inst->operands[2], &fill_v)) return false;

    uint8_t max_cw = 4u;
    if (!pir_arm_has_unaligned(c->target)) {
        /* ARMv6-M (Thumb-1 / Cortex-M0) traps on unaligned 16/32-bit loads & stores:
         * only emit 32-bit / 16-bit chunks when proven aligned by base + offset/stride. */
        uint32_t dst_al = t2_ptr_known_align(c, &inst->operands[1]);
        uint32_t min_al = dst_al;
        if (!is_set) {
            uint32_t src_al = t2_ptr_known_align(c, &inst->operands[2]);
            if (src_al < min_al) min_al = src_al;
        }
        max_cw = (min_al >= 4u) ? 4u : (min_al >= 2u) ? 2u : 1u;
    }

    bool mov_disjoint = false;
    if (is_mov && n > 0u && c->mod &&
        pir_alias_query_mod(c->mod, c->fn, inst->operands[1], n,
                            inst->operands[2], n, 4u) == PIR_ALIAS_NO) {
        mov_disjoint = true;
    }

    uint32_t max_n = 0u;
    if (is_set || is_cpy || mov_disjoint) {
        max_n = (max_cw == 4u) ? 24u : (max_cw == 2u) ? 12u : 8u;
    } else {
        /* Overlapping memmove loads all chunks into vregs before storing (<= 8 chunks). */
        max_n = (max_cw == 4u) ? 16u : 8u;
    }
    if (n > max_n) return false;

    MVReg dst = mat_op(c, &inst->operands[1], loc);
    if (is_set) {
        if (n > 0u) {
            uint32_t b = fill_v & 0xFFu;
            uint32_t word_val = (max_cw >= 4u && n >= 4u) ? (b * 0x01010101u)
                              : (max_cw >= 2u && n >= 2u) ? ((b << 8u) | b) : b;
            MVReg fv = (c->target->arch == PIR_ARCH_THUMB1)
                       ? mat_t1_imm(c, word_val, loc) : new_gp(c);
            if (c->target->arch != PIR_ARCH_THUMB1) {
                emit_li(c, fv, word_val, loc);
            }
            uint32_t off = 0u;
            while (off < n) {
                uint8_t cw = (max_cw >= 4u && n - off >= 4u) ? 4u
                           : (max_cw >= 2u && n - off >= 2u) ? 2u : 1u;
                emit(c, minst_make_3(MI_T2_ST, cw, loc,
                    mop_vreg_use(fv), mop_vreg_use(dst), mop_imm((int64_t)off)));
                off += cw;
            }
        }
    } else {
        MVReg src = mat_op(c, &inst->operands[2], loc);
        if (n > 0u) {
            if (is_cpy || mov_disjoint) {
                uint32_t off = 0u;
                while (off < n) {
                    uint8_t cw = (max_cw >= 4u && n - off >= 4u) ? 4u
                               : (max_cw >= 2u && n - off >= 2u) ? 2u : 1u;
                    MVReg t = new_gp(c);
                    MInst ld = minst_make_3(MI_T2_LD, cw, loc,
                        mop_vreg_def(t), mop_vreg_use(src), mop_imm((int64_t)off));
                    ld.is_signed = false;
                    emit(c, ld);
                    emit(c, minst_make_3(MI_T2_ST, cw, loc,
                        mop_vreg_use(t), mop_vreg_use(dst), mop_imm((int64_t)off)));
                    off += cw;
                }
            } else {
                /* memmove: load all chunks before storing so overlapping regions are safe. */
                MVReg vals[8];
                uint8_t cws[8];
                uint32_t offs[8];
                uint32_t nc = 0u, off = 0u;
                while (off < n && nc < 8u) {
                    uint8_t cw = (max_cw >= 4u && n - off >= 4u) ? 4u
                               : (max_cw >= 2u && n - off >= 2u) ? 2u : 1u;
                    vals[nc] = new_gp(c);
                    cws[nc]  = cw;
                    offs[nc] = off;
                    MInst ld = minst_make_3(MI_T2_LD, cw, loc,
                        mop_vreg_def(vals[nc]), mop_vreg_use(src), mop_imm((int64_t)off));
                    ld.is_signed = false;
                    emit(c, ld);
                    off += cw;
                    nc++;
                }
                for (uint32_t k = 0u; k < nc; ++k) {
                    emit(c, minst_make_3(MI_T2_ST, cws[k], loc,
                        mop_vreg_use(vals[k]), mop_vreg_use(dst), mop_imm((int64_t)offs[k])));
                }
            }
        }
    }
    if (inst->results[0] != PIR_INVALID_ID) {
        emit_copy(c, c->val_vreg[inst->results[0]], dst, 4u, loc);
    }
    return true;
}

static void isel_call(T2ISelCtx *c, const PirInst *inst, uint32_t loc) {
    if (try_inline_t2_mem_call(c, inst, loc)) return;
    c->mf->has_calls = true;
    PirCallSigInfo csig;
    pir_isel_collect_call_sig(c->mod, inst, &csig);
    bool is_ind                       = csig.is_ind;
    bool is_variadic                  = csig.is_variadic;
    const PirParamDecl *callee_params = csig.params;
    uint32_t callee_param_count       = csig.param_count;

    uint32_t nargs = (inst->operand_count > 1u) ? (inst->operand_count - 1u) : 0u;
    MVReg    *arg_v   = nargs ? (MVReg *)calloc(nargs, sizeof(MVReg)) : NULL;
    bool     *arg_fp  = nargs ? (bool *)calloc(nargs, sizeof(bool)) : NULL;
    uint8_t  *arg_w   = nargs ? (uint8_t *)calloc(nargs, sizeof(uint8_t)) : NULL;
    uint32_t *arg_al  = nargs ? (uint32_t *)calloc(nargs, sizeof(uint32_t)) : NULL;
    bool     *arg_fs  = nargs ? (bool *)calloc(nargs, sizeof(bool)) : NULL;
    uint8_t  *arg_gw  = nargs ? (uint8_t *)calloc(nargs, sizeof(uint8_t)) : NULL;
    T2ArgLoc *locs    = nargs ? (T2ArgLoc *)calloc(nargs, sizeof(T2ArgLoc)) : NULL;
    if (nargs && (!arg_v || !arg_fp || !arg_w || !arg_al || !arg_fs || !arg_gw || !locs)) abort();

    for (uint32_t i = 0u; i < nargs; ++i) {
        const PirOperand *aop = &inst->operands[1u + i];
        arg_fp[i] = pir_isel_is_fp_type(aop->type);
        arg_w[i]  = t2_val_width(aop->type);

        uint32_t pi = i;
        uint32_t al = aop->call_stack_align;
        if (al == 0u && callee_params && pi < callee_param_count) al = callee_params[pi].abi_stack_align;
        arg_al[i] = al;

        bool fs = aop->call_force_stack ||
                  (callee_params && pi < callee_param_count && callee_params[pi].abi_force_stack);
        arg_fs[i] = fs;

        uint8_t gw = aop->call_group_words;
        if (gw == 0u && callee_params && pi < callee_param_count) gw = callee_params[pi].abi_group_words;
        arg_gw[i] = gw;

        /* Extend i8/i16 args on C calls according to signext/zeroext (default zeroext). */
        if (!arg_fp[i] && arg_w[i] < 4u) {
            bool sext = (callee_params && pi < callee_param_count &&
                         (callee_params[pi].attrs & PIR_PATTR_SIGNEXT) != 0u);
            arg_v[i] = mat_ext(c, aop, arg_w[i], sext, loc);
            arg_w[i] = 4u;
        } else {
            arg_v[i] = mat_op(c, aop, loc);
        }
    }

    uint64_t out_bytes = t2_plan_args(nargs, is_variadic, c->target->caps.has_hw_fp,
                                      arg_fp, arg_w, arg_al, arg_fs, arg_gw, locs, NULL, NULL);
    if (out_bytes > c->mf->max_out_args_bytes) c->mf->max_out_args_bytes = out_bytes;

    if (out_bytes > 0u) {
        emit(c, minst_make_1(MI_CALL_ADJ_DOWN, 4u, loc, mop_imm((int64_t)out_bytes)));
    }

    /* Emit outgoing stack arg stores first. */
    for (uint32_t i = 0u; i < nargs; ++i) {
        if (locs[i].soff < 0) continue;
        emit(c, minst_make_2(MI_STORE_OUTARG, locs[i].byte_size, loc,
            mop_vreg_use(arg_v[i]), mop_imm(locs[i].soff)));
    }

    MVReg ind_v = MVREG_NONE;
    if (is_ind) {
        ind_v = mat_op(c, &inst->operands[0], loc);
    }

    /* Build parallel copy entries for GP (r0..r3) and VFP (d0..d7) register args. */
    MPCopyEntry *ents = (MPCopyEntry *)calloc(nargs * 2u + 8u, sizeof(MPCopyEntry));
    if (!ents) abort();
    uint32_t nents = 0u;

    /* 1. GP register arguments (including variadic f32/f64 converted to GP!) */
    for (uint32_t i = 0u; i < nargs; ++i) {
        if (locs[i].gp_reg < 0) continue;
        if (arg_fp[i] && arg_w[i] == 8u && locs[i].gp_reg_hi >= 0) {
            MVReg lo_g = new_gp(c), hi_g = new_gp(c);
            MInst mv = minst_make_3(MI_T2_VMOV_D2G, 8u, loc,
                mop_vreg_def(lo_g), mop_vreg_def(hi_g), mop_vreg_use(arg_v[i]));
            emit(c, mv);

            MVReg f0 = new_gp(c); c->mf->vregs.data[f0].fixed_preg = T2_GP((uint32_t)locs[i].gp_reg);
            MVReg f1 = new_gp(c); c->mf->vregs.data[f1].fixed_preg = T2_GP((uint32_t)locs[i].gp_reg_hi);
            ents[nents].dst = f0; ents[nents].src = lo_g; ents[nents].rclass = MREG_CLASS_GP; ents[nents].byte_size = 4u; nents++;
            ents[nents].dst = f1; ents[nents].src = hi_g; ents[nents].rclass = MREG_CLASS_GP; ents[nents].byte_size = 4u; nents++;
        } else if (arg_fp[i] && arg_w[i] == 4u) {
            MVReg g = new_gp(c);
            emit(c, minst_make_2(MI_T2_VMOV_S2G, 4u, loc, mop_vreg_def(g), mop_vreg_use(arg_v[i])));

            MVReg f0 = new_gp(c); c->mf->vregs.data[f0].fixed_preg = T2_GP((uint32_t)locs[i].gp_reg);
            ents[nents].dst = f0; ents[nents].src = g; ents[nents].rclass = MREG_CLASS_GP; ents[nents].byte_size = 4u; nents++;
        } else {
            MVReg f0 = new_gp(c); c->mf->vregs.data[f0].fixed_preg = T2_GP((uint32_t)locs[i].gp_reg);
            ents[nents].dst = f0; ents[nents].src = arg_v[i]; ents[nents].rclass = MREG_CLASS_GP; ents[nents].byte_size = 4u; nents++;
        }
    }

    /* 2. VFP register arguments: group by d0..d7 and pack any even+odd s-register pairs! */
    MVReg d_f64[8];
    MVReg d_s_lo[8], d_s_hi[8];
    for (uint32_t d = 0u; d < 8u; ++d) {
        d_f64[d] = MVREG_NONE;
        d_s_lo[d] = MVREG_NONE;
        d_s_hi[d] = MVREG_NONE;
    }
    for (uint32_t i = 0u; i < nargs; ++i) {
        if (locs[i].vfp_s < 0) continue;
        uint32_t s = (uint32_t)locs[i].vfp_s;
        uint32_t d = s / 2u;
        if (arg_w[i] == 8u) {
            d_f64[d] = arg_v[i];
        } else if ((s & 1u) == 0u) {
            d_s_lo[d] = arg_v[i];
        } else {
            d_s_hi[d] = arg_v[i];
        }
    }
    for (uint32_t d = 0u; d < 8u; ++d) {
        if (d_f64[d] != MVREG_NONE) {
            MVReg fd = new_fp(c, 8u); c->mf->vregs.data[fd].fixed_preg = T2_D(d);
            ents[nents].dst = fd; ents[nents].src = d_f64[d]; ents[nents].rclass = MREG_CLASS_FP; ents[nents].byte_size = 8u; nents++;
        } else if (d_s_hi[d] != MVREG_NONE) {
            MVReg lo_v = (d_s_lo[d] != MVREG_NONE) ? d_s_lo[d] : d_s_hi[d];
            MVReg pk = new_fp(c, 8u);
            emit(c, minst_make_3(MI_T2_PACK_S2, 8u, loc,
                mop_vreg_def_ec(pk), mop_vreg_use(lo_v), mop_vreg_use(d_s_hi[d])));

            MVReg fd = new_fp(c, 8u); c->mf->vregs.data[fd].fixed_preg = T2_D(d);
            ents[nents].dst = fd; ents[nents].src = pk; ents[nents].rclass = MREG_CLASS_FP; ents[nents].byte_size = 8u; nents++;
        } else if (d_s_lo[d] != MVREG_NONE) {
            MVReg fd = new_fp(c, 4u); c->mf->vregs.data[fd].fixed_preg = T2_D(d);
            ents[nents].dst = fd; ents[nents].src = d_s_lo[d]; ents[nents].rclass = MREG_CLASS_FP; ents[nents].byte_size = 4u; nents++;
        }
    }

    if (nents > 0u) {
        uint32_t pid = mfunc_add_pcopy(c->mf, ents, nents);
        MInst pc = minst_make(MI_PCOPY, 4u, loc);
        pc.aux_id = pid;
        emit(c, pc);
    }
    free(ents);

    if (is_ind) {
        MInst ci = minst_make_1(MI_T2_CALL_IND, 4u, loc, mop_vreg_use(ind_v));
        ci.is_call  = true;
        emit(c, ci);
    } else {
        MInst cl = minst_make_1(MI_T2_CALL, 4u, loc,
            mop_sym(inst->operands[0].u.sym.name, 0, true, false, false));
        cl.is_call  = true;
        emit(c, cl);
    }
    t1_const_cache_inv(c);

    /* Capture return value(s) BEFORE restoring stack! */
    uint32_t rc = pir_inst_result_count(inst);
    if (rc >= 2u) {
        if (rc > 4u) rc = 4u;
        bool all_f32 = c->target->caps.has_hw_fp;
        for (uint32_t k = 0u; k < rc; ++k) {
            PirValueId rvid = pir_inst_result(inst, k);
            PirType rt = (rvid != PIR_INVALID_ID) ? c->fn->values.data[rvid].type : inst->ty;
            if (!(rt.kind == PIR_TYPE_SCALAR && rt.u.scalar == PIR_SCALAR_F32)) all_f32 = false;
        }
        if (all_f32) {
            /* HFA of 2..4 f32 returned in s0..s(rc-1) (packed in d0, d1)! */
            uint32_t nd = (rc + 1u) / 2u;
            MVReg raw_d[2] = { MVREG_NONE, MVREG_NONE };
            for (uint32_t d = 0u; d < nd; ++d) {
                raw_d[d] = new_fp(c, 8u);
                emit(c, minst_make_2(MI_COPY, 8u, loc, mop_vreg_def(raw_d[d]), mop_preg_use(T2_D(d))));
            }
            for (uint32_t k = 0u; k < rc; ++k) {
                PirValueId rvid = pir_inst_result(inst, k);
                if (rvid == PIR_INVALID_ID) continue;
                MVReg dst = c->val_vreg[rvid];
                MInst up = minst_make(MI_T2_UNPACK_S, 4u, loc);
                up.aux_width = (uint8_t)(k & 1u);
                up.op_count  = 2u;
                up.ops[0]    = mop_vreg_def(dst);
                up.ops[1]    = mop_vreg_use(raw_d[k / 2u]);
                emit(c, up);
            }
        } else {
            /* 2..4 f64 in d0..d(rc-1), or 2..4 GP (i64 / structs / soft-float) in r0..r(rc-1). */
            uint32_t rg = 0u, rf = 0u;
            for (uint32_t k = 0u; k < rc; ++k) {
                PirValueId rvid = pir_inst_result(inst, k);
                if (rvid == PIR_INVALID_ID) continue;
                PirType rt = c->fn->values.data[rvid].type;
                MVReg dst = c->val_vreg[rvid];
                if (pir_isel_is_fp_type(rt)) {
                    MPReg dp = T2_D(rf++);
                    if (c->mf->vregs.data[dst].hint_preg == MREG_NONE) {
                        c->mf->vregs.data[dst].hint_preg = dp;
                    }
                    emit(c, minst_make_2(MI_COPY, t2_val_width(rt), loc,
                        mop_vreg_def(dst), mop_preg_use(dp)));
                } else {
                    MPReg gp = T2_GP(rg++);
                    if (c->mf->vregs.data[dst].hint_preg == MREG_NONE) {
                        c->mf->vregs.data[dst].hint_preg = gp;
                    }
                    emit(c, minst_make_2(MI_COPY, 4u, loc,
                        mop_vreg_def(dst), mop_preg_use(gp)));
                }
            }
        }
    } else if (inst->results[0] != PIR_INVALID_ID) {
        MVReg dst = c->val_vreg[inst->results[0]];
        uint8_t rw = t2_val_width(inst->ty);
        if (pir_isel_is_fp_type(inst->ty)) {
            if (is_variadic || !c->target->caps.has_hw_fp) {
                if (rw == 8u) {
                    MVReg lo = new_gp(c), hi = new_gp(c);
                    emit(c, minst_make_2(MI_COPY, 4u, loc, mop_vreg_def(lo), mop_preg_use(T2_R0)));
                    emit(c, minst_make_2(MI_COPY, 4u, loc, mop_vreg_def(hi), mop_preg_use(T2_R1)));
                    emit(c, minst_make_3(MI_T2_VMOV_G2D, 8u, loc,
                        mop_vreg_def(dst), mop_vreg_use(lo), mop_vreg_use(hi)));
                } else {
                    MVReg g = new_gp(c);
                    emit(c, minst_make_2(MI_COPY, 4u, loc, mop_vreg_def(g), mop_preg_use(T2_R0)));
                    emit(c, minst_make_2(MI_T2_VMOV_G2S, 4u, loc, mop_vreg_def(dst), mop_vreg_use(g)));
                }
            } else {
                emit(c, minst_make_2(MI_COPY, rw, loc, mop_vreg_def(dst), mop_preg_use(T2_D(0))));
            }
        } else {
            emit(c, minst_make_2(MI_COPY, 4u, loc, mop_vreg_def(dst), mop_preg_use(T2_R0)));
        }
    }

    if (out_bytes > 0u) {
        emit(c, minst_make_1(MI_CALL_ADJ_UP, 4u, loc, mop_imm((int64_t)out_bytes)));
    }

    free(arg_v); free(arg_fp); free(arg_w); free(arg_al); free(arg_fs); free(arg_gw); free(locs);
}

/* =========================================================================
 * Integer Division & Remainder (Hardware Thumb-2 sdiv / udiv)
 * ========================================================================= */

typedef struct { uint32_t m; uint32_t s; bool add; } T2MagicU;
typedef struct { int32_t m; uint32_t s; } T2MagicS;

static T2MagicU t2_magic_u32(uint32_t d) {
    uint32_t p = 31u;
    bool add = false;
    uint32_t nc = UINT32_MAX - ((0u - d) % d);
    uint32_t q1 = 0x80000000u / nc;
    uint32_t r1 = 0x80000000u - q1 * nc;
    uint32_t q2 = 0x7FFFFFFFu / d;
    uint32_t r2 = 0x7FFFFFFFu - q2 * d;
    uint32_t delta;
    do {
        p++;
        if (r1 >= nc - r1) { q1 = 2u * q1 + 1u; r1 = 2u * r1 - nc; }
        else               { q1 = 2u * q1;      r1 = 2u * r1; }
        if (r2 + 1u >= d - r2) {
            if (q2 >= 0x7FFFFFFFu) add = true;
            q2 = 2u * q2 + 1u; r2 = 2u * r2 + 1u - d;
        } else {
            if (q2 >= 0x80000000u) add = true;
            q2 = 2u * q2;      r2 = 2u * r2 + 1u;
        }
        delta = d - 1u - r2;
    } while (p < 64u && (q1 < delta || (q1 == delta && r1 == 0u)));
    T2MagicU res = { q2 + 1u, p - 32u, add };
    return res;
}

static T2MagicS t2_magic_s32(int32_t d) {
    uint32_t ad  = (uint32_t)d;
    uint32_t t   = 0x80000000u;
    uint32_t anc = t - 1u - (t % ad);
    uint32_t p   = 31u;
    uint32_t q1  = 0x80000000u / anc;
    uint32_t r1  = 0x80000000u - q1 * anc;
    uint32_t q2  = 0x80000000u / ad;
    uint32_t r2  = 0x80000000u - q2 * ad;
    uint32_t delta;
    do {
        p++;
        q1 = 2u * q1; r1 = 2u * r1;
        if (r1 >= anc) { q1++; r1 -= anc; }
        q2 = 2u * q2; r2 = 2u * r2;
        if (r2 >= ad)  { q2++; r2 -= ad; }
        delta = ad - r2;
    } while (q1 < delta || (q1 == delta && r1 == 0u));
    T2MagicS res = { (int32_t)(q2 + 1u), p - 32u };
    return res;
}

static bool t2_try_isel_const_div_rem(T2ISelCtx *c, const PirInst *inst, uint32_t loc) {
    if (c->target->arch != PIR_ARCH_THUMB2) return false;
    uint32_t raw_d = 0u;
    if (!t2_try_eval_const_u32(c, &inst->operands[1], &raw_d)) return false;

    uint8_t w   = t2_val_width(inst->ty);
    bool is_s   = (inst->op == PIR_OP_DIV_S || inst->op == PIR_OP_REM_S);
    bool is_rem = (inst->op == PIR_OP_REM_S || inst->op == PIR_OP_REM_U);
    uint32_t d  = (w == 1u) ? (is_s ? (uint32_t)(int32_t)(int8_t)raw_d  : (raw_d & 0xFFu))
                : (w == 2u) ? (is_s ? (uint32_t)(int32_t)(int16_t)raw_d : (raw_d & 0xFFFFu))
                            : raw_d;
    if (d == 0u) return false;
    if (is_s && ((int32_t)d < 1)) return false; /* negative or INT_MIN: keep hw sdiv */

    MVReg dst = c->val_vreg[inst->results[0]];
    MVReg a   = mat_ext(c, &inst->operands[0], w, is_s, loc);

    if (d == 1u) {
        if (is_rem) emit_li(c, dst, 0u, loc);
        else        emit_copy(c, dst, a, 4u, loc);
        return true;
    }

    if ((d & (d - 1u)) == 0u) {
        uint32_t k = 0u, t = d;
        while ((t & 1u) == 0u) { k++; t >>= 1u; }
        if (!is_s) {
            if (is_rem) {
                emit(c, minst_make_3(MI_T2_ANDI, 4u, loc,
                    mop_vreg_def(dst), mop_vreg_use(a), mop_imm((int64_t)(d - 1u))));
            } else {
                emit(c, minst_make_3(MI_T2_LSRI, 4u, loc,
                    mop_vreg_def(dst), mop_vreg_use(a), mop_imm((int64_t)k)));
            }
            return true;
        }
        /* Signed power-of-2: d = 2^k, 1 <= k <= 30. */
        MVReg q = is_rem ? new_gp(c) : dst;
        MVReg adj = new_gp(c);
        if (k == 1u) {
            MInst ad = minst_make_3(MI_T2_ADD, 4u, loc,
                mop_vreg_def(adj), mop_vreg_use(a), mop_vreg_use(a));
            ad.aux_id = 2u; ad.aux_width = 31u; /* lsr #31 */
            emit(c, ad);
        } else {
            MVReg sgn = new_gp(c);
            emit(c, minst_make_3(MI_T2_ASRI, 4u, loc,
                mop_vreg_def(sgn), mop_vreg_use(a), mop_imm(31)));
            MInst ad = minst_make_3(MI_T2_ADD, 4u, loc,
                mop_vreg_def(adj), mop_vreg_use(a), mop_vreg_use(sgn));
            ad.aux_id = 2u; ad.aux_width = (uint8_t)(32u - k); /* lsr #(32-k) */
            emit(c, ad);
        }
        emit(c, minst_make_3(MI_T2_ASRI, 4u, loc,
            mop_vreg_def(q), mop_vreg_use(adj), mop_imm((int64_t)k)));
        if (is_rem) {
            MInst sb = minst_make_3(MI_T2_SUB, 4u, loc,
                mop_vreg_def(dst), mop_vreg_use(a), mop_vreg_use(q));
            sb.aux_id = 1u; sb.aux_width = (uint8_t)k; /* lsl #k */
            emit(c, sb);
        }
        return true;
    }

    MVReg q = is_rem ? new_gp(c) : dst;
    if (!is_s) {
        T2MagicU mg = t2_magic_u32(d);
        MVReg mr = new_gp(c);
        emit_li(c, mr, mg.m, loc);
        MVReg hi  = (!mg.add && mg.s == 0u) ? q : new_gp(c);
        MInst mw = minst_make_4(MI_T2_MUL_WIDE, 4u, loc,
            mop_vreg_def(hi), mop_vreg_def(hi), mop_vreg_use(a), mop_vreg_use(mr));
        mw.is_signed = false;
        emit(c, mw);
        if (!mg.add) {
            if (mg.s > 0u) {
                emit(c, minst_make_3(MI_T2_LSRI, 4u, loc,
                    mop_vreg_def(q), mop_vreg_use(hi), mop_imm((int64_t)mg.s)));
            }
        } else {
            MVReg diff = new_gp(c);
            emit(c, minst_make_3(MI_T2_SUB, 4u, loc,
                mop_vreg_def(diff), mop_vreg_use(a), mop_vreg_use(hi)));
            MVReg avg = (mg.s > 1u) ? new_gp(c) : q;
            MInst ad = minst_make_3(MI_T2_ADD, 4u, loc,
                mop_vreg_def(avg), mop_vreg_use(hi), mop_vreg_use(diff));
            ad.aux_id = 2u; ad.aux_width = 1u; /* lsr #1 */
            emit(c, ad);
            if (mg.s > 1u) {
                emit(c, minst_make_3(MI_T2_LSRI, 4u, loc,
                    mop_vreg_def(q), mop_vreg_use(avg), mop_imm((int64_t)(mg.s - 1u))));
            }
        }
    } else {
        T2MagicS mg = t2_magic_s32((int32_t)d);
        MVReg mr = new_gp(c);
        emit_li(c, mr, (uint32_t)mg.m, loc);
        MVReg hi = new_gp(c);
        if (t2_has_dsp(c->target)) {
            MInst sm = minst_make_3(MI_T2_MUL, 4u, loc,
                mop_vreg_def(hi), mop_vreg_use(a), mop_vreg_use(mr));
            sm.aux_id = 1u; /* smmul (ARMv7E-M DSP) */
            emit(c, sm);
        } else {
            MInst mw = minst_make_4(MI_T2_MUL_WIDE, 4u, loc,
                mop_vreg_def(hi), mop_vreg_def(hi), mop_vreg_use(a), mop_vreg_use(mr));
            mw.is_signed = true;
            emit(c, mw);
        }
        MVReg cur = hi;
        if (mg.m < 0) {
            MVReg t2 = new_gp(c);
            emit(c, minst_make_3(MI_T2_ADD, 4u, loc,
                mop_vreg_def(t2), mop_vreg_use(cur), mop_vreg_use(a)));
            cur = t2;
        }
        if (mg.s > 0u) {
            MVReg t3 = new_gp(c);
            emit(c, minst_make_3(MI_T2_ASRI, 4u, loc,
                mop_vreg_def(t3), mop_vreg_use(cur), mop_imm((int64_t)mg.s)));
            cur = t3;
        }
        MInst fin = minst_make_3(MI_T2_ADD, 4u, loc,
            mop_vreg_def(q), mop_vreg_use(cur), mop_vreg_use(cur));
        fin.aux_id = 2u; fin.aux_width = 31u; /* lsr #31 */
        emit(c, fin);
    }

    if (is_rem) {
        MVReg dr = new_gp(c);
        emit_li(c, dr, d, loc);
        if (pir_arm_has_mls(c->target)) {
            emit(c, minst_make_4(MI_T2_MLS, 4u, loc,
                mop_vreg_def(dst), mop_vreg_use(q), mop_vreg_use(dr), mop_vreg_use(a)));
        } else {
            MVReg prod = new_gp(c);
            emit(c, minst_make_3(MI_T2_MUL, 4u, loc,
                mop_vreg_def(prod), mop_vreg_use(q), mop_vreg_use(dr)));
            emit(c, minst_make_3(MI_T2_SUB, 4u, loc,
                mop_vreg_def(dst), mop_vreg_use(a), mop_vreg_use(prod)));
        }
    }
    return true;
}

static void isel_div_rem(T2ISelCtx *c, const PirInst *inst, uint32_t loc) {
    if (t2_try_isel_const_div_rem(c, inst, loc)) return;
    uint8_t w = t2_val_width(inst->ty);
    bool is_s = (inst->op == PIR_OP_DIV_S || inst->op == PIR_OP_REM_S);
    bool is_rem = (inst->op == PIR_OP_REM_S || inst->op == PIR_OP_REM_U);
    MVReg dst = c->val_vreg[inst->results[0]];

    /* Soft-div targets: reuse quotient/remainder from the immediately preceding __aeabi_{i,u}divmod
     * in the same block when operands, signedness, width, and flags match! */
    if (!c->target->caps.has_hw_div &&
        c->t1_dm_valid && c->t1_dm_mblk == c->cur_mblk &&
        c->t1_dm_is_s == is_s && c->t1_dm_w == w && c->t1_dm_flags == inst->flags &&
        inst->operands[0].kind == PIR_OPER_VAL && inst->operands[1].kind == PIR_OPER_VAL &&
        inst->operands[0].u.val == c->t1_dm_a && inst->operands[1].u.val == c->t1_dm_b) {
        MVReg cached = is_rem ? c->t1_dm_r : c->t1_dm_q;
        if (cached != MVREG_NONE) {
            emit_copy(c, dst, cached, 4u, loc);
            return;
        }
    }

    MVReg a = mat_ext(c, &inst->operands[0], w, is_s, loc);
    MVReg b = mat_ext(c, &inst->operands[1], w, is_s, loc);

    MVReg is_min_m1 = MVREG_NONE;
    MVReg call_b = b;
    if (!(inst->flags & PIR_FLAG_UNSAFE)) {
        /* Guard against divide-by-zero (always trap). */
        emit_trap_if_z(c, b, loc);

        if (is_s) {
            uint32_t min_v = (w == 1u) ? 0xFFFFFF80u : (w == 2u) ? 0xFFFF8000u : 0x80000000u;
            MVReg eq_min = new_gp(c);
            emit(c, minst_make_4(MI_T2_CMPI_SET, 4u, loc,
                mop_vreg_def(eq_min), mop_vreg_use(a), mop_imm((int64_t)(int32_t)min_v), mop_cond(MCOND_EQ)));

            MVReg eq_m1 = new_gp(c);
            emit(c, minst_make_4(MI_T2_CMPI_SET, 4u, loc,
                mop_vreg_def(eq_m1), mop_vreg_use(b), mop_imm(-1), mop_cond(MCOND_EQ)));

            is_min_m1 = new_gp(c);
            emit(c, minst_make_3(MI_T2_AND, 4u, loc,
                mop_vreg_def(is_min_m1), mop_vreg_use(eq_min), mop_vreg_use(eq_m1)));

            if (inst->flags & PIR_FLAG_WRAP) {
                MVReg one_r = new_gp(c); emit_li(c, one_r, 1u, loc);
                call_b = new_gp(c);
                emit(c, minst_make_4(MI_T2_SELECT, 4u, loc,
                    mop_vreg_def(call_b), mop_vreg_use(is_min_m1), mop_vreg_use(one_r), mop_vreg_use(b)));
            } else {
                emit_trap_if_nz(c, is_min_m1, loc);
            }
        }
    }

    MVReg raw = MVREG_NONE;
    if (!c->target->caps.has_hw_div) {
        /* ARMv6-M (Cortex-M0): lower 32-bit div/rem to EABI __aeabi_{i,u}divmod(r0, r1) -> (r0=q, r1=r). */
        c->mf->has_calls = true;
        MVReg pa = new_gp(c); c->mf->vregs.data[pa].fixed_preg = T2_R0;
        MVReg pb = new_gp(c); c->mf->vregs.data[pb].fixed_preg = T2_R1;
        MPCopyEntry ents[2];
        ents[0].dst = pa; ents[0].src_is_imm = false; ents[0].src = a;      ents[0].rclass = MREG_CLASS_GP; ents[0].byte_size = 4u;
        ents[1].dst = pb; ents[1].src_is_imm = false; ents[1].src = call_b; ents[1].rclass = MREG_CLASS_GP; ents[1].byte_size = 4u;
        uint32_t pid = mfunc_add_pcopy(c->mf, ents, 2u);
        MInst pc = minst_make(MI_PCOPY, 4u, loc);
        pc.aux_id = pid;
        emit(c, pc);

        MInst cl = minst_make_1(MI_T2_CALL, 4u, loc,
            mop_sym(is_s ? "__aeabi_idivmod" : "__aeabi_uidivmod", 0, true, false, false));
        cl.is_call  = true;
        emit(c, cl);
        t1_const_cache_inv(c);

        raw = (is_s && (inst->flags & PIR_FLAG_WRAP)) ? new_gp(c) : dst;
        emit(c, minst_make_2(MI_COPY, 4u, loc, mop_vreg_def(raw), mop_preg_use(is_rem ? T2_R1 : T2_R0)));

        /* Soft-div targets: if a companion rem/div with identical operands follows in this block,
         * capture both r0 (quotient) and r1 (remainder) from this single __aeabi_{i,u}divmod call! */
        if (!(is_s && (inst->flags & PIR_FLAG_WRAP)) &&
            inst->operands[0].kind == PIR_OPER_VAL && inst->operands[1].kind == PIR_OPER_VAL) {
            PirOpcode want_op = is_s ? (is_rem ? PIR_OP_DIV_S : PIR_OP_REM_S)
                                     : (is_rem ? PIR_OP_DIV_U : PIR_OP_REM_U);
            PirValueId va = inst->operands[0].u.val, vb = inst->operands[1].u.val;
            uint32_t def_blk = (inst->results[0] != PIR_INVALID_ID) ? c->val_def_blk[inst->results[0]] : PIR_INVALID_ID;
            bool has_pair = false;
            if (def_blk < c->fn->blocks.len) {
                const PirBlock *dm_blk = &c->fn->blocks.data[def_blk];
                bool after_self = false;
                for (uint32_t k = 0u; k < dm_blk->insts.len; ++k) {
                    const PirInst *oi = &c->fn->insts.data[dm_blk->insts.data[k]];
                    if (oi == inst) { after_self = true; continue; }
                    if (!after_self) continue;
                    if (oi->op == want_op && oi->flags == inst->flags &&
                        t2_val_width(oi->ty) == w &&
                        oi->operands[0].kind == PIR_OPER_VAL && oi->operands[1].kind == PIR_OPER_VAL &&
                        oi->operands[0].u.val == va && oi->operands[1].u.val == vb) {
                        has_pair = true;
                        break;
                    }
                }
            }
            if (has_pair) {
                MVReg other = new_gp(c);
                emit(c, minst_make_2(MI_COPY, 4u, loc, mop_vreg_def(other),
                                     mop_preg_use(is_rem ? T2_R0 : T2_R1)));
                c->t1_dm_valid = true;
                c->t1_dm_mblk  = c->cur_mblk;
                c->t1_dm_is_s  = is_s;
                c->t1_dm_w     = w;
                c->t1_dm_flags = inst->flags;
                c->t1_dm_a     = va;
                c->t1_dm_b     = vb;
                c->t1_dm_q     = is_rem ? other : raw;
                c->t1_dm_r     = is_rem ? raw   : other;
            }
        }
    } else {
        MVReg q = is_rem ? new_gp(c) : ((is_s && (inst->flags & PIR_FLAG_WRAP)) ? new_gp(c) : dst);
        MInst dv = minst_make_3(MI_T2_DIV, 4u, loc, mop_vreg_def(q), mop_vreg_use(a), mop_vreg_use(call_b));
        dv.is_signed = is_s;
        emit(c, dv);

        raw = q;
        if (is_rem) {
            raw = (is_s && (inst->flags & PIR_FLAG_WRAP)) ? new_gp(c) : dst;
            if (pir_arm_has_mls(c->target)) {
                emit(c, minst_make_4(MI_T2_MLS, 4u, loc,
                    mop_vreg_def(raw), mop_vreg_use(q), mop_vreg_use(call_b), mop_vreg_use(a)));
            } else {
                MVReg prod = new_gp(c);
                emit(c, minst_make_3(MI_T2_MUL, 4u, loc,
                    mop_vreg_def(prod), mop_vreg_use(q), mop_vreg_use(call_b)));
                emit(c, minst_make_3(MI_T2_SUB, 4u, loc, mop_vreg_def(raw), mop_vreg_use(a), mop_vreg_use(prod)));
            }
        }
    }

    if (is_s && (inst->flags & PIR_FLAG_WRAP) && is_min_m1 != MVREG_NONE) {
        uint32_t wv_imm = is_rem ? 0u : ((w == 1u) ? 0xFFFFFF80u : (w == 2u) ? 0xFFFF8000u : 0x80000000u);
        MVReg wv = new_gp(c); emit_li(c, wv, wv_imm, loc);
        emit(c, minst_make_4(MI_T2_SELECT, 4u, loc,
            mop_vreg_def(dst), mop_vreg_use(is_min_m1), mop_vreg_use(wv), mop_vreg_use(raw)));
    }
}

/* =========================================================================
 * Main Instruction Selection Dispatcher
 * ========================================================================= */

static void isel_inst(T2ISelCtx *c, PirInstId iid, const PirInst *inst) {
    if (c->inst_fused && c->inst_fused[iid]) return;
    uint32_t loc = inst->loc_idx;

    switch (inst->op) {
        case PIR_OP_CONST: {
            MVReg dst = c->val_vreg[inst->results[0]];
            if (inst->operands[0].kind == PIR_OPER_SYM) {
                emit_sym_addr(c, dst, inst->operands[0].u.sym.name,
                              inst->operands[0].u.sym.offset, loc);
            } else if (pir_isel_is_fp_type(inst->ty)) {
                emit_load_imm_fp(c, dst, inst->operands[0].u.imm_float.bits,
                                 t2_val_width(inst->ty), loc);
            } else {
                emit_li(c, dst, pir_isel_eval_imm_u32(&inst->operands[0]), loc);
            }
            return;
        }

        case PIR_OP_COPY: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg src = mat_op(c, &inst->operands[0], loc);
            uint8_t cw = pir_isel_is_fp_type(inst->ty) ? t2_val_width(inst->ty) : 4u;
            emit_copy(c, dst, src, cw, loc);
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
            uint32_t al = (inst->align > 8u) ? inst->align : 8u;
            if ((al & (al - 1u)) != 0u) al = 8u;

            /* aligned_sz = (sz + al - 1) & ~(al - 1) */
            MVReg t1 = new_gp(c);
            emit(c, minst_make_3(MI_T2_ADDI, 4u, loc,
                mop_vreg_def(t1), mop_vreg_use(sz), mop_imm((int64_t)(al - 1u))));

            MVReg mask_r = new_gp(c);
            emit_li(c, mask_r, (uint32_t)(0u - al), loc);
            MVReg asz = new_gp(c);
            emit(c, minst_make_3(MI_T2_AND, 4u, loc,
                mop_vreg_def(asz), mop_vreg_use(t1), mop_vreg_use(mask_r)));

            MVReg sp0 = new_gp(c);
            emit(c, minst_make_2(MI_T2_MOV, 4u, loc, mop_vreg_def(sp0), mop_preg_use(T2_SP)));

            MVReg sp1 = new_gp(c);
            emit(c, minst_make_3(MI_T2_SUB, 4u, loc, mop_vreg_def(sp1), mop_vreg_use(sp0), mop_vreg_use(asz)));

            if (al > 8u) {
                MVReg sp2 = new_gp(c);
                emit(c, minst_make_3(MI_T2_AND, 4u, loc,
                    mop_vreg_def(sp2), mop_vreg_use(sp1), mop_vreg_use(mask_r)));
                sp1 = sp2;
            }

            emit(c, minst_make_2(MI_T2_MOV, 4u, loc, mop_preg_def(T2_SP), mop_vreg_use(sp1)));
            emit_copy(c, dst, sp1, 4u, loc);
            return;
        }

        case PIR_OP_STACKSAVE: {
            MVReg dst = c->val_vreg[inst->results[0]];
            emit(c, minst_make_2(MI_T2_MOV, 4u, loc, mop_vreg_def(dst), mop_preg_use(T2_SP)));
            return;
        }

        case PIR_OP_STACKRESTORE: {
            MVReg s = mat_op(c, &inst->operands[0], loc);
            emit(c, minst_make_2(MI_T2_MOV, 4u, loc, mop_preg_def(T2_SP), mop_vreg_use(s)));
            return;
        }

        case PIR_OP_VA_START: {
            MVReg ap_ptr = mat_op(c, &inst->operands[0], loc);
            emit(c, minst_make_1(MI_VA_START, 4u, loc, mop_vreg_use(ap_ptr)));
            return;
        }

        case PIR_OP_VA_END:
            return;

        case PIR_OP_PTR_ADD: {
            MVReg dst  = c->val_vreg[inst->results[0]];
            MVReg base = mat_op(c, &inst->operands[0], loc);
            if (c->alu_sh_op && c->alu_sh_op[iid] == 1u && inst->operands[1].kind == PIR_OPER_VAL) {
                PirInstId siid = c->val_def_inst[inst->operands[1].u.val];
                MVReg idx = mat_op(c, &c->fn->insts.data[siid].operands[0], loc);
                MInst m = minst_make_3(MI_T2_ADD, 4u, loc,
                    mop_vreg_def(dst), mop_vreg_use(base), mop_vreg_use(idx));
                m.aux_id    = 1u; /* lsl */
                m.aux_width = c->alu_sh_amt[iid];
                emit(c, m);
                return;
            }
            if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                int32_t imm = (int32_t)pir_isel_eval_imm_u32(&inst->operands[1]);
                if (imm == 0) { emit_copy(c, dst, base, 4u, loc); return; }
                MInst ad = minst_make_3(MI_T2_ADDI, 4u, loc,
                    mop_vreg_def(dst), mop_vreg_use(base), mop_imm((int64_t)imm));
                emit(c, ad);
            } else {
                MVReg off = mat_op(c, &inst->operands[1], loc);
                emit(c, minst_make_3(MI_T2_ADD, 4u, loc,
                    mop_vreg_def(dst), mop_vreg_use(base), mop_vreg_use(off)));
            }
            return;
        }

        case PIR_OP_LOAD: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t w = t2_val_width(inst->ty);
            bool is_fp = pir_isel_is_fp_type(inst->ty);
            bool is_s  = (!is_fp && c->load_signed_ext && c->load_signed_ext[iid] != 0u);
            if (is_fp) {
                if (inst->align > 0u && inst->align < 4u) {
                    MVReg ptr = mat_op(c, &inst->operands[0], loc);
                    MVReg lo = new_gp(c);
                    if (pir_arm_has_unaligned(c->target)) {
                        /* ARMv7E-M / ARMv7-A vldr requires 4-byte alignment; use unaligned core ldr + vmov. */
                        emit(c, minst_make_3(MI_T2_LD, 4u, loc, mop_vreg_def(lo), mop_vreg_use(ptr), mop_imm(0)));
                    } else {
                        /* ARMv6 VFP: byte-assemble LE word safely without unaligned ldr. */
                        MVReg acc = new_gp(c);
                        MInst l0 = minst_make_3(MI_T2_LD, 1u, loc, mop_vreg_def(acc), mop_vreg_use(ptr), mop_imm(0));
                        l0.is_signed = false;
                        emit(c, l0);
                        for (uint8_t k = 1u; k < 4u; ++k) {
                            MVReg bk = new_gp(c);
                            MInst lk = minst_make_3(MI_T2_LD, 1u, loc, mop_vreg_def(bk), mop_vreg_use(ptr), mop_imm((int64_t)k));
                            lk.is_signed = false;
                            emit(c, lk);
                            MVReg sh = new_gp(c);
                            emit(c, minst_make_3(MI_T2_SHLI, 4u, loc, mop_vreg_def(sh), mop_vreg_use(bk), mop_imm((int64_t)(k * 8u))));
                            MVReg nxt = (k == 3u) ? lo : new_gp(c);
                            emit(c, minst_make_3(MI_T2_OR, 4u, loc, mop_vreg_def(nxt), mop_vreg_use(acc), mop_vreg_use(sh)));
                            acc = nxt;
                        }
                    }
                    if (w == 8u) {
                        MVReg hi = new_gp(c);
                        if (pir_arm_has_unaligned(c->target)) {
                            emit(c, minst_make_3(MI_T2_LD, 4u, loc,
                                mop_vreg_def(hi), mop_vreg_use(ptr), mop_imm(4)));
                        } else {
                            MVReg acc = new_gp(c);
                            MInst l0 = minst_make_3(MI_T2_LD, 1u, loc, mop_vreg_def(acc), mop_vreg_use(ptr), mop_imm(4));
                            l0.is_signed = false;
                            emit(c, l0);
                            for (uint8_t k = 1u; k < 4u; ++k) {
                                MVReg bk = new_gp(c);
                                MInst lk = minst_make_3(MI_T2_LD, 1u, loc, mop_vreg_def(bk), mop_vreg_use(ptr), mop_imm((int64_t)(4u + k)));
                                lk.is_signed = false;
                                emit(c, lk);
                                MVReg sh = new_gp(c);
                                emit(c, minst_make_3(MI_T2_SHLI, 4u, loc, mop_vreg_def(sh), mop_vreg_use(bk), mop_imm((int64_t)(k * 8u))));
                                MVReg nxt = (k == 3u) ? hi : new_gp(c);
                                emit(c, minst_make_3(MI_T2_OR, 4u, loc, mop_vreg_def(nxt), mop_vreg_use(acc), mop_vreg_use(sh)));
                                acc = nxt;
                            }
                        }
                        emit(c, minst_make_3(MI_T2_VMOV_G2D, 8u, loc,
                            mop_vreg_def(dst), mop_vreg_use(lo), mop_vreg_use(hi)));
                    } else {
                        emit(c, minst_make_2(MI_T2_VMOV_G2S, 4u, loc, mop_vreg_def(dst), mop_vreg_use(lo)));
                    }
                    return;
                }
                if (inst->operands[0].kind == PIR_OPER_VAL && c->val_def_inst) {
                    PirInstId piid = c->val_def_inst[inst->operands[0].u.val];
                    if (piid != PIR_INVALID_ID) {
                        const PirInst *pi = &c->fn->insts.data[piid];
                        if (pi->op == PIR_OP_ALLOCA_PTR && c->alloca_slot &&
                            c->alloca_slot[piid] != UINT32_MAX) {
                            emit(c, minst_make_3(MI_LOAD_SLOT, w, loc,
                                mop_vreg_def(dst), mop_slot(c->alloca_slot[piid]), mop_imm(0)));
                            return;
                        }
                        if (pi->op == PIR_OP_PTR_ADD && pi->operands[0].kind == PIR_OPER_VAL &&
                            pi->operands[1].kind == PIR_OPER_IMM_INT) {
                            PirIselConstPtrChain chain;
                            if (t2_trace_const_ptr_addr(c, inst->operands[0].u.val, true, w, false, &chain)) {
                                PirInstId biid = c->val_def_inst[chain.base_val];
                                if (biid != PIR_INVALID_ID && c->fn->insts.data[biid].op == PIR_OP_ALLOCA_PTR &&
                                    c->alloca_slot && c->alloca_slot[biid] != UINT32_MAX) {
                                    emit(c, minst_make_3(MI_LOAD_SLOT, w, loc,
                                        mop_vreg_def(dst), mop_slot(c->alloca_slot[biid]), mop_imm(chain.disp)));
                                    return;
                                }
                                const PirOperand *bop = &c->fn->insts.data[chain.chain_iids[chain.steps - 1u]].operands[0];
                                MVReg base = mat_op(c, bop, loc);
                                emit(c, minst_make_3(MI_T2_VLD, w, loc,
                                    mop_vreg_def(dst), mop_vreg_use(base), mop_imm(chain.disp)));
                                return;
                            }
                        }
                    }
                }
                MVReg ptr = mat_op(c, &inst->operands[0], loc);
                emit(c, minst_make_3(MI_T2_VLD, w, loc, mop_vreg_def(dst), mop_vreg_use(ptr), mop_imm(0)));
            } else if (!pir_arm_has_unaligned(c->target) &&
                       inst->align > 0u && inst->align < w && w > 1u) {
                MVReg ptr = mat_op(c, &inst->operands[0], loc);
                /* ARMv6-M (Cortex-M0) traps on unaligned ldr/ldrh: assemble LE bytes safely. */
                MVReg acc = new_gp(c);
                MInst l0 = minst_make_3(MI_T2_LD, 1u, loc, mop_vreg_def(acc), mop_vreg_use(ptr), mop_imm(0));
                l0.is_signed = false;
                emit(c, l0);
                for (uint8_t k = 1u; k < w; ++k) {
                    MVReg bk = new_gp(c);
                    MInst lk = minst_make_3(MI_T2_LD, 1u, loc,
                        mop_vreg_def(bk), mop_vreg_use(ptr), mop_imm((int64_t)k));
                    lk.is_signed = false;
                    emit(c, lk);

                    MVReg sh = new_gp(c);
                    emit(c, minst_make_3(MI_T2_SHLI, 4u, loc,
                        mop_vreg_def(sh), mop_vreg_use(bk), mop_imm((int64_t)(k * 8u))));

                    MVReg nxt = (k + 1u == w) ? dst : new_gp(c);
                    emit(c, minst_make_3(MI_T2_OR, 4u, loc,
                        mop_vreg_def(nxt), mop_vreg_use(acc), mop_vreg_use(sh)));
                    acc = nxt;
                }
            } else {
                /* ARM32 & Thumb-1 LSR pointer-IV load + post-increment (never active on Thumb-2). */
                for (uint32_t li = 0u; li < c->n_lsr_loops; ++li) {
                    if (c->lsr_loops[li].loop_blk != c->cur_pir_blk) continue;
                    for (uint32_t pi = 0u; pi < c->lsr_loops[li].n_pivs; ++pi) {
                        if (c->lsr_loops[li].pivs[pi].mem_inst != iid) continue;
                        MVReg piv = c->lsr_loops[li].pivs[pi].piv_vreg;
                        MInst ld = minst_make_3(MI_T2_LD, w, loc,
                            mop_vreg_def(dst), mop_vreg_use(piv), mop_imm(0));
                        ld.is_signed = is_s;
                        emit(c, ld);
                        if (c->lsr_loops[li].pivs[pi].is_const_step) {
                            emit(c, minst_make_3(MI_T2_ADDI, 4u, loc,
                                mop_vreg_def(piv), mop_vreg_use(piv),
                                mop_imm((int64_t)c->lsr_loops[li].pivs[pi].const_step)));
                        } else {
                            emit(c, minst_make_3(MI_T2_ADD, 4u, loc,
                                mop_vreg_def(piv), mop_vreg_use(piv),
                                mop_vreg_use(c->lsr_loops[li].pivs[pi].stride_vreg)));
                        }
                        return;
                    }
                }
                if (inst->operands[0].kind == PIR_OPER_VAL && c->val_def_inst) {
                    PirInstId piid = c->val_def_inst[inst->operands[0].u.val];
                    if (piid != PIR_INVALID_ID) {
                        const PirInst *pi = &c->fn->insts.data[piid];
                        if (pi->op == PIR_OP_ALLOCA_PTR && c->alloca_slot &&
                            c->alloca_slot[piid] != UINT32_MAX) {
                            MInst ld = minst_make_3(MI_LOAD_SLOT, w, loc,
                                mop_vreg_def(dst), mop_slot(c->alloca_slot[piid]), mop_imm(0));
                            ld.is_signed = is_s;
                            emit(c, ld);
                            return;
                        }
                        if (pi->op == PIR_OP_PTR_ADD && pi->operands[0].kind == PIR_OPER_VAL &&
                            pi->operands[1].kind == PIR_OPER_IMM_INT) {
                            PirIselConstPtrChain chain;
                            if (t2_trace_const_ptr_addr(c, inst->operands[0].u.val, false, w, is_s, &chain)) {
                                PirInstId biid = c->val_def_inst[chain.base_val];
                                if (biid != PIR_INVALID_ID && c->fn->insts.data[biid].op == PIR_OP_ALLOCA_PTR &&
                                    c->alloca_slot && c->alloca_slot[biid] != UINT32_MAX) {
                                    MInst ld = minst_make_3(MI_LOAD_SLOT, w, loc,
                                        mop_vreg_def(dst), mop_slot(c->alloca_slot[biid]), mop_imm(chain.disp));
                                    ld.is_signed = is_s;
                                    emit(c, ld);
                                    return;
                                }
                                const PirOperand *bop = &c->fn->insts.data[chain.chain_iids[chain.steps - 1u]].operands[0];
                                MVReg base = mat_op(c, bop, loc);
                                MInst ld = minst_make_3(MI_T2_LD, w, loc,
                                    mop_vreg_def(dst), mop_vreg_use(base), mop_imm(chain.disp));
                                ld.is_signed = is_s;
                                if (w == 4u && (inst->flags & PIR_FLAG_VOLATILE) == 0u) {
                                    ld.aux_width = (inst->align >= 8u) ? 8u
                                                 : (inst->align >= 4u) ? 4u : 1u;
                                }
                                emit(c, ld);
                                return;
                            }
                        } else if (c->inst_fused && c->inst_fused[piid] == 1u &&
                                   pi->op == PIR_OP_PTR_ADD && pi->operands[0].kind == PIR_OPER_VAL &&
                                   pi->operands[1].kind == PIR_OPER_VAL) {
                            const PirOperand *mb, *mi;
                            uint32_t msh = 0u;
                            PirInstId mshl = PIR_INVALID_ID;
                            if (t2_try_match_idx_ptr_add(c, piid, w, is_s, &mb, &mi, &msh, &mshl)) {
                                if (mshl != PIR_INVALID_ID && !c->inst_fused[mshl]) {
                                    /* shl wasn't suppressed; use unshifted idx from ptr_add operand 1. */
                                    mi  = &pi->operands[1];
                                    msh = 0u;
                                }
                                MVReg base = mat_op(c, mb, loc);
                                MVReg idx  = mat_op(c, mi, loc);
                                MInst ld = minst_make_4(MI_T2_LD_IDX, w, loc,
                                    mop_vreg_def(dst), mop_vreg_use(base), mop_vreg_use(idx), mop_imm((int64_t)msh));
                                ld.is_signed = is_s;
                                emit(c, ld);
                                return;
                            }
                        }
                    }
                }
                MVReg ptr = mat_op(c, &inst->operands[0], loc);
                MInst ld = minst_make_3(MI_T2_LD, w, loc, mop_vreg_def(dst), mop_vreg_use(ptr), mop_imm(0));
                ld.is_signed = is_s;
                if (w == 4u && (inst->flags & PIR_FLAG_VOLATILE) == 0u) {
                    ld.aux_width = (inst->align >= 8u) ? 8u
                                 : (inst->align >= 4u) ? 4u : 1u;
                }
                emit(c, ld);
            }
            return;
        }

        case PIR_OP_STORE: {
            MVReg val = mat_op(c, &inst->operands[0], loc);
            uint8_t w = t2_val_width(inst->ty);
            bool is_fp = pir_isel_is_fp_type(inst->ty);
            if (is_fp) {
                if (inst->align > 0u && inst->align < 4u) {
                    MVReg ptr = mat_op(c, &inst->operands[1], loc);
                    /* ARMv7E-M / ARMv7-A vstr requires 4-byte alignment; ARMv6 splits to bytes. */
                    if (w == 8u) {
                        MVReg lo = new_gp(c), hi = new_gp(c);
                        emit(c, minst_make_3(MI_T2_VMOV_D2G, 8u, loc,
                            mop_vreg_def(lo), mop_vreg_def(hi), mop_vreg_use(val)));
                        if (pir_arm_has_unaligned(c->target)) {
                            emit(c, minst_make_3(MI_T2_ST, 4u, loc, mop_vreg_use(lo), mop_vreg_use(ptr), mop_imm(0)));
                            emit(c, minst_make_3(MI_T2_ST, 4u, loc, mop_vreg_use(hi), mop_vreg_use(ptr), mop_imm(4)));
                        } else {
                            for (uint8_t k = 0u; k < 4u; ++k) {
                                MVReg bk = lo;
                                if (k > 0u) {
                                    bk = new_gp(c);
                                    emit(c, minst_make_3(MI_T2_LSRI, 4u, loc, mop_vreg_def(bk), mop_vreg_use(lo), mop_imm((int64_t)(k * 8u))));
                                }
                                emit(c, minst_make_3(MI_T2_ST, 1u, loc, mop_vreg_use(bk), mop_vreg_use(ptr), mop_imm((int64_t)k)));
                            }
                            for (uint8_t k = 0u; k < 4u; ++k) {
                                MVReg bk = hi;
                                if (k > 0u) {
                                    bk = new_gp(c);
                                    emit(c, minst_make_3(MI_T2_LSRI, 4u, loc, mop_vreg_def(bk), mop_vreg_use(hi), mop_imm((int64_t)(k * 8u))));
                                }
                                emit(c, minst_make_3(MI_T2_ST, 1u, loc, mop_vreg_use(bk), mop_vreg_use(ptr), mop_imm((int64_t)(4u + k))));
                            }
                        }
                    } else {
                        MVReg lo = new_gp(c);
                        emit(c, minst_make_2(MI_T2_VMOV_S2G, 4u, loc, mop_vreg_def(lo), mop_vreg_use(val)));
                        if (pir_arm_has_unaligned(c->target)) {
                            emit(c, minst_make_3(MI_T2_ST, 4u, loc, mop_vreg_use(lo), mop_vreg_use(ptr), mop_imm(0)));
                        } else {
                            for (uint8_t k = 0u; k < 4u; ++k) {
                                MVReg bk = lo;
                                if (k > 0u) {
                                    bk = new_gp(c);
                                    emit(c, minst_make_3(MI_T2_LSRI, 4u, loc, mop_vreg_def(bk), mop_vreg_use(lo), mop_imm((int64_t)(k * 8u))));
                                }
                                emit(c, minst_make_3(MI_T2_ST, 1u, loc, mop_vreg_use(bk), mop_vreg_use(ptr), mop_imm((int64_t)k)));
                            }
                        }
                    }
                    return;
                }
                if (inst->operands[1].kind == PIR_OPER_VAL && c->val_def_inst) {
                    PirInstId piid = c->val_def_inst[inst->operands[1].u.val];
                    if (piid != PIR_INVALID_ID) {
                        const PirInst *pi = &c->fn->insts.data[piid];
                        if (pi->op == PIR_OP_ALLOCA_PTR && c->alloca_slot &&
                            c->alloca_slot[piid] != UINT32_MAX) {
                            emit(c, minst_make_3(MI_STORE_SLOT, w, loc,
                                mop_vreg_use(val), mop_slot(c->alloca_slot[piid]), mop_imm(0)));
                            return;
                        }
                        if (pi->op == PIR_OP_PTR_ADD && pi->operands[0].kind == PIR_OPER_VAL &&
                            pi->operands[1].kind == PIR_OPER_IMM_INT) {
                            PirIselConstPtrChain chain;
                            if (t2_trace_const_ptr_addr(c, inst->operands[1].u.val, true, w, false, &chain)) {
                                PirInstId biid = c->val_def_inst[chain.base_val];
                                if (biid != PIR_INVALID_ID && c->fn->insts.data[biid].op == PIR_OP_ALLOCA_PTR &&
                                    c->alloca_slot && c->alloca_slot[biid] != UINT32_MAX) {
                                    emit(c, minst_make_3(MI_STORE_SLOT, w, loc,
                                        mop_vreg_use(val), mop_slot(c->alloca_slot[biid]), mop_imm(chain.disp)));
                                    return;
                                }
                                const PirOperand *bop = &c->fn->insts.data[chain.chain_iids[chain.steps - 1u]].operands[0];
                                MVReg base = mat_op(c, bop, loc);
                                emit(c, minst_make_3(MI_T2_VST, w, loc,
                                    mop_vreg_use(val), mop_vreg_use(base), mop_imm(chain.disp)));
                                return;
                            }
                        }
                    }
                }
                MVReg ptr = mat_op(c, &inst->operands[1], loc);
                emit(c, minst_make_3(MI_T2_VST, w, loc, mop_vreg_use(val), mop_vreg_use(ptr), mop_imm(0)));
            } else if (!pir_arm_has_unaligned(c->target) &&
                       inst->align > 0u && inst->align < w && w > 1u) {
                MVReg ptr = mat_op(c, &inst->operands[1], loc);
                /* ARMv6-M (Cortex-M0) traps on unaligned str/strh: emit LE byte stores. */
                for (uint8_t k = 0u; k < w; ++k) {
                    MVReg bk = val;
                    if (k > 0u) {
                        bk = new_gp(c);
                        emit(c, minst_make_3(MI_T2_LSRI, 4u, loc,
                            mop_vreg_def(bk), mop_vreg_use(val), mop_imm((int64_t)(k * 8u))));
                    }
                    emit(c, minst_make_3(MI_T2_ST, 1u, loc,
                        mop_vreg_use(bk), mop_vreg_use(ptr), mop_imm((int64_t)k)));
                }
            } else {
                /* ARM32 & Thumb-1 LSR pointer-IV store + post-increment (never active on Thumb-2). */
                for (uint32_t li = 0u; li < c->n_lsr_loops; ++li) {
                    if (c->lsr_loops[li].loop_blk != c->cur_pir_blk) continue;
                    for (uint32_t pi = 0u; pi < c->lsr_loops[li].n_pivs; ++pi) {
                        if (c->lsr_loops[li].pivs[pi].mem_inst != iid) continue;
                        MVReg piv = c->lsr_loops[li].pivs[pi].piv_vreg;
                        emit(c, minst_make_3(MI_T2_ST, w, loc,
                            mop_vreg_use(val), mop_vreg_use(piv), mop_imm(0)));
                        if (c->lsr_loops[li].pivs[pi].is_const_step) {
                            emit(c, minst_make_3(MI_T2_ADDI, 4u, loc,
                                mop_vreg_def(piv), mop_vreg_use(piv),
                                mop_imm((int64_t)c->lsr_loops[li].pivs[pi].const_step)));
                        } else {
                            emit(c, minst_make_3(MI_T2_ADD, 4u, loc,
                                mop_vreg_def(piv), mop_vreg_use(piv),
                                mop_vreg_use(c->lsr_loops[li].pivs[pi].stride_vreg)));
                        }
                        return;
                    }
                }
                if (inst->operands[1].kind == PIR_OPER_VAL && c->val_def_inst) {
                    PirInstId piid = c->val_def_inst[inst->operands[1].u.val];
                    if (piid != PIR_INVALID_ID) {
                        const PirInst *pi = &c->fn->insts.data[piid];
                        if (pi->op == PIR_OP_ALLOCA_PTR && c->alloca_slot &&
                            c->alloca_slot[piid] != UINT32_MAX) {
                            emit(c, minst_make_3(MI_STORE_SLOT, w, loc,
                                mop_vreg_use(val), mop_slot(c->alloca_slot[piid]), mop_imm(0)));
                            return;
                        }
                        if (pi->op == PIR_OP_PTR_ADD && pi->operands[0].kind == PIR_OPER_VAL &&
                            pi->operands[1].kind == PIR_OPER_IMM_INT) {
                            PirIselConstPtrChain chain;
                            if (t2_trace_const_ptr_addr(c, inst->operands[1].u.val, false, w, false, &chain)) {
                                PirInstId biid = c->val_def_inst[chain.base_val];
                                if (biid != PIR_INVALID_ID && c->fn->insts.data[biid].op == PIR_OP_ALLOCA_PTR &&
                                    c->alloca_slot && c->alloca_slot[biid] != UINT32_MAX) {
                                    emit(c, minst_make_3(MI_STORE_SLOT, w, loc,
                                        mop_vreg_use(val), mop_slot(c->alloca_slot[biid]), mop_imm(chain.disp)));
                                    return;
                                }
                                const PirOperand *bop = &c->fn->insts.data[chain.chain_iids[chain.steps - 1u]].operands[0];
                                MVReg base = mat_op(c, bop, loc);
                                MInst st = minst_make_3(MI_T2_ST, w, loc,
                                    mop_vreg_use(val), mop_vreg_use(base), mop_imm(chain.disp));
                                if (w == 4u && (inst->flags & PIR_FLAG_VOLATILE) == 0u) {
                                    st.aux_width = (inst->align >= 8u) ? 8u
                                                 : (inst->align >= 4u) ? 4u : 1u;
                                }
                                emit(c, st);
                                return;
                            }
                        } else if (c->inst_fused && c->inst_fused[piid] == 1u &&
                                   pi->op == PIR_OP_PTR_ADD && pi->operands[0].kind == PIR_OPER_VAL &&
                                   pi->operands[1].kind == PIR_OPER_VAL) {
                            const PirOperand *mb, *mi;
                            uint32_t msh = 0u;
                            PirInstId mshl = PIR_INVALID_ID;
                            if (t2_try_match_idx_ptr_add(c, piid, w, false, &mb, &mi, &msh, &mshl)) {
                                if (mshl != PIR_INVALID_ID && !c->inst_fused[mshl]) {
                                    mi  = &pi->operands[1];
                                    msh = 0u;
                                }
                                MVReg base = mat_op(c, mb, loc);
                                MVReg idx  = mat_op(c, mi, loc);
                                emit(c, minst_make_4(MI_T2_ST_IDX, w, loc,
                                    mop_vreg_use(val), mop_vreg_use(base), mop_vreg_use(idx), mop_imm((int64_t)msh)));
                                return;
                            }
                        }
                    }
                }
                MVReg ptr = mat_op(c, &inst->operands[1], loc);
                MInst st = minst_make_3(MI_T2_ST, w, loc, mop_vreg_use(val), mop_vreg_use(ptr), mop_imm(0));
                if (w == 4u && (inst->flags & PIR_FLAG_VOLATILE) == 0u) {
                    st.aux_width = (inst->align >= 8u) ? 8u
                                 : (inst->align >= 4u) ? 4u : 1u;
                }
                emit(c, st);
            }
            return;
        }

        case PIR_OP_ADD:
        case PIR_OP_SUB: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t w = t2_val_width(inst->ty);
            bool trap_s = (inst->flags & PIR_FLAG_TRAP_S) != 0u;
            bool trap_u = (inst->flags & PIR_FLAG_TRAP_U) != 0u;
            bool is_add = (inst->op == PIR_OP_ADD);

            if (!trap_s && !trap_u) {
                /* Fused 64-bit ADDC64 / SUBC64 (Thumb-2 & Thumb-1): adds+adc / subs+sbc */
                if (c->i64_kind && (c->i64_kind[iid] == 1u || c->i64_kind[iid] == 2u)) {
                    const PirInst *lo_ins = &c->fn->insts.data[c->i64_lo_inst[iid]];
                    MVReg dlo = c->val_vreg[lo_ins->results[0]];
                    MVReg alo = mat_op(c, &lo_ins->operands[0], loc);
                    MOperand blo_op;
                    bool blo_is_imm = false;
                    if (lo_ins->operands[1].kind == PIR_OPER_IMM_INT) {
                        uint32_t imm = pir_isel_eval_imm_u32(&lo_ins->operands[1]);
                        if (c->target->arch == PIR_ARCH_THUMB1) {
                            blo_is_imm = (imm <= 7u);
                        } else {
                            blo_is_imm = t2_is_mod_imm(imm);
                        }
                        if (blo_is_imm) {
                            blo_op = mop_imm((int64_t)(int32_t)imm);
                        }
                    }
                    if (!blo_is_imm) {
                        blo_op = mop_vreg_use(mat_op(c, &lo_ins->operands[1], loc));
                    }
                    MVReg ahi;
                    MOperand bhi_op;
                    if (c->i64_h0_inst[iid] != PIR_INVALID_ID) {
                        const PirInst *h0_ins = &c->fn->insts.data[c->i64_h0_inst[iid]];
                        ahi    = mat_op(c, &h0_ins->operands[0], loc);
                        bhi_op = mop_vreg_use(mat_op(c, &h0_ins->operands[1], loc));
                    } else {
                        ahi    = mat_op(c, &inst->operands[c->alu_sh_side[iid]], loc);
                        bhi_op = mop_imm(0);
                    }
                    MInst m = minst_make(is_add ? MI_T2_ADD : MI_T2_SUB, 4u, loc);
                    m.aux_id   = 6u; /* ADDC64 / SUBC64 */
                    m.op_count = 6u;
                    m.ops[0]   = mop_vreg_def_ec(dlo);
                    m.ops[1]   = mop_vreg_def(dst);
                    m.ops[2]   = mop_vreg_use(alo);
                    m.ops[3]   = blo_op;
                    m.ops[4]   = mop_vreg_use(ahi);
                    m.ops[5]   = bhi_op;
                    emit(c, m);
                    return;
                }
                /* Fused shifted-operand ADD / SUB (Thumb-2 only) */
                if (c->alu_sh_op && c->alu_sh_op[iid] >= 1u && c->alu_sh_op[iid] <= 4u) {
                    uint32_t side  = (uint32_t)c->alu_sh_side[iid];
                    uint32_t other = 1u - side;
                    PirInstId siid = c->val_def_inst[inst->operands[side].u.val];
                    MVReg lhs = mat_op(c, &inst->operands[other], loc);
                    MVReg rhs = mat_op(c, t2_shifted_src_op(c, siid), loc);
                    MInst m = minst_make_3(is_add ? MI_T2_ADD : MI_T2_SUB, 4u, loc,
                        mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(rhs));
                    m.aux_id    = c->alu_sh_op[iid];
                    m.aux_width = c->alu_sh_amt[iid];
                    emit(c, m);
                    return;
                }
                /* ARM32 only: fused narrow MLA from add(acc, sext(trunc.i16(mul(a, b)))) */
                if (c->target->arch == PIR_ARCH_ARM32 && is_add &&
                    c->is_fusion_root && c->is_fusion_root[iid] == 4u) {
                    for (uint32_t k = 0u; k < 2u; ++k) {
                        if (inst->operands[k].kind != PIR_OPER_VAL) continue;
                        PirInstId siid = c->val_def_inst[inst->operands[k].u.val];
                        if (siid == PIR_INVALID_ID || !c->inst_fused[siid]) continue;
                        const PirInst *sx = &c->fn->insts.data[siid];
                        if ((sx->op != PIR_OP_SEXT && sx->op != PIR_OP_ZEXT) ||
                            sx->operands[0].kind != PIR_OPER_VAL) continue;
                        PirInstId tiid = c->val_def_inst[sx->operands[0].u.val];
                        if (tiid == PIR_INVALID_ID || !c->inst_fused[tiid]) continue;
                        const PirInst *tr = &c->fn->insts.data[tiid];
                        if (tr->op != PIR_OP_TRUNC || tr->operands[0].kind != PIR_OPER_VAL) continue;
                        PirInstId miid = c->val_def_inst[tr->operands[0].u.val];
                        if (miid != PIR_INVALID_ID && c->inst_fused[miid] &&
                            c->fn->insts.data[miid].op == PIR_OP_MUL) {
                            const PirInst *ml = &c->fn->insts.data[miid];
                            MVReg ma  = mat_op(c, &ml->operands[0], loc);
                            MVReg mb  = mat_op(c, &ml->operands[1], loc);
                            MVReg acc = mat_op(c, &inst->operands[1u - k], loc);
                            emit(c, minst_make_4(MI_T2_MLA, 4u, loc,
                                mop_vreg_def(dst), mop_vreg_use(ma), mop_vreg_use(mb), mop_vreg_use(acc)));
                            return;
                        }
                    }
                }
                /* Fused MLA / MLS (and ARMv7E-M DSP smlabb for 16x16->32+acc!) */
                if (c->is_fusion_root && c->is_fusion_root[iid]) {
                    uint32_t start_k = is_add ? 0u : 1u;
                    for (uint32_t k = start_k; k < 2u; ++k) {
                        if (inst->operands[k].kind != PIR_OPER_VAL) continue;
                        PirInstId miid = c->val_def_inst[inst->operands[k].u.val];
                        if (miid != PIR_INVALID_ID && c->inst_fused[miid] &&
                            c->fn->insts.data[miid].op == PIR_OP_MUL) {
                            const PirInst *ml = &c->fn->insts.data[miid];
                            bool use_smlabb = (is_add && t2_has_dsp(c->target) &&
                                               t2_is_sext_i16(c, &ml->operands[0]) &&
                                               t2_is_sext_i16(c, &ml->operands[1]));
                            PirOperand op_a = ml->operands[0], op_b = ml->operands[1];
                            if (use_smlabb) {
                                if (op_a.kind == PIR_OPER_VAL && c->val_def_inst[op_a.u.val] != PIR_INVALID_ID) {
                                    const PirInst *da = &c->fn->insts.data[c->val_def_inst[op_a.u.val]];
                                    if (da->op == PIR_OP_SEXT && t2_val_width(da->operands[0].type) == 2u) {
                                        op_a = da->operands[0];
                                    }
                                }
                                if (op_b.kind == PIR_OPER_VAL && c->val_def_inst[op_b.u.val] != PIR_INVALID_ID) {
                                    const PirInst *db = &c->fn->insts.data[c->val_def_inst[op_b.u.val]];
                                    if (db->op == PIR_OP_SEXT && t2_val_width(db->operands[0].type) == 2u) {
                                        op_b = db->operands[0];
                                    }
                                }
                            }
                            MVReg ma  = mat_op(c, &op_a, loc);
                            MVReg mb  = mat_op(c, &op_b, loc);
                            MVReg acc = mat_op(c, &inst->operands[1u - k], loc);
                            MInst ma_i = minst_make_4(is_add ? MI_T2_MLA : MI_T2_MLS, 4u, loc,
                                mop_vreg_def(dst), mop_vreg_use(ma), mop_vreg_use(mb), mop_vreg_use(acc));
                            if (use_smlabb) {
                                ma_i.aux_id = 1u; /* smlabb (1 cycle on Cortex-M4/M7!) */
                            }
                            emit(c, ma_i);
                            return;
                        }
                    }
                }
                if (!is_add && t2_op_is_zero_int(c, &inst->operands[0])) {
                    MVReg rhs = mat_op(c, &inst->operands[1], loc);
                    emit(c, minst_make_2(MI_T2_NEG, 4u, loc, mop_vreg_def(dst), mop_vreg_use(rhs)));
                    return;
                }
                uint32_t raw_lhs = 0u;
                if (!is_add && (c->target->arch == PIR_ARCH_THUMB2 || c->target->arch == PIR_ARCH_ARM32) &&
                    t2_eval_const_u32(c, &inst->operands[0], &raw_lhs) &&
                    t2_is_mod_imm(raw_lhs)) {
                    MVReg rhs = mat_op(c, &inst->operands[1], loc);
                    MInst rsb = minst_make_3(MI_T2_ADDI, 4u, loc,
                        mop_vreg_def(dst), mop_vreg_use(rhs), mop_imm((int64_t)(uint64_t)raw_lhs));
                    rsb.aux_id = 1u; /* rsb.w rd, rn, #imm */
                    emit(c, rsb);
                    return;
                }
                MVReg lhs = mat_op(c, &inst->operands[0], loc);
                if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                    uint32_t raw = pir_isel_eval_imm_u32(&inst->operands[1]);
                    if (is_add) {
                        emit(c, minst_make_3(MI_T2_ADDI, 4u, loc,
                            mop_vreg_def(dst), mop_vreg_use(lhs), mop_imm((int64_t)(int32_t)raw)));
                        return;
                    } else if (raw != 0x80000000u) {
                        emit(c, minst_make_3(MI_T2_ADDI, 4u, loc,
                            mop_vreg_def(dst), mop_vreg_use(lhs), mop_imm(-(int64_t)(int32_t)raw)));
                        return;
                    }
                }
                MVReg rhs = mat_op(c, &inst->operands[1], loc);
                MInst m = minst_make_3(is_add ? MI_T2_ADD : MI_T2_SUB, 4u, loc,
                    mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(rhs));
                emit(c, m);
                return;
            }

            /* Trapping overflow check */
            MVReg lhs = mat_ext(c, &inst->operands[0], w, trap_s, loc);
            MVReg rhs = mat_ext(c, &inst->operands[1], w, trap_s, loc);
            MVReg raw = new_gp(c);
            emit(c, minst_make_3(is_add ? MI_T2_ADD : MI_T2_SUB, 4u, loc,
                mop_vreg_def(raw), mop_vreg_use(lhs), mop_vreg_use(rhs)));

            if (w < 4u) {
                MVReg ext_r = new_gp(c);
                emit_ext(c, ext_r, raw, w, trap_s, loc);
                emit_trap_if_cmp(c, MCOND_NE, raw, ext_r, loc);
            } else if (trap_u) {
                emit_trap_if_cmp(c, MCOND_CC, is_add ? raw : lhs, is_add ? lhs : rhs, loc);
            } else {
                /* Signed 32-bit overflow:
                 * add: ((raw ^ lhs) & (raw ^ rhs)) < 0
                 * sub: ((lhs ^ rhs) & (raw ^ lhs)) < 0 */
                MVReg x1 = new_gp(c), x2 = new_gp(c), ov = new_gp(c);
                emit(c, minst_make_3(MI_T2_XOR, 4u, loc,
                    mop_vreg_def(x1), mop_vreg_use(is_add ? raw : lhs), mop_vreg_use(is_add ? lhs : rhs)));
                emit(c, minst_make_3(MI_T2_XOR, 4u, loc,
                    mop_vreg_def(x2), mop_vreg_use(raw), mop_vreg_use(is_add ? rhs : lhs)));
                emit(c, minst_make_3(MI_T2_AND, 4u, loc,
                    mop_vreg_def(ov), mop_vreg_use(x1), mop_vreg_use(x2)));
                emit_trap_if_cmpi(c, MCOND_LT, ov, 0u, loc);
            }
            emit_copy(c, dst, raw, 4u, loc);
            return;
        }

        case PIR_OP_MUL: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t w = t2_val_width(inst->ty);
            bool trap_s = (inst->flags & PIR_FLAG_TRAP_S) != 0u;
            bool trap_u = (inst->flags & PIR_FLAG_TRAP_U) != 0u;

            if (!trap_s && !trap_u) {
                uint32_t cval = 0u;
                const PirOperand *other = NULL;
                if (t2_try_eval_const_u32(c, &inst->operands[1], &cval)) {
                    other = &inst->operands[0];
                } else if (t2_try_eval_const_u32(c, &inst->operands[0], &cval)) {
                    other = &inst->operands[1];
                }
                if (other != NULL) {
                    if (cval == 0u) {
                        emit_li(c, dst, 0u, loc);
                        return;
                    }
                    if (cval == 1u) {
                        MVReg x = mat_op(c, other, loc);
                        emit_copy(c, dst, x, 4u, loc);
                        return;
                    }
                    if ((cval & (cval - 1u)) == 0u) {
                        uint32_t sh = 0u, t = cval;
                        while ((t & 1u) == 0u) { sh++; t >>= 1u; }
                        MVReg x = mat_op(c, other, loc);
                        emit(c, minst_make_3(MI_T2_SHLI, 4u, loc,
                            mop_vreg_def(dst), mop_vreg_use(x), mop_imm((int64_t)sh)));
                        return;
                    }
                    if (c->target->arch == PIR_ARCH_THUMB2 || c->target->arch == PIR_ARCH_ARM32) {
                        /* (2^k + 1) -> add.w dst, x, x, lsl #k (3, 5, 9, 17, 33, ...) */
                        uint32_t cm1 = cval - 1u;
                        if (cm1 >= 2u && (cm1 & (cm1 - 1u)) == 0u) {
                            uint32_t sh = 0u, t = cm1;
                            while ((t & 1u) == 0u) { sh++; t >>= 1u; }
                            MVReg x = mat_op(c, other, loc);
                            MInst ad = minst_make_3(MI_T2_ADD, 4u, loc,
                                mop_vreg_def(dst), mop_vreg_use(x), mop_vreg_use(x));
                            ad.aux_id = 1u; ad.aux_width = (uint8_t)sh;
                            emit(c, ad);
                            return;
                        }
                        /* (2^k - 1) -> rsb.w dst, x, x, lsl #k (7, 15, 31, 63, ...) */
                        uint32_t cp1 = cval + 1u;
                        if (cp1 >= 4u && (cp1 & (cp1 - 1u)) == 0u) {
                            uint32_t sh = 0u, t = cp1;
                            while ((t & 1u) == 0u) { sh++; t >>= 1u; }
                            MVReg x = mat_op(c, other, loc);
                            MInst sb = minst_make_3(MI_T2_SUB, 4u, loc,
                                mop_vreg_def(dst), mop_vreg_use(x), mop_vreg_use(x));
                            sb.aux_id = 7u; sb.aux_width = (uint8_t)sh; /* rsb.w rd, rn, rm, lsl #sh */
                            emit(c, sb);
                            return;
                        }
                    } else if (c->target->arch == PIR_ARCH_THUMB1) {
                        /* Thumb-1 muls cannot encode an immediate: materialize via MI_T2_LI cache. */
                        MVReg x = mat_op(c, other, loc);
                        MVReg cv = mat_t1_imm(c, cval, loc);
                        emit(c, minst_make_3(MI_T2_MUL, 4u, loc,
                            mop_vreg_def(dst), mop_vreg_use(x), mop_vreg_use(cv)));
                        return;
                    }
                }
                MVReg lhs = mat_op(c, &inst->operands[0], loc);
                MVReg rhs = mat_op(c, &inst->operands[1], loc);
                MInst ml = minst_make_3(MI_T2_MUL, 4u, loc,
                    mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(rhs));
                emit(c, ml);
                return;
            }

            MVReg lhs = mat_ext(c, &inst->operands[0], w, trap_s, loc);
            MVReg rhs = mat_ext(c, &inst->operands[1], w, trap_s, loc);
            if (w < 4u) {
                MVReg raw = new_gp(c);
                emit(c, minst_make_3(MI_T2_MUL, 4u, loc,
                    mop_vreg_def(raw), mop_vreg_use(lhs), mop_vreg_use(rhs)));
                MVReg ext_r = new_gp(c);
                emit_ext(c, ext_r, raw, w, trap_s, loc);
                emit_trap_if_cmp(c, MCOND_NE, raw, ext_r, loc);
                emit_copy(c, dst, raw, 4u, loc);
            } else {
                MVReg lo = new_gp(c), hi = new_gp(c);
                if (c->target->arch == PIR_ARCH_THUMB2) {
                    MInst mw = minst_make_4(MI_T2_MUL_WIDE, 4u, loc,
                        mop_vreg_def(lo), mop_vreg_def(hi), mop_vreg_use(lhs), mop_vreg_use(rhs));
                    mw.is_signed = trap_s;
                    emit(c, mw);
                } else {
                    MVReg p_lhs = new_gp(c); c->mf->vregs.data[p_lhs].fixed_preg = T2_R0;
                    MVReg p_rhs = new_gp(c); c->mf->vregs.data[p_rhs].fixed_preg = T2_R1;
                    MVReg p_rlo = new_gp(c); c->mf->vregs.data[p_rlo].fixed_preg = T2_R2;
                    MVReg p_rhi = new_gp(c); c->mf->vregs.data[p_rhi].fixed_preg = T2_R3;
                    MPCopyEntry ents[2];
                    memset(ents, 0, sizeof(ents));
                    ents[0].dst = p_lhs; ents[0].src = lhs; ents[0].rclass = MREG_CLASS_GP; ents[0].byte_size = 4u;
                    ents[1].dst = p_rhs; ents[1].src = rhs; ents[1].rclass = MREG_CLASS_GP; ents[1].byte_size = 4u;
                    MInst pc = minst_make(MI_PCOPY, 4u, loc);
                    pc.aux_id = mfunc_add_pcopy(c->mf, ents, 2u);
                    emit(c, pc);
                    MInst mw = minst_make_4(MI_T2_MUL_WIDE, 4u, loc,
                        mop_vreg_def_ec(p_rlo), mop_vreg_def_ec(p_rhi), mop_vreg_use(p_lhs), mop_vreg_use(p_rhs));
                    mw.is_signed = trap_s;
                    emit(c, mw);
                    emit_copy(c, lo, p_rlo, 4u, loc);
                    emit_copy(c, hi, p_rhi, 4u, loc);
                }
                if (trap_u) {
                    emit_trap_if_nz(c, hi, loc);
                } else {
                    MVReg sgn = new_gp(c);
                    emit(c, minst_make_3(MI_T2_ASRI, 4u, loc,
                        mop_vreg_def(sgn), mop_vreg_use(lo), mop_imm(31)));
                    emit_trap_if_cmp(c, MCOND_NE, hi, sgn, loc);
                }
                emit_copy(c, dst, lo, 4u, loc);
            }
            return;
        }

        case PIR_OP_MUL_WIDE_U:
        case PIR_OP_MUL_WIDE_S: {
            bool is_s = (inst->op == PIR_OP_MUL_WIDE_S);
            uint8_t w = t2_val_width(inst->ty);
            MVReg dlo = c->val_vreg[inst->results[0]];
            MVReg dhi = c->val_vreg[inst->results[1]];
            uint32_t zc0 = 0u, zc1 = 0u;
            if ((t2_try_eval_const_u32(c, &inst->operands[0], &zc0) && zc0 == 0u) ||
                (t2_try_eval_const_u32(c, &inst->operands[1], &zc1) && zc1 == 0u)) {
                emit_li(c, dlo, 0u, loc);
                if (!c->val_uses || inst->results[1] == PIR_INVALID_ID ||
                    c->val_uses[inst->results[1]] > 0u) {
                    emit_li(c, dhi, 0u, loc);
                }
                return;
            }
            if (w == 4u && c->val_uses && inst->results[1] != PIR_INVALID_ID &&
                c->val_uses[inst->results[1]] == 0u) {
                /* High half is completely dead: lower directly to 32-bit shift/copy/mul! */
                uint32_t cval = 0u;
                const PirOperand *other = NULL;
                if (t2_try_eval_const_u32(c, &inst->operands[0], &cval)) {
                    other = &inst->operands[1];
                } else if (t2_try_eval_const_u32(c, &inst->operands[1], &cval)) {
                    other = &inst->operands[0];
                }
                if (other != NULL) {
                    if (cval == 0u) {
                        emit_li(c, dlo, 0u, loc);
                        return;
                    }
                    if (cval == 1u) {
                        MVReg ov = mat_op(c, other, loc);
                        emit_copy(c, dlo, ov, 4u, loc);
                        return;
                    }
                    if ((cval & (cval - 1u)) == 0u) {
                        uint32_t sh = 0u;
                        uint32_t tmp = cval;
                        while ((tmp & 1u) == 0u) { sh++; tmp >>= 1u; }
                        MVReg ov = mat_op(c, other, loc);
                        emit(c, minst_make_3(MI_T2_SHLI, 4u, loc,
                            mop_vreg_def(dlo), mop_vreg_use(ov), mop_imm((int64_t)sh)));
                        return;
                    }
                }
                MVReg lhs = mat_op(c, &inst->operands[0], loc);
                MVReg rhs = mat_op(c, &inst->operands[1], loc);
                emit(c, minst_make_3(MI_T2_MUL, 4u, loc,
                    mop_vreg_def(dlo), mop_vreg_use(lhs), mop_vreg_use(rhs)));
                return;
            }
            MVReg lhs = mat_ext(c, &inst->operands[0], w, is_s, loc);
            MVReg rhs = mat_ext(c, &inst->operands[1], w, is_s, loc);
            if (w < 4u) {
                MVReg prod = new_gp(c);
                emit(c, minst_make_3(MI_T2_MUL, 4u, loc,
                    mop_vreg_def(prod), mop_vreg_use(lhs), mop_vreg_use(rhs)));
                emit_copy(c, dlo, prod, 4u, loc);
                emit(c, minst_make_3(is_s ? MI_T2_ASRI : MI_T2_LSRI, 4u, loc,
                    mop_vreg_def(dhi), mop_vreg_use(prod), mop_imm((int64_t)(w * 8u))));
            } else if (c->target->arch == PIR_ARCH_THUMB2) {
                MInst mw = minst_make_4(MI_T2_MUL_WIDE, 4u, loc,
                    mop_vreg_def(dlo), mop_vreg_def(dhi), mop_vreg_use(lhs), mop_vreg_use(rhs));
                mw.is_signed = is_s;
                emit(c, mw);
            } else {
                MVReg p_lhs = new_gp(c); c->mf->vregs.data[p_lhs].fixed_preg = T2_R0;
                MVReg p_rhs = new_gp(c); c->mf->vregs.data[p_rhs].fixed_preg = T2_R1;
                MVReg p_rlo = new_gp(c); c->mf->vregs.data[p_rlo].fixed_preg = T2_R2;
                MVReg p_rhi = new_gp(c); c->mf->vregs.data[p_rhi].fixed_preg = T2_R3;
                MPCopyEntry ents[2];
                memset(ents, 0, sizeof(ents));
                ents[0].dst = p_lhs; ents[0].src = lhs; ents[0].rclass = MREG_CLASS_GP; ents[0].byte_size = 4u;
                ents[1].dst = p_rhs; ents[1].src = rhs; ents[1].rclass = MREG_CLASS_GP; ents[1].byte_size = 4u;
                MInst pc = minst_make(MI_PCOPY, 4u, loc);
                pc.aux_id = mfunc_add_pcopy(c->mf, ents, 2u);
                emit(c, pc);
                MInst mw = minst_make_4(MI_T2_MUL_WIDE, 4u, loc,
                    mop_vreg_def_ec(p_rlo), mop_vreg_def_ec(p_rhi), mop_vreg_use(p_lhs), mop_vreg_use(p_rhs));
                mw.is_signed = is_s;
                emit(c, mw);
                emit_copy(c, dlo, p_rlo, 4u, loc);
                emit_copy(c, dhi, p_rhi, 4u, loc);
            }
            return;
        }

        case PIR_OP_DIV_S:
        case PIR_OP_DIV_U:
        case PIR_OP_REM_S:
        case PIR_OP_REM_U:
            isel_div_rem(c, inst, loc);
            return;

        case PIR_OP_AND:
        case PIR_OP_OR:
        case PIR_OP_XOR: {
            MVReg dst = c->val_vreg[inst->results[0]];
            if (inst->op == PIR_OP_OR && c->is_fusion_root &&
                (c->is_fusion_root[iid] == 7u || c->is_fusion_root[iid] == 8u)) {
                T2LoadB32Match bm;
                if (t2_match_load_b32(c, c->cur_pir_blk, 0u, iid, true, &bm)) {
                    MVReg ld_dst = bm.is_be ? new_gp(c) : dst;
                    bool emitted_slot = false;
                    if (bm.base_op.kind == PIR_OPER_VAL && c->val_def_inst) {
                        PirInstId biid = c->val_def_inst[bm.base_op.u.val];
                        if (biid != PIR_INVALID_ID &&
                            c->fn->insts.data[biid].op == PIR_OP_ALLOCA_PTR &&
                            c->alloca_slot && c->alloca_slot[biid] != UINT32_MAX) {
                            emit(c, minst_make_3(MI_T2_LD, 4u, loc,
                                mop_vreg_def(ld_dst), mop_slot(c->alloca_slot[biid]),
                                mop_imm(bm.base_disp)));
                            emitted_slot = true;
                        }
                    }
                    if (!emitted_slot) {
                        MVReg base = mat_op(c, &bm.base_op, loc);
                        emit(c, minst_make_3(MI_T2_LD, 4u, loc,
                            mop_vreg_def(ld_dst), mop_vreg_use(base), mop_imm(bm.base_disp)));
                    }
                    if (bm.is_be) {
                        MInst rev = minst_make_2(MI_T2_BITOP, 4u, loc,
                            mop_vreg_def(dst), mop_vreg_use(ld_dst));
                        rev.aux_id = 2u; /* rev */
                        emit(c, rev);
                    }
                    return;
                }
            }
            if (inst->op == PIR_OP_AND && (c->target->arch == PIR_ARCH_THUMB2 || c->target->arch == PIR_ARCH_ARM32)) {
                PirOperand ub_src;
                uint32_t ub_lsb = 0u, ub_w = 0u;
                PirInstId ub_shr = PIR_INVALID_ID, ub_tr = PIR_INVALID_ID;
                if (t2_match_ubfx(c, inst, &ub_src, &ub_lsb, &ub_w, &ub_shr, &ub_tr)) {
                    MVReg s = mat_op(c, &ub_src, loc);
                    MInst bf = minst_make_3(MI_T2_BITOP, 4u, loc,
                        mop_vreg_def(dst), mop_vreg_use(s),
                        mop_imm((int64_t)((ub_w << 8u) | ub_lsb)));
                    bf.aux_id = 5u; /* ubfx */
                    emit(c, bf);
                    return;
                }
            }
            if (inst->op == PIR_OP_OR && c->rot_or_amt && c->rot_or_amt[iid] != 0u) {
                PirInstId s0 = c->val_def_inst[inst->operands[0].u.val];
                MVReg x = mat_op(c, &c->fn->insts.data[s0].operands[0], loc);
                MInst ror = minst_make_3(MI_T2_LSRI, 4u, loc,
                    mop_vreg_def(dst), mop_vreg_use(x), mop_imm((int64_t)c->rot_or_amt[iid]));
                ror.aux_id = 1u; /* ROR immediate (Thumb-2 only) */
                emit(c, ror);
                return;
            }
            if (c->alu_sh_op && c->alu_sh_op[iid] >= 5u && c->alu_sh_op[iid] <= 9u &&
                inst->op == PIR_OP_AND) {
                uint32_t side  = (uint32_t)c->alu_sh_side[iid];
                uint32_t other = 1u - side;
                PirInstId xiid = c->val_def_inst[inst->operands[side].u.val];
                const PirOperand *not_src = t2_not_src_op(c, xiid);
                MVReg lhs = mat_op(c, &inst->operands[other], loc);
                MVReg rhs;
                MInst m;
                if (c->alu_sh_op[iid] >= 6u) {
                    PirInstId siid = c->val_def_inst[not_src->u.val];
                    rhs = mat_op(c, t2_shifted_src_op(c, siid), loc);
                    m = minst_make_3(MI_T2_AND, 4u, loc,
                        mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(rhs));
                    m.aux_lane2 = 1u; /* bic */
                    m.aux_id    = (uint32_t)(c->alu_sh_op[iid] - 5u); /* 1..4 = lsl/lsr/asr/ror */
                    m.aux_width = c->alu_sh_amt[iid];
                } else {
                    rhs = mat_op(c, not_src, loc);
                    m = minst_make_3(MI_T2_AND, 4u, loc,
                        mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(rhs));
                    m.aux_lane2 = 1u; /* bic */
                }
                emit(c, m);
                return;
            }
            if (c->alu_sh_op && c->alu_sh_op[iid] == 10u && inst->op == PIR_OP_XOR) {
                uint32_t side  = (uint32_t)c->alu_sh_side[iid];
                uint32_t other = 1u - side;
                PirIselDisjointOrMatch dm;
                if (pir_isel_match_disjoint_shift_or(c->fn, c->val_uses, c->inst_fused,
                                                     NULL, true, c->cur_pir_blk,
                                                     &inst->operands[side], inst->ty, &dm)) {
                    MVReg z  = mat_op(c, &inst->operands[other], loc);
                    MVReg ru = mat_op(c, &dm.shr_src, loc);
                    MVReg rv = mat_op(c, &dm.shl_src, loc);
                    MVReg tmp = new_gp(c);
                    MInst e1 = minst_make_3(MI_T2_XOR, 4u, loc,
                        mop_vreg_def(tmp), mop_vreg_use(z), mop_vreg_use(ru));
                    e1.aux_id    = 2u; /* lsr */
                    e1.aux_width = dm.shr_amt;
                    emit(c, e1);
                    MInst e2 = minst_make_3(MI_T2_XOR, 4u, loc,
                        mop_vreg_def(dst), mop_vreg_use(tmp), mop_vreg_use(rv));
                    e2.aux_id    = 1u; /* lsl */
                    e2.aux_width = dm.shl_amt;
                    emit(c, e2);
                    return;
                }
            }
            if (c->alu_sh_op && c->alu_sh_op[iid] >= 1u && c->alu_sh_op[iid] <= 4u) {
                uint32_t side  = (uint32_t)c->alu_sh_side[iid];
                uint32_t other = 1u - side;
                PirInstId siid = c->val_def_inst[inst->operands[side].u.val];
                MVReg lhs = mat_op(c, &inst->operands[other], loc);
                MVReg rhs = mat_op(c, t2_shifted_src_op(c, siid), loc);
                MOpcode mop = (inst->op == PIR_OP_AND) ? MI_T2_AND
                            : (inst->op == PIR_OP_OR)  ? MI_T2_OR : MI_T2_XOR;
                MInst m = minst_make_3(mop, 4u, loc,
                    mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(rhs));
                m.aux_id    = c->alu_sh_op[iid];
                m.aux_width = c->alu_sh_amt[iid];
                emit(c, m);
                return;
            }
            const PirOperand *imm_op = NULL;
            const PirOperand *reg_op = NULL;
            if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                imm_op = &inst->operands[1];
                reg_op = &inst->operands[0];
            } else if (inst->operands[0].kind == PIR_OPER_IMM_INT) {
                imm_op = &inst->operands[0];
                reg_op = &inst->operands[1];
            }
            uint32_t eval_imm = 0u;
            bool has_imm = false;
            if (imm_op != NULL) {
                eval_imm = pir_isel_eval_imm_u32(imm_op);
                has_imm  = true;
            } else if (c->target->arch == PIR_ARCH_THUMB1 && inst->op == PIR_OP_AND) {
                uint32_t cm = 0u;
                if (t2_eval_const_u32(c, &inst->operands[1], &cm) &&
                    cm > 0u && cm != 0xFFFFFFFFu && (cm & (cm + 1u)) == 0u) {
                    eval_imm = cm;
                    reg_op   = &inst->operands[0];
                    has_imm  = true;
                } else if (t2_eval_const_u32(c, &inst->operands[0], &cm) &&
                           cm > 0u && cm != 0xFFFFFFFFu && (cm & (cm + 1u)) == 0u) {
                    eval_imm = cm;
                    reg_op   = &inst->operands[1];
                    has_imm  = true;
                }
            }
            if (has_imm) {
                uint32_t imm = eval_imm;
                if (inst->op == PIR_OP_AND && imm == 0u) {
                    emit_li(c, dst, 0u, loc);
                    return;
                }
                if (inst->op == PIR_OP_OR && imm == 0xFFFFFFFFu) {
                    emit_li(c, dst, 0xFFFFFFFFu, loc);
                    return;
                }
                MVReg lhs = mat_op(c, reg_op, loc);
                if ((inst->op == PIR_OP_AND && imm == 0xFFFFFFFFu) ||
                    ((inst->op == PIR_OP_OR || inst->op == PIR_OP_XOR) && imm == 0u)) {
                    emit_copy(c, dst, lhs, 4u, loc);
                    return;
                }
                if (c->target->arch == PIR_ARCH_THUMB1) {
                    /* Keep zero-scratch native Thumb-1 encodings (uxtb/uxth/lsls+lsrs/mvns);
                     * materialize all other masks via explicit MI_T2_LI vregs so RA allocates/
                     * caches them cleanly instead of thumb1_encode pushing/popping a scratch. */
                    bool t1_native =
                        (inst->op == PIR_OP_AND &&
                         (imm == 0xFFu || imm == 0xFFFFu ||
                          (imm > 0u && imm != 0xFFFFFFFFu && (imm & (imm + 1u)) == 0u))) ||
                        (inst->op == PIR_OP_XOR && imm == 0xFFFFFFFFu);
                    if (!t1_native) {
                        if (inst->op == PIR_OP_AND && (~imm) <= 255u) {
                            MVReg inv_r = mat_t1_imm(c, ~imm, loc);
                            MInst bic = minst_make_3(MI_T2_AND, 4u, loc,
                                mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(inv_r));
                            bic.aux_lane2 = 1u; /* bics */
                            emit(c, bic);
                            return;
                        }
                        MVReg rhs = mat_t1_imm(c, imm, loc);
                        MOpcode mop = (inst->op == PIR_OP_AND) ? MI_T2_AND
                                    : (inst->op == PIR_OP_OR)  ? MI_T2_OR : MI_T2_XOR;
                        emit(c, minst_make_3(mop, 4u, loc,
                            mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(rhs)));
                        return;
                    }
                }
                MOpcode mop = (inst->op == PIR_OP_AND) ? MI_T2_ANDI
                            : (inst->op == PIR_OP_OR)  ? MI_T2_ORI : MI_T2_XORI;
                MInst m = minst_make_3(mop, 4u, loc,
                    mop_vreg_def(dst), mop_vreg_use(lhs), mop_imm((int64_t)(int32_t)imm));
                emit(c, m);
            } else {
                MVReg lhs = mat_op(c, &inst->operands[0], loc);
                MVReg rhs = mat_op(c, &inst->operands[1], loc);
                MOpcode mop = (inst->op == PIR_OP_AND) ? MI_T2_AND
                            : (inst->op == PIR_OP_OR)  ? MI_T2_OR : MI_T2_XOR;
                emit(c, minst_make_3(mop, 4u, loc, mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(rhs)));
            }
            return;
        }

        case PIR_OP_ROTL:
        case PIR_OP_ROTR: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t w = t2_val_width(inst->ty);
            uint32_t bits = (uint32_t)w * 8u;
            bool is_rotl = (inst->op == PIR_OP_ROTL);
            if (w == 4u && c->target->arch == PIR_ARCH_THUMB1) {
                MVReg lhs = mat_op(c, &inst->operands[0], loc);
                uint32_t k_raw = 0u;
                if (t2_try_eval_const_u32(c, &inst->operands[1], &k_raw)) {
                    uint32_t k = k_raw & 31u;
                    uint32_t rk = is_rotl ? ((32u - k) & 31u) : k;
                    if (rk == 0u) {
                        emit_copy(c, dst, lhs, 4u, loc);
                    } else {
                        MVReg rkv = mat_t1_imm(c, rk, loc);
                        MInst ror = minst_make_3(MI_T2_LSR, 4u, loc,
                            mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(rkv));
                        ror.aux_id = 1u; /* Thumb-1 RORS Rdn, Rm with explicit MI_T2_LI count */
                        emit(c, ror);
                    }
                } else {
                    MVReg rhs = mat_op(c, &inst->operands[1], loc);
                    MVReg cnt = rhs;
                    if (is_rotl) {
                        cnt = new_gp(c);
                        emit(c, minst_make_2(MI_T2_NEG, 4u, loc,
                            mop_vreg_def(cnt), mop_vreg_use(rhs)));
                    }
                    MInst ror = minst_make_3(MI_T2_LSR, 4u, loc,
                        mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(cnt));
                    ror.aux_id = 1u; /* Thumb-1 RORS Rdn, Rm */
                    emit(c, ror);
                }
                return;
            }
            if (w == 4u && (c->target->arch == PIR_ARCH_THUMB2 || c->target->arch == PIR_ARCH_ARM32)) {
                MVReg lhs = mat_op(c, &inst->operands[0], loc);
                uint32_t k_raw = 0u;
                if (t2_try_eval_const_u32(c, &inst->operands[1], &k_raw)) {
                    uint32_t k = k_raw & 31u;
                    uint32_t rk = is_rotl ? ((32u - k) & 31u) : k;
                    if (rk == 0u) {
                        emit_copy(c, dst, lhs, 4u, loc);
                    } else {
                        MInst ror = minst_make_3(MI_T2_LSRI, 4u, loc,
                            mop_vreg_def(dst), mop_vreg_use(lhs), mop_imm((int64_t)rk));
                        ror.aux_id = 1u; /* ROR immediate (Thumb-2 only) */
                        emit(c, ror);
                    }
                } else {
                    MVReg rhs = mat_op(c, &inst->operands[1], loc);
                    MVReg cnt = rhs;
                    if (is_rotl) {
                        cnt = new_gp(c);
                        emit(c, minst_make_2(MI_T2_NEG, 4u, loc,
                            mop_vreg_def(cnt), mop_vreg_use(rhs)));
                    }
                    MInst ror = minst_make_3(MI_T2_LSR, 4u, loc,
                        mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(cnt));
                    ror.aux_id = 1u; /* ROR register (Thumb-2 only) */
                    emit(c, ror);
                }
                return;
            }
            /* Fallback shift-or expansion for non-Thumb-2 or sub-word widths. */
            MVReg lhs = mat_ext(c, &inst->operands[0], w, false, loc);
            if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                uint32_t k = pir_isel_eval_imm_u32(&inst->operands[1]) & (bits - 1u);
                if (k == 0u) { emit_copy(c, dst, lhs, 4u, loc); return; }
                MVReg a = new_gp(c), b = new_gp(c);
                emit(c, minst_make_3(is_rotl ? MI_T2_SHLI : MI_T2_LSRI, 4u, loc,
                    mop_vreg_def(a), mop_vreg_use(lhs), mop_imm((int64_t)k)));
                emit(c, minst_make_3(is_rotl ? MI_T2_LSRI : MI_T2_SHLI, 4u, loc,
                    mop_vreg_def(b), mop_vreg_use(lhs), mop_imm((int64_t)(bits - k))));
                emit(c, minst_make_3(MI_T2_OR, 4u, loc,
                    mop_vreg_def(dst), mop_vreg_use(a), mop_vreg_use(b)));
            } else {
                MVReg rhs = mat_ext(c, &inst->operands[1], w, false, loc);
                MVReg s1 = new_gp(c), nr = new_gp(c), s2 = new_gp(c);
                MVReg a = new_gp(c), b = new_gp(c);
                emit(c, minst_make_3(MI_T2_ANDI, 4u, loc,
                    mop_vreg_def(s1), mop_vreg_use(rhs), mop_imm((int64_t)(bits - 1u))));
                emit(c, minst_make_2(MI_T2_NEG, 4u, loc, mop_vreg_def(nr), mop_vreg_use(rhs)));
                emit(c, minst_make_3(MI_T2_ANDI, 4u, loc,
                    mop_vreg_def(s2), mop_vreg_use(nr), mop_imm((int64_t)(bits - 1u))));
                emit(c, minst_make_3(is_rotl ? MI_T2_SHL : MI_T2_LSR, 4u, loc,
                    mop_vreg_def(a), mop_vreg_use(lhs), mop_vreg_use(s1)));
                emit(c, minst_make_3(is_rotl ? MI_T2_LSR : MI_T2_SHL, 4u, loc,
                    mop_vreg_def(b), mop_vreg_use(lhs), mop_vreg_use(s2)));
                emit(c, minst_make_3(MI_T2_OR, 4u, loc,
                    mop_vreg_def(dst), mop_vreg_use(a), mop_vreg_use(b)));
            }
            return;
        }

        case PIR_OP_BITREV: {
            uint8_t w = t2_val_width(inst->ty);
            if (w == 4u && pir_arm_has_rbit(c->target)) {
                MVReg dst = c->val_vreg[inst->results[0]];
                MVReg src = mat_op(c, &inst->operands[0], loc);
                MInst b = minst_make_2(MI_T2_BITOP, 4u, loc,
                    mop_vreg_def(dst), mop_vreg_use(src));
                b.aux_id = 3u; /* rbit */
                emit(c, b);
                return;
            }
            pir_diag_error(c->diag, inst->src_line, 0u,
                           "Thumb-2 ISel: unsupported BITREV width %u", (unsigned)w);
            c->ok = false;
            return;
        }

        case PIR_OP_SHL:
        case PIR_OP_SHR:
        case PIR_OP_SAR: {
            MVReg dst = c->val_vreg[inst->results[0]];
            if (inst->op == PIR_OP_SHR &&
                (c->target->arch == PIR_ARCH_THUMB2 || c->target->arch == PIR_ARCH_ARM32) &&
                c->is_fusion_root && c->is_fusion_root[iid] == 3u) {
                PirOperand ub_src;
                uint32_t ub_lsb = 0u, ub_w = 0u;
                PirInstId ub_shr = PIR_INVALID_ID, ub_tr = PIR_INVALID_ID;
                if (t2_match_ubfx(c, inst, &ub_src, &ub_lsb, &ub_w, &ub_shr, &ub_tr)) {
                    MVReg s = mat_op(c, &ub_src, loc);
                    MInst bf = minst_make_3(MI_T2_BITOP, 4u, loc,
                        mop_vreg_def(dst), mop_vreg_use(s),
                        mop_imm((int64_t)((ub_w << 8u) | ub_lsb)));
                    bf.aux_id = 5u; /* ubfx */
                    emit(c, bf);
                    return;
                }
            }
            if (inst->op == PIR_OP_SHL && c->target->arch == PIR_ARCH_THUMB1 &&
                c->is_fusion_root && c->is_fusion_root[iid] == 9u) {
                PirOperand bf_x;
                uint32_t bf_w = 0u, bf_s = 0u;
                if (t1_match_bitfield_shl(c, inst, &bf_x, &bf_w, &bf_s, NULL)) {
                    MVReg xv = mat_op(c, &bf_x, loc);
                    if (bf_w + bf_s >= 32u) {
                        emit(c, minst_make_3(MI_T2_SHLI, 4u, loc,
                            mop_vreg_def(dst), mop_vreg_use(xv), mop_imm((int64_t)bf_s)));
                    } else {
                        MVReg tmp = new_gp(c);
                        emit(c, minst_make_3(MI_T2_SHLI, 4u, loc,
                            mop_vreg_def(tmp), mop_vreg_use(xv), mop_imm((int64_t)(32u - bf_w))));
                        emit(c, minst_make_3(MI_T2_LSRI, 4u, loc,
                            mop_vreg_def(dst), mop_vreg_use(tmp), mop_imm((int64_t)(32u - bf_w - bf_s))));
                    }
                    return;
                }
            }
            uint8_t w = t2_val_width(inst->ty);
            uint32_t bits = (uint32_t)w * 8u;
            bool is_sar = (inst->op == PIR_OP_SAR);
            bool is_shr = (inst->op == PIR_OP_SHR || is_sar);
            MVReg lhs;
            if (c->target->arch == PIR_ARCH_THUMB1 &&
                inst->operands[1].kind != PIR_OPER_IMM_INT &&
                inst->operands[0].kind == PIR_OPER_IMM_INT) {
                uint32_t lv = pir_isel_eval_imm_u32(&inst->operands[0]);
                if (is_shr && w < 4u) {
                    lv = (w == 1u) ? (is_sar ? (uint32_t)(int32_t)(int8_t)lv  : (lv & 0xFFu))
                                   : (is_sar ? (uint32_t)(int32_t)(int16_t)lv : (lv & 0xFFFFu));
                }
                lhs = mat_t1_imm(c, lv, loc);
            } else {
                lhs = is_shr ? mat_ext(c, &inst->operands[0], w, is_sar, loc)
                             : mat_op(c, &inst->operands[0], loc);
            }

            if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                uint32_t sh = pir_isel_eval_imm_u32(&inst->operands[1]);
                if (inst->flags & PIR_FLAG_TRAP) {
                    if (sh >= bits) { emit(c, minst_make(MI_T2_TRAP, 4u, loc)); return; }
                } else {
                    sh &= (bits - 1u);
                }
                if (sh == 0u) { emit_copy(c, dst, lhs, 4u, loc); return; }
                MOpcode mop = (inst->op == PIR_OP_SHL) ? MI_T2_SHLI
                            : is_sar ? MI_T2_ASRI : MI_T2_LSRI;
                emit(c, minst_make_3(mop, 4u, loc,
                    mop_vreg_def(dst), mop_vreg_use(lhs), mop_imm((int64_t)sh)));
            } else {
                MVReg rhs = mat_ext(c, &inst->operands[1], w, false, loc);
                if (inst->flags & PIR_FLAG_TRAP) {
                    MVReg lim = new_gp(c); emit_li(c, lim, bits, loc);
                    emit_trap_if_cmp(c, MCOND_CS, rhs, lim, loc);
                }
                MVReg shv = rhs;
                if (!(bits == 32u &&
                      ((inst->flags & (PIR_FLAG_TRAP | PIR_FLAG_UNSAFE)) != 0u ||
                       t2_shift_amt_known_lt32(c, &inst->operands[1])))) {
                    shv = new_gp(c);
                    emit(c, minst_make_3(MI_T2_ANDI, 4u, loc,
                        mop_vreg_def(shv), mop_vreg_use(rhs), mop_imm((int64_t)(bits - 1u))));
                }

                MOpcode mop = (inst->op == PIR_OP_SHL) ? MI_T2_SHL
                            : is_sar ? MI_T2_ASR : MI_T2_LSR;
                emit(c, minst_make_3(mop, 4u, loc, mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(shv)));
            }
            return;
        }

        case PIR_OP_CLZ: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t w = t2_val_width(inst->ty);
            MVReg src = mat_ext(c, &inst->operands[0], w, false, loc);
            MVReg raw = (w < 4u) ? new_gp(c) : dst;
            MInst b = minst_make(MI_T2_BITOP, 4u, loc);
            b.aux_id = 0u; b.op_count = 2u; b.ops[0] = mop_vreg_def(raw); b.ops[1] = mop_vreg_use(src);
            emit(c, b);
            if (w < 4u) {
                emit(c, minst_make_3(MI_T2_ADDI, 4u, loc,
                    mop_vreg_def(dst), mop_vreg_use(raw), mop_imm(-(int64_t)(32u - w * 8u))));
            }
            return;
        }

        case PIR_OP_CTZ: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t w = t2_val_width(inst->ty);
            MVReg src = mat_ext(c, &inst->operands[0], w, false, loc);
            if (w < 4u) {
                MVReg sent = new_gp(c);
                uint32_t smask = 1u << (w * 8u);
                if (c->target->arch == PIR_ARCH_THUMB1) {
                    MVReg smr = mat_t1_imm(c, smask, loc);
                    emit(c, minst_make_3(MI_T2_OR, 4u, loc,
                        mop_vreg_def(sent), mop_vreg_use(src), mop_vreg_use(smr)));
                } else {
                    emit(c, minst_make_3(MI_T2_ORI, 4u, loc,
                        mop_vreg_def(sent), mop_vreg_use(src), mop_imm((int64_t)smask)));
                }
                src = sent;
            }
            MInst b = minst_make(MI_T2_BITOP, 4u, loc);
            b.aux_id = 1u; b.op_count = 2u; b.ops[0] = mop_vreg_def(dst); b.ops[1] = mop_vreg_use(src);
            emit(c, b);
            return;
        }

        case PIR_OP_BSWAP: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t w = t2_val_width(inst->ty);
            MVReg src = mat_op(c, &inst->operands[0], loc);
            if (w == 1u) { emit_copy(c, dst, src, 4u, loc); return; }
            MInst b = minst_make(MI_T2_BITOP, w, loc);
            b.aux_id = 2u; b.op_count = 2u; b.ops[0] = mop_vreg_def(dst); b.ops[1] = mop_vreg_use(src);
            emit(c, b);
            return;
        }

        case PIR_OP_POPCNT: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t w = t2_val_width(inst->ty);
            MVReg src = mat_ext(c, &inst->operands[0], w, false, loc);
            MInst b = minst_make(MI_T2_BITOP, 4u, loc);
            b.aux_id = 4u; b.op_count = 2u; b.ops[0] = mop_vreg_def_ec(dst); b.ops[1] = mop_vreg_use(src);
            emit(c, b);
            return;
        }

        case PIR_OP_TRUNC:
        case PIR_OP_PTRTOINT:
        case PIR_OP_ADDRSPACECAST: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg src = mat_op(c, &inst->operands[0], loc);
            emit_copy(c, dst, src, 4u, loc);
            return;
        }

        case PIR_OP_INTTOPTR: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t sw = t2_val_width(inst->operands[0].type);
            uint32_t cv = 0u;
            if (t2_eval_const_u32(c, &inst->operands[0], &cv)) {
                if (sw == 1u) cv &= 0xFFu;
                else if (sw == 2u) cv &= 0xFFFFu;
                emit_li(c, dst, cv, loc);
                return;
            }
            MVReg src = (sw < 4u) ? mat_ext(c, &inst->operands[0], sw, false, loc)
                                  : mat_op(c, &inst->operands[0], loc);
            emit_copy(c, dst, src, 4u, loc);
            return;
        }

        case PIR_OP_ZEXT:
        case PIR_OP_SEXT: {
            MVReg dst = c->val_vreg[inst->results[0]];
            if (inst->op == PIR_OP_ZEXT && (c->target->arch == PIR_ARCH_THUMB2 || c->target->arch == PIR_ARCH_ARM32)) {
                PirOperand ub_src;
                uint32_t ub_lsb = 0u, ub_w = 0u;
                PirInstId ub_shr = PIR_INVALID_ID, ub_tr = PIR_INVALID_ID;
                if (t2_match_ubfx(c, inst, &ub_src, &ub_lsb, &ub_w, &ub_shr, &ub_tr)) {
                    MVReg s = mat_op(c, &ub_src, loc);
                    MInst bf = minst_make_3(MI_T2_BITOP, 4u, loc,
                        mop_vreg_def(dst), mop_vreg_use(s),
                        mop_imm((int64_t)((ub_w << 8u) | ub_lsb)));
                    bf.aux_id = 5u; /* ubfx */
                    emit(c, bf);
                    return;
                }
            }
            uint8_t sw = t2_val_width(inst->operands[0].type);
            if ((c->target->arch == PIR_ARCH_ARM32 || c->target->arch == PIR_ARCH_THUMB1 ||
                 (c->target->arch == PIR_ARCH_THUMB2 && inst->op == PIR_OP_ZEXT)) &&
                sw < 4u && t2_only_uses_low_bits(c, c->cur_pir_blk, inst->results[0], sw, 4u)) {
                MVReg raw_s = mat_op(c, &inst->operands[0], loc);
                emit_copy(c, dst, raw_s, 4u, loc);
                return;
            }
            MVReg ext_r = mat_ext(c, &inst->operands[0], sw, inst->op == PIR_OP_SEXT, loc);
            emit_copy(c, dst, ext_r, 4u, loc);
            return;
        }

        case PIR_OP_BITCAST: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg src = mat_op(c, &inst->operands[0], loc);
            bool dst_fp = pir_isel_is_fp_type(inst->ty);
            bool src_fp = pir_isel_is_fp_type(inst->operands[0].type);
            if (!dst_fp && !src_fp) {
                emit_copy(c, dst, src, 4u, loc);
            } else if (dst_fp && src_fp) {
                emit_copy(c, dst, src, t2_val_width(inst->ty), loc);
            } else if (dst_fp && !src_fp) {
                /* i32 -> f32 */
                emit(c, minst_make_2(MI_T2_VMOV_G2S, 4u, loc, mop_vreg_def(dst), mop_vreg_use(src)));
            } else {
                /* f32 -> i32 */
                emit(c, minst_make_2(MI_T2_VMOV_S2G, 4u, loc, mop_vreg_def(dst), mop_vreg_use(src)));
            }
            return;
        }

        case PIR_OP_FADD:
        case PIR_OP_FSUB:
        case PIR_OP_FMUL:
        case PIR_OP_FDIV: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t w = t2_val_width(inst->ty);
            MVReg lhs = mat_op(c, &inst->operands[0], loc);
            MVReg rhs = mat_op(c, &inst->operands[1], loc);
            MOpcode mop = (inst->op == PIR_OP_FADD) ? MI_T2_FADD
                        : (inst->op == PIR_OP_FSUB) ? MI_T2_FSUB
                        : (inst->op == PIR_OP_FMUL) ? MI_T2_FMUL : MI_T2_FDIV;
            emit(c, minst_make_3(mop, w, loc, mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(rhs)));
            return;
        }

        case PIR_OP_FMA: {
            if (c->target->arch != PIR_ARCH_THUMB2 || !c->target->caps.has_hw_fp) {
                pir_diag_error(c->diag, inst->src_line, 0u,
                               "Thumb-2 ISel: unsupported LIR opcode %u", (unsigned)inst->op);
                c->ok = false;
                return;
            }
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t w = t2_val_width(inst->ty);
            PirOperand op_a = inst->operands[0];
            PirOperand op_b = inst->operands[1];
            PirOperand op_c = inst->operands[2];
            bool neg_prod = false;
            bool neg_acc  = false;
            if (op_a.kind == PIR_OPER_VAL && c->val_def_inst) {
                PirInstId ni = c->val_def_inst[op_a.u.val];
                if (ni != PIR_INVALID_ID && c->inst_fused && c->inst_fused[ni] &&
                    c->fn->insts.data[ni].op == PIR_OP_FNEG) {
                    op_a = c->fn->insts.data[ni].operands[0];
                    neg_prod = !neg_prod;
                }
            }
            if (op_b.kind == PIR_OPER_VAL && c->val_def_inst) {
                PirInstId ni = c->val_def_inst[op_b.u.val];
                if (ni != PIR_INVALID_ID && c->inst_fused && c->inst_fused[ni] &&
                    c->fn->insts.data[ni].op == PIR_OP_FNEG) {
                    op_b = c->fn->insts.data[ni].operands[0];
                    neg_prod = !neg_prod;
                }
            }
            if (op_c.kind == PIR_OPER_VAL && c->val_def_inst) {
                PirInstId ni = c->val_def_inst[op_c.u.val];
                if (ni != PIR_INVALID_ID && c->inst_fused && c->inst_fused[ni] &&
                    c->fn->insts.data[ni].op == PIR_OP_FNEG) {
                    op_c = c->fn->insts.data[ni].operands[0];
                    neg_acc = !neg_acc;
                }
            }
            MVReg va = mat_op(c, &op_a, loc);
            MVReg vb = mat_op(c, &op_b, loc);
            MVReg vc = mat_op(c, &op_c, loc);
            emit_copy(c, dst, vc, w, loc);
            MInst fm = minst_make_3(MI_T2_FMADD, w, loc,
                mop_vreg_defuse(dst), mop_vreg_use(va), mop_vreg_use(vb));
            /* aux_id: 0=vfma (+a*b+acc), 1=vfms (-a*b+acc), 2=vfnma (-a*b-acc), 3=vfnms (+a*b-acc) */
            fm.aux_id = (!neg_prod && !neg_acc) ? 0u
                      : ( neg_prod && !neg_acc) ? 1u
                      : ( neg_prod &&  neg_acc) ? 2u : 3u;
            emit(c, fm);
            return;
        }

        case PIR_OP_FNEG:
        case PIR_OP_FABS:
        case PIR_OP_FSQRT: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t w = t2_val_width(inst->ty);
            MVReg src = mat_op(c, &inst->operands[0], loc);
            MOpcode fop = (inst->op == PIR_OP_FNEG) ? MI_T2_FNEG
                        : (inst->op == PIR_OP_FABS) ? MI_T2_FABS : MI_T2_FSQRT;
            emit(c, minst_make_2(fop, w, loc, mop_vreg_def(dst), mop_vreg_use(src)));
            return;
        }

        case PIR_OP_FPEXT:
        case PIR_OP_FPTRUNC: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg src = mat_op(c, &inst->operands[0], loc);
            emit(c, minst_make_2(MI_T2_FCVT_F2F, t2_val_width(inst->ty), loc,
                mop_vreg_def(dst), mop_vreg_use(src)));
            return;
        }

        case PIR_OP_SITOFP:
        case PIR_OP_UITOFP: {
            bool is_s = (inst->op == PIR_OP_SITOFP);
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t sw = t2_val_width(inst->operands[0].type);
            MVReg src = mat_ext(c, &inst->operands[0], sw, is_s, loc);
            MInst f = minst_make(MI_T2_FCVT_I2F, t2_val_width(inst->ty), loc);
            f.is_signed = is_s;
            f.op_count  = 2u; f.ops[0] = mop_vreg_def(dst); f.ops[1] = mop_vreg_use(src);
            emit(c, f);
            return;
        }

        case PIR_OP_FPTOSI:
        case PIR_OP_FPTOUI: {
            bool is_s   = (inst->op == PIR_OP_FPTOSI);
            bool is_trp = (inst->flags & PIR_FLAG_TRAP) != 0u;
            bool is_sat = (inst->flags & (PIR_FLAG_TRAP | PIR_FLAG_UNSAFE)) == 0u;
            uint8_t dw  = t2_val_width(inst->ty);
            uint8_t fw  = t2_val_width(inst->operands[0].type);
            MVReg dst   = c->val_vreg[inst->results[0]];
            MVReg src   = mat_op(c, &inst->operands[0], loc);

            if (is_trp) {
                /* Promote f32 -> f64 so exclusive integer bounds are exact. */
                MVReg fd = src;
                if (fw == 4u) {
                    fd = new_fp(c, 8u);
                    emit(c, minst_make_2(MI_T2_FCVT_F2F, 8u, loc, mop_vreg_def(fd), mop_vreg_use(src)));
                }
                /* Trap on NaN: unordered or ne -> trap. */
                MVReg unord = new_gp(c);
                MInst fc = minst_make(MI_T2_FCMP_SET, 8u, loc);
                fc.op_count = 4u; fc.ops[0] = mop_vreg_def(unord);
                fc.ops[1] = mop_vreg_use(fd); fc.ops[2] = mop_vreg_use(fd);
                fc.ops[3] = mop_cond(MCOND_NE);
                fc.aux_id = 1u; /* unordered_true */
                emit(c, fc);
                emit_trap_if_nz(c, unord, loc);

                /* Truncation toward zero: valid iff lo_excl < fd < hi_excl (all exact in f64). */
                PirFptoiBounds b = pir_isel_fptoi_bounds(is_s, dw);
                MVReg v_lo = new_fp(c, 8u), v_hi = new_fp(c, 8u);
                emit_load_imm_fp(c, v_lo, b.lo_f64_bits, 8u, loc);
                emit_load_imm_fp(c, v_hi, b.hi_f64_bits, 8u, loc);

                MVReg bad_lo = new_gp(c), bad_hi = new_gp(c);
                emit(c, minst_make_4(MI_T2_FCMP_SET, 8u, loc,
                    mop_vreg_def(bad_lo), mop_vreg_use(fd), mop_vreg_use(v_lo), mop_cond(MCOND_LS)));
                emit_trap_if_nz(c, bad_lo, loc);

                emit(c, minst_make_4(MI_T2_FCMP_SET, 8u, loc,
                    mop_vreg_def(bad_hi), mop_vreg_use(fd), mop_vreg_use(v_hi), mop_cond(MCOND_GE)));
                emit_trap_if_nz(c, bad_hi, loc);
            }

            /* VFP vcvt.{s32,u32}.{f32,f64} natively saturates to 32-bit range & NaN->0! */
            MVReg raw = (dw < 4u && is_sat) ? new_gp(c) : dst;
            MInst cv = minst_make_2(MI_T2_FCVT_F2I, fw, loc, mop_vreg_def(raw), mop_vreg_use(src));
            cv.is_signed = is_s;
            cv.aux_id    = is_sat ? 1u : 0u;
            emit(c, cv);

            if (dw < 4u && is_sat) {
                uint32_t mn = is_s ? (dw == 1u ? 0xFFFFFF80u : 0xFFFF8000u) : 0u;
                uint32_t mx = is_s ? (dw == 1u ? 127u : 32767u) : (dw == 1u ? 255u : 65535u);
                MVReg rmn = new_gp(c), rmx = new_gp(c);
                emit_li(c, rmn, mn, loc); emit_li(c, rmx, mx, loc);
                MVReg c_lo = new_gp(c), t1 = new_gp(c), c_hi = new_gp(c);

                emit(c, minst_make_4(MI_T2_CMP_SET, 4u, loc,
                    mop_vreg_def(c_lo), mop_vreg_use(raw), mop_vreg_use(rmn), mop_cond(is_s ? MCOND_LT : MCOND_CC)));
                emit(c, minst_make_4(MI_T2_SELECT, 4u, loc,
                    mop_vreg_def(t1), mop_vreg_use(c_lo), mop_vreg_use(rmn), mop_vreg_use(raw)));

                emit(c, minst_make_4(MI_T2_CMP_SET, 4u, loc,
                    mop_vreg_def(c_hi), mop_vreg_use(t1), mop_vreg_use(rmx), mop_cond(is_s ? MCOND_GT : MCOND_HI)));
                emit(c, minst_make_4(MI_T2_SELECT, 4u, loc,
                    mop_vreg_def(dst), mop_vreg_use(c_hi), mop_vreg_use(rmx), mop_vreg_use(t1)));
            }
            return;
        }

        case PIR_OP_CMP_EQ: case PIR_OP_CMP_NE:
        case PIR_OP_CMP_LT_S: case PIR_OP_CMP_LE_S: case PIR_OP_CMP_GT_S: case PIR_OP_CMP_GE_S:
        case PIR_OP_CMP_LT_U: case PIR_OP_CMP_LE_U: case PIR_OP_CMP_GT_U: case PIR_OP_CMP_GE_U: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t w = t2_val_width(inst->ty);
            bool is_s = (inst->op == PIR_OP_CMP_LT_S || inst->op == PIR_OP_CMP_LE_S ||
                         inst->op == PIR_OP_CMP_GT_S || inst->op == PIR_OP_CMP_GE_S);
            MCond cc = pir_isel_icmp_to_mcond(inst->op);
            uint32_t raw = 0u;
            if (t2_eval_const_u32(c, &inst->operands[1], &raw)) {
                MVReg lhs = mat_ext(c, &inst->operands[0], w, is_s, loc);
                uint32_t imm = (w == 1u) ? (is_s ? (uint32_t)(int32_t)(int8_t)raw  : (raw & 0xFFu))
                             : (w == 2u) ? (is_s ? (uint32_t)(int32_t)(int16_t)raw : (raw & 0xFFFFu))
                                         : raw;
                emit(c, minst_make_4(MI_T2_CMPI_SET, 4u, loc,
                    mop_vreg_def(dst), mop_vreg_use(lhs),
                    mop_imm((int64_t)(int32_t)imm), mop_cond(cc)));
                return;
            }
            if (t2_eval_const_u32(c, &inst->operands[0], &raw)) {
                MVReg rhs = mat_ext(c, &inst->operands[1], w, is_s, loc);
                uint32_t imm = (w == 1u) ? (is_s ? (uint32_t)(int32_t)(int8_t)raw  : (raw & 0xFFu))
                             : (w == 2u) ? (is_s ? (uint32_t)(int32_t)(int16_t)raw : (raw & 0xFFFFu))
                                         : raw;
                emit(c, minst_make_4(MI_T2_CMPI_SET, 4u, loc,
                    mop_vreg_def(dst), mop_vreg_use(rhs),
                    mop_imm((int64_t)(int32_t)imm), mop_cond(pir_cond_swap(cc))));
                return;
            }
            MVReg lhs = mat_ext(c, &inst->operands[0], w, is_s, loc);
            MVReg rhs = mat_ext(c, &inst->operands[1], w, is_s, loc);
            emit(c, minst_make_4(MI_T2_CMP_SET, 4u, loc,
                mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(rhs), mop_cond(cc)));
            return;
        }

        case PIR_OP_FCMP_OEQ: case PIR_OP_FCMP_ONE:
        case PIR_OP_FCMP_OLT: case PIR_OP_FCMP_OLE: case PIR_OP_FCMP_OGT: case PIR_OP_FCMP_OGE:
        case PIR_OP_FCMP_UEQ: case PIR_OP_FCMP_UNE:
        case PIR_OP_FCMP_ULT: case PIR_OP_FCMP_ULE: case PIR_OP_FCMP_UGT: case PIR_OP_FCMP_UGE: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t fw = t2_val_width(inst->ty);
            MVReg lhs = mat_op(c, &inst->operands[0], loc);
            MVReg rhs = mat_op(c, &inst->operands[1], loc);
            MCond cc = MCOND_EQ;
            uint32_t unord_true = 0u;
            if (inst->op == PIR_OP_FCMP_OEQ)      { cc = MCOND_EQ; unord_true = 0u; }
            else if (inst->op == PIR_OP_FCMP_OLT) { cc = MCOND_MI; unord_true = 0u; }
            else if (inst->op == PIR_OP_FCMP_OLE) { cc = MCOND_LS; unord_true = 0u; }
            else if (inst->op == PIR_OP_FCMP_OGT) { cc = MCOND_GT; unord_true = 0u; }
            else if (inst->op == PIR_OP_FCMP_OGE) { cc = MCOND_GE; unord_true = 0u; }
            else if (inst->op == PIR_OP_FCMP_UNE) { cc = MCOND_NE; unord_true = 0u; }
            else if (inst->op == PIR_OP_FCMP_ULT) { cc = MCOND_LT; unord_true = 0u; }
            else if (inst->op == PIR_OP_FCMP_ULE) { cc = MCOND_LE; unord_true = 0u; }
            else if (inst->op == PIR_OP_FCMP_UGT) { cc = MCOND_HI; unord_true = 0u; }
            else if (inst->op == PIR_OP_FCMP_UGE) { cc = MCOND_PL; unord_true = 0u; }
            else if (inst->op == PIR_OP_FCMP_ONE) { cc = MCOND_NE; unord_true = 2u; }
            else if (inst->op == PIR_OP_FCMP_UEQ) { cc = MCOND_EQ; unord_true = 1u; }
            MInst fc = minst_make_4(MI_T2_FCMP_SET, fw, loc,
                mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(rhs), mop_cond(cc));
            fc.aux_id   = unord_true;
            emit(c, fc);
            return;
        }

        case PIR_OP_SELECT: {
            MVReg dst  = c->val_vreg[inst->results[0]];
            if ((c->target->arch == PIR_ARCH_THUMB2 || c->target->arch == PIR_ARCH_ARM32) &&
                c->is_fusion_root && c->is_fusion_root[iid] == 6u) {
                PirOperand ss_src;
                uint32_t ss_sat = 0u, ss_asr_sh = 0u;
                PirInstId ss_c1 = PIR_INVALID_ID, ss_s2 = PIR_INVALID_ID;
                PirInstId ss_c2 = PIR_INVALID_ID, ss_tr = PIR_INVALID_ID, ss_asr = PIR_INVALID_ID;
                if (t2_match_ssat(c, c->cur_pir_blk, inst, true, &ss_src, &ss_sat, &ss_asr_sh,
                                  &ss_c1, &ss_s2, &ss_c2, &ss_tr, &ss_asr)) {
                    MVReg s = mat_op(c, &ss_src, loc);
                    MInst ss = minst_make_3(MI_T2_BITOP, 4u, loc,
                        mop_vreg_def(dst), mop_vreg_use(s),
                        mop_imm((int64_t)((ss_asr_sh << 8u) | ss_sat)));
                    ss.aux_id = 7u; /* ssat */
                    emit(c, ss);
                    return;
                }
            }
            if ((c->target->arch == PIR_ARCH_THUMB2 || c->target->arch == PIR_ARCH_ARM32) &&
                c->is_fusion_root && c->is_fusion_root[iid] == 2u) {
                PirOperand us_src;
                uint32_t us_sat = 0u;
                PirInstId us_c1 = PIR_INVALID_ID, us_s2 = PIR_INVALID_ID;
                PirInstId us_c2 = PIR_INVALID_ID, us_tr = PIR_INVALID_ID;
                if (t2_match_usat(c, inst, &us_src, &us_sat, &us_c1, &us_s2, &us_c2, &us_tr)) {
                    MVReg s = mat_op(c, &us_src, loc);
                    MInst us = minst_make_3(MI_T2_BITOP, 4u, loc,
                        mop_vreg_def(dst), mop_vreg_use(s), mop_imm((int64_t)us_sat));
                    us.aux_id = 6u; /* usat */
                    emit(c, us);
                    return;
                }
            }
            if (c->is_fusion_root && c->is_fusion_root[iid] == 5u) {
                PirOperand abs_d = {0};
                if (t2_match_abs_select(c, inst, NULL, NULL, &abs_d, NULL)) {
                    /* Branchless 3-instruction abs(d): asrs m, d, #31; eors t, d, m; subs dst, t, m */
                    MVReg dv    = mat_op(c, &abs_d, loc);
                    MVReg smask = new_gp(c);
                    MVReg xored = new_gp(c);
                    emit(c, minst_make_3(MI_T2_ASRI, 4u, loc,
                        mop_vreg_def(smask), mop_vreg_use(dv), mop_imm(31)));
                    emit(c, minst_make_3(MI_T2_XOR, 4u, loc,
                        mop_vreg_def(xored), mop_vreg_use(dv), mop_vreg_use(smask)));
                    emit(c, minst_make_3(MI_T2_SUB, 4u, loc,
                        mop_vreg_def(dst), mop_vreg_use(xored), mop_vreg_use(smask)));
                    return;
                }
            }
            if (c->is_fusion_root && c->is_fusion_root[iid] == 1u && inst->operands[0].kind == PIR_OPER_VAL) {
                PirInstId ciid = c->val_def_inst[inst->operands[0].u.val];
                const PirInst *cmp = &c->fn->insts.data[ciid];
                PirInstId tst_and = PIR_INVALID_ID;
                PirOperand tst_lhs = {0}, tst_rhs = {0};
                bool tst_is_imm = false;
                uint32_t tst_mask = 0u;
                if (t2_match_tst_cmp_select(c, c->cur_pir_blk, inst, cmp, false,
                                            &tst_and, NULL, &tst_lhs, &tst_is_imm, &tst_mask, &tst_rhs)) {
                    MVReg lhs = mat_op(c, &tst_lhs, loc);
                    MOperand rop = tst_is_imm ? mop_imm((int64_t)(int32_t)tst_mask)
                                              : mop_vreg_use(mat_op(c, &tst_rhs, loc));
                    uint32_t tv_imm = 0u, fv_imm = 0u;
                    MOperand tv_op = t2_try_mod_imm_select_arm(c, &inst->operands[1], &tv_imm)
                                     ? mop_imm((int64_t)(int32_t)tv_imm)
                                     : mop_vreg_use(mat_op(c, &inst->operands[1], loc));
                    MOperand fv_op = t2_try_mod_imm_select_arm(c, &inst->operands[2], &fv_imm)
                                     ? mop_imm((int64_t)(int32_t)fv_imm)
                                     : mop_vreg_use(mat_op(c, &inst->operands[2], loc));
                    MInst cs = minst_make(MI_T2_CMP_SELECT, 4u, loc);
                    cs.aux_id   = (uint32_t)(cmp->op == PIR_OP_CMP_EQ ? MCOND_EQ : MCOND_NE);
                    cs.aux_id2  = 1u; /* tst mode */
                    cs.op_count = 5u;
                    cs.ops[0]   = mop_vreg_def(dst);
                    cs.ops[1]   = mop_vreg_use(lhs);
                    cs.ops[2]   = rop;
                    cs.ops[3]   = tv_op;
                    cs.ops[4]   = fv_op;
                    emit(c, cs);
                    return;
                }
                uint8_t cw = t2_val_width(cmp->ty);
                bool is_s = (cmp->op == PIR_OP_CMP_LT_S || cmp->op == PIR_OP_CMP_LE_S ||
                             cmp->op == PIR_OP_CMP_GT_S || cmp->op == PIR_OP_CMP_GE_S);
                MCond sel_cc = pir_isel_icmp_to_mcond(cmp->op);
                MVReg lhs;
                MOperand rop;
                uint32_t raw_cmp = 0u;
                if (t2_eval_const_u32(c, &cmp->operands[1], &raw_cmp)) {
                    lhs = mat_ext(c, &cmp->operands[0], cw, is_s, loc);
                    uint32_t imm = (cw == 1u) ? (is_s ? (uint32_t)(int32_t)(int8_t)raw_cmp  : (raw_cmp & 0xFFu))
                                 : (cw == 2u) ? (is_s ? (uint32_t)(int32_t)(int16_t)raw_cmp : (raw_cmp & 0xFFFFu))
                                              : raw_cmp;
                    if (t2_can_inline_cmp_imm(c->target, imm)) {
                        rop = mop_imm((int64_t)(int32_t)imm);
                    } else {
                        /* Materialize non-encodable immediates into a vreg so emit_cmp_imm32
                         * never needs a scratch register that could clobber spilled tv/fv. */
                        MVReg rv = new_gp(c);
                        emit_li(c, rv, imm, loc);
                        rop = mop_vreg_use(rv);
                    }
                } else if (t2_eval_const_u32(c, &cmp->operands[0], &raw_cmp)) {
                    lhs = mat_ext(c, &cmp->operands[1], cw, is_s, loc);
                    sel_cc = pir_cond_swap(sel_cc);
                    uint32_t imm = (cw == 1u) ? (is_s ? (uint32_t)(int32_t)(int8_t)raw_cmp  : (raw_cmp & 0xFFu))
                                 : (cw == 2u) ? (is_s ? (uint32_t)(int32_t)(int16_t)raw_cmp : (raw_cmp & 0xFFFFu))
                                              : raw_cmp;
                    if (t2_can_inline_cmp_imm(c->target, imm)) {
                        rop = mop_imm((int64_t)(int32_t)imm);
                    } else {
                        MVReg rv = new_gp(c);
                        emit_li(c, rv, imm, loc);
                        rop = mop_vreg_use(rv);
                    }
                } else {
                    lhs = mat_ext(c, &cmp->operands[0], cw, is_s, loc);
                    rop = mop_vreg_use(mat_ext(c, &cmp->operands[1], cw, is_s, loc));
                }
                uint32_t tv_imm = 0u, fv_imm = 0u;
                const PirOperand *tv_src = &inst->operands[1];
                const PirOperand *fv_src = &inst->operands[2];
                for (int arm = 0; arm < 2; ++arm) {
                    const PirOperand *ao = (arm == 0) ? tv_src : fv_src;
                    if (ao->kind == PIR_OPER_VAL) {
                        PirInstId tid = c->fn->values.data[ao->u.val].def_inst;
                        if (tid != PIR_INVALID_ID) {
                            const PirInst *ti = &c->fn->insts.data[tid];
                            if (ti->op == PIR_OP_TRUNC && ti->operand_count == 1u &&
                                ti->operands[0].kind == PIR_OPER_VAL &&
                                pir_scalar_int_bits(ti->operands[0].type) > 0u &&
                                pir_scalar_int_bits(ti->operands[0].type) <= 32u) {
                                if (arm == 0) tv_src = &ti->operands[0];
                                else          fv_src = &ti->operands[0];
                            }
                        }
                    }
                }
                MOperand tv_op = t2_try_mod_imm_select_arm(c, &inst->operands[1], &tv_imm)
                                 ? mop_imm((int64_t)(int32_t)tv_imm)
                                 : mop_vreg_use(mat_op(c, tv_src, loc));
                MOperand fv_op = t2_try_mod_imm_select_arm(c, &inst->operands[2], &fv_imm)
                                 ? mop_imm((int64_t)(int32_t)fv_imm)
                                 : mop_vreg_use(mat_op(c, fv_src, loc));
                MInst cs = minst_make(MI_T2_CMP_SELECT, 4u, loc);
                cs.aux_id   = (uint32_t)sel_cc;
                cs.op_count = 5u;
                cs.ops[0]   = mop_vreg_def(dst);
                cs.ops[1]   = mop_vreg_use(lhs);
                cs.ops[2]   = rop;
                cs.ops[3]   = tv_op;
                cs.ops[4]   = fv_op;
                emit(c, cs);
                return;
            }
            MVReg cond = mat_ext(c, &inst->operands[0], 1u, false, loc);
            MVReg tv   = mat_op(c, &inst->operands[1], loc);
            MVReg fv   = mat_op(c, &inst->operands[2], loc);
            if (pir_isel_is_fp_type(inst->ty)) {
                MInst sl = minst_make_4(MI_T2_FSELECT, t2_val_width(inst->ty), loc,
                    mop_vreg_def(dst), mop_vreg_use(cond), mop_vreg_use(tv), mop_vreg_use(fv));
                emit(c, sl);
            } else {
                emit(c, minst_make_4(MI_T2_SELECT, 4u, loc,
                    mop_vreg_def(dst), mop_vreg_use(cond), mop_vreg_use(tv), mop_vreg_use(fv)));
            }
            return;
        }

        case PIR_OP_FENCE:
            emit(c, minst_make(MI_T2_DMB, 4u, loc));
            return;

        case PIR_OP_ATOMIC_LOAD: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg ptr = mat_op(c, &inst->operands[0], loc);
            MInst ld = minst_make_2(MI_T2_ATOMIC_LD, t2_val_width(inst->ty), loc,
                mop_vreg_def(dst), mop_vreg_use(ptr));
            ld.aux_id = (uint32_t)inst->order;
            emit(c, ld);
            return;
        }

        case PIR_OP_ATOMIC_STORE: {
            MVReg val = mat_op(c, &inst->operands[0], loc);
            MVReg ptr = mat_op(c, &inst->operands[1], loc);
            MInst st = minst_make_2(MI_T2_ATOMIC_ST, t2_val_width(inst->ty), loc,
                mop_vreg_use(val), mop_vreg_use(ptr));
            st.aux_id = (uint32_t)inst->order;
            emit(c, st);
            return;
        }

        case PIR_OP_ATOMIC_RMW: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg ptr = mat_op(c, &inst->operands[0], loc);
            MVReg val = mat_op(c, &inst->operands[1], loc);

            /* Pin operands to r0..r2 via MI_PCOPY so r12/r11 scratches never collide with spills. */
            MVReg p_dst = new_gp(c); c->mf->vregs.data[p_dst].fixed_preg = T2_R0;
            MVReg p_ptr = new_gp(c); c->mf->vregs.data[p_ptr].fixed_preg = T2_R1;
            MVReg p_val = new_gp(c); c->mf->vregs.data[p_val].fixed_preg = T2_R2;
            MPCopyEntry ents[2];
            ents[0].dst = p_ptr; ents[0].src_is_imm = false; ents[0].src = ptr; ents[0].rclass = MREG_CLASS_GP; ents[0].byte_size = 4u;
            ents[1].dst = p_val; ents[1].src_is_imm = false; ents[1].src = val; ents[1].rclass = MREG_CLASS_GP; ents[1].byte_size = 4u;
            uint32_t pid = mfunc_add_pcopy(c->mf, ents, 2u);
            MInst pc = minst_make(MI_PCOPY, 4u, loc); pc.aux_id = pid; emit(c, pc);

            MInst ar = minst_make_3(MI_T2_ATOMIC_RMW, t2_val_width(inst->ty), loc,
                mop_vreg_def_ec(p_dst), mop_vreg_use(p_ptr), mop_vreg_use(p_val));
            ar.aux_id   = (uint32_t)inst->rmw_op;
            emit(c, ar);
            emit_copy(c, dst, p_dst, 4u, loc);
            return;
        }

        case PIR_OP_ATOMIC_CMPXCHG: {
            MVReg d_old = c->val_vreg[inst->results[0]];
            MVReg d_ok  = c->val_vreg[inst->results[1]];
            uint8_t w = t2_val_width(inst->ty);
            MVReg ptr = mat_op(c, &inst->operands[0], loc);
            MVReg exp = mat_ext(c, &inst->operands[1], w, false, loc);
            MVReg des = mat_op(c, &inst->operands[2], loc);

            /* Pin operands to r0..r4 via MI_PCOPY so r12 scratch never collides with spills. */
            MVReg p_old = new_gp(c); c->mf->vregs.data[p_old].fixed_preg = T2_R0;
            MVReg p_ok  = new_gp(c); c->mf->vregs.data[p_ok].fixed_preg  = T2_R1;
            MVReg p_ptr = new_gp(c); c->mf->vregs.data[p_ptr].fixed_preg = T2_R2;
            MVReg p_exp = new_gp(c); c->mf->vregs.data[p_exp].fixed_preg = T2_R3;
            MVReg p_des = new_gp(c); c->mf->vregs.data[p_des].fixed_preg = T2_R4;
            MPCopyEntry ents[3];
            ents[0].dst = p_ptr; ents[0].src_is_imm = false; ents[0].src = ptr; ents[0].rclass = MREG_CLASS_GP; ents[0].byte_size = 4u;
            ents[1].dst = p_exp; ents[1].src_is_imm = false; ents[1].src = exp; ents[1].rclass = MREG_CLASS_GP; ents[1].byte_size = 4u;
            ents[2].dst = p_des; ents[2].src_is_imm = false; ents[2].src = des; ents[2].rclass = MREG_CLASS_GP; ents[2].byte_size = 4u;
            uint32_t pid = mfunc_add_pcopy(c->mf, ents, 3u);
            MInst pc = minst_make(MI_PCOPY, 4u, loc); pc.aux_id = pid; emit(c, pc);

            MInst ac = minst_make(MI_T2_ATOMIC_CAS, w, loc);
            ac.op_count = 5u;
            ac.ops[0] = mop_vreg_def_ec(p_old);
            ac.ops[1] = mop_vreg_def_ec(p_ok);
            ac.ops[2] = mop_vreg_use(p_ptr);
            ac.ops[3] = mop_vreg_use(p_exp);
            ac.ops[4] = mop_vreg_use(p_des);
            emit(c, ac);
            emit_copy(c, d_old, p_old, 4u, loc);
            emit_copy(c, d_ok,  p_ok,  4u, loc);
            return;
        }

        case PIR_OP_CALL:
        case PIR_OP_CALL_INDIRECT:
            isel_call(c, inst, loc);
            return;

        case PIR_OP_JMP: {
            uint32_t skip_pi = UINT32_MAX;
            for (uint32_t li = 0u; li < c->n_lsr_loops; ++li) {
                if (c->lsr_loops[li].pre_blk == c->cur_pir_blk &&
                    inst->targets[0].target == c->lsr_loops[li].loop_blk) {
                    if (c->lsr_loops[li].limit_is_imm) {
                        emit_li(c, c->lsr_loops[li].cnt_vreg, c->lsr_loops[li].limit_imm, loc);
                    } else {
                        MVReg lv = mat_op(c, &c->lsr_loops[li].limit_op, loc);
                        emit_copy(c, c->lsr_loops[li].cnt_vreg, lv, 4u, loc);
                    }
                    for (uint32_t pi = 0u; pi < c->lsr_loops[li].n_pivs; ++pi) {
                        MVReg base_v = mat_op(c, &c->lsr_loops[li].pivs[pi].base_op, loc);
                        emit_copy(c, c->lsr_loops[li].pivs[pi].piv_vreg, base_v, 4u, loc);
                        if (!c->lsr_loops[li].pivs[pi].is_const_step) {
                            MVReg sv = mat_op(c, &c->lsr_loops[li].pivs[pi].stride_op, loc);
                            uint8_t sh = c->lsr_loops[li].pivs[pi].stride_sh;
                            if (sh > 0u) {
                                emit(c, minst_make_3(MI_T2_SHLI, 4u, loc,
                                    mop_vreg_def(c->lsr_loops[li].pivs[pi].stride_vreg),
                                    mop_vreg_use(sv), mop_imm((int64_t)sh)));
                            } else {
                                emit_copy(c, c->lsr_loops[li].pivs[pi].stride_vreg, sv, 4u, loc);
                            }
                        }
                    }
                    skip_pi = c->lsr_loops[li].iv_pi;
                    break;
                }
                if (c->lsr_loops[li].back_blk == c->cur_pir_blk &&
                    c->lsr_loops[li].back_blk != c->lsr_loops[li].loop_blk &&
                    inst->targets[0].target == c->lsr_loops[li].loop_blk) {
                    skip_pi = c->lsr_loops[li].iv_pi;
                    break;
                }
            }
            if (skip_pi != UINT32_MAX) {
                emit_branch_pcopy_skip(c, &inst->targets[0], skip_pi, loc);
            } else {
                emit_branch_pcopy(c, &inst->targets[0], loc);
            }
            uint32_t dst_mb = c->blk_map[inst->targets[0].target];
            emit(c, minst_make_1(MI_T2_B, 4u, loc, mop_block(dst_mb)));
            mfunc_add_edge(c->mf, c->cur_mblk, dst_mb);
            return;
        }

        case PIR_OP_BR: {
            for (uint32_t li = 0u; li < c->n_lsr_loops; ++li) {
                if (c->lsr_loops[li].loop_blk != c->cur_pir_blk) continue;
                for (uint32_t pi = 0u; pi < c->lsr_loops[li].n_pivs; ++pi) {
                    if (c->lsr_loops[li].pivs[pi].mem_inst != PIR_INVALID_ID) continue;
                    MVReg piv = c->lsr_loops[li].pivs[pi].piv_vreg;
                    if (c->lsr_loops[li].pivs[pi].is_const_step) {
                        emit(c, minst_make_3(MI_T2_ADDI, 4u, loc,
                            mop_vreg_def(piv), mop_vreg_use(piv),
                            mop_imm((int64_t)c->lsr_loops[li].pivs[pi].const_step)));
                    } else {
                        emit(c, minst_make_3(MI_T2_ADD, 4u, loc,
                            mop_vreg_def(piv), mop_vreg_use(piv),
                            mop_vreg_use(c->lsr_loops[li].pivs[pi].stride_vreg)));
                    }
                }
                const PirBranchTarget *back_bt = &inst->targets[c->lsr_loops[li].back_target_idx];
                const PirBranchTarget *exit_bt = &inst->targets[1u - c->lsr_loops[li].back_target_idx];
                uint32_t back_mb = 0u;
                if (c->lsr_loops[li].back_blk == c->lsr_loops[li].loop_blk) {
                    if (back_bt->arg_count > 1u) {
                        uint32_t saved_mb = c->cur_mblk;
                        uint32_t eb = mfunc_new_block(c->mf, "lsr_back");
                        c->cur_mblk = eb;
                        emit_branch_pcopy_skip(c, back_bt, c->lsr_loops[li].iv_pi, loc);
                        emit(c, minst_make_1(MI_T2_B, 4u, loc, mop_block(c->blk_map[c->lsr_loops[li].loop_blk])));
                        mfunc_add_edge(c->mf, eb, c->blk_map[c->lsr_loops[li].loop_blk]);
                        c->cur_mblk = saved_mb;
                        back_mb = eb;
                    } else {
                        back_mb = c->blk_map[c->lsr_loops[li].loop_blk];
                    }
                } else {
                    back_mb = resolve_edge_target(c, back_bt, loc);
                }
                uint32_t exit_mb = resolve_edge_target(c, exit_bt, loc);
                MVReg cnt = c->lsr_loops[li].cnt_vreg;
                emit(c, minst_make_3(MI_T2_ADDI, 4u, loc,
                    mop_vreg_def(cnt), mop_vreg_use(cnt), mop_imm(-1)));
                emit(c, minst_make_2(MI_T2_BR_NZ, 4u, loc,
                    mop_vreg_use(cnt), mop_block(back_mb)));
                emit(c, minst_make_1(MI_T2_B, 4u, loc, mop_block(exit_mb)));
                mfunc_add_edge(c->mf, c->cur_mblk, back_mb);
                mfunc_add_edge(c->mf, c->cur_mblk, exit_mb);
                return;
            }
            uint32_t t_mb = resolve_edge_target(c, &inst->targets[0], loc);
            uint32_t f_mb = resolve_edge_target(c, &inst->targets[1], loc);

            if (c->is_fusion_root && c->is_fusion_root[iid] && inst->operands[0].kind == PIR_OPER_VAL) {
                PirInstId ciid = c->val_def_inst[inst->operands[0].u.val];
                const PirInst *cmp = &c->fn->insts.data[ciid];
                if (c->i64_kind && (c->i64_kind[iid] == 3u || c->i64_kind[iid] == 4u)) {
                    PirOperand o_alo, o_blo, o_ahi, o_bhi;
                    MCond cc64 = MCOND_EQ;
                    bool is_s64 = false;
                    uint32_t cb = c->val_def_blk[inst->operands[0].u.val];
                    if (t2_match_cmp64_br(c, cb, ciid, false, &o_alo, &o_blo, &o_ahi, &o_bhi, &cc64, &is_s64)) {
                        bool is_t1 = (c->target->arch == PIR_ARCH_THUMB1);
                        bool blo_imm = (o_blo.kind == PIR_OPER_IMM_INT &&
                                        (is_t1 ? (pir_isel_eval_imm_u32(&o_blo) <= 255u)
                                               : t2_is_mod_imm(pir_isel_eval_imm_u32(&o_blo))));
                        bool bhi_imm = (o_bhi.kind == PIR_OPER_IMM_INT &&
                                        (is_t1 ? (pir_isel_eval_imm_u32(&o_bhi) <= 255u)
                                               : t2_is_mod_imm(pir_isel_eval_imm_u32(&o_bhi))));
                        MVReg alo = mat_op(c, &o_alo, loc);
                        MVReg ahi = mat_op(c, &o_ahi, loc);
                        MOperand op_blo = blo_imm
                            ? mop_imm((int64_t)(int32_t)pir_isel_eval_imm_u32(&o_blo))
                            : mop_vreg_use(mat_op(c, &o_blo, loc));
                        MOperand op_bhi = bhi_imm
                            ? mop_imm((int64_t)(int32_t)pir_isel_eval_imm_u32(&o_bhi))
                            : mop_vreg_use(mat_op(c, &o_bhi, loc));
                        MInst bc = minst_make(MI_T2_BC, 4u, loc);
                        bc.aux_id   = is_s64 ? 2u : 1u;
                        bc.op_count = 6u;
                        bc.ops[0]   = mop_vreg_use(alo);
                        bc.ops[1]   = op_blo;
                        bc.ops[2]   = mop_cond(cc64);
                        bc.ops[3]   = mop_block(t_mb);
                        bc.ops[4]   = mop_vreg_use(ahi);
                        bc.ops[5]   = op_bhi;
                        emit(c, bc);
                        emit(c, minst_make_1(MI_T2_B, 4u, loc, mop_block(f_mb)));
                        mfunc_add_edge(c->mf, c->cur_mblk, t_mb);
                        mfunc_add_edge(c->mf, c->cur_mblk, f_mb);
                        return;
                    }
                }
                if (cmp->op >= PIR_OP_CMP_EQ && cmp->op <= PIR_OP_CMP_GE_U) {
                    /* Check TST fusion: CMP_EQ/NE(AND(a, b/#imm), 0) */
                    if ((cmp->op == PIR_OP_CMP_EQ || cmp->op == PIR_OP_CMP_NE) &&
                        t2_op_is_zero_int(c, &cmp->operands[1]) &&
                        cmp->operands[0].kind == PIR_OPER_VAL) {
                        PirInstId aiid = c->val_def_inst[cmp->operands[0].u.val];
                        if (aiid != PIR_INVALID_ID && c->inst_fused[aiid] &&
                            c->fn->insts.data[aiid].op == PIR_OP_AND) {
                            const PirInst *an = &c->fn->insts.data[aiid];
                            PirOperand bit_x;
                            uint32_t bit_k = 0u;
                            MVReg al;
                            MOperand ar;
                            if (t2_val_width(cmp->ty) == 4u &&
                                t2_match_and_shr_bit1(c, an, &bit_x, &bit_k, NULL)) {
                                al = mat_op(c, &bit_x, loc);
                                ar = mop_imm((int64_t)(int32_t)(1u << bit_k));
                            } else {
                                al = mat_op(c, &an->operands[0], loc);
                                ar = (an->operands[1].kind == PIR_OPER_IMM_INT)
                                     ? mop_imm((int64_t)(int32_t)pir_isel_eval_imm_u32(&an->operands[1]))
                                     : mop_vreg_use(mat_op(c, &an->operands[1], loc));
                            }
                            emit(c, minst_make_4(MI_T2_TST_BR, 4u, loc,
                                mop_vreg_use(al), ar,
                                mop_cond(cmp->op == PIR_OP_CMP_EQ ? MCOND_EQ : MCOND_NE),
                                mop_block(t_mb)));
                            emit(c, minst_make_1(MI_T2_B, 4u, loc, mop_block(f_mb)));
                            mfunc_add_edge(c->mf, c->cur_mblk, t_mb);
                            mfunc_add_edge(c->mf, c->cur_mblk, f_mb);
                            return;
                        }
                        if (aiid != PIR_INVALID_ID && c->inst_fused[aiid] &&
                            c->target->caps.has_hw_fp) {
                            const PirInst *fc = &c->fn->insts.data[aiid];
                            MCond fcc = MCOND_EQ;
                            if (t2_fcmp_to_mcond(fc->op, cmp->op == PIR_OP_CMP_EQ, &fcc)) {
                                uint8_t fw = t2_val_width(fc->ty);
                                MVReg flhs = mat_op(c, &fc->operands[0], loc);
                                MVReg frhs = mat_op(c, &fc->operands[1], loc);
                                emit(c, minst_make_4(MI_T2_FBC, fw, loc,
                                    mop_vreg_use(flhs), mop_vreg_use(frhs),
                                    mop_cond(fcc), mop_block(t_mb)));
                                emit(c, minst_make_1(MI_T2_B, 4u, loc, mop_block(f_mb)));
                                mfunc_add_edge(c->mf, c->cur_mblk, t_mb);
                                mfunc_add_edge(c->mf, c->cur_mblk, f_mb);
                                return;
                            }
                        }
                    }
                    uint8_t cw = t2_val_width(cmp->ty);
                    bool is_s = (cmp->op == PIR_OP_CMP_LT_S || cmp->op == PIR_OP_CMP_LE_S ||
                                 cmp->op == PIR_OP_CMP_GT_S || cmp->op == PIR_OP_CMP_GE_S);
                    MCond cc = pir_isel_icmp_to_mcond(cmp->op);
                    uint32_t raw_c = 0u;
                    if (t2_eval_const_u32(c, &cmp->operands[1], &raw_c)) {
                        MVReg lhs = mat_ext(c, &cmp->operands[0], cw, is_s, loc);
                        uint32_t imm = (cw == 1u) ? (is_s ? (uint32_t)(int32_t)(int8_t)raw_c  : (raw_c & 0xFFu))
                                     : (cw == 2u) ? (is_s ? (uint32_t)(int32_t)(int16_t)raw_c : (raw_c & 0xFFFFu))
                                                  : raw_c;
                        if (imm == 0u && (cmp->op == PIR_OP_CMP_EQ || cmp->op == PIR_OP_CMP_NE)) {
                            emit(c, minst_make_2(cmp->op == PIR_OP_CMP_EQ ? MI_T2_BR_Z : MI_T2_BR_NZ,
                                4u, loc, mop_vreg_use(lhs), mop_block(t_mb)));
                        } else {
                            emit(c, minst_make_4(MI_T2_BCI, 4u, loc,
                                mop_vreg_use(lhs), mop_imm((int64_t)(int32_t)imm),
                                mop_cond(cc), mop_block(t_mb)));
                        }
                    } else if (t2_eval_const_u32(c, &cmp->operands[0], &raw_c)) {
                        MVReg rhs = mat_ext(c, &cmp->operands[1], cw, is_s, loc);
                        uint32_t imm = (cw == 1u) ? (is_s ? (uint32_t)(int32_t)(int8_t)raw_c  : (raw_c & 0xFFu))
                                     : (cw == 2u) ? (is_s ? (uint32_t)(int32_t)(int16_t)raw_c : (raw_c & 0xFFFFu))
                                                  : raw_c;
                        if (imm == 0u && (cmp->op == PIR_OP_CMP_EQ || cmp->op == PIR_OP_CMP_NE)) {
                            emit(c, minst_make_2(cmp->op == PIR_OP_CMP_EQ ? MI_T2_BR_Z : MI_T2_BR_NZ,
                                4u, loc, mop_vreg_use(rhs), mop_block(t_mb)));
                        } else {
                            emit(c, minst_make_4(MI_T2_BCI, 4u, loc,
                                mop_vreg_use(rhs), mop_imm((int64_t)(int32_t)imm),
                                mop_cond(pir_cond_swap(cc)), mop_block(t_mb)));
                        }
                    } else {
                        MVReg lhs = mat_ext(c, &cmp->operands[0], cw, is_s, loc);
                        MVReg rhs = mat_ext(c, &cmp->operands[1], cw, is_s, loc);
                        emit(c, minst_make_4(MI_T2_BC, 4u, loc,
                            mop_vreg_use(lhs), mop_vreg_use(rhs), mop_cond(cc), mop_block(t_mb)));
                    }
                    emit(c, minst_make_1(MI_T2_B, 4u, loc, mop_block(f_mb)));
                    mfunc_add_edge(c->mf, c->cur_mblk, t_mb);
                    mfunc_add_edge(c->mf, c->cur_mblk, f_mb);
                    return;
                }
                if (cmp->op >= PIR_OP_FCMP_OEQ && cmp->op <= PIR_OP_FCMP_UGE) {
                    uint8_t fw = t2_val_width(cmp->ty);
                    MVReg lhs = mat_op(c, &cmp->operands[0], loc);
                    MVReg rhs = mat_op(c, &cmp->operands[1], loc);
                    MCond cc = MCOND_EQ;
                    if (cmp->op == PIR_OP_FCMP_OEQ)      cc = MCOND_EQ;
                    else if (cmp->op == PIR_OP_FCMP_OLT) cc = MCOND_MI;
                    else if (cmp->op == PIR_OP_FCMP_OLE) cc = MCOND_LS;
                    else if (cmp->op == PIR_OP_FCMP_OGT) cc = MCOND_GT;
                    else if (cmp->op == PIR_OP_FCMP_OGE) cc = MCOND_GE;
                    else if (cmp->op == PIR_OP_FCMP_UNE) cc = MCOND_NE;
                    else if (cmp->op == PIR_OP_FCMP_ULT) cc = MCOND_LT;
                    else if (cmp->op == PIR_OP_FCMP_ULE) cc = MCOND_LE;
                    else if (cmp->op == PIR_OP_FCMP_UGT) cc = MCOND_HI;
                    else if (cmp->op == PIR_OP_FCMP_UGE) cc = MCOND_PL;
                    emit(c, minst_make_4(MI_T2_FBC, fw, loc,
                        mop_vreg_use(lhs), mop_vreg_use(rhs), mop_cond(cc), mop_block(t_mb)));
                    emit(c, minst_make_1(MI_T2_B, 4u, loc, mop_block(f_mb)));
                    mfunc_add_edge(c->mf, c->cur_mblk, t_mb);
                    mfunc_add_edge(c->mf, c->cur_mblk, f_mb);
                    return;
                }
            }

            /* Even when cmp_eq/ne(x, 0) has multiple uses (not fused), branch directly on x via
             * cbz/cbnz (MI_T2_BR_Z/MI_T2_BR_NZ) instead of waiting on the materialized 0/1 boolean! */
            if (inst->operands[0].kind == PIR_OPER_VAL && c->val_def_inst && c->val_def_blk) {
                PirValueId cv = inst->operands[0].u.val;
                PirInstId ciid = c->val_def_inst[cv];
                if (ciid != PIR_INVALID_ID && c->val_def_blk[cv] == c->cur_pir_blk &&
                    !c->inst_fused[ciid]) {
                    const PirInst *cmp = &c->fn->insts.data[ciid];
                    if (cmp->op == PIR_OP_CMP_EQ || cmp->op == PIR_OP_CMP_NE) {
                        uint8_t cw = t2_val_width(cmp->ty);
                        const PirOperand *xop = NULL;
                        uint32_t zval = 1u;
                        if (t2_eval_const_u32(c, &cmp->operands[1], &zval) && zval == 0u) {
                            xop = &cmp->operands[0];
                        } else if (t2_eval_const_u32(c, &cmp->operands[0], &zval) && zval == 0u) {
                            xop = &cmp->operands[1];
                        }
                        if (xop != NULL &&
                            (cw == 4u || (cw < 4u && t2_is_already_zext_subword(c, xop, cw)))) {
                            MVReg xv = mat_op(c, xop, loc);
                            emit(c, minst_make_2(cmp->op == PIR_OP_CMP_EQ ? MI_T2_BR_Z : MI_T2_BR_NZ,
                                4u, loc, mop_vreg_use(xv), mop_block(t_mb)));
                            emit(c, minst_make_1(MI_T2_B, 4u, loc, mop_block(f_mb)));
                            mfunc_add_edge(c->mf, c->cur_mblk, t_mb);
                            mfunc_add_edge(c->mf, c->cur_mblk, f_mb);
                            return;
                        }
                    }
                }
            }

            MVReg cond = mat_ext(c, &inst->operands[0], 1u, false, loc);
            MInst br_mi = minst_make_2(MI_T2_BR_NZ, 4u, loc, mop_vreg_use(cond), mop_block(t_mb));
            if (inst->operands[0].kind == PIR_OPER_VAL && c->val_uses &&
                c->val_uses[inst->operands[0].u.val] == 1u) {
                br_mi.aux_id = 1u; /* cond vreg is SSA-dead after this branch */
            }
            emit(c, br_mi);

            emit(c, minst_make_1(MI_T2_B, 4u, loc, mop_block(f_mb)));

            mfunc_add_edge(c->mf, c->cur_mblk, t_mb);
            mfunc_add_edge(c->mf, c->cur_mblk, f_mb);
            return;
        }

        case PIR_OP_SWITCH: {
            uint8_t w = t2_val_width(inst->ty);
            MVReg val = mat_ext(c, &inst->operands[0], w, true, loc);
            uint32_t nc = inst->switch_case_count;
            uint32_t def_mb = resolve_edge_target(c, &inst->targets[0], loc);
            PirSwitchPlan plan = pir_target_plan_switch(c->target, inst);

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
                    emit(c, minst_make_3(MI_T2_ADDI, 4u, loc,
                        mop_vreg_def(idx), mop_vreg_use(val), mop_imm(-plan.min_val)));
                }
                emit(c, minst_make_2(MI_T2_SWITCH_TBL, 4u, loc, mop_vreg_use(idx), mop_jtable(jtid)));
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
                        emit(c, minst_make_2(MI_T2_BR_Z, 4u, loc, mop_vreg_use(val), mop_block(tgt)));
                    } else {
                        emit(c, minst_make_4(MI_T2_BCI, 4u, loc,
                            mop_vreg_use(val), mop_imm((int64_t)(int32_t)cv), mop_cond(MCOND_EQ), mop_block(tgt)));
                    }
                    mfunc_add_edge(c->mf, c->cur_mblk, tgt);
                }
                emit(c, minst_make_1(MI_T2_B, 4u, loc, mop_block(def_mb)));
                mfunc_add_edge(c->mf, c->cur_mblk, def_mb);
            }
            return;
        }

        case PIR_OP_RET: {
            if (inst->operand_count >= 2u) {
                uint32_t rc = inst->operand_count;
                if (rc > 4u) rc = 4u;
                bool all_f32 = c->target->caps.has_hw_fp;
                for (uint32_t k = 0u; k < rc; ++k) {
                    PirType rt = pir_fn_ret_type(c->fn, k);
                    if (!(rt.kind == PIR_TYPE_SCALAR && rt.u.scalar == PIR_SCALAR_F32)) all_f32 = false;
                }
                if (all_f32) {
                    /* HFA of 2..4 f32 returned in s0..s(rc-1) (packed into d0, d1). */
                    MVReg fvs[4];
                    for (uint32_t k = 0u; k < rc; ++k) {
                        fvs[k] = mat_op(c, &inst->operands[k], loc);
                    }
                    uint32_t nd = (rc + 1u) / 2u;
                    MVReg pks[2] = { MVREG_NONE, MVREG_NONE };
                    for (uint32_t d = 0u; d < nd; ++d) {
                        if (d * 2u + 1u < rc) {
                            pks[d] = new_fp(c, 8u);
                            emit(c, minst_make_3(MI_T2_PACK_S2, 8u, loc,
                                mop_vreg_def_ec(pks[d]), mop_vreg_use(fvs[d * 2u]), mop_vreg_use(fvs[d * 2u + 1u])));
                        } else {
                            pks[d] = fvs[d * 2u];
                        }
                    }
                    MPCopyEntry ents[2];
                    memset(ents, 0, sizeof(ents));
                    MInst rt_ins = minst_make(MI_T2_RET, 4u, loc);
                    for (uint32_t d = 0u; d < nd; ++d) {
                        uint8_t w = (d * 2u + 1u < rc) ? 8u : 4u;
                        MVReg pd = new_fp(c, w);
                        c->mf->vregs.data[pd].fixed_preg = T2_D(d);
                        ents[d].dst       = pd;
                        ents[d].src       = pks[d];
                        ents[d].rclass    = MREG_CLASS_FP;
                        ents[d].byte_size = w;
                        rt_ins.ops[rt_ins.op_count++] = mop_vreg_use(pd);
                    }
                    uint32_t pid = mfunc_add_pcopy(c->mf, ents, nd);
                    MInst pc = minst_make(MI_PCOPY, 4u, loc);
                    pc.aux_id = pid;
                    emit(c, pc);
                    emit(c, rt_ins);
                    return;
                } else {
                    /* 2..4 f64 in d0..d(rc-1), or 2..4 GP (i64 / structs / soft-float) in r0..r(rc-1). */
                    MVReg rvs[4];
                    MPCopyEntry ents[4];
                    memset(ents, 0, sizeof(ents));
                    MInst rt_ins = minst_make(MI_T2_RET, 4u, loc);
                    uint32_t rg = 0u, rf = 0u;
                    for (uint32_t k = 0u; k < rc; ++k) {
                        rvs[k] = mat_op(c, &inst->operands[k], loc);
                    }
                    for (uint32_t k = 0u; k < rc; ++k) {
                        PirType rt = pir_fn_ret_type(c->fn, k);
                        if (pir_isel_is_fp_type(rt)) {
                            uint8_t w = t2_val_width(rt);
                            MVReg pd = new_fp(c, w);
                            c->mf->vregs.data[pd].fixed_preg = T2_D(rf++);
                            ents[k].dst       = pd;
                            ents[k].src       = rvs[k];
                            ents[k].rclass    = MREG_CLASS_FP;
                            ents[k].byte_size = w;
                            rt_ins.ops[rt_ins.op_count++] = mop_vreg_use(pd);
                        } else {
                            MVReg pg = new_gp(c);
                            c->mf->vregs.data[pg].fixed_preg = T2_GP(rg++);
                            ents[k].dst       = pg;
                            ents[k].src       = rvs[k];
                            ents[k].rclass    = MREG_CLASS_GP;
                            ents[k].byte_size = 4u;
                            rt_ins.ops[rt_ins.op_count++] = mop_vreg_use(pg);
                        }
                    }
                    uint32_t pid = mfunc_add_pcopy(c->mf, ents, rc);
                    MInst pc = minst_make(MI_PCOPY, 4u, loc);
                    pc.aux_id = pid;
                    emit(c, pc);
                    emit(c, rt_ins);
                    return;
                }
            } else if (inst->operand_count == 1u) {
                uint8_t rw = t2_val_width(c->fn->ret_type);
                if (pir_isel_is_fp_type(c->fn->ret_type)) {
                    MVReg rv = mat_op(c, &inst->operands[0], loc);
                    if (c->fn->is_variadic || !c->target->caps.has_hw_fp) {
                        if (rw == 8u) {
                            MVReg lo = new_gp(c), hi = new_gp(c);
                            emit(c, minst_make_3(MI_T2_VMOV_D2G, 8u, loc,
                                mop_vreg_def(lo), mop_vreg_def(hi), mop_vreg_use(rv)));
                            emit(c, minst_make_2(MI_COPY, 4u, loc, mop_preg_def(T2_R0), mop_vreg_use(lo)));
                            emit(c, minst_make_2(MI_COPY, 4u, loc, mop_preg_def(T2_R1), mop_vreg_use(hi)));
                        } else {
                            MVReg g = new_gp(c);
                            emit(c, minst_make_2(MI_T2_VMOV_S2G, 4u, loc, mop_vreg_def(g), mop_vreg_use(rv)));
                            emit(c, minst_make_2(MI_COPY, 4u, loc, mop_preg_def(T2_R0), mop_vreg_use(g)));
                        }
                    } else {
                        emit(c, minst_make_2(MI_COPY, rw, loc, mop_preg_def(T2_D(0)), mop_vreg_use(rv)));
                    }
                } else {
                    bool sext = (c->fn->attrs & PIR_FATTR_RET_SIGNEXT) != 0u;
                    MVReg rv = mat_ext(c, &inst->operands[0], rw, sext, loc);
                    emit(c, minst_make_2(MI_COPY, 4u, loc, mop_preg_def(T2_R0), mop_vreg_use(rv)));
                }
            }
            emit(c, minst_make(MI_T2_RET, 4u, loc));
            return;
        }

        case PIR_OP_DBG_DECLARE:
        case PIR_OP_DBG_VALUE:
            return;

        case PIR_OP_TRAP:
        case PIR_OP_UNREACHABLE:
            emit(c, minst_make(MI_T2_TRAP, 4u, loc));
            return;

        case PIR_OP_ADD_OVF_S: case PIR_OP_ADD_OVF_U:
        case PIR_OP_SUB_OVF_S: case PIR_OP_SUB_OVF_U:
        case PIR_OP_MUL_OVF_S: case PIR_OP_MUL_OVF_U: {
            if (c->target->arch != PIR_ARCH_THUMB2 && c->target->arch != PIR_ARCH_THUMB1) {
                pir_diag_error(c->diag, inst->src_line, 0u,
                               "Thumb-2 ISel: unsupported LIR opcode %u", (unsigned)inst->op);
                c->ok = false;
                return;
            }
            MVReg dst_val = c->val_vreg[inst->results[0]];
            MVReg dst_ovf = c->val_vreg[inst->results[1]];
            bool is_signed = (inst->op == PIR_OP_ADD_OVF_S || inst->op == PIR_OP_SUB_OVF_S ||
                              inst->op == PIR_OP_MUL_OVF_S);
            bool is_add = (inst->op == PIR_OP_ADD_OVF_S || inst->op == PIR_OP_ADD_OVF_U);
            bool is_sub = (inst->op == PIR_OP_SUB_OVF_S || inst->op == PIR_OP_SUB_OVF_U);
            bool need_ovf = (!c->val_uses || inst->results[1] == PIR_INVALID_ID ||
                             inst->results[1] >= c->fn->values.len ||
                             c->val_uses[inst->results[1]] > 0u);
            uint8_t cw = t2_val_width(inst->ty);

            if (cw < 4u) {
                MVReg a = mat_ext(c, &inst->operands[0], cw, is_signed, loc);
                MVReg b = mat_ext(c, &inst->operands[1], cw, is_signed, loc);
                MOpcode alu = is_add ? MI_T2_ADD : is_sub ? MI_T2_SUB : MI_T2_MUL;
                emit(c, minst_make_3(alu, 4u, loc,
                    mop_vreg_def(dst_val), mop_vreg_use(a), mop_vreg_use(b)));
                if (need_ovf) {
                    MVReg tb = new_gp(c);
                    MInst ex = minst_make_2(MI_T2_EXT, cw, loc,
                        mop_vreg_def(tb), mop_vreg_use(dst_val));
                    ex.is_signed = is_signed;
                    emit(c, ex);
                    emit(c, minst_make_4(MI_T2_CMP_SET, 4u, loc,
                        mop_vreg_def(dst_ovf), mop_vreg_use(dst_val), mop_vreg_use(tb),
                        mop_cond(MCOND_NE)));
                }
                return;
            }
            if (is_add || is_sub) {
                if (!need_ovf) {
                    MVReg a = mat_op(c, &inst->operands[0], loc);
                    MVReg b = mat_op(c, &inst->operands[1], loc);
                    emit(c, minst_make_3(is_add ? MI_T2_ADD : MI_T2_SUB, 4u, loc,
                        mop_vreg_def(dst_val), mop_vreg_use(a), mop_vreg_use(b)));
                    return;
                }
                const PirOperand *op_lhs = &inst->operands[0];
                const PirOperand *op_rhs = &inst->operands[1];
                uint32_t imm = 0u;
                bool use_imm = false;
                bool is_t1 = (c->target->arch == PIR_ARCH_THUMB1);
                if (t2_eval_const_u32(c, op_rhs, &imm) &&
                    (is_t1 ? (imm <= 255u) : t2_is_mod_imm(imm))) {
                    use_imm = true;
                } else if (is_add && t2_eval_const_u32(c, op_lhs, &imm) &&
                           (is_t1 ? (imm <= 255u) : t2_is_mod_imm(imm))) {
                    op_lhs  = &inst->operands[1];
                    use_imm = true;
                }
                MVReg a = mat_op(c, op_lhs, loc);
                MOperand rhs_m = use_imm ? mop_imm((int64_t)(int32_t)imm)
                                         : mop_vreg_use(mat_op(c, op_rhs, loc));
                MInst ov = minst_make_4(is_add ? MI_T2_ADD : MI_T2_SUB, 4u, loc,
                    mop_vreg_def(dst_val), mop_vreg_def(dst_ovf), mop_vreg_use(a), rhs_m);
                ov.aux_id    = 8u;
                ov.is_signed = is_signed;
                emit(c, ov);
                return;
            }
            /* 32-bit MUL_OVF_S / MUL_OVF_U */
            MVReg a = mat_op(c, &inst->operands[0], loc);
            MVReg b = mat_op(c, &inst->operands[1], loc);
            if (!need_ovf) {
                emit(c, minst_make_3(MI_T2_MUL, 4u, loc,
                    mop_vreg_def(dst_val), mop_vreg_use(a), mop_vreg_use(b)));
                return;
            }
            MVReg hi = new_gp(c);
            if (c->target->caps.has_mul_wide) {
                MInst mw = minst_make_4(MI_T2_MUL_WIDE, 4u, loc,
                    mop_vreg_def(dst_val), mop_vreg_def(hi), mop_vreg_use(a), mop_vreg_use(b));
                mw.is_signed = is_signed;
                emit(c, mw);
            } else {
                /* Thumb-1 (no umull/smull): exact 16x16->32 split for high 32 bits. */
                emit(c, minst_make_3(MI_T2_MUL, 4u, loc,
                    mop_vreg_def(dst_val), mop_vreg_use(a), mop_vreg_use(b)));
                MVReg a0 = new_gp(c), a1 = new_gp(c), b0 = new_gp(c), b1 = new_gp(c);
                emit_ext(c, a0, a, 2u, false, loc);
                emit(c, minst_make_3(MI_T2_LSRI, 4u, loc, mop_vreg_def(a1), mop_vreg_use(a), mop_imm(16)));
                emit_ext(c, b0, b, 2u, false, loc);
                emit(c, minst_make_3(MI_T2_LSRI, 4u, loc, mop_vreg_def(b1), mop_vreg_use(b), mop_imm(16)));
                MVReg p00 = new_gp(c), p01 = new_gp(c), p10 = new_gp(c), p11 = new_gp(c);
                emit(c, minst_make_3(MI_T2_MUL, 4u, loc, mop_vreg_def(p00), mop_vreg_use(a0), mop_vreg_use(b0)));
                emit(c, minst_make_3(MI_T2_MUL, 4u, loc, mop_vreg_def(p01), mop_vreg_use(a0), mop_vreg_use(b1)));
                emit(c, minst_make_3(MI_T2_MUL, 4u, loc, mop_vreg_def(p10), mop_vreg_use(a1), mop_vreg_use(b0)));
                emit(c, minst_make_3(MI_T2_MUL, 4u, loc, mop_vreg_def(p11), mop_vreg_use(a1), mop_vreg_use(b1)));
                MVReg p00h = new_gp(c), p01l = new_gp(c), p10l = new_gp(c);
                emit(c, minst_make_3(MI_T2_LSRI, 4u, loc, mop_vreg_def(p00h), mop_vreg_use(p00), mop_imm(16)));
                emit_ext(c, p01l, p01, 2u, false, loc);
                emit_ext(c, p10l, p10, 2u, false, loc);
                MVReg m1 = new_gp(c), mid = new_gp(c), midh = new_gp(c);
                emit(c, minst_make_3(MI_T2_ADD, 4u, loc, mop_vreg_def(m1), mop_vreg_use(p00h), mop_vreg_use(p01l)));
                emit(c, minst_make_3(MI_T2_ADD, 4u, loc, mop_vreg_def(mid), mop_vreg_use(m1), mop_vreg_use(p10l)));
                emit(c, minst_make_3(MI_T2_LSRI, 4u, loc, mop_vreg_def(midh), mop_vreg_use(mid), mop_imm(16)));
                MVReg p01h = new_gp(c), p10h = new_gp(c), h1 = new_gp(c), h2 = new_gp(c);
                emit(c, minst_make_3(MI_T2_LSRI, 4u, loc, mop_vreg_def(p01h), mop_vreg_use(p01), mop_imm(16)));
                emit(c, minst_make_3(MI_T2_LSRI, 4u, loc, mop_vreg_def(p10h), mop_vreg_use(p10), mop_imm(16)));
                emit(c, minst_make_3(MI_T2_ADD, 4u, loc, mop_vreg_def(h1), mop_vreg_use(p11), mop_vreg_use(p01h)));
                emit(c, minst_make_3(MI_T2_ADD, 4u, loc, mop_vreg_def(h2), mop_vreg_use(h1), mop_vreg_use(p10h)));
                if (is_signed) {
                    MVReg hiu = new_gp(c), sa = new_gp(c), sb = new_gp(c);
                    MVReg ca = new_gp(c), cb = new_gp(c), hs1 = new_gp(c);
                    emit(c, minst_make_3(MI_T2_ADD, 4u, loc, mop_vreg_def(hiu), mop_vreg_use(h2), mop_vreg_use(midh)));
                    emit(c, minst_make_3(MI_T2_ASRI, 4u, loc, mop_vreg_def(sa), mop_vreg_use(a), mop_imm(31)));
                    emit(c, minst_make_3(MI_T2_ASRI, 4u, loc, mop_vreg_def(sb), mop_vreg_use(b), mop_imm(31)));
                    emit(c, minst_make_3(MI_T2_AND, 4u, loc, mop_vreg_def(ca), mop_vreg_use(sa), mop_vreg_use(b)));
                    emit(c, minst_make_3(MI_T2_AND, 4u, loc, mop_vreg_def(cb), mop_vreg_use(sb), mop_vreg_use(a)));
                    emit(c, minst_make_3(MI_T2_SUB, 4u, loc, mop_vreg_def(hs1), mop_vreg_use(hiu), mop_vreg_use(ca)));
                    emit(c, minst_make_3(MI_T2_SUB, 4u, loc, mop_vreg_def(hi), mop_vreg_use(hs1), mop_vreg_use(cb)));
                } else {
                    emit(c, minst_make_3(MI_T2_ADD, 4u, loc, mop_vreg_def(hi), mop_vreg_use(h2), mop_vreg_use(midh)));
                }
            }
            if (is_signed) {
                MVReg sgn = new_gp(c);
                emit(c, minst_make_3(MI_T2_ASRI, 4u, loc,
                    mop_vreg_def(sgn), mop_vreg_use(dst_val), mop_imm(31)));
                emit(c, minst_make_4(MI_T2_CMP_SET, 4u, loc,
                    mop_vreg_def(dst_ovf), mop_vreg_use(hi), mop_vreg_use(sgn),
                    mop_cond(MCOND_NE)));
            } else {
                emit(c, minst_make_4(MI_T2_CMPI_SET, 4u, loc,
                    mop_vreg_def(dst_ovf), mop_vreg_use(hi), mop_imm(0),
                    mop_cond(MCOND_NE)));
            }
            return;
        }

        case PIR_OP_ADD_CARRY: case PIR_OP_SUB_BORROW:
        case PIR_OP_SPLAT: case PIR_OP_EXTRACT: case PIR_OP_INSERT: case PIR_OP_SHUFFLE:
        case PIR_OP_TRAP_IF: case PIR_OP_TAILCALL: case PIR_OP_TAILCALL_INDIRECT:
        case PIR_OP_NEG: case PIR_OP_NOT: case PIR_OP_ABS:
        case PIR_OP_MIN_S: case PIR_OP_MIN_U: case PIR_OP_MAX_S: case PIR_OP_MAX_U:
        case PIR_OP_ADD_SAT_S: case PIR_OP_ADD_SAT_U: case PIR_OP_SUB_SAT_S: case PIR_OP_SUB_SAT_U:
        case PIR_OP_FMIN: case PIR_OP_FMAX:
        case PIR_OP_FLOOR: case PIR_OP_CEIL: case PIR_OP_FTRUNC: case PIR_OP_ROUND:
        case PIR_OP_ICVT_S: case PIR_OP_ICVT_U:
        case PIR_OP_ALLOCA: case PIR_OP_FIELD_PTR: case PIR_OP_ELEM_PTR:
        case PIR_OP_MEMCPY: case PIR_OP_MEMMOVE: case PIR_OP_MEMSET:
        case PIR_OP_VA_COPY: case PIR_OP_VA_ARG: case PIR_OP_VA_ARG_BUF:
        case PIR_OP_INVOKE: case PIR_OP_INVOKE_INDIRECT: case PIR_OP_RESUME:
            pir_diag_error(c->diag, inst->src_line, 0u,
                           "Thumb-2 ISel: unsupported LIR opcode %u", (unsigned)inst->op);
            c->ok = false;
            return;
    }
}

/* =========================================================================
 * Pre-RA MIR Peepholes (Thumb-2) & Tight-Budget MIR LICM (Thumb-2 / Thumb-1)
 * ========================================================================= */

static bool t2_mir_is_call_inst(const MFunc *mf, const MInst *ins) {
    if (ins->is_call || ins->op == MI_T2_CALL || ins->op == MI_T2_CALL_IND) return true;
    if (mf->target->arch == PIR_ARCH_THUMB1 && ins->op == MI_T2_DIV) return true;
    if (ins->op == MI_T2_SYM_ADDR && ins->op_count >= 2u &&
        ins->ops[1].kind == MOP_SYM && ins->ops[1].u.sym.is_tls) {
        return true;
    }
    return false;
}

static bool t2_mir_is_cond_br_op(MOpcode op) {
    return op == MI_T2_BC || op == MI_T2_BCI || op == MI_T2_FBC ||
           op == MI_T2_TST_BR || op == MI_T2_BR_Z || op == MI_T2_BR_NZ;
}

static void t2_mir_compact_nops(MBlock *blk) {
    uint32_t out = 0u;
    for (uint32_t j = 0u; j < blk->insts.len; ++j) {
        if (blk->insts.data[j].op != MI_NOP) {
            if (out != j) blk->insts.data[out] = blk->insts.data[j];
            out++;
        }
    }
    blk->insts.len = out;
}

static void t2_mir_count_defs_and_uses(const MFunc *mf, uint32_t *def_cnt,
                                       uint32_t *def_blk, uint32_t *use_cnt,
                                       bool include_dbg_uses) {
    uint32_t nb = mf->blocks.len;
    uint32_t nv = mf->vregs.len;
    if (def_blk) {
        for (uint32_t v = 0u; v < nv; ++v) def_blk[v] = MBLOCK_NONE;
    }
    for (uint32_t b = 0u; b < nb; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const MInst *ins = &blk->insts.data[j];
            if (ins->op == MI_NOP) continue;
            if (ins->op == MI_PCOPY && ins->aux_id < mf->pcopies.len) {
                const MPCopyBundle *pc = &mf->pcopies.data[ins->aux_id];
                for (uint32_t k = 0u; k < pc->count; ++k) {
                    MVReg dv = pc->entries[k].dst;
                    if (dv < nv) {
                        if (def_cnt) def_cnt[dv]++;
                        if (def_blk) def_blk[dv] = b;
                    }
                    if (!pc->entries[k].src_is_imm && pc->entries[k].src < nv) {
                        if (use_cnt) use_cnt[pc->entries[k].src]++;
                    }
                }
                continue;
            }
            for (uint8_t k = 0u; k < ins->op_count; ++k) {
                if (ins->ops[k].kind != MOP_VREG || ins->ops[k].u.vreg >= nv) continue;
                MVReg vr = ins->ops[k].u.vreg;
                if (ins->ops[k].is_def) {
                    if (def_cnt) def_cnt[vr]++;
                    if (def_blk) def_blk[vr] = b;
                }
                if (ins->ops[k].is_use) {
                    if (use_cnt) use_cnt[vr]++;
                }
            }
        }
    }
    if (include_dbg_uses && use_cnt) {
        for (uint32_t i = 0u; i < mf->dbg_vars.len; ++i) {
            if (mf->dbg_vars.data[i].kind == MVAR_LOC_VREG &&
                mf->dbg_vars.data[i].vreg < nv) {
                use_cnt[mf->dbg_vars.data[i].vreg]++;
            }
        }
    }
}

static bool t2_mir_inst_defs_vreg(const MFunc *mf, const MInst *ins, MVReg v) {
    if (ins->op == MI_NOP) return false;
    if (ins->op == MI_PCOPY && ins->aux_id < mf->pcopies.len) {
        const MPCopyBundle *pc = &mf->pcopies.data[ins->aux_id];
        for (uint32_t k = 0u; k < pc->count; ++k) {
            if (pc->entries[k].dst == v) return true;
        }
        return false;
    }
    for (uint8_t k = 0u; k < ins->op_count; ++k) {
        if (ins->ops[k].kind == MOP_VREG && ins->ops[k].is_def && ins->ops[k].u.vreg == v) {
            return true;
        }
    }
    return false;
}

static uint32_t t2_mir_inst_uses_vreg_count(const MFunc *mf, const MInst *ins, MVReg v) {
    if (ins->op == MI_NOP) return 0u;
    uint32_t cnt = 0u;
    if (ins->op == MI_PCOPY && ins->aux_id < mf->pcopies.len) {
        const MPCopyBundle *pc = &mf->pcopies.data[ins->aux_id];
        for (uint32_t k = 0u; k < pc->count; ++k) {
            if (!pc->entries[k].src_is_imm && pc->entries[k].src == v) cnt++;
        }
        return cnt;
    }
    for (uint8_t k = 0u; k < ins->op_count; ++k) {
        if (ins->ops[k].kind == MOP_VREG && ins->ops[k].is_use && ins->ops[k].u.vreg == v) {
            cnt++;
        }
    }
    return cnt;
}

static uint32_t t2_mir_count_distinct_vregs_3(MVReg a, const MOperand *o1, const MOperand *o2) {
    MVReg seen[3];
    uint32_t n = 0u;
    seen[n++] = a;
    const MOperand *ops[2] = { o1, o2 };
    for (uint32_t i = 0u; i < 2u; ++i) {
        if (ops[i]->kind != MOP_VREG) continue;
        MVReg vr = ops[i]->u.vreg;
        bool dup = false;
        for (uint32_t k = 0u; k < n; ++k) {
            if (seen[k] == vr) { dup = true; break; }
        }
        if (!dup && n < 3u) seen[n++] = vr;
    }
    return n;
}

static bool t2_mir_operand_eq(const MOperand *a, const MOperand *b) {
    if (a->kind != b->kind) return false;
    if (a->kind == MOP_VREG) return a->u.vreg == b->u.vreg;
    if (a->kind == MOP_IMM)  return a->u.imm == b->u.imm;
    if (a->kind == MOP_PREG) return a->u.preg == b->u.preg;
    return false;
}

static bool t2_mir_csel_same_cmp(const MInst *a, const MInst *b) {
    if (a->op != MI_T2_CMP_SELECT || b->op != MI_T2_CMP_SELECT) return false;
    if (a->op_count != 5u || b->op_count != 5u) return false;
    if (a->aux_id2 != b->aux_id2) return false;
    if (a->ops[0].kind != MOP_VREG || b->ops[0].kind != MOP_VREG) return false;
    if (a->ops[1].kind != MOP_VREG || b->ops[1].kind != MOP_VREG) return false;
    if (a->ops[1].u.vreg != b->ops[1].u.vreg) return false;
    if (!t2_mir_operand_eq(&a->ops[2], &b->ops[2])) return false;
    return true;
}

static bool t2_mir_csel_has_fixed_reg(const MFunc *mf, const MInst *ins) {
    uint32_t nv = mf->vregs.len;
    for (uint8_t k = 0u; k < ins->op_count; ++k) {
        if (ins->ops[k].kind == MOP_PREG) return true;
        if (ins->ops[k].kind == MOP_VREG &&
            (ins->ops[k].u.vreg >= nv || mf->vregs.data[ins->ops[k].u.vreg].fixed_preg != MREG_NONE)) {
            return true;
        }
    }
    return false;
}

static bool t2_mir_inst_blocks_csel_move(const MFunc *mf, const MInst *mid) {
    if (mid->op == MI_NOP) return false;
    if (mid->is_volatile || t2_mir_is_call_inst(mf, mid)) return true;
    if (mid->op == MI_PCOPY || mid->op == MI_T2_B || t2_mir_is_cond_br_op(mid->op) ||
        mid->op == MI_T2_RET || mid->op == MI_T2_TRAP || mid->op == MI_T2_SWITCH_TBL ||
        mid->op == MI_T2_PUSH || mid->op == MI_T2_POP || mid->op == MI_T2_VPUSH ||
        mid->op == MI_T2_VPOP || mid->op == MI_T2_ADJ_SP || mid->op == MI_T2_DMB ||
        mid->op == MI_T2_ATOMIC_LD || mid->op == MI_T2_ATOMIC_ST ||
        mid->op == MI_T2_ATOMIC_RMW || mid->op == MI_T2_ATOMIC_CAS ||
        mid->op == MI_CALL_ADJ_DOWN || mid->op == MI_CALL_ADJ_UP || mid->op == MI_VA_START ||
        mid->op == MI_T2_CMP_SELECT) {
        return true;
    }
    for (uint8_t k = 0u; k < mid->op_count; ++k) {
        if (mid->ops[k].kind == MOP_PREG) return true;
        if (mid->ops[k].kind == MOP_VREG && mid->ops[k].u.vreg < mf->vregs.len &&
            mf->vregs.data[mid->ops[k].u.vreg].fixed_preg != MREG_NONE) {
            return true;
        }
    }
    return false;
}

static bool t2_mir_inst_conflicts_with_csel(const MFunc *mf, const MInst *mid, const MInst *sel) {
    MVReg dst = sel->ops[0].u.vreg;
    if (t2_mir_inst_defs_vreg(mf, mid, dst) || t2_mir_inst_uses_vreg_count(mf, mid, dst) > 0u) {
        return true;
    }
    for (uint8_t k = 1u; k < sel->op_count; ++k) {
        if (sel->ops[k].kind == MOP_VREG && sel->ops[k].is_use &&
            t2_mir_inst_defs_vreg(mf, mid, sel->ops[k].u.vreg)) {
            return true;
        }
    }
    return false;
}

/* Pre-RA Thumb-2 peephole:
 *  1) `ubfx rD, rX, #lsb, #w` / `andi rD, rX, #mask` (with `t2_is_mod_imm(mask)`) whose every
 *     use in the function is a same-block zero-test (`br_z/br_nz/bci #0/cmpi_set #0/
 *     cmp_select #0/select`) -> rewrite directly to `MI_T2_TST_BR` / `MI_T2_CMP_SELECT (tst)`!
 *  2) Single-use `MI_T2_CMP_SET` / `MI_T2_CMPI_SET` -> `MI_T2_BR_Z/BR_NZ` or `MI_T2_SELECT`
 *     folded directly to `MI_T2_BC` / `MI_T2_BCI` / `MI_T2_CMP_SELECT` (eliding `ite+mov`).
 *  3) Identical-arm `MI_T2_CMP_SELECT` / `MI_T2_SELECT` -> `MI_COPY` / `MI_T2_LI`.
 *  4) Group same-comparison `MI_T2_CMP_SELECT` instructions across <= 4 independent instructions
 *     so post-RA Thumb-2 emission collapses them into one `cmp`/`tst` + one `itt`/`ite` block. */
static void t2_peephole_ubfx_and_csel(MFunc *mf) {
    if (mf->target->arch != PIR_ARCH_THUMB2) return;
    uint32_t nb = mf->blocks.len;
    uint32_t nv = mf->vregs.len;
    if (nb == 0u || nv == 0u) return;

    uint32_t *def_cnt = (uint32_t *)calloc((size_t)nv, sizeof(uint32_t));
    uint32_t *use_cnt = (uint32_t *)calloc((size_t)nv, sizeof(uint32_t));
    if (!def_cnt || !use_cnt) abort();
    t2_mir_count_defs_and_uses(mf, def_cnt, NULL, use_cnt, true);

    for (uint32_t b = 0u; b < nb; ++b) {
        MBlock *blk = &mf->blocks.data[b];
        bool blk_mod = false;

        /* Pass A: ubfx/andi -> tst, cmp_set -> bc/cmp_select, same-arm select cleanup. */
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            MInst *ins = &blk->insts.data[j];
            if (ins->op == MI_NOP || ins->is_volatile || ins->is_call) continue;

            /* A1. Identical-arm SELECT / CMP_SELECT simplification. */
            if (ins->op == MI_T2_CMP_SELECT && ins->op_count == 5u &&
                ins->ops[0].kind == MOP_VREG && t2_mir_operand_eq(&ins->ops[3], &ins->ops[4])) {
                uint32_t loc = ins->loc_idx;
                MVReg dst = ins->ops[0].u.vreg;
                MOperand arm = ins->ops[3];
                if (ins->ops[1].kind == MOP_VREG && ins->ops[1].u.vreg < nv &&
                    use_cnt[ins->ops[1].u.vreg] > 0u) {
                    use_cnt[ins->ops[1].u.vreg]--;
                }
                if (ins->ops[2].kind == MOP_VREG && ins->ops[2].u.vreg < nv &&
                    use_cnt[ins->ops[2].u.vreg] > 0u) {
                    use_cnt[ins->ops[2].u.vreg]--;
                }
                if (arm.kind == MOP_VREG && arm.u.vreg < nv && use_cnt[arm.u.vreg] > 0u) {
                    use_cnt[arm.u.vreg]--;
                }
                if (arm.kind == MOP_IMM) {
                    *ins = minst_make_2(MI_T2_LI, 4u, loc, mop_vreg_def(dst), arm);
                } else {
                    *ins = minst_make_2(MI_COPY, 4u, loc, mop_vreg_def(dst), arm);
                }
                continue;
            }
            if (ins->op == MI_T2_SELECT && ins->op_count == 4u &&
                ins->ops[0].kind == MOP_VREG && t2_mir_operand_eq(&ins->ops[2], &ins->ops[3])) {
                uint32_t loc = ins->loc_idx;
                MVReg dst = ins->ops[0].u.vreg;
                MOperand arm = ins->ops[2];
                if (ins->ops[1].kind == MOP_VREG && ins->ops[1].u.vreg < nv &&
                    use_cnt[ins->ops[1].u.vreg] > 0u) {
                    use_cnt[ins->ops[1].u.vreg]--;
                }
                if (arm.kind == MOP_VREG && arm.u.vreg < nv && use_cnt[arm.u.vreg] > 0u) {
                    use_cnt[arm.u.vreg]--;
                }
                *ins = minst_make_2(MI_COPY, 4u, loc, mop_vreg_def(dst), arm);
                continue;
            }

            /* A2. `ubfx rD, rX, #lsb, #width` or `andi rD, rX, #mask` -> `tst rX, #mask`. */
            bool is_ubfx = (ins->op == MI_T2_BITOP && ins->aux_id == 5u && ins->op_count == 3u);
            bool is_andi = (ins->op == MI_T2_ANDI && ins->op_count == 3u);
            if ((is_ubfx || is_andi) &&
                ins->ops[0].kind == MOP_VREG && ins->ops[0].is_def && !ins->ops[0].is_use &&
                ins->ops[1].kind == MOP_VREG && ins->ops[1].is_use &&
                ins->ops[2].kind == MOP_IMM) {
                MVReg rd = ins->ops[0].u.vreg;
                MVReg rx = ins->ops[1].u.vreg;
                if (rd < nv && rx < nv && rd != rx && def_cnt[rd] == 1u && use_cnt[rd] >= 1u &&
                    mf->vregs.data[rd].fixed_preg == MREG_NONE &&
                    mf->vregs.data[rx].fixed_preg == MREG_NONE) {
                    uint32_t mask = 0u;
                    bool mask_ok = false;
                    if (is_ubfx) {
                        uint32_t imm = (uint32_t)ins->ops[2].u.imm;
                        uint32_t lsb = imm & 0xFFu;
                        uint32_t w   = (imm >> 8u) & 0xFFu;
                        if (w >= 1u && w < 32u && lsb + w <= 32u) {
                            mask = (((uint32_t)1u << w) - 1u) << lsb;
                            mask_ok = t2_is_mod_imm(mask);
                        }
                    } else {
                        mask = (uint32_t)ins->ops[2].u.imm;
                        mask_ok = (mask != 0u && mask != 0xFFFFFFFFu && t2_is_mod_imm(mask));
                    }
                    if (mask_ok) {
                        uint32_t match_idx[8];
                        uint32_t nmatch = 0u;
                        uint32_t total_seen = 0u;
                        bool all_ok = true;
                        for (uint32_t k = j + 1u; k < blk->insts.len; ++k) {
                            const MInst *ck = &blk->insts.data[k];
                            uint32_t ucnt = t2_mir_inst_uses_vreg_count(mf, ck, rd);
                            if (ucnt > 0u) {
                                total_seen += ucnt;
                                if (ucnt != 1u || nmatch >= 8u || ck->is_volatile || ck->is_call) {
                                    all_ok = false;
                                    break;
                                }
                                bool ck_ok = false;
                                if ((ck->op == MI_T2_BR_Z || ck->op == MI_T2_BR_NZ) &&
                                    ck->op_count == 2u &&
                                    ck->ops[0].kind == MOP_VREG && ck->ops[0].u.vreg == rd &&
                                    ck->ops[1].kind == MOP_BLOCK) {
                                    ck_ok = true;
                                } else if (ck->op == MI_T2_BCI && ck->op_count == 4u &&
                                           ck->ops[0].kind == MOP_VREG && ck->ops[0].u.vreg == rd &&
                                           ck->ops[1].kind == MOP_IMM && ck->ops[1].u.imm == 0 &&
                                           ck->ops[2].kind == MOP_COND &&
                                           (ck->ops[2].u.cond == MCOND_EQ || ck->ops[2].u.cond == MCOND_NE) &&
                                           ck->ops[3].kind == MOP_BLOCK) {
                                    ck_ok = true;
                                } else if (ck->op == MI_T2_CMPI_SET && ck->op_count == 4u &&
                                           ck->ops[0].kind == MOP_VREG &&
                                           ck->ops[1].kind == MOP_VREG && ck->ops[1].u.vreg == rd &&
                                           ck->ops[2].kind == MOP_IMM && ck->ops[2].u.imm == 0 &&
                                           ck->ops[3].kind == MOP_COND &&
                                           (ck->ops[3].u.cond == MCOND_EQ || ck->ops[3].u.cond == MCOND_NE)) {
                                    ck_ok = true;
                                } else if (ck->op == MI_T2_CMP_SELECT && ck->op_count == 5u &&
                                           ck->aux_id2 == 0u &&
                                           (ck->aux_id == (uint32_t)MCOND_EQ || ck->aux_id == (uint32_t)MCOND_NE) &&
                                           ck->ops[0].kind == MOP_VREG &&
                                           ck->ops[1].kind == MOP_VREG && ck->ops[1].u.vreg == rd &&
                                           ck->ops[2].kind == MOP_IMM && ck->ops[2].u.imm == 0 &&
                                           t2_mir_count_distinct_vregs_3(rx, &ck->ops[3], &ck->ops[4]) <= 2u) {
                                    ck_ok = true;
                                } else if (ck->op == MI_T2_SELECT && ck->op_count == 4u &&
                                           ck->ops[0].kind == MOP_VREG &&
                                           ck->ops[1].kind == MOP_VREG && ck->ops[1].u.vreg == rd &&
                                           t2_mir_count_distinct_vregs_3(rx, &ck->ops[2], &ck->ops[3]) <= 2u) {
                                    ck_ok = true;
                                }
                                if (!ck_ok) {
                                    all_ok = false;
                                    break;
                                }
                                match_idx[nmatch++] = k;
                            }
                            if (t2_mir_inst_defs_vreg(mf, ck, rx)) {
                                break;
                            }
                        }
                        if (all_ok && total_seen == use_cnt[rd] && nmatch > 0u) {
                            for (uint32_t mi = 0u; mi < nmatch; ++mi) {
                                MInst *ck = &blk->insts.data[match_idx[mi]];
                                uint32_t cloc = ck->loc_idx;
                                if (ck->op == MI_T2_BR_Z || ck->op == MI_T2_BR_NZ) {
                                    MCond cc = (ck->op == MI_T2_BR_Z) ? MCOND_EQ : MCOND_NE;
                                    *ck = minst_make_4(MI_T2_TST_BR, 4u, cloc,
                                        mop_vreg_use(rx), mop_imm((int64_t)(int32_t)mask),
                                        mop_cond(cc), ck->ops[1]);
                                } else if (ck->op == MI_T2_BCI) {
                                    *ck = minst_make_4(MI_T2_TST_BR, 4u, cloc,
                                        mop_vreg_use(rx), mop_imm((int64_t)(int32_t)mask),
                                        ck->ops[2], ck->ops[3]);
                                } else if (ck->op == MI_T2_CMPI_SET) {
                                    MInst cs = minst_make(MI_T2_CMP_SELECT, 4u, cloc);
                                    cs.aux_id   = (uint32_t)ck->ops[3].u.cond;
                                    cs.aux_id2  = 1u; /* tst mode */
                                    cs.op_count = 5u;
                                    cs.ops[0]   = ck->ops[0];
                                    cs.ops[1]   = mop_vreg_use(rx);
                                    cs.ops[2]   = mop_imm((int64_t)(int32_t)mask);
                                    cs.ops[3]   = mop_imm(1);
                                    cs.ops[4]   = mop_imm(0);
                                    *ck = cs;
                                } else if (ck->op == MI_T2_CMP_SELECT) {
                                    ck->ops[1]  = mop_vreg_use(rx);
                                    ck->ops[2]  = mop_imm((int64_t)(int32_t)mask);
                                    ck->aux_id2 = 1u;
                                } else if (ck->op == MI_T2_SELECT) {
                                    MInst cs = minst_make(MI_T2_CMP_SELECT, 4u, cloc);
                                    cs.aux_id   = (uint32_t)MCOND_NE;
                                    cs.aux_id2  = 1u; /* tst mode */
                                    cs.op_count = 5u;
                                    cs.ops[0]   = ck->ops[0];
                                    cs.ops[1]   = mop_vreg_use(rx);
                                    cs.ops[2]   = mop_imm((int64_t)(int32_t)mask);
                                    cs.ops[3]   = ck->ops[2];
                                    cs.ops[4]   = ck->ops[3];
                                    *ck = cs;
                                }
                            }
                            use_cnt[rx] = use_cnt[rx] - 1u + nmatch;
                            use_cnt[rd] = 0u;
                            def_cnt[rd] = 0u;
                            ins->op       = MI_NOP;
                            ins->op_count = 0u;
                            blk_mod = true;
                            continue;
                        }
                    }
                }
            }

            /* A3. Single-use `CMP_SET` / `CMPI_SET` -> `BR_Z`/`BR_NZ` or `SELECT`. */
            if ((ins->op == MI_T2_CMP_SET || ins->op == MI_T2_CMPI_SET) && ins->op_count == 4u &&
                ins->ops[0].kind == MOP_VREG && ins->ops[0].is_def && !ins->ops[0].is_use &&
                ins->ops[1].kind == MOP_VREG && ins->ops[3].kind == MOP_COND) {
                MVReg cv = ins->ops[0].u.vreg;
                MVReg lv = ins->ops[1].u.vreg;
                bool is_rr = (ins->op == MI_T2_CMP_SET);
                MVReg rv = (is_rr && ins->ops[2].kind == MOP_VREG) ? ins->ops[2].u.vreg : MVREG_NONE;
                if (cv < nv && lv < nv && (!is_rr || rv < nv) &&
                    def_cnt[cv] == 1u && use_cnt[cv] == 1u &&
                    mf->vregs.data[cv].fixed_preg == MREG_NONE &&
                    mf->vregs.data[lv].fixed_preg == MREG_NONE &&
                    (!is_rr || mf->vregs.data[rv].fixed_preg == MREG_NONE)) {
                    for (uint32_t k = j + 1u; k < blk->insts.len; ++k) {
                        MInst *ck = &blk->insts.data[k];
                        uint32_t ucnt = t2_mir_inst_uses_vreg_count(mf, ck, cv);
                        if (ucnt > 0u) {
                            if (ucnt == 1u && !ck->is_volatile && !ck->is_call) {
                                uint32_t cloc = ck->loc_idx;
                                MCond cc = ins->ops[3].u.cond;
                                if ((ck->op == MI_T2_BR_Z || ck->op == MI_T2_BR_NZ) &&
                                    ck->op_count == 2u && ck->ops[0].kind == MOP_VREG &&
                                    ck->ops[0].u.vreg == cv && ck->ops[1].kind == MOP_BLOCK) {
                                    MCond br_cc = (ck->op == MI_T2_BR_NZ) ? cc : pir_asm_invert_cond(cc);
                                    *ck = minst_make_4(is_rr ? MI_T2_BC : MI_T2_BCI, 4u, cloc,
                                        ins->ops[1], ins->ops[2], mop_cond(br_cc), ck->ops[1]);
                                    use_cnt[cv] = 0u;
                                    def_cnt[cv] = 0u;
                                    ins->op       = MI_NOP;
                                    ins->op_count = 0u;
                                    blk_mod = true;
                                } else if (ck->op == MI_T2_SELECT && ck->op_count == 4u &&
                                           ck->ops[0].kind == MOP_VREG &&
                                           ck->ops[1].kind == MOP_VREG && ck->ops[1].u.vreg == cv &&
                                           (is_rr || t2_can_inline_cmp_imm(mf->target,
                                                                           (uint32_t)ins->ops[2].u.imm))) {
                                    MInst cs = minst_make(MI_T2_CMP_SELECT, 4u, cloc);
                                    cs.aux_id   = (uint32_t)cc;
                                    cs.aux_id2  = 0u;
                                    cs.op_count = 5u;
                                    cs.ops[0]   = ck->ops[0];
                                    cs.ops[1]   = ins->ops[1];
                                    cs.ops[2]   = ins->ops[2];
                                    cs.ops[3]   = ck->ops[2];
                                    cs.ops[4]   = ck->ops[3];
                                    *ck = cs;
                                    use_cnt[cv] = 0u;
                                    def_cnt[cv] = 0u;
                                    ins->op       = MI_NOP;
                                    ins->op_count = 0u;
                                    blk_mod = true;
                                }
                            }
                            break;
                        }
                        if (t2_mir_inst_defs_vreg(mf, ck, lv) ||
                            (is_rr && t2_mir_inst_defs_vreg(mf, ck, rv))) {
                            break;
                        }
                    }
                }
            }
        }

        if (blk_mod) {
            t2_mir_compact_nops(blk);
        }

        /* Pass B: Group same-comparison `MI_T2_CMP_SELECT` pairs separated by <= 4 independent
         * instructions so Thumb-2 post-RA emission merges them into one cmp/tst + one itt/ite! */
        uint32_t ninst = blk->insts.len;
        for (uint32_t j = 0u; j + 2u < ninst; ++j) {
            const MInst *s1 = &blk->insts.data[j];
            if (s1->op != MI_T2_CMP_SELECT || s1->op_count != 5u) continue;
            if (j + 1u < ninst && t2_mir_csel_same_cmp(s1, &blk->insts.data[j + 1u])) continue;
            if (t2_mir_csel_has_fixed_reg(mf, s1)) continue;
            MVReg dst1 = s1->ops[0].u.vreg;
            if (dst1 == s1->ops[1].u.vreg) continue;
            if (s1->ops[2].kind == MOP_VREG && dst1 == s1->ops[2].u.vreg) continue;

            uint32_t lim = (j + 6u < ninst) ? (j + 6u) : ninst;
            for (uint32_t k = j + 2u; k < lim; ++k) {
                const MInst *s2 = &blk->insts.data[k];
                if (s2->op == MI_T2_CMP_SELECT) {
                    if (!t2_mir_csel_same_cmp(s1, s2)) break;
                    if (t2_mir_csel_has_fixed_reg(mf, s2)) break;

                    /* Option 1: sink s1 down to k - 1 (right before s2). */
                    bool can_sink = true;
                    for (uint32_t m = j + 1u; m < k; ++m) {
                        const MInst *mid = &blk->insts.data[m];
                        if (t2_mir_inst_blocks_csel_move(mf, mid) ||
                            t2_mir_inst_conflicts_with_csel(mf, mid, s1)) {
                            can_sink = false;
                            break;
                        }
                    }
                    if (can_sink) {
                        MInst saved = blk->insts.data[j];
                        for (uint32_t m = j; m + 1u < k; ++m) {
                            blk->insts.data[m] = blk->insts.data[m + 1u];
                        }
                        blk->insts.data[k - 1u] = saved;
                        break;
                    }

                    /* Option 2: hoist s2 up to j + 1 (right after s1). */
                    bool can_hoist = (t2_mir_inst_uses_vreg_count(mf, s2, dst1) == 0u &&
                                      s2->ops[0].u.vreg != dst1);
                    for (uint32_t m = j + 1u; can_hoist && m < k; ++m) {
                        const MInst *mid = &blk->insts.data[m];
                        if (t2_mir_inst_blocks_csel_move(mf, mid) ||
                            t2_mir_inst_conflicts_with_csel(mf, mid, s2)) {
                            can_hoist = false;
                            break;
                        }
                    }
                    if (can_hoist) {
                        MInst saved = blk->insts.data[k];
                        for (uint32_t m = k; m > j + 1u; --m) {
                            blk->insts.data[m] = blk->insts.data[m - 1u];
                        }
                        blk->insts.data[j + 1u] = saved;
                    }
                    break;
                }
                if (t2_mir_inst_blocks_csel_move(mf, s2)) break;
            }
        }
    }

    free(def_cnt);
    free(use_cnt);
}

/* ---------- Tight-Budget Pre-RA MIR LICM (Thumb-2 & Thumb-1) ---------- */

typedef enum {
    T2_PDEF_IMM = 0,
    T2_PDEF_SYM,
    T2_PDEF_FRAME_ADDR,
    T2_PDEF_FP_IMM
} T2PureDefKind;

typedef struct {
    T2PureDefKind kind;
    MVReg         dst;
    uint8_t       width;
    uint32_t      imm32;
    uint64_t      fp_bits;
    const char   *sym_name;
    int64_t       sym_off;
    bool          sym_is_func;
    bool          sym_use_got;
    uint32_t      slot_id;
    int64_t       slot_off;
    uint32_t      cost;
} T2PureDef;

static bool t2_vfp_imm_encodable(uint64_t bits, bool is64) {
    if (!is64) {
        uint32_t b32 = (uint32_t)(bits & 0xFFFFFFFFu);
        uint32_t exp = (b32 >> 23u) & 0xFFu;
        return (b32 & 0x7FFFFu) == 0u && exp >= 124u && exp <= 131u;
    }
    uint32_t exp = (uint32_t)((bits >> 52u) & 0x7FFu);
    return (bits & UINT64_C(0xFFFFFFFFFFFF)) == 0u && exp >= 1020u && exp <= 1027u;
}

static bool t2_licm_match_pure_def(const MFunc *mf, const MInst *ins,
                                   const uint32_t *def_cnt, const uint32_t *use_cnt,
                                   bool is_t1, bool allow_fp, T2PureDef *out) {
    if (ins->is_call || ins->is_volatile || ins->op_count < 2u) return false;
    if (ins->ops[0].kind != MOP_VREG || !ins->ops[0].is_def || ins->ops[0].is_use) return false;
    MVReg dst = ins->ops[0].u.vreg;
    if (dst >= mf->vregs.len || def_cnt[dst] != 1u ||
        mf->vregs.data[dst].fixed_preg != MREG_NONE) {
        return false;
    }
    if (use_cnt && use_cnt[dst] == 0u) return false;

    memset(out, 0, sizeof(*out));
    out->dst = dst;

    if (ins->op == MI_T2_LI && ins->ops[1].kind == MOP_IMM &&
        mf->vregs.data[dst].rclass == MREG_CLASS_GP) {
        uint32_t val = (uint32_t)ins->ops[1].u.imm;
        if (is_t1) {
            if (val <= 255u) return false;
            out->cost = (val < 0xFFFFFF00u) ? 3u : 2u; /* [pc] litpool vs movs+mvns */
        } else {
            /* Thumb-2: hoist only immediates requiring movw+movt (2 insns). */
            if (val <= 0xFFFFu || t2_is_mod_imm(val) || t2_is_mod_imm(~val)) return false;
            out->cost = 2u;
        }
        out->kind  = T2_PDEF_IMM;
        out->imm32 = val;
        return true;
    }

    if (ins->op == MI_T2_SYM_ADDR && ins->ops[1].kind == MOP_SYM &&
        !ins->ops[1].u.sym.is_tls && mf->vregs.data[dst].rclass == MREG_CLASS_GP) {
        if (is_t1 && ins->ops[1].u.sym.use_got) return false;
        out->kind        = T2_PDEF_SYM;
        out->sym_name    = ins->ops[1].u.sym.name;
        out->sym_off     = ins->ops[1].u.sym.offset;
        out->sym_is_func = ins->ops[1].u.sym.is_func;
        out->sym_use_got = ins->ops[1].u.sym.use_got;
        out->cost        = is_t1 ? 3u : 2u;
        return true;
    }

    if (!is_t1 && ins->op == MI_FRAME_ADDR && ins->op_count >= 2u &&
        ins->ops[1].kind == MOP_SLOT && mf->vregs.data[dst].rclass == MREG_CLASS_GP) {
        out->kind     = T2_PDEF_FRAME_ADDR;
        out->slot_id  = ins->ops[1].u.slot_id;
        out->slot_off = (ins->op_count >= 3u && ins->ops[2].kind == MOP_IMM) ? ins->ops[2].u.imm : 0;
        out->cost     = 1u;
        return true;
    }

    if (!is_t1 && allow_fp && ins->op == MI_T2_LOAD_IMM_FP && ins->ops[1].kind == MOP_IMM &&
        mf->vregs.data[dst].rclass == MREG_CLASS_FP) {
        uint64_t bits = (uint64_t)ins->ops[1].u.imm;
        bool is64 = (ins->width == 8u);
        out->kind    = T2_PDEF_FP_IMM;
        out->width   = is64 ? 8u : 4u;
        out->fp_bits = bits;
        out->cost    = t2_vfp_imm_encodable(bits, is64) ? 1u : 3u;
        return true;
    }

    return false;
}

static bool t2_pure_def_eq(const T2PureDef *a, const T2PureDef *b) {
    if (a->kind != b->kind) return false;
    switch (a->kind) {
        case T2_PDEF_IMM:
            return a->imm32 == b->imm32;
        case T2_PDEF_SYM:
            return a->sym_off == b->sym_off &&
                   a->sym_is_func == b->sym_is_func &&
                   a->sym_use_got == b->sym_use_got &&
                   a->sym_name != NULL && b->sym_name != NULL &&
                   strcmp(a->sym_name, b->sym_name) == 0;
        case T2_PDEF_FRAME_ADDR:
            return a->slot_id == b->slot_id && a->slot_off == b->slot_off;
        case T2_PDEF_FP_IMM:
            return a->width == b->width && a->fp_bits == b->fp_bits;
    }
    return false;
}

static MVReg t2_resolve_repl(const MVReg *repl, uint32_t nv, MVReg v) {
    uint32_t steps = 0u;
    while (v < nv && repl[v] != MVREG_NONE && steps < 16u) {
        v = repl[v];
        steps++;
    }
    return v;
}

static void t2_apply_vreg_repl(MFunc *mf, const MVReg *repl, uint32_t nv) {
    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            MInst *ins = &blk->insts.data[j];
            if (ins->op == MI_NOP) continue;
            if (ins->op == MI_PCOPY && ins->aux_id < mf->pcopies.len) {
                MPCopyBundle *pc = &mf->pcopies.data[ins->aux_id];
                for (uint32_t k = 0u; k < pc->count; ++k) {
                    if (!pc->entries[k].src_is_imm && pc->entries[k].src < nv) {
                        pc->entries[k].src = t2_resolve_repl(repl, nv, pc->entries[k].src);
                    }
                }
                continue;
            }
            for (uint8_t k = 0u; k < ins->op_count; ++k) {
                if (ins->ops[k].kind == MOP_VREG && ins->ops[k].is_use &&
                    ins->ops[k].u.vreg < nv) {
                    ins->ops[k].u.vreg = t2_resolve_repl(repl, nv, ins->ops[k].u.vreg);
                }
            }
        }
    }
    for (uint32_t i = 0u; i < mf->dbg_vars.len; ++i) {
        if (mf->dbg_vars.data[i].kind == MVAR_LOC_VREG && mf->dbg_vars.data[i].vreg < nv) {
            mf->dbg_vars.data[i].vreg = t2_resolve_repl(repl, nv, mf->dbg_vars.data[i].vreg);
        }
    }
}

static void t2_block_insert_before(MBlock *blk, uint32_t idx, MInst ins) {
    uint32_t old_len = blk->insts.len;
    mblock_push(blk, ins);
    for (uint32_t j = old_len; j > idx; --j) {
        blk->insts.data[j] = blk->insts.data[j - 1u];
    }
    blk->insts.data[idx] = ins;
}

static uint32_t t2_preheader_insert_pos(const MBlock *blk) {
    uint32_t pos = blk->insts.len;
    while (pos > 0u) {
        const MInst *ins = &blk->insts.data[pos - 1u];
        if (ins->op == MI_NOP || ins->op == MI_PCOPY || ins->op == MI_T2_B) {
            pos--;
            continue;
        }
        break;
    }
    return pos;
}

static bool t2_doms(const uint32_t *idom, const uint32_t *rpo_num, uint32_t a, uint32_t b) {
    if (a == b) return true;
    uint32_t ra = rpo_num[a];
    while (b != a && rpo_num[b] > ra) {
        uint32_t p = idom[b];
        if (p == b || p == UINT32_MAX) return false;
        b = p;
    }
    return b == a;
}

static void t2_licm_pure_defs(MFunc *mf) {
    PirArch arch = mf->target->arch;
    if (arch != PIR_ARCH_THUMB2 && arch != PIR_ARCH_THUMB1) return;
    bool is_t1 = (arch == PIR_ARCH_THUMB1);
    uint32_t nb = mf->blocks.len;
    uint32_t nv = mf->vregs.len;
    if (nb < 2u || nv == 0u || nb > 8192u) return;
    if (mf->has_returns_twice_call ||
        (mf->pir_fn && (mf->pir_fn->attrs & PIR_FATTR_RETURNS_TWICE) != 0u)) {
        return;
    }

    /* 1. Compute RPO from entry block 0 and exact dominators (Cooper-Harvey-Kennedy). */
    uint32_t *rpo     = (uint32_t *)malloc((size_t)nb * sizeof(uint32_t));
    uint32_t *rpo_num = (uint32_t *)malloc((size_t)nb * sizeof(uint32_t));
    uint32_t *idom    = (uint32_t *)malloc((size_t)nb * sizeof(uint32_t));
    uint32_t *dfs_u   = (uint32_t *)malloc((size_t)nb * sizeof(uint32_t));
    uint32_t *dfs_ei  = (uint32_t *)malloc((size_t)nb * sizeof(uint32_t));
    uint8_t  *vis     = (uint8_t *)calloc((size_t)nb, sizeof(uint8_t));
    if (!rpo || !rpo_num || !idom || !dfs_u || !dfs_ei || !vis) abort();
    for (uint32_t b = 0u; b < nb; ++b) {
        rpo_num[b] = UINT32_MAX;
        idom[b]    = UINT32_MAX;
    }

    uint32_t po_len = 0u;
    uint32_t dtop   = 0u;
    vis[0]          = 1u;
    dfs_u[dtop]     = 0u;
    dfs_ei[dtop]    = 0u;
    dtop++;
    while (dtop > 0u) {
        uint32_t u  = dfs_u[dtop - 1u];
        uint32_t ei = dfs_ei[dtop - 1u];
        const MBlock *ub = &mf->blocks.data[u];
        if (ei < ub->succs.len) {
            dfs_ei[dtop - 1u] = ei + 1u;
            uint32_t s = ub->succs.data[ei];
            if (s < nb && !vis[s]) {
                vis[s]       = 1u;
                dfs_u[dtop]  = s;
                dfs_ei[dtop] = 0u;
                dtop++;
            }
        } else {
            dtop--;
            rpo[po_len++] = u;
        }
    }
    for (uint32_t i = 0u; i < po_len / 2u; ++i) {
        uint32_t tmp = rpo[i];
        rpo[i] = rpo[po_len - 1u - i];
        rpo[po_len - 1u - i] = tmp;
    }
    uint32_t rpo_len = po_len;
    for (uint32_t ri = 0u; ri < rpo_len; ++ri) {
        rpo_num[rpo[ri]] = ri;
    }
    free(dfs_u);
    free(dfs_ei);
    free(vis);

    if (rpo_len < 2u) {
        free(rpo);
        free(rpo_num);
        free(idom);
        return;
    }

    idom[0] = 0u;
    bool dom_changed = true;
    while (dom_changed) {
        dom_changed = false;
        for (uint32_t ri = 1u; ri < rpo_len; ++ri) {
            uint32_t b = rpo[ri];
            const MBlock *blk = &mf->blocks.data[b];
            uint32_t new_idom = UINT32_MAX;
            for (uint32_t pi = 0u; pi < blk->preds.len; ++pi) {
                uint32_t p = blk->preds.data[pi];
                if (p >= nb || idom[p] == UINT32_MAX) continue;
                if (new_idom == UINT32_MAX) {
                    new_idom = p;
                } else {
                    uint32_t f1 = p;
                    uint32_t f2 = new_idom;
                    while (f1 != f2) {
                        while (rpo_num[f1] > rpo_num[f2]) f1 = idom[f1];
                        while (rpo_num[f2] > rpo_num[f1]) f2 = idom[f2];
                    }
                    new_idom = f1;
                }
            }
            if (new_idom != UINT32_MAX && idom[b] != new_idom) {
                idom[b]     = new_idom;
                dom_changed = true;
            }
        }
    }

    /* 2. Precompute per-block flags, loop-header marks, and per-vreg def/use counts. */
    uint8_t  *blk_has_call = (uint8_t *)calloc((size_t)nb, sizeof(uint8_t));
    uint8_t  *blk_has_sw   = (uint8_t *)calloc((size_t)nb, sizeof(uint8_t));
    uint8_t  *blk_is_exit  = (uint8_t *)calloc((size_t)nb, sizeof(uint8_t));
    uint8_t  *blk_is_hdr   = (uint8_t *)calloc((size_t)nb, sizeof(uint8_t));
    uint32_t *def_cnt      = (uint32_t *)calloc((size_t)nv, sizeof(uint32_t));
    uint32_t *vreg_uses    = (uint32_t *)calloc((size_t)nv, sizeof(uint32_t));
    MVReg    *repl         = (MVReg *)malloc((size_t)nv * sizeof(MVReg));
    uint32_t *in_cur_loop  = (uint32_t *)calloc((size_t)nb, sizeof(uint32_t));
    uint32_t *loop_blks    = (uint32_t *)malloc((size_t)nb * sizeof(uint32_t));
    uint32_t *bfs_q        = (uint32_t *)malloc((size_t)nb * sizeof(uint32_t));
    uint32_t *vreg_kstamp  = (uint32_t *)calloc((size_t)nv, sizeof(uint32_t));
    uint32_t *vreg_kid     = (uint32_t *)calloc((size_t)nv, sizeof(uint32_t));
    if (!blk_has_call || !blk_has_sw || !blk_is_exit || !blk_is_hdr || !def_cnt ||
        !vreg_uses || !repl || !in_cur_loop || !loop_blks || !bfs_q ||
        !vreg_kstamp || !vreg_kid) abort();
    for (uint32_t v = 0u; v < nv; ++v) repl[v] = MVREG_NONE;
    t2_mir_count_defs_and_uses(mf, def_cnt, NULL, vreg_uses, false);

    bool has_f64_vreg = false;
    for (uint32_t v = 0u; v < nv; ++v) {
        if (mf->vregs.data[v].rclass == MREG_CLASS_FP && mf->vregs.data[v].byte_size > 4u) {
            has_f64_vreg = true;
            break;
        }
    }

    for (uint32_t b = 0u; b < nb; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const MInst *ins = &blk->insts.data[j];
            if (t2_mir_is_call_inst(mf, ins)) blk_has_call[b] = 1u;
            if (ins->op == MI_T2_SWITCH_TBL)  blk_has_sw[b]   = 1u;
            if (ins->op == MI_T2_RET || ins->op == MI_T2_TRAP) blk_is_exit[b] = 1u;
        }
        if (b > 0u && rpo_num[b] != UINT32_MAX) {
            for (uint32_t pi = 0u; pi < blk->preds.len; ++pi) {
                uint32_t p = blk->preds.data[pi];
                if (p < nb && rpo_num[p] != UINT32_MAX && t2_doms(idom, rpo_num, b, p)) {
                    blk_is_hdr[b] = 1u;
                    break;
                }
            }
        }
    }

    enum { T2_LICM_KEY_CAP = 48u, T2_LICM_OCC_CAP = 96u };
    typedef struct {
        T2PureDef rep;
        uint32_t  first_occ;
        uint32_t  hot_uses;
        bool      in_hdr;
        bool      stays_in_loop;
        bool      selected;
    } T2LicmKey;
    typedef struct {
        uint32_t blk;
        uint32_t idx;
        MVReg    dst;
        uint32_t key_idx;
    } T2LicmOcc;

    T2LicmKey keys[T2_LICM_KEY_CAP];
    T2LicmOcc occs[T2_LICM_OCC_CAP];
    uint32_t stamp  = 0u;
    uint32_t kstamp = 0u;
    bool any_repl   = false;
    bool any_mod    = false;

    /* 3. Process innermost natural loops (reverse RPO order of headers H > 0). */
    for (uint32_t ri = rpo_len; ri-- > 1u; ) {
        uint32_t H = rpo[ri];
        if (H == 0u || H >= nb || !blk_is_hdr[H]) continue;
        const MBlock *hblk = &mf->blocks.data[H];

        stamp++;
        uint32_t loop_len = 0u;
        in_cur_loop[H]        = stamp;
        loop_blks[loop_len++] = H;

        uint32_t qh = 0u, qt = 0u;
        for (uint32_t pi = 0u; pi < hblk->preds.len; ++pi) {
            uint32_t p = hblk->preds.data[pi];
            if (p < nb && rpo_num[p] != UINT32_MAX && t2_doms(idom, rpo_num, H, p)) {
                if (in_cur_loop[p] != stamp) {
                    in_cur_loop[p]        = stamp;
                    loop_blks[loop_len++] = p;
                    bfs_q[qt++]           = p;
                }
            }
        }
        while (qh < qt) {
            uint32_t cur = bfs_q[qh++];
            const MBlock *cb = &mf->blocks.data[cur];
            for (uint32_t pi = 0u; pi < cb->preds.len; ++pi) {
                uint32_t q = cb->preds.data[pi];
                if (q < nb && rpo_num[q] != UINT32_MAX && in_cur_loop[q] != stamp) {
                    in_cur_loop[q]        = stamp;
                    loop_blks[loop_len++] = q;
                    bfs_q[qt++]           = q;
                }
            }
        }

        if (loop_len > 512u || in_cur_loop[0] == stamp) continue;

        /* Restrict to innermost loops (no nested loop header inside loop_blks). */
        bool is_innermost = true;
        for (uint32_t li = 1u; li < loop_len; ++li) {
            if (blk_is_hdr[loop_blks[li]]) {
                is_innermost = false;
                break;
            }
        }
        if (!is_innermost) continue;

        /* Verify single-entry natural loop and unique strictly dominating preheader
         * ending in an unconditional jump or fallthrough to H. */
        uint32_t prehdr = MBLOCK_NONE;
        bool loop_ok    = true;
        for (uint32_t pi = 0u; pi < hblk->preds.len; ++pi) {
            uint32_t p = hblk->preds.data[pi];
            if (p >= nb || rpo_num[p] == UINT32_MAX) continue;
            if (in_cur_loop[p] == stamp) {
                if (!t2_doms(idom, rpo_num, H, p)) {
                    loop_ok = false;
                    break;
                }
            } else {
                if (prehdr == MBLOCK_NONE) {
                    prehdr = p;
                } else if (prehdr != p) {
                    loop_ok = false;
                    break;
                }
            }
        }
        if (!loop_ok || prehdr == MBLOCK_NONE || prehdr == H || blk_has_sw[prehdr] ||
            !t2_doms(idom, rpo_num, prehdr, H)) {
            continue;
        }
        const MBlock *pblk = &mf->blocks.data[prehdr];
        if (pblk->succs.len != 1u || pblk->succs.data[0] != H) continue;
        MOpcode pre_last = MI_NOP;
        for (uint32_t pj = pblk->insts.len; pj-- > 0u; ) {
            if (pblk->insts.data[pj].op != MI_NOP) {
                pre_last = pblk->insts.data[pj].op;
                break;
            }
        }
        if (t2_mir_is_cond_br_op(pre_last) || pre_last == MI_T2_RET ||
            pre_last == MI_T2_TRAP || pre_last == MI_T2_SWITCH_TBL) {
            continue;
        }
        for (uint32_t li = 1u; li < loop_len && loop_ok; ++li) {
            uint32_t u = loop_blks[li];
            const MBlock *ub = &mf->blocks.data[u];
            for (uint32_t pi = 0u; pi < ub->preds.len; ++pi) {
                uint32_t q = ub->preds.data[pi];
                if (q < nb && rpo_num[q] != UINT32_MAX && in_cur_loop[q] != stamp) {
                    loop_ok = false;
                    break;
                }
            }
        }
        if (!loop_ok) continue;

        bool has_any_call = false;
        for (uint32_t li = 0u; li < loop_len; ++li) {
            if (blk_has_call[loop_blks[li]]) {
                has_any_call = true;
                break;
            }
        }
        /* Thumb-1: ONLY hoist out of call-free innermost loops! */
        if (is_t1 && has_any_call) continue;

        bool allow_fp = (!is_t1 && !has_any_call && mf->target->caps.has_hw_fp);

        /* Collect pure-def candidates inside this loop. */
        uint32_t nkeys = 0u;
        uint32_t noccs = 0u;
        kstamp++;
        for (uint32_t li = 0u; li < loop_len && noccs < T2_LICM_OCC_CAP; ++li) {
            uint32_t u = loop_blks[li];
            const MBlock *ub = &mf->blocks.data[u];

            bool dom_be = (u == H);
            if (!dom_be) {
                for (uint32_t pi = 0u; pi < hblk->preds.len; ++pi) {
                    uint32_t p = hblk->preds.data[pi];
                    if (p < nb && in_cur_loop[p] == stamp &&
                        t2_doms(idom, rpo_num, u, p)) {
                        dom_be = true;
                        break;
                    }
                }
            }
            if ((is_t1 || has_any_call) && !dom_be) continue;

            bool stays_in = false;
            if (!blk_has_call[u] && !blk_is_exit[u]) {
                for (uint32_t si = 0u; si < ub->succs.len; ++si) {
                    uint32_t s = ub->succs.data[si];
                    if (s < nb && in_cur_loop[s] == stamp) {
                        stays_in = true;
                        break;
                    }
                }
            }

            for (uint32_t j = 0u; j < ub->insts.len && noccs < T2_LICM_OCC_CAP; ++j) {
                T2PureDef pd;
                if (!t2_licm_match_pure_def(mf, &ub->insts.data[j], def_cnt, vreg_uses,
                                            is_t1, allow_fp, &pd)) {
                    continue;
                }
                uint32_t ki = T2_LICM_KEY_CAP;
                for (uint32_t t = 0u; t < nkeys; ++t) {
                    if (t2_pure_def_eq(&keys[t].rep, &pd)) {
                        ki = t;
                        break;
                    }
                }
                if (ki == T2_LICM_KEY_CAP) {
                    if (nkeys >= T2_LICM_KEY_CAP) continue;
                    ki = nkeys++;
                    keys[ki].rep           = pd;
                    keys[ki].first_occ     = noccs;
                    keys[ki].hot_uses      = 0u;
                    keys[ki].in_hdr        = dom_be;
                    keys[ki].stays_in_loop = dom_be || stays_in;
                    keys[ki].selected      = false;
                } else {
                    if (dom_be) keys[ki].in_hdr = true;
                    if (dom_be || stays_in) keys[ki].stays_in_loop = true;
                }
                occs[noccs].blk     = u;
                occs[noccs].idx     = j;
                occs[noccs].dst     = pd.dst;
                occs[noccs].key_idx = ki;
                vreg_kstamp[pd.dst] = kstamp;
                vreg_kid[pd.dst]    = ki;
                noccs++;
            }
        }
        if (nkeys == 0u) continue;

        /* Count hot in-loop uses of matched keys. */
        for (uint32_t li = 0u; li < loop_len; ++li) {
            const MBlock *ub = &mf->blocks.data[loop_blks[li]];
            for (uint32_t j = 0u; j < ub->insts.len; ++j) {
                const MInst *ins = &ub->insts.data[j];
                if (ins->op == MI_NOP) continue;
                if (ins->op == MI_PCOPY && ins->aux_id < mf->pcopies.len) {
                    const MPCopyBundle *pc = &mf->pcopies.data[ins->aux_id];
                    for (uint32_t k = 0u; k < pc->count; ++k) {
                        if (!pc->entries[k].src_is_imm && pc->entries[k].src < nv) {
                            MVReg rv = t2_resolve_repl(repl, nv, pc->entries[k].src);
                            if (rv < nv && vreg_kstamp[rv] == kstamp) {
                                keys[vreg_kid[rv]].hot_uses++;
                            }
                        }
                    }
                    continue;
                }
                for (uint8_t k = 0u; k < ins->op_count; ++k) {
                    if (ins->ops[k].kind == MOP_VREG && ins->ops[k].is_use &&
                        ins->ops[k].u.vreg < nv) {
                        MVReg rv = t2_resolve_repl(repl, nv, ins->ops[k].u.vreg);
                        if (rv < nv && vreg_kstamp[rv] == kstamp) {
                            keys[vreg_kid[rv]].hot_uses++;
                        }
                    }
                }
            }
        }

        /* Estimate loop-live GP and FP pressure (header PHIs + non-local vregs used in loop). */
        uint32_t live_gp = 0u;
        uint32_t live_fp = 0u;
        {
            MVReg seen_gp[16];
            MVReg seen_fp[24];
            uint32_t n_gp = 0u, n_fp = 0u;
            const uint32_t max_gp = 16u, max_fp = 24u;
            for (uint32_t pi = 0u; pi < hblk->preds.len; ++pi) {
                uint32_t p = hblk->preds.data[pi];
                if (p >= nb || in_cur_loop[p] != stamp) continue;
                const MBlock *pb = &mf->blocks.data[p];
                for (uint32_t j = 0u; j < pb->insts.len; ++j) {
                    const MInst *ins = &pb->insts.data[j];
                    if (ins->op != MI_PCOPY || ins->aux_id >= mf->pcopies.len) continue;
                    const MPCopyBundle *pc = &mf->pcopies.data[ins->aux_id];
                    for (uint32_t k = 0u; k < pc->count; ++k) {
                        MVReg dv = pc->entries[k].dst;
                        if (dv >= nv) continue;
                        if (mf->vregs.data[dv].rclass == MREG_CLASS_GP && n_gp < max_gp) {
                            bool dup = false;
                            for (uint32_t s = 0u; s < n_gp; ++s) {
                                if (seen_gp[s] == dv) { dup = true; break; }
                            }
                            if (!dup) seen_gp[n_gp++] = dv;
                        } else if (mf->vregs.data[dv].rclass == MREG_CLASS_FP && n_fp < max_fp) {
                            bool dup = false;
                            for (uint32_t s = 0u; s < n_fp; ++s) {
                                if (seen_fp[s] == dv) { dup = true; break; }
                            }
                            if (!dup) seen_fp[n_fp++] = dv;
                        }
                    }
                }
            }
            for (uint32_t li = 0u; li < loop_len; ++li) {
                const MBlock *ub = &mf->blocks.data[loop_blks[li]];
                for (uint32_t j = 0u; j < ub->insts.len; ++j) {
                    const MInst *ins = &ub->insts.data[j];
                    if (ins->op == MI_NOP || ins->op == MI_PCOPY) continue;
                    for (uint8_t k = 0u; k < ins->op_count; ++k) {
                        if (ins->ops[k].kind != MOP_VREG || !ins->ops[k].is_use) continue;
                        MVReg rv = t2_resolve_repl(repl, nv, ins->ops[k].u.vreg);
                        if (rv >= nv || mf->vregs.data[rv].fixed_preg != MREG_NONE) continue;
                        if (vreg_kstamp[rv] == kstamp) continue;
                        bool is_gp = (mf->vregs.data[rv].rclass == MREG_CLASS_GP);
                        bool is_fp = (mf->vregs.data[rv].rclass == MREG_CLASS_FP);
                        if ((!is_gp || n_gp >= max_gp) && (!is_fp || n_fp >= max_fp)) continue;
                        bool def_local = false;
                        for (uint32_t jj = 0u; jj < j; ++jj) {
                            const MInst *di = &ub->insts.data[jj];
                            if (di->op != MI_NOP && di->op != MI_PCOPY && di->op_count > 0u &&
                                di->ops[0].kind == MOP_VREG && di->ops[0].is_def &&
                                di->ops[0].u.vreg == rv) {
                                def_local = true;
                                break;
                            }
                        }
                        if (def_local) continue;
                        if (is_gp) {
                            bool dup = false;
                            for (uint32_t s = 0u; s < n_gp; ++s) {
                                if (seen_gp[s] == rv) { dup = true; break; }
                            }
                            if (!dup) seen_gp[n_gp++] = rv;
                        } else if (is_fp) {
                            bool dup = false;
                            for (uint32_t s = 0u; s < n_fp; ++s) {
                                if (seen_fp[s] == rv) { dup = true; break; }
                            }
                            if (!dup) seen_fp[n_fp++] = rv;
                        }
                    }
                }
            }
            live_gp = n_gp;
            live_fp = n_fp;
        }

        /* Tight register-pressure budgets for Cortex-M0 (8 low GP) & Cortex-M4/M4F (12 GP, 32 S / 16 D). */
        uint32_t gp_budget    = 0u;
        uint32_t max_gp_hoist = 0u;
        uint32_t fp_budget    = 0u;
        uint32_t max_fp_hoist = 0u;
        if (is_t1) {
            if (live_gp <= 6u) {
                gp_budget    = (mf->has_alloca_dyn || mf->is_variadic) ? 6u : 7u;
                max_gp_hoist = 2u;
            }
        } else {
            gp_budget    = has_any_call ? 5u : 9u;
            max_gp_hoist = has_any_call ? 1u : 3u;
            if (allow_fp) {
                fp_budget    = has_f64_vreg ? 10u : 14u;
                max_fp_hoist = 4u;
            }
        }

        uint32_t avail_gp = (live_gp < gp_budget) ? (gp_budget - live_gp) : 0u;
        uint32_t gp_cap   = (avail_gp < max_gp_hoist) ? avail_gp : max_gp_hoist;
        uint32_t avail_fp = (live_fp < fp_budget) ? (fp_budget - live_fp) : 0u;
        uint32_t fp_cap   = (avail_fp < max_fp_hoist) ? avail_fp : max_fp_hoist;
        if (gp_cap == 0u && fp_cap == 0u) continue;

        uint32_t ins_pos   = t2_preheader_insert_pos(&mf->blocks.data[prehdr]);
        uint32_t picked_gp = 0u;
        uint32_t picked_fp = 0u;
        uint32_t total_cap = gp_cap + fp_cap;

        for (uint32_t pick = 0u; pick < total_cap; ++pick) {
            uint32_t best_k  = T2_LICM_KEY_CAP;
            uint64_t best_sc = 0u;
            for (uint32_t ki = 0u; ki < nkeys; ++ki) {
                if (keys[ki].selected || keys[ki].hot_uses == 0u) continue;
                bool is_fp_key = (keys[ki].rep.kind == T2_PDEF_FP_IMM);
                if (is_fp_key) {
                    if (picked_fp >= fp_cap) continue;
                    if (!keys[ki].in_hdr &&
                        (!keys[ki].stays_in_loop || live_fp + picked_fp + 2u > fp_budget)) {
                        continue;
                    }
                } else {
                    if (picked_gp >= gp_cap) continue;
                    if ((is_t1 || has_any_call) && !keys[ki].in_hdr) continue;
                    if (!keys[ki].in_hdr &&
                        (!keys[ki].stays_in_loop || live_gp + picked_gp + 2u > gp_budget)) {
                        continue;
                    }
                }
                uint64_t sc = (uint64_t)keys[ki].hot_uses * (uint64_t)keys[ki].rep.cost +
                              (keys[ki].in_hdr ? 4u : 0u);
                if (sc > best_sc) {
                    best_sc = sc;
                    best_k  = ki;
                }
            }
            if (best_k >= nkeys) break;
            keys[best_k].selected = true;
            bool is_fp_key = (keys[best_k].rep.kind == T2_PDEF_FP_IMM);
            if (is_fp_key) picked_fp++;
            else           picked_gp++;

            /* Deduplicate against an identical pure def already live in prehdr (after any call). */
            MVReg hoist_v = MVREG_NONE;
            {
                const MBlock *pb = &mf->blocks.data[prehdr];
                for (uint32_t pj = 0u; pj < ins_pos && pj < pb->insts.len; ++pj) {
                    if (t2_mir_is_call_inst(mf, &pb->insts.data[pj])) {
                        hoist_v = MVREG_NONE;
                        continue;
                    }
                    T2PureDef ppd;
                    if (t2_licm_match_pure_def(mf, &pb->insts.data[pj], def_cnt, NULL,
                                               is_t1, allow_fp, &ppd) &&
                        t2_pure_def_eq(&ppd, &keys[best_k].rep)) {
                        hoist_v = ppd.dst;
                    }
                }
            }

            if (hoist_v == MVREG_NONE) {
                const T2LicmOcc *o0 = &occs[keys[best_k].first_occ];
                MInst copy_ins = mf->blocks.data[o0->blk].insts.data[o0->idx];
                t2_block_insert_before(&mf->blocks.data[prehdr], ins_pos, copy_ins);
                ins_pos++;
                hoist_v = o0->dst;
            }

            for (uint32_t oi = 0u; oi < noccs; ++oi) {
                if (occs[oi].key_idx != best_k) continue;
                MBlock *ob = &mf->blocks.data[occs[oi].blk];
                ob->insts.data[occs[oi].idx].op       = MI_NOP;
                ob->insts.data[occs[oi].idx].op_count = 0u;
                if (occs[oi].dst != hoist_v) {
                    repl[occs[oi].dst]    = hoist_v;
                    def_cnt[occs[oi].dst] = 0u;
                    any_repl              = true;
                }
                any_mod = true;
            }
        }
    }

    if (any_repl) {
        t2_apply_vreg_repl(mf, repl, nv);
    }
    if (any_mod) {
        for (uint32_t b = 0u; b < nb; ++b) {
            t2_mir_compact_nops(&mf->blocks.data[b]);
        }
    }

    free(rpo);
    free(rpo_num);
    free(idom);
    free(blk_has_call);
    free(blk_has_sw);
    free(blk_is_exit);
    free(blk_is_hdr);
    free(def_cnt);
    free(vreg_uses);
    free(repl);
    free(in_cur_loop);
    free(loop_blks);
    free(bfs_q);
    free(vreg_kstamp);
    free(vreg_kid);
}

/* =========================================================================
 * Entry Function Driver
 * ========================================================================= */

static void thumb2_vreg_spec(PirType ty, MRegClass *out_rc, uint8_t *out_bytes) {
    if (pir_isel_is_fp_type(ty)) {
        *out_rc = MREG_CLASS_FP; *out_bytes = t2_val_width(ty);
    } else {
        *out_rc = MREG_CLASS_GP; *out_bytes = 4u;
    }
}

bool pir_thumb2_isel_func(const PirModule *mod, const PirFunction *fn, uint32_t fn_index,
                          const PirTargetSpec *target, MFunc *out_mf, PirDiag *diag) {
    mfunc_init(out_mf, fn, fn_index, target);
    out_mf->is_variadic = fn->is_variadic;

    T2ISelCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.mod            = mod;
    ctx.fn             = fn;
    ctx.target         = target;
    ctx.mf             = out_mf;
    ctx.diag           = diag;
    ctx.ok             = true;
    ctx.t1_const_mblk  = UINT32_MAX;

    PirIselFuncMaps maps;
    pir_isel_init_func_maps(out_mf, fn, thumb2_vreg_spec, true, PIR_ISEL_ALLOCA_BY_INST, 4u, &maps);
    ctx.val_vreg    = maps.val_vreg;
    ctx.alloca_slot = maps.alloca_slot;
    ctx.blk_map     = maps.blk_map;
    t2_analyze_fusion(&ctx);

    ctx.cur_mblk = ctx.blk_map[0];

    /* Emit entry parameter materialization. */
    uint32_t np = fn->param_count;
    if (np > 0u) {
        bool     *p_fp = (bool *)calloc(np, sizeof(bool));
        uint8_t  *p_w  = (uint8_t *)calloc(np, sizeof(uint8_t));
        uint32_t *p_al = (uint32_t *)calloc(np, sizeof(uint32_t));
        bool     *p_fs = (bool *)calloc(np, sizeof(bool));
        uint8_t  *p_gw = (uint8_t *)calloc(np, sizeof(uint8_t));
        T2ArgLoc *ploc = (T2ArgLoc *)calloc(np, sizeof(T2ArgLoc));
        if (!p_fp || !p_w || !p_al || !p_fs || !p_gw || !ploc) abort();

        for (uint32_t i = 0u; i < np; ++i) {
            const PirParamDecl *pd = &fn->params[i];
            p_fp[i] = pir_isel_is_fp_type(pd->type);
            p_w[i]  = t2_val_width(pd->type);
            p_al[i] = pd->abi_stack_align;
            p_fs[i] = pd->abi_force_stack;
            p_gw[i] = pd->abi_group_words;
        }
        uint32_t gp_used = 0u;
        uint64_t raw_stk = 0u;
        (void)t2_plan_args(np, fn->is_variadic, target->caps.has_hw_fp,
                           p_fp, p_w, p_al, p_fs, p_gw, ploc, &gp_used, &raw_stk);
        out_mf->va_fixed_gp          = gp_used;
        out_mf->va_fixed_stack_bytes = raw_stk;

        /* 1. Capture GP register params first (r0..r3). */
        MVReg gp_cap[4] = { MVREG_NONE, MVREG_NONE, MVREG_NONE, MVREG_NONE };
        for (uint32_t r = 0u; r < 4u; ++r) {
            bool needed = false;
            for (uint32_t i = 0u; i < np; ++i) {
                if (ploc[i].gp_reg == (int8_t)r || ploc[i].gp_reg_hi == (int8_t)r) { needed = true; break; }
            }
            if (needed) {
                gp_cap[r] = new_gp(&ctx);
                emit(&ctx, minst_make_2(MI_COPY, 4u, 0u, mop_vreg_def(gp_cap[r]), mop_preg_use(T2_GP(r))));
            }
        }

        /* 2. Capture VFP register params (d0..d7) simultaneously before unpacking! */
        MVReg d_cap[8];
        uint8_t d_cap_w[8];
        for (uint32_t d = 0u; d < 8u; ++d) { d_cap[d] = MVREG_NONE; d_cap_w[d] = 0u; }
        for (uint32_t i = 0u; i < np; ++i) {
            if (ploc[i].vfp_s < 0) continue;
            uint32_t s = (uint32_t)ploc[i].vfp_s;
            uint32_t d = s / 2u;
            uint8_t need_w = (p_w[i] == 8u || (s & 1u) != 0u) ? 8u : 4u;
            if (need_w > d_cap_w[d]) d_cap_w[d] = need_w;
        }
        for (uint32_t d = 0u; d < 8u; ++d) {
            if (d_cap_w[d] > 0u) {
                d_cap[d] = new_fp(&ctx, d_cap_w[d]);
                emit(&ctx, minst_make_2(MI_COPY, d_cap_w[d], 0u,
                    mop_vreg_def(d_cap[d]), mop_preg_use(T2_D(d))));
            }
        }

        /* 3. Distribute captured regs & load incoming stack params. */
        for (uint32_t i = 0u; i < np; ++i) {
            const PirParamDecl *pd = &fn->params[i];
            MVReg dst = ctx.val_vreg[pd->val_id];
            if (ploc[i].gp_reg >= 0) {
                if (p_fp[i] && p_w[i] == 8u && ploc[i].gp_reg_hi >= 0) {
                    MInst mv = minst_make_3(MI_T2_VMOV_G2D, 8u, 0u,
                        mop_vreg_def(dst), mop_vreg_use(gp_cap[ploc[i].gp_reg]), mop_vreg_use(gp_cap[ploc[i].gp_reg_hi]));
                    emit(&ctx, mv);
                } else if (p_fp[i] && p_w[i] == 4u) {
                    emit(&ctx, minst_make_2(MI_T2_VMOV_G2S, 4u, 0u,
                        mop_vreg_def(dst), mop_vreg_use(gp_cap[ploc[i].gp_reg])));
                } else {
                    emit_copy(&ctx, dst, gp_cap[ploc[i].gp_reg], 4u, 0u);
                }
            } else if (ploc[i].vfp_s >= 0) {
                uint32_t s = (uint32_t)ploc[i].vfp_s;
                uint32_t d = s / 2u;
                if (p_w[i] == 8u) {
                    emit_copy(&ctx, dst, d_cap[d], 8u, 0u);
                } else if (d_cap_w[d] == 4u && (s & 1u) == 0u) {
                    emit_copy(&ctx, dst, d_cap[d], 4u, 0u);
                } else {
                    MInst up = minst_make_2(MI_T2_UNPACK_S, 4u, 0u, mop_vreg_def(dst), mop_vreg_use(d_cap[d]));
                    up.aux_width = (uint8_t)(s & 1u);
                    emit(&ctx, up);
                }
            } else if (ploc[i].soff >= 0) {
                emit(&ctx, minst_make_2(MI_LOAD_INARG, ploc[i].byte_size, 0u,
                    mop_vreg_def(dst), mop_imm(ploc[i].soff)));
            }
        }

        free(p_fp); free(p_w); free(p_al); free(p_fs); free(p_gw); free(ploc);
    }

    for (uint32_t i = 0u; i < maps.blk_order_len && ctx.ok; ++i) {
        uint32_t b = maps.blk_order[i];
        ctx.cur_pir_blk = b;
        ctx.cur_mblk = ctx.blk_map[b];
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len && ctx.ok; ++j) {
            PirInstId iid = blk->insts.data[j];
            const PirInst *pi = &fn->insts.data[iid];
            uint32_t m0 = out_mf->blocks.data[ctx.cur_mblk].insts.len;
            isel_inst(&ctx, iid, pi);
            if ((pi->flags & PIR_FLAG_VOLATILE) != 0u ||
                pi->op == PIR_OP_ATOMIC_LOAD || pi->op == PIR_OP_ATOMIC_STORE) {
                MBlock *mb = &out_mf->blocks.data[ctx.cur_mblk];
                for (uint32_t k = m0; k < mb->insts.len; ++k) mb->insts.data[k].is_volatile = true;
            }
        }
    }

    if (ctx.ok) {
        t2_peephole_ubfx_and_csel(out_mf);
        t2_licm_pure_defs(out_mf);
    }

    free(ctx.val_def_inst);
    free(ctx.val_def_blk);
    free(ctx.val_uses);
    free(ctx.inst_fused);
    free(ctx.is_fusion_root);
    free(ctx.load_signed_ext);
    free(ctx.rot_or_amt);
    free(ctx.alu_sh_op);
    free(ctx.alu_sh_amt);
    free(ctx.alu_sh_side);
    free(ctx.i64_kind);
    free(ctx.i64_lo_inst);
    free(ctx.i64_h0_inst);
    free(ctx.val_zext_mask);
    pir_isel_free_func_maps(&maps);
    return ctx.ok;
}

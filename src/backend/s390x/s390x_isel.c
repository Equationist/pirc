/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * IBM s390x (SystemZ z13, 64-bit Big-Endian) Instruction Selection (LIR -> MIR).
 *
 * Reuses MI_T2_* opcodes with 64-bit semantics (width = 1, 2, 4, 8).
 * Follows the SystemZ ELF 64-bit ABI:
 *   - Independent GP arg regs: %r2, %r3, %r4, %r5, %r6 (5 regs).
 *   - Independent FP arg regs: %f0, %f2, %f4, %f6 (4 regs).
 *   - Overflow stack args at 160(%r15) in 8-byte slots; narrow ints right-justified
 *     at slot + (8 - width), floats at slot + (aw == 4 ? 4 : 0) (or slot + 4 for f32).
 *   - Returns: GP scalar in %r2, FP scalar in %f0. All non-empty struct returns use
 *     hidden sret pointer in %r2 (handled by cabi.c; no MULTI_REG returns).
 *   - Variadic functions: save %r2..%r6 & %f0,%f2,%f4,%f6 into caller's 160B save area;
 *     va_list is 32 bytes ({ __gpr, __fpr, __overflow_arg_area, __reg_save_area }).
 */

#include "backend/backend.h"
#include "backend/isel_common.h"
#include "backend/s390x/s390x_common.h"
#include "analysis/cfg.h"

#include <stdlib.h>
#include <string.h>

typedef struct {
    const PirModule     *mod;
    const PirFunction   *fn;
    const PirTargetSpec *target;
    MFunc               *mf;
    PirDiag             *diag;
    PirIselIntAnalysis   ia;
    MVReg               *val_vreg;
    uint32_t            *alloca_slot;
    uint32_t            *blk_map;
    const PirInst      **val_def;
    uint32_t            *val_def_blk;
    uint32_t            *use_count;
    bool                *skip_inst;
    PirInstId           *div_for_rem;
    uint8_t             *rot_or_amt;
    PirValueId          *rot_or_val;
    uint32_t             cur_pblk;
    uint32_t             cur_mblk;
    bool                 ok;
} S390xISelCtx;

static inline PirValueId s390_canon(const S390xISelCtx *c, PirValueId v) {
    return (c->ia.val_alias && v < c->ia.nv) ? c->ia.val_alias[v] : v;
}

static inline uint8_t s390_vprop(const S390xISelCtx *c, PirValueId v) {
    if (!c->ia.props || v >= c->ia.nv) return 0u;
    return c->ia.props[s390_canon(c, v)];
}

static bool s390_ops_equal(const S390xISelCtx *c, const PirOperand *a, const PirOperand *b) {
    if (a->kind != b->kind) return false;
    if (a->kind == PIR_OPER_VAL) {
        return s390_canon(c, a->u.val) == s390_canon(c, b->u.val);
    }
    if (a->kind == PIR_OPER_IMM_INT) {
        return pir_isel_eval_imm_u64(a) == pir_isel_eval_imm_u64(b);
    }
    return false;
}

static bool s390_icmp_is_signed(const S390xISelCtx *c, PirOpcode op,
                                const PirOperand *op0, const PirOperand *op1, uint8_t cw) {
    if (op == PIR_OP_CMP_LT_S || op == PIR_OP_CMP_LE_S ||
        op == PIR_OP_CMP_GT_S || op == PIR_OP_CMP_GE_S) {
        return true;
    }
    if ((op == PIR_OP_CMP_EQ || op == PIR_OP_CMP_NE) && cw < 8u &&
        op0->kind == PIR_OPER_VAL &&
        !pir_vprop_has_zext(s390_vprop(c, op0->u.val), cw) &&
        pir_vprop_has_sext(s390_vprop(c, op0->u.val), cw) &&
        (op1->kind == PIR_OPER_IMM_INT ||
         (op1->kind == PIR_OPER_VAL && pir_vprop_has_sext(s390_vprop(c, op1->u.val), cw)))) {
        return true;
    }
    return false;
}

static uint64_t s390_ext_imm(uint64_t raw, uint8_t w, bool is_signed) {
    if (w == 1u) return is_signed ? (uint64_t)(int64_t)(int8_t)(uint8_t)raw   : (raw & 0xFFu);
    if (w == 2u) return is_signed ? (uint64_t)(int64_t)(int16_t)(uint16_t)raw : (raw & 0xFFFFu);
    if (w == 4u) return is_signed ? (uint64_t)(int64_t)(int32_t)(uint32_t)raw : (raw & (uint64_t)0xFFFFFFFFu);
    return raw;
}

static bool s390_is_icmp(PirOpcode op) {
    return op >= PIR_OP_CMP_EQ && op <= PIR_OP_CMP_GE_U;
}

static bool s390_is_fcmp(PirOpcode op) {
    return op >= PIR_OP_FCMP_OEQ && op <= PIR_OP_FCMP_UGE;
}

static bool s390_cmp_imm_fits(int64_t imm, MCond mc) {
    return s390_cond_is_unsigned(mc) ? ((uint64_t)imm <= 0xFFFFFFFFULL) : s390_fits_s32(imm);
}

static const MPReg S390_ARG_GP[5] = {
    S390_R2, S390_R3, S390_R4, S390_R5, S390_R6
};

static const MPReg S390_ARG_FP[4] = {
    S390_FP(0u), S390_FP(2u), S390_FP(4u), S390_FP(6u)
};

static const uint8_t S390_ARG_VEC[8] = {
    24u, 26u, 28u, 30u, 25u, 27u, 29u, 31u
};

static uint8_t s390_val_width(PirType t) {
    if (t.kind == PIR_TYPE_VECTOR) return (uint8_t)(pir_vec_bits(t.u.vec) / 8u);
    if (t.kind != PIR_TYPE_SCALAR) return 8u;
    switch (t.u.scalar) {
        case PIR_SCALAR_I8:   return 1u;
        case PIR_SCALAR_I16:  return 2u;
        case PIR_SCALAR_I32:  return 4u;
        case PIR_SCALAR_I64:  return 8u;
        case PIR_SCALAR_F32:  return 4u;
        case PIR_SCALAR_F64:  return 8u;
        case PIR_SCALAR_PTR:  return 8u;
        case PIR_SCALAR_VOID: return 0u;
        case PIR_SCALAR_I128:
        case PIR_SCALAR_IPTR: case PIR_SCALAR_F16: case PIR_SCALAR_VALIST: return 8u;
    }
    return 8u;
}

static void emit(S390xISelCtx *c, MInst ins) {
    mblock_push(&c->mf->blocks.data[c->cur_mblk], ins);
}

static MVReg new_gp(S390xISelCtx *c) {
    return mfunc_new_vreg(c->mf, MREG_CLASS_GP, 8u);
}

static MVReg new_fp(S390xISelCtx *c, uint8_t bytes) {
    return mfunc_new_vreg(c->mf, MREG_CLASS_FP, bytes == 8u ? 8u : 4u);
}

static void emit_li(S390xISelCtx *c, MVReg dst, uint64_t val, uint32_t loc) {
    emit(c, minst_make_2(MI_T2_LI, 8u, loc, mop_vreg_def(dst), mop_imm((int64_t)val)));
}

static void emit_copy(S390xISelCtx *c, MVReg dst, MVReg src, uint8_t w, uint32_t loc) {
    emit(c, minst_make_2(MI_COPY, w, loc, mop_vreg_def(dst), mop_vreg_use(src)));
}

static void emit_copy_v2p(S390xISelCtx *c, MPReg dst, MVReg src, uint8_t w, uint32_t loc) {
    emit(c, minst_make_2(MI_COPY, w, loc, mop_preg_def(dst), mop_vreg_use(src)));
}

static void emit_copy_p2v(S390xISelCtx *c, MVReg dst, MPReg src, uint8_t w, uint32_t loc) {
    emit(c, minst_make_2(MI_COPY, w, loc, mop_vreg_def(dst), mop_preg_use(src)));
}

static void emit_ext(S390xISelCtx *c, MVReg dst, MVReg src, uint8_t from_w, bool is_signed, uint32_t loc) {
    if (from_w >= 8u) {
        emit_copy(c, dst, src, 8u, loc);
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

static void emit_sym_addr(S390xISelCtx *c, MVReg dst, const char *name, int64_t offset, uint32_t loc) {
    bool is_func = false, is_tls = false;
    lookup_symbol_meta(c->mod, name, &is_func, &is_tls);
    emit(c, minst_make_2(MI_T2_SYM_ADDR, 8u, loc,
        mop_vreg_def(dst), mop_sym(name, is_func ? 0 : offset, is_func, is_tls, false)));
    if (is_func && offset != 0) {
        MVReg t = new_gp(c);
        emit_copy(c, t, dst, 8u, loc);
        emit(c, minst_make_3(MI_T2_ADDI, 8u, loc, mop_vreg_def(dst), mop_vreg_use(t), mop_imm(offset)));
    }
}

static void emit_load_imm_fp(S390xISelCtx *c, MVReg dst, uint64_t bits, uint8_t w, uint32_t loc) {
    emit(c, minst_make_2(MI_T2_LOAD_IMM_FP, w, loc, mop_vreg_def(dst), mop_imm((int64_t)bits)));
}

static MVReg mat_op(S390xISelCtx *c, const PirOperand *op, uint32_t loc) {
    switch (op->kind) {
        case PIR_OPER_VAL:
            return c->val_vreg[op->u.val];
        case PIR_OPER_IMM_INT: {
            MVReg r = new_gp(c);
            emit_li(c, r, pir_isel_eval_imm_u64(op), loc);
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
            if (op->type.kind == PIR_TYPE_VECTOR) {
                c->mf->has_vec = true;
                MVReg r = mfunc_new_vreg(c->mf, MREG_CLASS_FP, 16u);
                emit(c, minst_make_1(MI_VEC_ZERO, 16u, loc, mop_vreg_def(r)));
                return r;
            }
            PirOperand z = pir_isel_undef_to_zero_op(op);
            return mat_op(c, &z, loc);
        }
        case PIR_OPER_INVOKE_RET:
        case PIR_OPER_INVOKE_EXN:
            break;
    }
    return new_gp(c);
}

static MVReg mat_ext(S390xISelCtx *c, const PirOperand *op, uint8_t w, bool is_signed, uint32_t loc) {
    if (op->kind == PIR_OPER_IMM_INT) {
        MVReg r = new_gp(c);
        emit_li(c, r, s390_ext_imm(pir_isel_eval_imm_u64(op), w, is_signed), loc);
        return r;
    }
    MVReg v = mat_op(c, op, loc);
    if (w >= 8u) return v;
    if (op->kind == PIR_OPER_VAL) {
        uint8_t p = s390_vprop(c, op->u.val);
        if (is_signed ? pir_vprop_has_sext(p, w) : pir_vprop_has_zext(p, w)) {
            return v;
        }
    }
    MVReg r = new_gp(c);
    emit_ext(c, r, v, w, is_signed, loc);
    return r;
}

/* Evaluate PIR_OP_PTR_ADD immediate offset with sign-extension for narrow index types (ptr_add.i32). */
static int64_t s390_ptr_add_imm(const PirInst *pa) {
    uint64_t raw = pir_isel_eval_imm_u64(&pa->operands[1]);
    return (int64_t)s390_ext_imm(raw, s390_val_width(pa->ty), true);
}

/* Match GP indexed addressing `ptr_add(base, idx)` or `ptr_add(ptr_add(base, idx), simm20)`
 * for single-use same-block RX/RXY `disp(idx, base)` loads/stores (MI_T2_LD_IDX / MI_T2_ST_IDX). */
static bool s390_match_idx_addr(const S390xISelCtx *c, const PirOperand *op, uint32_t cur_blk,
                                PirOperand *out_base, PirOperand *out_idx, uint8_t *out_idx_w,
                                int64_t *out_disp, uint32_t *out_pdef_iid, uint32_t *out_p2_iid) {
    uint32_t nv = c->fn->values.len;
    if (!op || op->kind != PIR_OPER_VAL || op->u.val >= nv || !c->val_def) return false;
    PirValueId pv = s390_canon(c, op->u.val);
    const PirInst *pdef = c->val_def[pv];
    if (!pdef || pdef->op != PIR_OP_PTR_ADD || c->val_def_blk[pv] != cur_blk || c->use_count[pv] != 1u) {
        return false;
    }
    uint32_t pdef_iid = (uint32_t)(pdef - c->fn->insts.data);
    if (pdef->operands[1].kind == PIR_OPER_VAL) {
        if (out_base)     *out_base     = pdef->operands[0];
        if (out_idx)      *out_idx      = pdef->operands[1];
        if (out_idx_w)    *out_idx_w    = s390_val_width(pdef->ty);
        if (out_disp)     *out_disp     = 0;
        if (out_pdef_iid) *out_pdef_iid = pdef_iid;
        if (out_p2_iid)   *out_p2_iid   = PIR_INVALID_ID;
        return true;
    }
    if (pdef->operands[1].kind == PIR_OPER_IMM_INT &&
        pdef->operands[0].kind == PIR_OPER_VAL && pdef->operands[0].u.val < nv) {
        int64_t disp = s390_ptr_add_imm(pdef);
        if (s390_fits_s20(disp)) {
            PirValueId p2v = s390_canon(c, pdef->operands[0].u.val);
            const PirInst *p2 = c->val_def[p2v];
            if (p2 && p2->op == PIR_OP_PTR_ADD && p2->operands[1].kind == PIR_OPER_VAL &&
                c->val_def_blk[p2v] == cur_blk && c->use_count[p2v] == 1u) {
                if (out_base)     *out_base     = p2->operands[0];
                if (out_idx)      *out_idx      = p2->operands[1];
                if (out_idx_w)    *out_idx_w    = s390_val_width(p2->ty);
                if (out_disp)     *out_disp     = disp;
                if (out_pdef_iid) *out_pdef_iid = pdef_iid;
                if (out_p2_iid)   *out_p2_iid   = (uint32_t)(p2 - c->fn->insts.data);
                return true;
            }
        }
    }
    return false;
}

/* Resolve a pointer operand to (alloca_slot + off) or (base_reg + simm20). */
static bool s390_resolve_addr(S390xISelCtx *c, const PirOperand *op,
                              uint32_t *out_slot, MVReg *out_base, int64_t *out_off, uint32_t loc) {
    *out_slot = UINT32_MAX;
    *out_base = MVREG_NONE;
    *out_off  = 0;
    if (op->kind == PIR_OPER_VAL) {
        PirValueId v = s390_canon(c, op->u.val);
        if (c->alloca_slot && c->alloca_slot[v] != UINT32_MAX) {
            *out_slot = c->alloca_slot[v];
            return true;
        }
        PirIselConstPtrChain chain;
        pir_isel_trace_const_ptr_chain(c->fn, c->ia.val_alias, NULL, v,
                                       -524288, 524287, NULL, NULL, NULL, &chain);
        if (chain.steps > 0u) {
            if (c->alloca_slot && c->alloca_slot[chain.base_val] != UINT32_MAX) {
                *out_slot = c->alloca_slot[chain.base_val];
                *out_off  = chain.disp;
                return true;
            }
            const PirOperand *bop = &c->fn->insts.data[chain.chain_iids[chain.steps - 1u]].operands[0];
            *out_base = mat_op(c, bop, loc);
            *out_off  = chain.disp;
            return true;
        }
    }
    *out_base = mat_op(c, op, loc);
    return true;
}

static MVReg mat_op_cb(void *ctx, const PirOperand *op, uint32_t loc) {
    return mat_op((S390xISelCtx *)ctx, op, loc);
}

static void emit_branch_pcopy(S390xISelCtx *c, const PirBranchTarget *bt, uint32_t loc) {
    pir_isel_emit_branch_pcopy(c->mf, c->fn, c->cur_mblk, c->val_vreg, bt, loc, mat_op_cb, c);
}

static uint32_t resolve_edge_target(S390xISelCtx *c, const PirBranchTarget *bt, uint32_t loc) {
    return pir_isel_resolve_edge_target(c->mf, c->fn, c->blk_map, &c->cur_mblk,
                                        c->val_vreg, bt, MI_T2_B, loc, mat_op_cb, c);
}

static void emit_bin_rr(S390xISelCtx *c, MOpcode op, MVReg dst, MVReg a, MVReg b, uint32_t loc) {
    emit(c, minst_make_3(op, 8u, loc, mop_vreg_def(dst), mop_vreg_use(a), mop_vreg_use(b)));
}

static void isel_call(S390xISelCtx *c, const PirInst *inst, uint32_t loc) {
    c->mf->has_calls = true;
    PirCallSigInfo csig;
    pir_isel_collect_call_sig(c->mod, inst, &csig);
    bool is_ind                       = csig.is_ind;
    bool is_variadic                  = csig.is_variadic;
    const PirParamDecl *callee_params = csig.params;
    uint32_t callee_param_count       = csig.param_count;
    PirType ret_ty                    = csig.ret_type;

    MVReg ind_target = MVREG_NONE;
    if (is_ind) {
        ind_target = mat_op(c, &inst->operands[0], loc);
    }

    uint32_t nargs = (inst->operand_count > 1u) ? (inst->operand_count - 1u) : 0u;
    MVReg *arg_vregs = NULL;
    if (nargs > 0u) {
        arg_vregs = (MVReg *)malloc((size_t)nargs * sizeof(MVReg));
        if (!arg_vregs) abort();
        /* Pass 0: materialize & promote/extend all arguments BEFORE writing any arg preg. */
        uint32_t p0_gp = 0u;
        for (uint32_t i = 0u; i < nargs; ++i) {
            const PirOperand *op = &inst->operands[1u + i];
            const PirParamDecl *pd = (callee_params && i < callee_param_count) ? &callee_params[i] : NULL;
            bool is_va_anon = is_variadic && (i >= callee_param_count);
            bool is_vec = (op->type.kind == PIR_TYPE_VECTOR);
            bool fp = !is_vec && pir_isel_is_fp_type(op->type);
            uint8_t aw = s390_val_width(op->type);

            if (is_vec) c->mf->has_vec = true;
            MVReg v = mat_op(c, op, loc);
            if (is_vec) {
                arg_vregs[i] = v;
                continue;
            }
            if (!fp && aw < 8u) {
                /* SystemZ ELF ABI: narrow integer args (in regs and stack slots) are sign/zero-extended
                 * to 64 bits; default to zero-extension unless PIR_PATTR_SIGNEXT is present. */
                bool sext = pd && ((pd->attrs & PIR_PATTR_SIGNEXT) != 0u);
                if (sext || (pd && (pd->attrs & PIR_PATTR_ZEROEXT) != 0u) || p0_gp >= 5u || is_va_anon) {
                    bool already = (op->kind == PIR_OPER_VAL) &&
                        (sext ? pir_vprop_has_sext(s390_vprop(c, op->u.val), aw)
                              : pir_vprop_has_zext(s390_vprop(c, op->u.val), aw));
                    if (!already) {
                        MVReg ev = new_gp(c);
                        emit_ext(c, ev, v, aw, sext, loc);
                        v = ev;
                    }
                }
            }
            if (!fp) p0_gp++;
            arg_vregs[i] = v;
        }
    }

    /* Pass 1: stack overflow args (gp_idx >= 5, fp_idx >= 4, vec_idx >= 8, or variadic vec),
     * in 8-byte (or 16-byte for 128-bit vec) slots at 160(%r15) + off. */
    uint32_t gp_idx = 0u, fp_idx = 0u, vec_idx = 0u;
    uint64_t stack_off = 0u;
    for (uint32_t i = 0u; i < nargs; ++i) {
        const PirOperand *op = &inst->operands[1u + i];
        bool is_va_anon = is_variadic && (i >= callee_param_count);
        bool is_vec = (op->type.kind == PIR_TYPE_VECTOR);
        bool fp = !is_vec && pir_isel_is_fp_type(op->type);
        uint8_t aw = s390_val_width(op->type);
        if (is_vec) {
            /* SystemZ z13 Vector ABI: variadic vector args ALWAYS live in 8B-aligned overflow_arg_area. */
            if (is_va_anon || vec_idx >= 8u) {
                uint8_t vw = (aw > 8u) ? 16u : 8u;
                emit(c, minst_make_2(MI_STORE_OUTARG, vw, loc,
                    mop_vreg_use(arg_vregs[i]), mop_imm((int64_t)stack_off)));
                stack_off += vw;
            }
            if (!is_va_anon) vec_idx++;
        } else if (fp) {
            if (fp_idx >= 4u) {
                /* f32 on stack occupies low 4 bytes (offset +4) in 8-byte big-endian slot, f64 at +0. */
                uint64_t soff = stack_off + (aw == 4u ? 4u : 0u);
                emit(c, minst_make_2(MI_STORE_OUTARG, aw, loc,
                    mop_vreg_use(arg_vregs[i]), mop_imm((int64_t)soff)));
                stack_off += 8u;
            }
            fp_idx++;
        } else {
            if (gp_idx >= 5u) {
                /* Store full 64-bit extended value so big-endian low bytes sit at slot + (8 - width). */
                emit(c, minst_make_2(MI_STORE_OUTARG, 8u, loc,
                    mop_vreg_use(arg_vregs[i]), mop_imm((int64_t)stack_off)));
                stack_off += 8u;
            }
            gp_idx++;
        }
    }
    if (stack_off > c->mf->max_out_args_bytes) c->mf->max_out_args_bytes = stack_off;

    /* Pass 2: pure vreg -> physical arg register copies (%r2..%r6, %f0/%f2/%f4/%f6, %v24..%v31). */
    gp_idx = 0u; fp_idx = 0u; vec_idx = 0u;
    for (uint32_t i = 0u; i < nargs; ++i) {
        const PirOperand *op = &inst->operands[1u + i];
        bool is_va_anon = is_variadic && (i >= callee_param_count);
        bool is_vec = (op->type.kind == PIR_TYPE_VECTOR);
        bool fp = !is_vec && pir_isel_is_fp_type(op->type);
        uint8_t aw = s390_val_width(op->type);
        if (is_vec) {
            if (!is_va_anon && vec_idx < 8u) {
                MInst ac = minst_make_1(MI_VEC_ABI_COPY, 16u, loc, mop_vreg_use(arg_vregs[i]));
                ac.aux_id    = S390_ARG_VEC[vec_idx];
                ac.aux_width = 1u; /* vreg -> abi */
                emit(c, ac);
            }
            if (!is_va_anon) vec_idx++;
        } else if (fp) {
            if (fp_idx < 4u) {
                emit_copy_v2p(c, S390_ARG_FP[fp_idx], arg_vregs[i], aw, loc);
            }
            fp_idx++;
        } else {
            if (gp_idx < 5u) {
                emit_copy_v2p(c, S390_ARG_GP[gp_idx], arg_vregs[i], 8u, loc);
            }
            gp_idx++;
        }
    }

    if (is_ind) {
        MInst cl = minst_make_1(MI_T2_CALL_IND, 8u, loc, mop_vreg_use(ind_target));
        cl.is_call = true;
        emit(c, cl);
    } else {
        MInst cl = minst_make_1(MI_T2_CALL, 8u, loc,
            mop_sym(inst->operands[0].u.sym.name, 0, true, false, false));
        cl.is_call = true;
        emit(c, cl);
    }

    if (inst->results[0] != PIR_INVALID_ID) {
        MVReg dst = c->val_vreg[inst->results[0]];
        if (ret_ty.kind == PIR_TYPE_VECTOR) {
            c->mf->has_vec = true;
            MInst ac = minst_make_1(MI_VEC_ABI_COPY, 16u, loc, mop_vreg_def(dst));
            ac.aux_id    = 24u;
            ac.aux_width = 0u; /* abi -> vreg */
            emit(c, ac);
        } else if (pir_isel_is_fp_type(ret_ty)) {
            emit_copy_p2v(c, dst, S390_FP(0u), s390_val_width(ret_ty), loc);
        } else {
            emit_copy_p2v(c, dst, S390_R2, 8u, loc);
        }
    }

    free(arg_vregs);
}

typedef struct {
    MVReg aptr;
    MVReg sh;
    MVReg em;
    MVReg nmask;
} S390SubwordAtomicPrep;

static S390SubwordAtomicPrep isel_subword_atomic_prep(S390xISelCtx *c, MVReg ptr,
                                                      uint8_t w, uint32_t loc) {
    uint64_t elem_mask = (w == 1u) ? 0xFFu : 0xFFFFu;
    S390SubwordAtomicPrep p;

    MVReg m3 = new_gp(c);    emit_li(c, m3, ~UINT64_C(3), loc);
    p.aptr = new_gp(c);      emit_bin_rr(c, MI_T2_AND, p.aptr, ptr, m3, loc);
    MVReg k3 = new_gp(c);    emit_li(c, k3, 3u, loc);
    MVReg boff = new_gp(c);  emit_bin_rr(c, MI_T2_AND, boff, ptr, k3, loc);
    MVReg k4mw = new_gp(c);  emit_li(c, k4mw, (uint64_t)(4u - w), loc);
    MVReg rev = new_gp(c);   emit_bin_rr(c, MI_T2_SUB, rev, k4mw, boff, loc);
    MVReg k3sh = new_gp(c);  emit_li(c, k3sh, 3u, loc);
    p.sh = new_gp(c);        emit_bin_rr(c, MI_T2_SHL, p.sh, rev, k3sh, loc);
    p.em = new_gp(c);        emit_li(c, p.em, elem_mask, loc);
    MVReg smask = new_gp(c); emit_bin_rr(c, MI_T2_SHL, smask, p.em, p.sh, loc);
    MVReg m1 = new_gp(c);    emit_li(c, m1, UINT64_MAX, loc);
    p.nmask = new_gp(c);     emit_bin_rr(c, MI_T2_XOR, p.nmask, smask, m1, loc);
    return p;
}

/* Lower sub-word (1-byte / 2-byte) big-endian atomic RMW via 32-bit `cs` loop. */
static void isel_subword_atomic_rmw(S390xISelCtx *c, MVReg dst, MVReg ptr, MVReg val,
                                    uint8_t w, uint32_t rmw_op, uint32_t loc) {
    S390SubwordAtomicPrep p = isel_subword_atomic_prep(c, ptr, w, loc);

    uint32_t b_loop = mfunc_new_block(c->mf, NULL);
    uint32_t b_done = mfunc_new_block(c->mf, NULL);

    emit(c, minst_make_1(MI_T2_B, 8u, loc, mop_block(b_loop)));
    mfunc_add_edge(c->mf, c->cur_mblk, b_loop);

    c->cur_mblk = b_loop;
    MVReg cur = new_gp(c);
    MInst ld = minst_make_3(MI_T2_LD, 4u, loc, mop_vreg_def(cur), mop_vreg_use(p.aptr), mop_imm(0));
    ld.is_signed = false;
    emit(c, ld);

    MVReg shr_v = new_gp(c); emit_bin_rr(c, MI_T2_LSR, shr_v, cur, p.sh, loc);
    MVReg old_v = new_gp(c); emit_bin_rr(c, MI_T2_AND, old_v, shr_v, p.em, loc);

    MVReg nv = new_gp(c);
    if (rmw_op == 0u)      emit_bin_rr(c, MI_T2_ADD, nv, old_v, val, loc);
    else if (rmw_op == 1u) emit_bin_rr(c, MI_T2_SUB, nv, old_v, val, loc);
    else if (rmw_op == 2u) emit_bin_rr(c, MI_T2_AND, nv, old_v, val, loc);
    else if (rmw_op == 3u) emit_bin_rr(c, MI_T2_OR,  nv, old_v, val, loc);
    else if (rmw_op == 4u) emit_bin_rr(c, MI_T2_XOR, nv, old_v, val, loc);
    else                   emit_copy(c, nv, val, 8u, loc);

    MVReg nv_m = new_gp(c);  emit_bin_rr(c, MI_T2_AND, nv_m, nv, p.em, loc);
    MVReg nv_s = new_gp(c);  emit_bin_rr(c, MI_T2_SHL, nv_s, nv_m, p.sh, loc);
    MVReg clr = new_gp(c);   emit_bin_rr(c, MI_T2_AND, clr, cur, p.nmask, loc);
    MVReg des = new_gp(c);   emit_bin_rr(c, MI_T2_OR,  des, clr, nv_s, loc);

    MVReg got = new_gp(c);
    MVReg ok  = new_gp(c);
    MInst cas = minst_make(MI_T2_ATOMIC_CAS, 4u, loc);
    cas.op_count = 5u;
    cas.ops[0] = mop_vreg_def(got); cas.ops[1] = mop_vreg_def(ok);
    cas.ops[2] = mop_vreg_use(p.aptr); cas.ops[3] = mop_vreg_use(cur); cas.ops[4] = mop_vreg_use(des);
    emit(c, cas);

    emit_copy(c, dst, old_v, 8u, loc);

    emit(c, minst_make_2(MI_T2_BR_NZ, 8u, loc, mop_vreg_use(ok), mop_block(b_done)));
    emit(c, minst_make_1(MI_T2_B, 8u, loc, mop_block(b_loop)));
    mfunc_add_edge(c->mf, b_loop, b_done);
    mfunc_add_edge(c->mf, b_loop, b_loop);

    c->cur_mblk = b_done;
}

/* Lower sub-word (1-byte / 2-byte) big-endian atomic CAS via 32-bit `cs` loop. */
static void isel_subword_atomic_cas(S390xISelCtx *c, MVReg old_r, MVReg ok_r,
                                    MVReg ptr, MVReg exp, MVReg des_in, uint8_t w, uint32_t loc) {
    S390SubwordAtomicPrep p = isel_subword_atomic_prep(c, ptr, w, loc);
    MVReg exp_m = new_gp(c); emit_bin_rr(c, MI_T2_AND, exp_m, exp, p.em, loc);
    MVReg des_m = new_gp(c); emit_bin_rr(c, MI_T2_AND, des_m, des_in, p.em, loc);
    MVReg des_s = new_gp(c); emit_bin_rr(c, MI_T2_SHL, des_s, des_m, p.sh, loc);

    uint32_t b_loop = mfunc_new_block(c->mf, NULL);
    uint32_t b_try  = mfunc_new_block(c->mf, NULL);
    uint32_t b_fail = mfunc_new_block(c->mf, NULL);
    uint32_t b_done = mfunc_new_block(c->mf, NULL);

    emit(c, minst_make_1(MI_T2_B, 8u, loc, mop_block(b_loop)));
    mfunc_add_edge(c->mf, c->cur_mblk, b_loop);

    c->cur_mblk = b_loop;
    MVReg cur = new_gp(c);
    MInst ld = minst_make_3(MI_T2_LD, 4u, loc, mop_vreg_def(cur), mop_vreg_use(p.aptr), mop_imm(0));
    ld.is_signed = false;
    emit(c, ld);

    MVReg shr_v = new_gp(c); emit_bin_rr(c, MI_T2_LSR, shr_v, cur, p.sh, loc);
    MVReg old_v = new_gp(c); emit_bin_rr(c, MI_T2_AND, old_v, shr_v, p.em, loc);
    emit_copy(c, old_r, old_v, 8u, loc);

    emit(c, minst_make_4(MI_T2_BC, 8u, loc,
        mop_vreg_use(old_v), mop_vreg_use(exp_m), mop_cond(MCOND_NE), mop_block(b_fail)));
    emit(c, minst_make_1(MI_T2_B, 8u, loc, mop_block(b_try)));
    mfunc_add_edge(c->mf, b_loop, b_fail);
    mfunc_add_edge(c->mf, b_loop, b_try);

    c->cur_mblk = b_try;
    MVReg clr = new_gp(c); emit_bin_rr(c, MI_T2_AND, clr, cur, p.nmask, loc);
    MVReg des = new_gp(c); emit_bin_rr(c, MI_T2_OR,  des, clr, des_s, loc);
    MVReg got = new_gp(c);
    MVReg ok  = new_gp(c);
    MInst cas = minst_make(MI_T2_ATOMIC_CAS, 4u, loc);
    cas.op_count = 5u;
    cas.ops[0] = mop_vreg_def(got); cas.ops[1] = mop_vreg_def(ok);
    cas.ops[2] = mop_vreg_use(p.aptr); cas.ops[3] = mop_vreg_use(cur); cas.ops[4] = mop_vreg_use(des);
    emit(c, cas);
    emit_copy(c, ok_r, ok, 8u, loc);

    emit(c, minst_make_2(MI_T2_BR_NZ, 8u, loc, mop_vreg_use(ok), mop_block(b_done)));
    emit(c, minst_make_1(MI_T2_B, 8u, loc, mop_block(b_loop)));
    mfunc_add_edge(c->mf, b_try, b_done);
    mfunc_add_edge(c->mf, b_try, b_loop);

    c->cur_mblk = b_fail;
    emit_li(c, ok_r, 0u, loc);
    emit(c, minst_make_1(MI_T2_B, 8u, loc, mop_block(b_done)));
    mfunc_add_edge(c->mf, b_fail, b_done);

    c->cur_mblk = b_done;
}

static void emit_bc_trap(S390xISelCtx *c, MVReg a, MVReg b, MCond cond, uint32_t loc) {
    uint32_t b_trap = mfunc_new_block(c->mf, "trap");
    uint32_t b_ok   = mfunc_new_block(c->mf, "trap_ok");
    emit(c, minst_make_4(MI_T2_BC, 8u, loc,
        mop_vreg_use(a), mop_vreg_use(b), mop_cond(cond), mop_block(b_trap)));
    emit(c, minst_make_1(MI_T2_B, 8u, loc, mop_block(b_ok)));
    mfunc_add_edge(c->mf, c->cur_mblk, b_trap);
    mfunc_add_edge(c->mf, c->cur_mblk, b_ok);
    c->cur_mblk = b_trap;
    MInst tr = minst_make(MI_T2_TRAP, 8u, loc);
    emit(c, tr);
    c->cur_mblk = b_ok;
}

static void emit_bci_trap(S390xISelCtx *c, MVReg a, int64_t imm, MCond cond, uint32_t loc) {
    uint32_t b_trap = mfunc_new_block(c->mf, "trap");
    uint32_t b_ok   = mfunc_new_block(c->mf, "trap_ok");
    emit(c, minst_make_4(MI_T2_BCI, 8u, loc,
        mop_vreg_use(a), mop_imm(imm), mop_cond(cond), mop_block(b_trap)));
    emit(c, minst_make_1(MI_T2_B, 8u, loc, mop_block(b_ok)));
    mfunc_add_edge(c->mf, c->cur_mblk, b_trap);
    mfunc_add_edge(c->mf, c->cur_mblk, b_ok);
    c->cur_mblk = b_trap;
    MInst tr = minst_make(MI_T2_TRAP, 8u, loc);
    emit(c, tr);
    c->cur_mblk = b_ok;
}

static void emit_arith_trap(S390xISelCtx *c, PirOpcode op, MVReg dst,
                            const PirOperand *op0, const PirOperand *op1,
                            uint8_t w, bool is_signed, uint32_t loc) {
    MVReg a = mat_ext(c, op0, w, is_signed, loc);
    MVReg b = mat_ext(c, op1, w, is_signed, loc);

    if (w == 8u && op == PIR_OP_MUL) {
        MVReg hi = new_gp(c);
        MInst mw = minst_make(MI_T2_MUL, 8u, loc);
        mw.aux_id   = is_signed ? 2u : 1u; /* 1=umul128, 2=smul128 */
        mw.op_count = 4u;
        mw.ops[0]   = mop_vreg_def(dst);
        mw.ops[1]   = mop_vreg_def(hi);
        mw.ops[2]   = mop_vreg_use(a);
        mw.ops[3]   = mop_vreg_use(b);
        emit(c, mw);
        if (is_signed) {
            MVReg sgn = new_gp(c);
            emit(c, minst_make_3(MI_T2_ASRI, 8u, loc, mop_vreg_def(sgn), mop_vreg_use(dst), mop_imm(63)));
            emit_bc_trap(c, hi, sgn, MCOND_NE, loc);
        } else {
            emit_bci_trap(c, hi, 0, MCOND_NE, loc);
        }
        return;
    }

    MOpcode mop = (op == PIR_OP_ADD) ? MI_T2_ADD
                : (op == PIR_OP_SUB) ? MI_T2_SUB : MI_T2_MUL;
    emit_bin_rr(c, mop, dst, a, b, loc);

    if (w < 8u) {
        MVReg chk = new_gp(c);
        emit_ext(c, chk, dst, w, is_signed, loc);
        emit_bc_trap(c, dst, chk, MCOND_NE, loc);
        return;
    }
    if (!is_signed) {
        if (op == PIR_OP_ADD) emit_bc_trap(c, dst, a, MCOND_CC, loc);
        else                  emit_bc_trap(c, a, b, MCOND_CC, loc);
        return;
    }
    bool is_add = (op == PIR_OP_ADD);
    MVReg x1 = new_gp(c), x2 = new_gp(c), x3 = new_gp(c);
    emit_bin_rr(c, MI_T2_XOR, x1, is_add ? dst : a, is_add ? a : b, loc);
    emit_bin_rr(c, MI_T2_XOR, x2, is_add ? dst : a, is_add ? b : dst, loc);
    emit_bin_rr(c, MI_T2_AND, x3, x1, x2, loc);
    emit_bci_trap(c, x3, 0, MCOND_LT, loc);
}

static void emit_s390_load(S390xISelCtx *c, MVReg dst, const PirOperand *ptr_op,
                           uint8_t w, bool is_fp, bool is_signed, uint32_t loc) {
    if (!is_fp) {
        PirOperand b_op, x_op;
        uint8_t xw = 8u;
        int64_t disp = 0;
        if (s390_match_idx_addr(c, ptr_op, c->cur_pblk, &b_op, &x_op, &xw, &disp, NULL, NULL)) {
            MVReg br = mat_op(c, &b_op, loc);
            MVReg xr = (xw < 8u) ? mat_ext(c, &x_op, xw, true, loc) : mat_op(c, &x_op, loc);
            MInst ld = minst_make_4(MI_T2_LD_IDX, w, loc,
                mop_vreg_def(dst), mop_vreg_use(br), mop_vreg_use(xr), mop_imm(disp));
            ld.is_signed = is_signed;
            emit(c, ld);
            return;
        }
    }
    uint32_t slot = UINT32_MAX;
    MVReg base = MVREG_NONE;
    int64_t off = 0;
    s390_resolve_addr(c, ptr_op, &slot, &base, &off, loc);
    if (slot != UINT32_MAX) {
        MInst ld = (off != 0)
            ? minst_make_3(MI_LOAD_SLOT, w, loc, mop_vreg_def(dst), mop_slot(slot), mop_imm(off))
            : minst_make_2(MI_LOAD_SLOT, w, loc, mop_vreg_def(dst), mop_slot(slot));
        ld.is_signed = is_signed;
        emit(c, ld);
    } else if (is_fp) {
        emit(c, minst_make_3(MI_T2_VLD, w, loc, mop_vreg_def(dst), mop_vreg_use(base), mop_imm(off)));
    } else {
        MInst ld = minst_make_3(MI_T2_LD, w, loc, mop_vreg_def(dst), mop_vreg_use(base), mop_imm(off));
        ld.is_signed = is_signed;
        emit(c, ld);
    }
}

static void emit_sdiv_overflow_trap(S390xISelCtx *c, MVReg a, MVReg b,
                                    uint8_t w, uint32_t loc) {
    uint64_t min_u = (w == 1u) ? (uint64_t)(int64_t)INT8_MIN
                   : (w == 2u) ? (uint64_t)(int64_t)INT16_MIN
                   : (w == 4u) ? (uint64_t)(int64_t)INT32_MIN
                               : (uint64_t)INT64_MIN;
    MVReg cmin = new_gp(c), cm1 = new_gp(c);
    MVReg d1 = new_gp(c), d2 = new_gp(c), both = new_gp(c);
    emit_li(c, cmin, min_u, loc);
    emit_li(c, cm1, UINT64_MAX, loc);
    emit_bin_rr(c, MI_T2_XOR, d1, a, cmin, loc);
    emit_bin_rr(c, MI_T2_XOR, d2, b, cm1, loc);
    emit_bin_rr(c, MI_T2_OR, both, d1, d2, loc);
    emit_bci_trap(c, both, 0, MCOND_EQ, loc);
}

static void s390x_vec_scalar_div_rem(void *vctx, PirOpcode op, PirType el_ty, uint32_t flags,
                                     MVReg la, MVReg lb, MVReg dst, uint32_t loc) {
    S390xISelCtx *c = (S390xISelCtx *)vctx;
    bool is_s   = (op == PIR_OP_DIV_S || op == PIR_OP_REM_S);
    bool is_rem = (op == PIR_OP_REM_S || op == PIR_OP_REM_U);
    uint8_t ew  = s390_val_width(el_ty);
    MVReg a = la, b = lb;
    if (ew < 8u) {
        a = new_gp(c); emit_ext(c, a, la, ew, is_s, loc);
        b = new_gp(c); emit_ext(c, b, lb, ew, is_s, loc);
    }
    if (is_s && (flags & (PIR_FLAG_WRAP | PIR_FLAG_UNSAFE)) == 0u) {
        emit_sdiv_overflow_trap(c, a, b, ew, loc);
    }
    MInst dv = minst_make(MI_T2_DIV, 8u, loc);
    dv.is_signed = is_s;
    dv.aux_id    = is_rem ? 1u : 0u;
    dv.op_count  = 3u;
    dv.ops[0] = mop_vreg_def(dst); dv.ops[1] = mop_vreg_use(a); dv.ops[2] = mop_vreg_use(b);
    emit(c, dv);
}

static void s390x_vec_scalar_fptoi(void *vctx, bool is_signed, PirType src_ty, PirType dst_ty,
                                   uint32_t flags, MVReg src, MVReg dst, uint32_t loc) {
    S390xISelCtx *c = (S390xISelCtx *)vctx;
    MInst m = minst_make_2(MI_T2_FCVT_F2I, s390_val_width(dst_ty), loc,
                           mop_vreg_def(dst), mop_vreg_use(src));
    m.is_signed = is_signed;
    m.aux_width = s390_val_width(src_ty);
    m.aux_id    = (uint32_t)pir_isel_fptoi_mode(flags);
    emit(c, m);
}

static void s390x_vec_scalar_itofp(void *vctx, bool is_signed, PirType src_ty, PirType dst_ty,
                                   MVReg src, MVReg dst, uint32_t loc) {
    S390xISelCtx *c = (S390xISelCtx *)vctx;
    uint8_t sw = s390_val_width(src_ty);
    MVReg a = src;
    if (sw < 8u) {
        a = new_gp(c);
        emit_ext(c, a, src, sw, is_signed, loc);
    }
    MInst m = minst_make_2(MI_T2_FCVT_I2F, s390_val_width(dst_ty), loc,
                           mop_vreg_def(dst), mop_vreg_use(a));
    m.is_signed = is_signed;
    m.aux_width = 8u;
    emit(c, m);
}

static void isel_inst(S390xISelCtx *c, PirInstId iid, const PirInst *inst) {
    uint32_t loc = inst->loc_idx;
    uint8_t  w   = s390_val_width(inst->ty);

    if (inst->op != PIR_OP_LOAD && inst->op != PIR_OP_STORE &&
        inst->op != PIR_OP_CALL && inst->op != PIR_OP_CALL_INDIRECT &&
        inst->op != PIR_OP_RET) {
        MVReg dst0 = (inst->results[0] != PIR_INVALID_ID) ? c->val_vreg[inst->results[0]] : MVREG_NONE;
        PirVecIselHooks vh = {
            c->mf, c->fn, &c->cur_mblk, c, mat_op_cb,
            s390x_vec_scalar_div_rem, s390x_vec_scalar_fptoi, s390x_vec_scalar_itofp
        };
        if (pir_isel_emit_vec_inst(&vh, inst, dst0, loc)) {
            return;
        }
    }

    switch ((int)inst->op) {
        case PIR_OP_CONST:
        case PIR_OP_COPY:
        case PIR_OP_ADDR: {
            MVReg dst = c->val_vreg[inst->results[0]];
            const PirOperand *op = &inst->operands[0];
            if (op->kind == PIR_OPER_IMM_INT) {
                emit_li(c, dst, pir_isel_eval_imm_u64(op), loc);
            } else if (op->kind == PIR_OPER_IMM_FLOAT) {
                emit_load_imm_fp(c, dst, op->u.imm_float.bits, w, loc);
            } else if (op->kind == PIR_OPER_SYM) {
                emit_sym_addr(c, dst, op->u.sym.name, op->u.sym.offset, loc);
            } else {
                MVReg src = mat_op(c, op, loc);
                emit_copy(c, dst, src, pir_isel_is_fp_type(inst->ty) ? w : 8u, loc);
            }
            break;
        }

        case PIR_OP_STACKSAVE: {
            MVReg dst = c->val_vreg[inst->results[0]];
            emit_copy_p2v(c, dst, S390_SP, 8u, loc);
            break;
        }

        case PIR_OP_STACKRESTORE: {
            c->mf->has_alloca_dyn = true;
            MVReg src = mat_op(c, &inst->operands[0], loc);
            emit_copy_v2p(c, S390_SP, src, 8u, loc);
            break;
        }

        case PIR_OP_ALLOCA_PTR: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint32_t sid = c->alloca_slot[inst->results[0]];
            emit(c, minst_make_3(MI_FRAME_ADDR, 8u, loc, mop_vreg_def(dst), mop_slot(sid), mop_imm(0)));
            break;
        }

        case PIR_OP_ALLOCA_DYN: {
            c->mf->has_alloca_dyn = true;
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t szw = s390_val_width(inst->operands[0].type);
            MVReg sz  = (szw < 8u) ? mat_ext(c, &inst->operands[0], szw, false, loc)
                                   : mat_op(c, &inst->operands[0], loc);
            emit(c, minst_make_3(MI_T2_ADJ_SP, 8u, loc,
                mop_vreg_def(dst), mop_vreg_use(sz), mop_imm((int64_t)(inst->align > 16u ? inst->align : 16u))));
            break;
        }

        case PIR_OP_PTR_ADD: {
            MVReg dst = c->val_vreg[inst->results[0]];
            if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                int64_t imm = s390_ptr_add_imm(inst);
                if (inst->operands[0].kind == PIR_OPER_VAL && c->alloca_slot) {
                    PirValueId bv = s390_canon(c, inst->operands[0].u.val);
                    if (c->alloca_slot[bv] != UINT32_MAX) {
                        emit(c, minst_make_3(MI_FRAME_ADDR, 8u, loc,
                            mop_vreg_def(dst), mop_slot(c->alloca_slot[bv]), mop_imm(imm)));
                        break;
                    }
                }
                MVReg base = mat_op(c, &inst->operands[0], loc);
                emit(c, minst_make_3(MI_T2_ADDI, 8u, loc,
                    mop_vreg_def(dst), mop_vreg_use(base), mop_imm(imm)));
            } else {
                MVReg base = mat_op(c, &inst->operands[0], loc);
                uint8_t ow = s390_val_width(inst->ty);
                MVReg off = mat_ext(c, &inst->operands[1], ow, true, loc);
                emit_bin_rr(c, MI_T2_ADD, dst, base, off, loc);
            }
            break;
        }

        case PIR_OP_LOAD: {
            MVReg dst = c->val_vreg[inst->results[0]];
            if (inst->ty.kind == PIR_TYPE_VECTOR) {
                c->mf->has_vec = true;
                MVecArr arr = pir_isel_vec_to_arr(inst->ty.u.vec);
                uint8_t vw  = pir_isel_vec_arr_mem_bytes(arr);
                uint32_t slot = UINT32_MAX;
                MVReg base = MVREG_NONE;
                int64_t off = 0;
                s390_resolve_addr(c, &inst->operands[0], &slot, &base, &off, loc);
                if (slot != UINT32_MAX) {
                    MInst ld = (off != 0)
                        ? minst_make_3(MI_LOAD_SLOT, vw, loc, mop_vreg_def(dst), mop_slot(slot), mop_imm(off))
                        : minst_make_2(MI_LOAD_SLOT, vw, loc, mop_vreg_def(dst), mop_slot(slot));
                    ld.arr = arr;
                    emit(c, ld);
                } else {
                    MInst ld = minst_make_3(MI_VEC_LD, vw, loc, mop_vreg_def(dst), mop_vreg_use(base), mop_imm(off));
                    ld.arr = arr;
                    emit(c, ld);
                }
                break;
            }
            bool is_fp = pir_isel_is_fp_type(inst->ty);
            bool is_signed = (!is_fp && c->ia.load_signed_ext && iid < c->ia.ni &&
                              c->ia.load_signed_ext[iid] != 0u);
            emit_s390_load(c, dst, &inst->operands[0], w, is_fp, is_signed, loc);
            break;
        }

        case PIR_OP_STORE: {
            if (inst->operands[0].type.kind == PIR_TYPE_VECTOR) {
                c->mf->has_vec = true;
                MVecArr arr = pir_isel_vec_to_arr(inst->operands[0].type.u.vec);
                uint8_t vw  = pir_isel_vec_arr_mem_bytes(arr);
                MVReg val = mat_op(c, &inst->operands[0], loc);
                uint32_t slot = UINT32_MAX;
                MVReg base = MVREG_NONE;
                int64_t off = 0;
                s390_resolve_addr(c, &inst->operands[1], &slot, &base, &off, loc);
                if (slot != UINT32_MAX) {
                    MInst st = (off != 0)
                        ? minst_make_3(MI_STORE_SLOT, vw, loc, mop_vreg_use(val), mop_slot(slot), mop_imm(off))
                        : minst_make_2(MI_STORE_SLOT, vw, loc, mop_vreg_use(val), mop_slot(slot));
                    st.arr = arr;
                    emit(c, st);
                } else {
                    MInst st = minst_make_3(MI_VEC_ST, vw, loc, mop_vreg_use(val), mop_vreg_use(base), mop_imm(off));
                    st.arr = arr;
                    emit(c, st);
                }
                break;
            }
            uint8_t sw = s390_val_width(inst->operands[0].type);
            MVReg val = mat_op(c, &inst->operands[0], loc);
            bool is_fp = pir_isel_is_fp_type(inst->operands[0].type);
            if (!is_fp) {
                PirOperand b_op, x_op;
                uint8_t xw = 8u;
                int64_t disp = 0;
                if (s390_match_idx_addr(c, &inst->operands[1], c->cur_pblk, &b_op, &x_op, &xw, &disp, NULL, NULL)) {
                    MVReg br = mat_op(c, &b_op, loc);
                    MVReg xr = (xw < 8u) ? mat_ext(c, &x_op, xw, true, loc) : mat_op(c, &x_op, loc);
                    emit(c, minst_make_4(MI_T2_ST_IDX, sw, loc,
                        mop_vreg_use(val), mop_vreg_use(br), mop_vreg_use(xr), mop_imm(disp)));
                    break;
                }
            }
            uint32_t slot = UINT32_MAX;
            MVReg base = MVREG_NONE;
            int64_t off = 0;
            s390_resolve_addr(c, &inst->operands[1], &slot, &base, &off, loc);
            if (slot != UINT32_MAX) {
                MInst st = (off != 0)
                    ? minst_make_3(MI_STORE_SLOT, sw, loc, mop_vreg_use(val), mop_slot(slot), mop_imm(off))
                    : minst_make_2(MI_STORE_SLOT, sw, loc, mop_vreg_use(val), mop_slot(slot));
                emit(c, st);
            } else if (is_fp) {
                emit(c, minst_make_3(MI_T2_VST, sw, loc, mop_vreg_use(val), mop_vreg_use(base), mop_imm(off)));
            } else {
                emit(c, minst_make_3(MI_T2_ST, sw, loc, mop_vreg_use(val), mop_vreg_use(base), mop_imm(off)));
            }
            break;
        }

        case PIR_OP_ADD: case PIR_OP_SUB: case PIR_OP_MUL:
        case PIR_OP_AND: case PIR_OP_OR:  case PIR_OP_XOR: {
            MVReg dst = c->val_vreg[inst->results[0]];
            if (inst->op == PIR_OP_OR && c->rot_or_amt && c->rot_or_amt[iid] != 0u) {
                MVReg x = c->val_vreg[c->rot_or_val[iid]];
                MInst rot = minst_make_3(MI_T2_LSRI, w, loc,
                    mop_vreg_def(dst), mop_vreg_use(x), mop_imm((int64_t)c->rot_or_amt[iid]));
                rot.aux_id = 1u; /* rll (w=4) / rllg (w=8) */
                emit(c, rot);
                break;
            }
            if ((inst->op == PIR_OP_ADD || inst->op == PIR_OP_SUB || inst->op == PIR_OP_MUL) &&
                (inst->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) {
                emit_arith_trap(c, inst->op, dst, &inst->operands[0], &inst->operands[1],
                                w, (inst->flags & PIR_FLAG_TRAP_S) != 0u, loc);
                break;
            }
            if (inst->op == PIR_OP_SUB && inst->operands[0].kind == PIR_OPER_IMM_INT &&
                pir_isel_eval_imm_u64(&inst->operands[0]) == 0u) {
                MVReg b = mat_op(c, &inst->operands[1], loc);
                emit(c, minst_make_2(MI_T2_NEG, 8u, loc, mop_vreg_def(dst), mop_vreg_use(b)));
                break;
            }
            if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                uint64_t raw = pir_isel_eval_imm_u64(&inst->operands[1]);
                int64_t simm = (int64_t)s390_ext_imm(raw, w, true);
                uint64_t uimm = s390_ext_imm(raw, w, false);
                if (inst->op == PIR_OP_ADD && s390_fits_s32(simm)) {
                    MVReg a = mat_op(c, &inst->operands[0], loc);
                    emit(c, minst_make_3(MI_T2_ADDI, 8u, loc, mop_vreg_def(dst), mop_vreg_use(a), mop_imm(simm)));
                    break;
                }
                if (inst->op == PIR_OP_SUB && simm != INT64_MIN && s390_fits_s32(-simm)) {
                    MVReg a = mat_op(c, &inst->operands[0], loc);
                    emit(c, minst_make_3(MI_T2_ADDI, 8u, loc, mop_vreg_def(dst), mop_vreg_use(a), mop_imm(-simm)));
                    break;
                }
                if (inst->op == PIR_OP_MUL && s390_fits_s32(simm)) {
                    MVReg a = mat_op(c, &inst->operands[0], loc);
                    emit(c, minst_make_3(MI_T2_MUL, 8u, loc, mop_vreg_def(dst), mop_vreg_use(a), mop_imm(simm)));
                    break;
                }
                if (inst->op == PIR_OP_AND &&
                    (uimm <= 0xFFFFFFFFULL || (raw & ~UINT64_C(0xFFFFFFFF)) == ~UINT64_C(0xFFFFFFFF))) {
                    uint64_t mval = (w < 8u) ? uimm : raw;
                    MVReg a = mat_op(c, &inst->operands[0], loc);
                    emit(c, minst_make_3(MI_T2_ANDI, 8u, loc, mop_vreg_def(dst), mop_vreg_use(a), mop_imm((int64_t)mval)));
                    break;
                }
                if (inst->op == PIR_OP_OR && uimm <= 0xFFFFFFFFULL) {
                    MVReg a = mat_op(c, &inst->operands[0], loc);
                    emit(c, minst_make_3(MI_T2_ORI, 8u, loc, mop_vreg_def(dst), mop_vreg_use(a), mop_imm((int64_t)uimm)));
                    break;
                }
                if (inst->op == PIR_OP_XOR && uimm <= 0xFFFFFFFFULL) {
                    MVReg a = mat_op(c, &inst->operands[0], loc);
                    emit(c, minst_make_3(MI_T2_XORI, 8u, loc, mop_vreg_def(dst), mop_vreg_use(a), mop_imm((int64_t)uimm)));
                    break;
                }
            }
            MVReg a = mat_op(c, &inst->operands[0], loc);
            MVReg b = mat_op(c, &inst->operands[1], loc);
            MOpcode mop = (inst->op == PIR_OP_ADD) ? MI_T2_ADD
                        : (inst->op == PIR_OP_SUB) ? MI_T2_SUB
                        : (inst->op == PIR_OP_MUL) ? MI_T2_MUL
                        : (inst->op == PIR_OP_AND) ? MI_T2_AND
                        : (inst->op == PIR_OP_OR)  ? MI_T2_OR : MI_T2_XOR;
            emit_bin_rr(c, mop, dst, a, b, loc);
            break;
        }

        case PIR_OP_MUL_WIDE_U:
        case PIR_OP_MUL_WIDE_S: {
            bool is_s = (inst->op == PIR_OP_MUL_WIDE_S);
            MVReg lo  = c->val_vreg[inst->results[0]];
            MVReg hi  = c->val_vreg[inst->results[1]];
            MVReg a   = mat_ext(c, &inst->operands[0], w, is_s, loc);
            MVReg b   = mat_ext(c, &inst->operands[1], w, is_s, loc);
            if (w < 8u) {
                MVReg prod = new_gp(c);
                emit_bin_rr(c, MI_T2_MUL, prod, a, b, loc);
                emit_copy(c, lo, prod, 8u, loc);
                emit(c, minst_make_3(is_s ? MI_T2_ASRI : MI_T2_LSRI, 8u, loc,
                    mop_vreg_def(hi), mop_vreg_use(prod), mop_imm((int64_t)w * 8)));
            } else {
                MInst mw = minst_make(MI_T2_MUL, 8u, loc);
                mw.aux_id   = is_s ? 2u : 1u; /* 1=umul128, 2=smul128 */
                mw.op_count = 4u;
                mw.ops[0]   = mop_vreg_def(lo);
                mw.ops[1]   = mop_vreg_def(hi);
                mw.ops[2]   = mop_vreg_use(a);
                mw.ops[3]   = mop_vreg_use(b);
                emit(c, mw);
            }
            break;
        }

        case PIR_OP_SHL: case PIR_OP_SHR: case PIR_OP_SAR: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint32_t bits = (uint32_t)w * 8u;
            uint64_t mask = (uint64_t)(bits - 1u);
            if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                uint64_t raw = pir_isel_eval_imm_u64(&inst->operands[1]);
                if (w == 1u) raw &= 0xFFu;
                else if (w == 2u) raw &= 0xFFFFu;
                else if (w == 4u) raw &= 0xFFFFFFFFu;
                if ((inst->flags & PIR_FLAG_TRAP) != 0u && raw >= bits) {
                    MInst tr = minst_make(MI_T2_TRAP, 8u, loc);
                    emit(c, tr);
                    emit_li(c, dst, 0u, loc);
                    break;
                }
                uint64_t sh = raw & mask;
                if (inst->op == PIR_OP_SHR && w < 8u) {
                    /* risbgn performs narrow logical right shift + 64-bit zero-ext in 1 inst. */
                    MVReg a = mat_op(c, &inst->operands[0], loc);
                    emit(c, minst_make_3(MI_T2_LSRI, w, loc,
                        mop_vreg_def(dst), mop_vreg_use(a), mop_imm((int64_t)sh)));
                    break;
                }
                MVReg a = (inst->op == PIR_OP_SHR) ? mat_ext(c, &inst->operands[0], w, false, loc)
                        : (inst->op == PIR_OP_SAR) ? mat_ext(c, &inst->operands[0], w, true, loc)
                                                   : mat_op(c, &inst->operands[0], loc);
                MOpcode mop = (inst->op == PIR_OP_SHL) ? MI_T2_SHLI
                            : (inst->op == PIR_OP_SHR) ? MI_T2_LSRI : MI_T2_ASRI;
                emit(c, minst_make_3(mop, 8u, loc, mop_vreg_def(dst), mop_vreg_use(a), mop_imm((int64_t)sh)));
                break;
            }
            MVReg a = (inst->op == PIR_OP_SHR) ? mat_ext(c, &inst->operands[0], w, false, loc)
                    : (inst->op == PIR_OP_SAR) ? mat_ext(c, &inst->operands[0], w, true, loc)
                                               : mat_op(c, &inst->operands[0], loc);
            MVReg b = ((inst->flags & PIR_FLAG_TRAP) != 0u)
                    ? mat_ext(c, &inst->operands[1], w, false, loc)
                    : mat_op(c, &inst->operands[1], loc);
            if ((inst->flags & PIR_FLAG_TRAP) != 0u) {
                emit_bci_trap(c, b, (int64_t)bits, MCOND_CS, loc);
            }
            MVReg cnt = b;
            if (w < 8u && (inst->flags & PIR_FLAG_UNSAFE) == 0u) {
                cnt = new_gp(c);
                emit(c, minst_make_3(MI_T2_ANDI, 8u, loc, mop_vreg_def(cnt), mop_vreg_use(b), mop_imm((int64_t)mask)));
            }
            MOpcode mop = (inst->op == PIR_OP_SHL) ? MI_T2_SHL
                        : (inst->op == PIR_OP_SHR) ? MI_T2_LSR : MI_T2_ASR;
            emit_bin_rr(c, mop, dst, a, cnt, loc);
            break;
        }

        case PIR_OP_ROTL: case PIR_OP_ROTR: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg a   = mat_op(c, &inst->operands[0], loc);
            uint32_t bits = (uint32_t)w * 8u;
            uint64_t mask = (uint64_t)(bits - 1u);
            if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                uint64_t sh = pir_isel_eval_imm_u64(&inst->operands[1]) & mask;
                uint64_t rot_l = (inst->op == PIR_OP_ROTL) ? sh : ((bits - sh) & mask);
                MInst rot = minst_make_3(MI_T2_LSRI, w, loc,
                    mop_vreg_def(dst), mop_vreg_use(a), mop_imm((int64_t)rot_l));
                rot.aux_id = 1u; /* rll (w=4) / rllg (w=8) */
                emit(c, rot);
            } else {
                MVReg cnt = mat_op(c, &inst->operands[1], loc);
                if (inst->op == PIR_OP_ROTR) {
                    MVReg neg_cnt = new_gp(c);
                    emit(c, minst_make_2(MI_T2_NEG, 8u, loc, mop_vreg_def(neg_cnt), mop_vreg_use(cnt)));
                    cnt = neg_cnt;
                }
                MInst rot = minst_make_3(MI_T2_LSR, w, loc,
                    mop_vreg_def(dst), mop_vreg_use(a), mop_vreg_use(cnt));
                rot.aux_id = 1u; /* rll/rllg 0(cnt) */
                emit(c, rot);
            }
            break;
        }

        case PIR_OP_DIV_S: case PIR_OP_DIV_U:
        case PIR_OP_REM_S: case PIR_OP_REM_U: {
            bool is_s   = (inst->op == PIR_OP_DIV_S || inst->op == PIR_OP_REM_S);
            bool is_rem = (inst->op == PIR_OP_REM_S || inst->op == PIR_OP_REM_U);
            MVReg dst = c->val_vreg[inst->results[0]];
            if (is_rem && c->div_for_rem && c->div_for_rem[iid] != PIR_INVALID_ID) {
                const PirInst *di = &c->fn->insts.data[c->div_for_rem[iid]];
                MVReg q = c->val_vreg[di->results[0]];
                MVReg a = mat_ext(c, &inst->operands[0], w, is_s, loc);
                MVReg prod = new_gp(c);
                if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                    int64_t bimm = (int64_t)s390_ext_imm(pir_isel_eval_imm_u64(&inst->operands[1]), w, is_s);
                    if (s390_fits_s32(bimm)) {
                        emit(c, minst_make_3(MI_T2_MUL, 8u, loc,
                            mop_vreg_def(prod), mop_vreg_use(q), mop_imm(bimm)));
                    } else {
                        MVReg b = mat_ext(c, &inst->operands[1], w, is_s, loc);
                        emit_bin_rr(c, MI_T2_MUL, prod, q, b, loc);
                    }
                } else {
                    MVReg b = mat_ext(c, &inst->operands[1], w, is_s, loc);
                    emit_bin_rr(c, MI_T2_MUL, prod, q, b, loc);
                }
                emit_bin_rr(c, MI_T2_SUB, dst, a, prod, loc);
                break;
            }
            MVReg a = mat_ext(c, &inst->operands[0], w, is_s, loc);
            MVReg b = mat_ext(c, &inst->operands[1], w, is_s, loc);
            if (is_s && (inst->flags & (PIR_FLAG_WRAP | PIR_FLAG_UNSAFE)) == 0u) {
                emit_sdiv_overflow_trap(c, a, b, w, loc);
            }
            MInst dv = minst_make(MI_T2_DIV, 8u, loc);
            dv.is_signed = is_s;
            dv.aux_id    = is_rem ? 1u : 0u; /* dsgr/dlgr yields rem in %r0, quot in %r1 */
            dv.op_count  = 3u;
            dv.ops[0] = mop_vreg_def(dst); dv.ops[1] = mop_vreg_use(a); dv.ops[2] = mop_vreg_use(b);
            emit(c, dv);
            break;
        }

        case PIR_OP_TRUNC: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg a = mat_op(c, &inst->operands[0], loc);
            if (w == 1u || w == 2u) {
                uint32_t wmask = (w == 1u) ? 0xFFu : 0xFFFFu;
                PirValueId rv = s390_canon(c, inst->results[0]);
                if (c->ia.demanded && rv < c->ia.nv && (c->ia.demanded[rv] & ~wmask) == 0u) {
                    emit_copy(c, dst, a, 8u, loc);
                    break;
                }
            }
            if (inst->operands[0].kind == PIR_OPER_VAL &&
                pir_vprop_has_zext(s390_vprop(c, inst->operands[0].u.val), w)) {
                emit_copy(c, dst, a, 8u, loc);
                break;
            }
            emit_ext(c, dst, a, w, false, loc);
            break;
        }

        case PIR_OP_ZEXT: case PIR_OP_SEXT: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t sw = s390_val_width(inst->operands[0].type);
            bool is_s = (inst->op == PIR_OP_SEXT);
            if (inst->operands[0].kind == PIR_OPER_VAL) {
                PirValueId sv = s390_canon(c, inst->operands[0].u.val);
                if (c->val_def && c->skip_inst) {
                    const PirInst *def = c->val_def[sv];
                    if (def && def->op == PIR_OP_LOAD && !pir_isel_is_fp_type(def->ty)) {
                        uint32_t def_idx = (uint32_t)(def - c->fn->insts.data);
                        if (c->skip_inst[def_idx]) {
                            emit_s390_load(c, dst, &def->operands[0], sw, false, is_s, loc);
                            break;
                        }
                    }
                }
                if (is_s ? pir_vprop_has_sext(s390_vprop(c, sv), sw)
                         : pir_vprop_has_zext(s390_vprop(c, sv), sw)) {
                    emit_copy(c, dst, c->val_vreg[sv], 8u, loc);
                    break;
                }
            }
            MVReg a = mat_op(c, &inst->operands[0], loc);
            emit_ext(c, dst, a, sw, is_s, loc);
            break;
        }

        case PIR_OP_PTRTOINT: case PIR_OP_INTTOPTR:
        case PIR_OP_ADDRSPACECAST: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t sw = s390_val_width(inst->operands[0].type);
            MVReg a = (inst->op == PIR_OP_INTTOPTR && sw < 8u)
                    ? mat_ext(c, &inst->operands[0], sw, false, loc)
                    : mat_op(c, &inst->operands[0], loc);
            emit_copy(c, dst, a, 8u, loc);
            break;
        }

        case PIR_OP_BITCAST: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg a = mat_op(c, &inst->operands[0], loc);
            bool dst_fp = pir_isel_is_fp_type(inst->ty);
            bool src_fp = pir_isel_is_fp_type(inst->operands[0].type);
            if (dst_fp && !src_fp) {
                emit(c, minst_make_2(MI_T2_VMOV_G2S, w, loc, mop_vreg_def(dst), mop_vreg_use(a)));
            } else if (!dst_fp && src_fp) {
                emit(c, minst_make_2(MI_T2_VMOV_S2G, s390_val_width(inst->operands[0].type), loc,
                    mop_vreg_def(dst), mop_vreg_use(a)));
            } else {
                emit_copy(c, dst, a, dst_fp ? w : 8u, loc);
            }
            break;
        }

        case PIR_OP_CMP_EQ:   case PIR_OP_CMP_NE:
        case PIR_OP_CMP_LT_S: case PIR_OP_CMP_LE_S:
        case PIR_OP_CMP_GT_S: case PIR_OP_CMP_GE_S:
        case PIR_OP_CMP_LT_U: case PIR_OP_CMP_LE_U:
        case PIR_OP_CMP_GT_U: case PIR_OP_CMP_GE_U: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t cw = s390_val_width(inst->operands[0].type);
            MCond mc = pir_isel_icmp_to_mcond(inst->op);
            bool is_32 = (cw == 4u);
            uint8_t cmp_w = is_32 ? 4u : 8u;
            bool is_s = is_32 ? !s390_cond_is_unsigned(mc)
                              : s390_icmp_is_signed(c, inst->op, &inst->operands[0], &inst->operands[1], cw);
            MVReg a = is_32 ? mat_op(c, &inst->operands[0], loc)
                            : mat_ext(c, &inst->operands[0], cw, is_s, loc);
            if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                int64_t imm = (int64_t)s390_ext_imm(pir_isel_eval_imm_u64(&inst->operands[1]), cw, is_s);
                if (s390_cmp_imm_fits(imm, mc)) {
                    emit(c, minst_make_4(MI_T2_CMPI_SET, cmp_w, loc,
                        mop_vreg_def(dst), mop_vreg_use(a), mop_imm(imm), mop_cond(mc)));
                    break;
                }
            }
            MVReg b = is_32 ? mat_op(c, &inst->operands[1], loc)
                            : mat_ext(c, &inst->operands[1], cw, is_s, loc);
            emit(c, minst_make_4(MI_T2_CMP_SET, cmp_w, loc,
                mop_vreg_def(dst), mop_vreg_use(a), mop_vreg_use(b), mop_cond(mc)));
            break;
        }

        case PIR_OP_SELECT: {
            MVReg dst = c->val_vreg[inst->results[0]];
            bool fp = pir_isel_is_fp_type(inst->ty);
            if (!fp && inst->operands[0].kind == PIR_OPER_VAL && c->val_def && c->skip_inst) {
                const PirInst *cdef = c->val_def[s390_canon(c, inst->operands[0].u.val)];
                if (cdef) {
                    uint32_t cidx = (uint32_t)(cdef - c->fn->insts.data);
                    if (c->skip_inst[cidx] && (s390_is_icmp(cdef->op) || s390_is_fcmp(cdef->op))) {
                        MInst cs = minst_make(MI_T2_CMP_SELECT, 8u, loc);
                        cs.op_count = 5u;
                        cs.ops[0] = mop_vreg_def(dst);
                        if (s390_is_fcmp(cdef->op)) {
                            uint32_t unord = 0u;
                            MCond mc = pir_isel_fcmp_to_mcond(cdef->op, &unord);
                            cs.aux_id    = (uint32_t)mc;
                            cs.aux_id2   = 1u;
                            cs.aux_width = s390_val_width(cdef->operands[0].type);
                            cs.is_signed = (unord != 0u);
                            cs.ops[1]    = mop_vreg_use(mat_op(c, &cdef->operands[0], loc));
                            cs.ops[2]    = mop_vreg_use(mat_op(c, &cdef->operands[1], loc));
                        } else {
                            uint8_t cw = s390_val_width(cdef->operands[0].type);
                            MCond mc = pir_isel_icmp_to_mcond(cdef->op);
                            bool is_32 = (cw == 4u);
                            bool is_s = is_32 ? !s390_cond_is_unsigned(mc)
                                              : s390_icmp_is_signed(c, cdef->op, &cdef->operands[0], &cdef->operands[1], cw);
                            cs.width  = is_32 ? 4u : 8u;
                            cs.aux_id = (uint32_t)mc;
                            cs.ops[1] = mop_vreg_use(is_32 ? mat_op(c, &cdef->operands[0], loc)
                                                           : mat_ext(c, &cdef->operands[0], cw, is_s, loc));
                            if (cdef->operands[1].kind == PIR_OPER_IMM_INT) {
                                int64_t imm = (int64_t)s390_ext_imm(pir_isel_eval_imm_u64(&cdef->operands[1]), cw, is_s);
                                if (s390_cmp_imm_fits(imm, mc)) {
                                    cs.ops[2] = mop_imm(imm);
                                } else {
                                    cs.ops[2] = mop_vreg_use(is_32 ? mat_op(c, &cdef->operands[1], loc)
                                                                   : mat_ext(c, &cdef->operands[1], cw, is_s, loc));
                                }
                            } else {
                                cs.ops[2] = mop_vreg_use(is_32 ? mat_op(c, &cdef->operands[1], loc)
                                                               : mat_ext(c, &cdef->operands[1], cw, is_s, loc));
                            }
                        }
                        if (inst->operands[1].kind == PIR_OPER_IMM_INT &&
                            s390_fits_s16((int64_t)pir_isel_eval_imm_u64(&inst->operands[1]))) {
                            cs.ops[3] = mop_imm((int64_t)pir_isel_eval_imm_u64(&inst->operands[1]));
                        } else {
                            cs.ops[3] = mop_vreg_use(mat_op(c, &inst->operands[1], loc));
                        }
                        if (inst->operands[2].kind == PIR_OPER_IMM_INT &&
                            s390_fits_s16((int64_t)pir_isel_eval_imm_u64(&inst->operands[2]))) {
                            cs.ops[4] = mop_imm((int64_t)pir_isel_eval_imm_u64(&inst->operands[2]));
                        } else {
                            cs.ops[4] = mop_vreg_use(mat_op(c, &inst->operands[2], loc));
                        }
                        emit(c, cs);
                        break;
                    }
                }
            }
            MVReg cond = mat_op(c, &inst->operands[0], loc);
            MVReg tv = mat_op(c, &inst->operands[1], loc);
            MVReg fv = mat_op(c, &inst->operands[2], loc);
            emit(c, minst_make_4(fp ? MI_T2_FSELECT : MI_T2_SELECT, fp ? w : 8u, loc,
                mop_vreg_def(dst), mop_vreg_use(cond), mop_vreg_use(tv), mop_vreg_use(fv)));
            break;
        }

        case PIR_OP_FADD: case PIR_OP_FSUB: case PIR_OP_FMUL: case PIR_OP_FDIV: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg a = mat_op(c, &inst->operands[0], loc);
            MVReg b = mat_op(c, &inst->operands[1], loc);
            MOpcode mop = (inst->op == PIR_OP_FADD) ? MI_T2_FADD
                        : (inst->op == PIR_OP_FSUB) ? MI_T2_FSUB
                        : (inst->op == PIR_OP_FMUL) ? MI_T2_FMUL : MI_T2_FDIV;
            MInst m = minst_make(mop, w, loc);
            m.op_count = 3u;
            /* SystemZ BFP ops are 2-operand (dst = dst op rhs); mark non-commutative
             * ops early-clobber so dst never aliases rhs! */
            bool non_comm = (inst->op == PIR_OP_FSUB || inst->op == PIR_OP_FDIV);
            m.ops[0] = non_comm ? mop_vreg_def_ec(dst) : mop_vreg_def(dst);
            m.ops[1] = mop_vreg_use(a);
            m.ops[2] = mop_vreg_use(b);
            emit(c, m);
            break;
        }

        case PIR_OP_FNEG: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg a = mat_op(c, &inst->operands[0], loc);
            emit(c, minst_make_2(MI_T2_FNEG, w, loc, mop_vreg_def(dst), mop_vreg_use(a)));
            break;
        }

        case PIR_OP_FMA: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg a   = mat_op(c, &inst->operands[0], loc);
            MVReg b   = mat_op(c, &inst->operands[1], loc);
            const PirOperand *opc = &inst->operands[2];
            uint32_t fma_sub = 0u;
            if (opc->kind == PIR_OPER_VAL && opc->u.val < c->fn->values.len) {
                PirValueId fv = s390_canon(c, opc->u.val);
                const PirInst *nd = c->val_def[fv];
                if (nd && nd->op == PIR_OP_FNEG) {
                    PirInstId nid = (PirInstId)(nd - c->fn->insts.data);
                    if (c->skip_inst[nid]) {
                        opc = &nd->operands[0];
                        fma_sub = 1u;
                    }
                }
            }
            MVReg cv  = mat_op(c, opc, loc);
            emit(c, minst_make_2(MI_COPY, w, loc, mop_vreg_def(dst), mop_vreg_use(cv)));
            MInst fm = minst_make_3(MI_T2_FMADD, w, loc,
                mop_vreg_defuse(dst), mop_vreg_use(a), mop_vreg_use(b));
            fm.aux_id = fma_sub;
            emit(c, fm);
            break;
        }

        case PIR_OP_CLZ: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg a   = mat_op(c, &inst->operands[0], loc);
            MInst m   = minst_make_2(MI_T2_BITOP, w, loc, mop_vreg_def(dst), mop_vreg_use(a));
            m.aux_id  = 0u; /* flogr */
            emit(c, m);
            break;
        }

        case PIR_OP_CTZ: {
            /* Branchless ctz via flogr: 64 - clz64((v - 1) & ~v), with guard bit at (1ULL << bits) for w < 8. */
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg v   = (w < 8u) ? mat_ext(c, &inst->operands[0], w, false, loc)
                                 : mat_op(c, &inst->operands[0], loc);
            if (w < 8u) {
                MVReg gb = new_gp(c), vg = new_gp(c);
                emit_li(c, gb, UINT64_C(1) << ((uint32_t)w * 8u), loc);
                emit_bin_rr(c, MI_T2_OR, vg, v, gb, loc);
                v = vg;
            }
            MVReg vm1 = new_gp(c), inv = new_gp(c), m1 = new_gp(c), msk = new_gp(c);
            MVReg lz  = new_gp(c), c64 = new_gp(c);
            emit(c, minst_make_3(MI_T2_ADDI, 8u, loc, mop_vreg_def(vm1), mop_vreg_use(v), mop_imm(-1)));
            emit_li(c, m1, UINT64_MAX, loc);
            emit_bin_rr(c, MI_T2_XOR, inv, v, m1, loc);
            emit_bin_rr(c, MI_T2_AND, msk, vm1, inv, loc);
            MInst clz = minst_make_2(MI_T2_BITOP, 8u, loc, mop_vreg_def(lz), mop_vreg_use(msk));
            clz.aux_id = 0u;
            emit(c, clz);
            emit_li(c, c64, 64u, loc);
            emit_bin_rr(c, MI_T2_SUB, dst, c64, lz, loc);
            break;
        }

        case PIR_OP_POPCNT: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg a   = mat_op(c, &inst->operands[0], loc);
            MInst m   = minst_make_2(MI_T2_BITOP, w, loc, mop_vreg_def(dst), mop_vreg_use(a));
            m.aux_id  = 4u; /* z13 popcnt + horizontal byte sum */
            emit(c, m);
            break;
        }

        case PIR_OP_BSWAP: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg a   = mat_op(c, &inst->operands[0], loc);
            MInst m   = minst_make_2(MI_T2_BITOP, w, loc, mop_vreg_def(dst), mop_vreg_use(a));
            m.aux_id  = 2u; /* lrvgr / lrvr */
            emit(c, m);
            break;
        }

        case PIR_OP_FABS: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg a = mat_op(c, &inst->operands[0], loc);
            emit(c, minst_make_2(MI_T2_FABS, w, loc, mop_vreg_def(dst), mop_vreg_use(a)));
            break;
        }

        case PIR_OP_FSQRT: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg a = mat_op(c, &inst->operands[0], loc);
            emit(c, minst_make_2(MI_T2_FSQRT, w, loc, mop_vreg_def(dst), mop_vreg_use(a)));
            break;
        }

        case PIR_OP_FPEXT: case PIR_OP_FPTRUNC: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg a = mat_op(c, &inst->operands[0], loc);
            MInst m = minst_make_2(MI_T2_FCVT_F2F, w, loc, mop_vreg_def(dst), mop_vreg_use(a));
            m.aux_width = s390_val_width(inst->operands[0].type);
            emit(c, m);
            break;
        }

        case PIR_OP_SITOFP: case PIR_OP_UITOFP: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t sw = s390_val_width(inst->operands[0].type);
            bool is_s = (inst->op == PIR_OP_SITOFP);
            MVReg a = mat_ext(c, &inst->operands[0], sw, is_s, loc);
            MInst m = minst_make_2(MI_T2_FCVT_I2F, w, loc, mop_vreg_def(dst), mop_vreg_use(a));
            m.is_signed = is_s;
            m.aux_width = 8u;
            emit(c, m);
            break;
        }

        case PIR_OP_FPTOSI: case PIR_OP_FPTOUI: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg a = mat_op(c, &inst->operands[0], loc);
            MInst m = minst_make_2(MI_T2_FCVT_F2I, w, loc, mop_vreg_def(dst), mop_vreg_use(a));
            m.is_signed = (inst->op == PIR_OP_FPTOSI);
            m.aux_width = s390_val_width(inst->operands[0].type);
            m.aux_id    = (uint32_t)pir_isel_fptoi_mode(inst->flags);
            emit(c, m);
            break;
        }

        case PIR_OP_FCMP_OEQ: case PIR_OP_FCMP_ONE:
        case PIR_OP_FCMP_OLT: case PIR_OP_FCMP_OLE:
        case PIR_OP_FCMP_OGT: case PIR_OP_FCMP_OGE:
        case PIR_OP_FCMP_UEQ: case PIR_OP_FCMP_UNE:
        case PIR_OP_FCMP_ULT: case PIR_OP_FCMP_ULE:
        case PIR_OP_FCMP_UGT: case PIR_OP_FCMP_UGE: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg a = mat_op(c, &inst->operands[0], loc);
            MVReg b = mat_op(c, &inst->operands[1], loc);
            uint32_t unord = 0u;
            MCond mc = pir_isel_fcmp_to_mcond(inst->op, &unord);
            MInst fc = minst_make_4(MI_T2_FCMP_SET, s390_val_width(inst->operands[0].type), loc,
                mop_vreg_def(dst), mop_vreg_use(a), mop_vreg_use(b), mop_cond(mc));
            fc.aux_id   = unord;
            emit(c, fc);
            break;
        }

        case PIR_OP_FENCE: {
            MInst mb = minst_make(MI_T2_DMB, 0u, loc);
            emit(c, mb);
            break;
        }

        case PIR_OP_ATOMIC_LOAD: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg ptr = mat_op(c, &inst->operands[0], loc);
            MInst ld = minst_make_3(MI_T2_LD, w, loc, mop_vreg_def(dst), mop_vreg_use(ptr), mop_imm(0));
            ld.is_signed = false;
            emit(c, ld);
            MInst mb = minst_make(MI_T2_DMB, 0u, loc);
            emit(c, mb);
            break;
        }

        case PIR_OP_ATOMIC_STORE: {
            uint8_t sw = s390_val_width(inst->operands[0].type);
            MVReg val = mat_op(c, &inst->operands[0], loc);
            MVReg ptr = mat_op(c, &inst->operands[1], loc);
            MInst mb1 = minst_make(MI_T2_DMB, 0u, loc);
            emit(c, mb1);
            emit(c, minst_make_3(MI_T2_ST, sw, loc, mop_vreg_use(val), mop_vreg_use(ptr), mop_imm(0)));
            MInst mb2 = minst_make(MI_T2_DMB, 0u, loc);
            emit(c, mb2);
            break;
        }

        case PIR_OP_ATOMIC_RMW: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg ptr = mat_op(c, &inst->operands[0], loc);
            MVReg val = mat_op(c, &inst->operands[1], loc);
            if (w == 1u || w == 2u) {
                isel_subword_atomic_rmw(c, dst, ptr, val, w, (uint32_t)inst->rmw_op, loc);
            } else {
                MInst rmw = minst_make_3(MI_T2_ATOMIC_RMW, w, loc,
                    mop_vreg_def(dst), mop_vreg_use(ptr), mop_vreg_use(val));
                rmw.aux_id = (uint32_t)inst->rmw_op;
                emit(c, rmw);
            }
            break;
        }

        case PIR_OP_ATOMIC_CMPXCHG: {
            MVReg old_r = c->val_vreg[inst->results[0]];
            MVReg ok_r  = c->val_vreg[inst->results[1]];
            MVReg ptr = mat_op(c, &inst->operands[0], loc);
            MVReg exp = mat_op(c, &inst->operands[1], loc);
            MVReg des = mat_op(c, &inst->operands[2], loc);
            if (w == 1u || w == 2u) {
                isel_subword_atomic_cas(c, old_r, ok_r, ptr, exp, des, w, loc);
            } else {
                MInst cas = minst_make(MI_T2_ATOMIC_CAS, w, loc);
                cas.op_count = 5u;
                cas.ops[0] = mop_vreg_def(old_r);
                cas.ops[1] = mop_vreg_def(ok_r);
                cas.ops[2] = mop_vreg_use(ptr);
                cas.ops[3] = mop_vreg_use(exp);
                cas.ops[4] = mop_vreg_use(des);
                emit(c, cas);
            }
            break;
        }

        case PIR_OP_CALL:
        case PIR_OP_CALL_INDIRECT:
            isel_call(c, inst, loc);
            break;

        case PIR_OP_MEMCPY: case PIR_OP_MEMMOVE: case PIR_OP_MEMSET: {
            c->mf->has_calls = true;
            MVReg r0 = mat_op(c, &inst->operands[0], loc);
            MVReg r1 = mat_op(c, &inst->operands[1], loc);
            MVReg r2 = mat_op(c, &inst->operands[2], loc);
            if (inst->op == PIR_OP_MEMSET) {
                MVReg b1 = new_gp(c);
                emit_ext(c, b1, r1, 1u, false, loc);
                r1 = b1;
            }
            emit_copy_v2p(c, S390_R2, r0, 8u, loc);
            emit_copy_v2p(c, S390_R3, r1, 8u, loc);
            emit_copy_v2p(c, S390_R4, r2, 8u, loc);
            const char *nm = (inst->op == PIR_OP_MEMCPY) ? "memcpy"
                           : (inst->op == PIR_OP_MEMMOVE) ? "memmove" : "memset";
            MInst cl = minst_make_1(MI_T2_CALL, 8u, loc, mop_sym(nm, 0, true, false, false));
            cl.is_call = true;
            emit(c, cl);
            break;
        }

        case PIR_OP_VA_START: {
            MVReg ap = mat_op(c, &inst->operands[0], loc);
            emit(c, minst_make_1(MI_VA_START, 8u, loc, mop_vreg_use(ap)));
            break;
        }

        case PIR_OP_VA_END:
            break;

        case PIR_OP_VA_COPY: {
            /* s390x va_list is 32 bytes (4 x 8-byte fields). */
            MVReg dst = mat_op(c, &inst->operands[0], loc);
            MVReg src = mat_op(c, &inst->operands[1], loc);
            for (int64_t off = 0; off < 32; off += 8) {
                MVReg tmp = new_gp(c);
                emit(c, minst_make_3(MI_T2_LD, 8u, loc, mop_vreg_def(tmp), mop_vreg_use(src), mop_imm(off)));
                emit(c, minst_make_3(MI_T2_ST, 8u, loc, mop_vreg_use(tmp), mop_vreg_use(dst), mop_imm(off)));
            }
            break;
        }

        case PIR_OP_JMP: {
            emit_branch_pcopy(c, &inst->targets[0], loc);
            uint32_t dst_mb = c->blk_map[inst->targets[0].target];
            emit(c, minst_make_1(MI_T2_B, 8u, loc, mop_block(dst_mb)));
            mfunc_add_edge(c->mf, c->cur_mblk, dst_mb);
            break;
        }

        case PIR_OP_BR: {
            uint32_t t_mb = resolve_edge_target(c, &inst->targets[0], loc);
            uint32_t f_mb = resolve_edge_target(c, &inst->targets[1], loc);
            if (inst->operands[0].kind == PIR_OPER_VAL && c->val_def && c->skip_inst) {
                const PirInst *cdef = c->val_def[s390_canon(c, inst->operands[0].u.val)];
                if (cdef) {
                    uint32_t cidx = (uint32_t)(cdef - c->fn->insts.data);
                    if (c->skip_inst[cidx] && s390_is_icmp(cdef->op)) {
                        uint8_t cw = s390_val_width(cdef->operands[0].type);
                        MCond mc = pir_isel_icmp_to_mcond(cdef->op);
                        bool is_32 = (cw == 4u);
                        uint8_t cmp_w = is_32 ? 4u : 8u;
                        bool is_s = is_32 ? !s390_cond_is_unsigned(mc)
                                          : s390_icmp_is_signed(c, cdef->op, &cdef->operands[0], &cdef->operands[1], cw);
                        MVReg a = is_32 ? mat_op(c, &cdef->operands[0], loc)
                                        : mat_ext(c, &cdef->operands[0], cw, is_s, loc);
                        if (cdef->operands[1].kind == PIR_OPER_IMM_INT) {
                            int64_t imm = (int64_t)s390_ext_imm(pir_isel_eval_imm_u64(&cdef->operands[1]), cw, is_s);
                            if (s390_cmp_imm_fits(imm, mc)) {
                                emit(c, minst_make_4(MI_T2_BCI, cmp_w, loc,
                                    mop_vreg_use(a), mop_imm(imm), mop_cond(mc), mop_block(t_mb)));
                                emit(c, minst_make_1(MI_T2_B, 8u, loc, mop_block(f_mb)));
                                mfunc_add_edge(c->mf, c->cur_mblk, t_mb);
                                mfunc_add_edge(c->mf, c->cur_mblk, f_mb);
                                break;
                            }
                        }
                        MVReg b = is_32 ? mat_op(c, &cdef->operands[1], loc)
                                        : mat_ext(c, &cdef->operands[1], cw, is_s, loc);
                        emit(c, minst_make_4(MI_T2_BC, cmp_w, loc,
                            mop_vreg_use(a), mop_vreg_use(b), mop_cond(mc), mop_block(t_mb)));
                        emit(c, minst_make_1(MI_T2_B, 8u, loc, mop_block(f_mb)));
                        mfunc_add_edge(c->mf, c->cur_mblk, t_mb);
                        mfunc_add_edge(c->mf, c->cur_mblk, f_mb);
                        break;
                    }
                    if (c->skip_inst[cidx] && s390_is_fcmp(cdef->op)) {
                        MVReg a = mat_op(c, &cdef->operands[0], loc);
                        MVReg b = mat_op(c, &cdef->operands[1], loc);
                        uint32_t unord = 0u;
                        MCond mc = pir_isel_fcmp_to_mcond(cdef->op, &unord);
                        MInst fbc = minst_make_4(MI_T2_FBC, s390_val_width(cdef->operands[0].type), loc,
                            mop_vreg_use(a), mop_vreg_use(b), mop_cond(mc), mop_block(t_mb));
                        fbc.aux_id = unord;
                        emit(c, fbc);
                        emit(c, minst_make_1(MI_T2_B, 8u, loc, mop_block(f_mb)));
                        mfunc_add_edge(c->mf, c->cur_mblk, t_mb);
                        mfunc_add_edge(c->mf, c->cur_mblk, f_mb);
                        break;
                    }
                }
            }
            /* MI_T2_BR_NZ already executes `tmll reg, 255` — no llgcr needed! */
            MVReg cond = mat_op(c, &inst->operands[0], loc);
            emit(c, minst_make_2(MI_T2_BR_NZ, 8u, loc, mop_vreg_use(cond), mop_block(t_mb)));
            emit(c, minst_make_1(MI_T2_B, 8u, loc, mop_block(f_mb)));
            mfunc_add_edge(c->mf, c->cur_mblk, t_mb);
            mfunc_add_edge(c->mf, c->cur_mblk, f_mb);
            break;
        }

        case PIR_OP_SWITCH: {
            uint8_t cw = s390_val_width(inst->operands[0].type);
            uint32_t def_mb = resolve_edge_target(c, &inst->targets[0], loc);
            uint32_t nc = inst->switch_case_count;
            PirSwitchPlan plan = pir_target_plan_switch(c->target, inst);
            MVReg val = mat_ext(c, &inst->operands[0], cw, plan.use_jtable ? plan.use_signed : false, loc);

            if (plan.use_jtable) {
                uint32_t *cmblks = (uint32_t *)malloc((size_t)nc * sizeof(uint32_t));
                if (!cmblks) abort();
                for (uint32_t k = 0u; k < nc; ++k) {
                    cmblks[k] = resolve_edge_target(c, &inst->switch_cases[k].target, loc);
                }
                uint32_t jtid = pir_isel_build_jtable(c->mf, inst, &plan, def_mb, cmblks);
                free(cmblks);

                MVReg idx = new_gp(c);
                if (plan.min_val == 0) {
                    emit_copy(c, idx, val, 8u, loc);
                } else {
                    emit(c, minst_make_3(MI_T2_ADDI, 8u, loc,
                        mop_vreg_def(idx), mop_vreg_use(val), mop_imm(-plan.min_val)));
                }
                /* plan.span is uint32_t, so it always fits in the 32-bit unsigned immediate. */
                emit(c, minst_make_4(MI_T2_BCI, 8u, loc,
                    mop_vreg_use(idx), mop_imm((int64_t)plan.span), mop_cond(MCOND_CS), mop_block(def_mb)));

                emit(c, minst_make_2(MI_T2_SWITCH_TBL, 8u, loc, mop_vreg_use(idx), mop_jtable(jtid)));

                mfunc_add_edge(c->mf, c->cur_mblk, def_mb);
                const MJTable *jt = &c->mf->jtables.data[jtid];
                for (uint32_t e = 0u; e < jt->num_entries; ++e) {
                    mfunc_add_edge(c->mf, c->cur_mblk, jt->targets[e]);
                }
            } else {
                for (uint32_t k = 0u; k < nc; ++k) {
                    uint32_t tgt_mb = resolve_edge_target(c, &inst->switch_cases[k].target, loc);
                    uint64_t rk = pir_isel_switch_case_u64(&inst->switch_cases[k], inst->ty);
                    if (s390_fits_s32((int64_t)rk)) {
                        emit(c, minst_make_4(MI_T2_BCI, 8u, loc,
                            mop_vreg_use(val), mop_imm((int64_t)rk), mop_cond(MCOND_EQ), mop_block(tgt_mb)));
                    } else {
                        MVReg kv_r = new_gp(c); emit_li(c, kv_r, rk, loc);
                        emit(c, minst_make_4(MI_T2_BC, 8u, loc,
                            mop_vreg_use(val), mop_vreg_use(kv_r), mop_cond(MCOND_EQ), mop_block(tgt_mb)));
                    }
                    mfunc_add_edge(c->mf, c->cur_mblk, tgt_mb);
                }
                emit(c, minst_make_1(MI_T2_B, 8u, loc, mop_block(def_mb)));
                mfunc_add_edge(c->mf, c->cur_mblk, def_mb);
            }
            break;
        }

        case PIR_OP_RET: {
            if (inst->operand_count > 0u) {
                PirType rty = c->fn->ret_type;
                MVReg rv = mat_op(c, &inst->operands[0], loc);
                if (rty.kind == PIR_TYPE_VECTOR) {
                    c->mf->has_vec = true;
                    MInst ac = minst_make_1(MI_VEC_ABI_COPY, 16u, loc, mop_vreg_use(rv));
                    ac.aux_id    = 24u;
                    ac.aux_width = 1u; /* vreg -> abi */
                    emit(c, ac);
                } else if (pir_isel_is_fp_type(rty)) {
                    emit_copy_v2p(c, S390_FP(0u), rv, s390_val_width(rty), loc);
                } else {
                    uint8_t rw = s390_val_width(rty);
                    if (rw < 8u &&
                        (c->fn->attrs & (PIR_FATTR_RET_SIGNEXT | PIR_FATTR_RET_ZEROEXT)) != 0u) {
                        bool sext = (c->fn->attrs & PIR_FATTR_RET_SIGNEXT) != 0u;
                        bool already = (inst->operands[0].kind == PIR_OPER_VAL) &&
                            (sext ? pir_vprop_has_sext(s390_vprop(c, inst->operands[0].u.val), rw)
                                  : pir_vprop_has_zext(s390_vprop(c, inst->operands[0].u.val), rw));
                        if (!already) {
                            MVReg ev = new_gp(c);
                            emit_ext(c, ev, rv, rw, sext, loc);
                            rv = ev;
                        }
                    }
                    emit_copy_v2p(c, S390_R2, rv, 8u, loc);
                }
            }
            MInst rt = minst_make(MI_T2_RET, 8u, loc);
            emit(c, rt);
            break;
        }

        case PIR_OP_DBG_DECLARE:
        case PIR_OP_DBG_VALUE:
            break;

        case PIR_OP_UNREACHABLE:
        case PIR_OP_TRAP: {
            MInst tr = minst_make(MI_T2_TRAP, 8u, loc);
            emit(c, tr);
            break;
        }

        case PIR_OP_ICVT_S: case PIR_OP_ICVT_U:
        case PIR_OP_TRAP_IF: case PIR_OP_TAILCALL: case PIR_OP_TAILCALL_INDIRECT:
        case PIR_OP_NEG: case PIR_OP_NOT: case PIR_OP_ABS:
        case PIR_OP_MIN_S: case PIR_OP_MIN_U: case PIR_OP_MAX_S: case PIR_OP_MAX_U:
        case PIR_OP_ADD_SAT_S: case PIR_OP_ADD_SAT_U: case PIR_OP_SUB_SAT_S: case PIR_OP_SUB_SAT_U:
        case PIR_OP_BITREV:
        case PIR_OP_FMIN: case PIR_OP_FMAX:
        case PIR_OP_FLOOR: case PIR_OP_CEIL: case PIR_OP_FTRUNC: case PIR_OP_ROUND:
        default:
            pir_diag_error(c->diag, inst->src_line, 0u,
                           "s390x isel: unsupported LIR opcode %d", (int)inst->op);
            c->ok = false;
            break;
    }
}

static bool s390_may_write_mem(PirOpcode op) {
    return op == PIR_OP_STORE || op == PIR_OP_ATOMIC_LOAD || op == PIR_OP_ATOMIC_STORE ||
           op == PIR_OP_ATOMIC_RMW || op == PIR_OP_ATOMIC_CMPXCHG ||
           op == PIR_OP_CALL || op == PIR_OP_CALL_INDIRECT ||
           op == PIR_OP_MEMCPY || op == PIR_OP_MEMMOVE || op == PIR_OP_MEMSET ||
           op == PIR_OP_FENCE || op == PIR_OP_STACKRESTORE ||
           op == PIR_OP_VA_START || op == PIR_OP_VA_COPY;
}

static void s390_prescan_fusion(S390xISelCtx *c) {
    const PirFunction *fn = c->fn;
    uint32_t nv = fn->values.len;
    uint32_t ni = fn->insts.len;
    if (nv == 0u || ni == 0u) return;

    c->val_def     = (const PirInst **)calloc(nv, sizeof(const PirInst *));
    c->val_def_blk = (uint32_t *)calloc(nv, sizeof(uint32_t));
    c->use_count   = (uint32_t *)calloc(nv, sizeof(uint32_t));
    c->skip_inst   = (bool *)calloc(ni, sizeof(bool));
    c->div_for_rem = (PirInstId *)malloc(ni * sizeof(PirInstId));
    c->rot_or_amt  = (uint8_t *)calloc(ni, sizeof(uint8_t));
    c->rot_or_val  = (PirValueId *)calloc(ni, sizeof(PirValueId));
    bool *addr_taken = (bool *)calloc(nv, sizeof(bool));
    uint32_t *val_def_pos = (uint32_t *)calloc(nv, sizeof(uint32_t));
    if (!c->val_def || !c->val_def_blk || !c->use_count || !c->skip_inst ||
        !c->div_for_rem || !c->rot_or_amt || !c->rot_or_val || !addr_taken || !val_def_pos) abort();
    for (uint32_t i = 0u; i < ni; ++i) c->div_for_rem[i] = PIR_INVALID_ID;

    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            uint32_t idx = blk->insts.data[j];
            if (c->ia.inst_fused && c->ia.inst_fused[idx]) continue;
            const PirInst *ins = &fn->insts.data[idx];
            for (uint32_t r = 0u; r < 2u; ++r) {
                if (ins->results[r] != PIR_INVALID_ID && ins->results[r] < nv) {
                    c->val_def[ins->results[r]]     = ins;
                    c->val_def_blk[ins->results[r]] = b;
                    val_def_pos[ins->results[r]]    = j;
                }
            }
            for (uint32_t k = 0u; k < ins->operand_count; ++k) {
                if (ins->operands[k].kind == PIR_OPER_VAL && ins->operands[k].u.val < nv) {
                    PirValueId v = s390_canon(c, ins->operands[k].u.val);
                    c->use_count[v]++;
                    bool direct_mem = (ins->op == PIR_OP_LOAD && k == 0u) ||
                                      (ins->op == PIR_OP_STORE && k == 1u) ||
                                      (ins->op == PIR_OP_PTR_ADD && k == 0u &&
                                       ins->operands[1].kind == PIR_OPER_IMM_INT &&
                                       s390_fits_s20(s390_ptr_add_imm(ins)));
                    if (!direct_mem) addr_taken[v] = true;
                }
            }
            uint32_t nt = (ins->op == PIR_OP_BR) ? 2u
                        : (ins->op == PIR_OP_JMP || ins->op == PIR_OP_SWITCH) ? 1u : 0u;
            for (uint32_t t = 0u; t < nt; ++t) {
                for (uint32_t a = 0u; a < ins->targets[t].arg_count; ++a) {
                    if (ins->targets[t].args[a].kind == PIR_OPER_VAL && ins->targets[t].args[a].u.val < nv) {
                        PirValueId v = s390_canon(c, ins->targets[t].args[a].u.val);
                        c->use_count[v]++;
                        addr_taken[v] = true;
                    }
                }
            }
            for (uint32_t s = 0u; s < ins->switch_case_count; ++s) {
                for (uint32_t a = 0u; a < ins->switch_cases[s].target.arg_count; ++a) {
                    if (ins->switch_cases[s].target.args[a].kind == PIR_OPER_VAL &&
                        ins->switch_cases[s].target.args[a].u.val < nv) {
                        PirValueId v = s390_canon(c, ins->switch_cases[s].target.args[a].u.val);
                        c->use_count[v]++;
                        addr_taken[v] = true;
                    }
                }
            }
        }
    }

    /* Mark PTR_ADD whose uses are strictly LOAD/STORE, and fuse FNEG(c) into FMA -> msdbr/msebr. */
    bool *used_by_ptradd = (bool *)calloc(nv, sizeof(bool));
    if (!used_by_ptradd) abort();
    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            uint32_t idx = blk->insts.data[j];
            if (c->ia.inst_fused && c->ia.inst_fused[idx]) continue;
            const PirInst *ins = &fn->insts.data[idx];
            if (ins->op == PIR_OP_FMA && ins->ty.kind == PIR_TYPE_SCALAR &&
                ins->operand_count == 3u && ins->operands[2].kind == PIR_OPER_VAL &&
                ins->operands[2].u.val < nv) {
                PirValueId fv = s390_canon(c, ins->operands[2].u.val);
                const PirInst *nd = c->val_def[fv];
                if (nd && nd->op == PIR_OP_FNEG && c->val_def_blk[fv] == b &&
                    c->use_count[fv] == 1u) {
                    PirInstId nid = (PirInstId)(nd - fn->insts.data);
                    if (!(c->ia.inst_fused && c->ia.inst_fused[nid])) {
                        c->skip_inst[nid] = true;
                    }
                }
            }
            if (ins->op == PIR_OP_PTR_ADD && ins->operands[0].kind == PIR_OPER_VAL &&
                ins->operands[0].u.val < nv) {
                used_by_ptradd[s390_canon(c, ins->operands[0].u.val)] = true;
            }
        }
    }

    uint32_t *ptr_folded  = (uint32_t *)calloc(ni, sizeof(uint32_t));
    uint8_t  *val_is_base = (uint8_t *)calloc(nv, sizeof(uint8_t));
    if (!ptr_folded || !val_is_base) abort();
    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            uint32_t idx = blk->insts.data[j];
            if (c->ia.inst_fused && c->ia.inst_fused[idx]) continue;
            const PirInst *ins = &fn->insts.data[idx];

            if (ins->op == PIR_OP_ALLOCA_PTR && ins->results[0] < nv && !addr_taken[ins->results[0]]) {
                c->skip_inst[idx] = true;
            }
            if (ins->op == PIR_OP_PTR_ADD && ins->operands[1].kind == PIR_OPER_IMM_INT &&
                ins->results[0] < nv && !addr_taken[ins->results[0]] && !used_by_ptradd[ins->results[0]]) {
                int64_t off = s390_ptr_add_imm(ins);
                if (s390_fits_s20(off)) {
                    bool from_alloca = (ins->operands[0].kind == PIR_OPER_VAL && c->alloca_slot &&
                                        c->alloca_slot[s390_canon(c, ins->operands[0].u.val)] != UINT32_MAX);
                    if (from_alloca) {
                        c->skip_inst[idx] = true;
                    }
                }
            }
            if ((ins->op == PIR_OP_LOAD || ins->op == PIR_OP_STORE)) {
                const PirOperand *pop = (ins->op == PIR_OP_LOAD) ? &ins->operands[0] : &ins->operands[1];
                bool is_gp_mem = (ins->op == PIR_OP_LOAD)
                    ? (ins->ty.kind == PIR_TYPE_SCALAR && !pir_isel_is_fp_type(ins->ty))
                    : (ins->operands[0].type.kind == PIR_TYPE_SCALAR && !pir_isel_is_fp_type(ins->operands[0].type));
                uint32_t idx_p1 = PIR_INVALID_ID, idx_p2 = PIR_INVALID_ID;
                if (is_gp_mem && s390_match_idx_addr(c, pop, b, NULL, NULL, NULL, NULL, &idx_p1, &idx_p2)) {
                    c->skip_inst[idx_p1] = true;
                    if (idx_p2 != PIR_INVALID_ID) c->skip_inst[idx_p2] = true;
                } else if (pop->kind == PIR_OPER_VAL && pop->u.val < nv) {
                    PirValueId pv = s390_canon(c, pop->u.val);
                    PirIselConstPtrChain chain;
                    pir_isel_trace_const_ptr_chain(fn, c->ia.val_alias, NULL, pv,
                                                   -524288, 524287, NULL, NULL, NULL, &chain);
                    if (chain.steps > 0u) {
                        PirInstId piid = chain.chain_iids[0];
                        ptr_folded[piid]++;
                        if (chain.base_val < nv && (!c->alloca_slot || c->alloca_slot[chain.base_val] == UINT32_MAX)) {
                            val_is_base[chain.base_val] = 1u;
                        }
                    }
                }
            }
            if ((ins->op == PIR_OP_SEXT || ins->op == PIR_OP_ZEXT) &&
                ins->ty.kind == PIR_TYPE_SCALAR &&
                ins->operands[0].kind == PIR_OPER_VAL && ins->operands[0].u.val < nv) {
                PirValueId sv = s390_canon(c, ins->operands[0].u.val);
                uint8_t sw = s390_val_width(ins->operands[0].type);
                bool is_s = (ins->op == PIR_OP_SEXT);
                bool already_ext = is_s ? pir_vprop_has_sext(s390_vprop(c, sv), sw)
                                        : pir_vprop_has_zext(s390_vprop(c, sv), sw);
                const PirInst *ldef = c->val_def[sv];
                if (!already_ext && ldef && ldef->op == PIR_OP_LOAD &&
                    ldef->ty.kind == PIR_TYPE_SCALAR && !pir_isel_is_fp_type(ldef->ty) &&
                    c->val_def_blk[sv] == b && c->use_count[sv] == 1u) {
                    bool safe = true;
                    for (uint32_t k = val_def_pos[sv] + 1u; k < j; ++k) {
                        if (s390_may_write_mem(fn->insts.data[blk->insts.data[k]].op)) { safe = false; break; }
                    }
                    if (safe) {
                        c->skip_inst[(uint32_t)(ldef - fn->insts.data)] = true;
                    }
                }
            }
            if ((ins->op == PIR_OP_REM_S || ins->op == PIR_OP_REM_U) &&
                ins->ty.kind == PIR_TYPE_SCALAR) {
                PirOpcode want_div = (ins->op == PIR_OP_REM_S) ? PIR_OP_DIV_S : PIR_OP_DIV_U;
                uint32_t start = (j > 32u) ? (j - 32u) : 0u;
                for (uint32_t k = j; k > start; --k) {
                    PirInstId diid = blk->insts.data[k - 1u];
                    if (c->skip_inst[diid] || (c->ia.inst_fused && c->ia.inst_fused[diid])) continue;
                    const PirInst *di = &fn->insts.data[diid];
                    if (di->op == want_div &&
                        di->ty.kind == ins->ty.kind && di->ty.u.scalar == ins->ty.u.scalar &&
                        di->results[0] != PIR_INVALID_ID &&
                        s390_ops_equal(c, &di->operands[0], &ins->operands[0]) &&
                        s390_ops_equal(c, &di->operands[1], &ins->operands[1]) &&
                        pir_isel_div_rem_flags_compat(ins->op == PIR_OP_REM_S, di->flags, ins->flags)) {
                        c->div_for_rem[idx] = diid;
                        break;
                    }
                }
            }
            if (ins->op == PIR_OP_OR && ins->ty.kind == PIR_TYPE_SCALAR &&
                (ins->ty.u.scalar == PIR_SCALAR_I32 || ins->ty.u.scalar == PIR_SCALAR_I64) &&
                ins->operands[0].kind == PIR_OPER_VAL && ins->operands[1].kind == PIR_OPER_VAL) {
                PirValueId v0 = s390_canon(c, ins->operands[0].u.val);
                PirValueId v1 = s390_canon(c, ins->operands[1].u.val);
                const PirInst *p0 = (v0 < nv) ? c->val_def[v0] : NULL;
                const PirInst *p1 = (v1 < nv) ? c->val_def[v1] : NULL;
                if (p0 && p1 && p0 != p1 &&
                    c->val_def_blk[v0] == b && c->val_def_blk[v1] == b &&
                    c->use_count[v0] == 1u && c->use_count[v1] == 1u) {
                    uint32_t i0 = (uint32_t)(p0 - fn->insts.data);
                    uint32_t i1 = (uint32_t)(p1 - fn->insts.data);
                    if (!c->skip_inst[i0] && !c->skip_inst[i1] &&
                        (!c->ia.inst_fused || (!c->ia.inst_fused[i0] && !c->ia.inst_fused[i1]))) {
                        const PirInst *shr_i = NULL, *shl_i = NULL;
                        if (p0->op == PIR_OP_SHR && p1->op == PIR_OP_SHL)      { shr_i = p0; shl_i = p1; }
                        else if (p0->op == PIR_OP_SHL && p1->op == PIR_OP_SHR) { shl_i = p0; shr_i = p1; }
                        if (shr_i && shl_i &&
                            shr_i->ty.kind == PIR_TYPE_SCALAR && shr_i->ty.u.scalar == ins->ty.u.scalar &&
                            shl_i->ty.kind == PIR_TYPE_SCALAR && shl_i->ty.u.scalar == ins->ty.u.scalar &&
                            !(shr_i->flags & PIR_FLAG_TRAP) && !(shl_i->flags & PIR_FLAG_TRAP) &&
                            shr_i->operands[0].kind == PIR_OPER_VAL && shl_i->operands[0].kind == PIR_OPER_VAL &&
                            shr_i->operands[1].kind == PIR_OPER_IMM_INT && shl_i->operands[1].kind == PIR_OPER_IMM_INT) {
                            PirValueId rx0 = s390_canon(c, shr_i->operands[0].u.val);
                            PirValueId rx1 = s390_canon(c, shl_i->operands[0].u.val);
                            if (rx0 == rx1) {
                                uint32_t bits = (ins->ty.u.scalar == PIR_SCALAR_I64) ? 64u : 32u;
                                uint32_t mask = bits - 1u;
                                uint32_t kr = (uint32_t)(pir_isel_eval_imm_u64(&shr_i->operands[1]) & mask);
                                uint32_t kl = (uint32_t)(pir_isel_eval_imm_u64(&shl_i->operands[1]) & mask);
                                if (kr >= 1u && kr < bits && kr + kl == bits) {
                                    c->skip_inst[i0]  = true;
                                    c->skip_inst[i1]  = true;
                                    c->rot_or_amt[idx] = (uint8_t)kl;
                                    c->rot_or_val[idx] = rx0;
                                }
                            }
                        }
                    }
                }
            }
            if (ins->op == PIR_OP_BR && ins->operands[0].kind == PIR_OPER_VAL && ins->operands[0].u.val < nv) {
                PirValueId cv = s390_canon(c, ins->operands[0].u.val);
                const PirInst *cdef = c->val_def[cv];
                if (cdef && c->val_def_blk[cv] == b && c->use_count[cv] == 1u &&
                    (s390_is_icmp(cdef->op) || s390_is_fcmp(cdef->op))) {
                    c->skip_inst[(uint32_t)(cdef - fn->insts.data)] = true;
                }
            }
            if (ins->op == PIR_OP_SELECT && ins->ty.kind == PIR_TYPE_SCALAR && !pir_isel_is_fp_type(ins->ty) &&
                ins->operands[0].kind == PIR_OPER_VAL && ins->operands[0].u.val < nv) {
                PirValueId cv = s390_canon(c, ins->operands[0].u.val);
                const PirInst *cdef = c->val_def[cv];
                if (cdef && c->val_def_blk[cv] == b && c->use_count[cv] == 1u) {
                    bool can_fuse = false;
                    if (s390_is_fcmp(cdef->op)) {
                        can_fuse = true;
                    } else if (s390_is_icmp(cdef->op)) {
                        uint8_t cw = s390_val_width(cdef->operands[0].type);
                        MCond mc = pir_isel_icmp_to_mcond(cdef->op);
                        bool is_s = (cw == 4u) ? !s390_cond_is_unsigned(mc)
                                               : s390_icmp_is_signed(c, cdef->op, &cdef->operands[0], &cdef->operands[1], cw);
                        bool rhs_imm = (cdef->operands[1].kind == PIR_OPER_IMM_INT &&
                            s390_cmp_imm_fits((int64_t)s390_ext_imm(pir_isel_eval_imm_u64(&cdef->operands[1]), cw, is_s), mc));
                        bool tv_imm = (ins->operands[1].kind == PIR_OPER_IMM_INT &&
                            s390_fits_s16((int64_t)pir_isel_eval_imm_u64(&ins->operands[1])));
                        bool fv_imm = (ins->operands[2].kind == PIR_OPER_IMM_INT &&
                            s390_fits_s16((int64_t)pir_isel_eval_imm_u64(&ins->operands[2])));
                        if (rhs_imm || tv_imm || fv_imm) can_fuse = true;
                    }
                    if (can_fuse) {
                        c->skip_inst[(uint32_t)(cdef - fn->insts.data)] = true;
                    }
                }
            }
        }
    }

    for (uint32_t pass = 0u; pass < 8u; ++pass) {
        bool prog = false;
        for (uint32_t idx = 0u; idx < ni; ++idx) {
            if (c->skip_inst[idx]) continue;
            const PirInst *ins = &fn->insts.data[idx];
            if (ins->op == PIR_OP_PTR_ADD && ins->results[0] != PIR_INVALID_ID && ins->results[0] < nv) {
                PirValueId rv = s390_canon(c, ins->results[0]);
                if (!val_is_base[rv] && c->use_count[rv] > 0u && ptr_folded[idx] == c->use_count[rv]) {
                    c->skip_inst[idx] = true;
                    prog = true;
                    if (ins->operands[0].kind == PIR_OPER_VAL && ins->operands[0].u.val < nv &&
                        ins->operands[1].kind == PIR_OPER_IMM_INT) {
                        PirValueId bv = s390_canon(c, ins->operands[0].u.val);
                        if (c->val_def[bv] && c->val_def[bv]->op == PIR_OP_PTR_ADD) {
                            uint32_t bi = (uint32_t)(c->val_def[bv] - fn->insts.data);
                            ptr_folded[bi]++;
                        }
                    }
                }
            }
        }
        if (!prog) break;
    }

    free(ptr_folded);
    free(val_is_base);
    free(used_by_ptradd);
    free(addr_taken);
    free(val_def_pos);
}

static const PirMirLsr32Ops S390X_LSR_OPS = {
    .op_j          = MI_T2_B,
    .op_bcc        = MI_T2_BC,
    .op_bci        = MI_T2_BCI,
    .op_br_z       = MI_T2_BR_Z,
    .op_br_nz      = MI_T2_BR_NZ,
    .op_switch_tbl = MI_T2_SWITCH_TBL,
    .op_li         = MI_T2_LI,
    .op_add        = MI_T2_ADD,
    .op_addi       = MI_T2_ADDI,
    .op_slli       = MI_T2_SHLI,
    .op_mul        = MI_T2_MUL,
    .op_seqz       = MI_NOP,
    .op_cmpi_set   = MI_T2_CMPI_SET,
    .zero_preg     = MREG_NONE,
    .bcc_cond_op   = 2u,
    .bcc_lhs_op    = 0u,
    .bcc_rhs_op    = 1u,
    .ptr_width     = 8u,
    .op_cmp        = MI_NOP,
    .op_cmpi       = MI_NOP
};

static void s390x_vreg_spec(PirType ty, MRegClass *out_rc, uint8_t *out_bytes) {
    if (ty.kind == PIR_TYPE_VECTOR) {
        *out_rc = MREG_CLASS_FP; *out_bytes = 16u;
    } else if (pir_isel_is_fp_type(ty)) {
        *out_rc = MREG_CLASS_FP; *out_bytes = s390_val_width(ty);
    } else {
        *out_rc = MREG_CLASS_GP; *out_bytes = 8u;
    }
}

bool pir_s390x_isel_func(const PirModule *mod, const PirFunction *fn, uint32_t fn_index,
                         const PirTargetSpec *target, MFunc *mf, PirDiag *diag) {
    mfunc_init(mf, fn, fn_index, target);

    S390xISelCtx c;
    memset(&c, 0, sizeof(c));
    c.mod    = mod;
    c.fn     = fn;
    c.target = target;
    c.mf     = mf;
    c.diag   = diag;
    c.ok     = true;

    pir_isel_int_analysis_run(fn, false, &c.ia);
    /* Guard against scalar int-analysis aliasing/fusing PIR_TYPE_VECTOR SEXT/ZEXT/TRUNC. */
    if (c.ia.inst_fused) {
        for (uint32_t iid = 0u; iid < fn->insts.len; ++iid) {
            const PirInst *ins = &fn->insts.data[iid];
            if (ins->ty.kind == PIR_TYPE_VECTOR ||
                (ins->operand_count > 0u && ins->operands[0].type.kind == PIR_TYPE_VECTOR)) {
                c.ia.inst_fused[iid] = 0u;
            }
        }
    }
    if (c.ia.val_alias) {
        for (uint32_t v = 0u; v < fn->values.len; ++v) {
            if (fn->values.data[v].type.kind == PIR_TYPE_VECTOR) {
                c.ia.val_alias[v] = v;
            }
        }
    }

    PirIselFuncMaps maps;
    pir_isel_init_func_maps(mf, fn, s390x_vreg_spec, true, PIR_ISEL_ALLOCA_BY_VAL, 8u, &maps);
    c.val_vreg    = maps.val_vreg;
    c.alloca_slot = maps.alloca_slot;
    c.blk_map     = maps.blk_map;

    if (c.ia.val_alias) {
        for (uint32_t v = 0u; v < fn->values.len; ++v) {
            PirValueId av = c.ia.val_alias[v];
            if (av != v && av < fn->values.len) {
                c.val_vreg[v] = c.val_vreg[av];
            }
        }
    }

    s390_prescan_fusion(&c);

    c.cur_mblk = c.blk_map[0];

    /* Incoming ABI parameters: independent GP (%r2..%r6), FP (%f0/%f2/%f4/%f6), and VEC (%v24..%v31) counters. */
    uint32_t gp_idx = 0u, fp_idx = 0u, vec_idx = 0u;
    uint64_t stack_off = 0u;
    for (uint32_t i = 0u; i < fn->param_count; ++i) {
        const PirParamDecl *pd = &fn->params[i];
        bool is_vec = (pd->type.kind == PIR_TYPE_VECTOR);
        bool fp = !is_vec && pir_isel_is_fp_type(pd->type);
        uint8_t pw = s390_val_width(pd->type);
        MVReg pv = c.val_vreg[pd->val_id];

        if (is_vec) {
            mf->has_vec = true;
            if (vec_idx < 8u) {
                MInst ac = minst_make_1(MI_VEC_ABI_COPY, 16u, 0u, mop_vreg_def(pv));
                ac.aux_id    = S390_ARG_VEC[vec_idx];
                ac.aux_width = 0u; /* abi -> vreg */
                emit(&c, ac);
            } else {
                uint8_t vw = (pw > 8u) ? 16u : 8u;
                emit(&c, minst_make_2(MI_LOAD_INARG, vw, 0u, mop_vreg_def(pv), mop_imm((int64_t)stack_off)));
                stack_off += vw;
            }
            vec_idx++;
        } else if (fp) {
            if (fp_idx < 4u) {
                mf->vregs.data[pv].hint_preg = S390_ARG_FP[fp_idx];
                emit_copy_p2v(&c, pv, S390_ARG_FP[fp_idx], pw, 0u);
            } else {
                int64_t ioff = (int64_t)stack_off + (pw == 4u ? 4 : 0);
                emit(&c, minst_make_2(MI_LOAD_INARG, pw, 0u, mop_vreg_def(pv), mop_imm(ioff)));
                stack_off += 8u;
            }
            fp_idx++;
        } else {
            if (gp_idx < 5u) {
                mf->vregs.data[pv].hint_preg = S390_ARG_GP[gp_idx];
                emit_copy_p2v(&c, pv, S390_ARG_GP[gp_idx], 8u, 0u);
            } else {
                int64_t ioff = (int64_t)stack_off + (int64_t)(8u - pw);
                MInst ld = minst_make_2(MI_LOAD_INARG, pw, 0u, mop_vreg_def(pv), mop_imm(ioff));
                ld.is_signed = (pd->attrs & PIR_PATTR_SIGNEXT) != 0u;
                emit(&c, ld);
                stack_off += 8u;
            }
            gp_idx++;
        }
    }

    mf->is_variadic          = fn->is_variadic;
    mf->va_fixed_gp          = gp_idx < 5u ? gp_idx : 5u;
    mf->va_fixed_fp          = fp_idx < 4u ? fp_idx : 4u;
    mf->va_fixed_stack_bytes = stack_off;

    for (uint32_t r = 0u; r < maps.rpo_len && c.ok; ++r) {
        uint32_t pb = maps.blk_order[r];
        c.cur_pblk = pb;
        c.cur_mblk = c.blk_map[pb];
        const PirBlock *blk = &fn->blocks.data[pb];
        for (uint32_t j = 0u; j < blk->insts.len && c.ok; ++j) {
            uint32_t idx = blk->insts.data[j];
            if ((c.ia.inst_fused && c.ia.inst_fused[idx]) ||
                (c.skip_inst && c.skip_inst[idx])) {
                continue;
            }
            isel_inst(&c, idx, &fn->insts.data[idx]);
        }
    }

    if (c.ok && c.ia.props) {
        uint32_t init_vregs = mf->vregs.len;
        uint8_t *vreg_u16 = (uint8_t *)calloc((size_t)init_vregs + 1u, sizeof(uint8_t));
        if (!vreg_u16) abort();
        for (uint32_t v = 0u; v < fn->values.len; ++v) {
            if (c.ia.val_alias[v] == v &&
                (c.ia.props[v] & PIR_VPROP_U16_BOUNDED) != 0u &&
                c.val_vreg[v] < init_vregs) {
                vreg_u16[c.val_vreg[v]] = 1u;
            }
        }
        pir_mir_opt_lsr32(mf, &S390X_LSR_OPS, vreg_u16, init_vregs);
        free(vreg_u16);
    }

    free((void *)c.val_def);
    free(c.val_def_blk);
    free(c.use_count);
    free(c.skip_inst);
    free(c.div_for_rem);
    free(c.rot_or_amt);
    free(c.rot_or_val);
    pir_isel_int_analysis_free(&c.ia);
    pir_isel_free_func_maps(&maps);
    return c.ok;
}

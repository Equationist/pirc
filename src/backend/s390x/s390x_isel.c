/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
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
#include "analysis/cfg.h"

#include <stdlib.h>
#include <string.h>

typedef struct {
    const PirModule     *mod;
    const PirFunction   *fn;
    const PirTargetSpec *target;
    MFunc               *mf;
    PirDiag             *diag;
    MVReg               *val_vreg;
    uint32_t            *alloca_slot;
    uint32_t            *blk_map;
    uint32_t             cur_mblk;
    bool                 ok;
} S390xISelCtx;

static const MPReg S390_ARG_GP[5] = {
    S390_R2, S390_R3, S390_R4, S390_R5, S390_R6
};

static const MPReg S390_ARG_FP[4] = {
    S390_FP(0u), S390_FP(2u), S390_FP(4u), S390_FP(6u)
};

static bool s390_is_fp_type(PirType t) {
    return t.kind == PIR_TYPE_SCALAR &&
           (t.u.scalar == PIR_SCALAR_F32 || t.u.scalar == PIR_SCALAR_F64);
}

static uint8_t s390_val_width(PirType t) {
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
        case PIR_SCALAR_VALIST: return 8u;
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

static uint64_t eval_imm_u64(const PirOperand *op) {
    return op->u.imm_int.is_negative ? (UINT64_C(0) - op->u.imm_int.lo) : op->u.imm_int.lo;
}

static void emit_li(S390xISelCtx *c, MVReg dst, uint64_t val, uint32_t loc) {
    MInst li = minst_make(MI_T2_LI, 8u, loc);
    li.op_count = 2u;
    li.ops[0]   = mop_vreg_def(dst);
    li.ops[1]   = mop_imm((int64_t)val);
    emit(c, li);
}

static void emit_copy(S390xISelCtx *c, MVReg dst, MVReg src, uint8_t w, uint32_t loc) {
    MInst cp = minst_make(MI_COPY, w, loc);
    cp.op_count = 2u;
    cp.ops[0]   = mop_vreg_def(dst);
    cp.ops[1]   = mop_vreg_use(src);
    emit(c, cp);
}

static void emit_copy_v2p(S390xISelCtx *c, MPReg dst, MVReg src, uint8_t w, uint32_t loc) {
    MInst cp = minst_make(MI_COPY, w, loc);
    cp.op_count = 2u;
    cp.ops[0]   = mop_preg_def(dst);
    cp.ops[1]   = mop_vreg_use(src);
    emit(c, cp);
}

static void emit_copy_p2v(S390xISelCtx *c, MVReg dst, MPReg src, uint8_t w, uint32_t loc) {
    MInst cp = minst_make(MI_COPY, w, loc);
    cp.op_count = 2u;
    cp.ops[0]   = mop_vreg_def(dst);
    cp.ops[1]   = mop_preg_use(src);
    emit(c, cp);
}

static void emit_ext(S390xISelCtx *c, MVReg dst, MVReg src, uint8_t from_w, bool is_signed, uint32_t loc) {
    if (from_w >= 8u) {
        emit_copy(c, dst, src, 8u, loc);
        return;
    }
    MInst e = minst_make(MI_T2_EXT, from_w, loc);
    e.is_signed = is_signed;
    e.op_count  = 2u;
    e.ops[0]    = mop_vreg_def(dst);
    e.ops[1]    = mop_vreg_use(src);
    emit(c, e);
}

static void lookup_symbol_meta(const PirModule *mod, const char *name,
                               bool *out_is_func, bool *out_is_tls) {
    *out_is_func = false;
    *out_is_tls  = false;
    for (uint32_t i = 0u; i < mod->funcs.len; ++i) {
        if (strcmp(mod->funcs.data[i].name, name) == 0) {
            *out_is_func = true;
            return;
        }
    }
    for (uint32_t i = 0u; i < mod->globals.len; ++i) {
        if (strcmp(mod->globals.data[i].name, name) == 0) {
            *out_is_tls = (mod->globals.data[i].seg == PIR_GSEG_TLS);
            return;
        }
    }
}

static void emit_sym_addr(S390xISelCtx *c, MVReg dst, const char *name, int64_t offset, uint32_t loc) {
    bool is_func = false, is_tls = false;
    lookup_symbol_meta(c->mod, name, &is_func, &is_tls);
    MInst sa = minst_make(MI_T2_SYM_ADDR, 8u, loc);
    sa.op_count = 2u;
    sa.ops[0]   = mop_vreg_def(dst);
    sa.ops[1]   = mop_sym(name, is_func ? 0 : offset, is_func, is_tls, false);
    emit(c, sa);
    if (is_func && offset != 0) {
        MVReg t = new_gp(c);
        emit_copy(c, t, dst, 8u, loc);
        MInst ad = minst_make(MI_T2_ADDI, 8u, loc);
        ad.op_count = 3u;
        ad.ops[0]   = mop_vreg_def(dst);
        ad.ops[1]   = mop_vreg_use(t);
        ad.ops[2]   = mop_imm(offset);
        emit(c, ad);
    }
}

static void emit_load_imm_fp(S390xISelCtx *c, MVReg dst, uint64_t bits, uint8_t w, uint32_t loc) {
    MInst lf = minst_make(MI_T2_LOAD_IMM_FP, w, loc);
    lf.op_count = 2u;
    lf.ops[0]   = mop_vreg_def(dst);
    lf.ops[1]   = mop_imm((int64_t)bits);
    emit(c, lf);
}

static MVReg mat_op(S390xISelCtx *c, const PirOperand *op, uint32_t loc) {
    switch (op->kind) {
        case PIR_OPER_VAL:
            return c->val_vreg[op->u.val];
        case PIR_OPER_IMM_INT: {
            MVReg r = new_gp(c);
            emit_li(c, r, eval_imm_u64(op), loc);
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
        case PIR_OPER_INVOKE_RET:
        case PIR_OPER_INVOKE_EXN:
            break;
    }
    return new_gp(c);
}

static MVReg mat_ext(S390xISelCtx *c, const PirOperand *op, uint8_t w, bool is_signed, uint32_t loc) {
    MVReg v = mat_op(c, op, loc);
    if (w >= 8u) return v;
    MVReg r = new_gp(c);
    emit_ext(c, r, v, w, is_signed, loc);
    return r;
}

static void emit_branch_pcopy(S390xISelCtx *c, const PirBranchTarget *bt, uint32_t loc) {
    if (bt->arg_count == 0u) return;
    const PirBlock *dst_blk = &c->fn->blocks.data[bt->target];
    MPCopyEntry *ents = (MPCopyEntry *)calloc(bt->arg_count, sizeof(MPCopyEntry));
    if (!ents) abort();
    uint32_t cnt = 0u;

    for (uint32_t k = 0u; k < bt->arg_count; ++k) {
        PirValueId dv = dst_blk->params.data[k];
        const PirOperand *aop = &bt->args[k];
        MVReg dvreg = c->val_vreg[dv];
        const MVRegInfo *dvi = &c->mf->vregs.data[dvreg];
        ents[cnt].dst       = dvreg;
        ents[cnt].rclass    = dvi->rclass;
        ents[cnt].byte_size = dvi->byte_size;
        if (aop->kind == PIR_OPER_IMM_INT && dvi->rclass == MREG_CLASS_GP) {
            ents[cnt].src_is_imm = true;
            ents[cnt].imm_bits   = eval_imm_u64(aop);
        } else if (aop->kind == PIR_OPER_IMM_FLOAT && dvi->rclass == MREG_CLASS_FP) {
            ents[cnt].src_is_imm = true;
            ents[cnt].imm_bits   = aop->u.imm_float.bits;
        } else {
            ents[cnt].src_is_imm = false;
            ents[cnt].src        = mat_op(c, aop, loc);
        }
        cnt++;
    }
    if (cnt > 0u) {
        uint32_t pid = mfunc_add_pcopy(c->mf, ents, cnt);
        MInst pc = minst_make(MI_PCOPY, 8u, loc);
        pc.aux_id = pid;
        emit(c, pc);
    }
    free(ents);
}

static uint32_t resolve_edge_target(S390xISelCtx *c, const PirBranchTarget *bt, uint32_t loc) {
    uint32_t dst_mb = c->blk_map[bt->target];
    if (bt->arg_count == 0u) return dst_mb;
    uint32_t tramp = mfunc_new_block(c->mf, NULL);
    uint32_t saved = c->cur_mblk;
    c->cur_mblk = tramp;
    emit_branch_pcopy(c, bt, loc);
    MInst j = minst_make(MI_T2_B, 8u, loc);
    j.op_count = 1u; j.ops[0] = mop_block(dst_mb);
    emit(c, j);
    mfunc_add_edge(c->mf, tramp, dst_mb);
    c->cur_mblk = saved;
    return tramp;
}

static void emit_bin_rr(S390xISelCtx *c, MOpcode op, MVReg dst, MVReg a, MVReg b, uint32_t loc) {
    MInst m = minst_make(op, 8u, loc);
    m.op_count = 3u;
    m.ops[0] = mop_vreg_def(dst); m.ops[1] = mop_vreg_use(a); m.ops[2] = mop_vreg_use(b);
    emit(c, m);
}

static void isel_call(S390xISelCtx *c, const PirInst *inst, uint32_t loc) {
    c->mf->has_calls = true;
    bool is_ind = (inst->op == PIR_OP_CALL_INDIRECT);

    bool is_variadic = false;
    const PirParamDecl *callee_params = NULL;
    uint32_t callee_param_count = 0u;
    PirType ret_ty = inst->ty;

    if (!is_ind && inst->operands[0].u.sym.is_func &&
        inst->operands[0].u.sym.id < c->mod->funcs.len) {
        const PirFunction *cal = &c->mod->funcs.data[inst->operands[0].u.sym.id];
        is_variadic        = cal->is_variadic;
        callee_params      = cal->params;
        callee_param_count = cal->param_count;
        ret_ty             = cal->ret_type;
    } else if (is_ind && inst->sig_id < c->mod->sigs.len) {
        const PirSigDef *sig = &c->mod->sigs.data[inst->sig_id];
        is_variadic        = sig->is_variadic;
        callee_params      = sig->params;
        callee_param_count = sig->param_count;
        ret_ty             = sig->ret_type;
    }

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
            bool fp = s390_is_fp_type(op->type);
            uint8_t aw = s390_val_width(op->type);

            MVReg v = mat_op(c, op, loc);
            if (is_va_anon && fp && aw == 4u) {
                /* C default argument promotion: float -> double in variadic position. */
                MVReg f64r = new_fp(c, 8u);
                MInst cv = minst_make(MI_T2_FCVT_F2F, 8u, loc);
                cv.aux_width = 4u;
                cv.op_count = 2u; cv.ops[0] = mop_vreg_def(f64r); cv.ops[1] = mop_vreg_use(v);
                emit(c, cv);
                v = f64r;
            } else if (!fp && aw < 8u) {
                /* SystemZ ELF ABI: narrow integer args (in regs and stack slots) are sign/zero-extended
                 * to 64 bits; default to zero-extension unless PIR_PATTR_SIGNEXT is present. */
                bool sext = pd && ((pd->attrs & PIR_PATTR_SIGNEXT) != 0u);
                if (sext || (pd && (pd->attrs & PIR_PATTR_ZEROEXT) != 0u) || p0_gp >= 5u || is_va_anon) {
                    MVReg ev = new_gp(c);
                    emit_ext(c, ev, v, aw, sext, loc);
                    v = ev;
                }
            }
            if (!fp) p0_gp++;
            arg_vregs[i] = v;
        }
    }

    /* Pass 1: stack overflow args (gp_idx >= 5 or fp_idx >= 4), 8-byte slots at 160(%r15) + off. */
    uint32_t gp_idx = 0u, fp_idx = 0u;
    uint64_t stack_off = 0u;
    for (uint32_t i = 0u; i < nargs; ++i) {
        const PirOperand *op = &inst->operands[1u + i];
        bool is_va_anon = is_variadic && (i >= callee_param_count);
        bool fp = s390_is_fp_type(op->type);
        uint8_t aw = s390_val_width(op->type);
        if (fp) {
            uint8_t fw = (is_va_anon && aw == 4u) ? 8u : aw;
            if (fp_idx >= 4u) {
                /* f32 on stack occupies low 4 bytes (offset +4) in 8-byte big-endian slot, f64 at +0. */
                uint64_t soff = stack_off + (fw == 4u ? 4u : 0u);
                MInst st = minst_make(MI_STORE_OUTARG, fw, loc);
                st.op_count = 2u; st.ops[0] = mop_vreg_use(arg_vregs[i]); st.ops[1] = mop_imm((int64_t)soff);
                emit(c, st);
                stack_off += 8u;
            }
            fp_idx++;
        } else {
            if (gp_idx >= 5u) {
                /* Store full 64-bit extended value so big-endian low bytes sit at slot + (8 - width). */
                MInst st = minst_make(MI_STORE_OUTARG, 8u, loc);
                st.op_count = 2u; st.ops[0] = mop_vreg_use(arg_vregs[i]); st.ops[1] = mop_imm((int64_t)stack_off);
                emit(c, st);
                stack_off += 8u;
            }
            gp_idx++;
        }
    }
    if (stack_off > c->mf->max_out_args_bytes) c->mf->max_out_args_bytes = stack_off;

    /* Pass 2: pure vreg -> physical arg register copies (%r2..%r6, %f0/%f2/%f4/%f6). */
    gp_idx = 0u; fp_idx = 0u;
    for (uint32_t i = 0u; i < nargs; ++i) {
        const PirOperand *op = &inst->operands[1u + i];
        bool is_va_anon = is_variadic && (i >= callee_param_count);
        bool fp = s390_is_fp_type(op->type);
        uint8_t aw = s390_val_width(op->type);
        if (fp) {
            uint8_t fw = (is_va_anon && aw == 4u) ? 8u : aw;
            if (fp_idx < 4u) {
                emit_copy_v2p(c, S390_ARG_FP[fp_idx], arg_vregs[i], fw, loc);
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
        MInst cl = minst_make(MI_T2_CALL_IND, 8u, loc);
        cl.is_call = true;
        cl.op_count = 1u; cl.ops[0] = mop_vreg_use(ind_target);
        emit(c, cl);
    } else {
        MInst cl = minst_make(MI_T2_CALL, 8u, loc);
        cl.is_call = true;
        cl.op_count = 1u;
        cl.ops[0]   = mop_sym(inst->operands[0].u.sym.name, 0, true, false, false);
        emit(c, cl);
    }

    if (inst->results[0] != PIR_INVALID_ID) {
        MVReg dst = c->val_vreg[inst->results[0]];
        if (s390_is_fp_type(ret_ty)) {
            emit_copy_p2v(c, dst, S390_FP(0u), s390_val_width(ret_ty), loc);
        } else {
            emit_copy_p2v(c, dst, S390_R2, 8u, loc);
        }
    }

    free(arg_vregs);
}

static MCond pir_cmp_to_mcond(PirOpcode op) {
    switch ((int)op) {
        case PIR_OP_CMP_EQ:   return MCOND_EQ;
        case PIR_OP_CMP_NE:   return MCOND_NE;
        case PIR_OP_CMP_LT_S: return MCOND_LT;
        case PIR_OP_CMP_LE_S: return MCOND_LE;
        case PIR_OP_CMP_GT_S: return MCOND_GT;
        case PIR_OP_CMP_GE_S: return MCOND_GE;
        case PIR_OP_CMP_LT_U: return MCOND_CC;
        case PIR_OP_CMP_LE_U: return MCOND_LS;
        case PIR_OP_CMP_GT_U: return MCOND_HI;
        case PIR_OP_CMP_GE_U: return MCOND_CS;
        default:              return MCOND_EQ;
    }
}

static MCond pir_fcmp_to_mcond(PirOpcode op, uint32_t *out_unord) {
    *out_unord = 0u;
    switch ((int)op) {
        case PIR_OP_FCMP_OEQ: return MCOND_EQ;
        case PIR_OP_FCMP_ONE: return MCOND_NE;
        case PIR_OP_FCMP_OLT: return MCOND_LT;
        case PIR_OP_FCMP_OLE: return MCOND_LE;
        case PIR_OP_FCMP_OGT: return MCOND_GT;
        case PIR_OP_FCMP_OGE: return MCOND_GE;
        case PIR_OP_FCMP_UEQ: *out_unord = 1u; return MCOND_EQ;
        case PIR_OP_FCMP_UNE: *out_unord = 1u; return MCOND_NE;
        case PIR_OP_FCMP_ULT: *out_unord = 1u; return MCOND_LT;
        case PIR_OP_FCMP_ULE: *out_unord = 1u; return MCOND_LE;
        case PIR_OP_FCMP_UGT: *out_unord = 1u; return MCOND_GT;
        case PIR_OP_FCMP_UGE: *out_unord = 1u; return MCOND_GE;
        default:              return MCOND_EQ;
    }
}

/* Lower sub-word (1-byte / 2-byte) big-endian atomic RMW via 32-bit `cs` loop. */
static void isel_subword_atomic_rmw(S390xISelCtx *c, MVReg dst, MVReg ptr, MVReg val,
                                    uint8_t w, uint32_t rmw_op, uint32_t loc) {
    uint64_t elem_mask = (w == 1u) ? 0xFFu : 0xFFFFu;

    MVReg m3 = new_gp(c);    emit_li(c, m3, ~UINT64_C(3), loc);
    MVReg aptr = new_gp(c);  emit_bin_rr(c, MI_T2_AND, aptr, ptr, m3, loc);
    MVReg k3 = new_gp(c);    emit_li(c, k3, 3u, loc);
    MVReg boff = new_gp(c);  emit_bin_rr(c, MI_T2_AND, boff, ptr, k3, loc);
    MVReg k4mw = new_gp(c);  emit_li(c, k4mw, (uint64_t)(4u - w), loc);
    MVReg rev = new_gp(c);   emit_bin_rr(c, MI_T2_SUB, rev, k4mw, boff, loc);
    MVReg k3sh = new_gp(c);  emit_li(c, k3sh, 3u, loc);
    MVReg sh = new_gp(c);    emit_bin_rr(c, MI_T2_SHL, sh, rev, k3sh, loc);
    MVReg em = new_gp(c);    emit_li(c, em, elem_mask, loc);
    MVReg smask = new_gp(c); emit_bin_rr(c, MI_T2_SHL, smask, em, sh, loc);
    MVReg m1 = new_gp(c);    emit_li(c, m1, UINT64_MAX, loc);
    MVReg nmask = new_gp(c); emit_bin_rr(c, MI_T2_XOR, nmask, smask, m1, loc);

    uint32_t b_loop = mfunc_new_block(c->mf, NULL);
    uint32_t b_done = mfunc_new_block(c->mf, NULL);

    MInst jb = minst_make(MI_T2_B, 8u, loc);
    jb.op_count = 1u; jb.ops[0] = mop_block(b_loop);
    emit(c, jb);
    mfunc_add_edge(c->mf, c->cur_mblk, b_loop);

    c->cur_mblk = b_loop;
    MVReg cur = new_gp(c);
    MInst ld = minst_make(MI_T2_LD, 4u, loc);
    ld.is_signed = false;
    ld.op_count = 3u;
    ld.ops[0] = mop_vreg_def(cur); ld.ops[1] = mop_vreg_use(aptr); ld.ops[2] = mop_imm(0);
    emit(c, ld);

    MVReg shr_v = new_gp(c); emit_bin_rr(c, MI_T2_LSR, shr_v, cur, sh, loc);
    MVReg old_v = new_gp(c); emit_bin_rr(c, MI_T2_AND, old_v, shr_v, em, loc);

    MVReg nv = new_gp(c);
    if (rmw_op == 0u)      emit_bin_rr(c, MI_T2_ADD, nv, old_v, val, loc);
    else if (rmw_op == 1u) emit_bin_rr(c, MI_T2_SUB, nv, old_v, val, loc);
    else if (rmw_op == 2u) emit_bin_rr(c, MI_T2_AND, nv, old_v, val, loc);
    else if (rmw_op == 3u) emit_bin_rr(c, MI_T2_OR,  nv, old_v, val, loc);
    else if (rmw_op == 4u) emit_bin_rr(c, MI_T2_XOR, nv, old_v, val, loc);
    else                   emit_copy(c, nv, val, 8u, loc);

    MVReg nv_m = new_gp(c);  emit_bin_rr(c, MI_T2_AND, nv_m, nv, em, loc);
    MVReg nv_s = new_gp(c);  emit_bin_rr(c, MI_T2_SHL, nv_s, nv_m, sh, loc);
    MVReg clr = new_gp(c);   emit_bin_rr(c, MI_T2_AND, clr, cur, nmask, loc);
    MVReg des = new_gp(c);   emit_bin_rr(c, MI_T2_OR,  des, clr, nv_s, loc);

    MVReg got = new_gp(c);
    MVReg ok  = new_gp(c);
    MInst cas = minst_make(MI_T2_ATOMIC_CAS, 4u, loc);
    cas.op_count = 5u;
    cas.ops[0] = mop_vreg_def(got); cas.ops[1] = mop_vreg_def(ok);
    cas.ops[2] = mop_vreg_use(aptr); cas.ops[3] = mop_vreg_use(cur); cas.ops[4] = mop_vreg_use(des);
    emit(c, cas);

    emit_copy(c, dst, old_v, 8u, loc);

    MInst bn = minst_make(MI_T2_BR_NZ, 8u, loc);
    bn.op_count = 2u; bn.ops[0] = mop_vreg_use(ok); bn.ops[1] = mop_block(b_done);
    emit(c, bn);
    MInst jr = minst_make(MI_T2_B, 8u, loc);
    jr.op_count = 1u; jr.ops[0] = mop_block(b_loop);
    emit(c, jr);
    mfunc_add_edge(c->mf, b_loop, b_done);
    mfunc_add_edge(c->mf, b_loop, b_loop);

    c->cur_mblk = b_done;
}

/* Lower sub-word (1-byte / 2-byte) big-endian atomic CAS via 32-bit `cs` loop. */
static void isel_subword_atomic_cas(S390xISelCtx *c, MVReg old_r, MVReg ok_r,
                                    MVReg ptr, MVReg exp, MVReg des_in, uint8_t w, uint32_t loc) {
    uint64_t elem_mask = (w == 1u) ? 0xFFu : 0xFFFFu;

    MVReg m3 = new_gp(c);    emit_li(c, m3, ~UINT64_C(3), loc);
    MVReg aptr = new_gp(c);  emit_bin_rr(c, MI_T2_AND, aptr, ptr, m3, loc);
    MVReg k3 = new_gp(c);    emit_li(c, k3, 3u, loc);
    MVReg boff = new_gp(c);  emit_bin_rr(c, MI_T2_AND, boff, ptr, k3, loc);
    MVReg k4mw = new_gp(c);  emit_li(c, k4mw, (uint64_t)(4u - w), loc);
    MVReg rev = new_gp(c);   emit_bin_rr(c, MI_T2_SUB, rev, k4mw, boff, loc);
    MVReg k3sh = new_gp(c);  emit_li(c, k3sh, 3u, loc);
    MVReg sh = new_gp(c);    emit_bin_rr(c, MI_T2_SHL, sh, rev, k3sh, loc);
    MVReg em = new_gp(c);    emit_li(c, em, elem_mask, loc);
    MVReg smask = new_gp(c); emit_bin_rr(c, MI_T2_SHL, smask, em, sh, loc);
    MVReg m1 = new_gp(c);    emit_li(c, m1, UINT64_MAX, loc);
    MVReg nmask = new_gp(c); emit_bin_rr(c, MI_T2_XOR, nmask, smask, m1, loc);
    MVReg exp_m = new_gp(c); emit_bin_rr(c, MI_T2_AND, exp_m, exp, em, loc);
    MVReg des_m = new_gp(c); emit_bin_rr(c, MI_T2_AND, des_m, des_in, em, loc);
    MVReg des_s = new_gp(c); emit_bin_rr(c, MI_T2_SHL, des_s, des_m, sh, loc);

    uint32_t b_loop = mfunc_new_block(c->mf, NULL);
    uint32_t b_try  = mfunc_new_block(c->mf, NULL);
    uint32_t b_fail = mfunc_new_block(c->mf, NULL);
    uint32_t b_done = mfunc_new_block(c->mf, NULL);

    MInst jb = minst_make(MI_T2_B, 8u, loc);
    jb.op_count = 1u; jb.ops[0] = mop_block(b_loop);
    emit(c, jb);
    mfunc_add_edge(c->mf, c->cur_mblk, b_loop);

    c->cur_mblk = b_loop;
    MVReg cur = new_gp(c);
    MInst ld = minst_make(MI_T2_LD, 4u, loc);
    ld.is_signed = false;
    ld.op_count = 3u;
    ld.ops[0] = mop_vreg_def(cur); ld.ops[1] = mop_vreg_use(aptr); ld.ops[2] = mop_imm(0);
    emit(c, ld);

    MVReg shr_v = new_gp(c); emit_bin_rr(c, MI_T2_LSR, shr_v, cur, sh, loc);
    MVReg old_v = new_gp(c); emit_bin_rr(c, MI_T2_AND, old_v, shr_v, em, loc);
    emit_copy(c, old_r, old_v, 8u, loc);

    MInst bne = minst_make(MI_T2_BC, 8u, loc);
    bne.op_count = 4u;
    bne.ops[0] = mop_vreg_use(old_v); bne.ops[1] = mop_vreg_use(exp_m);
    bne.ops[2] = mop_cond(MCOND_NE); bne.ops[3] = mop_block(b_fail);
    emit(c, bne);
    MInst jt = minst_make(MI_T2_B, 8u, loc);
    jt.op_count = 1u; jt.ops[0] = mop_block(b_try);
    emit(c, jt);
    mfunc_add_edge(c->mf, b_loop, b_fail);
    mfunc_add_edge(c->mf, b_loop, b_try);

    c->cur_mblk = b_try;
    MVReg clr = new_gp(c); emit_bin_rr(c, MI_T2_AND, clr, cur, nmask, loc);
    MVReg des = new_gp(c); emit_bin_rr(c, MI_T2_OR,  des, clr, des_s, loc);
    MVReg got = new_gp(c);
    MVReg ok  = new_gp(c);
    MInst cas = minst_make(MI_T2_ATOMIC_CAS, 4u, loc);
    cas.op_count = 5u;
    cas.ops[0] = mop_vreg_def(got); cas.ops[1] = mop_vreg_def(ok);
    cas.ops[2] = mop_vreg_use(aptr); cas.ops[3] = mop_vreg_use(cur); cas.ops[4] = mop_vreg_use(des);
    emit(c, cas);
    emit_copy(c, ok_r, ok, 8u, loc);

    MInst bn = minst_make(MI_T2_BR_NZ, 8u, loc);
    bn.op_count = 2u; bn.ops[0] = mop_vreg_use(ok); bn.ops[1] = mop_block(b_done);
    emit(c, bn);
    MInst jr = minst_make(MI_T2_B, 8u, loc);
    jr.op_count = 1u; jr.ops[0] = mop_block(b_loop);
    emit(c, jr);
    mfunc_add_edge(c->mf, b_try, b_done);
    mfunc_add_edge(c->mf, b_try, b_loop);

    c->cur_mblk = b_fail;
    emit_li(c, ok_r, 0u, loc);
    MInst jf = minst_make(MI_T2_B, 8u, loc);
    jf.op_count = 1u; jf.ops[0] = mop_block(b_done);
    emit(c, jf);
    mfunc_add_edge(c->mf, b_fail, b_done);

    c->cur_mblk = b_done;
}

static void isel_inst(S390xISelCtx *c, const PirInst *inst) {
    uint32_t loc = inst->loc_idx;
    uint8_t  w   = s390_val_width(inst->ty);

    switch ((int)inst->op) {
        case PIR_OP_CONST:
        case PIR_OP_ADDR: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg src = mat_op(c, &inst->operands[0], loc);
            emit_copy(c, dst, src, s390_is_fp_type(inst->ty) ? w : 8u, loc);
            break;
        }

        case PIR_OP_STACKSAVE: {
            MVReg dst = c->val_vreg[inst->results[0]];
            emit_copy_p2v(c, dst, S390_SP, 8u, loc);
            break;
        }

        case PIR_OP_STACKRESTORE: {
            MVReg src = mat_op(c, &inst->operands[0], loc);
            emit_copy_v2p(c, S390_SP, src, 8u, loc);
            break;
        }

        case PIR_OP_ALLOCA_PTR: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint32_t sid = c->alloca_slot[inst->results[0]];
            MInst fa = minst_make(MI_FRAME_ADDR, 8u, loc);
            fa.op_count = 3u;
            fa.ops[0] = mop_vreg_def(dst); fa.ops[1] = mop_slot(sid); fa.ops[2] = mop_imm(0);
            emit(c, fa);
            break;
        }

        case PIR_OP_ALLOCA_DYN: {
            c->mf->has_alloca_dyn = true;
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg sz  = mat_op(c, &inst->operands[0], loc);
            MInst adj = minst_make(MI_T2_ADJ_SP, 8u, loc);
            adj.op_count = 3u;
            adj.ops[0] = mop_vreg_def(dst);
            adj.ops[1] = mop_vreg_use(sz);
            adj.ops[2] = mop_imm((int64_t)(inst->align > 16u ? inst->align : 16u));
            emit(c, adj);
            break;
        }

        case PIR_OP_PTR_ADD: {
            MVReg dst  = c->val_vreg[inst->results[0]];
            MVReg base = mat_op(c, &inst->operands[0], loc);
            if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                int64_t imm = (int64_t)eval_imm_u64(&inst->operands[1]);
                MInst ad = minst_make(MI_T2_ADDI, 8u, loc);
                ad.op_count = 3u;
                ad.ops[0] = mop_vreg_def(dst); ad.ops[1] = mop_vreg_use(base); ad.ops[2] = mop_imm(imm);
                emit(c, ad);
            } else {
                uint8_t ow = s390_val_width(inst->operands[1].type);
                MVReg off = mat_ext(c, &inst->operands[1], ow, true, loc);
                emit_bin_rr(c, MI_T2_ADD, dst, base, off, loc);
            }
            break;
        }

        case PIR_OP_LOAD: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg ptr = mat_op(c, &inst->operands[0], loc);
            if (s390_is_fp_type(inst->ty)) {
                MInst ld = minst_make(MI_T2_VLD, w, loc);
                ld.op_count = 3u;
                ld.ops[0] = mop_vreg_def(dst); ld.ops[1] = mop_vreg_use(ptr); ld.ops[2] = mop_imm(0);
                emit(c, ld);
            } else {
                MInst ld = minst_make(MI_T2_LD, w, loc);
                ld.is_signed = false;
                ld.op_count = 3u;
                ld.ops[0] = mop_vreg_def(dst); ld.ops[1] = mop_vreg_use(ptr); ld.ops[2] = mop_imm(0);
                emit(c, ld);
            }
            break;
        }

        case PIR_OP_STORE: {
            uint8_t sw = s390_val_width(inst->operands[0].type);
            MVReg val = mat_op(c, &inst->operands[0], loc);
            MVReg ptr = mat_op(c, &inst->operands[1], loc);
            if (s390_is_fp_type(inst->operands[0].type)) {
                MInst st = minst_make(MI_T2_VST, sw, loc);
                st.op_count = 3u;
                st.ops[0] = mop_vreg_use(val); st.ops[1] = mop_vreg_use(ptr); st.ops[2] = mop_imm(0);
                emit(c, st);
            } else {
                MInst st = minst_make(MI_T2_ST, sw, loc);
                st.op_count = 3u;
                st.ops[0] = mop_vreg_use(val); st.ops[1] = mop_vreg_use(ptr); st.ops[2] = mop_imm(0);
                emit(c, st);
            }
            break;
        }

        case PIR_OP_ADD: case PIR_OP_SUB: case PIR_OP_MUL:
        case PIR_OP_AND: case PIR_OP_OR:  case PIR_OP_XOR: {
            MVReg dst = c->val_vreg[inst->results[0]];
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
                MVReg sh = new_gp(c); emit_li(c, sh, (uint64_t)w * 8u, loc);
                emit_bin_rr(c, is_s ? MI_T2_ASR : MI_T2_LSR, hi, prod, sh, loc);
            } else {
                MInst mw = minst_make(MI_T2_MUL, 8u, loc);
                mw.aux_id   = is_s ? 2u : 1u; /* 1=umul128, 2=smul128 */
                mw.op_count = 4u;
                mw.ops[0]   = mop_vreg_def_ec(lo);
                mw.ops[1]   = mop_vreg_def_ec(hi);
                mw.ops[2]   = mop_vreg_use(a);
                mw.ops[3]   = mop_vreg_use(b);
                emit(c, mw);
            }
            break;
        }

        case PIR_OP_SHL: case PIR_OP_SHR: case PIR_OP_SAR: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg a = (inst->op == PIR_OP_SHR) ? mat_ext(c, &inst->operands[0], w, false, loc)
                    : (inst->op == PIR_OP_SAR) ? mat_ext(c, &inst->operands[0], w, true, loc)
                                               : mat_op(c, &inst->operands[0], loc);
            MVReg b = mat_op(c, &inst->operands[1], loc);
            uint64_t mask = (w == 1u) ? 7u : (w == 2u) ? 15u : (w == 4u) ? 31u : 63u;
            MVReg mreg = new_gp(c); emit_li(c, mreg, mask, loc);
            MVReg cnt = new_gp(c);  emit_bin_rr(c, MI_T2_AND, cnt, b, mreg, loc);
            MOpcode mop = (inst->op == PIR_OP_SHL) ? MI_T2_SHL
                        : (inst->op == PIR_OP_SHR) ? MI_T2_LSR : MI_T2_ASR;
            emit_bin_rr(c, mop, dst, a, cnt, loc);
            break;
        }

        case PIR_OP_DIV_S: case PIR_OP_DIV_U:
        case PIR_OP_REM_S: case PIR_OP_REM_U: {
            bool is_s   = (inst->op == PIR_OP_DIV_S || inst->op == PIR_OP_REM_S);
            bool is_rem = (inst->op == PIR_OP_REM_S || inst->op == PIR_OP_REM_U);
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg a = mat_ext(c, &inst->operands[0], w, is_s, loc);
            MVReg b = mat_ext(c, &inst->operands[1], w, is_s, loc);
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
            emit_ext(c, dst, a, w, false, loc);
            break;
        }

        case PIR_OP_ZEXT: case PIR_OP_SEXT: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg a = mat_op(c, &inst->operands[0], loc);
            uint8_t sw = s390_val_width(inst->operands[0].type);
            emit_ext(c, dst, a, sw, inst->op == PIR_OP_SEXT, loc);
            break;
        }

        case PIR_OP_PTRTOINT: case PIR_OP_INTTOPTR: {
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
            bool dst_fp = s390_is_fp_type(inst->ty);
            bool src_fp = s390_is_fp_type(inst->operands[0].type);
            if (dst_fp && !src_fp) {
                MInst mv = minst_make(MI_T2_VMOV_G2S, w, loc);
                mv.op_count = 2u; mv.ops[0] = mop_vreg_def(dst); mv.ops[1] = mop_vreg_use(a);
                emit(c, mv);
            } else if (!dst_fp && src_fp) {
                MInst mv = minst_make(MI_T2_VMOV_S2G, s390_val_width(inst->operands[0].type), loc);
                mv.op_count = 2u; mv.ops[0] = mop_vreg_def(dst); mv.ops[1] = mop_vreg_use(a);
                emit(c, mv);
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
            bool is_s = (inst->op == PIR_OP_CMP_LT_S || inst->op == PIR_OP_CMP_LE_S ||
                         inst->op == PIR_OP_CMP_GT_S || inst->op == PIR_OP_CMP_GE_S);
            MVReg a = mat_ext(c, &inst->operands[0], cw, is_s, loc);
            MVReg b = mat_ext(c, &inst->operands[1], cw, is_s, loc);
            MInst sc = minst_make(MI_T2_CMP_SET, 8u, loc);
            sc.op_count = 4u;
            sc.ops[0] = mop_vreg_def(dst);
            sc.ops[1] = mop_vreg_use(a);
            sc.ops[2] = mop_vreg_use(b);
            sc.ops[3] = mop_cond(pir_cmp_to_mcond(inst->op));
            emit(c, sc);
            break;
        }

        case PIR_OP_SELECT: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg cond = mat_op(c, &inst->operands[0], loc);
            MVReg tv = mat_op(c, &inst->operands[1], loc);
            MVReg fv = mat_op(c, &inst->operands[2], loc);
            bool fp = s390_is_fp_type(inst->ty);
            MInst sel = minst_make(fp ? MI_T2_FSELECT : MI_T2_SELECT, fp ? w : 8u, loc);
            sel.op_count = 4u;
            sel.ops[0] = mop_vreg_def(dst);
            sel.ops[1] = mop_vreg_use(cond);
            sel.ops[2] = mop_vreg_use(tv);
            sel.ops[3] = mop_vreg_use(fv);
            emit(c, sel);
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
            MInst m = minst_make(MI_T2_FNEG, w, loc);
            m.op_count = 2u; m.ops[0] = mop_vreg_def(dst); m.ops[1] = mop_vreg_use(a);
            emit(c, m);
            break;
        }

        case PIR_OP_FPEXT: case PIR_OP_FPTRUNC: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg a = mat_op(c, &inst->operands[0], loc);
            MInst m = minst_make(MI_T2_FCVT_F2F, w, loc);
            m.aux_width = s390_val_width(inst->operands[0].type);
            m.op_count = 2u; m.ops[0] = mop_vreg_def(dst); m.ops[1] = mop_vreg_use(a);
            emit(c, m);
            break;
        }

        case PIR_OP_SITOFP: case PIR_OP_UITOFP: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t sw = s390_val_width(inst->operands[0].type);
            bool is_s = (inst->op == PIR_OP_SITOFP);
            MVReg a = mat_ext(c, &inst->operands[0], sw, is_s, loc);
            MInst m = minst_make(MI_T2_FCVT_I2F, w, loc);
            m.is_signed = is_s;
            m.aux_width = 8u;
            m.op_count = 2u; m.ops[0] = mop_vreg_def(dst); m.ops[1] = mop_vreg_use(a);
            emit(c, m);
            break;
        }

        case PIR_OP_FPTOSI: case PIR_OP_FPTOUI: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg a = mat_op(c, &inst->operands[0], loc);
            MInst m = minst_make(MI_T2_FCVT_F2I, w, loc);
            m.is_signed = (inst->op == PIR_OP_FPTOSI);
            m.aux_width = s390_val_width(inst->operands[0].type);
            m.op_count = 2u; m.ops[0] = mop_vreg_def(dst); m.ops[1] = mop_vreg_use(a);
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
            MCond mc = pir_fcmp_to_mcond(inst->op, &unord);
            MInst fc = minst_make(MI_T2_FCMP_SET, s390_val_width(inst->operands[0].type), loc);
            fc.aux_id   = unord;
            fc.op_count = 4u;
            fc.ops[0] = mop_vreg_def(dst);
            fc.ops[1] = mop_vreg_use(a);
            fc.ops[2] = mop_vreg_use(b);
            fc.ops[3] = mop_cond(mc);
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
            MInst ld = minst_make(MI_T2_LD, w, loc);
            ld.is_signed = false;
            ld.op_count = 3u;
            ld.ops[0] = mop_vreg_def(dst); ld.ops[1] = mop_vreg_use(ptr); ld.ops[2] = mop_imm(0);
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
            MInst st = minst_make(MI_T2_ST, sw, loc);
            st.op_count = 3u;
            st.ops[0] = mop_vreg_use(val); st.ops[1] = mop_vreg_use(ptr); st.ops[2] = mop_imm(0);
            emit(c, st);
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
                MInst rmw = minst_make(MI_T2_ATOMIC_RMW, w, loc);
                rmw.aux_id = (uint32_t)inst->rmw_op;
                rmw.op_count = 3u;
                rmw.ops[0] = mop_vreg_def(dst); rmw.ops[1] = mop_vreg_use(ptr); rmw.ops[2] = mop_vreg_use(val);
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
            MInst cl = minst_make(MI_T2_CALL, 8u, loc);
            cl.is_call = true;
            cl.op_count = 1u; cl.ops[0] = mop_sym(nm, 0, true, false, false);
            emit(c, cl);
            break;
        }

        case PIR_OP_VA_START: {
            MVReg ap = mat_op(c, &inst->operands[0], loc);
            MInst vs = minst_make(MI_VA_START, 8u, loc);
            vs.op_count = 1u; vs.ops[0] = mop_vreg_use(ap);
            emit(c, vs);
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
                MInst ld = minst_make(MI_T2_LD, 8u, loc);
                ld.op_count = 3u;
                ld.ops[0] = mop_vreg_def(tmp); ld.ops[1] = mop_vreg_use(src); ld.ops[2] = mop_imm(off);
                emit(c, ld);
                MInst st = minst_make(MI_T2_ST, 8u, loc);
                st.op_count = 3u;
                st.ops[0] = mop_vreg_use(tmp); st.ops[1] = mop_vreg_use(dst); st.ops[2] = mop_imm(off);
                emit(c, st);
            }
            break;
        }

        case PIR_OP_JMP: {
            emit_branch_pcopy(c, &inst->targets[0], loc);
            uint32_t dst_mb = c->blk_map[inst->targets[0].target];
            MInst j = minst_make(MI_T2_B, 8u, loc);
            j.op_count = 1u; j.ops[0] = mop_block(dst_mb);
            emit(c, j);
            mfunc_add_edge(c->mf, c->cur_mblk, dst_mb);
            break;
        }

        case PIR_OP_BR: {
            uint8_t cw = s390_val_width(inst->operands[0].type);
            MVReg cond = mat_ext(c, &inst->operands[0], cw, false, loc);
            uint32_t t_mb = resolve_edge_target(c, &inst->targets[0], loc);
            uint32_t f_mb = resolve_edge_target(c, &inst->targets[1], loc);
            MInst bn = minst_make(MI_T2_BR_NZ, 8u, loc);
            bn.op_count = 2u; bn.ops[0] = mop_vreg_use(cond); bn.ops[1] = mop_block(t_mb);
            emit(c, bn);
            MInst jf = minst_make(MI_T2_B, 8u, loc);
            jf.op_count = 1u; jf.ops[0] = mop_block(f_mb);
            emit(c, jf);
            mfunc_add_edge(c->mf, c->cur_mblk, t_mb);
            mfunc_add_edge(c->mf, c->cur_mblk, f_mb);
            break;
        }

        case PIR_OP_SWITCH: {
            uint8_t cw = s390_val_width(inst->operands[0].type);
            MVReg val = mat_ext(c, &inst->operands[0], cw, false, loc);
            uint32_t def_mb = resolve_edge_target(c, &inst->targets[0], loc);
            uint32_t nc = inst->switch_case_count;

            bool use_tbl = false;
            int64_t lo_k = 0, hi_k = 0;
            if (nc >= 4u && cw <= 4u) {
                uint64_t r0 = inst->switch_cases[0].is_negative
                              ? (UINT64_C(0) - inst->switch_cases[0].case_lo)
                              : inst->switch_cases[0].case_lo;
                lo_k = hi_k = (int64_t)(int32_t)(r0 & 0xFFFFFFFFu);
                for (uint32_t k = 1u; k < nc; ++k) {
                    uint64_t rk = inst->switch_cases[k].is_negative
                                  ? (UINT64_C(0) - inst->switch_cases[k].case_lo)
                                  : inst->switch_cases[k].case_lo;
                    int64_t kv = (int64_t)(int32_t)(rk & 0xFFFFFFFFu);
                    if (kv < lo_k) lo_k = kv;
                    if (kv > hi_k) hi_k = kv;
                }
                int64_t span = hi_k - lo_k;
                if (span >= 0 && (uint64_t)span <= (uint64_t)nc * 2u + 16u && span <= 1024) {
                    use_tbl = true;
                }
            }

            if (use_tbl) {
                uint32_t nent = (uint32_t)(hi_k - lo_k + 1);
                uint32_t *targs = (uint32_t *)malloc((size_t)nent * sizeof(uint32_t));
                if (!targs) abort();
                for (uint32_t e = 0u; e < nent; ++e) targs[e] = def_mb;
                for (uint32_t k = 0u; k < nc; ++k) {
                    uint64_t rk = inst->switch_cases[k].is_negative
                                  ? (UINT64_C(0) - inst->switch_cases[k].case_lo)
                                  : inst->switch_cases[k].case_lo;
                    int64_t kv = (int64_t)(int32_t)(rk & 0xFFFFFFFFu);
                    uint32_t idx = (uint32_t)(kv - lo_k);
                    targs[idx] = resolve_edge_target(c, &inst->switch_cases[k].target, loc);
                }
                uint32_t jtid = mfunc_add_jtable(c->mf, lo_k, nent, targs, def_mb);
                free(targs);

                MVReg idx = new_gp(c);
                if (lo_k == 0) {
                    emit_copy(c, idx, val, 8u, loc);
                } else {
                    MInst ad = minst_make(MI_T2_ADDI, 8u, loc);
                    ad.op_count = 3u; ad.ops[0] = mop_vreg_def(idx); ad.ops[1] = mop_vreg_use(val); ad.ops[2] = mop_imm(-lo_k);
                    emit(c, ad);
                }
                MVReg lim = new_gp(c); emit_li(c, lim, nent, loc);
                MInst br = minst_make(MI_T2_BC, 8u, loc);
                br.op_count = 4u;
                br.ops[0] = mop_vreg_use(idx); br.ops[1] = mop_vreg_use(lim);
                br.ops[2] = mop_cond(MCOND_CS); br.ops[3] = mop_block(def_mb);
                emit(c, br);

                MInst sw = minst_make(MI_T2_SWITCH_TBL, 8u, loc);
                sw.op_count = 2u; sw.ops[0] = mop_vreg_use(idx); sw.ops[1] = mop_jtable(jtid);
                emit(c, sw);

                mfunc_add_edge(c->mf, c->cur_mblk, def_mb);
                const MJTable *jt = &c->mf->jtables.data[jtid];
                for (uint32_t e = 0u; e < jt->num_entries; ++e) {
                    mfunc_add_edge(c->mf, c->cur_mblk, jt->targets[e]);
                }
            } else {
                for (uint32_t k = 0u; k < nc; ++k) {
                    uint32_t tgt_mb = resolve_edge_target(c, &inst->switch_cases[k].target, loc);
                    uint64_t rk = inst->switch_cases[k].is_negative
                                  ? (UINT64_C(0) - inst->switch_cases[k].case_lo)
                                  : inst->switch_cases[k].case_lo;
                    if (cw == 1u) rk &= 0xFFu;
                    else if (cw == 2u) rk &= 0xFFFFu;
                    else if (cw == 4u) rk &= 0xFFFFFFFFu;
                    MVReg kv_r = new_gp(c); emit_li(c, kv_r, rk, loc);
                    MInst br = minst_make(MI_T2_BC, 8u, loc);
                    br.op_count = 4u;
                    br.ops[0] = mop_vreg_use(val); br.ops[1] = mop_vreg_use(kv_r);
                    br.ops[2] = mop_cond(MCOND_EQ); br.ops[3] = mop_block(tgt_mb);
                    emit(c, br);
                    mfunc_add_edge(c->mf, c->cur_mblk, tgt_mb);
                }
                MInst jd = minst_make(MI_T2_B, 8u, loc);
                jd.op_count = 1u; jd.ops[0] = mop_block(def_mb);
                emit(c, jd);
                mfunc_add_edge(c->mf, c->cur_mblk, def_mb);
            }
            break;
        }

        case PIR_OP_RET: {
            if (inst->operand_count > 0u) {
                PirType rty = c->fn->ret_type;
                MVReg rv = mat_op(c, &inst->operands[0], loc);
                if (s390_is_fp_type(rty)) {
                    emit_copy_v2p(c, S390_FP(0u), rv, s390_val_width(rty), loc);
                } else {
                    emit_copy_v2p(c, S390_R2, rv, 8u, loc);
                }
            }
            MInst rt = minst_make(MI_T2_RET, 8u, loc);
            emit(c, rt);
            break;
        }

        case PIR_OP_UNREACHABLE:
        case PIR_OP_TRAP: {
            MInst tr = minst_make(MI_T2_TRAP, 8u, loc);
            emit(c, tr);
            break;
        }

        default:
            pir_diag_error(c->diag, inst->src_line, 0u,
                           "s390x isel: unsupported LIR opcode %d", (int)inst->op);
            c->ok = false;
            break;
    }
}

bool pir_s390x_isel_func(const PirModule *mod, const PirFunction *fn, uint32_t fn_index,
                         const PirTargetSpec *target, MFunc *mf, PirDiag *diag) {
    mfunc_init(mf, fn, fn_index, target);

    PirCfg cfg;
    pir_cfg_build(&cfg, fn);

    S390xISelCtx c;
    memset(&c, 0, sizeof(c));
    c.mod    = mod;
    c.fn     = fn;
    c.target = target;
    c.mf     = mf;
    c.diag   = diag;
    c.ok     = true;

    c.val_vreg    = (MVReg *)malloc((size_t)(fn->values.len + 1u) * sizeof(MVReg));
    c.alloca_slot = (uint32_t *)calloc((size_t)(fn->values.len + 1u), sizeof(uint32_t));
    c.blk_map     = (uint32_t *)malloc((size_t)(fn->blocks.len + 1u) * sizeof(uint32_t));
    if (!c.val_vreg || !c.alloca_slot || !c.blk_map) abort();

    for (uint32_t i = 0u; i < fn->values.len; ++i) {
        PirType t = fn->values.data[i].type;
        if (s390_is_fp_type(t)) {
            c.val_vreg[i] = new_fp(&c, s390_val_width(t));
        } else {
            c.val_vreg[i] = new_gp(&c);
        }
    }

    for (uint32_t r = 0u; r < cfg.rpo_len; ++r) {
        uint32_t pb = cfg.rpo[r];
        c.blk_map[pb] = mfunc_new_block(mf, fn->blocks.data[pb].label);
    }

    for (uint32_t r = 0u; r < cfg.rpo_len; ++r) {
        const PirBlock *blk = &fn->blocks.data[cfg.rpo[r]];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            if (ins->op == PIR_OP_ALLOCA_PTR && ins->results[0] != PIR_INVALID_ID) {
                uint64_t sz = ins->imm_u64 > 0u ? ins->imm_u64 : 1u;
                uint32_t al = ins->align > 0u ? ins->align : 8u;
                c.alloca_slot[ins->results[0]] = mfunc_add_slot(mf, sz, al, false);
            }
        }
    }

    c.cur_mblk = c.blk_map[0];

    /* Incoming ABI parameters: independent GP (%r2..%r6) and FP (%f0/%f2/%f4/%f6) counters. */
    uint32_t gp_idx = 0u, fp_idx = 0u;
    uint64_t stack_off = 0u;
    for (uint32_t i = 0u; i < fn->param_count; ++i) {
        const PirParamDecl *pd = &fn->params[i];
        bool fp = s390_is_fp_type(pd->type);
        uint8_t pw = s390_val_width(pd->type);
        MVReg pv = c.val_vreg[pd->val_id];

        if (fp) {
            if (fp_idx < 4u) {
                emit_copy_p2v(&c, pv, S390_ARG_FP[fp_idx], pw, 0u);
            } else {
                int64_t ioff = (int64_t)stack_off + (pw == 4u ? 4 : 0);
                MInst ld = minst_make(MI_LOAD_INARG, pw, 0u);
                ld.op_count = 2u; ld.ops[0] = mop_vreg_def(pv); ld.ops[1] = mop_imm(ioff);
                emit(&c, ld);
                stack_off += 8u;
            }
            fp_idx++;
        } else {
            if (gp_idx < 5u) {
                emit_copy_p2v(&c, pv, S390_ARG_GP[gp_idx], 8u, 0u);
            } else {
                int64_t ioff = (int64_t)stack_off + (int64_t)(8u - pw);
                MInst ld = minst_make(MI_LOAD_INARG, pw, 0u);
                ld.op_count = 2u; ld.ops[0] = mop_vreg_def(pv); ld.ops[1] = mop_imm(ioff);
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

    for (uint32_t r = 0u; r < cfg.rpo_len && c.ok; ++r) {
        uint32_t pb = cfg.rpo[r];
        c.cur_mblk = c.blk_map[pb];
        const PirBlock *blk = &fn->blocks.data[pb];
        for (uint32_t j = 0u; j < blk->insts.len && c.ok; ++j) {
            isel_inst(&c, &fn->insts.data[blk->insts.data[j]]);
        }
    }

    pir_cfg_destroy(&cfg);
    free(c.val_vreg);
    free(c.alloca_slot);
    free(c.blk_map);
    return c.ok;
}

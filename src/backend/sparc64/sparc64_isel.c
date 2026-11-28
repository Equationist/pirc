/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

/*
 * SPARC 64-bit Big-Endian (SPARCv9) Instruction Selection (LIR -> MIR).
 *
 * Reuses MI_T2_* opcodes with 64-bit semantics (width = 1, 2, 4, 8).
 * Follows the exact SPARCv9 System V 64-bit ABI:
 *   - Unified 8-byte parameter slots (slot 0, 1, 2, ...):
 *       * GP/ptr in slot k: %o(k) (callee %i(k)) if k < 6, else stack [%fp+2175+k*8].
 *       * Non-variadic f64 in slot k: %f(2*k) if k < 16, else stack.
 *       * Non-variadic f32 in slot k: %f(2*k + 1) (odd single reg) if k < 16, else stack [slot+4].
 *       * Packed f32 struct pairs (abi_group_words == 2 or 4): %f(2*k), %f(2*k+1).
 *       * Variadic anonymous args (all scalar types including promoted f64): GP %o(k) / stack.
 *   - Returns:
 *       * Scalar int/ptr: %i0 (caller %o0).
 *       * Scalar f32/f64: %f0.
 *       * MULTI_REG (2..4 regs, <=32B): offset off -> %f(off/4) for FP, %i(off/8) for GP.
 *       * SRET (>32B): hidden ptr in slot 0 (%i0 / %o0), normal `ret; restore`.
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
    MVReg                multi_ret_vreg;
    bool                 ok;
} Sparc64ISelCtx;

static bool sp64_is_fp_type(PirType t) {
    return t.kind == PIR_TYPE_SCALAR &&
           (t.u.scalar == PIR_SCALAR_F32 || t.u.scalar == PIR_SCALAR_F64);
}

static uint8_t sp64_val_width(PirType t) {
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

static void emit(Sparc64ISelCtx *c, MInst ins) {
    mblock_push(&c->mf->blocks.data[c->cur_mblk], ins);
}

static MVReg new_gp(Sparc64ISelCtx *c) {
    return mfunc_new_vreg(c->mf, MREG_CLASS_GP, 8u);
}

static MVReg new_fp(Sparc64ISelCtx *c, uint8_t bytes) {
    return mfunc_new_vreg(c->mf, MREG_CLASS_FP, bytes == 8u ? 8u : 4u);
}

static uint64_t eval_imm_u64(const PirOperand *op) {
    return op->u.imm_int.is_negative ? (UINT64_C(0) - op->u.imm_int.lo) : op->u.imm_int.lo;
}

static void emit_li(Sparc64ISelCtx *c, MVReg dst, uint64_t val, uint32_t loc) {
    MInst li = minst_make(MI_T2_LI, 8u, loc);
    li.op_count = 2u;
    li.ops[0]   = mop_vreg_def(dst);
    li.ops[1]   = mop_imm((int64_t)val);
    emit(c, li);
}

static void emit_copy(Sparc64ISelCtx *c, MVReg dst, MVReg src, uint8_t w, uint32_t loc) {
    MInst cp = minst_make(MI_COPY, w, loc);
    cp.op_count = 2u;
    cp.ops[0]   = mop_vreg_def(dst);
    cp.ops[1]   = mop_vreg_use(src);
    emit(c, cp);
}

static void emit_copy_v2p(Sparc64ISelCtx *c, MPReg dst, MVReg src, uint8_t w, uint32_t loc) {
    MInst cp = minst_make(MI_COPY, w, loc);
    cp.op_count = 2u;
    cp.ops[0]   = mop_preg_def(dst);
    cp.ops[1]   = mop_vreg_use(src);
    emit(c, cp);
}

static void emit_copy_p2v(Sparc64ISelCtx *c, MVReg dst, MPReg src, uint8_t w, uint32_t loc) {
    MInst cp = minst_make(MI_COPY, w, loc);
    cp.op_count = 2u;
    cp.ops[0]   = mop_vreg_def(dst);
    cp.ops[1]   = mop_preg_use(src);
    emit(c, cp);
}

static void emit_ext(Sparc64ISelCtx *c, MVReg dst, MVReg src, uint8_t from_w, bool is_signed, uint32_t loc) {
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

static void emit_sym_addr(Sparc64ISelCtx *c, MVReg dst, const char *name, int64_t offset, uint32_t loc) {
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

static void emit_load_imm_fp(Sparc64ISelCtx *c, MVReg dst, uint64_t bits, uint8_t w, uint32_t loc) {
    MInst lf = minst_make(MI_T2_LOAD_IMM_FP, w, loc);
    lf.op_count = 2u;
    lf.ops[0]   = mop_vreg_def(dst);
    lf.ops[1]   = mop_imm((int64_t)bits);
    emit(c, lf);
}

static MVReg mat_op(Sparc64ISelCtx *c, const PirOperand *op, uint32_t loc) {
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

static MVReg mat_ext(Sparc64ISelCtx *c, const PirOperand *op, uint8_t w, bool is_signed, uint32_t loc) {
    MVReg v = mat_op(c, op, loc);
    if (w >= 8u) return v;
    MVReg r = new_gp(c);
    emit_ext(c, r, v, w, is_signed, loc);
    return r;
}

static void emit_branch_pcopy(Sparc64ISelCtx *c, const PirBranchTarget *bt, uint32_t loc) {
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

static uint32_t resolve_edge_target(Sparc64ISelCtx *c, const PirBranchTarget *bt, uint32_t loc) {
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

static void emit_fp_to_gp(Sparc64ISelCtx *c, MVReg dst, MVReg src, uint8_t w, uint32_t loc) {
    MInst mv = minst_make(MI_T2_VMOV_S2G, w, loc);
    mv.op_count = 2u; mv.ops[0] = mop_vreg_def(dst); mv.ops[1] = mop_vreg_use(src);
    emit(c, mv);
}

static void emit_gp_to_fp(Sparc64ISelCtx *c, MVReg dst, MVReg src, uint8_t w, uint32_t loc) {
    MInst mv = minst_make(MI_T2_VMOV_G2S, w, loc);
    mv.op_count = 2u; mv.ops[0] = mop_vreg_def(dst); mv.ops[1] = mop_vreg_use(src);
    emit(c, mv);
}

static void isel_call(Sparc64ISelCtx *c, const PirInst *inst, uint32_t loc) {
    c->mf->has_calls = true;
    bool is_ind = (inst->op == PIR_OP_CALL_INDIRECT);

    PirCabiRetInfo cabi_ret;
    memset(&cabi_ret, 0, sizeof(cabi_ret));
    bool is_variadic = false;
    const PirParamDecl *callee_params = NULL;
    uint32_t callee_param_count = 0u;
    PirType ret_ty = inst->ty;

    if (!is_ind && inst->operands[0].u.sym.is_func &&
        inst->operands[0].u.sym.id < c->mod->funcs.len) {
        const PirFunction *cal = &c->mod->funcs.data[inst->operands[0].u.sym.id];
        cabi_ret           = cal->cabi_ret;
        is_variadic        = cal->is_variadic;
        callee_params      = cal->params;
        callee_param_count = cal->param_count;
        ret_ty             = cal->ret_type;
    } else if (is_ind && inst->sig_id < c->mod->sigs.len) {
        const PirSigDef *sig = &c->mod->sigs.data[inst->sig_id];
        cabi_ret           = sig->cabi_ret;
        is_variadic        = sig->is_variadic;
        callee_params      = sig->params;
        callee_param_count = sig->param_count;
        ret_ty             = sig->ret_type;
    }

    bool is_multi_ret = (cabi_ret.kind == PIR_CABI_RET_MULTI_REG);
    uint32_t first_arg = is_multi_ret ? 2u : 1u;
    MVReg ret_buf = MVREG_NONE;
    if (is_multi_ret && inst->operand_count >= 2u) {
        ret_buf = mat_op(c, &inst->operands[1], loc);
    }

    MVReg ind_target = MVREG_NONE;
    if (is_ind) {
        ind_target = mat_op(c, &inst->operands[0], loc);
    }

    uint32_t nargs = (inst->operand_count > first_arg) ? (inst->operand_count - first_arg) : 0u;
    uint32_t eff_fixed = is_multi_ret
                         ? (callee_param_count > 0u ? callee_param_count - 1u : 0u)
                         : callee_param_count;

    MVReg *arg_vregs = NULL;
    if (nargs > 0u) {
        arg_vregs = (MVReg *)malloc((size_t)nargs * sizeof(MVReg));
        if (!arg_vregs) abort();
        /* Pass 0: materialize & pre-convert all args (f32->f64, fp->gp for variadics, sext/zext)
         * BEFORE Pass 2 writes any physical %o0..%o5 / %f0..%f31 regs so regalloc cannot
         * clobber an already-populated arg reg with a conversion temporary! */
        uint32_t p0_slot = 0u;
        for (uint32_t i = 0u; i < nargs; ++i) {
            const PirOperand *op = &inst->operands[first_arg + i];
            uint32_t pi = is_multi_ret ? (i + 1u) : i;
            const PirParamDecl *pd = (callee_params && pi < callee_param_count) ? &callee_params[pi] : NULL;
            bool is_va_anon = is_variadic && (i >= eff_fixed);
            bool fp = sp64_is_fp_type(op->type);
            uint8_t aw = sp64_val_width(op->type);

            MVReg v = mat_op(c, op, loc);
            if (!is_va_anon && fp && aw == 4u && pd &&
                (pd->abi_group_words == 2u || pd->abi_group_words == 4u) &&
                i + pd->abi_group_words <= nargs) {
                uint32_t gw = pd->abi_group_words;
                arg_vregs[i] = v;
                for (uint32_t k = 1u; k < gw; ++k) {
                    arg_vregs[i + k] = mat_op(c, &inst->operands[first_arg + i + k], loc);
                }
                p0_slot += (gw + 1u) / 2u;
                i += gw - 1u;
                continue;
            }
            if (is_va_anon && fp) {
                if (aw == 4u) {
                    MVReg f64r = new_fp(c, 8u);
                    MInst cv = minst_make(MI_T2_FCVT_F2F, 8u, loc);
                    cv.aux_width = 4u;
                    cv.op_count = 2u; cv.ops[0] = mop_vreg_def(f64r); cv.ops[1] = mop_vreg_use(v);
                    emit(c, cv);
                    v = f64r;
                }
                if (p0_slot < 6u) {
                    MVReg gpr = new_gp(c);
                    emit_fp_to_gp(c, gpr, v, 8u, loc);
                    v = gpr;
                }
            } else if (!fp && aw < 8u) {
                if (p0_slot >= 6u || (pd && (pd->attrs & (PIR_PATTR_SIGNEXT | PIR_PATTR_ZEROEXT)) != 0u)) {
                    MVReg ev = new_gp(c);
                    bool sext = pd && ((pd->attrs & PIR_PATTR_SIGNEXT) != 0u);
                    emit_ext(c, ev, v, aw, sext, loc);
                    v = ev;
                }
            }
            arg_vregs[i] = v;
            p0_slot++;
        }
    }

    /* Pass 1: stack overflow args */
    uint32_t slot = 0u;
    uint64_t max_out = 0u;
    for (uint32_t i = 0u; i < nargs; ++i) {
        const PirOperand *op = &inst->operands[first_arg + i];
        uint32_t pi = is_multi_ret ? (i + 1u) : i;
        const PirParamDecl *pd = (callee_params && pi < callee_param_count) ? &callee_params[pi] : NULL;
        bool is_va_anon = is_variadic && (i >= eff_fixed);
        bool fp = sp64_is_fp_type(op->type);
        uint8_t aw = sp64_val_width(op->type);

        if (!is_va_anon && fp && aw == 4u && pd &&
            (pd->abi_group_words == 2u || pd->abi_group_words == 4u) &&
            i + pd->abi_group_words <= nargs) {
            uint32_t gw = pd->abi_group_words;
            for (uint32_t k = 0u; k < gw; k += 2u) {
                if (slot >= 16u) {
                    uint64_t soff = (uint64_t)(slot - 6u) * 8u;
                    MInst s0 = minst_make(MI_STORE_OUTARG, 4u, loc);
                    s0.op_count = 2u; s0.ops[0] = mop_vreg_use(arg_vregs[i + k]); s0.ops[1] = mop_imm((int64_t)soff);
                    emit(c, s0);
                    if (k + 1u < gw) {
                        MInst s1 = minst_make(MI_STORE_OUTARG, 4u, loc);
                        s1.op_count = 2u; s1.ops[0] = mop_vreg_use(arg_vregs[i + k + 1u]); s1.ops[1] = mop_imm((int64_t)(soff + 4u));
                        emit(c, s1);
                    }
                    if (soff + 8u > max_out) max_out = soff + 8u;
                }
                slot++;
            }
            i += gw - 1u;
            continue;
        }

        if (is_va_anon && fp) {
            if (slot >= 6u) {
                uint64_t soff = (uint64_t)(slot - 6u) * 8u;
                MInst st = minst_make(MI_STORE_OUTARG, 8u, loc);
                st.op_count = 2u; st.ops[0] = mop_vreg_use(arg_vregs[i]); st.ops[1] = mop_imm((int64_t)soff);
                emit(c, st);
                if (soff + 8u > max_out) max_out = soff + 8u;
            }
            slot++;
            continue;
        }

        if (fp) {
            if (slot >= 16u) {
                uint64_t soff = (uint64_t)(slot - 6u) * 8u + (aw == 4u ? 4u : 0u);
                MInst st = minst_make(MI_STORE_OUTARG, aw, loc);
                st.op_count = 2u; st.ops[0] = mop_vreg_use(arg_vregs[i]); st.ops[1] = mop_imm((int64_t)soff);
                emit(c, st);
                uint64_t end_off = ((uint64_t)(slot - 6u) + 1u) * 8u;
                if (end_off > max_out) max_out = end_off;
            }
            slot++;
            continue;
        }

        if (slot >= 6u) {
            uint64_t soff = (uint64_t)(slot - 6u) * 8u;
            MInst st = minst_make(MI_STORE_OUTARG, 8u, loc);
            st.op_count = 2u; st.ops[0] = mop_vreg_use(arg_vregs[i]); st.ops[1] = mop_imm((int64_t)soff);
            emit(c, st);
            if (soff + 8u > max_out) max_out = soff + 8u;
        }
        slot++;
    }
    if (max_out > c->mf->max_out_args_bytes) c->mf->max_out_args_bytes = max_out;

    /* Pass 2: pure vreg->preg copies into %o0..%o5 and %f0..%f31 (no new vregs created here!) */
    slot = 0u;
    for (uint32_t i = 0u; i < nargs; ++i) {
        const PirOperand *op = &inst->operands[first_arg + i];
        uint32_t pi = is_multi_ret ? (i + 1u) : i;
        const PirParamDecl *pd = (callee_params && pi < callee_param_count) ? &callee_params[pi] : NULL;
        bool is_va_anon = is_variadic && (i >= eff_fixed);
        bool fp = sp64_is_fp_type(op->type);
        uint8_t aw = sp64_val_width(op->type);

        if (!is_va_anon && fp && aw == 4u && pd &&
            (pd->abi_group_words == 2u || pd->abi_group_words == 4u) &&
            i + pd->abi_group_words <= nargs) {
            uint32_t gw = pd->abi_group_words;
            for (uint32_t k = 0u; k < gw; k += 2u) {
                if (slot < 16u) {
                    emit_copy_v2p(c, SPARC_F(slot * 2u), arg_vregs[i + k], 4u, loc);
                    if (k + 1u < gw) {
                        emit_copy_v2p(c, SPARC_F(slot * 2u + 1u), arg_vregs[i + k + 1u], 4u, loc);
                    }
                }
                slot++;
            }
            i += gw - 1u;
            continue;
        }

        if (is_va_anon && fp) {
            if (slot < 6u) {
                emit_copy_v2p(c, SPARC_O(slot), arg_vregs[i], 8u, loc);
            }
            slot++;
            continue;
        }

        if (fp) {
            if (slot < 16u) {
                MPReg fpreg = (aw == 4u) ? SPARC_F(slot * 2u + 1u) : SPARC_F(slot * 2u);
                emit_copy_v2p(c, fpreg, arg_vregs[i], aw, loc);
            }
            slot++;
            continue;
        }

        if (slot < 6u) {
            emit_copy_v2p(c, SPARC_O(slot), arg_vregs[i], 8u, loc);
        }
        slot++;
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

    /* Collect return value(s) */
    if (is_multi_ret && ret_buf != MVREG_NONE) {
        MVReg ret_vs[4];
        for (uint32_t k = 0u; k < cabi_ret.reg_count; ++k) {
            PirType rt = cabi_ret.regs[k];
            uint8_t rw = sp64_val_width(rt);
            uint64_t off = cabi_ret.has_reg_offsets ? cabi_ret.reg_offsets[k] : (uint64_t)k * 8u;
            if (sp64_is_fp_type(rt)) {
                ret_vs[k] = new_fp(c, rw);
                emit_copy_p2v(c, ret_vs[k], SPARC_F((uint32_t)(off / 4u)), rw, loc);
            } else {
                ret_vs[k] = new_gp(c);
                emit_copy_p2v(c, ret_vs[k], SPARC_O((uint32_t)(off / 8u)), 8u, loc);
            }
        }
        for (uint32_t k = 0u; k < cabi_ret.reg_count; ++k) {
            PirType rt = cabi_ret.regs[k];
            uint8_t rw = sp64_val_width(rt);
            uint64_t off = cabi_ret.has_reg_offsets ? cabi_ret.reg_offsets[k] : (uint64_t)k * 8u;
            if (sp64_is_fp_type(rt)) {
                MInst st = minst_make(MI_T2_VST, rw, loc);
                st.aux_width = (cabi_ret.agg_align >= rw && (off % rw) == 0u) ? rw : 1u;
                st.op_count = 3u;
                st.ops[0] = mop_vreg_use(ret_vs[k]); st.ops[1] = mop_vreg_use(ret_buf); st.ops[2] = mop_imm((int64_t)off);
                emit(c, st);
            } else {
                uint64_t rem = (cabi_ret.agg_size > off) ? (cabi_ret.agg_size - off) : 0u;
                if (rem >= 8u) {
                    MInst st = minst_make(MI_T2_ST, 8u, loc);
                    st.aux_width = (cabi_ret.agg_align >= 8u && (off % 8u) == 0u) ? 8u : 1u;
                    st.op_count = 3u;
                    st.ops[0] = mop_vreg_use(ret_vs[k]); st.ops[1] = mop_vreg_use(ret_buf); st.ops[2] = mop_imm((int64_t)off);
                    emit(c, st);
                } else {
                    for (uint64_t bi = 0u; bi < rem; ++bi) {
                        MVReg shv = new_gp(c);
                        MVReg sreg = new_gp(c);
                        emit_li(c, sreg, (7u - bi) * 8u, loc);
                        MInst sr = minst_make(MI_T2_LSR, 8u, loc);
                        sr.op_count = 3u;
                        sr.ops[0] = mop_vreg_def(shv); sr.ops[1] = mop_vreg_use(ret_vs[k]); sr.ops[2] = mop_vreg_use(sreg);
                        emit(c, sr);
                        MInst sb = minst_make(MI_T2_ST, 1u, loc);
                        sb.aux_width = 1u;
                        sb.op_count = 3u;
                        sb.ops[0] = mop_vreg_use(shv); sb.ops[1] = mop_vreg_use(ret_buf); sb.ops[2] = mop_imm((int64_t)(off + bi));
                        emit(c, sb);
                    }
                }
            }
        }
    } else if (inst->results[0] != PIR_INVALID_ID) {
        MVReg dst = c->val_vreg[inst->results[0]];
        if (sp64_is_fp_type(ret_ty)) {
            emit_copy_p2v(c, dst, SPARC_F(0u), sp64_val_width(ret_ty), loc);
        } else {
            emit_copy_p2v(c, dst, SPARC_O(0u), 8u, loc);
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

static void isel_inst(Sparc64ISelCtx *c, const PirInst *inst) {
    uint32_t loc = inst->loc_idx;
    uint8_t  w   = sp64_val_width(inst->ty);

    switch ((int)inst->op) {
        case PIR_OP_CONST:
        case PIR_OP_ADDR: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg src = mat_op(c, &inst->operands[0], loc);
            emit_copy(c, dst, src, sp64_is_fp_type(inst->ty) ? w : 8u, loc);
            break;
        }

        case PIR_OP_STACKSAVE: {
            MVReg dst = c->val_vreg[inst->results[0]];
            emit_copy_p2v(c, dst, SPARC_SP, 8u, loc);
            break;
        }

        case PIR_OP_STACKRESTORE: {
            MVReg src = mat_op(c, &inst->operands[0], loc);
            emit_copy_v2p(c, SPARC_SP, src, 8u, loc);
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
                uint8_t ow = sp64_val_width(inst->operands[1].type);
                MVReg off = mat_ext(c, &inst->operands[1], ow, true, loc);
                MInst ad = minst_make(MI_T2_ADD, 8u, loc);
                ad.op_count = 3u;
                ad.ops[0] = mop_vreg_def(dst); ad.ops[1] = mop_vreg_use(base); ad.ops[2] = mop_vreg_use(off);
                emit(c, ad);
            }
            break;
        }

        case PIR_OP_LOAD: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg ptr = mat_op(c, &inst->operands[0], loc);
            uint8_t al = (inst->align > 0u && inst->align < 255u) ? (uint8_t)inst->align : w;
            if (sp64_is_fp_type(inst->ty)) {
                MInst ld = minst_make(MI_T2_VLD, w, loc);
                ld.aux_width = al;
                ld.op_count = 3u;
                ld.ops[0] = mop_vreg_def(dst); ld.ops[1] = mop_vreg_use(ptr); ld.ops[2] = mop_imm(0);
                emit(c, ld);
            } else {
                MInst ld = minst_make(MI_T2_LD, w, loc);
                ld.is_signed = false;
                ld.aux_width = al;
                ld.op_count = 3u;
                ld.ops[0] = mop_vreg_def(dst); ld.ops[1] = mop_vreg_use(ptr); ld.ops[2] = mop_imm(0);
                emit(c, ld);
            }
            break;
        }

        case PIR_OP_STORE: {
            uint8_t sw = sp64_val_width(inst->operands[0].type);
            MVReg val = mat_op(c, &inst->operands[0], loc);
            MVReg ptr = mat_op(c, &inst->operands[1], loc);
            uint8_t al = (inst->align > 0u && inst->align < 255u) ? (uint8_t)inst->align : sw;
            if (sp64_is_fp_type(inst->operands[0].type)) {
                MInst st = minst_make(MI_T2_VST, sw, loc);
                st.aux_width = al;
                st.op_count = 3u;
                st.ops[0] = mop_vreg_use(val); st.ops[1] = mop_vreg_use(ptr); st.ops[2] = mop_imm(0);
                emit(c, st);
            } else {
                MInst st = minst_make(MI_T2_ST, sw, loc);
                st.aux_width = al;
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
            MInst m = minst_make(mop, 8u, loc);
            m.op_count = 3u;
            m.ops[0] = mop_vreg_def(dst); m.ops[1] = mop_vreg_use(a); m.ops[2] = mop_vreg_use(b);
            emit(c, m);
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
            MVReg cnt = new_gp(c);
            MInst an = minst_make(MI_T2_AND, 8u, loc);
            an.op_count = 3u;
            an.ops[0] = mop_vreg_def(cnt); an.ops[1] = mop_vreg_use(b); an.ops[2] = mop_vreg_use(mreg);
            emit(c, an);
            MOpcode mop = (inst->op == PIR_OP_SHL) ? MI_T2_SHL
                        : (inst->op == PIR_OP_SHR) ? MI_T2_LSR : MI_T2_ASR;
            MInst sh = minst_make(mop, 8u, loc);
            sh.op_count = 3u;
            sh.ops[0] = mop_vreg_def(dst); sh.ops[1] = mop_vreg_use(a); sh.ops[2] = mop_vreg_use(cnt);
            emit(c, sh);
            break;
        }

        case PIR_OP_DIV_S: case PIR_OP_DIV_U:
        case PIR_OP_REM_S: case PIR_OP_REM_U: {
            bool is_s = (inst->op == PIR_OP_DIV_S || inst->op == PIR_OP_REM_S);
            bool is_rem = (inst->op == PIR_OP_REM_S || inst->op == PIR_OP_REM_U);
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg a = mat_ext(c, &inst->operands[0], w, is_s, loc);
            MVReg b = mat_ext(c, &inst->operands[1], w, is_s, loc);
            MVReg q = is_rem ? new_gp(c) : dst;
            MInst dv = minst_make(MI_T2_DIV, 8u, loc);
            dv.is_signed = is_s;
            dv.op_count = 3u;
            dv.ops[0] = mop_vreg_def(q); dv.ops[1] = mop_vreg_use(a); dv.ops[2] = mop_vreg_use(b);
            emit(c, dv);
            if (is_rem) {
                MVReg p = new_gp(c);
                MInst ml = minst_make(MI_T2_MUL, 8u, loc);
                ml.op_count = 3u;
                ml.ops[0] = mop_vreg_def(p); ml.ops[1] = mop_vreg_use(q); ml.ops[2] = mop_vreg_use(b);
                emit(c, ml);
                MInst sb = minst_make(MI_T2_SUB, 8u, loc);
                sb.op_count = 3u;
                sb.ops[0] = mop_vreg_def(dst); sb.ops[1] = mop_vreg_use(a); sb.ops[2] = mop_vreg_use(p);
                emit(c, sb);
            }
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
            uint8_t sw = sp64_val_width(inst->operands[0].type);
            emit_ext(c, dst, a, sw, inst->op == PIR_OP_SEXT, loc);
            break;
        }

        case PIR_OP_PTRTOINT: case PIR_OP_INTTOPTR: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t sw = sp64_val_width(inst->operands[0].type);
            MVReg a = (inst->op == PIR_OP_INTTOPTR && sw < 8u)
                    ? mat_ext(c, &inst->operands[0], sw, false, loc)
                    : mat_op(c, &inst->operands[0], loc);
            emit_copy(c, dst, a, 8u, loc);
            break;
        }

        case PIR_OP_BITCAST: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg a = mat_op(c, &inst->operands[0], loc);
            bool dst_fp = sp64_is_fp_type(inst->ty);
            bool src_fp = sp64_is_fp_type(inst->operands[0].type);
            if (dst_fp && !src_fp) {
                emit_gp_to_fp(c, dst, a, w, loc);
            } else if (!dst_fp && src_fp) {
                emit_fp_to_gp(c, dst, a, sp64_val_width(inst->operands[0].type), loc);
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
            uint8_t cw = sp64_val_width(inst->operands[0].type);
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
            bool fp = sp64_is_fp_type(inst->ty);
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
            m.ops[0] = mop_vreg_def(dst); m.ops[1] = mop_vreg_use(a); m.ops[2] = mop_vreg_use(b);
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
            m.aux_width = sp64_val_width(inst->operands[0].type);
            m.op_count = 2u; m.ops[0] = mop_vreg_def(dst); m.ops[1] = mop_vreg_use(a);
            emit(c, m);
            break;
        }

        case PIR_OP_SITOFP: case PIR_OP_UITOFP: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t sw = sp64_val_width(inst->operands[0].type);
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
            m.aux_width = sp64_val_width(inst->operands[0].type);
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
            MInst fc = minst_make(MI_T2_FCMP_SET, sp64_val_width(inst->operands[0].type), loc);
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
            ld.aux_width = w;
            ld.op_count = 3u;
            ld.ops[0] = mop_vreg_def(dst); ld.ops[1] = mop_vreg_use(ptr); ld.ops[2] = mop_imm(0);
            emit(c, ld);
            MInst mb = minst_make(MI_T2_DMB, 0u, loc);
            emit(c, mb);
            break;
        }

        case PIR_OP_ATOMIC_STORE: {
            uint8_t sw = sp64_val_width(inst->operands[0].type);
            MVReg val = mat_op(c, &inst->operands[0], loc);
            MVReg ptr = mat_op(c, &inst->operands[1], loc);
            MInst mb1 = minst_make(MI_T2_DMB, 0u, loc);
            emit(c, mb1);
            MInst st = minst_make(MI_T2_ST, sw, loc);
            st.aux_width = sw;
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
            MInst rmw = minst_make(MI_T2_ATOMIC_RMW, w, loc);
            rmw.aux_id = (uint32_t)inst->rmw_op;
            rmw.op_count = 3u;
            rmw.ops[0] = mop_vreg_def(dst); rmw.ops[1] = mop_vreg_use(ptr); rmw.ops[2] = mop_vreg_use(val);
            emit(c, rmw);
            break;
        }

        case PIR_OP_ATOMIC_CMPXCHG: {
            MVReg old_r = c->val_vreg[inst->results[0]];
            MVReg ok_r  = c->val_vreg[inst->results[1]];
            MVReg ptr = mat_op(c, &inst->operands[0], loc);
            MVReg exp = mat_op(c, &inst->operands[1], loc);
            MVReg des = mat_op(c, &inst->operands[2], loc);
            MInst cas = minst_make(MI_T2_ATOMIC_CAS, w, loc);
            cas.op_count = 5u;
            cas.ops[0] = mop_vreg_def(old_r);
            cas.ops[1] = mop_vreg_def(ok_r);
            cas.ops[2] = mop_vreg_use(ptr);
            cas.ops[3] = mop_vreg_use(exp);
            cas.ops[4] = mop_vreg_use(des);
            emit(c, cas);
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
            emit_copy_v2p(c, SPARC_O(0u), r0, 8u, loc);
            emit_copy_v2p(c, SPARC_O(1u), r1, 8u, loc);
            emit_copy_v2p(c, SPARC_O(2u), r2, 8u, loc);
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
            MVReg dst = mat_op(c, &inst->operands[0], loc);
            MVReg src = mat_op(c, &inst->operands[1], loc);
            MVReg tmp = new_gp(c);
            MInst ld = minst_make(MI_T2_LD, 8u, loc);
            ld.op_count = 3u;
            ld.ops[0] = mop_vreg_def(tmp); ld.ops[1] = mop_vreg_use(src); ld.ops[2] = mop_imm(0);
            emit(c, ld);
            MInst st = minst_make(MI_T2_ST, 8u, loc);
            st.op_count = 3u;
            st.ops[0] = mop_vreg_use(tmp); st.ops[1] = mop_vreg_use(dst); st.ops[2] = mop_imm(0);
            emit(c, st);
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
            uint8_t cw = sp64_val_width(inst->operands[0].type);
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
            uint8_t cw = sp64_val_width(inst->operands[0].type);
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
            const PirCabiRetInfo *cr = &c->fn->cabi_ret;
            if (cr->kind == PIR_CABI_RET_MULTI_REG && c->multi_ret_vreg != MVREG_NONE) {
                MVReg ret_vs[4];
                for (uint32_t k = 0u; k < cr->reg_count; ++k) {
                    PirType rt = cr->regs[k];
                    uint8_t rw = sp64_val_width(rt);
                    uint64_t off = cr->has_reg_offsets ? cr->reg_offsets[k] : (uint64_t)k * 8u;
                    if (sp64_is_fp_type(rt)) {
                        ret_vs[k] = new_fp(c, rw);
                        MInst ld = minst_make(MI_T2_VLD, rw, loc);
                        ld.aux_width = (cr->agg_align >= rw && (off % rw) == 0u) ? rw : 1u;
                        ld.op_count = 3u;
                        ld.ops[0] = mop_vreg_def(ret_vs[k]); ld.ops[1] = mop_vreg_use(c->multi_ret_vreg); ld.ops[2] = mop_imm((int64_t)off);
                        emit(c, ld);
                    } else {
                        MVReg tmp = new_gp(c);
                        uint64_t rem = (cr->agg_size > off) ? (cr->agg_size - off) : 0u;
                        if (rem >= 8u) {
                            MInst ld = minst_make(MI_T2_LD, 8u, loc);
                            ld.aux_width = (cr->agg_align >= 8u && (off % 8u) == 0u) ? 8u : 1u;
                            ld.op_count = 3u;
                            ld.ops[0] = mop_vreg_def(tmp); ld.ops[1] = mop_vreg_use(c->multi_ret_vreg); ld.ops[2] = mop_imm((int64_t)off);
                            emit(c, ld);
                        } else {
                            emit_li(c, tmp, 0u, loc);
                            for (uint64_t bi = 0u; bi < rem; ++bi) {
                                MVReg bv = new_gp(c);
                                MInst lb = minst_make(MI_T2_LD, 1u, loc);
                                lb.aux_width = 1u;
                                lb.op_count = 3u;
                                lb.ops[0] = mop_vreg_def(bv); lb.ops[1] = mop_vreg_use(c->multi_ret_vreg); lb.ops[2] = mop_imm((int64_t)(off + bi));
                                emit(c, lb);
                                MVReg sreg = new_gp(c);
                                emit_li(c, sreg, (7u - bi) * 8u, loc);
                                MVReg shv = new_gp(c);
                                MInst sl = minst_make(MI_T2_SHL, 8u, loc);
                                sl.op_count = 3u;
                                sl.ops[0] = mop_vreg_def(shv); sl.ops[1] = mop_vreg_use(bv); sl.ops[2] = mop_vreg_use(sreg);
                                emit(c, sl);
                                MVReg nxt = new_gp(c);
                                MInst orr = minst_make(MI_T2_OR, 8u, loc);
                                orr.op_count = 3u;
                                orr.ops[0] = mop_vreg_def(nxt); orr.ops[1] = mop_vreg_use(tmp); orr.ops[2] = mop_vreg_use(shv);
                                emit(c, orr);
                                tmp = nxt;
                            }
                        }
                        ret_vs[k] = tmp;
                    }
                }
                for (uint32_t k = 0u; k < cr->reg_count; ++k) {
                    PirType rt = cr->regs[k];
                    uint8_t rw = sp64_val_width(rt);
                    uint64_t off = cr->has_reg_offsets ? cr->reg_offsets[k] : (uint64_t)k * 8u;
                    if (sp64_is_fp_type(rt)) {
                        emit_copy_v2p(c, SPARC_F((uint32_t)(off / 4u)), ret_vs[k], rw, loc);
                    } else {
                        emit_copy_v2p(c, SPARC_I((uint32_t)(off / 8u)), ret_vs[k], 8u, loc);
                    }
                }
            } else if (inst->operand_count > 0u) {
                PirType rty = c->fn->ret_type;
                MVReg rv = mat_op(c, &inst->operands[0], loc);
                if (sp64_is_fp_type(rty)) {
                    emit_copy_v2p(c, SPARC_F(0u), rv, sp64_val_width(rty), loc);
                } else {
                    emit_copy_v2p(c, SPARC_I(0u), rv, 8u, loc);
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
                           "sparc64 isel: unsupported LIR opcode %d", (int)inst->op);
            c->ok = false;
            break;
    }
}

bool pir_sparc64_isel_func(const PirModule *mod, const PirFunction *fn, uint32_t fn_index,
                           const PirTargetSpec *target, MFunc *mf, PirDiag *diag) {
    mfunc_init(mf, fn, fn_index, target);

    PirCfg cfg;
    pir_cfg_build(&cfg, fn);

    Sparc64ISelCtx c;
    memset(&c, 0, sizeof(c));
    c.mod            = mod;
    c.fn             = fn;
    c.target         = target;
    c.mf             = mf;
    c.diag           = diag;
    c.multi_ret_vreg = MVREG_NONE;
    c.ok             = true;

    c.val_vreg    = (MVReg *)malloc((size_t)(fn->values.len + 1u) * sizeof(MVReg));
    c.alloca_slot = (uint32_t *)calloc((size_t)(fn->values.len + 1u), sizeof(uint32_t));
    c.blk_map     = (uint32_t *)malloc((size_t)(fn->blocks.len + 1u) * sizeof(uint32_t));
    if (!c.val_vreg || !c.alloca_slot || !c.blk_map) abort();

    for (uint32_t i = 0u; i < fn->values.len; ++i) {
        PirType t = fn->values.data[i].type;
        if (sp64_is_fp_type(t)) {
            c.val_vreg[i] = new_fp(&c, sp64_val_width(t));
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
    bool is_multi_ret = (fn->cabi_ret.kind == PIR_CABI_RET_MULTI_REG);
    uint32_t first_p  = is_multi_ret ? 1u : 0u;

    if (is_multi_ret && fn->param_count >= 1u) {
        uint64_t rsz = fn->cabi_ret.agg_size > 0u ? fn->cabi_ret.agg_size : 32u;
        uint32_t ral = fn->cabi_ret.agg_align > 8u ? fn->cabi_ret.agg_align : 8u;
        uint32_t rsid = mfunc_add_slot(mf, rsz, ral, false);
        MVReg bv = c.val_vreg[fn->params[0].val_id];
        MInst fa = minst_make(MI_FRAME_ADDR, 8u, 0u);
        fa.op_count = 3u; fa.ops[0] = mop_vreg_def(bv); fa.ops[1] = mop_slot(rsid); fa.ops[2] = mop_imm(0);
        emit(&c, fa);
        c.multi_ret_vreg = bv;
    }

    uint32_t slot = 0u;
    for (uint32_t i = first_p; i < fn->param_count; ++i) {
        const PirParamDecl *pd = &fn->params[i];
        bool fp = sp64_is_fp_type(pd->type);
        uint8_t pw = sp64_val_width(pd->type);

        if (fp && pw == 4u && (pd->abi_group_words == 2u || pd->abi_group_words == 4u) &&
            i + pd->abi_group_words <= fn->param_count) {
            uint32_t gw = pd->abi_group_words;
            for (uint32_t k = 0u; k < gw; k += 2u) {
                MVReg r0 = c.val_vreg[fn->params[i + k].val_id];
                if (slot < 16u) {
                    emit_copy_p2v(&c, r0, SPARC_F(slot * 2u), 4u, 0u);
                    if (k + 1u < gw) {
                        MVReg r1 = c.val_vreg[fn->params[i + k + 1u].val_id];
                        emit_copy_p2v(&c, r1, SPARC_F(slot * 2u + 1u), 4u, 0u);
                    }
                } else {
                    int64_t ioff = (int64_t)(slot * 8u);
                    MInst l0 = minst_make(MI_LOAD_INARG, 4u, 0u);
                    l0.op_count = 2u; l0.ops[0] = mop_vreg_def(r0); l0.ops[1] = mop_imm(ioff);
                    emit(&c, l0);
                    if (k + 1u < gw) {
                        MVReg r1 = c.val_vreg[fn->params[i + k + 1u].val_id];
                        MInst l1 = minst_make(MI_LOAD_INARG, 4u, 0u);
                        l1.op_count = 2u; l1.ops[0] = mop_vreg_def(r1); l1.ops[1] = mop_imm(ioff + 4);
                        emit(&c, l1);
                    }
                }
                slot++;
            }
            i += gw - 1u;
            continue;
        }

        MVReg pv = c.val_vreg[pd->val_id];
        if (fp) {
            if (slot < 16u) {
                MPReg fpreg = (pw == 4u) ? SPARC_F(slot * 2u + 1u) : SPARC_F(slot * 2u);
                emit_copy_p2v(&c, pv, fpreg, pw, 0u);
            } else {
                int64_t ioff = (int64_t)(slot * 8u) + (pw == 4u ? 4 : 0);
                MInst ld = minst_make(MI_LOAD_INARG, pw, 0u);
                ld.op_count = 2u; ld.ops[0] = mop_vreg_def(pv); ld.ops[1] = mop_imm(ioff);
                emit(&c, ld);
            }
            slot++;
            continue;
        }

        if (slot < 6u) {
            emit_copy_p2v(&c, pv, SPARC_I(slot), 8u, 0u);
        } else {
            int64_t ioff = (int64_t)(slot * 8u) + (int64_t)(8u - pw);
            MInst ld = minst_make(MI_LOAD_INARG, pw, 0u);
            ld.op_count = 2u; ld.ops[0] = mop_vreg_def(pv); ld.ops[1] = mop_imm(ioff);
            emit(&c, ld);
        }
        slot++;
    }

    mf->is_variadic          = fn->is_variadic;
    mf->va_fixed_gp          = slot;
    mf->va_fixed_stack_bytes = (uint64_t)slot * 8u;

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

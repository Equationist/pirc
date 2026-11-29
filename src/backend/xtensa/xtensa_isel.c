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
#include "lower/lower.h"
#include "opt/opt.h"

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
    MVReg     multi_ret_vreg;
} XtISelCtx;

static uint8_t xt_val_width(PirType ty) {
    if (ty.kind == PIR_TYPE_SCALAR) {
        switch (ty.u.scalar) {
            case PIR_SCALAR_I8:  return 1u;
            case PIR_SCALAR_I16: return 2u;
            case PIR_SCALAR_I32: case PIR_SCALAR_F32: case PIR_SCALAR_PTR:
            case PIR_SCALAR_VOID: case PIR_SCALAR_I64: case PIR_SCALAR_I128:
            case PIR_SCALAR_F64: case PIR_SCALAR_VALIST:
                return 4u;
        }
    }
    return 4u;
}

static uint64_t align_up_u64(uint64_t v, uint64_t al) {
    if (al <= 1u) return v;
    return (v + al - 1u) & ~(al - 1u);
}

static void emit(XtISelCtx *c, MInst ins) {
    mblock_push(&c->mf->blocks.data[c->cur_mblk], ins);
}

static MVReg new_gp(XtISelCtx *c) {
    return mfunc_new_vreg(c->mf, MREG_CLASS_GP, 4u);
}

static uint32_t eval_imm_u32(const PirOperand *op) {
    uint64_t raw = op->u.imm_int.is_negative ? (UINT64_C(0) - op->u.imm_int.lo) : op->u.imm_int.lo;
    return (uint32_t)(raw & 0xFFFFFFFFu);
}

static void emit_li(XtISelCtx *c, MVReg dst, uint32_t val, uint32_t loc) {
    MInst li = minst_make(MI_RV32_LI, 4u, loc);
    li.op_count = 2u;
    li.ops[0]   = mop_vreg_def(dst);
    li.ops[1]   = mop_imm((int64_t)(int32_t)val);
    emit(c, li);
}

static void emit_copy(XtISelCtx *c, MVReg dst, MVReg src, uint32_t loc) {
    MInst cp = minst_make(MI_COPY, 4u, loc);
    cp.op_count = 2u;
    cp.ops[0]   = mop_vreg_def(dst);
    cp.ops[1]   = mop_vreg_use(src);
    emit(c, cp);
}

static void emit_bin(XtISelCtx *c, MOpcode op, MVReg d, MVReg a, MVReg b, uint32_t loc) {
    MInst m = minst_make(op, 4u, loc);
    m.op_count = 3u; m.ops[0] = mop_vreg_def(d); m.ops[1] = mop_vreg_use(a); m.ops[2] = mop_vreg_use(b);
    emit(c, m);
}

static void emit_shi(XtISelCtx *c, MOpcode op, MVReg d, MVReg a, int64_t sh, uint32_t loc) {
    MInst m = minst_make(op, 4u, loc);
    m.op_count = 3u; m.ops[0] = mop_vreg_def(d); m.ops[1] = mop_vreg_use(a); m.ops[2] = mop_imm(sh);
    emit(c, m);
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
        MVReg mk = new_gp(c);
        emit_li(c, mk, mask, loc);
        emit_bin(c, MI_RV32_AND, dst, src, mk, loc);
    }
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

static void emit_sym_addr(XtISelCtx *c, MVReg dst, const char *name, int64_t offset, uint32_t loc) {
    bool is_func = false, is_tls = false;
    lookup_symbol_meta(c->mod, name, &is_func, &is_tls);
    MInst sa = minst_make(MI_RV32_SYM_ADDR, 4u, loc);
    sa.op_count = 2u;
    sa.ops[0]   = mop_vreg_def(dst);
    sa.ops[1]   = mop_sym(name, is_func ? 0 : offset, is_func, is_tls, false);
    emit(c, sa);
    if (is_func && offset != 0) {
        MVReg t = new_gp(c);
        emit_copy(c, t, dst, loc);
        emit_shi(c, MI_RV32_ADDI, dst, t, offset, loc);
    }
}

static MVReg mat_op(XtISelCtx *c, const PirOperand *op, uint32_t loc) {
    switch (op->kind) {
        case PIR_OPER_VAL:
            return c->val_vreg[op->u.val];
        case PIR_OPER_IMM_INT: {
            MVReg r = new_gp(c);
            emit_li(c, r, eval_imm_u32(op), loc);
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
    MVReg raw = mat_op(c, op, loc);
    if (w >= 4u) return raw;
    MVReg ex = new_gp(c);
    emit_ext(c, ex, raw, w, is_signed, loc);
    return ex;
}

/* Branchless select: dst = (cond != 0) ? tv : fv */
static void emit_select(XtISelCtx *c, MVReg dst, MVReg cond, MVReg tv, MVReg fv, uint32_t loc) {
    MVReg nz = new_gp(c);
    MInst sn = minst_make(MI_RV32_SNEZ, 4u, loc);
    sn.op_count = 2u; sn.ops[0] = mop_vreg_def(nz); sn.ops[1] = mop_vreg_use(cond);
    emit(c, sn);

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
        MInst s = minst_make((op == PIR_OP_CMP_EQ) ? MI_RV32_SEQZ : MI_RV32_SNEZ, 4u, loc);
        s.op_count = 2u; s.ops[0] = mop_vreg_def(dst); s.ops[1] = mop_vreg_use(t);
        emit(c, s);
    } else if (op == PIR_OP_CMP_LT_S) {
        emit_bin(c, MI_RV32_SLT, dst, a, b, loc);
    } else if (op == PIR_OP_CMP_GT_S) {
        emit_bin(c, MI_RV32_SLT, dst, b, a, loc);
    } else if (op == PIR_OP_CMP_LE_S || op == PIR_OP_CMP_GE_S) {
        MVReg t = new_gp(c);
        emit_bin(c, MI_RV32_SLT, t, (op == PIR_OP_CMP_LE_S) ? b : a, (op == PIR_OP_CMP_LE_S) ? a : b, loc);
        MInst n = minst_make(MI_RV32_SEQZ, 4u, loc);
        n.op_count = 2u; n.ops[0] = mop_vreg_def(dst); n.ops[1] = mop_vreg_use(t);
        emit(c, n);
    } else if (op == PIR_OP_CMP_LT_U) {
        emit_bin(c, MI_RV32_SLTU, dst, a, b, loc);
    } else if (op == PIR_OP_CMP_GT_U) {
        emit_bin(c, MI_RV32_SLTU, dst, b, a, loc);
    } else if (op == PIR_OP_CMP_LE_U || op == PIR_OP_CMP_GE_U) {
        MVReg t = new_gp(c);
        emit_bin(c, MI_RV32_SLTU, t, (op == PIR_OP_CMP_LE_U) ? b : a, (op == PIR_OP_CMP_LE_U) ? a : b, loc);
        MInst n = minst_make(MI_RV32_SEQZ, 4u, loc);
        n.op_count = 2u; n.ops[0] = mop_vreg_def(dst); n.ops[1] = mop_vreg_use(t);
        emit(c, n);
    } else {
        emit_li(c, dst, 0u, loc);
    }
}

/* =========================================================================
 * Branch Argument Parallel Copies & Edge Splitting
 * ========================================================================= */

static void emit_branch_pcopy(XtISelCtx *c, const PirBranchTarget *bt, uint32_t loc) {
    if (bt->arg_count == 0u) return;
    const PirBlock *dst_blk = &c->fn->blocks.data[bt->target];
    MPCopyEntry *ents = (MPCopyEntry *)calloc(bt->arg_count, sizeof(MPCopyEntry));
    if (!ents) abort();
    uint32_t n = 0u;
    for (uint32_t k = 0u; k < bt->arg_count && k < dst_blk->params.len; ++k) {
        MVReg dv = c->val_vreg[dst_blk->params.data[k]];
        const PirOperand *aop = &bt->args[k];
        if (aop->kind == PIR_OPER_IMM_INT) {
            ents[n].dst        = dv;
            ents[n].src_is_imm = true;
            ents[n].imm_bits   = eval_imm_u32(aop);
            ents[n].rclass     = MREG_CLASS_GP;
            ents[n].byte_size  = 4u;
            n++;
        } else if (aop->kind == PIR_OPER_IMM_FLOAT) {
            ents[n].dst        = dv;
            ents[n].src_is_imm = true;
            ents[n].imm_bits   = aop->u.imm_float.bits & 0xFFFFFFFFu;
            ents[n].rclass     = MREG_CLASS_GP;
            ents[n].byte_size  = 4u;
            n++;
        } else {
            MVReg sv = mat_op(c, aop, loc);
            if (sv != dv) {
                ents[n].dst        = dv;
                ents[n].src_is_imm = false;
                ents[n].src        = sv;
                ents[n].rclass     = MREG_CLASS_GP;
                ents[n].byte_size  = 4u;
                n++;
            }
        }
    }
    if (n > 0u) {
        uint32_t pid = mfunc_add_pcopy(c->mf, ents, n);
        MInst pc = minst_make(MI_PCOPY, 4u, loc);
        pc.aux_id = pid;
        emit(c, pc);
    }
    free(ents);
}

static uint32_t resolve_edge_target(XtISelCtx *c, const PirBranchTarget *bt, uint32_t loc) {
    uint32_t dst_mb = c->blk_map[bt->target];
    if (bt->arg_count == 0u) return dst_mb;

    uint32_t tramp = mfunc_new_block(c->mf, NULL);
    uint32_t saved = c->cur_mblk;
    c->cur_mblk = tramp;
    emit_branch_pcopy(c, bt, loc);
    MInst j = minst_make(MI_RV32_J, 4u, loc);
    j.op_count = 1u; j.ops[0] = mop_block(dst_mb);
    emit(c, j);
    mfunc_add_edge(c->mf, tramp, dst_mb);
    c->cur_mblk = saved;
    return tramp;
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
            stk = align_up_u64(stk, al);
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

    PirCabiRetInfo cabi_ret;
    memset(&cabi_ret, 0, sizeof(cabi_ret));
    const PirParamDecl *callee_params = NULL;
    uint32_t callee_param_count = 0u;

    if (!is_ind && inst->operands[0].u.sym.is_func &&
        inst->operands[0].u.sym.id < c->mod->funcs.len) {
        const PirFunction *cal = &c->mod->funcs.data[inst->operands[0].u.sym.id];
        cabi_ret           = cal->cabi_ret;
        callee_params      = cal->params;
        callee_param_count = cal->param_count;
    } else if (is_ind && inst->sig_id < c->mod->sigs.len) {
        const PirSigDef *sig = &c->mod->sigs.data[inst->sig_id];
        cabi_ret           = sig->cabi_ret;
        callee_params      = sig->params;
        callee_param_count = sig->param_count;
    }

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
    uint64_t out_aligned = align_up_u64(out_bytes, 16u);
    if (c->mf->has_alloca_dyn) {
        if (out_aligned > 0u) {
            MInst dn = minst_make(MI_CALL_ADJ_DOWN, 4u, loc);
            dn.op_count = 1u; dn.ops[0] = mop_imm((int64_t)out_aligned);
            emit(c, dn);
        }
    } else if (out_aligned > c->mf->max_out_args_bytes) {
        c->mf->max_out_args_bytes = out_aligned;
    }

    for (uint32_t i = 0u; i < nargs; ++i) {
        if (!locs[i].in_reg) {
            MInst st = minst_make(MI_STORE_OUTARG, 4u, loc);
            st.op_count = 2u;
            st.ops[0] = mop_vreg_use(arg_v[i]);
            st.ops[1] = mop_imm((int64_t)locs[i].stk_off);
            emit(c, st);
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
        MInst ci = minst_make(MI_RV32_CALL_IND, 4u, loc);
        ci.is_call  = true;
        ci.op_count = 1u;
        ci.ops[0]   = mop_vreg_use(ind_v);
        emit(c, ci);
    } else {
        MInst cl = minst_make(MI_RV32_CALL, 4u, loc);
        cl.is_call  = true;
        cl.op_count = 1u;
        cl.ops[0]   = mop_sym(inst->operands[0].u.sym.name, 0, true, false, false);
        emit(c, cl);
    }

    if (cabi_ret.kind == PIR_CABI_RET_MULTI_REG && multi_ret_buf != MVREG_NONE) {
        uint32_t rc = cabi_ret.reg_count;
        if (rc > 4u) rc = 4u;
        MVReg rvs[4];
        for (uint32_t k = 0u; k < rc; ++k) {
            rvs[k] = new_gp(c);
            MInst cp = minst_make(MI_COPY, 4u, loc);
            cp.op_count = 2u; cp.ops[0] = mop_vreg_def(rvs[k]); cp.ops[1] = mop_preg_use(XT_A(2u + k));
            emit(c, cp);
        }
        uint32_t total_sz = cabi_ret.agg_size ? (uint32_t)cabi_ret.agg_size : (rc * 4u);
        bool unaligned = (cabi_ret.agg_align > 0u && cabi_ret.agg_align < 4u);
        for (uint32_t k = 0u; k < rc; ++k) {
            uint32_t off0 = k * 4u;
            uint32_t chunk = (total_sz > off0) ? (total_sz - off0) : 0u;
            if (chunk > 4u) chunk = 4u;
            if (!unaligned && chunk == 4u) {
                MInst st = minst_make(MI_RV32_ST, 4u, loc);
                st.op_count = 3u;
                st.ops[0] = mop_vreg_use(rvs[k]);
                st.ops[1] = mop_vreg_use(multi_ret_buf);
                st.ops[2] = mop_imm((int64_t)off0);
                emit(c, st);
            } else {
                for (uint32_t b = 0u; b < chunk; ++b) {
                    MVReg bk = rvs[k];
                    if (b > 0u) {
                        bk = new_gp(c);
                        emit_shi(c, MI_RV32_SRLI, bk, rvs[k], (int64_t)(b * 8u), loc);
                    }
                    MInst st = minst_make(MI_RV32_ST, 1u, loc);
                    st.op_count = 3u;
                    st.ops[0] = mop_vreg_use(bk);
                    st.ops[1] = mop_vreg_use(multi_ret_buf);
                    st.ops[2] = mop_imm((int64_t)(off0 + b));
                    emit(c, st);
                }
            }
        }
    } else if (inst->results[0] != PIR_INVALID_ID) {
        MVReg dst = c->val_vreg[inst->results[0]];
        MInst cp = minst_make(MI_COPY, 4u, loc);
        cp.op_count = 2u;
        cp.ops[0]   = mop_vreg_def(dst);
        cp.ops[1]   = mop_preg_use(XT_A2);
        emit(c, cp);
    }

    if (c->mf->has_alloca_dyn && out_aligned > 0u) {
        MInst up = minst_make(MI_CALL_ADJ_UP, 4u, loc);
        up.op_count = 1u; up.ops[0] = mop_imm((int64_t)out_aligned);
        emit(c, up);
    }

    free(arg_v); free(arg_al); free(arg_fs); free(locs);
}

/* =========================================================================
 * Trap, Overflow-Mul, & Div/Rem Helpers
 * ========================================================================= */

static void emit_trap_if_cmp(XtISelCtx *c, MCond cc, MVReg a, MVReg b, uint32_t loc) {
    uint32_t trap_mb = mfunc_new_block(c->mf, NULL);
    uint32_t cont_mb = mfunc_new_block(c->mf, NULL);

    MInst br = minst_make(MI_RV32_BCC, 4u, loc);
    br.op_count = 4u;
    br.ops[0] = mop_cond(cc);
    br.ops[1] = mop_vreg_use(a);
    br.ops[2] = mop_vreg_use(b);
    br.ops[3] = mop_block(trap_mb);
    emit(c, br);

    MInst j = minst_make(MI_RV32_J, 4u, loc);
    j.op_count = 1u; j.ops[0] = mop_block(cont_mb);
    emit(c, j);
    mfunc_add_edge(c->mf, c->cur_mblk, trap_mb);
    mfunc_add_edge(c->mf, c->cur_mblk, cont_mb);

    c->cur_mblk = trap_mb;
    emit(c, minst_make(MI_RV32_UNIMP, 4u, loc));

    c->cur_mblk = cont_mb;
}

/* Compute high 32 bits of 32x32 -> 64 multiply using 16-bit splits (no muluh/mulsh required). */
static MVReg emit_mul_hi32(XtISelCtx *c, MVReg a, MVReg b, bool is_signed, uint32_t loc) {
    MVReg mk = new_gp(c); emit_li(c, mk, 0xFFFFu, loc);
    MVReg al = new_gp(c); emit_bin(c, MI_RV32_AND, al, a, mk, loc);
    MVReg ah = new_gp(c); emit_shi(c, MI_RV32_SRLI, ah, a, 16, loc);
    MVReg bl = new_gp(c); emit_bin(c, MI_RV32_AND, bl, b, mk, loc);
    MVReg bh = new_gp(c); emit_shi(c, MI_RV32_SRLI, bh, b, 16, loc);

    MVReg p0 = new_gp(c); emit_bin(c, MI_RV32_MUL, p0, al, bl, loc);
    MVReg p1 = new_gp(c); emit_bin(c, MI_RV32_MUL, p1, al, bh, loc);
    MVReg p2 = new_gp(c); emit_bin(c, MI_RV32_MUL, p2, ah, bl, loc);
    MVReg p3 = new_gp(c); emit_bin(c, MI_RV32_MUL, p3, ah, bh, loc);

    MVReg p0h = new_gp(c); emit_shi(c, MI_RV32_SRLI, p0h, p0, 16, loc);
    MVReg p1l = new_gp(c); emit_bin(c, MI_RV32_AND,  p1l, p1, mk, loc);
    MVReg p2l = new_gp(c); emit_bin(c, MI_RV32_AND,  p2l, p2, mk, loc);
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

    MVReg z = new_gp(c);
    emit_li(c, z, 0u, loc);
    emit_trap_if_cmp(c, MCOND_EQ, b, z, loc);

    MVReg is_min_m1 = MVREG_NONE;
    MVReg call_b = b;
    if (is_s) {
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
            emit_select(c, call_b, is_min_m1, one_r, b, loc);
        } else {
            emit_trap_if_cmp(c, MCOND_NE, is_min_m1, z, loc);
        }
    }

    MVReg raw = (is_s && (inst->flags & PIR_FLAG_WRAP)) ? new_gp(c) : dst;
    MOpcode dop = is_rem ? (is_s ? MI_RV32_REM : MI_RV32_REMU)
                         : (is_s ? MI_RV32_DIV : MI_RV32_DIVU);
    emit_bin(c, dop, raw, a, call_b, loc);

    if (is_s && (inst->flags & PIR_FLAG_WRAP) && is_min_m1 != MVREG_NONE) {
        uint32_t wv_imm = is_rem ? 0u : ((w == 1u) ? 0xFFFFFF80u : (w == 2u) ? 0xFFFF8000u : 0x80000000u);
        MVReg wv = new_gp(c); emit_li(c, wv, wv_imm, loc);
        emit_select(c, dst, is_min_m1, wv, raw, loc);
    }
}

/* =========================================================================
 * Main Instruction Selection
 * ========================================================================= */

static void isel_inst(XtISelCtx *c, PirInstId iid, const PirInst *inst) {
    uint32_t loc = inst->loc_idx;

    switch (inst->op) {
        case PIR_OP_CONST: {
            MVReg dst = c->val_vreg[inst->results[0]];
            if (inst->operands[0].kind == PIR_OPER_SYM) {
                emit_sym_addr(c, dst, inst->operands[0].u.sym.name, inst->operands[0].u.sym.offset, loc);
            } else {
                emit_li(c, dst, eval_imm_u32(&inst->operands[0]), loc);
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
            MInst fa = minst_make(MI_FRAME_ADDR, 4u, loc);
            fa.op_count = 3u;
            fa.ops[0] = mop_vreg_def(dst);
            fa.ops[1] = mop_slot(c->alloca_slot[iid]);
            fa.ops[2] = mop_imm(0);
            emit(c, fa);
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
            MInst r1 = minst_make(MI_COPY, 4u, loc);
            r1.op_count = 2u; r1.ops[0] = mop_vreg_def(cur_sp); r1.ops[1] = mop_preg_use(XT_SP);
            emit(c, r1);

            MVReg nsp = new_gp(c);
            emit_bin(c, MI_RV32_SUB, nsp, cur_sp, rsz, loc);
            if (al > 16u) {
                MVReg asp = new_gp(c);
                emit_bin(c, MI_RV32_AND, asp, nsp, mk, loc);
                nsp = asp;
            }
            MInst w_sp = minst_make(MI_RV32_MOV_SP, 4u, loc);
            w_sp.op_count = 2u; w_sp.ops[0] = mop_preg_def(XT_SP); w_sp.ops[1] = mop_vreg_use(nsp);
            emit(c, w_sp);
            emit_copy(c, dst, nsp, loc);
            return;
        }

        case PIR_OP_STACKSAVE: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MInst m = minst_make(MI_COPY, 4u, loc);
            m.op_count = 2u; m.ops[0] = mop_vreg_def(dst); m.ops[1] = mop_preg_use(XT_SP);
            emit(c, m);
            return;
        }

        case PIR_OP_STACKRESTORE: {
            MVReg s = mat_op(c, &inst->operands[0], loc);
            MInst m = minst_make(MI_RV32_MOV_SP, 4u, loc);
            m.op_count = 2u; m.ops[0] = mop_preg_def(XT_SP); m.ops[1] = mop_vreg_use(s);
            emit(c, m);
            return;
        }

        case PIR_OP_VA_START: {
            MVReg ap = mat_op(c, &inst->operands[0], loc);
            MInst vs = minst_make(MI_VA_START, 4u, loc);
            vs.op_count = 1u; vs.ops[0] = mop_vreg_use(ap);
            emit(c, vs);
            return;
        }

        case PIR_OP_VA_END:
            return;

        case PIR_OP_PTR_ADD: {
            MVReg dst  = c->val_vreg[inst->results[0]];
            MVReg base = mat_op(c, &inst->operands[0], loc);
            if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                int32_t off = (int32_t)eval_imm_u32(&inst->operands[1]);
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
            MVReg ptr = mat_op(c, &inst->operands[0], loc);
            uint8_t w = xt_val_width(inst->ty);
            if (inst->align > 0u && inst->align < w && w > 1u) {
                MVReg acc = new_gp(c);
                MInst l0 = minst_make(MI_RV32_LD, 1u, loc);
                l0.is_signed = false;
                l0.op_count  = 3u;
                l0.ops[0] = mop_vreg_def(acc); l0.ops[1] = mop_vreg_use(ptr); l0.ops[2] = mop_imm(0);
                emit(c, l0);
                for (uint8_t k = 1u; k < w; ++k) {
                    MVReg bk = new_gp(c);
                    MInst lk = minst_make(MI_RV32_LD, 1u, loc);
                    lk.is_signed = false;
                    lk.op_count  = 3u;
                    lk.ops[0] = mop_vreg_def(bk); lk.ops[1] = mop_vreg_use(ptr); lk.ops[2] = mop_imm((int64_t)k);
                    emit(c, lk);

                    MVReg sh = new_gp(c);
                    emit_shi(c, MI_RV32_SLLI, sh, bk, (int64_t)(k * 8u), loc);

                    MVReg nxt = (k + 1u == w) ? dst : new_gp(c);
                    emit_bin(c, MI_RV32_OR, nxt, acc, sh, loc);
                    acc = nxt;
                }
            } else {
                MInst ld = minst_make(MI_RV32_LD, w, loc);
                ld.is_signed = false;
                ld.op_count  = 3u;
                ld.ops[0] = mop_vreg_def(dst); ld.ops[1] = mop_vreg_use(ptr); ld.ops[2] = mop_imm(0);
                emit(c, ld);
            }
            return;
        }

        case PIR_OP_STORE: {
            MVReg val = mat_op(c, &inst->operands[0], loc);
            MVReg ptr = mat_op(c, &inst->operands[1], loc);
            uint8_t w = xt_val_width(inst->ty);
            if (inst->align > 0u && inst->align < w && w > 1u) {
                for (uint8_t k = 0u; k < w; ++k) {
                    MVReg bk = val;
                    if (k > 0u) {
                        bk = new_gp(c);
                        emit_shi(c, MI_RV32_SRLI, bk, val, (int64_t)(k * 8u), loc);
                    }
                    MInst sk = minst_make(MI_RV32_ST, 1u, loc);
                    sk.op_count = 3u; sk.ops[0] = mop_vreg_use(bk); sk.ops[1] = mop_vreg_use(ptr); sk.ops[2] = mop_imm((int64_t)k);
                    emit(c, sk);
                }
            } else {
                MInst st = minst_make(MI_RV32_ST, w, loc);
                st.op_count = 3u;
                st.ops[0] = mop_vreg_use(val); st.ops[1] = mop_vreg_use(ptr); st.ops[2] = mop_imm(0);
                emit(c, st);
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
                MVReg lhs = mat_op(c, &inst->operands[0], loc);
                if (is_add && inst->operands[1].kind == PIR_OPER_IMM_INT) {
                    emit_shi(c, MI_RV32_ADDI, dst, lhs, (int64_t)(int32_t)eval_imm_u32(&inst->operands[1]), loc);
                    return;
                }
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
                MVReg x1 = new_gp(c), x2 = new_gp(c), ov = new_gp(c), zr = new_gp(c);
                emit_bin(c, MI_RV32_XOR, x1, is_add ? raw : lhs, is_add ? lhs : rhs, loc);
                emit_bin(c, MI_RV32_XOR, x2, raw, is_add ? rhs : lhs, loc);
                emit_bin(c, MI_RV32_AND, ov, x1, x2, loc);
                emit_li(c, zr, 0u, loc);
                emit_trap_if_cmp(c, MCOND_LT, ov, zr, loc);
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
                    MVReg zr = new_gp(c); emit_li(c, zr, 0u, loc);
                    emit_trap_if_cmp(c, MCOND_NE, hi, zr, loc);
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
                uint32_t sh = eval_imm_u32(&inst->operands[1]);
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
                MVReg mk  = new_gp(c); emit_li(c, mk, bits - 1u, loc);
                MVReg shv = new_gp(c); emit_bin(c, MI_RV32_AND, shv, rhs, mk, loc);
                MOpcode mop = (inst->op == PIR_OP_SHL) ? MI_RV32_SLL
                            : is_sar ? MI_RV32_SRA : MI_RV32_SRL;
                emit_bin(c, mop, dst, lhs, shv, loc);
            }
            return;
        }

        case PIR_OP_TRUNC:
        case PIR_OP_PTRTOINT:
        case PIR_OP_INTTOPTR:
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
            MVReg src = mat_op(c, &inst->operands[0], loc);
            emit_ext(c, dst, src, sw, inst->op == PIR_OP_SEXT, loc);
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
            MVReg a = mat_ext(c, &inst->operands[0], w, is_s, loc);
            MVReg b = mat_ext(c, &inst->operands[1], w, is_s, loc);
            emit_cmp_set(c, inst->op, dst, a, b, loc);
            return;
        }

        case PIR_OP_SELECT: {
            MVReg dst  = c->val_vreg[inst->results[0]];
            MVReg cond = mat_ext(c, &inst->operands[0], 1u, false, loc);
            MVReg tv   = mat_op(c, &inst->operands[1], loc);
            MVReg fv   = mat_op(c, &inst->operands[2], loc);
            emit_select(c, dst, cond, tv, fv, loc);
            return;
        }

        case PIR_OP_FENCE:
            emit(c, minst_make(MI_RV32_FENCE, 4u, loc));
            return;

        case PIR_OP_ATOMIC_LOAD: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg ptr = mat_op(c, &inst->operands[0], loc);
            MInst ld = minst_make(MI_RV32_LD, xt_val_width(inst->ty), loc);
            ld.is_signed = false;
            ld.op_count  = 3u;
            ld.ops[0] = mop_vreg_def(dst); ld.ops[1] = mop_vreg_use(ptr); ld.ops[2] = mop_imm(0);
            emit(c, ld);
            emit(c, minst_make(MI_RV32_FENCE, 4u, loc));
            return;
        }

        case PIR_OP_ATOMIC_STORE: {
            MVReg val = mat_op(c, &inst->operands[0], loc);
            MVReg ptr = mat_op(c, &inst->operands[1], loc);
            emit(c, minst_make(MI_RV32_FENCE, 4u, loc));
            MInst st = minst_make(MI_RV32_ST, xt_val_width(inst->ty), loc);
            st.op_count = 3u;
            st.ops[0] = mop_vreg_use(val); st.ops[1] = mop_vreg_use(ptr); st.ops[2] = mop_imm(0);
            emit(c, st);
            emit(c, minst_make(MI_RV32_FENCE, 4u, loc));
            return;
        }

        case PIR_OP_ATOMIC_RMW: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg ptr = mat_op(c, &inst->operands[0], loc);
            MVReg val = mat_op(c, &inst->operands[1], loc);
            MInst ar = minst_make(MI_RV32_ATOMIC_RMW, xt_val_width(inst->ty), loc);
            ar.aux_id   = (uint32_t)inst->rmw_op;
            ar.op_count = 3u;
            ar.ops[0] = mop_vreg_def_ec(dst);
            ar.ops[1] = mop_vreg_use(ptr);
            ar.ops[2] = mop_vreg_use(val);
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
            MInst j = minst_make(MI_RV32_J, 4u, loc);
            j.op_count = 1u; j.ops[0] = mop_block(dst_mb);
            emit(c, j);
            mfunc_add_edge(c->mf, c->cur_mblk, dst_mb);
            return;
        }

        case PIR_OP_BR: {
            MVReg cond = mat_ext(c, &inst->operands[0], 1u, false, loc);
            uint32_t t_mb = resolve_edge_target(c, &inst->targets[0], loc);
            uint32_t f_mb = resolve_edge_target(c, &inst->targets[1], loc);

            MVReg z = new_gp(c); emit_li(c, z, 0u, loc);
            MInst br = minst_make(MI_RV32_BCC, 4u, loc);
            br.op_count = 4u;
            br.ops[0] = mop_cond(MCOND_NE);
            br.ops[1] = mop_vreg_use(cond);
            br.ops[2] = mop_vreg_use(z);
            br.ops[3] = mop_block(t_mb);
            emit(c, br);

            MInst j = minst_make(MI_RV32_J, 4u, loc);
            j.op_count = 1u; j.ops[0] = mop_block(f_mb);
            emit(c, j);
            mfunc_add_edge(c->mf, c->cur_mblk, t_mb);
            mfunc_add_edge(c->mf, c->cur_mblk, f_mb);
            return;
        }

        case PIR_OP_SWITCH: {
            uint8_t w = xt_val_width(inst->ty);
            MVReg val = mat_ext(c, &inst->operands[0], w, true, loc);
            uint32_t nc = inst->switch_case_count;
            uint32_t def_mb = resolve_edge_target(c, &inst->targets[0], loc);

            int64_t min_v = INT64_MAX, max_v = INT64_MIN;
            for (uint32_t k = 0u; k < nc; ++k) {
                int64_t raw_cv = inst->switch_cases[k].is_negative
                                 ? -(int64_t)inst->switch_cases[k].case_lo
                                 : (int64_t)inst->switch_cases[k].case_lo;
                int64_t cv = (w == 1u) ? (int64_t)(int8_t)raw_cv
                           : (w == 2u) ? (int64_t)(int16_t)raw_cv
                                       : (int64_t)(int32_t)raw_cv;
                if (cv < min_v) min_v = cv;
                if (cv > max_v) max_v = cv;
            }
            uint64_t span = (nc > 0u) ? ((uint64_t)(max_v - min_v) + 1u) : 0u;
            bool use_tbl = (nc >= 4u && span <= 256u && span <= (uint64_t)nc * 4u);

            if (use_tbl) {
                uint32_t *tbl = (uint32_t *)malloc(span * sizeof(uint32_t));
                if (!tbl) abort();
                for (uint64_t s = 0u; s < span; ++s) tbl[s] = def_mb;
                for (uint32_t k = 0u; k < nc; ++k) {
                    int64_t raw_cv = inst->switch_cases[k].is_negative
                                     ? -(int64_t)inst->switch_cases[k].case_lo
                                     : (int64_t)inst->switch_cases[k].case_lo;
                    int64_t cv = (w == 1u) ? (int64_t)(int8_t)raw_cv
                               : (w == 2u) ? (int64_t)(int16_t)raw_cv
                                           : (int64_t)(int32_t)raw_cv;
                    uint32_t tgt = resolve_edge_target(c, &inst->switch_cases[k].target, loc);
                    tbl[(uint64_t)(cv - min_v)] = tgt;
                }
                uint32_t jtid = mfunc_add_jtable(c->mf, min_v, (uint32_t)span, tbl, def_mb);
                MVReg idx = val;
                if (min_v != 0) {
                    idx = new_gp(c);
                    emit_shi(c, MI_RV32_ADDI, idx, val, -min_v, loc);
                }
                MInst st = minst_make(MI_RV32_SWITCH_TBL, 4u, loc);
                st.op_count = 2u; st.ops[0] = mop_vreg_use(idx); st.ops[1] = mop_jtable(jtid);
                emit(c, st);
                mfunc_add_edge(c->mf, c->cur_mblk, def_mb);
                for (uint64_t s = 0u; s < span; ++s) {
                    if (tbl[s] != def_mb) mfunc_add_edge(c->mf, c->cur_mblk, tbl[s]);
                }
                free(tbl);
            } else {
                for (uint32_t k = 0u; k < nc; ++k) {
                    int64_t raw_cv = inst->switch_cases[k].is_negative
                                     ? -(int64_t)inst->switch_cases[k].case_lo
                                     : (int64_t)inst->switch_cases[k].case_lo;
                    uint32_t cv = (w == 1u) ? (uint32_t)(int32_t)(int8_t)raw_cv
                                : (w == 2u) ? (uint32_t)(int32_t)(int16_t)raw_cv
                                            : (uint32_t)raw_cv;
                    uint32_t tgt = resolve_edge_target(c, &inst->switch_cases[k].target, loc);
                    MVReg kv = new_gp(c); emit_li(c, kv, cv, loc);
                    MInst br = minst_make(MI_RV32_BCC, 4u, loc);
                    br.op_count = 4u;
                    br.ops[0] = mop_cond(MCOND_EQ);
                    br.ops[1] = mop_vreg_use(val); br.ops[2] = mop_vreg_use(kv);
                    br.ops[3] = mop_block(tgt);
                    emit(c, br);
                    mfunc_add_edge(c->mf, c->cur_mblk, tgt);
                }
                MInst j = minst_make(MI_RV32_J, 4u, loc);
                j.op_count = 1u; j.ops[0] = mop_block(def_mb);
                emit(c, j);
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
                    MInst ld = minst_make(MI_RV32_LD, 4u, loc);
                    ld.op_count = 3u;
                    ld.ops[0] = mop_vreg_def(gvs[k]);
                    ld.ops[1] = mop_vreg_use(c->multi_ret_vreg);
                    ld.ops[2] = mop_imm((int64_t)(k * 4u));
                    emit(c, ld);
                }
                for (uint32_t k = 0u; k < rc; ++k) {
                    MInst cp = minst_make(MI_COPY, 4u, loc);
                    cp.op_count = 2u; cp.ops[0] = mop_preg_def(XT_A(2u + k)); cp.ops[1] = mop_vreg_use(gvs[k]);
                    emit(c, cp);
                }
            } else if (inst->operand_count >= 1u) {
                uint8_t rw = xt_val_width(c->fn->ret_type);
                bool sext = (c->fn->attrs & PIR_FATTR_RET_SIGNEXT) != 0u;
                MVReg rv = mat_ext(c, &inst->operands[0], rw, sext, loc);
                MInst cp = minst_make(MI_COPY, 4u, loc);
                cp.op_count = 2u; cp.ops[0] = mop_preg_def(XT_A2); cp.ops[1] = mop_vreg_use(rv);
                emit(c, cp);
            }
            emit(c, minst_make(MI_RV32_RET, 4u, loc));
            return;
        }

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

    uint32_t nv = fn->values.len;
    uint32_t ni = fn->insts.len;
    uint32_t nb = fn->blocks.len;

    c.val_vreg    = nv ? (MVReg *)calloc(nv, sizeof(MVReg)) : NULL;
    c.alloca_slot = ni ? (uint32_t *)calloc(ni, sizeof(uint32_t)) : NULL;
    c.blk_map     = nb ? (uint32_t *)calloc(nb, sizeof(uint32_t)) : NULL;
    if ((nv && !c.val_vreg) || (ni && !c.alloca_slot) || (nb && !c.blk_map)) abort();

    for (uint32_t v = 0u; v < nv; ++v) {
        c.val_vreg[v] = new_gp(&c);
    }

    for (uint32_t b = 0u; b < nb; ++b) {
        c.blk_map[b] = mfunc_new_block(out_mf, fn->blocks.data[b].label);
    }

    for (uint32_t i = 0u; i < ni; ++i) {
        const PirInst *ins = &fn->insts.data[i];
        if (ins->op == PIR_OP_ALLOCA_PTR) {
            uint64_t sz = ins->imm_u64 > 0u ? ins->imm_u64 : 1u;
            uint32_t al = ins->align > 0u ? ins->align : 4u;
            c.alloca_slot[i] = mfunc_add_slot(out_mf, sz, al, false);
        } else if (ins->op == PIR_OP_ALLOCA_DYN) {
            out_mf->has_alloca_dyn = true;
        }
    }

    if (nb > 0u) {
        c.cur_mblk = c.blk_map[0];
        uint32_t start_p = 0u;
        if (fn->cabi_ret.kind == PIR_CABI_RET_MULTI_REG && fn->param_count > 0u) {
            uint64_t rsz = fn->cabi_ret.agg_size ? align_up_u64(fn->cabi_ret.agg_size, 4u) : 16u;
            uint32_t ral = fn->cabi_ret.agg_align >= 4u ? fn->cabi_ret.agg_align : 4u;
            uint32_t slot = mfunc_add_slot(out_mf, rsz, ral, false);
            c.multi_ret_vreg = c.val_vreg[fn->params[0].val_id];
            MInst fa = minst_make(MI_FRAME_ADDR, 4u, 0u);
            fa.op_count = 3u;
            fa.ops[0] = mop_vreg_def(c.multi_ret_vreg);
            fa.ops[1] = mop_slot(slot);
            fa.ops[2] = mop_imm(0);
            emit(&c, fa);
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
            MVReg dst = c.val_vreg[fn->params[start_p + i].val_id];
            if (ploc[i].in_reg) {
                MInst cp = minst_make(MI_COPY, 4u, 0u);
                cp.op_count = 2u;
                cp.ops[0] = mop_vreg_def(dst);
                cp.ops[1] = mop_preg_use(XT_A(2u + ploc[i].reg_idx));
                emit(&c, cp);
            } else {
                MInst ld = minst_make(MI_LOAD_INARG, 4u, 0u);
                ld.op_count = 2u;
                ld.ops[0] = mop_vreg_def(dst);
                ld.ops[1] = mop_imm((int64_t)ploc[i].stk_off);
                emit(&c, ld);
            }
        }
        free(p_al); free(p_fs); free(ploc);
    }

    for (uint32_t b = 0u; b < nb && c.ok; ++b) {
        c.cur_mblk = c.blk_map[b];
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len && c.ok; ++j) {
            PirInstId iid = blk->insts.data[j];
            isel_inst(&c, iid, &fn->insts.data[iid]);
        }
    }

    free(c.val_vreg);
    free(c.alloca_slot);
    free(c.blk_map);
    return c.ok;
}

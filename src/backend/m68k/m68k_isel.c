/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

/*
 * Motorola 68000 / 68040 (m68k-unknown-elf / m68k-unknown-linux-gnu)
 * Instruction Selection (LIR -> MIR).
 *
 * System V M68k cdecl calling convention:
 *   - All arguments passed on the 4-byte-aligned stack (big-endian).
 *   - Integer/pointer returns in %d0; 64-bit i64 returns in %d0:%d1 (%d0=hi, %d1=lo).
 *   - Hardware FPU f32/f64 returns in %fp0.
 *   - Inline byval aggregates on stack; non-empty retbuf aggregates via hidden sret pointer.
 *   - Reuses MI_T2_* MIR opcodes so no new MOpcode enum values are added.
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

    /* Hidden multi-reg return buffer vreg (for i64 returns in %d0:%d1). */
    MVReg     multi_ret_vreg;
} M68kISelCtx;

static bool m68k_is_fp_type(PirType ty) {
    return ty.kind == PIR_TYPE_SCALAR &&
           (ty.u.scalar == PIR_SCALAR_F32 || ty.u.scalar == PIR_SCALAR_F64);
}

static uint8_t m68k_val_width(PirType ty) {
    if (ty.kind == PIR_TYPE_SCALAR) {
        switch (ty.u.scalar) {
            case PIR_SCALAR_I8:  return 1u;
            case PIR_SCALAR_I16: return 2u;
            case PIR_SCALAR_F64: return 8u;
            case PIR_SCALAR_I32: case PIR_SCALAR_F32: case PIR_SCALAR_PTR:
            case PIR_SCALAR_VOID: case PIR_SCALAR_I64: case PIR_SCALAR_I128:
            case PIR_SCALAR_VALIST:
                return 4u;
        }
    }
    return 4u;
}

static void emit(M68kISelCtx *c, MInst ins) {
    mblock_push(&c->mf->blocks.data[c->cur_mblk], ins);
}

static MVReg new_gp(M68kISelCtx *c) {
    return mfunc_new_vreg(c->mf, MREG_CLASS_GP, 4u);
}

static MVReg new_fp(M68kISelCtx *c, uint8_t bytes) {
    return mfunc_new_vreg(c->mf, MREG_CLASS_FP, bytes);
}

static uint32_t eval_imm_u32(const PirOperand *op) {
    uint64_t raw = op->u.imm_int.is_negative ? (UINT64_C(0) - op->u.imm_int.lo) : op->u.imm_int.lo;
    return (uint32_t)(raw & 0xFFFFFFFFu);
}

static void emit_li(M68kISelCtx *c, MVReg dst, uint32_t val, uint32_t loc) {
    MInst li = minst_make(MI_T2_LI, 4u, loc);
    li.op_count = 2u;
    li.ops[0]   = mop_vreg_def(dst);
    li.ops[1]   = mop_imm((int64_t)(int32_t)val);
    emit(c, li);
}

static void emit_copy(M68kISelCtx *c, MVReg dst, MVReg src, uint8_t w, uint32_t loc) {
    MInst cp = minst_make(MI_COPY, w, loc);
    cp.op_count = 2u;
    cp.ops[0]   = mop_vreg_def(dst);
    cp.ops[1]   = mop_vreg_use(src);
    emit(c, cp);
}

static void emit_ext(M68kISelCtx *c, MVReg dst, MVReg src, uint8_t from_w, bool is_signed, uint32_t loc) {
    if (from_w >= 4u) {
        emit_copy(c, dst, src, 4u, loc);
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

static void emit_sym_addr(M68kISelCtx *c, MVReg dst, const char *name, int64_t offset, uint32_t loc) {
    bool is_func = false, is_tls = false;
    lookup_symbol_meta(c->mod, name, &is_func, &is_tls);
    MInst sa = minst_make(MI_T2_SYM_ADDR, 4u, loc);
    sa.op_count = 2u;
    sa.ops[0]   = mop_vreg_def(dst);
    sa.ops[1]   = mop_sym(name, is_func ? 0 : offset, is_func, is_tls, false);
    emit(c, sa);
    if (is_func && offset != 0) {
        MVReg t = new_gp(c);
        emit_copy(c, t, dst, 4u, loc);
        MInst ad = minst_make(MI_T2_ADDI, 4u, loc);
        ad.op_count = 3u;
        ad.ops[0]   = mop_vreg_def(dst);
        ad.ops[1]   = mop_vreg_use(t);
        ad.ops[2]   = mop_imm(offset);
        emit(c, ad);
    }
}

static void emit_load_imm_fp(M68kISelCtx *c, MVReg dst, uint64_t bits, uint8_t w, uint32_t loc) {
    MInst lf = minst_make(MI_T2_LOAD_IMM_FP, w, loc);
    lf.op_count = 2u;
    lf.ops[0]   = mop_vreg_def(dst);
    lf.ops[1]   = mop_imm((int64_t)bits);
    emit(c, lf);
}

static MVReg mat_op(M68kISelCtx *c, const PirOperand *op, uint32_t loc) {
    switch (op->kind) {
        case PIR_OPER_VAL:
            return c->val_vreg[op->u.val];
        case PIR_OPER_IMM_INT: {
            MVReg r = new_gp(c);
            emit_li(c, r, eval_imm_u32(op), loc);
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

static MVReg mat_ext(M68kISelCtx *c, const PirOperand *op, uint8_t w, bool is_signed, uint32_t loc) {
    MVReg v = mat_op(c, op, loc);
    if (w >= 4u) return v;
    MVReg e = new_gp(c);
    emit_ext(c, e, v, w, is_signed, loc);
    return e;
}

static void emit_trap_if_nz(M68kISelCtx *c, MVReg cond, uint32_t loc) {
    uint32_t trap_mb = mfunc_new_block(c->mf, NULL);
    uint32_t cont_mb = mfunc_new_block(c->mf, NULL);

    MInst br = minst_make(MI_T2_BR_NZ, 4u, loc);
    br.op_count = 2u; br.ops[0] = mop_vreg_use(cond); br.ops[1] = mop_block(trap_mb);
    emit(c, br);

    MInst jc = minst_make(MI_T2_B, 4u, loc);
    jc.op_count = 1u; jc.ops[0] = mop_block(cont_mb);
    emit(c, jc);

    mfunc_add_edge(c->mf, c->cur_mblk, trap_mb);
    mfunc_add_edge(c->mf, c->cur_mblk, cont_mb);

    c->cur_mblk = trap_mb;
    emit(c, minst_make(MI_T2_TRAP, 4u, loc));

    c->cur_mblk = cont_mb;
}

static void emit_trap_if_cmp(M68kISelCtx *c, MCond cc, MVReg lhs, MVReg rhs, uint32_t loc) {
    uint32_t trap_mb = mfunc_new_block(c->mf, NULL);
    uint32_t cont_mb = mfunc_new_block(c->mf, NULL);

    MInst br = minst_make(MI_T2_BC, 4u, loc);
    br.op_count = 4u;
    br.ops[0] = mop_vreg_use(lhs);
    br.ops[1] = mop_vreg_use(rhs);
    br.ops[2] = mop_cond(cc);
    br.ops[3] = mop_block(trap_mb);
    emit(c, br);

    MInst jc = minst_make(MI_T2_B, 4u, loc);
    jc.op_count = 1u; jc.ops[0] = mop_block(cont_mb);
    emit(c, jc);

    mfunc_add_edge(c->mf, c->cur_mblk, trap_mb);
    mfunc_add_edge(c->mf, c->cur_mblk, cont_mb);

    c->cur_mblk = trap_mb;
    emit(c, minst_make(MI_T2_TRAP, 4u, loc));

    c->cur_mblk = cont_mb;
}

/* =========================================================================
 * SysV M68k Stack Argument Planner (All Args on 4-byte Aligned Stack)
 * ========================================================================= */

static uint64_t m68k_plan_stack_args(uint32_t n, uint32_t fixed_n, bool is_variadic,
                                     const uint8_t *widths, const bool *is_fp,
                                     const uint64_t *byval_sz, const bool *no_f32_prom,
                                     int64_t *out_off, uint64_t *out_sz) {
    uint64_t off = 0u;
    for (uint32_t i = 0u; i < n; ++i) {
        bool is_va = is_variadic && (i >= fixed_n);
        uint64_t sz = 4u;
        if (byval_sz && byval_sz[i] > 0u) {
            sz = (byval_sz[i] + 3u) & ~UINT64_C(3);
            if (sz == 0u) sz = 4u;
        } else if (is_fp[i] && (widths[i] == 8u || (is_va && !(no_f32_prom && no_f32_prom[i])))) {
            sz = 8u;
        } else {
            sz = 4u;
        }
        out_off[i] = (int64_t)off;
        if (out_sz) out_sz[i] = sz;
        off += sz;
    }
    return (off + 3u) & ~UINT64_C(3);
}

/* =========================================================================
 * Block-Parameter Parallel Copies & Edge Splitting
 * ========================================================================= */

static void emit_branch_pcopy(M68kISelCtx *c, const PirBranchTarget *bt, uint32_t loc) {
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
            ents[cnt].imm_bits   = (uint64_t)eval_imm_u32(aop);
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
        MInst pc = minst_make(MI_PCOPY, 4u, loc);
        pc.aux_id = pid;
        emit(c, pc);
    }
    free(ents);
}

static uint32_t resolve_edge_target(M68kISelCtx *c, const PirBranchTarget *bt, uint32_t loc) {
    uint32_t dst_mb = c->blk_map[bt->target];
    if (bt->arg_count == 0u) return dst_mb;
    uint32_t tramp = mfunc_new_block(c->mf, NULL);
    uint32_t saved = c->cur_mblk;
    c->cur_mblk = tramp;
    emit_branch_pcopy(c, bt, loc);
    MInst j = minst_make(MI_T2_B, 4u, loc);
    j.op_count = 1u; j.ops[0] = mop_block(dst_mb);
    emit(c, j);
    mfunc_add_edge(c->mf, tramp, dst_mb);
    c->cur_mblk = saved;
    return tramp;
}

/* =========================================================================
 * Call Lowering (Direct & Indirect)
 * ========================================================================= */

static void isel_call(M68kISelCtx *c, const PirInst *inst, uint32_t loc) {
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
    MVReg multi_ret_buf = MVREG_NONE;
    if (is_multi_ret && inst->operand_count >= 2u) {
        multi_ret_buf = mat_op(c, &inst->operands[1], loc);
    }

    MVReg ind_target = MVREG_NONE;
    if (is_ind) {
        ind_target = mat_op(c, &inst->operands[0], loc);
    }

    uint32_t nargs = (inst->operand_count > first_arg) ? (inst->operand_count - first_arg) : 0u;
    uint32_t eff_fixed = is_multi_ret ? (callee_param_count > 0u ? callee_param_count - 1u : 0u)
                                      : callee_param_count;

    MVReg    *arg_v    = nargs ? (MVReg *)calloc(nargs, sizeof(MVReg)) : NULL;
    bool     *arg_fp   = nargs ? (bool *)calloc(nargs, sizeof(bool)) : NULL;
    uint8_t  *arg_w    = nargs ? (uint8_t *)calloc(nargs, sizeof(uint8_t)) : NULL;
    uint64_t *byval_sz = nargs ? (uint64_t *)calloc(nargs, sizeof(uint64_t)) : NULL;
    bool     *no_f32p  = nargs ? (bool *)calloc(nargs, sizeof(bool)) : NULL;
    int64_t  *arg_off  = nargs ? (int64_t *)calloc(nargs, sizeof(int64_t)) : NULL;
    if (nargs && (!arg_v || !arg_fp || !arg_w || !byval_sz || !no_f32p || !arg_off)) abort();

    for (uint32_t i = 0u; i < nargs; ++i) {
        const PirOperand *aop = &inst->operands[first_arg + i];
        arg_v[i]   = mat_op(c, aop, loc);
        arg_fp[i]  = m68k_is_fp_type(aop->type);
        arg_w[i]   = m68k_val_width(aop->type);
        no_f32p[i] = aop->call_no_f32_promote;

        uint32_t pi = is_multi_ret ? (i + 1u) : i;
        if (callee_params && pi < callee_param_count && callee_params[pi].abi_byval_size > 0u) {
            byval_sz[i] = callee_params[pi].abi_byval_size;
        }
        if (aop->call_byval_size > 0u) {
            byval_sz[i] = aop->call_byval_size;
        }

        /* C variadic default promotion: f32 -> f64 */
        if (is_variadic && i >= eff_fixed && arg_fp[i] && arg_w[i] == 4u && !no_f32p[i]) {
            MVReg dv = new_fp(c, 8u);
            MInst cv = minst_make(MI_T2_FCVT_F2F, 8u, loc);
            cv.op_count = 2u; cv.ops[0] = mop_vreg_def(dv); cv.ops[1] = mop_vreg_use(arg_v[i]);
            emit(c, cv);
            arg_v[i] = dv;
            arg_w[i] = 8u;
        }

        /* Extend i8/i16 args to 32-bit stack slot (default zeroext unless signext). */
        if (!arg_fp[i] && byval_sz[i] == 0u && arg_w[i] < 4u) {
            bool sext = (callee_params && pi < callee_param_count &&
                         (callee_params[pi].attrs & PIR_PATTR_SIGNEXT) != 0u);
            MVReg wv = new_gp(c);
            emit_ext(c, wv, arg_v[i], arg_w[i], sext, loc);
            arg_v[i] = wv;
            arg_w[i] = 4u;
        }
    }

    uint64_t out_bytes = m68k_plan_stack_args(nargs, eff_fixed, is_variadic,
                                              arg_w, arg_fp, byval_sz, no_f32p, arg_off, NULL);
    if (out_bytes > c->mf->max_out_args_bytes) c->mf->max_out_args_bytes = out_bytes;

    if (out_bytes > 0u) {
        MInst dn = minst_make(MI_CALL_ADJ_DOWN, 4u, loc);
        dn.op_count = 1u; dn.ops[0] = mop_imm((int64_t)out_bytes);
        emit(c, dn);
    }

    for (uint32_t i = 0u; i < nargs; ++i) {
        if (byval_sz[i] > 0u) {
            uint64_t rem = byval_sz[i];
            int64_t off = 0;
            while (rem >= 4u) {
                MVReg w = new_gp(c);
                MInst ld = minst_make(MI_T2_LD, 4u, loc);
                ld.op_count = 3u;
                ld.ops[0] = mop_vreg_def(w);
                ld.ops[1] = mop_vreg_use(arg_v[i]);
                ld.ops[2] = mop_imm(off);
                emit(c, ld);

                MInst st = minst_make(MI_STORE_OUTARG, 4u, loc);
                st.op_count = 2u;
                st.ops[0] = mop_vreg_use(w);
                st.ops[1] = mop_imm(arg_off[i] + off);
                emit(c, st);
                off += 4;
                rem -= 4u;
            }
            while (rem > 0u) {
                MVReg b = new_gp(c);
                MInst ld = minst_make(MI_T2_LD, 1u, loc);
                ld.is_signed = false;
                ld.op_count = 3u;
                ld.ops[0] = mop_vreg_def(b);
                ld.ops[1] = mop_vreg_use(arg_v[i]);
                ld.ops[2] = mop_imm(off);
                emit(c, ld);

                MInst st = minst_make(MI_STORE_OUTARG, 1u, loc);
                st.op_count = 2u;
                st.ops[0] = mop_vreg_use(b);
                st.ops[1] = mop_imm(arg_off[i] + off);
                emit(c, st);
                off += 1;
                rem -= 1u;
            }
        } else {
            uint8_t sw = arg_fp[i] ? arg_w[i] : 4u;
            MInst st = minst_make(MI_STORE_OUTARG, sw, loc);
            st.op_count = 2u;
            st.ops[0] = mop_vreg_use(arg_v[i]);
            st.ops[1] = mop_imm(arg_off[i]);
            emit(c, st);
        }
    }

    if (is_ind) {
        MInst ci = minst_make(MI_T2_CALL_IND, 4u, loc);
        ci.is_call  = true;
        ci.op_count = 1u;
        ci.ops[0]   = mop_vreg_use(ind_target);
        emit(c, ci);
    } else {
        MInst cl = minst_make(MI_T2_CALL, 4u, loc);
        cl.is_call  = true;
        cl.op_count = 1u;
        cl.ops[0]   = mop_sym(inst->operands[0].u.sym.name, 0, true, false, false);
        emit(c, cl);
    }

    if (out_bytes > 0u) {
        MInst up = minst_make(MI_CALL_ADJ_UP, 4u, loc);
        up.op_count = 1u; up.ops[0] = mop_imm((int64_t)out_bytes);
        emit(c, up);
    }

    /* Capture return value(s) */
    if (is_multi_ret && multi_ret_buf != MVREG_NONE) {
        /* 64-bit i64 return in %d0:%d1 (big-endian: %d0=hi at +0, %d1=lo at +4). */
        MVReg r0 = new_gp(c);
        MVReg r1 = new_gp(c);
        MInst c0 = minst_make(MI_COPY, 4u, loc);
        c0.op_count = 2u; c0.ops[0] = mop_vreg_def(r0); c0.ops[1] = mop_preg_use(M68K_D0);
        emit(c, c0);
        MInst c1 = minst_make(MI_COPY, 4u, loc);
        c1.op_count = 2u; c1.ops[0] = mop_vreg_def(r1); c1.ops[1] = mop_preg_use(M68K_D1);
        emit(c, c1);

        MInst s0 = minst_make(MI_T2_ST, 4u, loc);
        s0.op_count = 3u; s0.ops[0] = mop_vreg_use(r0); s0.ops[1] = mop_vreg_use(multi_ret_buf); s0.ops[2] = mop_imm(0);
        emit(c, s0);
        MInst s1 = minst_make(MI_T2_ST, 4u, loc);
        s1.op_count = 3u; s1.ops[0] = mop_vreg_use(r1); s1.ops[1] = mop_vreg_use(multi_ret_buf); s1.ops[2] = mop_imm(4);
        emit(c, s1);
    } else if (inst->results[0] != PIR_INVALID_ID) {
        MVReg dst = c->val_vreg[inst->results[0]];
        if (m68k_is_fp_type(ret_ty)) {
            uint8_t fw = m68k_val_width(ret_ty);
            MInst cp = minst_make(MI_COPY, fw, loc);
            cp.op_count = 2u; cp.ops[0] = mop_vreg_def(dst); cp.ops[1] = mop_preg_use(M68K_FP(0u));
            emit(c, cp);
        } else {
            MInst cp = minst_make(MI_COPY, 4u, loc);
            cp.op_count = 2u; cp.ops[0] = mop_vreg_def(dst); cp.ops[1] = mop_preg_use(M68K_D0);
            emit(c, cp);
        }
    }

    free(arg_v);
    free(arg_fp);
    free(arg_w);
    free(byval_sz);
    free(no_f32p);
    free(arg_off);
}

/* =========================================================================
 * Instruction Selection Per LIR Instruction
 * ========================================================================= */

static void isel_inst(M68kISelCtx *c, const PirInst *inst) {
    uint32_t loc = inst->loc_idx;
    MVReg dst = (inst->results[0] != PIR_INVALID_ID) ? c->val_vreg[inst->results[0]] : MVREG_NONE;
    uint8_t w = m68k_val_width(inst->ty);

    switch (inst->op) {
        case PIR_OP_CONST: {
            const PirOperand *op = &inst->operands[0];
            if (op->kind == PIR_OPER_IMM_FLOAT) {
                emit_load_imm_fp(c, dst, op->u.imm_float.bits, w, loc);
            } else if (op->kind == PIR_OPER_SYM) {
                emit_sym_addr(c, dst, op->u.sym.name, op->u.sym.offset, loc);
            } else {
                emit_li(c, dst, eval_imm_u32(op), loc);
            }
            break;
        }

        case PIR_OP_ADDR: {
            emit_sym_addr(c, dst, inst->operands[0].u.sym.name, inst->operands[0].u.sym.offset, loc);
            break;
        }

        case PIR_OP_ALLOCA_PTR: {
            uint32_t slot = c->alloca_slot[inst->results[0]];
            MInst fa = minst_make(MI_FRAME_ADDR, 4u, loc);
            fa.op_count = 3u;
            fa.ops[0] = mop_vreg_def(dst);
            fa.ops[1] = mop_slot(slot);
            fa.ops[2] = mop_imm(0);
            emit(c, fa);
            break;
        }

        case PIR_OP_ALLOCA_DYN: {
            /* sp = (sp - align_up(sz, 4)) & -align; dst = sp */
            MVReg sz = mat_op(c, &inst->operands[0], loc);
            uint32_t al = inst->align > 4u ? inst->align : 4u;
            MVReg rsz = new_gp(c);
            MInst ad = minst_make(MI_T2_ADDI, 4u, loc);
            ad.op_count = 3u; ad.ops[0] = mop_vreg_def(rsz); ad.ops[1] = mop_vreg_use(sz); ad.ops[2] = mop_imm((int64_t)(al - 1u));
            emit(c, ad);
            MVReg asz = new_gp(c);
            MInst an = minst_make(MI_T2_ANDI, 4u, loc);
            an.op_count = 3u; an.ops[0] = mop_vreg_def(asz); an.ops[1] = mop_vreg_use(rsz); an.ops[2] = mop_imm(-(int64_t)al);
            emit(c, an);
            MVReg cur_sp = new_gp(c);
            MInst gsp = minst_make(MI_T2_MOV, 4u, loc);
            gsp.op_count = 2u; gsp.ops[0] = mop_vreg_def(cur_sp); gsp.ops[1] = mop_preg_use(M68K_SP);
            emit(c, gsp);
            MVReg nsp = new_gp(c);
            MInst sb = minst_make(MI_T2_SUB, 4u, loc);
            sb.op_count = 3u; sb.ops[0] = mop_vreg_def(nsp); sb.ops[1] = mop_vreg_use(cur_sp); sb.ops[2] = mop_vreg_use(asz);
            emit(c, sb);
            MVReg ansp = new_gp(c);
            MInst aa = minst_make(MI_T2_ANDI, 4u, loc);
            aa.op_count = 3u; aa.ops[0] = mop_vreg_def(ansp); aa.ops[1] = mop_vreg_use(nsp); aa.ops[2] = mop_imm(-(int64_t)al);
            emit(c, aa);
            MInst ssp = minst_make(MI_T2_MOV, 4u, loc);
            ssp.op_count = 2u; ssp.ops[0] = mop_preg_def(M68K_SP); ssp.ops[1] = mop_vreg_use(ansp);
            emit(c, ssp);
            emit_copy(c, dst, ansp, 4u, loc);
            c->mf->has_alloca_dyn = true;
            break;
        }

        case PIR_OP_STACKSAVE: {
            MInst gsp = minst_make(MI_T2_MOV, 4u, loc);
            gsp.op_count = 2u; gsp.ops[0] = mop_vreg_def(dst); gsp.ops[1] = mop_preg_use(M68K_SP);
            emit(c, gsp);
            break;
        }

        case PIR_OP_STACKRESTORE: {
            MVReg sv = mat_op(c, &inst->operands[0], loc);
            MInst ssp = minst_make(MI_T2_MOV, 4u, loc);
            ssp.op_count = 2u; ssp.ops[0] = mop_preg_def(M68K_SP); ssp.ops[1] = mop_vreg_use(sv);
            emit(c, ssp);
            c->mf->has_alloca_dyn = true;
            break;
        }

        case PIR_OP_PTR_ADD: {
            MVReg base = mat_op(c, &inst->operands[0], loc);
            if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                int64_t off = (int64_t)(int32_t)eval_imm_u32(&inst->operands[1]);
                if (off == 0) {
                    emit_copy(c, dst, base, 4u, loc);
                } else {
                    MInst ad = minst_make(MI_T2_ADDI, 4u, loc);
                    ad.op_count = 3u;
                    ad.ops[0] = mop_vreg_def(dst); ad.ops[1] = mop_vreg_use(base); ad.ops[2] = mop_imm(off);
                    emit(c, ad);
                }
            } else {
                MVReg off = mat_op(c, &inst->operands[1], loc);
                MInst ad = minst_make(MI_T2_ADD, 4u, loc);
                ad.op_count = 3u;
                ad.ops[0] = mop_vreg_def(dst); ad.ops[1] = mop_vreg_use(base); ad.ops[2] = mop_vreg_use(off);
                emit(c, ad);
            }
            break;
        }

        case PIR_OP_LOAD: {
            MVReg ptr = mat_op(c, &inst->operands[0], loc);
            if (m68k_is_fp_type(inst->ty)) {
                MInst ld = minst_make(MI_T2_VLD, w, loc);
                ld.op_count = 3u;
                ld.ops[0] = mop_vreg_def(dst); ld.ops[1] = mop_vreg_use(ptr); ld.ops[2] = mop_imm(0);
                emit(c, ld);
            } else {
                MInst ld = minst_make(MI_T2_LD, w, loc);
                ld.is_signed = false;
                ld.op_count  = 3u;
                ld.ops[0] = mop_vreg_def(dst); ld.ops[1] = mop_vreg_use(ptr); ld.ops[2] = mop_imm(0);
                emit(c, ld);
            }
            break;
        }

        case PIR_OP_STORE: {
            MVReg val = mat_op(c, &inst->operands[0], loc);
            MVReg ptr = mat_op(c, &inst->operands[1], loc);
            uint8_t sw = m68k_val_width(inst->operands[0].type);
            if (m68k_is_fp_type(inst->operands[0].type)) {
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

        case PIR_OP_ADD:
        case PIR_OP_SUB: {
            bool is_add = (inst->op == PIR_OP_ADD);
            bool trap_s = (inst->flags & PIR_FLAG_TRAP_S) != 0u;
            bool trap_u = (inst->flags & PIR_FLAG_TRAP_U) != 0u;

            if (!trap_s && !trap_u) {
                MVReg lhs = mat_op(c, &inst->operands[0], loc);
                MVReg rhs = mat_op(c, &inst->operands[1], loc);
                MInst op = minst_make(is_add ? MI_T2_ADD : MI_T2_SUB, 4u, loc);
                op.op_count = 3u;
                op.ops[0] = mop_vreg_def(dst); op.ops[1] = mop_vreg_use(lhs); op.ops[2] = mop_vreg_use(rhs);
                emit(c, op);
            } else if (trap_u) {
                MVReg lhs = mat_ext(c, &inst->operands[0], w, false, loc);
                MVReg rhs = mat_ext(c, &inst->operands[1], w, false, loc);
                MVReg raw = new_gp(c);
                MInst op = minst_make(is_add ? MI_T2_ADD : MI_T2_SUB, 4u, loc);
                op.op_count = 3u; op.ops[0] = mop_vreg_def(raw); op.ops[1] = mop_vreg_use(lhs); op.ops[2] = mop_vreg_use(rhs);
                emit(c, op);

                uint32_t max_u = (w == 1u) ? 0xFFu : (w == 2u) ? 0xFFFFu : 0xFFFFFFFFu;
                MVReg ovf = new_gp(c);
                if (is_add && w < 4u) {
                    MVReg lim = new_gp(c); emit_li(c, lim, max_u, loc);
                    MInst cm = minst_make(MI_T2_CMP_SET, 4u, loc);
                    cm.op_count = 4u; cm.ops[0] = mop_vreg_def(ovf); cm.ops[1] = mop_vreg_use(raw); cm.ops[2] = mop_vreg_use(lim); cm.ops[3] = mop_cond(MCOND_HI);
                    emit(c, cm);
                } else if (is_add) {
                    MInst cm = minst_make(MI_T2_CMP_SET, 4u, loc);
                    cm.op_count = 4u; cm.ops[0] = mop_vreg_def(ovf); cm.ops[1] = mop_vreg_use(raw); cm.ops[2] = mop_vreg_use(lhs); cm.ops[3] = mop_cond(MCOND_CC);
                    emit(c, cm);
                } else {
                    MInst cm = minst_make(MI_T2_CMP_SET, 4u, loc);
                    cm.op_count = 4u; cm.ops[0] = mop_vreg_def(ovf); cm.ops[1] = mop_vreg_use(lhs); cm.ops[2] = mop_vreg_use(rhs); cm.ops[3] = mop_cond(MCOND_CC);
                    emit(c, cm);
                }
                emit_trap_if_nz(c, ovf, loc);
                emit_copy(c, dst, raw, 4u, loc);
            } else {
                MVReg lhs = mat_ext(c, &inst->operands[0], w, true, loc);
                MVReg rhs = mat_ext(c, &inst->operands[1], w, true, loc);
                MVReg raw = new_gp(c);
                MInst op = minst_make(is_add ? MI_T2_ADD : MI_T2_SUB, 4u, loc);
                op.op_count = 3u; op.ops[0] = mop_vreg_def(raw); op.ops[1] = mop_vreg_use(lhs); op.ops[2] = mop_vreg_use(rhs);
                emit(c, op);

                MVReg ovf = new_gp(c);
                if (w < 4u) {
                    MVReg er = new_gp(c);
                    emit_ext(c, er, raw, w, true, loc);
                    MInst cm = minst_make(MI_T2_CMP_SET, 4u, loc);
                    cm.op_count = 4u; cm.ops[0] = mop_vreg_def(ovf); cm.ops[1] = mop_vreg_use(er); cm.ops[2] = mop_vreg_use(raw); cm.ops[3] = mop_cond(MCOND_NE);
                    emit(c, cm);
                } else {
                    MVReg t1 = new_gp(c);
                    MInst x1 = minst_make(MI_T2_XOR, 4u, loc);
                    x1.op_count = 3u; x1.ops[0] = mop_vreg_def(t1); x1.ops[1] = mop_vreg_use(raw); x1.ops[2] = mop_vreg_use(lhs);
                    emit(c, x1);
                    MVReg t2 = new_gp(c);
                    MInst x2 = minst_make(MI_T2_XOR, 4u, loc);
                    x2.op_count = 3u; x2.ops[0] = mop_vreg_def(t2);
                    x2.ops[1] = mop_vreg_use(is_add ? raw : lhs);
                    x2.ops[2] = mop_vreg_use(rhs);
                    emit(c, x2);
                    MVReg t3 = new_gp(c);
                    MInst an = minst_make(MI_T2_AND, 4u, loc);
                    an.op_count = 3u; an.ops[0] = mop_vreg_def(t3); an.ops[1] = mop_vreg_use(t1); an.ops[2] = mop_vreg_use(t2);
                    emit(c, an);
                    MVReg zr = new_gp(c); emit_li(c, zr, 0u, loc);
                    MInst cm = minst_make(MI_T2_CMP_SET, 4u, loc);
                    cm.op_count = 4u; cm.ops[0] = mop_vreg_def(ovf); cm.ops[1] = mop_vreg_use(t3); cm.ops[2] = mop_vreg_use(zr); cm.ops[3] = mop_cond(MCOND_LT);
                    emit(c, cm);
                }
                emit_trap_if_nz(c, ovf, loc);
                emit_copy(c, dst, raw, 4u, loc);
            }
            break;
        }

        case PIR_OP_MUL: {
            bool trap_s = (inst->flags & PIR_FLAG_TRAP_S) != 0u;
            bool trap_u = (inst->flags & PIR_FLAG_TRAP_U) != 0u;

            if (!trap_s && !trap_u) {
                MVReg lhs = mat_op(c, &inst->operands[0], loc);
                MVReg rhs = mat_op(c, &inst->operands[1], loc);
                MInst ml = minst_make(MI_T2_MUL, 4u, loc);
                ml.op_count = 3u;
                ml.ops[0] = mop_vreg_def(dst); ml.ops[1] = mop_vreg_use(lhs); ml.ops[2] = mop_vreg_use(rhs);
                emit(c, ml);
            } else if (trap_u) {
                MVReg lhs = mat_ext(c, &inst->operands[0], w, false, loc);
                MVReg rhs = mat_ext(c, &inst->operands[1], w, false, loc);
                MVReg lo = new_gp(c);
                MVReg hi = new_gp(c);
                MInst mw = minst_make(MI_T2_MUL_WIDE, 4u, loc);
                mw.is_signed = false;
                mw.op_count  = 4u;
                mw.ops[0] = mop_vreg_def(lo); mw.ops[1] = mop_vreg_def(hi);
                mw.ops[2] = mop_vreg_use(lhs); mw.ops[3] = mop_vreg_use(rhs);
                emit(c, mw);

                uint32_t max_u = (w == 1u) ? 0xFFu : (w == 2u) ? 0xFFFFu : 0xFFFFFFFFu;
                MVReg ovf = new_gp(c);
                if (w < 4u) {
                    MVReg lim = new_gp(c); emit_li(c, lim, max_u, loc);
                    MInst cm = minst_make(MI_T2_CMP_SET, 4u, loc);
                    cm.op_count = 4u; cm.ops[0] = mop_vreg_def(ovf); cm.ops[1] = mop_vreg_use(lo); cm.ops[2] = mop_vreg_use(lim); cm.ops[3] = mop_cond(MCOND_HI);
                    emit(c, cm);
                } else {
                    MVReg zr = new_gp(c); emit_li(c, zr, 0u, loc);
                    MInst cm = minst_make(MI_T2_CMP_SET, 4u, loc);
                    cm.op_count = 4u; cm.ops[0] = mop_vreg_def(ovf); cm.ops[1] = mop_vreg_use(hi); cm.ops[2] = mop_vreg_use(zr); cm.ops[3] = mop_cond(MCOND_NE);
                    emit(c, cm);
                }
                emit_trap_if_nz(c, ovf, loc);
                emit_copy(c, dst, lo, 4u, loc);
            } else {
                MVReg lhs = mat_ext(c, &inst->operands[0], w, true, loc);
                MVReg rhs = mat_ext(c, &inst->operands[1], w, true, loc);
                MVReg lo = new_gp(c);
                MVReg hi = new_gp(c);
                MInst mw = minst_make(MI_T2_MUL_WIDE, 4u, loc);
                mw.is_signed = true;
                mw.op_count  = 4u;
                mw.ops[0] = mop_vreg_def(lo); mw.ops[1] = mop_vreg_def(hi);
                mw.ops[2] = mop_vreg_use(lhs); mw.ops[3] = mop_vreg_use(rhs);
                emit(c, mw);

                MVReg ovf = new_gp(c);
                if (w < 4u) {
                    MVReg el = new_gp(c);
                    emit_ext(c, el, lo, w, true, loc);
                    MInst cm = minst_make(MI_T2_CMP_SET, 4u, loc);
                    cm.op_count = 4u; cm.ops[0] = mop_vreg_def(ovf); cm.ops[1] = mop_vreg_use(el); cm.ops[2] = mop_vreg_use(lo); cm.ops[3] = mop_cond(MCOND_NE);
                    emit(c, cm);
                } else {
                    MVReg sgn = new_gp(c);
                    MInst sr = minst_make(MI_T2_ASRI, 4u, loc);
                    sr.op_count = 3u; sr.ops[0] = mop_vreg_def(sgn); sr.ops[1] = mop_vreg_use(lo); sr.ops[2] = mop_imm(31);
                    emit(c, sr);
                    MInst cm = minst_make(MI_T2_CMP_SET, 4u, loc);
                    cm.op_count = 4u; cm.ops[0] = mop_vreg_def(ovf); cm.ops[1] = mop_vreg_use(hi); cm.ops[2] = mop_vreg_use(sgn); cm.ops[3] = mop_cond(MCOND_NE);
                    emit(c, cm);
                }
                emit_trap_if_nz(c, ovf, loc);
                emit_copy(c, dst, lo, 4u, loc);
            }
            break;
        }

        case PIR_OP_MUL_WIDE_S:
        case PIR_OP_MUL_WIDE_U: {
            bool is_s = (inst->op == PIR_OP_MUL_WIDE_S);
            MVReg lhs = mat_ext(c, &inst->operands[0], w, is_s, loc);
            MVReg rhs = mat_ext(c, &inst->operands[1], w, is_s, loc);
            MVReg rlo = c->val_vreg[inst->results[0]];
            MVReg rhi = c->val_vreg[inst->results[1]];
            if (w == 4u) {
                MInst mw = minst_make(MI_T2_MUL_WIDE, 4u, loc);
                mw.is_signed = is_s;
                mw.op_count  = 4u;
                mw.ops[0] = mop_vreg_def(rlo); mw.ops[1] = mop_vreg_def(rhi);
                mw.ops[2] = mop_vreg_use(lhs); mw.ops[3] = mop_vreg_use(rhs);
                emit(c, mw);
            } else {
                MVReg prod = new_gp(c);
                MInst ml = minst_make(MI_T2_MUL, 4u, loc);
                ml.op_count = 3u; ml.ops[0] = mop_vreg_def(prod); ml.ops[1] = mop_vreg_use(lhs); ml.ops[2] = mop_vreg_use(rhs);
                emit(c, ml);
                emit_copy(c, rlo, prod, 4u, loc);
                MInst sh = minst_make(is_s ? MI_T2_ASRI : MI_T2_LSRI, 4u, loc);
                sh.op_count = 3u; sh.ops[0] = mop_vreg_def(rhi); sh.ops[1] = mop_vreg_use(prod); sh.ops[2] = mop_imm((int64_t)(w * 8u));
                emit(c, sh);
            }
            break;
        }

        case PIR_OP_DIV_S:
        case PIR_OP_DIV_U:
        case PIR_OP_REM_S:
        case PIR_OP_REM_U: {
            bool is_s   = (inst->op == PIR_OP_DIV_S || inst->op == PIR_OP_REM_S);
            bool is_rem = (inst->op == PIR_OP_REM_S || inst->op == PIR_OP_REM_U);
            MVReg lhs = mat_ext(c, &inst->operands[0], w, is_s, loc);
            MVReg rhs = mat_ext(c, &inst->operands[1], w, is_s, loc);

            /* Always trap on division by zero. */
            MVReg zr = new_gp(c); emit_li(c, zr, 0u, loc);
            emit_trap_if_cmp(c, MCOND_EQ, rhs, zr, loc);

            /* Signed MIN / -1 check (trap or wrap). */
            if (is_s) {
                uint32_t smin_v = (w == 1u) ? 0xFFFFFF80u : (w == 2u) ? 0xFFFF8000u : 0x80000000u;
                MVReg vmin = new_gp(c); emit_li(c, vmin, smin_v, loc);
                MVReg vm1  = new_gp(c); emit_li(c, vm1, 0xFFFFFFFFu, loc);
                MVReg c1 = new_gp(c);
                MInst m1 = minst_make(MI_T2_CMP_SET, 4u, loc);
                m1.op_count = 4u; m1.ops[0] = mop_vreg_def(c1); m1.ops[1] = mop_vreg_use(lhs); m1.ops[2] = mop_vreg_use(vmin); m1.ops[3] = mop_cond(MCOND_EQ);
                emit(c, m1);
                MVReg c2 = new_gp(c);
                MInst m2 = minst_make(MI_T2_CMP_SET, 4u, loc);
                m2.op_count = 4u; m2.ops[0] = mop_vreg_def(c2); m2.ops[1] = mop_vreg_use(rhs); m2.ops[2] = mop_vreg_use(vm1); m2.ops[3] = mop_cond(MCOND_EQ);
                emit(c, m2);
                MVReg both = new_gp(c);
                MInst ba = minst_make(MI_T2_AND, 4u, loc);
                ba.op_count = 3u; ba.ops[0] = mop_vreg_def(both); ba.ops[1] = mop_vreg_use(c1); ba.ops[2] = mop_vreg_use(c2);
                emit(c, ba);
                if ((inst->flags & PIR_FLAG_TRAP) != 0u || (inst->flags & PIR_FLAG_TRAP_S) != 0u) {
                    emit_trap_if_nz(c, both, loc);
                } else {
                    /* Safe divisor = both ? 1 : rhs so divs.l never traps in wrap mode;
                     * and fix result (MIN/-1 -> MIN for div, 0 for rem). */
                    MVReg one = new_gp(c); emit_li(c, one, 1u, loc);
                    MVReg safe_r = new_gp(c);
                    MInst sr = minst_make(MI_T2_SELECT, 4u, loc);
                    sr.op_count = 4u; sr.ops[0] = mop_vreg_def(safe_r); sr.ops[1] = mop_vreg_use(both); sr.ops[2] = mop_vreg_use(one); sr.ops[3] = mop_vreg_use(rhs);
                    emit(c, sr);
                    rhs = safe_r;
                }
            }

            MVReg q = is_rem ? new_gp(c) : dst;
            MInst dv = minst_make(MI_T2_DIV, 4u, loc);
            dv.is_signed = is_s;
            dv.op_count  = 3u;
            dv.ops[0] = mop_vreg_def(q); dv.ops[1] = mop_vreg_use(lhs); dv.ops[2] = mop_vreg_use(rhs);
            emit(c, dv);
            if (is_rem) {
                MVReg p = new_gp(c);
                MInst ml = minst_make(MI_T2_MUL, 4u, loc);
                ml.op_count = 3u; ml.ops[0] = mop_vreg_def(p); ml.ops[1] = mop_vreg_use(q); ml.ops[2] = mop_vreg_use(rhs);
                emit(c, ml);
                MInst sb = minst_make(MI_T2_SUB, 4u, loc);
                sb.op_count = 3u; sb.ops[0] = mop_vreg_def(dst); sb.ops[1] = mop_vreg_use(lhs); sb.ops[2] = mop_vreg_use(p);
                emit(c, sb);
            }
            break;
        }

        case PIR_OP_AND:
        case PIR_OP_OR:
        case PIR_OP_XOR: {
            MOpcode mop = (inst->op == PIR_OP_AND) ? MI_T2_AND
                        : (inst->op == PIR_OP_OR)  ? MI_T2_OR : MI_T2_XOR;
            MVReg lhs = mat_op(c, &inst->operands[0], loc);
            MVReg rhs = mat_op(c, &inst->operands[1], loc);
            MInst op = minst_make(mop, 4u, loc);
            op.op_count = 3u;
            op.ops[0] = mop_vreg_def(dst); op.ops[1] = mop_vreg_use(lhs); op.ops[2] = mop_vreg_use(rhs);
            emit(c, op);
            break;
        }

        case PIR_OP_SHL:
        case PIR_OP_SHR:
        case PIR_OP_SAR: {
            bool is_shl = (inst->op == PIR_OP_SHL);
            bool is_sar = (inst->op == PIR_OP_SAR);
            uint32_t bits = (uint32_t)w * 8u;
            MVReg lhs = is_shl ? mat_op(c, &inst->operands[0], loc)
                               : mat_ext(c, &inst->operands[0], w, is_sar, loc);
            if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                uint32_t sh = eval_imm_u32(&inst->operands[1]);
                if ((inst->flags & PIR_FLAG_TRAP) != 0u && sh >= bits) {
                    emit(c, minst_make(MI_T2_TRAP, 4u, loc));
                    emit_li(c, dst, 0u, loc);
                } else {
                    sh &= (bits - 1u);
                    if (sh == 0u) {
                        emit_copy(c, dst, lhs, 4u, loc);
                    } else {
                        MOpcode sop = is_shl ? MI_T2_SHLI : is_sar ? MI_T2_ASRI : MI_T2_LSRI;
                        MInst s = minst_make(sop, 4u, loc);
                        s.op_count = 3u;
                        s.ops[0] = mop_vreg_def(dst); s.ops[1] = mop_vreg_use(lhs); s.ops[2] = mop_imm((int64_t)sh);
                        emit(c, s);
                    }
                }
            } else {
                MVReg rhs = mat_ext(c, &inst->operands[1], w, false, loc);
                if ((inst->flags & PIR_FLAG_TRAP) != 0u) {
                    MVReg lim = new_gp(c); emit_li(c, lim, bits, loc);
                    emit_trap_if_cmp(c, MCOND_CS, rhs, lim, loc);
                }
                MVReg cnt = new_gp(c);
                MInst an = minst_make(MI_T2_ANDI, 4u, loc);
                an.op_count = 3u;
                an.ops[0] = mop_vreg_def(cnt); an.ops[1] = mop_vreg_use(rhs); an.ops[2] = mop_imm((int64_t)(bits - 1u));
                emit(c, an);
                MOpcode sop = is_shl ? MI_T2_SHL : is_sar ? MI_T2_ASR : MI_T2_LSR;
                MInst s = minst_make(sop, 4u, loc);
                s.op_count = 3u;
                s.ops[0] = mop_vreg_def(dst); s.ops[1] = mop_vreg_use(lhs); s.ops[2] = mop_vreg_use(cnt);
                emit(c, s);
            }
            break;
        }

        case PIR_OP_CMP_EQ:   case PIR_OP_CMP_NE:
        case PIR_OP_CMP_LT_S: case PIR_OP_CMP_LE_S: case PIR_OP_CMP_GT_S: case PIR_OP_CMP_GE_S:
        case PIR_OP_CMP_LT_U: case PIR_OP_CMP_LE_U: case PIR_OP_CMP_GT_U: case PIR_OP_CMP_GE_U: {
            bool is_s = (inst->op == PIR_OP_CMP_LT_S || inst->op == PIR_OP_CMP_LE_S ||
                         inst->op == PIR_OP_CMP_GT_S || inst->op == PIR_OP_CMP_GE_S);
            uint8_t cw = m68k_val_width(inst->operands[0].type);
            MVReg lhs = mat_ext(c, &inst->operands[0], cw, is_s, loc);
            MVReg rhs = mat_ext(c, &inst->operands[1], cw, is_s, loc);
            MCond cc = MCOND_EQ;
            if      (inst->op == PIR_OP_CMP_EQ)   cc = MCOND_EQ;
            else if (inst->op == PIR_OP_CMP_NE)   cc = MCOND_NE;
            else if (inst->op == PIR_OP_CMP_LT_S) cc = MCOND_LT;
            else if (inst->op == PIR_OP_CMP_LE_S) cc = MCOND_LE;
            else if (inst->op == PIR_OP_CMP_GT_S) cc = MCOND_GT;
            else if (inst->op == PIR_OP_CMP_GE_S) cc = MCOND_GE;
            else if (inst->op == PIR_OP_CMP_LT_U) cc = MCOND_CC;
            else if (inst->op == PIR_OP_CMP_LE_U) cc = MCOND_LS;
            else if (inst->op == PIR_OP_CMP_GT_U) cc = MCOND_HI;
            else if (inst->op == PIR_OP_CMP_GE_U) cc = MCOND_CS;
            MInst cm = minst_make(MI_T2_CMP_SET, 4u, loc);
            cm.op_count = 4u;
            cm.ops[0] = mop_vreg_def(dst); cm.ops[1] = mop_vreg_use(lhs); cm.ops[2] = mop_vreg_use(rhs); cm.ops[3] = mop_cond(cc);
            emit(c, cm);
            break;
        }

        case PIR_OP_FADD:
        case PIR_OP_FSUB:
        case PIR_OP_FMUL:
        case PIR_OP_FDIV: {
            MOpcode fop = (inst->op == PIR_OP_FADD) ? MI_T2_FADD
                        : (inst->op == PIR_OP_FSUB) ? MI_T2_FSUB
                        : (inst->op == PIR_OP_FMUL) ? MI_T2_FMUL : MI_T2_FDIV;
            MVReg a = mat_op(c, &inst->operands[0], loc);
            MVReg b = mat_op(c, &inst->operands[1], loc);
            MInst f = minst_make(fop, w, loc);
            f.op_count = 3u;
            f.ops[0] = mop_vreg_def(dst); f.ops[1] = mop_vreg_use(a); f.ops[2] = mop_vreg_use(b);
            emit(c, f);
            break;
        }

        case PIR_OP_FNEG: {
            MVReg a = mat_op(c, &inst->operands[0], loc);
            MInst f = minst_make(MI_T2_FNEG, w, loc);
            f.op_count = 2u;
            f.ops[0] = mop_vreg_def(dst); f.ops[1] = mop_vreg_use(a);
            emit(c, f);
            break;
        }

        case PIR_OP_FCMP_OEQ: case PIR_OP_FCMP_ONE:
        case PIR_OP_FCMP_OLT: case PIR_OP_FCMP_OLE:
        case PIR_OP_FCMP_OGT: case PIR_OP_FCMP_OGE:
        case PIR_OP_FCMP_UEQ: case PIR_OP_FCMP_UNE:
        case PIR_OP_FCMP_ULT: case PIR_OP_FCMP_ULE:
        case PIR_OP_FCMP_UGT: case PIR_OP_FCMP_UGE: {
            uint8_t fw = m68k_val_width(inst->operands[0].type);
            MVReg a = mat_op(c, &inst->operands[0], loc);
            MVReg b = mat_op(c, &inst->operands[1], loc);
            /* Encode exact PIR fcmp predicate in aux_id (0..11) for native M68k fb<pred>! */
            uint32_t pred = (uint32_t)(inst->op - PIR_OP_FCMP_OEQ);
            MInst fc = minst_make(MI_T2_FCMP_SET, fw, loc);
            fc.aux_id   = pred;
            fc.op_count = 3u;
            fc.ops[0] = mop_vreg_def(dst); fc.ops[1] = mop_vreg_use(a); fc.ops[2] = mop_vreg_use(b);
            emit(c, fc);
            break;
        }

        case PIR_OP_TRUNC: {
            MVReg src = mat_op(c, &inst->operands[0], loc);
            emit_ext(c, dst, src, w, false, loc);
            break;
        }

        case PIR_OP_ZEXT:
        case PIR_OP_SEXT: {
            uint8_t sw = m68k_val_width(inst->operands[0].type);
            MVReg src = mat_op(c, &inst->operands[0], loc);
            emit_ext(c, dst, src, sw, inst->op == PIR_OP_SEXT, loc);
            break;
        }

        case PIR_OP_FPEXT:
        case PIR_OP_FPTRUNC: {
            MVReg src = mat_op(c, &inst->operands[0], loc);
            MInst cv = minst_make(MI_T2_FCVT_F2F, w, loc);
            cv.op_count = 2u; cv.ops[0] = mop_vreg_def(dst); cv.ops[1] = mop_vreg_use(src);
            emit(c, cv);
            break;
        }

        case PIR_OP_SITOFP:
        case PIR_OP_UITOFP: {
            bool is_s = (inst->op == PIR_OP_SITOFP);
            uint8_t sw = m68k_val_width(inst->operands[0].type);
            MVReg src = mat_ext(c, &inst->operands[0], sw, is_s, loc);
            MInst cv = minst_make(MI_T2_FCVT_I2F, w, loc);
            cv.is_signed = is_s;
            cv.op_count  = 2u; cv.ops[0] = mop_vreg_def(dst); cv.ops[1] = mop_vreg_use(src);
            emit(c, cv);
            break;
        }

        case PIR_OP_FPTOSI:
        case PIR_OP_FPTOUI: {
            bool is_s   = (inst->op == PIR_OP_FPTOSI);
            bool is_sat = (inst->flags & PIR_FLAG_SAT) != 0u;
            bool is_trp = (inst->flags & PIR_FLAG_TRAP) != 0u;
            uint8_t fw  = m68k_val_width(inst->operands[0].type);
            MVReg src   = mat_op(c, &inst->operands[0], loc);
            MInst cv    = minst_make(MI_T2_FCVT_F2I, fw, loc);
            cv.is_signed = is_s;
            cv.aux_width = w; /* target integer width 1/2/4 */
            cv.aux_id    = is_trp ? 2u : is_sat ? 1u : 0u;
            cv.op_count  = 2u; cv.ops[0] = mop_vreg_def(dst); cv.ops[1] = mop_vreg_use(src);
            emit(c, cv);
            break;
        }

        case PIR_OP_PTRTOINT:
        case PIR_OP_INTTOPTR: {
            MVReg src = mat_op(c, &inst->operands[0], loc);
            emit_copy(c, dst, src, 4u, loc);
            break;
        }

        case PIR_OP_BITCAST: {
            MVReg src = mat_op(c, &inst->operands[0], loc);
            bool dst_fp = m68k_is_fp_type(inst->ty);
            bool src_fp = m68k_is_fp_type(inst->operands[0].type);
            if (!dst_fp && !src_fp) {
                emit_copy(c, dst, src, 4u, loc);
            } else if (dst_fp && src_fp) {
                emit_copy(c, dst, src, w, loc);
            } else if (dst_fp && !src_fp) {
                MInst mv = minst_make(MI_T2_VMOV_G2S, 4u, loc);
                mv.op_count = 2u; mv.ops[0] = mop_vreg_def(dst); mv.ops[1] = mop_vreg_use(src);
                emit(c, mv);
            } else {
                MInst mv = minst_make(MI_T2_VMOV_S2G, 4u, loc);
                mv.op_count = 2u; mv.ops[0] = mop_vreg_def(dst); mv.ops[1] = mop_vreg_use(src);
                emit(c, mv);
            }
            break;
        }

        case PIR_OP_SELECT: {
            uint8_t cw = m68k_val_width(inst->operands[0].type);
            MVReg cond = mat_ext(c, &inst->operands[0], cw, false, loc);
            MVReg tv   = mat_op(c, &inst->operands[1], loc);
            MVReg fv   = mat_op(c, &inst->operands[2], loc);
            MInst sl   = minst_make(m68k_is_fp_type(inst->ty) ? MI_T2_FSELECT : MI_T2_SELECT, w, loc);
            sl.op_count = 4u;
            sl.ops[0] = mop_vreg_def(dst);
            sl.ops[1] = mop_vreg_use(cond);
            sl.ops[2] = mop_vreg_use(tv);
            sl.ops[3] = mop_vreg_use(fv);
            emit(c, sl);
            break;
        }

        case PIR_OP_FENCE: {
            emit(c, minst_make(MI_T2_DMB, 4u, loc));
            break;
        }

        case PIR_OP_ATOMIC_LOAD: {
            MVReg ptr = mat_op(c, &inst->operands[0], loc);
            MInst ld = minst_make(MI_T2_ATOMIC_LD, w, loc);
            ld.op_count = 2u; ld.ops[0] = mop_vreg_def(dst); ld.ops[1] = mop_vreg_use(ptr);
            emit(c, ld);
            break;
        }

        case PIR_OP_ATOMIC_STORE: {
            MVReg val = mat_op(c, &inst->operands[0], loc);
            MVReg ptr = mat_op(c, &inst->operands[1], loc);
            uint8_t sw = m68k_val_width(inst->operands[0].type);
            MInst st = minst_make(MI_T2_ATOMIC_ST, sw, loc);
            st.op_count = 2u; st.ops[0] = mop_vreg_use(val); st.ops[1] = mop_vreg_use(ptr);
            emit(c, st);
            break;
        }

        case PIR_OP_ATOMIC_RMW: {
            MVReg ptr = mat_op(c, &inst->operands[0], loc);
            MVReg val = mat_op(c, &inst->operands[1], loc);
            MInst rmw = minst_make(MI_T2_ATOMIC_RMW, w, loc);
            rmw.aux_id   = (uint32_t)inst->rmw_op;
            rmw.op_count = 3u;
            rmw.ops[0] = mop_vreg_def(dst); rmw.ops[1] = mop_vreg_use(ptr); rmw.ops[2] = mop_vreg_use(val);
            emit(c, rmw);
            break;
        }

        case PIR_OP_ATOMIC_CMPXCHG: {
            MVReg ptr = mat_op(c, &inst->operands[0], loc);
            MVReg exp = mat_op(c, &inst->operands[1], loc);
            MVReg des = mat_op(c, &inst->operands[2], loc);
            MVReg r_old = c->val_vreg[inst->results[0]];
            MVReg r_ok  = c->val_vreg[inst->results[1]];
            MInst cas = minst_make(MI_T2_ATOMIC_CAS, w, loc);
            cas.op_count = 5u;
            cas.ops[0] = mop_vreg_def(r_old);
            cas.ops[1] = mop_vreg_def(r_ok);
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

        case PIR_OP_VA_START: {
            MVReg ap = mat_op(c, &inst->operands[0], loc);
            MInst vs = minst_make(MI_VA_START, 4u, loc);
            vs.op_count = 1u; vs.ops[0] = mop_vreg_use(ap);
            emit(c, vs);
            break;
        }

        case PIR_OP_VA_END:
            break;

        case PIR_OP_VA_COPY: {
            MVReg d_ap = mat_op(c, &inst->operands[0], loc);
            MVReg s_ap = mat_op(c, &inst->operands[1], loc);
            MVReg cur  = new_gp(c);
            MInst ld = minst_make(MI_T2_LD, 4u, loc);
            ld.op_count = 3u; ld.ops[0] = mop_vreg_def(cur); ld.ops[1] = mop_vreg_use(s_ap); ld.ops[2] = mop_imm(0);
            emit(c, ld);
            MInst st = minst_make(MI_T2_ST, 4u, loc);
            st.op_count = 3u; st.ops[0] = mop_vreg_use(cur); st.ops[1] = mop_vreg_use(d_ap); st.ops[2] = mop_imm(0);
            emit(c, st);
            break;
        }

        case PIR_OP_VA_ARG: {
            MVReg ap  = mat_op(c, &inst->operands[0], loc);
            MVReg cur = new_gp(c);
            MInst ld = minst_make(MI_T2_LD, 4u, loc);
            ld.op_count = 3u; ld.ops[0] = mop_vreg_def(cur); ld.ops[1] = mop_vreg_use(ap); ld.ops[2] = mop_imm(0);
            emit(c, ld);

            int64_t step = (m68k_is_fp_type(inst->ty) && w == 8u) ? 8 : 4;
            MVReg nxt = new_gp(c);
            MInst ad = minst_make(MI_T2_ADDI, 4u, loc);
            ad.op_count = 3u; ad.ops[0] = mop_vreg_def(nxt); ad.ops[1] = mop_vreg_use(cur); ad.ops[2] = mop_imm(step);
            emit(c, ad);
            MInst st = minst_make(MI_T2_ST, 4u, loc);
            st.op_count = 3u; st.ops[0] = mop_vreg_use(nxt); st.ops[1] = mop_vreg_use(ap); st.ops[2] = mop_imm(0);
            emit(c, st);

            if (m68k_is_fp_type(inst->ty)) {
                MInst lv = minst_make(MI_T2_VLD, w, loc);
                lv.op_count = 3u; lv.ops[0] = mop_vreg_def(dst); lv.ops[1] = mop_vreg_use(cur); lv.ops[2] = mop_imm(0);
                emit(c, lv);
            } else {
                /* Big-endian 4-byte stack slot: i8/i16/i32/ptr all reside in low bits of 32-bit word. */
                MInst lv = minst_make(MI_T2_LD, 4u, loc);
                lv.op_count = 3u; lv.ops[0] = mop_vreg_def(dst); lv.ops[1] = mop_vreg_use(cur); lv.ops[2] = mop_imm(0);
                emit(c, lv);
            }
            break;
        }

        case PIR_OP_JMP: {
            emit_branch_pcopy(c, &inst->targets[0], loc);
            uint32_t dst_mb = c->blk_map[inst->targets[0].target];
            MInst j = minst_make(MI_T2_B, 4u, loc);
            j.op_count = 1u; j.ops[0] = mop_block(dst_mb);
            emit(c, j);
            mfunc_add_edge(c->mf, c->cur_mblk, dst_mb);
            break;
        }

        case PIR_OP_BR: {
            uint8_t cw = m68k_val_width(inst->operands[0].type);
            MVReg cond = mat_ext(c, &inst->operands[0], cw, false, loc);
            uint32_t t_mb = resolve_edge_target(c, &inst->targets[0], loc);
            uint32_t f_mb = resolve_edge_target(c, &inst->targets[1], loc);

            MInst bn = minst_make(MI_T2_BR_NZ, 4u, loc);
            bn.op_count = 2u; bn.ops[0] = mop_vreg_use(cond); bn.ops[1] = mop_block(t_mb);
            emit(c, bn);

            MInst jf = minst_make(MI_T2_B, 4u, loc);
            jf.op_count = 1u; jf.ops[0] = mop_block(f_mb);
            emit(c, jf);

            mfunc_add_edge(c->mf, c->cur_mblk, t_mb);
            mfunc_add_edge(c->mf, c->cur_mblk, f_mb);
            break;
        }

        case PIR_OP_SWITCH: {
            uint8_t cw = m68k_val_width(inst->operands[0].type);
            MVReg val = mat_ext(c, &inst->operands[0], cw, false, loc);
            uint32_t def_mb = resolve_edge_target(c, &inst->targets[0], loc);
            uint32_t nc = inst->switch_case_count;

            /* Dense jump table heuristic when >= 4 cases and span <= 2*nc + 16 */
            bool use_tbl = false;
            int64_t lo_k = 0, hi_k = 0;
            if (nc >= 4u) {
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
                    emit_copy(c, idx, val, 4u, loc);
                } else {
                    MInst ad = minst_make(MI_T2_ADDI, 4u, loc);
                    ad.op_count = 3u; ad.ops[0] = mop_vreg_def(idx); ad.ops[1] = mop_vreg_use(val); ad.ops[2] = mop_imm(-lo_k);
                    emit(c, ad);
                }
                MVReg lim = new_gp(c); emit_li(c, lim, nent, loc);
                MInst br = minst_make(MI_T2_BC, 4u, loc);
                br.op_count = 4u;
                br.ops[0] = mop_vreg_use(idx); br.ops[1] = mop_vreg_use(lim);
                br.ops[2] = mop_cond(MCOND_CS); br.ops[3] = mop_block(def_mb);
                emit(c, br);

                MInst sw = minst_make(MI_T2_SWITCH_TBL, 4u, loc);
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
                    uint32_t kv = (uint32_t)(rk & 0xFFFFFFFFu);
                    if (cw == 1u) kv &= 0xFFu;
                    else if (cw == 2u) kv &= 0xFFFFu;
                    MVReg kv_r = new_gp(c); emit_li(c, kv_r, kv, loc);
                    MInst br = minst_make(MI_T2_BC, 4u, loc);
                    br.op_count = 4u;
                    br.ops[0] = mop_vreg_use(val); br.ops[1] = mop_vreg_use(kv_r);
                    br.ops[2] = mop_cond(MCOND_EQ); br.ops[3] = mop_block(tgt_mb);
                    emit(c, br);
                    mfunc_add_edge(c->mf, c->cur_mblk, tgt_mb);
                }
                MInst jd = minst_make(MI_T2_B, 4u, loc);
                jd.op_count = 1u; jd.ops[0] = mop_block(def_mb);
                emit(c, jd);
                mfunc_add_edge(c->mf, c->cur_mblk, def_mb);
            }
            break;
        }

        case PIR_OP_RET: {
            if (c->fn->cabi_ret.kind == PIR_CABI_RET_MULTI_REG && c->multi_ret_vreg != MVREG_NONE) {
                /* Load big-endian i64 return into %d0 (hi at +0) and %d1 (lo at +4). */
                MVReg r0 = new_gp(c);
                MVReg r1 = new_gp(c);
                MInst l0 = minst_make(MI_T2_LD, 4u, loc);
                l0.op_count = 3u; l0.ops[0] = mop_vreg_def(r0); l0.ops[1] = mop_vreg_use(c->multi_ret_vreg); l0.ops[2] = mop_imm(0);
                emit(c, l0);
                MInst l1 = minst_make(MI_T2_LD, 4u, loc);
                l1.op_count = 3u; l1.ops[0] = mop_vreg_def(r1); l1.ops[1] = mop_vreg_use(c->multi_ret_vreg); l1.ops[2] = mop_imm(4);
                emit(c, l1);
                MInst c0 = minst_make(MI_COPY, 4u, loc);
                c0.op_count = 2u; c0.ops[0] = mop_preg_def(M68K_D0); c0.ops[1] = mop_vreg_use(r0);
                emit(c, c0);
                MInst c1 = minst_make(MI_COPY, 4u, loc);
                c1.op_count = 2u; c1.ops[0] = mop_preg_def(M68K_D1); c1.ops[1] = mop_vreg_use(r1);
                emit(c, c1);
            } else if (inst->operand_count > 0u) {
                PirType rty = c->fn->ret_type;
                if (m68k_is_fp_type(rty)) {
                    MVReg v = mat_op(c, &inst->operands[0], loc);
                    uint8_t fw = m68k_val_width(rty);
                    MInst cp = minst_make(MI_COPY, fw, loc);
                    cp.op_count = 2u; cp.ops[0] = mop_preg_def(M68K_FP(0u)); cp.ops[1] = mop_vreg_use(v);
                    emit(c, cp);
                } else {
                    MVReg v = mat_op(c, &inst->operands[0], loc);
                    MInst cp = minst_make(MI_COPY, 4u, loc);
                    cp.op_count = 2u; cp.ops[0] = mop_preg_def(M68K_D0); cp.ops[1] = mop_vreg_use(v);
                    emit(c, cp);
                }
            }
            emit(c, minst_make(MI_T2_RET, 4u, loc));
            break;
        }

        case PIR_OP_UNREACHABLE:
        case PIR_OP_TRAP:
            emit(c, minst_make(MI_T2_TRAP, 4u, loc));
            break;

        /* Legalized / HIR / optional opcodes (never reach LIR on M68k) */
        case PIR_OP_ADD_CARRY: case PIR_OP_SUB_BORROW:
        case PIR_OP_ADD_OVF_S: case PIR_OP_ADD_OVF_U:
        case PIR_OP_SUB_OVF_S: case PIR_OP_SUB_OVF_U:
        case PIR_OP_MUL_OVF_S: case PIR_OP_MUL_OVF_U:
        case PIR_OP_CLZ: case PIR_OP_CTZ: case PIR_OP_POPCNT: case PIR_OP_BSWAP:
        case PIR_OP_SPLAT: case PIR_OP_EXTRACT: case PIR_OP_INSERT: case PIR_OP_SHUFFLE:
        case PIR_OP_ALLOCA:
        case PIR_OP_MEMCPY: case PIR_OP_MEMMOVE: case PIR_OP_MEMSET:
        case PIR_OP_FIELD_PTR: case PIR_OP_ELEM_PTR:
        case PIR_OP_VA_ARG_BUF:
        case PIR_OP_INVOKE: case PIR_OP_INVOKE_INDIRECT: case PIR_OP_RESUME:
            pir_diag_error(c->diag, inst->src_line, 0u,
                           "m68k backend: unexpected non-LIR opcode %u", (unsigned)inst->op);
            c->ok = false;
            break;
    }
}

/* =========================================================================
 * Public Entry Point: Function Instruction Selection
 * ========================================================================= */

bool pir_m68k_isel_func(const PirModule *mod, const PirFunction *fn, uint32_t fn_index,
                        const PirTargetSpec *target, MFunc *mf, PirDiag *diag) {
    mfunc_init(mf, fn, fn_index, target);
    M68kISelCtx c;
    memset(&c, 0, sizeof(c));
    c.mod            = mod;
    c.fn             = fn;
    c.target         = target;
    c.mf             = mf;
    c.diag           = diag;
    c.ok             = true;
    c.multi_ret_vreg = MVREG_NONE;

    uint32_t nv = fn->values.len;
    uint32_t nb = fn->blocks.len;
    c.val_vreg    = (MVReg *)malloc(((size_t)nv + 1u) * sizeof(MVReg));
    c.alloca_slot = (uint32_t *)malloc(((size_t)nv + 1u) * sizeof(uint32_t));
    c.blk_map     = (uint32_t *)malloc(((size_t)nb + 1u) * sizeof(uint32_t));
    if (!c.val_vreg || !c.alloca_slot || !c.blk_map) abort();

    for (uint32_t v = 0u; v < nv; ++v) {
        c.val_vreg[v]    = MVREG_NONE;
        c.alloca_slot[v] = UINT32_MAX;
    }

    /* 1. Compute RPO block ordering and create MIR blocks. */
    PirCfg cfg;
    pir_cfg_build(&cfg, fn);
    for (uint32_t r = 0u; r < cfg.rpo_len; ++r) {
        uint32_t pb = cfg.rpo[r];
        c.blk_map[pb] = mfunc_new_block(mf, fn->blocks.data[pb].label);
    }
    for (uint32_t b = 0u; b < nb; ++b) {
        if (!cfg.reachable[b]) {
            c.blk_map[b] = mfunc_new_block(mf, fn->blocks.data[b].label);
        }
    }

    /* 2. Allocate vregs for all SSA values and stack slots for static allocas. */
    for (uint32_t v = 0u; v < nv; ++v) {
        PirType ty = fn->values.data[v].type;
        if (ty.kind == PIR_TYPE_SCALAR && ty.u.scalar == PIR_SCALAR_VOID) continue;
        if (m68k_is_fp_type(ty)) {
            c.val_vreg[v] = new_fp(&c, m68k_val_width(ty));
        } else {
            c.val_vreg[v] = new_gp(&c);
        }
    }
    for (uint32_t b = 0u; b < nb; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            if (ins->op == PIR_OP_ALLOCA_PTR && ins->results[0] != PIR_INVALID_ID) {
                uint64_t sz = ins->imm_u64 > 0u ? ins->imm_u64 : 1u;
                uint32_t al = ins->align > 0u ? ins->align : 4u;
                c.alloca_slot[ins->results[0]] = mfunc_add_slot(mf, sz, al, false);
            }
        }
    }

    /* 3. Lower incoming arguments in entry block (all args on 4-byte aligned stack). */
    c.cur_mblk = c.blk_map[0];
    bool is_multi_ret = (fn->cabi_ret.kind == PIR_CABI_RET_MULTI_REG);
    uint32_t first_p = is_multi_ret ? 1u : 0u;

    if (is_multi_ret && fn->param_count >= 1u) {
        /* Multi-reg return: param 0 is a local 8-byte buffer in our frame! */
        uint32_t slot = mfunc_add_slot(mf, 8u, 4u, false);
        MVReg bv = c.val_vreg[fn->params[0].val_id];
        MInst fa = minst_make(MI_FRAME_ADDR, 4u, 0u);
        fa.op_count = 3u; fa.ops[0] = mop_vreg_def(bv); fa.ops[1] = mop_slot(slot); fa.ops[2] = mop_imm(0);
        emit(&c, fa);
        c.multi_ret_vreg = bv;
    }

    uint32_t nparams = (fn->param_count > first_p) ? (fn->param_count - first_p) : 0u;
    uint8_t  *pw   = nparams ? (uint8_t *)calloc(nparams, sizeof(uint8_t)) : NULL;
    bool     *pfp  = nparams ? (bool *)calloc(nparams, sizeof(bool)) : NULL;
    uint64_t *pbv  = nparams ? (uint64_t *)calloc(nparams, sizeof(uint64_t)) : NULL;
    int64_t  *poff = nparams ? (int64_t *)calloc(nparams, sizeof(int64_t)) : NULL;
    if (nparams && (!pw || !pfp || !pbv || !poff)) abort();

    for (uint32_t i = 0u; i < nparams; ++i) {
        const PirParamDecl *pd = &fn->params[first_p + i];
        pw[i]  = m68k_val_width(pd->type);
        pfp[i] = m68k_is_fp_type(pd->type);
        pbv[i] = pd->abi_byval_size;
    }
    uint64_t fixed_stk = m68k_plan_stack_args(nparams, nparams, false, pw, pfp, pbv, NULL, poff, NULL);
    mf->is_variadic          = fn->is_variadic;
    mf->va_fixed_gp          = 0u;
    mf->va_fixed_stack_bytes = (uint32_t)fixed_stk;

    for (uint32_t i = 0u; i < nparams; ++i) {
        const PirParamDecl *pd = &fn->params[first_p + i];
        MVReg pv = c.val_vreg[pd->val_id];
        if (pbv[i] > 0u) {
            /* Inline byval parameter: take address of caller's stack slot at inarg_base + poff[i]. */
            MInst ia = minst_make(MI_T2_ADDI, 4u, 0u);
            ia.op_count = 3u;
            ia.ops[0] = mop_vreg_def(pv);
            ia.ops[1] = mop_preg_use(M68K_FP_REG);
            ia.ops[2] = mop_imm(8 + poff[i]);
            emit(&c, ia);
        } else {
            uint8_t lw = pfp[i] ? pw[i] : 4u;
            MInst ld = minst_make(MI_LOAD_INARG, lw, 0u);
            ld.op_count = 2u;
            ld.ops[0] = mop_vreg_def(pv);
            ld.ops[1] = mop_imm(poff[i]);
            emit(&c, ld);
        }
    }

    free(pw);
    free(pfp);
    free(pbv);
    free(poff);

    /* 4. Emit MIR instructions for all reachable blocks in RPO order. */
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

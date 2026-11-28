/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

/*
 * x86 32-bit (i386 / SysV cdecl + SSE2 scalar FP + x87 st(0) FP returns)
 * Instruction Selection (LIR -> MIR).
 *
 * Key invariants for 6-GP-register i386 (allocatable: eax/ecx/edx/ebx; scratch: esi/edi):
 *   1. Every emitted MIR instruction has at most 2 GP vreg operands so regalloc never
 *      needs more than 2 GP scratch registers (I386_SCRATCH_GP0=esi, GP1=edi).
 *   2. Every GP vreg is 32-bit; all narrow ALU/CMP/EXT ops operate at width=4 so
 *      scratch regs esi/edi (which lack 8-bit subregisters) are always valid.
 *   3. SETCC pins its destination to eax (al); ATOMIC_RMW/CAS pin all operands to
 *      {eax, ecx, edx, ebx} (all of which have 8-bit subregisters).
 *   4. Floating-point values live in xmm0..xmm4 (scratch xmm5..xmm7); C ABI f32/f64
 *      returns bridge via x87 st(0) encoded on MI_X64_RET / MI_X64_CALL(_IND).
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

    /* Hidden multi-reg return buffer vreg (for i64 returns in eax:edx). */
    MVReg     multi_ret_vreg;
    /* Hidden sret pointer vreg (for SysV i386 retbuf(@Struct) -> eax + ret $4). */
    MVReg     sret_ptr_vreg;
} I386ISelCtx;

static bool i386_is_fp_type(PirType ty) {
    return ty.kind == PIR_TYPE_SCALAR &&
           (ty.u.scalar == PIR_SCALAR_F32 || ty.u.scalar == PIR_SCALAR_F64);
}

static uint8_t i386_val_width(PirType ty) {
    if (ty.kind == PIR_TYPE_SCALAR) {
        switch (ty.u.scalar) {
            case PIR_SCALAR_I8:  return 1u;
            case PIR_SCALAR_I16: return 2u;
            case PIR_SCALAR_I32: case PIR_SCALAR_F32: case PIR_SCALAR_PTR:
            case PIR_SCALAR_VALIST: case PIR_SCALAR_VOID:
                return 4u;
            case PIR_SCALAR_I64: case PIR_SCALAR_F64:
                return 8u;
            case PIR_SCALAR_I128:
                return 16u;
        }
    }
    return 4u;
}

static void emit(I386ISelCtx *c, MInst ins) {
    mblock_push(&c->mf->blocks.data[c->cur_mblk], ins);
}

static MVReg new_gp(I386ISelCtx *c) {
    return mfunc_new_vreg(c->mf, MREG_CLASS_GP, 4u);
}

static MVReg new_fp(I386ISelCtx *c, uint8_t bytes) {
    return mfunc_new_vreg(c->mf, MREG_CLASS_FP, bytes);
}

static uint32_t eval_imm_u32(const PirOperand *op) {
    uint64_t v = op->u.imm_int.is_negative ? (UINT64_C(0) - op->u.imm_int.lo) : op->u.imm_int.lo;
    return (uint32_t)(v & 0xFFFFFFFFu);
}

static void emit_mov_ri(I386ISelCtx *c, MVReg dst, uint32_t val, uint32_t loc) {
    MInst m = minst_make(MI_X64_MOV_RI, 4u, loc);
    m.op_count = 2u;
    m.ops[0]   = mop_vreg_def(dst);
    m.ops[1]   = mop_imm((int64_t)val);
    emit(c, m);
}

static void emit_copy(I386ISelCtx *c, MVReg dst, MVReg src, uint8_t w, uint32_t loc) {
    MInst cp = minst_make(MI_COPY, w, loc);
    cp.op_count = 2u;
    cp.ops[0]   = mop_vreg_def(dst);
    cp.ops[1]   = mop_vreg_use(src);
    emit(c, cp);
}

static void emit_fp_imm(I386ISelCtx *c, MVReg dst, uint64_t bits, uint8_t w, uint32_t loc) {
    MInst lf = minst_make(MI_RV32_LOAD_IMM_F64, w, loc);
    lf.op_count = 2u;
    lf.ops[0]   = mop_vreg_def(dst);
    lf.ops[1]   = mop_imm((int64_t)bits);
    emit(c, lf);
}

static void emit_ext32(I386ISelCtx *c, MVReg dst, MVReg src, uint8_t from_w, bool is_signed, uint32_t loc) {
    if (from_w >= 4u) {
        emit_copy(c, dst, src, 4u, loc);
        return;
    }
    emit_copy(c, dst, src, 4u, loc);
    if (!is_signed) {
        MInst an = minst_make(MI_X64_AND_RI, 4u, loc);
        an.op_count = 2u;
        an.ops[0] = mop_vreg_defuse(dst);
        an.ops[1] = mop_imm(from_w == 1u ? 0xFF : 0xFFFF);
        emit(c, an);
    } else {
        int64_t sh = (from_w == 1u) ? 24 : 16;
        MInst s1 = minst_make(MI_X64_SHL_RI, 4u, loc);
        s1.op_count = 2u; s1.ops[0] = mop_vreg_defuse(dst); s1.ops[1] = mop_imm(sh);
        emit(c, s1);
        MInst s2 = minst_make(MI_X64_SAR_RI, 4u, loc);
        s2.op_count = 2u; s2.ops[0] = mop_vreg_defuse(dst); s2.ops[1] = mop_imm(sh);
        emit(c, s2);
    }
}

static void lookup_symbol_meta(const PirModule *mod, const char *name,
                               bool *out_is_tls, bool *out_is_local, bool *out_is_func) {
    *out_is_tls   = false;
    *out_is_local = false;
    *out_is_func  = false;
    for (uint32_t i = 0u; i < mod->globals.len; ++i) {
        const PirGlobal *g = &mod->globals.data[i];
        if (strcmp(g->name, name) == 0) {
            *out_is_tls   = (g->seg == PIR_GSEG_TLS);
            *out_is_local = (g->linkage == PIR_LINK_INTERNAL);
            return;
        }
    }
    for (uint32_t i = 0u; i < mod->funcs.len; ++i) {
        const PirFunction *f = &mod->funcs.data[i];
        if (strcmp(f->name, name) == 0) {
            *out_is_func  = true;
            *out_is_local = (f->linkage == PIR_LINK_INTERNAL);
            return;
        }
    }
}

static void emit_sym_addr(I386ISelCtx *c, MVReg dst, const char *name, int64_t off, uint32_t loc) {
    bool is_tls = false, is_local = false, is_func = false;
    lookup_symbol_meta(c->mod, name, &is_tls, &is_local, &is_func);
    if (is_tls) {
        MInst tls = minst_make(MI_X64_TLS_ADDR, 4u, loc);
        tls.op_count = 2u;
        tls.ops[0]   = mop_vreg_def(dst);
        tls.ops[1]   = mop_sym(name, 0, is_func, true, false);
        emit(c, tls);
    } else {
        MInst sa = minst_make(MI_X64_SYM_ADDR, 4u, loc);
        sa.op_count = 2u;
        sa.ops[0]   = mop_vreg_def(dst);
        sa.ops[1]   = mop_sym(name, 0, is_func, false, false);
        emit(c, sa);
    }
    if (off != 0) {
        MInst ad = minst_make(MI_X64_ADD_RI, 4u, loc);
        ad.op_count = 2u;
        ad.ops[0]   = mop_vreg_defuse(dst);
        ad.ops[1]   = mop_imm((int64_t)(int32_t)off);
        emit(c, ad);
    }
}

static MVReg mat_op(I386ISelCtx *c, const PirOperand *op, uint32_t loc) {
    switch (op->kind) {
        case PIR_OPER_VAL:
            return c->val_vreg[op->u.val];
        case PIR_OPER_IMM_INT: {
            MVReg r = new_gp(c);
            emit_mov_ri(c, r, eval_imm_u32(op), loc);
            return r;
        }
        case PIR_OPER_IMM_FLOAT: {
            uint8_t w = (op->type.kind == PIR_TYPE_SCALAR && op->type.u.scalar == PIR_SCALAR_F64) ? 8u : 4u;
            MVReg r = new_fp(c, w);
            emit_fp_imm(c, r, op->u.imm_float.bits, w, loc);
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

static MVReg mat_ext(I386ISelCtx *c, const PirOperand *op, uint8_t w, bool is_signed, uint32_t loc) {
    MVReg v = mat_op(c, op, loc);
    if (w >= 4u) return v;
    MVReg e = new_gp(c);
    emit_ext32(c, e, v, w, is_signed, loc);
    return e;
}

/* Emit SETCC into fixed eax (al -> movzbl eax, al) and copy to dst vreg. */
static void emit_setcc_to(I386ISelCtx *c, MVReg dst, MCond cc, uint32_t loc) {
    MInst sc = minst_make(MI_X64_SETCC, 1u, loc);
    sc.op_count = 2u;
    sc.ops[0]   = mop_preg_def(X64_RAX);
    sc.ops[1]   = mop_cond(cc);
    emit(c, sc);

    MInst zx = minst_make(MI_X64_MOVZX, 4u, loc);
    zx.aux_width = 1u;
    zx.op_count = 2u;
    zx.ops[0]   = mop_preg_def(X64_RAX);
    zx.ops[1]   = mop_preg_use(X64_RAX);
    emit(c, zx);

    MInst cp = minst_make(MI_COPY, 4u, loc);
    cp.op_count = 2u;
    cp.ops[0]   = mop_vreg_def(dst);
    cp.ops[1]   = mop_preg_use(X64_RAX);
    emit(c, cp);
}

static void emit_trap_if_cc(I386ISelCtx *c, MCond cc, uint32_t loc) {
    uint32_t trap_mb = mfunc_new_block(c->mf, NULL);
    uint32_t cont_mb = mfunc_new_block(c->mf, NULL);

    MInst jc = minst_make(MI_X64_JCC, 4u, loc);
    jc.op_count = 2u;
    jc.ops[0]   = mop_cond(cc);
    jc.ops[1]   = mop_block(trap_mb);
    emit(c, jc);

    MInst jn = minst_make(MI_X64_JMP, 4u, loc);
    jn.op_count = 1u;
    jn.ops[0]   = mop_block(cont_mb);
    emit(c, jn);

    mfunc_add_edge(c->mf, c->cur_mblk, trap_mb);
    mfunc_add_edge(c->mf, c->cur_mblk, cont_mb);

    c->cur_mblk = trap_mb;
    emit(c, minst_make(MI_X64_UD2, 4u, loc));

    c->cur_mblk = cont_mb;
}

static void emit_select_fp(I386ISelCtx *c, MVReg dst, MVReg cond, MVReg tv, MVReg fv,
                           uint8_t w, uint32_t loc) {
    uint32_t t_mb = mfunc_new_block(c->mf, NULL);
    uint32_t f_mb = mfunc_new_block(c->mf, NULL);
    uint32_t m_mb = mfunc_new_block(c->mf, NULL);

    MInst ts = minst_make(MI_X64_TEST_RR, 4u, loc);
    ts.op_count = 2u; ts.ops[0] = mop_vreg_use(cond); ts.ops[1] = mop_vreg_use(cond);
    emit(c, ts);

    MInst jnz = minst_make(MI_X64_JCC, 4u, loc);
    jnz.op_count = 2u; jnz.ops[0] = mop_cond(MCOND_NE); jnz.ops[1] = mop_block(t_mb);
    emit(c, jnz);

    MInst jf = minst_make(MI_X64_JMP, 4u, loc);
    jf.op_count = 1u; jf.ops[0] = mop_block(f_mb);
    emit(c, jf);

    mfunc_add_edge(c->mf, c->cur_mblk, t_mb);
    mfunc_add_edge(c->mf, c->cur_mblk, f_mb);

    c->cur_mblk = t_mb;
    emit_copy(c, dst, tv, w, loc);
    MInst jt = minst_make(MI_X64_JMP, 4u, loc);
    jt.op_count = 1u; jt.ops[0] = mop_block(m_mb);
    emit(c, jt);
    mfunc_add_edge(c->mf, t_mb, m_mb);

    c->cur_mblk = f_mb;
    emit_copy(c, dst, fv, w, loc);
    MInst je = minst_make(MI_X64_JMP, 4u, loc);
    je.op_count = 1u; je.ops[0] = mop_block(m_mb);
    emit(c, je);
    mfunc_add_edge(c->mf, f_mb, m_mb);

    c->cur_mblk = m_mb;
}

/* =========================================================================
 * Block-Parameter Parallel Copies
 * ========================================================================= */

static void emit_branch_pcopy(I386ISelCtx *c, const PirBranchTarget *bt, uint32_t loc) {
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

        if (aop->kind == PIR_OPER_VAL) {
            MVReg sv = c->val_vreg[aop->u.val];
            if (sv == dvreg) continue;
            ents[cnt].src = sv;
        } else if (aop->kind == PIR_OPER_IMM_INT) {
            ents[cnt].src_is_imm = true;
            ents[cnt].imm_bits   = (uint64_t)eval_imm_u32(aop);
        } else if (aop->kind == PIR_OPER_IMM_FLOAT) {
            ents[cnt].src_is_imm = true;
            ents[cnt].imm_bits   = aop->u.imm_float.bits;
        } else {
            ents[cnt].src = mat_op(c, aop, loc);
        }
        cnt++;
    }

    if (cnt > 0u) {
        uint32_t pcid = mfunc_add_pcopy(c->mf, ents, cnt);
        MInst pc = minst_make(MI_PCOPY, 4u, loc);
        pc.aux_id = pcid;
        emit(c, pc);
    }
    free(ents);
}

/* =========================================================================
 * SysV i386 Stack Argument Layout Planner (All Args on Stack, 4B Aligned)
 * ========================================================================= */

static uint64_t i386_plan_stack_args(uint32_t n, uint32_t fixed_n, bool is_variadic,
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
    return (off + 15u) & ~UINT64_C(15);
}

/* =========================================================================
 * Call Lowering (Direct & Indirect)
 * ========================================================================= */

static void emit_call_inst(I386ISelCtx *c, const PirInst *inst) {
    uint32_t loc = inst->loc_idx;
    bool is_ind  = (inst->op == PIR_OP_CALL_INDIRECT);

    PirCabiRetInfo cabi_ret;
    memset(&cabi_ret, 0, sizeof(cabi_ret));
    uint32_t fixed_n = inst->operand_count - 1u;
    bool is_variadic = false;
    PirType ret_ty   = inst->ty;

    const PirParamDecl *cal_params = NULL;
    uint32_t cal_param_cnt = 0u;
    if (!is_ind && inst->operands[0].u.sym.is_func &&
        inst->operands[0].u.sym.id < c->mod->funcs.len) {
        const PirFunction *cal = &c->mod->funcs.data[inst->operands[0].u.sym.id];
        cabi_ret      = cal->cabi_ret;
        fixed_n       = cal->param_count;
        is_variadic   = cal->is_variadic;
        ret_ty        = cal->ret_type;
        cal_params    = cal->params;
        cal_param_cnt = cal->param_count;
    } else if (is_ind && inst->sig_id < c->mod->sigs.len) {
        const PirSigDef *sig = &c->mod->sigs.data[inst->sig_id];
        cabi_ret      = sig->cabi_ret;
        fixed_n       = sig->param_count;
        is_variadic   = sig->is_variadic;
        ret_ty        = sig->ret_type;
        cal_params    = sig->params;
        cal_param_cnt = sig->param_count;
    }

    bool is_multi_ret = (cabi_ret.kind == PIR_CABI_RET_MULTI_REG);
    bool is_sret_pop4 = (cabi_ret.kind == PIR_CABI_RET_SRET_RAX);
    uint32_t first_arg = is_multi_ret ? 2u : 1u;
    uint32_t nargs = (inst->operand_count > first_arg) ? (inst->operand_count - first_arg) : 0u;
    uint32_t eff_fixed = is_multi_ret ? (fixed_n > 0u ? fixed_n - 1u : 0u) : fixed_n;

    MVReg multi_buf = MVREG_NONE;
    if (is_multi_ret) {
        multi_buf = mat_op(c, &inst->operands[1], loc);
    }

    MVReg ind_target = MVREG_NONE;
    if (is_ind) {
        ind_target = mat_op(c, &inst->operands[0], loc);
    }

    uint8_t  *widths    = nargs ? (uint8_t *)calloc(nargs, sizeof(uint8_t)) : NULL;
    bool     *is_fp     = nargs ? (bool *)calloc(nargs, sizeof(bool)) : NULL;
    uint64_t *byval_sz  = nargs ? (uint64_t *)calloc(nargs, sizeof(uint64_t)) : NULL;
    bool     *no_f32p   = nargs ? (bool *)calloc(nargs, sizeof(bool)) : NULL;
    int64_t  *arg_off   = nargs ? (int64_t *)calloc(nargs, sizeof(int64_t)) : NULL;
    MVReg    *arg_vregs = nargs ? (MVReg *)calloc(nargs, sizeof(MVReg)) : NULL;
    if (nargs && (!widths || !is_fp || !byval_sz || !no_f32p || !arg_off || !arg_vregs)) abort();

    for (uint32_t i = 0u; i < nargs; ++i) {
        const PirOperand *aop = &inst->operands[first_arg + i];
        widths[i]   = i386_val_width(aop->type);
        is_fp[i]    = i386_is_fp_type(aop->type);
        uint32_t pi = is_multi_ret ? (i + 1u) : i;
        if (cal_params && pi < cal_param_cnt && cal_params[pi].abi_byval_size > 0u) {
            byval_sz[i] = cal_params[pi].abi_byval_size;
        }
        if (aop->call_byval_size > 0u) {
            byval_sz[i] = aop->call_byval_size;
        }
        no_f32p[i]  = aop->call_no_f32_promote;
        arg_vregs[i] = mat_op(c, aop, loc);
    }

    c->mf->has_calls = true;
    uint64_t out_bytes = i386_plan_stack_args(nargs, eff_fixed, is_variadic,
                                              widths, is_fp, byval_sz, no_f32p, arg_off, NULL);
    /* Ensure at least 16B outgoing area if sret_pop4 so sub/add esp stay aligned. */
    if (is_sret_pop4 && out_bytes < 16u) out_bytes = 16u;
    if (out_bytes > c->mf->max_out_args_bytes) c->mf->max_out_args_bytes = out_bytes;

    if (out_bytes > 0u) {
        MInst dn = minst_make(MI_CALL_ADJ_DOWN, 4u, loc);
        dn.op_count = 1u; dn.ops[0] = mop_imm((int64_t)out_bytes);
        emit(c, dn);
    }

    for (uint32_t i = 0u; i < nargs; ++i) {
        bool is_va = is_variadic && (i >= eff_fixed);
        if (byval_sz[i] > 0u) {
            MInst cp = minst_make(MI_COPY_OUTARG_MEM, 4u, loc);
            cp.aux_id   = (uint32_t)byval_sz[i];
            cp.op_count = 2u;
            cp.ops[0]   = mop_vreg_use(arg_vregs[i]);
            cp.ops[1]   = mop_imm(arg_off[i]);
            emit(c, cp);
        } else if (is_fp[i] && widths[i] == 4u && is_va && !no_f32p[i]) {
            /* C default argument promotion: variadic float -> double (8B). */
            MVReg d64 = new_fp(c, 8u);
            MInst cv = minst_make(MI_X64_CVTSS2SD, 8u, loc);
            cv.op_count = 2u; cv.ops[0] = mop_vreg_def(d64); cv.ops[1] = mop_vreg_use(arg_vregs[i]);
            emit(c, cv);
            MInst st = minst_make(MI_STORE_OUTARG, 8u, loc);
            st.op_count = 2u; st.ops[0] = mop_vreg_use(d64); st.ops[1] = mop_imm(arg_off[i]);
            emit(c, st);
        } else if (is_fp[i]) {
            MInst st = minst_make(MI_STORE_OUTARG, widths[i], loc);
            st.op_count = 2u; st.ops[0] = mop_vreg_use(arg_vregs[i]); st.ops[1] = mop_imm(arg_off[i]);
            emit(c, st);
        } else {
            MVReg val = arg_vregs[i];
            if (widths[i] < 4u) {
                uint32_t pi = is_multi_ret ? (i + 1u) : i;
                uint32_t pattr = (cal_params && pi < cal_param_cnt) ? cal_params[pi].attrs : 0u;
                bool is_s = ((pattr & PIR_PATTR_SIGNEXT) != 0u);
                if (is_s || (pattr & PIR_PATTR_ZEROEXT) != 0u) {
                    MVReg ext = new_gp(c);
                    emit_ext32(c, ext, val, widths[i], is_s, loc);
                    val = ext;
                }
            }
            MInst st = minst_make(MI_STORE_OUTARG, 4u, loc);
            st.op_count = 2u; st.ops[0] = mop_vreg_use(val); st.ops[1] = mop_imm(arg_off[i]);
            emit(c, st);
        }
    }

    uint32_t fp_ret_w = i386_is_fp_type(ret_ty) ? (uint32_t)i386_val_width(ret_ty) : 0u;
    uint32_t call_aux = (is_sret_pop4 ? 4u : 0u) | (fp_ret_w << 8u);

    if (is_ind) {
        MInst ci = minst_make(MI_X64_CALL_IND, 4u, loc);
        ci.is_call  = true;
        ci.aux_id   = call_aux;
        ci.op_count = 1u;
        ci.ops[0]   = mop_vreg_use(ind_target);
        emit(c, ci);
    } else {
        MInst cl = minst_make(MI_X64_CALL, 4u, loc);
        cl.is_call  = true;
        cl.aux_id   = call_aux;
        cl.op_count = 1u;
        cl.ops[0]   = mop_sym(inst->operands[0].u.sym.name, 0, true, false, false);
        emit(c, cl);
    }

    if (out_bytes > 0u) {
        MInst up = minst_make(MI_CALL_ADJ_UP, 4u, loc);
        up.op_count = 1u; up.ops[0] = mop_imm((int64_t)out_bytes);
        emit(c, up);
    }

    if (is_multi_ret) {
        /* i64 (2 x i32) returned in eax (lo) and edx (hi). */
        static const MPReg RET_GP[2] = { X64_RAX, X64_RDX };
        MVReg rvals[2] = { MVREG_NONE, MVREG_NONE };
        for (uint32_t k = 0u; k < cabi_ret.reg_count && k < 2u; ++k) {
            rvals[k] = new_gp(c);
            MInst cp = minst_make(MI_COPY, 4u, loc);
            cp.op_count = 2u;
            cp.ops[0]   = mop_vreg_def(rvals[k]);
            cp.ops[1]   = mop_preg_use(RET_GP[k]);
            emit(c, cp);
        }
        uint64_t cur_off = 0u;
        for (uint32_t k = 0u; k < cabi_ret.reg_count && k < 2u; ++k) {
            uint64_t roff = cabi_ret.has_reg_offsets ? cabi_ret.reg_offsets[k] : cur_off;
            cur_off = roff + 4u;
            MInst st = minst_make(MI_X64_MOV_MR, 4u, loc);
            st.op_count = 3u;
            st.ops[0]   = mop_vreg_use(rvals[k]);
            st.ops[1]   = mop_vreg_use(multi_buf);
            st.ops[2]   = mop_imm((int64_t)roff);
            emit(c, st);
        }
    } else if (inst->results[0] != PIR_INVALID_ID) {
        MVReg dst = c->val_vreg[inst->results[0]];
        if (i386_is_fp_type(ret_ty)) {
            /* i386_asm.c pops x87 st(0) into xmm0 right after call. */
            MInst cp = minst_make(MI_COPY, i386_val_width(ret_ty), loc);
            cp.op_count = 2u;
            cp.ops[0]   = mop_vreg_def(dst);
            cp.ops[1]   = mop_preg_use(X64_XMM(0u));
            emit(c, cp);
        } else {
            MInst cp = minst_make(MI_COPY, 4u, loc);
            cp.op_count = 2u;
            cp.ops[0]   = mop_vreg_def(dst);
            cp.ops[1]   = mop_preg_use(X64_RAX);
            emit(c, cp);
        }
    }

    free(widths);
    free(is_fp);
    free(byval_sz);
    free(no_f32p);
    free(arg_off);
    free(arg_vregs);
}

/* =========================================================================
 * Helper: FP-to-Int (fptosi / fptoui) with [sat] and [trap]
 * ========================================================================= */

static void emit_fptosi(I386ISelCtx *c, const PirInst *inst) {
    uint32_t loc = inst->loc_idx;
    MVReg dst    = c->val_vreg[inst->results[0]];
    uint8_t dw   = i386_val_width(inst->ty);
    uint8_t fw   = i386_val_width(inst->operands[0].type);
    MVReg src    = mat_op(c, &inst->operands[0], loc);
    bool is_sat  = ((inst->flags & PIR_FLAG_SAT) != 0u);
    bool is_trap = ((inst->flags & PIR_FLAG_TRAP) != 0u);

    if (!is_sat && !is_trap) {
        MInst cv = minst_make(fw == 4u ? MI_X64_CVTTSS2SI : MI_X64_CVTTSD2SI, 4u, loc);
        cv.op_count = 2u; cv.ops[0] = mop_vreg_def(dst); cv.ops[1] = mop_vreg_use(src);
        emit(c, cv);
        return;
    }

    /* Promote f32 -> f64 so boundary constants (-128..127, -32768..32767, -2^31..2^31) are exact. */
    MVReg fd = src;
    if (fw == 4u) {
        fd = new_fp(c, 8u);
        MInst ex = minst_make(MI_X64_CVTSS2SD, 8u, loc);
        ex.op_count = 2u; ex.ops[0] = mop_vreg_def(fd); ex.ops[1] = mop_vreg_use(src);
        emit(c, ex);
    }

    double lo_excl = (dw == 1u) ? -129.0 : (dw == 2u) ? -32769.0 : -2147483649.0;
    double hi_excl = (dw == 1u) ?  128.0 : (dw == 2u) ?  32768.0 :  2147483648.0;
    uint32_t lo_val = (dw == 1u) ? 0xFFFFFF80u : (dw == 2u) ? 0xFFFF8000u : 0x80000000u;
    uint32_t hi_val = (dw == 1u) ? 127u        : (dw == 2u) ? 32767u      : 0x7FFFFFFFu;
    uint64_t lo_bits = 0u, hi_bits = 0u;
    memcpy(&lo_bits, &lo_excl, 8u);
    memcpy(&hi_bits, &hi_excl, 8u);

    if (is_trap) {
        MVReg vlo = new_fp(c, 8u); emit_fp_imm(c, vlo, lo_bits, 8u, loc);
        MInst c1 = minst_make(MI_X64_UCOMISD, 8u, loc);
        c1.op_count = 2u; c1.ops[0] = mop_vreg_use(fd); c1.ops[1] = mop_vreg_use(vlo);
        emit(c, c1);
        emit_trap_if_cc(c, MCOND_LS, loc); /* CF=1 or ZF=1 (NaN or <= lo_excl) */

        MVReg vhi = new_fp(c, 8u); emit_fp_imm(c, vhi, hi_bits, 8u, loc);
        MInst c2 = minst_make(MI_X64_UCOMISD, 8u, loc);
        c2.op_count = 2u; c2.ops[0] = mop_vreg_use(fd); c2.ops[1] = mop_vreg_use(vhi);
        emit(c, c2);
        emit_trap_if_cc(c, MCOND_CS, loc); /* CF=0 (ordered and >= hi_excl) */

        MInst cv = minst_make(MI_X64_CVTTSD2SI, 4u, loc);
        cv.op_count = 2u; cv.ops[0] = mop_vreg_def(dst); cv.ops[1] = mop_vreg_use(fd);
        emit(c, cv);
        return;
    }

    /* [sat]: NaN -> 0, <= lo_excl -> lo_val, >= hi_excl -> hi_val, else cvttsd2si. */
    uint32_t b_nan = mfunc_new_block(c->mf, NULL);
    uint32_t b_chk = mfunc_new_block(c->mf, NULL);
    uint32_t b_lo  = mfunc_new_block(c->mf, NULL);
    uint32_t b_chk2 = mfunc_new_block(c->mf, NULL);
    uint32_t b_hi  = mfunc_new_block(c->mf, NULL);
    uint32_t b_ok  = mfunc_new_block(c->mf, NULL);
    uint32_t b_end = mfunc_new_block(c->mf, NULL);

    MInst cn = minst_make(MI_X64_UCOMISD, 8u, loc);
    cn.op_count = 2u; cn.ops[0] = mop_vreg_use(fd); cn.ops[1] = mop_vreg_use(fd);
    emit(c, cn);
    MInst jp = minst_make(MI_X64_JCC, 4u, loc);
    jp.op_count = 2u; jp.ops[0] = mop_cond(MCOND_P); jp.ops[1] = mop_block(b_nan);
    emit(c, jp);
    MInst j1 = minst_make(MI_X64_JMP, 4u, loc);
    j1.op_count = 1u; j1.ops[0] = mop_block(b_chk);
    emit(c, j1);
    mfunc_add_edge(c->mf, c->cur_mblk, b_nan);
    mfunc_add_edge(c->mf, c->cur_mblk, b_chk);

    c->cur_mblk = b_nan;
    emit_mov_ri(c, dst, 0u, loc);
    MInst jn1 = minst_make(MI_X64_JMP, 4u, loc); jn1.op_count = 1u; jn1.ops[0] = mop_block(b_end);
    emit(c, jn1);
    mfunc_add_edge(c->mf, b_nan, b_end);

    c->cur_mblk = b_chk;
    MVReg vlo = new_fp(c, 8u); emit_fp_imm(c, vlo, lo_bits, 8u, loc);
    MInst c1 = minst_make(MI_X64_UCOMISD, 8u, loc);
    c1.op_count = 2u; c1.ops[0] = mop_vreg_use(fd); c1.ops[1] = mop_vreg_use(vlo);
    emit(c, c1);
    MInst jl = minst_make(MI_X64_JCC, 4u, loc);
    jl.op_count = 2u; jl.ops[0] = mop_cond(MCOND_LS); jl.ops[1] = mop_block(b_lo);
    emit(c, jl);
    MInst j2 = minst_make(MI_X64_JMP, 4u, loc); j2.op_count = 1u; j2.ops[0] = mop_block(b_chk2);
    emit(c, j2);
    mfunc_add_edge(c->mf, b_chk, b_lo);
    mfunc_add_edge(c->mf, b_chk, b_chk2);

    c->cur_mblk = b_lo;
    emit_mov_ri(c, dst, lo_val, loc);
    MInst jn2 = minst_make(MI_X64_JMP, 4u, loc); jn2.op_count = 1u; jn2.ops[0] = mop_block(b_end);
    emit(c, jn2);
    mfunc_add_edge(c->mf, b_lo, b_end);

    c->cur_mblk = b_chk2;
    MVReg vhi = new_fp(c, 8u); emit_fp_imm(c, vhi, hi_bits, 8u, loc);
    MInst c2 = minst_make(MI_X64_UCOMISD, 8u, loc);
    c2.op_count = 2u; c2.ops[0] = mop_vreg_use(fd); c2.ops[1] = mop_vreg_use(vhi);
    emit(c, c2);
    MInst jh = minst_make(MI_X64_JCC, 4u, loc);
    jh.op_count = 2u; jh.ops[0] = mop_cond(MCOND_CS); jh.ops[1] = mop_block(b_hi);
    emit(c, jh);
    MInst j3 = minst_make(MI_X64_JMP, 4u, loc); j3.op_count = 1u; j3.ops[0] = mop_block(b_ok);
    emit(c, j3);
    mfunc_add_edge(c->mf, b_chk2, b_hi);
    mfunc_add_edge(c->mf, b_chk2, b_ok);

    c->cur_mblk = b_hi;
    emit_mov_ri(c, dst, hi_val, loc);
    MInst jn3 = minst_make(MI_X64_JMP, 4u, loc); jn3.op_count = 1u; jn3.ops[0] = mop_block(b_end);
    emit(c, jn3);
    mfunc_add_edge(c->mf, b_hi, b_end);

    c->cur_mblk = b_ok;
    MInst cv = minst_make(MI_X64_CVTTSD2SI, 4u, loc);
    cv.op_count = 2u; cv.ops[0] = mop_vreg_def(dst); cv.ops[1] = mop_vreg_use(fd);
    emit(c, cv);
    MInst jn4 = minst_make(MI_X64_JMP, 4u, loc); jn4.op_count = 1u; jn4.ops[0] = mop_block(b_end);
    emit(c, jn4);
    mfunc_add_edge(c->mf, b_ok, b_end);

    c->cur_mblk = b_end;
}

static void emit_fptoui(I386ISelCtx *c, const PirInst *inst) {
    uint32_t loc = inst->loc_idx;
    MVReg dst    = c->val_vreg[inst->results[0]];
    uint8_t dw   = i386_val_width(inst->ty);
    uint8_t fw   = i386_val_width(inst->operands[0].type);
    MVReg src    = mat_op(c, &inst->operands[0], loc);
    bool is_sat  = ((inst->flags & PIR_FLAG_SAT) != 0u);
    bool is_trap = ((inst->flags & PIR_FLAG_TRAP) != 0u);

    MVReg fd = src;
    if (fw == 4u) {
        fd = new_fp(c, 8u);
        MInst ex = minst_make(MI_X64_CVTSS2SD, 8u, loc);
        ex.op_count = 2u; ex.ops[0] = mop_vreg_def(fd); ex.ops[1] = mop_vreg_use(src);
        emit(c, ex);
    }

    double lo_excl = -1.0;
    double hi_excl = (dw == 1u) ? 256.0 : (dw == 2u) ? 65536.0 : 4294967296.0;
    double mid_val = 2147483648.0;
    uint32_t hi_max = (dw == 1u) ? 255u : (dw == 2u) ? 65535u : 0xFFFFFFFFu;
    uint64_t lo_bits = 0u, hi_bits = 0u, mid_bits = 0u;
    memcpy(&lo_bits, &lo_excl, 8u);
    memcpy(&hi_bits, &hi_excl, 8u);
    memcpy(&mid_bits, &mid_val, 8u);

    if (is_trap) {
        MVReg vlo = new_fp(c, 8u); emit_fp_imm(c, vlo, lo_bits, 8u, loc);
        MInst c1 = minst_make(MI_X64_UCOMISD, 8u, loc);
        c1.op_count = 2u; c1.ops[0] = mop_vreg_use(fd); c1.ops[1] = mop_vreg_use(vlo);
        emit(c, c1);
        emit_trap_if_cc(c, MCOND_LS, loc);

        MVReg vhi = new_fp(c, 8u); emit_fp_imm(c, vhi, hi_bits, 8u, loc);
        MInst c2 = minst_make(MI_X64_UCOMISD, 8u, loc);
        c2.op_count = 2u; c2.ops[0] = mop_vreg_use(fd); c2.ops[1] = mop_vreg_use(vhi);
        emit(c, c2);
        emit_trap_if_cc(c, MCOND_CS, loc);
    }

    uint32_t b_end = mfunc_new_block(c->mf, NULL);

    if (is_sat) {
        uint32_t b_zero   = mfunc_new_block(c->mf, NULL);
        uint32_t b_chk_hi = mfunc_new_block(c->mf, NULL);
        uint32_t b_max    = mfunc_new_block(c->mf, NULL);
        uint32_t b_conv   = mfunc_new_block(c->mf, NULL);
        MVReg vlo = new_fp(c, 8u); emit_fp_imm(c, vlo, lo_bits, 8u, loc);
        MInst c1 = minst_make(MI_X64_UCOMISD, 8u, loc);
        c1.op_count = 2u; c1.ops[0] = mop_vreg_use(fd); c1.ops[1] = mop_vreg_use(vlo);
        emit(c, c1);
        MInst jl = minst_make(MI_X64_JCC, 4u, loc);
        jl.op_count = 2u; jl.ops[0] = mop_cond(MCOND_LS); jl.ops[1] = mop_block(b_zero);
        emit(c, jl);
        MInst j1 = minst_make(MI_X64_JMP, 4u, loc); j1.op_count = 1u; j1.ops[0] = mop_block(b_chk_hi);
        emit(c, j1);
        mfunc_add_edge(c->mf, c->cur_mblk, b_zero);
        mfunc_add_edge(c->mf, c->cur_mblk, b_chk_hi);

        c->cur_mblk = b_chk_hi;
        MVReg vhi = new_fp(c, 8u); emit_fp_imm(c, vhi, hi_bits, 8u, loc);
        MInst c2 = minst_make(MI_X64_UCOMISD, 8u, loc);
        c2.op_count = 2u; c2.ops[0] = mop_vreg_use(fd); c2.ops[1] = mop_vreg_use(vhi);
        emit(c, c2);
        MInst jh = minst_make(MI_X64_JCC, 4u, loc);
        jh.op_count = 2u; jh.ops[0] = mop_cond(MCOND_CS); jh.ops[1] = mop_block(b_max);
        emit(c, jh);
        MInst j2 = minst_make(MI_X64_JMP, 4u, loc); j2.op_count = 1u; j2.ops[0] = mop_block(b_conv);
        emit(c, j2);
        mfunc_add_edge(c->mf, b_chk_hi, b_max);
        mfunc_add_edge(c->mf, b_chk_hi, b_conv);

        c->cur_mblk = b_zero;
        emit_mov_ri(c, dst, 0u, loc);
        MInst jz = minst_make(MI_X64_JMP, 4u, loc); jz.op_count = 1u; jz.ops[0] = mop_block(b_end);
        emit(c, jz);
        mfunc_add_edge(c->mf, b_zero, b_end);

        c->cur_mblk = b_max;
        emit_mov_ri(c, dst, hi_max, loc);
        MInst jm = minst_make(MI_X64_JMP, 4u, loc); jm.op_count = 1u; jm.ops[0] = mop_block(b_end);
        emit(c, jm);
        mfunc_add_edge(c->mf, b_max, b_end);

        c->cur_mblk = b_conv;
    }

    if (dw < 4u) {
        /* 0..65535 fits in signed int32 directly. */
        MInst cv = minst_make(MI_X64_CVTTSD2SI, 4u, loc);
        cv.op_count = 2u; cv.ops[0] = mop_vreg_def(dst); cv.ops[1] = mop_vreg_use(fd);
        emit(c, cv);
        MInst je = minst_make(MI_X64_JMP, 4u, loc); je.op_count = 1u; je.ops[0] = mop_block(b_end);
        emit(c, je);
        mfunc_add_edge(c->mf, c->cur_mblk, b_end);
    } else {
        uint32_t b_hi31 = mfunc_new_block(c->mf, NULL);
        uint32_t b_lo31 = mfunc_new_block(c->mf, NULL);
        MVReg vmid = new_fp(c, 8u); emit_fp_imm(c, vmid, mid_bits, 8u, loc);
        MInst cm = minst_make(MI_X64_UCOMISD, 8u, loc);
        cm.op_count = 2u; cm.ops[0] = mop_vreg_use(fd); cm.ops[1] = mop_vreg_use(vmid);
        emit(c, cm);
        MInst jge = minst_make(MI_X64_JCC, 4u, loc);
        jge.op_count = 2u; jge.ops[0] = mop_cond(MCOND_CS); jge.ops[1] = mop_block(b_hi31);
        emit(c, jge);
        MInst jlt = minst_make(MI_X64_JMP, 4u, loc); jlt.op_count = 1u; jlt.ops[0] = mop_block(b_lo31);
        emit(c, jlt);
        mfunc_add_edge(c->mf, c->cur_mblk, b_hi31);
        mfunc_add_edge(c->mf, c->cur_mblk, b_lo31);

        c->cur_mblk = b_lo31;
        MInst cv0 = minst_make(MI_X64_CVTTSD2SI, 4u, loc);
        cv0.op_count = 2u; cv0.ops[0] = mop_vreg_def(dst); cv0.ops[1] = mop_vreg_use(fd);
        emit(c, cv0);
        MInst je0 = minst_make(MI_X64_JMP, 4u, loc); je0.op_count = 1u; je0.ops[0] = mop_block(b_end);
        emit(c, je0);
        mfunc_add_edge(c->mf, b_lo31, b_end);

        c->cur_mblk = b_hi31;
        MVReg fsub = new_fp(c, 8u);
        emit_copy(c, fsub, fd, 8u, loc);
        MInst sb = minst_make(MI_X64_SUBSD, 8u, loc);
        sb.op_count = 2u; sb.ops[0] = mop_vreg_defuse(fsub); sb.ops[1] = mop_vreg_use(vmid);
        emit(c, sb);
        MInst cv1 = minst_make(MI_X64_CVTTSD2SI, 4u, loc);
        cv1.op_count = 2u; cv1.ops[0] = mop_vreg_def(dst); cv1.ops[1] = mop_vreg_use(fsub);
        emit(c, cv1);
        MInst xr = minst_make(MI_X64_XOR_RI, 4u, loc);
        xr.op_count = 2u; xr.ops[0] = mop_vreg_defuse(dst); xr.ops[1] = mop_imm((int64_t)(int32_t)0x80000000u);
        emit(c, xr);
        MInst je1 = minst_make(MI_X64_JMP, 4u, loc); je1.op_count = 1u; je1.ops[0] = mop_block(b_end);
        emit(c, je1);
        mfunc_add_edge(c->mf, b_hi31, b_end);
    }

    c->cur_mblk = b_end;
}

/* =========================================================================
 * Instruction Selection Switch
 * ========================================================================= */

static void select_inst(I386ISelCtx *c, const PirInst *inst) {
    uint32_t loc = inst->loc_idx;

    switch (inst->op) {
        case PIR_OP_CONST: {
            MVReg dst = c->val_vreg[inst->results[0]];
            if (inst->operands[0].kind == PIR_OPER_SYM) {
                emit_sym_addr(c, dst, inst->operands[0].u.sym.name,
                              inst->operands[0].u.sym.offset, loc);
            } else if (i386_is_fp_type(inst->ty)) {
                emit_fp_imm(c, dst, inst->operands[0].u.imm_float.bits, i386_val_width(inst->ty), loc);
            } else {
                emit_mov_ri(c, dst, eval_imm_u32(&inst->operands[0]), loc);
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
            uint32_t sid = c->alloca_slot[inst->results[0]];
            MInst fa = minst_make(MI_FRAME_ADDR, 4u, loc);
            fa.op_count = 2u; fa.ops[0] = mop_vreg_def(dst); fa.ops[1] = mop_slot(sid);
            emit(c, fa);
            return;
        }

        case PIR_OP_ALLOCA_DYN: {
            c->mf->has_alloca_dyn = true;
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg sz  = mat_op(c, &inst->operands[0], loc);
            uint32_t al = (inst->align > 16u) ? inst->align : 16u;
            MVReg adj = new_gp(c);
            emit_copy(c, adj, sz, 4u, loc);
            MInst a1 = minst_make(MI_X64_ADD_RI, 4u, loc);
            a1.op_count = 2u; a1.ops[0] = mop_vreg_defuse(adj); a1.ops[1] = mop_imm((int64_t)(al - 1u));
            emit(c, a1);
            MInst m1 = minst_make(MI_X64_AND_RI, 4u, loc);
            m1.op_count = 2u; m1.ops[0] = mop_vreg_defuse(adj); m1.ops[1] = mop_imm(-(int64_t)al);
            emit(c, m1);

            MVReg spv = new_gp(c);
            MInst r1 = minst_make(MI_X64_MOV_RSP, 4u, loc);
            r1.aux_id = 0u; /* dst = esp */
            r1.op_count = 1u; r1.ops[0] = mop_vreg_def(spv);
            emit(c, r1);

            MInst sb = minst_make(MI_X64_SUB_RR, 4u, loc);
            sb.op_count = 2u; sb.ops[0] = mop_vreg_defuse(spv); sb.ops[1] = mop_vreg_use(adj);
            emit(c, sb);

            if (al > 16u) {
                MInst ma = minst_make(MI_X64_AND_RI, 4u, loc);
                ma.op_count = 2u; ma.ops[0] = mop_vreg_defuse(spv); ma.ops[1] = mop_imm(-(int64_t)al);
                emit(c, ma);
            }

            MInst w1 = minst_make(MI_X64_MOV_RSP, 4u, loc);
            w1.aux_id = 1u; /* esp = src */
            w1.op_count = 1u; w1.ops[0] = mop_vreg_use(spv);
            emit(c, w1);

            emit_copy(c, dst, spv, 4u, loc);
            return;
        }

        case PIR_OP_STACKSAVE: {
            c->mf->has_alloca_dyn = true;
            MVReg dst = c->val_vreg[inst->results[0]];
            MInst r1 = minst_make(MI_X64_MOV_RSP, 4u, loc);
            r1.aux_id = 0u;
            r1.op_count = 1u; r1.ops[0] = mop_vreg_def(dst);
            emit(c, r1);
            return;
        }

        case PIR_OP_STACKRESTORE: {
            c->mf->has_alloca_dyn = true;
            MVReg src = mat_op(c, &inst->operands[0], loc);
            MInst w1 = minst_make(MI_X64_MOV_RSP, 4u, loc);
            w1.aux_id = 1u;
            w1.op_count = 1u; w1.ops[0] = mop_vreg_use(src);
            emit(c, w1);
            return;
        }

        case PIR_OP_PTR_ADD: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg base = mat_op(c, &inst->operands[0], loc);
            if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                int32_t off = (int32_t)eval_imm_u32(&inst->operands[1]);
                if (off == 0) {
                    emit_copy(c, dst, base, 4u, loc);
                } else {
                    MInst lea = minst_make(MI_X64_LEA, 4u, loc);
                    lea.op_count = 3u;
                    lea.ops[0] = mop_vreg_def(dst);
                    lea.ops[1] = mop_vreg_use(base);
                    lea.ops[2] = mop_imm((int64_t)off);
                    emit(c, lea);
                }
            } else {
                MVReg idx = mat_op(c, &inst->operands[1], loc);
                emit_copy(c, dst, base, 4u, loc);
                MInst ad = minst_make(MI_X64_ADD_RR, 4u, loc);
                ad.op_count = 2u; ad.ops[0] = mop_vreg_defuse(dst); ad.ops[1] = mop_vreg_use(idx);
                emit(c, ad);
            }
            return;
        }

        case PIR_OP_LOAD:
        case PIR_OP_ATOMIC_LOAD: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg ptr = mat_op(c, &inst->operands[0], loc);
            uint8_t w = i386_val_width(inst->ty);
            if (i386_is_fp_type(inst->ty)) {
                MInst ld = minst_make(MI_X64_MOVX_RM, w, loc);
                ld.op_count = 3u;
                ld.ops[0] = mop_vreg_def(dst);
                ld.ops[1] = mop_vreg_use(ptr);
                ld.ops[2] = mop_imm(0);
                emit(c, ld);
            } else {
                MInst ld = minst_make(MI_X64_MOV_RM, w, loc);
                ld.op_count = 3u;
                ld.ops[0] = mop_vreg_def(dst);
                ld.ops[1] = mop_vreg_use(ptr);
                ld.ops[2] = mop_imm(0);
                emit(c, ld);
            }
            if (inst->op == PIR_OP_ATOMIC_LOAD && inst->order == PIR_ORDER_SEQ_CST) {
                emit(c, minst_make(MI_X64_MFENCE, 4u, loc));
            }
            return;
        }

        case PIR_OP_STORE:
        case PIR_OP_ATOMIC_STORE: {
            MVReg val = mat_op(c, &inst->operands[0], loc);
            MVReg ptr = mat_op(c, &inst->operands[1], loc);
            uint8_t w = i386_val_width(inst->ty);
            if (i386_is_fp_type(inst->ty)) {
                MInst st = minst_make(MI_X64_MOVX_MR, w, loc);
                st.op_count = 3u;
                st.ops[0] = mop_vreg_use(val);
                st.ops[1] = mop_vreg_use(ptr);
                st.ops[2] = mop_imm(0);
                emit(c, st);
            } else {
                MInst st = minst_make(MI_X64_MOV_MR, w, loc);
                st.op_count = 3u;
                st.ops[0] = mop_vreg_use(val);
                st.ops[1] = mop_vreg_use(ptr);
                st.ops[2] = mop_imm(0);
                emit(c, st);
            }
            if (inst->op == PIR_OP_ATOMIC_STORE && inst->order == PIR_ORDER_SEQ_CST) {
                emit(c, minst_make(MI_X64_MFENCE, 4u, loc));
            }
            return;
        }

        case PIR_OP_FENCE:
            emit(c, minst_make(MI_X64_MFENCE, 4u, loc));
            return;

        case PIR_OP_ATOMIC_RMW: {
            /* Parallel copy into fixed pregs: dst=eax, ptr=ecx, val=edx. */
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg ptr = mat_op(c, &inst->operands[0], loc);
            MVReg val = mat_op(c, &inst->operands[1], loc);
            uint8_t w = i386_val_width(inst->ty);

            MVReg p_dst = new_gp(c); c->mf->vregs.data[p_dst].fixed_preg = X64_RAX;
            MVReg p_ptr = new_gp(c); c->mf->vregs.data[p_ptr].fixed_preg = X64_RCX;
            MVReg p_val = new_gp(c); c->mf->vregs.data[p_val].fixed_preg = X64_RDX;
            MPCopyEntry ents[2];
            memset(ents, 0, sizeof(ents));
            ents[0].dst = p_ptr; ents[0].src = ptr; ents[0].rclass = MREG_CLASS_GP; ents[0].byte_size = 4u;
            ents[1].dst = p_val; ents[1].src = val; ents[1].rclass = MREG_CLASS_GP; ents[1].byte_size = 4u;
            uint32_t pid = mfunc_add_pcopy(c->mf, ents, 2u);
            MInst pc = minst_make(MI_PCOPY, 4u, loc); pc.aux_id = pid; emit(c, pc);

            MInst rmw = minst_make(MI_X64_ATOMIC_RMW, w, loc);
            rmw.aux_id   = (uint32_t)inst->rmw_op;
            rmw.op_count = 3u;
            rmw.ops[0]   = mop_vreg_def_ec(p_dst);
            rmw.ops[1]   = mop_vreg_use(p_ptr);
            rmw.ops[2]   = mop_vreg_use(p_val);
            emit(c, rmw);

            emit_copy(c, dst, p_dst, 4u, loc);
            return;
        }

        case PIR_OP_ATOMIC_CMPXCHG: {
            /* Parallel copy into fixed pregs: old/exp=eax, ok=edx, ptr=ebx, des=ecx. */
            MVReg d_old = c->val_vreg[inst->results[0]];
            MVReg d_ok  = c->val_vreg[inst->results[1]];
            MVReg ptr   = mat_op(c, &inst->operands[0], loc);
            MVReg exp   = mat_op(c, &inst->operands[1], loc);
            MVReg des   = mat_op(c, &inst->operands[2], loc);
            uint8_t w   = i386_val_width(inst->ty);

            MVReg p_old = new_gp(c); c->mf->vregs.data[p_old].fixed_preg = X64_RAX;
            MVReg p_ok  = new_gp(c); c->mf->vregs.data[p_ok].fixed_preg  = X64_RDX;
            MVReg p_ptr = new_gp(c); c->mf->vregs.data[p_ptr].fixed_preg = X64_RBX;
            MVReg p_des = new_gp(c); c->mf->vregs.data[p_des].fixed_preg = X64_RCX;
            MPCopyEntry ents[3];
            memset(ents, 0, sizeof(ents));
            ents[0].dst = p_ptr; ents[0].src = ptr; ents[0].rclass = MREG_CLASS_GP; ents[0].byte_size = 4u;
            ents[1].dst = p_des; ents[1].src = des; ents[1].rclass = MREG_CLASS_GP; ents[1].byte_size = 4u;
            ents[2].dst = p_old; ents[2].src = exp; ents[2].rclass = MREG_CLASS_GP; ents[2].byte_size = 4u;
            uint32_t pid = mfunc_add_pcopy(c->mf, ents, 3u);
            MInst pc = minst_make(MI_PCOPY, 4u, loc); pc.aux_id = pid; emit(c, pc);

            MInst cas = minst_make(MI_X64_ATOMIC_CAS, w, loc);
            cas.op_count = 4u;
            cas.ops[0]   = mop_vreg_defuse(p_old);
            cas.ops[1]   = mop_vreg_def_ec(p_ok);
            cas.ops[2]   = mop_vreg_use(p_ptr);
            cas.ops[3]   = mop_vreg_use(p_des);
            emit(c, cas);

            emit_copy(c, d_old, p_old, 4u, loc);
            emit_copy(c, d_ok,  p_ok,  4u, loc);
            return;
        }

        case PIR_OP_ADD:
        case PIR_OP_SUB:
        case PIR_OP_MUL: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t w = i386_val_width(inst->ty);
            bool trap_s = ((inst->flags & PIR_FLAG_TRAP_S) != 0u);
            bool trap_u = ((inst->flags & PIR_FLAG_TRAP_U) != 0u);
            bool is_s   = trap_s;
            MVReg lhs   = (trap_s || trap_u) ? mat_ext(c, &inst->operands[0], w, is_s, loc)
                                             : mat_op(c, &inst->operands[0], loc);
            MVReg rhs   = (trap_s || trap_u) ? mat_ext(c, &inst->operands[1], w, is_s, loc)
                                             : mat_op(c, &inst->operands[1], loc);

            if (inst->op == PIR_OP_MUL && trap_u && w == 4u) {
                /* 32x32 unsigned mul overflow iff edx != 0. */
                MInst c1 = minst_make(MI_COPY, 4u, loc);
                c1.op_count = 2u; c1.ops[0] = mop_preg_def(X64_RAX); c1.ops[1] = mop_vreg_use(lhs);
                emit(c, c1);
                MInst ml = minst_make(MI_X64_MUL_1, 4u, loc);
                ml.op_count = 3u;
                ml.ops[0] = mop_preg_defuse(X64_RAX);
                ml.ops[1] = mop_preg_def(X64_RDX);
                ml.ops[2] = mop_vreg_use(rhs);
                emit(c, ml);
                emit_trap_if_cc(c, MCOND_VS, loc); /* OF=CF=1 iff edx != 0 */
                MInst c2 = minst_make(MI_COPY, 4u, loc);
                c2.op_count = 2u; c2.ops[0] = mop_vreg_def(dst); c2.ops[1] = mop_preg_use(X64_RAX);
                emit(c, c2);
                return;
            }

            MOpcode op = (inst->op == PIR_OP_ADD) ? MI_X64_ADD_RR
                       : (inst->op == PIR_OP_SUB) ? MI_X64_SUB_RR : MI_X64_IMUL_RR;
            emit_copy(c, dst, lhs, 4u, loc);
            MInst al = minst_make(op, 4u, loc);
            al.op_count = 2u; al.ops[0] = mop_vreg_defuse(dst); al.ops[1] = mop_vreg_use(rhs);
            emit(c, al);

            if (trap_s || trap_u) {
                if (w == 4u) {
                    emit_trap_if_cc(c, trap_s ? MCOND_VS : MCOND_CC, loc);
                } else {
                    MVReg chk = new_gp(c);
                    emit_ext32(c, chk, dst, w, trap_s, loc);
                    MInst cm = minst_make(MI_X64_CMP_RR, 4u, loc);
                    cm.op_count = 2u; cm.ops[0] = mop_vreg_use(chk); cm.ops[1] = mop_vreg_use(dst);
                    emit(c, cm);
                    emit_trap_if_cc(c, MCOND_NE, loc);
                }
            }
            return;
        }

        case PIR_OP_ADD_OVF_S: case PIR_OP_ADD_OVF_U:
        case PIR_OP_SUB_OVF_S: case PIR_OP_SUB_OVF_U:
        case PIR_OP_MUL_OVF_S: case PIR_OP_MUL_OVF_U: {
            MVReg d_val = c->val_vreg[inst->results[0]];
            MVReg d_ovf = c->val_vreg[inst->results[1]];
            uint8_t w   = i386_val_width(inst->ty);
            bool is_s   = (inst->op == PIR_OP_ADD_OVF_S || inst->op == PIR_OP_SUB_OVF_S ||
                           inst->op == PIR_OP_MUL_OVF_S);
            MVReg lhs   = mat_ext(c, &inst->operands[0], w, is_s, loc);
            MVReg rhs   = mat_ext(c, &inst->operands[1], w, is_s, loc);

            if (inst->op == PIR_OP_MUL_OVF_U && w == 4u) {
                MInst c1 = minst_make(MI_COPY, 4u, loc);
                c1.op_count = 2u; c1.ops[0] = mop_preg_def(X64_RAX); c1.ops[1] = mop_vreg_use(lhs);
                emit(c, c1);
                MInst ml = minst_make(MI_X64_MUL_1, 4u, loc);
                ml.op_count = 3u;
                ml.ops[0] = mop_preg_defuse(X64_RAX);
                ml.ops[1] = mop_preg_def(X64_RDX);
                ml.ops[2] = mop_vreg_use(rhs);
                emit(c, ml);
                MInst c2 = minst_make(MI_COPY, 4u, loc);
                c2.op_count = 2u; c2.ops[0] = mop_vreg_def(d_val); c2.ops[1] = mop_preg_use(X64_RAX);
                emit(c, c2);
                emit_setcc_to(c, d_ovf, MCOND_VS, loc);
                return;
            }

            MOpcode op = (inst->op == PIR_OP_ADD_OVF_S || inst->op == PIR_OP_ADD_OVF_U) ? MI_X64_ADD_RR
                       : (inst->op == PIR_OP_SUB_OVF_S || inst->op == PIR_OP_SUB_OVF_U) ? MI_X64_SUB_RR
                                                                                        : MI_X64_IMUL_RR;
            emit_copy(c, d_val, lhs, 4u, loc);
            MInst al = minst_make(op, 4u, loc);
            al.op_count = 2u; al.ops[0] = mop_vreg_defuse(d_val); al.ops[1] = mop_vreg_use(rhs);
            emit(c, al);

            if (w == 4u) {
                emit_setcc_to(c, d_ovf, is_s ? MCOND_VS : MCOND_CC, loc);
            } else {
                MVReg chk = new_gp(c);
                emit_ext32(c, chk, d_val, w, is_s, loc);
                MInst cm = minst_make(MI_X64_CMP_RR, 4u, loc);
                cm.op_count = 2u; cm.ops[0] = mop_vreg_use(chk); cm.ops[1] = mop_vreg_use(d_val);
                emit(c, cm);
                emit_setcc_to(c, d_ovf, MCOND_NE, loc);
            }
            return;
        }

        case PIR_OP_MUL_WIDE_U:
        case PIR_OP_MUL_WIDE_S: {
            MVReg d_lo = c->val_vreg[inst->results[0]];
            MVReg d_hi = c->val_vreg[inst->results[1]];
            uint8_t w  = i386_val_width(inst->ty);
            bool is_s  = (inst->op == PIR_OP_MUL_WIDE_S);
            MVReg lhs  = mat_ext(c, &inst->operands[0], w, is_s, loc);
            MVReg rhs  = mat_ext(c, &inst->operands[1], w, is_s, loc);

            if (w == 4u) {
                MInst c1 = minst_make(MI_COPY, 4u, loc);
                c1.op_count = 2u; c1.ops[0] = mop_preg_def(X64_RAX); c1.ops[1] = mop_vreg_use(lhs);
                emit(c, c1);
                MInst ml = minst_make(is_s ? MI_X64_IMUL_1 : MI_X64_MUL_1, 4u, loc);
                ml.op_count = 3u;
                ml.ops[0] = mop_preg_defuse(X64_RAX);
                ml.ops[1] = mop_preg_def(X64_RDX);
                ml.ops[2] = mop_vreg_use(rhs);
                emit(c, ml);
                MInst clo = minst_make(MI_COPY, 4u, loc);
                clo.op_count = 2u; clo.ops[0] = mop_vreg_def(d_lo); clo.ops[1] = mop_preg_use(X64_RAX);
                emit(c, clo);
                MInst chi = minst_make(MI_COPY, 4u, loc);
                chi.op_count = 2u; chi.ops[0] = mop_vreg_def(d_hi); chi.ops[1] = mop_preg_use(X64_RDX);
                emit(c, chi);
            } else {
                MVReg prod = new_gp(c);
                emit_copy(c, prod, lhs, 4u, loc);
                MInst ml = minst_make(MI_X64_IMUL_RR, 4u, loc);
                ml.op_count = 2u; ml.ops[0] = mop_vreg_defuse(prod); ml.ops[1] = mop_vreg_use(rhs);
                emit(c, ml);
                emit_copy(c, d_lo, prod, 4u, loc);
                emit_copy(c, d_hi, prod, 4u, loc);
                MInst sh = minst_make(is_s ? MI_X64_SAR_RI : MI_X64_SHR_RI, 4u, loc);
                sh.op_count = 2u; sh.ops[0] = mop_vreg_defuse(d_hi); sh.ops[1] = mop_imm((int64_t)(w * 8u));
                emit(c, sh);
            }
            return;
        }

        case PIR_OP_ADD_CARRY:
        case PIR_OP_SUB_BORROW: {
            MVReg d_res = c->val_vreg[inst->results[0]];
            MVReg d_co  = c->val_vreg[inst->results[1]];
            uint8_t w   = i386_val_width(inst->ty);
            bool is_sub = (inst->op == PIR_OP_SUB_BORROW);
            MVReg lhs   = mat_ext(c, &inst->operands[0], w, false, loc);
            MVReg rhs   = mat_ext(c, &inst->operands[1], w, false, loc);
            MVReg cin   = mat_ext(c, &inst->operands[2], 1u, false, loc);

            if (w == 4u) {
                emit_copy(c, d_res, lhs, 4u, loc);
                /* Set CF=1 iff cin != 0 via add tmp, -1 (0xFFFFFFFF). */
                MVReg ct = new_gp(c);
                emit_copy(c, ct, cin, 4u, loc);
                MInst scf = minst_make(MI_X64_ADD_RI, 4u, loc);
                scf.op_count = 2u; scf.ops[0] = mop_vreg_defuse(ct); scf.ops[1] = mop_imm(-1);
                emit(c, scf);
                MInst op = minst_make(is_sub ? MI_X64_SBB_RR : MI_X64_ADC_RR, 4u, loc);
                op.op_count = 2u; op.ops[0] = mop_vreg_defuse(d_res); op.ops[1] = mop_vreg_use(rhs);
                emit(c, op);
                emit_setcc_to(c, d_co, MCOND_CC, loc);
            } else {
                MVReg tmp = new_gp(c);
                emit_copy(c, tmp, lhs, 4u, loc);
                MInst op1 = minst_make(is_sub ? MI_X64_SUB_RR : MI_X64_ADD_RR, 4u, loc);
                op1.op_count = 2u; op1.ops[0] = mop_vreg_defuse(tmp); op1.ops[1] = mop_vreg_use(rhs);
                emit(c, op1);
                MInst op2 = minst_make(is_sub ? MI_X64_SUB_RR : MI_X64_ADD_RR, 4u, loc);
                op2.op_count = 2u; op2.ops[0] = mop_vreg_defuse(tmp); op2.ops[1] = mop_vreg_use(cin);
                emit(c, op2);
                emit_copy(c, d_res, tmp, 4u, loc);
                emit_copy(c, d_co, tmp, 4u, loc);
                MInst sh = minst_make(MI_X64_SHR_RI, 4u, loc);
                sh.op_count = 2u; sh.ops[0] = mop_vreg_defuse(d_co); sh.ops[1] = mop_imm((int64_t)(w * 8u));
                emit(c, sh);
                MInst an = minst_make(MI_X64_AND_RI, 4u, loc);
                an.op_count = 2u; an.ops[0] = mop_vreg_defuse(d_co); an.ops[1] = mop_imm(1);
                emit(c, an);
            }
            return;
        }

        case PIR_OP_DIV_S: case PIR_OP_DIV_U:
        case PIR_OP_REM_S: case PIR_OP_REM_U: {
            MVReg dst   = c->val_vreg[inst->results[0]];
            uint8_t w   = i386_val_width(inst->ty);
            bool is_s   = (inst->op == PIR_OP_DIV_S || inst->op == PIR_OP_REM_S);
            bool is_rem = (inst->op == PIR_OP_REM_S || inst->op == PIR_OP_REM_U);
            bool trap_z = ((inst->flags & PIR_FLAG_UNSAFE) == 0u);
            bool trap_o = is_s && trap_z && ((inst->flags & PIR_FLAG_WRAP) == 0u);
            MVReg lhs   = mat_ext(c, &inst->operands[0], w, is_s, loc);
            MVReg rhs   = mat_ext(c, &inst->operands[1], w, is_s, loc);

            if (trap_z) {
                MInst tz = minst_make(MI_X64_TEST_RR, 4u, loc);
                tz.op_count = 2u; tz.ops[0] = mop_vreg_use(rhs); tz.ops[1] = mop_vreg_use(rhs);
                emit(c, tz);
                emit_trap_if_cc(c, MCOND_EQ, loc);
            }

            if (is_s) {
                /* Signed INT_MIN / -1: trap if trap_o, else wrap (INT_MIN for div, 0 for rem). */
                uint32_t min_v = (w == 1u) ? 0xFFFFFF80u : (w == 2u) ? 0xFFFF8000u : 0x80000000u;
                uint32_t b_chk_m1 = mfunc_new_block(c->mf, NULL);
                uint32_t b_ovf    = mfunc_new_block(c->mf, NULL);
                uint32_t b_do     = mfunc_new_block(c->mf, NULL);
                uint32_t b_end    = mfunc_new_block(c->mf, NULL);

                MVReg vmin = new_gp(c); emit_mov_ri(c, vmin, min_v, loc);
                MInst c1 = minst_make(MI_X64_CMP_RR, 4u, loc);
                c1.op_count = 2u; c1.ops[0] = mop_vreg_use(lhs); c1.ops[1] = mop_vreg_use(vmin);
                emit(c, c1);
                MInst je1 = minst_make(MI_X64_JCC, 4u, loc);
                je1.op_count = 2u; je1.ops[0] = mop_cond(MCOND_EQ); je1.ops[1] = mop_block(b_chk_m1);
                emit(c, je1);
                MInst jd1 = minst_make(MI_X64_JMP, 4u, loc); jd1.op_count = 1u; jd1.ops[0] = mop_block(b_do);
                emit(c, jd1);
                mfunc_add_edge(c->mf, c->cur_mblk, b_chk_m1);
                mfunc_add_edge(c->mf, c->cur_mblk, b_do);

                c->cur_mblk = b_chk_m1;
                MInst c2 = minst_make(MI_X64_CMP_RI, 4u, loc);
                c2.op_count = 2u; c2.ops[0] = mop_vreg_use(rhs); c2.ops[1] = mop_imm(-1);
                emit(c, c2);
                MInst je2 = minst_make(MI_X64_JCC, 4u, loc);
                je2.op_count = 2u; je2.ops[0] = mop_cond(MCOND_EQ); je2.ops[1] = mop_block(b_ovf);
                emit(c, je2);
                MInst jd2 = minst_make(MI_X64_JMP, 4u, loc); jd2.op_count = 1u; jd2.ops[0] = mop_block(b_do);
                emit(c, jd2);
                mfunc_add_edge(c->mf, b_chk_m1, b_ovf);
                mfunc_add_edge(c->mf, b_chk_m1, b_do);

                c->cur_mblk = b_ovf;
                if (trap_o) {
                    emit(c, minst_make(MI_X64_UD2, 4u, loc));
                } else {
                    emit_mov_ri(c, dst, is_rem ? 0u : min_v, loc);
                    MInst jw = minst_make(MI_X64_JMP, 4u, loc); jw.op_count = 1u; jw.ops[0] = mop_block(b_end);
                    emit(c, jw);
                    mfunc_add_edge(c->mf, b_ovf, b_end);
                }

                c->cur_mblk = b_do;
                MInst c_ax = minst_make(MI_COPY, 4u, loc);
                c_ax.op_count = 2u; c_ax.ops[0] = mop_preg_def(X64_RAX); c_ax.ops[1] = mop_vreg_use(lhs);
                emit(c, c_ax);
                MInst cdq = minst_make(MI_X64_CQO, 4u, loc); /* cdq: edx:eax = sext(eax) */
                cdq.op_count = 2u; cdq.ops[0] = mop_preg_def(X64_RDX); cdq.ops[1] = mop_preg_use(X64_RAX);
                emit(c, cdq);
                MInst idv = minst_make(MI_X64_IDIV, 4u, loc);
                idv.op_count = 3u;
                idv.ops[0] = mop_preg_defuse(X64_RAX);
                idv.ops[1] = mop_preg_defuse(X64_RDX);
                idv.ops[2] = mop_vreg_use(rhs);
                emit(c, idv);
                MInst cr = minst_make(MI_COPY, 4u, loc);
                cr.op_count = 2u;
                cr.ops[0] = mop_vreg_def(dst);
                cr.ops[1] = mop_preg_use(is_rem ? X64_RDX : X64_RAX);
                emit(c, cr);
                MInst je = minst_make(MI_X64_JMP, 4u, loc); je.op_count = 1u; je.ops[0] = mop_block(b_end);
                emit(c, je);
                mfunc_add_edge(c->mf, b_do, b_end);

                c->cur_mblk = b_end;
                return;
            }

            /* Unsigned division/remainder. */
            MInst c_ax = minst_make(MI_COPY, 4u, loc);
            c_ax.op_count = 2u; c_ax.ops[0] = mop_preg_def(X64_RAX); c_ax.ops[1] = mop_vreg_use(lhs);
            emit(c, c_ax);
            MInst zdx = minst_make(MI_X64_MOV_RI, 4u, loc);
            zdx.op_count = 2u; zdx.ops[0] = mop_preg_def(X64_RDX); zdx.ops[1] = mop_imm(0);
            emit(c, zdx);
            MInst dv = minst_make(MI_X64_DIV, 4u, loc);
            dv.op_count = 3u;
            dv.ops[0] = mop_preg_defuse(X64_RAX);
            dv.ops[1] = mop_preg_defuse(X64_RDX);
            dv.ops[2] = mop_vreg_use(rhs);
            emit(c, dv);
            MInst cr = minst_make(MI_COPY, 4u, loc);
            cr.op_count = 2u;
            cr.ops[0] = mop_vreg_def(dst);
            cr.ops[1] = mop_preg_use(is_rem ? X64_RDX : X64_RAX);
            emit(c, cr);
            return;
        }

        case PIR_OP_AND:
        case PIR_OP_OR:
        case PIR_OP_XOR: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg lhs = mat_op(c, &inst->operands[0], loc);
            emit_copy(c, dst, lhs, 4u, loc);
            if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                MOpcode op = (inst->op == PIR_OP_AND) ? MI_X64_AND_RI
                           : (inst->op == PIR_OP_OR)  ? MI_X64_OR_RI : MI_X64_XOR_RI;
                MInst al = minst_make(op, 4u, loc);
                al.op_count = 2u; al.ops[0] = mop_vreg_defuse(dst);
                al.ops[1] = mop_imm((int64_t)(int32_t)eval_imm_u32(&inst->operands[1]));
                emit(c, al);
            } else {
                MVReg rhs = mat_op(c, &inst->operands[1], loc);
                MOpcode op = (inst->op == PIR_OP_AND) ? MI_X64_AND_RR
                           : (inst->op == PIR_OP_OR)  ? MI_X64_OR_RR : MI_X64_XOR_RR;
                MInst al = minst_make(op, 4u, loc);
                al.op_count = 2u; al.ops[0] = mop_vreg_defuse(dst); al.ops[1] = mop_vreg_use(rhs);
                emit(c, al);
            }
            return;
        }

        case PIR_OP_SHL:
        case PIR_OP_SHR:
        case PIR_OP_SAR: {
            MVReg dst  = c->val_vreg[inst->results[0]];
            uint8_t w  = i386_val_width(inst->ty);
            uint32_t bw = (uint32_t)w * 8u;
            bool is_sar = (inst->op == PIR_OP_SAR);
            bool trap_sh = ((inst->flags & PIR_FLAG_TRAP) != 0u);
            MVReg lhs  = (inst->op == PIR_OP_SHL) ? mat_op(c, &inst->operands[0], loc)
                                                  : mat_ext(c, &inst->operands[0], w, is_sar, loc);
            MVReg amt  = mat_ext(c, &inst->operands[1], w, false, loc);

            if (trap_sh) {
                MInst cm = minst_make(MI_X64_CMP_RI, 4u, loc);
                cm.op_count = 2u; cm.ops[0] = mop_vreg_use(amt); cm.ops[1] = mop_imm((int64_t)bw);
                emit(c, cm);
                emit_trap_if_cc(c, MCOND_CS, loc);
            }

            if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                uint32_t s = eval_imm_u32(&inst->operands[1]) & (bw - 1u);
                emit_copy(c, dst, lhs, 4u, loc);
                if (s != 0u) {
                    MOpcode op = (inst->op == PIR_OP_SHL) ? MI_X64_SHL_RI
                               : (inst->op == PIR_OP_SHR) ? MI_X64_SHR_RI : MI_X64_SAR_RI;
                    MInst sh = minst_make(op, 4u, loc);
                    sh.op_count = 2u; sh.ops[0] = mop_vreg_defuse(dst); sh.ops[1] = mop_imm((int64_t)s);
                    emit(c, sh);
                }
                return;
            }

            MVReg sm = amt;
            if (w < 4u) {
                sm = new_gp(c);
                emit_copy(c, sm, amt, 4u, loc);
                MInst mk = minst_make(MI_X64_AND_RI, 4u, loc);
                mk.op_count = 2u; mk.ops[0] = mop_vreg_defuse(sm); mk.ops[1] = mop_imm((int64_t)(bw - 1u));
                emit(c, mk);
            }

            emit_copy(c, dst, lhs, 4u, loc);
            MInst c_cx = minst_make(MI_COPY, 4u, loc);
            c_cx.op_count = 2u; c_cx.ops[0] = mop_preg_def(X64_RCX); c_cx.ops[1] = mop_vreg_use(sm);
            emit(c, c_cx);

            MOpcode op = (inst->op == PIR_OP_SHL) ? MI_X64_SHL_CL
                       : (inst->op == PIR_OP_SHR) ? MI_X64_SHR_CL : MI_X64_SAR_CL;
            MInst sh = minst_make(op, 4u, loc);
            sh.op_count = 2u; sh.ops[0] = mop_vreg_defuse(dst); sh.ops[1] = mop_preg_use(X64_RCX);
            emit(c, sh);
            return;
        }

        case PIR_OP_CLZ:
        case PIR_OP_CTZ: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t w = i386_val_width(inst->ty);
            uint32_t bw = (uint32_t)w * 8u;
            MVReg src = mat_ext(c, &inst->operands[0], w, false, loc);

            uint32_t b_z   = mfunc_new_block(c->mf, NULL);
            uint32_t b_nz  = mfunc_new_block(c->mf, NULL);
            uint32_t b_end = mfunc_new_block(c->mf, NULL);

            MInst ts = minst_make(MI_X64_TEST_RR, 4u, loc);
            ts.op_count = 2u; ts.ops[0] = mop_vreg_use(src); ts.ops[1] = mop_vreg_use(src);
            emit(c, ts);
            MInst jz = minst_make(MI_X64_JCC, 4u, loc);
            jz.op_count = 2u; jz.ops[0] = mop_cond(MCOND_EQ); jz.ops[1] = mop_block(b_z);
            emit(c, jz);
            MInst jn = minst_make(MI_X64_JMP, 4u, loc); jn.op_count = 1u; jn.ops[0] = mop_block(b_nz);
            emit(c, jn);
            mfunc_add_edge(c->mf, c->cur_mblk, b_z);
            mfunc_add_edge(c->mf, c->cur_mblk, b_nz);

            c->cur_mblk = b_z;
            emit_mov_ri(c, dst, bw, loc);
            MInst je0 = minst_make(MI_X64_JMP, 4u, loc); je0.op_count = 1u; je0.ops[0] = mop_block(b_end);
            emit(c, je0);
            mfunc_add_edge(c->mf, b_z, b_end);

            c->cur_mblk = b_nz;
            MInst bs = minst_make(inst->op == PIR_OP_CLZ ? MI_X64_BSR : MI_X64_BSF, 4u, loc);
            bs.op_count = 2u; bs.ops[0] = mop_vreg_def(dst); bs.ops[1] = mop_vreg_use(src);
            emit(c, bs);
            if (inst->op == PIR_OP_CLZ) {
                MInst xr = minst_make(MI_X64_XOR_RI, 4u, loc);
                xr.op_count = 2u; xr.ops[0] = mop_vreg_defuse(dst); xr.ops[1] = mop_imm(31);
                emit(c, xr);
                if (w < 4u) {
                    MInst sb = minst_make(MI_X64_SUB_RI, 4u, loc);
                    sb.op_count = 2u; sb.ops[0] = mop_vreg_defuse(dst); sb.ops[1] = mop_imm((int64_t)(32u - bw));
                    emit(c, sb);
                }
            }
            MInst je1 = minst_make(MI_X64_JMP, 4u, loc); je1.op_count = 1u; je1.ops[0] = mop_block(b_end);
            emit(c, je1);
            mfunc_add_edge(c->mf, b_nz, b_end);

            c->cur_mblk = b_end;
            return;
        }

        case PIR_OP_POPCNT: {
            /* SWAR 32-bit popcnt (requires no SSE4.2 POPCNT instruction). */
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t w = i386_val_width(inst->ty);
            MVReg x   = new_gp(c);
            MVReg src = mat_ext(c, &inst->operands[0], w, false, loc);
            emit_copy(c, x, src, 4u, loc);

            MVReg t1 = new_gp(c);
            emit_copy(c, t1, x, 4u, loc);
            MInst s1 = minst_make(MI_X64_SHR_RI, 4u, loc); s1.op_count = 2u; s1.ops[0] = mop_vreg_defuse(t1); s1.ops[1] = mop_imm(1); emit(c, s1);
            MInst a1 = minst_make(MI_X64_AND_RI, 4u, loc); a1.op_count = 2u; a1.ops[0] = mop_vreg_defuse(t1); a1.ops[1] = mop_imm(0x55555555); emit(c, a1);
            MInst b1 = minst_make(MI_X64_SUB_RR, 4u, loc); b1.op_count = 2u; b1.ops[0] = mop_vreg_defuse(x);  b1.ops[1] = mop_vreg_use(t1); emit(c, b1);

            MVReg t2 = new_gp(c);
            emit_copy(c, t2, x, 4u, loc);
            MInst s2 = minst_make(MI_X64_SHR_RI, 4u, loc); s2.op_count = 2u; s2.ops[0] = mop_vreg_defuse(t2); s2.ops[1] = mop_imm(2); emit(c, s2);
            MInst a2 = minst_make(MI_X64_AND_RI, 4u, loc); a2.op_count = 2u; a2.ops[0] = mop_vreg_defuse(t2); a2.ops[1] = mop_imm(0x33333333); emit(c, a2);
            MInst a3 = minst_make(MI_X64_AND_RI, 4u, loc); a3.op_count = 2u; a3.ops[0] = mop_vreg_defuse(x);  a3.ops[1] = mop_imm(0x33333333); emit(c, a3);
            MInst b2 = minst_make(MI_X64_ADD_RR, 4u, loc); b2.op_count = 2u; b2.ops[0] = mop_vreg_defuse(x);  b2.ops[1] = mop_vreg_use(t2); emit(c, b2);

            MVReg t3 = new_gp(c);
            emit_copy(c, t3, x, 4u, loc);
            MInst s3 = minst_make(MI_X64_SHR_RI, 4u, loc); s3.op_count = 2u; s3.ops[0] = mop_vreg_defuse(t3); s3.ops[1] = mop_imm(4); emit(c, s3);
            MInst b3 = minst_make(MI_X64_ADD_RR, 4u, loc); b3.op_count = 2u; b3.ops[0] = mop_vreg_defuse(x);  b3.ops[1] = mop_vreg_use(t3); emit(c, b3);
            MInst a4 = minst_make(MI_X64_AND_RI, 4u, loc); a4.op_count = 2u; a4.ops[0] = mop_vreg_defuse(x);  a4.ops[1] = mop_imm(0x0F0F0F0F); emit(c, a4);

            MVReg ml = new_gp(c); emit_mov_ri(c, ml, 0x01010101u, loc);
            MInst im = minst_make(MI_X64_IMUL_RR, 4u, loc); im.op_count = 2u; im.ops[0] = mop_vreg_defuse(x); im.ops[1] = mop_vreg_use(ml); emit(c, im);
            MInst s4 = minst_make(MI_X64_SHR_RI, 4u, loc); s4.op_count = 2u; s4.ops[0] = mop_vreg_defuse(x); s4.ops[1] = mop_imm(24); emit(c, s4);
            emit_copy(c, dst, x, 4u, loc);
            return;
        }

        case PIR_OP_BSWAP: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t w = i386_val_width(inst->ty);
            MVReg src = mat_op(c, &inst->operands[0], loc);
            emit_copy(c, dst, src, 4u, loc);
            if (w == 4u) {
                MInst bs = minst_make(MI_X64_BSWAP, 4u, loc);
                bs.op_count = 1u; bs.ops[0] = mop_vreg_defuse(dst);
                emit(c, bs);
            } else if (w == 2u) {
                MInst bs = minst_make(MI_X64_BSWAP, 4u, loc);
                bs.op_count = 1u; bs.ops[0] = mop_vreg_defuse(dst);
                emit(c, bs);
                MInst sh = minst_make(MI_X64_SHR_RI, 4u, loc);
                sh.op_count = 2u; sh.ops[0] = mop_vreg_defuse(dst); sh.ops[1] = mop_imm(16);
                emit(c, sh);
            }
            return;
        }

        case PIR_OP_ZEXT:
        case PIR_OP_SEXT: {
            MVReg dst  = c->val_vreg[inst->results[0]];
            uint8_t sw = i386_val_width(inst->operands[0].type);
            MVReg src  = mat_op(c, &inst->operands[0], loc);
            emit_ext32(c, dst, src, sw, inst->op == PIR_OP_SEXT, loc);
            return;
        }

        case PIR_OP_TRUNC:
        case PIR_OP_PTRTOINT:
        case PIR_OP_INTTOPTR: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg src = mat_op(c, &inst->operands[0], loc);
            emit_copy(c, dst, src, 4u, loc);
            return;
        }

        case PIR_OP_BITCAST: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg src = mat_op(c, &inst->operands[0], loc);
            bool d_fp = i386_is_fp_type(inst->ty);
            bool s_fp = i386_is_fp_type(inst->operands[0].type);
            if (d_fp && !s_fp) {
                MInst m = minst_make(MI_X64_MOV_G2X, 4u, loc);
                m.op_count = 2u; m.ops[0] = mop_vreg_def(dst); m.ops[1] = mop_vreg_use(src);
                emit(c, m);
            } else if (!d_fp && s_fp) {
                MInst m = minst_make(MI_X64_MOV_X2G, 4u, loc);
                m.op_count = 2u; m.ops[0] = mop_vreg_def(dst); m.ops[1] = mop_vreg_use(src);
                emit(c, m);
            } else {
                emit_copy(c, dst, src, d_fp ? i386_val_width(inst->ty) : 4u, loc);
            }
            return;
        }

        case PIR_OP_FADD:
        case PIR_OP_FSUB:
        case PIR_OP_FMUL:
        case PIR_OP_FDIV: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t w = i386_val_width(inst->ty);
            MVReg lhs = mat_op(c, &inst->operands[0], loc);
            MVReg rhs = mat_op(c, &inst->operands[1], loc);
            emit_copy(c, dst, lhs, w, loc);
            MOpcode op = (inst->op == PIR_OP_FADD) ? (w == 4u ? MI_X64_ADDSS : MI_X64_ADDSD)
                       : (inst->op == PIR_OP_FSUB) ? (w == 4u ? MI_X64_SUBSS : MI_X64_SUBSD)
                       : (inst->op == PIR_OP_FMUL) ? (w == 4u ? MI_X64_MULSS : MI_X64_MULSD)
                                                   : (w == 4u ? MI_X64_DIVSS : MI_X64_DIVSD);
            MInst fm = minst_make(op, w, loc);
            fm.op_count = 2u; fm.ops[0] = mop_vreg_defuse(dst); fm.ops[1] = mop_vreg_use(rhs);
            emit(c, fm);
            return;
        }

        case PIR_OP_FNEG: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t w = i386_val_width(inst->ty);
            MVReg src = mat_op(c, &inst->operands[0], loc);
            MVReg sgn = new_fp(c, w);
            emit_fp_imm(c, sgn, (w == 4u) ? UINT64_C(0x80000000) : UINT64_C(0x8000000000000000), w, loc);
            emit_copy(c, dst, src, w, loc);
            MInst xr = minst_make(MI_X64_PXOR, w, loc);
            xr.op_count = 2u; xr.ops[0] = mop_vreg_defuse(dst); xr.ops[1] = mop_vreg_use(sgn);
            emit(c, xr);
            return;
        }

        case PIR_OP_FPEXT: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg src = mat_op(c, &inst->operands[0], loc);
            MInst cv = minst_make(MI_X64_CVTSS2SD, 8u, loc);
            cv.op_count = 2u; cv.ops[0] = mop_vreg_def(dst); cv.ops[1] = mop_vreg_use(src);
            emit(c, cv);
            return;
        }

        case PIR_OP_FPTRUNC: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg src = mat_op(c, &inst->operands[0], loc);
            MInst cv = minst_make(MI_X64_CVTSD2SS, 4u, loc);
            cv.op_count = 2u; cv.ops[0] = mop_vreg_def(dst); cv.ops[1] = mop_vreg_use(src);
            emit(c, cv);
            return;
        }

        case PIR_OP_SITOFP: {
            MVReg dst  = c->val_vreg[inst->results[0]];
            uint8_t dw = i386_val_width(inst->ty);
            uint8_t sw = i386_val_width(inst->operands[0].type);
            MVReg src  = mat_ext(c, &inst->operands[0], sw, true, loc);
            MInst cv = minst_make(dw == 4u ? MI_X64_CVTSI2SS : MI_X64_CVTSI2SD, 4u, loc);
            cv.op_count = 2u; cv.ops[0] = mop_vreg_def(dst); cv.ops[1] = mop_vreg_use(src);
            emit(c, cv);
            return;
        }

        case PIR_OP_UITOFP: {
            MVReg dst  = c->val_vreg[inst->results[0]];
            uint8_t dw = i386_val_width(inst->ty);
            uint8_t sw = i386_val_width(inst->operands[0].type);
            MVReg src  = mat_ext(c, &inst->operands[0], sw, false, loc);
            if (sw < 4u) {
                MInst cv = minst_make(dw == 4u ? MI_X64_CVTSI2SS : MI_X64_CVTSI2SD, 4u, loc);
                cv.op_count = 2u; cv.ops[0] = mop_vreg_def(dst); cv.ops[1] = mop_vreg_use(src);
                emit(c, cv);
                return;
            }
            /* Exact u32 -> f64 (and single-rounding u32 -> f32 via f64):
             * cvtsi2sd(src); if (src <s 0) res += 2^32. */
            MVReg fd = (dw == 8u) ? dst : new_fp(c, 8u);
            MInst cv = minst_make(MI_X64_CVTSI2SD, 4u, loc);
            cv.op_count = 2u; cv.ops[0] = mop_vreg_def(fd); cv.ops[1] = mop_vreg_use(src);
            emit(c, cv);

            uint32_t b_fix = mfunc_new_block(c->mf, NULL);
            uint32_t b_end = mfunc_new_block(c->mf, NULL);
            MInst ts = minst_make(MI_X64_TEST_RR, 4u, loc);
            ts.op_count = 2u; ts.ops[0] = mop_vreg_use(src); ts.ops[1] = mop_vreg_use(src);
            emit(c, ts);
            MInst jns = minst_make(MI_X64_JCC, 4u, loc);
            jns.op_count = 2u; jns.ops[0] = mop_cond(MCOND_PL); jns.ops[1] = mop_block(b_end);
            emit(c, jns);
            MInst jf = minst_make(MI_X64_JMP, 4u, loc); jf.op_count = 1u; jf.ops[0] = mop_block(b_fix);
            emit(c, jf);
            mfunc_add_edge(c->mf, c->cur_mblk, b_end);
            mfunc_add_edge(c->mf, c->cur_mblk, b_fix);

            c->cur_mblk = b_fix;
            double two32 = 4294967296.0;
            uint64_t t32_bits = 0u;
            memcpy(&t32_bits, &two32, 8u);
            MVReg c32 = new_fp(c, 8u); emit_fp_imm(c, c32, t32_bits, 8u, loc);
            MInst ad = minst_make(MI_X64_ADDSD, 8u, loc);
            ad.op_count = 2u; ad.ops[0] = mop_vreg_defuse(fd); ad.ops[1] = mop_vreg_use(c32);
            emit(c, ad);
            MInst je = minst_make(MI_X64_JMP, 4u, loc); je.op_count = 1u; je.ops[0] = mop_block(b_end);
            emit(c, je);
            mfunc_add_edge(c->mf, b_fix, b_end);

            c->cur_mblk = b_end;
            if (dw == 4u) {
                MInst tr = minst_make(MI_X64_CVTSD2SS, 4u, loc);
                tr.op_count = 2u; tr.ops[0] = mop_vreg_def(dst); tr.ops[1] = mop_vreg_use(fd);
                emit(c, tr);
            }
            return;
        }

        case PIR_OP_FPTOSI:
            emit_fptosi(c, inst);
            return;

        case PIR_OP_FPTOUI:
            emit_fptoui(c, inst);
            return;

        case PIR_OP_CMP_EQ: case PIR_OP_CMP_NE:
        case PIR_OP_CMP_LT_S: case PIR_OP_CMP_LE_S: case PIR_OP_CMP_GT_S: case PIR_OP_CMP_GE_S:
        case PIR_OP_CMP_LT_U: case PIR_OP_CMP_LE_U: case PIR_OP_CMP_GT_U: case PIR_OP_CMP_GE_U: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t w = i386_val_width(inst->ty);
            bool is_s = (inst->op == PIR_OP_CMP_LT_S || inst->op == PIR_OP_CMP_LE_S ||
                         inst->op == PIR_OP_CMP_GT_S || inst->op == PIR_OP_CMP_GE_S);
            MVReg lhs = mat_ext(c, &inst->operands[0], w, is_s, loc);
            MVReg rhs = mat_ext(c, &inst->operands[1], w, is_s, loc);
            MInst cm = minst_make(MI_X64_CMP_RR, 4u, loc);
            cm.op_count = 2u; cm.ops[0] = mop_vreg_use(lhs); cm.ops[1] = mop_vreg_use(rhs);
            emit(c, cm);
            MCond cc = (inst->op == PIR_OP_CMP_EQ)   ? MCOND_EQ
                     : (inst->op == PIR_OP_CMP_NE)   ? MCOND_NE
                     : (inst->op == PIR_OP_CMP_LT_S) ? MCOND_LT
                     : (inst->op == PIR_OP_CMP_LE_S) ? MCOND_LE
                     : (inst->op == PIR_OP_CMP_GT_S) ? MCOND_GT
                     : (inst->op == PIR_OP_CMP_GE_S) ? MCOND_GE
                     : (inst->op == PIR_OP_CMP_LT_U) ? MCOND_CC
                     : (inst->op == PIR_OP_CMP_LE_U) ? MCOND_LS
                     : (inst->op == PIR_OP_CMP_GT_U) ? MCOND_HI : MCOND_CS;
            emit_setcc_to(c, dst, cc, loc);
            return;
        }

        case PIR_OP_FCMP_OEQ: case PIR_OP_FCMP_ONE:
        case PIR_OP_FCMP_OLT: case PIR_OP_FCMP_OLE: case PIR_OP_FCMP_OGT: case PIR_OP_FCMP_OGE:
        case PIR_OP_FCMP_UEQ: case PIR_OP_FCMP_UNE:
        case PIR_OP_FCMP_ULT: case PIR_OP_FCMP_ULE: case PIR_OP_FCMP_UGT: case PIR_OP_FCMP_UGE: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t fw = i386_val_width(inst->ty);
            MVReg lhs = mat_op(c, &inst->operands[0], loc);
            MVReg rhs = mat_op(c, &inst->operands[1], loc);
            MOpcode uco = (fw == 4u) ? MI_X64_UCOMISS : MI_X64_UCOMISD;
            bool swap = (inst->op == PIR_OP_FCMP_OLT || inst->op == PIR_OP_FCMP_OLE ||
                         inst->op == PIR_OP_FCMP_UGT || inst->op == PIR_OP_FCMP_UGE);
            MInst uc = minst_make(uco, fw, loc);
            uc.op_count = 2u;
            uc.ops[0] = mop_vreg_use(swap ? rhs : lhs);
            uc.ops[1] = mop_vreg_use(swap ? lhs : rhs);
            emit(c, uc);

            if (inst->op == PIR_OP_FCMP_OEQ) {
                MVReg t1 = new_gp(c), t2 = new_gp(c);
                emit_setcc_to(c, t1, MCOND_EQ, loc);
                emit_setcc_to(c, t2, MCOND_NP, loc); /* setnp */
                emit_copy(c, dst, t1, 4u, loc);
                MInst an = minst_make(MI_X64_AND_RR, 4u, loc);
                an.op_count = 2u; an.ops[0] = mop_vreg_defuse(dst); an.ops[1] = mop_vreg_use(t2);
                emit(c, an);
            } else if (inst->op == PIR_OP_FCMP_UNE) {
                MVReg t1 = new_gp(c), t2 = new_gp(c);
                emit_setcc_to(c, t1, MCOND_NE, loc);
                emit_setcc_to(c, t2, MCOND_P, loc); /* setp */
                emit_copy(c, dst, t1, 4u, loc);
                MInst o = minst_make(MI_X64_OR_RR, 4u, loc);
                o.op_count = 2u; o.ops[0] = mop_vreg_defuse(dst); o.ops[1] = mop_vreg_use(t2);
                emit(c, o);
            } else {
                MCond cc = (inst->op == PIR_OP_FCMP_ONE) ? MCOND_NE
                         : (inst->op == PIR_OP_FCMP_OGT || inst->op == PIR_OP_FCMP_OLT) ? MCOND_HI
                         : (inst->op == PIR_OP_FCMP_OGE || inst->op == PIR_OP_FCMP_OLE) ? MCOND_CS
                         : (inst->op == PIR_OP_FCMP_UEQ) ? MCOND_EQ
                         : (inst->op == PIR_OP_FCMP_ULT || inst->op == PIR_OP_FCMP_UGT) ? MCOND_CC
                                                                                         : MCOND_LS;
                emit_setcc_to(c, dst, cc, loc);
            }
            return;
        }

        case PIR_OP_SELECT: {
            MVReg dst  = c->val_vreg[inst->results[0]];
            MVReg cond = mat_ext(c, &inst->operands[0], 1u, false, loc);
            MVReg tv   = mat_op(c, &inst->operands[1], loc);
            MVReg fv   = mat_op(c, &inst->operands[2], loc);
            if (i386_is_fp_type(inst->ty)) {
                emit_select_fp(c, dst, cond, tv, fv, i386_val_width(inst->ty), loc);
            } else {
                emit_copy(c, dst, fv, 4u, loc);
                MInst ts = minst_make(MI_X64_TEST_RR, 4u, loc);
                ts.op_count = 2u; ts.ops[0] = mop_vreg_use(cond); ts.ops[1] = mop_vreg_use(cond);
                emit(c, ts);
                MInst cm = minst_make(MI_X64_CMOVCC, 4u, loc);
                cm.op_count = 3u;
                cm.ops[0] = mop_vreg_defuse(dst);
                cm.ops[1] = mop_vreg_use(tv);
                cm.ops[2] = mop_cond(MCOND_NE);
                emit(c, cm);
            }
            return;
        }

        case PIR_OP_VA_START: {
            MVReg ap = mat_op(c, &inst->operands[0], loc);
            MInst va = minst_make(MI_VA_START, 4u, loc);
            va.op_count = 1u; va.ops[0] = mop_vreg_use(ap);
            emit(c, va);
            return;
        }

        case PIR_OP_VA_END:
            return;

        case PIR_OP_CALL:
        case PIR_OP_CALL_INDIRECT:
            emit_call_inst(c, inst);
            return;

        case PIR_OP_JMP: {
            emit_branch_pcopy(c, &inst->targets[0], loc);
            uint32_t tb = c->blk_map[inst->targets[0].target];
            MInst j = minst_make(MI_X64_JMP, 4u, loc);
            j.op_count = 1u; j.ops[0] = mop_block(tb);
            emit(c, j);
            mfunc_add_edge(c->mf, c->cur_mblk, tb);
            return;
        }

        case PIR_OP_BR: {
            MVReg cond = mat_ext(c, &inst->operands[0], 1u, false, loc);
            uint32_t t_mb = c->blk_map[inst->targets[0].target];
            uint32_t f_mb = c->blk_map[inst->targets[1].target];

            bool t_has_args = (inst->targets[0].arg_count > 0u);
            bool f_has_args = (inst->targets[1].arg_count > 0u);
            uint32_t t_tramp = t_has_args ? mfunc_new_block(c->mf, NULL) : t_mb;
            uint32_t f_tramp = f_has_args ? mfunc_new_block(c->mf, NULL) : f_mb;

            MInst ts = minst_make(MI_X64_TEST_RR, 4u, loc);
            ts.op_count = 2u; ts.ops[0] = mop_vreg_use(cond); ts.ops[1] = mop_vreg_use(cond);
            emit(c, ts);
            MInst jc = minst_make(MI_X64_JCC, 4u, loc);
            jc.op_count = 2u; jc.ops[0] = mop_cond(MCOND_NE); jc.ops[1] = mop_block(t_tramp);
            emit(c, jc);
            MInst jf = minst_make(MI_X64_JMP, 4u, loc);
            jf.op_count = 1u; jf.ops[0] = mop_block(f_tramp);
            emit(c, jf);
            mfunc_add_edge(c->mf, c->cur_mblk, t_tramp);
            mfunc_add_edge(c->mf, c->cur_mblk, f_tramp);

            if (t_has_args) {
                c->cur_mblk = t_tramp;
                emit_branch_pcopy(c, &inst->targets[0], loc);
                MInst jt = minst_make(MI_X64_JMP, 4u, loc); jt.op_count = 1u; jt.ops[0] = mop_block(t_mb);
                emit(c, jt);
                mfunc_add_edge(c->mf, t_tramp, t_mb);
            }
            if (f_has_args) {
                c->cur_mblk = f_tramp;
                emit_branch_pcopy(c, &inst->targets[1], loc);
                MInst j2 = minst_make(MI_X64_JMP, 4u, loc); j2.op_count = 1u; j2.ops[0] = mop_block(f_mb);
                emit(c, j2);
                mfunc_add_edge(c->mf, f_tramp, f_mb);
            }
            return;
        }

        case PIR_OP_SWITCH: {
            uint8_t w = i386_val_width(inst->ty);
            MVReg val = mat_ext(c, &inst->operands[0], w, true, loc);
            uint32_t def_mb = c->blk_map[inst->targets[0].target];
            if (inst->targets[0].arg_count > 0u) {
                uint32_t tr = mfunc_new_block(c->mf, NULL);
                uint32_t saved = c->cur_mblk;
                c->cur_mblk = tr;
                emit_branch_pcopy(c, &inst->targets[0], loc);
                MInst jd = minst_make(MI_X64_JMP, 4u, loc); jd.op_count = 1u; jd.ops[0] = mop_block(def_mb);
                emit(c, jd);
                mfunc_add_edge(c->mf, tr, def_mb);
                c->cur_mblk = saved;
                def_mb = tr;
            }

            uint32_t ncases = inst->switch_case_count;
            if (ncases == 0u) {
                MInst jd = minst_make(MI_X64_JMP, 4u, loc); jd.op_count = 1u; jd.ops[0] = mop_block(def_mb);
                emit(c, jd);
                mfunc_add_edge(c->mf, c->cur_mblk, def_mb);
                return;
            }

            int64_t min_v = INT64_MAX, max_v = INT64_MIN;
            for (uint32_t k = 0u; k < ncases; ++k) {
                int64_t cv = inst->switch_cases[k].is_negative
                             ? -(int64_t)inst->switch_cases[k].case_lo
                             : (int64_t)(int32_t)inst->switch_cases[k].case_lo;
                if (cv < min_v) min_v = cv;
                if (cv > max_v) max_v = cv;
            }
            uint64_t span = (uint64_t)(max_v - min_v) + 1u;
            if (ncases >= 4u && span <= 256u && span <= (uint64_t)ncases * 4u) {
                uint32_t *tgts = (uint32_t *)malloc((size_t)span * sizeof(uint32_t));
                if (!tgts) abort();
                for (uint64_t s = 0u; s < span; ++s) tgts[s] = def_mb;
                for (uint32_t k = 0u; k < ncases; ++k) {
                    int64_t cv = inst->switch_cases[k].is_negative
                                 ? -(int64_t)inst->switch_cases[k].case_lo
                                 : (int64_t)(int32_t)inst->switch_cases[k].case_lo;
                    uint32_t cb = c->blk_map[inst->switch_cases[k].target.target];
                    if (inst->switch_cases[k].target.arg_count > 0u) {
                        uint32_t tr = mfunc_new_block(c->mf, NULL);
                        uint32_t saved = c->cur_mblk;
                        c->cur_mblk = tr;
                        emit_branch_pcopy(c, &inst->switch_cases[k].target, loc);
                        MInst jc = minst_make(MI_X64_JMP, 4u, loc); jc.op_count = 1u; jc.ops[0] = mop_block(cb);
                        emit(c, jc);
                        mfunc_add_edge(c->mf, tr, cb);
                        c->cur_mblk = saved;
                        cb = tr;
                    }
                    tgts[(uint64_t)(cv - min_v)] = cb;
                }

                MVReg idx = new_gp(c);
                emit_copy(c, idx, val, 4u, loc);
                if (min_v != 0) {
                    MInst sb = minst_make(MI_X64_SUB_RI, 4u, loc);
                    sb.op_count = 2u; sb.ops[0] = mop_vreg_defuse(idx); sb.ops[1] = mop_imm(min_v);
                    emit(c, sb);
                }
                uint32_t jtid = mfunc_add_jtable(c->mf, min_v, (uint32_t)span, tgts, def_mb);
                MInst sw = minst_make(MI_X64_SWITCH_TBL, 4u, loc);
                sw.op_count = 2u; sw.ops[0] = mop_vreg_use(idx); sw.ops[1] = mop_jtable(jtid);
                emit(c, sw);

                mfunc_add_edge(c->mf, c->cur_mblk, def_mb);
                for (uint64_t s = 0u; s < span; ++s) {
                    if (tgts[s] != def_mb) mfunc_add_edge(c->mf, c->cur_mblk, tgts[s]);
                }
                free(tgts);
                return;
            }

            /* Sparse compare-and-branch chain. */
            for (uint32_t k = 0u; k < ncases; ++k) {
                int64_t cv = inst->switch_cases[k].is_negative
                             ? -(int64_t)inst->switch_cases[k].case_lo
                             : (int64_t)(int32_t)inst->switch_cases[k].case_lo;
                uint32_t cb = c->blk_map[inst->switch_cases[k].target.target];
                if (inst->switch_cases[k].target.arg_count > 0u) {
                    uint32_t tr = mfunc_new_block(c->mf, NULL);
                    uint32_t saved = c->cur_mblk;
                    c->cur_mblk = tr;
                    emit_branch_pcopy(c, &inst->switch_cases[k].target, loc);
                    MInst jc = minst_make(MI_X64_JMP, 4u, loc); jc.op_count = 1u; jc.ops[0] = mop_block(cb);
                    emit(c, jc);
                    mfunc_add_edge(c->mf, tr, cb);
                    c->cur_mblk = saved;
                    cb = tr;
                }
                uint32_t next_b = (k + 1u < ncases) ? mfunc_new_block(c->mf, NULL) : def_mb;
                MInst cm = minst_make(MI_X64_CMP_RI, 4u, loc);
                cm.op_count = 2u; cm.ops[0] = mop_vreg_use(val); cm.ops[1] = mop_imm(cv);
                emit(c, cm);
                MInst je = minst_make(MI_X64_JCC, 4u, loc);
                je.op_count = 2u; je.ops[0] = mop_cond(MCOND_EQ); je.ops[1] = mop_block(cb);
                emit(c, je);
                MInst jn = minst_make(MI_X64_JMP, 4u, loc);
                jn.op_count = 1u; jn.ops[0] = mop_block(next_b);
                emit(c, jn);
                mfunc_add_edge(c->mf, c->cur_mblk, cb);
                mfunc_add_edge(c->mf, c->cur_mblk, next_b);
                c->cur_mblk = next_b;
            }
            return;
        }

        case PIR_OP_RET: {
            if (c->fn->cabi_ret.kind == PIR_CABI_RET_MULTI_REG) {
                /* Load i64 (2 x i32) into eax:edx. */
                static const MPReg RET_GP[2] = { X64_RAX, X64_RDX };
                uint64_t cur_off = 0u;
                for (uint32_t k = 0u; k < c->fn->cabi_ret.reg_count && k < 2u; ++k) {
                    uint64_t roff = c->fn->cabi_ret.has_reg_offsets ? c->fn->cabi_ret.reg_offsets[k] : cur_off;
                    cur_off = roff + 4u;
                    MVReg tmp = new_gp(c);
                    MInst ld = minst_make(MI_X64_MOV_RM, 4u, loc);
                    ld.op_count = 3u;
                    ld.ops[0] = mop_vreg_def(tmp);
                    ld.ops[1] = mop_vreg_use(c->multi_ret_vreg);
                    ld.ops[2] = mop_imm((int64_t)roff);
                    emit(c, ld);
                    MInst cp = minst_make(MI_COPY, 4u, loc);
                    cp.op_count = 2u; cp.ops[0] = mop_preg_def(RET_GP[k]); cp.ops[1] = mop_vreg_use(tmp);
                    emit(c, cp);
                }
                MInst rt = minst_make(MI_X64_RET, 0u, loc);
                rt.op_count = 2u;
                rt.ops[0] = mop_preg_use(X64_RAX);
                rt.ops[1] = mop_preg_use(X64_RDX);
                emit(c, rt);
                return;
            }
            if (c->fn->cabi_ret.kind == PIR_CABI_RET_SRET_RAX) {
                /* SysV i386: return hidden sret pointer in eax and pop 4B with `ret 4`. */
                MInst cp = minst_make(MI_COPY, 4u, loc);
                cp.op_count = 2u; cp.ops[0] = mop_preg_def(X64_RAX); cp.ops[1] = mop_vreg_use(c->sret_ptr_vreg);
                emit(c, cp);
                MInst rt = minst_make(MI_X64_RET, 0u, loc);
                rt.aux_id   = 4u; /* ret 4 */
                rt.op_count = 1u;
                rt.ops[0]   = mop_preg_use(X64_RAX);
                emit(c, rt);
                return;
            }
            if (inst->operand_count == 1u) {
                if (i386_is_fp_type(c->fn->ret_type)) {
                    MVReg rv = mat_op(c, &inst->operands[0], loc);
                    uint8_t fw = i386_val_width(c->fn->ret_type);
                    MInst cp = minst_make(MI_COPY, fw, loc);
                    cp.op_count = 2u; cp.ops[0] = mop_preg_def(X64_XMM(0u)); cp.ops[1] = mop_vreg_use(rv);
                    emit(c, cp);
                    MInst rt = minst_make(MI_X64_RET, fw, loc); /* width=4/8 -> push xmm0 to st(0) */
                    rt.op_count = 1u; rt.ops[0] = mop_preg_use(X64_XMM(0u));
                    emit(c, rt);
                } else {
                    uint8_t rw = i386_val_width(c->fn->ret_type);
                    bool sext = ((c->fn->attrs & PIR_FATTR_RET_SIGNEXT) != 0u);
                    MVReg rv = (rw < 4u && (sext || (c->fn->attrs & PIR_FATTR_RET_ZEROEXT) != 0u))
                               ? mat_ext(c, &inst->operands[0], rw, sext, loc)
                               : mat_op(c, &inst->operands[0], loc);
                    MInst cp = minst_make(MI_COPY, 4u, loc);
                    cp.op_count = 2u; cp.ops[0] = mop_preg_def(X64_RAX); cp.ops[1] = mop_vreg_use(rv);
                    emit(c, cp);
                    MInst rt = minst_make(MI_X64_RET, 0u, loc);
                    rt.op_count = 1u; rt.ops[0] = mop_preg_use(X64_RAX);
                    emit(c, rt);
                }
            } else {
                emit(c, minst_make(MI_X64_RET, 0u, loc));
            }
            return;
        }

        case PIR_OP_TRAP:
        case PIR_OP_UNREACHABLE:
            emit(c, minst_make(MI_X64_UD2, 4u, loc));
            return;

        case PIR_OP_SPLAT: case PIR_OP_EXTRACT: case PIR_OP_INSERT: case PIR_OP_SHUFFLE:
        case PIR_OP_ALLOCA: case PIR_OP_FIELD_PTR: case PIR_OP_ELEM_PTR:
        case PIR_OP_MEMCPY: case PIR_OP_MEMMOVE: case PIR_OP_MEMSET:
        case PIR_OP_VA_COPY: case PIR_OP_VA_ARG: case PIR_OP_VA_ARG_BUF:
        case PIR_OP_INVOKE: case PIR_OP_INVOKE_INDIRECT: case PIR_OP_RESUME:
            pir_diag_error(c->diag, inst->src_line, 0u,
                           "i386 ISel: unsupported LIR opcode %u", (unsigned)inst->op);
            c->ok = false;
            return;
    }
}

/* =========================================================================
 * Entry Point: pir_i386_isel_func
 * ========================================================================= */

bool pir_i386_isel_func(const PirModule *mod, const PirFunction *fn, uint32_t fn_index,
                        const PirTargetSpec *target, MFunc *out_mf, PirDiag *diag) {
    mfunc_init(out_mf, fn, fn_index, target);
    out_mf->is_variadic = fn->is_variadic;

    I386ISelCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.mod            = mod;
    ctx.fn             = fn;
    ctx.target         = target;
    ctx.mf             = out_mf;
    ctx.diag           = diag;
    ctx.ok             = true;
    ctx.multi_ret_vreg = MVREG_NONE;
    ctx.sret_ptr_vreg  = MVREG_NONE;

    uint32_t nvals = fn->values.len;
    uint32_t nblks = fn->blocks.len;
    ctx.val_vreg    = nvals ? (MVReg *)malloc(nvals * sizeof(MVReg)) : NULL;
    ctx.alloca_slot = nvals ? (uint32_t *)malloc(nvals * sizeof(uint32_t)) : NULL;
    ctx.blk_map     = nblks ? (uint32_t *)malloc(nblks * sizeof(uint32_t)) : NULL;
    if ((nvals && (!ctx.val_vreg || !ctx.alloca_slot)) || (nblks && !ctx.blk_map)) abort();

    for (uint32_t v = 0u; v < nvals; ++v) {
        PirType vt = fn->values.data[v].type;
        if (i386_is_fp_type(vt)) {
            ctx.val_vreg[v] = new_fp(&ctx, i386_val_width(vt));
        } else {
            ctx.val_vreg[v] = new_gp(&ctx);
        }
        ctx.alloca_slot[v] = UINT32_MAX;
    }

    /* Pre-create MBlocks in RPO order matching PIR blocks. */
    for (uint32_t b = 0u; b < nblks; ++b) {
        ctx.blk_map[b] = mfunc_new_block(out_mf, fn->blocks.data[b].label);
    }

    /* Pre-allocate stack slots for all fixed ALLOCA_PTR instructions. */
    for (uint32_t b = 0u; b < nblks; ++b) {
        const PirBlock *pb = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < pb->insts.len; ++j) {
            const PirInst *ins = &fn->insts.data[pb->insts.data[j]];
            if (ins->op == PIR_OP_ALLOCA_PTR) {
                uint64_t sz = ins->imm_u64 > 0u ? ins->imm_u64 : 1u;
                uint32_t al = ins->align > 0u ? ins->align : 4u;
                ctx.alloca_slot[ins->results[0]] = mfunc_add_slot(out_mf, sz, al, false);
            }
        }
    }

    /* Lower incoming parameters in entry block (all on stack starting at [ebp + 8]). */
    ctx.cur_mblk = ctx.blk_map[0];
    bool is_multi_ret = (fn->cabi_ret.kind == PIR_CABI_RET_MULTI_REG);
    bool is_sret_pop4 = (fn->cabi_ret.kind == PIR_CABI_RET_SRET_RAX);
    uint32_t start_p  = is_multi_ret ? 1u : 0u;

    if (is_multi_ret && fn->param_count > 0u) {
        uint64_t msz = fn->cabi_ret.agg_size > 0u ? fn->cabi_ret.agg_size : 8u;
        uint32_t sid = mfunc_add_slot(out_mf, msz, 4u, false);
        ctx.multi_ret_vreg = ctx.val_vreg[fn->params[0].val_id];
        MInst fa = minst_make(MI_FRAME_ADDR, 4u, 0u);
        fa.op_count = 2u; fa.ops[0] = mop_vreg_def(ctx.multi_ret_vreg); fa.ops[1] = mop_slot(sid);
        emit(&ctx, fa);
    }

    uint32_t np = (fn->param_count > start_p) ? (fn->param_count - start_p) : 0u;
    uint8_t  *pw   = np ? (uint8_t *)calloc(np, sizeof(uint8_t)) : NULL;
    bool     *pfp  = np ? (bool *)calloc(np, sizeof(bool)) : NULL;
    uint64_t *pbv  = np ? (uint64_t *)calloc(np, sizeof(uint64_t)) : NULL;
    int64_t  *poff = np ? (int64_t *)calloc(np, sizeof(int64_t)) : NULL;
    uint64_t *psz  = np ? (uint64_t *)calloc(np, sizeof(uint64_t)) : NULL;
    if (np && (!pw || !pfp || !pbv || !poff || !psz)) abort();

    for (uint32_t i = 0u; i < np; ++i) {
        const PirParamDecl *pd = &fn->params[start_p + i];
        pw[i]  = i386_val_width(pd->type);
        pfp[i] = i386_is_fp_type(pd->type);
        pbv[i] = pd->abi_byval_size;
    }

    uint64_t fixed_end = 0u;
    i386_plan_stack_args(np, np, false, pw, pfp, pbv, NULL, poff, psz);
    if (np > 0u) {
        fixed_end = (uint64_t)poff[np - 1u] + psz[np - 1u];
    }
    /* Store exact offset of first variadic argument from [ebp+8]. */
    out_mf->va_fixed_stack_bytes = fixed_end;

    for (uint32_t i = 0u; i < np; ++i) {
        const PirParamDecl *pd = &fn->params[start_p + i];
        MVReg pv = ctx.val_vreg[pd->val_id];
        if (pbv[i] > 0u) {
            MInst ia = minst_make(MI_INARG_ADDR, 4u, 0u);
            ia.op_count = 2u; ia.ops[0] = mop_vreg_def(pv); ia.ops[1] = mop_imm(poff[i]);
            emit(&ctx, ia);
        } else {
            MInst ld = minst_make(MI_LOAD_INARG, pfp[i] ? pw[i] : 4u, 0u);
            ld.op_count = 2u; ld.ops[0] = mop_vreg_def(pv); ld.ops[1] = mop_imm(poff[i]);
            emit(&ctx, ld);
        }
        if (is_sret_pop4 && i == 0u) {
            ctx.sret_ptr_vreg = pv;
        }
    }

    free(pw);
    free(pfp);
    free(pbv);
    free(poff);
    free(psz);

    /* Select instructions for every PIR block. */
    for (uint32_t b = 0u; b < nblks && ctx.ok; ++b) {
        ctx.cur_mblk = ctx.blk_map[b];
        const PirBlock *pb = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < pb->insts.len && ctx.ok; ++j) {
            select_inst(&ctx, &fn->insts.data[pb->insts.data[j]]);
        }
    }

    free(ctx.val_vreg);
    free(ctx.alloca_slot);
    free(ctx.blk_map);
    return ctx.ok;
}

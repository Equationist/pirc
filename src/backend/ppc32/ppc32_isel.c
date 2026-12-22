/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * PowerPC 32-bit Big-Endian (SysV SVR4) Instruction Selection (LIR -> MIR).
 */

#include "analysis/cfg.h"
#include "backend/backend.h"
#include "backend/isel_common.h"
#include "lower/lower.h"
#include "opt/opt.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>

#define PPC_MAX_LSR_LOOPS 8u
#define PPC_MAX_LSR_PIVS  3u

typedef struct {
    PirValueId  ptr_val;
    uint32_t    ptr_inst;
    PirOperand  base_op;
    bool        is_const_step;
    int32_t     const_step;
    PirOperand  stride_op;
    uint8_t     stride_sh;
    bool        use_update;        /* true => pre-bias base by -step, emit lhzu/lhau/lbzu/lwzu/st*u */
    uint32_t    mem_inst;          /* single LOAD/STORE inst idx in loop, or PIR_INVALID_ID */
    MVReg       piv_vreg;
    MVReg       stride_vreg;
} PpcLsrPiv;

typedef struct {
    uint32_t   loop_blk;
    uint32_t   pre_blk;
    uint32_t   back_blk;           /* == loop_blk for direct self-loop, else single-jmp trampoline */
    uint32_t   exit_blk;
    uint32_t   iv_pi;              /* block param index of IV in loop_blk */
    uint32_t   back_target_idx;    /* 0 or 1 in loop_blk's PIR_OP_BR */
    bool       limit_is_imm;
    uint32_t   limit_imm;
    PirOperand limit_op;
    uint32_t   n_pivs;
    PpcLsrPiv  pivs[PPC_MAX_LSR_PIVS];
} PpcLsrLoop;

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

    /* O(N) fusion metadata. */
    PirIselIntAnalysis ia;
    uint32_t *val_def_inst;
    uint32_t *val_def_blk;
    uint32_t *val_uses;
    uint8_t  *inst_fused;
    uint8_t  *load_signed_ext;
    uint8_t  *rot_or_amt;  /* left-rotate amount 1..31 for OR(SHR(x,k), SHL(x,32-k)) -> rlwinm */
    uint8_t  *andc_side;   /* 1 or 2: operand (side-1) is single-use NOT -> andc */
    uint32_t *val_demanded;

    /* Single-block counted-loop LSR + bdnz metadata. */
    uint32_t   n_lsr_loops;
    PpcLsrLoop lsr_loops[PPC_MAX_LSR_LOOPS];

    /* Lazy 8-byte aligned scratch slot in frame for GP<->FP conversions & bitcasts. */
    uint32_t  conv_slot;
    bool      has_conv_slot;
} PpcISelCtx;

static bool fits_simm16(int64_t v) {
    return v >= -32768 && v <= 32767;
}

static bool fits_uimm16(uint32_t v) {
    return v <= 65535u;
}

static MRegClass ppc_rclass(PirType ty) {
    if (ty.kind == PIR_TYPE_SCALAR &&
        (ty.u.scalar == PIR_SCALAR_F32 || ty.u.scalar == PIR_SCALAR_F64)) {
        return MREG_CLASS_FP;
    }
    return MREG_CLASS_GP;
}

static uint8_t ppc_vreg_bytes(PirType ty) {
    if (ty.kind == PIR_TYPE_SCALAR) {
        if (ty.u.scalar == PIR_SCALAR_F64) return 8u;
        if (ty.u.scalar == PIR_SCALAR_F32) return 4u;
    }
    return 4u;
}

static uint8_t ppc_mem_bytes(PirType ty) {
    if (ty.kind == PIR_TYPE_SCALAR) {
        switch (ty.u.scalar) {
            case PIR_SCALAR_I8:  return 1u;
            case PIR_SCALAR_I16: return 2u;
            case PIR_SCALAR_I32: case PIR_SCALAR_F32: case PIR_SCALAR_PTR: return 4u;
            case PIR_SCALAR_F64: return 8u;
            case PIR_SCALAR_I64: case PIR_SCALAR_I128:
            case PIR_SCALAR_IPTR: case PIR_SCALAR_F16: case PIR_SCALAR_VALIST: case PIR_SCALAR_VOID:
                break;
        }
    }
    return 4u;
}

static void emit(PpcISelCtx *c, MInst ins) {
    mblock_push(&c->mf->blocks.data[c->cur_mblk], ins);
}

static MVReg new_gp(PpcISelCtx *c) {
    return mfunc_new_vreg(c->mf, MREG_CLASS_GP, 4u);
}

static MVReg new_fp(PpcISelCtx *c, uint8_t w) {
    return mfunc_new_vreg(c->mf, MREG_CLASS_FP, w);
}

static uint32_t ensure_conv_slot(PpcISelCtx *c) {
    if (!c->has_conv_slot) {
        c->conv_slot     = mfunc_add_slot(c->mf, 8u, 8u, false);
        c->has_conv_slot = true;
    }
    return c->conv_slot;
}

static MVReg emit_conv_slot_addr(PpcISelCtx *c, int64_t extra_off, uint32_t loc) {
    uint32_t sid = ensure_conv_slot(c);
    MVReg p = new_gp(c);
    emit(c, minst_make_3(MI_FRAME_ADDR, 4u, loc, mop_vreg_def(p), mop_slot(sid), mop_imm(extra_off)));
    return p;
}

static void emit_li(PpcISelCtx *c, MVReg dst, int32_t val, uint32_t loc) {
    emit(c, minst_make_2(MI_PPC_LI, 4u, loc, mop_vreg_def(dst), mop_imm((int64_t)val)));
}

static void emit_imm_fp(PpcISelCtx *c, MVReg dst, uint64_t bits, uint8_t w, uint32_t loc) {
    emit(c, minst_make_2(MI_PPC_LOAD_IMM_FP, w, loc, mop_vreg_def(dst), mop_imm((int64_t)bits)));
}

static void lookup_symbol_meta(const PirModule *mod, const char *name,
                               bool *out_is_func, bool *out_is_tls, bool *out_use_got) {
    PirSymMeta sm = pir_isel_lookup_sym(mod, name);
    *out_is_func = sm.is_func; *out_is_tls = sm.is_tls; *out_use_got = sm.use_got;
}

static void emit_sym_addr(PpcISelCtx *c, MVReg dst, const char *name, int64_t offset, uint32_t loc) {
    bool is_func = false, is_tls = false, use_got = false;
    lookup_symbol_meta(c->mod, name, &is_func, &is_tls, &use_got);

    MVReg base = (offset != 0) ? new_gp(c) : dst;
    emit(c, minst_make_2(is_tls ? MI_PPC_TLS_ADDR : MI_PPC_SYM_ADDR, 4u, loc,
        mop_vreg_def(base), mop_sym(name, 0, is_func, is_tls, use_got)));

    if (offset != 0) {
        int32_t off32 = (int32_t)offset;
        if (fits_simm16(off32)) {
            MInst ad = minst_make_3(MI_PPC_ADDI, 4u, loc,
                mop_vreg_def(dst), mop_vreg_use(base), mop_imm(off32));
            emit(c, ad);
        } else {
            MVReg off_r = new_gp(c);
            emit_li(c, off_r, off32, loc);
            emit(c, minst_make_3(MI_PPC_ADD, 4u, loc,
                mop_vreg_def(dst), mop_vreg_use(base), mop_vreg_use(off_r)));
        }
    }
}

static MVReg mat_op(PpcISelCtx *c, const PirOperand *op, uint32_t loc) {
    switch (op->kind) {
        case PIR_OPER_VAL:
            return c->val_vreg[op->u.val];
        case PIR_OPER_IMM_INT: {
            MVReg r = new_gp(c);
            emit_li(c, r, (int32_t)pir_isel_eval_imm_u32(op), loc);
            return r;
        }
        case PIR_OPER_IMM_FLOAT: {
            uint8_t w = ppc_vreg_bytes(op->type);
            MVReg fp = new_fp(c, w);
            emit_imm_fp(c, fp, op->u.imm_float.bits, w, loc);
            return fp;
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
            abort();
    }
    abort();
}

static MVReg emit_sext_sub(PpcISelCtx *c, MVReg src, uint8_t bits, uint32_t loc) {
    MVReg r = new_gp(c);
    emit(c, minst_make_2(bits == 8u ? MI_PPC_EXTSB : MI_PPC_EXTSH, 4u, loc,
        mop_vreg_def(r), mop_vreg_use(src)));
    return r;
}

static MVReg emit_zext_sub(PpcISelCtx *c, MVReg src, uint8_t bits, uint32_t loc) {
    MVReg r = new_gp(c);
    emit(c, minst_make_3(MI_PPC_ANDI, 4u, loc,
        mop_vreg_def(r), mop_vreg_use(src), mop_imm(bits == 8u ? 0xFF : 0xFFFF)));
    return r;
}

static MVReg normalize_int(PpcISelCtx *c, MVReg src, PirType ty, bool is_signed, uint32_t loc) {
    if (ty.kind != PIR_TYPE_SCALAR) return src;
    if (ty.u.scalar == PIR_SCALAR_I8) {
        return is_signed ? emit_sext_sub(c, src, 8u, loc) : emit_zext_sub(c, src, 8u, loc);
    }
    if (ty.u.scalar == PIR_SCALAR_I16) {
        return is_signed ? emit_sext_sub(c, src, 16u, loc) : emit_zext_sub(c, src, 16u, loc);
    }
    return src;
}

/* Emit CR0 conditional trap: if (cond) trap! */
static void emit_bc_trap(PpcISelCtx *c, MCond cond, uint32_t loc) {
    uint32_t trap_blk = mfunc_new_block(c->mf, "trap");
    uint32_t ok_blk   = mfunc_new_block(c->mf, "ok");

    emit(c, minst_make_2(MI_PPC_BC, 4u, loc, mop_cond(cond), mop_block(trap_blk)));

    emit(c, minst_make_1(MI_PPC_B, 4u, loc, mop_block(ok_blk)));

    mfunc_add_edge(c->mf, c->cur_mblk, trap_blk);
    mfunc_add_edge(c->mf, c->cur_mblk, ok_blk);

    MInst tr = minst_make(MI_PPC_TRAP, 4u, loc);
    mblock_push(&c->mf->blocks.data[trap_blk], tr);

    c->cur_mblk = ok_blk;
}

static void emit_cmp_rr(PpcISelCtx *c, bool is_unsigned, MVReg a, MVReg b, uint32_t loc) {
    emit(c, minst_make_2(is_unsigned ? MI_PPC_CMPLW : MI_PPC_CMPW, 4u, loc, mop_vreg_use(a), mop_vreg_use(b)));
}

static void emit_cmp_ri(PpcISelCtx *c, bool is_unsigned, MVReg a, int32_t imm, uint32_t loc) {
    emit(c, minst_make_2(is_unsigned ? MI_PPC_CMPLWI : MI_PPC_CMPWI, 4u, loc, mop_vreg_use(a), mop_imm(imm)));
}

static void emit_setcc(PpcISelCtx *c, MVReg dst, MCond cond, uint32_t loc) {
    emit(c, minst_make_2(MI_PPC_SETCC, 4u, loc, mop_vreg_def(dst), mop_cond(cond)));
}

/* =========================================================================
 * Parallel Copy Emission for Block Arguments
 * ========================================================================= */

static MVReg mat_op_cb(void *ctx, const PirOperand *op, uint32_t loc) {
    return mat_op((PpcISelCtx *)ctx, op, loc);
}

static void emit_branch_pcopy(PpcISelCtx *c, const PirBranchTarget *bt, uint32_t loc) {
    pir_isel_emit_branch_pcopy(c->mf, c->fn, c->cur_mblk, c->val_vreg, bt, loc, mat_op_cb, c);
}

static void emit_branch_pcopy_skip(PpcISelCtx *c, const PirBranchTarget *bt,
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

static uint32_t resolve_edge_target(PpcISelCtx *c, const PirBranchTarget *bt, uint32_t loc) {
    return pir_isel_resolve_edge_target(c->mf, c->fn, c->blk_map, &c->cur_mblk,
                                        c->val_vreg, bt, MI_PPC_B, loc, mat_op_cb, c);
}

/* =========================================================================
 * Integer <-> Floating-Point Conversions (Base PPC32 IEEE-754)
 * ========================================================================= */

static void emit_itof_f64(PpcISelCtx *c, MVReg dst_f64, MVReg src_gp, bool is_signed, uint32_t loc) {
    MVReg p0 = emit_conv_slot_addr(c, 0, loc);
    MVReg hi = new_gp(c);
    emit_li(c, hi, (int32_t)0x43300000u, loc);

    MVReg lo = src_gp;
    if (is_signed) {
        /* Flip sign bit: lo = src ^ 0x80000000 */
        MVReg sign_b = new_gp(c);
        emit_li(c, sign_b, (int32_t)0x80000000u, loc);
        lo = new_gp(c);
        emit(c, minst_make_3(MI_PPC_XOR, 4u, loc,
            mop_vreg_def(lo), mop_vreg_use(src_gp), mop_vreg_use(sign_b)));
    }

    /* Big-endian 8B double slot: hi word at +0, lo word at +4 */
    emit(c, minst_make_3(MI_PPC_ST, 4u, loc, mop_vreg_use(hi), mop_vreg_use(p0), mop_imm(0)));
    emit(c, minst_make_3(MI_PPC_ST, 4u, loc, mop_vreg_use(lo), mop_vreg_use(p0), mop_imm(4)));

    MVReg fraw = new_fp(c, 8u);
    emit(c, minst_make_3(MI_PPC_FLD, 8u, loc, mop_vreg_def(fraw), mop_vreg_use(p0), mop_imm(0)));

    MVReg fbias = new_fp(c, 8u);
    uint64_t bias_bits = is_signed ? UINT64_C(0x4330000080000000) : UINT64_C(0x4330000000000000);
    emit_imm_fp(c, fbias, bias_bits, 8u, loc);

    emit(c, minst_make_3(MI_PPC_FSUB, 8u, loc,
        mop_vreg_def(dst_f64), mop_vreg_use(fraw), mop_vreg_use(fbias)));
}

static void emit_fctiwz_to_gp(PpcISelCtx *c, MVReg dst_gp, MVReg src_fp, uint32_t loc) {
    MVReg ft = new_fp(c, 8u);
    emit(c, minst_make_2(MI_PPC_FCTIWZ, 8u, loc, mop_vreg_def(ft), mop_vreg_use(src_fp)));

    MVReg p0 = emit_conv_slot_addr(c, 0, loc);
    emit(c, minst_make_3(MI_PPC_FST, 8u, loc, mop_vreg_use(ft), mop_vreg_use(p0), mop_imm(0)));

    /* Big-endian: 32-bit integer result of fctiwz lives in low 32 bits at offset +4! */
    emit(c, minst_make_3(MI_PPC_LD, 4u, loc, mop_vreg_def(dst_gp), mop_vreg_use(p0), mop_imm(4)));
}

static void ppc32_assign_arg_slot(bool is_fp, uint8_t w, bool force_stack, uint32_t stack_align,
                                  uint32_t *gp_i, uint32_t *fp_i, uint64_t *stk_off,
                                  MPReg *out_preg, int64_t *out_soff) {
    *out_preg = MREG_NONE;
    *out_soff = -1;
    if (is_fp) {
        if (!force_stack && *fp_i < 8u) {
            *out_preg = PPC_FP(1u + *fp_i);
            (*fp_i)++;
        } else {
            uint64_t al = (w >= 8u || stack_align >= 8u) ? 8u : 4u;
            *stk_off = (*stk_off + al - 1u) & ~(al - 1u);
            *out_soff = (int64_t)*stk_off;
            *stk_off += w;
        }
        return;
    }
    bool need_al8 = (stack_align >= 8u);
    if (force_stack) {
        /* SysV PPC32 SVR4: forcing an i64/arg onto stack (e.g. at gp_i == 7 / r10)
         * exhausts remaining GP arg registers so trailing GP args cannot backfill r10. */
        *gp_i = 8u;
    } else {
        if (need_al8 && (*gp_i & 1u) != 0u && *gp_i < 8u) {
            (*gp_i)++;
        }
        if (need_al8 && *gp_i + 2u > 8u) {
            *gp_i = 8u;
        }
    }
    if (!force_stack && *gp_i < 8u) {
        *out_preg = PPC_GP(3u + *gp_i);
        (*gp_i)++;
    } else {
        uint64_t al = need_al8 ? 8u : 4u;
        *stk_off = (*stk_off + al - 1u) & ~(al - 1u);
        *out_soff = (int64_t)*stk_off;
        *stk_off += 4u;
    }
}

static void emit_fptoui32_split(PpcISelCtx *c, MVReg dst, MVReg src, uint32_t done_b, uint32_t loc) {
    uint32_t big_b = mfunc_new_block(c->mf, "fu_big");
    uint32_t sml_b = mfunc_new_block(c->mf, "fu_sml");
    MVReg f231 = new_fp(c, 8u);
    emit_imm_fp(c, f231, UINT64_C(0x41e0000000000000), 8u, loc); /* 2147483648.0 */
    emit(c, minst_make_2(MI_PPC_FCMPU, 8u, loc, mop_vreg_use(src), mop_vreg_use(f231)));
    emit(c, minst_make_2(MI_PPC_BC, 4u, loc, mop_cond(MCOND_GE), mop_block(big_b)));
    emit(c, minst_make_1(MI_PPC_B, 4u, loc, mop_block(sml_b)));
    mfunc_add_edge(c->mf, c->cur_mblk, big_b);
    mfunc_add_edge(c->mf, c->cur_mblk, sml_b);

    c->cur_mblk = sml_b;
    emit_fctiwz_to_gp(c, dst, src, loc);
    emit(c, minst_make_1(MI_PPC_B, 4u, loc, mop_block(done_b)));
    mfunc_add_edge(c->mf, sml_b, done_b);

    c->cur_mblk = big_b;
    MVReg fadj = new_fp(c, 8u);
    emit(c, minst_make_3(MI_PPC_FSUB, 8u, loc, mop_vreg_def(fadj), mop_vreg_use(src), mop_vreg_use(f231)));
    MVReg tmp_i = new_gp(c);
    emit_fctiwz_to_gp(c, tmp_i, fadj, loc);
    MVReg hi_bit = new_gp(c);
    emit_li(c, hi_bit, (int32_t)0x80000000u, loc);
    emit(c, minst_make_3(MI_PPC_XOR, 4u, loc, mop_vreg_def(dst), mop_vreg_use(tmp_i), mop_vreg_use(hi_bit)));
    emit(c, minst_make_1(MI_PPC_B, 4u, loc, mop_block(done_b)));
    mfunc_add_edge(c->mf, big_b, done_b);
}

/* =========================================================================
 * Call Lowering (SysV PowerPC 32-bit SVR4 ABI)
 * ========================================================================= */

static void ppc32_vreg_spec(PirType ty, MRegClass *out_rc, uint8_t *out_bytes) {
    if (ty.kind == PIR_TYPE_SCALAR && ty.u.scalar == PIR_SCALAR_VOID) {
        *out_rc = MREG_CLASS_GP; *out_bytes = 0u;
    } else {
        *out_rc = ppc_rclass(ty); *out_bytes = ppc_vreg_bytes(ty);
    }
}

static void isel_call(PpcISelCtx *c, const PirInst *inst, uint32_t loc) {
    PirCallSigInfo csig;
    pir_isel_collect_call_sig(c->mod, inst, &csig);
    bool is_ind               = csig.is_ind;
    const PirFunction *cal_fn = csig.callee_fn;
    const PirSigDef *cal_sig  = csig.callee_sig;
    bool is_variadic          = csig.is_variadic;

    c->mf->has_calls = true;
    uint32_t first_arg = 1u;

    uint32_t nargs = inst->operand_count - first_arg;
    MVReg   *arg_v = nargs ? (MVReg *)calloc(nargs, sizeof(MVReg)) : NULL;
    bool    *is_fp = nargs ? (bool *)calloc(nargs, sizeof(bool)) : NULL;
    uint8_t *arg_w = nargs ? (uint8_t *)calloc(nargs, sizeof(uint8_t)) : NULL;
    if (nargs && (!arg_v || !is_fp || !arg_w)) abort();

    uint32_t fixed_n = cal_fn ? cal_fn->param_count : (cal_sig ? cal_sig->param_count : 0u);

    for (uint32_t i = 0u; i < nargs; ++i) {
        const PirOperand *aop = &inst->operands[first_arg + i];
        arg_v[i] = mat_op(c, aop, loc);
        bool fp = (ppc_rclass(aop->type) == MREG_CLASS_FP);
        bool va_pos = is_variadic && i >= fixed_n;
        is_fp[i] = fp;
        arg_w[i] = ppc_vreg_bytes(aop->type);
        /* For sub-word integer args, normalize appropriately (C vararg promotes to int). */
        if (!fp && aop->type.kind == PIR_TYPE_SCALAR &&
            (aop->type.u.scalar == PIR_SCALAR_I8 || aop->type.u.scalar == PIR_SCALAR_I16)) {
            bool sign_ext = false;
            if (!va_pos) {
                const PirParamDecl *pd = NULL;
                if (cal_fn && i < cal_fn->param_count) pd = &cal_fn->params[i];
                else if (cal_sig && i < cal_sig->param_count) pd = &cal_sig->params[i];
                if (pd && (pd->attrs & PIR_PATTR_SIGNEXT) != 0u) sign_ext = true;
            }
            arg_v[i] = normalize_int(c, arg_v[i], aop->type, sign_ext, loc);
        }
    }

    /* Plan SysV PPC32 register & stack slots (stack starts at sp + 8, offset 0 here -> +8 in frame). */
    MPReg    *arg_preg = nargs ? (MPReg *)calloc(nargs, sizeof(MPReg)) : NULL;
    int64_t  *arg_soff = nargs ? (int64_t *)calloc(nargs, sizeof(int64_t)) : NULL;
    if (nargs && (!arg_preg || !arg_soff)) abort();

    uint32_t gp_i = 0u, fp_i = 0u;
    uint64_t stk_off = 0u;

    for (uint32_t i = 0u; i < nargs; ++i) {
        const PirOperand *aop = &inst->operands[first_arg + i];
        ppc32_assign_arg_slot(is_fp[i], arg_w[i], aop->call_force_stack, aop->call_stack_align,
                              &gp_i, &fp_i, &stk_off, &arg_preg[i], &arg_soff[i]);
    }

    uint64_t out_bytes = (stk_off + 15u) & ~UINT64_C(15);
    if (out_bytes > c->mf->max_out_args_bytes) c->mf->max_out_args_bytes = out_bytes;

    if (out_bytes > 0u) {
        emit(c, minst_make_1(MI_CALL_ADJ_DOWN, 4u, loc, mop_imm((int64_t)out_bytes)));
    }

    /* Emit stack stores first (so arg regs aren't live yet). */
    for (uint32_t i = 0u; i < nargs; ++i) {
        if (arg_soff[i] < 0) continue;
        emit(c, minst_make_2(MI_STORE_OUTARG, arg_w[i], loc, mop_vreg_use(arg_v[i]), mop_imm(arg_soff[i])));
    }

    /* Indirect target pinned to r10? No — if gp_i == 8, r10 is an arg reg!
     * Pin indirect target to a scratch-safe callee-not-clobbered? Wait: in MI_PPC_CALL_IND,
     * `mtctr rS; bctrl` runs AFTER arg regs are loaded, so rS must NOT collide with r3..r10!
     * Putting rS into a dedicated vreg (allocated to r14..r29, or if spilled, reloaded into r11)
     * BEFORE arg regs are fixed-pinned guarantees rS NEVER collides with r3..r10! */
    MVReg ind_v = MVREG_NONE;
    if (is_ind) {
        ind_v = mat_op(c, &inst->operands[0], loc);
    }

    /* Copy register arguments into fixed physical arg regs r3..r10 / f1..f8. */
    for (uint32_t i = 0u; i < nargs; ++i) {
        if (arg_preg[i] == MREG_NONE) continue;
        MVReg fv = is_fp[i] ? new_fp(c, arg_w[i]) : new_gp(c);
        c->mf->vregs.data[fv].fixed_preg = arg_preg[i];
        emit(c, minst_make_2(MI_COPY, arg_w[i], loc, mop_vreg_def(fv), mop_vreg_use(arg_v[i])));
    }

    uint32_t va_cr6_mode = !is_variadic ? 0u : (fp_i > 0u ? 2u : 1u);
    if (is_ind) {
        MInst ci = minst_make_1(MI_PPC_CALL_IND, 4u, loc, mop_vreg_use(ind_v));
        ci.is_call  = true;
        ci.aux_id   = va_cr6_mode;
        emit(c, ci);
    } else {
        MInst cl = minst_make_1(MI_PPC_CALL, 4u, loc,
            mop_sym(inst->operands[0].u.sym.name, 0, true, false, false));
        cl.is_call  = true;
        cl.aux_id   = va_cr6_mode;
        emit(c, cl);
    }

    if (out_bytes > 0u) {
        emit(c, minst_make_1(MI_CALL_ADJ_UP, 4u, loc, mop_imm((int64_t)out_bytes)));
    }

    free(arg_v);
    free(is_fp);
    free(arg_w);
    free(arg_preg);
    free(arg_soff);

    /* Capture return value(s). */
    uint32_t rc = pir_inst_result_count(inst);
    if (rc > 0u) {
        uint32_t gp_r = 0u, fp_r = 0u;
        for (uint32_t k = 0u; k < rc; ++k) {
            PirValueId rvid = pir_inst_result(inst, k);
            PirType rt = (rvid != PIR_INVALID_ID) ? c->fn->values.data[rvid].type
                       : (cal_fn ? pir_fn_ret_type(cal_fn, k)
                                 : (cal_sig ? pir_sig_ret_type(cal_sig, k) : csig.ret_type));
            if (rt.kind == PIR_TYPE_SCALAR && rt.u.scalar == PIR_SCALAR_VOID) continue;
            bool rfp = (ppc_rclass(rt) == MREG_CLASS_FP);
            MPReg rpreg = rfp ? PPC_FP(1u + fp_r++) : PPC_GP(3u + gp_r++);
            if (rvid == PIR_INVALID_ID) continue;
            MVReg dst = c->val_vreg[rvid];
            if (dst == MVREG_NONE) continue;
            emit(c, minst_make_2(MI_COPY, ppc_vreg_bytes(rt), loc,
                mop_vreg_def(dst), mop_preg_use(rpreg)));
        }
    }
}

static bool ppc32_is_int_cmp(PirOpcode op) {
    return op >= PIR_OP_CMP_EQ && op <= PIR_OP_CMP_GE_U;
}

static bool ppc32_is_fp_cmp(PirOpcode op) {
    return op >= PIR_OP_FCMP_OEQ && op <= PIR_OP_FCMP_UGE;
}

static PirValueId ppc32_canon_val(const PpcISelCtx *c, PirValueId v) {
    if (c->ia.val_alias && v < c->ia.nv) return c->ia.val_alias[v];
    return v;
}

static bool ppc32_is_known_zext(const PpcISelCtx *c, const PirOperand *op, uint8_t w) {
    if (op->kind != PIR_OPER_VAL || !c->val_def_inst) return false;
    PirValueId av = ppc32_canon_val(c, op->u.val);
    if (c->ia.props && av < c->ia.nv && pir_vprop_has_zext(c->ia.props[av], w)) {
        return true;
    }
    uint32_t di = c->val_def_inst[av];
    if (di == PIR_INVALID_ID) return false;
    const PirInst *d = &c->fn->insts.data[di];
    if (d->op >= PIR_OP_CMP_EQ && d->op <= PIR_OP_FCMP_UGE) return true;
    if ((d->op == PIR_OP_LOAD || d->op == PIR_OP_ATOMIC_LOAD) &&
        ppc_rclass(d->ty) == MREG_CLASS_GP && ppc_mem_bytes(d->ty) <= w &&
        (!c->load_signed_ext || !c->load_signed_ext[di])) {
        return true;
    }
    if (d->op == PIR_OP_ZEXT) {
        uint8_t sw = ppc_mem_bytes(d->operands[0].type);
        if (sw <= w &&
            !pir_isel_demanded_within_bytes(c->val_demanded, c->fn->values.len, d->results[0], sw)) {
            return true;
        }
    }
    return false;
}

static bool ppc32_resolve_mem_addr(const PpcISelCtx *c, const PirOperand *ptr_op,
                                   uint32_t cur_blk, bool *out_is_slot, uint32_t *out_sid,
                                   MVReg *out_base, int64_t *out_disp) {
    (void)cur_blk;
    *out_is_slot = false;
    *out_sid = UINT32_MAX;
    *out_base = MVREG_NONE;
    *out_disp = 0;
    if (ptr_op->kind != PIR_OPER_VAL || !c->val_def_inst) return false;
    PirValueId vid = ptr_op->u.val;
    if (c->alloca_slot[vid] != UINT32_MAX) {
        *out_is_slot = true;
        *out_sid = c->alloca_slot[vid];
        *out_disp = 0;
        return true;
    }
    PirIselConstPtrChain chain;
    pir_isel_trace_const_ptr_chain(c->fn, NULL, c->val_def_inst, vid,
                                   -32768, 32767, NULL, NULL, NULL, &chain);
    if (chain.steps > 0u) {
        if (c->alloca_slot[chain.base_val] != UINT32_MAX) {
            *out_is_slot = true;
            *out_sid = c->alloca_slot[chain.base_val];
            *out_disp = chain.disp;
            return true;
        }
        *out_base = c->val_vreg[chain.base_val];
        *out_disp = chain.disp;
        return true;
    }
    return false;
}

static void emit_cror(PpcISelCtx *c, uint32_t bt, uint32_t ba, uint32_t bb, uint32_t loc) {
    MInst cr = minst_make(MI_PPC_CROR, 4u, loc);
    cr.aux_id = (bt << 16u) | (ba << 8u) | bb;
    emit(c, cr);
}

static MCond emit_ppc32_int_cmp(PpcISelCtx *c, const PirInst *cmp, uint32_t loc) {
    bool is_signed = (cmp->op == PIR_OP_CMP_LT_S || cmp->op == PIR_OP_CMP_LE_S ||
                      cmp->op == PIR_OP_CMP_GT_S || cmp->op == PIR_OP_CMP_GE_S);
    bool is_uns    = (cmp->op == PIR_OP_CMP_LT_U || cmp->op == PIR_OP_CMP_LE_U ||
                      cmp->op == PIR_OP_CMP_GT_U || cmp->op == PIR_OP_CMP_GE_U);
    uint8_t cw = ppc_mem_bytes(cmp->ty);
    MVReg lhs = mat_op(c, &cmp->operands[0], loc);
    if (!(!is_signed && cw < 4u && ppc32_is_known_zext(c, &cmp->operands[0], cw))) {
        lhs = normalize_int(c, lhs, cmp->ty, is_signed, loc);
    }
    bool emitted_imm = false;
    if (cmp->operands[1].kind == PIR_OPER_IMM_INT) {
        uint32_t u = pir_isel_eval_imm_u32(&cmp->operands[1]);
        if (cw == 1u) u = is_signed ? (uint32_t)(int32_t)(int8_t)u : (u & 0xFFu);
        else if (cw == 2u) u = is_signed ? (uint32_t)(int32_t)(int16_t)u : (u & 0xFFFFu);
        if (is_uns) {
            if (fits_uimm16(u)) {
                emit_cmp_ri(c, true, lhs, (int32_t)u, loc);
                emitted_imm = true;
            }
        } else {
            int32_t sv = (int32_t)u;
            if (fits_simm16(sv)) {
                emit_cmp_ri(c, false, lhs, sv, loc);
                emitted_imm = true;
            }
        }
    }
    if (!emitted_imm) {
        MVReg rhs = mat_op(c, &cmp->operands[1], loc);
        if (!(!is_signed && cw < 4u && ppc32_is_known_zext(c, &cmp->operands[1], cw))) {
            rhs = normalize_int(c, rhs, cmp->ty, is_signed, loc);
        }
        emit_cmp_rr(c, is_uns, lhs, rhs, loc);
    }
    if (cmp->op == PIR_OP_CMP_EQ) return MCOND_EQ;
    if (cmp->op == PIR_OP_CMP_NE) return MCOND_NE;
    if (cmp->op == PIR_OP_CMP_LT_S || cmp->op == PIR_OP_CMP_LT_U) return MCOND_LT;
    if (cmp->op == PIR_OP_CMP_LE_S || cmp->op == PIR_OP_CMP_LE_U) return MCOND_LE;
    if (cmp->op == PIR_OP_CMP_GT_S || cmp->op == PIR_OP_CMP_GT_U) return MCOND_GT;
    return MCOND_GE;
}

static MCond emit_ppc32_fp_cmp(PpcISelCtx *c, const PirInst *cmp, uint32_t loc) {
    MVReg lhs = mat_op(c, &cmp->operands[0], loc);
    MVReg rhs = mat_op(c, &cmp->operands[1], loc);
    emit(c, minst_make_2(MI_PPC_FCMPU, ppc_vreg_bytes(cmp->ty), loc,
        mop_vreg_use(lhs), mop_vreg_use(rhs)));
    switch ((unsigned)cmp->op) {
        case PIR_OP_FCMP_OEQ: return MCOND_EQ;
        case PIR_OP_FCMP_OLT: return MCOND_LT;
        case PIR_OP_FCMP_OGT: return MCOND_GT;
        case PIR_OP_FCMP_UNE: return MCOND_NE;
        case PIR_OP_FCMP_ULE: return MCOND_LE;
        case PIR_OP_FCMP_UGE: return MCOND_GE;
        case PIR_OP_FCMP_OLE: emit_cror(c, 2u, 0u, 2u, loc); return MCOND_EQ;
        case PIR_OP_FCMP_OGE: emit_cror(c, 2u, 1u, 2u, loc); return MCOND_EQ;
        case PIR_OP_FCMP_ONE: emit_cror(c, 2u, 0u, 1u, loc); return MCOND_EQ;
        case PIR_OP_FCMP_UEQ: emit_cror(c, 2u, 2u, 3u, loc); return MCOND_EQ;
        case PIR_OP_FCMP_ULT: emit_cror(c, 2u, 0u, 3u, loc); return MCOND_EQ;
        default:              emit_cror(c, 2u, 1u, 3u, loc); return MCOND_EQ;
    }
}

/* =========================================================================
 * Single Instruction Selection
 * ========================================================================= */

static void isel_inst(PpcISelCtx *c, uint32_t cur_blk, uint32_t inst_idx, const PirInst *inst) {
    uint32_t loc = inst->loc_idx;
    if (c->inst_fused && c->inst_fused[inst_idx]) return;

    switch (inst->op) {
        case PIR_OP_CONST: {
            MVReg dst = c->val_vreg[inst->results[0]];
            if (inst->operands[0].kind == PIR_OPER_IMM_FLOAT) {
                emit_imm_fp(c, dst, inst->operands[0].u.imm_float.bits, ppc_vreg_bytes(inst->ty), loc);
            } else if (inst->operands[0].kind == PIR_OPER_SYM) {
                emit_sym_addr(c, dst, inst->operands[0].u.sym.name, inst->operands[0].u.sym.offset, loc);
            } else {
                emit_li(c, dst, (int32_t)pir_isel_eval_imm_u32(&inst->operands[0]), loc);
            }
            return;
        }

        case PIR_OP_COPY: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg src = mat_op(c, &inst->operands[0], loc);
            emit(c, minst_make_2(MI_COPY, ppc_vreg_bytes(inst->ty), loc,
                mop_vreg_def(dst), mop_vreg_use(src)));
            return;
        }

        case PIR_OP_ADDR: {
            MVReg dst = c->val_vreg[inst->results[0]];
            emit_sym_addr(c, dst, inst->operands[0].u.sym.name, inst->operands[0].u.sym.offset, loc);
            return;
        }

        case PIR_OP_ADD:
        case PIR_OP_SUB: {
            MVReg dst = c->val_vreg[inst->results[0]];
            PirScalarType sc = inst->ty.u.scalar;
            bool is_add = (inst->op == PIR_OP_ADD);
            bool trap_s = (inst->flags & PIR_FLAG_TRAP_S) != 0u;
            bool trap_u = (inst->flags & PIR_FLAG_TRAP_U) != 0u;

            if (!trap_s && !trap_u) {
                if (!is_add && inst->operands[0].kind == PIR_OPER_IMM_INT &&
                    pir_isel_eval_imm_u32(&inst->operands[0]) == 0u) {
                    MVReg rhs = mat_op(c, &inst->operands[1], loc);
                    emit(c, minst_make_2(MI_PPC_NEG, 4u, loc, mop_vreg_def(dst), mop_vreg_use(rhs)));
                    return;
                }
                MVReg lhs = mat_op(c, &inst->operands[0], loc);
                if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                    int32_t imm = (int32_t)pir_isel_eval_imm_u32(&inst->operands[1]);
                    int64_t adj = is_add ? (int64_t)imm : -(int64_t)imm;
                    if (fits_simm16(adj)) {
                        emit(c, minst_make_3(MI_PPC_ADDI, 4u, loc,
                            mop_vreg_def(dst), mop_vreg_use(lhs), mop_imm(adj)));
                        return;
                    }
                }
                MVReg rhs = mat_op(c, &inst->operands[1], loc);
                MInst mi = minst_make_3(is_add ? MI_PPC_ADD : MI_PPC_SUB, 4u, loc,
                    mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(rhs));
                emit(c, mi);
                return;
            }

            MVReg lhs = normalize_int(c, mat_op(c, &inst->operands[0], loc), inst->ty, trap_s, loc);
            MVReg rhs = normalize_int(c, mat_op(c, &inst->operands[1], loc), inst->ty, trap_s, loc);
            emit(c, minst_make_3(is_add ? MI_PPC_ADD : MI_PPC_SUB, 4u, loc,
                mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(rhs)));

            if (sc == PIR_SCALAR_I8 || sc == PIR_SCALAR_I16) {
                uint8_t bits = (sc == PIR_SCALAR_I8) ? 8u : 16u;
                MVReg chk = trap_s ? emit_sext_sub(c, dst, bits, loc) : emit_zext_sub(c, dst, bits, loc);
                emit_cmp_rr(c, false, dst, chk, loc);
                emit_bc_trap(c, MCOND_NE, loc);
            } else if (trap_u) {
                if (is_add) emit_cmp_rr(c, true, dst, lhs, loc);
                else        emit_cmp_rr(c, true, lhs, rhs, loc);
                emit_bc_trap(c, MCOND_LT, loc); /* unsigned < */
            } else {
                MVReg x1 = new_gp(c), x2 = new_gp(c), x3 = new_gp(c);
                emit(c, minst_make_3(MI_PPC_XOR, 4u, loc,
                    mop_vreg_def(x1), mop_vreg_use(is_add ? dst : lhs), mop_vreg_use(is_add ? lhs : rhs)));
                emit(c, minst_make_3(MI_PPC_XOR, 4u, loc,
                    mop_vreg_def(x2), mop_vreg_use(is_add ? dst : lhs), mop_vreg_use(is_add ? rhs : dst)));
                emit(c, minst_make_3(MI_PPC_AND, 4u, loc,
                    mop_vreg_def(x3), mop_vreg_use(x1), mop_vreg_use(x2)));
                emit_cmp_ri(c, false, x3, 0, loc);
                emit_bc_trap(c, MCOND_LT, loc);
            }
            return;
        }

        case PIR_OP_MUL: {
            MVReg dst = c->val_vreg[inst->results[0]];
            PirScalarType sc = inst->ty.u.scalar;
            bool trap_s = (inst->flags & PIR_FLAG_TRAP_S) != 0u;
            bool trap_u = (inst->flags & PIR_FLAG_TRAP_U) != 0u;

            if (!trap_s && !trap_u && inst->operands[1].kind == PIR_OPER_IMM_INT) {
                int32_t imm = (int32_t)pir_isel_eval_imm_u32(&inst->operands[1]);
                if (sc == PIR_SCALAR_I8)  imm = (int8_t)imm;
                if (sc == PIR_SCALAR_I16) imm = (int16_t)imm;
                if (fits_simm16(imm)) {
                    MVReg lhs = mat_op(c, &inst->operands[0], loc);
                    emit(c, minst_make_3(MI_PPC_MULLI, 4u, loc,
                        mop_vreg_def(dst), mop_vreg_use(lhs), mop_imm((int64_t)imm)));
                    return;
                }
            }

            MVReg lhs = (trap_s || trap_u)
                        ? normalize_int(c, mat_op(c, &inst->operands[0], loc), inst->ty, trap_s, loc)
                        : mat_op(c, &inst->operands[0], loc);
            MVReg rhs = (trap_s || trap_u)
                        ? normalize_int(c, mat_op(c, &inst->operands[1], loc), inst->ty, trap_s, loc)
                        : mat_op(c, &inst->operands[1], loc);

            emit(c, minst_make_3(MI_PPC_MULLW, 4u, loc,
                mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(rhs)));

            if (!trap_s && !trap_u) return;

            if (sc == PIR_SCALAR_I8 || sc == PIR_SCALAR_I16) {
                uint8_t bits = (sc == PIR_SCALAR_I8) ? 8u : 16u;
                MVReg chk = trap_s ? emit_sext_sub(c, dst, bits, loc) : emit_zext_sub(c, dst, bits, loc);
                emit_cmp_rr(c, false, dst, chk, loc);
                emit_bc_trap(c, MCOND_NE, loc);
            } else if (trap_u) {
                MVReg hi = new_gp(c);
                MInst mh = minst_make_3(MI_PPC_MULHWU, 4u, loc,
                    mop_vreg_def(hi), mop_vreg_use(lhs), mop_vreg_use(rhs));
                emit(c, mh);
                emit_cmp_ri(c, false, hi, 0, loc);
                emit_bc_trap(c, MCOND_NE, loc);
            } else {
                MVReg hi = new_gp(c), sgn = new_gp(c);
                emit(c, minst_make_3(MI_PPC_MULHW, 4u, loc,
                    mop_vreg_def(hi), mop_vreg_use(lhs), mop_vreg_use(rhs)));
                emit(c, minst_make_3(MI_PPC_SRAWI, 4u, loc,
                    mop_vreg_def(sgn), mop_vreg_use(dst), mop_imm(31)));
                emit_cmp_rr(c, false, hi, sgn, loc);
                emit_bc_trap(c, MCOND_NE, loc);
            }
            return;
        }

        case PIR_OP_MUL_WIDE_U:
        case PIR_OP_MUL_WIDE_S: {
            MVReg rlo = c->val_vreg[inst->results[0]];
            MVReg rhi = c->val_vreg[inst->results[1]];
            MVReg lhs = mat_op(c, &inst->operands[0], loc);
            MVReg rhs = mat_op(c, &inst->operands[1], loc);
            emit(c, minst_make_3(MI_PPC_MULLW, 4u, loc,
                mop_vreg_def(rlo), mop_vreg_use(lhs), mop_vreg_use(rhs)));
            emit(c, minst_make_3(inst->op == PIR_OP_MUL_WIDE_S ? MI_PPC_MULHW : MI_PPC_MULHWU, 4u, loc,
                mop_vreg_def(rhi), mop_vreg_use(lhs), mop_vreg_use(rhs)));
            return;
        }

        case PIR_OP_DIV_S:
        case PIR_OP_DIV_U:
        case PIR_OP_REM_S:
        case PIR_OP_REM_U: {
            MVReg dst = c->val_vreg[inst->results[0]];
            bool is_s   = (inst->op == PIR_OP_DIV_S || inst->op == PIR_OP_REM_S);
            bool is_rem = (inst->op == PIR_OP_REM_S || inst->op == PIR_OP_REM_U);
            bool is_wrap = (inst->flags & PIR_FLAG_WRAP) != 0u;
            MVReg lhs = normalize_int(c, mat_op(c, &inst->operands[0], loc), inst->ty, is_s, loc);
            MVReg rhs = normalize_int(c, mat_op(c, &inst->operands[1], loc), inst->ty, is_s, loc);

            if (!(inst->flags & PIR_FLAG_UNSAFE)) {
                emit_cmp_ri(c, false, rhs, 0, loc);
                emit_bc_trap(c, MCOND_EQ, loc);
            }

            int32_t min_v = (inst->ty.u.scalar == PIR_SCALAR_I8)  ? INT8_MIN
                          : (inst->ty.u.scalar == PIR_SCALAR_I16) ? INT16_MIN : INT32_MIN;

            if (is_s && !is_wrap && !(inst->flags & PIR_FLAG_UNSAFE)) {
                MVReg cmin = new_gp(c), cm1 = new_gp(c);
                MVReg d1 = new_gp(c), d2 = new_gp(c), both = new_gp(c);
                emit_li(c, cmin, min_v, loc);
                emit_li(c, cm1, -1, loc);
                emit(c, minst_make_3(MI_PPC_XOR, 4u, loc,
                    mop_vreg_def(d1), mop_vreg_use(lhs), mop_vreg_use(cmin)));
                emit(c, minst_make_3(MI_PPC_XOR, 4u, loc,
                    mop_vreg_def(d2), mop_vreg_use(rhs), mop_vreg_use(cm1)));
                emit(c, minst_make_3(MI_PPC_OR, 4u, loc,
                    mop_vreg_def(both), mop_vreg_use(d1), mop_vreg_use(d2)));
                emit_cmp_ri(c, false, both, 0, loc);
                emit_bc_trap(c, MCOND_EQ, loc);
            }

            if (is_s && is_wrap && inst->ty.u.scalar == PIR_SCALAR_I32) {
                /* PPC divw(INT32_MIN, -1) is undefined! Branch around it for [wrap]. */
                uint32_t ovf_b  = mfunc_new_block(c->mf, "div_ovf");
                uint32_t norm_b = mfunc_new_block(c->mf, "div_norm");
                uint32_t done_b = mfunc_new_block(c->mf, "div_done");

                MVReg cmin = new_gp(c), cm1 = new_gp(c);
                MVReg d1 = new_gp(c), d2 = new_gp(c), both = new_gp(c);
                emit_li(c, cmin, INT32_MIN, loc);
                emit_li(c, cm1, -1, loc);
                emit(c, minst_make_3(MI_PPC_XOR, 4u, loc,
                    mop_vreg_def(d1), mop_vreg_use(lhs), mop_vreg_use(cmin)));
                emit(c, minst_make_3(MI_PPC_XOR, 4u, loc,
                    mop_vreg_def(d2), mop_vreg_use(rhs), mop_vreg_use(cm1)));
                emit(c, minst_make_3(MI_PPC_OR, 4u, loc,
                    mop_vreg_def(both), mop_vreg_use(d1), mop_vreg_use(d2)));
                emit_cmp_ri(c, false, both, 0, loc);

                emit(c, minst_make_2(MI_PPC_BC, 4u, loc, mop_cond(MCOND_EQ), mop_block(ovf_b)));
                emit(c, minst_make_1(MI_PPC_B, 4u, loc, mop_block(norm_b)));
                mfunc_add_edge(c->mf, c->cur_mblk, ovf_b);
                mfunc_add_edge(c->mf, c->cur_mblk, norm_b);

                c->cur_mblk = ovf_b;
                emit_li(c, dst, is_rem ? 0 : INT32_MIN, loc);
                emit(c, minst_make_1(MI_PPC_B, 4u, loc, mop_block(done_b)));
                mfunc_add_edge(c->mf, ovf_b, done_b);

                c->cur_mblk = norm_b;
                MVReg q = is_rem ? new_gp(c) : dst;
                emit(c, minst_make_3(MI_PPC_DIVW, 4u, loc,
                    mop_vreg_def(q), mop_vreg_use(lhs), mop_vreg_use(rhs)));
                if (is_rem) {
                    MVReg prod = new_gp(c);
                    emit(c, minst_make_3(MI_PPC_MULLW, 4u, loc,
                        mop_vreg_def(prod), mop_vreg_use(q), mop_vreg_use(rhs)));
                    emit(c, minst_make_3(MI_PPC_SUB, 4u, loc,
                        mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(prod)));
                }
                emit(c, minst_make_1(MI_PPC_B, 4u, loc, mop_block(done_b)));
                mfunc_add_edge(c->mf, norm_b, done_b);

                c->cur_mblk = done_b;
                return;
            }

            MVReg q = is_rem ? new_gp(c) : dst;
            emit(c, minst_make_3(is_s ? MI_PPC_DIVW : MI_PPC_DIVWU, 4u, loc,
                mop_vreg_def(q), mop_vreg_use(lhs), mop_vreg_use(rhs)));
            if (is_rem) {
                MVReg prod = new_gp(c);
                emit(c, minst_make_3(MI_PPC_MULLW, 4u, loc,
                    mop_vreg_def(prod), mop_vreg_use(q), mop_vreg_use(rhs)));
                emit(c, minst_make_3(MI_PPC_SUB, 4u, loc,
                    mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(prod)));
            }
            return;
        }

        case PIR_OP_AND:
        case PIR_OP_OR:
        case PIR_OP_XOR: {
            MVReg dst = c->val_vreg[inst->results[0]];
            if (inst->op == PIR_OP_OR && c->rot_or_amt && c->rot_or_amt[inst_idx] != 0u) {
                uint32_t s0 = c->val_def_inst[inst->operands[0].u.val];
                MVReg x = mat_op(c, &c->fn->insts.data[s0].operands[0], loc);
                MInst rot = minst_make_3(MI_PPC_SRWI, 4u, loc,
                    mop_vreg_def(dst), mop_vreg_use(x), mop_imm((int64_t)c->rot_or_amt[inst_idx]));
                rot.aux_id    = 1u; /* rlwinm dst, x, rot, 0, 31 */
                rot.aux_width = 0u;
                rot.aux_lane2 = 31u;
                emit(c, rot);
                return;
            }
            if (inst->op == PIR_OP_AND && c->andc_side && c->andc_side[inst_idx] != 0u) {
                uint32_t side  = (uint32_t)c->andc_side[inst_idx] - 1u;
                uint32_t other = 1u - side;
                uint32_t ni = c->val_def_inst[inst->operands[side].u.val];
                const PirInst *not_in = &c->fn->insts.data[ni];
                const PirOperand *yop = (not_in->operands[0].kind == PIR_OPER_VAL)
                                        ? &not_in->operands[0] : &not_in->operands[1];
                MVReg lhs = mat_op(c, &inst->operands[other], loc);
                MVReg rhs = mat_op(c, yop, loc);
                MInst ac = minst_make_3(MI_PPC_AND, 4u, loc,
                    mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(rhs));
                ac.aux_id = 1u; /* andc dst, lhs, rhs */
                emit(c, ac);
                return;
            }
            MVReg lhs = mat_op(c, &inst->operands[0], loc);
            if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                uint32_t imm = pir_isel_eval_imm_u32(&inst->operands[1]);
                if (inst->op == PIR_OP_XOR && imm == 0xFFFFFFFFu) {
                    emit(c, minst_make_3(MI_PPC_NOR, 4u, loc,
                        mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(lhs)));
                    return;
                }
                if (fits_uimm16(imm)) {
                    MOpcode iop = (inst->op == PIR_OP_AND) ? MI_PPC_ANDI
                                : (inst->op == PIR_OP_OR)  ? MI_PPC_ORI : MI_PPC_XORI;
                    emit(c, minst_make_3(iop, 4u, loc,
                        mop_vreg_def(dst), mop_vreg_use(lhs), mop_imm((int64_t)imm)));
                    return;
                }
            }
            MVReg rhs = mat_op(c, &inst->operands[1], loc);
            MOpcode rop = (inst->op == PIR_OP_AND) ? MI_PPC_AND
                        : (inst->op == PIR_OP_OR)  ? MI_PPC_OR : MI_PPC_XOR;
            emit(c, minst_make_3(rop, 4u, loc, mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(rhs)));
            return;
        }

        case PIR_OP_SHL:
        case PIR_OP_SHR:
        case PIR_OP_SAR: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint32_t bits = pir_scalar_bits(inst->ty.u.scalar, 4u);
            MVReg lhs = mat_op(c, &inst->operands[0], loc);
            if (inst->op == PIR_OP_SHR) {
                lhs = normalize_int(c, lhs, inst->ty, false, loc);
            } else if (inst->op == PIR_OP_SAR) {
                lhs = normalize_int(c, lhs, inst->ty, true, loc);
            }
            if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                uint32_t sh = pir_isel_eval_imm_u32(&inst->operands[1]);
                if (inst->ty.u.scalar == PIR_SCALAR_I8)  sh &= 0xFFu;
                if (inst->ty.u.scalar == PIR_SCALAR_I16) sh &= 0xFFFFu;
                if ((inst->flags & PIR_FLAG_TRAP) && sh >= bits) {
                    MInst tr = minst_make(MI_PPC_TRAP, 4u, loc);
                    emit(c, tr);
                    return;
                }
                sh &= (bits - 1u);
                if (sh == 0u) {
                    emit(c, minst_make_2(MI_COPY, 4u, loc, mop_vreg_def(dst), mop_vreg_use(lhs)));
                } else {
                    MOpcode sop = (inst->op == PIR_OP_SHL) ? MI_PPC_SLWI
                                : (inst->op == PIR_OP_SHR) ? MI_PPC_SRWI : MI_PPC_SRAWI;
                    emit(c, minst_make_3(sop, 4u, loc,
                        mop_vreg_def(dst), mop_vreg_use(lhs), mop_imm((int64_t)sh)));
                }
                return;
            }
            MVReg rhs = normalize_int(c, mat_op(c, &inst->operands[1], loc), inst->ty, false, loc);
            if (inst->flags & PIR_FLAG_TRAP) {
                emit_cmp_ri(c, true, rhs, (int32_t)bits, loc);
                emit_bc_trap(c, MCOND_GE, loc); /* unsigned >= bits */
            }
            /* PPC slw/srw/sraw examine 6 bits (0..63), so mask to (bits - 1) unless [unsafe]! */
            MVReg sh_m = rhs;
            if ((inst->flags & PIR_FLAG_UNSAFE) == 0u) {
                sh_m = new_gp(c);
                emit(c, minst_make_3(MI_PPC_ANDI, 4u, loc,
                    mop_vreg_def(sh_m), mop_vreg_use(rhs), mop_imm((int64_t)(bits - 1u))));
            }

            MOpcode sop = (inst->op == PIR_OP_SHL) ? MI_PPC_SLW
                        : (inst->op == PIR_OP_SHR) ? MI_PPC_SRW : MI_PPC_SRAW;
            emit(c, minst_make_3(sop, 4u, loc, mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(sh_m)));
            return;
        }

        case PIR_OP_ROTL:
        case PIR_OP_ROTR: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg lhs = mat_op(c, &inst->operands[0], loc);
            bool is_rotl = (inst->op == PIR_OP_ROTL);
            if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                uint32_t sh = pir_isel_eval_imm_u32(&inst->operands[1]) & 31u;
                uint32_t lsh = is_rotl ? sh : ((32u - sh) & 31u);
                if (lsh == 0u) {
                    emit(c, minst_make_2(MI_COPY, 4u, loc, mop_vreg_def(dst), mop_vreg_use(lhs)));
                } else {
                    MInst rot = minst_make_3(MI_PPC_SRWI, 4u, loc,
                        mop_vreg_def(dst), mop_vreg_use(lhs), mop_imm((int64_t)lsh));
                    rot.aux_id    = 1u; /* rlwinm dst, lhs, lsh, 0, 31 */
                    rot.aux_width = 0u;
                    rot.aux_lane2 = 31u;
                    emit(c, rot);
                }
                return;
            }
            MVReg rhs = mat_op(c, &inst->operands[1], loc);
            MVReg cnt = rhs;
            if (!is_rotl) {
                cnt = new_gp(c);
                emit(c, minst_make_2(MI_PPC_NEG, 4u, loc, mop_vreg_def(cnt), mop_vreg_use(rhs)));
            }
            MInst rot = minst_make_3(MI_PPC_SLW, 4u, loc,
                mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(cnt));
            rot.aux_id = 1u; /* rlwnm dst, lhs, cnt, 0, 31 */
            emit(c, rot);
            return;
        }

        case PIR_OP_CLZ: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t w = ppc_mem_bytes(inst->ty);
            MVReg src = normalize_int(c, mat_op(c, &inst->operands[0], loc), inst->ty, false, loc);
            if (w == 4u) {
                emit(c, minst_make_2(MI_T2_BITOP, 4u, loc, mop_vreg_def(dst), mop_vreg_use(src)));
            } else {
                MVReg t = new_gp(c);
                emit(c, minst_make_2(MI_T2_BITOP, 4u, loc, mop_vreg_def(t), mop_vreg_use(src)));
                emit(c, minst_make_3(MI_PPC_ADDI, 4u, loc,
                    mop_vreg_def(dst), mop_vreg_use(t), mop_imm(w == 1u ? -24 : -16)));
            }
            return;
        }

        case PIR_OP_CTZ: {
            /* Branchless ctz: 32 - cntlzw((v - 1) & ~v), with guard bit set for i8/i16. */
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t w = ppc_mem_bytes(inst->ty);
            MVReg v = normalize_int(c, mat_op(c, &inst->operands[0], loc), inst->ty, false, loc);
            if (w == 1u) {
                MVReg vg = new_gp(c);
                emit(c, minst_make_3(MI_PPC_ORI, 4u, loc, mop_vreg_def(vg), mop_vreg_use(v), mop_imm(0x100)));
                v = vg;
            } else if (w == 2u) {
                MVReg vg = new_gp(c), hi = new_gp(c);
                emit_li(c, hi, 0x10000, loc);
                emit(c, minst_make_3(MI_PPC_OR, 4u, loc, mop_vreg_def(vg), mop_vreg_use(v), mop_vreg_use(hi)));
                v = vg;
            }
            MVReg vm1 = new_gp(c), msk = new_gp(c), lz = new_gp(c), c32 = new_gp(c);
            emit(c, minst_make_3(MI_PPC_ADDI, 4u, loc, mop_vreg_def(vm1), mop_vreg_use(v), mop_imm(-1)));
            MInst ac = minst_make_3(MI_PPC_AND, 4u, loc, mop_vreg_def(msk), mop_vreg_use(vm1), mop_vreg_use(v));
            ac.aux_id = 1u; /* andc msk, vm1, v */
            emit(c, ac);
            emit(c, minst_make_2(MI_T2_BITOP, 4u, loc, mop_vreg_def(lz), mop_vreg_use(msk)));
            emit_li(c, c32, 32, loc);
            emit(c, minst_make_3(MI_PPC_SUB, 4u, loc, mop_vreg_def(dst), mop_vreg_use(c32), mop_vreg_use(lz)));
            return;
        }

        case PIR_OP_BSWAP: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t w = ppc_mem_bytes(inst->ty);
            MVReg s = mat_op(c, &inst->operands[0], loc);
            if (w == 2u) {
                MVReg lo = new_gp(c), hi = new_gp(c), lo8 = new_gp(c);
                emit(c, minst_make_3(MI_PPC_ANDI, 4u, loc, mop_vreg_def(lo), mop_vreg_use(s), mop_imm(0xFF)));
                emit(c, minst_make_3(MI_PPC_SLWI, 4u, loc, mop_vreg_def(lo8), mop_vreg_use(lo), mop_imm(8)));
                emit(c, minst_make_3(MI_PPC_SRWI, 4u, loc, mop_vreg_def(hi), mop_vreg_use(s), mop_imm(8)));
                MVReg hi8 = new_gp(c);
                emit(c, minst_make_3(MI_PPC_ANDI, 4u, loc, mop_vreg_def(hi8), mop_vreg_use(hi), mop_imm(0xFF)));
                emit(c, minst_make_3(MI_PPC_OR, 4u, loc, mop_vreg_def(dst), mop_vreg_use(lo8), mop_vreg_use(hi8)));
            } else {
                MVReg b0 = new_gp(c), b1 = new_gp(c), b1s = new_gp(c);
                MVReg b2s = new_gp(c), b2 = new_gp(c), b3 = new_gp(c);
                MVReg p0 = new_gp(c), p1 = new_gp(c);
                emit(c, minst_make_3(MI_PPC_SLWI, 4u, loc, mop_vreg_def(b0), mop_vreg_use(s), mop_imm(24)));
                emit(c, minst_make_3(MI_PPC_ANDI, 4u, loc, mop_vreg_def(b1), mop_vreg_use(s), mop_imm(0xFF00)));
                emit(c, minst_make_3(MI_PPC_SLWI, 4u, loc, mop_vreg_def(b1s), mop_vreg_use(b1), mop_imm(8)));
                emit(c, minst_make_3(MI_PPC_SRWI, 4u, loc, mop_vreg_def(b2s), mop_vreg_use(s), mop_imm(8)));
                emit(c, minst_make_3(MI_PPC_ANDI, 4u, loc, mop_vreg_def(b2), mop_vreg_use(b2s), mop_imm(0xFF00)));
                emit(c, minst_make_3(MI_PPC_SRWI, 4u, loc, mop_vreg_def(b3), mop_vreg_use(s), mop_imm(24)));
                emit(c, minst_make_3(MI_PPC_OR, 4u, loc, mop_vreg_def(p0), mop_vreg_use(b0), mop_vreg_use(b1s)));
                emit(c, minst_make_3(MI_PPC_OR, 4u, loc, mop_vreg_def(p1), mop_vreg_use(b2), mop_vreg_use(b3)));
                emit(c, minst_make_3(MI_PPC_OR, 4u, loc, mop_vreg_def(dst), mop_vreg_use(p0), mop_vreg_use(p1)));
            }
            return;
        }

        case PIR_OP_POPCNT: {
            /* Branchless 32-bit SWAR popcount (baseline PPC32 has no popcntw). */
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg x = normalize_int(c, mat_op(c, &inst->operands[0], loc), inst->ty, false, loc);
            MVReg m5 = new_gp(c), m3 = new_gp(c), mf = new_gp(c), m1 = new_gp(c);
            MVReg t1 = new_gp(c), t2 = new_gp(c), x1 = new_gp(c);
            MVReg t3 = new_gp(c), t4 = new_gp(c), t5 = new_gp(c), x2 = new_gp(c);
            MVReg t6 = new_gp(c), t7 = new_gp(c), x3 = new_gp(c), prod = new_gp(c);
            emit_li(c, m5, (int32_t)0x55555555u, loc);
            emit(c, minst_make_3(MI_PPC_SRWI, 4u, loc, mop_vreg_def(t1), mop_vreg_use(x), mop_imm(1)));
            emit(c, minst_make_3(MI_PPC_AND, 4u, loc, mop_vreg_def(t2), mop_vreg_use(t1), mop_vreg_use(m5)));
            emit(c, minst_make_3(MI_PPC_SUB, 4u, loc, mop_vreg_def(x1), mop_vreg_use(x), mop_vreg_use(t2)));
            emit_li(c, m3, (int32_t)0x33333333u, loc);
            emit(c, minst_make_3(MI_PPC_AND, 4u, loc, mop_vreg_def(t3), mop_vreg_use(x1), mop_vreg_use(m3)));
            emit(c, minst_make_3(MI_PPC_SRWI, 4u, loc, mop_vreg_def(t4), mop_vreg_use(x1), mop_imm(2)));
            emit(c, minst_make_3(MI_PPC_AND, 4u, loc, mop_vreg_def(t5), mop_vreg_use(t4), mop_vreg_use(m3)));
            emit(c, minst_make_3(MI_PPC_ADD, 4u, loc, mop_vreg_def(x2), mop_vreg_use(t3), mop_vreg_use(t5)));
            emit_li(c, mf, (int32_t)0x0F0F0F0Fu, loc);
            emit(c, minst_make_3(MI_PPC_SRWI, 4u, loc, mop_vreg_def(t6), mop_vreg_use(x2), mop_imm(4)));
            emit(c, minst_make_3(MI_PPC_ADD, 4u, loc, mop_vreg_def(t7), mop_vreg_use(x2), mop_vreg_use(t6)));
            emit(c, minst_make_3(MI_PPC_AND, 4u, loc, mop_vreg_def(x3), mop_vreg_use(t7), mop_vreg_use(mf)));
            emit_li(c, m1, (int32_t)0x01010101u, loc);
            emit(c, minst_make_3(MI_PPC_MULLW, 4u, loc, mop_vreg_def(prod), mop_vreg_use(x3), mop_vreg_use(m1)));
            emit(c, minst_make_3(MI_PPC_SRWI, 4u, loc, mop_vreg_def(dst), mop_vreg_use(prod), mop_imm(24)));
            return;
        }

        case PIR_OP_CMP_EQ:   case PIR_OP_CMP_NE:
        case PIR_OP_CMP_LT_S: case PIR_OP_CMP_LE_S:
        case PIR_OP_CMP_GT_S: case PIR_OP_CMP_GE_S:
        case PIR_OP_CMP_LT_U: case PIR_OP_CMP_LE_U:
        case PIR_OP_CMP_GT_U: case PIR_OP_CMP_GE_U: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MCond cond = emit_ppc32_int_cmp(c, inst, loc);
            emit_setcc(c, dst, cond, loc);
            return;
        }

        case PIR_OP_SELECT: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t w = ppc_vreg_bytes(inst->ty);

            const PirInst *fcmp = NULL;
            if (inst->operands[0].kind == PIR_OPER_VAL && c->val_def_inst) {
                uint32_t di = c->val_def_inst[inst->operands[0].u.val];
                if (di != PIR_INVALID_ID && c->inst_fused && c->inst_fused[di]) {
                    fcmp = &c->fn->insts.data[di];
                }
            }

            /* Branchless single-bit test select on GP i8/i16/i32:
             *   1) ((x & (1<<k)) != 0) ? C : 0  ==> rlwinm + neg + andi. C  (3 insns, 0 branches!)
             *   2) ((x & (1<<k)) != 0) ? (y ^ C) : y ==> rlwinm + neg + andi. C + xor (4 insns, 0 branches!) */
            if (ppc_rclass(inst->ty) == MREG_CLASS_GP && fcmp &&
                (fcmp->op == PIR_OP_CMP_NE || fcmp->op == PIR_OP_CMP_EQ) &&
                fcmp->operands[0].kind == PIR_OPER_VAL &&
                fcmp->operands[1].kind == PIR_OPER_IMM_INT &&
                pir_isel_eval_imm_u32(&fcmp->operands[1]) == 0u) {
                uint32_t and_di = c->val_def_inst[fcmp->operands[0].u.val];
                if (and_di != PIR_INVALID_ID && c->fn->insts.data[and_di].op == PIR_OP_AND &&
                    c->fn->insts.data[and_di].operands[0].kind == PIR_OPER_VAL &&
                    c->fn->insts.data[and_di].operands[1].kind == PIR_OPER_IMM_INT) {
                    uint32_t mask = pir_isel_eval_imm_u32(&c->fn->insts.data[and_di].operands[1]);
                    uint32_t cmp_bits = pir_scalar_bits(fcmp->operands[0].type.u.scalar, 4u);
                    if (mask != 0u && (mask & (mask - 1u)) == 0u &&
                        (cmp_bits == 32u || mask < (1u << cmp_bits))) {
                        uint32_t bit = 0u, v = mask;
                        while ((v & 1u) == 0u) { v >>= 1u; bit++; }
                        const PirOperand *t_op = (fcmp->op == PIR_OP_CMP_NE) ? &inst->operands[1] : &inst->operands[2];
                        const PirOperand *f_op = (fcmp->op == PIR_OP_CMP_NE) ? &inst->operands[2] : &inst->operands[1];
                        /* Pattern 1: ((x & (1<<k)) != 0) ? C : 0 (aes_byte_mix!) */
                        if (f_op->kind == PIR_OPER_IMM_INT && pir_isel_eval_imm_u32(f_op) == 0u &&
                            t_op->kind == PIR_OPER_IMM_INT) {
                            uint32_t cval = pir_isel_eval_imm_u32(t_op);
                            if (fits_uimm16(cval)) {
                                MVReg x = mat_op(c, &c->fn->insts.data[and_di].operands[0], loc);
                                MVReg b0 = new_gp(c), m0 = new_gp(c);
                                MInst ext = minst_make_3(MI_PPC_SRWI, 4u, loc,
                                    mop_vreg_def(b0), mop_vreg_use(x), mop_imm((int64_t)((32u - bit) & 31u)));
                                ext.aux_id = 1u; ext.aux_width = 31u; ext.aux_lane2 = 31u;
                                emit(c, ext);
                                emit(c, minst_make_2(MI_PPC_NEG, 4u, loc, mop_vreg_def(m0), mop_vreg_use(b0)));
                                emit(c, minst_make_3(MI_PPC_ANDI, 4u, loc,
                                    mop_vreg_def(dst), mop_vreg_use(m0), mop_imm((int64_t)cval)));
                                return;
                            }
                        }
                        /* Pattern 2: ((x & (1<<k)) != 0) ? (y ^ C) : y (crc16_ccitt!) */
                        if (t_op->kind == PIR_OPER_VAL && f_op->kind == PIR_OPER_VAL) {
                            uint32_t xdi = c->val_def_inst[t_op->u.val];
                            if (xdi != PIR_INVALID_ID && c->fn->insts.data[xdi].op == PIR_OP_XOR &&
                                c->fn->insts.data[xdi].operands[0].kind == PIR_OPER_VAL &&
                                c->fn->insts.data[xdi].operands[0].u.val == f_op->u.val &&
                                c->fn->insts.data[xdi].operands[1].kind == PIR_OPER_IMM_INT) {
                                uint32_t cval = pir_isel_eval_imm_u32(&c->fn->insts.data[xdi].operands[1]);
                                if (fits_uimm16(cval)) {
                                    MVReg x = mat_op(c, &c->fn->insts.data[and_di].operands[0], loc);
                                    MVReg y = mat_op(c, f_op, loc);
                                    MVReg b0 = new_gp(c), m0 = new_gp(c), k0 = new_gp(c);
                                    MInst ext = minst_make_3(MI_PPC_SRWI, 4u, loc,
                                        mop_vreg_def(b0), mop_vreg_use(x), mop_imm((int64_t)((32u - bit) & 31u)));
                                    ext.aux_id = 1u; ext.aux_width = 31u; ext.aux_lane2 = 31u;
                                    emit(c, ext);
                                    emit(c, minst_make_2(MI_PPC_NEG, 4u, loc, mop_vreg_def(m0), mop_vreg_use(b0)));
                                    emit(c, minst_make_3(MI_PPC_ANDI, 4u, loc,
                                        mop_vreg_def(k0), mop_vreg_use(m0), mop_imm((int64_t)cval)));
                                    emit(c, minst_make_3(MI_PPC_XOR, 4u, loc,
                                        mop_vreg_def(dst), mop_vreg_use(y), mop_vreg_use(k0)));
                                    return;
                                }
                            }
                        }
                    }
                }
            }

            /* Single-skip conditional select: `dst = fv; if (!cc) goto mb; dst = tv; mb:` (1 branch!) */
            MVReg tv  = mat_op(c, &inst->operands[1], loc);
            MVReg fv  = mat_op(c, &inst->operands[2], loc);
            emit(c, minst_make_2(MI_COPY, w, loc, mop_vreg_def(dst), mop_vreg_use(fv)));

            MCond cc = MCOND_NE;
            if (fcmp && ppc32_is_int_cmp(fcmp->op)) {
                cc = emit_ppc32_int_cmp(c, fcmp, loc);
            } else if (fcmp && ppc32_is_fp_cmp(fcmp->op)) {
                cc = emit_ppc32_fp_cmp(c, fcmp, loc);
            } else if (ppc32_is_known_zext(c, &inst->operands[0], 1u)) {
                MVReg cond = mat_op(c, &inst->operands[0], loc);
                emit_cmp_ri(c, false, cond, 0, loc);
            } else {
                (void)emit_zext_sub(c, mat_op(c, &inst->operands[0], loc), 8u, loc);
            }

            uint32_t tb = mfunc_new_block(c->mf, "sel_t");
            uint32_t mb = mfunc_new_block(c->mf, "sel_m");
            /* If cc is FALSE, skip tb directly to mb; otherwise fall through to tb! */
            MCond inv_cc = MCOND_EQ;
            switch (cc) {
                case MCOND_EQ: inv_cc = MCOND_NE; break;
                case MCOND_NE: inv_cc = MCOND_EQ; break;
                case MCOND_LT: inv_cc = MCOND_GE; break;
                case MCOND_GE: inv_cc = MCOND_LT; break;
                case MCOND_GT: inv_cc = MCOND_LE; break;
                case MCOND_LE: inv_cc = MCOND_GT; break;
                case MCOND_CC: inv_cc = MCOND_CS; break;
                case MCOND_CS: inv_cc = MCOND_CC; break;
                case MCOND_HI: inv_cc = MCOND_LS; break;
                case MCOND_LS: inv_cc = MCOND_HI; break;
                case MCOND_MI: inv_cc = MCOND_PL; break;
                case MCOND_PL: inv_cc = MCOND_MI; break;
                case MCOND_VS: inv_cc = MCOND_VC; break;
                case MCOND_VC: inv_cc = MCOND_VS; break;
                case MCOND_P:  inv_cc = MCOND_NP; break;
                case MCOND_NP: inv_cc = MCOND_P;  break;
            }
            emit(c, minst_make_2(MI_PPC_BC, 4u, loc, mop_cond(inv_cc), mop_block(mb)));
            emit(c, minst_make_1(MI_PPC_B, 4u, loc, mop_block(tb)));
            mfunc_add_edge(c->mf, c->cur_mblk, mb);
            mfunc_add_edge(c->mf, c->cur_mblk, tb);

            c->cur_mblk = tb;
            emit(c, minst_make_2(MI_COPY, w, loc, mop_vreg_def(dst), mop_vreg_use(tv)));
            emit(c, minst_make_1(MI_PPC_B, 4u, loc, mop_block(mb)));
            mfunc_add_edge(c->mf, tb, mb);

            c->cur_mblk = mb;
            return;
        }

        case PIR_OP_ZEXT: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg src = mat_op(c, &inst->operands[0], loc);
            PirScalarType s_sc = inst->operands[0].type.u.scalar;
            uint8_t sw = ppc_mem_bytes(inst->operands[0].type);
            if (sw < 4u && (ppc32_is_known_zext(c, &inst->operands[0], sw) ||
                            pir_isel_demanded_within_bytes(c->val_demanded, c->fn->values.len, inst->results[0], sw))) {
                emit(c, minst_make_2(MI_COPY, 4u, loc, mop_vreg_def(dst), mop_vreg_use(src)));
                return;
            }
            MVReg norm = (s_sc == PIR_SCALAR_I8)  ? emit_zext_sub(c, src, 8u, loc)
                       : (s_sc == PIR_SCALAR_I16) ? emit_zext_sub(c, src, 16u, loc) : src;
            emit(c, minst_make_2(MI_COPY, 4u, loc, mop_vreg_def(dst), mop_vreg_use(norm)));
            return;
        }

        case PIR_OP_SEXT: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg src = mat_op(c, &inst->operands[0], loc);
            if (inst->operands[0].kind == PIR_OPER_VAL && c->val_def_inst) {
                uint32_t di = c->val_def_inst[inst->operands[0].u.val];
                if (di != PIR_INVALID_ID && c->load_signed_ext && c->load_signed_ext[di]) {
                    emit(c, minst_make_2(MI_COPY, 4u, loc, mop_vreg_def(dst), mop_vreg_use(src)));
                    return;
                }
            }
            uint8_t sw = ppc_mem_bytes(inst->operands[0].type);
            if (sw < 4u &&
                pir_isel_demanded_within_bytes(c->val_demanded, c->fn->values.len, inst->results[0], sw)) {
                emit(c, minst_make_2(MI_COPY, 4u, loc, mop_vreg_def(dst), mop_vreg_use(src)));
                return;
            }
            PirScalarType s_sc = inst->operands[0].type.u.scalar;
            MVReg norm = (s_sc == PIR_SCALAR_I8)  ? emit_sext_sub(c, src, 8u, loc)
                       : (s_sc == PIR_SCALAR_I16) ? emit_sext_sub(c, src, 16u, loc) : src;
            emit(c, minst_make_2(MI_COPY, 4u, loc, mop_vreg_def(dst), mop_vreg_use(norm)));
            return;
        }

        case PIR_OP_TRUNC:
        case PIR_OP_PTRTOINT:
        case PIR_OP_INTTOPTR:
        case PIR_OP_ADDRSPACECAST: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg src = mat_op(c, &inst->operands[0], loc);
            emit(c, minst_make_2(MI_COPY, 4u, loc, mop_vreg_def(dst), mop_vreg_use(src)));
            return;
        }

        case PIR_OP_BITCAST: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MRegClass drc = ppc_rclass(inst->ty);
            if (inst->operands[0].kind == PIR_OPER_IMM_INT && drc == MREG_CLASS_FP) {
                uint64_t raw = inst->operands[0].u.imm_int.is_negative
                               ? (UINT64_C(0) - inst->operands[0].u.imm_int.lo)
                               : inst->operands[0].u.imm_int.lo;
                emit_imm_fp(c, dst, raw, ppc_vreg_bytes(inst->ty), loc);
                return;
            }
            MVReg src = mat_op(c, &inst->operands[0], loc);
            MRegClass src_rc = c->mf->vregs.data[src].rclass;
            if (drc == src_rc) {
                emit(c, minst_make_2(MI_COPY, ppc_vreg_bytes(inst->ty), loc,
                    mop_vreg_def(dst), mop_vreg_use(src)));
            } else if (drc == MREG_CLASS_FP) {
                /* i32 -> f32 via 8B frame conversion slot */
                MVReg p0 = emit_conv_slot_addr(c, 0, loc);
                emit(c, minst_make_3(MI_PPC_ST, 4u, loc, mop_vreg_use(src), mop_vreg_use(p0), mop_imm(0)));
                emit(c, minst_make_3(MI_PPC_FLD, 4u, loc, mop_vreg_def(dst), mop_vreg_use(p0), mop_imm(0)));
            } else {
                /* f32 -> i32 via 8B frame conversion slot */
                MVReg p0 = emit_conv_slot_addr(c, 0, loc);
                emit(c, minst_make_3(MI_PPC_FST, 4u, loc, mop_vreg_use(src), mop_vreg_use(p0), mop_imm(0)));
                emit(c, minst_make_3(MI_PPC_LD, 4u, loc, mop_vreg_def(dst), mop_vreg_use(p0), mop_imm(0)));
            }
            return;
        }

        case PIR_OP_FADD: case PIR_OP_FSUB: case PIR_OP_FMUL: case PIR_OP_FDIV: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg lhs = mat_op(c, &inst->operands[0], loc);
            MVReg rhs = mat_op(c, &inst->operands[1], loc);
            uint8_t w = ppc_vreg_bytes(inst->ty);
            MOpcode fop = (inst->op == PIR_OP_FADD) ? MI_PPC_FADD
                        : (inst->op == PIR_OP_FSUB) ? MI_PPC_FSUB
                        : (inst->op == PIR_OP_FMUL) ? MI_PPC_FMUL : MI_PPC_FDIV;
            emit(c, minst_make_3(fop, w, loc, mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(rhs)));
            return;
        }

        case PIR_OP_FMA: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg fa  = mat_op(c, &inst->operands[0], loc);
            MVReg fb  = mat_op(c, &inst->operands[1], loc);
            MVReg fc  = mat_op(c, &inst->operands[2], loc);
            uint8_t w = ppc_vreg_bytes(inst->ty);
            emit(c, minst_make_4(MI_T2_FMADD, w, loc,
                mop_vreg_def(dst), mop_vreg_use(fa), mop_vreg_use(fb), mop_vreg_use(fc)));
            return;
        }

        case PIR_OP_FNEG: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg src = mat_op(c, &inst->operands[0], loc);
            emit(c, minst_make_2(MI_PPC_FNEG, ppc_vreg_bytes(inst->ty), loc,
                mop_vreg_def(dst), mop_vreg_use(src)));
            return;
        }

        case PIR_OP_FPEXT: {
            /* On PowerPC FPU, every f32 in an FPR is already represented as an IEEE double! */
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg src = mat_op(c, &inst->operands[0], loc);
            emit(c, minst_make_2(MI_COPY, 8u, loc, mop_vreg_def(dst), mop_vreg_use(src)));
            return;
        }

        case PIR_OP_FPTRUNC: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg src = mat_op(c, &inst->operands[0], loc);
            emit(c, minst_make_2(MI_PPC_FRSP, 4u, loc, mop_vreg_def(dst), mop_vreg_use(src)));
            return;
        }

        case PIR_OP_SITOFP:
        case PIR_OP_UITOFP: {
            MVReg dst = c->val_vreg[inst->results[0]];
            bool is_s = (inst->op == PIR_OP_SITOFP);
            MVReg src = normalize_int(c, mat_op(c, &inst->operands[0], loc), inst->operands[0].type, is_s, loc);
            uint8_t w = ppc_vreg_bytes(inst->ty);
            if (w == 8u) {
                emit_itof_f64(c, dst, src, is_s, loc);
            } else {
                MVReg d64 = new_fp(c, 8u);
                emit_itof_f64(c, d64, src, is_s, loc);
                emit(c, minst_make_2(MI_PPC_FRSP, 4u, loc, mop_vreg_def(dst), mop_vreg_use(d64)));
            }
            return;
        }

        case PIR_OP_FPTOSI:
        case PIR_OP_FPTOUI: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg src = mat_op(c, &inst->operands[0], loc);
            bool is_s = (inst->op == PIR_OP_FPTOSI);
            bool is_trap = (inst->flags & PIR_FLAG_TRAP) != 0u;
            /* PIR default for flagless fptosi/fptoui is saturating ([sat]). */
            bool is_sat = !is_trap && (inst->flags & PIR_FLAG_UNSAFE) == 0u;
            PirScalarType dsc = inst->ty.u.scalar;

            int64_t  imin = is_s ? ((dsc == PIR_SCALAR_I8) ? -128 : (dsc == PIR_SCALAR_I16) ? -32768 : INT32_MIN) : 0;
            uint64_t imax = is_s ? ((dsc == PIR_SCALAR_I8) ? 127u : (dsc == PIR_SCALAR_I16) ? 32767u : (uint64_t)INT32_MAX)
                                 : ((dsc == PIR_SCALAR_I8) ? 255u : (dsc == PIR_SCALAR_I16) ? 65535u : UINT32_MAX);
            double dmin = (double)imin;
            double dmin_trap_excl = (double)imin - 1.0;
            double dmax_excl = is_s
                ? ((dsc == PIR_SCALAR_I8) ? 128.0 : (dsc == PIR_SCALAR_I16) ? 32768.0 : 2147483648.0)
                : ((dsc == PIR_SCALAR_I8) ? 256.0 : (dsc == PIR_SCALAR_I16) ? 65536.0 : 4294967296.0);
            uint64_t bmin = 0u, bmin_trap = 0u, bmax = 0u;
            memcpy(&bmin, &dmin, 8u);
            memcpy(&bmin_trap, &dmin_trap_excl, 8u);
            memcpy(&bmax, &dmax_excl, 8u);

            if (is_trap) {
                /* Trap on NaN, trunc(src) < imin (i.e. src <= imin - 1.0), or >= dmax_excl */
                emit(c, minst_make_2(MI_PPC_FCMPU, 8u, loc, mop_vreg_use(src), mop_vreg_use(src)));
                emit_bc_trap(c, MCOND_VS, loc); /* unordered = NaN */

                MVReg fmin = new_fp(c, 8u);
                emit_imm_fp(c, fmin, bmin_trap, 8u, loc);
                emit(c, minst_make_2(MI_PPC_FCMPU, 8u, loc, mop_vreg_use(src), mop_vreg_use(fmin)));
                emit_bc_trap(c, MCOND_LE, loc);

                MVReg fmax = new_fp(c, 8u);
                emit_imm_fp(c, fmax, bmax, 8u, loc);
                emit(c, minst_make_2(MI_PPC_FCMPU, 8u, loc, mop_vreg_use(src), mop_vreg_use(fmax)));
                emit_bc_trap(c, MCOND_GE, loc);
            }

            if (is_sat) {
                /* Saturating: NaN -> 0, < dmin -> imin, >= dmax_excl -> imax */
                uint32_t nan_b  = mfunc_new_block(c->mf, "fsat_nan");
                uint32_t chk_lo = mfunc_new_block(c->mf, "fsat_lo");
                uint32_t lo_b   = mfunc_new_block(c->mf, "fsat_min");
                uint32_t chk_hi = mfunc_new_block(c->mf, "fsat_hi");
                uint32_t hi_b   = mfunc_new_block(c->mf, "fsat_max");
                uint32_t conv_b = mfunc_new_block(c->mf, "fsat_cv");
                uint32_t done_b = mfunc_new_block(c->mf, "fsat_dn");

                emit(c, minst_make_2(MI_PPC_FCMPU, 8u, loc, mop_vreg_use(src), mop_vreg_use(src)));
                emit(c, minst_make_2(MI_PPC_BC, 4u, loc, mop_cond(MCOND_VS), mop_block(nan_b)));
                emit(c, minst_make_1(MI_PPC_B, 4u, loc, mop_block(chk_lo)));
                mfunc_add_edge(c->mf, c->cur_mblk, nan_b);
                mfunc_add_edge(c->mf, c->cur_mblk, chk_lo);

                c->cur_mblk = nan_b;
                emit_li(c, dst, 0, loc);
                emit(c, minst_make_1(MI_PPC_B, 4u, loc, mop_block(done_b)));
                mfunc_add_edge(c->mf, nan_b, done_b);

                c->cur_mblk = chk_lo;
                MVReg fmin = new_fp(c, 8u);
                emit_imm_fp(c, fmin, bmin, 8u, loc);
                emit(c, minst_make_2(MI_PPC_FCMPU, 8u, loc, mop_vreg_use(src), mop_vreg_use(fmin)));
                emit(c, minst_make_2(MI_PPC_BC, 4u, loc, mop_cond(MCOND_LT), mop_block(lo_b)));
                emit(c, minst_make_1(MI_PPC_B, 4u, loc, mop_block(chk_hi)));
                mfunc_add_edge(c->mf, chk_lo, lo_b);
                mfunc_add_edge(c->mf, chk_lo, chk_hi);

                c->cur_mblk = lo_b;
                emit_li(c, dst, (int32_t)imin, loc);
                emit(c, minst_make_1(MI_PPC_B, 4u, loc, mop_block(done_b)));
                mfunc_add_edge(c->mf, lo_b, done_b);

                c->cur_mblk = chk_hi;
                MVReg fmax = new_fp(c, 8u);
                emit_imm_fp(c, fmax, bmax, 8u, loc);
                emit(c, minst_make_2(MI_PPC_FCMPU, 8u, loc, mop_vreg_use(src), mop_vreg_use(fmax)));
                emit(c, minst_make_2(MI_PPC_BC, 4u, loc, mop_cond(MCOND_GE), mop_block(hi_b)));
                emit(c, minst_make_1(MI_PPC_B, 4u, loc, mop_block(conv_b)));
                mfunc_add_edge(c->mf, chk_hi, hi_b);
                mfunc_add_edge(c->mf, chk_hi, conv_b);

                c->cur_mblk = hi_b;
                emit_li(c, dst, (int32_t)(uint32_t)imax, loc);
                emit(c, minst_make_1(MI_PPC_B, 4u, loc, mop_block(done_b)));
                mfunc_add_edge(c->mf, hi_b, done_b);

                c->cur_mblk = conv_b;
                if (!is_s && dsc == PIR_SCALAR_I32) {
                    emit_fptoui32_split(c, dst, src, done_b, loc);
                } else {
                    emit_fctiwz_to_gp(c, dst, src, loc);
                    emit(c, minst_make_1(MI_PPC_B, 4u, loc, mop_block(done_b)));
                    mfunc_add_edge(c->mf, conv_b, done_b);
                }
                c->cur_mblk = done_b;
                return;
            }

            /* Non-sat path (already trapped if is_trap) */
            if (!is_s && dsc == PIR_SCALAR_I32) {
                uint32_t done_b = mfunc_new_block(c->mf, "fu_dn");
                emit_fptoui32_split(c, dst, src, done_b, loc);
                c->cur_mblk = done_b;
            } else {
                emit_fctiwz_to_gp(c, dst, src, loc);
            }
            return;
        }

        case PIR_OP_FCMP_OEQ: case PIR_OP_FCMP_ONE:
        case PIR_OP_FCMP_OLT: case PIR_OP_FCMP_OLE:
        case PIR_OP_FCMP_OGT: case PIR_OP_FCMP_OGE:
        case PIR_OP_FCMP_UEQ: case PIR_OP_FCMP_UNE:
        case PIR_OP_FCMP_ULT: case PIR_OP_FCMP_ULE:
        case PIR_OP_FCMP_UGT: case PIR_OP_FCMP_UGE: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MCond cc = emit_ppc32_fp_cmp(c, inst, loc);
            emit_setcc(c, dst, cc, loc);
            return;
        }

        case PIR_OP_ALLOCA_PTR: {
            PirValueId res = inst->results[0];
            MVReg dst = c->val_vreg[res];
            uint32_t sid = c->alloca_slot[res];
            emit(c, minst_make_3(MI_FRAME_ADDR, 4u, loc, mop_vreg_def(dst), mop_slot(sid), mop_imm(0)));
            return;
        }

        case PIR_OP_ALLOCA_DYN: {
            /* SysV PPC32 dynamic alloca: keep backchain word at 0(sp) valid & 16B-aligned!
             * Also leave 8 bytes of header at sp+0..sp+7, return sp + 8? Even simpler:
             * round sz up to 16B (min 16B), allocate (sz + 16), copy backchain *(sp) -> *(new_sp),
             * return new_sp + 16 (leaves full 16B header/outarg margin below returned buffer!). */
            c->mf->has_alloca_dyn = true;
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg sz  = mat_op(c, &inst->operands[0], loc);
            uint32_t al = inst->align > 16u ? inst->align : 16u;
            MVReg bc = new_gp(c), cur_sp = new_gp(c), sz_pad = new_gp(c), nsp = new_gp(c);

            MInst gsp = minst_make(MI_PPC_MOV_SP, 4u, loc);
            gsp.aux_id = 0u; gsp.op_count = 1u; gsp.ops[0] = mop_vreg_def(cur_sp);
            emit(c, gsp);

            emit(c, minst_make_3(MI_PPC_LD, 4u, loc, mop_vreg_def(bc), mop_vreg_use(cur_sp), mop_imm(0)));

            /* sz_al = (sz + 15) & ~15 */
            emit(c, minst_make_3(MI_PPC_ADDI, 4u, loc, mop_vreg_def(sz_pad), mop_vreg_use(sz), mop_imm(15)));

            MVReg m16 = new_gp(c), sz_al = new_gp(c);
            emit_li(c, m16, -16, loc);
            emit(c, minst_make_3(MI_PPC_AND, 4u, loc,
                mop_vreg_def(sz_al), mop_vreg_use(sz_pad), mop_vreg_use(m16)));

            /* raw_dst = cur_sp - sz_al; align down to al so dst % al == 0, then nsp = dst - 16. */
            MVReg raw_dst = (al > 16u) ? new_gp(c) : dst;
            emit(c, minst_make_3(MI_PPC_SUB, 4u, loc,
                mop_vreg_def(raw_dst), mop_vreg_use(cur_sp), mop_vreg_use(sz_al)));

            if (al > 16u) {
                MVReg mal = new_gp(c);
                emit_li(c, mal, -(int32_t)al, loc);
                emit(c, minst_make_3(MI_PPC_AND, 4u, loc,
                    mop_vreg_def(dst), mop_vreg_use(raw_dst), mop_vreg_use(mal)));
            }

            /* Reserve 16B header below dst (nsp is guaranteed 16B-aligned since al >= 16). */
            emit(c, minst_make_3(MI_PPC_ADDI, 4u, loc, mop_vreg_def(nsp), mop_vreg_use(dst), mop_imm(-16)));

            /* Store backchain at 0(nsp), update sp = nsp, return dst */
            emit(c, minst_make_3(MI_PPC_ST, 4u, loc, mop_vreg_use(bc), mop_vreg_use(nsp), mop_imm(0)));

            MInst ssp = minst_make(MI_PPC_MOV_SP, 4u, loc);
            ssp.aux_id = 1u; ssp.op_count = 1u; ssp.ops[0] = mop_vreg_use(nsp);
            emit(c, ssp);
            return;
        }

        case PIR_OP_STACKSAVE: {
            c->mf->has_alloca_dyn = true;
            MVReg dst = c->val_vreg[inst->results[0]];
            MInst gsp = minst_make(MI_PPC_MOV_SP, 4u, loc);
            gsp.aux_id = 0u; gsp.op_count = 1u; gsp.ops[0] = mop_vreg_def(dst);
            emit(c, gsp);
            return;
        }

        case PIR_OP_STACKRESTORE: {
            c->mf->has_alloca_dyn = true;
            MVReg src = mat_op(c, &inst->operands[0], loc);
            MInst ssp = minst_make(MI_PPC_MOV_SP, 4u, loc);
            ssp.aux_id = 1u; ssp.op_count = 1u; ssp.ops[0] = mop_vreg_use(src);
            emit(c, ssp);
            return;
        }

        case PIR_OP_PTR_ADD: {
            MVReg dst  = c->val_vreg[inst->results[0]];
            MVReg base = mat_op(c, &inst->operands[0], loc);
            if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                int32_t off = (int32_t)pir_isel_eval_imm_u32(&inst->operands[1]);
                if (off == 0) {
                    emit(c, minst_make_2(MI_COPY, 4u, loc, mop_vreg_def(dst), mop_vreg_use(base)));
                    return;
                }
                if (fits_simm16(off)) {
                    emit(c, minst_make_3(MI_PPC_ADDI, 4u, loc,
                        mop_vreg_def(dst), mop_vreg_use(base), mop_imm(off)));
                    return;
                }
            }
            MVReg idx = mat_op(c, &inst->operands[1], loc);
            emit(c, minst_make_3(MI_PPC_ADD, 4u, loc,
                mop_vreg_def(dst), mop_vreg_use(base), mop_vreg_use(idx)));
            return;
        }

        case PIR_OP_LOAD: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t w = ppc_mem_bytes(inst->ty);
            bool fp = (ppc_rclass(inst->ty) == MREG_CLASS_FP);
            bool is_sext = (!fp && c->load_signed_ext && c->load_signed_ext[inst_idx]);
            for (uint32_t li = 0u; li < c->n_lsr_loops; ++li) {
                if (c->lsr_loops[li].loop_blk != cur_blk) continue;
                for (uint32_t pi = 0u; pi < c->lsr_loops[li].n_pivs; ++pi) {
                    const PpcLsrPiv *p = &c->lsr_loops[li].pivs[pi];
                    if (p->mem_inst != inst_idx) continue;
                    if (p->use_update && !fp) {
                        MInst ld = minst_make_3(MI_PPC_LD, w, loc,
                            mop_vreg_def_ec(dst), mop_vreg_defuse(p->piv_vreg),
                            mop_imm((int64_t)p->const_step));
                        ld.is_signed = is_sext;
                        ld.aux_id    = 2u; /* lbzu/lhzu/lhau/lwzu */
                        emit(c, ld);
                        return;
                    }
                    MInst ld = minst_make_3(fp ? MI_PPC_FLD : MI_PPC_LD, w, loc,
                        mop_vreg_def(dst), mop_vreg_use(p->piv_vreg), mop_imm(0));
                    ld.is_signed = is_sext;
                    emit(c, ld);
                    if (p->is_const_step) {
                        emit(c, minst_make_3(MI_PPC_ADDI, 4u, loc,
                            mop_vreg_def(p->piv_vreg), mop_vreg_use(p->piv_vreg),
                            mop_imm((int64_t)p->const_step)));
                    } else {
                        emit(c, minst_make_3(MI_PPC_ADD, 4u, loc,
                            mop_vreg_def(p->piv_vreg), mop_vreg_use(p->piv_vreg),
                            mop_vreg_use(p->stride_vreg)));
                    }
                    return;
                }
            }
            bool is_slot = false;
            uint32_t sid = UINT32_MAX;
            MVReg base = MVREG_NONE;
            int64_t disp = 0;
            if (ppc32_resolve_mem_addr(c, &inst->operands[0], cur_blk, &is_slot, &sid, &base, &disp)) {
                if (is_slot) {
                    MInst ld = minst_make_3(MI_LOAD_SLOT, w, loc,
                        mop_vreg_def(dst), mop_slot(sid), mop_imm(disp));
                    ld.is_signed = is_sext;
                    emit(c, ld);
                    return;
                }
                MInst ld = minst_make_3(fp ? MI_PPC_FLD : MI_PPC_LD, w, loc,
                    mop_vreg_def(dst), mop_vreg_use(base), mop_imm(disp));
                ld.is_signed = is_sext;
                emit(c, ld);
                return;
            }
            MVReg ptr = mat_op(c, &inst->operands[0], loc);
            MInst ld = minst_make_3(fp ? MI_PPC_FLD : MI_PPC_LD, w, loc,
                mop_vreg_def(dst), mop_vreg_use(ptr), mop_imm(0));
            ld.is_signed = is_sext;
            emit(c, ld);
            return;
        }

        case PIR_OP_STORE: {
            MVReg val = mat_op(c, &inst->operands[0], loc);
            uint8_t w = ppc_mem_bytes(inst->ty);
            bool fp = (ppc_rclass(inst->ty) == MREG_CLASS_FP);
            for (uint32_t li = 0u; li < c->n_lsr_loops; ++li) {
                if (c->lsr_loops[li].loop_blk != cur_blk) continue;
                for (uint32_t pi = 0u; pi < c->lsr_loops[li].n_pivs; ++pi) {
                    const PpcLsrPiv *p = &c->lsr_loops[li].pivs[pi];
                    if (p->mem_inst != inst_idx) continue;
                    if (p->use_update && !fp) {
                        MInst st = minst_make_3(MI_PPC_ST, w, loc,
                            mop_vreg_use(val), mop_vreg_defuse(p->piv_vreg),
                            mop_imm((int64_t)p->const_step));
                        st.aux_id = 2u; /* stbu/sthu/stwu */
                        emit(c, st);
                        return;
                    }
                    emit(c, minst_make_3(fp ? MI_PPC_FST : MI_PPC_ST, w, loc,
                        mop_vreg_use(val), mop_vreg_use(p->piv_vreg), mop_imm(0)));
                    if (p->is_const_step) {
                        emit(c, minst_make_3(MI_PPC_ADDI, 4u, loc,
                            mop_vreg_def(p->piv_vreg), mop_vreg_use(p->piv_vreg),
                            mop_imm((int64_t)p->const_step)));
                    } else {
                        emit(c, minst_make_3(MI_PPC_ADD, 4u, loc,
                            mop_vreg_def(p->piv_vreg), mop_vreg_use(p->piv_vreg),
                            mop_vreg_use(p->stride_vreg)));
                    }
                    return;
                }
            }
            bool is_slot = false;
            uint32_t sid = UINT32_MAX;
            MVReg base = MVREG_NONE;
            int64_t disp = 0;
            if (ppc32_resolve_mem_addr(c, &inst->operands[1], cur_blk, &is_slot, &sid, &base, &disp)) {
                if (is_slot) {
                    emit(c, minst_make_3(MI_STORE_SLOT, w, loc,
                        mop_vreg_use(val), mop_slot(sid), mop_imm(disp)));
                    return;
                }
                emit(c, minst_make_3(fp ? MI_PPC_FST : MI_PPC_ST, w, loc,
                    mop_vreg_use(val), mop_vreg_use(base), mop_imm(disp)));
                return;
            }
            MVReg ptr = mat_op(c, &inst->operands[1], loc);
            emit(c, minst_make_3(fp ? MI_PPC_FST : MI_PPC_ST, w, loc,
                mop_vreg_use(val), mop_vreg_use(ptr), mop_imm(0)));
            return;
        }

        case PIR_OP_MEMCPY:
        case PIR_OP_MEMMOVE:
        case PIR_OP_MEMSET: {
            c->mf->has_calls = true;
            MVReg a0 = mat_op(c, &inst->operands[0], loc);
            MVReg a1 = mat_op(c, &inst->operands[1], loc);
            MVReg a2 = mat_op(c, &inst->operands[2], loc);
            if (inst->op == PIR_OP_MEMSET) a1 = emit_zext_sub(c, a1, 8u, loc);

            MVReg f0 = new_gp(c), f1 = new_gp(c), f2 = new_gp(c);
            c->mf->vregs.data[f0].fixed_preg = PPC_R3;
            c->mf->vregs.data[f1].fixed_preg = PPC_R4;
            c->mf->vregs.data[f2].fixed_preg = PPC_R5;

            MInst c0 = minst_make(MI_COPY, 4u, loc);
            c0.op_count = 2u; c0.ops[0] = mop_vreg_def(f0); c0.ops[1] = mop_vreg_use(a0); emit(c, c0);
            MInst c1 = minst_make(MI_COPY, 4u, loc);
            c1.op_count = 2u; c1.ops[0] = mop_vreg_def(f1); c1.ops[1] = mop_vreg_use(a1); emit(c, c1);
            MInst c2 = minst_make(MI_COPY, 4u, loc);
            c2.op_count = 2u; c2.ops[0] = mop_vreg_def(f2); c2.ops[1] = mop_vreg_use(a2); emit(c, c2);

            const char *sym = (inst->op == PIR_OP_MEMCPY)  ? "memcpy"
                            : (inst->op == PIR_OP_MEMMOVE) ? "memmove" : "memset";
            MInst cl = minst_make(MI_PPC_CALL, 4u, loc);
            cl.is_call = true; cl.op_count = 1u; cl.ops[0] = mop_sym(sym, 0, true, false, false);
            emit(c, cl);
            return;
        }

        case PIR_OP_FENCE: {
            MInst f = minst_make(MI_PPC_SYNC, 4u, loc);
            f.aux_id = (uint32_t)inst->order;
            emit(c, f);
            return;
        }

        case PIR_OP_ATOMIC_LOAD: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg ptr = mat_op(c, &inst->operands[0], loc);
            uint8_t w = ppc_mem_bytes(inst->ty);
            if (inst->order == PIR_ORDER_SEQ_CST) {
                MInst f0 = minst_make(MI_PPC_SYNC, 4u, loc);
                f0.aux_id = (uint32_t)PIR_ORDER_SEQ_CST;
                emit(c, f0);
            }
            emit(c, minst_make_3(MI_PPC_LD, w, loc, mop_vreg_def(dst), mop_vreg_use(ptr), mop_imm(0)));
            if (inst->order == PIR_ORDER_ACQUIRE || inst->order == PIR_ORDER_SEQ_CST) {
                MInst f1 = minst_make(MI_PPC_SYNC, 4u, loc);
                f1.aux_id = (uint32_t)PIR_ORDER_ACQUIRE;
                emit(c, f1);
            }
            return;
        }

        case PIR_OP_ATOMIC_STORE: {
            MVReg val = mat_op(c, &inst->operands[0], loc);
            MVReg ptr = mat_op(c, &inst->operands[1], loc);
            uint8_t w = ppc_mem_bytes(inst->ty);
            if (inst->order == PIR_ORDER_RELEASE || inst->order == PIR_ORDER_SEQ_CST) {
                MInst f0 = minst_make(MI_PPC_SYNC, 4u, loc);
                f0.aux_id = (uint32_t)PIR_ORDER_RELEASE;
                emit(c, f0);
            }
            emit(c, minst_make_3(MI_PPC_ST, w, loc, mop_vreg_use(val), mop_vreg_use(ptr), mop_imm(0)));
            if (inst->order == PIR_ORDER_SEQ_CST) {
                MInst f1 = minst_make(MI_PPC_SYNC, 4u, loc);
                f1.aux_id = (uint32_t)PIR_ORDER_SEQ_CST;
                emit(c, f1);
            }
            return;
        }

        case PIR_OP_ATOMIC_RMW: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg ptr = mat_op(c, &inst->operands[0], loc);
            MVReg val = mat_op(c, &inst->operands[1], loc);
            uint8_t w = ppc_mem_bytes(inst->ty);
            /* Pin to r3..r5 so r11/r12/r0 scratch regs in the LL/SC loop never collide. */
            MVReg p_old = new_gp(c); c->mf->vregs.data[p_old].fixed_preg = PPC_R3;
            MVReg p_ptr = new_gp(c); c->mf->vregs.data[p_ptr].fixed_preg = PPC_R4;
            MVReg p_val = new_gp(c); c->mf->vregs.data[p_val].fixed_preg = PPC_R5;

            MInst cp1 = minst_make(MI_COPY, 4u, loc);
            cp1.op_count = 2u; cp1.ops[0] = mop_vreg_def(p_ptr); cp1.ops[1] = mop_vreg_use(ptr); emit(c, cp1);
            MInst cp2 = minst_make(MI_COPY, 4u, loc);
            cp2.op_count = 2u; cp2.ops[0] = mop_vreg_def(p_val); cp2.ops[1] = mop_vreg_use(val); emit(c, cp2);

            MInst rmw = minst_make_3(MI_PPC_ATOMIC_RMW, w, loc,
                mop_vreg_def_ec(p_old), mop_vreg_use(p_ptr), mop_vreg_use(p_val));
            rmw.aux_id   = (uint32_t)inst->rmw_op;
            rmw.aux_id2  = (uint32_t)inst->order;
            emit(c, rmw);

            MInst co = minst_make(MI_COPY, 4u, loc);
            co.op_count = 2u; co.ops[0] = mop_vreg_def(dst); co.ops[1] = mop_vreg_use(p_old); emit(c, co);
            return;
        }

        case PIR_OP_ATOMIC_CMPXCHG: {
            MVReg old_v = c->val_vreg[inst->results[0]];
            MVReg ok_v  = c->val_vreg[inst->results[1]];
            MVReg ptr   = mat_op(c, &inst->operands[0], loc);
            MVReg exp_v = mat_op(c, &inst->operands[1], loc);
            MVReg des_v = mat_op(c, &inst->operands[2], loc);
            uint8_t w   = ppc_mem_bytes(inst->ty);
            /* Pin all 5 operands to r3..r7 so high pressure never exceeds 3 spill scratches. */
            MVReg p_old = new_gp(c); c->mf->vregs.data[p_old].fixed_preg = PPC_R3;
            MVReg p_ok  = new_gp(c); c->mf->vregs.data[p_ok].fixed_preg  = PPC_R4;
            MVReg p_ptr = new_gp(c); c->mf->vregs.data[p_ptr].fixed_preg = PPC_R5;
            MVReg p_exp = new_gp(c); c->mf->vregs.data[p_exp].fixed_preg = PPC_R6;
            MVReg p_des = new_gp(c); c->mf->vregs.data[p_des].fixed_preg = PPC_R7;

            MInst cp1 = minst_make(MI_COPY, 4u, loc);
            cp1.op_count = 2u; cp1.ops[0] = mop_vreg_def(p_ptr); cp1.ops[1] = mop_vreg_use(ptr); emit(c, cp1);
            MInst cp2 = minst_make(MI_COPY, 4u, loc);
            cp2.op_count = 2u; cp2.ops[0] = mop_vreg_def(p_exp); cp2.ops[1] = mop_vreg_use(exp_v); emit(c, cp2);
            MInst cp3 = minst_make(MI_COPY, 4u, loc);
            cp3.op_count = 2u; cp3.ops[0] = mop_vreg_def(p_des); cp3.ops[1] = mop_vreg_use(des_v); emit(c, cp3);

            MInst cas = minst_make(MI_PPC_ATOMIC_CAS, w, loc);
            cas.aux_id   = (uint32_t)inst->order;
            cas.aux_id2  = (uint32_t)inst->fail_order;
            cas.op_count = 5u;
            cas.ops[0]   = mop_vreg_def_ec(p_old);
            cas.ops[1]   = mop_vreg_def_ec(p_ok);
            cas.ops[2]   = mop_vreg_use(p_ptr);
            cas.ops[3]   = mop_vreg_use(p_exp);
            cas.ops[4]   = mop_vreg_use(p_des);
            emit(c, cas);

            MInst co1 = minst_make(MI_COPY, 4u, loc);
            co1.op_count = 2u; co1.ops[0] = mop_vreg_def(old_v); co1.ops[1] = mop_vreg_use(p_old); emit(c, co1);
            MInst co2 = minst_make(MI_COPY, 4u, loc);
            co2.op_count = 2u; co2.ops[0] = mop_vreg_def(ok_v); co2.ops[1] = mop_vreg_use(p_ok); emit(c, co2);
            return;
        }

        case PIR_OP_VA_START: {
            MVReg ap = mat_op(c, &inst->operands[0], loc);
            emit(c, minst_make_1(MI_VA_START, 4u, loc, mop_vreg_use(ap)));
            return;
        }

        case PIR_OP_CALL:
        case PIR_OP_CALL_INDIRECT:
            isel_call(c, inst, loc);
            return;

        case PIR_OP_JMP: {
            uint32_t skip_pi = UINT32_MAX;
            for (uint32_t li = 0u; li < c->n_lsr_loops; ++li) {
                const PpcLsrLoop *lp = &c->lsr_loops[li];
                if (lp->pre_blk == cur_blk && inst->targets[0].target == lp->loop_blk) {
                    /* Loop preheader setup: load CTR with trip count + initialize pointer IVs! */
                    MVReg lim_v = MVREG_NONE;
                    if (lp->limit_is_imm) {
                        lim_v = new_gp(c);
                        emit_li(c, lim_v, (int32_t)lp->limit_imm, loc);
                    } else {
                        lim_v = mat_op(c, &lp->limit_op, loc);
                    }
                    MInst mtc = minst_make_1(MI_PPC_MTLR, 4u, loc, mop_vreg_use(lim_v));
                    mtc.aux_id = 1u; /* mtctr */
                    emit(c, mtc);
                    for (uint32_t pi = 0u; pi < lp->n_pivs; ++pi) {
                        const PpcLsrPiv *p = &lp->pivs[pi];
                        MVReg base_v = MVREG_NONE;
                        if (p->base_op.kind == PIR_OPER_VAL &&
                            c->alloca_slot[p->base_op.u.val] != UINT32_MAX) {
                            base_v = new_gp(c);
                            emit(c, minst_make_3(MI_FRAME_ADDR, 4u, loc,
                                mop_vreg_def(base_v), mop_slot(c->alloca_slot[p->base_op.u.val]),
                                mop_imm(0)));
                        } else {
                            base_v = mat_op(c, &p->base_op, loc);
                        }
                        if (p->use_update) {
                            emit(c, minst_make_3(MI_PPC_ADDI, 4u, loc,
                                mop_vreg_def(p->piv_vreg), mop_vreg_use(base_v),
                                mop_imm(-(int64_t)p->const_step)));
                        } else {
                            emit(c, minst_make_2(MI_COPY, 4u, loc,
                                mop_vreg_def(p->piv_vreg), mop_vreg_use(base_v)));
                            if (!p->is_const_step) {
                                MVReg sv = mat_op(c, &p->stride_op, loc);
                                if (p->stride_sh > 0u) {
                                    emit(c, minst_make_3(MI_PPC_SLWI, 4u, loc,
                                        mop_vreg_def(p->stride_vreg), mop_vreg_use(sv),
                                        mop_imm((int64_t)p->stride_sh)));
                                } else {
                                    emit(c, minst_make_2(MI_COPY, 4u, loc,
                                        mop_vreg_def(p->stride_vreg), mop_vreg_use(sv)));
                                }
                            }
                        }
                    }
                    skip_pi = lp->iv_pi;
                    break;
                }
                if (lp->back_blk == cur_blk && lp->back_blk != lp->loop_blk &&
                    inst->targets[0].target == lp->loop_blk) {
                    skip_pi = lp->iv_pi;
                    break;
                }
            }
            emit_branch_pcopy_skip(c, &inst->targets[0], skip_pi, loc);
            uint32_t dst_mb = c->blk_map[inst->targets[0].target];
            emit(c, minst_make_1(MI_PPC_B, 4u, loc, mop_block(dst_mb)));
            mfunc_add_edge(c->mf, c->cur_mblk, dst_mb);
            return;
        }

        case PIR_OP_BR: {
            for (uint32_t li = 0u; li < c->n_lsr_loops; ++li) {
                const PpcLsrLoop *lp = &c->lsr_loops[li];
                if (lp->loop_blk != cur_blk) continue;
                /* Step any multi-use non-update pointer IVs at end of loop body. */
                for (uint32_t pi = 0u; pi < lp->n_pivs; ++pi) {
                    const PpcLsrPiv *p = &lp->pivs[pi];
                    if (p->use_update || p->mem_inst != PIR_INVALID_ID) continue;
                    if (p->is_const_step) {
                        emit(c, minst_make_3(MI_PPC_ADDI, 4u, loc,
                            mop_vreg_def(p->piv_vreg), mop_vreg_use(p->piv_vreg),
                            mop_imm((int64_t)p->const_step)));
                    } else {
                        emit(c, minst_make_3(MI_PPC_ADD, 4u, loc,
                            mop_vreg_def(p->piv_vreg), mop_vreg_use(p->piv_vreg),
                            mop_vreg_use(p->stride_vreg)));
                    }
                }
                const PirBranchTarget *back_bt = &inst->targets[lp->back_target_idx];
                const PirBranchTarget *exit_bt = &inst->targets[1u - lp->back_target_idx];
                uint32_t back_mb = 0u;
                if (lp->back_blk == lp->loop_blk) {
                    /* Direct self-loop: emit edge-split if non-IV args exist. */
                    if (back_bt->arg_count > 1u) {
                        uint32_t saved_mb = c->cur_mblk;
                        uint32_t eb = mfunc_new_block(c->mf, "lsr_back");
                        c->cur_mblk = eb;
                        emit_branch_pcopy_skip(c, back_bt, lp->iv_pi, loc);
                        emit(c, minst_make_1(MI_PPC_B, 4u, loc, mop_block(c->blk_map[lp->loop_blk])));
                        mfunc_add_edge(c->mf, eb, c->blk_map[lp->loop_blk]);
                        c->cur_mblk = saved_mb;
                        back_mb = eb;
                    } else {
                        back_mb = c->blk_map[lp->loop_blk];
                    }
                } else {
                    back_mb = resolve_edge_target(c, back_bt, loc);
                }
                uint32_t exit_mb = resolve_edge_target(c, exit_bt, loc);
                MInst bdnz = minst_make_2(MI_PPC_BC, 4u, loc,
                    mop_cond(MCOND_NE), mop_block(back_mb));
                bdnz.aux_id = 1u; /* bdnz */
                emit(c, bdnz);
                emit(c, minst_make_1(MI_PPC_B, 4u, loc, mop_block(exit_mb)));
                mfunc_add_edge(c->mf, c->cur_mblk, back_mb);
                mfunc_add_edge(c->mf, c->cur_mblk, exit_mb);
                return;
            }
            uint32_t t_mb = resolve_edge_target(c, &inst->targets[0], loc);
            uint32_t f_mb = resolve_edge_target(c, &inst->targets[1], loc);

            const PirInst *fcmp = NULL;
            if (inst->operands[0].kind == PIR_OPER_VAL && c->val_def_inst) {
                uint32_t di = c->val_def_inst[inst->operands[0].u.val];
                if (di != PIR_INVALID_ID && c->inst_fused && c->inst_fused[di]) {
                    fcmp = &c->fn->insts.data[di];
                }
            }
            MCond cc = MCOND_NE;
            if (fcmp && ppc32_is_int_cmp(fcmp->op)) {
                cc = emit_ppc32_int_cmp(c, fcmp, loc);
            } else if (fcmp && ppc32_is_fp_cmp(fcmp->op)) {
                cc = emit_ppc32_fp_cmp(c, fcmp, loc);
            } else if (ppc32_is_known_zext(c, &inst->operands[0], 1u)) {
                MVReg cond = mat_op(c, &inst->operands[0], loc);
                emit_cmp_ri(c, false, cond, 0, loc);
            } else {
                /* andi. already sets CR0 against 0 — no cmpwi needed! */
                (void)emit_zext_sub(c, mat_op(c, &inst->operands[0], loc), 8u, loc);
            }
            emit(c, minst_make_2(MI_PPC_BC, 4u, loc, mop_cond(cc), mop_block(t_mb)));
            emit(c, minst_make_1(MI_PPC_B, 4u, loc, mop_block(f_mb)));

            mfunc_add_edge(c->mf, c->cur_mblk, t_mb);
            mfunc_add_edge(c->mf, c->cur_mblk, f_mb);
            return;
        }

        case PIR_OP_SWITCH: {
            MVReg val = normalize_int(c, mat_op(c, &inst->operands[0], loc), inst->ty, true, loc);
            uint32_t def_b = resolve_edge_target(c, &inst->targets[0], loc);
            uint32_t nc = inst->switch_case_count;

            PirSwitchPlan plan = pir_target_plan_switch(c->target, inst);
            if (plan.use_jtable) {
                uint32_t *cmblks = (uint32_t *)malloc((size_t)nc * sizeof(uint32_t));
                if (!cmblks) abort();
                for (uint32_t k = 0u; k < nc; ++k) {
                    cmblks[k] = resolve_edge_target(c, &inst->switch_cases[k].target, loc);
                }
                uint32_t jt_id = pir_isel_build_jtable(c->mf, inst, &plan, def_b, cmblks);
                free(cmblks);
                MVReg p_val = new_gp(c);
                c->mf->vregs.data[p_val].fixed_preg = PPC_R3;
                emit(c, minst_make_2(MI_COPY, 4u, loc, mop_vreg_def(p_val), mop_vreg_use(val)));
                emit(c, minst_make_3(MI_PPC_SWITCH_TBL, 4u, loc,
                    mop_vreg_use(p_val), mop_jtable(jt_id), mop_block(def_b)));
                mfunc_add_edge(c->mf, c->cur_mblk, def_b);
                const MJTable *jt = &c->mf->jtables.data[jt_id];
                for (uint32_t i = 0u; i < jt->num_entries; ++i) {
                    mfunc_add_edge(c->mf, c->cur_mblk, jt->targets[i]);
                }
                return;
            }

            for (uint32_t k = 0u; k < nc; ++k) {
                int32_t sv = (int32_t)pir_isel_switch_case_s64(&inst->switch_cases[k], inst->ty);
                if (fits_simm16(sv)) {
                    emit_cmp_ri(c, false, val, sv, loc);
                } else {
                    MVReg kv = new_gp(c);
                    emit_li(c, kv, sv, loc);
                    emit_cmp_rr(c, false, val, kv, loc);
                }
                uint32_t tb = resolve_edge_target(c, &inst->switch_cases[k].target, loc);
                emit(c, minst_make_2(MI_PPC_BC, 4u, loc, mop_cond(MCOND_EQ), mop_block(tb)));
                mfunc_add_edge(c->mf, c->cur_mblk, tb);
            }
            emit(c, minst_make_1(MI_PPC_B, 4u, loc, mop_block(def_b)));
            mfunc_add_edge(c->mf, c->cur_mblk, def_b);
            return;
        }

        case PIR_OP_RET: {
            if (inst->operand_count >= 1u) {
                uint32_t nret = inst->operand_count;
                if (nret > 8u) nret = 8u;
                MVReg   rvs[8];
                MPReg   rpregs[8];
                uint8_t rws[8];
                uint32_t gp_r = 0u, fp_r = 0u;
                for (uint32_t k = 0u; k < nret; ++k) {
                    PirType rt = pir_fn_ret_type(c->fn, k);
                    MVReg rv = mat_op(c, &inst->operands[k], loc);
                    bool rfp = (ppc_rclass(rt) == MREG_CLASS_FP);
                    if (nret == 1u && !rfp && rt.kind == PIR_TYPE_SCALAR &&
                        (rt.u.scalar == PIR_SCALAR_I8 || rt.u.scalar == PIR_SCALAR_I16)) {
                        bool sx = (c->fn->attrs & PIR_FATTR_RET_SIGNEXT) != 0u;
                        rv = normalize_int(c, rv, rt, sx, loc);
                    }
                    rvs[k]    = rv;
                    rpregs[k] = rfp ? PPC_FP(1u + fp_r++) : PPC_GP(3u + gp_r++);
                    rws[k]    = ppc_vreg_bytes(rt);
                }
                for (uint32_t k = 0u; k < nret; ++k) {
                    emit(c, minst_make_2(MI_COPY, rws[k], loc,
                        mop_preg_def(rpregs[k]), mop_vreg_use(rvs[k])));
                }
            }
            MInst rt = minst_make(MI_PPC_RET, 4u, loc);
            emit(c, rt);
            return;
        }

        case PIR_OP_DBG_DECLARE:
        case PIR_OP_DBG_VALUE:
            return;

        case PIR_OP_TRAP:
        case PIR_OP_UNREACHABLE: {
            MInst tr = minst_make(MI_PPC_TRAP, 4u, loc);
            emit(c, tr);
            return;
        }

        case PIR_OP_ADD_OVF_S: case PIR_OP_ADD_OVF_U:
        case PIR_OP_SUB_OVF_S: case PIR_OP_SUB_OVF_U:
        case PIR_OP_MUL_OVF_S: case PIR_OP_MUL_OVF_U:
        case PIR_OP_ADD_CARRY: case PIR_OP_SUB_BORROW:
        case PIR_OP_SPLAT: case PIR_OP_EXTRACT: case PIR_OP_INSERT: case PIR_OP_SHUFFLE:
        case PIR_OP_ICVT_S: case PIR_OP_ICVT_U:
        case PIR_OP_ALLOCA: case PIR_OP_FIELD_PTR: case PIR_OP_ELEM_PTR:
        case PIR_OP_INVOKE: case PIR_OP_INVOKE_INDIRECT: case PIR_OP_TRAP_IF: case PIR_OP_TAILCALL: case PIR_OP_TAILCALL_INDIRECT:
        case PIR_OP_NEG: case PIR_OP_NOT: case PIR_OP_ABS:
        case PIR_OP_MIN_S: case PIR_OP_MIN_U: case PIR_OP_MAX_S: case PIR_OP_MAX_U:
        case PIR_OP_ADD_SAT_S: case PIR_OP_ADD_SAT_U: case PIR_OP_SUB_SAT_S: case PIR_OP_SUB_SAT_U:
        case PIR_OP_BITREV:
        case PIR_OP_FABS: case PIR_OP_FMIN: case PIR_OP_FMAX: case PIR_OP_FSQRT:
        case PIR_OP_FLOOR: case PIR_OP_CEIL: case PIR_OP_FTRUNC: case PIR_OP_ROUND:
        case PIR_OP_RESUME:
        case PIR_OP_VA_ARG: case PIR_OP_VA_ARG_BUF: case PIR_OP_VA_COPY: case PIR_OP_VA_END:
            pir_diag_error(c->diag, inst->src_line, 0u,
                           "PPC32 ISel: unlowered or unsupported PIR opcode %u", (unsigned)inst->op);
            c->ok = false;
            return;
    }
}

/* =========================================================================
 * Canonical Single-Block Counted-Loop LSR + bdnz Analysis
 * ========================================================================= */

static bool ppc32_eval_const_u32(const PpcISelCtx *c, const PirOperand *op, uint32_t *out) {
    if (op->kind == PIR_OPER_IMM_INT) {
        *out = pir_isel_eval_imm_u32(op);
        return true;
    }
    if (op->kind == PIR_OPER_VAL && c->val_def_inst) {
        uint32_t di = c->val_def_inst[op->u.val];
        if (di != PIR_INVALID_ID && c->fn->insts.data[di].op == PIR_OP_CONST &&
            c->fn->insts.data[di].operands[0].kind == PIR_OPER_IMM_INT) {
            *out = pir_isel_eval_imm_u32(&c->fn->insts.data[di].operands[0]);
            return true;
        }
    }
    return false;
}

static bool ppc32_op_is_val(const PirOperand *op, PirValueId v) {
    return op->kind == PIR_OPER_VAL && op->u.val == v;
}

static void ppc32_analyze_lsr_loops(PpcISelCtx *c) {
    const PirFunction *fn = c->fn;
    uint32_t nb = fn->blocks.len;
    if (nb == 0u) return;

    /* Count predecessors and record last predecessor for every block. */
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

    for (uint32_t L = 0u; L < nb && c->n_lsr_loops < PPC_MAX_LSR_LOOPS; ++L) {
        if (blk_used[L] || pred_cnt[L] != 2u) continue;
        const PirBlock *lblk = &fn->blocks.data[L];
        if (lblk->params.len == 0u || lblk->insts.len < 2u) continue;
        uint32_t br_ii = lblk->insts.data[lblk->insts.len - 1u];
        const PirInst *br = &fn->insts.data[br_ii];
        if (br->op != PIR_OP_BR || br->operands[0].kind != PIR_OPER_VAL) continue;

        /* Forbid any instruction in L that clobbers CTR or has side-effecting calls/traps. */
        bool has_forbidden = false;
        for (uint32_t j = 0u; j < lblk->insts.len; ++j) {
            const PirInst *in = &fn->insts.data[lblk->insts.data[j]];
            switch ((unsigned)in->op) {
                case PIR_OP_CALL: case PIR_OP_CALL_INDIRECT: case PIR_OP_SWITCH:
                case PIR_OP_MEMCPY: case PIR_OP_MEMMOVE: case PIR_OP_MEMSET:
                case PIR_OP_FPTOSI: case PIR_OP_FPTOUI: case PIR_OP_SITOFP: case PIR_OP_UITOFP:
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

        /* Identify backedge (direct self-loop or single-JMP trampoline). */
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

        /* Find unique preheader `pre_blk` (the other predecessor of L, ending in JMP L). */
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

        /* Check compare instruction controlling L's branch. */
        PirValueId cmp_val = br->operands[0].u.val;
        uint32_t cmp_ii = c->val_def_inst[cmp_val];
        if (cmp_ii == PIR_INVALID_ID || c->val_def_blk[cmp_val] != L ||
            c->val_uses[cmp_val] != 1u) continue;
        const PirInst *cmp = &fn->insts.data[cmp_ii];
        if (!ppc32_is_int_cmp(cmp->op)) continue;

        /* Search L's block params for a canonical 0-based +1 induction variable. */
        bool matched = false;
        for (uint32_t pi = 0u; pi < lblk->params.len && !matched; ++pi) {
            PirValueId iv_val = lblk->params.data[pi];
            PirType iv_ty = fn->values.data[iv_val].type;
            if (iv_ty.kind != PIR_TYPE_SCALAR || iv_ty.u.scalar != PIR_SCALAR_I32) continue;
            if (pi >= pre_bt->arg_count || pi >= back_bt->arg_count) continue;

            uint32_t init_v = 1u;
            if (!ppc32_eval_const_u32(c, &pre_bt->args[pi], &init_v) || init_v != 0u) continue;
            if (back_bt->args[pi].kind != PIR_OPER_VAL) continue;

            PirValueId iv_next = back_bt->args[pi].u.val;
            uint32_t iv_next_ii = c->val_def_inst[iv_next];
            if (iv_next_ii == PIR_INVALID_ID || c->val_def_blk[iv_next] != L ||
                c->val_uses[iv_next] != 2u) continue;

            uint32_t add_ii = PIR_INVALID_ID, tr_ii = PIR_INVALID_ID, zx_ii = PIR_INVALID_ID;
            uint32_t wrap_max = 0x7FFFFFFFu;
            const PirInst *ni = &fn->insts.data[iv_next_ii];
            if (ni->op == PIR_OP_ADD && !pir_isel_inst_can_trap(ni)) {
                uint32_t step = 0u;
                if ((ppc32_op_is_val(&ni->operands[0], iv_val) &&
                     ppc32_eval_const_u32(c, &ni->operands[1], &step) && step == 1u) ||
                    (ppc32_op_is_val(&ni->operands[1], iv_val) &&
                     ppc32_eval_const_u32(c, &ni->operands[0], &step) && step == 1u)) {
                    add_ii = iv_next_ii;
                }
            } else if (ni->op == PIR_OP_ZEXT && ni->operands[0].kind == PIR_OPER_VAL) {
                PirValueId tv = ni->operands[0].u.val;
                uint32_t ti = c->val_def_inst[tv];
                if (ti != PIR_INVALID_ID && c->val_def_blk[tv] == L && c->val_uses[tv] == 1u) {
                    const PirInst *tr = &fn->insts.data[ti];
                    if (tr->op == PIR_OP_TRUNC && tr->ty.kind == PIR_TYPE_SCALAR &&
                        (tr->ty.u.scalar == PIR_SCALAR_I16 || tr->ty.u.scalar == PIR_SCALAR_I8) &&
                        tr->operands[0].kind == PIR_OPER_VAL) {
                        PirValueId av = tr->operands[0].u.val;
                        uint32_t ai = c->val_def_inst[av];
                        if (ai != PIR_INVALID_ID && c->val_def_blk[av] == L && c->val_uses[av] == 1u) {
                            const PirInst *ad = &fn->insts.data[ai];
                            uint32_t step = 0u;
                            if (ad->op == PIR_OP_ADD && !pir_isel_inst_can_trap(ad) &&
                                ((ppc32_op_is_val(&ad->operands[0], iv_val) &&
                                  ppc32_eval_const_u32(c, &ad->operands[1], &step) && step == 1u) ||
                                 (ppc32_op_is_val(&ad->operands[1], iv_val) &&
                                  ppc32_eval_const_u32(c, &ad->operands[0], &step) && step == 1u))) {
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

            /* Verify `cmp` compares `iv_next` against loop-invariant `limit`. */
            bool iv_on_lhs = ppc32_op_is_val(&cmp->operands[0], iv_next);
            bool iv_on_rhs = !iv_on_lhs && ppc32_op_is_val(&cmp->operands[1], iv_next);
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

            /* Prove trip count is strictly positive (1 <= limit <= wrap_max). */
            bool limit_is_imm = false;
            uint32_t limit_imm = 0u;
            uint32_t max_lim = wrap_max;
            if (ppc32_eval_const_u32(c, lim_op, &limit_imm)) {
                if (limit_imm < 1u || limit_imm > max_lim) continue;
                limit_is_imm = true;
            } else if (lim_op->kind == PIR_OPER_VAL) {
                PirValueId lim_v = lim_op->u.val;
                if (c->val_def_blk[lim_v] == L) continue;
                /* Require upper bound <= max_lim (via zext from i8/i16 or AND with mask <= max_lim) + non-zero guard. */
                uint32_t lim_di = c->val_def_inst[lim_v];
                if (lim_di == PIR_INVALID_ID) continue;
                const PirInst *lim_in = &fn->insts.data[lim_di];
                uint32_t lim_hi = 0xFFFFFFFFu;
                if (lim_in->op == PIR_OP_ZEXT) {
                    uint8_t sw = ppc_mem_bytes(lim_in->operands[0].type);
                    if (sw == 1u) lim_hi = 255u;
                    else if (sw == 2u) lim_hi = 65535u;
                } else if (lim_in->op == PIR_OP_AND && lim_in->operands[1].kind == PIR_OPER_IMM_INT) {
                    lim_hi = pir_isel_eval_imm_u32(&lim_in->operands[1]);
                }
                if (lim_hi > max_lim) continue;
                if (pred_cnt[pre_blk] != 1u || pred_one[pre_blk] == PIR_INVALID_ID) continue;
                uint32_t gb = pred_one[pre_blk];
                const PirBlock *gblk = &fn->blocks.data[gb];
                if (gblk->insts.len == 0u) continue;
                const PirInst *gbr = &fn->insts.data[gblk->insts.data[gblk->insts.len - 1u]];
                if (gbr->op != PIR_OP_BR || gbr->operands[0].kind != PIR_OPER_VAL) continue;
                uint32_t gci = c->val_def_inst[gbr->operands[0].u.val];
                if (gci == PIR_INVALID_ID) continue;
                const PirInst *gc = &fn->insts.data[gci];
                uint32_t zc = 1u;
                bool guard_ok = false;
                if (ppc32_op_is_val(&gc->operands[0], lim_v) &&
                    ppc32_eval_const_u32(c, &gc->operands[1], &zc) && zc == 0u) {
                    if (gc->op == PIR_OP_CMP_EQ && gbr->targets[1].target == pre_blk) guard_ok = true;
                    if ((gc->op == PIR_OP_CMP_NE || gc->op == PIR_OP_CMP_GT_S ||
                         gc->op == PIR_OP_CMP_GT_U) && gbr->targets[0].target == pre_blk) guard_ok = true;
                    if (gc->op == PIR_OP_CMP_LE_S && gbr->targets[1].target == pre_blk) guard_ok = true;
                }
                if (!guard_ok) continue;
            } else {
                continue;
            }

            /* Inspect ALL uses of `iv_val` in the entire function: every use other than
             * `add_ii` MUST be inside L and belong to a clean affine PTR_ADD chain! */
            PpcLsrPiv pivs[PPC_MAX_LSR_PIVS];
            uint32_t  n_pivs = 0u;
            uint32_t  fuse_list[24];
            uint32_t  n_fuse = 0u;
            uint32_t  iv_seen = 0u;
            bool      all_ok = true;

            for (uint32_t j = 0u; j < lblk->insts.len && all_ok; ++j) {
                uint32_t ii = lblk->insts.data[j];
                const PirInst *in = &fn->insts.data[ii];
                bool uses_iv = false;
                for (uint32_t k = 0u; k < in->operand_count; ++k) {
                    if (ppc32_op_is_val(&in->operands[k], iv_val)) { uses_iv = true; ++iv_seen; }
                }
                if (!uses_iv || ii == add_ii) continue;

                if (in->op == PIR_OP_PTR_ADD && ppc32_op_is_val(&in->operands[1], iv_val) &&
                    in->operands[0].kind == PIR_OPER_VAL &&
                    c->val_def_blk[in->operands[0].u.val] != L) {
                    if (n_pivs >= PPC_MAX_LSR_PIVS) { all_ok = false; break; }
                    PpcLsrPiv *p = &pivs[n_pivs++];
                    memset(p, 0, sizeof(*p));
                    p->ptr_val       = in->results[0];
                    p->ptr_inst      = ii;
                    p->base_op       = in->operands[0];
                    p->is_const_step = true;
                    p->const_step    = 1;
                    p->mem_inst      = PIR_INVALID_ID;
                    if (n_fuse < 24u) fuse_list[n_fuse++] = ii;
                } else if (in->op == PIR_OP_SHL && !pir_isel_inst_can_trap(in) &&
                           ppc32_op_is_val(&in->operands[0], iv_val) &&
                           in->operands[1].kind == PIR_OPER_IMM_INT) {
                    uint32_t sh = pir_isel_eval_imm_u32(&in->operands[1]);
                    if (sh < 1u || sh > 3u) { all_ok = false; break; }
                    PirValueId sh_v = in->results[0];
                    uint32_t sh_seen = 0u;
                    for (uint32_t j2 = 0u; j2 < lblk->insts.len && all_ok; ++j2) {
                        uint32_t ii2 = lblk->insts.data[j2];
                        const PirInst *in2 = &fn->insts.data[ii2];
                        for (uint32_t k2 = 0u; k2 < in2->operand_count; ++k2) {
                            if (!ppc32_op_is_val(&in2->operands[k2], sh_v)) continue;
                            ++sh_seen;
                            if (in2->op == PIR_OP_PTR_ADD && k2 == 1u &&
                                in2->operands[0].kind == PIR_OPER_VAL &&
                                c->val_def_blk[in2->operands[0].u.val] != L &&
                                n_pivs < PPC_MAX_LSR_PIVS) {
                                PpcLsrPiv *p = &pivs[n_pivs++];
                                memset(p, 0, sizeof(*p));
                                p->ptr_val       = in2->results[0];
                                p->ptr_inst      = ii2;
                                p->base_op       = in2->operands[0];
                                p->is_const_step = true;
                                p->const_step    = (int32_t)(1u << sh);
                                p->mem_inst      = PIR_INVALID_ID;
                                if (n_fuse < 24u) fuse_list[n_fuse++] = ii2;
                            } else {
                                all_ok = false;
                            }
                        }
                    }
                    if (sh_seen != c->val_uses[sh_v]) all_ok = false;
                    if (n_fuse < 24u) fuse_list[n_fuse++] = ii;
                } else if (in->op == PIR_OP_MUL && !pir_isel_inst_can_trap(in)) {
                    const PirOperand *str_op = ppc32_op_is_val(&in->operands[0], iv_val)
                                               ? &in->operands[1] : &in->operands[0];
                    if (str_op->kind == PIR_OPER_VAL && c->val_def_blk[str_op->u.val] == L) {
                        all_ok = false; break;
                    }
                    PirValueId mul_v = in->results[0];
                    uint32_t mul_seen = 0u;
                    for (uint32_t j2 = 0u; j2 < lblk->insts.len && all_ok; ++j2) {
                        uint32_t ii2 = lblk->insts.data[j2];
                        const PirInst *in2 = &fn->insts.data[ii2];
                        for (uint32_t k2 = 0u; k2 < in2->operand_count; ++k2) {
                            if (!ppc32_op_is_val(&in2->operands[k2], mul_v)) continue;
                            ++mul_seen;
                            if (in2->op == PIR_OP_PTR_ADD && k2 == 1u &&
                                in2->operands[0].kind == PIR_OPER_VAL &&
                                c->val_def_blk[in2->operands[0].u.val] != L &&
                                n_pivs < PPC_MAX_LSR_PIVS) {
                                PpcLsrPiv *p = &pivs[n_pivs++];
                                memset(p, 0, sizeof(*p));
                                p->ptr_val       = in2->results[0];
                                p->ptr_inst      = ii2;
                                p->base_op       = in2->operands[0];
                                p->is_const_step = false;
                                p->stride_op     = *str_op;
                                p->stride_sh     = 0u;
                                p->mem_inst      = PIR_INVALID_ID;
                                if (n_fuse < 24u) fuse_list[n_fuse++] = ii2;
                            } else if (in2->op == PIR_OP_SHL && !pir_isel_inst_can_trap(in2) &&
                                       k2 == 0u && in2->operands[1].kind == PIR_OPER_IMM_INT) {
                                uint32_t sh = pir_isel_eval_imm_u32(&in2->operands[1]);
                                if (sh < 1u || sh > 3u) { all_ok = false; break; }
                                PirValueId sh_v = in2->results[0];
                                uint32_t sh_seen = 0u;
                                for (uint32_t j3 = 0u; j3 < lblk->insts.len && all_ok; ++j3) {
                                    uint32_t ii3 = lblk->insts.data[j3];
                                    const PirInst *in3 = &fn->insts.data[ii3];
                                    for (uint32_t k3 = 0u; k3 < in3->operand_count; ++k3) {
                                        if (!ppc32_op_is_val(&in3->operands[k3], sh_v)) continue;
                                        ++sh_seen;
                                        if (in3->op == PIR_OP_PTR_ADD && k3 == 1u &&
                                            in3->operands[0].kind == PIR_OPER_VAL &&
                                            c->val_def_blk[in3->operands[0].u.val] != L &&
                                            n_pivs < PPC_MAX_LSR_PIVS) {
                                            PpcLsrPiv *p = &pivs[n_pivs++];
                                            memset(p, 0, sizeof(*p));
                                            p->ptr_val       = in3->results[0];
                                            p->ptr_inst      = ii3;
                                            p->base_op       = in3->operands[0];
                                            p->is_const_step = false;
                                            p->stride_op     = *str_op;
                                            p->stride_sh     = (uint8_t)sh;
                                            p->mem_inst      = PIR_INVALID_ID;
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

            /* Verify every pointer IV is used ONLY inside L (not escaping) and find
             * single LOAD/STORE use for update-form (lhzu/lhau/lbzu/lwzu) or post-inc. */
            for (uint32_t k = 0u; k < n_pivs && all_ok; ++k) {
                PpcLsrPiv *p = &pivs[k];
                uint32_t seen = 0u;
                uint32_t single_mem = PIR_INVALID_ID;
                for (uint32_t j = 0u; j < lblk->insts.len; ++j) {
                    uint32_t ii = lblk->insts.data[j];
                    const PirInst *in = &fn->insts.data[ii];
                    for (uint32_t oi = 0u; oi < in->operand_count; ++oi) {
                        if (ppc32_op_is_val(&in->operands[oi], p->ptr_val)) {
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
                if (seen == 0u || seen != c->val_uses[p->ptr_val]) {
                    all_ok = false;
                    break;
                }
                if (seen == 1u && single_mem != PIR_INVALID_ID) {
                    p->mem_inst = single_mem;
                    const PirInst *mi = &fn->insts.data[single_mem];
                    if (p->is_const_step && ppc_rclass(mi->ty) == MREG_CLASS_GP &&
                        ppc_mem_bytes(mi->ty) <= 4u && p->const_step >= 1 && p->const_step <= 8) {
                        p->use_update = true;
                    }
                }
            }
            if (!all_ok) continue;

            /* Commit this counted loop! */
            PpcLsrLoop *lp = &c->lsr_loops[c->n_lsr_loops++];
            memset(lp, 0, sizeof(*lp));
            lp->loop_blk        = L;
            lp->pre_blk         = pre_blk;
            lp->back_blk        = back_blk;
            lp->exit_blk        = exit_blk;
            lp->iv_pi           = pi;
            lp->back_target_idx = back_tidx;
            lp->limit_is_imm    = limit_is_imm;
            lp->limit_imm       = limit_imm;
            lp->limit_op        = *lim_op;
            lp->n_pivs          = n_pivs;
            for (uint32_t k = 0u; k < n_pivs; ++k) {
                lp->pivs[k] = pivs[k];
                lp->pivs[k].piv_vreg = new_gp(c);
                c->val_vreg[lp->pivs[k].ptr_val] = lp->pivs[k].piv_vreg;
                if (!lp->pivs[k].is_const_step) {
                    lp->pivs[k].stride_vreg = new_gp(c);
                }
            }

            c->inst_fused[add_ii] = 1u;
            if (tr_ii != PIR_INVALID_ID) c->inst_fused[tr_ii] = 1u;
            if (zx_ii != PIR_INVALID_ID) c->inst_fused[zx_ii] = 1u;
            c->inst_fused[cmp_ii] = 1u;
            for (uint32_t f = 0u; f < n_fuse; ++f) {
                c->inst_fused[fuse_list[f]] = 1u;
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

/* =========================================================================
 * Entry Point: Function-Level Instruction Selection
 * ========================================================================= */

static const PirMirLsr32Ops PPC32_LSR_OPS = {
    .op_j          = MI_PPC_B,
    .op_bcc        = MI_PPC_BC,
    .op_bci        = MI_NOP,
    .op_br_z       = MI_NOP,
    .op_br_nz      = MI_NOP,
    .op_switch_tbl = MI_PPC_SWITCH_TBL,
    .op_li         = MI_PPC_LI,
    .op_add        = MI_PPC_ADD,
    .op_addi       = MI_PPC_ADDI,
    .op_slli       = MI_PPC_SLWI,
    .op_mul        = MI_PPC_MULLW,
    .op_seqz       = MI_NOP,
    .op_cmpi_set   = MI_NOP,
    .zero_preg     = MREG_NONE,
    .bcc_cond_op   = 0u,
    .bcc_lhs_op    = 0u,
    .bcc_rhs_op    = 1u,
    .ptr_width     = 4u,
    .op_cmp        = MI_PPC_CMPW,
    .op_cmpi       = MI_PPC_CMPWI,
    .op_cmpl       = MI_PPC_CMPLW,
    .op_cmpli      = MI_PPC_CMPLWI
};

bool pir_ppc32_isel_func(const PirModule *mod, const PirFunction *fn, uint32_t fn_index,
                         const PirTargetSpec *target, MFunc *out_mf, PirDiag *diag) {
    mfunc_init(out_mf, fn, fn_index, target);
    out_mf->is_variadic = fn->is_variadic;

    PpcISelCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.mod    = mod;
    ctx.fn     = fn;
    ctx.target = target;
    ctx.mf     = out_mf;
    ctx.diag   = diag;
    ctx.ok     = true;

    PirIselFuncMaps maps;
    pir_isel_init_func_maps(out_mf, fn, ppc32_vreg_spec, true, PIR_ISEL_ALLOCA_BY_VAL, 1u, &maps);
    ctx.val_vreg    = maps.val_vreg;
    ctx.alloca_slot = maps.alloca_slot;
    ctx.blk_map     = maps.blk_map;
    uint32_t init_vregs = out_mf->vregs.len;

    uint32_t nvals = fn->values.len;
    uint32_t ninsts = fn->insts.len;
    pir_isel_int_analysis_run(fn, false, &ctx.ia);
    for (uint32_t v = 0u; v < nvals; ++v) {
        PirValueId av = ppc32_canon_val(&ctx, v);
        if (av != v) ctx.val_vreg[v] = ctx.val_vreg[av];
    }

    ctx.val_def_inst    = (uint32_t *)malloc(((size_t)nvals + 1u) * sizeof(uint32_t));
    ctx.val_def_blk     = (uint32_t *)malloc(((size_t)nvals + 1u) * sizeof(uint32_t));
    ctx.val_uses        = (uint32_t *)calloc((size_t)nvals + 1u, sizeof(uint32_t));
    ctx.inst_fused      = (uint8_t *)calloc((size_t)ninsts + 1u, sizeof(uint8_t));
    ctx.load_signed_ext = (uint8_t *)calloc((size_t)ninsts + 1u, sizeof(uint8_t));
    ctx.rot_or_amt      = (uint8_t *)calloc((size_t)ninsts + 1u, sizeof(uint8_t));
    ctx.andc_side       = (uint8_t *)calloc((size_t)ninsts + 1u, sizeof(uint8_t));
    uint32_t *ptr_folded  = (uint32_t *)calloc((size_t)ninsts + 1u, sizeof(uint32_t));
    uint8_t  *val_is_base = (uint8_t *)calloc((size_t)nvals + 1u, sizeof(uint8_t));
    if (!ctx.val_def_inst || !ctx.val_def_blk || !ctx.val_uses ||
        !ctx.inst_fused || !ctx.load_signed_ext || !ctx.rot_or_amt ||
        !ctx.andc_side || !ptr_folded || !val_is_base) abort();
    for (uint32_t v = 0u; v < nvals; ++v) {
        ctx.val_def_inst[v] = PIR_INVALID_ID;
        ctx.val_def_blk[v]  = PIR_INVALID_ID;
    }
    for (uint32_t ii = 0u; ii < ninsts; ++ii) {
        ctx.inst_fused[ii]      = ctx.ia.inst_fused[ii];
        ctx.load_signed_ext[ii] = ctx.ia.load_signed_ext[ii];
    }
    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        const PirBlock *pb = &fn->blocks.data[b];
        for (uint32_t p = 0u; p < pb->params.len; ++p) {
            ctx.val_def_blk[pb->params.data[p]] = b;
        }
        for (uint32_t j = 0u; j < pb->insts.len; ++j) {
            uint32_t ii = pb->insts.data[j];
            if (ctx.inst_fused[ii]) continue;
            const PirInst *in = &fn->insts.data[ii];
            uint32_t nr = pir_inst_result_count(in);
            for (uint32_t r = 0u; r < nr; ++r) {
                PirValueId rid = pir_inst_result(in, r);
                if (rid != PIR_INVALID_ID) {
                    ctx.val_def_inst[rid] = ii;
                    ctx.val_def_blk[rid]  = b;
                }
            }
            for (uint32_t k = 0u; k < in->operand_count; ++k) {
                if (in->operands[k].kind == PIR_OPER_VAL) ctx.val_uses[ppc32_canon_val(&ctx, in->operands[k].u.val)]++;
            }
            uint32_t nt = (in->op == PIR_OP_BR) ? 2u
                        : (in->op == PIR_OP_JMP || in->op == PIR_OP_SWITCH) ? 1u : 0u;
            for (uint32_t t = 0u; t < nt; ++t) {
                for (uint32_t a = 0u; a < in->targets[t].arg_count; ++a) {
                    if (in->targets[t].args[a].kind == PIR_OPER_VAL) {
                        ctx.val_uses[ppc32_canon_val(&ctx, in->targets[t].args[a].u.val)]++;
                    }
                }
            }
            if (in->op == PIR_OP_SWITCH) {
                for (uint32_t k = 0u; k < in->switch_case_count; ++k) {
                    for (uint32_t a = 0u; a < in->switch_cases[k].target.arg_count; ++a) {
                        if (in->switch_cases[k].target.args[a].kind == PIR_OPER_VAL) {
                            ctx.val_uses[ppc32_canon_val(&ctx, in->switch_cases[k].target.args[a].u.val)]++;
                        }
                    }
                }
            }
        }
    }
    ppc32_analyze_lsr_loops(&ctx);
    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        const PirBlock *pb = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < pb->insts.len; ++j) {
            uint32_t ii = pb->insts.data[j];
            const PirInst *in = &fn->insts.data[ii];
            if (ctx.inst_fused[ii]) continue;
            if (in->op == PIR_OP_SEXT && in->operands[0].kind == PIR_OPER_VAL) {
                PirValueId sv = in->operands[0].u.val;
                uint32_t di = ctx.val_def_inst[sv];
                if (di != PIR_INVALID_ID && ctx.val_def_blk[sv] == b && ctx.val_uses[sv] == 1u) {
                    const PirInst *ld = &fn->insts.data[di];
                    if (ld->op == PIR_OP_LOAD && ppc_rclass(ld->ty) == MREG_CLASS_GP &&
                        ppc_mem_bytes(ld->ty) < 4u) {
                        ctx.load_signed_ext[di] = 1u;
                    }
                }
            }
            if (in->op == PIR_OP_LOAD || in->op == PIR_OP_STORE) {
                const PirOperand *po = (in->op == PIR_OP_LOAD) ? &in->operands[0] : &in->operands[1];
                if (po->kind == PIR_OPER_VAL) {
                    PirValueId pv = po->u.val;
                    uint32_t di = ctx.val_def_inst[pv];
                    if (di != PIR_INVALID_ID) {
                        const PirInst *pa = &fn->insts.data[di];
                        if (pa->op == PIR_OP_ALLOCA_PTR && ctx.alloca_slot[pv] != UINT32_MAX) {
                            ptr_folded[di]++;
                        } else {
                            PirIselConstPtrChain chain;
                            pir_isel_trace_const_ptr_chain(fn, NULL, ctx.val_def_inst, pv,
                                                           -32768, 32767, NULL, NULL, NULL, &chain);
                            if (chain.steps > 0u) {
                                ptr_folded[di]++;
                                if (chain.base_val < nvals && ctx.alloca_slot[chain.base_val] == UINT32_MAX) {
                                    val_is_base[chain.base_val] = 1u;
                                }
                            }
                        }
                    }
                }
            }
            if ((in->op == PIR_OP_BR || in->op == PIR_OP_SELECT) &&
                in->operands[0].kind == PIR_OPER_VAL) {
                PirValueId cv = in->operands[0].u.val;
                uint32_t di = ctx.val_def_inst[cv];
                if (di != PIR_INVALID_ID && ctx.val_def_blk[cv] == b && ctx.val_uses[cv] == 1u) {
                    PirOpcode dop = fn->insts.data[di].op;
                    if (ppc32_is_int_cmp(dop) || ppc32_is_fp_cmp(dop)) {
                        ctx.inst_fused[di] = 1u;
                    }
                }
            }
            /* Rotate-OR recognition: OR(SHR(x, k), SHL(x, 32-k)) -> rlwinm (sha256_mix!). */
            if (in->op == PIR_OP_OR && in->ty.kind == PIR_TYPE_SCALAR &&
                in->ty.u.scalar == PIR_SCALAR_I32 &&
                in->operands[0].kind == PIR_OPER_VAL && in->operands[1].kind == PIR_OPER_VAL) {
                PirValueId v0 = in->operands[0].u.val, v1 = in->operands[1].u.val;
                uint32_t i0 = ctx.val_def_inst[v0], i1 = ctx.val_def_inst[v1];
                if (i0 != PIR_INVALID_ID && i1 != PIR_INVALID_ID && i0 != i1 &&
                    ctx.val_def_blk[v0] == b && ctx.val_def_blk[v1] == b &&
                    ctx.val_uses[v0] == 1u && ctx.val_uses[v1] == 1u &&
                    !ctx.inst_fused[i0] && !ctx.inst_fused[i1]) {
                    const PirInst *p0 = &fn->insts.data[i0];
                    const PirInst *p1 = &fn->insts.data[i1];
                    const PirInst *shr_i = NULL, *shl_i = NULL;
                    if (p0->op == PIR_OP_SHR && p1->op == PIR_OP_SHL)      { shr_i = p0; shl_i = p1; }
                    else if (p0->op == PIR_OP_SHL && p1->op == PIR_OP_SHR) { shl_i = p0; shr_i = p1; }
                    if (shr_i && shl_i &&
                        shr_i->ty.kind == PIR_TYPE_SCALAR && shr_i->ty.u.scalar == PIR_SCALAR_I32 &&
                        shl_i->ty.kind == PIR_TYPE_SCALAR && shl_i->ty.u.scalar == PIR_SCALAR_I32 &&
                        !(shr_i->flags & PIR_FLAG_TRAP) && !(shl_i->flags & PIR_FLAG_TRAP) &&
                        shr_i->operands[0].kind == PIR_OPER_VAL && shl_i->operands[0].kind == PIR_OPER_VAL &&
                        shr_i->operands[0].u.val == shl_i->operands[0].u.val &&
                        shr_i->operands[1].kind == PIR_OPER_IMM_INT && shl_i->operands[1].kind == PIR_OPER_IMM_INT) {
                        uint32_t kr = pir_isel_eval_imm_u32(&shr_i->operands[1]) & 31u;
                        uint32_t kl = pir_isel_eval_imm_u32(&shl_i->operands[1]) & 31u;
                        if (kr >= 1u && kr <= 31u && kr + kl == 32u) {
                            ctx.rot_or_amt[ii] = (uint8_t)kl; /* left-rotate amount */
                            ctx.inst_fused[i0] = 1u;
                            ctx.inst_fused[i1] = 1u;
                        }
                    }
                }
            }
            /* AND(x, ~y) -> andc (sha256_mix `ch = (e&f) ^ ((~e)&g)`!). */
            if (in->op == PIR_OP_AND && in->operands[0].kind == PIR_OPER_VAL &&
                in->operands[1].kind == PIR_OPER_VAL) {
                for (uint32_t side = 0u; side < 2u; ++side) {
                    PirValueId sv = in->operands[side].u.val;
                    uint32_t si = ctx.val_def_inst[sv];
                    if (si != PIR_INVALID_ID && ctx.val_def_blk[sv] == b &&
                        ctx.val_uses[sv] == 1u && !ctx.inst_fused[si]) {
                        const PirInst *ni = &fn->insts.data[si];
                        bool is_not = (ni->op == PIR_OP_XOR &&
                                       ((ni->operands[0].kind == PIR_OPER_VAL &&
                                         ni->operands[1].kind == PIR_OPER_IMM_INT &&
                                         pir_isel_eval_imm_u32(&ni->operands[1]) == 0xFFFFFFFFu) ||
                                        (ni->operands[1].kind == PIR_OPER_VAL &&
                                         ni->operands[0].kind == PIR_OPER_IMM_INT &&
                                         pir_isel_eval_imm_u32(&ni->operands[0]) == 0xFFFFFFFFu)));
                        if (is_not) {
                            ctx.andc_side[ii] = (uint8_t)(side + 1u);
                            ctx.inst_fused[si] = 1u;
                            break;
                        }
                    }
                }
            }
        }
    }
    for (uint32_t pass = 0u; pass < 8u; ++pass) {
        bool prog = false;
        for (uint32_t ii = 0u; ii < ninsts; ++ii) {
            if (ctx.inst_fused[ii]) continue;
            const PirInst *pa = &fn->insts.data[ii];
            if (pa->op == PIR_OP_PTR_ADD && pa->results[0] != PIR_INVALID_ID &&
                !val_is_base[pa->results[0]] &&
                ctx.val_uses[pa->results[0]] > 0u && ptr_folded[ii] == ctx.val_uses[pa->results[0]]) {
                ctx.inst_fused[ii] = 1u;
                prog = true;
                if (pa->operands[0].kind == PIR_OPER_VAL &&
                    pa->operands[1].kind == PIR_OPER_IMM_INT) {
                    PirValueId bvid = pa->operands[0].u.val;
                    uint32_t bi = ctx.val_def_inst[bvid];
                    if (bi != PIR_INVALID_ID &&
                        (ctx.alloca_slot[bvid] != UINT32_MAX ||
                         fn->insts.data[bi].op == PIR_OP_PTR_ADD)) {
                        ptr_folded[bi]++;
                    }
                }
            }
        }
        if (!prog) break;
    }
    for (uint32_t ii = 0u; ii < ninsts; ++ii) {
        if (ctx.inst_fused[ii]) continue;
        const PirInst *pa = &fn->insts.data[ii];
        if (pa->op == PIR_OP_ALLOCA_PTR && pa->results[0] != PIR_INVALID_ID &&
            !val_is_base[pa->results[0]] &&
            ctx.val_uses[pa->results[0]] > 0u && ptr_folded[ii] == ctx.val_uses[pa->results[0]]) {
            ctx.inst_fused[ii] = 1u;
        }
    }
    free(ptr_folded);
    free(val_is_base);

    ctx.val_demanded = ctx.ia.demanded;

    /* Lower incoming parameters in block 0 (SysV PPC32 SVR4 ABI). */
    ctx.cur_mblk = ctx.blk_map[0];
    uint32_t gp_i = 0u, fp_i = 0u;
    uint64_t stk_off = 0u;

    for (uint32_t i = 0u; i < fn->param_count; ++i) {
        const PirParamDecl *pd = &fn->params[i];
        MVReg dst = (pd->val_id != PIR_INVALID_ID) ? ctx.val_vreg[pd->val_id] : MVREG_NONE;
        bool fp = (ppc_rclass(pd->type) == MREG_CLASS_FP);
        uint8_t w = ppc_vreg_bytes(pd->type);
        MPReg preg = MREG_NONE;
        int64_t soff = -1;
        ppc32_assign_arg_slot(fp, w, pd->abi_force_stack, pd->abi_stack_align,
                              &gp_i, &fp_i, &stk_off, &preg, &soff);
        if (dst == MVREG_NONE) continue;
        if (preg != MREG_NONE) {
            emit(&ctx, minst_make_2(MI_COPY, fp ? w : 4u, 0u, mop_vreg_def(dst), mop_preg_use(preg)));
        } else {
            emit(&ctx, minst_make_2(MI_LOAD_INARG, fp ? w : 4u, 0u, mop_vreg_def(dst), mop_imm(soff)));
        }
    }

    out_mf->va_fixed_gp          = gp_i;
    out_mf->va_fixed_fp          = fp_i;
    out_mf->va_fixed_stack_bytes = stk_off;

    /* Select instructions for every reachable block in RPO order. */
    for (uint32_t r = 0u; r < maps.rpo_len && ctx.ok; ++r) {
        PirBlockId pb = maps.blk_order[r];
        ctx.cur_mblk = ctx.blk_map[pb];
        const PirBlock *blk = &fn->blocks.data[pb];
        for (uint32_t j = 0u; j < blk->insts.len && ctx.ok; ++j) {
            uint32_t ii = blk->insts.data[j];
            isel_inst(&ctx, pb, ii, &fn->insts.data[ii]);
        }
    }

    if (ctx.ok) {
        uint8_t *vreg_u16 = (uint8_t *)calloc((size_t)init_vregs + 1u, sizeof(uint8_t));
        if (vreg_u16 && ctx.ia.props) {
            for (uint32_t v = 0u; v < nvals; ++v) {
                MVReg vr = ctx.val_vreg[v];
                if (vr != MVREG_NONE && vr < init_vregs &&
                    (ctx.ia.props[ppc32_canon_val(&ctx, v)] & PIR_VPROP_U16_BOUNDED) != 0u) {
                    vreg_u16[vr] = 1u;
                }
            }
        }
        pir_mir_opt_lsr32(out_mf, &PPC32_LSR_OPS, vreg_u16, init_vregs);
        free(vreg_u16);
    }

    pir_isel_int_analysis_free(&ctx.ia);
    free(ctx.val_def_inst);
    free(ctx.val_def_blk);
    free(ctx.val_uses);
    free(ctx.inst_fused);
    free(ctx.load_signed_ext);
    free(ctx.rot_or_amt);
    free(ctx.andc_side);
    pir_isel_free_func_maps(&maps);
    return ctx.ok;
}

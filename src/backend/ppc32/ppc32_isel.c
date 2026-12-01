/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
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
    uint32_t *val_def_inst;
    uint32_t *val_def_blk;
    uint32_t *val_uses;
    uint8_t  *inst_fused;
    uint8_t  *load_signed_ext;

    /* Hidden multi-reg return buffer vreg (for PIR_CABI_RET_MULTI_REG). */
    MVReg     multi_ret_vreg;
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
    PirCabiRetInfo cabi_ret   = csig.cabi_ret;
    PirType ret_ty            = csig.ret_type;
    bool is_variadic          = csig.is_variadic;

    c->mf->has_calls = true;
    uint32_t first_arg = 1u;
    MVReg hidden_out_v = MVREG_NONE;
    if (cabi_ret.kind == PIR_CABI_RET_MULTI_REG) {
        hidden_out_v = mat_op(c, &inst->operands[1], loc);
        first_arg = 2u;
    }

    uint32_t nargs = inst->operand_count - first_arg;
    MVReg   *arg_v = nargs ? (MVReg *)calloc(nargs, sizeof(MVReg)) : NULL;
    bool    *is_fp = nargs ? (bool *)calloc(nargs, sizeof(bool)) : NULL;
    bool    *is_f32_va = nargs ? (bool *)calloc(nargs, sizeof(bool)) : NULL;
    uint8_t *arg_w = nargs ? (uint8_t *)calloc(nargs, sizeof(uint8_t)) : NULL;
    if (nargs && (!arg_v || !is_fp || !is_f32_va || !arg_w)) abort();

    uint32_t fixed_n = cal_fn ? cal_fn->param_count : (cal_sig ? cal_sig->param_count : 0u);
    uint32_t fixed_offset = (cabi_ret.kind == PIR_CABI_RET_MULTI_REG) ? 1u : 0u;

    for (uint32_t i = 0u; i < nargs; ++i) {
        const PirOperand *aop = &inst->operands[first_arg + i];
        arg_v[i] = mat_op(c, aop, loc);
        bool fp = (ppc_rclass(aop->type) == MREG_CLASS_FP);
        bool va_pos = is_variadic && (i + fixed_offset) >= fixed_n;
        is_fp[i]     = fp;
        is_f32_va[i] = false;
        arg_w[i]     = ppc_vreg_bytes(aop->type);
        /* For sub-word integer args, normalize appropriately (C vararg promotes to int). */
        if (!fp && aop->type.kind == PIR_TYPE_SCALAR &&
            (aop->type.u.scalar == PIR_SCALAR_I8 || aop->type.u.scalar == PIR_SCALAR_I16)) {
            bool sign_ext = false;
            if (!va_pos) {
                const PirParamDecl *pd = NULL;
                if (cal_fn && (i + fixed_offset) < cal_fn->param_count) pd = &cal_fn->params[i + fixed_offset];
                else if (cal_sig && (i + fixed_offset) < cal_sig->param_count) pd = &cal_sig->params[i + fixed_offset];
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
    free(is_f32_va);
    free(arg_w);
    free(arg_preg);
    free(arg_soff);

    /* Capture return value(s). */
    if (cabi_ret.kind == PIR_CABI_RET_MULTI_REG) {
        uint32_t nregs = cabi_ret.reg_count;
        MVReg saved_v[2] = { MVREG_NONE, MVREG_NONE };
        for (uint32_t k = 0u; k < nregs && k < 2u; ++k) {
            saved_v[k] = new_gp(c);
            emit(c, minst_make_2(MI_COPY, 4u, loc, mop_vreg_def(saved_v[k]), mop_preg_use(PPC_GP(3u + k))));
        }
        uint64_t agg_sz = cabi_ret.agg_size > 0u ? cabi_ret.agg_size : ((uint64_t)nregs * 4u);
        if (nregs == 2u && agg_sz > 4u && agg_sz < 8u) {
            /* SysV PPC32 SVR4: 5/6/7-byte aggregate returns are right-justified across r3:r4:
             * r3 low (agg_sz - 4) bytes hold bytes[0 .. hi_bytes-1], r4 holds bytes[hi_bytes .. agg_sz-1]. */
            uint64_t hi_bytes = agg_sz - 4u;
            for (uint64_t b = 0u; b < hi_bytes; ++b) {
                MVReg bv = saved_v[0];
                uint32_t sh = (uint32_t)((hi_bytes - 1u - b) * 8u);
                if (sh > 0u) {
                    bv = new_gp(c);
                    emit(c, minst_make_3(MI_PPC_SRWI, 4u, loc,
                        mop_vreg_def(bv), mop_vreg_use(saved_v[0]), mop_imm((int64_t)sh)));
                }
                emit(c, minst_make_3(MI_PPC_ST, 1u, loc,
                    mop_vreg_use(bv), mop_vreg_use(hidden_out_v), mop_imm((int64_t)b)));
            }
            for (uint64_t b = 0u; b < 4u; ++b) {
                MVReg bv = saved_v[1];
                uint32_t sh = (uint32_t)((3u - b) * 8u);
                if (sh > 0u) {
                    bv = new_gp(c);
                    emit(c, minst_make_3(MI_PPC_SRWI, 4u, loc,
                        mop_vreg_def(bv), mop_vreg_use(saved_v[1]), mop_imm((int64_t)sh)));
                }
                emit(c, minst_make_3(MI_PPC_ST, 1u, loc,
                    mop_vreg_use(bv), mop_vreg_use(hidden_out_v), mop_imm((int64_t)(hi_bytes + b))));
            }
        } else {
            for (uint32_t k = 0u; k < nregs && k < 2u; ++k) {
                uint64_t off = (uint64_t)k * 4u;
                emit(c, minst_make_3(MI_PPC_ST, 4u, loc,
                    mop_vreg_use(saved_v[k]), mop_vreg_use(hidden_out_v), mop_imm((int64_t)off)));
            }
        }
        return;
    }

    if (inst->results[0] != PIR_INVALID_ID &&
        !(ret_ty.kind == PIR_TYPE_SCALAR && ret_ty.u.scalar == PIR_SCALAR_VOID)) {
        MVReg dst = c->val_vreg[inst->results[0]];
        MPReg rpreg = (ppc_rclass(ret_ty) == MREG_CLASS_FP) ? PPC_F1 : PPC_R3;
        emit(c, minst_make_2(MI_COPY, ppc_vreg_bytes(ret_ty), loc, mop_vreg_def(dst), mop_preg_use(rpreg)));
    }
}

static bool ppc32_is_int_cmp(PirOpcode op) {
    return op >= PIR_OP_CMP_EQ && op <= PIR_OP_CMP_GE_U;
}

static bool ppc32_is_fp_cmp(PirOpcode op) {
    return op >= PIR_OP_FCMP_OEQ && op <= PIR_OP_FCMP_UGE;
}

static bool ppc32_is_known_zext(const PpcISelCtx *c, const PirOperand *op, uint8_t w) {
    if (op->kind != PIR_OPER_VAL || !c->val_def_inst) return false;
    uint32_t di = c->val_def_inst[op->u.val];
    if (di == PIR_INVALID_ID) return false;
    const PirInst *d = &c->fn->insts.data[di];
    if (d->op >= PIR_OP_CMP_EQ && d->op <= PIR_OP_FCMP_UGE) return true;
    if ((d->op == PIR_OP_LOAD || d->op == PIR_OP_ATOMIC_LOAD) &&
        ppc_rclass(d->ty) == MREG_CLASS_GP && ppc_mem_bytes(d->ty) <= w &&
        (!c->load_signed_ext || !c->load_signed_ext[di])) {
        return true;
    }
    if (d->op == PIR_OP_ZEXT && ppc_mem_bytes(d->operands[0].type) <= w) return true;
    return false;
}

static bool ppc32_resolve_mem_addr(const PpcISelCtx *c, const PirOperand *ptr_op,
                                   uint32_t cur_blk, bool *out_is_slot, uint32_t *out_sid,
                                   MVReg *out_base, int64_t *out_disp) {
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
    uint32_t di = c->val_def_inst[vid];
    if (di == PIR_INVALID_ID) return false;
    const PirInst *d = &c->fn->insts.data[di];
    if (d->op == PIR_OP_PTR_ADD && d->operands[1].kind == PIR_OPER_IMM_INT &&
        d->operands[0].kind == PIR_OPER_VAL) {
        int32_t off = (int32_t)pir_isel_eval_imm_u32(&d->operands[1]);
        PirValueId bvid = d->operands[0].u.val;
        if (c->alloca_slot[bvid] != UINT32_MAX && fits_simm16(off)) {
            *out_is_slot = true;
            *out_sid = c->alloca_slot[bvid];
            *out_disp = (int64_t)off;
            return true;
        }
        if (c->val_def_blk[vid] == cur_blk && c->val_uses[vid] == 1u && fits_simm16(off)) {
            *out_base = c->val_vreg[bvid];
            *out_disp = (int64_t)off;
            return true;
        }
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
            /* PPC slw/srw/sraw examine 6 bits (0..63), so ALWAYS mask to (bits - 1)! */
            MVReg sh_m = new_gp(c);
            emit(c, minst_make_3(MI_PPC_ANDI, 4u, loc,
                mop_vreg_def(sh_m), mop_vreg_use(rhs), mop_imm((int64_t)(bits - 1u))));

            MOpcode sop = (inst->op == PIR_OP_SHL) ? MI_PPC_SLW
                        : (inst->op == PIR_OP_SHR) ? MI_PPC_SRW : MI_PPC_SRAW;
            emit(c, minst_make_3(sop, 4u, loc, mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(sh_m)));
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
            MVReg tv  = mat_op(c, &inst->operands[1], loc);
            MVReg fv  = mat_op(c, &inst->operands[2], loc);
            uint8_t w = ppc_vreg_bytes(inst->ty);

            uint32_t tb = mfunc_new_block(c->mf, "sel_t");
            uint32_t fb = mfunc_new_block(c->mf, "sel_f");
            uint32_t mb = mfunc_new_block(c->mf, "sel_m");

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
            emit(c, minst_make_2(MI_PPC_BC, 4u, loc, mop_cond(cc), mop_block(tb)));
            emit(c, minst_make_1(MI_PPC_B, 4u, loc, mop_block(fb)));
            mfunc_add_edge(c->mf, c->cur_mblk, tb);
            mfunc_add_edge(c->mf, c->cur_mblk, fb);

            c->cur_mblk = tb;
            emit(c, minst_make_2(MI_COPY, w, loc, mop_vreg_def(dst), mop_vreg_use(tv)));
            emit(c, minst_make_1(MI_PPC_B, 4u, loc, mop_block(mb)));
            mfunc_add_edge(c->mf, tb, mb);

            c->cur_mblk = fb;
            emit(c, minst_make_2(MI_COPY, w, loc, mop_vreg_def(dst), mop_vreg_use(fv)));
            emit(c, minst_make_1(MI_PPC_B, 4u, loc, mop_block(mb)));
            mfunc_add_edge(c->mf, fb, mb);

            c->cur_mblk = mb;
            return;
        }

        case PIR_OP_ZEXT: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg src = mat_op(c, &inst->operands[0], loc);
            PirScalarType s_sc = inst->operands[0].type.u.scalar;
            uint8_t sw = ppc_mem_bytes(inst->operands[0].type);
            if (sw < 4u && ppc32_is_known_zext(c, &inst->operands[0], sw)) {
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
            emit_branch_pcopy(c, &inst->targets[0], loc);
            uint32_t dst_mb = c->blk_map[inst->targets[0].target];
            emit(c, minst_make_1(MI_PPC_B, 4u, loc, mop_block(dst_mb)));
            mfunc_add_edge(c->mf, c->cur_mblk, dst_mb);
            return;
        }

        case PIR_OP_BR: {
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

            PirSwitchPlan plan = pir_isel_plan_switch(inst, false, 128u, 128u, 0u);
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
                uint32_t raw = (uint32_t)(inst->switch_cases[k].is_negative
                                          ? (UINT64_C(0) - inst->switch_cases[k].case_lo)
                                          : inst->switch_cases[k].case_lo);
                int32_t sv = (inst->ty.u.scalar == PIR_SCALAR_I8)  ? (int32_t)(int8_t)raw
                           : (inst->ty.u.scalar == PIR_SCALAR_I16) ? (int32_t)(int16_t)raw
                                                                   : (int32_t)raw;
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
            if (c->fn->cabi_ret.kind == PIR_CABI_RET_MULTI_REG && c->multi_ret_vreg != MVREG_NONE) {
                uint32_t nregs = c->fn->cabi_ret.reg_count;
                uint64_t agg_sz = c->fn->cabi_ret.agg_size > 0u ? c->fn->cabi_ret.agg_size : ((uint64_t)nregs * 4u);
                MVReg vals[2] = { MVREG_NONE, MVREG_NONE };
                if (nregs == 2u && agg_sz > 4u && agg_sz < 8u) {
                    /* SysV PPC32 SVR4: right-justify 5/6/7-byte aggregate across r3:r4. */
                    uint64_t hi_bytes = agg_sz - 4u;
                    vals[0] = new_gp(c);
                    vals[1] = new_gp(c);
                    MVReg acc0 = new_gp(c);
                    emit_li(c, acc0, 0, loc);
                    for (uint64_t b = 0u; b < hi_bytes; ++b) {
                        MVReg bv = new_gp(c);
                        emit(c, minst_make_3(MI_PPC_LD, 1u, loc,
                            mop_vreg_def(bv), mop_vreg_use(c->multi_ret_vreg), mop_imm((int64_t)b)));
                        uint32_t sh = (uint32_t)((hi_bytes - 1u - b) * 8u);
                        if (sh > 0u) {
                            MVReg bs = new_gp(c);
                            emit(c, minst_make_3(MI_PPC_SLWI, 4u, loc,
                                mop_vreg_def(bs), mop_vreg_use(bv), mop_imm((int64_t)sh)));
                            bv = bs;
                        }
                        MVReg nx = (b + 1u == hi_bytes) ? vals[0] : new_gp(c);
                        emit(c, minst_make_3(MI_PPC_OR, 4u, loc,
                            mop_vreg_def(nx), mop_vreg_use(acc0), mop_vreg_use(bv)));
                        acc0 = nx;
                    }
                    MVReg acc1 = new_gp(c);
                    emit_li(c, acc1, 0, loc);
                    for (uint64_t b = 0u; b < 4u; ++b) {
                        MVReg bv = new_gp(c);
                        emit(c, minst_make_3(MI_PPC_LD, 1u, loc,
                            mop_vreg_def(bv), mop_vreg_use(c->multi_ret_vreg), mop_imm((int64_t)(hi_bytes + b))));
                        uint32_t sh = (uint32_t)((3u - b) * 8u);
                        if (sh > 0u) {
                            MVReg bs = new_gp(c);
                            emit(c, minst_make_3(MI_PPC_SLWI, 4u, loc,
                                mop_vreg_def(bs), mop_vreg_use(bv), mop_imm((int64_t)sh)));
                            bv = bs;
                        }
                        MVReg nx = (b + 1u == 4u) ? vals[1] : new_gp(c);
                        emit(c, minst_make_3(MI_PPC_OR, 4u, loc,
                            mop_vreg_def(nx), mop_vreg_use(acc1), mop_vreg_use(bv)));
                        acc1 = nx;
                    }
                } else {
                    for (uint32_t k = 0u; k < nregs && k < 2u; ++k) {
                        uint64_t off = (uint64_t)k * 4u;
                        vals[k] = new_gp(c);
                        emit(c, minst_make_3(MI_PPC_LD, 4u, loc,
                            mop_vreg_def(vals[k]), mop_vreg_use(c->multi_ret_vreg), mop_imm((int64_t)off)));
                    }
                }
                for (uint32_t k = 0u; k < nregs && k < 2u; ++k) {
                    emit(c, minst_make_2(MI_COPY, 4u, loc,
                        mop_preg_def(PPC_GP(3u + k)), mop_vreg_use(vals[k])));
                }
            } else if (inst->operand_count == 1u) {
                MVReg rv = mat_op(c, &inst->operands[0], loc);
                PirType rt = c->fn->ret_type;
                if (ppc_rclass(rt) == MREG_CLASS_GP && rt.kind == PIR_TYPE_SCALAR &&
                    (rt.u.scalar == PIR_SCALAR_I8 || rt.u.scalar == PIR_SCALAR_I16)) {
                    bool sx = (c->fn->attrs & PIR_FATTR_RET_SIGNEXT) != 0u;
                    rv = normalize_int(c, rv, rt, sx, loc);
                }
                MPReg rpreg = (ppc_rclass(rt) == MREG_CLASS_FP) ? PPC_F1 : PPC_R3;
                emit(c, minst_make_2(MI_COPY, ppc_vreg_bytes(rt), loc, mop_preg_def(rpreg), mop_vreg_use(rv)));
            }
            MInst rt = minst_make(MI_PPC_RET, 4u, loc);
            emit(c, rt);
            return;
        }

        case PIR_OP_ASSUME:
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
        case PIR_OP_CLZ: case PIR_OP_CTZ: case PIR_OP_POPCNT: case PIR_OP_BSWAP:
        case PIR_OP_SPLAT: case PIR_OP_EXTRACT: case PIR_OP_INSERT: case PIR_OP_SHUFFLE:
        case PIR_OP_ALLOCA: case PIR_OP_FIELD_PTR: case PIR_OP_ELEM_PTR:
        case PIR_OP_INVOKE: case PIR_OP_INVOKE_INDIRECT: case PIR_OP_TRAP_IF: case PIR_OP_TAILCALL: case PIR_OP_TAILCALL_INDIRECT:
        case PIR_OP_NEG: case PIR_OP_NOT: case PIR_OP_ABS:
        case PIR_OP_MIN_S: case PIR_OP_MIN_U: case PIR_OP_MAX_S: case PIR_OP_MAX_U:
        case PIR_OP_ADD_SAT_S: case PIR_OP_ADD_SAT_U: case PIR_OP_SUB_SAT_S: case PIR_OP_SUB_SAT_U:
        case PIR_OP_ROTL: case PIR_OP_ROTR: case PIR_OP_BITREV:
        case PIR_OP_FABS: case PIR_OP_FMIN: case PIR_OP_FMAX: case PIR_OP_FSQRT: case PIR_OP_FMA:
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
 * Entry Point: Function-Level Instruction Selection
 * ========================================================================= */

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
    ctx.multi_ret_vreg = MVREG_NONE;

    PirIselFuncMaps maps;
    pir_isel_init_func_maps(out_mf, fn, ppc32_vreg_spec, true, PIR_ISEL_ALLOCA_BY_VAL, 1u, &maps);
    ctx.val_vreg    = maps.val_vreg;
    ctx.alloca_slot = maps.alloca_slot;
    ctx.blk_map     = maps.blk_map;

    uint32_t nvals = fn->values.len;
    uint32_t ninsts = fn->insts.len;
    ctx.val_def_inst    = (uint32_t *)malloc(((size_t)nvals + 1u) * sizeof(uint32_t));
    ctx.val_def_blk     = (uint32_t *)malloc(((size_t)nvals + 1u) * sizeof(uint32_t));
    ctx.val_uses        = (uint32_t *)calloc((size_t)nvals + 1u, sizeof(uint32_t));
    ctx.inst_fused      = (uint8_t *)calloc((size_t)ninsts + 1u, sizeof(uint8_t));
    ctx.load_signed_ext = (uint8_t *)calloc((size_t)ninsts + 1u, sizeof(uint8_t));
    if (!ctx.val_def_inst || !ctx.val_def_blk || !ctx.val_uses ||
        !ctx.inst_fused || !ctx.load_signed_ext) abort();
    for (uint32_t v = 0u; v < nvals; ++v) {
        ctx.val_def_inst[v] = PIR_INVALID_ID;
        ctx.val_def_blk[v]  = PIR_INVALID_ID;
    }
    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        const PirBlock *pb = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < pb->insts.len; ++j) {
            uint32_t ii = pb->insts.data[j];
            const PirInst *in = &fn->insts.data[ii];
            for (uint32_t r = 0u; r < 2u; ++r) {
                if (in->results[r] != PIR_INVALID_ID) {
                    ctx.val_def_inst[in->results[r]] = ii;
                    ctx.val_def_blk[in->results[r]]  = b;
                }
            }
            for (uint32_t k = 0u; k < in->operand_count; ++k) {
                if (in->operands[k].kind == PIR_OPER_VAL) ctx.val_uses[in->operands[k].u.val]++;
            }
            uint32_t nt = (in->op == PIR_OP_BR) ? 2u
                        : (in->op == PIR_OP_JMP || in->op == PIR_OP_SWITCH) ? 1u : 0u;
            for (uint32_t t = 0u; t < nt; ++t) {
                for (uint32_t a = 0u; a < in->targets[t].arg_count; ++a) {
                    if (in->targets[t].args[a].kind == PIR_OPER_VAL) {
                        ctx.val_uses[in->targets[t].args[a].u.val]++;
                    }
                }
            }
            if (in->op == PIR_OP_SWITCH) {
                for (uint32_t k = 0u; k < in->switch_case_count; ++k) {
                    for (uint32_t a = 0u; a < in->switch_cases[k].target.arg_count; ++a) {
                        if (in->switch_cases[k].target.args[a].kind == PIR_OPER_VAL) {
                            ctx.val_uses[in->switch_cases[k].target.args[a].u.val]++;
                        }
                    }
                }
            }
        }
    }
    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        const PirBlock *pb = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < pb->insts.len; ++j) {
            uint32_t ii = pb->insts.data[j];
            const PirInst *in = &fn->insts.data[ii];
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
                    if (di != PIR_INVALID_ID && ctx.val_def_blk[pv] == b && ctx.val_uses[pv] == 1u) {
                        const PirInst *pa = &fn->insts.data[di];
                        if (pa->op == PIR_OP_PTR_ADD && pa->operands[1].kind == PIR_OPER_IMM_INT &&
                            pa->operands[0].kind == PIR_OPER_VAL &&
                            fits_simm16((int32_t)pir_isel_eval_imm_u32(&pa->operands[1]))) {
                            ctx.inst_fused[di] = 1u;
                            PirValueId bvid = pa->operands[0].u.val;
                            if (ctx.alloca_slot[bvid] != UINT32_MAX && ctx.val_uses[bvid] == 1u &&
                                ctx.val_def_inst[bvid] != PIR_INVALID_ID) {
                                ctx.inst_fused[ctx.val_def_inst[bvid]] = 1u;
                            }
                        } else if (pa->op == PIR_OP_ALLOCA_PTR && ctx.alloca_slot[pv] != UINT32_MAX) {
                            ctx.inst_fused[di] = 1u;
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
        }
    }

    /* Lower incoming parameters in block 0 (SysV PPC32 SVR4 ABI). */
    ctx.cur_mblk = ctx.blk_map[0];
    uint32_t gp_i = 0u, fp_i = 0u;
    uint64_t stk_off = 0u;
    uint32_t first_p = 0u;

    if (fn->cabi_ret.kind == PIR_CABI_RET_MULTI_REG && fn->param_count > 0u) {
        uint64_t sz = fn->cabi_ret.agg_size > 0u ? fn->cabi_ret.agg_size : 8u;
        uint32_t al = fn->cabi_ret.agg_align > 0u ? fn->cabi_ret.agg_align : 4u;
        uint32_t sid = mfunc_add_slot(out_mf, sz, al, false);
        MVReg rv = ctx.val_vreg[fn->params[0].val_id];
        emit(&ctx, minst_make_3(MI_FRAME_ADDR, 4u, 0u, mop_vreg_def(rv), mop_slot(sid), mop_imm(0)));
        ctx.multi_ret_vreg = rv;
        first_p = 1u;
    }

    for (uint32_t i = first_p; i < fn->param_count; ++i) {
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

    free(ctx.val_def_inst);
    free(ctx.val_def_blk);
    free(ctx.val_uses);
    free(ctx.inst_fused);
    free(ctx.load_signed_ext);
    pir_isel_free_func_maps(&maps);
    return ctx.ok;
}

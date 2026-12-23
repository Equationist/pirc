/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * Unified SPARC32 (SPARCv8) + SPARC64 (SPARCv9) Big-Endian Instruction Selection (LIR -> MIR).
 *
 * Reuses MI_T2_* MIR opcodes (width = 1, 2, 4 on 32-bit; 1, 2, 4, 8 on 64-bit).
 *
 * System V SPARCv8 32-bit ABI:
 *   - Up to 6 32-bit GP argument words in %o0..%o5 (%i0..%i5 after `save`);
 *     overflow words on 4-byte-aligned stack at [%sp+92] / [%fp+92].
 *   - Float (1 word) and double (2 consecutive words) are passed in GP regs/stack.
 *   - Int returns in %o0 (%i0); i64 in %o0:%o1; f32 in %f0; f64 in %f0:%f1.
 *   - Aggregate sret uses [%sp+64] / [%fp+64], `unimp <size>` after call, `jmp %i7+12`.
 *
 * System V SPARCv9 64-bit ABI:
 *   - Unified 8-byte parameter slots (%o0..%o5 / %i0..%i5 GP, %f0..%f31 FP, stack [%fp+2175+k*8]).
 *   - Packed f32/i32 struct groups (abi_group_words 2..4); variadics in GP/stack.
 *   - Scalar returns in %i0/%f0; multi-value returns up to 8 regs (<=32B); SRET in slot 0.
 */

#include "analysis/cfg.h"
#include "backend/backend.h"
#include "backend/isel_common.h"
#include "backend/sparc64/sparc_common.h"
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
    bool                 is_64;
    uint8_t              ptr_w;
    bool                 ok;

    MVReg    *val_vreg;
    uint32_t *alloca_slot;
    uint32_t *blk_map;
    uint32_t  cur_mblk;

    /* SPARC32 hidden sret pointer vreg (PIR_CABI_RET_SRET_X8 at [%fp+64]). */
    MVReg     sret_ptr_vreg;

    /* O(N) fusion & value-use metadata */
    PirIselIntAnalysis ia;
    PirInstId *val_def_inst;
    uint32_t  *val_def_blk;
    uint32_t  *val_uses;
    uint8_t   *inst_fused;
    uint8_t   *is_fusion_root;
    uint8_t   *load_signed_ext;
    uint32_t  *val_demanded;
    uint8_t   *ext_elided;
    uint8_t   *val_u16_bounded;
    PirInstId *div_for_rem;
} SparcISelCtx;

static MCond sparc_swap_cond(MCond cc) {
    switch ((unsigned)cc) {
        case MCOND_LT: return MCOND_GT;
        case MCOND_LE: return MCOND_GE;
        case MCOND_GT: return MCOND_LT;
        case MCOND_GE: return MCOND_LE;
        case MCOND_CC: return MCOND_HI;
        case MCOND_LS: return MCOND_CS;
        case MCOND_HI: return MCOND_CC;
        case MCOND_CS: return MCOND_LS;
        default:       return cc;
    }
}

static bool sparc_op_is_zero_int(const PirOperand *op, bool is_64) {
    if (op->kind != PIR_OPER_IMM_INT) return false;
    return is_64 ? (pir_isel_eval_imm_u64(op) == 0u) : (pir_isel_eval_imm_u32(op) == 0u);
}

static int64_t sparc_ext_imm(const PirOperand *op, uint8_t w, bool is_signed, bool is_64) {
    if (!is_64) {
        uint32_t raw = pir_isel_eval_imm_u32(op);
        uint32_t v = (w == 1u) ? (is_signed ? (uint32_t)(int32_t)(int8_t)raw  : (raw & 0xFFu))
                   : (w == 2u) ? (is_signed ? (uint32_t)(int32_t)(int16_t)raw : (raw & 0xFFFFu))
                               : raw;
        return (int64_t)(int32_t)v;
    }
    uint64_t raw = pir_isel_eval_imm_u64(op);
    if (w == 1u) return is_signed ? (int64_t)(int8_t)raw  : (int64_t)(raw & 0xFFu);
    if (w == 2u) return is_signed ? (int64_t)(int16_t)raw : (int64_t)(raw & 0xFFFFu);
    if (w == 4u) return is_signed ? (int64_t)(int32_t)raw : (int64_t)(raw & 0xFFFFFFFFu);
    return (int64_t)raw;
}

static int64_t sparc_ptr_add_imm(const PirInst *pa, bool is_64) {
    if (!is_64) return (int64_t)(int32_t)pir_isel_eval_imm_u32(&pa->operands[1]);
    uint64_t raw = pir_isel_eval_imm_u64(&pa->operands[1]);
    if (pa->ty.kind == PIR_TYPE_SCALAR && pa->ty.u.scalar == PIR_SCALAR_I32) {
        return (int64_t)(int32_t)(uint32_t)raw;
    }
    return (int64_t)raw;
}

static bool sparc_mem_is_unaligned(bool is_fp, uint8_t w, uint32_t align, bool is_64) {
    if (!is_64 && is_fp) return align > 0u && align < 4u;
    return align > 0u && align < w;
}

static uint8_t sparc_val_width(PirType ty, bool is_64) {
    if (ty.kind != PIR_TYPE_SCALAR) return is_64 ? 8u : 4u;
    switch (ty.u.scalar) {
        case PIR_SCALAR_I8:   return 1u;
        case PIR_SCALAR_I16:  return 2u;
        case PIR_SCALAR_F64:  return 8u;
        case PIR_SCALAR_I32:
        case PIR_SCALAR_F32:  return 4u;
        case PIR_SCALAR_VOID: return is_64 ? 0u : 4u;
        case PIR_SCALAR_I64:
        case PIR_SCALAR_PTR:
        case PIR_SCALAR_I128:
        case PIR_SCALAR_IPTR:
        case PIR_SCALAR_F16:
        case PIR_SCALAR_VALIST:
            return is_64 ? 8u : 4u;
    }
    return is_64 ? 8u : 4u;
}

static void emit(SparcISelCtx *c, MInst ins) {
    mblock_push(&c->mf->blocks.data[c->cur_mblk], ins);
}

static MVReg new_gp(SparcISelCtx *c) {
    return mfunc_new_vreg(c->mf, MREG_CLASS_GP, c->ptr_w);
}

static MVReg new_fp(SparcISelCtx *c, uint8_t bytes) {
    return mfunc_new_vreg(c->mf, MREG_CLASS_FP, bytes == 8u ? 8u : 4u);
}

static void emit_li(SparcISelCtx *c, MVReg dst, uint64_t val, uint32_t loc) {
    int64_t imm = c->is_64 ? (int64_t)val : (int64_t)(int32_t)(uint32_t)val;
    emit(c, minst_make_2(MI_T2_LI, c->ptr_w, loc, mop_vreg_def(dst), mop_imm(imm)));
}

static void emit_copy(SparcISelCtx *c, MVReg dst, MVReg src, uint8_t w, uint32_t loc) {
    emit(c, minst_make_2(MI_COPY, w, loc, mop_vreg_def(dst), mop_vreg_use(src)));
}

static void emit_copy_v2p(SparcISelCtx *c, MPReg dst, MVReg src, uint8_t w, uint32_t loc) {
    emit(c, minst_make_2(MI_COPY, w, loc, mop_preg_def(dst), mop_vreg_use(src)));
}

static void emit_copy_p2v(SparcISelCtx *c, MVReg dst, MPReg src, uint8_t w, uint32_t loc) {
    emit(c, minst_make_2(MI_COPY, w, loc, mop_vreg_def(dst), mop_preg_use(src)));
}

static void emit_ext(SparcISelCtx *c, MVReg dst, MVReg src, uint8_t from_w,
                     bool is_signed, uint32_t loc) {
    if (from_w >= c->ptr_w) {
        emit_copy(c, dst, src, c->ptr_w, loc);
        return;
    }
    MInst e = minst_make_2(MI_T2_EXT, from_w, loc, mop_vreg_def(dst), mop_vreg_use(src));
    e.is_signed = is_signed;
    emit(c, e);
}

static void emit_sym_addr(SparcISelCtx *c, MVReg dst, const char *name,
                          int64_t offset, uint32_t loc) {
    PirSymMeta sm = pir_isel_lookup_sym(c->mod, name);
    emit(c, minst_make_2(MI_T2_SYM_ADDR, c->ptr_w, loc,
        mop_vreg_def(dst), mop_sym(name, sm.is_func ? 0 : offset, sm.is_func, sm.is_tls, false)));
    if (sm.is_func && offset != 0) {
        MVReg t = new_gp(c);
        emit_copy(c, t, dst, c->ptr_w, loc);
        emit(c, minst_make_3(MI_T2_ADDI, c->ptr_w, loc,
            mop_vreg_def(dst), mop_vreg_use(t), mop_imm(offset)));
    }
}

static void emit_load_imm_fp(SparcISelCtx *c, MVReg dst, uint64_t bits, uint8_t w, uint32_t loc) {
    emit(c, minst_make_2(MI_T2_LOAD_IMM_FP, w, loc, mop_vreg_def(dst), mop_imm((int64_t)bits)));
}

static MVReg mat_op(SparcISelCtx *c, const PirOperand *op, uint32_t loc) {
    switch (op->kind) {
        case PIR_OPER_VAL:
            return c->val_vreg[op->u.val];
        case PIR_OPER_IMM_INT: {
            MVReg r = new_gp(c);
            emit_li(c, r, c->is_64 ? pir_isel_eval_imm_u64(op) : (uint64_t)pir_isel_eval_imm_u32(op), loc);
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

static PirValueId sparc_ia_canon(const SparcISelCtx *c, PirValueId v) {
    return (c->ia.val_alias && v < c->ia.nv) ? c->ia.val_alias[v] : v;
}

static bool sparc_same_int_op(const SparcISelCtx *c, const PirOperand *a, const PirOperand *b) {
    if (a->kind != b->kind) return false;
    if (a->kind == PIR_OPER_VAL) {
        return sparc_ia_canon(c, a->u.val) == sparc_ia_canon(c, b->u.val);
    }
    if (a->kind == PIR_OPER_IMM_INT) {
        return c->is_64 ? (pir_isel_eval_imm_u64(a) == pir_isel_eval_imm_u64(b))
                        : (pir_isel_eval_imm_u32(a) == pir_isel_eval_imm_u32(b));
    }
    return false;
}

/* ---- 32-bit & 64-bit Sign/Zero-Extension Tracking ---- */

static bool sparc32_eval_const_u32(const SparcISelCtx *c, const PirOperand *op, uint32_t *out_val) {
    if (op->kind == PIR_OPER_IMM_INT) {
        *out_val = pir_isel_eval_imm_u32(op);
        return true;
    }
    if (op->kind == PIR_OPER_VAL && c->val_def_inst && op->u.val < c->fn->values.len) {
        PirInstId diid = c->val_def_inst[op->u.val];
        if (diid != PIR_INVALID_ID) {
            const PirInst *d = &c->fn->insts.data[diid];
            if (d->op == PIR_OP_CONST && d->operands[0].kind == PIR_OPER_IMM_INT) {
                *out_val = pir_isel_eval_imm_u32(&d->operands[0]);
                return true;
            }
        }
    }
    return false;
}

static bool sparc32_is_pow2_bit(uint32_t v, uint32_t *out_bit) {
    if (v == 0u || (v & (v - 1u)) != 0u) return false;
    uint32_t k = 0u;
    while ((v >> k) > 1u) k++;
    *out_bit = k;
    return true;
}

static bool sparc_op_has_zext(const SparcISelCtx *c, const PirOperand *op, uint8_t w) {
    if (w >= c->ptr_w) return true;
    if (c->is_64) {
        if (op->kind == PIR_OPER_IMM_INT) {
            uint64_t mask = (w == 1u) ? UINT64_C(0xFF)
                          : (w == 2u) ? UINT64_C(0xFFFF) : UINT64_C(0xFFFFFFFF);
            return pir_isel_eval_imm_u64(op) <= mask;
        }
        if (op->kind == PIR_OPER_VAL && c->ia.props && op->u.val < c->ia.nv) {
            return pir_vprop_has_zext(c->ia.props[sparc_ia_canon(c, op->u.val)], w);
        }
        return false;
    }
    if (w != 1u && w != 2u) return false;
    uint32_t mask = (w == 1u) ? 0xFFu : 0xFFFFu;
    if (op->kind == PIR_OPER_IMM_INT) return pir_isel_eval_imm_u32(op) <= mask;
    if (op->kind != PIR_OPER_VAL || !c->val_def_inst) return false;
    PirValueId cv = sparc_ia_canon(c, op->u.val);
    if (c->ia.props && cv < c->ia.nv && pir_vprop_has_zext(c->ia.props[cv], w)) return true;
    PirInstId diid = c->val_def_inst[cv];
    if (diid == PIR_INVALID_ID) return false;
    const PirInst *d = &c->fn->insts.data[diid];
    switch ((unsigned)d->op) {
        case PIR_OP_LOAD:
            return !pir_isel_is_fp_type(d->ty) && sparc_val_width(d->ty, false) <= w &&
                   (!c->load_signed_ext || !c->load_signed_ext[diid]);
        case PIR_OP_ATOMIC_LOAD:
            return sparc_val_width(d->ty, false) <= w;
        case PIR_OP_CMP_EQ:   case PIR_OP_CMP_NE:
        case PIR_OP_CMP_LT_S: case PIR_OP_CMP_LE_S: case PIR_OP_CMP_GT_S: case PIR_OP_CMP_GE_S:
        case PIR_OP_CMP_LT_U: case PIR_OP_CMP_LE_U: case PIR_OP_CMP_GT_U: case PIR_OP_CMP_GE_U:
        case PIR_OP_FCMP_OEQ: case PIR_OP_FCMP_ONE:
        case PIR_OP_FCMP_OLT: case PIR_OP_FCMP_OLE: case PIR_OP_FCMP_OGT: case PIR_OP_FCMP_OGE:
        case PIR_OP_FCMP_UEQ: case PIR_OP_FCMP_UNE:
        case PIR_OP_FCMP_ULT: case PIR_OP_FCMP_ULE: case PIR_OP_FCMP_UGT: case PIR_OP_FCMP_UGE:
            return true;
        case PIR_OP_ZEXT:
            return !(c->ext_elided && c->ext_elided[diid]) &&
                   sparc_val_width(d->operands[0].type, false) <= w;
        case PIR_OP_TRUNC:
            return !(c->ext_elided && c->ext_elided[diid]) &&
                   sparc_val_width(d->ty, false) <= w;
        case PIR_OP_AND: {
            uint32_t m = 0u;
            return (sparc32_eval_const_u32(c, &d->operands[1], &m) && m <= mask) ||
                   (sparc32_eval_const_u32(c, &d->operands[0], &m) && m <= mask);
        }
        case PIR_OP_CONST:
            return d->operands[0].kind == PIR_OPER_IMM_INT &&
                   pir_isel_eval_imm_u32(&d->operands[0]) <= mask;
        default:
            return false;
    }
}

static bool sparc_op_has_sext(const SparcISelCtx *c, const PirOperand *op, uint8_t w) {
    if (w >= c->ptr_w) return true;
    if (c->is_64) {
        if (op->kind == PIR_OPER_IMM_INT) {
            int64_t sv = (int64_t)pir_isel_eval_imm_u64(op);
            if (w == 1u) return sv >= INT8_MIN  && sv <= INT8_MAX;
            if (w == 2u) return sv >= INT16_MIN && sv <= INT16_MAX;
            if (w == 4u) return sv >= INT32_MIN && sv <= INT32_MAX;
            return true;
        }
        if (op->kind == PIR_OPER_VAL && c->ia.props && op->u.val < c->ia.nv) {
            return pir_vprop_has_sext(c->ia.props[sparc_ia_canon(c, op->u.val)], w);
        }
        return false;
    }
    if (w != 1u && w != 2u) return false;
    int32_t smin = (w == 1u) ? INT8_MIN : INT16_MIN;
    int32_t smax = (w == 1u) ? INT8_MAX : INT16_MAX;
    if (op->kind == PIR_OPER_IMM_INT) {
        int32_t v = (int32_t)pir_isel_eval_imm_u32(op);
        return v >= smin && v <= smax;
    }
    if (op->kind != PIR_OPER_VAL || !c->val_def_inst) return false;
    PirValueId cv = sparc_ia_canon(c, op->u.val);
    if (c->ia.props && cv < c->ia.nv && pir_vprop_has_sext(c->ia.props[cv], w)) return true;
    PirInstId diid = c->val_def_inst[cv];
    if (diid == PIR_INVALID_ID) return false;
    const PirInst *d = &c->fn->insts.data[diid];
    if (d->op == PIR_OP_LOAD && !pir_isel_is_fp_type(d->ty) &&
        c->load_signed_ext && c->load_signed_ext[diid] != 0u &&
        sparc_val_width(d->ty, false) <= w) return true;
    if (d->op == PIR_OP_SEXT && !(c->ext_elided && c->ext_elided[diid]) &&
        sparc_val_width(d->operands[0].type, false) <= w) return true;
    if (d->op == PIR_OP_CONST && d->operands[0].kind == PIR_OPER_IMM_INT) {
        int32_t v = (int32_t)pir_isel_eval_imm_u32(&d->operands[0]);
        return v >= smin && v <= smax;
    }
    if (w == 2u && sparc_op_has_zext(c, op, 1u)) return true;
    return false;
}

static bool sparc_op_needs_ext(const SparcISelCtx *c, const PirOperand *op,
                               uint8_t w, bool is_signed) {
    if (w >= c->ptr_w || op->kind == PIR_OPER_IMM_INT) return false;
    return is_signed ? !sparc_op_has_sext(c, op, w) : !sparc_op_has_zext(c, op, w);
}

static MVReg mat_ext(SparcISelCtx *c, const PirOperand *op, uint8_t w,
                     bool is_signed, uint32_t loc) {
    if (w < c->ptr_w && op->kind == PIR_OPER_IMM_INT) {
        MVReg r = new_gp(c);
        emit_li(c, r, (uint64_t)sparc_ext_imm(op, w, is_signed, c->is_64), loc);
        return r;
    }
    if (w < c->ptr_w && (is_signed ? sparc_op_has_sext(c, op, w) : sparc_op_has_zext(c, op, w))) {
        return mat_op(c, op, loc);
    }
    MVReg v = mat_op(c, op, loc);
    if (w >= c->ptr_w) return v;
    MVReg e = new_gp(c);
    emit_ext(c, e, v, w, is_signed, loc);
    return e;
}

/* ---- Fusion Analysis ---- */

static bool sparc_can_fuse_cmp_select(const SparcISelCtx *c, const PirInst *sel, const PirInst *cmp) {
    if (pir_isel_is_fp_type(sel->ty)) return false;
    if (cmp->op < PIR_OP_CMP_EQ || cmp->op > PIR_OP_CMP_GE_U) return false;
    bool is_64 = c->is_64;
    uint8_t cw = sparc_val_width(cmp->operands[0].type, is_64);
    bool is_s = (cmp->op == PIR_OP_CMP_LT_S || cmp->op == PIR_OP_CMP_LE_S ||
                 cmp->op == PIR_OP_CMP_GT_S || cmp->op == PIR_OP_CMP_GE_S);
    bool imm_s = is_s || (is_64 && cw == 4u && (cmp->op == PIR_OP_CMP_EQ || cmp->op == PIR_OP_CMP_NE));

    bool op1_imm = (cmp->operands[1].kind == PIR_OPER_IMM_INT &&
                    sparc_fits_simm13(sparc_ext_imm(&cmp->operands[1], cw, imm_s, is_64)));
    bool op0_imm = (!op1_imm && cmp->operands[0].kind == PIR_OPER_IMM_INT &&
                    sparc_fits_simm13(sparc_ext_imm(&cmp->operands[0], cw, imm_s, is_64)));
    const PirOperand *lhs_op = op0_imm ? &cmp->operands[1] : &cmp->operands[0];
    const PirOperand *rhs_op = op0_imm ? &cmp->operands[0] : &cmp->operands[1];
    bool rhs_is_imm = (op1_imm || op0_imm);

    PirValueId seen[4];
    uint32_t nseen = 0u, distinct = 0u, ngp = 0u;
    const PirOperand *gp_ops[4];
    bool gp_fresh[4];

    gp_ops[ngp] = lhs_op;
    gp_fresh[ngp] = (!is_64 || cw != 4u) && sparc_op_needs_ext(c, lhs_op, cw, is_s);
    ngp++;

    if (!rhs_is_imm) {
        gp_ops[ngp] = rhs_op;
        gp_fresh[ngp] = (!is_64 || cw != 4u) && sparc_op_needs_ext(c, rhs_op, cw, is_s);
        ngp++;
    }

    for (uint32_t si = 1u; si <= 2u; ++si) {
        const PirOperand *sv = &sel->operands[si];
        bool fits_sel_imm = false;
        if (sv->kind == PIR_OPER_IMM_INT) {
            fits_sel_imm = is_64
                ? sparc_fits_simm11((int64_t)pir_isel_eval_imm_u64(sv))
                : sparc_fits_simm13((int64_t)(int32_t)pir_isel_eval_imm_u32(sv));
        }
        if (!fits_sel_imm) {
            gp_ops[ngp] = sv;
            gp_fresh[ngp] = false;
            ngp++;
        }
    }

    for (uint32_t k = 0u; k < ngp; ++k) {
        if (gp_fresh[k] || gp_ops[k]->kind != PIR_OPER_VAL) {
            distinct++;
            continue;
        }
        PirValueId v = is_64 ? sparc_ia_canon(c, gp_ops[k]->u.val) : gp_ops[k]->u.val;
        bool dup = false;
        for (uint32_t m = 0u; m < nseen; ++m) {
            if (seen[m] == v) { dup = true; break; }
        }
        if (!dup) {
            if (nseen < 4u) seen[nseen++] = v;
            distinct++;
        }
    }
    return distinct <= 3u;
}

static PirValueId sparc32_canon_val(const PirValueId *alias, PirValueId v) {
    while (alias[v] != v) v = alias[v];
    return v;
}

static bool sparc32_match_bittest_select(const SparcISelCtx *c, uint32_t blk_id, const PirInst *sel,
                                         PirInstId *out_cmp, PirInstId *out_and,
                                         PirOperand *out_src, uint32_t *out_bit) {
    if (sel->op != PIR_OP_SELECT || pir_isel_is_fp_type(sel->ty)) return false;
    if (sel->operands[0].kind != PIR_OPER_VAL) return false;
    PirValueId cv = sel->operands[0].u.val;
    PirInstId ciid = c->val_def_inst[cv];
    if (ciid == PIR_INVALID_ID || c->val_def_blk[cv] != blk_id) return false;
    const PirInst *cmp = &c->fn->insts.data[ciid];
    if (cmp->op != PIR_OP_CMP_NE || !sparc_op_is_zero_int(&cmp->operands[1], false) ||
        cmp->operands[0].kind != PIR_OPER_VAL) return false;
    PirValueId av = cmp->operands[0].u.val;
    PirInstId aiid = c->val_def_inst[av];
    if (aiid == PIR_INVALID_ID || c->val_def_blk[av] != blk_id) return false;
    const PirInst *and_i = &c->fn->insts.data[aiid];
    if (and_i->op != PIR_OP_AND) return false;
    uint32_t mask = 0u, bit = 0u;
    PirOperand src_op = {0};
    if (sparc32_eval_const_u32(c, &and_i->operands[1], &mask) && sparc32_is_pow2_bit(mask, &bit)) {
        src_op = and_i->operands[0];
    } else if (sparc32_eval_const_u32(c, &and_i->operands[0], &mask) && sparc32_is_pow2_bit(mask, &bit)) {
        src_op = and_i->operands[1];
    } else {
        return false;
    }
    if (out_cmp) *out_cmp = ciid;
    if (out_and) *out_and = aiid;
    if (out_src) *out_src = src_op;
    if (out_bit) *out_bit = bit;
    return true;
}

static bool sparc32_match_xor_select(const SparcISelCtx *c, uint32_t blk_id, const PirInst *sel,
                                     PirInstId *out_xor, PirOperand *out_c_op) {
    if (sel->operands[1].kind != PIR_OPER_VAL || sel->operands[2].kind != PIR_OPER_VAL) return false;
    PirValueId tv = sel->operands[1].u.val;
    PirValueId fv = sel->operands[2].u.val;
    PirInstId xiid = c->val_def_inst[tv];
    if (xiid == PIR_INVALID_ID || c->val_def_blk[tv] != blk_id) return false;
    const PirInst *xi = &c->fn->insts.data[xiid];
    if (xi->op != PIR_OP_XOR) return false;
    if (xi->operands[0].kind == PIR_OPER_VAL && xi->operands[0].u.val == fv) {
        if (out_xor) *out_xor = xiid;
        if (out_c_op) *out_c_op = xi->operands[1];
        return true;
    }
    if (xi->operands[1].kind == PIR_OPER_VAL && xi->operands[1].u.val == fv) {
        if (out_xor) *out_xor = xiid;
        if (out_c_op) *out_c_op = xi->operands[0];
        return true;
    }
    return false;
}

static void sparc32_recompute_uses(SparcISelCtx *c, const PirValueId *alias) {
    const PirFunction *fn = c->fn;
    uint32_t nv = fn->values.len, nb = fn->blocks.len;
    memset(c->val_uses, 0, ((size_t)nv + 1u) * sizeof(uint32_t));
    for (uint32_t b = 0u; b < nb; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            if (c->inst_fused[iid]) continue;
            const PirInst *inst = &fn->insts.data[iid];
            if (inst->op == PIR_OP_LOAD || inst->op == PIR_OP_STORE) {
                const PirOperand *pop = (inst->op == PIR_OP_LOAD) ? &inst->operands[0] : &inst->operands[1];
                if (pop->kind == PIR_OPER_VAL && pop->u.val < nv) {
                    PirInstId piid = c->val_def_inst[sparc32_canon_val(alias, pop->u.val)];
                    if (piid != PIR_INVALID_ID && c->inst_fused[piid] &&
                        fn->insts.data[piid].op == PIR_OP_PTR_ADD) {
                        for (uint32_t k = 0u; k < 2u; ++k) {
                            const PirOperand *po = &fn->insts.data[piid].operands[k];
                            if (po->kind == PIR_OPER_VAL && po->u.val < nv) {
                                c->val_uses[sparc32_canon_val(alias, po->u.val)]++;
                            }
                        }
                    }
                }
            }
            if ((inst->op == PIR_OP_BR || inst->op == PIR_OP_SELECT) && c->is_fusion_root[iid] &&
                inst->operands[0].kind == PIR_OPER_VAL && inst->operands[0].u.val < nv) {
                PirInstId ciid = c->val_def_inst[inst->operands[0].u.val];
                if (ciid != PIR_INVALID_ID) {
                    const PirInst *cmp = &fn->insts.data[ciid];
                    for (uint32_t k = 0u; k < cmp->operand_count; ++k) {
                        if (cmp->operands[k].kind == PIR_OPER_VAL && cmp->operands[k].u.val < nv) {
                            c->val_uses[sparc32_canon_val(alias, cmp->operands[k].u.val)]++;
                        }
                    }
                }
            }
            if (inst->op == PIR_OP_SELECT) {
                PirInstId ciid = PIR_INVALID_ID, aiid = PIR_INVALID_ID, xiid = PIR_INVALID_ID;
                PirOperand src_op = {0}, c_op = {0};
                if (sparc32_match_bittest_select(c, b, inst, &ciid, &aiid, &src_op, NULL) &&
                    c->inst_fused[ciid] && src_op.kind == PIR_OPER_VAL && src_op.u.val < nv) {
                    c->val_uses[sparc32_canon_val(alias, src_op.u.val)]++;
                }
                if (sparc32_match_xor_select(c, b, inst, &xiid, &c_op) && c->inst_fused[xiid]) {
                    uint32_t cv = 0u;
                    bool imm_ok = sparc32_eval_const_u32(c, &c_op, &cv) && sparc_fits_simm13((int32_t)cv);
                    if (!imm_ok && c_op.kind == PIR_OPER_VAL && c_op.u.val < nv) {
                        c->val_uses[sparc32_canon_val(alias, c_op.u.val)]++;
                    }
                }
            }
            for (uint32_t k = 0u; k < inst->operand_count; ++k) {
                if (inst->operands[k].kind == PIR_OPER_VAL && inst->operands[k].u.val < nv) {
                    c->val_uses[sparc32_canon_val(alias, inst->operands[k].u.val)]++;
                }
            }
            uint32_t nt = (inst->op == PIR_OP_BR) ? 2u
                        : (inst->op == PIR_OP_JMP || inst->op == PIR_OP_SWITCH) ? 1u : 0u;
            for (uint32_t t = 0u; t < nt; ++t) {
                for (uint32_t a = 0u; a < inst->targets[t].arg_count; ++a) {
                    if (inst->targets[t].args[a].kind == PIR_OPER_VAL &&
                        inst->targets[t].args[a].u.val < nv) {
                        c->val_uses[sparc32_canon_val(alias, inst->targets[t].args[a].u.val)]++;
                    }
                }
            }
            for (uint32_t k = 0u; k < inst->switch_case_count; ++k) {
                const PirBranchTarget *bt = &inst->switch_cases[k].target;
                for (uint32_t a = 0u; a < bt->arg_count; ++a) {
                    if (bt->args[a].kind == PIR_OPER_VAL && bt->args[a].u.val < nv) {
                        c->val_uses[sparc32_canon_val(alias, bt->args[a].u.val)]++;
                    }
                }
            }
        }
    }
}

/* SPARC32-specific pre-passes: algebraic identities, single-pred ptr_add CSE,
 * counted-IV non-wrapping ext elimination, 32-bit demanded bits, sext(load) folding. */
static void sparc32_pre_analyze(SparcISelCtx *c, PirValueId *alias) {
    const PirFunction *fn = c->fn;
    uint32_t nv = fn->values.len, ni = fn->insts.len, nb = fn->blocks.len;

    /* Pass 1a: Algebraic identities: (x + C) + (-C) == x and zext_W(trunc_W(zext_W(x))) == x. */
    for (uint32_t b = 0u; b < nb; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            const PirInst *inst = &fn->insts.data[iid];
            if (inst->results[0] == PIR_INVALID_ID || inst->results[0] >= nv) continue;
            PirValueId res = inst->results[0];

            if ((inst->op == PIR_OP_ADD || inst->op == PIR_OP_SUB) &&
                inst->ty.kind == PIR_TYPE_SCALAR && inst->ty.u.scalar == PIR_SCALAR_I32 &&
                !(inst->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U))) {
                uint32_t c2 = 0u;
                if (inst->operands[0].kind == PIR_OPER_VAL &&
                    sparc32_eval_const_u32(c, &inst->operands[1], &c2)) {
                    uint32_t eff2 = (inst->op == PIR_OP_ADD) ? c2 : (0u - c2);
                    PirValueId base = sparc32_canon_val(alias, inst->operands[0].u.val);
                    if (eff2 == 0u) { alias[res] = base; c->inst_fused[iid] = 1u; continue; }
                    PirInstId biid = c->val_def_inst[base];
                    if (biid != PIR_INVALID_ID) {
                        const PirInst *bi = &fn->insts.data[biid];
                        uint32_t c1 = 0u;
                        if ((bi->op == PIR_OP_ADD || bi->op == PIR_OP_SUB) &&
                            bi->ty.kind == PIR_TYPE_SCALAR && bi->ty.u.scalar == PIR_SCALAR_I32 &&
                            !(bi->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) &&
                            bi->operands[0].kind == PIR_OPER_VAL &&
                            sparc32_eval_const_u32(c, &bi->operands[1], &c1)) {
                            uint32_t eff1 = (bi->op == PIR_OP_ADD) ? c1 : (0u - c1);
                            if ((uint32_t)(eff1 + eff2) == 0u) {
                                alias[res] = sparc32_canon_val(alias, bi->operands[0].u.val);
                                c->inst_fused[iid] = 1u;
                                continue;
                            }
                        }
                    }
                }
            }

            if (inst->op == PIR_OP_ZEXT && inst->operand_count == 1u &&
                inst->operands[0].kind == PIR_OPER_VAL) {
                uint8_t w = sparc_val_width(inst->operands[0].type, false);
                if (w == 1u || w == 2u) {
                    PirValueId tv = sparc32_canon_val(alias, inst->operands[0].u.val);
                    PirInstId tiid = c->val_def_inst[tv];
                    if (tiid != PIR_INVALID_ID && fn->insts.data[tiid].op == PIR_OP_TRUNC &&
                        fn->insts.data[tiid].operands[0].kind == PIR_OPER_VAL) {
                        PirValueId srcv = sparc32_canon_val(alias, fn->insts.data[tiid].operands[0].u.val);
                        PirOperand tmp_op = {0};
                        tmp_op.kind = PIR_OPER_VAL;
                        tmp_op.u.val = srcv;
                        if (sparc_op_has_zext(c, &tmp_op, w)) {
                            alias[res] = srcv; c->inst_fused[iid] = 1u; continue;
                        }
                    }
                }
            }
        }
    }

    /* Pass 1b: Single-pred CSE for ptr_add(base, shl(idx, k)). */
    uint32_t *pred_cnt  = (uint32_t *)calloc((size_t)nb + 1u, sizeof(uint32_t));
    uint32_t *sole_pred = (uint32_t *)malloc(((size_t)nb + 1u) * sizeof(uint32_t));
    if (!pred_cnt || !sole_pred) abort();
    for (uint32_t b = 0u; b < nb; ++b) sole_pred[b] = UINT32_MAX;
    for (uint32_t b = 0u; b < nb; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        if (blk->insts.len == 0u) continue;
        const PirInst *term = &fn->insts.data[blk->insts.data[blk->insts.len - 1u]];
        uint32_t nt = (term->op == PIR_OP_BR) ? 2u
                    : (term->op == PIR_OP_JMP || term->op == PIR_OP_SWITCH) ? 1u : 0u;
        for (uint32_t t = 0u; t < nt; ++t) {
            uint32_t dst = term->targets[t].target;
            if (dst < nb) { pred_cnt[dst]++; sole_pred[dst] = b; }
        }
        for (uint32_t k = 0u; k < term->switch_case_count; ++k) {
            uint32_t dst = term->switch_cases[k].target.target;
            if (dst < nb) { pred_cnt[dst]++; sole_pred[dst] = b; }
        }
    }
    for (uint32_t b = 0u; b < nb; ++b) {
        if (pred_cnt[b] != 1u || sole_pred[b] == b || sole_pred[b] >= nb) continue;
        const PirBlock *pblk = &fn->blocks.data[sole_pred[b]];
        const PirBlock *blk  = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            if (c->inst_fused[iid]) continue;
            const PirInst *inst = &fn->insts.data[iid];
            if (inst->op != PIR_OP_PTR_ADD || inst->results[0] == PIR_INVALID_ID) continue;
            if (inst->operands[0].kind != PIR_OPER_VAL || inst->operands[1].kind != PIR_OPER_VAL) continue;
            PirValueId base = sparc32_canon_val(alias, inst->operands[0].u.val);
            PirInstId oiid  = c->val_def_inst[sparc32_canon_val(alias, inst->operands[1].u.val)];
            if (oiid == PIR_INVALID_ID || fn->insts.data[oiid].op != PIR_OP_SHL) continue;
            const PirInst *sh = &fn->insts.data[oiid];
            uint32_t sh_amt = 0u;
            if (sh->operands[0].kind != PIR_OPER_VAL ||
                !sparc32_eval_const_u32(c, &sh->operands[1], &sh_amt)) continue;
            PirValueId ix = sparc32_canon_val(alias, sh->operands[0].u.val);
            for (uint32_t pj = 0u; pj < pblk->insts.len; ++pj) {
                PirInstId piid = pblk->insts.data[pj];
                if (c->inst_fused[piid]) continue;
                const PirInst *pi = &fn->insts.data[piid];
                if (pi->op != PIR_OP_PTR_ADD || pi->results[0] == PIR_INVALID_ID) continue;
                if (pi->operands[0].kind != PIR_OPER_VAL || pi->operands[1].kind != PIR_OPER_VAL) continue;
                if (sparc32_canon_val(alias, pi->operands[0].u.val) != base) continue;
                PirInstId poiid = c->val_def_inst[sparc32_canon_val(alias, pi->operands[1].u.val)];
                if (poiid == PIR_INVALID_ID || fn->insts.data[poiid].op != PIR_OP_SHL) continue;
                const PirInst *psh = &fn->insts.data[poiid];
                uint32_t psh_amt = 0u;
                if (psh->operands[0].kind == PIR_OPER_VAL &&
                    sparc32_canon_val(alias, psh->operands[0].u.val) == ix &&
                    sparc32_eval_const_u32(c, &psh->operands[1], &psh_amt) && psh_amt == sh_amt) {
                    alias[inst->results[0]] = sparc32_canon_val(alias, pi->results[0]);
                    c->inst_fused[iid] = 1u;
                    break;
                }
            }
        }
    }

    /* Pass 1c: Counted-IV non-wrapping zext/sext(trunc_W(iv + 1)) elimination. */
    for (uint32_t b = 0u; b < nb; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        if (blk->params.len == 0u || blk->insts.len == 0u) continue;
        const PirInst *term = &fn->insts.data[blk->insts.data[blk->insts.len - 1u]];
        if (term->op != PIR_OP_BR || term->operands[0].kind != PIR_OPER_VAL) continue;
        PirInstId ciid = c->val_def_inst[term->operands[0].u.val];
        if (ciid == PIR_INVALID_ID || c->val_def_blk[term->operands[0].u.val] != b) continue;
        const PirInst *cmp = &fn->insts.data[ciid];
        if (cmp->op != PIR_OP_CMP_GE_S && cmp->op != PIR_OP_CMP_GE_U &&
            cmp->op != PIR_OP_CMP_LT_S && cmp->op != PIR_OP_CMP_LT_U) continue;
        if (cmp->operands[0].kind != PIR_OPER_VAL) continue;
        PirValueId v_next = sparc32_canon_val(alias, cmp->operands[0].u.val);
        PirInstId niid = c->val_def_inst[v_next];
        if (niid == PIR_INVALID_ID || c->val_def_blk[v_next] != b) continue;
        const PirInst *ext_i = &fn->insts.data[niid];
        if (ext_i->op != PIR_OP_ZEXT && ext_i->op != PIR_OP_SEXT) continue;
        bool is_sext = (ext_i->op == PIR_OP_SEXT);
        uint8_t w = sparc_val_width(ext_i->operands[0].type, false);
        if ((w != 1u && w != 2u) || ext_i->operands[0].kind != PIR_OPER_VAL) continue;
        PirInstId tiid = c->val_def_inst[sparc32_canon_val(alias, ext_i->operands[0].u.val)];
        if (tiid == PIR_INVALID_ID || fn->insts.data[tiid].op != PIR_OP_TRUNC) continue;
        if (fn->insts.data[tiid].operands[0].kind != PIR_OPER_VAL) continue;
        PirValueId v_add = sparc32_canon_val(alias, fn->insts.data[tiid].operands[0].u.val);
        PirInstId aiid = c->val_def_inst[v_add];
        if (aiid == PIR_INVALID_ID || c->val_def_blk[v_add] != b) continue;
        const PirInst *add_i = &fn->insts.data[aiid];
        uint32_t step = 0u;
        if (add_i->op != PIR_OP_ADD || (add_i->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) ||
            add_i->operands[0].kind != PIR_OPER_VAL ||
            !sparc32_eval_const_u32(c, &add_i->operands[1], &step) || step != 1u) continue;
        PirValueId iv = add_i->operands[0].u.val;
        uint32_t param_idx = UINT32_MAX;
        for (uint32_t pi = 0u; pi < blk->params.len; ++pi) {
            if (blk->params.data[pi] == iv) { param_idx = pi; break; }
        }
        if (param_idx == UINT32_MAX) continue;
        const PirOperand *lim = &cmp->operands[1];
        if (!is_sext ? !sparc_op_has_zext(c, lim, w) : !sparc_op_has_sext(c, lim, w)) continue;

        uint32_t cont_blk = (cmp->op == PIR_OP_CMP_GE_S || cmp->op == PIR_OP_CMP_GE_U)
                            ? term->targets[1].target : term->targets[0].target;
        bool backedge_ok = false;
        if (cont_blk == b) {
            const PirBranchTarget *bt = (cmp->op == PIR_OP_CMP_GE_S || cmp->op == PIR_OP_CMP_GE_U)
                                        ? &term->targets[1] : &term->targets[0];
            if (param_idx < bt->arg_count && bt->args[param_idx].kind == PIR_OPER_VAL &&
                sparc32_canon_val(alias, bt->args[param_idx].u.val) == v_next) backedge_ok = true;
        } else if (cont_blk < nb && pred_cnt[cont_blk] == 1u &&
                   fn->blocks.data[cont_blk].insts.len == 1u) {
            const PirInst *ej = &fn->insts.data[fn->blocks.data[cont_blk].insts.data[0]];
            if (ej->op == PIR_OP_JMP && ej->targets[0].target == b &&
                param_idx < ej->targets[0].arg_count &&
                ej->targets[0].args[param_idx].kind == PIR_OPER_VAL &&
                sparc32_canon_val(alias, ej->targets[0].args[param_idx].u.val) == v_next) {
                backedge_ok = true;
            }
        }
        if (!backedge_ok) continue;

        int32_t min_c0 = is_sext ? ((w == 1u) ? INT8_MIN : INT16_MIN) : 0;
        int32_t max_c0 = is_sext ? ((w == 1u) ? (INT8_MAX - 1) : (INT16_MAX - 1))
                                 : ((w == 1u) ? 254 : 65534);
        bool all_entries_ok = true;
        uint32_t n_entries = 0u;
        for (uint32_t pb = 0u; pb < nb && all_entries_ok; ++pb) {
            const PirBlock *pblk = &fn->blocks.data[pb];
            if (pblk->insts.len == 0u) continue;
            const PirInst *pt = &fn->insts.data[pblk->insts.data[pblk->insts.len - 1u]];
            uint32_t nt = (pt->op == PIR_OP_BR) ? 2u
                        : (pt->op == PIR_OP_JMP || pt->op == PIR_OP_SWITCH) ? 1u : 0u;
            for (uint32_t t = 0u; t < nt; ++t) {
                if (pt->targets[t].target != b) continue;
                if (pb == cont_blk || (cont_blk == b && pb == b)) continue;
                if (param_idx >= pt->targets[t].arg_count) { all_entries_ok = false; break; }
                const PirOperand *aop = &pt->targets[t].args[param_idx];
                uint32_t c0_u = 0u;
                bool got_c0 = sparc32_eval_const_u32(c, aop, &c0_u);
                if (!got_c0 && aop->kind == PIR_OPER_VAL && pred_cnt[pb] == 1u && sole_pred[pb] < nb) {
                    uint32_t ppidx = UINT32_MAX;
                    for (uint32_t k = 0u; k < pblk->params.len; ++k) {
                        if (pblk->params.data[k] == aop->u.val) { ppidx = k; break; }
                    }
                    if (ppidx != UINT32_MAX) {
                        const PirBlock *gp = &fn->blocks.data[sole_pred[pb]];
                        const PirInst *gpt = &fn->insts.data[gp->insts.data[gp->insts.len - 1u]];
                        uint32_t gnt = (gpt->op == PIR_OP_BR) ? 2u : (gpt->op == PIR_OP_JMP) ? 1u : 0u;
                        for (uint32_t gt = 0u; gt < gnt; ++gt) {
                            if (gpt->targets[gt].target == pb && ppidx < gpt->targets[gt].arg_count) {
                                got_c0 = sparc32_eval_const_u32(c, &gpt->targets[gt].args[ppidx], &c0_u);
                            }
                        }
                    }
                }
                int32_t c0_s = (int32_t)c0_u;
                if (!got_c0 || c0_s < min_c0 || c0_s > max_c0) { all_entries_ok = false; break; }
                n_entries++;
            }
            for (uint32_t k = 0u; k < pt->switch_case_count; ++k) {
                if (pt->switch_cases[k].target.target == b) all_entries_ok = false;
            }
        }
        if (all_entries_ok && n_entries > 0u) {
            alias[v_next] = v_add;
            c->inst_fused[niid] = 1u;
        }
    }
    free(pred_cnt);
    free(sole_pred);

    for (uint32_t v = 0u; v < nv; ++v) {
        PirValueId r = sparc32_canon_val(alias, v);
        if (r != v) c->val_vreg[v] = c->val_vreg[r];
    }

    sparc32_recompute_uses(c, alias);
    for (uint32_t pass = 0u; pass < 3u; ++pass) {
        bool any = false;
        for (uint32_t iid = 0u; iid < ni; ++iid) {
            if (c->inst_fused[iid]) continue;
            const PirInst *inst = &fn->insts.data[iid];
            if (inst->results[0] == PIR_INVALID_ID || inst->results[0] >= nv) continue;
            if (c->val_uses[sparc32_canon_val(alias, inst->results[0])] > 0u) continue;
            if (pir_isel_is_pure_dce_op(inst)) { c->inst_fused[iid] = 1u; any = true; }
        }
        if (!any) break;
        sparc32_recompute_uses(c, alias);
    }

    /* Pass 1d: Demanded-bits backward fixed-point. */
    pir_isel_compute_demanded_bits32(fn, alias, c->inst_fused, c->val_demanded);
    for (uint32_t iid = 0u; iid < ni; ++iid) {
        if (c->inst_fused[iid]) continue;
        const PirInst *inst = &fn->insts.data[iid];
        if ((inst->op == PIR_OP_SEXT || inst->op == PIR_OP_ZEXT || inst->op == PIR_OP_TRUNC) &&
            inst->operand_count == 1u && inst->operands[0].kind == PIR_OPER_VAL &&
            inst->results[0] != PIR_INVALID_ID && inst->results[0] < nv) {
            uint8_t sw = (inst->op == PIR_OP_TRUNC) ? sparc_val_width(inst->ty, false)
                                                    : sparc_val_width(inst->operands[0].type, false);
            if (sw == 1u || sw == 2u) {
                uint32_t wm = (sw == 1u) ? 0xFFu : 0xFFFFu;
                if ((c->val_demanded[inst->results[0]] & ~wm) == 0u) c->ext_elided[iid] = 1u;
            }
        }
    }

    /* Pass 2a: sext(aligned load i8/i16) -> ldsb/ldsh. */
    uint8_t *load_has_sext = (uint8_t *)calloc((size_t)ni + 1u, sizeof(uint8_t));
    uint8_t *load_bad_use  = (uint8_t *)calloc((size_t)ni + 1u, sizeof(uint8_t));
    if (!load_has_sext || !load_bad_use) abort();
    for (uint32_t b = 0u; b < nb; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            if (c->inst_fused[iid]) continue;
            const PirInst *inst = &fn->insts.data[iid];
            for (uint32_t k = 0u; k < inst->operand_count; ++k) {
                if (inst->operands[k].kind != PIR_OPER_VAL || inst->operands[k].u.val >= nv) continue;
                PirInstId liid = c->val_def_inst[sparc32_canon_val(alias, inst->operands[k].u.val)];
                if (liid == PIR_INVALID_ID) continue;
                const PirInst *ld = &fn->insts.data[liid];
                if (ld->op != PIR_OP_LOAD || pir_isel_is_fp_type(ld->ty)) continue;
                uint8_t lw = sparc_val_width(ld->ty, false);
                if (lw >= 4u || sparc_mem_is_unaligned(false, lw, ld->align, false)) continue;
                if (inst->op == PIR_OP_SEXT && k == 0u) load_has_sext[liid] = 1u;
                else if (inst->op == PIR_OP_STORE && k == 0u && sparc_val_width(inst->operands[0].type, false) <= lw) {}
                else if (inst->op == PIR_OP_TRUNC && k == 0u && sparc_val_width(inst->ty, false) <= lw) {}
                else load_bad_use[liid] = 1u;
            }
            uint32_t nt = (inst->op == PIR_OP_BR) ? 2u
                        : (inst->op == PIR_OP_JMP || inst->op == PIR_OP_SWITCH) ? 1u : 0u;
            for (uint32_t t = 0u; t < nt; ++t) {
                for (uint32_t a = 0u; a < inst->targets[t].arg_count; ++a) {
                    if (inst->targets[t].args[a].kind == PIR_OPER_VAL && inst->targets[t].args[a].u.val < nv) {
                        PirInstId liid = c->val_def_inst[sparc32_canon_val(alias, inst->targets[t].args[a].u.val)];
                        if (liid != PIR_INVALID_ID) load_bad_use[liid] = 1u;
                    }
                }
            }
            for (uint32_t sc = 0u; sc < inst->switch_case_count; ++sc) {
                const PirBranchTarget *bt = &inst->switch_cases[sc].target;
                for (uint32_t a = 0u; a < bt->arg_count; ++a) {
                    if (bt->args[a].kind == PIR_OPER_VAL && bt->args[a].u.val < nv) {
                        PirInstId liid = c->val_def_inst[sparc32_canon_val(alias, bt->args[a].u.val)];
                        if (liid != PIR_INVALID_ID) load_bad_use[liid] = 1u;
                    }
                }
            }
        }
    }
    for (uint32_t iid = 0u; iid < ni; ++iid) {
        if (load_has_sext[iid] && !load_bad_use[iid]) c->load_signed_ext[iid] = 1u;
    }
    for (uint32_t iid = 0u; iid < ni; ++iid) {
        if (c->inst_fused[iid]) continue;
        const PirInst *inst = &fn->insts.data[iid];
        if (inst->op == PIR_OP_SEXT && inst->operand_count == 1u &&
            inst->operands[0].kind == PIR_OPER_VAL && inst->operands[0].u.val < nv &&
            inst->results[0] != PIR_INVALID_ID && inst->results[0] < nv &&
            alias[inst->results[0]] == inst->results[0]) {
            PirValueId lv = sparc32_canon_val(alias, inst->operands[0].u.val);
            PirInstId liid = c->val_def_inst[lv];
            if (liid != PIR_INVALID_ID && c->load_signed_ext[liid]) {
                c->val_vreg[inst->results[0]] = c->val_vreg[lv];
                c->inst_fused[iid] = 1u;
            }
        }
    }
    free(load_has_sext);
    free(load_bad_use);

    for (uint32_t v = 0u; v < nv; ++v) {
        PirValueId cv = sparc32_canon_val(alias, v);
        PirOperand tmp = {0};
        tmp.kind = PIR_OPER_VAL;
        tmp.u.val = cv;
        if (sparc_op_has_zext(c, &tmp, 2u) ||
            (c->ia.props && cv < c->ia.nv && (c->ia.props[cv] & PIR_VPROP_U16_BOUNDED) != 0u)) {
            c->val_u16_bounded[v] = 1u;
        }
    }
}

static void sparc_analyze_fusion(SparcISelCtx *c) {
    const PirFunction *fn = c->fn;
    bool is_64 = c->is_64;
    uint32_t nv = fn->values.len, ni = fn->insts.len, nb = fn->blocks.len;

    c->val_def_inst   = (PirInstId *)malloc(((size_t)nv + 1u) * sizeof(PirInstId));
    c->val_def_blk    = (uint32_t *)malloc(((size_t)nv + 1u) * sizeof(uint32_t));
    c->val_uses       = (uint32_t *)calloc((size_t)nv + 1u, sizeof(uint32_t));
    c->inst_fused     = (uint8_t *)calloc((size_t)ni + 1u, sizeof(uint8_t));
    c->is_fusion_root = (uint8_t *)calloc((size_t)ni + 1u, sizeof(uint8_t));
    c->div_for_rem    = (PirInstId *)malloc(((size_t)ni + 1u) * sizeof(PirInstId));
    uint32_t *ptr_folded  = (uint32_t *)calloc((size_t)ni + 1u, sizeof(uint32_t));
    uint8_t  *val_is_base = (uint8_t *)calloc((size_t)nv + 1u, sizeof(uint8_t));
    if (!c->val_def_inst || !c->val_def_blk || !c->val_uses ||
        !c->inst_fused || !c->is_fusion_root || !c->div_for_rem || !ptr_folded || !val_is_base) {
        abort();
    }

    PirValueId *alias = NULL;
    if (!is_64) {
        c->load_signed_ext = (uint8_t *)calloc((size_t)ni + 1u, sizeof(uint8_t));
        c->val_demanded    = (uint32_t *)calloc((size_t)nv + 1u, sizeof(uint32_t));
        c->ext_elided      = (uint8_t *)calloc((size_t)ni + 1u, sizeof(uint8_t));
        c->val_u16_bounded = (uint8_t *)calloc((size_t)nv + 1u, sizeof(uint8_t));
        alias              = (PirValueId *)malloc(((size_t)nv + 1u) * sizeof(PirValueId));
        if (!c->load_signed_ext || !c->val_demanded || !c->ext_elided ||
            !c->val_u16_bounded || !alias) abort();
        for (uint32_t v = 0u; v <= nv; ++v) {
            alias[v] = (c->ia.val_alias && v < c->ia.nv) ? c->ia.val_alias[v] : v;
        }
        if (c->ia.load_signed_ext) {
            for (uint32_t i = 0u; i < ni && i < c->ia.ni; ++i) {
                if (c->ia.load_signed_ext[i]) c->load_signed_ext[i] = 1u;
            }
        }
    }

    if (c->ia.inst_fused && ni > 0u) {
        for (uint32_t i = 0u; i < ni && i < c->ia.ni; ++i) {
            if (c->ia.inst_fused[i]) c->inst_fused[i] = 1u;
        }
    }
    for (uint32_t v = 0u; v <= nv; ++v) {
        c->val_def_inst[v] = PIR_INVALID_ID;
        c->val_def_blk[v]  = UINT32_MAX;
    }
    for (uint32_t i = 0u; i <= ni; ++i) c->div_for_rem[i] = PIR_INVALID_ID;

    for (uint32_t b = 0u; b < nb; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            if (is_64 && c->inst_fused[iid]) continue;
            const PirInst *inst = &fn->insts.data[iid];
            uint32_t rc = pir_inst_result_count(inst);
            for (uint32_t r = 0u; r < rc; ++r) {
                PirValueId rv = pir_inst_result(inst, r);
                if (rv != PIR_INVALID_ID && rv < nv) {
                    c->val_def_inst[rv] = iid;
                    c->val_def_blk[rv]  = b;
                }
            }
            if (!is_64) continue;
            for (uint32_t k = 0u; k < inst->operand_count; ++k) {
                if (inst->operands[k].kind == PIR_OPER_VAL && inst->operands[k].u.val < nv) {
                    c->val_uses[sparc_ia_canon(c, inst->operands[k].u.val)]++;
                }
            }
            uint32_t nt = (inst->op == PIR_OP_BR) ? 2u
                        : (inst->op == PIR_OP_JMP || inst->op == PIR_OP_SWITCH) ? 1u : 0u;
            for (uint32_t t = 0u; t < nt; ++t) {
                for (uint32_t a = 0u; a < inst->targets[t].arg_count; ++a) {
                    if (inst->targets[t].args[a].kind == PIR_OPER_VAL &&
                        inst->targets[t].args[a].u.val < nv) {
                        c->val_uses[sparc_ia_canon(c, inst->targets[t].args[a].u.val)]++;
                    }
                }
            }
            for (uint32_t k = 0u; k < inst->switch_case_count; ++k) {
                const PirBranchTarget *bt = &inst->switch_cases[k].target;
                for (uint32_t a = 0u; a < bt->arg_count; ++a) {
                    if (bt->args[a].kind == PIR_OPER_VAL && bt->args[a].u.val < nv) {
                        c->val_uses[sparc_ia_canon(c, bt->args[a].u.val)]++;
                    }
                }
            }
        }
    }

    if (!is_64) sparc32_pre_analyze(c, alias);

    /* Pass 2b: mem address folding, cmp/fcmp+br, bittest/cmp+select, same-block div+rem CSE */
    const PirValueId *chain_alias = is_64 ? c->ia.val_alias : alias;
    for (uint32_t b = 0u; b < nb; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            if (c->inst_fused[iid]) continue;
            const PirInst *inst = &fn->insts.data[iid];

            if (inst->op == PIR_OP_LOAD || inst->op == PIR_OP_STORE) {
                PirType mty = (inst->op == PIR_OP_LOAD) ? inst->ty : inst->operands[0].type;
                bool is_fp  = pir_isel_is_fp_type(mty);
                uint8_t mw  = sparc_val_width(mty, is_64);
                if (!sparc_mem_is_unaligned(is_fp, mw, inst->align, is_64)) {
                    const PirOperand *pop = (inst->op == PIR_OP_LOAD) ? &inst->operands[0] : &inst->operands[1];
                    if (pop->kind == PIR_OPER_VAL) {
                        PirValueId pv = is_64 ? sparc_ia_canon(c, pop->u.val)
                                              : sparc32_canon_val(alias, pop->u.val);
                        PirInstId piid = c->val_def_inst[pv];
                        if (piid != PIR_INVALID_ID) {
                            const PirInst *pi = &fn->insts.data[piid];
                            if (pi->op == PIR_OP_ALLOCA_PTR && c->alloca_slot &&
                                c->alloca_slot[pv] != UINT32_MAX) {
                                ptr_folded[piid]++;
                            } else if (pi->op == PIR_OP_PTR_ADD && pi->operands[0].kind == PIR_OPER_VAL &&
                                       pi->operands[1].kind == PIR_OPER_IMM_INT) {
                                int64_t hi = (!is_64 && is_fp && mw == 8u) ? 4091 : 4095;
                                PirIselConstPtrChain chain;
                                pir_isel_trace_const_ptr_chain(fn, chain_alias, c->val_def_inst, pv,
                                                               -4096, hi, NULL, NULL, NULL, &chain);
                                if (chain.steps > 0u) {
                                    ptr_folded[piid]++;
                                    PirInstId biid = c->val_def_inst[chain.base_val];
                                    bool is_al = (biid != PIR_INVALID_ID &&
                                                  fn->insts.data[biid].op == PIR_OP_ALLOCA_PTR &&
                                                  c->alloca_slot && c->alloca_slot[chain.base_val] != UINT32_MAX);
                                    if (!is_al && chain.base_val < nv) val_is_base[chain.base_val] = 1u;
                                }
                            } else if (pi->op == PIR_OP_PTR_ADD && pi->operands[0].kind == PIR_OPER_VAL &&
                                       pi->operands[1].kind == PIR_OPER_VAL) {
                                ptr_folded[piid]++;
                            }
                        }
                    }
                }
            }

            if (inst->op == PIR_OP_BR && inst->operands[0].kind == PIR_OPER_VAL) {
                PirValueId cv = is_64 ? sparc_ia_canon(c, inst->operands[0].u.val) : inst->operands[0].u.val;
                PirInstId ciid = c->val_def_inst[cv];
                if (ciid != PIR_INVALID_ID && c->val_def_blk[cv] == b &&
                    c->val_uses[cv] == 1u && !c->inst_fused[ciid] && !c->is_fusion_root[ciid]) {
                    const PirInst *cmp = &fn->insts.data[ciid];
                    if ((cmp->op >= PIR_OP_CMP_EQ && cmp->op <= PIR_OP_CMP_GE_U) ||
                        (cmp->op >= PIR_OP_FCMP_OEQ && cmp->op <= PIR_OP_FCMP_UGE)) {
                        c->inst_fused[ciid]    = 1u;
                        c->is_fusion_root[iid] = 1u;
                    }
                }
            }

            if (inst->op == PIR_OP_SELECT && inst->operands[0].kind == PIR_OPER_VAL) {
                bool did_bt = false;
                if (!is_64) {
                    PirInstId b_ciid = PIR_INVALID_ID, b_aiid = PIR_INVALID_ID, xiid = PIR_INVALID_ID;
                    uint32_t fv_imm = 0u;
                    bool is_bt_zero = sparc32_eval_const_u32(c, &inst->operands[2], &fv_imm) && fv_imm == 0u;
                    bool is_bt_xor  = sparc32_match_xor_select(c, b, inst, &xiid, NULL);
                    if ((is_bt_zero || is_bt_xor) &&
                        sparc32_match_bittest_select(c, b, inst, &b_ciid, &b_aiid, NULL, NULL) &&
                        c->val_uses[inst->operands[0].u.val] == 1u && !c->inst_fused[b_ciid]) {
                        c->inst_fused[b_ciid] = 1u;
                        PirValueId av = fn->insts.data[b_ciid].operands[0].u.val;
                        if (c->val_uses[av] == 1u && !c->inst_fused[b_aiid]) c->inst_fused[b_aiid] = 1u;
                        if (is_bt_xor && c->val_uses[inst->operands[1].u.val] == 1u && !c->inst_fused[xiid]) {
                            c->inst_fused[xiid] = 1u;
                        }
                        did_bt = true;
                    }
                }
                if (!did_bt) {
                    PirValueId cv = is_64 ? sparc_ia_canon(c, inst->operands[0].u.val) : inst->operands[0].u.val;
                    PirInstId ciid = c->val_def_inst[cv];
                    if (ciid != PIR_INVALID_ID && c->val_def_blk[cv] == b &&
                        c->val_uses[cv] == 1u && !c->inst_fused[ciid] && !c->is_fusion_root[ciid]) {
                        const PirInst *cmp = &fn->insts.data[ciid];
                        if (sparc_can_fuse_cmp_select(c, inst, cmp)) {
                            c->inst_fused[ciid]    = 1u;
                            c->is_fusion_root[iid] = 1u;
                        }
                    }
                }
            }

            if (inst->op == PIR_OP_REM_S || inst->op == PIR_OP_REM_U) {
                PirOpcode want_div = (inst->op == PIR_OP_REM_S) ? PIR_OP_DIV_S : PIR_OP_DIV_U;
                uint32_t win   = is_64 ? 32u : 16u;
                uint32_t start = (j > win) ? (j - win) : 0u;
                for (uint32_t k = j; k > start; --k) {
                    PirInstId diid = blk->insts.data[k - 1u];
                    const PirInst *di = &fn->insts.data[diid];
                    if (di->op == want_div && di->results[0] != PIR_INVALID_ID &&
                        di->ty.kind == inst->ty.kind && di->ty.u.scalar == inst->ty.u.scalar &&
                        sparc_same_int_op(c, &di->operands[0], &inst->operands[0]) &&
                        sparc_same_int_op(c, &di->operands[1], &inst->operands[1]) &&
                        pir_isel_div_rem_flags_compat(inst->op == PIR_OP_REM_S, di->flags, inst->flags)) {
                        c->div_for_rem[iid] = diid;
                        break;
                    }
                }
            }
        }
    }

    /* Pass 2c: suppress PTR_ADD chain & ALLOCA_PTR whose every use folded into LOAD/STORE. */
    for (uint32_t pass = 0u; pass < 8u; ++pass) {
        bool prog = false;
        for (uint32_t iid = 0u; iid < ni; ++iid) {
            if (c->inst_fused[iid]) continue;
            const PirInst *inst = &fn->insts.data[iid];
            if (inst->op == PIR_OP_PTR_ADD && inst->results[0] != PIR_INVALID_ID) {
                PirValueId rv = is_64 ? sparc_ia_canon(c, inst->results[0])
                                      : sparc32_canon_val(alias, inst->results[0]);
                if (!val_is_base[rv] && c->val_uses[inst->results[0]] > 0u &&
                    ptr_folded[iid] == c->val_uses[inst->results[0]]) {
                    c->inst_fused[iid] = 1u;
                    prog = true;
                    if (inst->operands[0].kind == PIR_OPER_VAL &&
                        inst->operands[1].kind == PIR_OPER_IMM_INT) {
                        PirValueId bv = is_64 ? sparc_ia_canon(c, inst->operands[0].u.val)
                                              : sparc32_canon_val(alias, inst->operands[0].u.val);
                        PirInstId biid = c->val_def_inst[bv];
                        if (biid != PIR_INVALID_ID &&
                            ((fn->insts.data[biid].op == PIR_OP_ALLOCA_PTR &&
                              c->alloca_slot && c->alloca_slot[bv] != UINT32_MAX) ||
                             fn->insts.data[biid].op == PIR_OP_PTR_ADD)) {
                            ptr_folded[biid]++;
                        }
                    }
                }
            }
        }
        if (!prog) break;
    }
    for (uint32_t iid = 0u; iid < ni; ++iid) {
        if (c->inst_fused[iid]) continue;
        const PirInst *inst = &fn->insts.data[iid];
        if (inst->op == PIR_OP_ALLOCA_PTR && inst->results[0] != PIR_INVALID_ID &&
            c->val_uses[inst->results[0]] > 0u &&
            ptr_folded[iid] == c->val_uses[inst->results[0]]) {
            c->inst_fused[iid] = 1u;
        }
    }

    if (!is_64) {
        sparc32_recompute_uses(c, alias);
        for (uint32_t iid = 0u; iid < ni; ++iid) {
            if (c->inst_fused[iid]) continue;
            const PirInst *inst = &fn->insts.data[iid];
            if (inst->op == PIR_OP_CONST && inst->results[0] != PIR_INVALID_ID &&
                c->val_uses[inst->results[0]] == 0u) {
                c->inst_fused[iid] = 1u;
            }
        }
    }

    free(ptr_folded);
    free(val_is_base);
    free(alias);
}

static void sparc_free_fusion(SparcISelCtx *c) {
    pir_isel_int_analysis_free(&c->ia);
    free(c->val_def_inst);
    free(c->val_def_blk);
    free(c->val_uses);
    free(c->inst_fused);
    free(c->is_fusion_root);
    free(c->load_signed_ext);
    free(c->val_demanded);
    free(c->ext_elided);
    free(c->val_u16_bounded);
    free(c->div_for_rem);
    c->val_def_inst    = NULL;
    c->val_def_blk     = NULL;
    c->val_uses        = NULL;
    c->inst_fused      = NULL;
    c->is_fusion_root  = NULL;
    c->load_signed_ext = NULL;
    c->val_demanded    = NULL;
    c->ext_elided      = NULL;
    c->val_u16_bounded = NULL;
    c->div_for_rem     = NULL;
}

/* ---- Trap & CFG Helpers ---- */

static void emit_trap_branch(SparcISelCtx *c, MInst br_ins, uint32_t loc) {
    uint32_t trap_mb = mfunc_new_block(c->mf, c->is_64 ? "trap" : NULL);
    uint32_t cont_mb = mfunc_new_block(c->mf, c->is_64 ? "trap_ok" : NULL);
    br_ins.ops[br_ins.op_count - 1u] = mop_block(trap_mb);
    emit(c, br_ins);
    emit(c, minst_make_1(MI_T2_B, c->ptr_w, loc, mop_block(cont_mb)));
    mfunc_add_edge(c->mf, c->cur_mblk, trap_mb);
    mfunc_add_edge(c->mf, c->cur_mblk, cont_mb);
    c->cur_mblk = trap_mb;
    emit(c, minst_make(MI_T2_TRAP, c->ptr_w, loc));
    c->cur_mblk = cont_mb;
}

static void emit_trap_if_z(SparcISelCtx *c, MVReg cond, uint32_t loc) {
    emit_trap_branch(c, minst_make_2(MI_T2_BR_Z, c->ptr_w, loc, mop_vreg_use(cond), mop_block(0u)), loc);
}

static void emit_trap_if_nz(SparcISelCtx *c, MVReg cond, uint32_t loc) {
    emit_trap_branch(c, minst_make_2(MI_T2_BR_NZ, c->ptr_w, loc, mop_vreg_use(cond), mop_block(0u)), loc);
}

static void emit_trap_if_cmp(SparcISelCtx *c, MCond cc, MVReg lhs, MVReg rhs, uint32_t loc) {
    emit_trap_branch(c, minst_make_4(MI_T2_BC, c->ptr_w, loc,
        mop_vreg_use(lhs), mop_vreg_use(rhs), mop_cond(cc), mop_block(0u)), loc);
}

static void emit_trap_if_cmpi(SparcISelCtx *c, MCond cc, MVReg lhs, int64_t imm, uint32_t loc) {
    emit_trap_branch(c, minst_make_4(MI_T2_BCI, c->ptr_w, loc,
        mop_vreg_use(lhs), mop_imm(imm), mop_cond(cc), mop_block(0u)), loc);
}

static void emit_div_ovf_trap64(SparcISelCtx *c, MVReg a, MVReg b, uint8_t w, uint32_t loc) {
    uint64_t min_u = (w == 1u) ? (uint64_t)(int64_t)INT8_MIN
                   : (w == 2u) ? (uint64_t)(int64_t)INT16_MIN
                   : (w == 4u) ? (uint64_t)(int64_t)INT32_MIN
                               : (uint64_t)INT64_MIN;
    MVReg cmin = new_gp(c), cm1 = new_gp(c);
    MVReg d1 = new_gp(c), d2 = new_gp(c), both = new_gp(c);
    emit_li(c, cmin, min_u, loc);
    emit_li(c, cm1, UINT64_MAX, loc);
    emit(c, minst_make_3(MI_T2_XOR, 8u, loc, mop_vreg_def(d1), mop_vreg_use(a), mop_vreg_use(cmin)));
    emit(c, minst_make_3(MI_T2_XOR, 8u, loc, mop_vreg_def(d2), mop_vreg_use(b), mop_vreg_use(cm1)));
    emit(c, minst_make_3(MI_T2_OR, 8u, loc, mop_vreg_def(both), mop_vreg_use(d1), mop_vreg_use(d2)));
    emit_trap_if_cmpi(c, MCOND_EQ, both, 0, loc);
}

static void emit_arith_trap64(SparcISelCtx *c, PirOpcode op, MVReg dst,
                              const PirOperand *op0, const PirOperand *op1,
                              uint8_t w, bool is_signed, uint32_t loc) {
    MVReg a = mat_ext(c, op0, w, is_signed, loc);
    MVReg b = mat_ext(c, op1, w, is_signed, loc);
    MOpcode mop = (op == PIR_OP_ADD) ? MI_T2_ADD : (op == PIR_OP_SUB) ? MI_T2_SUB : MI_T2_MUL;
    emit(c, minst_make_3(mop, 8u, loc, mop_vreg_def(dst), mop_vreg_use(a), mop_vreg_use(b)));

    if (w < 8u) {
        MVReg chk = new_gp(c);
        emit_ext(c, chk, dst, w, is_signed, loc);
        emit_trap_if_cmp(c, MCOND_NE, dst, chk, loc);
        return;
    }
    if (op == PIR_OP_MUL) {
        uint32_t b_nz = mfunc_new_block(c->mf, "mul_nz");
        uint32_t b_ok = mfunc_new_block(c->mf, "mul_ok");
        emit(c, minst_make_2(MI_T2_BR_Z, 8u, loc, mop_vreg_use(a), mop_block(b_ok)));
        emit(c, minst_make_1(MI_T2_B, 8u, loc, mop_block(b_nz)));
        mfunc_add_edge(c->mf, c->cur_mblk, b_ok);
        mfunc_add_edge(c->mf, c->cur_mblk, b_nz);
        c->cur_mblk = b_nz;
        if (is_signed) emit_div_ovf_trap64(c, b, a, 8u, loc);
        MVReg q = new_gp(c);
        MInst dv = minst_make_3(MI_T2_DIV, 8u, loc, mop_vreg_def(q), mop_vreg_use(dst), mop_vreg_use(a));
        dv.is_signed = is_signed;
        emit(c, dv);
        emit_trap_if_cmp(c, MCOND_NE, q, b, loc);
        emit(c, minst_make_1(MI_T2_B, 8u, loc, mop_block(b_ok)));
        mfunc_add_edge(c->mf, c->cur_mblk, b_ok);
        c->cur_mblk = b_ok;
        return;
    }
    if (!is_signed) {
        if (op == PIR_OP_ADD) emit_trap_if_cmp(c, MCOND_CC, dst, a, loc);
        else                  emit_trap_if_cmp(c, MCOND_CC, a, b, loc);
        return;
    }
    bool is_add = (op == PIR_OP_ADD);
    MVReg x1 = new_gp(c), x2 = new_gp(c), x3 = new_gp(c);
    emit(c, minst_make_3(MI_T2_XOR, 8u, loc, mop_vreg_def(x1),
        mop_vreg_use(is_add ? dst : a), mop_vreg_use(is_add ? a : b)));
    emit(c, minst_make_3(MI_T2_XOR, 8u, loc, mop_vreg_def(x2),
        mop_vreg_use(is_add ? dst : a), mop_vreg_use(is_add ? b : dst)));
    emit(c, minst_make_3(MI_T2_AND, 8u, loc, mop_vreg_def(x3), mop_vreg_use(x1), mop_vreg_use(x2)));
    emit_trap_if_cmpi(c, MCOND_LT, x3, 0, loc);
}

static MVReg mat_op_cb(void *ctx, const PirOperand *op, uint32_t loc) {
    return mat_op((SparcISelCtx *)ctx, op, loc);
}

static void emit_branch_pcopy(SparcISelCtx *c, const PirBranchTarget *bt, uint32_t loc) {
    pir_isel_emit_branch_pcopy(c->mf, c->fn, c->cur_mblk, c->val_vreg, bt, loc, mat_op_cb, c);
}

static uint32_t resolve_edge_target(SparcISelCtx *c, const PirBranchTarget *bt, uint32_t loc) {
    return pir_isel_resolve_edge_target(c->mf, c->fn, c->blk_map, &c->cur_mblk,
                                        c->val_vreg, bt, MI_T2_B, loc, mat_op_cb, c);
}

/* =========================================================================
 * Call & Parameter Lowering: SPARCv8 32-bit vs SPARCv9 64-bit
 * ========================================================================= */

static void isel_call_32(SparcISelCtx *c, const PirInst *inst, uint32_t loc) {
    c->mf->has_calls = true;
    PirCallSigInfo csig;
    pir_isel_collect_call_sig(c->mod, inst, &csig);
    bool is_sret      = (csig.cabi_ret.kind == PIR_CABI_RET_SRET_X8);
    uint32_t first_arg = is_sret ? 2u : 1u;
    MVReg ret_buf     = (is_sret && inst->operand_count >= 2u) ? mat_op(c, &inst->operands[1], loc) : MVREG_NONE;
    MVReg ind_target  = csig.is_ind ? mat_op(c, &inst->operands[0], loc) : MVREG_NONE;
    uint32_t nargs    = (inst->operand_count > first_arg) ? (inst->operand_count - first_arg) : 0u;

    MVReg *words = (MVReg *)calloc((size_t)nargs * 2u + 2u, sizeof(MVReg));
    if (!words) abort();
    uint32_t nwords = 0u;

    for (uint32_t i = 0u; i < nargs; ++i) {
        const PirOperand *aop = &inst->operands[first_arg + i];
        MVReg v    = mat_op(c, aop, loc);
        bool is_fp = pir_isel_is_fp_type(aop->type);
        uint8_t w  = sparc_val_width(aop->type, false);
        uint32_t pi = is_sret ? (i + 1u) : i;
        if (is_fp && w == 4u) {
            MVReg gw = new_gp(c);
            emit(c, minst_make_2(MI_T2_VMOV_S2G, 4u, loc, mop_vreg_def(gw), mop_vreg_use(v)));
            words[nwords++] = gw;
        } else if (is_fp && w == 8u) {
            MVReg hi = new_gp(c), lo = new_gp(c);
            emit(c, minst_make_3(MI_T2_VMOV_D2G, 8u, loc,
                mop_vreg_def(hi), mop_vreg_def(lo), mop_vreg_use(v)));
            words[nwords++] = hi;
            words[nwords++] = lo;
        } else {
            if (w < 4u) {
                bool sext = (csig.params && pi < csig.param_count &&
                             (csig.params[pi].attrs & PIR_PATTR_SIGNEXT) != 0u);
                MVReg wv = new_gp(c);
                emit_ext(c, wv, v, w, sext, loc);
                v = wv;
            }
            words[nwords++] = v;
        }
    }

    uint64_t stack_words = (nwords > 6u) ? (uint64_t)(nwords - 6u) : 0u;
    uint64_t out_bytes   = (stack_words * 4u + 7u) & ~UINT64_C(7);
    if (out_bytes > c->mf->max_out_args_bytes) c->mf->max_out_args_bytes = out_bytes;

    if (is_sret && ret_buf != MVREG_NONE) {
        emit(c, minst_make_2(MI_STORE_OUTARG, 4u, loc, mop_vreg_use(ret_buf), mop_imm(-28)));
    }
    for (uint32_t k = 6u; k < nwords; ++k) {
        emit(c, minst_make_2(MI_STORE_OUTARG, 4u, loc,
            mop_vreg_use(words[k]), mop_imm((int64_t)((k - 6u) * 4u))));
    }
    uint32_t reg_words = nwords < 6u ? nwords : 6u;
    for (uint32_t k = 0u; k < reg_words; ++k) {
        emit_copy_v2p(c, SPARC_O(k), words[k], 4u, loc);
    }

    uint32_t sret_unimp = is_sret ? (1u + (uint32_t)(csig.cabi_ret.agg_size & 0xFFFu)) : 0u;
    MInst cl = csig.is_ind
        ? minst_make_1(MI_T2_CALL_IND, 4u, loc, mop_vreg_use(ind_target))
        : minst_make_1(MI_T2_CALL, 4u, loc, mop_sym(inst->operands[0].u.sym.name, 0, true, false, false));
    cl.is_call = true;
    cl.aux_id  = sret_unimp;
    emit(c, cl);

    uint32_t rc = pir_inst_result_count(inst);
    if (rc >= 2u) {
        if (rc > 2u) rc = 2u;
        for (uint32_t k = 0u; k < rc; ++k) {
            PirValueId rvid = pir_inst_result(inst, k);
            if (rvid == PIR_INVALID_ID) continue;
            MVReg dst = c->val_vreg[rvid];
            if (c->mf->vregs.data[dst].hint_preg == MREG_NONE) c->mf->vregs.data[dst].hint_preg = SPARC_O(k);
            emit_copy_p2v(c, dst, SPARC_O(k), 4u, loc);
        }
    } else if (inst->results[0] != PIR_INVALID_ID) {
        MVReg dst = c->val_vreg[inst->results[0]];
        if (pir_isel_is_fp_type(csig.ret_type)) {
            if (c->mf->vregs.data[dst].hint_preg == MREG_NONE) c->mf->vregs.data[dst].hint_preg = SPARC_F(0u);
            emit_copy_p2v(c, dst, SPARC_F(0u), sparc_val_width(csig.ret_type, false), loc);
        } else {
            if (c->mf->vregs.data[dst].hint_preg == MREG_NONE) c->mf->vregs.data[dst].hint_preg = SPARC_O0;
            emit_copy_p2v(c, dst, SPARC_O0, 4u, loc);
        }
    }
    free(words);
}

static uint32_t sp64_group_layout(uint32_t start_slot, uint32_t gw, const uint8_t *kw,
                                  uint32_t *out_slot, uint32_t *out_sub) {
    uint32_t cur_slot = start_slot, cur_sub = 0u;
    for (uint32_t k = 0u; k < gw; ++k) {
        out_slot[k] = cur_slot;
        out_sub[k]  = cur_sub;
        if (kw[k] == 8u) { cur_slot++; cur_sub = 0u; }
        else if (cur_sub == 0u && k + 1u < gw && kw[k + 1u] == 4u) { cur_sub = 4u; }
        else { cur_slot++; cur_sub = 0u; }
    }
    return cur_slot;
}

static void isel_call_64(SparcISelCtx *c, const PirInst *inst, uint32_t loc) {
    c->mf->has_calls = true;
    PirCallSigInfo csig;
    pir_isel_collect_call_sig(c->mod, inst, &csig);
    bool is_ind = csig.is_ind, is_variadic = csig.is_variadic;
    const PirParamDecl *callee_params = csig.params;
    uint32_t callee_param_count = csig.param_count;
    PirType ret_ty = csig.ret_type;

    MVReg ind_target = is_ind ? mat_op(c, &inst->operands[0], loc) : MVREG_NONE;
    uint32_t nargs   = (inst->operand_count > 1u) ? (inst->operand_count - 1u) : 0u;

    MVReg *arg_vregs = nargs ? (MVReg *)malloc((size_t)nargs * sizeof(MVReg)) : NULL;
    if (nargs && !arg_vregs) abort();

    /* Pass 0: materialize & pre-convert all args before writing physical %o/%f regs. */
    uint32_t p0_slot = 0u;
    for (uint32_t i = 0u; i < nargs; ++i) {
        const PirOperand *op = &inst->operands[1u + i];
        const PirParamDecl *pd = (callee_params && i < callee_param_count) ? &callee_params[i] : NULL;
        bool is_va_anon = is_variadic && (i >= callee_param_count);
        bool fp = pir_isel_is_fp_type(op->type);
        uint8_t aw = sparc_val_width(op->type, true);

        uint32_t sa = (op->call_stack_align >= 16u) ? op->call_stack_align
                    : (!is_va_anon && pd && pd->abi_stack_align >= 16u) ? pd->abi_stack_align : 0u;
        if (sa >= 16u && (p0_slot & 1u) != 0u) p0_slot++;

        uint32_t gw = (op->call_group_words >= 2u) ? op->call_group_words
                    : (!is_va_anon && pd && pd->abi_group_words >= 2u) ? pd->abi_group_words : 0u;
        if (gw >= 2u && gw <= 4u && i + gw <= nargs) {
            uint8_t kw[4];
            uint32_t gslots[4], gsubs[4];
            for (uint32_t k = 0u; k < gw; ++k) kw[k] = sparc_val_width(inst->operands[1u + i + k].type, true);
            p0_slot = sp64_group_layout(p0_slot, gw, kw, gslots, gsubs);
            for (uint32_t k = 0u; k < gw; ++k) {
                const PirOperand *gop = &inst->operands[1u + i + k];
                bool gfp = pir_isel_is_fp_type(gop->type);
                MVReg gv = mat_op(c, gop, loc);
                if (gfp && is_va_anon && gslots[k] < 6u) {
                    MVReg gpr = new_gp(c);
                    emit(c, minst_make_2(MI_T2_VMOV_S2G, kw[k], loc, mop_vreg_def(gpr), mop_vreg_use(gv)));
                    gv = gpr;
                    if (kw[k] == 4u && gsubs[k] == 0u) {
                        MVReg shv = new_gp(c);
                        emit(c, minst_make_3(MI_T2_SHLI, 8u, loc, mop_vreg_def(shv), mop_vreg_use(gv), mop_imm(32)));
                        gv = shv;
                    }
                } else if (!gfp && kw[k] == 4u && gslots[k] < 6u) {
                    MVReg ev = new_gp(c);
                    if (gsubs[k] == 0u) emit(c, minst_make_3(MI_T2_SHLI, 8u, loc, mop_vreg_def(ev), mop_vreg_use(gv), mop_imm(32)));
                    else                emit_ext(c, ev, gv, 4u, false, loc);
                    gv = ev;
                }
                arg_vregs[i + k] = gv;
            }
            for (uint32_t k = 0u; k < gw; ++k) {
                if (arg_vregs[i + k] == MVREG_NONE) continue;
                bool gfp_k = pir_isel_is_fp_type(inst->operands[1u + i + k].type);
                if ((gfp_k && !is_va_anon) || gslots[k] >= 6u) continue;
                for (uint32_t m = k + 1u; m < gw; ++m) {
                    if (arg_vregs[i + m] == MVREG_NONE) continue;
                    bool gfp_m = pir_isel_is_fp_type(inst->operands[1u + i + m].type);
                    if ((gfp_m && !is_va_anon) || gslots[m] != gslots[k]) continue;
                    MVReg merged = new_gp(c);
                    emit(c, minst_make_3(MI_T2_OR, 8u, loc,
                        mop_vreg_def(merged), mop_vreg_use(arg_vregs[i + k]), mop_vreg_use(arg_vregs[i + m])));
                    arg_vregs[i + k] = merged;
                    arg_vregs[i + m] = MVREG_NONE;
                }
            }
            i += gw - 1u;
            continue;
        }
        MVReg v = mat_op(c, op, loc);
        if (is_va_anon && fp) {
            bool raw_f32_byval = (aw == 4u && op->call_stack_align == 4u);
            if (aw == 4u && !raw_f32_byval) {
                MVReg f64r = new_fp(c, 8u);
                MInst cv = minst_make_2(MI_T2_FCVT_F2F, 8u, loc, mop_vreg_def(f64r), mop_vreg_use(v));
                cv.aux_width = 4u;
                emit(c, cv);
                v = f64r;
            }
            if (p0_slot < 6u) {
                MVReg gpr = new_gp(c);
                emit(c, minst_make_2(MI_T2_VMOV_S2G, raw_f32_byval ? 4u : 8u, loc,
                    mop_vreg_def(gpr), mop_vreg_use(v)));
                if (raw_f32_byval) {
                    MVReg shv = new_gp(c);
                    emit(c, minst_make_3(MI_T2_SHLI, 8u, loc, mop_vreg_def(shv), mop_vreg_use(gpr), mop_imm(32)));
                    v = shv;
                } else {
                    v = gpr;
                }
            }
        } else if (!fp && aw < 8u) {
            if (p0_slot >= 6u || (pd && (pd->attrs & (PIR_PATTR_SIGNEXT | PIR_PATTR_ZEROEXT)) != 0u)) {
                bool sext = pd && ((pd->attrs & PIR_PATTR_SIGNEXT) != 0u);
                if (!(sext ? sparc_op_has_sext(c, op, aw) : sparc_op_has_zext(c, op, aw))) {
                    MVReg ev = new_gp(c);
                    emit_ext(c, ev, v, aw, sext, loc);
                    v = ev;
                }
            }
        }
        arg_vregs[i] = v;
        p0_slot++;
    }

    /* Pass 1: stack overflow args */
    uint32_t slot = 0u;
    uint64_t max_out = 0u;
    for (uint32_t i = 0u; i < nargs; ++i) {
        const PirOperand *op = &inst->operands[1u + i];
        const PirParamDecl *pd = (callee_params && i < callee_param_count) ? &callee_params[i] : NULL;
        bool is_va_anon = is_variadic && (i >= callee_param_count);
        bool fp = pir_isel_is_fp_type(op->type);
        uint8_t aw = sparc_val_width(op->type, true);

        uint32_t sa = (op->call_stack_align >= 16u) ? op->call_stack_align
                    : (!is_va_anon && pd && pd->abi_stack_align >= 16u) ? pd->abi_stack_align : 0u;
        if (sa >= 16u && (slot & 1u) != 0u) slot++;

        uint32_t gw = (op->call_group_words >= 2u) ? op->call_group_words
                    : (!is_va_anon && pd && pd->abi_group_words >= 2u) ? pd->abi_group_words : 0u;
        if (gw >= 2u && gw <= 4u && i + gw <= nargs) {
            uint8_t kw[4];
            uint32_t gslots[4], gsubs[4];
            for (uint32_t k = 0u; k < gw; ++k) kw[k] = sparc_val_width(inst->operands[1u + i + k].type, true);
            slot = sp64_group_layout(slot, gw, kw, gslots, gsubs);
            for (uint32_t k = 0u; k < gw; ++k) {
                bool gfp = pir_isel_is_fp_type(inst->operands[1u + i + k].type);
                uint32_t reg_lim = (gfp && !is_va_anon) ? 16u : 6u;
                if (gslots[k] >= reg_lim) {
                    uint64_t soff = (uint64_t)(gslots[k] - 6u) * 8u + gsubs[k];
                    emit(c, minst_make_2(MI_STORE_OUTARG, kw[k], loc,
                        mop_vreg_use(arg_vregs[i + k]), mop_imm((int64_t)soff)));
                    uint64_t end_off = ((uint64_t)(gslots[k] - 6u) + 1u) * 8u;
                    if (end_off > max_out) max_out = end_off;
                }
            }
            i += gw - 1u;
            continue;
        }
        if (is_va_anon && fp) {
            bool raw_f32_byval = (aw == 4u && op->call_stack_align == 4u);
            if (slot >= 6u) {
                uint64_t soff = (uint64_t)(slot - 6u) * 8u;
                emit(c, minst_make_2(MI_STORE_OUTARG, raw_f32_byval ? 4u : 8u, loc,
                    mop_vreg_use(arg_vregs[i]), mop_imm((int64_t)soff)));
                if (soff + 8u > max_out) max_out = soff + 8u;
            }
        } else if (fp) {
            bool f32_lo = (aw == 4u) && ((op->call_stack_align == 4u) || (pd && pd->abi_stack_align == 4u));
            uint32_t sub = (aw == 4u && !f32_lo) ? 4u : 0u;
            if (slot >= 16u) {
                uint64_t soff = (uint64_t)(slot - 6u) * 8u + sub;
                emit(c, minst_make_2(MI_STORE_OUTARG, aw, loc,
                    mop_vreg_use(arg_vregs[i]), mop_imm((int64_t)soff)));
                uint64_t end_off = ((uint64_t)(slot - 6u) + 1u) * 8u;
                if (end_off > max_out) max_out = end_off;
            }
        } else if (slot >= 6u) {
            uint64_t soff = (uint64_t)(slot - 6u) * 8u;
            emit(c, minst_make_2(MI_STORE_OUTARG, 8u, loc,
                mop_vreg_use(arg_vregs[i]), mop_imm((int64_t)soff)));
            if (soff + 8u > max_out) max_out = soff + 8u;
        }
        slot++;
    }
    if (max_out > c->mf->max_out_args_bytes) c->mf->max_out_args_bytes = max_out;

    /* Pass 2: pure vreg->preg copies into %o0..%o5 and %f0..%f31 */
    slot = 0u;
    for (uint32_t i = 0u; i < nargs; ++i) {
        const PirOperand *op = &inst->operands[1u + i];
        const PirParamDecl *pd = (callee_params && i < callee_param_count) ? &callee_params[i] : NULL;
        bool is_va_anon = is_variadic && (i >= callee_param_count);
        bool fp = pir_isel_is_fp_type(op->type);
        uint8_t aw = sparc_val_width(op->type, true);

        uint32_t sa = (op->call_stack_align >= 16u) ? op->call_stack_align
                    : (!is_va_anon && pd && pd->abi_stack_align >= 16u) ? pd->abi_stack_align : 0u;
        if (sa >= 16u && (slot & 1u) != 0u) slot++;

        uint32_t gw = (op->call_group_words >= 2u) ? op->call_group_words
                    : (!is_va_anon && pd && pd->abi_group_words >= 2u) ? pd->abi_group_words : 0u;
        if (gw >= 2u && gw <= 4u && i + gw <= nargs) {
            uint8_t kw[4];
            uint32_t gslots[4], gsubs[4];
            for (uint32_t k = 0u; k < gw; ++k) kw[k] = sparc_val_width(inst->operands[1u + i + k].type, true);
            slot = sp64_group_layout(slot, gw, kw, gslots, gsubs);
            for (uint32_t k = 0u; k < gw; ++k) {
                if (arg_vregs[i + k] == MVREG_NONE) continue;
                bool gfp = pir_isel_is_fp_type(inst->operands[1u + i + k].type);
                if (gfp && !is_va_anon) {
                    if (gslots[k] < 16u) {
                        emit_copy_v2p(c, SPARC_F(gslots[k] * 2u + (gsubs[k] / 4u)), arg_vregs[i + k], kw[k], loc);
                    }
                } else if (gslots[k] < 6u) {
                    emit_copy_v2p(c, SPARC_O(gslots[k]), arg_vregs[i + k], 8u, loc);
                }
            }
            i += gw - 1u;
            continue;
        }
        if (is_va_anon && fp) {
            if (slot < 6u) emit_copy_v2p(c, SPARC_O(slot), arg_vregs[i], 8u, loc);
        } else if (fp) {
            bool f32_lo = (aw == 4u) && ((op->call_stack_align == 4u) || (pd && pd->abi_stack_align == 4u));
            if (slot < 16u) {
                MPReg fpreg = (aw == 4u && !f32_lo) ? SPARC_F(slot * 2u + 1u) : SPARC_F(slot * 2u);
                emit_copy_v2p(c, fpreg, arg_vregs[i], aw, loc);
            }
        } else if (slot < 6u) {
            emit_copy_v2p(c, SPARC_O(slot), arg_vregs[i], 8u, loc);
        }
        slot++;
    }

    MInst cl = is_ind
        ? minst_make_1(MI_T2_CALL_IND, 8u, loc, mop_vreg_use(ind_target))
        : minst_make_1(MI_T2_CALL, 8u, loc, mop_sym(inst->operands[0].u.sym.name, 0, true, false, false));
    cl.is_call = true;
    emit(c, cl);

    uint32_t rc = pir_inst_result_count(inst);
    if (rc >= 2u) {
        if (rc > 8u) rc = 8u;
        uint64_t offs[8], off = 0u;
        PirType rts[8];
        uint8_t rws[8];
        MVReg raws[8];
        for (uint32_t k = 0u; k < rc; ++k) {
            PirValueId rvid = pir_inst_result(inst, k);
            PirType rt = (rvid != PIR_INVALID_ID) ? c->fn->values.data[rvid].type
                       : csig.callee_fn  ? pir_fn_ret_type(csig.callee_fn, k)
                       : csig.callee_sig ? pir_sig_ret_type(csig.callee_sig, k)
                       : pir_type_scalar(PIR_SCALAR_I64);
            uint8_t rw = sparc_val_width(rt, true);
            if (rw == 0u) rw = 8u;
            off = (off + (uint64_t)rw - 1u) & ~((uint64_t)rw - 1u);
            offs[k] = off; rts[k] = rt; rws[k] = rw;
            off += (uint64_t)rw;
        }
        for (uint32_t k = 0u; k < rc; ++k) {
            PirValueId rvid = pir_inst_result(inst, k);
            if (rvid == PIR_INVALID_ID) { raws[k] = MVREG_NONE; continue; }
            MVReg dst = c->val_vreg[rvid];
            if (pir_isel_is_fp_type(rts[k])) {
                emit_copy_p2v(c, dst, SPARC_F((uint32_t)(offs[k] / 4u)), rws[k], loc);
                raws[k] = dst;
            } else if (rws[k] == 4u && (offs[k] % 8u) == 0u) {
                raws[k] = new_gp(c);
                emit_copy_p2v(c, raws[k], SPARC_O((uint32_t)(offs[k] / 8u)), 8u, loc);
            } else {
                emit_copy_p2v(c, dst, SPARC_O((uint32_t)(offs[k] / 8u)), 8u, loc);
                raws[k] = dst;
            }
        }
        for (uint32_t k = 0u; k < rc; ++k) {
            PirValueId rvid = pir_inst_result(inst, k);
            if (rvid != PIR_INVALID_ID && !pir_isel_is_fp_type(rts[k]) &&
                rws[k] == 4u && (offs[k] % 8u) == 0u) {
                emit(c, minst_make_3(MI_T2_LSRI, 8u, loc,
                    mop_vreg_def(c->val_vreg[rvid]), mop_vreg_use(raws[k]), mop_imm(32)));
            }
        }
    } else if (inst->results[0] != PIR_INVALID_ID) {
        MVReg dst = c->val_vreg[inst->results[0]];
        if (pir_isel_is_fp_type(ret_ty)) {
            if (c->mf->vregs.data[dst].hint_preg == MREG_NONE) c->mf->vregs.data[dst].hint_preg = SPARC_F(0u);
            emit_copy_p2v(c, dst, SPARC_F(0u), sparc_val_width(ret_ty, true), loc);
        } else {
            if (c->mf->vregs.data[dst].hint_preg == MREG_NONE) c->mf->vregs.data[dst].hint_preg = SPARC_O(0u);
            emit_copy_p2v(c, dst, SPARC_O(0u), 8u, loc);
        }
    }
    free(arg_vregs);
}

static void isel_params_32(SparcISelCtx *c) {
    const PirFunction *fn = c->fn;
    MFunc *mf = c->mf;
    bool is_sret     = (fn->cabi_ret.kind == PIR_CABI_RET_SRET_X8);
    uint32_t first_p = is_sret ? 1u : 0u;

    if (is_sret && fn->param_count >= 1u) {
        MVReg sv = c->val_vreg[fn->params[0].val_id];
        emit(c, minst_make_2(MI_LOAD_INARG, 4u, 0u, mop_vreg_def(sv), mop_imm(-4)));
        c->sret_ptr_vreg = sv;
    }

    uint32_t word_idx = 0u;
    for (uint32_t i = first_p; i < fn->param_count; ++i) {
        const PirParamDecl *pd = &fn->params[i];
        MVReg pv   = c->val_vreg[pd->val_id];
        bool is_fp = pir_isel_is_fp_type(pd->type);
        uint8_t w  = sparc_val_width(pd->type, false);

        if (is_fp && w == 8u) {
            MVReg hi = new_gp(c), lo = new_gp(c);
            for (uint32_t part = 0u; part < 2u; ++part) {
                MVReg gr = (part == 0u) ? hi : lo;
                if (word_idx < 6u) {
                    mf->vregs.data[gr].hint_preg = SPARC_I(word_idx);
                    emit_copy_p2v(c, gr, SPARC_I(word_idx), 4u, 0u);
                } else {
                    emit(c, minst_make_2(MI_LOAD_INARG, 4u, 0u,
                        mop_vreg_def(gr), mop_imm((int64_t)(word_idx * 4u))));
                }
                word_idx++;
            }
            emit(c, minst_make_3(MI_T2_VMOV_G2D, 8u, 0u,
                mop_vreg_def(pv), mop_vreg_use(hi), mop_vreg_use(lo)));
        } else if (is_fp && w == 4u) {
            MVReg gw = new_gp(c);
            if (word_idx < 6u) {
                mf->vregs.data[gw].hint_preg = SPARC_I(word_idx);
                emit_copy_p2v(c, gw, SPARC_I(word_idx), 4u, 0u);
            } else {
                emit(c, minst_make_2(MI_LOAD_INARG, 4u, 0u,
                    mop_vreg_def(gw), mop_imm((int64_t)(word_idx * 4u))));
            }
            word_idx++;
            emit(c, minst_make_2(MI_T2_VMOV_G2S, 4u, 0u, mop_vreg_def(pv), mop_vreg_use(gw)));
        } else {
            if (word_idx < 6u) {
                mf->vregs.data[pv].hint_preg = SPARC_I(word_idx);
                emit_copy_p2v(c, pv, SPARC_I(word_idx), 4u, 0u);
            } else {
                emit(c, minst_make_2(MI_LOAD_INARG, 4u, 0u,
                    mop_vreg_def(pv), mop_imm((int64_t)(word_idx * 4u))));
            }
            word_idx++;
        }
    }

    mf->is_variadic          = fn->is_variadic;
    mf->va_fixed_gp          = word_idx;
    mf->va_fixed_stack_bytes = (uint64_t)word_idx * 4u;
}

static void isel_params_64(SparcISelCtx *c) {
    const PirFunction *fn = c->fn;
    MFunc *mf = c->mf;
    uint32_t slot = 0u;
    for (uint32_t i = 0u; i < fn->param_count; ++i) {
        const PirParamDecl *pd = &fn->params[i];
        bool fp = pir_isel_is_fp_type(pd->type);
        uint8_t pw = sparc_val_width(pd->type, true);

        if (pd->abi_stack_align >= 16u && (slot & 1u) != 0u) slot++;

        if (pd->abi_group_words >= 2u && pd->abi_group_words <= 4u &&
            i + pd->abi_group_words <= fn->param_count) {
            uint32_t gw = pd->abi_group_words;
            uint8_t kw[4];
            uint32_t gslots[4], gsubs[4];
            for (uint32_t k = 0u; k < gw; ++k) kw[k] = sparc_val_width(fn->params[i + k].type, true);
            slot = sp64_group_layout(slot, gw, kw, gslots, gsubs);
            for (uint32_t k = 0u; k < gw; ++k) {
                const PirParamDecl *gp = &fn->params[i + k];
                MVReg rv = c->val_vreg[gp->val_id];
                bool gfp = pir_isel_is_fp_type(gp->type);
                if (gfp) {
                    if (gslots[k] < 16u) {
                        MPReg fpreg = SPARC_F(gslots[k] * 2u + (gsubs[k] / 4u));
                        if (gsubs[k] == 0u && gslots[k] <= 12u) mf->vregs.data[rv].hint_preg = fpreg;
                        emit_copy_p2v(c, rv, fpreg, kw[k], 0u);
                    } else {
                        emit(c, minst_make_2(MI_LOAD_INARG, kw[k], 0u,
                            mop_vreg_def(rv), mop_imm((int64_t)(gslots[k] * 8u + gsubs[k]))));
                    }
                } else if (gslots[k] < 6u) {
                    if (kw[k] == 4u && gsubs[k] == 0u) {
                        MVReg raw = new_gp(c);
                        emit_copy_p2v(c, raw, SPARC_I(gslots[k]), 8u, 0u);
                        emit(c, minst_make_3(MI_T2_LSRI, 8u, 0u,
                            mop_vreg_def(rv), mop_vreg_use(raw), mop_imm(32)));
                    } else {
                        mf->vregs.data[rv].hint_preg = SPARC_I(gslots[k]);
                        emit_copy_p2v(c, rv, SPARC_I(gslots[k]), 8u, 0u);
                    }
                } else {
                    emit(c, minst_make_2(MI_LOAD_INARG, kw[k], 0u,
                        mop_vreg_def(rv), mop_imm((int64_t)(gslots[k] * 8u + gsubs[k]))));
                }
            }
            i += gw - 1u;
            continue;
        }

        MVReg pv = c->val_vreg[pd->val_id];
        if (fp) {
            bool f32_lo = (pw == 4u && pd->abi_stack_align == 4u);
            uint32_t sub = (pw == 4u && !f32_lo) ? 4u : 0u;
            if (slot < 16u) {
                MPReg fpreg = SPARC_F(slot * 2u + (sub / 4u));
                if ((pw == 8u || f32_lo) && slot <= 12u) mf->vregs.data[pv].hint_preg = fpreg;
                emit_copy_p2v(c, pv, fpreg, pw, 0u);
            } else {
                emit(c, minst_make_2(MI_LOAD_INARG, pw, 0u,
                    mop_vreg_def(pv), mop_imm((int64_t)(slot * 8u + sub))));
            }
        } else if (slot < 6u) {
            mf->vregs.data[pv].hint_preg = SPARC_I(slot);
            emit_copy_p2v(c, pv, SPARC_I(slot), 8u, 0u);
        } else {
            int64_t ioff = (int64_t)(slot * 8u) + (int64_t)(8u - pw);
            MInst ld = minst_make_2(MI_LOAD_INARG, pw, 0u, mop_vreg_def(pv), mop_imm(ioff));
            ld.is_signed = (pw < 8u && (pd->attrs & PIR_PATTR_SIGNEXT) != 0u);
            emit(c, ld);
        }
        slot++;
    }

    mf->is_variadic          = fn->is_variadic;
    mf->va_fixed_gp          = slot;
    mf->va_fixed_stack_bytes = (uint64_t)slot * 8u;
}

/* =========================================================================
 * Instruction Selection Per LIR Instruction
 * ========================================================================= */

static void isel_inst(SparcISelCtx *c, PirInstId iid, const PirInst *inst) {
    if (c->inst_fused && c->inst_fused[iid]) return;
    bool     is_64 = c->is_64;
    uint8_t  pw    = c->ptr_w;
    uint32_t loc   = inst->loc_idx;
    MVReg    dst   = (inst->results[0] != PIR_INVALID_ID) ? c->val_vreg[inst->results[0]] : MVREG_NONE;
    uint8_t  w     = sparc_val_width(inst->ty, is_64);

    switch (inst->op) {
        case PIR_OP_CONST: {
            const PirOperand *op = &inst->operands[0];
            if (op->kind == PIR_OPER_IMM_FLOAT ||
                (op->kind == PIR_OPER_UNDEF && pir_isel_is_fp_type(inst->ty))) {
                emit_load_imm_fp(c, dst, op->kind == PIR_OPER_IMM_FLOAT ? op->u.imm_float.bits : 0u, w, loc);
            } else if (op->kind == PIR_OPER_SYM) {
                emit_sym_addr(c, dst, op->u.sym.name, op->u.sym.offset, loc);
            } else if (op->kind == PIR_OPER_VAL) {
                emit_copy(c, dst, c->val_vreg[op->u.val], pir_isel_is_fp_type(inst->ty) ? w : pw, loc);
            } else {
                emit_li(c, dst, is_64 ? pir_isel_eval_imm_u64(op) : (uint64_t)pir_isel_eval_imm_u32(op), loc);
            }
            break;
        }

        case PIR_OP_COPY: {
            MVReg src = mat_op(c, &inst->operands[0], loc);
            emit_copy(c, dst, src, pir_isel_is_fp_type(inst->ty) ? w : pw, loc);
            break;
        }

        case PIR_OP_ADDR:
            emit_sym_addr(c, dst, inst->operands[0].u.sym.name, inst->operands[0].u.sym.offset, loc);
            break;

        case PIR_OP_ALLOCA_PTR: {
            uint32_t slot = c->alloca_slot[inst->results[0]];
            emit(c, minst_make_3(MI_FRAME_ADDR, pw, loc, mop_vreg_def(dst), mop_slot(slot), mop_imm(0)));
            break;
        }

        case PIR_OP_ALLOCA_DYN: {
            c->mf->has_alloca_dyn = true;
            uint8_t szw = sparc_val_width(inst->operands[0].type, is_64);
            MVReg sz = (is_64 && szw < 8u) ? mat_ext(c, &inst->operands[0], szw, false, loc)
                                           : mat_op(c, &inst->operands[0], loc);
            uint32_t min_al = is_64 ? 16u : 8u;
            uint32_t al = (inst->align > min_al) ? inst->align : min_al;
            emit(c, minst_make_3(MI_T2_ADJ_SP, pw, loc,
                mop_vreg_def(dst), mop_vreg_use(sz), mop_imm((int64_t)al)));
            break;
        }

        case PIR_OP_STACKSAVE:
            if (is_64) emit_copy_p2v(c, dst, SPARC_SP, 8u, loc);
            else       emit(c, minst_make_2(MI_T2_MOV, 4u, loc, mop_vreg_def(dst), mop_preg_use(SPARC_SP)));
            break;

        case PIR_OP_STACKRESTORE: {
            MVReg sv = mat_op(c, &inst->operands[0], loc);
            if (is_64) emit_copy_v2p(c, SPARC_SP, sv, 8u, loc);
            else       emit(c, minst_make_2(MI_T2_MOV, 4u, loc, mop_preg_def(SPARC_SP), mop_vreg_use(sv)));
            c->mf->has_alloca_dyn = true;
            break;
        }

        case PIR_OP_PTR_ADD: {
            MVReg base = mat_op(c, &inst->operands[0], loc);
            if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                int64_t off = sparc_ptr_add_imm(inst, is_64);
                if (off == 0) {
                    emit_copy(c, dst, base, pw, loc);
                } else {
                    emit(c, minst_make_3(MI_T2_ADDI, pw, loc,
                        mop_vreg_def(dst), mop_vreg_use(base), mop_imm(off)));
                }
            } else {
                MVReg off;
                if (is_64) {
                    uint8_t ow = (inst->ty.kind == PIR_TYPE_SCALAR && inst->ty.u.scalar == PIR_SCALAR_I32)
                                 ? 4u : sparc_val_width(inst->operands[1].type, true);
                    off = mat_ext(c, &inst->operands[1], ow, true, loc);
                } else {
                    off = mat_op(c, &inst->operands[1], loc);
                }
                emit(c, minst_make_3(MI_T2_ADD, pw, loc,
                    mop_vreg_def(dst), mop_vreg_use(base), mop_vreg_use(off)));
            }
            break;
        }

        case PIR_OP_LOAD: {
            bool is_fp = pir_isel_is_fp_type(inst->ty);
            bool is_s  = !is_fp && (is_64
                ? (c->ia.load_signed_ext && iid < c->ia.ni && c->ia.load_signed_ext[iid] != 0u)
                : (c->load_signed_ext && c->load_signed_ext[iid] != 0u));
            uint8_t al = is_64
                ? ((inst->align > 0u && inst->align < 255u) ? (uint8_t)inst->align : w)
                : ((inst->align > 0u && inst->align < 16u) ? (uint8_t)inst->align : 0u);
            if (!sparc_mem_is_unaligned(is_fp, w, inst->align, is_64) &&
                inst->operands[0].kind == PIR_OPER_VAL && c->val_def_inst) {
                PirValueId pv = is_64 ? sparc_ia_canon(c, inst->operands[0].u.val) : inst->operands[0].u.val;
                PirInstId piid = c->val_def_inst[pv];
                if (piid != PIR_INVALID_ID) {
                    const PirInst *pi = &c->fn->insts.data[piid];
                    if (pi->op == PIR_OP_ALLOCA_PTR && c->alloca_slot &&
                        c->alloca_slot[pv] != UINT32_MAX) {
                        MInst ld = minst_make_3(MI_LOAD_SLOT, w, loc,
                            mop_vreg_def(dst), mop_slot(c->alloca_slot[pv]), mop_imm(0));
                        ld.is_signed = is_s;
                        emit(c, ld);
                        break;
                    }
                    if (pi->op == PIR_OP_PTR_ADD && pi->operands[0].kind == PIR_OPER_VAL &&
                        pi->operands[1].kind == PIR_OPER_IMM_INT) {
                        int64_t hi = (!is_64 && is_fp && w == 8u) ? 4091 : 4095;
                        PirIselConstPtrChain chain;
                        pir_isel_trace_const_ptr_chain(c->fn, c->ia.val_alias, c->val_def_inst, pv,
                                                       -4096, hi, NULL, NULL, NULL, &chain);
                        if (chain.steps > 0u) {
                            PirValueId bv = chain.base_val;
                            PirInstId biid = c->val_def_inst[bv];
                            if (biid != PIR_INVALID_ID &&
                                c->fn->insts.data[biid].op == PIR_OP_ALLOCA_PTR &&
                                c->alloca_slot && c->alloca_slot[bv] != UINT32_MAX) {
                                MInst ld = minst_make_3(MI_LOAD_SLOT, w, loc,
                                    mop_vreg_def(dst), mop_slot(c->alloca_slot[bv]), mop_imm(chain.disp));
                                ld.is_signed = is_s;
                                emit(c, ld);
                                break;
                            }
                            const PirOperand *bop = &c->fn->insts.data[chain.chain_iids[chain.steps - 1u]].operands[0];
                            MVReg base = mat_op(c, bop, loc);
                            MInst ld = minst_make_3(is_fp ? MI_T2_VLD : MI_T2_LD, w, loc,
                                mop_vreg_def(dst), mop_vreg_use(base), mop_imm(chain.disp));
                            ld.is_signed = is_s;
                            ld.aux_width = al;
                            emit(c, ld);
                            break;
                        }
                    }
                    if (pi->op == PIR_OP_PTR_ADD && pi->operands[0].kind == PIR_OPER_VAL &&
                        pi->operands[1].kind == PIR_OPER_VAL &&
                        c->inst_fused && c->inst_fused[piid]) {
                        MVReg base = mat_op(c, &pi->operands[0], loc);
                        MVReg idx;
                        if (is_64) {
                            uint8_t ow = (pi->ty.kind == PIR_TYPE_SCALAR && pi->ty.u.scalar == PIR_SCALAR_I32)
                                         ? 4u : sparc_val_width(pi->operands[1].type, true);
                            idx = mat_ext(c, &pi->operands[1], ow, true, loc);
                        } else {
                            idx = mat_op(c, &pi->operands[1], loc);
                        }
                        MInst ld = minst_make_4(MI_T2_LD_IDX, w, loc,
                            mop_vreg_def(dst), mop_vreg_use(base), mop_vreg_use(idx), mop_imm(0));
                        ld.is_signed = is_s;
                        ld.aux_id    = is_fp ? 1u : 0u;
                        emit(c, ld);
                        break;
                    }
                }
            }
            MVReg ptr = mat_op(c, &inst->operands[0], loc);
            MInst ld = minst_make_3(is_fp ? MI_T2_VLD : MI_T2_LD, w, loc,
                mop_vreg_def(dst), mop_vreg_use(ptr), mop_imm(0));
            ld.is_signed = is_s;
            ld.aux_width = al;
            emit(c, ld);
            break;
        }

        case PIR_OP_STORE: {
            bool is_fp = pir_isel_is_fp_type(inst->operands[0].type);
            uint8_t sw = sparc_val_width(inst->operands[0].type, is_64);
            uint8_t al = is_64
                ? ((inst->align > 0u && inst->align < 255u) ? (uint8_t)inst->align : sw)
                : ((inst->align > 0u && inst->align < 16u) ? (uint8_t)inst->align : 0u);
            bool store_g0 = (!is_fp && sparc_op_is_zero_int(&inst->operands[0], is_64)) ||
                            (is_fp && inst->operands[0].kind == PIR_OPER_IMM_FLOAT &&
                             ((sw == 4u && (inst->operands[0].u.imm_float.bits & 0xFFFFFFFFu) == 0u) ||
                              (is_64 && sw == 8u && inst->operands[0].u.imm_float.bits == 0u)));
            MOperand val_op = store_g0 ? mop_preg_use(SPARC_G0)
                                       : mop_vreg_use(mat_op(c, &inst->operands[0], loc));
            bool emit_fp_st = is_fp && !store_g0;

            if (!sparc_mem_is_unaligned(is_fp, sw, inst->align, is_64) &&
                inst->operands[1].kind == PIR_OPER_VAL && c->val_def_inst) {
                PirValueId pv = is_64 ? sparc_ia_canon(c, inst->operands[1].u.val) : inst->operands[1].u.val;
                PirInstId piid = c->val_def_inst[pv];
                if (piid != PIR_INVALID_ID) {
                    const PirInst *pi = &c->fn->insts.data[piid];
                    if (pi->op == PIR_OP_ALLOCA_PTR && c->alloca_slot &&
                        c->alloca_slot[pv] != UINT32_MAX) {
                        emit(c, minst_make_3(MI_STORE_SLOT, sw, loc,
                            val_op, mop_slot(c->alloca_slot[pv]), mop_imm(0)));
                        break;
                    }
                    if (pi->op == PIR_OP_PTR_ADD && pi->operands[0].kind == PIR_OPER_VAL &&
                        pi->operands[1].kind == PIR_OPER_IMM_INT) {
                        int64_t hi = (!is_64 && is_fp && sw == 8u) ? 4091 : 4095;
                        PirIselConstPtrChain chain;
                        pir_isel_trace_const_ptr_chain(c->fn, c->ia.val_alias, c->val_def_inst, pv,
                                                       -4096, hi, NULL, NULL, NULL, &chain);
                        if (chain.steps > 0u) {
                            PirValueId bv = chain.base_val;
                            PirInstId biid = c->val_def_inst[bv];
                            if (biid != PIR_INVALID_ID &&
                                c->fn->insts.data[biid].op == PIR_OP_ALLOCA_PTR &&
                                c->alloca_slot && c->alloca_slot[bv] != UINT32_MAX) {
                                emit(c, minst_make_3(MI_STORE_SLOT, sw, loc,
                                    val_op, mop_slot(c->alloca_slot[bv]), mop_imm(chain.disp)));
                                break;
                            }
                            const PirOperand *bop = &c->fn->insts.data[chain.chain_iids[chain.steps - 1u]].operands[0];
                            MVReg base = mat_op(c, bop, loc);
                            MInst st = minst_make_3(emit_fp_st ? MI_T2_VST : MI_T2_ST, sw, loc,
                                val_op, mop_vreg_use(base), mop_imm(chain.disp));
                            st.aux_width = al;
                            emit(c, st);
                            break;
                        }
                    }
                    if (pi->op == PIR_OP_PTR_ADD && pi->operands[0].kind == PIR_OPER_VAL &&
                        pi->operands[1].kind == PIR_OPER_VAL &&
                        c->inst_fused && c->inst_fused[piid]) {
                        MVReg base = mat_op(c, &pi->operands[0], loc);
                        MVReg idx;
                        if (is_64) {
                            uint8_t ow = (pi->ty.kind == PIR_TYPE_SCALAR && pi->ty.u.scalar == PIR_SCALAR_I32)
                                         ? 4u : sparc_val_width(pi->operands[1].type, true);
                            idx = mat_ext(c, &pi->operands[1], ow, true, loc);
                        } else {
                            idx = mat_op(c, &pi->operands[1], loc);
                        }
                        MInst st = minst_make_4(MI_T2_ST_IDX, sw, loc,
                            val_op, mop_vreg_use(base), mop_vreg_use(idx), mop_imm(0));
                        st.aux_id = emit_fp_st ? 1u : 0u;
                        emit(c, st);
                        break;
                    }
                }
            }
            MVReg ptr = mat_op(c, &inst->operands[1], loc);
            MInst st = minst_make_3(emit_fp_st ? MI_T2_VST : MI_T2_ST, sw, loc,
                val_op, mop_vreg_use(ptr), mop_imm(0));
            st.aux_width = al;
            emit(c, st);
            break;
        }

        case PIR_OP_ADD:
        case PIR_OP_SUB: {
            bool is_add = (inst->op == PIR_OP_ADD);
            bool trap_s = (inst->flags & PIR_FLAG_TRAP_S) != 0u;
            bool trap_u = (inst->flags & PIR_FLAG_TRAP_U) != 0u;

            if (trap_s || trap_u) {
                if (is_64) {
                    emit_arith_trap64(c, inst->op, dst, &inst->operands[0], &inst->operands[1],
                                      w, trap_s, loc);
                } else if (trap_u) {
                    MVReg lhs = mat_ext(c, &inst->operands[0], w, false, loc);
                    MVReg rhs = mat_ext(c, &inst->operands[1], w, false, loc);
                    MVReg raw = new_gp(c);
                    emit(c, minst_make_3(is_add ? MI_T2_ADD : MI_T2_SUB, 4u, loc,
                        mop_vreg_def(raw), mop_vreg_use(lhs), mop_vreg_use(rhs)));
                    if (is_add && w == 1u) {
                        emit_trap_if_cmpi(c, MCOND_HI, raw, 255, loc);
                    } else if (is_add && w == 2u) {
                        MVReg lim = new_gp(c); emit_li(c, lim, 0xFFFFu, loc);
                        emit_trap_if_cmp(c, MCOND_HI, raw, lim, loc);
                    } else if (is_add) {
                        emit_trap_if_cmp(c, MCOND_CC, raw, lhs, loc);
                    } else {
                        emit_trap_if_cmp(c, MCOND_CC, lhs, rhs, loc);
                    }
                    emit_copy(c, dst, raw, 4u, loc);
                } else {
                    MVReg lhs = mat_ext(c, &inst->operands[0], w, true, loc);
                    MVReg rhs = mat_ext(c, &inst->operands[1], w, true, loc);
                    MVReg raw = new_gp(c);
                    emit(c, minst_make_3(is_add ? MI_T2_ADD : MI_T2_SUB, 4u, loc,
                        mop_vreg_def(raw), mop_vreg_use(lhs), mop_vreg_use(rhs)));
                    if (w < 4u) {
                        MVReg er = new_gp(c);
                        emit_ext(c, er, raw, w, true, loc);
                        emit_trap_if_cmp(c, MCOND_NE, er, raw, loc);
                    } else {
                        MVReg t1 = new_gp(c), t2 = new_gp(c), t3 = new_gp(c);
                        emit(c, minst_make_3(MI_T2_XOR, 4u, loc, mop_vreg_def(t1), mop_vreg_use(raw), mop_vreg_use(lhs)));
                        emit(c, minst_make_3(MI_T2_XOR, 4u, loc, mop_vreg_def(t2), mop_vreg_use(is_add ? raw : lhs), mop_vreg_use(rhs)));
                        emit(c, minst_make_3(MI_T2_AND, 4u, loc, mop_vreg_def(t3), mop_vreg_use(t1), mop_vreg_use(t2)));
                        emit_trap_if_cmpi(c, MCOND_LT, t3, 0, loc);
                    }
                    emit_copy(c, dst, raw, 4u, loc);
                }
                break;
            }
            if (!is_add && sparc_op_is_zero_int(&inst->operands[0], is_64)) {
                MVReg rhs = mat_op(c, &inst->operands[1], loc);
                emit(c, minst_make_2(MI_T2_NEG, pw, loc, mop_vreg_def(dst), mop_vreg_use(rhs)));
                break;
            }
            if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                int64_t imm = is_64 ? (int64_t)pir_isel_eval_imm_u64(&inst->operands[1])
                                    : (int64_t)(int32_t)pir_isel_eval_imm_u32(&inst->operands[1]);
                MVReg lhs = mat_op(c, &inst->operands[0], loc);
                if (imm == 0) { emit_copy(c, dst, lhs, pw, loc); break; }
                if (is_add && sparc_fits_simm13(imm)) {
                    emit(c, minst_make_3(MI_T2_ADDI, pw, loc, mop_vreg_def(dst), mop_vreg_use(lhs), mop_imm(imm)));
                    break;
                }
                if (!is_add && imm != INT64_MIN && sparc_fits_simm13(-imm)) {
                    emit(c, minst_make_3(MI_T2_ADDI, pw, loc, mop_vreg_def(dst), mop_vreg_use(lhs), mop_imm(-imm)));
                    break;
                }
                if (!is_add && sparc_fits_simm13(imm)) {
                    emit(c, minst_make_3(MI_T2_SUB, pw, loc, mop_vreg_def(dst), mop_vreg_use(lhs), mop_imm(imm)));
                    break;
                }
                MVReg rhs = mat_op(c, &inst->operands[1], loc);
                emit(c, minst_make_3(is_add ? MI_T2_ADD : MI_T2_SUB, pw, loc,
                    mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(rhs)));
                break;
            }
            if (is_add && inst->operands[0].kind == PIR_OPER_IMM_INT) {
                int64_t imm = is_64 ? (int64_t)pir_isel_eval_imm_u64(&inst->operands[0])
                                    : (int64_t)(int32_t)pir_isel_eval_imm_u32(&inst->operands[0]);
                if (imm == 0) {
                    emit_copy(c, dst, mat_op(c, &inst->operands[1], loc), pw, loc);
                    break;
                }
                if (sparc_fits_simm13(imm)) {
                    MVReg rhs = mat_op(c, &inst->operands[1], loc);
                    emit(c, minst_make_3(MI_T2_ADDI, pw, loc, mop_vreg_def(dst), mop_vreg_use(rhs), mop_imm(imm)));
                    break;
                }
            }
            MVReg lhs = mat_op(c, &inst->operands[0], loc);
            MVReg rhs = mat_op(c, &inst->operands[1], loc);
            emit(c, minst_make_3(is_add ? MI_T2_ADD : MI_T2_SUB, pw, loc,
                mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(rhs)));
            break;
        }

        case PIR_OP_MUL: {
            bool trap_s = (inst->flags & PIR_FLAG_TRAP_S) != 0u;
            bool trap_u = (inst->flags & PIR_FLAG_TRAP_U) != 0u;
            if (trap_s || trap_u) {
                if (is_64) {
                    emit_arith_trap64(c, PIR_OP_MUL, dst, &inst->operands[0], &inst->operands[1],
                                      w, trap_s, loc);
                } else {
                    MVReg lhs = mat_ext(c, &inst->operands[0], w, trap_s, loc);
                    MVReg rhs = mat_ext(c, &inst->operands[1], w, trap_s, loc);
                    MVReg lo = new_gp(c), hi = new_gp(c);
                    MInst mw = minst_make_4(MI_T2_MUL_WIDE, 4u, loc,
                        mop_vreg_def(lo), mop_vreg_def(hi), mop_vreg_use(lhs), mop_vreg_use(rhs));
                    mw.is_signed = trap_s;
                    emit(c, mw);
                    if (trap_u) {
                        if (w == 1u) emit_trap_if_cmpi(c, MCOND_HI, lo, 255, loc);
                        else if (w == 2u) {
                            MVReg lim = new_gp(c); emit_li(c, lim, 0xFFFFu, loc);
                            emit_trap_if_cmp(c, MCOND_HI, lo, lim, loc);
                        } else {
                            emit_trap_if_nz(c, hi, loc);
                        }
                    } else if (w < 4u) {
                        MVReg el = new_gp(c); emit_ext(c, el, lo, w, true, loc);
                        emit_trap_if_cmp(c, MCOND_NE, el, lo, loc);
                    } else {
                        MVReg sgn = new_gp(c);
                        emit(c, minst_make_3(MI_T2_ASRI, 4u, loc, mop_vreg_def(sgn), mop_vreg_use(lo), mop_imm(31)));
                        emit_trap_if_cmp(c, MCOND_NE, hi, sgn, loc);
                    }
                    emit_copy(c, dst, lo, 4u, loc);
                }
                break;
            }
            if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                int64_t imm = is_64 ? (int64_t)pir_isel_eval_imm_u64(&inst->operands[1])
                                    : (int64_t)(int32_t)pir_isel_eval_imm_u32(&inst->operands[1]);
                if (sparc_fits_simm13(imm)) {
                    MVReg lhs = mat_op(c, &inst->operands[0], loc);
                    emit(c, minst_make_3(MI_T2_MUL, pw, loc, mop_vreg_def(dst), mop_vreg_use(lhs), mop_imm(imm)));
                    break;
                }
            } else if (inst->operands[0].kind == PIR_OPER_IMM_INT) {
                int64_t imm = is_64 ? (int64_t)pir_isel_eval_imm_u64(&inst->operands[0])
                                    : (int64_t)(int32_t)pir_isel_eval_imm_u32(&inst->operands[0]);
                if (sparc_fits_simm13(imm)) {
                    MVReg rhs = mat_op(c, &inst->operands[1], loc);
                    emit(c, minst_make_3(MI_T2_MUL, pw, loc, mop_vreg_def(dst), mop_vreg_use(rhs), mop_imm(imm)));
                    break;
                }
            }
            MVReg lhs = mat_op(c, &inst->operands[0], loc);
            MVReg rhs = mat_op(c, &inst->operands[1], loc);
            emit(c, minst_make_3(MI_T2_MUL, pw, loc, mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(rhs)));
            break;
        }

        case PIR_OP_MUL_WIDE_S:
        case PIR_OP_MUL_WIDE_U: {
            if (is_64) {
                pir_diag_error(c->diag, inst->src_line, 0u,
                               "sparc64 isel: unsupported LIR opcode %d", (int)inst->op);
                c->ok = false;
                break;
            }
            bool is_s = (inst->op == PIR_OP_MUL_WIDE_S);
            MVReg lhs = mat_ext(c, &inst->operands[0], w, is_s, loc);
            MVReg rhs = mat_ext(c, &inst->operands[1], w, is_s, loc);
            MVReg rlo = c->val_vreg[inst->results[0]];
            MVReg rhi = c->val_vreg[inst->results[1]];
            if (w == 4u) {
                MInst mw = minst_make_4(MI_T2_MUL_WIDE, 4u, loc,
                    mop_vreg_def(rlo), mop_vreg_def(rhi), mop_vreg_use(lhs), mop_vreg_use(rhs));
                mw.is_signed = is_s;
                emit(c, mw);
            } else {
                MVReg prod = new_gp(c);
                emit(c, minst_make_3(MI_T2_MUL, 4u, loc, mop_vreg_def(prod), mop_vreg_use(lhs), mop_vreg_use(rhs)));
                emit_copy(c, rlo, prod, 4u, loc);
                emit(c, minst_make_3(is_s ? MI_T2_ASRI : MI_T2_LSRI, 4u, loc,
                    mop_vreg_def(rhi), mop_vreg_use(prod), mop_imm((int64_t)(w * 8u))));
            }
            break;
        }

        case PIR_OP_DIV_S: case PIR_OP_DIV_U:
        case PIR_OP_REM_S: case PIR_OP_REM_U: {
            bool is_s   = (inst->op == PIR_OP_DIV_S || inst->op == PIR_OP_REM_S);
            bool is_rem = (inst->op == PIR_OP_REM_S || inst->op == PIR_OP_REM_U);

            if (is_rem && (is_64 || w == 4u) && c->div_for_rem && c->div_for_rem[iid] != PIR_INVALID_ID) {
                const PirInst *di = &c->fn->insts.data[c->div_for_rem[iid]];
                if (pir_isel_div_rem_flags_compat(is_s, di->flags, inst->flags)) {
                    MVReg lhs = mat_ext(c, &inst->operands[0], w, is_s, loc);
                    MVReg q   = c->val_vreg[di->results[0]];
                    MVReg p   = new_gp(c);
                    if (is_64 && inst->operands[1].kind == PIR_OPER_IMM_INT &&
                        sparc_fits_simm13(sparc_ext_imm(&inst->operands[1], w, is_s, true))) {
                        int64_t imm = sparc_ext_imm(&inst->operands[1], w, is_s, true);
                        emit(c, minst_make_3(MI_T2_MUL, 8u, loc, mop_vreg_def(p), mop_vreg_use(q), mop_imm(imm)));
                    } else {
                        MVReg rhs = mat_ext(c, &inst->operands[1], w, is_s, loc);
                        emit(c, minst_make_3(MI_T2_MUL, pw, loc, mop_vreg_def(p), mop_vreg_use(q), mop_vreg_use(rhs)));
                    }
                    emit(c, minst_make_3(MI_T2_SUB, pw, loc, mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(p)));
                    break;
                }
            }

            MVReg lhs = mat_ext(c, &inst->operands[0], w, is_s, loc);
            MVReg rhs = mat_ext(c, &inst->operands[1], w, is_s, loc);

            if (is_64) {
                if (is_s && (inst->flags & (PIR_FLAG_WRAP | PIR_FLAG_UNSAFE)) == 0u) {
                    emit_div_ovf_trap64(c, lhs, rhs, w, loc);
                }
            } else {
                uint32_t rhs_c = 0u, lhs_c = 0u;
                bool rhs_is_const = sparc32_eval_const_u32(c, &inst->operands[1], &rhs_c);
                bool lhs_is_const = sparc32_eval_const_u32(c, &inst->operands[0], &lhs_c);
                uint32_t wmask = (w == 1u) ? 0xFFu : (w == 2u) ? 0xFFFFu : 0xFFFFFFFFu;
                if (!rhs_is_const || (rhs_c & wmask) == 0u) emit_trap_if_z(c, rhs, loc);
                if (is_s) {
                    uint32_t smin_v = (w == 1u) ? 0xFFFFFF80u : (w == 2u) ? 0xFFFF8000u : 0x80000000u;
                    bool ovf_impossible =
                        (rhs_is_const && (rhs_c & wmask) != wmask) ||
                        (lhs_is_const && (lhs_c & wmask) != (smin_v & wmask)) ||
                        (w == 4u && (sparc_op_has_zext(c, &inst->operands[0], 2u) ||
                                     sparc_op_has_zext(c, &inst->operands[1], 2u)));
                    if (!ovf_impossible) {
                        MVReg c1 = new_gp(c), c2 = new_gp(c), both = new_gp(c);
                        if (w == 1u) {
                            emit(c, minst_make_4(MI_T2_CMPI_SET, 4u, loc,
                                mop_vreg_def(c1), mop_vreg_use(lhs), mop_imm(-128), mop_cond(MCOND_EQ)));
                        } else {
                            MVReg vmin = new_gp(c); emit_li(c, vmin, smin_v, loc);
                            emit(c, minst_make_4(MI_T2_CMP_SET, 4u, loc,
                                mop_vreg_def(c1), mop_vreg_use(lhs), mop_vreg_use(vmin), mop_cond(MCOND_EQ)));
                        }
                        emit(c, minst_make_4(MI_T2_CMPI_SET, 4u, loc,
                            mop_vreg_def(c2), mop_vreg_use(rhs), mop_imm(-1), mop_cond(MCOND_EQ)));
                        emit(c, minst_make_3(MI_T2_AND, 4u, loc, mop_vreg_def(both), mop_vreg_use(c1), mop_vreg_use(c2)));
                        if ((inst->flags & (PIR_FLAG_WRAP | PIR_FLAG_UNSAFE)) == 0u) {
                            emit_trap_if_nz(c, both, loc);
                        } else {
                            /* SPARCv8 sdiv saturates INT_MIN/-1; use safe divisor=1 in wrap mode. */
                            MVReg one = new_gp(c), safe_r = new_gp(c);
                            emit_li(c, one, 1u, loc);
                            emit(c, minst_make_4(MI_T2_SELECT, 4u, loc,
                                mop_vreg_def(safe_r), mop_vreg_use(both), mop_vreg_use(one), mop_vreg_use(rhs)));
                            rhs = safe_r;
                        }
                    }
                }
            }

            MVReg q = is_rem ? new_gp(c) : dst;
            MInst dv = minst_make_3(MI_T2_DIV, pw, loc, mop_vreg_def(q), mop_vreg_use(lhs), mop_vreg_use(rhs));
            dv.is_signed = is_s;
            emit(c, dv);
            if (is_rem) {
                MVReg p = new_gp(c);
                emit(c, minst_make_3(MI_T2_MUL, pw, loc, mop_vreg_def(p), mop_vreg_use(q), mop_vreg_use(rhs)));
                emit(c, minst_make_3(MI_T2_SUB, pw, loc, mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(p)));
            }
            break;
        }

        case PIR_OP_AND: case PIR_OP_OR: case PIR_OP_XOR: {
            MOpcode mop  = (inst->op == PIR_OP_AND) ? MI_T2_AND : (inst->op == PIR_OP_OR) ? MI_T2_OR : MI_T2_XOR;
            MOpcode mopi = (inst->op == PIR_OP_AND) ? MI_T2_ANDI : (inst->op == PIR_OP_OR) ? MI_T2_ORI : MI_T2_XORI;
            if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                int64_t imm = is_64 ? (int64_t)pir_isel_eval_imm_u64(&inst->operands[1])
                                    : (int64_t)(int32_t)pir_isel_eval_imm_u32(&inst->operands[1]);
                if (sparc_fits_simm13(imm)) {
                    emit(c, minst_make_3(mopi, pw, loc, mop_vreg_def(dst),
                        mop_vreg_use(mat_op(c, &inst->operands[0], loc)), mop_imm(imm)));
                    break;
                }
            } else if (inst->operands[0].kind == PIR_OPER_IMM_INT) {
                int64_t imm = is_64 ? (int64_t)pir_isel_eval_imm_u64(&inst->operands[0])
                                    : (int64_t)(int32_t)pir_isel_eval_imm_u32(&inst->operands[0]);
                if (sparc_fits_simm13(imm)) {
                    emit(c, minst_make_3(mopi, pw, loc, mop_vreg_def(dst),
                        mop_vreg_use(mat_op(c, &inst->operands[1], loc)), mop_imm(imm)));
                    break;
                }
            }
            MVReg lhs = mat_op(c, &inst->operands[0], loc);
            MVReg rhs = mat_op(c, &inst->operands[1], loc);
            emit(c, minst_make_3(mop, pw, loc, mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(rhs)));
            break;
        }

        case PIR_OP_SHL: case PIR_OP_SHR: case PIR_OP_SAR: {
            bool is_shl = (inst->op == PIR_OP_SHL);
            bool is_sar = (inst->op == PIR_OP_SAR);
            bool is_32  = is_64 && (w == 4u);
            uint32_t bits = (uint32_t)w * 8u;
            MVReg lhs = (is_shl || is_32) ? mat_op(c, &inst->operands[0], loc)
                                          : mat_ext(c, &inst->operands[0], w, is_sar, loc);
            if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                uint64_t raw = is_64 ? pir_isel_eval_imm_u64(&inst->operands[1])
                                     : (uint64_t)pir_isel_eval_imm_u32(&inst->operands[1]);
                if (is_64) {
                    if (w == 1u) raw &= 0xFFu;
                    else if (w == 2u) raw &= 0xFFFFu;
                    else if (w == 4u) raw &= 0xFFFFFFFFu;
                }
                if ((inst->flags & PIR_FLAG_TRAP) != 0u && raw >= bits) {
                    emit(c, minst_make(MI_T2_TRAP, pw, loc));
                    emit_li(c, dst, 0u, loc);
                    break;
                }
                uint32_t sh = (uint32_t)(raw & (uint64_t)(bits - 1u));
                if (sh == 0u && (is_shl || !is_32)) {
                    emit_copy(c, dst, lhs, pw, loc);
                } else {
                    MOpcode sop = is_shl ? MI_T2_SHLI : is_sar ? MI_T2_ASRI : MI_T2_LSRI;
                    uint8_t sw  = (!is_shl && is_32) ? 4u : pw;
                    emit(c, minst_make_3(sop, sw, loc, mop_vreg_def(dst), mop_vreg_use(lhs), mop_imm((int64_t)sh)));
                }
            } else {
                MVReg rhs = (!is_64 || (inst->flags & PIR_FLAG_TRAP) != 0u)
                          ? mat_ext(c, &inst->operands[1], w, false, loc)
                          : mat_op(c, &inst->operands[1], loc);
                if ((inst->flags & PIR_FLAG_TRAP) != 0u) {
                    emit_trap_if_cmpi(c, MCOND_CS, rhs, (int64_t)bits, loc);
                }
                MVReg cnt = rhs;
                if (w < 4u) {
                    cnt = new_gp(c);
                    emit(c, minst_make_3(MI_T2_ANDI, pw, loc,
                        mop_vreg_def(cnt), mop_vreg_use(rhs), mop_imm((int64_t)(bits - 1u))));
                }
                MOpcode sop = is_shl ? MI_T2_SHL : is_sar ? MI_T2_ASR : MI_T2_LSR;
                emit(c, minst_make_3(sop, is_32 ? 4u : pw, loc,
                    mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(cnt)));
            }
            break;
        }

        case PIR_OP_CMP_EQ:   case PIR_OP_CMP_NE:
        case PIR_OP_CMP_LT_S: case PIR_OP_CMP_LE_S: case PIR_OP_CMP_GT_S: case PIR_OP_CMP_GE_S:
        case PIR_OP_CMP_LT_U: case PIR_OP_CMP_LE_U: case PIR_OP_CMP_GT_U: case PIR_OP_CMP_GE_U: {
            uint8_t cw    = sparc_val_width(inst->operands[0].type, is_64);
            bool    is_32 = is_64 && (cw == 4u);
            uint8_t cmp_w = is_32 ? 4u : pw;
            bool    is_s  = (inst->op == PIR_OP_CMP_LT_S || inst->op == PIR_OP_CMP_LE_S ||
                             inst->op == PIR_OP_CMP_GT_S || inst->op == PIR_OP_CMP_GE_S);
            bool    imm_s = is_s || (is_32 && (inst->op == PIR_OP_CMP_EQ || inst->op == PIR_OP_CMP_NE));
            MCond   cc    = pir_isel_icmp_to_mcond(inst->op);
            if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                int64_t imm = sparc_ext_imm(&inst->operands[1], cw, imm_s, is_64);
                if (sparc_fits_simm13(imm)) {
                    MVReg a = is_32 ? mat_op(c, &inst->operands[0], loc)
                                    : mat_ext(c, &inst->operands[0], cw, is_s, loc);
                    emit(c, minst_make_4(MI_T2_CMPI_SET, cmp_w, loc,
                        mop_vreg_def(dst), mop_vreg_use(a), mop_imm(imm), mop_cond(cc)));
                    break;
                }
            } else if (inst->operands[0].kind == PIR_OPER_IMM_INT) {
                int64_t imm = sparc_ext_imm(&inst->operands[0], cw, imm_s, is_64);
                if (sparc_fits_simm13(imm)) {
                    MVReg b = is_32 ? mat_op(c, &inst->operands[1], loc)
                                    : mat_ext(c, &inst->operands[1], cw, is_s, loc);
                    emit(c, minst_make_4(MI_T2_CMPI_SET, cmp_w, loc,
                        mop_vreg_def(dst), mop_vreg_use(b), mop_imm(imm), mop_cond(sparc_swap_cond(cc))));
                    break;
                }
            }
            MVReg a = is_32 ? mat_op(c, &inst->operands[0], loc) : mat_ext(c, &inst->operands[0], cw, is_s, loc);
            MVReg b = is_32 ? mat_op(c, &inst->operands[1], loc) : mat_ext(c, &inst->operands[1], cw, is_s, loc);
            emit(c, minst_make_4(MI_T2_CMP_SET, cmp_w, loc,
                mop_vreg_def(dst), mop_vreg_use(a), mop_vreg_use(b), mop_cond(cc)));
            break;
        }

        case PIR_OP_FADD: case PIR_OP_FSUB: case PIR_OP_FMUL: case PIR_OP_FDIV: {
            MOpcode fop = (inst->op == PIR_OP_FADD) ? MI_T2_FADD
                        : (inst->op == PIR_OP_FSUB) ? MI_T2_FSUB
                        : (inst->op == PIR_OP_FMUL) ? MI_T2_FMUL : MI_T2_FDIV;
            MVReg a = mat_op(c, &inst->operands[0], loc);
            MVReg b = mat_op(c, &inst->operands[1], loc);
            emit(c, minst_make_3(fop, w, loc, mop_vreg_def(dst), mop_vreg_use(a), mop_vreg_use(b)));
            break;
        }

        case PIR_OP_FNEG: case PIR_OP_FABS: case PIR_OP_FSQRT: {
            MOpcode fop = (inst->op == PIR_OP_FNEG) ? MI_T2_FNEG
                        : (inst->op == PIR_OP_FABS) ? MI_T2_FABS : MI_T2_FSQRT;
            emit(c, minst_make_2(fop, w, loc, mop_vreg_def(dst), mop_vreg_use(mat_op(c, &inst->operands[0], loc))));
            break;
        }

        case PIR_OP_FCMP_OEQ: case PIR_OP_FCMP_ONE:
        case PIR_OP_FCMP_OLT: case PIR_OP_FCMP_OLE:
        case PIR_OP_FCMP_OGT: case PIR_OP_FCMP_OGE:
        case PIR_OP_FCMP_UEQ: case PIR_OP_FCMP_UNE:
        case PIR_OP_FCMP_ULT: case PIR_OP_FCMP_ULE:
        case PIR_OP_FCMP_UGT: case PIR_OP_FCMP_UGE: {
            MVReg a = mat_op(c, &inst->operands[0], loc);
            MVReg b = mat_op(c, &inst->operands[1], loc);
            uint32_t unord = 0u;
            MCond mc = pir_isel_fcmp_to_mcond(inst->op, &unord);
            MInst fc = minst_make_4(MI_T2_FCMP_SET, sparc_val_width(inst->operands[0].type, is_64), loc,
                mop_vreg_def(dst), mop_vreg_use(a), mop_vreg_use(b), mop_cond(mc));
            fc.aux_id = unord;
            emit(c, fc);
            break;
        }

        case PIR_OP_TRUNC: {
            bool elide = (!is_64 && c->ext_elided && c->ext_elided[iid]) ||
                         (is_64 && (w == 1u || w == 2u) && c->ia.demanded &&
                          pir_isel_demanded_within_bytes(c->ia.demanded, c->ia.nv,
                                                         sparc_ia_canon(c, inst->results[0]), w));
            if (elide) {
                emit_copy(c, dst, mat_op(c, &inst->operands[0], loc), pw, loc);
            } else {
                emit_copy(c, dst, mat_ext(c, &inst->operands[0], w, false, loc), pw, loc);
            }
            break;
        }

        case PIR_OP_ZEXT: case PIR_OP_SEXT: {
            if (!is_64 && c->ext_elided && c->ext_elided[iid]) {
                emit_copy(c, dst, mat_op(c, &inst->operands[0], loc), 4u, loc);
                break;
            }
            uint8_t sw = sparc_val_width(inst->operands[0].type, is_64);
            emit_copy(c, dst, mat_ext(c, &inst->operands[0], sw, inst->op == PIR_OP_SEXT, loc), pw, loc);
            break;
        }

        case PIR_OP_FPEXT: case PIR_OP_FPTRUNC: {
            MInst m = minst_make_2(MI_T2_FCVT_F2F, w, loc,
                mop_vreg_def(dst), mop_vreg_use(mat_op(c, &inst->operands[0], loc)));
            m.aux_width = sparc_val_width(inst->operands[0].type, is_64);
            emit(c, m);
            break;
        }

        case PIR_OP_SITOFP: case PIR_OP_UITOFP: {
            bool is_s = (inst->op == PIR_OP_SITOFP);
            uint8_t sw = sparc_val_width(inst->operands[0].type, is_64);
            MVReg src = mat_ext(c, &inst->operands[0], sw, is_s, loc);
            MInst m = minst_make_2(MI_T2_FCVT_I2F, w, loc, mop_vreg_def(dst), mop_vreg_use(src));
            m.is_signed = is_s;
            m.aux_width = pw;
            emit(c, m);
            break;
        }

        case PIR_OP_FPTOSI: case PIR_OP_FPTOUI: {
            MInst m = minst_make_2(MI_T2_FCVT_F2I, w, loc,
                mop_vreg_def(dst), mop_vreg_use(mat_op(c, &inst->operands[0], loc)));
            m.is_signed = (inst->op == PIR_OP_FPTOSI);
            m.aux_width = sparc_val_width(inst->operands[0].type, is_64);
            m.aux_id    = (uint32_t)pir_isel_fptoi_mode(inst->flags);
            emit(c, m);
            break;
        }

        case PIR_OP_PTRTOINT: case PIR_OP_INTTOPTR: case PIR_OP_ADDRSPACECAST: {
            uint8_t sw = sparc_val_width(inst->operands[0].type, is_64);
            MVReg a = (is_64 && inst->op == PIR_OP_INTTOPTR && sw < 8u)
                    ? mat_ext(c, &inst->operands[0], sw, false, loc)
                    : mat_op(c, &inst->operands[0], loc);
            emit_copy(c, dst, a, pw, loc);
            break;
        }

        case PIR_OP_BITCAST: {
            MVReg a = mat_op(c, &inst->operands[0], loc);
            bool dst_fp = pir_isel_is_fp_type(inst->ty);
            bool src_fp = pir_isel_is_fp_type(inst->operands[0].type);
            if (dst_fp && !src_fp) {
                emit(c, minst_make_2(MI_T2_VMOV_G2S, is_64 ? w : 4u, loc, mop_vreg_def(dst), mop_vreg_use(a)));
            } else if (!dst_fp && src_fp) {
                uint8_t sw = is_64 ? sparc_val_width(inst->operands[0].type, true) : 4u;
                emit(c, minst_make_2(MI_T2_VMOV_S2G, sw, loc, mop_vreg_def(dst), mop_vreg_use(a)));
            } else {
                emit_copy(c, dst, a, dst_fp ? w : pw, loc);
            }
            break;
        }

        case PIR_OP_SELECT: {
            if (!is_64 && !pir_isel_is_fp_type(inst->ty) && inst->results[0] != PIR_INVALID_ID) {
                uint32_t blk_id = c->val_def_blk[inst->results[0]];
                PirOperand src_op = {0}, c_op = {0};
                uint32_t bit = 0u, fv_imm = 0u;
                bool is_bt_xor  = sparc32_match_xor_select(c, blk_id, inst, NULL, &c_op);
                bool is_bt_zero = (!is_bt_xor && sparc32_eval_const_u32(c, &inst->operands[2], &fv_imm) && fv_imm == 0u);
                if ((is_bt_xor || is_bt_zero) &&
                    sparc32_match_bittest_select(c, blk_id, inst, NULL, NULL, &src_op, &bit)) {
                    MVReg src = mat_op(c, &src_op, loc);
                    MVReg mask = new_gp(c);
                    if (bit == 31u) {
                        emit(c, minst_make_3(MI_T2_ASRI, 4u, loc, mop_vreg_def(mask), mop_vreg_use(src), mop_imm(31)));
                    } else {
                        MVReg sh = new_gp(c);
                        emit(c, minst_make_3(MI_T2_SHLI, 4u, loc, mop_vreg_def(sh), mop_vreg_use(src), mop_imm((int64_t)(31u - bit))));
                        emit(c, minst_make_3(MI_T2_ASRI, 4u, loc, mop_vreg_def(mask), mop_vreg_use(sh), mop_imm(31)));
                    }
                    if (is_bt_xor) {
                        MVReg masked = new_gp(c);
                        uint32_t cv = 0u;
                        if (sparc32_eval_const_u32(c, &c_op, &cv) && sparc_fits_simm13((int32_t)cv)) {
                            emit(c, minst_make_3(MI_T2_ANDI, 4u, loc, mop_vreg_def(masked), mop_vreg_use(mask), mop_imm((int64_t)(int32_t)cv)));
                        } else {
                            emit(c, minst_make_3(MI_T2_AND, 4u, loc, mop_vreg_def(masked), mop_vreg_use(mask), mop_vreg_use(mat_op(c, &c_op, loc))));
                        }
                        emit(c, minst_make_3(MI_T2_XOR, 4u, loc, mop_vreg_def(dst),
                            mop_vreg_use(mat_op(c, &inst->operands[2], loc)), mop_vreg_use(masked)));
                    } else {
                        uint32_t tv_c = 0u;
                        if (sparc32_eval_const_u32(c, &inst->operands[1], &tv_c) && sparc_fits_simm13((int32_t)tv_c)) {
                            emit(c, minst_make_3(MI_T2_ANDI, 4u, loc, mop_vreg_def(dst), mop_vreg_use(mask), mop_imm((int64_t)(int32_t)tv_c)));
                        } else {
                            emit(c, minst_make_3(MI_T2_AND, 4u, loc, mop_vreg_def(dst), mop_vreg_use(mask),
                                mop_vreg_use(mat_op(c, &inst->operands[1], loc))));
                        }
                    }
                    break;
                }
            }
            if (c->is_fusion_root && c->is_fusion_root[iid] && inst->operands[0].kind == PIR_OPER_VAL) {
                PirValueId cv = is_64 ? sparc_ia_canon(c, inst->operands[0].u.val) : inst->operands[0].u.val;
                const PirInst *cmp = &c->fn->insts.data[c->val_def_inst[cv]];
                uint8_t cw    = sparc_val_width(cmp->operands[0].type, is_64);
                bool    is_32 = is_64 && (cw == 4u);
                bool    is_s  = (cmp->op == PIR_OP_CMP_LT_S || cmp->op == PIR_OP_CMP_LE_S ||
                                 cmp->op == PIR_OP_CMP_GT_S || cmp->op == PIR_OP_CMP_GE_S);
                bool    imm_s = is_s || (is_32 && (cmp->op == PIR_OP_CMP_EQ || cmp->op == PIR_OP_CMP_NE));
                MCond   cc    = pir_isel_icmp_to_mcond(cmp->op);
                bool op1_imm = (cmp->operands[1].kind == PIR_OPER_IMM_INT &&
                                sparc_fits_simm13(sparc_ext_imm(&cmp->operands[1], cw, imm_s, is_64)));
                bool op0_imm = (!op1_imm && cmp->operands[0].kind == PIR_OPER_IMM_INT &&
                                sparc_fits_simm13(sparc_ext_imm(&cmp->operands[0], cw, imm_s, is_64)));
                MVReg lhs;
                MOperand rop;
                if (op1_imm) {
                    lhs = is_32 ? mat_op(c, &cmp->operands[0], loc) : mat_ext(c, &cmp->operands[0], cw, is_s, loc);
                    rop = mop_imm(sparc_ext_imm(&cmp->operands[1], cw, imm_s, is_64));
                } else if (op0_imm) {
                    lhs = is_32 ? mat_op(c, &cmp->operands[1], loc) : mat_ext(c, &cmp->operands[1], cw, is_s, loc);
                    rop = mop_imm(sparc_ext_imm(&cmp->operands[0], cw, imm_s, is_64));
                    cc  = sparc_swap_cond(cc);
                } else {
                    lhs = is_32 ? mat_op(c, &cmp->operands[0], loc) : mat_ext(c, &cmp->operands[0], cw, is_s, loc);
                    rop = mop_vreg_use(is_32 ? mat_op(c, &cmp->operands[1], loc) : mat_ext(c, &cmp->operands[1], cw, is_s, loc));
                }
                MOperand sel_ops[2];
                for (uint32_t si = 0u; si < 2u; ++si) {
                    const PirOperand *so = &inst->operands[1u + si];
                    if (so->kind == PIR_OPER_IMM_INT) {
                        int64_t sv = is_64 ? (int64_t)pir_isel_eval_imm_u64(so)
                                           : (int64_t)(int32_t)pir_isel_eval_imm_u32(so);
                        if (is_64 ? sparc_fits_simm11(sv) : sparc_fits_simm13(sv)) {
                            sel_ops[si] = mop_imm(sv);
                            continue;
                        }
                    }
                    sel_ops[si] = mop_vreg_use(mat_op(c, so, loc));
                }
                MInst cs = minst_make(MI_T2_CMP_SELECT, is_32 ? 4u : pw, loc);
                cs.aux_id   = (uint32_t)cc;
                cs.op_count = 5u;
                cs.ops[0]   = mop_vreg_def(dst);
                cs.ops[1]   = mop_vreg_use(lhs);
                cs.ops[2]   = rop;
                cs.ops[3]   = sel_ops[0];
                cs.ops[4]   = sel_ops[1];
                emit(c, cs);
                break;
            }
            MVReg cond = is_64 ? mat_op(c, &inst->operands[0], loc)
                               : mat_ext(c, &inst->operands[0], sparc_val_width(inst->operands[0].type, false), false, loc);
            MVReg tv   = mat_op(c, &inst->operands[1], loc);
            MVReg fv   = mat_op(c, &inst->operands[2], loc);
            bool  fp   = pir_isel_is_fp_type(inst->ty);
            emit(c, minst_make_4(fp ? MI_T2_FSELECT : MI_T2_SELECT, fp ? w : pw, loc,
                mop_vreg_def(dst), mop_vreg_use(cond), mop_vreg_use(tv), mop_vreg_use(fv)));
            break;
        }

        case PIR_OP_FENCE:
            emit(c, minst_make(MI_T2_DMB, is_64 ? 0u : 4u, loc));
            break;

        case PIR_OP_ATOMIC_LOAD: {
            MVReg ptr = mat_op(c, &inst->operands[0], loc);
            if (is_64) {
                MInst ld = minst_make_3(MI_T2_LD, w, loc, mop_vreg_def(dst), mop_vreg_use(ptr), mop_imm(0));
                ld.is_signed = false;
                ld.aux_width = w;
                emit(c, ld);
                emit(c, minst_make(MI_T2_DMB, 0u, loc));
            } else {
                emit(c, minst_make_2(MI_T2_ATOMIC_LD, w, loc, mop_vreg_def(dst), mop_vreg_use(ptr)));
            }
            break;
        }

        case PIR_OP_ATOMIC_STORE: {
            uint8_t sw = sparc_val_width(inst->operands[0].type, is_64);
            MVReg val = mat_op(c, &inst->operands[0], loc);
            MVReg ptr = mat_op(c, &inst->operands[1], loc);
            if (is_64) {
                emit(c, minst_make(MI_T2_DMB, 0u, loc));
                MInst st = minst_make_3(MI_T2_ST, sw, loc, mop_vreg_use(val), mop_vreg_use(ptr), mop_imm(0));
                st.aux_width = sw;
                emit(c, st);
                emit(c, minst_make(MI_T2_DMB, 0u, loc));
            } else {
                emit(c, minst_make_2(MI_T2_ATOMIC_ST, sw, loc, mop_vreg_use(val), mop_vreg_use(ptr)));
            }
            break;
        }

        case PIR_OP_ATOMIC_RMW: {
            MVReg ptr = mat_op(c, &inst->operands[0], loc);
            MVReg val = mat_op(c, &inst->operands[1], loc);
            MInst rmw = minst_make_3(MI_T2_ATOMIC_RMW, w, loc,
                mop_vreg_def(dst), mop_vreg_use(ptr), mop_vreg_use(val));
            rmw.aux_id = (uint32_t)inst->rmw_op;
            emit(c, rmw);
            break;
        }

        case PIR_OP_ATOMIC_CMPXCHG: {
            MVReg ptr = mat_op(c, &inst->operands[0], loc);
            MVReg exp = mat_op(c, &inst->operands[1], loc);
            MVReg des = mat_op(c, &inst->operands[2], loc);
            MInst cas = minst_make(MI_T2_ATOMIC_CAS, w, loc);
            cas.op_count = 5u;
            cas.ops[0] = mop_vreg_def(c->val_vreg[inst->results[0]]);
            cas.ops[1] = mop_vreg_def(c->val_vreg[inst->results[1]]);
            cas.ops[2] = mop_vreg_use(ptr);
            cas.ops[3] = mop_vreg_use(exp);
            cas.ops[4] = mop_vreg_use(des);
            emit(c, cas);
            break;
        }

        case PIR_OP_CALL:
        case PIR_OP_CALL_INDIRECT:
            if (is_64) isel_call_64(c, inst, loc);
            else       isel_call_32(c, inst, loc);
            break;

        case PIR_OP_MEMCPY: case PIR_OP_MEMMOVE: case PIR_OP_MEMSET: {
            if (!is_64) {
                pir_diag_error(c->diag, inst->src_line, 0u,
                               "sparc32 backend: unexpected non-LIR opcode %u", (unsigned)inst->op);
                c->ok = false;
                break;
            }
            c->mf->has_calls = true;
            MVReg r0 = mat_op(c, &inst->operands[0], loc);
            MVReg r1 = mat_op(c, &inst->operands[1], loc);
            MVReg r2 = mat_op(c, &inst->operands[2], loc);
            emit_copy_v2p(c, SPARC_O(0u), r0, 8u, loc);
            emit_copy_v2p(c, SPARC_O(1u), r1, 8u, loc);
            emit_copy_v2p(c, SPARC_O(2u), r2, 8u, loc);
            const char *nm = (inst->op == PIR_OP_MEMCPY) ? "memcpy"
                           : (inst->op == PIR_OP_MEMMOVE) ? "memmove" : "memset";
            MInst cl = minst_make_1(MI_T2_CALL, 8u, loc, mop_sym(nm, 0, true, false, false));
            cl.is_call = true;
            emit(c, cl);
            break;
        }

        case PIR_OP_VA_START:
            emit(c, minst_make_1(MI_VA_START, pw, loc, mop_vreg_use(mat_op(c, &inst->operands[0], loc))));
            break;

        case PIR_OP_VA_END:
            if (!is_64) {
                pir_diag_error(c->diag, inst->src_line, 0u,
                               "sparc32 backend: unexpected non-LIR opcode %u", (unsigned)inst->op);
                c->ok = false;
            }
            break;

        case PIR_OP_VA_COPY: {
            if (!is_64) {
                pir_diag_error(c->diag, inst->src_line, 0u,
                               "sparc32 backend: unexpected non-LIR opcode %u", (unsigned)inst->op);
                c->ok = false;
                break;
            }
            MVReg dstp = mat_op(c, &inst->operands[0], loc);
            MVReg srcp = mat_op(c, &inst->operands[1], loc);
            MVReg tmp  = new_gp(c);
            emit(c, minst_make_3(MI_T2_LD, 8u, loc, mop_vreg_def(tmp), mop_vreg_use(srcp), mop_imm(0)));
            emit(c, minst_make_3(MI_T2_ST, 8u, loc, mop_vreg_use(tmp), mop_vreg_use(dstp), mop_imm(0)));
            break;
        }

        case PIR_OP_JMP: {
            emit_branch_pcopy(c, &inst->targets[0], loc);
            uint32_t dst_mb = c->blk_map[inst->targets[0].target];
            emit(c, minst_make_1(MI_T2_B, pw, loc, mop_block(dst_mb)));
            mfunc_add_edge(c->mf, c->cur_mblk, dst_mb);
            break;
        }

        case PIR_OP_BR: {
            uint32_t t_mb = resolve_edge_target(c, &inst->targets[0], loc);
            uint32_t f_mb = resolve_edge_target(c, &inst->targets[1], loc);

            if (c->is_fusion_root && c->is_fusion_root[iid] && inst->operands[0].kind == PIR_OPER_VAL) {
                PirValueId cv = is_64 ? sparc_ia_canon(c, inst->operands[0].u.val) : inst->operands[0].u.val;
                const PirInst *cmp = &c->fn->insts.data[c->val_def_inst[cv]];
                if (cmp->op >= PIR_OP_CMP_EQ && cmp->op <= PIR_OP_CMP_GE_U) {
                    uint8_t cw    = sparc_val_width(cmp->operands[0].type, is_64);
                    bool    is_32 = is_64 && (cw == 4u);
                    uint8_t cmp_w = is_32 ? 4u : pw;
                    bool    is_s  = (cmp->op == PIR_OP_CMP_LT_S || cmp->op == PIR_OP_CMP_LE_S ||
                                     cmp->op == PIR_OP_CMP_GT_S || cmp->op == PIR_OP_CMP_GE_S);
                    bool    imm_s = is_s || (is_32 && (cmp->op == PIR_OP_CMP_EQ || cmp->op == PIR_OP_CMP_NE));
                    MCond   cc    = pir_isel_icmp_to_mcond(cmp->op);
                    bool    emitted = false;
                    if (cmp->operands[1].kind == PIR_OPER_IMM_INT) {
                        int64_t imm = sparc_ext_imm(&cmp->operands[1], cw, imm_s, is_64);
                        if (sparc_fits_simm13(imm)) {
                            MVReg a = is_32 ? mat_op(c, &cmp->operands[0], loc) : mat_ext(c, &cmp->operands[0], cw, is_s, loc);
                            if (imm == 0 && (cmp->op == PIR_OP_CMP_EQ || cmp->op == PIR_OP_CMP_NE)) {
                                emit(c, minst_make_2(cmp->op == PIR_OP_CMP_EQ ? MI_T2_BR_Z : MI_T2_BR_NZ,
                                    cmp_w, loc, mop_vreg_use(a), mop_block(t_mb)));
                            } else {
                                emit(c, minst_make_4(MI_T2_BCI, cmp_w, loc,
                                    mop_vreg_use(a), mop_imm(imm), mop_cond(cc), mop_block(t_mb)));
                            }
                            emitted = true;
                        }
                    } else if (cmp->operands[0].kind == PIR_OPER_IMM_INT) {
                        int64_t imm = sparc_ext_imm(&cmp->operands[0], cw, imm_s, is_64);
                        if (sparc_fits_simm13(imm)) {
                            MVReg b = is_32 ? mat_op(c, &cmp->operands[1], loc) : mat_ext(c, &cmp->operands[1], cw, is_s, loc);
                            if (imm == 0 && (cmp->op == PIR_OP_CMP_EQ || cmp->op == PIR_OP_CMP_NE)) {
                                emit(c, minst_make_2(cmp->op == PIR_OP_CMP_EQ ? MI_T2_BR_Z : MI_T2_BR_NZ,
                                    cmp_w, loc, mop_vreg_use(b), mop_block(t_mb)));
                            } else {
                                emit(c, minst_make_4(MI_T2_BCI, cmp_w, loc,
                                    mop_vreg_use(b), mop_imm(imm), mop_cond(sparc_swap_cond(cc)), mop_block(t_mb)));
                            }
                            emitted = true;
                        }
                    }
                    if (!emitted) {
                        MVReg a = is_32 ? mat_op(c, &cmp->operands[0], loc) : mat_ext(c, &cmp->operands[0], cw, is_s, loc);
                        MVReg b = is_32 ? mat_op(c, &cmp->operands[1], loc) : mat_ext(c, &cmp->operands[1], cw, is_s, loc);
                        emit(c, minst_make_4(MI_T2_BC, cmp_w, loc,
                            mop_vreg_use(a), mop_vreg_use(b), mop_cond(cc), mop_block(t_mb)));
                    }
                    emit(c, minst_make_1(MI_T2_B, pw, loc, mop_block(f_mb)));
                    mfunc_add_edge(c->mf, c->cur_mblk, t_mb);
                    mfunc_add_edge(c->mf, c->cur_mblk, f_mb);
                    break;
                }
                if (cmp->op >= PIR_OP_FCMP_OEQ && cmp->op <= PIR_OP_FCMP_UGE) {
                    MVReg a = mat_op(c, &cmp->operands[0], loc);
                    MVReg b = mat_op(c, &cmp->operands[1], loc);
                    uint32_t unord = 0u;
                    MCond mc = pir_isel_fcmp_to_mcond(cmp->op, &unord);
                    MInst fbc = minst_make_4(MI_T2_FBC, sparc_val_width(cmp->operands[0].type, is_64), loc,
                        mop_vreg_use(a), mop_vreg_use(b), mop_cond(mc), mop_block(t_mb));
                    fbc.aux_id = unord;
                    emit(c, fbc);
                    emit(c, minst_make_1(MI_T2_B, pw, loc, mop_block(f_mb)));
                    mfunc_add_edge(c->mf, c->cur_mblk, t_mb);
                    mfunc_add_edge(c->mf, c->cur_mblk, f_mb);
                    break;
                }
            }

            uint8_t cw = sparc_val_width(inst->operands[0].type, is_64);
            MVReg cond = mat_ext(c, &inst->operands[0], cw, false, loc);
            emit(c, minst_make_2(MI_T2_BR_NZ, pw, loc, mop_vreg_use(cond), mop_block(t_mb)));
            emit(c, minst_make_1(MI_T2_B, pw, loc, mop_block(f_mb)));
            mfunc_add_edge(c->mf, c->cur_mblk, t_mb);
            mfunc_add_edge(c->mf, c->cur_mblk, f_mb);
            break;
        }

        case PIR_OP_SWITCH: {
            uint8_t cw      = sparc_val_width(inst->operands[0].type, is_64);
            uint32_t def_mb = resolve_edge_target(c, &inst->targets[0], loc);
            uint32_t nc     = inst->switch_case_count;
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
                if (plan.min_val == 0) emit_copy(c, idx, val, pw, loc);
                else emit(c, minst_make_3(MI_T2_ADDI, pw, loc, mop_vreg_def(idx), mop_vreg_use(val), mop_imm(-plan.min_val)));

                if (sparc_fits_simm13((int64_t)plan.span)) {
                    emit(c, minst_make_4(MI_T2_BCI, pw, loc,
                        mop_vreg_use(idx), mop_imm((int64_t)plan.span), mop_cond(MCOND_CS), mop_block(def_mb)));
                } else {
                    MVReg lim = new_gp(c); emit_li(c, lim, plan.span, loc);
                    emit(c, minst_make_4(MI_T2_BC, pw, loc,
                        mop_vreg_use(idx), mop_vreg_use(lim), mop_cond(MCOND_CS), mop_block(def_mb)));
                }
                emit(c, minst_make_2(MI_T2_SWITCH_TBL, pw, loc, mop_vreg_use(idx), mop_jtable(jtid)));
                mfunc_add_edge(c->mf, c->cur_mblk, def_mb);
                const MJTable *jt = &c->mf->jtables.data[jtid];
                for (uint32_t e = 0u; e < jt->num_entries; ++e) mfunc_add_edge(c->mf, c->cur_mblk, jt->targets[e]);
            } else {
                for (uint32_t k = 0u; k < nc; ++k) {
                    uint32_t tgt_mb = resolve_edge_target(c, &inst->switch_cases[k].target, loc);
                    uint64_t rk  = pir_isel_switch_case_u64(&inst->switch_cases[k], inst->ty);
                    int64_t  srk = is_64 ? (int64_t)rk : (int64_t)(int32_t)(uint32_t)rk;
                    if (sparc_fits_simm13(srk)) {
                        emit(c, minst_make_4(MI_T2_BCI, pw, loc,
                            mop_vreg_use(val), mop_imm(srk), mop_cond(MCOND_EQ), mop_block(tgt_mb)));
                    } else {
                        MVReg kv_r = new_gp(c); emit_li(c, kv_r, is_64 ? rk : (uint64_t)(uint32_t)rk, loc);
                        emit(c, minst_make_4(MI_T2_BC, pw, loc,
                            mop_vreg_use(val), mop_vreg_use(kv_r), mop_cond(MCOND_EQ), mop_block(tgt_mb)));
                    }
                    mfunc_add_edge(c->mf, c->cur_mblk, tgt_mb);
                }
                emit(c, minst_make_1(MI_T2_B, pw, loc, mop_block(def_mb)));
                mfunc_add_edge(c->mf, c->cur_mblk, def_mb);
            }
            break;
        }

        case PIR_OP_RET: {
            MInst rt = minst_make(MI_T2_RET, pw, loc);
            if (!is_64 && c->fn->cabi_ret.kind == PIR_CABI_RET_SRET_X8 && c->sret_ptr_vreg != MVREG_NONE) {
                emit_copy_v2p(c, SPARC_I0, c->sret_ptr_vreg, 4u, loc);
                rt.aux_id = 1u;
            } else if (inst->operand_count >= 2u) {
                if (!is_64) {
                    uint32_t rc = inst->operand_count > 2u ? 2u : inst->operand_count;
                    MVReg rvs[2] = { MVREG_NONE, MVREG_NONE };
                    for (uint32_t k = 0u; k < rc; ++k) rvs[k] = mat_op(c, &inst->operands[k], loc);
                    for (uint32_t k = 0u; k < rc; ++k) emit_copy_v2p(c, SPARC_I(k), rvs[k], 4u, loc);
                } else {
                    uint32_t rc = inst->operand_count > 8u ? 8u : inst->operand_count;
                    uint64_t offs[8], off = 0u;
                    PirType rts[8];
                    uint8_t rws[8];
                    MVReg rvs[8];
                    MVReg gp_slots[4] = { MVREG_NONE, MVREG_NONE, MVREG_NONE, MVREG_NONE };
                    for (uint32_t k = 0u; k < rc; ++k) {
                        PirType rtk = pir_fn_ret_type(c->fn, k);
                        uint8_t rw  = sparc_val_width(rtk, true);
                        if (rw == 0u) rw = 8u;
                        off = (off + (uint64_t)rw - 1u) & ~((uint64_t)rw - 1u);
                        offs[k] = off; rts[k] = rtk; rws[k] = rw;
                        MVReg rv = mat_op(c, &inst->operands[k], loc);
                        if (!pir_isel_is_fp_type(rtk)) {
                            uint32_t gslot = (uint32_t)(off / 8u);
                            if (rw == 4u && (off % 8u) == 0u) {
                                MVReg shv = new_gp(c);
                                emit(c, minst_make_3(MI_T2_SHLI, 8u, loc, mop_vreg_def(shv), mop_vreg_use(rv), mop_imm(32)));
                                rv = shv;
                            }
                            if (gslot < 4u) {
                                if (gp_slots[gslot] != MVREG_NONE) {
                                    MVReg lo = rv;
                                    if (rw < 8u) { lo = new_gp(c); emit_ext(c, lo, rv, rw, false, loc); }
                                    MVReg merged = new_gp(c);
                                    emit(c, minst_make_3(MI_T2_OR, 8u, loc,
                                        mop_vreg_def(merged), mop_vreg_use(gp_slots[gslot]), mop_vreg_use(lo)));
                                    gp_slots[gslot] = merged;
                                } else {
                                    gp_slots[gslot] = rv;
                                }
                            }
                        }
                        rvs[k] = rv;
                        off += (uint64_t)rw;
                    }
                    for (uint32_t k = 0u; k < rc; ++k) {
                        if (pir_isel_is_fp_type(rts[k])) {
                            emit_copy_v2p(c, SPARC_F((uint32_t)(offs[k] / 4u)), rvs[k], rws[k], loc);
                        }
                    }
                    for (uint32_t s = 0u; s < 4u; ++s) {
                        if (gp_slots[s] != MVREG_NONE) emit_copy_v2p(c, SPARC_I(s), gp_slots[s], 8u, loc);
                    }
                }
            } else if (inst->operand_count > 0u) {
                PirType rty = c->fn->ret_type;
                if (pir_isel_is_fp_type(rty)) {
                    emit_copy_v2p(c, SPARC_F(0u), mat_op(c, &inst->operands[0], loc),
                                  sparc_val_width(rty, is_64), loc);
                } else {
                    uint8_t rw = sparc_val_width(rty, is_64);
                    bool need_ext = (c->fn->attrs & (PIR_FATTR_RET_SIGNEXT | PIR_FATTR_RET_ZEROEXT)) != 0u &&
                                    (is_64 ? (rw < 8u)
                                           : (rty.kind == PIR_TYPE_SCALAR &&
                                              (rty.u.scalar == PIR_SCALAR_I8 || rty.u.scalar == PIR_SCALAR_I16)));
                    MVReg v = need_ext
                        ? mat_ext(c, &inst->operands[0], rw, (c->fn->attrs & PIR_FATTR_RET_SIGNEXT) != 0u, loc)
                        : mat_op(c, &inst->operands[0], loc);
                    emit_copy_v2p(c, SPARC_I0, v, pw, loc);
                }
            }
            emit(c, rt);
            break;
        }

        case PIR_OP_DBG_DECLARE:
        case PIR_OP_DBG_VALUE:
            break;

        case PIR_OP_UNREACHABLE:
        case PIR_OP_TRAP:
            emit(c, minst_make(MI_T2_TRAP, pw, loc));
            break;

        /* Legalized / HIR / optional opcodes (never reach LIR on SPARC) */
        case PIR_OP_ADD_CARRY: case PIR_OP_SUB_BORROW:
        case PIR_OP_ADD_OVF_S: case PIR_OP_ADD_OVF_U:
        case PIR_OP_SUB_OVF_S: case PIR_OP_SUB_OVF_U:
        case PIR_OP_MUL_OVF_S: case PIR_OP_MUL_OVF_U:
        case PIR_OP_CLZ: case PIR_OP_CTZ: case PIR_OP_POPCNT: case PIR_OP_BSWAP:
        case PIR_OP_SPLAT: case PIR_OP_EXTRACT: case PIR_OP_INSERT: case PIR_OP_SHUFFLE:
        case PIR_OP_TRAP_IF: case PIR_OP_TAILCALL: case PIR_OP_TAILCALL_INDIRECT:
        case PIR_OP_NEG: case PIR_OP_NOT: case PIR_OP_ABS:
        case PIR_OP_MIN_S: case PIR_OP_MIN_U: case PIR_OP_MAX_S: case PIR_OP_MAX_U:
        case PIR_OP_ADD_SAT_S: case PIR_OP_ADD_SAT_U: case PIR_OP_SUB_SAT_S: case PIR_OP_SUB_SAT_U:
        case PIR_OP_ROTL: case PIR_OP_ROTR: case PIR_OP_BITREV:
        case PIR_OP_FMIN: case PIR_OP_FMAX: case PIR_OP_FMA:
        case PIR_OP_FLOOR: case PIR_OP_CEIL: case PIR_OP_FTRUNC: case PIR_OP_ROUND:
        case PIR_OP_ICVT_S: case PIR_OP_ICVT_U:
        case PIR_OP_ALLOCA:
        case PIR_OP_FIELD_PTR: case PIR_OP_ELEM_PTR:
        case PIR_OP_VA_ARG: case PIR_OP_VA_ARG_BUF:
        case PIR_OP_INVOKE: case PIR_OP_INVOKE_INDIRECT: case PIR_OP_RESUME:
            pir_diag_error(c->diag, inst->src_line, 0u,
                           "%s isel: unexpected non-LIR opcode %u",
                           is_64 ? "sparc64" : "sparc32", (unsigned)inst->op);
            c->ok = false;
            break;
    }
}

/* =========================================================================
 * Pre-RA MIR Loop Strength Reduction (LSR) & Public Entry Points
 * ========================================================================= */

static const PirMirLsr32Ops SPARC32_LSR_OPS = {
    .op_j = MI_T2_B, .op_bcc = MI_T2_BC, .op_bci = MI_T2_BCI,
    .op_br_z = MI_T2_BR_Z, .op_br_nz = MI_T2_BR_NZ, .op_switch_tbl = MI_T2_SWITCH_TBL,
    .op_li = MI_T2_LI, .op_add = MI_T2_ADD, .op_addi = MI_T2_ADDI,
    .op_slli = MI_T2_SHLI, .op_mul = MI_T2_MUL, .op_seqz = MI_NOP, .op_cmpi_set = MI_T2_CMPI_SET,
    .zero_preg = MREG_NONE, .bcc_cond_op = 2u, .bcc_lhs_op = 0u, .bcc_rhs_op = 1u
};

static const PirMirLsr32Ops SPARC64_LSR_OPS = {
    .op_j = MI_T2_B, .op_bcc = MI_T2_BC, .op_bci = MI_T2_BCI,
    .op_br_z = MI_T2_BR_Z, .op_br_nz = MI_T2_BR_NZ, .op_switch_tbl = MI_T2_SWITCH_TBL,
    .op_li = MI_T2_LI, .op_add = MI_T2_ADD, .op_addi = MI_T2_ADDI,
    .op_slli = MI_T2_SHLI, .op_mul = MI_T2_MUL, .op_seqz = MI_NOP, .op_cmpi_set = MI_T2_CMPI_SET,
    .zero_preg = MREG_NONE, .bcc_cond_op = 2u, .bcc_lhs_op = 0u, .bcc_rhs_op = 1u,
    .ptr_width = 8u, .op_cmp = MI_NOP, .op_cmpi = MI_NOP
};

static void sparc32_vreg_spec(PirType ty, MRegClass *out_rc, uint8_t *out_bytes) {
    if (ty.kind == PIR_TYPE_SCALAR && ty.u.scalar == PIR_SCALAR_VOID) {
        *out_rc = MREG_CLASS_GP; *out_bytes = 0u;
    } else if (pir_isel_is_fp_type(ty)) {
        *out_rc = MREG_CLASS_FP; *out_bytes = sparc_val_width(ty, false);
    } else {
        *out_rc = MREG_CLASS_GP; *out_bytes = 4u;
    }
}

static void sparc64_vreg_spec(PirType ty, MRegClass *out_rc, uint8_t *out_bytes) {
    if (pir_isel_is_fp_type(ty)) {
        *out_rc = MREG_CLASS_FP; *out_bytes = sparc_val_width(ty, true);
    } else {
        *out_rc = MREG_CLASS_GP; *out_bytes = 8u;
    }
}

static bool sparc_isel_func(const PirModule *mod, const PirFunction *fn, uint32_t fn_index,
                            const PirTargetSpec *target, MFunc *mf, PirDiag *diag, bool is_64) {
    mfunc_init(mf, fn, fn_index, target);
    SparcISelCtx c;
    memset(&c, 0, sizeof(c));
    c.mod           = mod;
    c.fn            = fn;
    c.target        = target;
    c.mf            = mf;
    c.diag          = diag;
    c.is_64         = is_64;
    c.ptr_w         = is_64 ? 8u : 4u;
    c.ok            = true;
    c.sret_ptr_vreg = MVREG_NONE;

    pir_isel_int_analysis_run(fn, false, &c.ia);

    PirIselFuncMaps maps;
    pir_isel_init_func_maps(mf, fn, is_64 ? sparc64_vreg_spec : sparc32_vreg_spec,
                            true, PIR_ISEL_ALLOCA_BY_VAL, c.ptr_w, &maps);
    c.val_vreg    = maps.val_vreg;
    c.alloca_slot = maps.alloca_slot;
    c.blk_map     = maps.blk_map;
    for (uint32_t v = 0u; v < fn->values.len; ++v) {
        if (c.ia.val_alias && c.ia.val_alias[v] < fn->values.len && c.ia.val_alias[v] != v) {
            c.val_vreg[v] = c.val_vreg[c.ia.val_alias[v]];
        }
    }
    sparc_analyze_fusion(&c);

    c.cur_mblk = c.blk_map[0];
    if (is_64) isel_params_64(&c);
    else       isel_params_32(&c);

    for (uint32_t r = 0u; r < maps.rpo_len && c.ok; ++r) {
        uint32_t pb = maps.blk_order[r];
        c.cur_mblk = c.blk_map[pb];
        const PirBlock *blk = &fn->blocks.data[pb];
        for (uint32_t j = 0u; j < blk->insts.len && c.ok; ++j) {
            PirInstId iid = blk->insts.data[j];
            isel_inst(&c, iid, &fn->insts.data[iid]);
        }
    }

    if (c.ok && (is_64 ? (c.ia.props != NULL) : (c.val_u16_bounded != NULL))) {
        uint32_t init_vregs = mf->vregs.len;
        uint8_t *vreg_u16 = (uint8_t *)calloc((size_t)init_vregs + 1u, sizeof(uint8_t));
        if (!vreg_u16) abort();
        for (uint32_t v = 0u; v < fn->values.len; ++v) {
            bool is_u16 = is_64
                ? ((c.ia.props[sparc_ia_canon(&c, v)] & PIR_VPROP_U16_BOUNDED) != 0u)
                : (c.val_u16_bounded[v] != 0u);
            if (is_u16 && c.val_vreg[v] < init_vregs) vreg_u16[c.val_vreg[v]] = 1u;
        }
        pir_mir_opt_lsr32(mf, is_64 ? &SPARC64_LSR_OPS : &SPARC32_LSR_OPS, vreg_u16, init_vregs);
        free(vreg_u16);
    }

    sparc_free_fusion(&c);
    pir_isel_free_func_maps(&maps);
    return c.ok;
}

bool pir_sparc32_isel_func(const PirModule *mod, const PirFunction *fn, uint32_t fn_index,
                           const PirTargetSpec *target, MFunc *mf, PirDiag *diag) {
    return sparc_isel_func(mod, fn, fn_index, target, mf, diag, false);
}

bool pir_sparc64_isel_func(const PirModule *mod, const PirFunction *fn, uint32_t fn_index,
                           const PirTargetSpec *target, MFunc *mf, PirDiag *diag) {
    return sparc_isel_func(mod, fn, fn_index, target, mf, diag, true);
}

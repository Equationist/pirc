/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * RISC-V 32-bit (RV32IMAFD / ILP32D) Instruction Selection (LIR -> MIR).
 *
 * Preconditions enforced by middle-end lowering & LIR verifier:
 *   - ptr_bytes == 4, max_int_bits == 32, max_simd_bits == 0
 *   - No i128, no i64, no vectors, no aggregates, no HIR ops
 *   - Flagless optional ops (ovf, add_carry, sub_borrow, bitops) already expanded
 *   - Critical edges already split (pir_opt_edge_split)
 */

#include "backend/asm_common.h"
#include "backend/backend.h"
#include "backend/isel_common.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>

#include "analysis/cfg.h"
#include "lower/lower.h"
#include "opt/opt.h"

/* =========================================================================
 * Type & Register Helpers
 * ========================================================================= */

static MRegClass rv32_rclass(PirType ty) {
    if (ty.kind == PIR_TYPE_SCALAR &&
        (ty.u.scalar == PIR_SCALAR_F32 || ty.u.scalar == PIR_SCALAR_F64)) {
        return MREG_CLASS_FP;
    }
    return MREG_CLASS_GP;
}

static uint8_t rv32_vreg_bytes(PirType ty) {
    if (ty.kind == PIR_TYPE_SCALAR && ty.u.scalar == PIR_SCALAR_F64) {
        return 8u;
    }
    return 4u;
}

static uint8_t rv32_mem_bytes(PirType ty) {
    if (ty.kind == PIR_TYPE_SCALAR) {
        switch (ty.u.scalar) {
            case PIR_SCALAR_I8:  return 1u;
            case PIR_SCALAR_I16: return 2u;
            case PIR_SCALAR_I32:
            case PIR_SCALAR_F32:
            case PIR_SCALAR_PTR: return 4u;
            case PIR_SCALAR_F64: return 8u;
            case PIR_SCALAR_VOID:
            case PIR_SCALAR_I64:
            case PIR_SCALAR_I128:
            case PIR_SCALAR_IPTR: case PIR_SCALAR_F16: case PIR_SCALAR_VALIST: return 0u;
        }
    }
    return 4u;
}

static bool fits_simm12(int64_t v) {
    return v >= -2048 && v <= 2047;
}

/* =========================================================================
 * ISel Context
 * ========================================================================= */

typedef struct {
    const PirModule     *mod;
    const PirFunction   *fn;
    const PirTargetSpec *target;
    MFunc               *mf;
    PirDiag             *diag;

    MVReg               *val_vreg;
    uint32_t            *alloca_slot;
    uint32_t            *pir_to_mblk;
    uint32_t             cur_mblk;
    uint32_t             cur_pblk;
    uint32_t             f64_xfer_slot; /* Reusable 8B slot for f64 <-> (aN, aN+1) */

    /* Out-of-line cold clamp block placement metadata (RV32) */
    uint32_t            *clamp_cont_of; /* orig_mblk -> cont_mblk (or UINT32_MAX) */
    uint8_t             *clamp_is_cont; /* 1 if mblk is a clamp continuation block */
    uint8_t             *clamp_is_cold; /* 1 if mblk is an out-of-line cold clamp block */
    uint32_t             clamp_map_cap;
    uint32_t             clamp_count;

    /* O(N) fusion & value-use metadata */
    PirInstId           *val_def_inst;
    uint32_t            *val_def_blk;
    uint32_t            *val_uses;
    uint8_t             *inst_fused;
    uint8_t             *is_fusion_root;
    uint8_t             *load_signed_ext;
    uint32_t            *val_demanded;
    uint8_t             *ext_elided;
    uint8_t             *val_u16_bounded; /* 1 if value proven in [0, 65535] */
    uint32_t            *div_for_rem;     /* For REM_S/REM_U: matching earlier DIV inst id, else PIR_INVALID_ID */
    uint8_t             *fma_kind;        /* 1=fmadd, 2=fmsub, 3=fnmsub */
    PirInstId           *fma_mul_iid;     /* fused FMUL instruction id */
    uint8_t             *fma_mul_side;    /* 0 or 1: operand side of fused FMUL in FADD/FSUB */
    PirValueId          *ptr_disp_base;   /* base ptr value for ptr_add(base, [shl(]add(idx, imm)[, s)]) */
    int16_t             *ptr_disp_off;    /* signed 12-bit displacement from ptr_disp_base */
    uint8_t             *cmp_inverted;    /* CMP_{GE,LE,GT} emitted without xori 1; all users invert cond */
} Rv32ISelCtx;

static MBlock *cur_blk(Rv32ISelCtx *c) {
    return &c->mf->blocks.data[c->cur_mblk];
}

static void emit(Rv32ISelCtx *c, MInst ins) {
    mblock_push(cur_blk(c), ins);
}

static MVReg new_gp(Rv32ISelCtx *c) {
    return mfunc_new_vreg(c->mf, MREG_CLASS_GP, 4u);
}

static MVReg new_fp(Rv32ISelCtx *c, uint8_t bytes) {
    return mfunc_new_vreg(c->mf, MREG_CLASS_FP, bytes);
}

static uint32_t get_f64_xfer_slot(Rv32ISelCtx *c) {
    if (c->f64_xfer_slot == UINT32_MAX) {
        c->f64_xfer_slot = mfunc_add_slot(c->mf, 8u, 8u, false);
    }
    return c->f64_xfer_slot;
}

static void emit_copy(Rv32ISelCtx *c, MVReg dst, MVReg src, uint8_t w, uint32_t loc) {
    emit(c, minst_make_2(MI_COPY, w, loc, mop_vreg_def(dst), mop_vreg_use(src)));
}

static void emit_li(Rv32ISelCtx *c, MVReg dst, int32_t val, uint32_t loc) {
    emit(c, minst_make_2(MI_RV32_LI, 4u, loc, mop_vreg_def(dst), mop_imm((int64_t)val)));
}

static void emit_imm_fp(Rv32ISelCtx *c, MVReg dst, uint64_t bits, uint8_t width, uint32_t loc) {
    if (width == 4u) {
        if ((bits & 0xFFFFFFFFu) == 0u) {
            emit(c, minst_make_2(MI_RV32_FMV_W_X, 4u, loc, mop_vreg_def(dst), mop_preg_use(RV32_ZERO)));
            return;
        }
        MVReg gp = new_gp(c);
        emit_li(c, gp, (int32_t)(uint32_t)(bits & 0xFFFFFFFFu), loc);
        emit(c, minst_make_2(MI_RV32_FMV_W_X, 4u, loc, mop_vreg_def(dst), mop_vreg_use(gp)));
    } else {
        emit(c, minst_make_2(MI_RV32_LOAD_IMM_F64, 8u, loc, mop_vreg_def(dst), mop_imm((int64_t)bits)));
    }
}

static void lookup_symbol_meta(const PirModule *mod, const char *name,
                               bool *out_is_func, bool *out_is_tls, bool *out_use_got) {
    PirSymMeta sm = pir_isel_lookup_sym(mod, name);
    *out_is_func = sm.is_func; *out_is_tls = sm.is_tls; *out_use_got = sm.use_got;
}

static void emit_sym_addr(Rv32ISelCtx *c, MVReg dst, const char *name, int64_t offset, uint32_t loc) {
    bool is_func = false, is_tls = false, use_got = false;
    lookup_symbol_meta(c->mod, name, &is_func, &is_tls, &use_got);

    MVReg base = (offset != 0) ? new_gp(c) : dst;
    emit(c, minst_make_2(is_tls ? MI_RV32_TLS_ADDR : MI_RV32_SYM_ADDR, 4u, loc,
        mop_vreg_def(base), mop_sym(name, 0, is_func, is_tls, use_got)));

    if (offset != 0) {
        int32_t off32 = (int32_t)offset;
        if (fits_simm12(off32)) {
            MInst ad = minst_make_3(MI_RV32_ADDI, 4u, loc,
                mop_vreg_def(dst), mop_vreg_use(base), mop_imm(off32));
            emit(c, ad);
        } else {
            MVReg off_r = new_gp(c);
            emit_li(c, off_r, off32, loc);
            emit(c, minst_make_3(MI_RV32_ADD, 4u, loc,
                mop_vreg_def(dst), mop_vreg_use(base), mop_vreg_use(off_r)));
        }
    }
}

static MVReg mat_op(Rv32ISelCtx *c, const PirOperand *op, uint32_t loc) {
    switch (op->kind) {
        case PIR_OPER_VAL:
            return c->val_vreg[op->u.val];
        case PIR_OPER_IMM_INT: {
            MVReg r = new_gp(c);
            emit_li(c, r, (int32_t)pir_isel_eval_imm_u32(op), loc);
            return r;
        }
        case PIR_OPER_IMM_FLOAT: {
            uint8_t w = rv32_vreg_bytes(op->type);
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

static MVReg emit_sext_sub(Rv32ISelCtx *c, MVReg src, uint8_t bits, uint32_t loc) {
    uint8_t sh = (uint8_t)(32u - bits);
    MVReg t = new_gp(c);
    emit(c, minst_make_3(MI_RV32_SLLI, 4u, loc, mop_vreg_def(t), mop_vreg_use(src), mop_imm(sh)));
    MVReg r = new_gp(c);
    emit(c, minst_make_3(MI_RV32_SRAI, 4u, loc, mop_vreg_def(r), mop_vreg_use(t), mop_imm(sh)));
    return r;
}

static MVReg emit_zext_sub(Rv32ISelCtx *c, MVReg src, uint8_t bits, uint32_t loc) {
    if (bits == 8u) {
        MVReg r = new_gp(c);
        emit(c, minst_make_3(MI_RV32_ANDI, 4u, loc, mop_vreg_def(r), mop_vreg_use(src), mop_imm(0xFF)));
        return r;
    }
    /* 16-bit: slli 16 + srli 16 */
    MVReg t = new_gp(c);
    emit(c, minst_make_3(MI_RV32_SLLI, 4u, loc, mop_vreg_def(t), mop_vreg_use(src), mop_imm(16)));
    MVReg r = new_gp(c);
    emit(c, minst_make_3(MI_RV32_SRLI, 4u, loc, mop_vreg_def(r), mop_vreg_use(t), mop_imm(16)));
    return r;
}

static MVReg normalize_int(Rv32ISelCtx *c, MVReg src, PirType ty, bool is_signed, uint32_t loc) {
    if (ty.kind != PIR_TYPE_SCALAR) return src;
    if (ty.u.scalar == PIR_SCALAR_I8) {
        return is_signed ? emit_sext_sub(c, src, 8u, loc) : emit_zext_sub(c, src, 8u, loc);
    }
    if (ty.u.scalar == PIR_SCALAR_I16) {
        return is_signed ? emit_sext_sub(c, src, 16u, loc) : emit_zext_sub(c, src, 16u, loc);
    }
    return src;
}

static bool rv32_op_is_zero_int(const PirOperand *op) {
    return op->kind == PIR_OPER_IMM_INT && pir_isel_eval_imm_u32(op) == 0u;
}

static bool rv32_eval_const_u32(const Rv32ISelCtx *c, const PirOperand *op, uint32_t *out_val) {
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

static bool rv32_is_bool_val(const Rv32ISelCtx *c, const PirOperand *op) {
    if (op->kind == PIR_OPER_IMM_INT) {
        uint32_t v = pir_isel_eval_imm_u32(op);
        return v <= 1u;
    }
    if (op->kind != PIR_OPER_VAL || !c->val_def_inst || op->u.val >= c->fn->values.len) return false;
    PirInstId diid = c->val_def_inst[op->u.val];
    if (diid == PIR_INVALID_ID) return false;
    const PirInst *d = &c->fn->insts.data[diid];
    if ((d->op >= PIR_OP_CMP_EQ && d->op <= PIR_OP_CMP_GE_U) ||
        (d->op >= PIR_OP_FCMP_OEQ && d->op <= PIR_OP_FCMP_UGE)) {
        return true;
    }
    if (d->op >= PIR_OP_ADD_OVF_S && d->op <= PIR_OP_MUL_OVF_U && op->u.val == d->results[1]) {
        return true;
    }
    if (d->op == PIR_OP_AND) {
        uint32_t m = 0u;
        if ((rv32_eval_const_u32(c, &d->operands[1], &m) && m <= 1u) ||
            (rv32_eval_const_u32(c, &d->operands[0], &m) && m <= 1u)) {
            return true;
        }
    }
    return false;
}

static bool rv32_is_already_zext_subword_d(const Rv32ISelCtx *c, const PirOperand *op, uint8_t w, uint32_t depth) {
    if (w != 1u && w != 2u) return false;
    uint32_t mask = (w == 1u) ? 0xFFu : 0xFFFFu;
    if (op->kind == PIR_OPER_IMM_INT) {
        return pir_isel_eval_imm_u32(op) <= mask;
    }
    if (op->kind != PIR_OPER_VAL || !c->val_def_inst) return false;
    PirInstId diid = c->val_def_inst[op->u.val];
    if (diid == PIR_INVALID_ID) return false;
    const PirInst *d = &c->fn->insts.data[diid];
    switch ((unsigned)d->op) {
        case PIR_OP_LOAD:
            return rv32_mem_bytes(d->ty) <= w && !c->load_signed_ext[diid];
        case PIR_OP_ATOMIC_LOAD:
            return rv32_mem_bytes(d->ty) <= w;
        case PIR_OP_CMP_EQ:   case PIR_OP_CMP_NE:
        case PIR_OP_CMP_LT_S: case PIR_OP_CMP_LE_S: case PIR_OP_CMP_GT_S: case PIR_OP_CMP_GE_S:
        case PIR_OP_CMP_LT_U: case PIR_OP_CMP_LE_U: case PIR_OP_CMP_GT_U: case PIR_OP_CMP_GE_U:
        case PIR_OP_FCMP_OEQ: case PIR_OP_FCMP_ONE:
        case PIR_OP_FCMP_OLT: case PIR_OP_FCMP_OLE: case PIR_OP_FCMP_OGT: case PIR_OP_FCMP_OGE:
        case PIR_OP_FCMP_UEQ: case PIR_OP_FCMP_UNE:
        case PIR_OP_FCMP_ULT: case PIR_OP_FCMP_ULE: case PIR_OP_FCMP_UGT: case PIR_OP_FCMP_UGE:
            return true;
        case PIR_OP_ADD_OVF_S: case PIR_OP_ADD_OVF_U:
        case PIR_OP_SUB_OVF_S: case PIR_OP_SUB_OVF_U:
        case PIR_OP_MUL_OVF_S: case PIR_OP_MUL_OVF_U:
            return op->u.val == d->results[1];
        case PIR_OP_ZEXT:
            if (c->ext_elided && c->ext_elided[diid]) return false;
            return rv32_mem_bytes(d->operands[0].type) <= w;
        case PIR_OP_AND: {
            uint32_t m = 0u;
            if ((rv32_eval_const_u32(c, &d->operands[1], &m) && m <= mask) ||
                (rv32_eval_const_u32(c, &d->operands[0], &m) && m <= mask)) {
                return true;
            }
            if (depth > 0u) {
                return rv32_is_already_zext_subword_d(c, &d->operands[0], w, depth - 1u) ||
                       rv32_is_already_zext_subword_d(c, &d->operands[1], w, depth - 1u);
            }
            return false;
        }
        case PIR_OP_OR:
        case PIR_OP_XOR:
            if (depth > 0u) {
                return rv32_is_already_zext_subword_d(c, &d->operands[0], w, depth - 1u) &&
                       rv32_is_already_zext_subword_d(c, &d->operands[1], w, depth - 1u);
            }
            return false;
        case PIR_OP_CONST:
            return d->operands[0].kind == PIR_OPER_IMM_INT &&
                   pir_isel_eval_imm_u32(&d->operands[0]) <= mask;
        default:
            return false;
    }
}

static bool rv32_is_already_zext_subword(const Rv32ISelCtx *c, const PirOperand *op, uint8_t w) {
    return rv32_is_already_zext_subword_d(c, op, w, 3u);
}

static bool rv32_is_already_sext_subword(const Rv32ISelCtx *c, const PirOperand *op, uint8_t w) {
    if (w != 1u && w != 2u) return false;
    int32_t smin = (w == 1u) ? INT8_MIN : INT16_MIN;
    int32_t smax = (w == 1u) ? INT8_MAX : INT16_MAX;
    if (op->kind == PIR_OPER_IMM_INT) {
        int32_t v = (int32_t)pir_isel_eval_imm_u32(op);
        return v >= smin && v <= smax;
    }
    if (op->kind != PIR_OPER_VAL || !c->val_def_inst) return false;
    PirInstId diid = c->val_def_inst[op->u.val];
    if (diid == PIR_INVALID_ID) return false;
    const PirInst *d = &c->fn->insts.data[diid];
    if (d->op == PIR_OP_LOAD && c->load_signed_ext[diid] && rv32_mem_bytes(d->ty) <= w) return true;
    if (d->op == PIR_OP_SEXT && !(c->ext_elided && c->ext_elided[diid]) &&
        rv32_mem_bytes(d->operands[0].type) <= w) return true;
    if (d->op == PIR_OP_CONST && d->operands[0].kind == PIR_OPER_IMM_INT) {
        int32_t v = (int32_t)pir_isel_eval_imm_u32(&d->operands[0]);
        return v >= smin && v <= smax;
    }
    if (w == 2u && rv32_is_already_zext_subword(c, op, 1u)) return true;
    return false;
}

static MVReg normalize_op(Rv32ISelCtx *c, const PirOperand *op, PirType ty, bool is_signed, uint32_t loc) {
    if (ty.kind == PIR_TYPE_SCALAR &&
        (ty.u.scalar == PIR_SCALAR_I8 || ty.u.scalar == PIR_SCALAR_I16)) {
        uint8_t w = (ty.u.scalar == PIR_SCALAR_I8) ? 1u : 2u;
        if (op->kind == PIR_OPER_IMM_INT) {
            uint32_t raw = pir_isel_eval_imm_u32(op);
            int32_t v = (w == 1u) ? (is_signed ? (int32_t)(int8_t)raw : (int32_t)(uint8_t)raw)
                                  : (is_signed ? (int32_t)(int16_t)raw : (int32_t)(uint16_t)raw);
            MVReg r = new_gp(c);
            emit_li(c, r, v, loc);
            return r;
        }
        if (!is_signed && rv32_is_already_zext_subword(c, op, w)) {
            return mat_op(c, op, loc);
        }
        if (is_signed && op->kind == PIR_OPER_VAL && c->val_def_inst) {
            PirInstId diid = c->val_def_inst[op->u.val];
            if (diid != PIR_INVALID_ID) {
                const PirInst *d = &c->fn->insts.data[diid];
                if (d->op == PIR_OP_LOAD && c->load_signed_ext[diid] && rv32_mem_bytes(d->ty) == w) {
                    return mat_op(c, op, loc);
                }
            }
        }
    }
    return normalize_int(c, mat_op(c, op, loc), ty, is_signed, loc);
}

static bool rv32_resolve_mem_addr(const Rv32ISelCtx *c, const PirOperand *ptr_op,
                                  uint32_t *out_slot, const PirOperand **out_base_op,
                                  PirValueId *out_base_val, int64_t *out_disp) {
    *out_slot     = UINT32_MAX;
    *out_base_op  = ptr_op;
    *out_base_val = PIR_INVALID_ID;
    *out_disp     = 0;
    if (ptr_op->kind != PIR_OPER_VAL || !c->val_def_inst) return false;
    PirInstId diid = c->val_def_inst[ptr_op->u.val];
    if (diid == PIR_INVALID_ID) return false;
    const PirInst *d = &c->fn->insts.data[diid];
    if (d->op == PIR_OP_ALLOCA_PTR && c->alloca_slot && c->alloca_slot[diid] != UINT32_MAX) {
        *out_slot = c->alloca_slot[diid];
        *out_disp = 0;
        return true;
    }
    if (d->op == PIR_OP_PTR_ADD && c->ptr_disp_base && c->ptr_disp_base[diid] != PIR_INVALID_ID) {
        *out_base_val = c->ptr_disp_base[diid];
        *out_disp     = (int64_t)c->ptr_disp_off[diid];
        return true;
    }
    PirIselConstPtrChain chain;
    pir_isel_trace_const_ptr_chain(c->fn, NULL, c->val_def_inst, ptr_op->u.val,
                                   -2048, 2047, NULL, NULL, NULL, &chain);
    if (chain.steps > 0u) {
        PirInstId biid = c->val_def_inst[chain.base_val];
        if (biid != PIR_INVALID_ID && c->fn->insts.data[biid].op == PIR_OP_ALLOCA_PTR &&
            c->alloca_slot && c->alloca_slot[biid] != UINT32_MAX) {
            *out_slot = c->alloca_slot[biid];
            *out_disp = chain.disp;
            return true;
        }
        *out_base_op = &c->fn->insts.data[chain.chain_iids[chain.steps - 1u]].operands[0];
        *out_disp    = chain.disp;
        return true;
    }
    return false;
}

static bool rv32_cmp_imm_fits(PirOpcode op, int32_t imm, uint8_t w) {
    if (op == PIR_OP_CMP_EQ || op == PIR_OP_CMP_NE) {
        return fits_simm12(imm);
    }
    if (op == PIR_OP_CMP_LT_S || op == PIR_OP_CMP_GE_S) {
        return fits_simm12(imm);
    }
    if (op == PIR_OP_CMP_LE_S || op == PIR_OP_CMP_GT_S) {
        if (w == 4u && imm == INT32_MAX) return false;
        return imm >= -2048 && imm <= 2046;
    }
    if (op == PIR_OP_CMP_LT_U || op == PIR_OP_CMP_GE_U) {
        return (uint32_t)imm <= 2047u;
    }
    if (op == PIR_OP_CMP_LE_U || op == PIR_OP_CMP_GT_U) {
        return (uint32_t)imm <= 2046u;
    }
    return false;
}

static bool rv32_try_cmp_const(const Rv32ISelCtx *c, const PirOperand *op, uint8_t w,
                               bool is_s, bool allow_shared, int32_t *out_imm,
                               PirInstId *out_ciid) {
    if (out_ciid) *out_ciid = PIR_INVALID_ID;
    uint32_t raw = 0u;
    if (op->kind == PIR_OPER_IMM_INT) {
        raw = pir_isel_eval_imm_u32(op);
    } else if (op->kind == PIR_OPER_VAL && c->val_def_inst) {
        PirInstId ciid = c->val_def_inst[op->u.val];
        if (ciid != PIR_INVALID_ID && c->fn->insts.data[ciid].op == PIR_OP_CONST &&
            c->fn->insts.data[ciid].operands[0].kind == PIR_OPER_IMM_INT &&
            (allow_shared || c->val_uses[op->u.val] == 1u)) {
            raw = pir_isel_eval_imm_u32(&c->fn->insts.data[ciid].operands[0]);
            if (out_ciid) *out_ciid = ciid;
        } else {
            return false;
        }
    } else {
        return false;
    }
    if (w == 1u)      *out_imm = is_s ? (int32_t)(int8_t)raw  : (int32_t)(uint8_t)raw;
    else if (w == 2u) *out_imm = is_s ? (int32_t)(int16_t)raw : (int32_t)(uint16_t)raw;
    else              *out_imm = (int32_t)raw;
    return true;
}

static PirValueId rv32_canon_val(const PirValueId *alias, PirValueId v) {
    while (alias[v] != v) v = alias[v];
    return v;
}

static bool rv32_is_pow2_bit(uint32_t v, uint32_t *out_bit) {
    if (v == 0u || (v & (v - 1u)) != 0u) return false;
    uint32_t k = 0u;
    while ((v >> k) > 1u) k++;
    *out_bit = k;
    return true;
}

static bool rv32_match_bittest_select(const Rv32ISelCtx *c, uint32_t blk_id, const PirInst *sel,
                                      PirInstId *out_cmp, PirInstId *out_and,
                                      PirOperand *out_src, uint32_t *out_bit) {
    if (sel->op != PIR_OP_SELECT || rv32_rclass(sel->ty) != MREG_CLASS_GP) return false;
    if (sel->operands[0].kind != PIR_OPER_VAL) return false;
    PirValueId cv = sel->operands[0].u.val;
    PirInstId ciid = c->val_def_inst[cv];
    if (ciid == PIR_INVALID_ID || c->val_def_blk[cv] != blk_id) return false;
    const PirInst *cmp = &c->fn->insts.data[ciid];
    if (cmp->op != PIR_OP_CMP_NE || !rv32_op_is_zero_int(&cmp->operands[1]) ||
        cmp->operands[0].kind != PIR_OPER_VAL) {
        return false;
    }
    PirValueId av = cmp->operands[0].u.val;
    PirInstId aiid = c->val_def_inst[av];
    if (aiid == PIR_INVALID_ID || c->val_def_blk[av] != blk_id) return false;
    const PirInst *and_i = &c->fn->insts.data[aiid];
    if (and_i->op != PIR_OP_AND) return false;
    uint32_t mask = 0u, bit = 0u;
    PirOperand src_op;
    if (rv32_eval_const_u32(c, &and_i->operands[1], &mask) && rv32_is_pow2_bit(mask, &bit)) {
        src_op = and_i->operands[0];
    } else if (rv32_eval_const_u32(c, &and_i->operands[0], &mask) && rv32_is_pow2_bit(mask, &bit)) {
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

static bool rv32_match_xor_select(const Rv32ISelCtx *c, uint32_t blk_id, const PirInst *sel,
                                  PirInstId *out_xor, PirOperand *out_c_op) {
    if (sel->operands[1].kind != PIR_OPER_VAL || sel->operands[2].kind != PIR_OPER_VAL) return false;
    PirValueId tv = sel->operands[1].u.val;
    PirValueId fv = sel->operands[2].u.val;
    PirInstId xiid = c->val_def_inst[tv];
    if (xiid == PIR_INVALID_ID || c->val_def_blk[tv] != blk_id) return false;
    const PirInst *xi = &c->fn->insts.data[xiid];
    if (xi->op != PIR_OP_XOR) return false;
    if (xi->operands[0].kind == PIR_OPER_VAL && xi->operands[0].u.val == fv) {
        if (out_xor)  *out_xor  = xiid;
        if (out_c_op) *out_c_op = xi->operands[1];
        return true;
    }
    if (xi->operands[1].kind == PIR_OPER_VAL && xi->operands[1].u.val == fv) {
        if (out_xor)  *out_xor  = xiid;
        if (out_c_op) *out_c_op = xi->operands[0];
        return true;
    }
    return false;
}

/* Match branchless scalar i32 abs(d) idiom:
 *   select(cmp_lt_s/le_s(d, 0), sub(0, d), d)
 *   select(cmp_gt_s/ge_s(d, 0), d, sub(0, d))
 * (plus mirrored 0 vs d comparisons). */
static bool rv32_match_abs_select(const Rv32ISelCtx *c, const PirInst *sel,
                                  PirInstId *out_cmp, PirInstId *out_sub,
                                  PirOperand *out_d, PirValueId *out_neg_val) {
    if (sel->op != PIR_OP_SELECT || sel->ty.kind != PIR_TYPE_SCALAR ||
        sel->ty.u.scalar != PIR_SCALAR_I32) {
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
        rv32_eval_const_u32(c, &cmp->operands[1], &zv) && zv == 0u) {
        d_cmp = cmp->operands[0].u.val;
        if (cmp->op == PIR_OP_CMP_LT_S || cmp->op == PIR_OP_CMP_LE_S) {
            neg_on_true = true;
        } else if (cmp->op == PIR_OP_CMP_GT_S || cmp->op == PIR_OP_CMP_GE_S) {
            neg_on_true = false;
        } else {
            return false;
        }
    } else if (cmp->operands[1].kind == PIR_OPER_VAL &&
               rv32_eval_const_u32(c, &cmp->operands[0], &zv) && zv == 0u) {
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
    if (!rv32_eval_const_u32(c, &sub->operands[0], &zv) || zv != 0u ||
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

/* Match single-use same-block integer CMP feeding a GP SELECT when the conditional-move
 * pseudo-op (MI_RV32_MV with 5 operands) uses at most 2 distinct input GP vregs (<= 3 total
 * with dst, respecting RV32/RV32EC's 3-scratch limit). */
static PirValueId rv32_peel_copy(const Rv32ISelCtx *c, PirValueId v) {
    uint32_t nv = c->fn->values.len;
    for (uint32_t hop = 0u; hop < 8u && v < nv; ++hop) {
        PirInstId di = c->val_def_inst[v];
        if (di == PIR_INVALID_ID) break;
        const PirInst *d = &c->fn->insts.data[di];
        if (d->op == PIR_OP_COPY && d->operand_count >= 1u &&
            d->operands[0].kind == PIR_OPER_VAL && d->operands[0].u.val < nv) {
            v = d->operands[0].u.val;
        } else {
            break;
        }
    }
    return v;
}

/* Match RV32 scalar conditional negate SELECT:
 *   select(cond, -v, v)  or  select(cond, v, -v)
 *   select(cond, sext(trunc_W(-v)), sext(trunc_W(v)))  (or swapped, W in {1, 2}) */
static bool rv32_match_cneg_select(const Rv32ISelCtx *c, uint32_t blk_id,
                                   const PirValueId *alias, const PirInst *sel,
                                   bool check_uses,
                                   PirValueId *out_base_v, bool *out_neg_on_true,
                                   uint8_t *out_ext_w, PirInstId out_fused_iids[5],
                                   uint32_t *out_nfused) {
    if (sel->op != PIR_OP_SELECT || rv32_rclass(sel->ty) != MREG_CLASS_GP ||
        sel->operand_count != 3u) return false;
    if (rv32_mem_bytes(sel->ty) != 4u) return false;
    if (sel->operands[1].kind != PIR_OPER_VAL || sel->operands[2].kind != PIR_OPER_VAL) return false;
    uint32_t nv = c->fn->values.len;
    if (sel->operands[1].u.val >= nv || sel->operands[2].u.val >= nv) return false;

    PirValueId tv = alias ? rv32_canon_val(alias, sel->operands[1].u.val) : rv32_peel_copy(c, sel->operands[1].u.val);
    PirValueId fv = alias ? rv32_canon_val(alias, sel->operands[2].u.val) : rv32_peel_copy(c, sel->operands[2].u.val);
    if (tv == fv) return false;

    PirInstId fused[5];
    uint32_t nf = 0u;
    uint8_t ext_w = 0u;

    PirInstId tiid = c->val_def_inst[tv];
    PirInstId fiid = c->val_def_inst[fv];
    if (tiid != PIR_INVALID_ID && fiid != PIR_INVALID_ID &&
        c->val_def_blk[tv] == blk_id && c->val_def_blk[fv] == blk_id) {
        const PirInst *ti = &c->fn->insts.data[tiid];
        const PirInst *fi = &c->fn->insts.data[fiid];
        if (ti->op == PIR_OP_SEXT && fi->op == PIR_OP_SEXT &&
            ti->operand_count == 1u && fi->operand_count == 1u &&
            ti->operands[0].kind == PIR_OPER_VAL && fi->operands[0].kind == PIR_OPER_VAL &&
            rv32_mem_bytes(ti->operands[0].type) == rv32_mem_bytes(fi->operands[0].type)) {
            uint8_t tw = rv32_mem_bytes(ti->operands[0].type);
            if ((tw == 1u || tw == 2u) &&
                (!check_uses || (c->val_uses[tv] == 1u && c->val_uses[fv] == 1u &&
                                 !c->inst_fused[tiid] && !c->inst_fused[fiid] &&
                                 !c->is_fusion_root[tiid] && !c->is_fusion_root[fiid]))) {
                PirValueId t0 = alias ? rv32_canon_val(alias, ti->operands[0].u.val) : rv32_peel_copy(c, ti->operands[0].u.val);
                PirValueId f0 = alias ? rv32_canon_val(alias, fi->operands[0].u.val) : rv32_peel_copy(c, fi->operands[0].u.val);
                PirInstId t0i = c->val_def_inst[t0];
                PirInstId f0i = c->val_def_inst[f0];
                if (t0i != PIR_INVALID_ID && f0i != PIR_INVALID_ID &&
                    c->val_def_blk[t0] == blk_id && c->val_def_blk[f0] == blk_id &&
                    c->fn->insts.data[t0i].op == PIR_OP_TRUNC &&
                    c->fn->insts.data[f0i].op == PIR_OP_TRUNC &&
                    c->fn->insts.data[t0i].operands[0].kind == PIR_OPER_VAL &&
                    c->fn->insts.data[f0i].operands[0].kind == PIR_OPER_VAL &&
                    rv32_mem_bytes(c->fn->insts.data[t0i].operands[0].type) == 4u &&
                    rv32_mem_bytes(c->fn->insts.data[f0i].operands[0].type) == 4u &&
                    (!check_uses || (c->val_uses[t0] == 1u && c->val_uses[f0] == 1u &&
                                     !c->inst_fused[t0i] && !c->inst_fused[f0i] &&
                                     !c->is_fusion_root[t0i] && !c->is_fusion_root[f0i]))) {
                    fused[nf++] = tiid;
                    fused[nf++] = fiid;
                    fused[nf++] = t0i;
                    fused[nf++] = f0i;
                    ext_w = tw;
                    tv = alias ? rv32_canon_val(alias, c->fn->insts.data[t0i].operands[0].u.val)
                               : rv32_peel_copy(c, c->fn->insts.data[t0i].operands[0].u.val);
                    fv = alias ? rv32_canon_val(alias, c->fn->insts.data[f0i].operands[0].u.val)
                               : rv32_peel_copy(c, c->fn->insts.data[f0i].operands[0].u.val);
                }
            }
        }
    }

    for (uint32_t side = 0u; side < 2u; ++side) {
        PirValueId neg_v  = (side == 0u) ? tv : fv;
        PirValueId base_v = (side == 0u) ? fv : tv;
        PirInstId niid = c->val_def_inst[neg_v];
        if (niid == PIR_INVALID_ID || c->val_def_blk[neg_v] != blk_id) continue;
        if (check_uses && (c->val_uses[neg_v] != 1u || c->inst_fused[niid] || c->is_fusion_root[niid])) {
            continue;
        }
        const PirInst *ni = &c->fn->insts.data[niid];
        uint32_t z0 = 0u;
        if (ni->op == PIR_OP_SUB && (ni->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) == 0u &&
            rv32_mem_bytes(ni->ty) == 4u &&
            rv32_eval_const_u32(c, &ni->operands[0], &z0) && z0 == 0u &&
            ni->operands[1].kind == PIR_OPER_VAL && ni->operands[1].u.val < nv) {
            PirValueId nsrc = alias ? rv32_canon_val(alias, ni->operands[1].u.val)
                                    : rv32_peel_copy(c, ni->operands[1].u.val);
            if (nsrc == base_v) {
                fused[nf++] = niid;
                if (out_base_v)      *out_base_v      = base_v;
                if (out_neg_on_true) *out_neg_on_true = (side == 0u);
                if (out_ext_w)       *out_ext_w       = ext_w;
                if (out_fused_iids) {
                    for (uint32_t k = 0u; k < nf; ++k) out_fused_iids[k] = fused[k];
                }
                if (out_nfused)      *out_nfused      = nf;
                return true;
            }
        }
    }
    return false;
}

static bool rv32_match_cmp_select(const Rv32ISelCtx *c, uint32_t blk_id, const PirInst *sel,
                                  PirInstId *out_cmp, bool *out_swap) {
    if (sel->op != PIR_OP_SELECT || rv32_rclass(sel->ty) != MREG_CLASS_GP) return false;
    if (sel->operands[0].kind != PIR_OPER_VAL) return false;
    PirValueId cv = sel->operands[0].u.val;
    PirInstId ciid = c->val_def_inst[cv];
    if (ciid == PIR_INVALID_ID || c->val_def_blk[cv] != blk_id) return false;
    if (c->val_uses[cv] != 1u || c->inst_fused[ciid] || c->is_fusion_root[ciid]) return false;
    const PirInst *cmp = &c->fn->insts.data[ciid];
    if (cmp->op < PIR_OP_CMP_EQ || cmp->op > PIR_OP_CMP_GE_U) return false;

    uint32_t tv_imm = 0u, fv_imm = 0u;
    bool tv_c = rv32_eval_const_u32(c, &sel->operands[1], &tv_imm);
    bool fv_c = rv32_eval_const_u32(c, &sel->operands[2], &fv_imm);
    if ((fv_c && fv_imm == 0u) || (tv_c && tv_imm == 0u)) return false;
    bool swap = false;
    if (tv_c && !fv_c) {
        swap = false;
    } else if (fv_c && !tv_c) {
        swap = true;
    } else if (tv_c && fv_c) {
        swap = false;
    } else if (rv32_op_is_zero_int(&cmp->operands[0]) || rv32_op_is_zero_int(&cmp->operands[1])) {
        swap = false;
    } else if (rv32_mem_bytes(cmp->ty) == 4u) {
        MVReg c0 = (cmp->operands[0].kind == PIR_OPER_VAL) ? c->val_vreg[cmp->operands[0].u.val] : MVREG_NONE;
        MVReg c1 = (cmp->operands[1].kind == PIR_OPER_VAL) ? c->val_vreg[cmp->operands[1].u.val] : MVREG_NONE;
        MVReg tv = (sel->operands[1].kind == PIR_OPER_VAL) ? c->val_vreg[sel->operands[1].u.val] : MVREG_NONE;
        MVReg fv = (sel->operands[2].kind == PIR_OPER_VAL) ? c->val_vreg[sel->operands[2].u.val] : MVREG_NONE;
        if (tv != MVREG_NONE && (tv == c0 || tv == c1)) {
            swap = false;
        } else if (fv != MVREG_NONE && (fv == c0 || fv == c1)) {
            swap = true;
        } else {
            swap = false;
        }
    } else {
        swap = false;
    }
    if (out_cmp)  *out_cmp  = ciid;
    if (out_swap) *out_swap = swap;
    return true;
}

typedef struct {
    PirOperand alo, blo, ahi, bhi;
    MCond      hi_cc;
    MCond      lo_cc;
    bool       is_eq;
    bool       invert;
} Rv32Cmp64;

static bool rv32_same_oper(const PirOperand *a, const PirOperand *b) {
    if (a->kind != b->kind) return false;
    if (a->kind == PIR_OPER_VAL)     return a->u.val == b->u.val;
    if (a->kind == PIR_OPER_IMM_INT) return pir_isel_eval_imm_u32(a) == pir_isel_eval_imm_u32(b);
    return false;
}

static bool rv32_is_i32_inst(const PirInst *ins) {
    return ins->ty.kind == PIR_TYPE_SCALAR && ins->ty.u.scalar == PIR_SCALAR_I32;
}

static bool rv32_can_fuse_sub(const Rv32ISelCtx *c, uint32_t b, PirValueId v,
                              bool commit, PirInstId *out_iid) {
    if (v >= c->fn->values.len) return false;
    PirInstId id = c->val_def_inst[v];
    if (id == PIR_INVALID_ID || c->val_def_blk[v] != b) return false;
    if (commit && (c->val_uses[v] != 1u || c->inst_fused[id] || c->is_fusion_root[id])) {
        return false;
    }
    *out_iid = id;
    return true;
}

static bool rv32_match_cmp64_inner(Rv32ISelCtx *c, uint32_t b, PirInstId root_iid,
                                   bool commit, Rv32Cmp64 *out) {
    const PirFunction *fn = c->fn;
    const PirInst *r = &fn->insts.data[root_iid];
    if ((r->op != PIR_OP_OR && r->op != PIR_OP_AND) || r->operand_count != 2u ||
        r->operands[0].kind != PIR_OPER_VAL || r->operands[1].kind != PIR_OPER_VAL) {
        return false;
    }
    PirInstId i0 = PIR_INVALID_ID, i1 = PIR_INVALID_ID;
    if (!rv32_can_fuse_sub(c, b, r->operands[0].u.val, commit, &i0) ||
        !rv32_can_fuse_sub(c, b, r->operands[1].u.val, commit, &i1)) {
        return false;
    }
    const PirInst *p0 = &fn->insts.data[i0];
    const PirInst *p1 = &fn->insts.data[i1];

    /* 64-bit EQ: and(cmp_eq(alo, blo), cmp_eq(ahi, bhi))
     * 64-bit NE: or(cmp_ne(alo, blo), cmp_ne(ahi, bhi)) */
    PirOpcode want_eq = (r->op == PIR_OP_AND) ? PIR_OP_CMP_EQ : PIR_OP_CMP_NE;
    if (p0->op == want_eq && p1->op == want_eq && rv32_is_i32_inst(p0) && rv32_is_i32_inst(p1)) {
        if (commit) {
            c->inst_fused[root_iid] = 1u;
            c->inst_fused[i0] = 1u;
            c->inst_fused[i1] = 1u;
        }
        if (out) {
            out->alo   = p0->operands[0]; out->blo = p0->operands[1];
            out->ahi   = p1->operands[0]; out->bhi = p1->operands[1];
            out->hi_cc = (want_eq == PIR_OP_CMP_EQ) ? MCOND_EQ : MCOND_NE;
            out->lo_cc = out->hi_cc;
            out->is_eq = true;
        }
        return true;
    }

    /* 64-bit ordered: or(hc(ahi, bhi), and(cmp_eq(ahi, bhi), lc(alo, blo))) */
    if (r->op != PIR_OP_OR) return false;
    PirInstId hc_id = i0, eq_l_id = i1;
    if (p0->op == PIR_OP_AND && p1->op != PIR_OP_AND) {
        hc_id = i1; eq_l_id = i0;
    }
    const PirInst *hc   = &fn->insts.data[hc_id];
    const PirInst *eq_l = &fn->insts.data[eq_l_id];
    if (eq_l->op != PIR_OP_AND || eq_l->operand_count != 2u ||
        eq_l->operands[0].kind != PIR_OPER_VAL || eq_l->operands[1].kind != PIR_OPER_VAL) {
        return false;
    }
    if ((hc->op != PIR_OP_CMP_LT_S && hc->op != PIR_OP_CMP_GT_S &&
         hc->op != PIR_OP_CMP_LT_U && hc->op != PIR_OP_CMP_GT_U) || !rv32_is_i32_inst(hc)) {
        return false;
    }
    PirInstId a0 = PIR_INVALID_ID, a1 = PIR_INVALID_ID;
    if (!rv32_can_fuse_sub(c, b, eq_l->operands[0].u.val, commit, &a0) ||
        !rv32_can_fuse_sub(c, b, eq_l->operands[1].u.val, commit, &a1)) {
        return false;
    }
    PirInstId he_id = a0, lc_id = a1;
    if (fn->insts.data[a0].op != PIR_OP_CMP_EQ && fn->insts.data[a1].op == PIR_OP_CMP_EQ) {
        he_id = a1; lc_id = a0;
    }
    const PirInst *he = &fn->insts.data[he_id];
    const PirInst *lc = &fn->insts.data[lc_id];
    if (he->op != PIR_OP_CMP_EQ || !rv32_is_i32_inst(he) || !rv32_is_i32_inst(lc)) return false;
    if (lc->op != PIR_OP_CMP_LT_U && lc->op != PIR_OP_CMP_LE_U &&
        lc->op != PIR_OP_CMP_GT_U && lc->op != PIR_OP_CMP_GE_U) {
        return false;
    }
    bool same_hi = (rv32_same_oper(&hc->operands[0], &he->operands[0]) &&
                    rv32_same_oper(&hc->operands[1], &he->operands[1])) ||
                   (rv32_same_oper(&hc->operands[0], &he->operands[1]) &&
                    rv32_same_oper(&hc->operands[1], &he->operands[0]));
    if (!same_hi) return false;

    if (commit) {
        c->inst_fused[root_iid] = 1u;
        c->inst_fused[hc_id]    = 1u;
        c->inst_fused[eq_l_id]  = 1u;
        c->inst_fused[he_id]    = 1u;
        c->inst_fused[lc_id]    = 1u;
    }
    if (out) {
        out->ahi   = hc->operands[0]; out->bhi = hc->operands[1];
        out->alo   = lc->operands[0]; out->blo = lc->operands[1];
        out->hi_cc = pir_isel_icmp_to_mcond(hc->op);
        out->lo_cc = pir_isel_icmp_to_mcond(lc->op);
        out->is_eq = false;
    }
    return true;
}

static bool rv32_match_cmp64_br(Rv32ISelCtx *c, uint32_t b, PirInstId cond_iid,
                                bool commit, Rv32Cmp64 *out) {
    const PirFunction *fn = c->fn;
    const PirInst *ci = &fn->insts.data[cond_iid];
    bool has_wrap = false, invert = false;
    PirValueId v_in = PIR_INVALID_ID;

    if ((ci->op == PIR_OP_CMP_EQ || ci->op == PIR_OP_CMP_NE) && ci->operand_count == 2u) {
        if (ci->operands[0].kind == PIR_OPER_VAL && rv32_op_is_zero_int(&ci->operands[1])) {
            v_in = ci->operands[0].u.val; has_wrap = true; invert = (ci->op == PIR_OP_CMP_EQ);
        } else if (ci->operands[1].kind == PIR_OPER_VAL && rv32_op_is_zero_int(&ci->operands[0])) {
            v_in = ci->operands[1].u.val; has_wrap = true; invert = (ci->op == PIR_OP_CMP_EQ);
        }
    } else if (ci->op == PIR_OP_XOR && ci->operand_count == 2u) {
        uint32_t xv = 0u;
        if (ci->operands[0].kind == PIR_OPER_VAL && rv32_eval_const_u32(c, &ci->operands[1], &xv) && xv == 1u) {
            v_in = ci->operands[0].u.val; has_wrap = true; invert = true;
        } else if (ci->operands[1].kind == PIR_OPER_VAL && rv32_eval_const_u32(c, &ci->operands[0], &xv) && xv == 1u) {
            v_in = ci->operands[1].u.val; has_wrap = true; invert = true;
        }
    }

    if (has_wrap) {
        PirInstId mid_iid = PIR_INVALID_ID;
        if (rv32_can_fuse_sub(c, b, v_in, commit, &mid_iid)) {
            PirInstId ext_iid = PIR_INVALID_ID;
            PirInstId root_iid = mid_iid;
            const PirInst *mid = &fn->insts.data[mid_iid];
            if ((mid->op == PIR_OP_ZEXT || mid->op == PIR_OP_SEXT) &&
                mid->operand_count == 1u && mid->operands[0].kind == PIR_OPER_VAL) {
                if (rv32_can_fuse_sub(c, b, mid->operands[0].u.val, commit, &root_iid)) {
                    ext_iid = mid_iid;
                } else {
                    root_iid = PIR_INVALID_ID;
                }
            }
            if (root_iid != PIR_INVALID_ID && rv32_match_cmp64_inner(c, b, root_iid, commit, out)) {
                if (commit) {
                    c->inst_fused[cond_iid] = 1u;
                    if (ext_iid != PIR_INVALID_ID) c->inst_fused[ext_iid] = 1u;
                }
                if (out) out->invert = invert;
                return true;
            }
        }
    }
    if (rv32_match_cmp64_inner(c, b, cond_iid, commit, out)) {
        if (out) out->invert = false;
        return true;
    }
    return false;
}

static void rv32_recompute_uses(Rv32ISelCtx *c, const PirValueId *alias) {
    const PirFunction *fn = c->fn;
    uint32_t nv = fn->values.len;
    uint32_t nb = fn->blocks.len;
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
                    PirInstId piid = c->val_def_inst[rv32_canon_val(alias, pop->u.val)];
                    if (piid != PIR_INVALID_ID && c->inst_fused[piid] &&
                        fn->insts.data[piid].op == PIR_OP_PTR_ADD &&
                        fn->insts.data[piid].operands[0].kind == PIR_OPER_VAL &&
                        fn->insts.data[piid].operands[0].u.val < nv) {
                        c->val_uses[rv32_canon_val(alias, fn->insts.data[piid].operands[0].u.val)]++;
                    }
                }
            }
            if (inst->op == PIR_OP_BR && c->is_fusion_root[iid] == 2u &&
                inst->operands[0].kind == PIR_OPER_VAL && inst->operands[0].u.val < nv) {
                PirInstId ciid = c->val_def_inst[inst->operands[0].u.val];
                Rv32Cmp64 m;
                if (ciid != PIR_INVALID_ID && rv32_match_cmp64_br(c, b, ciid, false, &m)) {
                    PirOperand ops4[4] = { m.alo, m.blo, m.ahi, m.bhi };
                    for (uint32_t k = 0u; k < 4u; ++k) {
                        if (ops4[k].kind == PIR_OPER_VAL && ops4[k].u.val < nv) {
                            c->val_uses[rv32_canon_val(alias, ops4[k].u.val)]++;
                        }
                    }
                }
            } else if (inst->op == PIR_OP_BR && (c->is_fusion_root[iid] == 1u || c->is_fusion_root[iid] == 3u) &&
                inst->operands[0].kind == PIR_OPER_VAL && inst->operands[0].u.val < nv) {
                PirInstId ciid = c->val_def_inst[inst->operands[0].u.val];
                if (ciid != PIR_INVALID_ID) {
                    const PirInst *cmp = &fn->insts.data[ciid];
                    if (c->is_fusion_root[iid] == 3u && cmp->operands[0].kind == PIR_OPER_VAL &&
                        cmp->operands[0].u.val < nv) {
                        PirInstId c0i = c->val_def_inst[rv32_canon_val(alias, cmp->operands[0].u.val)];
                        if (c0i != PIR_INVALID_ID) cmp = &fn->insts.data[c0i];
                    }
                    for (uint32_t k = 0u; k < cmp->operand_count; ++k) {
                        if (cmp->operands[k].kind == PIR_OPER_VAL && cmp->operands[k].u.val < nv) {
                            c->val_uses[rv32_canon_val(alias, cmp->operands[k].u.val)]++;
                        }
                    }
                }
            }
            if (inst->op == PIR_OP_SELECT) {
                if ((c->is_fusion_root[iid] == 3u || c->is_fusion_root[iid] == 4u)) {
                    PirValueId bv = PIR_INVALID_ID;
                    if (rv32_match_cneg_select(c, b, alias, inst, false, &bv, NULL, NULL, NULL, NULL) &&
                        bv != PIR_INVALID_ID && bv < nv) {
                        c->val_uses[bv]++;
                    }
                    if (c->is_fusion_root[iid] == 4u && inst->operands[0].kind == PIR_OPER_VAL &&
                        inst->operands[0].u.val < nv) {
                        PirInstId cmp_iid = c->val_def_inst[inst->operands[0].u.val];
                        if (cmp_iid != PIR_INVALID_ID) {
                            const PirInst *cmp = &fn->insts.data[cmp_iid];
                            for (uint32_t k = 0u; k < cmp->operand_count; ++k) {
                                if (cmp->operands[k].kind == PIR_OPER_VAL && cmp->operands[k].u.val < nv) {
                                    c->val_uses[rv32_canon_val(alias, cmp->operands[k].u.val)]++;
                                }
                            }
                        }
                    }
                }
                if ((c->is_fusion_root[iid] == 1u || c->is_fusion_root[iid] == 2u) &&
                    inst->operands[0].kind == PIR_OPER_VAL && inst->operands[0].u.val < nv) {
                    PirInstId cmp_iid = c->val_def_inst[inst->operands[0].u.val];
                    if (cmp_iid != PIR_INVALID_ID) {
                        const PirInst *cmp = &fn->insts.data[cmp_iid];
                        for (uint32_t k = 0u; k < cmp->operand_count; ++k) {
                            if (cmp->operands[k].kind == PIR_OPER_VAL && cmp->operands[k].u.val < nv) {
                                c->val_uses[rv32_canon_val(alias, cmp->operands[k].u.val)]++;
                            }
                        }
                    }
                }
                PirInstId ciid = PIR_INVALID_ID, aiid = PIR_INVALID_ID;
                PirOperand src_op = {0};
                if (rv32_match_bittest_select(c, b, inst, &ciid, &aiid, &src_op, NULL) &&
                    c->inst_fused[ciid]) {
                    if (src_op.kind == PIR_OPER_VAL && src_op.u.val < nv) {
                        c->val_uses[rv32_canon_val(alias, src_op.u.val)]++;
                    }
                }
                PirInstId xiid = PIR_INVALID_ID;
                PirOperand c_op;
                if (rv32_match_xor_select(c, b, inst, &xiid, &c_op) && c->inst_fused[xiid]) {
                    uint32_t cv = 0u;
                    bool imm_ok = rv32_eval_const_u32(c, &c_op, &cv) && fits_simm12((int32_t)cv);
                    if (!imm_ok && c_op.kind == PIR_OPER_VAL && c_op.u.val < nv) {
                        c->val_uses[rv32_canon_val(alias, c_op.u.val)]++;
                    }
                }
            }
            if ((inst->op == PIR_OP_FADD || inst->op == PIR_OP_FSUB) &&
                c->fma_kind && c->fma_kind[iid] != 0u && c->fma_mul_iid[iid] != PIR_INVALID_ID) {
                const PirInst *fm = &fn->insts.data[c->fma_mul_iid[iid]];
                for (uint32_t k = 0u; k < 2u; ++k) {
                    if (fm->operands[k].kind == PIR_OPER_VAL && fm->operands[k].u.val < nv) {
                        c->val_uses[rv32_canon_val(alias, fm->operands[k].u.val)]++;
                    }
                }
            }
            if (inst->op == PIR_OP_FMA && c->is_fusion_root && c->is_fusion_root[iid]) {
                for (uint32_t k = 0u; k < inst->operand_count && k < 3u; ++k) {
                    if (inst->operands[k].kind == PIR_OPER_VAL && inst->operands[k].u.val < nv) {
                        PirValueId fv = rv32_canon_val(alias, inst->operands[k].u.val);
                        PirInstId niid = c->val_def_inst[fv];
                        if (niid != PIR_INVALID_ID && c->inst_fused[niid] &&
                            fn->insts.data[niid].op == PIR_OP_FNEG) {
                            const PirOperand *src = &fn->insts.data[niid].operands[0];
                            if (src->kind == PIR_OPER_VAL && src->u.val < nv) {
                                c->val_uses[rv32_canon_val(alias, src->u.val)]++;
                            }
                        }
                    }
                }
            }
            for (uint32_t k = 0u; k < inst->operand_count; ++k) {
                if (inst->operands[k].kind == PIR_OPER_VAL && inst->operands[k].u.val < nv) {
                    c->val_uses[rv32_canon_val(alias, inst->operands[k].u.val)]++;
                }
            }
            uint32_t nt = (inst->op == PIR_OP_BR) ? 2u
                        : (inst->op == PIR_OP_JMP || inst->op == PIR_OP_SWITCH) ? 1u : 0u;
            for (uint32_t t = 0u; t < nt; ++t) {
                for (uint32_t a = 0u; a < inst->targets[t].arg_count; ++a) {
                    if (inst->targets[t].args[a].kind == PIR_OPER_VAL &&
                        inst->targets[t].args[a].u.val < nv) {
                        c->val_uses[rv32_canon_val(alias, inst->targets[t].args[a].u.val)]++;
                    }
                }
            }
            for (uint32_t k = 0u; k < inst->switch_case_count; ++k) {
                const PirBranchTarget *bt = &inst->switch_cases[k].target;
                for (uint32_t a = 0u; a < bt->arg_count; ++a) {
                    if (bt->args[a].kind == PIR_OPER_VAL && bt->args[a].u.val < nv) {
                        c->val_uses[rv32_canon_val(alias, bt->args[a].u.val)]++;
                    }
                }
            }
        }
    }
}

static void rv32_analyze_fusion(Rv32ISelCtx *c) {
    const PirFunction *fn = c->fn;
    uint32_t nv = fn->values.len;
    uint32_t ni = fn->insts.len;
    uint32_t nb = fn->blocks.len;

    c->val_def_inst    = (PirInstId *)malloc(((size_t)nv + 1u) * sizeof(PirInstId));
    c->val_def_blk     = (uint32_t *)malloc(((size_t)nv + 1u) * sizeof(uint32_t));
    c->val_uses        = (uint32_t *)calloc((size_t)nv + 1u, sizeof(uint32_t));
    c->inst_fused      = (uint8_t *)calloc((size_t)ni + 1u, sizeof(uint8_t));
    c->is_fusion_root  = (uint8_t *)calloc((size_t)ni + 1u, sizeof(uint8_t));
    c->load_signed_ext = (uint8_t *)calloc((size_t)ni + 1u, sizeof(uint8_t));
    c->val_demanded    = (uint32_t *)calloc((size_t)nv + 1u, sizeof(uint32_t));
    c->ext_elided      = (uint8_t *)calloc((size_t)ni + 1u, sizeof(uint8_t));
    c->val_u16_bounded = (uint8_t *)calloc((size_t)nv + 1u, sizeof(uint8_t));
    c->div_for_rem     = (uint32_t *)malloc(((size_t)ni + 1u) * sizeof(uint32_t));
    c->fma_kind        = (uint8_t *)calloc((size_t)ni + 1u, sizeof(uint8_t));
    c->fma_mul_iid     = (PirInstId *)malloc(((size_t)ni + 1u) * sizeof(PirInstId));
    c->fma_mul_side    = (uint8_t *)calloc((size_t)ni + 1u, sizeof(uint8_t));
    c->ptr_disp_base   = (PirValueId *)malloc(((size_t)ni + 1u) * sizeof(PirValueId));
    c->ptr_disp_off    = (int16_t *)calloc((size_t)ni + 1u, sizeof(int16_t));
    c->cmp_inverted    = (uint8_t *)calloc((size_t)ni + 1u, sizeof(uint8_t));
    uint32_t *ptr_folded  = (uint32_t *)calloc((size_t)ni + 1u, sizeof(uint32_t));
    uint8_t  *val_is_base = (uint8_t *)calloc((size_t)nv + 1u, sizeof(uint8_t));
    PirValueId *alias     = (PirValueId *)malloc(((size_t)nv + 1u) * sizeof(PirValueId));
    if (!c->val_def_inst || !c->val_def_blk || !c->val_uses ||
        !c->inst_fused || !c->is_fusion_root || !c->load_signed_ext ||
        !c->val_demanded || !c->ext_elided || !c->val_u16_bounded || !c->div_for_rem ||
        !c->fma_kind || !c->fma_mul_iid || !c->fma_mul_side ||
        !c->ptr_disp_base || !c->ptr_disp_off || !c->cmp_inverted ||
        !ptr_folded || !val_is_base || !alias) abort();

    for (uint32_t v = 0u; v <= nv; ++v) {
        c->val_def_inst[v] = PIR_INVALID_ID;
        c->val_def_blk[v]  = UINT32_MAX;
        alias[v]           = v;
    }
    for (uint32_t i = 0u; i <= ni; ++i) {
        c->div_for_rem[i]   = PIR_INVALID_ID;
        c->fma_mul_iid[i]   = PIR_INVALID_ID;
        c->ptr_disp_base[i] = PIR_INVALID_ID;
    }

    for (uint32_t b = 0u; b < nb; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            const PirInst *inst = &fn->insts.data[iid];
            for (uint32_t r = 0u; r < 2u; ++r) {
                if (inst->results[r] != PIR_INVALID_ID && inst->results[r] < nv) {
                    c->val_def_inst[inst->results[r]] = iid;
                    c->val_def_blk[inst->results[r]]  = b;
                }
            }
        }
    }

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
                    rv32_eval_const_u32(c, &inst->operands[1], &c2)) {
                    uint32_t eff2 = (inst->op == PIR_OP_ADD) ? c2 : (0u - c2);
                    PirValueId base = rv32_canon_val(alias, inst->operands[0].u.val);
                    if (eff2 == 0u) {
                        alias[res] = base;
                        c->inst_fused[iid] = 1u;
                        continue;
                    }
                    PirInstId biid = c->val_def_inst[base];
                    if (biid != PIR_INVALID_ID) {
                        const PirInst *bi = &fn->insts.data[biid];
                        uint32_t c1 = 0u;
                        if ((bi->op == PIR_OP_ADD || bi->op == PIR_OP_SUB) &&
                            bi->ty.kind == PIR_TYPE_SCALAR && bi->ty.u.scalar == PIR_SCALAR_I32 &&
                            !(bi->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) &&
                            bi->operands[0].kind == PIR_OPER_VAL &&
                            rv32_eval_const_u32(c, &bi->operands[1], &c1)) {
                            uint32_t eff1 = (bi->op == PIR_OP_ADD) ? c1 : (0u - c1);
                            if ((uint32_t)(eff1 + eff2) == 0u) {
                                alias[res] = rv32_canon_val(alias, bi->operands[0].u.val);
                                c->inst_fused[iid] = 1u;
                                continue;
                            }
                        }
                    }
                }
            }

            if (inst->op == PIR_OP_ZEXT && inst->operand_count == 1u &&
                inst->operands[0].kind == PIR_OPER_VAL) {
                uint8_t w = rv32_mem_bytes(inst->operands[0].type);
                if (w == 1u || w == 2u) {
                    PirValueId tv = rv32_canon_val(alias, inst->operands[0].u.val);
                    PirInstId tiid = c->val_def_inst[tv];
                    if (tiid != PIR_INVALID_ID && fn->insts.data[tiid].op == PIR_OP_TRUNC &&
                        fn->insts.data[tiid].operands[0].kind == PIR_OPER_VAL) {
                        PirValueId srcv = rv32_canon_val(alias, fn->insts.data[tiid].operands[0].u.val);
                        PirOperand tmp_op = {0};
                        tmp_op.kind = PIR_OPER_VAL;
                        tmp_op.u.val = srcv;
                        if (rv32_is_already_zext_subword(c, &tmp_op, w)) {
                            alias[res] = srcv;
                            c->inst_fused[iid] = 1u;
                            continue;
                        }
                    }
                }
            }
        }
    }

    /* Pass 1b: Single-predecessor CSE for ptr_add(base, shl(idx, k)) (e.g. isort_i16). */
    uint32_t *pred_cnt = (uint32_t *)calloc((size_t)nb + 1u, sizeof(uint32_t));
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
            PirValueId base = rv32_canon_val(alias, inst->operands[0].u.val);
            PirValueId offv = rv32_canon_val(alias, inst->operands[1].u.val);
            PirInstId oiid = c->val_def_inst[offv];
            if (oiid == PIR_INVALID_ID || fn->insts.data[oiid].op != PIR_OP_SHL) continue;
            const PirInst *sh = &fn->insts.data[oiid];
            uint32_t sh_amt = 0u;
            if (sh->operands[0].kind != PIR_OPER_VAL ||
                !rv32_eval_const_u32(c, &sh->operands[1], &sh_amt)) continue;
            PirValueId idx = rv32_canon_val(alias, sh->operands[0].u.val);
            for (uint32_t pj = 0u; pj < pblk->insts.len; ++pj) {
                PirInstId piid = pblk->insts.data[pj];
                if (c->inst_fused[piid]) continue;
                const PirInst *pi = &fn->insts.data[piid];
                if (pi->op != PIR_OP_PTR_ADD || pi->results[0] == PIR_INVALID_ID) continue;
                if (pi->operands[0].kind != PIR_OPER_VAL || pi->operands[1].kind != PIR_OPER_VAL) continue;
                if (rv32_canon_val(alias, pi->operands[0].u.val) != base) continue;
                PirValueId po = rv32_canon_val(alias, pi->operands[1].u.val);
                PirInstId poiid = c->val_def_inst[po];
                if (poiid == PIR_INVALID_ID || fn->insts.data[poiid].op != PIR_OP_SHL) continue;
                const PirInst *psh = &fn->insts.data[poiid];
                uint32_t psh_amt = 0u;
                if (psh->operands[0].kind == PIR_OPER_VAL &&
                    rv32_canon_val(alias, psh->operands[0].u.val) == idx &&
                    rv32_eval_const_u32(c, &psh->operands[1], &psh_amt) &&
                    psh_amt == sh_amt) {
                    alias[inst->results[0]] = rv32_canon_val(alias, pi->results[0]);
                    c->inst_fused[iid] = 1u;
                    break;
                }
            }
        }
    }

    /* Pass 1c: Counted-IV non-wrapping zext/sext(trunc_W(iv + 1)) elimination.
     * Mathematical invariant: if iv starts at c0 in [MIN_W, MAX_W - 1], steps by +1,
     * and exits on iv_next >= lim with lim <= MAX_W, then iv + 1 NEVER overflows W bits. */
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
        PirValueId v_next = rv32_canon_val(alias, cmp->operands[0].u.val);
        PirInstId niid = c->val_def_inst[v_next];
        if (niid == PIR_INVALID_ID || c->val_def_blk[v_next] != b) continue;
        const PirInst *ext_i = &fn->insts.data[niid];
        if (ext_i->op != PIR_OP_ZEXT && ext_i->op != PIR_OP_SEXT) continue;
        bool is_sext = (ext_i->op == PIR_OP_SEXT);
        if (is_sext && cmp->op != PIR_OP_CMP_GE_S && cmp->op != PIR_OP_CMP_LT_S) continue;
        uint8_t w = rv32_mem_bytes(ext_i->operands[0].type);
        if ((w != 1u && w != 2u) || ext_i->operands[0].kind != PIR_OPER_VAL) continue;
        PirInstId tiid = c->val_def_inst[rv32_canon_val(alias, ext_i->operands[0].u.val)];
        if (tiid == PIR_INVALID_ID || fn->insts.data[tiid].op != PIR_OP_TRUNC) continue;
        if (fn->insts.data[tiid].operands[0].kind != PIR_OPER_VAL) continue;
        PirValueId v_add = rv32_canon_val(alias, fn->insts.data[tiid].operands[0].u.val);
        PirInstId aiid = c->val_def_inst[v_add];
        if (aiid == PIR_INVALID_ID || c->val_def_blk[v_add] != b) continue;
        const PirInst *add_i = &fn->insts.data[aiid];
        uint32_t step = 0u;
        if (add_i->op != PIR_OP_ADD || (add_i->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) ||
            add_i->operands[0].kind != PIR_OPER_VAL ||
            !rv32_eval_const_u32(c, &add_i->operands[1], &step) || step != 1u) continue;
        PirValueId iv = add_i->operands[0].u.val;
        uint32_t param_idx = UINT32_MAX;
        for (uint32_t pi = 0u; pi < blk->params.len; ++pi) {
            if (blk->params.data[pi] == iv) { param_idx = pi; break; }
        }
        if (param_idx == UINT32_MAX) continue;

        /* Verify limit <= MAX_W (and for signed, in signed W range). */
        const PirOperand *lim = &cmp->operands[1];
        bool lim_ok = false;
        if (!is_sext) {
            lim_ok = rv32_is_already_zext_subword(c, lim, w);
        } else {
            lim_ok = rv32_is_already_sext_subword(c, lim, w);
        }
        if (!lim_ok) continue;

        /* Verify latch branch target: backedge goes on false for GE, true for LT. */
        uint32_t cont_blk = (cmp->op == PIR_OP_CMP_GE_S || cmp->op == PIR_OP_CMP_GE_U)
                            ? term->targets[1].target : term->targets[0].target;
        const PirBranchTarget *back_bt = NULL;
        if (cont_blk == b) {
            const PirBranchTarget *bt = (cmp->op == PIR_OP_CMP_GE_S || cmp->op == PIR_OP_CMP_GE_U)
                                        ? &term->targets[1] : &term->targets[0];
            if (param_idx < bt->arg_count && bt->args[param_idx].kind == PIR_OPER_VAL &&
                rv32_canon_val(alias, bt->args[param_idx].u.val) == v_next) {
                back_bt = bt;
            }
        } else if (cont_blk < nb && pred_cnt[cont_blk] == 1u &&
                   fn->blocks.data[cont_blk].insts.len == 1u) {
            const PirInst *ej = &fn->insts.data[fn->blocks.data[cont_blk].insts.data[0]];
            if (ej->op == PIR_OP_JMP && ej->targets[0].target == b &&
                param_idx < ej->targets[0].arg_count &&
                ej->targets[0].args[param_idx].kind == PIR_OPER_VAL &&
                rv32_canon_val(alias, ej->targets[0].args[param_idx].u.val) == v_next) {
                back_bt = &ej->targets[0];
            }
        }
        if (!back_bt) continue;

        /* Verify ALL other incoming edges to blk pass a constant c0 in [MIN_W, MAX_W - 1]. */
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
                if (&pt->targets[t] == back_bt) continue;
                if (param_idx >= pt->targets[t].arg_count) { all_entries_ok = false; break; }
                const PirOperand *aop = &pt->targets[t].args[param_idx];
                /* Also unwrap single-pred preheader block parameter pass-through (e.g. .pre_8(%ph)). */
                uint32_t c0_u = 0u;
                bool got_c0 = rv32_eval_const_u32(c, aop, &c0_u);
                if (!got_c0 && aop->kind == PIR_OPER_VAL && pred_cnt[pb] == 1u &&
                    sole_pred[pb] < nb && sole_pred[pb] != pb) {
                    uint32_t ppidx = UINT32_MAX;
                    for (uint32_t k = 0u; k < pblk->params.len; ++k) {
                        if (pblk->params.data[k] == aop->u.val) { ppidx = k; break; }
                    }
                    if (ppidx != UINT32_MAX) {
                        const PirBlock *gp = &fn->blocks.data[sole_pred[pb]];
                        if (gp->insts.len > 0u) {
                            const PirInst *gpt = &fn->insts.data[gp->insts.data[gp->insts.len - 1u]];
                            uint32_t gnt = (gpt->op == PIR_OP_BR) ? 2u : (gpt->op == PIR_OP_JMP) ? 1u : 0u;
                            for (uint32_t gt = 0u; gt < gnt; ++gt) {
                                if (gpt->targets[gt].target == pb && ppidx < gpt->targets[gt].arg_count) {
                                    got_c0 = rv32_eval_const_u32(c, &gpt->targets[gt].args[ppidx], &c0_u);
                                }
                            }
                        }
                    }
                }
                int32_t c0_s = (int32_t)c0_u;
                if (!got_c0 || c0_s < min_c0 || c0_s > max_c0) {
                    all_entries_ok = false;
                    break;
                }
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

    /* Prune zero-operand mul_wide / mul (e.g. upper 64-bit halves of mul.i128(zext, zext))
     * and collapse their dead carry-addition chains (add(x, 0) -> x, cmp_lt_u(x, x) -> 0). */
    uint8_t *val_is_zero = (uint8_t *)calloc((size_t)nv + 1u, sizeof(uint8_t));
    uint8_t *zero_prod   = (uint8_t *)calloc((size_t)ni + 1u, sizeof(uint8_t));
    if (!val_is_zero || !zero_prod) abort();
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
                               val_is_zero[rv32_canon_val(alias, op0->u.val)] != 0u);
                    bool z1 = (op1->kind == PIR_OPER_IMM_INT && pir_isel_eval_imm_u32(op1) == 0u) ||
                              (op1->kind == PIR_OPER_VAL && op1->u.val < nv &&
                               val_is_zero[rv32_canon_val(alias, op1->u.val)] != 0u);
                    if (z0 || z1) {
                        val_is_zero[r0] = 1u;
                        if (inst->results[1] != PIR_INVALID_ID && inst->results[1] < nv) {
                            val_is_zero[inst->results[1]] = 1u;
                        }
                        zero_prod[iid] = 1u;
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
                               val_is_zero[rv32_canon_val(alias, op0->u.val)] != 0u);
                    bool z1 = (op1->kind == PIR_OPER_IMM_INT && pir_isel_eval_imm_u32(op1) == 0u) ||
                              (op1->kind == PIR_OPER_VAL && op1->u.val < nv &&
                               val_is_zero[rv32_canon_val(alias, op1->u.val)] != 0u);
                    if (z0 || z1) {
                        val_is_zero[r0] = 1u;
                        zero_prod[iid] = 1u;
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
                               val_is_zero[rv32_canon_val(alias, op0->u.val)] != 0u);
                    bool z1 = (op1->kind == PIR_OPER_IMM_INT && pir_isel_eval_imm_u32(op1) == 0u) ||
                              (op1->kind == PIR_OPER_VAL && op1->u.val < nv &&
                               val_is_zero[rv32_canon_val(alias, op1->u.val)] != 0u);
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
                            zchanged = true;
                        } else if (keep->kind == PIR_OPER_VAL && keep->u.val < nv &&
                                   keep->type.kind == PIR_TYPE_SCALAR &&
                                   keep->type.u.scalar == inst->ty.u.scalar) {
                            PirValueId src = rv32_canon_val(alias, keep->u.val);
                            if (src != r0) {
                                alias[r0] = src;
                                c->inst_fused[iid] = 1u;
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
                               val_is_zero[rv32_canon_val(alias, op1->u.val)] != 0u);
                    bool same = (op0->kind == PIR_OPER_VAL && op1->kind == PIR_OPER_VAL &&
                                 op0->u.val < nv && op1->u.val < nv &&
                                 rv32_canon_val(alias, op0->u.val) == rv32_canon_val(alias, op1->u.val));
                    if (z1 || same) {
                        val_is_zero[r0] = 1u;
                        zero_prod[iid] = 1u;
                        zchanged = true;
                    }
                    continue;
                }

                if ((inst->op == PIR_OP_ZEXT || inst->op == PIR_OP_SEXT || inst->op == PIR_OP_TRUNC) &&
                    inst->operand_count == 1u) {
                    const PirOperand *op0 = &inst->operands[0];
                    bool z0 = (op0->kind == PIR_OPER_IMM_INT && pir_isel_eval_imm_u32(op0) == 0u) ||
                              (op0->kind == PIR_OPER_VAL && op0->u.val < nv &&
                               val_is_zero[rv32_canon_val(alias, op0->u.val)] != 0u);
                    if (z0) {
                        val_is_zero[r0] = 1u;
                        zero_prod[iid] = 1u;
                        zchanged = true;
                    }
                    continue;
                }
            }
        }
        if (!zchanged) break;
    }

    /* Apply canonical aliases directly to val_vreg[] so both mat_op() and branch pcopies use them. */
    for (uint32_t v = 0u; v < nv; ++v) {
        PirValueId r = rv32_canon_val(alias, v);
        if (r != v) {
            c->val_vreg[v] = c->val_vreg[r];
        }
    }
    /* Suppress dead TRUNC / SHL / ADD / pruned zero-mul chains whose outputs have 0 live uses. */
    rv32_recompute_uses(c, alias);
    for (uint32_t pass = 0u; pass < 6u; ++pass) {
        bool any = false;
        for (uint32_t iid = 0u; iid < ni; ++iid) {
            if (c->inst_fused[iid]) continue;
            const PirInst *inst = &fn->insts.data[iid];
            if (inst->results[0] == PIR_INVALID_ID || inst->results[0] >= nv) continue;
            if (c->val_uses[rv32_canon_val(alias, inst->results[0])] > 0u) continue;
            if (inst->op == PIR_OP_MUL_WIDE_U || inst->op == PIR_OP_MUL_WIDE_S) {
                if (zero_prod[iid] &&
                    (inst->results[1] == PIR_INVALID_ID || inst->results[1] >= nv ||
                     c->val_uses[rv32_canon_val(alias, inst->results[1])] == 0u)) {
                    c->inst_fused[iid] = 1u;
                    any = true;
                }
            } else if (zero_prod[iid] || pir_isel_is_pure_dce_op(inst)) {
                c->inst_fused[iid] = 1u;
                any = true;
            }
        }
        if (!any) break;
        rv32_recompute_uses(c, alias);
    }
    free(val_is_zero);
    free(zero_prod);

    /* Record which values are provably bounded in [0, 65535] (for MIR LSR end-ptr safety). */
    for (uint32_t v = 0u; v < nv; ++v) {
        PirOperand tmp = {0};
        tmp.kind = PIR_OPER_VAL;
        tmp.u.val = rv32_canon_val(alias, v);
        if (rv32_is_already_zext_subword(c, &tmp, 2u)) {
            c->val_u16_bounded[v] = 1u;
        }
    }

    /* Pass 1d: Demanded-bits backward fixed-point to elide dead subword SEXT/ZEXT. */
    pir_isel_compute_demanded_bits32(fn, alias, c->inst_fused, c->val_demanded);

    for (uint32_t iid = 0u; iid < ni; ++iid) {
        if (c->inst_fused[iid]) continue;
        const PirInst *inst = &fn->insts.data[iid];
        if ((inst->op == PIR_OP_SEXT || inst->op == PIR_OP_ZEXT) &&
            inst->operand_count == 1u && inst->operands[0].kind == PIR_OPER_VAL &&
            inst->results[0] != PIR_INVALID_ID && inst->results[0] < nv) {
            uint8_t sw = rv32_mem_bytes(inst->operands[0].type);
            if (sw == 1u || sw == 2u) {
                uint32_t wmask = (sw == 1u) ? 0xFFu : 0xFFFFu;
                if ((c->val_demanded[inst->results[0]] & ~wmask) == 0u) {
                    c->ext_elided[iid] = 1u;
                }
            }
        }
    }

    /* Pass 2a: sext(load i8/i16) (including loads also stored/truncated at <=W),
     * ptr_add/alloca address folding, cmp/fcmp + br fusion, bit-test select fusion, div+rem CSE. */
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
                PirValueId lv = inst->operands[k].u.val;
                PirInstId liid = c->val_def_inst[lv];
                if (liid == PIR_INVALID_ID) continue;
                const PirInst *ld = &fn->insts.data[liid];
                if (ld->op != PIR_OP_LOAD) continue;
                uint8_t lw = rv32_mem_bytes(ld->ty);
                if (lw != 1u && lw != 2u) continue;
                if ((inst->op == PIR_OP_SEXT || inst->op == PIR_OP_SITOFP) && k == 0u) {
                    load_has_sext[liid] = 1u;
                } else if (inst->op == PIR_OP_STORE && k == 0u && rv32_mem_bytes(inst->ty) <= lw) {
                    /* Store only reads low lw bytes — sign-extended load is identical. */
                } else if (inst->op == PIR_OP_TRUNC && k == 0u && rv32_mem_bytes(inst->ty) <= lw) {
                    /* Truncate <= lw bytes — sign-extended load is identical. */
                } else {
                    load_bad_use[liid] = 1u;
                }
            }
            /* Any branch-arg use of a load value conservatively blocks load_signed_ext. */
            uint32_t nt = (inst->op == PIR_OP_BR) ? 2u
                        : (inst->op == PIR_OP_JMP || inst->op == PIR_OP_SWITCH) ? 1u : 0u;
            for (uint32_t t = 0u; t < nt; ++t) {
                for (uint32_t a = 0u; a < inst->targets[t].arg_count; ++a) {
                    if (inst->targets[t].args[a].kind == PIR_OPER_VAL &&
                        inst->targets[t].args[a].u.val < nv) {
                        PirInstId liid = c->val_def_inst[inst->targets[t].args[a].u.val];
                        if (liid != PIR_INVALID_ID) load_bad_use[liid] = 1u;
                    }
                }
            }
        }
    }
    for (uint32_t iid = 0u; iid < ni; ++iid) {
        if (load_has_sext[iid] && !load_bad_use[iid]) {
            c->load_signed_ext[iid] = 1u;
        }
    }
    for (uint32_t iid = 0u; iid < ni; ++iid) {
        if (c->inst_fused[iid]) continue;
        const PirInst *inst = &fn->insts.data[iid];
        if (inst->op == PIR_OP_SEXT && inst->operand_count == 1u &&
            inst->operands[0].kind == PIR_OPER_VAL && inst->operands[0].u.val < nv &&
            inst->results[0] != PIR_INVALID_ID && inst->results[0] < nv &&
            alias[inst->results[0]] == inst->results[0]) {
            PirValueId lv = rv32_canon_val(alias, inst->operands[0].u.val);
            PirInstId liid = c->val_def_inst[lv];
            if (liid != PIR_INVALID_ID && c->load_signed_ext[liid]) {
                c->val_vreg[inst->results[0]] = c->val_vreg[lv];
                c->inst_fused[iid] = 1u;
            }
        }
    }
    free(load_has_sext);
    free(load_bad_use);

    /* Pass 1e: Same-block indexed-displacement ptr_add(base, [shl(]add(idx, disp)[, sh)]) -> disp(p0)
     * when p0 = ptr_add(base, [shl(]idx[, sh)]) already exists earlier in the same block.
     * Exact modulo 2^32 for 32-bit pointers! */
    for (uint32_t b = 0u; b < nb; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            if (c->inst_fused[iid]) continue;
            const PirInst *inst = &fn->insts.data[iid];
            if (inst->op != PIR_OP_PTR_ADD || inst->results[0] == PIR_INVALID_ID) continue;
            if (inst->operands[0].kind != PIR_OPER_VAL || inst->operands[1].kind != PIR_OPER_VAL) continue;
            PirValueId base_v = rv32_canon_val(alias, inst->operands[0].u.val);
            PirValueId off_v  = rv32_canon_val(alias, inst->operands[1].u.val);
            PirInstId oiid    = c->val_def_inst[off_v];
            uint32_t sh_amt   = 0u;
            bool has_shl      = false;
            if (oiid != PIR_INVALID_ID && fn->insts.data[oiid].op == PIR_OP_SHL &&
                !(fn->insts.data[oiid].flags & PIR_FLAG_TRAP) &&
                fn->insts.data[oiid].operands[0].kind == PIR_OPER_VAL &&
                rv32_eval_const_u32(c, &fn->insts.data[oiid].operands[1], &sh_amt) &&
                sh_amt >= 1u && sh_amt <= 3u) {
                has_shl = true;
                off_v   = rv32_canon_val(alias, fn->insts.data[oiid].operands[0].u.val);
                oiid    = c->val_def_inst[off_v];
            }
            if (oiid == PIR_INVALID_ID || c->val_def_blk[off_v] != b) continue;
            const PirInst *oi = &fn->insts.data[oiid];
            if (oi->op != PIR_OP_ADD || (oi->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U))) continue;
            if (oi->operands[0].kind != PIR_OPER_VAL || oi->operands[1].kind != PIR_OPER_IMM_INT) continue;
            if (rv32_mem_bytes(oi->ty) != 4u) continue;
            int64_t disp = (int64_t)(int32_t)pir_isel_eval_imm_u32(&oi->operands[1]);
            int64_t scaled_disp = has_shl ? (disp << sh_amt) : disp;
            if (scaled_disp == 0 || scaled_disp < -2048 || scaled_disp > 2047) continue;
            PirValueId idx_v = rv32_canon_val(alias, oi->operands[0].u.val);
            for (uint32_t k = 0u; k < j; ++k) {
                PirInstId piid = blk->insts.data[k];
                if (c->inst_fused[piid]) continue;
                const PirInst *pi = &fn->insts.data[piid];
                if (pi->op != PIR_OP_PTR_ADD || pi->results[0] == PIR_INVALID_ID) continue;
                if (pi->operands[0].kind != PIR_OPER_VAL || pi->operands[1].kind != PIR_OPER_VAL) continue;
                if (rv32_canon_val(alias, pi->operands[0].u.val) != base_v) continue;
                PirValueId p_off = rv32_canon_val(alias, pi->operands[1].u.val);
                if (has_shl) {
                    PirInstId pshi = c->val_def_inst[p_off];
                    uint32_t psh_a = 0u;
                    if (pshi == PIR_INVALID_ID || fn->insts.data[pshi].op != PIR_OP_SHL ||
                        fn->insts.data[pshi].operands[0].kind != PIR_OPER_VAL ||
                        !rv32_eval_const_u32(c, &fn->insts.data[pshi].operands[1], &psh_a) ||
                        psh_a != sh_amt) continue;
                    p_off = rv32_canon_val(alias, fn->insts.data[pshi].operands[0].u.val);
                }
                if (p_off == idx_v) {
                    c->ptr_disp_base[iid] = pi->results[0];
                    c->ptr_disp_off[iid]  = (int16_t)scaled_disp;
                    break;
                }
            }
        }
    }
    for (uint32_t iid = 0u; iid < ni; ++iid) {
        if (c->ptr_disp_base[iid] == PIR_INVALID_ID) continue;
        PirValueId cur_base = c->ptr_disp_base[iid];
        int64_t total_off   = (int64_t)c->ptr_disp_off[iid];
        uint32_t hops       = 0u;
        bool ok             = true;
        while (hops < 32u) {
            PirInstId biid = c->val_def_inst[rv32_canon_val(alias, cur_base)];
            if (biid == PIR_INVALID_ID || c->ptr_disp_base[biid] == PIR_INVALID_ID) break;
            total_off += (int64_t)c->ptr_disp_off[biid];
            cur_base = c->ptr_disp_base[biid];
            hops++;
            if (total_off < -2048 || total_off > 2047) { ok = false; break; }
        }
        if (ok && hops < 32u) {
            c->ptr_disp_base[iid] = cur_base;
            c->ptr_disp_off[iid]  = (int16_t)total_off;
        } else {
            c->ptr_disp_base[iid] = PIR_INVALID_ID;
            c->ptr_disp_off[iid]  = 0;
        }
    }

    for (uint32_t b = 0u; b < nb; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            if (c->inst_fused[iid]) continue;
            const PirInst *inst = &fn->insts.data[iid];

            if (inst->op == PIR_OP_LOAD || inst->op == PIR_OP_STORE) {
                const PirOperand *pop = (inst->op == PIR_OP_LOAD) ? &inst->operands[0] : &inst->operands[1];
                if (pop->kind == PIR_OPER_VAL) {
                    PirInstId piid = c->val_def_inst[pop->u.val];
                    if (piid != PIR_INVALID_ID) {
                        const PirInst *pi = &fn->insts.data[piid];
                        if (pi->op == PIR_OP_ALLOCA_PTR && c->alloca_slot &&
                            c->alloca_slot[piid] != UINT32_MAX) {
                            ptr_folded[piid]++;
                        } else if (pi->op == PIR_OP_PTR_ADD && c->ptr_disp_base[piid] != PIR_INVALID_ID) {
                            ptr_folded[piid]++;
                            PirValueId bv = rv32_canon_val(alias, c->ptr_disp_base[piid]);
                            if (bv < nv) val_is_base[bv] = 1u;
                        } else {
                            PirIselConstPtrChain chain;
                            pir_isel_trace_const_ptr_chain(fn, NULL, c->val_def_inst, pop->u.val,
                                                           -2048, 2047, NULL, NULL, NULL, &chain);
                            if (chain.steps > 0u) {
                                ptr_folded[piid]++;
                                PirInstId biid = c->val_def_inst[chain.base_val];
                                bool is_al = (biid != PIR_INVALID_ID &&
                                              fn->insts.data[biid].op == PIR_OP_ALLOCA_PTR &&
                                              c->alloca_slot && c->alloca_slot[biid] != UINT32_MAX);
                                if (!is_al && chain.base_val < nv) val_is_base[chain.base_val] = 1u;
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
                    if (rv32_match_cmp64_br(c, b, ciid, true, NULL)) {
                        c->is_fusion_root[iid] = 2u;
                    } else if ((cmp->op >= PIR_OP_CMP_EQ && cmp->op <= PIR_OP_CMP_GE_U) ||
                               (cmp->op >= PIR_OP_FCMP_OEQ && cmp->op <= PIR_OP_FCMP_UGE &&
                                cmp->op != PIR_OP_FCMP_ONE && cmp->op != PIR_OP_FCMP_UEQ) ||
                               (cmp->op >= PIR_OP_ADD_OVF_S && cmp->op <= PIR_OP_MUL_OVF_U &&
                                cv == cmp->results[1] && j > 0u && blk->insts.data[j - 1u] == ciid)) {
                        c->inst_fused[ciid]    = 1u;
                        c->is_fusion_root[iid] = 1u;
                    } else if ((cmp->op == PIR_OP_XOR || cmp->op == PIR_OP_CMP_EQ) &&
                               cmp->operand_count == 2u && cmp->operands[0].kind == PIR_OPER_VAL) {
                        uint32_t ik = 0u;
                        bool is_inv = (cmp->op == PIR_OP_XOR && rv32_eval_const_u32(c, &cmp->operands[1], &ik) && ik == 1u) ||
                                      (cmp->op == PIR_OP_CMP_EQ && rv32_eval_const_u32(c, &cmp->operands[1], &ik) && ik == 0u);
                        if (is_inv && cmp->operands[0].u.val < nv) {
                            PirValueId c0v = rv32_canon_val(alias, cmp->operands[0].u.val);
                            PirInstId c0i  = c->val_def_inst[c0v];
                            if (c0i != PIR_INVALID_ID && c->val_def_blk[c0v] == b &&
                                c->val_uses[c0v] == 1u && !c->inst_fused[c0i] && !c->is_fusion_root[c0i]) {
                                const PirInst *ic = &fn->insts.data[c0i];
                                if (ic->op >= PIR_OP_CMP_EQ && ic->op <= PIR_OP_CMP_GE_U &&
                                    ic->ty.kind == PIR_TYPE_SCALAR) {
                                    c->inst_fused[ciid]    = 1u;
                                    c->inst_fused[c0i]     = 1u;
                                    c->is_fusion_root[iid] = 3u;
                                }
                            }
                        }
                    }
                }
            }

            /* Branchless abs(d), bit-test SELECT, and fused CMP + CMOV SELECT fusion. */
            if (inst->op == PIR_OP_SELECT) {
                PirInstId abs_cmp = PIR_INVALID_ID, abs_sub = PIR_INVALID_ID;
                PirValueId abs_neg_v = PIR_INVALID_ID;
                if (rv32_match_abs_select(c, inst, &abs_cmp, &abs_sub, NULL, &abs_neg_v)) {
                    PirValueId cv = rv32_canon_val(alias, inst->operands[0].u.val);
                    if (c->val_def_blk[cv] == b && c->val_uses[cv] == 1u &&
                        !c->inst_fused[abs_cmp] && !c->is_fusion_root[abs_cmp]) {
                        c->inst_fused[abs_cmp] = 1u;
                    }
                    PirValueId nvc = rv32_canon_val(alias, abs_neg_v);
                    if (c->val_def_blk[nvc] == b && c->val_uses[nvc] == 1u &&
                        !c->inst_fused[abs_sub] && !c->is_fusion_root[abs_sub]) {
                        c->inst_fused[abs_sub] = 1u;
                    }
                } else {
                    bool matched_bt = false;
                    PirInstId ciid = PIR_INVALID_ID, aiid = PIR_INVALID_ID;
                    if (rv32_match_bittest_select(c, b, inst, &ciid, &aiid, NULL, NULL)) {
                        matched_bt = true;
                        PirValueId cv = inst->operands[0].u.val;
                        PirValueId av = fn->insts.data[ciid].operands[0].u.val;
                        if (c->val_uses[cv] == 1u && !c->inst_fused[ciid]) {
                            c->inst_fused[ciid] = 1u;
                            if (c->val_uses[av] == 1u && !c->inst_fused[aiid]) {
                                c->inst_fused[aiid] = 1u;
                            }
                        }
                    }
                    bool matched_xor = false;
                    PirInstId xiid = PIR_INVALID_ID;
                    if (rv32_match_xor_select(c, b, inst, &xiid, NULL)) {
                        matched_xor = true;
                        if (c->val_uses[inst->operands[1].u.val] == 1u && !c->inst_fused[xiid]) {
                            c->inst_fused[xiid] = 1u;
                        }
                    }
                    uint32_t fv_imm = 0u;
                    bool fv_is_zero = rv32_eval_const_u32(c, &inst->operands[2], &fv_imm) && fv_imm == 0u;
                    if (!matched_bt && !matched_xor && !fv_is_zero) {
                        PirInstId cn_fused[5];
                        uint32_t cn_nf = 0u;
                        if (rv32_match_cneg_select(c, b, alias, inst, true,
                                                   NULL, NULL, NULL, cn_fused, &cn_nf)) {
                            for (uint32_t fk = 0u; fk < cn_nf; ++fk) c->inst_fused[cn_fused[fk]] = 1u;
                            c->is_fusion_root[iid] = 3u;
                            if (inst->operands[0].kind == PIR_OPER_VAL && inst->operands[0].u.val < nv) {
                                PirValueId cv = rv32_canon_val(alias, inst->operands[0].u.val);
                                PirInstId cmp_i = c->val_def_inst[cv];
                                if (cmp_i != PIR_INVALID_ID && c->val_def_blk[cv] == b &&
                                    c->val_uses[cv] == 1u && !c->inst_fused[cmp_i] && !c->is_fusion_root[cmp_i]) {
                                    const PirInst *cmp = &fn->insts.data[cmp_i];
                                    if (cmp->op >= PIR_OP_CMP_EQ && cmp->op <= PIR_OP_CMP_GE_U) {
                                        c->inst_fused[cmp_i]   = 1u;
                                        c->is_fusion_root[iid] = 4u;
                                    }
                                }
                            }
                        } else {
                            PirInstId cmp_iid = PIR_INVALID_ID;
                            bool swap = false;
                            if (rv32_match_cmp_select(c, b, inst, &cmp_iid, &swap)) {
                                c->inst_fused[cmp_iid] = 1u;
                                c->is_fusion_root[iid] = swap ? 2u : 1u;
                            }
                        }
                    }
                }
            }

            /* RV32 FMA fusion: single-use same-block [fast] FMUL feeding [fast] FADD / FSUB -> fmadd/fmsub/fnmsub. */
            if (c->target && c->target->caps.has_hw_fma &&
                (inst->op == PIR_OP_FADD || inst->op == PIR_OP_FSUB) &&
                (inst->flags & PIR_FLAG_FAST) != 0u &&
                pir_isel_is_fp_type(inst->ty)) {
                uint8_t fw = rv32_vreg_bytes(inst->ty);
                if (fw == 4u || c->target->caps.has_hw_f64) {
                    PirInstId best_miid = PIR_INVALID_ID;
                    uint32_t  best_side = 0u;
                    uint32_t  best_pos  = 0u;
                    for (uint32_t side = 0u; side < 2u; ++side) {
                        if (inst->operands[side].kind != PIR_OPER_VAL) continue;
                        PirValueId mv = rv32_canon_val(alias, inst->operands[side].u.val);
                        PirInstId miid = c->val_def_inst[mv];
                        if (miid == PIR_INVALID_ID || c->val_def_blk[mv] != b) continue;
                        if (c->val_uses[mv] != 1u || c->inst_fused[miid] || c->is_fusion_root[miid]) continue;
                        const PirInst *fm = &fn->insts.data[miid];
                        if (fm->op == PIR_OP_FMUL && (fm->flags & PIR_FLAG_FAST) != 0u &&
                            rv32_vreg_bytes(fm->ty) == fw) {
                            uint32_t pos = 0u;
                            for (uint32_t kk = 0u; kk < j; ++kk) {
                                if (blk->insts.data[kk] == miid) { pos = kk + 1u; break; }
                            }
                            if (best_miid == PIR_INVALID_ID || pos > best_pos) {
                                best_miid = miid;
                                best_side = side;
                                best_pos  = pos;
                            }
                        }
                    }
                    if (best_miid != PIR_INVALID_ID) {
                        c->inst_fused[best_miid] = 1u;
                        c->fma_mul_iid[iid]      = best_miid;
                        c->fma_mul_side[iid]     = (uint8_t)best_side;
                        c->fma_kind[iid]         = (inst->op == PIR_OP_FADD) ? 1u
                                                 : (best_side == 0u) ? 2u : 3u;
                    }
                }
            }

            /* RV32 FMA + FNEG fusion: single-use same-block FNEG feeding PIR_OP_FMA -> fmsub/fnmsub/fnmadd. */
            if (c->target && c->target->caps.has_hw_fma &&
                inst->op == PIR_OP_FMA && inst->operand_count == 3u &&
                pir_isel_is_fp_type(inst->ty) && !c->inst_fused[iid] && !c->is_fusion_root[iid]) {
                uint8_t fw = rv32_vreg_bytes(inst->ty);
                if (fw == 4u || c->target->caps.has_hw_f64) {
                    for (uint32_t fk = 0u; fk < 3u; ++fk) {
                        if (inst->operands[fk].kind != PIR_OPER_VAL) continue;
                        PirValueId fv = rv32_canon_val(alias, inst->operands[fk].u.val);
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
            }

            /* Same-block DIV + REM CSE: r = a - q * b (2 cycles vs 16 cycles on RV32M!). */
            if (c->target->caps.has_hw_div && c->target->arch != PIR_ARCH_RV32EC &&
                (inst->op == PIR_OP_REM_S || inst->op == PIR_OP_REM_U)) {
                PirOpcode want_div = (inst->op == PIR_OP_REM_S) ? PIR_OP_DIV_S : PIR_OP_DIV_U;
                uint32_t start = (j > 16u) ? (j - 16u) : 0u;
                for (uint32_t k = j; k > start; --k) {
                    PirInstId diid = blk->insts.data[k - 1u];
                    const PirInst *di = &fn->insts.data[diid];
                    if (di->op == want_div && di->ty.kind == inst->ty.kind &&
                        di->ty.u.scalar == inst->ty.u.scalar &&
                        di->operands[0].kind == inst->operands[0].kind &&
                        di->operands[1].kind == inst->operands[1].kind &&
                        ((di->operands[0].kind == PIR_OPER_VAL &&
                          di->operands[0].u.val == inst->operands[0].u.val) ||
                         (di->operands[0].kind == PIR_OPER_IMM_INT &&
                          pir_isel_eval_imm_u32(&di->operands[0]) == pir_isel_eval_imm_u32(&inst->operands[0]))) &&
                        ((di->operands[1].kind == PIR_OPER_VAL &&
                          di->operands[1].u.val == inst->operands[1].u.val) ||
                         (di->operands[1].kind == PIR_OPER_IMM_INT &&
                          pir_isel_eval_imm_u32(&di->operands[1]) == pir_isel_eval_imm_u32(&inst->operands[1])))) {
                        /* Only reuse if DIV already enforced at least as strong trap guards as REM. */
                        if (pir_isel_div_rem_flags_compat(inst->op == PIR_OP_REM_S, di->flags, inst->flags)) {
                            c->div_for_rem[iid] = diid;
                            break;
                        }
                    }
                }
            }
        }
    }

    /* Pass 2b: suppress PTR_ADD chain whose every use folded into LOAD/STORE, then ALLOCA_PTR. */
    for (uint32_t pass = 0u; pass < 8u; ++pass) {
        bool prog = false;
        for (uint32_t iid = 0u; iid < ni; ++iid) {
            if (c->inst_fused[iid]) continue;
            const PirInst *inst = &fn->insts.data[iid];
            if (inst->op == PIR_OP_PTR_ADD && inst->results[0] != PIR_INVALID_ID &&
                !val_is_base[inst->results[0]] &&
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
            }
        }
        if (!prog) break;
    }
    for (uint32_t iid = 0u; iid < ni; ++iid) {
        const PirInst *inst = &fn->insts.data[iid];
        if (inst->op == PIR_OP_ALLOCA_PTR && inst->results[0] != PIR_INVALID_ID &&
            c->val_uses[inst->results[0]] > 0u &&
            ptr_folded[iid] == c->val_uses[inst->results[0]]) {
            c->inst_fused[iid] = 1u;
        }
    }

    /* Pass 2c: fuse single-use same-block PIR_OP_CONST into standalone CMP_* when immediate fits,
     * and suppress dead PIR_OP_CONST whose uses were all folded into fused instructions. */
    rv32_recompute_uses(c, alias);
    for (uint32_t b = 0u; b < nb; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            const PirInst *inst = &fn->insts.data[iid];
            if (c->inst_fused[iid]) continue;
            if (inst->op == PIR_OP_CONST && inst->results[0] != PIR_INVALID_ID &&
                c->val_uses[inst->results[0]] == 0u) {
                c->inst_fused[iid] = 1u;
                continue;
            }
            if (inst->op >= PIR_OP_CMP_EQ && inst->op <= PIR_OP_CMP_GE_U) {
                uint8_t w = rv32_mem_bytes(inst->ty);
                bool is_s = (inst->op == PIR_OP_CMP_LT_S || inst->op == PIR_OP_CMP_LE_S ||
                             inst->op == PIR_OP_CMP_GT_S || inst->op == PIR_OP_CMP_GE_S);
                int32_t imm = 0;
                PirInstId ciid = PIR_INVALID_ID;
                if (rv32_try_cmp_const(c, &inst->operands[1], w, is_s, false, &imm, &ciid) &&
                    ciid != PIR_INVALID_ID && c->val_def_blk[inst->operands[1].u.val] == b &&
                    rv32_cmp_imm_fits(inst->op, imm, w)) {
                    c->inst_fused[ciid] = 1u;
                }
            }
        }
    }

    /* Suppress pure dead SHL/ADD left over after ptr_disp_base folding. */
    for (uint32_t pass = 0u; pass < 3u; ++pass) {
        rv32_recompute_uses(c, alias);
        bool any = false;
        for (uint32_t iid = 0u; iid < ni; ++iid) {
            if (c->inst_fused[iid]) continue;
            const PirInst *inst = &fn->insts.data[iid];
            if (!pir_isel_inst_can_trap(inst) &&
                (inst->op == PIR_OP_SHL || inst->op == PIR_OP_ADD || inst->op == PIR_OP_PTR_ADD) &&
                inst->results[0] != PIR_INVALID_ID) {
                PirValueId rv = rv32_canon_val(alias, inst->results[0]);
                if (c->val_uses[rv] == 0u && val_is_base[rv] == 0u) {
                    c->inst_fused[iid] = 1u;
                    any = true;
                }
            }
        }
        if (!any) break;
    }

    /* Pass 2d: Omit trailing `xori 1` on materialized CMP_{GE,LE,GT} when EVERY use is an
     * unfused BR or unfused/cneg short-branch CMOV SELECT. */
    {
        uint8_t *val_bad_inv     = (uint8_t *)calloc((size_t)nv + 1u, sizeof(uint8_t));
        uint8_t *val_has_inv_use = (uint8_t *)calloc((size_t)nv + 1u, sizeof(uint8_t));
        if (!val_bad_inv || !val_has_inv_use) abort();
        for (uint32_t b = 0u; b < nb; ++b) {
            const PirBlock *blk = &fn->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                PirInstId iid = blk->insts.data[j];
                const PirInst *inst = &fn->insts.data[iid];
                if (c->inst_fused[iid]) {
                    for (uint32_t k = 0u; k < inst->operand_count; ++k) {
                        if (inst->operands[k].kind == PIR_OPER_VAL && inst->operands[k].u.val < nv) {
                            val_bad_inv[rv32_canon_val(alias, inst->operands[k].u.val)] = 1u;
                        }
                    }
                    continue;
                }
                bool is_unfused_br = (inst->op == PIR_OP_BR && !c->is_fusion_root[iid]);
                bool is_inv_sel = false;
                if (inst->op == PIR_OP_SELECT && rv32_rclass(inst->ty) == MREG_CLASS_GP) {
                    if (c->is_fusion_root[iid] == 3u) {
                        is_inv_sel = true;
                    } else if (c->is_fusion_root[iid] == 0u) {
                        uint32_t ti = 0u, fi = 0u;
                        bool tz = rv32_eval_const_u32(c, &inst->operands[1], &ti) && ti == 0u;
                        bool fz = rv32_eval_const_u32(c, &inst->operands[2], &fi) && fi == 0u;
                        bool bt = rv32_match_bittest_select(c, b, inst, NULL, NULL, NULL, NULL);
                        bool xr = rv32_match_xor_select(c, b, inst, NULL, NULL);
                        bool ab = rv32_match_abs_select(c, inst, NULL, NULL, NULL, NULL);
                        if (!tz && !fz && !bt && !xr && !ab) is_inv_sel = true;
                    }
                }
                for (uint32_t k = 0u; k < inst->operand_count; ++k) {
                    if (inst->operands[k].kind != PIR_OPER_VAL || inst->operands[k].u.val >= nv) continue;
                    PirValueId v = rv32_canon_val(alias, inst->operands[k].u.val);
                    if (k == 0u && (is_unfused_br || is_inv_sel)) val_has_inv_use[v] = 1u;
                    else                                          val_bad_inv[v] = 1u;
                }
                uint32_t nt = (inst->op == PIR_OP_BR) ? 2u
                            : (inst->op == PIR_OP_JMP || inst->op == PIR_OP_SWITCH) ? 1u : 0u;
                for (uint32_t t = 0u; t < nt; ++t) {
                    for (uint32_t a = 0u; a < inst->targets[t].arg_count; ++a) {
                        if (inst->targets[t].args[a].kind == PIR_OPER_VAL &&
                            inst->targets[t].args[a].u.val < nv) {
                            val_bad_inv[rv32_canon_val(alias, inst->targets[t].args[a].u.val)] = 1u;
                        }
                    }
                }
                for (uint32_t k = 0u; k < inst->switch_case_count; ++k) {
                    const PirBranchTarget *bt = &inst->switch_cases[k].target;
                    for (uint32_t a = 0u; a < bt->arg_count; ++a) {
                        if (bt->args[a].kind == PIR_OPER_VAL && bt->args[a].u.val < nv) {
                            val_bad_inv[rv32_canon_val(alias, bt->args[a].u.val)] = 1u;
                        }
                    }
                }
            }
        }
        for (uint32_t iid = 0u; iid < ni; ++iid) {
            if (c->inst_fused[iid] || c->is_fusion_root[iid]) continue;
            const PirInst *inst = &fn->insts.data[iid];
            if (inst->ty.kind != PIR_TYPE_SCALAR || inst->results[0] == PIR_INVALID_ID ||
                inst->results[0] >= nv) continue;
            if (inst->op != PIR_OP_CMP_GE_S && inst->op != PIR_OP_CMP_GE_U &&
                inst->op != PIR_OP_CMP_LE_S && inst->op != PIR_OP_CMP_LE_U &&
                inst->op != PIR_OP_CMP_GT_S && inst->op != PIR_OP_CMP_GT_U) {
                continue;
            }
            PirValueId rv = rv32_canon_val(alias, inst->results[0]);
            if (val_has_inv_use[rv] && !val_bad_inv[rv]) {
                uint8_t w = rv32_mem_bytes(inst->ty);
                bool is_s = (inst->op == PIR_OP_CMP_LE_S || inst->op == PIR_OP_CMP_GT_S ||
                             inst->op == PIR_OP_CMP_GE_S);
                int32_t imm = 0;
                bool has_imm = rv32_try_cmp_const(c, &inst->operands[1], w, is_s, true, &imm, NULL) &&
                               rv32_cmp_imm_fits(inst->op, imm, w);
                bool emits_xori = (inst->op == PIR_OP_CMP_GE_S || inst->op == PIR_OP_CMP_GE_U) ||
                                  ((inst->op == PIR_OP_CMP_LE_S || inst->op == PIR_OP_CMP_LE_U) && !has_imm) ||
                                  ((inst->op == PIR_OP_CMP_GT_S || inst->op == PIR_OP_CMP_GT_U) && has_imm && imm != 0);
                if (emits_xori) c->cmp_inverted[iid] = 1u;
            }
        }
        free(val_bad_inv);
        free(val_has_inv_use);
    }

    free(ptr_folded);
    free(val_is_base);
    free(alias);
}

/* Emit conditional trap: if (rs1 <cond> rs2) trap! (rs2 == MVREG_NONE uses x0/zero). */
static void emit_bcc_trap(Rv32ISelCtx *c, MCond cond, MVReg rs1, MVReg rs2, uint32_t loc) {
    uint32_t trap_blk = mfunc_new_block(c->mf, "trap");
    uint32_t ok_blk   = mfunc_new_block(c->mf, "ok");

    emit(c, minst_make_4(MI_RV32_BCC, 4u, loc,
        mop_cond(cond), mop_vreg_use(rs1), (rs2 == MVREG_NONE) ? mop_preg_use(RV32_ZERO) : mop_vreg_use(rs2), mop_block(trap_blk)));

    emit(c, minst_make_1(MI_RV32_J, 4u, loc, mop_block(ok_blk)));

    mfunc_add_edge(c->mf, c->cur_mblk, trap_blk);
    mfunc_add_edge(c->mf, c->cur_mblk, ok_blk);

    MInst tr = minst_make(MI_RV32_UNIMP, 4u, loc);
    mblock_push(&c->mf->blocks.data[trap_blk], tr);

    c->cur_mblk = ok_blk;
}

static MCond rv32_swap_cmp_cond(MCond cc) {
    if (cc == MCOND_LT) return MCOND_GT;
    if (cc == MCOND_GT) return MCOND_LT;
    if (cc == MCOND_LE) return MCOND_GE;
    if (cc == MCOND_GE) return MCOND_LE;
    if (cc == MCOND_CC) return MCOND_HI;
    if (cc == MCOND_HI) return MCOND_CC;
    if (cc == MCOND_LS) return MCOND_CS;
    if (cc == MCOND_CS) return MCOND_LS;
    return cc;
}

static bool rv32_val_matches_clamp_arm(const Rv32ISelCtx *c, PirValueId x_v,
                                       const PirOperand *arm_op) {
    if (arm_op->kind != PIR_OPER_VAL || arm_op->u.val >= c->fn->values.len) return false;
    PirValueId av = rv32_peel_copy(c, arm_op->u.val);
    if (av == x_v) return true;
    /* Chained two-sided clamp: y = select(x > HI, HI, select(x < LO, LO, x)). */
    PirInstId ai = c->val_def_inst[av];
    if (ai != PIR_INVALID_ID && c->val_def_blk[av] == c->cur_pblk) {
        const PirInst *sel2 = &c->fn->insts.data[ai];
        if (sel2->op == PIR_OP_SELECT && sel2->operand_count == 3u) {
            uint32_t tmp = 0u;
            bool t_c = rv32_eval_const_u32(c, &sel2->operands[1], &tmp);
            bool f_c = rv32_eval_const_u32(c, &sel2->operands[2], &tmp);
            if (t_c && !f_c && sel2->operands[2].kind == PIR_OPER_VAL &&
                sel2->operands[2].u.val < c->fn->values.len &&
                rv32_peel_copy(c, sel2->operands[2].u.val) == x_v) {
                return true;
            }
            if (f_c && !t_c && sel2->operands[1].kind == PIR_OPER_VAL &&
                sel2->operands[1].u.val < c->fn->values.len &&
                rv32_peel_copy(c, sel2->operands[1].u.val) == x_v) {
                return true;
            }
        }
    }
    return false;
}

/* Recognize genuine constant-bound clamp patterns:
 *   select(x > K, K, x), select(x >= K, K, x), select(x < K, K, x), select(x <= K, K, x),
 *   plus inverted polarities and off-by-one canonicalizations (x >= K+1 ? K : x, x <= K-1 ? K : x),
 *   where |K| >= 16 and the common (in-range) arm is x (or a chained clamp of x). */
static bool rv32_is_const_clamp_select(const Rv32ISelCtx *c, const PirInst *cmp,
                                       const PirOperand *def_op, const PirOperand *cmv_op,
                                       uint8_t sel_w, MCond cc_clamp) {
    if (cmp->op < PIR_OP_CMP_LT_S || cmp->op > PIR_OP_CMP_GE_U ||
        cmp->ty.kind != PIR_TYPE_SCALAR || cmp->operand_count != 2u) {
        return false;
    }
    if (def_op->kind != PIR_OPER_VAL) return false;
    uint32_t k_cl_raw = 0u;
    if (!rv32_eval_const_u32(c, cmv_op, &k_cl_raw)) return false;

    uint32_t k_cmp_raw = 0u;
    bool l_const = rv32_eval_const_u32(c, &cmp->operands[0], &k_cmp_raw);
    bool r_const = false;
    if (!l_const) {
        r_const = rv32_eval_const_u32(c, &cmp->operands[1], &k_cmp_raw);
    }
    if (!l_const && !r_const) return false;

    const PirOperand *x_op = l_const ? &cmp->operands[1] : &cmp->operands[0];
    if (x_op->kind != PIR_OPER_VAL || x_op->u.val >= c->fn->values.len) return false;
    PirValueId x_v = rv32_peel_copy(c, x_op->u.val);
    if (!rv32_val_matches_clamp_arm(c, x_v, def_op)) return false;

    MCond x_cc = l_const ? rv32_swap_cmp_cond(cc_clamp) : cc_clamp;
    uint8_t cw = rv32_mem_bytes(cmp->ty);
    bool is_signed = (x_cc == MCOND_LT || x_cc == MCOND_LE || x_cc == MCOND_GT || x_cc == MCOND_GE);

    if (is_signed) {
        int64_t s_cmp = (cw == 1u) ? (int64_t)(int8_t)k_cmp_raw
                      : (cw == 2u) ? (int64_t)(int16_t)k_cmp_raw : (int64_t)(int32_t)k_cmp_raw;
        int64_t s_cl  = (sel_w == 1u) ? (int64_t)(int8_t)k_cl_raw
                      : (sel_w == 2u) ? (int64_t)(int16_t)k_cl_raw : (int64_t)(int32_t)k_cl_raw;
        if (x_cc == MCOND_GT || x_cc == MCOND_GE) {
            bool match_k = (s_cl == s_cmp) || (x_cc == MCOND_GE && s_cl == s_cmp - 1);
            return match_k && s_cl >= 16;
        }
        if (x_cc == MCOND_LT || x_cc == MCOND_LE) {
            bool match_k = (s_cl == s_cmp) || (x_cc == MCOND_LE && s_cl == s_cmp + 1);
            return match_k && (s_cl <= -16 || s_cl >= 16);
        }
        return false;
    }

    uint32_t cmask = (cw == 1u) ? 0xFFu : (cw == 2u) ? 0xFFFFu : 0xFFFFFFFFu;
    uint32_t smask = (sel_w == 1u) ? 0xFFu : (sel_w == 2u) ? 0xFFFFu : 0xFFFFFFFFu;
    uint32_t u_cmp = k_cmp_raw & cmask;
    uint32_t u_cl  = k_cl_raw & smask;
    if (x_cc == MCOND_HI || x_cc == MCOND_CS) {
        bool match_k = (u_cl == u_cmp) || (x_cc == MCOND_CS && u_cmp > 0u && u_cl == u_cmp - 1u);
        return match_k && u_cl >= 16u;
    }
    if (x_cc == MCOND_CC || x_cc == MCOND_LS) {
        bool match_k = (u_cl == u_cmp) || (x_cc == MCOND_LS && u_cmp < 0xFFFFFFFFu && u_cl == u_cmp + 1u);
        return match_k && u_cl >= 16u;
    }
    return false;
}

static void rv32_record_clamp_split(Rv32ISelCtx *c, uint32_t orig_mb,
                                    uint32_t cont_mb, uint32_t cold_mb) {
    uint32_t need = orig_mb;
    if (cont_mb > need) need = cont_mb;
    if (cold_mb > need) need = cold_mb;
    need += 1u;
    if (need > c->clamp_map_cap) {
        uint32_t ncap = c->clamp_map_cap ? c->clamp_map_cap : 32u;
        while (ncap < need) ncap *= 2u;
        uint32_t *nc = (uint32_t *)realloc(c->clamp_cont_of, (size_t)ncap * sizeof(uint32_t));
        uint8_t  *ni = (uint8_t *)realloc(c->clamp_is_cont, (size_t)ncap * sizeof(uint8_t));
        uint8_t  *nl = (uint8_t *)realloc(c->clamp_is_cold, (size_t)ncap * sizeof(uint8_t));
        if (!nc || !ni || !nl) abort();
        for (uint32_t k = c->clamp_map_cap; k < ncap; ++k) {
            nc[k] = UINT32_MAX;
            ni[k] = 0u;
            nl[k] = 0u;
        }
        c->clamp_cont_of = nc;
        c->clamp_is_cont = ni;
        c->clamp_is_cold = nl;
        c->clamp_map_cap = ncap;
    }
    c->clamp_cont_of[orig_mb] = cont_mb;
    c->clamp_is_cont[cont_mb] = 1u;
    c->clamp_is_cold[cold_mb] = 1u;
    c->clamp_count++;
}

static void rv32_emit_cold_clamp(Rv32ISelCtx *c, MVReg dst, MVReg def_v,
                                 MOperand lo, MOperand ro, MCond cc,
                                 bool reuse_lo, bool reuse_ro, int32_t clamp_val,
                                 uint32_t loc) {
    uint32_t orig_mb = c->cur_mblk;
    uint32_t cold_mb = mfunc_new_block(c->mf, "clamp_c");
    uint32_t cont_mb = mfunc_new_block(c->mf, "clamp_k");

    emit_copy(c, dst, def_v, 4u, loc);
    MOperand b_lo = (lo.kind == MOP_VREG && lo.u.vreg == def_v) ? mop_vreg_use(dst) : lo;
    MOperand b_ro = (ro.kind == MOP_VREG && ro.u.vreg == def_v) ? mop_vreg_use(dst) : ro;
    emit(c, minst_make_4(MI_RV32_BCC, 4u, loc, mop_cond(cc), b_lo, b_ro, mop_block(cold_mb)));
    emit(c, minst_make_1(MI_RV32_J, 4u, loc, mop_block(cont_mb)));
    mfunc_add_edge(c->mf, orig_mb, cold_mb);
    mfunc_add_edge(c->mf, orig_mb, cont_mb);

    c->cur_mblk = cold_mb;
    if (reuse_lo && lo.kind == MOP_VREG) {
        emit_copy(c, dst, lo.u.vreg, 4u, loc);
    } else if (reuse_ro && ro.kind == MOP_VREG) {
        emit_copy(c, dst, ro.u.vreg, 4u, loc);
    } else {
        emit_li(c, dst, clamp_val, loc);
    }
    emit(c, minst_make_1(MI_RV32_J, 4u, loc, mop_block(cont_mb)));
    mfunc_add_edge(c->mf, cold_mb, cont_mb);

    rv32_record_clamp_split(c, orig_mb, cont_mb, cold_mb);
    c->cur_mblk = cont_mb;
}

static void rv32_place_cold_blocks(MFunc *mf, const uint32_t *cont_of,
                                   const uint8_t *is_cont, const uint8_t *is_cold,
                                   uint32_t map_cap, uint32_t clamp_count) {
    uint32_t nb = mf->blocks.len;
    if (clamp_count == 0u || nb <= 1u) return;

    uint32_t *new_order  = (uint32_t *)malloc((size_t)nb * sizeof(uint32_t));
    uint32_t *old_to_new = (uint32_t *)malloc((size_t)nb * sizeof(uint32_t));
    uint8_t  *visited    = (uint8_t *)calloc((size_t)nb, sizeof(uint8_t));
    MBlock   *reordered  = (MBlock *)malloc((size_t)nb * sizeof(MBlock));
    if (!new_order || !old_to_new || !visited || !reordered) abort();

    uint32_t out_n = 0u;
    for (uint32_t b = 0u; b < nb; ++b) {
        bool cold_b = (b < map_cap && is_cold[b] != 0u);
        bool cont_b = (b < map_cap && is_cont[b] != 0u);
        if (visited[b] || cold_b || cont_b) continue;
        uint32_t cur = b;
        while (cur < nb && !visited[cur]) {
            visited[cur] = 1u;
            new_order[out_n++] = cur;
            uint32_t nxt = (cur < map_cap) ? cont_of[cur] : UINT32_MAX;
            if (nxt < nb && !visited[nxt]) cur = nxt;
            else                           break;
        }
    }
    for (uint32_t b = 0u; b < nb; ++b) {
        bool cold_b = (b < map_cap && is_cold[b] != 0u);
        if (!visited[b] && !cold_b) {
            visited[b] = 1u;
            new_order[out_n++] = b;
        }
    }
    for (uint32_t b = 0u; b < nb; ++b) {
        if (!visited[b]) {
            visited[b] = 1u;
            new_order[out_n++] = b;
        }
    }

    for (uint32_t i = 0u; i < nb; ++i) {
        old_to_new[new_order[i]] = i;
        reordered[i] = mf->blocks.data[new_order[i]];
        reordered[i].id = i;
    }
    memcpy(mf->blocks.data, reordered, (size_t)nb * sizeof(MBlock));

    for (uint32_t b = 0u; b < nb; ++b) {
        MBlock *blk = &mf->blocks.data[b];
        for (uint32_t s = 0u; s < blk->succs.len; ++s) {
            if (blk->succs.data[s] < nb) blk->succs.data[s] = old_to_new[blk->succs.data[s]];
        }
        for (uint32_t p = 0u; p < blk->preds.len; ++p) {
            if (blk->preds.data[p] < nb) blk->preds.data[p] = old_to_new[blk->preds.data[p]];
        }
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            MInst *ins = &blk->insts.data[j];
            for (uint8_t k = 0u; k < ins->op_count; ++k) {
                if (ins->ops[k].kind == MOP_BLOCK && ins->ops[k].u.block_id < nb) {
                    ins->ops[k].u.block_id = old_to_new[ins->ops[k].u.block_id];
                }
            }
        }
    }
    for (uint32_t ji = 0u; ji < mf->jtables.len; ++ji) {
        MJTable *jt = &mf->jtables.data[ji];
        if (jt->default_blk < nb) jt->default_blk = old_to_new[jt->default_blk];
        for (uint32_t ti = 0u; ti < jt->num_entries; ++ti) {
            if (jt->targets[ti] < nb) jt->targets[ti] = old_to_new[jt->targets[ti]];
        }
    }

    free(new_order);
    free(old_to_new);
    free(visited);
    free(reordered);
}

/* =========================================================================
 * Parallel Copy Emission for Block Arguments
 * ========================================================================= */

static MVReg mat_op_cb(void *ctx, const PirOperand *op, uint32_t loc) {
    return mat_op((Rv32ISelCtx *)ctx, op, loc);
}

static void emit_branch_pcopy(Rv32ISelCtx *c, const PirBranchTarget *bt, uint32_t loc) {
    pir_isel_emit_branch_pcopy(c->mf, c->fn, c->cur_mblk, c->val_vreg, bt, loc, mat_op_cb, c);
}

/* Return MBlock target for a conditional branch edge, creating a trampoline if it carries block args. */
static uint32_t resolve_edge_target(Rv32ISelCtx *c, const PirBranchTarget *bt, uint32_t loc) {
    return pir_isel_resolve_edge_target(c->mf, c->fn, c->pir_to_mblk, &c->cur_mblk,
                                        c->val_vreg, bt, MI_RV32_J, loc, mat_op_cb, c);
}

/* =========================================================================
 * Calls (ILP32D Calling Convention + Variadic + Multi-Reg Return)
 * ========================================================================= */

static MVReg emit_normalize_subword(Rv32ISelCtx *c, MVReg v, PirType ty, bool is_signed, uint32_t loc) {
    if (ty.kind != PIR_TYPE_SCALAR ||
        (ty.u.scalar != PIR_SCALAR_I8 && ty.u.scalar != PIR_SCALAR_I16)) {
        return v;
    }
    uint32_t sh = (ty.u.scalar == PIR_SCALAR_I8) ? 24u : 16u;
    if (!is_signed && ty.u.scalar == PIR_SCALAR_I8) {
        MVReg res = new_gp(c);
        emit(c, minst_make_3(MI_RV32_ANDI, 4u, loc, mop_vreg_def(res), mop_vreg_use(v), mop_imm(255)));
        return res;
    }
    MVReg tmp = new_gp(c), res = new_gp(c);
    emit(c, minst_make_3(MI_RV32_SLLI, 4u, loc, mop_vreg_def(tmp), mop_vreg_use(v), mop_imm((int64_t)sh)));
    emit(c, minst_make_3(is_signed ? MI_RV32_SRAI : MI_RV32_SRLI, 4u, loc,
        mop_vreg_def(res), mop_vreg_use(tmp), mop_imm((int64_t)sh)));
    return res;
}

static void emit_f64_to_gp_pair(Rv32ISelCtx *c, MVReg fval, MVReg *out_lo, MVReg *out_hi, uint32_t loc) {
    uint32_t sl = get_f64_xfer_slot(c);
    emit(c, minst_make_2(MI_STORE_SLOT, 8u, loc, mop_vreg_use(fval), mop_slot(sl)));
    MVReg addr = new_gp(c);
    emit(c, minst_make_3(MI_FRAME_ADDR, 4u, loc, mop_vreg_def(addr), mop_slot(sl), mop_imm(0)));
    *out_lo = new_gp(c);
    *out_hi = new_gp(c);
    emit(c, minst_make_3(MI_RV32_LD, 4u, loc, mop_vreg_def(*out_lo), mop_vreg_use(addr), mop_imm(0)));
    emit(c, minst_make_3(MI_RV32_LD, 4u, loc, mop_vreg_def(*out_hi), mop_vreg_use(addr), mop_imm(4)));
}

static void rv32_vreg_spec(PirType ty, MRegClass *out_rc, uint8_t *out_bytes) {
    *out_rc    = rv32_rclass(ty);
    *out_bytes = rv32_vreg_bytes(ty);
}

static void emit_rv32_libcall2(Rv32ISelCtx *c, const char *name,
                               MVReg lhs, MVReg rhs, MVReg dst, uint32_t loc) {
    c->mf->has_calls = true;
    MVReg pa = new_gp(c); c->mf->vregs.data[pa].fixed_preg = RV32_A0;
    MVReg pb = new_gp(c); c->mf->vregs.data[pb].fixed_preg = RV32_A1;
    MPCopyEntry ents[2];
    memset(ents, 0, sizeof(ents));
    ents[0].dst = pa; ents[0].src = lhs; ents[0].rclass = MREG_CLASS_GP; ents[0].byte_size = 4u;
    ents[1].dst = pb; ents[1].src = rhs; ents[1].rclass = MREG_CLASS_GP; ents[1].byte_size = 4u;
    uint32_t pid = mfunc_add_pcopy(c->mf, ents, 2u);
    MInst pc = minst_make(MI_PCOPY, 4u, loc);
    pc.aux_id = pid;
    emit(c, pc);
    MInst cl = minst_make_1(MI_RV32_CALL, 4u, loc, mop_sym(name, 0, true, false, false));
    cl.is_call = true;
    emit(c, cl);
    emit(c, minst_make_2(MI_COPY, 4u, loc, mop_vreg_def(dst), mop_preg_use(RV32_A0)));
}

static uint32_t rv32e_naf_encode(uint32_t odd, int8_t digits[33], uint32_t *out_nz) {
    /* Textbook Non-Adjacent Form for odd u in [1, 0x80000000].
     * For u <= 2^31, max nonzero bit <= 31 and highest nonzero digit is +1. */
    uint64_t v = (uint64_t)odd;
    uint32_t len = 0u, nz = 0u;
    while (v != 0u && len < 33u) {
        if ((v & 1u) != 0u) {
            int8_t d = ((v & 3u) == 1u) ? (int8_t)1 : (int8_t)-1;
            digits[len++] = d;
            nz++;
            v = (d > 0) ? (v - 1u) : (v + 1u);
        } else {
            digits[len++] = 0;
        }
        v >>= 1u;
    }
    *out_nz = nz;
    return len;
}

static bool emit_rv32e_mul_const(Rv32ISelCtx *c, MVReg dst, MVReg x, uint32_t cv, uint32_t loc) {
    if (cv == 0u) {
        emit_li(c, dst, 0, loc);
        return true;
    }
    if (cv == 1u) {
        emit_copy(c, dst, x, 4u, loc);
        return true;
    }
    if (cv == 0xFFFFFFFFu) {
        emit(c, minst_make_3(MI_RV32_SUB, 4u, loc,
            mop_vreg_def(dst), mop_preg_use(RV32_ZERO), mop_vreg_use(x)));
        return true;
    }

    /* Compare Horner-NAF cost of +cv vs -cv (stripping trailing zeros first). */
    uint32_t s_pos = 0u, odd_pos = cv;
    while ((odd_pos & 1u) == 0u) { odd_pos >>= 1u; s_pos++; }
    uint32_t neg_cv = 0u - cv;
    uint32_t s_neg = 0u, odd_neg = neg_cv;
    while ((odd_neg & 1u) == 0u) { odd_neg >>= 1u; s_neg++; }

    int8_t d_pos[33], d_neg[33];
    uint32_t len_pos = 0u, nz_pos = 0u, cost_pos = UINT32_MAX;
    uint32_t len_neg = 0u, nz_neg = 0u, cost_neg = UINT32_MAX;
    if (odd_pos <= 0x80000000u) {
        len_pos  = rv32e_naf_encode(odd_pos, d_pos, &nz_pos);
        cost_pos = 2u * (nz_pos - 1u) + (s_pos > 0u ? 1u : 0u);
    }
    if (odd_neg <= 0x80000000u) {
        len_neg  = rv32e_naf_encode(odd_neg, d_neg, &nz_neg);
        cost_neg = 2u * (nz_neg - 1u) + (s_neg > 0u ? 1u : 0u) + 1u;
    }

    bool use_neg = (cost_neg < cost_pos);
    uint32_t best_cost = use_neg ? cost_neg : cost_pos;
    if (best_cost > 12u) return false;

    const int8_t *digits = use_neg ? d_neg : d_pos;
    uint32_t len = use_neg ? len_neg : len_pos;
    uint32_t nz  = use_neg ? nz_neg  : nz_pos;
    uint32_t sh  = use_neg ? s_neg   : s_pos;

    /* Emit Horner MSB-to-LSB: uses only 1 live accumulator alongside x. */
    MVReg acc = x;
    uint32_t prev_bit = len - 1u; /* highest nonzero digit is always +1 */
    uint32_t rem_nz = nz - 1u;
    for (uint32_t bi = prev_bit; bi-- > 0u; ) {
        if (digits[bi] == 0) continue;
        rem_nz--;
        uint32_t step_sh = prev_bit - bi;
        MVReg t = new_gp(c);
        emit(c, minst_make_3(MI_RV32_SLLI, 4u, loc,
            mop_vreg_def(t), mop_vreg_use(acc), mop_imm((int64_t)step_sh)));
        bool is_final = (rem_nz == 0u && sh == 0u && !use_neg);
        MVReg next = is_final ? dst : new_gp(c);
        emit(c, minst_make_3(digits[bi] > 0 ? MI_RV32_ADD : MI_RV32_SUB, 4u, loc,
            mop_vreg_def(next), mop_vreg_use(t), mop_vreg_use(x)));
        acc = next;
        prev_bit = bi;
    }
    if (sh > 0u) {
        MVReg next = use_neg ? new_gp(c) : dst;
        emit(c, minst_make_3(MI_RV32_SLLI, 4u, loc,
            mop_vreg_def(next), mop_vreg_use(acc), mop_imm((int64_t)sh)));
        acc = next;
    }
    if (use_neg) {
        emit(c, minst_make_3(MI_RV32_SUB, 4u, loc,
            mop_vreg_def(dst), mop_preg_use(RV32_ZERO), mop_vreg_use(acc)));
    }
    return true;
}

static bool try_inline_rv32_mem_call(Rv32ISelCtx *c, const PirInst *inst, uint32_t loc) {
    if (inst->op != PIR_OP_CALL || inst->operand_count != 4u ||
        inst->operands[0].kind != PIR_OPER_SYM || !inst->operands[0].u.sym.is_func ||
        !inst->operands[0].u.sym.name || inst->operands[0].u.sym.offset != 0) {
        return false;
    }
    const char *name = inst->operands[0].u.sym.name;
    bool is_cpy = (strcmp(name, "memcpy") == 0);
    bool is_mov = (strcmp(name, "memmove") == 0);
    if (!is_cpy && !is_mov) return false;
    uint32_t fi = pir_mod_find_func(c->mod, &inst->operands[0]);
    if (fi != PIR_INVALID_ID &&
        (c->mod->funcs.data[fi].is_defined || c->mod->funcs.data[fi].is_weak_extern)) {
        return false;
    }
    if (inst->operands[3].kind != PIR_OPER_IMM_INT ||
        (inst->operands[3].u.imm_int.is_negative && inst->operands[3].u.imm_int.lo != 0u) ||
        inst->operands[3].u.imm_int.hi != 0u) {
        return false;
    }
    uint64_t n64 = inst->operands[3].u.imm_int.lo;
    uint32_t max_n = is_cpy ? 16u : 12u;
    if (n64 > max_n) return false;
    uint32_t n = (uint32_t)n64;

    MVReg dst = mat_op(c, &inst->operands[1], loc);
    MVReg src = mat_op(c, &inst->operands[2], loc);
    if (n > 0u) {
        if (is_cpy) {
            uint32_t off = 0u;
            while (off < n) {
                uint8_t cw = (n - off >= 4u) ? 4u : (n - off >= 2u) ? 2u : 1u;
                MVReg t = new_gp(c);
                MInst ld = minst_make_3(MI_RV32_LD, cw, loc,
                    mop_vreg_def(t), mop_vreg_use(src), mop_imm((int64_t)off));
                ld.is_signed = false;
                emit(c, ld);
                emit(c, minst_make_3(MI_RV32_ST, cw, loc,
                    mop_vreg_use(t), mop_vreg_use(dst), mop_imm((int64_t)off)));
                off += cw;
            }
        } else {
            MVReg vals[6];
            uint8_t cws[6];
            uint32_t offs[6];
            uint32_t nc = 0u, off = 0u;
            while (off < n) {
                uint8_t cw = (n - off >= 4u) ? 4u : (n - off >= 2u) ? 2u : 1u;
                vals[nc] = new_gp(c);
                cws[nc]  = cw;
                offs[nc] = off;
                MInst ld = minst_make_3(MI_RV32_LD, cw, loc,
                    mop_vreg_def(vals[nc]), mop_vreg_use(src), mop_imm((int64_t)off));
                ld.is_signed = false;
                emit(c, ld);
                off += cw;
                nc++;
            }
            for (uint32_t k = 0u; k < nc; ++k) {
                emit(c, minst_make_3(MI_RV32_ST, cws[k], loc,
                    mop_vreg_use(vals[k]), mop_vreg_use(dst), mop_imm((int64_t)offs[k])));
            }
        }
    }
    if (inst->results[0] != PIR_INVALID_ID) {
        emit_copy(c, c->val_vreg[inst->results[0]], dst, 4u, loc);
    }
    return true;
}

static void isel_call(Rv32ISelCtx *c, const PirInst *inst, uint32_t loc) {
    if (try_inline_rv32_mem_call(c, inst, loc)) return;
    bool is_ind = (inst->op == PIR_OP_CALL_INDIRECT);
    bool is_rv32e = (c->target->arch == PIR_ARCH_RV32EC);
    uint32_t max_gp_args = is_rv32e ? 6u : 8u;
    uint64_t stk_align = is_rv32e ? 4u : 16u;

    c->mf->has_calls = true;

    PirCallSigInfo csig;
    pir_isel_collect_call_sig(c->mod, inst, &csig);
    PirType ret_ty                 = inst->ty;
    bool is_variadic               = csig.is_variadic;
    uint32_t fixed_params          = csig.fixed_count;
    const PirParamDecl *callee_params = csig.params;
    uint32_t callee_param_count    = csig.param_count;

    uint32_t nargs = inst->operand_count - 1u;

    MVReg ind_target_v = MVREG_NONE;
    if (is_ind) {
        ind_target_v = mat_op(c, &inst->operands[0], loc);
    }

    /* Evaluate all argument vregs first before writing fixed physical regs. */
    typedef struct {
        MVReg    vreg;
        MVReg    vreg_hi;     /* Second word if f64 split into GP regs */
        bool     is_f64_gp;   /* f64 passed via GP regs (variadic or FP reg overflow) */
        bool     is_f32_gp;   /* f32 passed via GP reg (FP reg overflow) */
        bool     in_reg;
        bool     hi_on_stack; /* f64 split across a7 and sp+0 */
        MPReg    preg;
        MPReg    preg_hi;
        uint64_t stk_off;
        uint8_t  width;
        bool     is_fp;
    } CallArgPlan;

    CallArgPlan *plans = nargs ? (CallArgPlan *)calloc(nargs, sizeof(CallArgPlan)) : NULL;
    if (nargs && !plans) abort();

    uint32_t gp_idx = 0u;
    uint32_t fp_idx = 0u;
    uint64_t stk_off = 0u;

    for (uint32_t i = 0u; i < nargs; ++i) {
        const PirOperand *aop = &inst->operands[1u + i];
        PirType aty = aop->type;
        bool is_va_arg = is_variadic && (i >= fixed_params);
        CallArgPlan *pl = &plans[i];

        MVReg v = mat_op(c, aop, loc);

        if (aty.kind == PIR_TYPE_SCALAR && aty.u.scalar == PIR_SCALAR_F32) {
            pl->width = 4u;
            pl->is_fp = true;
            pl->vreg  = v;
            if (!is_va_arg && fp_idx < 8u) {
                pl->in_reg = true;
                pl->preg   = RV32_FP(10u + fp_idx++);
            } else if (gp_idx < 8u) {
                MVReg gv = new_gp(c);
                emit(c, minst_make_2(MI_RV32_FMV_X_W, 4u, loc, mop_vreg_def(gv), mop_vreg_use(v)));
                pl->vreg      = gv;
                pl->is_fp     = false;
                pl->is_f32_gp = true;
                pl->in_reg    = true;
                pl->preg      = RV32_GP(10u + gp_idx++);
            } else {
                pl->in_reg  = false;
                pl->stk_off = stk_off;
                stk_off += 4u;
            }
        } else if (aty.kind == PIR_TYPE_SCALAR && aty.u.scalar == PIR_SCALAR_F64) {
            pl->width = 8u;
            pl->is_fp = true;
            pl->vreg  = v;
            if (!is_va_arg && fp_idx < 8u) {
                pl->in_reg = true;
                pl->preg   = RV32_FP(10u + fp_idx++);
            } else {
                /* Variadic f64 (always GP, even-reg aligned) or non-variadic f64 overflow. */
                if (is_va_arg && (gp_idx & 1u) != 0u && gp_idx < 8u) {
                    gp_idx++;
                }
                if (gp_idx + 2u <= 8u) {
                    MVReg vlo = MVREG_NONE, vhi = MVREG_NONE;
                    emit_f64_to_gp_pair(c, v, &vlo, &vhi, loc);
                    pl->vreg      = vlo;
                    pl->vreg_hi   = vhi;
                    pl->is_fp     = false;
                    pl->is_f64_gp = true;
                    pl->in_reg    = true;
                    pl->preg      = RV32_GP(10u + gp_idx);
                    pl->preg_hi   = RV32_GP(10u + gp_idx + 1u);
                    gp_idx += 2u;
                } else if (!is_va_arg && gp_idx == 7u) {
                    /* Split across a7 (lo) and sp+0 (hi). */
                    MVReg vlo = MVREG_NONE, vhi = MVREG_NONE;
                    emit_f64_to_gp_pair(c, v, &vlo, &vhi, loc);
                    pl->vreg        = vlo;
                    pl->vreg_hi     = vhi;
                    pl->is_fp       = false;
                    pl->is_f64_gp   = true;
                    pl->in_reg      = true;
                    pl->hi_on_stack = true;
                    pl->preg        = RV32_A7;
                    pl->stk_off     = stk_off;
                    gp_idx = 8u;
                    stk_off += 4u;
                } else {
                    stk_off = pir_frame_align_up_u64(stk_off, 8u);
                    pl->in_reg  = false;
                    pl->stk_off = stk_off;
                    stk_off += 8u;
                }
            }
        } else {
            /* GP scalar (i8, i16, i32, ptr): honor signext/zeroext param attributes. */
            if (aty.kind == PIR_TYPE_SCALAR &&
                (aty.u.scalar == PIR_SCALAR_I8 || aty.u.scalar == PIR_SCALAR_I16)) {
                uint32_t pattr = (!is_va_arg && callee_params && i < callee_param_count)
                                 ? callee_params[i].attrs : 0u;
                if ((pattr & PIR_PATTR_SIGNEXT) != 0u) {
                    v = emit_normalize_subword(c, v, aty, true, loc);
                } else if ((pattr & PIR_PATTR_ZEROEXT) != 0u || is_va_arg) {
                    v = emit_normalize_subword(c, v, aty, false, loc);
                }
            }
            pl->width = 4u;
            pl->is_fp = false;
            pl->vreg  = v;
            uint32_t arg_al = aop->call_stack_align;
            if (callee_params && i < callee_param_count &&
                callee_params[i].abi_stack_align > arg_al) {
                arg_al = callee_params[i].abi_stack_align;
            }
            bool force_stk = aop->call_force_stack ||
                             (callee_params && i < callee_param_count &&
                              callee_params[i].abi_force_stack);
            if (!is_rv32e && arg_al >= 8u) {
                if (is_va_arg && gp_idx < max_gp_args && (gp_idx & 1u) != 0u) {
                    gp_idx++;
                }
            }
            if (gp_idx < max_gp_args && !force_stk) {
                pl->in_reg = true;
                pl->preg   = RV32_GP(10u + gp_idx++);
            } else {
                uint64_t al = (!is_rv32e && arg_al > 4u) ? (uint64_t)arg_al : 4u;
                stk_off = pir_frame_align_up_u64(stk_off, al);
                pl->in_reg  = false;
                pl->stk_off = stk_off;
                stk_off += 4u;
            }
        }
    }

    uint64_t call_out_bytes = pir_frame_align_up_u64(stk_off, stk_align);
    if (call_out_bytes > c->mf->max_out_args_bytes) {
        c->mf->max_out_args_bytes = call_out_bytes;
    }

    if (call_out_bytes > 0u) {
        emit(c, minst_make_1(MI_CALL_ADJ_DOWN, 4u, loc, mop_imm((int64_t)call_out_bytes)));
    }

    /* Emit stack outgoing stores first. */
    for (uint32_t i = 0u; i < nargs; ++i) {
        const CallArgPlan *pl = &plans[i];
        if (!pl->in_reg) {
            emit(c, minst_make_2(MI_STORE_OUTARG, pl->width, loc,
                mop_vreg_use(pl->vreg), mop_imm((int64_t)pl->stk_off)));
        } else if (pl->hi_on_stack) {
            emit(c, minst_make_2(MI_STORE_OUTARG, 4u, loc,
                mop_vreg_use(pl->vreg_hi), mop_imm((int64_t)pl->stk_off)));
        }
    }

    if (is_rv32e) {
        /* On RV32EC (6 GP arg regs a0..a5, no t3), populate a0..a5 via MI_PCOPY and keep
         * ind_target_v live into MI_RV32_CALL_IND (reloaded to t0 if spilled). */
        MPCopyEntry ents[8];
        memset(ents, 0, sizeof(ents));
        uint32_t nents = 0u;
        for (uint32_t i = 0u; i < nargs; ++i) {
            const CallArgPlan *pl = &plans[i];
            if (!pl->in_reg) continue;
            MVReg dst_p = new_gp(c);
            c->mf->vregs.data[dst_p].fixed_preg = pl->preg;
            ents[nents].dst       = dst_p;
            ents[nents].src       = pl->vreg;
            ents[nents].rclass    = MREG_CLASS_GP;
            ents[nents].byte_size = 4u;
            nents++;
        }
        if (nents > 0u) {
            uint32_t pid = mfunc_add_pcopy(c->mf, ents, nents);
            MInst pc = minst_make(MI_PCOPY, 4u, loc);
            pc.aux_id = pid;
            emit(c, pc);
        }
        free(plans);

        if (is_ind) {
            MInst call = minst_make_1(MI_RV32_CALL_IND, 4u, loc, mop_vreg_use(ind_target_v));
            call.is_call = true;
            emit(c, call);
        } else {
            const PirFunction *cal = &c->mod->funcs.data[inst->operands[0].u.sym.id];
            MInst call = minst_make_1(MI_RV32_CALL, 4u, loc, mop_sym(cal->name, 0, true, false, false));
            call.is_call = true;
            emit(c, call);
        }
    } else {
        /* Move indirect callee pointer to t3 (caller-saved, never a0..a7!) before populating a0..a7. */
        if (is_ind) {
            emit(c, minst_make_2(MI_COPY, 4u, loc, mop_preg_def(RV32_T3), mop_vreg_use(ind_target_v)));
        }

        /* Copy register arguments into a0..a7 and fa0..fa7. */
        for (uint32_t i = 0u; i < nargs; ++i) {
            const CallArgPlan *pl = &plans[i];
            if (!pl->in_reg) continue;
            emit(c, minst_make_2(MI_COPY, pl->is_f64_gp ? 4u : pl->width, loc,
                mop_preg_def(pl->preg), mop_vreg_use(pl->vreg)));
            if (pl->is_f64_gp && !pl->hi_on_stack) {
                emit(c, minst_make_2(MI_COPY, 4u, loc, mop_preg_def(pl->preg_hi), mop_vreg_use(pl->vreg_hi)));
            }
        }
        free(plans);

        /* Emit the call instruction. */
        if (is_ind) {
            MInst call = minst_make_1(MI_RV32_CALL_IND, 4u, loc, mop_preg_use(RV32_T3));
            call.is_call  = true;
            emit(c, call);
        } else {
            const PirFunction *cal = &c->mod->funcs.data[inst->operands[0].u.sym.id];
            MInst call = minst_make_1(MI_RV32_CALL, 4u, loc, mop_sym(cal->name, 0, true, false, false));
            call.is_call  = true;
            emit(c, call);
        }
    }

    if (call_out_bytes > 0u) {
        emit(c, minst_make_1(MI_CALL_ADJ_UP, 4u, loc, mop_imm((int64_t)call_out_bytes)));
    }

    uint32_t rc = pir_inst_result_count(inst);
    if (rc > 0u &&
        !(rc == 1u && ret_ty.kind == PIR_TYPE_SCALAR && ret_ty.u.scalar == PIR_SCALAR_VOID)) {
        uint32_t rg = 0u, rf = 0u;
        for (uint32_t k = 0u; k < rc; ++k) {
            PirValueId rvid = pir_inst_result(inst, k);
            PirType rt = (rvid != PIR_INVALID_ID)
                       ? c->fn->values.data[rvid].type
                       : (csig.callee_sig ? pir_sig_ret_type(csig.callee_sig, k)
                          : (csig.callee_fn ? pir_fn_ret_type(csig.callee_fn, k) : ret_ty));
            MPReg rpreg = (rv32_rclass(rt) == MREG_CLASS_FP) ? RV32_FP(10u + rf++) : RV32_GP(10u + rg++);
            if (rvid == PIR_INVALID_ID) continue;
            MVReg dst = c->val_vreg[rvid];
            emit(c, minst_make_2(MI_COPY, rv32_vreg_bytes(rt), loc, mop_vreg_def(dst), mop_preg_use(rpreg)));
        }
    }
}

/* =========================================================================
 * Native Overflow Operations (i8 / i16 / i32)
 * ========================================================================= */

static void rv32_emit_ovf_out(Rv32ISelCtx *c, MOperand lhs, MOperand rhs, MCond cc,
                              MVReg dst_ovf, bool fuse_br, uint32_t t_mb, uint32_t f_mb,
                              uint32_t loc) {
    if (fuse_br) {
        emit(c, minst_make_4(MI_RV32_BCC, 4u, loc, mop_cond(cc), lhs, rhs, mop_block(t_mb)));
        emit(c, minst_make_1(MI_RV32_J, 4u, loc, mop_block(f_mb)));
        mfunc_add_edge(c->mf, c->cur_mblk, t_mb);
        mfunc_add_edge(c->mf, c->cur_mblk, f_mb);
        return;
    }
    if (dst_ovf == MVREG_NONE) return;
    if (cc == MCOND_NE) {
        if (rhs.kind == MOP_PREG && rhs.u.preg == RV32_ZERO) {
            emit(c, minst_make_2(MI_RV32_SNEZ, 4u, loc, mop_vreg_def(dst_ovf), lhs));
        } else {
            MVReg d = new_gp(c);
            emit(c, minst_make_3(MI_RV32_XOR, 4u, loc, mop_vreg_def(d), lhs, rhs));
            emit(c, minst_make_2(MI_RV32_SNEZ, 4u, loc, mop_vreg_def(dst_ovf), mop_vreg_use(d)));
        }
    } else if (cc == MCOND_LT) {
        emit(c, minst_make_3(MI_RV32_SLT, 4u, loc, mop_vreg_def(dst_ovf), lhs, rhs));
    } else {
        /* MCOND_CC: unsigned less-than */
        emit(c, minst_make_3(MI_RV32_SLTU, 4u, loc, mop_vreg_def(dst_ovf), lhs, rhs));
    }
}

static void rv32_emit_ovf_false(Rv32ISelCtx *c, MVReg dst_ovf, bool fuse_br,
                                uint32_t f_mb, uint32_t loc) {
    if (fuse_br) {
        emit(c, minst_make_1(MI_RV32_J, 4u, loc, mop_block(f_mb)));
        mfunc_add_edge(c->mf, c->cur_mblk, f_mb);
    } else if (dst_ovf != MVREG_NONE) {
        emit_li(c, dst_ovf, 0, loc);
    }
}

static void rv32_emit_ovf_core(Rv32ISelCtx *c, const PirInst *inst, MVReg dst_val, MVReg dst_ovf,
                               bool fuse_br, uint32_t t_mb, uint32_t f_mb, uint32_t loc) {
    PirOpcode op   = inst->op;
    bool is_signed = (op == PIR_OP_ADD_OVF_S || op == PIR_OP_SUB_OVF_S || op == PIR_OP_MUL_OVF_S);
    bool is_add    = (op == PIR_OP_ADD_OVF_S || op == PIR_OP_ADD_OVF_U);
    bool is_sub    = (op == PIR_OP_SUB_OVF_S || op == PIR_OP_SUB_OVF_U);
    bool is_rv32e  = (c->target->arch == PIR_ARCH_RV32EC);
    uint8_t w      = rv32_mem_bytes(inst->ty);
    uint32_t bits  = (uint32_t)w * 8u;

    const PirOperand *op0 = &inst->operands[0];
    const PirOperand *op1 = &inst->operands[1];
    if ((is_add || !is_sub) && op0->kind == PIR_OPER_IMM_INT && op1->kind != PIR_OPER_IMM_INT) {
        const PirOperand *tmp = op0; op0 = op1; op1 = tmp;
    }

    if (bits < 32u) {
        /* Exact 32-bit arithmetic on sign/zero-extended i8/i16 inputs (16x16 fits in 32b). */
        MVReg a = normalize_op(c, op0, inst->ty, is_signed, loc);
        MVReg s32 = new_gp(c);
        uint32_t raw_c = 0u;
        bool has_imm = (is_add || is_sub) && rv32_eval_const_u32(c, op1, &raw_c);
        bool used_imm = false;
        if (has_imm) {
            int32_t val_i = is_signed
                ? ((bits == 8u) ? (int32_t)(int8_t)raw_c : (int32_t)(int16_t)raw_c)
                : (int32_t)(raw_c & ((bits == 8u) ? 0xFFu : 0xFFFFu));
            int64_t delta = is_add ? (int64_t)val_i : -(int64_t)val_i;
            if (fits_simm12(delta)) {
                emit(c, minst_make_3(MI_RV32_ADDI, 4u, loc,
                    mop_vreg_def(s32), mop_vreg_use(a), mop_imm(delta)));
                used_imm = true;
            }
        }
        if (!used_imm) {
            MVReg b = normalize_op(c, op1, inst->ty, is_signed, loc);
            if (!is_add && !is_sub && (is_rv32e || !c->target->caps.has_mul_wide)) {
                emit_rv32_libcall2(c, "__mulsi3", a, b, s32, loc);
            } else {
                MOpcode mop = is_add ? MI_RV32_ADD : is_sub ? MI_RV32_SUB : MI_RV32_MUL;
                emit(c, minst_make_3(mop, 4u, loc,
                    mop_vreg_def(s32), mop_vreg_use(a), mop_vreg_use(b)));
            }
        }
        if (is_signed) {
            int64_t sh = (int64_t)(32u - bits);
            MVReg tmp = new_gp(c);
            emit(c, minst_make_3(MI_RV32_SLLI, 4u, loc,
                mop_vreg_def(tmp), mop_vreg_use(s32), mop_imm(sh)));
            emit(c, minst_make_3(MI_RV32_SRAI, 4u, loc,
                mop_vreg_def(dst_val), mop_vreg_use(tmp), mop_imm(sh)));
            rv32_emit_ovf_out(c, mop_vreg_use(s32), mop_vreg_use(dst_val), MCOND_NE,
                              dst_ovf, fuse_br, t_mb, f_mb, loc);
        } else {
            MVReg hi = new_gp(c);
            emit(c, minst_make_3(MI_RV32_SRLI, 4u, loc,
                mop_vreg_def(hi), mop_vreg_use(s32), mop_imm((int64_t)bits)));
            emit_copy(c, dst_val, s32, 4u, loc);
            rv32_emit_ovf_out(c, mop_vreg_use(hi), mop_preg_use(RV32_ZERO), MCOND_NE,
                              dst_ovf, fuse_br, t_mb, f_mb, loc);
        }
        return;
    }

    /* 32-bit scalar overflow operations. */
    uint32_t raw_c = 0u;
    bool has_imm = (is_add || is_sub) && rv32_eval_const_u32(c, op1, &raw_c);
    int32_t sv = (int32_t)raw_c;

    if (op == PIR_OP_MUL_OVF_U || op == PIR_OP_MUL_OVF_S) {
        uint32_t c0 = 0u, c1 = 0u;
        if ((rv32_eval_const_u32(c, op0, &c0) && c0 == 0u) ||
            (rv32_eval_const_u32(c, op1, &c1) && c1 == 0u)) {
            emit_li(c, dst_val, 0, loc);
            rv32_emit_ovf_false(c, dst_ovf, fuse_br, f_mb, loc);
            return;
        }
        if (is_rv32e || !c->target->caps.has_mul_wide) {
            pir_diag_error(c->diag, inst->src_line, 0u,
                           "RV32 ISel: 32-bit mul_ovf requires M-extension");
            return;
        }
        MVReg a = mat_op(c, op0, loc);
        MVReg b = mat_op(c, op1, loc);
        emit(c, minst_make_3(MI_RV32_MUL, 4u, loc,
            mop_vreg_def(dst_val), mop_vreg_use(a), mop_vreg_use(b)));
        if (op == PIR_OP_MUL_OVF_U) {
            MVReg hi = new_gp(c);
            emit(c, minst_make_3(MI_RV32_MULHU, 4u, loc,
                mop_vreg_def(hi), mop_vreg_use(a), mop_vreg_use(b)));
            rv32_emit_ovf_out(c, mop_vreg_use(hi), mop_preg_use(RV32_ZERO), MCOND_NE,
                              dst_ovf, fuse_br, t_mb, f_mb, loc);
        } else {
            /* PIR_OP_MUL_OVF_S (i32): overflow iff mulh(a, b) != (mul(a, b) >>s 31). */
            MVReg hi = new_gp(c), sgn = new_gp(c);
            emit(c, minst_make_3(MI_RV32_MULH, 4u, loc,
                mop_vreg_def(hi), mop_vreg_use(a), mop_vreg_use(b)));
            emit(c, minst_make_3(MI_RV32_SRAI, 4u, loc,
                mop_vreg_def(sgn), mop_vreg_use(dst_val), mop_imm(31)));
            rv32_emit_ovf_out(c, mop_vreg_use(hi), mop_vreg_use(sgn), MCOND_NE,
                              dst_ovf, fuse_br, t_mb, f_mb, loc);
        }
        return;
    }

    MVReg a = mat_op(c, op0, loc);
    if (op == PIR_OP_ADD_OVF_U) {
        if (has_imm && raw_c == 0u) {
            emit_copy(c, dst_val, a, 4u, loc);
            rv32_emit_ovf_false(c, dst_ovf, fuse_br, f_mb, loc);
            return;
        }
        if (has_imm && fits_simm12(sv)) {
            emit(c, minst_make_3(MI_RV32_ADDI, 4u, loc,
                mop_vreg_def(dst_val), mop_vreg_use(a), mop_imm(sv)));
        } else {
            MVReg b = mat_op(c, op1, loc);
            emit(c, minst_make_3(MI_RV32_ADD, 4u, loc,
                mop_vreg_def(dst_val), mop_vreg_use(a), mop_vreg_use(b)));
        }
        rv32_emit_ovf_out(c, mop_vreg_use(dst_val), mop_vreg_use(a), MCOND_CC,
                          dst_ovf, fuse_br, t_mb, f_mb, loc);
        return;
    }
    if (op == PIR_OP_SUB_OVF_U) {
        if (has_imm && raw_c == 0u) {
            emit_copy(c, dst_val, a, 4u, loc);
            rv32_emit_ovf_false(c, dst_ovf, fuse_br, f_mb, loc);
            return;
        }
        MVReg b = mat_op(c, op1, loc);
        emit(c, minst_make_3(MI_RV32_SUB, 4u, loc,
            mop_vreg_def(dst_val), mop_vreg_use(a), mop_vreg_use(b)));
        rv32_emit_ovf_out(c, mop_vreg_use(a), mop_vreg_use(b), MCOND_CC,
                          dst_ovf, fuse_br, t_mb, f_mb, loc);
        return;
    }
    if (op == PIR_OP_ADD_OVF_S) {
        if (has_imm && fits_simm12(sv)) {
            if (sv == 0) {
                emit_copy(c, dst_val, a, 4u, loc);
                rv32_emit_ovf_false(c, dst_ovf, fuse_br, f_mb, loc);
                return;
            }
            emit(c, minst_make_3(MI_RV32_ADDI, 4u, loc,
                mop_vreg_def(dst_val), mop_vreg_use(a), mop_imm(sv)));
            if (sv > 0) {
                rv32_emit_ovf_out(c, mop_vreg_use(dst_val), mop_vreg_use(a), MCOND_LT,
                                  dst_ovf, fuse_br, t_mb, f_mb, loc);
            } else {
                rv32_emit_ovf_out(c, mop_vreg_use(a), mop_vreg_use(dst_val), MCOND_LT,
                                  dst_ovf, fuse_br, t_mb, f_mb, loc);
            }
            return;
        }
        MVReg b = mat_op(c, op1, loc);
        MVReg t1 = new_gp(c), t2 = new_gp(c);
        emit(c, minst_make_3(MI_RV32_ADD, 4u, loc,
            mop_vreg_def(dst_val), mop_vreg_use(a), mop_vreg_use(b)));
        emit(c, minst_make_3(MI_RV32_SLTI, 4u, loc,
            mop_vreg_def(t1), mop_vreg_use(b), mop_imm(0)));
        emit(c, minst_make_3(MI_RV32_SLT, 4u, loc,
            mop_vreg_def(t2), mop_vreg_use(dst_val), mop_vreg_use(a)));
        if (fuse_br) {
            rv32_emit_ovf_out(c, mop_vreg_use(t1), mop_vreg_use(t2), MCOND_NE,
                              dst_ovf, true, t_mb, f_mb, loc);
        } else if (dst_ovf != MVREG_NONE) {
            /* t1, t2 are already 0/1 booleans, so t1 ^ t2 == (t1 != t2). */
            emit(c, minst_make_3(MI_RV32_XOR, 4u, loc,
                mop_vreg_def(dst_ovf), mop_vreg_use(t1), mop_vreg_use(t2)));
        }
        return;
    }
    /* PIR_OP_SUB_OVF_S (i32) */
    int64_t neg_sv = -(int64_t)sv;
    if (has_imm && fits_simm12(neg_sv)) {
        if (sv == 0) {
            emit_copy(c, dst_val, a, 4u, loc);
            rv32_emit_ovf_false(c, dst_ovf, fuse_br, f_mb, loc);
            return;
        }
        emit(c, minst_make_3(MI_RV32_ADDI, 4u, loc,
            mop_vreg_def(dst_val), mop_vreg_use(a), mop_imm(neg_sv)));
        if (sv > 0) {
            rv32_emit_ovf_out(c, mop_vreg_use(a), mop_vreg_use(dst_val), MCOND_LT,
                              dst_ovf, fuse_br, t_mb, f_mb, loc);
        } else {
            rv32_emit_ovf_out(c, mop_vreg_use(dst_val), mop_vreg_use(a), MCOND_LT,
                              dst_ovf, fuse_br, t_mb, f_mb, loc);
        }
        return;
    }
    MVReg b = mat_op(c, op1, loc);
    MVReg t1 = new_gp(c), t2 = new_gp(c);
    emit(c, minst_make_3(MI_RV32_SUB, 4u, loc,
        mop_vreg_def(dst_val), mop_vreg_use(a), mop_vreg_use(b)));
    emit(c, minst_make_3(MI_RV32_SLTI, 4u, loc,
        mop_vreg_def(t1), mop_vreg_use(b), mop_imm(0)));
    emit(c, minst_make_3(MI_RV32_SLT, 4u, loc,
        mop_vreg_def(t2), mop_vreg_use(a), mop_vreg_use(dst_val)));
    if (fuse_br) {
        rv32_emit_ovf_out(c, mop_vreg_use(t1), mop_vreg_use(t2), MCOND_NE,
                          dst_ovf, true, t_mb, f_mb, loc);
    } else if (dst_ovf != MVREG_NONE) {
        emit(c, minst_make_3(MI_RV32_XOR, 4u, loc,
            mop_vreg_def(dst_ovf), mop_vreg_use(t1), mop_vreg_use(t2)));
    }
}

/* =========================================================================
 * Single Instruction Selection
 * ========================================================================= */

static void isel_inst(Rv32ISelCtx *c, PirInstId iid, const PirInst *inst) {
    if (c->inst_fused && c->inst_fused[iid]) return;
    uint32_t loc = inst->loc_idx;

    switch (inst->op) {
        case PIR_OP_CONST: {
            MVReg dst = c->val_vreg[inst->results[0]];
            if (inst->operands[0].kind == PIR_OPER_IMM_FLOAT) {
                emit_imm_fp(c, dst, inst->operands[0].u.imm_float.bits, rv32_vreg_bytes(inst->ty), loc);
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
            emit_copy(c, dst, src, rv32_vreg_bytes(inst->ty), loc);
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
                if (!is_add && rv32_op_is_zero_int(&inst->operands[0])) {
                    MVReg rhs = mat_op(c, &inst->operands[1], loc);
                    emit(c, minst_make_3(MI_RV32_SUB, 4u, loc,
                        mop_vreg_def(dst), mop_preg_use(RV32_ZERO), mop_vreg_use(rhs)));
                    return;
                }
                MVReg lhs = mat_op(c, &inst->operands[0], loc);
                if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                    int32_t imm = (int32_t)pir_isel_eval_imm_u32(&inst->operands[1]);
                    int64_t adj = is_add ? (int64_t)imm : -(int64_t)imm;
                    if (fits_simm12(adj)) {
                        emit(c, minst_make_3(MI_RV32_ADDI, 4u, loc,
                            mop_vreg_def(dst), mop_vreg_use(lhs), mop_imm(adj)));
                        return;
                    }
                }
                MVReg rhs = mat_op(c, &inst->operands[1], loc);
                MInst mi = minst_make_3(is_add ? MI_RV32_ADD : MI_RV32_SUB, 4u, loc,
                    mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(rhs));
                emit(c, mi);
                return;
            }

            MVReg lhs = normalize_op(c, &inst->operands[0], inst->ty, trap_s, loc);
            MVReg rhs = normalize_op(c, &inst->operands[1], inst->ty, trap_s, loc);
            emit(c, minst_make_3(is_add ? MI_RV32_ADD : MI_RV32_SUB, 4u, loc,
                mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(rhs)));

            if (sc == PIR_SCALAR_I8 || sc == PIR_SCALAR_I16) {
                uint8_t bits = (sc == PIR_SCALAR_I8) ? 8u : 16u;
                MVReg chk = trap_s ? emit_sext_sub(c, dst, bits, loc) : emit_zext_sub(c, dst, bits, loc);
                emit_bcc_trap(c, MCOND_NE, dst, chk, loc);
            } else if (trap_u) {
                if (is_add) {
                    emit_bcc_trap(c, MCOND_CC, dst, lhs, loc); /* bltu dst, lhs */
                } else {
                    emit_bcc_trap(c, MCOND_CC, lhs, rhs, loc); /* bltu lhs, rhs */
                }
            } else {
                /* Signed 32-bit overflow:
                 * add: ((dst ^ lhs) & (dst ^ rhs)) < 0
                 * sub: ((lhs ^ rhs) & (lhs ^ dst)) < 0 */
                MVReg x1 = new_gp(c), x2 = new_gp(c), x3 = new_gp(c);
                emit(c, minst_make_3(MI_RV32_XOR, 4u, loc,
                    mop_vreg_def(x1), mop_vreg_use(is_add ? dst : lhs), mop_vreg_use(is_add ? lhs : rhs)));
                emit(c, minst_make_3(MI_RV32_XOR, 4u, loc,
                    mop_vreg_def(x2), mop_vreg_use(is_add ? dst : lhs), mop_vreg_use(is_add ? rhs : dst)));
                emit(c, minst_make_3(MI_RV32_AND, 4u, loc,
                    mop_vreg_def(x3), mop_vreg_use(x1), mop_vreg_use(x2)));
                emit_bcc_trap(c, MCOND_LT, x3, MVREG_NONE, loc);
            }
            return;
        }

        case PIR_OP_MUL: {
            MVReg dst = c->val_vreg[inst->results[0]];
            PirScalarType sc = inst->ty.u.scalar;
            bool trap_s = (inst->flags & PIR_FLAG_TRAP_S) != 0u;
            bool trap_u = (inst->flags & PIR_FLAG_TRAP_U) != 0u;
            bool is_rv32e = (c->target->arch == PIR_ARCH_RV32EC);

            if (!trap_s && !trap_u) {
                if (is_rv32e) {
                    uint32_t cv = 0u;
                    if (rv32_eval_const_u32(c, &inst->operands[1], &cv)) {
                        MVReg lhs = mat_op(c, &inst->operands[0], loc);
                        if (emit_rv32e_mul_const(c, dst, lhs, cv, loc)) return;
                        MVReg rhs = mat_op(c, &inst->operands[1], loc);
                        emit_rv32_libcall2(c, "__mulsi3", lhs, rhs, dst, loc);
                        return;
                    }
                    if (rv32_eval_const_u32(c, &inst->operands[0], &cv)) {
                        MVReg rhs = mat_op(c, &inst->operands[1], loc);
                        if (emit_rv32e_mul_const(c, dst, rhs, cv, loc)) return;
                        MVReg lhs = mat_op(c, &inst->operands[0], loc);
                        emit_rv32_libcall2(c, "__mulsi3", lhs, rhs, dst, loc);
                        return;
                    }
                    MVReg lhs = mat_op(c, &inst->operands[0], loc);
                    MVReg rhs = mat_op(c, &inst->operands[1], loc);
                    emit_rv32_libcall2(c, "__mulsi3", lhs, rhs, dst, loc);
                    return;
                }
                MVReg lhs = mat_op(c, &inst->operands[0], loc);
                MVReg rhs = mat_op(c, &inst->operands[1], loc);
                emit(c, minst_make_3(MI_RV32_MUL, 4u, loc,
                    mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(rhs)));
                return;
            }

            MVReg lhs = normalize_op(c, &inst->operands[0], inst->ty, trap_s, loc);
            MVReg rhs = normalize_op(c, &inst->operands[1], inst->ty, trap_s, loc);

            if (is_rv32e) {
                if (sc != PIR_SCALAR_I8 && sc != PIR_SCALAR_I16) {
                    pir_diag_error(c->diag, inst->src_line, 0u,
                                   "RV32EC ISel: unexpected unlegalized 32-bit trapping mul");
                    return;
                }
                emit_rv32_libcall2(c, "__mulsi3", lhs, rhs, dst, loc);
                uint8_t bits = (sc == PIR_SCALAR_I8) ? 8u : 16u;
                MVReg chk = trap_s ? emit_sext_sub(c, dst, bits, loc) : emit_zext_sub(c, dst, bits, loc);
                emit_bcc_trap(c, MCOND_NE, dst, chk, loc);
                return;
            }

            emit(c, minst_make_3(MI_RV32_MUL, 4u, loc,
                mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(rhs)));

            if (sc == PIR_SCALAR_I8 || sc == PIR_SCALAR_I16) {
                uint8_t bits = (sc == PIR_SCALAR_I8) ? 8u : 16u;
                MVReg chk = trap_s ? emit_sext_sub(c, dst, bits, loc) : emit_zext_sub(c, dst, bits, loc);
                emit_bcc_trap(c, MCOND_NE, dst, chk, loc);
            } else if (trap_u) {
                MVReg hi = new_gp(c);
                MInst mh = minst_make_3(MI_RV32_MULHU, 4u, loc,
                    mop_vreg_def(hi), mop_vreg_use(lhs), mop_vreg_use(rhs));
                emit(c, mh);
                emit_bcc_trap(c, MCOND_NE, hi, MVREG_NONE, loc);
            } else {
                MVReg hi = new_gp(c), sgn = new_gp(c);
                emit(c, minst_make_3(MI_RV32_MULH, 4u, loc,
                    mop_vreg_def(hi), mop_vreg_use(lhs), mop_vreg_use(rhs)));
                emit(c, minst_make_3(MI_RV32_SRAI, 4u, loc,
                    mop_vreg_def(sgn), mop_vreg_use(dst), mop_imm(31)));
                emit_bcc_trap(c, MCOND_NE, hi, sgn, loc);
            }
            return;
        }

        case PIR_OP_MUL_WIDE_U:
        case PIR_OP_MUL_WIDE_S: {
            bool need_lo = inst->results[0] != PIR_INVALID_ID &&
                           (!c->val_uses || c->val_uses[inst->results[0]] > 0u);
            bool need_hi = inst->results[1] != PIR_INVALID_ID &&
                           (!c->val_uses || c->val_uses[inst->results[1]] > 0u);
            if (!need_lo && !need_hi) return;
            MVReg rlo = need_lo ? c->val_vreg[inst->results[0]] : MVREG_NONE;
            MVReg rhi = need_hi ? c->val_vreg[inst->results[1]] : MVREG_NONE;
            uint32_t c0 = 0u, c1 = 0u;
            if ((rv32_eval_const_u32(c, &inst->operands[0], &c0) && c0 == 0u) ||
                (rv32_eval_const_u32(c, &inst->operands[1], &c1) && c1 == 0u)) {
                if (need_lo) emit_li(c, rlo, 0, loc);
                if (need_hi) emit_li(c, rhi, 0, loc);
                return;
            }
            MVReg lhs = mat_op(c, &inst->operands[0], loc);
            MVReg rhs = mat_op(c, &inst->operands[1], loc);
            if (need_lo) {
                emit(c, minst_make_3(MI_RV32_MUL, 4u, loc,
                    mop_vreg_def(rlo), mop_vreg_use(lhs), mop_vreg_use(rhs)));
            }
            if (need_hi) {
                emit(c, minst_make_3(inst->op == PIR_OP_MUL_WIDE_S ? MI_RV32_MULH : MI_RV32_MULHU, 4u, loc,
                    mop_vreg_def(rhi), mop_vreg_use(lhs), mop_vreg_use(rhs)));
            }
            return;
        }

        case PIR_OP_DIV_S:
        case PIR_OP_DIV_U:
        case PIR_OP_REM_S:
        case PIR_OP_REM_U: {
            MVReg dst = c->val_vreg[inst->results[0]];
            bool is_s   = (inst->op == PIR_OP_DIV_S || inst->op == PIR_OP_REM_S);
            bool is_rem = (inst->op == PIR_OP_REM_S || inst->op == PIR_OP_REM_U);
            MVReg lhs = normalize_op(c, &inst->operands[0], inst->ty, is_s, loc);
            MVReg rhs = normalize_op(c, &inst->operands[1], inst->ty, is_s, loc);

            if (is_rem && c->div_for_rem && c->div_for_rem[iid] != PIR_INVALID_ID) {
                const PirInst *di = &c->fn->insts.data[c->div_for_rem[iid]];
                MVReg q = c->val_vreg[di->results[0]];
                MVReg prod = new_gp(c);
                emit(c, minst_make_3(MI_RV32_MUL, 4u, loc,
                    mop_vreg_def(prod), mop_vreg_use(q), mop_vreg_use(rhs)));
                emit(c, minst_make_3(MI_RV32_SUB, 4u, loc,
                    mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(prod)));
                return;
            }

            /* RV32M hardware div/rem never traps; emit explicit PIR [trap]/[wrap] guards. */
            if (!(inst->flags & PIR_FLAG_UNSAFE)) {
                emit_bcc_trap(c, MCOND_EQ, rhs, MVREG_NONE, loc);
                if (is_s && !(inst->flags & PIR_FLAG_WRAP)) {
                    int32_t min_v = (inst->ty.u.scalar == PIR_SCALAR_I8)  ? INT8_MIN
                                  : (inst->ty.u.scalar == PIR_SCALAR_I16) ? INT16_MIN
                                                                          : INT32_MIN;
                    MVReg cmin = new_gp(c);
                    MVReg d1 = new_gp(c), d2 = new_gp(c), both = new_gp(c);
                    emit_li(c, cmin, min_v, loc);
                    emit(c, minst_make_3(MI_RV32_XOR, 4u, loc,
                        mop_vreg_def(d1), mop_vreg_use(lhs), mop_vreg_use(cmin)));
                    emit(c, minst_make_3(MI_RV32_ADDI, 4u, loc,
                        mop_vreg_def(d2), mop_vreg_use(rhs), mop_imm(1)));
                    emit(c, minst_make_3(MI_RV32_OR, 4u, loc,
                        mop_vreg_def(both), mop_vreg_use(d1), mop_vreg_use(d2)));
                    emit_bcc_trap(c, MCOND_EQ, both, MVREG_NONE, loc);
                }
            }
            if (!c->target->caps.has_hw_div) {
                const char *hname = is_s ? (is_rem ? "__modsi3" : "__divsi3")
                                         : (is_rem ? "__umodsi3" : "__udivsi3");
                emit_rv32_libcall2(c, hname, lhs, rhs, dst, loc);
                return;
            }
            MOpcode dop = is_s ? (is_rem ? MI_RV32_REM : MI_RV32_DIV)
                               : (is_rem ? MI_RV32_REMU : MI_RV32_DIVU);
            emit(c, minst_make_3(dop, 4u, loc, mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(rhs)));
            return;
        }

        case PIR_OP_AND:
        case PIR_OP_OR:
        case PIR_OP_XOR: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg lhs = mat_op(c, &inst->operands[0], loc);
            if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                int32_t imm = (int32_t)pir_isel_eval_imm_u32(&inst->operands[1]);
                if (fits_simm12(imm)) {
                    MOpcode iop = (inst->op == PIR_OP_AND) ? MI_RV32_ANDI
                                : (inst->op == PIR_OP_OR)  ? MI_RV32_ORI : MI_RV32_XORI;
                    emit(c, minst_make_3(iop, 4u, loc, mop_vreg_def(dst), mop_vreg_use(lhs), mop_imm(imm)));
                    return;
                }
            }
            MVReg rhs = mat_op(c, &inst->operands[1], loc);
            MOpcode rop = (inst->op == PIR_OP_AND) ? MI_RV32_AND
                        : (inst->op == PIR_OP_OR)  ? MI_RV32_OR : MI_RV32_XOR;
            emit(c, minst_make_3(rop, 4u, loc, mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(rhs)));
            return;
        }

        case PIR_OP_SHL:
        case PIR_OP_SHR:
        case PIR_OP_SAR: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint32_t bits = pir_scalar_bits(inst->ty.u.scalar, 4u);
            if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                uint32_t sh = pir_isel_eval_imm_u32(&inst->operands[1]);
                if (inst->ty.u.scalar == PIR_SCALAR_I8)  sh &= 0xFFu;
                if (inst->ty.u.scalar == PIR_SCALAR_I16) sh &= 0xFFFFu;
                if ((inst->flags & PIR_FLAG_TRAP) && sh >= bits) {
                    MInst tr = minst_make(MI_RV32_UNIMP, 4u, loc);
                    emit(c, tr);
                    emit_li(c, dst, 0, loc);
                    return;
                }
                sh &= (bits - 1u);
                /* Merge sub-word normalization + constant right shift:
                 *   sar.i16(x, k): slli 16; srai 16; srai k  -> slli 16; srai (16 + k)
                 *   sar.i8(x, k):  slli 24; srai 24; srai k  -> slli 24; srai (24 + k)
                 *   shr.i16(x, k): slli 16; srli 16; srli k  -> slli 16; srli (16 + k) */
                if (bits < 32u && inst->operands[0].kind != PIR_OPER_IMM_INT &&
                    (inst->op == PIR_OP_SAR || (inst->op == PIR_OP_SHR && bits == 16u))) {
                    bool is_sar = (inst->op == PIR_OP_SAR);
                    uint8_t w = (bits == 8u) ? 1u : 2u;
                    bool already_ext = is_sar ? rv32_is_already_sext_subword(c, &inst->operands[0], w)
                                              : rv32_is_already_zext_subword(c, &inst->operands[0], w);
                    if (!already_ext) {
                        uint32_t pad = 32u - bits;
                        MVReg raw = mat_op(c, &inst->operands[0], loc);
                        MVReg t = new_gp(c);
                        emit(c, minst_make_3(MI_RV32_SLLI, 4u, loc,
                            mop_vreg_def(t), mop_vreg_use(raw), mop_imm((int64_t)pad)));
                        emit(c, minst_make_3(is_sar ? MI_RV32_SRAI : MI_RV32_SRLI, 4u, loc,
                            mop_vreg_def(dst), mop_vreg_use(t), mop_imm((int64_t)(pad + sh))));
                        return;
                    }
                }
                MVReg lhs = (inst->op == PIR_OP_SHR) ? normalize_op(c, &inst->operands[0], inst->ty, false, loc)
                          : (inst->op == PIR_OP_SAR) ? normalize_op(c, &inst->operands[0], inst->ty, true, loc)
                                                     : mat_op(c, &inst->operands[0], loc);
                MOpcode sop = (inst->op == PIR_OP_SHL) ? MI_RV32_SLLI
                            : (inst->op == PIR_OP_SHR) ? MI_RV32_SRLI : MI_RV32_SRAI;
                emit(c, minst_make_3(sop, 4u, loc,
                    mop_vreg_def(dst), mop_vreg_use(lhs), mop_imm((int64_t)sh)));
                return;
            }
            MVReg lhs = (inst->op == PIR_OP_SHR) ? normalize_op(c, &inst->operands[0], inst->ty, false, loc)
                      : (inst->op == PIR_OP_SAR) ? normalize_op(c, &inst->operands[0], inst->ty, true, loc)
                                                 : mat_op(c, &inst->operands[0], loc);
            MVReg rhs = (inst->flags & PIR_FLAG_TRAP)
                        ? normalize_op(c, &inst->operands[1], inst->ty, false, loc)
                        : mat_op(c, &inst->operands[1], loc);
            if (inst->flags & PIR_FLAG_TRAP) {
                MVReg lim = new_gp(c);
                emit_li(c, lim, (int32_t)bits, loc);
                emit_bcc_trap(c, MCOND_CS, rhs, lim, loc); /* bgeu rhs, bits */
            }
            if (bits < 32u) {
                MVReg m = new_gp(c);
                emit(c, minst_make_3(MI_RV32_ANDI, 4u, loc,
                    mop_vreg_def(m), mop_vreg_use(rhs), mop_imm((int64_t)(bits - 1u))));
                rhs = m;
            }
            MOpcode sop = (inst->op == PIR_OP_SHL) ? MI_RV32_SLL
                        : (inst->op == PIR_OP_SHR) ? MI_RV32_SRL : MI_RV32_SRA;
            emit(c, minst_make_3(sop, 4u, loc, mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(rhs)));
            return;
        }

        case PIR_OP_FADD: case PIR_OP_FSUB: case PIR_OP_FMUL: case PIR_OP_FDIV: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t w = rv32_vreg_bytes(inst->ty);
            if ((inst->op == PIR_OP_FADD || inst->op == PIR_OP_FSUB) &&
                c->fma_kind && c->fma_kind[iid] != 0u && c->fma_mul_iid[iid] != PIR_INVALID_ID) {
                const PirInst *fm = &c->fn->insts.data[c->fma_mul_iid[iid]];
                MVReg fa  = mat_op(c, &fm->operands[0], loc);
                MVReg fb  = mat_op(c, &fm->operands[1], loc);
                MVReg fc  = mat_op(c, &inst->operands[1u - c->fma_mul_side[iid]], loc);
                MInst fma = minst_make_4(MI_RV32_FADD, w, loc,
                    mop_vreg_def(dst), mop_vreg_use(fa), mop_vreg_use(fb), mop_vreg_use(fc));
                fma.aux_id = c->fma_kind[iid];
                emit(c, fma);
                return;
            }
            MVReg lhs = mat_op(c, &inst->operands[0], loc);
            MVReg rhs = mat_op(c, &inst->operands[1], loc);
            MOpcode op = (inst->op == PIR_OP_FADD) ? MI_RV32_FADD
                       : (inst->op == PIR_OP_FSUB) ? MI_RV32_FSUB
                       : (inst->op == PIR_OP_FMUL) ? MI_RV32_FMUL : MI_RV32_FDIV;
            emit(c, minst_make_3(op, w, loc, mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(rhs)));
            return;
        }

        case PIR_OP_FMA: {
            if (c->target && c->target->caps.has_hw_fma) {
                MVReg dst = c->val_vreg[inst->results[0]];
                uint8_t w = rv32_vreg_bytes(inst->ty);
                PirOperand ops[3] = { inst->operands[0], inst->operands[1], inst->operands[2] };
                bool neg_prod = false;
                bool neg_acc  = false;
                if (c->val_def_inst && c->inst_fused) {
                    for (uint32_t fk = 0u; fk < 3u; ++fk) {
                        if (ops[fk].kind != PIR_OPER_VAL || ops[fk].u.val >= c->fn->values.len) continue;
                        PirInstId di = c->val_def_inst[ops[fk].u.val];
                        if (di != PIR_INVALID_ID && c->inst_fused[di] &&
                            c->fn->insts.data[di].op == PIR_OP_FNEG) {
                            ops[fk] = c->fn->insts.data[di].operands[0];
                            if (fk < 2u) neg_prod = !neg_prod;
                            else         neg_acc  = true;
                        }
                    }
                }
                MVReg a  = mat_op(c, &ops[0], loc);
                MVReg b  = mat_op(c, &ops[1], loc);
                MVReg cv = mat_op(c, &ops[2], loc);
                MInst fm = minst_make_4(MI_RV32_FADD, w, loc,
                    mop_vreg_def(dst), mop_vreg_use(a), mop_vreg_use(b), mop_vreg_use(cv));
                /* 1=fmadd (+ab+c), 2=fmsub (+ab-c), 3=fnmsub (-ab+c), 4=fnmadd (-ab-c). */
                fm.aux_id = neg_prod ? (neg_acc ? 4u : 3u) : (neg_acc ? 2u : 1u);
                emit(c, fm);
                return;
            }
            pir_diag_error(c->diag, inst->src_line, 0u,
                           "RV32 ISel: unexpected unlegalized opcode %d", (int)inst->op);
            return;
        }

        case PIR_OP_FNEG:
        case PIR_OP_FABS:
        case PIR_OP_FSQRT: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg src = mat_op(c, &inst->operands[0], loc);
            MOpcode fop = (inst->op == PIR_OP_FNEG) ? MI_RV32_FNEG
                        : (inst->op == PIR_OP_FABS) ? MI_RV32_FABS : MI_RV32_FSQRT;
            emit(c, minst_make_2(fop, rv32_vreg_bytes(inst->ty), loc, mop_vreg_def(dst), mop_vreg_use(src)));
            return;
        }

        case PIR_OP_CMP_EQ:   case PIR_OP_CMP_NE:
        case PIR_OP_CMP_LT_S: case PIR_OP_CMP_LT_U:
        case PIR_OP_CMP_LE_S: case PIR_OP_CMP_LE_U:
        case PIR_OP_CMP_GT_S: case PIR_OP_CMP_GT_U:
        case PIR_OP_CMP_GE_S: case PIR_OP_CMP_GE_U: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t w = rv32_mem_bytes(inst->ty);
            bool is_s = (inst->op == PIR_OP_CMP_LT_S || inst->op == PIR_OP_CMP_LE_S ||
                         inst->op == PIR_OP_CMP_GT_S || inst->op == PIR_OP_CMP_GE_S);
            MVReg lhs = normalize_op(c, &inst->operands[0], inst->ty, is_s, loc);

            int32_t imm = 0;
            PirInstId ciid = PIR_INVALID_ID;
            bool allow_shared = (inst->op != PIR_OP_CMP_EQ && inst->op != PIR_OP_CMP_NE);
            bool has_imm = rv32_try_cmp_const(c, &inst->operands[1], w, is_s, allow_shared, &imm, &ciid) &&
                           (ciid == PIR_INVALID_ID || c->inst_fused[ciid] || allow_shared) &&
                           rv32_cmp_imm_fits(inst->op, imm, w);
            if (!has_imm && (inst->op == PIR_OP_CMP_EQ || inst->op == PIR_OP_CMP_NE) &&
                rv32_try_cmp_const(c, &inst->operands[1], w, is_s, true, &imm, NULL) && imm == 0) {
                has_imm = true;
            }
            bool inv_out = (c->cmp_inverted && c->cmp_inverted[iid] != 0u);
            if (has_imm) {
                if (inst->op == PIR_OP_CMP_EQ || inst->op == PIR_OP_CMP_NE) {
                    MOpcode zop = (inst->op == PIR_OP_CMP_EQ) ? MI_RV32_SEQZ : MI_RV32_SNEZ;
                    if (imm == 0) {
                        emit(c, minst_make_2(zop, 4u, loc, mop_vreg_def(dst), mop_vreg_use(lhs)));
                    } else {
                        MVReg xr = new_gp(c);
                        emit(c, minst_make_3(MI_RV32_XORI, 4u, loc,
                            mop_vreg_def(xr), mop_vreg_use(lhs), mop_imm(imm)));
                        emit(c, minst_make_2(zop, 4u, loc, mop_vreg_def(dst), mop_vreg_use(xr)));
                    }
                } else if (inst->op == PIR_OP_CMP_LT_S || inst->op == PIR_OP_CMP_LT_U) {
                    emit(c, minst_make_3(is_s ? MI_RV32_SLTI : MI_RV32_SLTIU, 4u, loc,
                        mop_vreg_def(dst), mop_vreg_use(lhs), mop_imm(imm)));
                } else if (inst->op == PIR_OP_CMP_GE_S || inst->op == PIR_OP_CMP_GE_U) {
                    if (inv_out) {
                        emit(c, minst_make_3(is_s ? MI_RV32_SLTI : MI_RV32_SLTIU, 4u, loc,
                            mop_vreg_def(dst), mop_vreg_use(lhs), mop_imm(imm)));
                    } else {
                        MVReg t = new_gp(c);
                        emit(c, minst_make_3(is_s ? MI_RV32_SLTI : MI_RV32_SLTIU, 4u, loc,
                            mop_vreg_def(t), mop_vreg_use(lhs), mop_imm(imm)));
                        emit(c, minst_make_3(MI_RV32_XORI, 4u, loc, mop_vreg_def(dst), mop_vreg_use(t), mop_imm(1)));
                    }
                } else if (inst->op == PIR_OP_CMP_LE_S || inst->op == PIR_OP_CMP_LE_U) {
                    if (!is_s && imm == 0) {
                        emit(c, minst_make_2(MI_RV32_SEQZ, 4u, loc, mop_vreg_def(dst), mop_vreg_use(lhs)));
                    } else {
                        emit(c, minst_make_3(is_s ? MI_RV32_SLTI : MI_RV32_SLTIU, 4u, loc,
                            mop_vreg_def(dst), mop_vreg_use(lhs), mop_imm((int64_t)imm + 1)));
                    }
                } else { /* GT_S / GT_U */
                    if (imm == 0) {
                        if (is_s) {
                            emit(c, minst_make_3(MI_RV32_SLT, 4u, loc,
                                mop_vreg_def(dst), mop_preg_use(RV32_ZERO), mop_vreg_use(lhs)));
                        } else {
                            emit(c, minst_make_2(MI_RV32_SNEZ, 4u, loc, mop_vreg_def(dst), mop_vreg_use(lhs)));
                        }
                    } else if (inv_out) {
                        emit(c, minst_make_3(is_s ? MI_RV32_SLTI : MI_RV32_SLTIU, 4u, loc,
                            mop_vreg_def(dst), mop_vreg_use(lhs), mop_imm((int64_t)imm + 1)));
                    } else {
                        MVReg t = new_gp(c);
                        emit(c, minst_make_3(is_s ? MI_RV32_SLTI : MI_RV32_SLTIU, 4u, loc,
                            mop_vreg_def(t), mop_vreg_use(lhs), mop_imm((int64_t)imm + 1)));
                        emit(c, minst_make_3(MI_RV32_XORI, 4u, loc, mop_vreg_def(dst), mop_vreg_use(t), mop_imm(1)));
                    }
                }
                return;
            }

            MVReg rhs = normalize_op(c, &inst->operands[1], inst->ty, is_s, loc);

            if (inst->op == PIR_OP_CMP_EQ || inst->op == PIR_OP_CMP_NE) {
                MVReg xr = new_gp(c);
                emit(c, minst_make_3(MI_RV32_XOR, 4u, loc,
                    mop_vreg_def(xr), mop_vreg_use(lhs), mop_vreg_use(rhs)));
                emit(c, minst_make_2(inst->op == PIR_OP_CMP_EQ ? MI_RV32_SEQZ : MI_RV32_SNEZ, 4u, loc,
                    mop_vreg_def(dst), mop_vreg_use(xr)));
            } else if (inst->op == PIR_OP_CMP_LT_S || inst->op == PIR_OP_CMP_LT_U) {
                MInst s = minst_make_3(is_s ? MI_RV32_SLT : MI_RV32_SLTU, 4u, loc,
                    mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(rhs));
                emit(c, s);
            } else if (inst->op == PIR_OP_CMP_GT_S || inst->op == PIR_OP_CMP_GT_U) {
                MInst s = minst_make_3(is_s ? MI_RV32_SLT : MI_RV32_SLTU, 4u, loc,
                    mop_vreg_def(dst), mop_vreg_use(rhs), mop_vreg_use(lhs));
                emit(c, s);
            } else if (inst->op == PIR_OP_CMP_LE_S || inst->op == PIR_OP_CMP_LE_U) {
                if (inv_out) {
                    emit(c, minst_make_3(is_s ? MI_RV32_SLT : MI_RV32_SLTU, 4u, loc,
                        mop_vreg_def(dst), mop_vreg_use(rhs), mop_vreg_use(lhs)));
                } else {
                    MVReg t = new_gp(c);
                    MInst s = minst_make_3(is_s ? MI_RV32_SLT : MI_RV32_SLTU, 4u, loc,
                        mop_vreg_def(t), mop_vreg_use(rhs), mop_vreg_use(lhs));
                    emit(c, s);
                    emit(c, minst_make_3(MI_RV32_XORI, 4u, loc, mop_vreg_def(dst), mop_vreg_use(t), mop_imm(1)));
                }
            } else { /* GE_S / GE_U */
                if (inv_out) {
                    emit(c, minst_make_3(is_s ? MI_RV32_SLT : MI_RV32_SLTU, 4u, loc,
                        mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(rhs)));
                } else {
                    MVReg t = new_gp(c);
                    emit(c, minst_make_3(is_s ? MI_RV32_SLT : MI_RV32_SLTU, 4u, loc,
                        mop_vreg_def(t), mop_vreg_use(lhs), mop_vreg_use(rhs)));
                    emit(c, minst_make_3(MI_RV32_XORI, 4u, loc, mop_vreg_def(dst), mop_vreg_use(t), mop_imm(1)));
                }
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
            MVReg a   = mat_op(c, &inst->operands[0], loc);
            MVReg b   = mat_op(c, &inst->operands[1], loc);
            uint8_t w = rv32_vreg_bytes(inst->ty);

            if (inst->op == PIR_OP_FCMP_OEQ || inst->op == PIR_OP_FCMP_OLT || inst->op == PIR_OP_FCMP_OLE) {
                MOpcode fop = (inst->op == PIR_OP_FCMP_OEQ) ? MI_RV32_FEQ
                            : (inst->op == PIR_OP_FCMP_OLT) ? MI_RV32_FLT : MI_RV32_FLE;
                emit(c, minst_make_3(fop, w, loc, mop_vreg_def(dst), mop_vreg_use(a), mop_vreg_use(b)));
            } else if (inst->op == PIR_OP_FCMP_OGT || inst->op == PIR_OP_FCMP_OGE) {
                emit(c, minst_make_3(inst->op == PIR_OP_FCMP_OGT ? MI_RV32_FLT : MI_RV32_FLE, w, loc,
                    mop_vreg_def(dst), mop_vreg_use(b), mop_vreg_use(a)));
            } else if (inst->op == PIR_OP_FCMP_ONE) {
                MVReg t1 = new_gp(c), t2 = new_gp(c);
                emit(c, minst_make_3(MI_RV32_FLT, w, loc, mop_vreg_def(t1), mop_vreg_use(a), mop_vreg_use(b)));
                emit(c, minst_make_3(MI_RV32_FLT, w, loc, mop_vreg_def(t2), mop_vreg_use(b), mop_vreg_use(a)));
                emit(c, minst_make_3(MI_RV32_OR, 4u, loc,
                    mop_vreg_def(dst), mop_vreg_use(t1), mop_vreg_use(t2)));
            } else if (inst->op == PIR_OP_FCMP_UNE || inst->op == PIR_OP_FCMP_UGT || inst->op == PIR_OP_FCMP_UGE) {
                MVReg t = new_gp(c);
                MOpcode fop = (inst->op == PIR_OP_FCMP_UNE) ? MI_RV32_FEQ
                            : (inst->op == PIR_OP_FCMP_UGT) ? MI_RV32_FLE : MI_RV32_FLT;
                emit(c, minst_make_3(fop, w, loc, mop_vreg_def(t), mop_vreg_use(a), mop_vreg_use(b)));
                emit(c, minst_make_3(MI_RV32_XORI, 4u, loc, mop_vreg_def(dst), mop_vreg_use(t), mop_imm(1)));
            } else if (inst->op == PIR_OP_FCMP_ULT || inst->op == PIR_OP_FCMP_ULE) {
                MVReg t = new_gp(c);
                emit(c, minst_make_3(inst->op == PIR_OP_FCMP_ULT ? MI_RV32_FLE : MI_RV32_FLT, w, loc,
                    mop_vreg_def(t), mop_vreg_use(b), mop_vreg_use(a)));
                emit(c, minst_make_3(MI_RV32_XORI, 4u, loc, mop_vreg_def(dst), mop_vreg_use(t), mop_imm(1)));
            } else { /* PIR_OP_FCMP_UEQ */
                MVReg eq = new_gp(c), oa = new_gp(c), ob = new_gp(c), ord = new_gp(c), unord = new_gp(c);
                emit(c, minst_make_3(MI_RV32_FEQ, w, loc, mop_vreg_def(eq), mop_vreg_use(a), mop_vreg_use(b)));
                emit(c, minst_make_3(MI_RV32_FEQ, w, loc, mop_vreg_def(oa), mop_vreg_use(a), mop_vreg_use(a)));
                emit(c, minst_make_3(MI_RV32_FEQ, w, loc, mop_vreg_def(ob), mop_vreg_use(b), mop_vreg_use(b)));
                emit(c, minst_make_3(MI_RV32_AND, 4u, loc,
                    mop_vreg_def(ord), mop_vreg_use(oa), mop_vreg_use(ob)));
                emit(c, minst_make_3(MI_RV32_XORI, 4u, loc,
                    mop_vreg_def(unord), mop_vreg_use(ord), mop_imm(1)));
                emit(c, minst_make_3(MI_RV32_OR, 4u, loc,
                    mop_vreg_def(dst), mop_vreg_use(eq), mop_vreg_use(unord)));
            }
            return;
        }

        case PIR_OP_SELECT: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t w = rv32_vreg_bytes(inst->ty);

            if (rv32_rclass(inst->ty) == MREG_CLASS_GP) {
                PirOperand abs_d = {0};
                if (rv32_match_abs_select(c, inst, NULL, NULL, &abs_d, NULL)) {
                    /* Branchless 3-instruction abs(d): srai m, d, 31; xor t, d, m; sub dst, t, m */
                    MVReg dv    = mat_op(c, &abs_d, loc);
                    MVReg smask = new_gp(c);
                    MVReg xored = new_gp(c);
                    emit(c, minst_make_3(MI_RV32_SRAI, 4u, loc,
                        mop_vreg_def(smask), mop_vreg_use(dv), mop_imm(31)));
                    emit(c, minst_make_3(MI_RV32_XOR, 4u, loc,
                        mop_vreg_def(xored), mop_vreg_use(dv), mop_vreg_use(smask)));
                    emit(c, minst_make_3(MI_RV32_SUB, 4u, loc,
                        mop_vreg_def(dst), mop_vreg_use(xored), mop_vreg_use(smask)));
                    return;
                }

                uint32_t pb = c->val_def_blk[inst->results[0]];
                PirInstId ciid = PIR_INVALID_ID, aiid = PIR_INVALID_ID;
                PirOperand src_op = {0};
                uint32_t bit = 0u;
                bool is_bt = rv32_match_bittest_select(c, pb, inst, &ciid, &aiid, &src_op, &bit);

                uint32_t tv_imm = 0u, fv_imm = 0u;
                bool tv_is_const = rv32_eval_const_u32(c, &inst->operands[1], &tv_imm);
                bool fv_is_const = rv32_eval_const_u32(c, &inst->operands[2], &fv_imm);
                PirInstId xiid = PIR_INVALID_ID;
                PirOperand c_op = {0};
                bool is_xor = rv32_match_xor_select(c, pb, inst, &xiid, &c_op);

                /* Conditional negate SELECT (+ optional hoisted sext(trunc_W)): b<inv> + sub d, zero, d */
                if (c->is_fusion_root &&
                    (c->is_fusion_root[iid] == 3u || c->is_fusion_root[iid] == 4u)) {
                    PirValueId base_v = PIR_INVALID_ID;
                    bool neg_on_true = true;
                    uint8_t ext_w = 0u;
                    if (rv32_match_cneg_select(c, pb, NULL, inst, false,
                                               &base_v, &neg_on_true, &ext_w, NULL, NULL) &&
                        base_v != PIR_INVALID_ID) {
                        MVReg bv  = c->val_vreg[base_v];
                        MVReg pre = (ext_w != 0u) ? new_gp(c) : dst;
                        emit_copy(c, pre, bv, 4u, loc);
                        MOperand lo, ro;
                        MCond cc;
                        if (c->is_fusion_root[iid] == 4u && inst->operands[0].kind == PIR_OPER_VAL) {
                            PirValueId cv_c = rv32_peel_copy(c, inst->operands[0].u.val);
                            const PirInst *cmp = &c->fn->insts.data[c->val_def_inst[cv_c]];
                            bool is_s = (cmp->op == PIR_OP_CMP_LT_S || cmp->op == PIR_OP_CMP_LE_S ||
                                         cmp->op == PIR_OP_CMP_GT_S || cmp->op == PIR_OP_CMP_GE_S);
                            cc = pir_isel_icmp_to_mcond(cmp->op);
                            if (!neg_on_true) cc = pir_asm_invert_cond(cc);
                            lo = rv32_op_is_zero_int(&cmp->operands[0])
                                 ? mop_preg_use(RV32_ZERO)
                                 : mop_vreg_use(normalize_op(c, &cmp->operands[0], cmp->ty, is_s, loc));
                            ro = rv32_op_is_zero_int(&cmp->operands[1])
                                 ? mop_preg_use(RV32_ZERO)
                                 : mop_vreg_use(normalize_op(c, &cmp->operands[1], cmp->ty, is_s, loc));
                        } else {
                            PirValueId cv_c = (inst->operands[0].kind == PIR_OPER_VAL)
                                              ? rv32_peel_copy(c, inst->operands[0].u.val) : PIR_INVALID_ID;
                            bool c_inv = (cv_c != PIR_INVALID_ID &&
                                          c->cmp_inverted &&
                                          c->val_def_inst[cv_c] != PIR_INVALID_ID &&
                                          c->cmp_inverted[c->val_def_inst[cv_c]] != 0u);
                            MVReg cond = normalize_op(c, &inst->operands[0],
                                                      pir_type_scalar(PIR_SCALAR_I8), false, loc);
                            lo = mop_vreg_use(cond);
                            ro = mop_preg_use(RV32_ZERO);
                            cc = (neg_on_true != c_inv) ? MCOND_NE : MCOND_EQ;
                        }
                        MInst cn = minst_make(MI_RV32_MV, 4u, loc);
                        cn.op_count = 5u;
                        cn.aux_id   = 1u; /* conditional negate: sub d, zero, s */
                        cn.ops[0]   = mop_vreg_defuse(pre);
                        cn.ops[1]   = mop_vreg_use(pre);
                        cn.ops[2]   = lo;
                        cn.ops[3]   = ro;
                        cn.ops[4]   = mop_cond(cc);
                        emit(c, cn);
                        if (ext_w != 0u) {
                            int64_t sh = (ext_w == 1u) ? 24 : 16;
                            MVReg tsh = new_gp(c);
                            emit(c, minst_make_3(MI_RV32_SLLI, 4u, loc,
                                mop_vreg_def(tsh), mop_vreg_use(pre), mop_imm(sh)));
                            emit(c, minst_make_3(MI_RV32_SRAI, 4u, loc,
                                mop_vreg_def(dst), mop_vreg_use(tsh), mop_imm(sh)));
                        }
                        return;
                    }
                }

                /* Fused CMP + short-branch CMOV (2-3 insns / 2-4 cyc, 0 extra temp regs). */
                if (!is_bt && !is_xor && !(fv_is_const && fv_imm == 0u) &&
                    c->is_fusion_root && (c->is_fusion_root[iid] == 1u || c->is_fusion_root[iid] == 2u) &&
                    inst->operands[0].kind == PIR_OPER_VAL) {
                    const PirInst *cmp = &c->fn->insts.data[c->val_def_inst[inst->operands[0].u.val]];
                    bool swap = (c->is_fusion_root[iid] == 2u);
                    bool is_s = (cmp->op == PIR_OP_CMP_LT_S || cmp->op == PIR_OP_CMP_LE_S ||
                                 cmp->op == PIR_OP_CMP_GT_S || cmp->op == PIR_OP_CMP_GE_S);
                    MCond cc = pir_isel_icmp_to_mcond(cmp->op);
                    if (swap) cc = pir_asm_invert_cond(cc);
                    MOperand lo = rv32_op_is_zero_int(&cmp->operands[0])
                                  ? mop_preg_use(RV32_ZERO)
                                  : mop_vreg_use(normalize_op(c, &cmp->operands[0], cmp->ty, is_s, loc));
                    MOperand ro = rv32_op_is_zero_int(&cmp->operands[1])
                                  ? mop_preg_use(RV32_ZERO)
                                  : mop_vreg_use(normalize_op(c, &cmp->operands[1], cmp->ty, is_s, loc));

                    const PirOperand *def_op = swap ? &inst->operands[1] : &inst->operands[2];
                    const PirOperand *cmv_op = swap ? &inst->operands[2] : &inst->operands[1];

                    /* Constant-bound clamp: put the rare clamp arm out-of-line so the common
                     * in-range path falls through with a single not-taken branch (0 BR_PEN). */
                    if (rv32_is_const_clamp_select(c, cmp, def_op, cmv_op, rv32_mem_bytes(inst->ty), cc)) {
                        uint32_t src_imm = 0u;
                        (void)rv32_eval_const_u32(c, cmv_op, &src_imm);
                        uint32_t k0 = 0u, k1 = 0u;
                        bool can_reuse_lo = (rv32_mem_bytes(cmp->ty) == 4u) && lo.kind == MOP_VREG &&
                                            rv32_eval_const_u32(c, &cmp->operands[0], &k0) && k0 == src_imm;
                        bool can_reuse_ro = !can_reuse_lo && (rv32_mem_bytes(cmp->ty) == 4u) &&
                                            ro.kind == MOP_VREG &&
                                            rv32_eval_const_u32(c, &cmp->operands[1], &k1) && k1 == src_imm;
                        MVReg def_v = mat_op(c, def_op, loc);
                        rv32_emit_cold_clamp(c, dst, def_v, lo, ro, cc,
                                             can_reuse_lo, can_reuse_ro, (int32_t)src_imm, loc);
                        return;
                    }

                    if (def_op->kind == PIR_OPER_IMM_INT) {
                        emit_li(c, dst, (int32_t)pir_isel_eval_imm_u32(def_op), loc);
                    } else {
                        emit_copy(c, dst, mat_op(c, def_op, loc), 4u, loc);
                    }

                    MOperand cmv_src;
                    uint32_t src_imm = 0u;
                    if (rv32_eval_const_u32(c, cmv_op, &src_imm)) {
                        uint32_t k0 = 0u, k1 = 0u;
                        if (rv32_mem_bytes(cmp->ty) == 4u && lo.kind == MOP_VREG &&
                            rv32_eval_const_u32(c, &cmp->operands[0], &k0) && k0 == src_imm) {
                            cmv_src = lo;
                        } else if (rv32_mem_bytes(cmp->ty) == 4u && ro.kind == MOP_VREG &&
                                   rv32_eval_const_u32(c, &cmp->operands[1], &k1) && k1 == src_imm) {
                            cmv_src = ro;
                        } else if (cmv_op->kind == PIR_OPER_IMM_INT ||
                                   (lo.kind == MOP_VREG && ro.kind == MOP_VREG)) {
                            cmv_src = mop_imm((int64_t)(int32_t)src_imm);
                        } else {
                            cmv_src = mop_vreg_use(mat_op(c, cmv_op, loc));
                        }
                    } else {
                        cmv_src = mop_vreg_use(mat_op(c, cmv_op, loc));
                    }

                    MInst cm = minst_make(MI_RV32_MV, 4u, loc);
                    cm.op_count = 5u;
                    cm.ops[0]   = mop_vreg_defuse(dst);
                    cm.ops[1]   = cmv_src;
                    cm.ops[2]   = lo;
                    cm.ops[3]   = ro;
                    cm.ops[4]   = mop_cond(cc);
                    emit(c, cm);
                    return;
                }

                /* Keep branchless mask lowering for bit-test, xor-select, and zero-arm selects. */
                if (is_bt || is_xor || (fv_is_const && fv_imm == 0u) || (tv_is_const && tv_imm == 0u)) {
                    MVReg mask = new_gp(c);
                    if (is_bt) {
                        MVReg sv = mat_op(c, &src_op, loc);
                        if (bit == 31u) {
                            emit(c, minst_make_3(MI_RV32_SRAI, 4u, loc,
                                mop_vreg_def(mask), mop_vreg_use(sv), mop_imm(31)));
                        } else {
                            MVReg sh = new_gp(c);
                            emit(c, minst_make_3(MI_RV32_SLLI, 4u, loc,
                                mop_vreg_def(sh), mop_vreg_use(sv), mop_imm((int64_t)(31u - bit))));
                            emit(c, minst_make_3(MI_RV32_SRAI, 4u, loc,
                                mop_vreg_def(mask), mop_vreg_use(sh), mop_imm(31)));
                        }
                    } else {
                        MVReg cond = normalize_op(c, &inst->operands[0],
                                                  pir_type_scalar(PIR_SCALAR_I8), false, loc);
                        MVReg b01 = cond;
                        if (!rv32_is_bool_val(c, &inst->operands[0])) {
                            b01 = new_gp(c);
                            emit(c, minst_make_2(MI_RV32_SNEZ, 4u, loc,
                                mop_vreg_def(b01), mop_vreg_use(cond)));
                        }
                        emit(c, minst_make_3(MI_RV32_SUB, 4u, loc,
                            mop_vreg_def(mask), mop_preg_use(RV32_ZERO), mop_vreg_use(b01)));
                    }

                    if (is_xor) {
                        MVReg fv = mat_op(c, &inst->operands[2], loc);
                        MVReg masked = new_gp(c);
                        uint32_t cv = 0u;
                        if (rv32_eval_const_u32(c, &c_op, &cv) && fits_simm12((int32_t)cv)) {
                            emit(c, minst_make_3(MI_RV32_ANDI, 4u, loc,
                                mop_vreg_def(masked), mop_vreg_use(mask), mop_imm((int32_t)cv)));
                        } else {
                            MVReg cr = mat_op(c, &c_op, loc);
                            emit(c, minst_make_3(MI_RV32_AND, 4u, loc,
                                mop_vreg_def(masked), mop_vreg_use(mask), mop_vreg_use(cr)));
                        }
                        emit(c, minst_make_3(MI_RV32_XOR, 4u, loc,
                            mop_vreg_def(dst), mop_vreg_use(fv), mop_vreg_use(masked)));
                        return;
                    }
                    if (fv_is_const && fv_imm == 0u) {
                        if (tv_is_const && fits_simm12((int32_t)tv_imm)) {
                            emit(c, minst_make_3(MI_RV32_ANDI, 4u, loc,
                                mop_vreg_def(dst), mop_vreg_use(mask), mop_imm((int32_t)tv_imm)));
                        } else {
                            MVReg tv = mat_op(c, &inst->operands[1], loc);
                            emit(c, minst_make_3(MI_RV32_AND, 4u, loc,
                                mop_vreg_def(dst), mop_vreg_use(mask), mop_vreg_use(tv)));
                        }
                        return;
                    }
                    if (tv_is_const && tv_imm == 0u) {
                        MVReg nmask = new_gp(c);
                        emit(c, minst_make_3(MI_RV32_XORI, 4u, loc,
                            mop_vreg_def(nmask), mop_vreg_use(mask), mop_imm(-1)));
                        if (fv_is_const && fits_simm12((int32_t)fv_imm)) {
                            emit(c, minst_make_3(MI_RV32_ANDI, 4u, loc,
                                mop_vreg_def(dst), mop_vreg_use(nmask), mop_imm((int32_t)fv_imm)));
                        } else {
                            MVReg fv = mat_op(c, &inst->operands[2], loc);
                            emit(c, minst_make_3(MI_RV32_AND, 4u, loc,
                                mop_vreg_def(dst), mop_vreg_use(nmask), mop_vreg_use(fv)));
                        }
                        return;
                    }

                    MVReg tv = mat_op(c, &inst->operands[1], loc);
                    MVReg fv = mat_op(c, &inst->operands[2], loc);
                    MVReg diff = new_gp(c), picked = new_gp(c);
                    emit(c, minst_make_3(MI_RV32_XOR, 4u, loc,
                        mop_vreg_def(diff), mop_vreg_use(tv), mop_vreg_use(fv)));
                    emit(c, minst_make_3(MI_RV32_AND, 4u, loc,
                        mop_vreg_def(picked), mop_vreg_use(diff), mop_vreg_use(mask)));
                    emit(c, minst_make_3(MI_RV32_XOR, 4u, loc,
                        mop_vreg_def(dst), mop_vreg_use(picked), mop_vreg_use(fv)));
                    return;
                }

                /* General unfused GP select -> short-branch CMOV (2-3 insns, <= 3 GP vregs). */
                PirValueId scv = (inst->operands[0].kind == PIR_OPER_VAL)
                                 ? rv32_peel_copy(c, inst->operands[0].u.val) : PIR_INVALID_ID;
                bool sel_c_inv = (scv != PIR_INVALID_ID &&
                                  c->cmp_inverted &&
                                  c->val_def_inst[scv] != PIR_INVALID_ID &&
                                  c->cmp_inverted[c->val_def_inst[scv]] != 0u);
                MVReg cond = normalize_op(c, &inst->operands[0],
                                          pir_type_scalar(PIR_SCALAR_I8), false, loc);
                bool swap = (inst->operands[2].kind == PIR_OPER_IMM_INT &&
                             inst->operands[1].kind != PIR_OPER_IMM_INT);
                const PirOperand *def_op = swap ? &inst->operands[1] : &inst->operands[2];
                const PirOperand *cmv_op = swap ? &inst->operands[2] : &inst->operands[1];
                MCond sel_cc = (swap != sel_c_inv) ? MCOND_EQ : MCOND_NE;
                if (scv != PIR_INVALID_ID && c->val_def_inst[scv] != PIR_INVALID_ID) {
                    const PirInst *cmp = &c->fn->insts.data[c->val_def_inst[scv]];
                    if (cmp->op >= PIR_OP_CMP_LT_S && cmp->op <= PIR_OP_CMP_GE_U) {
                        MCond cl_cc = pir_isel_icmp_to_mcond(cmp->op);
                        if (swap) cl_cc = pir_asm_invert_cond(cl_cc);
                        if (rv32_is_const_clamp_select(c, cmp, def_op, cmv_op,
                                                       rv32_mem_bytes(inst->ty), cl_cc)) {
                            uint32_t si = 0u;
                            (void)rv32_eval_const_u32(c, cmv_op, &si);
                            MVReg def_v = mat_op(c, def_op, loc);
                            rv32_emit_cold_clamp(c, dst, def_v, mop_vreg_use(cond),
                                                 mop_preg_use(RV32_ZERO), sel_cc,
                                                 false, false, (int32_t)si, loc);
                            return;
                        }
                    }
                }
                if (def_op->kind == PIR_OPER_IMM_INT) {
                    emit_li(c, dst, (int32_t)pir_isel_eval_imm_u32(def_op), loc);
                } else {
                    emit_copy(c, dst, mat_op(c, def_op, loc), 4u, loc);
                }
                MOperand cmv_src = (cmv_op->kind == PIR_OPER_IMM_INT)
                                   ? mop_imm((int64_t)(int32_t)pir_isel_eval_imm_u32(cmv_op))
                                   : mop_vreg_use(mat_op(c, cmv_op, loc));
                MInst cm = minst_make(MI_RV32_MV, 4u, loc);
                cm.op_count = 5u;
                cm.ops[0]   = mop_vreg_defuse(dst);
                cm.ops[1]   = cmv_src;
                cm.ops[2]   = mop_vreg_use(cond);
                cm.ops[3]   = mop_preg_use(RV32_ZERO);
                cm.ops[4]   = mop_cond(sel_cc);
                emit(c, cm);
                return;
            }

            MVReg cond = normalize_op(c, &inst->operands[0],
                                      pir_type_scalar(PIR_SCALAR_I8), false, loc);
            MVReg tv = mat_op(c, &inst->operands[1], loc);
            MVReg fv = mat_op(c, &inst->operands[2], loc);

            uint32_t f_blk = mfunc_new_block(c->mf, "sel_f");
            uint32_t d_blk = mfunc_new_block(c->mf, "sel_d");

            emit_copy(c, dst, tv, w, loc);
            emit(c, minst_make_4(MI_RV32_BCC, 4u, loc,
                mop_cond(MCOND_EQ), mop_vreg_use(cond), mop_preg_use(RV32_ZERO), mop_block(f_blk)));

            emit(c, minst_make_1(MI_RV32_J, 4u, loc, mop_block(d_blk)));

            mfunc_add_edge(c->mf, c->cur_mblk, f_blk);
            mfunc_add_edge(c->mf, c->cur_mblk, d_blk);

            c->cur_mblk = f_blk;
            emit_copy(c, dst, fv, w, loc);
            emit(c, minst_make_1(MI_RV32_J, 4u, loc, mop_block(d_blk)));
            mfunc_add_edge(c->mf, f_blk, d_blk);

            c->cur_mblk = d_blk;
            return;
        }

        case PIR_OP_ZEXT:
        case PIR_OP_SEXT: {
            MVReg dst = c->val_vreg[inst->results[0]];
            if (c->ext_elided && c->ext_elided[iid]) {
                emit_copy(c, dst, mat_op(c, &inst->operands[0], loc), 4u, loc);
                return;
            }
            MVReg norm = normalize_op(c, &inst->operands[0], inst->operands[0].type,
                                      inst->op == PIR_OP_SEXT, loc);
            emit_copy(c, dst, norm, 4u, loc);
            return;
        }

        case PIR_OP_TRUNC:
        case PIR_OP_PTRTOINT:
        case PIR_OP_INTTOPTR:
        case PIR_OP_ADDRSPACECAST: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg src = mat_op(c, &inst->operands[0], loc);
            emit_copy(c, dst, src, 4u, loc);
            return;
        }

        case PIR_OP_FPEXT: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg src = mat_op(c, &inst->operands[0], loc);
            emit(c, minst_make_2(MI_RV32_FCVT_D_S, 8u, loc, mop_vreg_def(dst), mop_vreg_use(src)));
            return;
        }

        case PIR_OP_FPTRUNC: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg src = mat_op(c, &inst->operands[0], loc);
            emit(c, minst_make_2(MI_RV32_FCVT_S_D, 4u, loc, mop_vreg_def(dst), mop_vreg_use(src)));
            return;
        }

        case PIR_OP_SITOFP:
        case PIR_OP_UITOFP: {
            MVReg dst = c->val_vreg[inst->results[0]];
            bool is_s = (inst->op == PIR_OP_SITOFP);
            MVReg src = normalize_op(c, &inst->operands[0], inst->operands[0].type, is_s, loc);
            emit(c, minst_make_2(is_s ? MI_RV32_FCVT_F_W : MI_RV32_FCVT_F_WU, rv32_vreg_bytes(inst->ty), loc,
                mop_vreg_def(dst), mop_vreg_use(src)));
            return;
        }

        case PIR_OP_FPTOSI:
        case PIR_OP_FPTOUI: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg src = mat_op(c, &inst->operands[0], loc);
            uint8_t fw = rv32_vreg_bytes(inst->operands[0].type);
            bool is_s = (inst->op == PIR_OP_FPTOSI);
            PirScalarType dsc = inst->ty.u.scalar;

            if (inst->flags & PIR_FLAG_TRAP) {
                if (!c->target->caps.has_hw_f64 && fw == 4u) {
                    /* Single-precision-only FPU (e.g. rv32imafc): check bounds in f32. */
                    MVReg ord = new_gp(c);
                    emit(c, minst_make_3(MI_RV32_FEQ, 4u, loc,
                        mop_vreg_def(ord), mop_vreg_use(src), mop_vreg_use(src)));
                    emit_bcc_trap(c, MCOND_EQ, ord, MVREG_NONE, loc);

                    PirFpToIntBounds bnd;
                    pir_fp_to_int_bounds(dsc, is_s, true, true, &bnd);
                    MVReg fl = new_fp(c, 4u), fh = new_fp(c, 4u);
                    emit_imm_fp(c, fl, bnd.lo_bits, 4u, loc);
                    emit_imm_fp(c, fh, bnd.hi_bits, 4u, loc);
                    MVReg bad_lo = new_gp(c), bad_hi = new_gp(c);
                    emit(c, minst_make_3(bnd.use_le ? MI_RV32_FLE : MI_RV32_FLT, 4u, loc,
                        mop_vreg_def(bad_lo), mop_vreg_use(src), mop_vreg_use(fl)));
                    emit_bcc_trap(c, MCOND_NE, bad_lo, MVREG_NONE, loc);
                    emit(c, minst_make_3(MI_RV32_FLE, 4u, loc,
                        mop_vreg_def(bad_hi), mop_vreg_use(fh), mop_vreg_use(src)));
                    emit_bcc_trap(c, MCOND_NE, bad_hi, MVREG_NONE, loc);
                } else {
                    /* Promote f32 -> f64 for exact range comparisons against int bounds. */
                    MVReg fd = src;
                    if (fw == 4u) {
                        fd = new_fp(c, 8u);
                        emit(c, minst_make_2(MI_RV32_FCVT_D_S, 8u, loc, mop_vreg_def(fd), mop_vreg_use(src)));
                    }
                    /* NaN check: feq fd, fd == 0 -> trap */
                    MVReg ord = new_gp(c);
                    emit(c, minst_make_3(MI_RV32_FEQ, 8u, loc,
                        mop_vreg_def(ord), mop_vreg_use(fd), mop_vreg_use(fd)));
                    emit_bcc_trap(c, MCOND_EQ, ord, MVREG_NONE, loc);

                    /* Bounds check in f64 (truncation toward zero: valid iff lo_excl < x < hi_excl). */
                    uint8_t dw = (dsc == PIR_SCALAR_I8) ? 1u : (dsc == PIR_SCALAR_I16) ? 2u : 4u;
                    PirFptoiBounds b = pir_isel_fptoi_bounds(is_s, dw);
                    MVReg fl = new_fp(c, 8u), fh = new_fp(c, 8u);
                    emit_imm_fp(c, fl, b.lo_f64_bits, 8u, loc);
                    emit_imm_fp(c, fh, b.hi_f64_bits, 8u, loc);
                    MVReg bad_lo = new_gp(c), bad_hi = new_gp(c);
                    emit(c, minst_make_3(MI_RV32_FLE, 8u, loc,
                        mop_vreg_def(bad_lo), mop_vreg_use(fd), mop_vreg_use(fl)));
                    emit_bcc_trap(c, MCOND_NE, bad_lo, MVREG_NONE, loc);
                    emit(c, minst_make_3(MI_RV32_FLE, 8u, loc,
                        mop_vreg_def(bad_hi), mop_vreg_use(fh), mop_vreg_use(fd)));
                    emit_bcc_trap(c, MCOND_NE, bad_hi, MVREG_NONE, loc);
                }
            }

            MVReg raw = new_gp(c);
            emit(c, minst_make_2(is_s ? MI_RV32_FCVT_W_F : MI_RV32_FCVT_WU_F, fw, loc,
                mop_vreg_def(raw), mop_vreg_use(src)));

            if (inst->flags & PIR_FLAG_UNSAFE) {
                emit_copy(c, dst, raw, 4u, loc);
                return;
            }

            /* RISC-V fcvt maps NaN to INT_MAX/UINT_MAX, whereas PIR [sat] requires NaN -> 0. */
            MVReg not_nan = new_gp(c), mask = new_gp(c), sat = new_gp(c);
            emit(c, minst_make_3(MI_RV32_FEQ, fw, loc,
                mop_vreg_def(not_nan), mop_vreg_use(src), mop_vreg_use(src)));
            /* mask = -not_nan (0 if NaN, -1 if non-NaN) */
            emit(c, minst_make_3(MI_RV32_SUB, 4u, loc,
                mop_vreg_def(mask), mop_preg_use(RV32_ZERO), mop_vreg_use(not_nan)));
            emit(c, minst_make_3(MI_RV32_AND, 4u, loc,
                mop_vreg_def(sat), mop_vreg_use(raw), mop_vreg_use(mask)));

            if (dsc == PIR_SCALAR_I8 || dsc == PIR_SCALAR_I16) {
                int32_t lo_i = is_s ? (dsc == PIR_SCALAR_I8 ? INT8_MIN : INT16_MIN) : 0;
                int32_t hi_i = is_s ? (dsc == PIR_SCALAR_I8 ? INT8_MAX : INT16_MAX)
                                    : (dsc == PIR_SCALAR_I8 ? 255 : 65535);
                MVReg vhi = new_gp(c);
                emit_li(c, vhi, hi_i, loc);

                /* Clamp sat to [lo_i, hi_i] using well-formed single-terminator MIR blocks. */
                uint32_t chk_hi    = mfunc_new_block(c->mf, "cl_hi");
                uint32_t cl_hi_set = mfunc_new_block(c->mf, "cl_hset");
                uint32_t cl_dn     = mfunc_new_block(c->mf, "cl_dn");
                emit_copy(c, dst, sat, 4u, loc);
                if (is_s) {
                    MVReg vlo = new_gp(c);
                    emit_li(c, vlo, lo_i, loc);
                    uint32_t cl_lo = mfunc_new_block(c->mf, "cl_lo");
                    emit(c, minst_make_4(MI_RV32_BCC, 4u, loc,
                        mop_cond(MCOND_GE), mop_vreg_use(sat), mop_vreg_use(vlo), mop_block(chk_hi)));
                    emit(c, minst_make_1(MI_RV32_J, 4u, loc, mop_block(cl_lo)));
                    mfunc_add_edge(c->mf, c->cur_mblk, chk_hi);
                    mfunc_add_edge(c->mf, c->cur_mblk, cl_lo);

                    c->cur_mblk = cl_lo;
                    emit_copy(c, dst, vlo, 4u, loc);
                    emit(c, minst_make_1(MI_RV32_J, 4u, loc, mop_block(cl_dn)));
                    mfunc_add_edge(c->mf, cl_lo, cl_dn);
                } else {
                    emit(c, minst_make_1(MI_RV32_J, 4u, loc, mop_block(chk_hi)));
                    mfunc_add_edge(c->mf, c->cur_mblk, chk_hi);
                }
                c->cur_mblk = chk_hi;
                emit(c, minst_make_4(MI_RV32_BCC, 4u, loc,
                    mop_cond(is_s ? MCOND_LE : MCOND_LS), mop_vreg_use(sat), mop_vreg_use(vhi), mop_block(cl_dn)));
                emit(c, minst_make_1(MI_RV32_J, 4u, loc, mop_block(cl_hi_set)));
                mfunc_add_edge(c->mf, chk_hi, cl_dn);
                mfunc_add_edge(c->mf, chk_hi, cl_hi_set);

                c->cur_mblk = cl_hi_set;
                emit_copy(c, dst, vhi, 4u, loc);
                emit(c, minst_make_1(MI_RV32_J, 4u, loc, mop_block(cl_dn)));
                mfunc_add_edge(c->mf, cl_hi_set, cl_dn);
                c->cur_mblk = cl_dn;
            } else {
                emit_copy(c, dst, sat, 4u, loc);
            }
            return;
        }

        case PIR_OP_BITCAST: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MRegClass dc = rv32_rclass(inst->ty);
            if (inst->operands[0].kind == PIR_OPER_IMM_INT && dc == MREG_CLASS_FP) {
                uint64_t raw = inst->operands[0].u.imm_int.is_negative
                               ? (UINT64_C(0) - inst->operands[0].u.imm_int.lo)
                               : inst->operands[0].u.imm_int.lo;
                emit_imm_fp(c, dst, raw, rv32_vreg_bytes(inst->ty), loc);
                return;
            }
            MVReg src = mat_op(c, &inst->operands[0], loc);
            MRegClass sc = c->mf->vregs.data[src].rclass;
            if (dc == sc) {
                emit_copy(c, dst, src, rv32_vreg_bytes(inst->ty), loc);
            } else if (dc == MREG_CLASS_FP && sc == MREG_CLASS_GP) {
                emit(c, minst_make_2(MI_RV32_FMV_W_X, 4u, loc, mop_vreg_def(dst), mop_vreg_use(src)));
            } else {
                emit(c, minst_make_2(MI_RV32_FMV_X_W, 4u, loc, mop_vreg_def(dst), mop_vreg_use(src)));
            }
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
            uint32_t min_al = (c->target->arch == PIR_ARCH_RV32EC) ? 4u : 16u;
            uint32_t al = inst->align > min_al ? inst->align : min_al;

            MVReg sp_cur = new_gp(c), sp_sub = new_gp(c), sp_new = new_gp(c);
            MInst gsp = minst_make(MI_RV32_MOV_SP, 4u, loc);
            gsp.aux_id = 0u; gsp.op_count = 1u; gsp.ops[0] = mop_vreg_def(sp_cur);
            emit(c, gsp);

            emit(c, minst_make_3(MI_RV32_SUB, 4u, loc,
                mop_vreg_def(sp_sub), mop_vreg_use(sp_cur), mop_vreg_use(sz)));

            int32_t mask = -(int32_t)al;
            if (fits_simm12(mask)) {
                MInst an = minst_make_3(MI_RV32_ANDI, 4u, loc,
                    mop_vreg_def(sp_new), mop_vreg_use(sp_sub), mop_imm(mask));
                emit(c, an);
            } else {
                MVReg mr = new_gp(c);
                emit_li(c, mr, mask, loc);
                emit(c, minst_make_3(MI_RV32_AND, 4u, loc,
                    mop_vreg_def(sp_new), mop_vreg_use(sp_sub), mop_vreg_use(mr)));
            }

            MInst ssp = minst_make(MI_RV32_MOV_SP, 4u, loc);
            ssp.aux_id = 1u; ssp.op_count = 1u; ssp.ops[0] = mop_vreg_use(sp_new);
            emit(c, ssp);

            emit_copy(c, dst, sp_new, 4u, loc);
            return;
        }

        case PIR_OP_STACKSAVE: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MInst gsp = minst_make(MI_RV32_MOV_SP, 4u, loc);
            gsp.aux_id = 0u; gsp.op_count = 1u; gsp.ops[0] = mop_vreg_def(dst);
            emit(c, gsp);
            return;
        }

        case PIR_OP_STACKRESTORE: {
            MVReg src = mat_op(c, &inst->operands[0], loc);
            MInst ssp = minst_make(MI_RV32_MOV_SP, 4u, loc);
            ssp.aux_id = 1u; ssp.op_count = 1u; ssp.ops[0] = mop_vreg_use(src);
            emit(c, ssp);
            return;
        }

        case PIR_OP_PTR_ADD: {
            MVReg dst  = c->val_vreg[inst->results[0]];
            MVReg base = mat_op(c, &inst->operands[0], loc);
            if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                int32_t imm = (int32_t)pir_isel_eval_imm_u32(&inst->operands[1]);
                if (fits_simm12(imm)) {
                    emit(c, minst_make_3(MI_RV32_ADDI, 4u, loc,
                        mop_vreg_def(dst), mop_vreg_use(base), mop_imm(imm)));
                    return;
                }
            }
            MVReg off = mat_op(c, &inst->operands[1], loc);
            emit(c, minst_make_3(MI_RV32_ADD, 4u, loc,
                mop_vreg_def(dst), mop_vreg_use(base), mop_vreg_use(off)));
            return;
        }

        case PIR_OP_LOAD: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t w = rv32_mem_bytes(inst->ty);
            bool is_fp = (rv32_rclass(inst->ty) == MREG_CLASS_FP);
            bool is_s  = (!is_fp && c->load_signed_ext && c->load_signed_ext[iid] != 0u);
            uint32_t slot = UINT32_MAX;
            const PirOperand *base_op = &inst->operands[0];
            PirValueId base_val = PIR_INVALID_ID;
            int64_t disp = 0;
            rv32_resolve_mem_addr(c, &inst->operands[0], &slot, &base_op, &base_val, &disp);
            if (slot != UINT32_MAX) {
                MInst ld = minst_make_3(MI_LOAD_SLOT, w, loc,
                    mop_vreg_def(dst), mop_slot(slot), mop_imm(disp));
                ld.is_signed = is_s;
                emit(c, ld);
                return;
            }
            MVReg ptr = (base_val != PIR_INVALID_ID) ? c->val_vreg[base_val] : mat_op(c, base_op, loc);
            MInst ld = minst_make_3(is_fp ? MI_RV32_FLD : MI_RV32_LD, w, loc,
                mop_vreg_def(dst), mop_vreg_use(ptr), mop_imm(disp));
            ld.is_signed = is_s;
            emit(c, ld);
            return;
        }

        case PIR_OP_STORE: {
            uint8_t w = rv32_mem_bytes(inst->ty);
            bool is_fp = (rv32_rclass(inst->ty) == MREG_CLASS_FP);
            bool store_zero = (!is_fp && rv32_op_is_zero_int(&inst->operands[0]));
            MOperand val_op = store_zero ? mop_preg_use(RV32_ZERO)
                                         : mop_vreg_use(mat_op(c, &inst->operands[0], loc));
            uint32_t slot = UINT32_MAX;
            const PirOperand *base_op = &inst->operands[1];
            PirValueId base_val = PIR_INVALID_ID;
            int64_t disp = 0;
            rv32_resolve_mem_addr(c, &inst->operands[1], &slot, &base_op, &base_val, &disp);
            if (slot != UINT32_MAX) {
                emit(c, minst_make_3(MI_STORE_SLOT, w, loc,
                    val_op, mop_slot(slot), mop_imm(disp)));
                return;
            }
            MVReg ptr = (base_val != PIR_INVALID_ID) ? c->val_vreg[base_val] : mat_op(c, base_op, loc);
            emit(c, minst_make_3(is_fp ? MI_RV32_FST : MI_RV32_ST, w, loc,
                val_op, mop_vreg_use(ptr), mop_imm(disp)));
            return;
        }

        case PIR_OP_FENCE: {
            MInst f = minst_make(MI_RV32_FENCE, 4u, loc);
            f.aux_id = (uint32_t)inst->order;
            emit(c, f);
            return;
        }

        case PIR_OP_ATOMIC_LOAD: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg ptr = mat_op(c, &inst->operands[0], loc);
            uint8_t w = rv32_mem_bytes(inst->ty);
            if (inst->order == PIR_ORDER_SEQ_CST) {
                MInst f0 = minst_make(MI_RV32_FENCE, 4u, loc);
                f0.aux_id = (uint32_t)PIR_ORDER_SEQ_CST;
                emit(c, f0);
            }
            MInst ld = minst_make_3(MI_RV32_LD, w, loc, mop_vreg_def(dst), mop_vreg_use(ptr), mop_imm(0));
            ld.is_signed = false;
            emit(c, ld);
            if (inst->order == PIR_ORDER_ACQUIRE || inst->order == PIR_ORDER_SEQ_CST) {
                MInst f1 = minst_make(MI_RV32_FENCE, 4u, loc);
                f1.aux_id = (uint32_t)PIR_ORDER_ACQUIRE;
                emit(c, f1);
            }
            return;
        }

        case PIR_OP_ATOMIC_STORE: {
            MVReg val = mat_op(c, &inst->operands[0], loc);
            MVReg ptr = mat_op(c, &inst->operands[1], loc);
            uint8_t w = rv32_mem_bytes(inst->ty);
            if (inst->order == PIR_ORDER_RELEASE || inst->order == PIR_ORDER_SEQ_CST) {
                MInst f0 = minst_make(MI_RV32_FENCE, 4u, loc);
                f0.aux_id = (uint32_t)PIR_ORDER_RELEASE;
                emit(c, f0);
            }
            emit(c, minst_make_3(MI_RV32_ST, w, loc, mop_vreg_use(val), mop_vreg_use(ptr), mop_imm(0)));
            if (inst->order == PIR_ORDER_SEQ_CST) {
                MInst f1 = minst_make(MI_RV32_FENCE, 4u, loc);
                f1.aux_id = (uint32_t)PIR_ORDER_SEQ_CST;
                emit(c, f1);
            }
            return;
        }

        case PIR_OP_ATOMIC_RMW: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg ptr = mat_op(c, &inst->operands[0], loc);
            MVReg val = mat_op(c, &inst->operands[1], loc);
            uint8_t w = rv32_mem_bytes(inst->ty);
            bool is_rv32e = (c->target->arch == PIR_ARCH_RV32EC);
            /* Pin operands to distinct GP regs disjoint from internal scratches
             * (RV32EC: a0..a2, internal t1/t2; RV32: t0..t2, internal t4..t6). */
            MVReg p_old = new_gp(c); c->mf->vregs.data[p_old].fixed_preg = is_rv32e ? RV32_A0 : RV32_T0;
            MVReg p_ptr = new_gp(c); c->mf->vregs.data[p_ptr].fixed_preg = is_rv32e ? RV32_A1 : RV32_T1;
            MVReg p_val = new_gp(c); c->mf->vregs.data[p_val].fixed_preg = is_rv32e ? RV32_A2 : RV32_T2;

            if (is_rv32e) {
                MPCopyEntry ents[2];
                memset(ents, 0, sizeof(ents));
                ents[0].dst = p_ptr; ents[0].src = ptr; ents[0].rclass = MREG_CLASS_GP; ents[0].byte_size = 4u;
                ents[1].dst = p_val; ents[1].src = val; ents[1].rclass = MREG_CLASS_GP; ents[1].byte_size = 4u;
                uint32_t pid = mfunc_add_pcopy(c->mf, ents, 2u);
                MInst pc = minst_make(MI_PCOPY, 4u, loc);
                pc.aux_id = pid;
                emit(c, pc);
            } else {
                emit(c, minst_make_2(MI_COPY, 4u, loc, mop_vreg_def(p_ptr), mop_vreg_use(ptr)));
                emit(c, minst_make_2(MI_COPY, 4u, loc, mop_vreg_def(p_val), mop_vreg_use(val)));
            }

            MInst rmw = minst_make_3(MI_RV32_ATOMIC_RMW, w, loc,
                mop_vreg_def_ec(p_old), mop_vreg_use(p_ptr), mop_vreg_use(p_val));
            rmw.aux_id   = (uint32_t)inst->rmw_op;
            rmw.aux_id2  = (uint32_t)inst->order;
            emit(c, rmw);

            emit(c, minst_make_2(MI_COPY, 4u, loc, mop_vreg_def(dst), mop_vreg_use(p_old)));
            return;
        }

        case PIR_OP_ATOMIC_CMPXCHG: {
            MVReg old_v = c->val_vreg[inst->results[0]];
            MVReg ok_v  = c->val_vreg[inst->results[1]];
            MVReg ptr   = mat_op(c, &inst->operands[0], loc);
            MVReg exp_v = mat_op(c, &inst->operands[1], loc);
            MVReg des_v = mat_op(c, &inst->operands[2], loc);
            uint8_t w   = rv32_mem_bytes(inst->ty);
            bool is_rv32e = (c->target->arch == PIR_ARCH_RV32EC);
            /* Pin all 5 operands to distinct GP regs disjoint from internal scratches
             * (RV32EC: a0..a4, internal t1/t2; RV32: t0..t3, a0, internal t4..t6). */
            MVReg p_old = new_gp(c); c->mf->vregs.data[p_old].fixed_preg = is_rv32e ? RV32_A0 : RV32_T0;
            MVReg p_ok  = new_gp(c); c->mf->vregs.data[p_ok].fixed_preg  = is_rv32e ? RV32_A1 : RV32_T1;
            MVReg p_ptr = new_gp(c); c->mf->vregs.data[p_ptr].fixed_preg = is_rv32e ? RV32_A2 : RV32_T2;
            MVReg p_exp = new_gp(c); c->mf->vregs.data[p_exp].fixed_preg = is_rv32e ? RV32_A3 : RV32_T3;
            MVReg p_des = new_gp(c); c->mf->vregs.data[p_des].fixed_preg = is_rv32e ? RV32_A4 : RV32_A0;

            if (is_rv32e) {
                MPCopyEntry ents[3];
                memset(ents, 0, sizeof(ents));
                ents[0].dst = p_ptr; ents[0].src = ptr;   ents[0].rclass = MREG_CLASS_GP; ents[0].byte_size = 4u;
                ents[1].dst = p_exp; ents[1].src = exp_v; ents[1].rclass = MREG_CLASS_GP; ents[1].byte_size = 4u;
                ents[2].dst = p_des; ents[2].src = des_v; ents[2].rclass = MREG_CLASS_GP; ents[2].byte_size = 4u;
                uint32_t pid = mfunc_add_pcopy(c->mf, ents, 3u);
                MInst pc = minst_make(MI_PCOPY, 4u, loc);
                pc.aux_id = pid;
                emit(c, pc);
            } else {
                emit(c, minst_make_2(MI_COPY, 4u, loc, mop_vreg_def(p_ptr), mop_vreg_use(ptr)));
                emit(c, minst_make_2(MI_COPY, 4u, loc, mop_vreg_def(p_exp), mop_vreg_use(exp_v)));
                emit(c, minst_make_2(MI_COPY, 4u, loc, mop_vreg_def(p_des), mop_vreg_use(des_v)));
            }

            MInst cas = minst_make(MI_RV32_ATOMIC_CAS, w, loc);
            cas.aux_id   = (uint32_t)inst->order;
            cas.aux_id2  = (uint32_t)inst->fail_order;
            cas.op_count = 5u;
            cas.ops[0]   = mop_vreg_def_ec(p_old);
            cas.ops[1]   = mop_vreg_def_ec(p_ok);
            cas.ops[2]   = mop_vreg_use(p_ptr);
            cas.ops[3]   = mop_vreg_use(p_exp);
            cas.ops[4]   = mop_vreg_use(p_des);
            emit(c, cas);

            emit(c, minst_make_2(MI_COPY, 4u, loc, mop_vreg_def(old_v), mop_vreg_use(p_old)));
            emit(c, minst_make_2(MI_COPY, 4u, loc, mop_vreg_def(ok_v), mop_vreg_use(p_ok)));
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
            uint32_t dst_b = c->pir_to_mblk[inst->targets[0].target];
            emit(c, minst_make_1(MI_RV32_J, 4u, loc, mop_block(dst_b)));
            mfunc_add_edge(c->mf, c->cur_mblk, dst_b);
            return;
        }

        case PIR_OP_BR: {
            uint32_t t_blk = resolve_edge_target(c, &inst->targets[0], loc);
            uint32_t f_blk = resolve_edge_target(c, &inst->targets[1], loc);
            if (c->is_fusion_root && c->is_fusion_root[iid] == 2u && inst->operands[0].kind == PIR_OPER_VAL) {
                PirValueId cv = inst->operands[0].u.val;
                PirInstId ciid = c->val_def_inst[cv];
                Rv32Cmp64 m;
                if (ciid != PIR_INVALID_ID && rv32_match_cmp64_br(c, c->val_def_blk[cv], ciid, false, &m)) {
                    if (m.invert) { uint32_t tmp = t_blk; t_blk = f_blk; f_blk = tmp; }
                    MOperand ahi = rv32_op_is_zero_int(&m.ahi) ? mop_preg_use(RV32_ZERO)
                                                               : mop_vreg_use(mat_op(c, &m.ahi, loc));
                    MOperand bhi = rv32_op_is_zero_int(&m.bhi) ? mop_preg_use(RV32_ZERO)
                                                               : mop_vreg_use(mat_op(c, &m.bhi, loc));
                    MOperand alo = rv32_op_is_zero_int(&m.alo) ? mop_preg_use(RV32_ZERO)
                                                               : mop_vreg_use(mat_op(c, &m.alo, loc));
                    MOperand blo = rv32_op_is_zero_int(&m.blo) ? mop_preg_use(RV32_ZERO)
                                                               : mop_vreg_use(mat_op(c, &m.blo, loc));
                    if (m.is_eq && m.hi_cc == MCOND_EQ) {
                        emit(c, minst_make_4(MI_RV32_BCC, 4u, loc, mop_cond(MCOND_NE), ahi, bhi, mop_block(f_blk)));
                        emit(c, minst_make_4(MI_RV32_BCC, 4u, loc, mop_cond(MCOND_EQ), alo, blo, mop_block(t_blk)));
                    } else if (m.is_eq) {
                        emit(c, minst_make_4(MI_RV32_BCC, 4u, loc, mop_cond(MCOND_NE), ahi, bhi, mop_block(t_blk)));
                        emit(c, minst_make_4(MI_RV32_BCC, 4u, loc, mop_cond(MCOND_NE), alo, blo, mop_block(t_blk)));
                    } else {
                        emit(c, minst_make_4(MI_RV32_BCC, 4u, loc, mop_cond(m.hi_cc),  ahi, bhi, mop_block(t_blk)));
                        emit(c, minst_make_4(MI_RV32_BCC, 4u, loc, mop_cond(MCOND_NE), ahi, bhi, mop_block(f_blk)));
                        emit(c, minst_make_4(MI_RV32_BCC, 4u, loc, mop_cond(m.lo_cc),  alo, blo, mop_block(t_blk)));
                    }
                    emit(c, minst_make_1(MI_RV32_J, 4u, loc, mop_block(f_blk)));
                    mfunc_add_edge(c->mf, c->cur_mblk, t_blk);
                    mfunc_add_edge(c->mf, c->cur_mblk, f_blk);
                    return;
                }
            }
            if (c->is_fusion_root && (c->is_fusion_root[iid] == 1u || c->is_fusion_root[iid] == 3u) &&
                inst->operands[0].kind == PIR_OPER_VAL) {
                PirInstId ciid = c->val_def_inst[rv32_peel_copy(c, inst->operands[0].u.val)];
                const PirInst *cmp = &c->fn->insts.data[ciid];
                bool br_inv = false;
                if (c->is_fusion_root[iid] == 3u && cmp->operands[0].kind == PIR_OPER_VAL) {
                    ciid = c->val_def_inst[rv32_peel_copy(c, cmp->operands[0].u.val)];
                    cmp  = &c->fn->insts.data[ciid];
                    br_inv = true;
                }
                if (cmp->op >= PIR_OP_CMP_EQ && cmp->op <= PIR_OP_CMP_GE_U) {
                    bool is_s = (cmp->op == PIR_OP_CMP_LT_S || cmp->op == PIR_OP_CMP_LE_S ||
                                 cmp->op == PIR_OP_CMP_GT_S || cmp->op == PIR_OP_CMP_GE_S);
                    MCond cc = pir_isel_icmp_to_mcond(cmp->op);
                    if (br_inv) cc = pir_asm_invert_cond(cc);
                    MOperand lo = rv32_op_is_zero_int(&cmp->operands[0])
                                  ? mop_preg_use(RV32_ZERO)
                                  : mop_vreg_use(normalize_op(c, &cmp->operands[0], cmp->ty, is_s, loc));
                    MOperand ro = rv32_op_is_zero_int(&cmp->operands[1])
                                  ? mop_preg_use(RV32_ZERO)
                                  : mop_vreg_use(normalize_op(c, &cmp->operands[1], cmp->ty, is_s, loc));
                    emit(c, minst_make_4(MI_RV32_BCC, 4u, loc,
                        mop_cond(cc), lo, ro, mop_block(t_blk)));
                    emit(c, minst_make_1(MI_RV32_J, 4u, loc, mop_block(f_blk)));
                    mfunc_add_edge(c->mf, c->cur_mblk, t_blk);
                    mfunc_add_edge(c->mf, c->cur_mblk, f_blk);
                    return;
                }
                if (cmp->op >= PIR_OP_ADD_OVF_S && cmp->op <= PIR_OP_MUL_OVF_U) {
                    MVReg dv = (cmp->results[0] != PIR_INVALID_ID)
                               ? c->val_vreg[cmp->results[0]]
                               : new_gp(c);
                    rv32_emit_ovf_core(c, cmp, dv, MVREG_NONE, true, t_blk, f_blk, loc);
                    return;
                }
                if (cmp->op >= PIR_OP_FCMP_OEQ && cmp->op <= PIR_OP_FCMP_UGE) {
                    MVReg a = mat_op(c, &cmp->operands[0], loc);
                    MVReg b = mat_op(c, &cmp->operands[1], loc);
                    uint8_t fw = rv32_vreg_bytes(cmp->ty);
                    MVReg tmp = new_gp(c);
                    MOpcode fop = MI_RV32_FEQ;
                    bool swap_ab = false;
                    bool invert = false;
                    switch ((unsigned)cmp->op) {
                        case PIR_OP_FCMP_OEQ: fop = MI_RV32_FEQ; break;
                        case PIR_OP_FCMP_OLT: fop = MI_RV32_FLT; break;
                        case PIR_OP_FCMP_OLE: fop = MI_RV32_FLE; break;
                        case PIR_OP_FCMP_OGT: fop = MI_RV32_FLT; swap_ab = true; break;
                        case PIR_OP_FCMP_OGE: fop = MI_RV32_FLE; swap_ab = true; break;
                        case PIR_OP_FCMP_UNE: fop = MI_RV32_FEQ; invert = true; break;
                        case PIR_OP_FCMP_UGT: fop = MI_RV32_FLE; invert = true; break;
                        case PIR_OP_FCMP_UGE: fop = MI_RV32_FLT; invert = true; break;
                        case PIR_OP_FCMP_ULT: fop = MI_RV32_FLE; swap_ab = true; invert = true; break;
                        case PIR_OP_FCMP_ULE: fop = MI_RV32_FLT; swap_ab = true; invert = true; break;
                        default: break;
                    }
                    emit(c, minst_make_3(fop, fw, loc, mop_vreg_def(tmp),
                        mop_vreg_use(swap_ab ? b : a), mop_vreg_use(swap_ab ? a : b)));
                    emit(c, minst_make_4(MI_RV32_BCC, 4u, loc,
                        mop_cond(invert ? MCOND_EQ : MCOND_NE),
                        mop_vreg_use(tmp), mop_preg_use(RV32_ZERO), mop_block(t_blk)));
                    emit(c, minst_make_1(MI_RV32_J, 4u, loc, mop_block(f_blk)));
                    mfunc_add_edge(c->mf, c->cur_mblk, t_blk);
                    mfunc_add_edge(c->mf, c->cur_mblk, f_blk);
                    return;
                }
            }
            PirValueId bcv_u = (inst->operands[0].kind == PIR_OPER_VAL)
                               ? rv32_peel_copy(c, inst->operands[0].u.val) : PIR_INVALID_ID;
            bool br_c_inv = (bcv_u != PIR_INVALID_ID &&
                             c->cmp_inverted &&
                             c->val_def_inst[bcv_u] != PIR_INVALID_ID &&
                             c->cmp_inverted[c->val_def_inst[bcv_u]] != 0u);
            MVReg cond = normalize_op(c, &inst->operands[0],
                                      pir_type_scalar(PIR_SCALAR_I8), false, loc);
            emit(c, minst_make_4(MI_RV32_BCC, 4u, loc,
                mop_cond(br_c_inv ? MCOND_EQ : MCOND_NE), mop_vreg_use(cond), mop_preg_use(RV32_ZERO), mop_block(t_blk)));
            emit(c, minst_make_1(MI_RV32_J, 4u, loc, mop_block(f_blk)));
            mfunc_add_edge(c->mf, c->cur_mblk, t_blk);
            mfunc_add_edge(c->mf, c->cur_mblk, f_blk);
            return;
        }

        case PIR_OP_SWITCH: {
            MVReg val = normalize_op(c, &inst->operands[0], inst->ty, true, loc);
            uint32_t nc = inst->switch_case_count;
            uint32_t def_b = resolve_edge_target(c, &inst->targets[0], loc);

            /* Check if dense jump table is profitable (range <= 128 && nc >= 4). */
            PirSwitchPlan plan = pir_target_plan_switch(c->target, inst);
            if (plan.use_jtable) {
                uint32_t *cmblks = (uint32_t *)malloc((size_t)nc * sizeof(uint32_t));
                if (!cmblks) abort();
                for (uint32_t k = 0u; k < nc; ++k) {
                    cmblks[k] = resolve_edge_target(c, &inst->switch_cases[k].target, loc);
                }
                uint32_t jt_id = pir_isel_build_jtable(c->mf, inst, &plan, def_b, cmblks);
                free(cmblks);
                MVReg sw_v = val;
                if (c->target->arch != PIR_ARCH_RV32EC) {
                    sw_v = new_gp(c);
                    c->mf->vregs.data[sw_v].fixed_preg = RV32_T0;
                    emit(c, minst_make_2(MI_COPY, 4u, loc, mop_vreg_def(sw_v), mop_vreg_use(val)));
                }
                emit(c, minst_make_3(MI_RV32_SWITCH_TBL, 4u, loc,
                    mop_vreg_use(sw_v), mop_jtable(jt_id), mop_block(def_b)));
                mfunc_add_edge(c->mf, c->cur_mblk, def_b);
                const MJTable *jt = &c->mf->jtables.data[jt_id];
                for (uint32_t i = 0u; i < jt->num_entries; ++i) {
                    mfunc_add_edge(c->mf, c->cur_mblk, jt->targets[i]);
                }
                return;
            }

            /* Linear compare-and-branch chain. */
            for (uint32_t k = 0u; k < nc; ++k) {
                int32_t sv = (int32_t)pir_isel_switch_case_s64(&inst->switch_cases[k], inst->ty);
                uint32_t tb = resolve_edge_target(c, &inst->switch_cases[k].target, loc);
                if (sv == 0) {
                    emit(c, minst_make_4(MI_RV32_BCC, 4u, loc,
                        mop_cond(MCOND_EQ), mop_vreg_use(val), mop_preg_use(RV32_ZERO), mop_block(tb)));
                } else {
                    MVReg kv = new_gp(c);
                    emit_li(c, kv, sv, loc);
                    emit(c, minst_make_4(MI_RV32_BCC, 4u, loc,
                        mop_cond(MCOND_EQ), mop_vreg_use(val), mop_vreg_use(kv), mop_block(tb)));
                }
                mfunc_add_edge(c->mf, c->cur_mblk, tb);
            }
            emit(c, minst_make_1(MI_RV32_J, 4u, loc, mop_block(def_b)));
            mfunc_add_edge(c->mf, c->cur_mblk, def_b);
            return;
        }

        case PIR_OP_RET: {
            if (inst->operand_count >= 1u) {
                uint32_t nret = inst->operand_count;
                MVReg rvs[4];
                MPReg rregs[4];
                uint8_t rws[4];
                uint32_t rg = 0u, rf = 0u;
                for (uint32_t k = 0u; k < nret && k < 4u; ++k) {
                    PirType rty = pir_fn_ret_type(c->fn, k);
                    MVReg rv = mat_op(c, &inst->operands[k], loc);
                    if (nret == 1u && rty.kind == PIR_TYPE_SCALAR &&
                        (rty.u.scalar == PIR_SCALAR_I8 || rty.u.scalar == PIR_SCALAR_I16)) {
                        if ((c->fn->attrs & PIR_FATTR_RET_SIGNEXT) != 0u) {
                            rv = emit_normalize_subword(c, rv, rty, true, loc);
                        } else if ((c->fn->attrs & PIR_FATTR_RET_ZEROEXT) != 0u) {
                            rv = emit_normalize_subword(c, rv, rty, false, loc);
                        }
                    }
                    rvs[k]   = rv;
                    rws[k]   = rv32_vreg_bytes(rty);
                    rregs[k] = (rv32_rclass(rty) == MREG_CLASS_FP) ? RV32_FP(10u + rf++) : RV32_GP(10u + rg++);
                }
                for (uint32_t k = 0u; k < nret && k < 4u; ++k) {
                    emit(c, minst_make_2(MI_COPY, rws[k], loc, mop_preg_def(rregs[k]), mop_vreg_use(rvs[k])));
                }
            }
            MInst ret = minst_make(MI_RV32_RET, 4u, loc);
            emit(c, ret);
            return;
        }

        case PIR_OP_TRAP: {
            MInst tr = minst_make(MI_RV32_UNIMP, 4u, loc);
            emit(c, tr);
            return;
        }

        case PIR_OP_DBG_DECLARE:
        case PIR_OP_DBG_VALUE:
            return;

        case PIR_OP_UNREACHABLE:
            return;

        case PIR_OP_ADD_OVF_S: case PIR_OP_ADD_OVF_U:
        case PIR_OP_SUB_OVF_S: case PIR_OP_SUB_OVF_U:
        case PIR_OP_MUL_OVF_S: case PIR_OP_MUL_OVF_U: {
            MVReg dv  = (inst->results[0] != PIR_INVALID_ID) ? c->val_vreg[inst->results[0]] : new_gp(c);
            MVReg dov = (inst->results[1] != PIR_INVALID_ID &&
                         (!c->val_uses || c->val_uses[inst->results[1]] > 0u))
                        ? c->val_vreg[inst->results[1]] : MVREG_NONE;
            rv32_emit_ovf_core(c, inst, dv, dov, false, 0u, 0u, loc);
            return;
        }

        /* Legalized away before RV32 ISel */
        case PIR_OP_ADD_CARRY: case PIR_OP_SUB_BORROW:
        case PIR_OP_CLZ: case PIR_OP_CTZ: case PIR_OP_POPCNT: case PIR_OP_BSWAP:
        case PIR_OP_SPLAT: case PIR_OP_EXTRACT: case PIR_OP_INSERT: case PIR_OP_SHUFFLE:
        case PIR_OP_ICVT_S: case PIR_OP_ICVT_U:
        case PIR_OP_ALLOCA: case PIR_OP_FIELD_PTR: case PIR_OP_ELEM_PTR:
        case PIR_OP_MEMCPY: case PIR_OP_MEMMOVE: case PIR_OP_MEMSET:
        case PIR_OP_VA_ARG: case PIR_OP_VA_ARG_BUF: case PIR_OP_VA_COPY: case PIR_OP_VA_END:
        case PIR_OP_INVOKE: case PIR_OP_INVOKE_INDIRECT: case PIR_OP_TRAP_IF: case PIR_OP_TAILCALL: case PIR_OP_TAILCALL_INDIRECT:
        case PIR_OP_NEG: case PIR_OP_NOT: case PIR_OP_ABS:
        case PIR_OP_MIN_S: case PIR_OP_MIN_U: case PIR_OP_MAX_S: case PIR_OP_MAX_U:
        case PIR_OP_ADD_SAT_S: case PIR_OP_ADD_SAT_U: case PIR_OP_SUB_SAT_S: case PIR_OP_SUB_SAT_U:
        case PIR_OP_ROTL: case PIR_OP_ROTR: case PIR_OP_BITREV:
        case PIR_OP_FMIN: case PIR_OP_FMAX:
        case PIR_OP_FLOOR: case PIR_OP_CEIL: case PIR_OP_FTRUNC: case PIR_OP_ROUND:
        case PIR_OP_RESUME:
            pir_diag_error(c->diag, inst->src_line, 0u,
                           "RV32 ISel: unexpected unlegalized opcode %d", (int)inst->op);
            return;
    }
}

/* =========================================================================
 * Pre-RA MIR Loop Strength Reduction (Pointer IVs & End-Pointer Compare)
 * ========================================================================= */

static const PirMirLsr32Ops RV32_LSR_OPS = {
    .op_j          = MI_RV32_J,
    .op_bcc        = MI_RV32_BCC,
    .op_bci        = MI_NOP,
    .op_br_z       = MI_NOP,
    .op_br_nz      = MI_NOP,
    .op_switch_tbl = MI_RV32_SWITCH_TBL,
    .op_li         = MI_RV32_LI,
    .op_add        = MI_RV32_ADD,
    .op_addi       = MI_RV32_ADDI,
    .op_slli       = MI_RV32_SLLI,
    .op_mul        = MI_RV32_MUL,
    .op_seqz       = MI_RV32_SEQZ,
    .op_cmpi_set   = MI_NOP,
    .zero_preg     = RV32_ZERO,
    .bcc_cond_op   = 0u,
    .bcc_lhs_op    = 1u,
    .bcc_rhs_op    = 2u,
};

static const PirMirLsr32Ops RV32EC_LSR_OPS = {
    .op_j          = MI_RV32_J,
    .op_bcc        = MI_RV32_BCC,
    .op_bci        = MI_NOP,
    .op_br_z       = MI_NOP,
    .op_br_nz      = MI_NOP,
    .op_switch_tbl = MI_RV32_SWITCH_TBL,
    .op_li         = MI_RV32_LI,
    .op_add        = MI_RV32_ADD,
    .op_addi       = MI_RV32_ADDI,
    .op_slli       = MI_RV32_SLLI,
    .op_mul        = MI_NOP,
    .op_seqz       = MI_RV32_SEQZ,
    .op_cmpi_set   = MI_NOP,
    .zero_preg     = RV32_ZERO,
    .bcc_cond_op   = 0u,
    .bcc_lhs_op    = 1u,
    .bcc_rhs_op    = 2u,
};

/* =========================================================================
 * Pre-RA GP/FP-Budgeted MIR LICM (Pure Materializations + Preheader CSE)
 * ========================================================================= */

typedef enum {
    RV32_PDEF_SYM = 0,
    RV32_PDEF_FRAME_ADDR,
    RV32_PDEF_LI,
    RV32_PDEF_FP_IMM,
    RV32_PDEF_FP_F64
} Rv32PureDefKind;

typedef struct {
    Rv32PureDefKind kind;
    MVReg           dst;
    MVReg           aux_dst;
    uint8_t         width;
    uint8_t         insn_len;
    uint8_t         cost;
    int64_t         imm_val;
    uint32_t        slot_id;
    const char     *sym_name;
    int64_t         sym_off;
    bool            sym_is_func;
    bool            sym_use_got;
} Rv32PureDef;

static bool rv32_licm_is_call(const MInst *ins) {
    return ins->is_call || ins->op == MI_RV32_CALL || ins->op == MI_RV32_CALL_IND;
}

static bool rv32_licm_doms(const uint32_t *idom, const uint32_t *rpo_num,
                           uint32_t a, uint32_t b) {
    if (a == b) return true;
    uint32_t ra = rpo_num[a];
    while (b != a && rpo_num[b] > ra) {
        uint32_t p = idom[b];
        if (p == b || p == UINT32_MAX) return false;
        b = p;
    }
    return b == a;
}

static MVReg rv32_licm_resolve_repl(const MVReg *repl, uint32_t nv, MVReg v) {
    while (v < nv && repl[v] != MVREG_NONE && repl[v] != v) {
        v = repl[v];
    }
    return v;
}

static bool rv32_licm_pure_def_eq(const Rv32PureDef *a, const Rv32PureDef *b) {
    if (a->kind != b->kind || a->width != b->width) return false;
    if (a->kind == RV32_PDEF_SYM) {
        if (a->sym_off != b->sym_off || a->sym_is_func != b->sym_is_func ||
            a->sym_use_got != b->sym_use_got) {
            return false;
        }
        if (a->sym_name && b->sym_name) return strcmp(a->sym_name, b->sym_name) == 0;
        return false;
    }
    if (a->kind == RV32_PDEF_FRAME_ADDR) {
        return a->slot_id == b->slot_id && a->imm_val == b->imm_val;
    }
    return a->imm_val == b->imm_val;
}

static bool rv32_licm_match_pure_def(const MFunc *mf, const MBlock *blk, uint32_t j,
                                     const uint32_t *def_cnt, const uint32_t *vreg_uses,
                                     bool allow_fp, Rv32PureDef *out) {
    uint32_t nv = mf->vregs.len;
    const MInst *ins = &blk->insts.data[j];
    if (ins->op == MI_NOP || ins->is_call || ins->is_volatile) return false;
    if (ins->op_count < 2u || ins->ops[0].kind != MOP_VREG ||
        !ins->ops[0].is_def || ins->ops[0].is_use) {
        return false;
    }
    MVReg d = ins->ops[0].u.vreg;
    if (d >= nv || def_cnt[d] != 1u || mf->vregs.data[d].fixed_preg != MREG_NONE) {
        return false;
    }

    if (ins->op == MI_RV32_SYM_ADDR && ins->ops[1].kind == MOP_SYM &&
        ins->ops[1].u.sym.name != NULL && !ins->ops[1].u.sym.is_tls &&
        mf->vregs.data[d].rclass == MREG_CLASS_GP) {
        memset(out, 0, sizeof(*out));
        out->kind        = RV32_PDEF_SYM;
        out->dst         = d;
        out->aux_dst     = MVREG_NONE;
        out->width       = ins->width;
        out->insn_len    = 1u;
        out->cost        = 2u;
        out->sym_name    = ins->ops[1].u.sym.name;
        out->sym_off     = ins->ops[1].u.sym.offset;
        out->sym_is_func = ins->ops[1].u.sym.is_func;
        out->sym_use_got = ins->ops[1].u.sym.use_got;
        return true;
    }

    if (ins->op == MI_FRAME_ADDR && !mf->has_alloca_dyn &&
        ins->op_count >= 3u && ins->ops[1].kind == MOP_SLOT &&
        ins->ops[2].kind == MOP_IMM && mf->vregs.data[d].rclass == MREG_CLASS_GP) {
        memset(out, 0, sizeof(*out));
        out->kind     = RV32_PDEF_FRAME_ADDR;
        out->dst      = d;
        out->aux_dst  = MVREG_NONE;
        out->width    = ins->width;
        out->insn_len = 1u;
        out->cost     = (ins->ops[2].u.imm < -2048 || ins->ops[2].u.imm > 2047) ? 2u : 1u;
        out->slot_id  = ins->ops[1].u.slot_id;
        out->imm_val  = ins->ops[2].u.imm;
        return true;
    }

    if (allow_fp && ins->op == MI_RV32_LOAD_IMM_F64 && ins->ops[1].kind == MOP_IMM &&
        ins->ops[1].u.imm != 0 && mf->vregs.data[d].rclass == MREG_CLASS_FP) {
        memset(out, 0, sizeof(*out));
        out->kind     = RV32_PDEF_FP_F64;
        out->dst      = d;
        out->aux_dst  = MVREG_NONE;
        out->width    = ins->width;
        out->insn_len = 1u;
        out->cost     = 3u;
        out->imm_val  = ins->ops[1].u.imm;
        return true;
    }

    if (ins->op == MI_RV32_LI && ins->ops[1].kind == MOP_IMM &&
        mf->vregs.data[d].rclass == MREG_CLASS_GP) {
        int64_t imm = (int64_t)(int32_t)(uint32_t)(uint64_t)ins->ops[1].u.imm;
        /* Match paired LI + FMV_W_X (non-zero f32 immediate) as a single FP def. */
        if (allow_fp && vreg_uses && vreg_uses[d] == 1u && j + 1u < blk->insts.len) {
            const MInst *nx = &blk->insts.data[j + 1u];
            if (nx->op == MI_RV32_FMV_W_X && !nx->is_call && !nx->is_volatile &&
                nx->op_count >= 2u &&
                nx->ops[0].kind == MOP_VREG && nx->ops[0].is_def && !nx->ops[0].is_use &&
                nx->ops[1].kind == MOP_VREG && nx->ops[1].is_use && nx->ops[1].u.vreg == d) {
                MVReg fd = nx->ops[0].u.vreg;
                if (fd < nv && def_cnt[fd] == 1u &&
                    mf->vregs.data[fd].rclass == MREG_CLASS_FP &&
                    mf->vregs.data[fd].fixed_preg == MREG_NONE) {
                    memset(out, 0, sizeof(*out));
                    out->kind     = RV32_PDEF_FP_IMM;
                    out->dst      = fd;
                    out->aux_dst  = d;
                    out->width    = nx->width;
                    out->insn_len = 2u;
                    out->cost     = (imm < -2048 || imm > 2047) ? 3u : 2u;
                    out->imm_val  = imm;
                    return true;
                }
            }
        }
        if (imm >= -2048 && imm <= 2047) return false;
        memset(out, 0, sizeof(*out));
        out->kind     = RV32_PDEF_LI;
        out->dst      = d;
        out->aux_dst  = MVREG_NONE;
        out->width    = ins->width;
        out->insn_len = 1u;
        out->cost     = (((uint64_t)imm & UINT64_C(0xFFF)) == 0u) ? 1u : 2u;
        out->imm_val  = imm;
        return true;
    }

    return false;
}

static uint32_t rv32_licm_preheader_insert_pos(const MBlock *blk) {
    uint32_t pos = blk->insts.len;
    while (pos > 0u) {
        const MInst *ins = &blk->insts.data[pos - 1u];
        if (ins->op == MI_NOP || ins->op == MI_PCOPY ||
            ins->op == MI_RV32_J || ins->op == MI_RV32_BCC ||
            ins->op == MI_RV32_RET || ins->op == MI_RV32_UNIMP ||
            ins->op == MI_RV32_SWITCH_TBL) {
            pos--;
            continue;
        }
        break;
    }
    return pos;
}

static void rv32_licm_insert_many_before(MBlock *blk, uint32_t idx,
                                         const MInst *insns, uint32_t count) {
    uint32_t old_len = blk->insts.len;
    for (uint32_t i = 0u; i < count; ++i) {
        mblock_push(blk, insns[i]);
    }
    for (uint32_t j = old_len; j > idx; --j) {
        blk->insts.data[j + count - 1u] = blk->insts.data[j - 1u];
    }
    for (uint32_t i = 0u; i < count; ++i) {
        blk->insts.data[idx + i] = insns[i];
    }
}

static void rv32_licm_pure_defs(MFunc *mf) {
    if (!mf->target ||
        (mf->target->arch != PIR_ARCH_RV32 && mf->target->arch != PIR_ARCH_RV32EC)) {
        return;
    }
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

    /* 2. Precompute per-block flags and per-vreg def/use counts. */
    uint8_t  *blk_has_call = (uint8_t *)calloc((size_t)nb, sizeof(uint8_t));
    uint8_t  *blk_has_sw   = (uint8_t *)calloc((size_t)nb, sizeof(uint8_t));
    uint8_t  *blk_is_exit  = (uint8_t *)calloc((size_t)nb, sizeof(uint8_t));
    uint32_t *def_cnt      = (uint32_t *)calloc((size_t)nv, sizeof(uint32_t));
    uint32_t *vreg_uses    = (uint32_t *)calloc((size_t)nv, sizeof(uint32_t));
    MVReg    *repl         = (MVReg *)malloc((size_t)nv * sizeof(MVReg));
    uint32_t *in_cur_loop  = (uint32_t *)calloc((size_t)nb, sizeof(uint32_t));
    uint32_t *loop_blks    = (uint32_t *)malloc((size_t)nb * sizeof(uint32_t));
    uint32_t *bfs_q        = (uint32_t *)malloc((size_t)nb * sizeof(uint32_t));
    uint32_t *cf_vis       = (uint32_t *)calloc((size_t)nb, sizeof(uint32_t));
    uint32_t *vreg_kstamp  = (uint32_t *)calloc((size_t)nv, sizeof(uint32_t));
    uint32_t *vreg_kid     = (uint32_t *)calloc((size_t)nv, sizeof(uint32_t));
    if (!blk_has_call || !blk_has_sw || !blk_is_exit || !def_cnt || !vreg_uses ||
        !repl || !in_cur_loop || !loop_blks || !bfs_q || !cf_vis ||
        !vreg_kstamp || !vreg_kid) abort();
    for (uint32_t v = 0u; v < nv; ++v) repl[v] = MVREG_NONE;

    for (uint32_t b = 0u; b < nb; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const MInst *ins = &blk->insts.data[j];
            if (ins->op == MI_NOP) continue;
            if (rv32_licm_is_call(ins))        blk_has_call[b] = 1u;
            if (ins->op == MI_RV32_SWITCH_TBL) blk_has_sw[b]   = 1u;
            if (ins->op == MI_RV32_RET || ins->op == MI_RV32_UNIMP) blk_is_exit[b] = 1u;
            if (ins->op == MI_PCOPY && ins->aux_id < mf->pcopies.len) {
                const MPCopyBundle *pc = &mf->pcopies.data[ins->aux_id];
                for (uint32_t k = 0u; k < pc->count; ++k) {
                    if (pc->entries[k].dst < nv) def_cnt[pc->entries[k].dst]++;
                    if (!pc->entries[k].src_is_imm && pc->entries[k].src < nv) {
                        vreg_uses[pc->entries[k].src]++;
                    }
                }
                continue;
            }
            for (uint8_t k = 0u; k < ins->op_count; ++k) {
                if (ins->ops[k].kind != MOP_VREG || ins->ops[k].u.vreg >= nv) continue;
                if (ins->ops[k].is_def) def_cnt[ins->ops[k].u.vreg]++;
                if (ins->ops[k].is_use) vreg_uses[ins->ops[k].u.vreg]++;
            }
        }
    }

    uint32_t alloc_gpr = mf->target->caps.alloc_gpr;
    uint32_t alloc_fpr = mf->target->caps.has_hw_fp ? (uint32_t)mf->target->caps.alloc_fpr : 0u;
    bool tight_gpr     = (alloc_gpr <= 12u || mf->target->arch == PIR_ARCH_RV32EC);

    enum { RV32_LICM_KEY_CAP = 64u, RV32_LICM_OCC_CAP = 128u };
    typedef struct {
        Rv32PureDef rep;
        uint32_t    first_occ;
        uint32_t    hot_uses;
        bool        in_hdr;
        bool        stays_in_loop;
        bool        selected;
    } Rv32LicmKey;
    typedef struct {
        uint32_t blk;
        uint32_t idx;
        uint8_t  insn_len;
        MVReg    dst;
        MVReg    aux_dst;
        uint32_t key_idx;
    } Rv32LicmOcc;

    Rv32LicmKey keys[RV32_LICM_KEY_CAP];
    Rv32LicmOcc occs[RV32_LICM_OCC_CAP];
    uint32_t stamp   = 0u;
    uint32_t kstamp  = 0u;
    uint32_t cfstamp = 0u;
    bool any_repl    = false;
    bool any_mod     = false;

    /* 3. Process natural loops innermost-first (reverse RPO order of headers H > 0). */
    for (uint32_t ri = rpo_len; ri-- > 1u; ) {
        uint32_t H = rpo[ri];
        if (H == 0u || H >= nb) continue;
        const MBlock *hblk = &mf->blocks.data[H];

        bool has_backedge = false;
        for (uint32_t pi = 0u; pi < hblk->preds.len; ++pi) {
            uint32_t p = hblk->preds.data[pi];
            if (p < nb && rpo_num[p] != UINT32_MAX && rv32_licm_doms(idom, rpo_num, H, p)) {
                has_backedge = true;
                break;
            }
        }
        if (!has_backedge) continue;

        stamp++;
        uint32_t loop_len = 0u;
        in_cur_loop[H] = stamp;
        loop_blks[loop_len++] = H;

        uint32_t qh = 0u, qt = 0u;
        for (uint32_t pi = 0u; pi < hblk->preds.len; ++pi) {
            uint32_t p = hblk->preds.data[pi];
            if (p < nb && rpo_num[p] != UINT32_MAX && rv32_licm_doms(idom, rpo_num, H, p)) {
                if (in_cur_loop[p] != stamp) {
                    in_cur_loop[p] = stamp;
                    loop_blks[loop_len++] = p;
                    bfs_q[qt++] = p;
                }
            }
        }
        while (qh < qt) {
            uint32_t cur = bfs_q[qh++];
            const MBlock *cb = &mf->blocks.data[cur];
            for (uint32_t pi = 0u; pi < cb->preds.len; ++pi) {
                uint32_t q = cb->preds.data[pi];
                if (q < nb && rpo_num[q] != UINT32_MAX && in_cur_loop[q] != stamp) {
                    in_cur_loop[q] = stamp;
                    loop_blks[loop_len++] = q;
                    bfs_q[qt++] = q;
                }
            }
        }

        if (loop_len > 1024u || in_cur_loop[0] == stamp) continue;

        /* Verify single-entry header H and unique strictly dominating external preheader. */
        uint32_t prehdr = MBLOCK_NONE;
        bool loop_ok = true;
        for (uint32_t pi = 0u; pi < hblk->preds.len; ++pi) {
            uint32_t p = hblk->preds.data[pi];
            if (p >= nb || rpo_num[p] == UINT32_MAX) continue;
            if (in_cur_loop[p] == stamp) {
                if (!rv32_licm_doms(idom, rpo_num, H, p)) {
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
        if (!loop_ok || prehdr == MBLOCK_NONE || blk_has_sw[prehdr] ||
            !rv32_licm_doms(idom, rpo_num, prehdr, H)) {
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

        /* Classify call structure in loop. */
        bool has_any_call = false;
        bool has_hot_call = false;
        for (uint32_t li = 0u; li < loop_len; ++li) {
            uint32_t u = loop_blks[li];
            if (!blk_has_call[u]) continue;
            has_any_call = true;
            if (u == H || loop_len <= 2u) {
                has_hot_call = true;
                break;
            }
            for (uint32_t pi = 0u; pi < hblk->preds.len; ++pi) {
                uint32_t p = hblk->preds.data[pi];
                if (p < nb && in_cur_loop[p] == stamp && rv32_licm_doms(idom, rpo_num, u, p)) {
                    has_hot_call = true;
                    break;
                }
            }
            if (has_hot_call) break;
        }
        if (has_any_call && !has_hot_call) {
            cfstamp++;
            uint32_t cqh = 0u, cqt = 0u;
            bool found_cf_be = false;
            cf_vis[H] = cfstamp;
            bfs_q[cqt++] = H;
            while (cqh < cqt && !found_cf_be) {
                uint32_t cur = bfs_q[cqh++];
                const MBlock *cb = &mf->blocks.data[cur];
                for (uint32_t si = 0u; si < cb->succs.len; ++si) {
                    uint32_t s = cb->succs.data[si];
                    if (s == H) { found_cf_be = true; break; }
                    if (s < nb && in_cur_loop[s] == stamp && !blk_has_call[s] &&
                        cf_vis[s] != cfstamp) {
                        cf_vis[s] = cfstamp;
                        bfs_q[cqt++] = s;
                    }
                }
            }
            if (!found_cf_be) has_hot_call = true;
        }

        /* On RV32EC (16-reg profile, 7 allocatable GP regs), hoist in call-free loops only. */
        if (tight_gpr && has_any_call) continue;
        bool allow_fp = (alloc_fpr >= 16u) && !has_hot_call;

        /* Collect loop-invariant pure materialization candidates. */
        uint32_t nkeys = 0u;
        uint32_t noccs = 0u;
        kstamp++;
        for (uint32_t li = 0u; li < loop_len && noccs < RV32_LICM_OCC_CAP; ++li) {
            uint32_t u = loop_blks[li];
            if (!has_hot_call && blk_has_call[u]) continue;
            const MBlock *ub = &mf->blocks.data[u];

            bool dom_be = (u == H);
            if (!dom_be) {
                for (uint32_t pi = 0u; pi < hblk->preds.len; ++pi) {
                    uint32_t p = hblk->preds.data[pi];
                    if (p < nb && in_cur_loop[p] == stamp &&
                        rv32_licm_doms(idom, rpo_num, u, p)) {
                        dom_be = true;
                        break;
                    }
                }
            }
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

            for (uint32_t j = 0u; j < ub->insts.len && noccs < RV32_LICM_OCC_CAP; ++j) {
                Rv32PureDef pd;
                if (!rv32_licm_match_pure_def(mf, ub, j, def_cnt, vreg_uses, allow_fp, &pd)) {
                    continue;
                }
                uint32_t ki = RV32_LICM_KEY_CAP;
                for (uint32_t t = 0u; t < nkeys; ++t) {
                    if (rv32_licm_pure_def_eq(&keys[t].rep, &pd)) {
                        ki = t;
                        break;
                    }
                }
                if (ki == RV32_LICM_KEY_CAP) {
                    if (nkeys >= RV32_LICM_KEY_CAP) {
                        j += (uint32_t)pd.insn_len - 1u;
                        continue;
                    }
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
                occs[noccs].blk      = u;
                occs[noccs].idx      = j;
                occs[noccs].insn_len = pd.insn_len;
                occs[noccs].dst      = pd.dst;
                occs[noccs].aux_dst  = pd.aux_dst;
                occs[noccs].key_idx  = ki;
                vreg_kstamp[pd.dst]  = kstamp;
                vreg_kid[pd.dst]     = ki;
                noccs++;
                j += (uint32_t)pd.insn_len - 1u;
            }
        }
        if (nkeys == 0u) continue;

        /* Count hot loop uses for matched keys. */
        for (uint32_t li = 0u; li < loop_len; ++li) {
            uint32_t u = loop_blks[li];
            if (!has_hot_call && blk_has_call[u]) continue;
            const MBlock *ub = &mf->blocks.data[u];
            for (uint32_t j = 0u; j < ub->insts.len; ++j) {
                const MInst *ins = &ub->insts.data[j];
                if (ins->op == MI_NOP) continue;
                if (ins->op == MI_PCOPY && ins->aux_id < mf->pcopies.len) {
                    const MPCopyBundle *pc = &mf->pcopies.data[ins->aux_id];
                    for (uint32_t k = 0u; k < pc->count; ++k) {
                        if (!pc->entries[k].src_is_imm && pc->entries[k].src < nv) {
                            MVReg rv = rv32_licm_resolve_repl(repl, nv, pc->entries[k].src);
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
                        MVReg rv = rv32_licm_resolve_repl(repl, nv, ins->ops[k].u.vreg);
                        if (rv < nv && vreg_kstamp[rv] == kstamp) {
                            keys[vreg_kid[rv]].hot_uses++;
                        }
                    }
                }
            }
        }

        /* Estimate loop-live GP and FP register pressure accurately. */
        uint32_t live_gp = 0u;
        uint32_t live_fp = 0u;
        {
            MVReg seen_gp[24];
            MVReg seen_fp[28];
            uint32_t n_gp = 0u, n_fp = 0u;
            const uint32_t max_gp = 24u, max_fp = 28u;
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
                uint32_t u = loop_blks[li];
                if (!has_hot_call && blk_has_call[u]) continue;
                const MBlock *ub = &mf->blocks.data[u];
                for (uint32_t j = 0u; j < ub->insts.len; ++j) {
                    const MInst *ins = &ub->insts.data[j];
                    if (ins->op == MI_NOP || ins->op == MI_PCOPY) continue;
                    for (uint8_t k = 0u; k < ins->op_count; ++k) {
                        if (ins->ops[k].kind != MOP_VREG || !ins->ops[k].is_use) continue;
                        MVReg rv = rv32_licm_resolve_repl(repl, nv, ins->ops[k].u.vreg);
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

        uint32_t gp_budget = 0u, max_gp_hoist = 0u;
        if (tight_gpr) {
            gp_budget    = (alloc_gpr > 2u) ? (alloc_gpr - 2u) : 1u;
            if (gp_budget > 8u) gp_budget = 8u;
            max_gp_hoist = 2u;
        } else if (has_hot_call) {
            gp_budget    = 9u;
            max_gp_hoist = 3u;
        } else if (has_any_call) {
            gp_budget    = 10u;
            max_gp_hoist = 3u;
        } else {
            gp_budget    = 18u;
            max_gp_hoist = 6u;
        }
        uint32_t avail_gp = (live_gp < gp_budget) ? (gp_budget - live_gp) : 0u;
        uint32_t gp_cap   = (avail_gp < max_gp_hoist) ? avail_gp : max_gp_hoist;

        uint32_t fp_budget    = !allow_fp ? 0u : (has_any_call ? 8u : 16u);
        uint32_t max_fp_hoist = !allow_fp ? 0u : (has_any_call ? 2u : 6u);
        uint32_t avail_fp     = (live_fp < fp_budget) ? (fp_budget - live_fp) : 0u;
        uint32_t fp_cap       = (avail_fp < max_fp_hoist) ? avail_fp : max_fp_hoist;

        uint32_t ins_pos   = rv32_licm_preheader_insert_pos(&mf->blocks.data[prehdr]);
        uint32_t picked_gp = 0u;
        uint32_t picked_fp = 0u;
        uint32_t total_cap = gp_cap + fp_cap;

        for (uint32_t pick = 0u; pick < total_cap; ++pick) {
            uint32_t best_k  = RV32_LICM_KEY_CAP;
            uint64_t best_sc = 0u;
            for (uint32_t ki = 0u; ki < nkeys; ++ki) {
                if (keys[ki].selected || keys[ki].hot_uses == 0u) continue;
                bool is_fp_key = (keys[ki].rep.kind == RV32_PDEF_FP_IMM ||
                                  keys[ki].rep.kind == RV32_PDEF_FP_F64);
                if (is_fp_key) {
                    if (picked_fp >= fp_cap) continue;
                    if (!keys[ki].in_hdr &&
                        (has_any_call || !keys[ki].stays_in_loop ||
                         live_fp + picked_fp + 2u > fp_budget)) {
                        continue;
                    }
                } else {
                    if (picked_gp >= gp_cap) continue;
                    if ((has_hot_call || tight_gpr) && !keys[ki].in_hdr) continue;
                    if (tight_gpr && keys[ki].rep.cost < 2u && keys[ki].hot_uses < 2u) continue;
                    if (!keys[ki].in_hdr) {
                        if (has_any_call || !keys[ki].stays_in_loop ||
                            live_gp + picked_gp + 2u > gp_budget) {
                            continue;
                        }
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
            if (keys[best_k].rep.kind == RV32_PDEF_FP_IMM ||
                keys[best_k].rep.kind == RV32_PDEF_FP_F64) {
                picked_fp++;
            } else {
                picked_gp++;
            }

            /* Preheader CSE: reuse an identical def already live at ins_pos after any call. */
            MVReg hoist_v = MVREG_NONE;
            {
                const MBlock *pb = &mf->blocks.data[prehdr];
                for (uint32_t pj = 0u; pj < ins_pos && pj < pb->insts.len; ++pj) {
                    if (rv32_licm_is_call(&pb->insts.data[pj])) {
                        hoist_v = MVREG_NONE;
                        continue;
                    }
                    Rv32PureDef ppd;
                    if (rv32_licm_match_pure_def(mf, pb, pj, def_cnt, vreg_uses, allow_fp, &ppd)) {
                        if (rv32_licm_pure_def_eq(&ppd, &keys[best_k].rep)) {
                            hoist_v = ppd.dst;
                        }
                        pj += (uint32_t)ppd.insn_len - 1u;
                    }
                }
            }

            if (hoist_v == MVREG_NONE) {
                const Rv32LicmOcc *o0 = &occs[keys[best_k].first_occ];
                MInst copy_ins[2];
                for (uint8_t di = 0u; di < o0->insn_len; ++di) {
                    copy_ins[di] = mf->blocks.data[o0->blk].insts.data[o0->idx + (uint32_t)di];
                }
                rv32_licm_insert_many_before(&mf->blocks.data[prehdr], ins_pos,
                                             copy_ins, (uint32_t)o0->insn_len);
                ins_pos += (uint32_t)o0->insn_len;
                hoist_v  = o0->dst;
            }

            for (uint32_t oi = 0u; oi < noccs; ++oi) {
                if (occs[oi].key_idx != best_k) continue;
                MBlock *ob = &mf->blocks.data[occs[oi].blk];
                for (uint8_t di = 0u; di < occs[oi].insn_len; ++di) {
                    ob->insts.data[occs[oi].idx + (uint32_t)di].op       = MI_NOP;
                    ob->insts.data[occs[oi].idx + (uint32_t)di].op_count = 0u;
                }
                if (occs[oi].dst != hoist_v) {
                    repl[occs[oi].dst]    = hoist_v;
                    def_cnt[occs[oi].dst] = 0u;
                    if (occs[oi].aux_dst != MVREG_NONE && occs[oi].aux_dst < nv) {
                        def_cnt[occs[oi].aux_dst] = 0u;
                    }
                    any_repl = true;
                }
                any_mod = true;
            }
        }
    }

    if (any_repl) {
        for (uint32_t b = 0u; b < nb; ++b) {
            MBlock *blk = &mf->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                MInst *ins = &blk->insts.data[j];
                if (ins->op == MI_NOP) continue;
                if (ins->op == MI_PCOPY && ins->aux_id < mf->pcopies.len) {
                    MPCopyBundle *pc = &mf->pcopies.data[ins->aux_id];
                    for (uint32_t k = 0u; k < pc->count; ++k) {
                        if (!pc->entries[k].src_is_imm && pc->entries[k].src < nv) {
                            pc->entries[k].src = rv32_licm_resolve_repl(repl, nv, pc->entries[k].src);
                        }
                    }
                    continue;
                }
                for (uint8_t k = 0u; k < ins->op_count; ++k) {
                    if (ins->ops[k].kind == MOP_VREG && ins->ops[k].is_use &&
                        ins->ops[k].u.vreg < nv) {
                        ins->ops[k].u.vreg = rv32_licm_resolve_repl(repl, nv, ins->ops[k].u.vreg);
                    }
                }
            }
        }
        for (uint32_t i = 0u; i < mf->dbg_vars.len; ++i) {
            if (mf->dbg_vars.data[i].kind == MVAR_LOC_VREG && mf->dbg_vars.data[i].vreg < nv) {
                mf->dbg_vars.data[i].vreg = rv32_licm_resolve_repl(repl, nv, mf->dbg_vars.data[i].vreg);
            }
        }
    }
    if (any_mod) {
        for (uint32_t b = 0u; b < nb; ++b) {
            MBlock *blk = &mf->blocks.data[b];
            uint32_t w = 0u;
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                if (blk->insts.data[j].op != MI_NOP) {
                    if (w != j) blk->insts.data[w] = blk->insts.data[j];
                    w++;
                }
            }
            blk->insts.len = w;
        }
    }

    free(rpo);
    free(rpo_num);
    free(idom);
    free(blk_has_call);
    free(blk_has_sw);
    free(blk_is_exit);
    free(def_cnt);
    free(vreg_uses);
    free(repl);
    free(in_cur_loop);
    free(loop_blks);
    free(bfs_q);
    free(cf_vis);
    free(vreg_kstamp);
    free(vreg_kid);
}

/* =========================================================================
 * Public Entry Point
 * ========================================================================= */

bool pir_rv32_isel_func(const PirModule *mod, const PirFunction *fn, uint32_t fn_index,
                        const PirTargetSpec *target, MFunc *out_mf, PirDiag *diag) {
    mfunc_init(out_mf, fn, fn_index, target);

    Rv32ISelCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.mod            = mod;
    ctx.fn             = fn;
    ctx.target         = target;
    ctx.mf             = out_mf;
    ctx.diag           = diag;
    ctx.f64_xfer_slot  = UINT32_MAX;

    uint32_t nb = fn->blocks.len;
    PirIselFuncMaps maps;
    pir_isel_init_func_maps(out_mf, fn, rv32_vreg_spec, true, PIR_ISEL_ALLOCA_BY_INST, 4u, &maps);
    ctx.val_vreg    = maps.val_vreg;
    ctx.alloca_slot = maps.alloca_slot;
    ctx.pir_to_mblk = maps.blk_map;
    rv32_analyze_fusion(&ctx);

    /* Emit prologue parameter copies in entry block. */
    bool is_rv32e = (target->arch == PIR_ARCH_RV32EC);
    uint32_t max_gp_args = is_rv32e ? 6u : 8u;
    if (nb > 0u) {
        ctx.cur_mblk = ctx.pir_to_mblk[0];

        uint32_t gp_idx = 0u;
        uint32_t fp_idx = 0u;
        uint64_t in_stk_off = 0u;

        for (uint32_t i = 0u; i < fn->param_count; ++i) {
            const PirParamDecl *pd = &fn->params[i];
            PirType pt = pd->type;
            MVReg dst = (pd->val_id != PIR_INVALID_ID) ? ctx.val_vreg[pd->val_id] : MVREG_NONE;

            if (pt.kind == PIR_TYPE_SCALAR && pt.u.scalar == PIR_SCALAR_F32) {
                if (fp_idx < 8u) {
                    MPReg src_p = RV32_FP(10u + fp_idx++);
                    if (dst != MVREG_NONE) {
                        out_mf->vregs.data[dst].hint_preg = src_p;
                        emit(&ctx, minst_make_2(MI_COPY, 4u, 0u, mop_vreg_def(dst), mop_preg_use(src_p)));
                    }
                } else if (gp_idx < 8u) {
                    MPReg src_p = RV32_GP(10u + gp_idx++);
                    if (dst != MVREG_NONE) {
                        emit(&ctx, minst_make_2(MI_RV32_FMV_W_X, 4u, 0u,
                            mop_vreg_def(dst), mop_preg_use(src_p)));
                    }
                } else {
                    if (dst != MVREG_NONE) {
                        emit(&ctx, minst_make_2(MI_LOAD_INARG, 4u, 0u,
                            mop_vreg_def(dst), mop_imm((int64_t)in_stk_off)));
                    }
                    in_stk_off += 4u;
                }
            } else if (pt.kind == PIR_TYPE_SCALAR && pt.u.scalar == PIR_SCALAR_F64) {
                if (fp_idx < 8u) {
                    MPReg src_p = RV32_FP(10u + fp_idx++);
                    if (dst != MVREG_NONE) {
                        out_mf->vregs.data[dst].hint_preg = src_p;
                        emit(&ctx, minst_make_2(MI_COPY, 8u, 0u, mop_vreg_def(dst), mop_preg_use(src_p)));
                    }
                } else if (gp_idx + 2u <= 8u) {
                    MPReg plo = RV32_GP(10u + gp_idx);
                    MPReg phi = RV32_GP(10u + gp_idx + 1u);
                    gp_idx += 2u;
                    if (dst != MVREG_NONE) {
                        uint32_t sl = get_f64_xfer_slot(&ctx);
                        MVReg addr = new_gp(&ctx);
                        emit(&ctx, minst_make_3(MI_FRAME_ADDR, 4u, 0u,
                            mop_vreg_def(addr), mop_slot(sl), mop_imm(0)));
                        emit(&ctx, minst_make_3(MI_RV32_ST, 4u, 0u,
                            mop_preg_use(plo), mop_vreg_use(addr), mop_imm(0)));
                        emit(&ctx, minst_make_3(MI_RV32_ST, 4u, 0u,
                            mop_preg_use(phi), mop_vreg_use(addr), mop_imm(4)));
                        emit(&ctx, minst_make_2(MI_LOAD_SLOT, 8u, 0u, mop_vreg_def(dst), mop_slot(sl)));
                    }
                } else if (gp_idx == 7u) {
                    /* Split across a7 (lo) and caller sp+0 (hi). */
                    gp_idx = 8u;
                    if (dst != MVREG_NONE) {
                        uint32_t sl = get_f64_xfer_slot(&ctx);
                        MVReg hi_v = new_gp(&ctx);
                        emit(&ctx, minst_make_2(MI_LOAD_INARG, 4u, 0u,
                            mop_vreg_def(hi_v), mop_imm((int64_t)in_stk_off)));
                        MVReg addr = new_gp(&ctx);
                        emit(&ctx, minst_make_3(MI_FRAME_ADDR, 4u, 0u,
                            mop_vreg_def(addr), mop_slot(sl), mop_imm(0)));
                        emit(&ctx, minst_make_3(MI_RV32_ST, 4u, 0u,
                            mop_preg_use(RV32_A7), mop_vreg_use(addr), mop_imm(0)));
                        emit(&ctx, minst_make_3(MI_RV32_ST, 4u, 0u,
                            mop_vreg_use(hi_v), mop_vreg_use(addr), mop_imm(4)));
                        emit(&ctx, minst_make_2(MI_LOAD_SLOT, 8u, 0u, mop_vreg_def(dst), mop_slot(sl)));
                    }
                    in_stk_off += 4u;
                } else {
                    in_stk_off = pir_frame_align_up_u64(in_stk_off, 8u);
                    if (dst != MVREG_NONE) {
                        emit(&ctx, minst_make_2(MI_LOAD_INARG, 8u, 0u,
                            mop_vreg_def(dst), mop_imm((int64_t)in_stk_off)));
                    }
                    in_stk_off += 8u;
                }
            } else {
                if (gp_idx < max_gp_args && !pd->abi_force_stack) {
                    MPReg src_p = RV32_GP(10u + gp_idx++);
                    if (dst != MVREG_NONE) {
                        out_mf->vregs.data[dst].hint_preg = src_p;
                        emit(&ctx, minst_make_2(MI_COPY, 4u, 0u, mop_vreg_def(dst), mop_preg_use(src_p)));
                    }
                } else {
                    uint64_t al = (!is_rv32e && pd->abi_stack_align > 4u) ? (uint64_t)pd->abi_stack_align : 4u;
                    in_stk_off = pir_frame_align_up_u64(in_stk_off, al);
                    if (dst != MVREG_NONE) {
                        emit(&ctx, minst_make_2(MI_LOAD_INARG, 4u, 0u,
                            mop_vreg_def(dst), mop_imm((int64_t)in_stk_off)));
                    }
                    in_stk_off += 4u;
                }
            }
        }

        out_mf->va_fixed_gp          = gp_idx;
        out_mf->va_fixed_fp          = fp_idx;
        out_mf->va_fixed_stack_bytes = in_stk_off;
    }

    /* Translate every PIR block in RPO order. */
    for (uint32_t i = 0u; i < maps.blk_order_len; ++i) {
        uint32_t pb = maps.blk_order[i];
        const PirBlock *blk = &fn->blocks.data[pb];
        ctx.cur_pblk = pb;
        ctx.cur_mblk = ctx.pir_to_mblk[pb];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            const PirInst *pi = &fn->insts.data[iid];
            uint32_t m0 = out_mf->blocks.data[ctx.cur_mblk].insts.len;
            isel_inst(&ctx, iid, pi);
            if ((pi->flags & PIR_FLAG_VOLATILE) != 0u ||
                pi->op == PIR_OP_ATOMIC_LOAD || pi->op == PIR_OP_ATOMIC_STORE) {
                MBlock *mb = &out_mf->blocks.data[ctx.cur_mblk];
                for (uint32_t k = m0; k < mb->insts.len; ++k) mb->insts.data[k].is_volatile = true;
            }
            if (diag->error_count > 0u) break;
        }
        if (diag->error_count > 0u) break;
    }

    /* Pre-RA MIR Loop Strength Reduction (pointer IVs & end-pointer comparison). */
    if (diag->error_count == 0u) {
        uint32_t init_vregs = out_mf->vregs.len;
        uint8_t *vreg_u16 = (uint8_t *)calloc((size_t)init_vregs + 1u, sizeof(uint8_t));
        if (!vreg_u16) abort();
        for (uint32_t v = 0u; v < fn->values.len; ++v) {
            if (ctx.val_u16_bounded[v] && ctx.val_vreg[v] < init_vregs) {
                vreg_u16[ctx.val_vreg[v]] = 1u;
            }
        }
        pir_mir_opt_lsr32(out_mf, is_rv32e ? &RV32EC_LSR_OPS : &RV32_LSR_OPS, vreg_u16, init_vregs);
        rv32_licm_pure_defs(out_mf);
        rv32_place_cold_blocks(out_mf, ctx.clamp_cont_of, ctx.clamp_is_cont,
                               ctx.clamp_is_cold, ctx.clamp_map_cap, ctx.clamp_count);
        free(vreg_u16);
    }

    free(ctx.clamp_cont_of);
    free(ctx.clamp_is_cont);
    free(ctx.clamp_is_cold);

    free(ctx.val_def_inst);
    free(ctx.val_def_blk);
    free(ctx.val_uses);
    free(ctx.inst_fused);
    free(ctx.is_fusion_root);
    free(ctx.load_signed_ext);
    free(ctx.val_demanded);
    free(ctx.ext_elided);
    free(ctx.val_u16_bounded);
    free(ctx.div_for_rem);
    free(ctx.fma_kind);
    free(ctx.fma_mul_iid);
    free(ctx.fma_mul_side);
    free(ctx.ptr_disp_base);
    free(ctx.ptr_disp_off);
    free(ctx.cmp_inverted);
    pir_isel_free_func_maps(&maps);
    return diag->error_count == 0u;
}

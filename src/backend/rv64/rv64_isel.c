/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * RISC-V 64-bit (RV64IMAFD / LP64D) Instruction Selection (LIR -> MIR).
 *
 * Reuses RV32 physical registers (x0..x31, f0..f31) and MI_RV32_* opcodes with
 * 64-bit XLEN=8 width semantics (width=4 emits *w 32-bit sign-extending ops,
 * width=8 emits full 64-bit ops, aux_width selects w vs l on fcvt).
 */

#include "analysis/cfg.h"
#include "backend/asm_common.h"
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
    uint32_t  cur_pblk;

    /* O(N) fusion & value-use metadata */
    PirInstId *val_def_inst;
    uint32_t  *val_def_blk;
    uint32_t  *val_uses;
    uint8_t   *inst_fused;
    uint8_t   *is_fusion_root;
    uint8_t   *load_signed_ext; /* i8/i16 load fused with sext -> lb/lh */
    uint8_t   *load_zext32;     /* i32 load fused with zext.i64 -> lwu */
    uint64_t  *val_demanded;    /* backward demanded-bits mask per value */
    uint8_t   *ext_elided;      /* subword SEXT/ZEXT elided by demanded-bits */
    uint8_t   *val_ext_mask;    /* forward dataflow known-extension bitmask per value */
    uint32_t  *div_for_rem;     /* same-block DIV matching REM -> r = a - q*b */
    uint8_t   *fma_kind;        /* 1=fmadd, 2=fmsub, 3=fnmsub (RV64 only) */
    PirInstId *fma_mul_iid;     /* fused FMUL instruction id */
    uint8_t   *fma_mul_side;    /* operand index (0 or 1) of FMUL in FADD/FSUB */
    PirValueId *ptr_disp_base;  /* base ptr value for ptr_add(base, add(idx, imm)) folding */
    int16_t   *ptr_disp_off;    /* displacement for ptr_add(base, add(idx, imm)) folding */
    uint8_t   *la_alsl_sh;      /* LoongArch64: fused alsl.w/alsl.d shift amount (1..4) */
    uint8_t   *la_alsl_side;    /* LoongArch64: operand index (0 or 1) holding fused shl */
    uint8_t   *cmp_inverted;    /* CMP_{GE,LE,GT} emitted without xori 1; all users invert cond */
    bool       ext_analysis_done; /* Pass 2a-2 val_ext_mask / ext_elided finalized */

    /* Out-of-line cold clamp block placement metadata (RV64) */
    uint32_t  *clamp_cont_of;   /* orig_mblk -> cont_mblk (or UINT32_MAX) */
    uint8_t   *clamp_is_cont;   /* 1 if mblk is a clamp continuation block */
    uint8_t   *clamp_is_cold;   /* 1 if mblk is an out-of-line cold clamp block */
    uint32_t   clamp_map_cap;
    uint32_t   clamp_count;
} Rv64ISelCtx;

enum {
    RV64_EXT_SEXT32 = 1u << 0,
    RV64_EXT_ZEXT32 = 1u << 1,
    RV64_EXT_SEXT16 = 1u << 2,
    RV64_EXT_ZEXT16 = 1u << 3,
    RV64_EXT_SEXT8  = 1u << 4,
    RV64_EXT_ZEXT8  = 1u << 5,
    RV64_EXT_BOOL   = 1u << 6,
    RV64_EXT_ALL    = 0x7Fu
};

static uint8_t rv64_val_width(PirType ty) {
    if (ty.kind == PIR_TYPE_SCALAR) {
        switch (ty.u.scalar) {
            case PIR_SCALAR_I8:  return 1u;
            case PIR_SCALAR_I16: return 2u;
            case PIR_SCALAR_I32: case PIR_SCALAR_F32: return 4u;
            case PIR_SCALAR_I64: case PIR_SCALAR_F64: case PIR_SCALAR_PTR:
            case PIR_SCALAR_VOID: case PIR_SCALAR_I128: case PIR_SCALAR_IPTR: case PIR_SCALAR_F16: case PIR_SCALAR_VALIST:
                return 8u;
        }
    }
    return 8u;
}

static void emit(Rv64ISelCtx *c, MInst ins) {
    mblock_push(&c->mf->blocks.data[c->cur_mblk], ins);
}

static MVReg new_gp(Rv64ISelCtx *c) {
    return mfunc_new_vreg(c->mf, MREG_CLASS_GP, 8u);
}

static MVReg new_fp(Rv64ISelCtx *c, uint8_t bytes) {
    return mfunc_new_vreg(c->mf, MREG_CLASS_FP, bytes);
}

static void emit_li(Rv64ISelCtx *c, MVReg dst, uint64_t val, uint32_t loc) {
    emit(c, minst_make_2(MI_RV32_LI, 8u, loc, mop_vreg_def(dst), mop_imm((int64_t)val)));
}

static void emit_copy(Rv64ISelCtx *c, MVReg dst, MVReg src, uint8_t w, uint32_t loc) {
    emit(c, minst_make_2(MI_COPY, w, loc, mop_vreg_def(dst), mop_vreg_use(src)));
}

static void emit_ext(Rv64ISelCtx *c, MVReg dst, MVReg src, uint8_t from_w, bool is_signed, uint32_t loc) {
    if (from_w >= 8u) {
        emit_copy(c, dst, src, 8u, loc);
        return;
    }
    if (from_w == 4u && is_signed) {
        MInst sw = minst_make(MI_RV32_ADDI, 4u, loc); /* addiw dst, src, 0 */
        sw.op_count = 3u;
        sw.ops[0] = mop_vreg_def(dst); sw.ops[1] = mop_vreg_use(src); sw.ops[2] = mop_imm(0);
        emit(c, sw);
        return;
    }
    if (from_w == 1u && !is_signed) {
        emit(c, minst_make_3(MI_RV32_ANDI, 8u, loc, mop_vreg_def(dst), mop_vreg_use(src), mop_imm(0xFF)));
        return;
    }
    uint32_t sh = 64u - (uint32_t)from_w * 8u;
    MVReg t = new_gp(c);
    emit(c, minst_make_3(MI_RV32_SLLI, 8u, loc, mop_vreg_def(t), mop_vreg_use(src), mop_imm((int64_t)sh)));
    emit(c, minst_make_3(is_signed ? MI_RV32_SRAI : MI_RV32_SRLI, 8u, loc,
        mop_vreg_def(dst), mop_vreg_use(t), mop_imm((int64_t)sh)));
}

static void lookup_symbol_meta(const PirModule *mod, const char *name,
                               bool *out_is_func, bool *out_is_tls) {
    PirSymMeta sm = pir_isel_lookup_sym(mod, name);
    *out_is_func = sm.is_func; *out_is_tls = sm.is_tls;
}

static void emit_sym_addr(Rv64ISelCtx *c, MVReg dst, const char *name, int64_t offset, uint32_t loc) {
    bool is_func = false, is_tls = false;
    lookup_symbol_meta(c->mod, name, &is_func, &is_tls);
    if (is_tls) {
        emit(c, minst_make_2(MI_RV32_TLS_ADDR, 8u, loc,
            mop_vreg_def(dst), mop_sym(name, 0, false, true, false)));
        if (offset != 0) {
            MVReg t = new_gp(c);
            emit_copy(c, t, dst, 8u, loc);
            if (offset >= -2048 && offset <= 2047) {
                MInst ad = minst_make_3(MI_RV32_ADDI, 8u, loc,
                    mop_vreg_def(dst), mop_vreg_use(t), mop_imm(offset));
                emit(c, ad);
            } else {
                MVReg ov = new_gp(c); emit_li(c, ov, (uint64_t)offset, loc);
                emit(c, minst_make_3(MI_RV32_ADD, 8u, loc,
                    mop_vreg_def(dst), mop_vreg_use(t), mop_vreg_use(ov)));
            }
        }
        return;
    }
    emit(c, minst_make_2(MI_RV32_SYM_ADDR, 8u, loc,
        mop_vreg_def(dst), mop_sym(name, is_func ? 0 : offset, is_func, false, false)));
    if (is_func && offset != 0) {
        MVReg t = new_gp(c);
        emit_copy(c, t, dst, 8u, loc);
        MVReg ov = new_gp(c); emit_li(c, ov, (uint64_t)offset, loc);
        emit(c, minst_make_3(MI_RV32_ADD, 8u, loc, mop_vreg_def(dst), mop_vreg_use(t), mop_vreg_use(ov)));
    }
}

static void emit_load_imm_fp(Rv64ISelCtx *c, MVReg dst, uint64_t bits, uint8_t w, uint32_t loc) {
    if ((w == 4u && (bits & 0xFFFFFFFFu) == 0u) || (w == 8u && bits == 0u)) {
        emit(c, minst_make_2(MI_RV32_FMV_W_X, w, loc, mop_vreg_def(dst), mop_preg_use(RV32_ZERO)));
        return;
    }
    MVReg g = new_gp(c);
    emit_li(c, g, (w == 4u) ? (uint64_t)(int64_t)(int32_t)(uint32_t)bits : bits, loc);
    emit(c, minst_make_2(MI_RV32_FMV_W_X, w, loc, mop_vreg_def(dst), mop_vreg_use(g)));
}

static MVReg mat_op(Rv64ISelCtx *c, const PirOperand *op, uint32_t loc) {
    switch (op->kind) {
        case PIR_OPER_VAL:
            return c->val_vreg[op->u.val];
        case PIR_OPER_IMM_INT: {
            MVReg r = new_gp(c);
            uint64_t v = pir_isel_eval_imm_u64(op);
            uint8_t w = rv64_val_width(op->type);
            if (w == 4u) v = (uint64_t)(int64_t)(int32_t)(uint32_t)v;
            emit_li(c, r, v, loc);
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
                MVecArr arr = pir_isel_vec_to_arr(op->type.u.vec);
                uint8_t vb = pir_isel_vec_arr_mem_bytes(arr);
                uint8_t vw = (vb <= 16u) ? 16u : vb;
                MVReg r = new_fp(c, vw);
                MInst z = minst_make_1(MI_VEC_ZERO, vw, loc, mop_vreg_def(r));
                z.arr = arr;
                emit(c, z);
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

static bool rv64_op_is_zero_int(const PirOperand *op) {
    return op->kind == PIR_OPER_IMM_INT && pir_isel_eval_imm_u64(op) == 0u;
}

static uint8_t rv64_imm_ext_mask(uint64_t v) {
    uint8_t m = 0u;
    if ((int64_t)v == (int64_t)(int32_t)v) m |= RV64_EXT_SEXT32;
    if (v <= UINT64_C(0xFFFFFFFF))         m |= RV64_EXT_ZEXT32;
    if ((int64_t)v == (int64_t)(int16_t)v) m |= RV64_EXT_SEXT16;
    if (v <= UINT64_C(0xFFFF))             m |= RV64_EXT_ZEXT16;
    if ((int64_t)v == (int64_t)(int8_t)v)  m |= RV64_EXT_SEXT8;
    if (v <= UINT64_C(0xFF))               m |= RV64_EXT_ZEXT8;
    if (v <= 1u)                           m |= RV64_EXT_BOOL;
    return m;
}

static uint8_t rv64_op_ext_mask_aliased(const Rv64ISelCtx *c, const PirValueId *alias,
                                        const PirOperand *op) {
    if (op->kind == PIR_OPER_IMM_INT) {
        uint64_t v = pir_isel_eval_imm_u64(op);
        if (rv64_val_width(op->type) == 4u) v = (uint64_t)(int64_t)(int32_t)(uint32_t)v;
        return rv64_imm_ext_mask(v);
    }
    if (op->kind == PIR_OPER_VAL && c->val_ext_mask && op->u.val < c->fn->values.len) {
        PirValueId v = alias ? alias[op->u.val] : op->u.val;
        return c->val_ext_mask[v];
    }
    return 0u;
}

static uint8_t rv64_op_ext_mask(const Rv64ISelCtx *c, const PirOperand *op) {
    return rv64_op_ext_mask_aliased(c, NULL, op);
}

static bool rv64_eval_const_u64(const Rv64ISelCtx *c, const PirOperand *op, uint64_t *out_val) {
    if (op->kind == PIR_OPER_IMM_INT) {
        *out_val = pir_isel_eval_imm_u64(op);
        return true;
    }
    if (op->kind == PIR_OPER_VAL && c->val_def_inst && op->u.val < c->fn->values.len) {
        PirInstId ciid = c->val_def_inst[op->u.val];
        if (ciid != PIR_INVALID_ID) {
            const PirInst *ci = &c->fn->insts.data[ciid];
            if (ci->op == PIR_OP_CONST && ci->operands[0].kind == PIR_OPER_IMM_INT) {
                *out_val = pir_isel_eval_imm_u64(&ci->operands[0]);
                return true;
            }
        }
    }
    return false;
}

static PirValueId rv64_canon_val(const PirValueId *alias, PirValueId v) {
    while (alias[v] != v) v = alias[v];
    return v;
}

static uint64_t rv64_demanded_carry_mask(uint64_t m) {
    if (m == 0u) return 0u;
    uint64_t x = m;
    x |= x >> 1u; x |= x >> 2u; x |= x >> 4u;
    x |= x >> 8u; x |= x >> 16u; x |= x >> 32u;
    return x;
}

static bool rv64_is_already_zext_subword(const Rv64ISelCtx *c, const PirOperand *op, uint8_t w) {
    if (w != 1u && w != 2u) return false;
    if (c->val_ext_mask) {
        uint8_t need = (w == 1u) ? RV64_EXT_ZEXT8 : RV64_EXT_ZEXT16;
        if ((rv64_op_ext_mask(c, op) & need) != 0u) return true;
    }
    uint64_t mask = (w == 1u) ? 0xFFu : 0xFFFFu;
    if (op->kind == PIR_OPER_IMM_INT) {
        return pir_isel_eval_imm_u64(op) <= mask;
    }
    if (op->kind != PIR_OPER_VAL || !c->val_def_inst) return false;
    PirInstId diid = c->val_def_inst[op->u.val];
    if (diid == PIR_INVALID_ID) return false;
    const PirInst *d = &c->fn->insts.data[diid];
    switch ((unsigned)d->op) {
        case PIR_OP_LOAD:
            return rv64_val_width(d->ty) <= w && !c->load_signed_ext[diid];
        case PIR_OP_ATOMIC_LOAD:
            return rv64_val_width(d->ty) <= w;
        case PIR_OP_CMP_EQ:   case PIR_OP_CMP_NE:
        case PIR_OP_CMP_LT_S: case PIR_OP_CMP_LE_S: case PIR_OP_CMP_GT_S: case PIR_OP_CMP_GE_S:
        case PIR_OP_CMP_LT_U: case PIR_OP_CMP_LE_U: case PIR_OP_CMP_GT_U: case PIR_OP_CMP_GE_U:
        case PIR_OP_FCMP_OEQ: case PIR_OP_FCMP_ONE:
        case PIR_OP_FCMP_OLT: case PIR_OP_FCMP_OLE: case PIR_OP_FCMP_OGT: case PIR_OP_FCMP_OGE:
        case PIR_OP_FCMP_UEQ: case PIR_OP_FCMP_UNE:
        case PIR_OP_FCMP_ULT: case PIR_OP_FCMP_ULE: case PIR_OP_FCMP_UGT: case PIR_OP_FCMP_UGE:
            return true;
        case PIR_OP_ZEXT:
            return (!c->ext_elided || !c->ext_elided[diid]) && rv64_val_width(d->operands[0].type) <= w;
        case PIR_OP_AND: {
            uint64_t kv = 0u;
            if (rv64_eval_const_u64(c, &d->operands[1], &kv) && kv <= mask) return true;
            if (rv64_eval_const_u64(c, &d->operands[0], &kv) && kv <= mask) return true;
            return false;
        }
        case PIR_OP_CONST:
            return d->operands[0].kind == PIR_OPER_IMM_INT &&
                   pir_isel_eval_imm_u64(&d->operands[0]) <= mask;
        default:
            return false;
    }
}

static bool rv64_is_already_sext_subword(const Rv64ISelCtx *c, const PirOperand *op, uint8_t w) {
    if (w != 1u && w != 2u) return false;
    if (c->val_ext_mask) {
        uint8_t need = (w == 1u) ? RV64_EXT_SEXT8 : RV64_EXT_SEXT16;
        if ((rv64_op_ext_mask(c, op) & need) != 0u) return true;
    }
    if (op->kind == PIR_OPER_IMM_INT) {
        int64_t v = (int64_t)pir_isel_eval_imm_u64(op);
        return (w == 1u) ? (v >= INT8_MIN && v <= INT8_MAX) : (v >= INT16_MIN && v <= INT16_MAX);
    }
    if (op->kind != PIR_OPER_VAL || !c->val_def_inst) return false;
    PirInstId diid = c->val_def_inst[op->u.val];
    if (diid == PIR_INVALID_ID) return false;
    const PirInst *d = &c->fn->insts.data[diid];
    if (d->op == PIR_OP_LOAD) {
        uint8_t lw = rv64_val_width(d->ty);
        if (lw < w) return true;
        if (lw == w && c->load_signed_ext[diid]) return true;
    }
    if (d->op == PIR_OP_SEXT && (!c->ext_elided || !c->ext_elided[diid]) &&
        rv64_val_width(d->operands[0].type) <= w) {
        return true;
    }
    if (d->op == PIR_OP_EXTRACT && c->target && c->target->arch == PIR_ARCH_RV64 &&
        d->ty.kind == PIR_TYPE_VECTOR &&
        !pir_scalar_is_float(pir_vec_elem_scalar(d->ty.u.vec))) {
        uint32_t eb = pir_scalar_bits(pir_vec_elem_scalar(d->ty.u.vec), 8u) / 8u;
        return eb <= (uint32_t)w;
    }
    if (d->op == PIR_OP_CONST && d->operands[0].kind == PIR_OPER_IMM_INT) {
        int64_t v = (int64_t)pir_isel_eval_imm_u64(&d->operands[0]);
        return (w == 1u) ? (v >= INT8_MIN && v <= INT8_MAX) : (v >= INT16_MIN && v <= INT16_MAX);
    }
    return false;
}

static bool rv64_is_already_sext_i32(const Rv64ISelCtx *c, const PirOperand *op) {
    if (op->kind == PIR_OPER_IMM_INT) {
        if (rv64_val_width(op->type) == 4u) return true;
        uint64_t v = pir_isel_eval_imm_u64(op);
        return (int64_t)v == (int64_t)(int32_t)v;
    }
    if (c->val_ext_mask) {
        if ((rv64_op_ext_mask(c, op) & RV64_EXT_SEXT32) != 0u) return true;
    }
    if (op->kind != PIR_OPER_VAL || !c->val_def_inst) return false;
    PirInstId diid = c->val_def_inst[op->u.val];
    if (diid == PIR_INVALID_ID) return false;
    const PirInst *d = &c->fn->insts.data[diid];
    uint8_t dw = rv64_val_width(d->ty);
    switch ((unsigned)d->op) {
        case PIR_OP_LOAD:
            return (dw == 4u && !c->load_zext32[diid]) || dw < 4u;
        case PIR_OP_ATOMIC_LOAD:
            return dw <= 4u;
        case PIR_OP_ADD: case PIR_OP_SUB: case PIR_OP_MUL:
        case PIR_OP_DIV_S: case PIR_OP_DIV_U: case PIR_OP_REM_S: case PIR_OP_REM_U:
        case PIR_OP_SHL: case PIR_OP_SHR: case PIR_OP_SAR:
        case PIR_OP_ROTL: case PIR_OP_ROTR:
        case PIR_OP_AND: case PIR_OP_OR: case PIR_OP_XOR:
        case PIR_OP_TRUNC: case PIR_OP_PTRTOINT:
            return dw == 4u;
        case PIR_OP_ZEXT: case PIR_OP_SEXT:
            return (!c->ext_elided || !c->ext_elided[diid]) &&
                   dw == 4u && rv64_val_width(d->operands[0].type) < 4u;
        case PIR_OP_CMP_EQ:   case PIR_OP_CMP_NE:
        case PIR_OP_CMP_LT_S: case PIR_OP_CMP_LE_S: case PIR_OP_CMP_GT_S: case PIR_OP_CMP_GE_S:
        case PIR_OP_CMP_LT_U: case PIR_OP_CMP_LE_U: case PIR_OP_CMP_GT_U: case PIR_OP_CMP_GE_U:
        case PIR_OP_FCMP_OEQ: case PIR_OP_FCMP_ONE:
        case PIR_OP_FCMP_OLT: case PIR_OP_FCMP_OLE: case PIR_OP_FCMP_OGT: case PIR_OP_FCMP_OGE:
        case PIR_OP_FCMP_UEQ: case PIR_OP_FCMP_UNE:
        case PIR_OP_FCMP_ULT: case PIR_OP_FCMP_ULE: case PIR_OP_FCMP_UGT: case PIR_OP_FCMP_UGE:
            return true;
        case PIR_OP_FPTOSI:
            return dw <= 4u;
        case PIR_OP_EXTRACT:
            if (c->target && c->target->arch == PIR_ARCH_RV64 &&
                d->ty.kind == PIR_TYPE_VECTOR &&
                !pir_scalar_is_float(pir_vec_elem_scalar(d->ty.u.vec))) {
                uint32_t eb = pir_scalar_bits(pir_vec_elem_scalar(d->ty.u.vec), 8u) / 8u;
                return eb <= 4u;
            }
            return false;
        case PIR_OP_CONST:
            return dw == 4u && d->operands[0].kind == PIR_OPER_IMM_INT;
        default:
            return false;
    }
}

static bool rv64_is_already_zext_i32(const Rv64ISelCtx *c, const PirOperand *op) {
    if (op->kind == PIR_OPER_IMM_INT) {
        return pir_isel_eval_imm_u64(op) <= UINT64_C(0xFFFFFFFF);
    }
    if (c->val_ext_mask && (rv64_op_ext_mask(c, op) & RV64_EXT_ZEXT32) != 0u) {
        return true;
    }
    if (op->kind == PIR_OPER_VAL && c->val_def_inst) {
        PirInstId diid = c->val_def_inst[op->u.val];
        if (diid != PIR_INVALID_ID && c->fn->insts.data[diid].op == PIR_OP_LOAD &&
            c->load_zext32[diid]) {
            return true;
        }
    }
    return false;
}

static MVReg mat_ext(Rv64ISelCtx *c, const PirOperand *op, uint8_t w, bool is_signed, uint32_t loc) {
    if (w < 8u && op->kind == PIR_OPER_IMM_INT) {
        uint64_t raw = pir_isel_eval_imm_u64(op);
        uint64_t v = (w == 1u) ? (is_signed ? (uint64_t)(int64_t)(int8_t)raw  : (raw & 0xFFu))
                   : (w == 2u) ? (is_signed ? (uint64_t)(int64_t)(int16_t)raw : (raw & 0xFFFFu))
                               : (is_signed ? (uint64_t)(int64_t)(int32_t)raw : (raw & 0xFFFFFFFFu));
        MVReg r = new_gp(c);
        emit_li(c, r, v, loc);
        return r;
    }
    if (w < 4u && !is_signed && rv64_is_already_zext_subword(c, op, w)) {
        return mat_op(c, op, loc);
    }
    if (w < 4u && is_signed && rv64_is_already_sext_subword(c, op, w)) {
        return mat_op(c, op, loc);
    }
    if (w == 4u && is_signed && rv64_is_already_sext_i32(c, op)) {
        return mat_op(c, op, loc);
    }
    if (w == 4u && !is_signed && rv64_is_already_zext_i32(c, op)) {
        return mat_op(c, op, loc);
    }
    MVReg v = mat_op(c, op, loc);
    if (w >= 8u) return v;
    MVReg e = new_gp(c);
    emit_ext(c, e, v, w, is_signed, loc);
    return e;
}

static bool rv64_resolve_mem_addr(const Rv64ISelCtx *c, const PirOperand *ptr_op,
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

static bool rv64_is_pow2_u64(uint64_t v, uint32_t *out_sh) {
    if (v == 0u || (v & (v - 1u)) != 0u) return false;
    uint32_t sh = 0u;
    while ((v >> sh) > 1u) sh++;
    if (out_sh) *out_sh = sh;
    return true;
}

static bool rv64_match_bittest_select(const Rv64ISelCtx *c, uint32_t blk_id, const PirInst *sel,
                                      PirInstId *out_cmp_iid, PirInstId *out_and_iid,
                                      const PirOperand **out_x_op, uint32_t *out_bit) {
    if (sel->op != PIR_OP_SELECT || sel->ty.kind != PIR_TYPE_SCALAR || pir_isel_is_fp_type(sel->ty)) return false;
    if (sel->operands[0].kind != PIR_OPER_VAL) return false;
    PirValueId cv = sel->operands[0].u.val;
    PirInstId ciid = c->val_def_inst[cv];
    if (ciid == PIR_INVALID_ID || c->val_def_blk[cv] != blk_id) return false;
    const PirInst *cmp = &c->fn->insts.data[ciid];
    if (cmp->op != PIR_OP_CMP_NE) return false;
    uint64_t cz = 0u;
    if (!rv64_eval_const_u64(c, &cmp->operands[1], &cz) || cz != 0u) return false;
    if (cmp->operands[0].kind != PIR_OPER_VAL) return false;
    PirValueId av = cmp->operands[0].u.val;
    PirInstId aiid = c->val_def_inst[av];
    if (aiid == PIR_INVALID_ID || c->val_def_blk[av] != blk_id) return false;
    const PirInst *andi = &c->fn->insts.data[aiid];
    if (andi->op != PIR_OP_AND) return false;
    uint8_t aw = rv64_val_width(andi->ty);
    uint32_t max_bit = (uint32_t)aw * 8u - 1u;
    uint64_t mask = 0u;
    uint32_t bit = 0u;
    const PirOperand *xop = NULL;
    if (rv64_eval_const_u64(c, &andi->operands[1], &mask) && rv64_is_pow2_u64(mask, &bit) && bit <= max_bit) {
        xop = &andi->operands[0];
    } else if (rv64_eval_const_u64(c, &andi->operands[0], &mask) && rv64_is_pow2_u64(mask, &bit) && bit <= max_bit) {
        xop = &andi->operands[1];
    } else {
        return false;
    }
    if (out_cmp_iid) *out_cmp_iid = ciid;
    if (out_and_iid) *out_and_iid = aiid;
    if (out_x_op)    *out_x_op    = xop;
    if (out_bit)     *out_bit     = bit;
    return true;
}

static bool rv64_match_xor_select(const Rv64ISelCtx *c, uint32_t blk_id, const PirInst *sel,
                                  PirInstId *out_xor_iid, const PirOperand **out_k_op) {
    if (sel->op != PIR_OP_SELECT || sel->ty.kind != PIR_TYPE_SCALAR || pir_isel_is_fp_type(sel->ty)) return false;
    if (sel->operands[1].kind != PIR_OPER_VAL || sel->operands[2].kind != PIR_OPER_VAL) return false;
    PirValueId tv = sel->operands[1].u.val;
    PirValueId fv = sel->operands[2].u.val;
    PirInstId xiid = c->val_def_inst[tv];
    if (xiid == PIR_INVALID_ID || c->val_def_blk[tv] != blk_id) return false;
    const PirInst *xi = &c->fn->insts.data[xiid];
    if (xi->op != PIR_OP_XOR) return false;
    const PirOperand *kop = NULL;
    if (xi->operands[0].kind == PIR_OPER_VAL && c->val_vreg[xi->operands[0].u.val] == c->val_vreg[fv]) {
        kop = &xi->operands[1];
    } else if (xi->operands[1].kind == PIR_OPER_VAL && c->val_vreg[xi->operands[1].u.val] == c->val_vreg[fv]) {
        kop = &xi->operands[0];
    } else {
        return false;
    }
    if (out_xor_iid) *out_xor_iid = xiid;
    if (out_k_op)    *out_k_op    = kop;
    return true;
}

/* Match branchless scalar i32/i64 abs(d) idiom:
 *   select(cmp_lt_s/le_s(d, 0), sub(0, d), d)
 *   select(cmp_gt_s/ge_s(d, 0), d, sub(0, d))
 * (plus mirrored 0 vs d comparisons). */
static bool rv64_match_abs_select(const Rv64ISelCtx *c, const PirInst *sel,
                                  PirInstId *out_cmp_iid, PirInstId *out_sub_iid,
                                  const PirOperand **out_d_op, PirValueId *out_neg_val) {
    if (sel->op != PIR_OP_SELECT || sel->ty.kind != PIR_TYPE_SCALAR ||
        (sel->ty.u.scalar != PIR_SCALAR_I32 && sel->ty.u.scalar != PIR_SCALAR_I64)) {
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
    if (cmp->ty.kind != PIR_TYPE_SCALAR || cmp->ty.u.scalar != sel->ty.u.scalar) {
        return false;
    }

    PirValueId d_cmp = PIR_INVALID_ID;
    bool neg_on_true = false;
    uint64_t zv = 0u;
    if (cmp->operands[0].kind == PIR_OPER_VAL &&
        rv64_eval_const_u64(c, &cmp->operands[1], &zv) && zv == 0u) {
        d_cmp = cmp->operands[0].u.val;
        if (cmp->op == PIR_OP_CMP_LT_S || cmp->op == PIR_OP_CMP_LE_S) {
            neg_on_true = true;
        } else if (cmp->op == PIR_OP_CMP_GT_S || cmp->op == PIR_OP_CMP_GE_S) {
            neg_on_true = false;
        } else {
            return false;
        }
    } else if (cmp->operands[1].kind == PIR_OPER_VAL &&
               rv64_eval_const_u64(c, &cmp->operands[0], &zv) && zv == 0u) {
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
        sub->ty.kind != PIR_TYPE_SCALAR || sub->ty.u.scalar != sel->ty.u.scalar) {
        return false;
    }
    if (!rv64_eval_const_u64(c, &sub->operands[0], &zv) || zv != 0u ||
        sub->operands[1].kind != PIR_OPER_VAL ||
        c->val_vreg[sub->operands[1].u.val] != c->val_vreg[d_cmp]) {
        return false;
    }

    if (out_cmp_iid) *out_cmp_iid = ciid;
    if (out_sub_iid) *out_sub_iid = siid;
    if (out_d_op)    *out_d_op    = neg_on_true ? &sel->operands[2] : &sel->operands[1];
    if (out_neg_val) *out_neg_val = neg_v;
    return true;
}

/* Match consecutive constant left shifts: shl(shl(x, c1), c2) -> shl(x, c1 + c2). */
static bool rv64_match_shl_shl(const Rv64ISelCtx *c, const PirInst *inst,
                               const PirOperand **out_x, uint64_t *out_sh,
                               PirInstId *out_inner) {
    if (inst->op != PIR_OP_SHL || (inst->flags & PIR_FLAG_TRAP) != 0u) return false;
    uint8_t w = rv64_val_width(inst->ty);
    if (w != 4u && w != 8u) return false;
    uint32_t bits = (uint32_t)w * 8u;
    if (inst->operands[0].kind != PIR_OPER_VAL) return false;
    uint64_t c2 = 0u;
    if (!rv64_eval_const_u64(c, &inst->operands[1], &c2)) return false;
    c2 &= (uint64_t)(bits - 1u);

    PirInstId inner_iid = c->val_def_inst[inst->operands[0].u.val];
    if (inner_iid == PIR_INVALID_ID) return false;
    const PirInst *inner = &c->fn->insts.data[inner_iid];
    if (inner->op != PIR_OP_SHL || (inner->flags & PIR_FLAG_TRAP) != 0u ||
        rv64_val_width(inner->ty) != w) {
        return false;
    }
    uint64_t c1 = 0u;
    if (!rv64_eval_const_u64(c, &inner->operands[1], &c1)) return false;
    c1 &= (uint64_t)(bits - 1u);
    if (c1 + c2 >= (uint64_t)bits) return false;

    if (out_x)     *out_x     = &inner->operands[0];
    if (out_sh)    *out_sh    = c1 + c2;
    if (out_inner) *out_inner = inner_iid;
    return true;
}

/* Match consecutive constant arithmetic right shifts:
 *   sar.w(sar.w(x, c1), c2) -> sar.w(x, min(c1 + c2, bits - 1)). */
static bool rv64_match_sar_sar(const Rv64ISelCtx *c, const PirInst *inst,
                               const PirOperand **out_x, uint64_t *out_sh,
                               PirInstId *out_inner) {
    if (inst->op != PIR_OP_SAR || (inst->flags & PIR_FLAG_TRAP) != 0u) return false;
    uint8_t w = rv64_val_width(inst->ty);
    if (w != 4u && w != 8u) return false;
    uint32_t bits = (uint32_t)w * 8u;
    if (inst->operands[0].kind != PIR_OPER_VAL) return false;
    uint64_t c2 = 0u;
    if (!rv64_eval_const_u64(c, &inst->operands[1], &c2)) return false;
    c2 &= (uint64_t)(bits - 1u);

    PirInstId inner_iid = c->val_def_inst[inst->operands[0].u.val];
    if (inner_iid == PIR_INVALID_ID) return false;
    const PirInst *inner = &c->fn->insts.data[inner_iid];
    if (inner->op != PIR_OP_SAR || (inner->flags & PIR_FLAG_TRAP) != 0u ||
        rv64_val_width(inner->ty) != w) {
        return false;
    }
    uint64_t c1 = 0u;
    if (!rv64_eval_const_u64(c, &inner->operands[1], &c1)) return false;
    c1 &= (uint64_t)(bits - 1u);
    uint64_t comb = c1 + c2;
    if (comb >= (uint64_t)bits) comb = (uint64_t)(bits - 1u);

    if (out_x)     *out_x     = &inner->operands[0];
    if (out_sh)    *out_sh    = comb;
    if (out_inner) *out_inner = inner_iid;
    return true;
}

/* Match RV64 sar.i32/i64(sext_from_i8_or_i16(x), k) -> slli (64-8*sw); srai min(64-8*sw+k, 63).
 * Eliminates the middle srai 48/56 when sext is single-use in the same block and not already sext. */
static bool rv64_match_sar_sext(const Rv64ISelCtx *c, uint32_t blk_id, const PirInst *inst,
                                bool check_single_use, const PirOperand **out_x,
                                uint32_t *out_pad, uint32_t *out_tot_sh,
                                PirInstId *out_sext) {
    if (!c->target || c->target->arch != PIR_ARCH_RV64) return false;
    if (inst->op != PIR_OP_SAR || (inst->flags & PIR_FLAG_TRAP) != 0u) return false;
    uint8_t w = rv64_val_width(inst->ty);
    if (w != 4u && w != 8u) return false;
    if (inst->operands[0].kind != PIR_OPER_VAL || inst->operands[0].u.val >= c->fn->values.len) {
        return false;
    }
    uint64_t k = 0u;
    if (!rv64_eval_const_u64(c, &inst->operands[1], &k)) return false;
    uint32_t bits = (uint32_t)w * 8u;
    k &= (uint64_t)(bits - 1u);

    PirValueId sv = inst->operands[0].u.val;
    PirInstId siid = c->val_def_inst[sv];
    if (siid == PIR_INVALID_ID || c->val_def_blk[sv] != blk_id) return false;
    if (check_single_use) {
        if (c->val_uses[sv] != 1u || c->inst_fused[siid] || c->is_fusion_root[siid]) return false;
    }
    if (c->ext_elided && c->ext_elided[siid]) return false;
    const PirInst *sext = &c->fn->insts.data[siid];
    if (sext->op != PIR_OP_SEXT || sext->operand_count != 1u ||
        sext->ty.kind != PIR_TYPE_SCALAR || sext->operands[0].kind == PIR_OPER_IMM_INT) {
        return false;
    }
    uint8_t sw = rv64_val_width(sext->operands[0].type);
    if (sw != 1u && sw != 2u) return false;
    uint8_t need_bit = (sw == 1u) ? RV64_EXT_SEXT8 : RV64_EXT_SEXT16;
    if (c->ext_analysis_done && (rv64_op_ext_mask(c, &sext->operands[0]) & need_bit) != 0u) {
        return false;
    }
    uint32_t pad = 64u - (uint32_t)sw * 8u;
    uint32_t tot = pad + (uint32_t)k;
    if (tot > 63u) tot = 63u;

    if (out_x)      *out_x      = &sext->operands[0];
    if (out_pad)    *out_pad    = pad;
    if (out_tot_sh) *out_tot_sh = tot;
    if (out_sext)   *out_sext   = siid;
    return true;
}

static bool rv64_cmp_imm_fits(PirOpcode op, int64_t imm, uint8_t w) {
    if (op == PIR_OP_CMP_EQ || op == PIR_OP_CMP_NE) {
        /* Uses ADDI -imm (works on both RV64 and LoongArch64!). */
        return imm >= -2047 && imm <= 2048;
    }
    if (op == PIR_OP_CMP_LT_S || op == PIR_OP_CMP_GE_S) {
        return imm >= -2048 && imm <= 2047;
    }
    if (op == PIR_OP_CMP_LE_S || op == PIR_OP_CMP_GT_S) {
        if ((w == 4u && imm == INT32_MAX) || (w == 8u && imm == INT64_MAX)) return false;
        return imm >= -2048 && imm <= 2046;
    }
    if (op == PIR_OP_CMP_LT_U || op == PIR_OP_CMP_GE_U) {
        return (uint64_t)imm <= 2047u;
    }
    if (op == PIR_OP_CMP_LE_U || op == PIR_OP_CMP_GT_U) {
        return (uint64_t)imm <= 2046u;
    }
    return false;
}

static bool rv64_try_cmp_const(const Rv64ISelCtx *c, const PirOperand *op, uint8_t w,
                               bool is_s, bool allow_shared, int64_t *out_imm,
                               PirInstId *out_ciid) {
    if (out_ciid) *out_ciid = PIR_INVALID_ID;
    uint64_t raw = 0u;
    if (op->kind == PIR_OPER_IMM_INT) {
        raw = pir_isel_eval_imm_u64(op);
    } else if (op->kind == PIR_OPER_VAL && c->val_def_inst) {
        PirInstId ciid = c->val_def_inst[op->u.val];
        if (ciid != PIR_INVALID_ID && c->fn->insts.data[ciid].op == PIR_OP_CONST &&
            c->fn->insts.data[ciid].operands[0].kind == PIR_OPER_IMM_INT &&
            (allow_shared || c->val_uses[op->u.val] == 1u)) {
            raw = pir_isel_eval_imm_u64(&c->fn->insts.data[ciid].operands[0]);
            if (out_ciid) *out_ciid = ciid;
        } else {
            return false;
        }
    } else {
        return false;
    }
    if (w == 1u)      *out_imm = is_s ? (int64_t)(int8_t)raw  : (int64_t)(uint8_t)raw;
    else if (w == 2u) *out_imm = is_s ? (int64_t)(int16_t)raw : (int64_t)(uint16_t)raw;
    else if (w == 4u) *out_imm = is_s ? (int64_t)(int32_t)raw : (int64_t)(uint32_t)raw;
    else              *out_imm = (int64_t)raw;
    return true;
}

static bool rv64_can_reduce_mul_const(uint64_t k, uint8_t w) {
    if (w == 4u) k = (uint64_t)(uint32_t)k;
    int64_t sk = (w == 4u) ? (int64_t)(int32_t)(uint32_t)k : (int64_t)k;
    if (k == 0u || k == 1u || sk == -1) return true;
    uint32_t sh = 0u;
    uint32_t max_sh = (w == 4u) ? 31u : 63u;
    if (rv64_is_pow2_u64(k, &sh) && sh <= max_sh) return true;
    if (k > 2u && rv64_is_pow2_u64(k - 1u, &sh) && sh >= 1u && sh <= max_sh) return true;
    if (k > 2u && rv64_is_pow2_u64(k + 1u, &sh) && sh >= 2u && sh <= max_sh) return true;
    return false;
}

/* True if `op` is a vector splat of integer 0 (so add(splat 0, wmul) lowers directly to vwmul.vv). */
static bool rv64_is_vec_zero_splat(const Rv64ISelCtx *c, const PirValueId *alias,
                                   const PirOperand *op) {
    if (!op || op->kind != PIR_OPER_VAL || op->u.val >= c->fn->values.len) return false;
    PirValueId v = alias ? rv64_canon_val(alias, op->u.val) : op->u.val;
    PirInstId iid = c->val_def_inst[v];
    if (iid == PIR_INVALID_ID) return false;
    const PirInst *sp = &c->fn->insts.data[iid];
    if (sp->op != PIR_OP_SPLAT || sp->operand_count != 1u) return false;
    uint64_t val = 0u;
    if (rv64_eval_const_u64(c, &sp->operands[0], &val) && val == 0u) return true;
    return false;
}

/* Match scalar operand that is already sign- or zero-extended from <= narrow_bits
 * (or a constant fitting in signed/unsigned narrow_bits), for RVV vwmacc.vx / vwmul.vx. */
static bool rv64_operand_fits_narrow(const Rv64ISelCtx *c, const PirValueId *alias,
                                     PirOperand op, uint8_t narrow_eb, bool is_signed,
                                     PirOperand *out_scalar) {
    uint64_t cv = 0u;
    if (rv64_eval_const_u64(c, &op, &cv)) {
        if (is_signed) {
            int64_t sv = (int64_t)cv;
            int64_t lo = (narrow_eb == 1u) ? -128 : (narrow_eb == 2u) ? -32768 : INT32_MIN;
            int64_t hi = (narrow_eb == 1u) ?  127 : (narrow_eb == 2u) ?  32767 : INT32_MAX;
            if (sv >= lo && sv <= hi) {
                if (out_scalar) *out_scalar = op;
                return true;
            }
        } else {
            uint64_t hi = (narrow_eb == 1u) ? 255u : (narrow_eb == 2u) ? 65535u : UINT32_MAX;
            if (cv <= hi) {
                if (out_scalar) *out_scalar = op;
                return true;
            }
        }
        return false;
    }
    if (op.kind != PIR_OPER_VAL || op.u.val >= c->fn->values.len) return false;
    /* Check original defining inst BEFORE alias resolution so aliased sext/zext(load.i8/i16)
     * preserves its exact signedness (RV64 lb/lh/lbu/lhu sign/zero-extends to 64-bit). */
    PirInstId orig_di = c->val_def_inst[op.u.val];
    if (orig_di != PIR_INVALID_ID) {
        const PirInst *od = &c->fn->insts.data[orig_di];
        if ((is_signed && od->op == PIR_OP_SEXT) || (!is_signed && od->op == PIR_OP_ZEXT)) {
            if (od->operand_count == 1u && od->operands[0].type.kind == PIR_TYPE_SCALAR &&
                pir_scalar_is_int(od->operands[0].type.u.scalar) &&
                rv64_val_width(od->operands[0].type) <= narrow_eb) {
                if (out_scalar) *out_scalar = op;
                return true;
            }
        }
    }
    PirValueId v = alias ? rv64_canon_val(alias, op.u.val) : op.u.val;
    PirType vt = c->fn->values.data[v].type;
    if (vt.kind == PIR_TYPE_SCALAR && pir_scalar_is_int(vt.u.scalar)) {
        uint8_t vw = rv64_val_width(vt);
        if (vw == narrow_eb) {
            if (out_scalar) *out_scalar = op;
            return true;
        }
    }
    PirInstId di = c->val_def_inst[v];
    if (di == PIR_INVALID_ID) return false;
    const PirInst *d = &c->fn->insts.data[di];
    if ((is_signed && d->op == PIR_OP_SEXT) || (!is_signed && d->op == PIR_OP_ZEXT)) {
        if (d->operand_count == 1u && d->operands[0].type.kind == PIR_TYPE_SCALAR &&
            pir_scalar_is_int(d->operands[0].type.u.scalar) &&
            rv64_val_width(d->operands[0].type) <= narrow_eb) {
            if (out_scalar) *out_scalar = op;
            return true;
        }
    }
    return false;
}

/* Match RV64 RVV widening multiply (vector-vector or scalar-vector):
 *   mul.<vN x i(2W)>(sext/zext(a), sext/zext(b)) -> vwmul.vv / vwmulu.vv
 *   mul.<vN x i(2W)>(sext/zext(v), splat(scalar)) -> vwmul.vx / vwmulu.vx */
static bool rv64_match_vec_wmul(const Rv64ISelCtx *c, const PirValueId *alias,
                                const PirInst *ml, PirOperand *out_a, PirOperand *out_b,
                                bool *out_is_signed, bool *out_is_vx,
                                PirInstId *out_ea_iid, PirInstId *out_eb_iid) {
    if (out_is_vx) *out_is_vx = false;
    if (!c->target || c->target->arch != PIR_ARCH_RV64 || c->target->caps.max_simd_bits < 128u) {
        return false;
    }
    if (ml->op != PIR_OP_MUL || ml->operand_count != 2u ||
        ml->ty.kind != PIR_TYPE_VECTOR ||
        (ml->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u ||
        !pir_scalar_is_int(pir_vec_elem_scalar(ml->ty.u.vec))) {
        return false;
    }
    MVecArr darr = pir_isel_vec_to_arr(ml->ty.u.vec);
    uint8_t d_eb = pir_isel_vec_arr_elem_bytes(darr);
    uint8_t d_ln = pir_isel_vec_arr_lanes(darr);
    uint8_t d_mb = pir_isel_vec_arr_mem_bytes(darr);
    if (d_eb != 2u && d_eb != 4u && d_eb != 8u) return false;
    if ((uint32_t)d_mb * 8u > c->target->caps.max_simd_bits) return false;

    uint32_t nv = c->fn->values.len;
    if (ml->operands[0].kind != PIR_OPER_VAL || ml->operands[1].kind != PIR_OPER_VAL ||
        ml->operands[0].u.val >= nv || ml->operands[1].u.val >= nv) {
        return false;
    }
    PirValueId ev0 = alias ? rv64_canon_val(alias, ml->operands[0].u.val) : ml->operands[0].u.val;
    PirValueId ev1 = alias ? rv64_canon_val(alias, ml->operands[1].u.val) : ml->operands[1].u.val;
    PirInstId ei0 = c->val_def_inst[ev0];
    PirInstId ei1 = c->val_def_inst[ev1];
    if (ei0 == PIR_INVALID_ID || ei1 == PIR_INVALID_ID) return false;
    const PirInst *e0 = &c->fn->insts.data[ei0];
    const PirInst *e1 = &c->fn->insts.data[ei1];
    uint8_t n_eb = (uint8_t)(d_eb / 2u);

    bool both_s = (e0->op == PIR_OP_SEXT && e1->op == PIR_OP_SEXT);
    bool both_u = (e0->op == PIR_OP_ZEXT && e1->op == PIR_OP_ZEXT);
    if (both_s || both_u) {
        if (e0->operand_count == 1u && e1->operand_count == 1u &&
            e0->operands[0].type.kind == PIR_TYPE_VECTOR &&
            e1->operands[0].type.kind == PIR_TYPE_VECTOR &&
            pir_type_eq(e0->operands[0].type, e1->operands[0].type)) {
            MVecArr sarr = pir_isel_vec_to_arr(e0->operands[0].type.u.vec);
            if (pir_isel_vec_arr_lanes(sarr) == d_ln &&
                pir_isel_vec_arr_elem_bytes(sarr) == n_eb &&
                (uint32_t)pir_isel_vec_arr_mem_bytes(sarr) * 16u <= c->target->caps.max_simd_bits) {
                /* Check if either narrow vector is a splat of a scalar -> prefer vwmul.vx / vwmacc.vx! */
                for (uint32_t side = 0u; side < 2u; ++side) {
                    const PirInst *es = (side == 0u) ? e0 : e1;
                    const PirInst *ev = (side == 0u) ? e1 : e0;
                    if (es->operands[0].kind == PIR_OPER_VAL && es->operands[0].u.val < nv) {
                        PirValueId spv = alias ? rv64_canon_val(alias, es->operands[0].u.val) : es->operands[0].u.val;
                        PirInstId sp_i = c->val_def_inst[spv];
                        if (sp_i != PIR_INVALID_ID && c->fn->insts.data[sp_i].op == PIR_OP_SPLAT &&
                            c->fn->insts.data[sp_i].operand_count == 1u) {
                            if (out_a)         *out_a         = c->fn->insts.data[sp_i].operands[0];
                            if (out_b)         *out_b         = ev->operands[0];
                            if (out_is_signed) *out_is_signed = both_s;
                            if (out_is_vx)     *out_is_vx     = true;
                            if (out_ea_iid)    *out_ea_iid    = (side == 0u) ? ei0 : ei1;
                            if (out_eb_iid)    *out_eb_iid    = (side == 0u) ? ei1 : ei0;
                            return true;
                        }
                    }
                }
                if (out_a)         *out_a         = e0->operands[0];
                if (out_b)         *out_b         = e1->operands[0];
                if (out_is_signed) *out_is_signed = both_s;
                if (out_is_vx)     *out_is_vx     = false;
                if (out_ea_iid)    *out_ea_iid    = ei0;
                if (out_eb_iid)    *out_eb_iid    = ei1;
                return true;
            }
        }
    }

    /* Scalar-vector widening mul: one side is sext/zext(v_narrow), other is splat(scalar_fitting_narrow). */
    for (uint32_t side = 0u; side < 2u; ++side) {
        const PirInst *ev = (side == 0u) ? e0 : e1;
        const PirInst *sp = (side == 0u) ? e1 : e0;
        PirInstId ev_iid  = (side == 0u) ? ei0 : ei1;
        PirInstId sp_iid  = (side == 0u) ? ei1 : ei0;
        if ((ev->op != PIR_OP_SEXT && ev->op != PIR_OP_ZEXT) || ev->operand_count != 1u ||
            ev->operands[0].type.kind != PIR_TYPE_VECTOR) {
            continue;
        }
        bool is_s = (ev->op == PIR_OP_SEXT);
        MVecArr sarr = pir_isel_vec_to_arr(ev->operands[0].type.u.vec);
        if (pir_isel_vec_arr_lanes(sarr) != d_ln ||
            pir_isel_vec_arr_elem_bytes(sarr) != n_eb ||
            (uint32_t)pir_isel_vec_arr_mem_bytes(sarr) * 16u > c->target->caps.max_simd_bits) {
            continue;
        }
        PirOperand sc_op;
        if (sp->op == PIR_OP_SPLAT && sp->operand_count == 1u &&
            rv64_operand_fits_narrow(c, alias, sp->operands[0], n_eb, is_s, &sc_op)) {
            if (out_a)         *out_a         = sc_op;
            if (out_b)         *out_b         = ev->operands[0];
            if (out_is_signed) *out_is_signed = is_s;
            if (out_is_vx)     *out_is_vx     = true;
            if (out_ea_iid)    *out_ea_iid    = sp_iid;
            if (out_eb_iid)    *out_eb_iid    = ev_iid;
            return true;
        }
    }
    return false;
}

/* Match register-only 128b->64b vector half-split:
 *   bitcast.<v64>(extract.v2f64/v2i64([bitcast.v2f64/v2i64](src_v128), 0|1))
 * Avoids vector->FP->vector bounces in Wave 3A's v8i16 -> 2x v4i16 splits. */
static bool rv64_match_vec_half_extract(const Rv64ISelCtx *c, const PirValueId *alias,
                                        const PirInst *inst, PirOperand *out_src,
                                        uint32_t *out_lane) {
    if (!c->target || c->target->arch != PIR_ARCH_RV64 || c->target->caps.max_simd_bits < 128u) {
        return false;
    }
    if (inst->op != PIR_OP_BITCAST || inst->operand_count != 1u ||
        inst->ty.kind != PIR_TYPE_VECTOR || pir_vec_bits(inst->ty.u.vec) != 64u) {
        return false;
    }
    uint32_t nv = c->fn->values.len;
    if (inst->operands[0].kind != PIR_OPER_VAL || inst->operands[0].u.val >= nv) return false;
    PirValueId exv = alias ? rv64_canon_val(alias, inst->operands[0].u.val)
                           : inst->operands[0].u.val;
    PirInstId exiid = c->val_def_inst[exv];
    if (exiid == PIR_INVALID_ID) return false;
    const PirInst *ex = &c->fn->insts.data[exiid];
    if (ex->op != PIR_OP_EXTRACT || ex->operand_count != 1u ||
        ex->ty.kind != PIR_TYPE_VECTOR ||
        (ex->ty.u.vec != PIR_VEC_V2F64 && ex->ty.u.vec != PIR_VEC_V2I64) ||
        ex->imm_u64 > 1u ||
        ex->operands[0].kind != PIR_OPER_VAL || ex->operands[0].u.val >= nv) {
        return false;
    }
    PirOperand src_op = ex->operands[0];
    PirValueId bcv = alias ? rv64_canon_val(alias, src_op.u.val) : src_op.u.val;
    PirInstId bciid = c->val_def_inst[bcv];
    if (bciid != PIR_INVALID_ID) {
        const PirInst *bc = &c->fn->insts.data[bciid];
        if (bc->op == PIR_OP_BITCAST && bc->operand_count == 1u &&
            bc->operands[0].kind == PIR_OPER_VAL && bc->operands[0].u.val < nv &&
            bc->operands[0].type.kind == PIR_TYPE_VECTOR &&
            pir_vec_bits(bc->operands[0].type.u.vec) == 128u) {
            src_op = bc->operands[0];
        }
    }
    if (out_src)  *out_src  = src_op;
    if (out_lane) *out_lane = (uint32_t)ex->imm_u64;
    return true;
}

/* Match register-only 64b+64b -> 128b vector half-concat:
 *   bitcast.<v128>(insert.v2f64/v2i64(splat.v2f64/v2i64(bitcast.f64/i64(lo_v64)), bitcast.f64/i64(hi_v64), 1))
 * Avoids vector->FP->vector vfmerge bounces when packing 2x v4i16 -> v8i16. */
static bool rv64_match_vec_half_concat(const Rv64ISelCtx *c, const PirValueId *alias,
                                       const PirInst *inst, PirOperand *out_lo,
                                       PirOperand *out_hi) {
    if (!c->target || c->target->arch != PIR_ARCH_RV64 || c->target->caps.max_simd_bits < 128u) {
        return false;
    }
    if (inst->op != PIR_OP_BITCAST || inst->operand_count != 1u ||
        inst->ty.kind != PIR_TYPE_VECTOR || pir_vec_bits(inst->ty.u.vec) != 128u) {
        return false;
    }
    uint32_t nv = c->fn->values.len;
    if (inst->operands[0].kind != PIR_OPER_VAL || inst->operands[0].u.val >= nv) return false;
    PirValueId inv = alias ? rv64_canon_val(alias, inst->operands[0].u.val) : inst->operands[0].u.val;
    PirInstId iniid = c->val_def_inst[inv];
    if (iniid == PIR_INVALID_ID) return false;
    const PirInst *ins = &c->fn->insts.data[iniid];
    if (ins->op != PIR_OP_INSERT || ins->operand_count != 2u ||
        ins->ty.kind != PIR_TYPE_VECTOR ||
        (ins->ty.u.vec != PIR_VEC_V2F64 && ins->ty.u.vec != PIR_VEC_V2I64) ||
        ins->imm_u64 != 1u ||
        ins->operands[0].kind != PIR_OPER_VAL || ins->operands[0].u.val >= nv ||
        ins->operands[1].kind != PIR_OPER_VAL || ins->operands[1].u.val >= nv) {
        return false;
    }
    PirValueId spv = alias ? rv64_canon_val(alias, ins->operands[0].u.val) : ins->operands[0].u.val;
    PirInstId spiid = c->val_def_inst[spv];
    if (spiid == PIR_INVALID_ID) return false;
    const PirInst *sp = &c->fn->insts.data[spiid];
    if (sp->op != PIR_OP_SPLAT || sp->operand_count != 1u ||
        !pir_type_eq(sp->ty, ins->ty) ||
        sp->operands[0].kind != PIR_OPER_VAL || sp->operands[0].u.val >= nv) {
        return false;
    }
    PirValueId lov = alias ? rv64_canon_val(alias, sp->operands[0].u.val) : sp->operands[0].u.val;
    PirValueId hiv = alias ? rv64_canon_val(alias, ins->operands[1].u.val) : ins->operands[1].u.val;
    PirInstId loiid = c->val_def_inst[lov];
    PirInstId hiiid = c->val_def_inst[hiv];
    if (loiid == PIR_INVALID_ID || hiiid == PIR_INVALID_ID) return false;
    const PirInst *lobc = &c->fn->insts.data[loiid];
    const PirInst *hibc = &c->fn->insts.data[hiiid];
    if (lobc->op != PIR_OP_BITCAST || hibc->op != PIR_OP_BITCAST ||
        lobc->operand_count != 1u || hibc->operand_count != 1u ||
        lobc->operands[0].type.kind != PIR_TYPE_VECTOR ||
        hibc->operands[0].type.kind != PIR_TYPE_VECTOR ||
        pir_vec_bits(lobc->operands[0].type.u.vec) != 64u ||
        pir_vec_bits(hibc->operands[0].type.u.vec) != 64u) {
        return false;
    }
    if (out_lo) *out_lo = lobc->operands[0];
    if (out_hi) *out_hi = hibc->operands[0];
    return true;
}

/* Match RV64 RVV widening multiply-accumulate:
 *   add.<vN x i(2W)>(acc, mul.<vN x i(2W)>(sext(a), sext(b))) -> vwmacc.vv
 *   add.<vN x i(2W)>(acc, mul.<vN x i(2W)>(zext(a), zext(b))) -> vwmaccu.vv
 * Supports v4i32<-v4i16, v8i16<-v8i8, v2i64<-v2i32 (and 256/512-bit equivalents). */
static bool rv64_match_vec_wmacc(const Rv64ISelCtx *c, uint32_t cur_blk, const PirValueId *alias,
                                 const PirInst *inst, bool allow_fused,
                                 PirOperand *out_acc, PirOperand *out_a, PirOperand *out_b,
                                 bool *out_is_signed, bool *out_is_vx, PirInstId *out_mul_iid,
                                 PirInstId *out_ea_iid, PirInstId *out_eb_iid) {
    if (out_is_vx) *out_is_vx = false;
    if (!c->target || c->target->arch != PIR_ARCH_RV64 || c->target->caps.max_simd_bits < 128u) {
        return false;
    }
    if (inst->op != PIR_OP_ADD || inst->operand_count != 2u ||
        inst->ty.kind != PIR_TYPE_VECTOR ||
        (inst->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u ||
        !pir_scalar_is_int(pir_vec_elem_scalar(inst->ty.u.vec))) {
        return false;
    }

    uint32_t nv = c->fn->values.len;
    for (uint32_t side = 0u; side < 2u; ++side) {
        if (inst->operands[side].kind != PIR_OPER_VAL || inst->operands[side].u.val >= nv) continue;
        PirValueId mv = alias ? rv64_canon_val(alias, inst->operands[side].u.val)
                              : inst->operands[side].u.val;
        PirInstId miid = c->val_def_inst[mv];
        if (miid == PIR_INVALID_ID || c->val_def_blk[mv] != cur_blk ||
            c->is_fusion_root[miid] ||
            (allow_fused ? !c->inst_fused[miid] : (c->inst_fused[miid] || c->val_uses[mv] != 1u))) {
            continue;
        }
        const PirInst *ml = &c->fn->insts.data[miid];
        if (!pir_type_eq(ml->ty, inst->ty)) continue;
        if (!rv64_match_vec_wmul(c, alias, ml, out_a, out_b, out_is_signed, out_is_vx,
                                 out_ea_iid, out_eb_iid)) {
            continue;
        }
        if (out_acc)     *out_acc     = inst->operands[1u - side];
        if (out_mul_iid) *out_mul_iid = miid;
        return true;
    }
    return false;
}

/* Decompose ptr_add(ptr_add(base, c1), c2) -> (base_op, total_disp) for RVV strided ld/st. */
static bool rv64_decompose_strided_addr(const Rv64ISelCtx *c, const PirValueId *alias,
                                        PirOperand op, PirOperand *out_base, int64_t *out_disp,
                                        PirInstId *out_pa_iids, uint32_t *out_npa) {
    int64_t disp = 0;
    uint32_t npa = 0u;
    uint32_t nv = c->fn->values.len;
    PirOperand cur = op;
    for (uint32_t hop = 0u; hop < 4u; ++hop) {
        if (cur.kind != PIR_OPER_VAL || cur.u.val >= nv) break;
        PirValueId v = alias ? rv64_canon_val(alias, cur.u.val) : cur.u.val;
        PirInstId di = c->val_def_inst[v];
        if (di == PIR_INVALID_ID) break;
        const PirInst *d = &c->fn->insts.data[di];
        if (d->op == PIR_OP_PTR_ADD && d->operand_count == 2u &&
            !(d->ty.kind == PIR_TYPE_SCALAR && d->ty.u.scalar == PIR_SCALAR_I32)) {
            uint64_t uv = 0u;
            if (rv64_eval_const_u64(c, &d->operands[1], &uv)) {
                int64_t delta = (int64_t)uv;
                if ((delta > 0 && disp > INT64_MAX - delta) ||
                    (delta < 0 && disp < INT64_MIN - delta)) {
                    return false;
                }
                disp += delta;
                if (out_pa_iids && npa < 4u) out_pa_iids[npa++] = di;
                cur = d->operands[0];
                continue;
            }
        }
        break;
    }
    *out_base = cur;
    *out_disp = disp;
    if (out_npa) *out_npa = npa;
    return true;
}

static bool rv64_same_addr_base(const PirValueId *alias, PirOperand a, PirOperand b) {
    if (a.kind != b.kind) return false;
    if (a.kind == PIR_OPER_VAL) {
        PirValueId va = alias ? rv64_canon_val(alias, a.u.val) : a.u.val;
        PirValueId vb = alias ? rv64_canon_val(alias, b.u.val) : b.u.val;
        return va == vb;
    }
    if (a.kind == PIR_OPER_SYM) {
        return !a.u.sym.is_func && !b.u.sym.is_func &&
               a.u.sym.offset == b.u.sym.offset &&
               a.u.sym.name && b.u.sym.name &&
               strcmp(a.u.sym.name, b.u.sym.name) == 0;
    }
    return false;
}

/* Match RV64 RVV strided vector load (vlse8/16/32/64.v):
 *   insert(... insert(splat(load(base+d0)), load(base+d0+S), 1) ..., load(base+d0+(N-1)*S), N-1)
 * with constant stride S != 0 and S != elem_bytes, zero intervening writes/barriers in cur_blk. */
static bool rv64_match_vec_strided_load(const Rv64ISelCtx *c, uint32_t cur_blk,
                                        const PirValueId *alias, PirInstId root_iid,
                                        bool allow_fused, PirOperand *out_base,
                                        int64_t *out_disp0, int64_t *out_stride,
                                        PirInstId *out_fused_iids, uint32_t *out_nfused,
                                        PirInstId *out_ld_ptrs, uint32_t *out_nld_ptrs) {
    if (!c->target || c->target->arch != PIR_ARCH_RV64 || c->target->caps.max_simd_bits < 128u) {
        return false;
    }
    const PirInst *root = &c->fn->insts.data[root_iid];
    if (root->op != PIR_OP_INSERT || root->operand_count != 2u ||
        root->ty.kind != PIR_TYPE_VECTOR) {
        return false;
    }
    PirVecType vt = root->ty.u.vec;
    uint32_t lanes = pir_vec_lanes(vt);
    uint8_t eb = (uint8_t)(pir_scalar_bits(pir_vec_elem_scalar(vt), 8u) / 8u);
    if (lanes < 2u || lanes > 16u || (eb != 1u && eb != 2u && eb != 4u && eb != 8u)) {
        return false;
    }
    if (pir_vec_bits(vt) > c->target->caps.max_simd_bits) return false;

    uint32_t nv = c->fn->values.len;
    PirInstId chain_iids[16];
    PirInstId load_iids[16];
    bool seen_lane[16];
    memset(seen_lane, 0, sizeof(seen_lane));
    uint32_t nf = 0u;

    PirInstId cur_iid = root_iid;
    for (uint32_t step = 0u; step < lanes; ++step) {
        const PirInst *ci = &c->fn->insts.data[cur_iid];
        if (step < lanes - 1u) {
            if (ci->op != PIR_OP_INSERT || ci->operand_count != 2u ||
                !pir_type_eq(ci->ty, root->ty) || ci->imm_u64 >= (uint64_t)lanes) {
                return false;
            }
            uint32_t ln = (uint32_t)ci->imm_u64;
            if (ln == 0u || seen_lane[ln]) return false;
            seen_lane[ln] = true;
            if (step > 0u) {
                PirValueId rv = ci->results[0];
                if (rv == PIR_INVALID_ID || c->val_def_blk[rv] != cur_blk ||
                    c->is_fusion_root[cur_iid] ||
                    (allow_fused ? !c->inst_fused[cur_iid] : (c->inst_fused[cur_iid] || c->val_uses[rv] != 1u))) {
                    return false;
                }
                chain_iids[nf++] = cur_iid;
            }
            if (ci->operands[1].kind != PIR_OPER_VAL || ci->operands[1].u.val >= nv) return false;
            PirValueId ev = alias ? rv64_canon_val(alias, ci->operands[1].u.val) : ci->operands[1].u.val;
            PirInstId li = c->val_def_inst[ev];
            if (li == PIR_INVALID_ID || c->val_def_blk[ev] != cur_blk ||
                c->is_fusion_root[li] ||
                (allow_fused ? !c->inst_fused[li] : (c->inst_fused[li] || c->val_uses[ev] != 1u))) {
                return false;
            }
            load_iids[ln] = li;
            if (ci->operands[0].kind != PIR_OPER_VAL || ci->operands[0].u.val >= nv) return false;
            PirValueId pv = alias ? rv64_canon_val(alias, ci->operands[0].u.val) : ci->operands[0].u.val;
            cur_iid = c->val_def_inst[pv];
            if (cur_iid == PIR_INVALID_ID) return false;
        } else {
            if (ci->op != PIR_OP_SPLAT || ci->operand_count != 1u ||
                !pir_type_eq(ci->ty, root->ty)) {
                return false;
            }
            PirValueId rv = ci->results[0];
            if (rv == PIR_INVALID_ID || c->val_def_blk[rv] != cur_blk ||
                c->is_fusion_root[cur_iid] ||
                (allow_fused ? !c->inst_fused[cur_iid] : (c->inst_fused[cur_iid] || c->val_uses[rv] != 1u))) {
                return false;
            }
            chain_iids[nf++] = cur_iid;
            if (ci->operands[0].kind != PIR_OPER_VAL || ci->operands[0].u.val >= nv) return false;
            PirValueId ev = alias ? rv64_canon_val(alias, ci->operands[0].u.val) : ci->operands[0].u.val;
            PirInstId li = c->val_def_inst[ev];
            if (li == PIR_INVALID_ID || c->val_def_blk[ev] != cur_blk ||
                c->is_fusion_root[li] ||
                (allow_fused ? !c->inst_fused[li] : (c->inst_fused[li] || c->val_uses[ev] != 1u))) {
                return false;
            }
            load_iids[0] = li;
            seen_lane[0] = true;
        }
    }
    for (uint32_t l = 0u; l < lanes; ++l) {
        if (!seen_lane[l]) return false;
    }

    PirType want_el = pir_type_scalar(pir_vec_elem_scalar(vt));
    PirOperand base0;
    int64_t disp0 = 0, stride = 0;
    uint32_t nldp = 0u;
    for (uint32_t l = 0u; l < lanes; ++l) {
        const PirInst *ld = &c->fn->insts.data[load_iids[l]];
        if (ld->op != PIR_OP_LOAD || (ld->flags & PIR_FLAG_VOLATILE) != 0u ||
            !pir_type_eq(ld->ty, want_el) || ld->operand_count < 1u) {
            return false;
        }
        PirOperand b_l;
        int64_t d_l = 0;
        PirInstId pas[4];
        uint32_t npa = 0u;
        if (!rv64_decompose_strided_addr(c, alias, ld->operands[0], &b_l, &d_l, pas, &npa)) {
            return false;
        }
        if (l == 0u) {
            base0 = b_l;
            disp0 = d_l;
        } else {
            if (!rv64_same_addr_base(alias, base0, b_l)) return false;
            if (l == 1u) {
                stride = d_l - disp0;
                if (stride == 0 || stride == (int64_t)eb) return false;
            } else {
                if (d_l - disp0 != (int64_t)l * stride) return false;
            }
        }
        if (out_ld_ptrs && npa > 0u && nldp < 16u) {
            out_ld_ptrs[nldp++] = pas[0]; /* immediate feeding ptr_add of this load */
        }
    }

    /* Ordering/alias safety: no memory write, call, barrier, volatile, or trap between earliest load and root. */
    const PirBlock *blk = &c->fn->blocks.data[cur_blk];
    uint32_t min_pos = UINT32_MAX, root_pos = UINT32_MAX;
    for (uint32_t p = 0u; p < blk->insts.len; ++p) {
        PirInstId pi = blk->insts.data[p];
        if (pi == root_iid) root_pos = p;
        for (uint32_t l = 0u; l < lanes; ++l) {
            if (pi == load_iids[l] && p < min_pos) min_pos = p;
        }
    }
    if (min_pos == UINT32_MAX || root_pos == UINT32_MAX || min_pos >= root_pos) return false;
    for (uint32_t p = min_pos + 1u; p < root_pos; ++p) {
        const PirInst *mid = &c->fn->insts.data[blk->insts.data[p]];
        if (pir_inst_is_dbg(mid)) continue;
        if (mid->op == PIR_OP_STORE || mid->op == PIR_OP_MEMCPY || mid->op == PIR_OP_MEMMOVE ||
            mid->op == PIR_OP_MEMSET || mid->op == PIR_OP_CALL || mid->op == PIR_OP_CALL_INDIRECT ||
            mid->op == PIR_OP_FENCE || mid->op == PIR_OP_STACKRESTORE ||
            (mid->op >= PIR_OP_ATOMIC_LOAD && mid->op <= PIR_OP_ATOMIC_CMPXCHG) ||
            (mid->flags & PIR_FLAG_VOLATILE) != 0u) {
            return false;
        }
    }

    if (out_base)   *out_base   = base0;
    if (out_disp0)  *out_disp0  = disp0;
    if (out_stride) *out_stride = stride;
    if (out_fused_iids && out_nfused) {
        uint32_t cnt = 0u;
        for (uint32_t k = 0u; k < nf; ++k) out_fused_iids[cnt++] = chain_iids[k];
        for (uint32_t l = 0u; l < lanes; ++l) out_fused_iids[cnt++] = load_iids[l];
        *out_nfused = cnt;
    }
    if (out_nld_ptrs) *out_nld_ptrs = nldp;
    return true;
}

/* Match RV64 RVV strided vector store (vsse8/16/32/64.v):
 *   N scalar stores in cur_blk storing extract(vec, 0..N-1) to base + disp0 + k * stride
 *   with constant stride != 0 and stride != elem_bytes, no intervening mem/call/barrier. */
static bool rv64_match_vec_strided_store(const Rv64ISelCtx *c, uint32_t cur_blk,
                                         const PirValueId *alias, PirInstId root_iid,
                                         bool allow_fused, PirOperand *out_vec,
                                         PirOperand *out_base, int64_t *out_disp0,
                                         int64_t *out_stride, PirInstId *out_fused_stores,
                                         uint32_t *out_nfused, PirInstId *out_st_ptrs,
                                         uint32_t *out_nst_ptrs) {
    if (!c->target || c->target->arch != PIR_ARCH_RV64 || c->target->caps.max_simd_bits < 128u) {
        return false;
    }
    const PirInst *root = &c->fn->insts.data[root_iid];
    if (root->op != PIR_OP_STORE || (root->flags & PIR_FLAG_VOLATILE) != 0u ||
        root->ty.kind != PIR_TYPE_SCALAR || root->operand_count < 2u ||
        root->operands[0].kind != PIR_OPER_VAL) {
        return false;
    }
    uint32_t nv = c->fn->values.len;
    if (root->operands[0].u.val >= nv) return false;
    PirValueId ev_last = alias ? rv64_canon_val(alias, root->operands[0].u.val) : root->operands[0].u.val;
    PirInstId ex_last_id = c->val_def_inst[ev_last];
    if (ex_last_id == PIR_INVALID_ID) return false;
    const PirInst *ex_last = &c->fn->insts.data[ex_last_id];
    if (ex_last->op != PIR_OP_EXTRACT || ex_last->operand_count != 1u ||
        ex_last->ty.kind != PIR_TYPE_VECTOR || ex_last->operands[0].kind != PIR_OPER_VAL) {
        return false;
    }
    PirVecType vt = ex_last->ty.u.vec;
    uint32_t lanes = pir_vec_lanes(vt);
    uint8_t eb = (uint8_t)(pir_scalar_bits(pir_vec_elem_scalar(vt), 8u) / 8u);
    if (lanes < 2u || lanes > 16u || (eb != 1u && eb != 2u && eb != 4u && eb != 8u)) return false;
    if (pir_vec_bits(vt) > c->target->caps.max_simd_bits) return false;
    if (ex_last->imm_u64 != (uint64_t)(lanes - 1u)) return false;
    PirValueId vec_v = alias ? rv64_canon_val(alias, ex_last->operands[0].u.val) : ex_last->operands[0].u.val;

    const PirBlock *blk = &c->fn->blocks.data[cur_blk];
    uint32_t root_pos = UINT32_MAX;
    for (uint32_t p = 0u; p < blk->insts.len; ++p) {
        if (blk->insts.data[p] == root_iid) { root_pos = p; break; }
    }
    if (root_pos == UINT32_MAX || root_pos < lanes - 1u) return false;

    /* Scan backward from root_pos to collect the lanes-1 earlier stores from the same vector. */
    PirInstId store_iids[16];
    for (uint32_t l = 0u; l < lanes; ++l) store_iids[l] = PIR_INVALID_ID;
    store_iids[lanes - 1u] = root_iid;
    uint32_t found = 1u;
    uint32_t scan_lim = (root_pos > 64u) ? (root_pos - 64u) : 0u;
    for (uint32_t p = root_pos; p > scan_lim && found < lanes; --p) {
        PirInstId pi = blk->insts.data[p - 1u];
        const PirInst *mid = &c->fn->insts.data[pi];
        if (pir_inst_is_dbg(mid)) continue;
        if (mid->op == PIR_OP_STORE) {
            if ((mid->flags & PIR_FLAG_VOLATILE) != 0u || !pir_type_eq(mid->ty, root->ty) ||
                mid->operand_count < 2u || mid->operands[0].kind != PIR_OPER_VAL ||
                mid->operands[0].u.val >= nv || c->is_fusion_root[pi] ||
                (allow_fused ? !c->inst_fused[pi] : c->inst_fused[pi])) {
                return false;
            }
            PirValueId ev = alias ? rv64_canon_val(alias, mid->operands[0].u.val) : mid->operands[0].u.val;
            PirInstId exi = c->val_def_inst[ev];
            if (exi == PIR_INVALID_ID) return false;
            const PirInst *ex = &c->fn->insts.data[exi];
            if (ex->op != PIR_OP_EXTRACT || ex->operand_count != 1u ||
                !pir_type_eq(ex->ty, ex_last->ty) || ex->operands[0].kind != PIR_OPER_VAL) {
                return false;
            }
            PirValueId vv = alias ? rv64_canon_val(alias, ex->operands[0].u.val) : ex->operands[0].u.val;
            uint32_t ln = (uint32_t)ex->imm_u64;
            if (vv != vec_v || ln >= lanes || store_iids[ln] != PIR_INVALID_ID) return false;
            store_iids[ln] = pi;
            found++;
        } else if (mid->op == PIR_OP_LOAD || mid->op == PIR_OP_MEMCPY || mid->op == PIR_OP_MEMMOVE ||
                   mid->op == PIR_OP_MEMSET || mid->op == PIR_OP_CALL || mid->op == PIR_OP_CALL_INDIRECT ||
                   mid->op == PIR_OP_FENCE || mid->op == PIR_OP_STACKRESTORE ||
                   (mid->op >= PIR_OP_ATOMIC_LOAD && mid->op <= PIR_OP_ATOMIC_CMPXCHG) ||
                   (mid->flags & PIR_FLAG_VOLATILE) != 0u) {
            return false;
        }
    }
    if (found != lanes) return false;

    PirOperand base0;
    int64_t disp0 = 0, stride = 0;
    uint32_t nstp = 0u;
    for (uint32_t l = 0u; l < lanes; ++l) {
        const PirInst *st = &c->fn->insts.data[store_iids[l]];
        PirOperand b_l;
        int64_t d_l = 0;
        PirInstId pas[4];
        uint32_t npa = 0u;
        if (!rv64_decompose_strided_addr(c, alias, st->operands[1], &b_l, &d_l, pas, &npa)) {
            return false;
        }
        if (l == 0u) {
            base0 = b_l;
            disp0 = d_l;
        } else {
            if (!rv64_same_addr_base(alias, base0, b_l)) return false;
            if (l == 1u) {
                stride = d_l - disp0;
                if (stride == 0 || stride == (int64_t)eb) return false;
            } else {
                if (d_l - disp0 != (int64_t)l * stride) return false;
            }
        }
        if (out_st_ptrs && npa > 0u && nstp < 16u) {
            out_st_ptrs[nstp++] = pas[0];
        }
    }

    if (out_vec)    *out_vec    = ex_last->operands[0];
    if (out_base)   *out_base   = base0;
    if (out_disp0)  *out_disp0  = disp0;
    if (out_stride) *out_stride = stride;
    if (out_fused_stores && out_nfused) {
        for (uint32_t l = 0u; l < lanes - 1u; ++l) out_fused_stores[l] = store_iids[l];
        *out_nfused = lanes - 1u;
    }
    if (out_nst_ptrs) *out_nst_ptrs = nstp;
    return true;
}

static bool rv64_vec_splat_const_i64(const Rv64ISelCtx *c, const PirValueId *alias,
                                     PirOperand op, int64_t *out_val) {
    if (op.kind != PIR_OPER_VAL || op.u.val >= c->fn->values.len) return false;
    PirValueId v = alias ? rv64_canon_val(alias, op.u.val) : op.u.val;
    PirInstId di = c->val_def_inst[v];
    if (di == PIR_INVALID_ID) return false;
    const PirInst *d = &c->fn->insts.data[di];
    if (d->op != PIR_OP_SPLAT || d->operand_count != 1u || d->ty.kind != PIR_TYPE_VECTOR) return false;
    uint64_t cv = 0u;
    if (!rv64_eval_const_u64(c, &d->operands[0], &cv)) return false;
    if (out_val) *out_val = (int64_t)cv;
    return true;
}

static bool rv64_same_vec_op_or_const_splat(const Rv64ISelCtx *c, const PirValueId *alias,
                                            PirOperand a, PirOperand b) {
    if (a.kind != PIR_OPER_VAL || b.kind != PIR_OPER_VAL ||
        a.u.val >= c->fn->values.len || b.u.val >= c->fn->values.len) {
        return false;
    }
    PirValueId va = alias ? rv64_canon_val(alias, a.u.val) : a.u.val;
    PirValueId vb = alias ? rv64_canon_val(alias, b.u.val) : b.u.val;
    if (va == vb) return true;
    int64_t ca = 0, cb = 0;
    return rv64_vec_splat_const_i64(c, alias, a, &ca) &&
           rv64_vec_splat_const_i64(c, alias, b, &cb) && ca == cb;
}

static PirValueId rv64_peel_copy(const Rv64ISelCtx *c, PirValueId v) {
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

/* Match RV64 scalar conditional negate SELECT:
 *   select(cond, -v, v)  or  select(cond, v, -v)
 *   select(cond, sext(trunc_W(-v)), sext(trunc_W(v)))  (or swapped, W in {1, 2})
 * Collapses 12-insn branchless + duplicate slli/srai into 2-4 insns (b<inv> + subw [+ 1 sext]). */
static bool rv64_match_cneg_select(const Rv64ISelCtx *c, uint32_t blk_id,
                                   const PirValueId *alias, const PirInst *sel,
                                   bool check_uses,
                                   PirValueId *out_base_v, bool *out_neg_on_true,
                                   uint8_t *out_ext_w, PirInstId out_fused_iids[5],
                                   uint32_t *out_nfused) {
    if (!c->target || c->target->arch != PIR_ARCH_RV64) return false;
    if (sel->op != PIR_OP_SELECT || sel->ty.kind != PIR_TYPE_SCALAR ||
        pir_isel_is_fp_type(sel->ty) || sel->operand_count != 3u) return false;
    uint8_t sw = rv64_val_width(sel->ty);
    if (sw != 4u && sw != 8u) return false;
    if (sel->operands[1].kind != PIR_OPER_VAL || sel->operands[2].kind != PIR_OPER_VAL) return false;
    uint32_t nv = c->fn->values.len;
    if (sel->operands[1].u.val >= nv || sel->operands[2].u.val >= nv) return false;

    PirValueId tv = alias ? rv64_canon_val(alias, sel->operands[1].u.val) : rv64_peel_copy(c, sel->operands[1].u.val);
    PirValueId fv = alias ? rv64_canon_val(alias, sel->operands[2].u.val) : rv64_peel_copy(c, sel->operands[2].u.val);
    if (tv == fv) return false;

    PirInstId fused[5];
    uint32_t nf = 0u;
    uint8_t ext_w = 0u;

    /* Optional symmetric sext(trunc_W(x)) unwrap on both arms. */
    PirInstId tiid = c->val_def_inst[tv];
    PirInstId fiid = c->val_def_inst[fv];
    if (tiid != PIR_INVALID_ID && fiid != PIR_INVALID_ID &&
        c->val_def_blk[tv] == blk_id && c->val_def_blk[fv] == blk_id) {
        const PirInst *ti = &c->fn->insts.data[tiid];
        const PirInst *fi = &c->fn->insts.data[fiid];
        if (ti->op == PIR_OP_SEXT && fi->op == PIR_OP_SEXT &&
            ti->operand_count == 1u && fi->operand_count == 1u &&
            ti->operands[0].kind == PIR_OPER_VAL && fi->operands[0].kind == PIR_OPER_VAL &&
            rv64_val_width(ti->operands[0].type) == rv64_val_width(fi->operands[0].type)) {
            uint8_t tw = rv64_val_width(ti->operands[0].type);
            if ((tw == 1u || tw == 2u) &&
                (!check_uses || (c->val_uses[tv] == 1u && c->val_uses[fv] == 1u &&
                                 !c->inst_fused[tiid] && !c->inst_fused[fiid] &&
                                 !c->is_fusion_root[tiid] && !c->is_fusion_root[fiid]))) {
                PirValueId t0 = alias ? rv64_canon_val(alias, ti->operands[0].u.val) : rv64_peel_copy(c, ti->operands[0].u.val);
                PirValueId f0 = alias ? rv64_canon_val(alias, fi->operands[0].u.val) : rv64_peel_copy(c, fi->operands[0].u.val);
                PirInstId t0i = c->val_def_inst[t0];
                PirInstId f0i = c->val_def_inst[f0];
                if (t0i != PIR_INVALID_ID && f0i != PIR_INVALID_ID &&
                    c->val_def_blk[t0] == blk_id && c->val_def_blk[f0] == blk_id &&
                    c->fn->insts.data[t0i].op == PIR_OP_TRUNC &&
                    c->fn->insts.data[f0i].op == PIR_OP_TRUNC &&
                    c->fn->insts.data[t0i].operands[0].kind == PIR_OPER_VAL &&
                    c->fn->insts.data[f0i].operands[0].kind == PIR_OPER_VAL &&
                    rv64_val_width(c->fn->insts.data[t0i].operands[0].type) == sw &&
                    rv64_val_width(c->fn->insts.data[f0i].operands[0].type) == sw &&
                    (!check_uses || (c->val_uses[t0] == 1u && c->val_uses[f0] == 1u &&
                                     !c->inst_fused[t0i] && !c->inst_fused[f0i] &&
                                     !c->is_fusion_root[t0i] && !c->is_fusion_root[f0i]))) {
                    fused[nf++] = tiid;
                    fused[nf++] = fiid;
                    fused[nf++] = t0i;
                    fused[nf++] = f0i;
                    ext_w = tw;
                    tv = alias ? rv64_canon_val(alias, c->fn->insts.data[t0i].operands[0].u.val)
                               : rv64_peel_copy(c, c->fn->insts.data[t0i].operands[0].u.val);
                    fv = alias ? rv64_canon_val(alias, c->fn->insts.data[f0i].operands[0].u.val)
                               : rv64_peel_copy(c, c->fn->insts.data[f0i].operands[0].u.val);
                }
            }
        }
    }

    /* Check tv == sub(0, fv) or fv == sub(0, tv). */
    for (uint32_t side = 0u; side < 2u; ++side) {
        PirValueId neg_v  = (side == 0u) ? tv : fv;
        PirValueId base_v = (side == 0u) ? fv : tv;
        PirInstId niid = c->val_def_inst[neg_v];
        if (niid == PIR_INVALID_ID || c->val_def_blk[neg_v] != blk_id) continue;
        if (check_uses && (c->val_uses[neg_v] != 1u || c->inst_fused[niid] || c->is_fusion_root[niid])) {
            continue;
        }
        const PirInst *ni = &c->fn->insts.data[niid];
        uint64_t z0 = 0u;
        if (ni->op == PIR_OP_SUB && (ni->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) == 0u &&
            rv64_val_width(ni->ty) == sw &&
            rv64_eval_const_u64(c, &ni->operands[0], &z0) && z0 == 0u &&
            ni->operands[1].kind == PIR_OPER_VAL && ni->operands[1].u.val < nv) {
            PirValueId nsrc = alias ? rv64_canon_val(alias, ni->operands[1].u.val)
                                    : rv64_peel_copy(c, ni->operands[1].u.val);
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

/* Match RV64 scalar fused CMP + short-branch CMOV: select(cmp(a, b), tv, fv).
 * Mirrors RV32's battle-tested CMOV heuristic (2-3 insns, 0 extra temp regs vs 6-insn xor/and/sub). */
static bool rv64_match_cmp_select(const Rv64ISelCtx *c, uint32_t blk_id,
                                  const PirValueId *alias, const PirInst *sel,
                                  PirInstId *out_cmp, bool *out_swap) {
    if (!c->target || c->target->arch != PIR_ARCH_RV64) return false;
    if (sel->op != PIR_OP_SELECT || sel->ty.kind != PIR_TYPE_SCALAR ||
        pir_isel_is_fp_type(sel->ty) || sel->operand_count != 3u) return false;
    if (sel->operands[0].kind != PIR_OPER_VAL || sel->operands[0].u.val >= c->fn->values.len) return false;
    PirValueId cv = alias ? rv64_canon_val(alias, sel->operands[0].u.val) : sel->operands[0].u.val;
    PirInstId ciid = c->val_def_inst[cv];
    if (ciid == PIR_INVALID_ID || c->val_def_blk[cv] != blk_id) return false;
    if (c->val_uses[cv] != 1u || c->inst_fused[ciid] || c->is_fusion_root[ciid]) return false;
    const PirInst *cmp = &c->fn->insts.data[ciid];
    if (cmp->op < PIR_OP_CMP_EQ || cmp->op > PIR_OP_CMP_GE_U ||
        cmp->ty.kind != PIR_TYPE_SCALAR || cmp->operand_count != 2u) return false;

    uint64_t tv_imm = 0u, fv_imm = 0u;
    bool tv_c = rv64_eval_const_u64(c, &sel->operands[1], &tv_imm);
    bool fv_c = rv64_eval_const_u64(c, &sel->operands[2], &fv_imm);
    if ((fv_c && fv_imm == 0u) || (tv_c && tv_imm == 0u)) return false;

    bool swap = false;
    if (tv_c && !fv_c) {
        swap = false;
    } else if (fv_c && !tv_c) {
        swap = true;
    } else if (tv_c && fv_c) {
        swap = false;
    } else if (rv64_op_is_zero_int(&cmp->operands[0]) || rv64_op_is_zero_int(&cmp->operands[1])) {
        swap = false;
    } else {
        uint32_t nv = c->fn->values.len;
        PirValueId c0 = (cmp->operands[0].kind == PIR_OPER_VAL && cmp->operands[0].u.val < nv)
                        ? (alias ? rv64_canon_val(alias, cmp->operands[0].u.val) : cmp->operands[0].u.val)
                        : PIR_INVALID_ID;
        PirValueId c1 = (cmp->operands[1].kind == PIR_OPER_VAL && cmp->operands[1].u.val < nv)
                        ? (alias ? rv64_canon_val(alias, cmp->operands[1].u.val) : cmp->operands[1].u.val)
                        : PIR_INVALID_ID;
        PirValueId tv = (sel->operands[1].kind == PIR_OPER_VAL && sel->operands[1].u.val < nv)
                        ? (alias ? rv64_canon_val(alias, sel->operands[1].u.val) : sel->operands[1].u.val)
                        : PIR_INVALID_ID;
        PirValueId fv = (sel->operands[2].kind == PIR_OPER_VAL && sel->operands[2].u.val < nv)
                        ? (alias ? rv64_canon_val(alias, sel->operands[2].u.val) : sel->operands[2].u.val)
                        : PIR_INVALID_ID;
        if (tv != PIR_INVALID_ID && (tv == c0 || tv == c1)) {
            swap = false;
        } else if (fv != PIR_INVALID_ID && (fv == c0 || fv == c1)) {
            swap = true;
        } else {
            /* General select(cmp(a, b), tv, fv) with non-zero arms:
             * 3-insn fused b<inv_cc> + mv beats 6-7-insn slt+xori+sub+xor+and+xor
             * and eliminates 3 temporary GP registers of pressure on RV64. */
            swap = false;
        }
    }
    if (out_cmp)  *out_cmp  = ciid;
    if (out_swap) *out_swap = swap;
    return true;
}

/* Match RV64 RVV vector integer min/max or fused cmp+select:
 *   select.<vN x iW>(cmp(a, b), tv, fv)
 * Returns kind: 1=vmin, 2=vmax, 3=vminu, 4=vmaxu, 5=vmerge.vvm (general cmp+select). */
static uint32_t rv64_match_vec_select_cmp(const Rv64ISelCtx *c, uint32_t cur_blk,
                                          const PirValueId *alias, const PirInst *inst,
                                          bool allow_fused, PirInstId *out_cmp_iid,
                                          PirOperand *out_a, PirOperand *out_b,
                                          MCond *out_cc) {
    if (!c->target || c->target->arch != PIR_ARCH_RV64 || c->target->caps.max_simd_bits < 128u) {
        return 0u;
    }
    if (inst->op != PIR_OP_SELECT || inst->operand_count != 3u ||
        inst->ty.kind != PIR_TYPE_VECTOR ||
        pir_vec_bits(inst->ty.u.vec) > c->target->caps.max_simd_bits ||
        inst->operands[0].kind != PIR_OPER_VAL) {
        return 0u;
    }
    uint32_t nv = c->fn->values.len;
    if (inst->operands[0].u.val >= nv) return 0u;
    PirValueId cv = alias ? rv64_canon_val(alias, inst->operands[0].u.val) : inst->operands[0].u.val;
    PirInstId ciid = c->val_def_inst[cv];
    if (ciid == PIR_INVALID_ID || c->val_def_blk[cv] != cur_blk || c->is_fusion_root[ciid] ||
        (allow_fused ? !c->inst_fused[ciid] : (c->inst_fused[ciid] || c->val_uses[cv] != 1u))) {
        return 0u;
    }
    const PirInst *cmp = &c->fn->insts.data[ciid];
    if (cmp->op < PIR_OP_CMP_EQ || cmp->op > PIR_OP_CMP_GE_U || cmp->operand_count != 2u ||
        cmp->ty.kind != PIR_TYPE_VECTOR) {
        return 0u;
    }
    MVecArr darr = pir_isel_vec_to_arr(inst->ty.u.vec);
    MVecArr carr = pir_isel_vec_to_arr(cmp->ty.u.vec);
    if (pir_isel_vec_arr_lanes(darr) != pir_isel_vec_arr_lanes(carr) ||
        pir_isel_vec_arr_elem_bytes(darr) != pir_isel_vec_arr_elem_bytes(carr)) {
        return 0u;
    }
    if (out_cmp_iid) *out_cmp_iid = ciid;
    if (out_a)       *out_a       = cmp->operands[0];
    if (out_b)       *out_b       = cmp->operands[1];
    if (out_cc)      *out_cc      = pir_isel_icmp_to_mcond(cmp->op);

    /* Check if select(cmp(a, b), tv, fv) is integer vmin / vmax / vminu / vmaxu! */
    if (pir_scalar_is_int(pir_vec_elem_scalar(inst->ty.u.vec))) {
        PirOperand ca = cmp->operands[0];
        PirOperand cb = cmp->operands[1];
        PirOperand tv = inst->operands[1];
        PirOperand fv = inst->operands[2];
        bool tv_a = rv64_same_vec_op_or_const_splat(c, alias, ca, tv);
        bool fv_b = rv64_same_vec_op_or_const_splat(c, alias, cb, fv);
        bool tv_b = rv64_same_vec_op_or_const_splat(c, alias, cb, tv);
        bool fv_a = rv64_same_vec_op_or_const_splat(c, alias, ca, fv);
        if (tv_a && fv_b) {
            if (cmp->op == PIR_OP_CMP_LT_S || cmp->op == PIR_OP_CMP_LE_S) return 1u; /* vmin */
            if (cmp->op == PIR_OP_CMP_GT_S || cmp->op == PIR_OP_CMP_GE_S) return 2u; /* vmax */
            if (cmp->op == PIR_OP_CMP_LT_U || cmp->op == PIR_OP_CMP_LE_U) return 3u; /* vminu */
            if (cmp->op == PIR_OP_CMP_GT_U || cmp->op == PIR_OP_CMP_GE_U) return 4u; /* vmaxu */
        } else if (tv_b && fv_a) {
            if (cmp->op == PIR_OP_CMP_GT_S || cmp->op == PIR_OP_CMP_GE_S) return 1u; /* vmin */
            if (cmp->op == PIR_OP_CMP_LT_S || cmp->op == PIR_OP_CMP_LE_S) return 2u; /* vmax */
            if (cmp->op == PIR_OP_CMP_GT_U || cmp->op == PIR_OP_CMP_GE_U) return 3u; /* vminu */
            if (cmp->op == PIR_OP_CMP_LT_U || cmp->op == PIR_OP_CMP_LE_U) return 4u; /* vmaxu */
        }
        /* Nested clamp pattern (e.g. ReLU6 [c_lo, c_hi]):
         *   m = vmin(x, c_hi); select(x < c_lo, c_lo, m) -> vmax(m, c_lo) when c_lo <= c_hi.
         *   m = vmax(x, c_lo); select(x > c_hi, c_hi, m) -> vmin(m, c_hi) when c_lo <= c_hi. */
        int64_t c_bound = 0;
        if (tv_b && fv.kind == PIR_OPER_VAL && fv.u.val < nv &&
            rv64_vec_splat_const_i64(c, alias, cb, &c_bound)) {
            PirValueId fv_v = alias ? rv64_canon_val(alias, fv.u.val) : fv.u.val;
            PirInstId fiid  = c->val_def_inst[fv_v];
            if (fiid != PIR_INVALID_ID && c->val_def_blk[fv_v] == cur_blk &&
                c->fn->insts.data[fiid].op == PIR_OP_SELECT) {
                const PirInst *fsel = &c->fn->insts.data[fiid];
                if (fsel->operand_count == 3u && fsel->operands[0].kind == PIR_OPER_VAL &&
                    fsel->operands[0].u.val < nv) {
                    PirValueId fcv = alias ? rv64_canon_val(alias, fsel->operands[0].u.val)
                                           : fsel->operands[0].u.val;
                    PirInstId fci = c->val_def_inst[fcv];
                    if (fci != PIR_INVALID_ID) {
                        const PirInst *fcmp = &c->fn->insts.data[fci];
                        int64_t c_other = 0;
                        if (fcmp->operand_count == 2u &&
                            rv64_same_vec_op_or_const_splat(c, alias, fcmp->operands[0], ca) &&
                            rv64_vec_splat_const_i64(c, alias, fcmp->operands[1], &c_other) &&
                            rv64_same_vec_op_or_const_splat(c, alias, fsel->operands[1], fcmp->operands[1]) &&
                            rv64_same_vec_op_or_const_splat(c, alias, fsel->operands[2], ca)) {
                            if ((cmp->op == PIR_OP_CMP_LT_S || cmp->op == PIR_OP_CMP_LE_S) &&
                                (fcmp->op == PIR_OP_CMP_GT_S || fcmp->op == PIR_OP_CMP_GE_S) &&
                                c_bound <= c_other) {
                                if (out_a) *out_a = fv;
                                if (out_b) *out_b = cb;
                                return 2u; /* vmax(vmin(x, c_hi), c_lo) */
                            }
                            if ((cmp->op == PIR_OP_CMP_GT_S || cmp->op == PIR_OP_CMP_GE_S) &&
                                (fcmp->op == PIR_OP_CMP_LT_S || fcmp->op == PIR_OP_CMP_LE_S) &&
                                c_other <= c_bound) {
                                if (out_a) *out_a = fv;
                                if (out_b) *out_b = cb;
                                return 1u; /* vmin(vmax(x, c_lo), c_hi) */
                            }
                        }
                    }
                }
            }
        }
    }
    return 5u; /* general fused cmp + vmerge.vvm */
}

/* Match RV64 RVV widening add:
 *   kind 2: add.<vN x i(2W)>(sext/zext(a), sext/zext(b)) -> vwadd.vv / vwaddu.vv
 *   kind 3: add.<vN x i(2W)>(wide_acc, sext/zext(b))     -> vwadd.wv / vwaddu.wv */
static bool rv64_match_vec_wadd(const Rv64ISelCtx *c, const PirValueId *alias,
                                const PirInst *inst, uint32_t *out_kind,
                                PirOperand *out_op0, PirOperand *out_op1,
                                bool *out_is_signed) {
    if (!c->target || c->target->arch != PIR_ARCH_RV64 || c->target->caps.max_simd_bits < 128u) {
        return false;
    }
    if (inst->op != PIR_OP_ADD || inst->operand_count != 2u ||
        inst->ty.kind != PIR_TYPE_VECTOR ||
        (inst->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u ||
        !pir_scalar_is_int(pir_vec_elem_scalar(inst->ty.u.vec))) {
        return false;
    }
    MVecArr darr = pir_isel_vec_to_arr(inst->ty.u.vec);
    uint8_t d_eb = pir_isel_vec_arr_elem_bytes(darr);
    uint8_t d_ln = pir_isel_vec_arr_lanes(darr);
    uint8_t d_mb = pir_isel_vec_arr_mem_bytes(darr);
    if (d_eb != 2u && d_eb != 4u && d_eb != 8u) return false;
    if ((uint32_t)d_mb * 8u > c->target->caps.max_simd_bits) return false;

    uint32_t nv = c->fn->values.len;
    bool ext_ok[2] = { false, false };
    bool ext_s[2]  = { false, false };
    PirOperand ext_src[2];
    memset(ext_src, 0, sizeof(ext_src));
    for (uint32_t side = 0u; side < 2u; ++side) {
        if (inst->operands[side].kind != PIR_OPER_VAL || inst->operands[side].u.val >= nv) continue;
        PirValueId ev = alias ? rv64_canon_val(alias, inst->operands[side].u.val)
                              : inst->operands[side].u.val;
        PirInstId ei = c->val_def_inst[ev];
        if (ei == PIR_INVALID_ID) continue;
        const PirInst *e = &c->fn->insts.data[ei];
        if ((e->op != PIR_OP_SEXT && e->op != PIR_OP_ZEXT) || e->operand_count != 1u ||
            e->operands[0].type.kind != PIR_TYPE_VECTOR) {
            continue;
        }
        MVecArr sarr = pir_isel_vec_to_arr(e->operands[0].type.u.vec);
        if (pir_isel_vec_arr_lanes(sarr) == d_ln &&
            pir_isel_vec_arr_elem_bytes(sarr) * 2u == d_eb &&
            (uint32_t)pir_isel_vec_arr_mem_bytes(sarr) * 16u <= c->target->caps.max_simd_bits) {
            ext_ok[side]  = true;
            ext_s[side]   = (e->op == PIR_OP_SEXT);
            ext_src[side] = e->operands[0];
        }
    }
    if (ext_ok[0] && ext_ok[1] && ext_s[0] == ext_s[1]) {
        if (out_kind)      *out_kind      = 2u; /* vwadd.vv / vwaddu.vv */
        if (out_op0)       *out_op0       = ext_src[0];
        if (out_op1)       *out_op1       = ext_src[1];
        if (out_is_signed) *out_is_signed = ext_s[0];
        return true;
    }
    if (ext_ok[0] || ext_ok[1]) {
        uint32_t ns = ext_ok[1] ? 1u : 0u;
        uint32_t ws = 1u - ns;
        /* Avoid turning add(zero, sext(x)) into vwadd.wv when plain vsext.vf2 is better. */
        if (rv64_is_vec_zero_splat(c, alias, &inst->operands[ws])) return false;
        if (out_kind)      *out_kind      = 3u; /* vwadd.wv / vwaddu.wv */
        if (out_op0)       *out_op0       = inst->operands[ws]; /* wide vs2 */
        if (out_op1)       *out_op1       = ext_src[ns];        /* narrow vs1 */
        if (out_is_signed) *out_is_signed = ext_s[ns];
        return true;
    }
    return false;
}

typedef struct {
    bool       is_imm;            /* true -> .vi with imm_val; false -> .vx */
    bool       is_zero;           /* true -> use RV32_ZERO as GP rs1 in .vx */
    bool       large_const_fused; /* true -> single-use same-blk large const splat */
    int64_t    imm_val;           /* simm5 (-16..15) or uimm5 (0..31) */
    PirOperand scalar_op;         /* GP scalar operand for .vx (when !is_imm && !is_zero) */
    PirInstId  splat_iid;         /* defining SPLAT / CONST inst id */
} Rv64VecScalarMatch;

static int64_t rv64_sext_elem_bits(uint64_t raw, uint8_t eb) {
    if (eb == 1u) return (int64_t)(int8_t)raw;
    if (eb == 2u) return (int64_t)(int16_t)raw;
    if (eb == 4u) return (int64_t)(int32_t)raw;
    return (int64_t)raw;
}

/* Match a vector operand defined by PIR_OP_SPLAT or integer PIR_OP_CONST that can be
 * lowered directly to an RVV .vi immediate, .vx zero, or .vx GP scalar operand. */
static bool rv64_match_vec_scalar_operand(const Rv64ISelCtx *c, uint32_t cur_blk,
                                          const PirValueId *alias, PirOperand op,
                                          uint8_t eb, bool allow_simm5, bool allow_uimm5,
                                          bool sub_neg_imm5, bool allow_fused,
                                          Rv64VecScalarMatch *out) {
    if (op.kind != PIR_OPER_VAL || op.type.kind != PIR_TYPE_VECTOR ||
        op.u.val >= c->fn->values.len) {
        return false;
    }
    PirValueId v = alias ? rv64_canon_val(alias, op.u.val) : op.u.val;
    PirInstId di = c->val_def_inst[v];
    if (di == PIR_INVALID_ID || c->is_fusion_root[di]) return false;
    const PirInst *d = &c->fn->insts.data[di];
    if (d->ty.kind != PIR_TYPE_VECTOR) return false;
    PirScalarType el = pir_vec_elem_scalar(d->ty.u.vec);
    if (!pir_scalar_is_int(el)) return false;

    bool is_splat = (d->op == PIR_OP_SPLAT && d->operand_count == 1u);
    bool is_const = (d->op == PIR_OP_CONST && d->operand_count == 1u &&
                     d->operands[0].kind == PIR_OPER_IMM_INT);
    if (!is_splat && !is_const) return false;

    PirOperand sop = d->operands[0];
    if (is_const) sop.type = pir_type_scalar(el);

    Rv64VecScalarMatch m;
    memset(&m, 0, sizeof(m));
    m.splat_iid = di;

    uint64_t raw = 0u;
    if (rv64_eval_const_u64(c, &sop, &raw)) {
        int64_t sv = rv64_sext_elem_bits(raw, eb);
        if (allow_uimm5) {
            uint64_t sh = raw & ((uint64_t)eb * 8u - 1u);
            if (sh <= 31u) {
                m.is_imm  = true;
                m.imm_val = (int64_t)sh;
                if (out) *out = m;
                return true;
            }
        }
        if (allow_simm5 && sv >= -16 && sv <= 15) {
            m.is_imm  = true;
            m.imm_val = sv;
            if (out) *out = m;
            return true;
        }
        if (sub_neg_imm5) {
            int64_t nsv = rv64_sext_elem_bits(UINT64_C(0) - raw, eb);
            if (nsv >= -16 && nsv <= 15) {
                m.is_imm  = true;
                m.imm_val = nsv;
                if (out) *out = m;
                return true;
            }
        }
        if (sv == 0) {
            m.is_zero = true;
            if (out) *out = m;
            return true;
        }
        /* Large non-zero constant: only fold into .vx if defined in the same block with 1 use
         * so we never sink `li` from a LICM-hoisted preheader splat into a loop body. */
        if (c->val_def_blk[v] != cur_blk) return false;
        if (allow_fused ? !c->inst_fused[di] : (c->inst_fused[di] || c->val_uses[v] != 1u)) {
            return false;
        }
        m.large_const_fused = true;
        m.scalar_op         = sop;
        if (out) *out = m;
        return true;
    }

    if (sop.kind == PIR_OPER_VAL) {
        m.scalar_op = sop;
        if (out) *out = m;
        return true;
    }
    return false;
}

/* Match RV64 RVV single-width integer multiply-accumulate:
 *   add.<vN x iW>(acc, mul.<vN x iW>(a, b)) -> vmacc.vv / vmacc.vx */
static bool rv64_match_vec_imacc(const Rv64ISelCtx *c, uint32_t cur_blk,
                                 const PirValueId *alias, const PirInst *inst,
                                 bool allow_fused, PirOperand *out_acc,
                                 PirOperand *out_vec, PirOperand *out_other,
                                 bool *out_is_vx, Rv64VecScalarMatch *out_vx,
                                 PirInstId *out_mul_iid) {
    if (out_is_vx) *out_is_vx = false;
    if (!c->target || c->target->arch != PIR_ARCH_RV64 || c->target->caps.max_simd_bits < 128u) {
        return false;
    }
    if (inst->op != PIR_OP_ADD || inst->operand_count != 2u ||
        inst->ty.kind != PIR_TYPE_VECTOR ||
        (inst->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u ||
        !pir_scalar_is_int(pir_vec_elem_scalar(inst->ty.u.vec)) ||
        pir_vec_bits(inst->ty.u.vec) > c->target->caps.max_simd_bits) {
        return false;
    }
    uint8_t eb = pir_isel_vec_arr_elem_bytes(pir_isel_vec_to_arr(inst->ty.u.vec));
    uint32_t nv = c->fn->values.len;
    for (uint32_t side = 0u; side < 2u; ++side) {
        if (inst->operands[side].kind != PIR_OPER_VAL || inst->operands[side].u.val >= nv) continue;
        PirOperand acc = inst->operands[1u - side];
        if (rv64_is_vec_zero_splat(c, alias, &acc)) continue;
        PirValueId mv = alias ? rv64_canon_val(alias, inst->operands[side].u.val)
                              : inst->operands[side].u.val;
        PirInstId miid = c->val_def_inst[mv];
        if (miid == PIR_INVALID_ID || c->val_def_blk[mv] != cur_blk ||
            c->is_fusion_root[miid] ||
            (allow_fused ? !c->inst_fused[miid] : (c->inst_fused[miid] || c->val_uses[mv] != 1u))) {
            continue;
        }
        const PirInst *ml = &c->fn->insts.data[miid];
        if (ml->op != PIR_OP_MUL || ml->operand_count != 2u || !pir_type_eq(ml->ty, inst->ty) ||
            (ml->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) {
            continue;
        }
        Rv64VecScalarMatch sm;
        if (rv64_match_vec_scalar_operand(c, cur_blk, alias, ml->operands[1], eb,
                                          false, false, false, allow_fused, &sm)) {
            if (out_acc)     *out_acc     = acc;
            if (out_vec)     *out_vec     = ml->operands[0];
            if (out_is_vx)   *out_is_vx   = true;
            if (out_vx)      *out_vx      = sm;
            if (out_mul_iid) *out_mul_iid = miid;
            return true;
        }
        if (rv64_match_vec_scalar_operand(c, cur_blk, alias, ml->operands[0], eb,
                                          false, false, false, allow_fused, &sm)) {
            if (out_acc)     *out_acc     = acc;
            if (out_vec)     *out_vec     = ml->operands[1];
            if (out_is_vx)   *out_is_vx   = true;
            if (out_vx)      *out_vx      = sm;
            if (out_mul_iid) *out_mul_iid = miid;
            return true;
        }
        if (out_acc)     *out_acc     = acc;
        if (out_vec)     *out_vec     = ml->operands[0];
        if (out_other)   *out_other   = ml->operands[1];
        if (out_is_vx)   *out_is_vx   = false;
        if (out_mul_iid) *out_mul_iid = miid;
        return true;
    }
    return false;
}

/* Match RV64 RVV .vx / .vi vector-scalar and vector-immediate integer binary ops. */
static bool rv64_match_vec_int_vx_vi(const Rv64ISelCtx *c, uint32_t cur_blk,
                                     const PirValueId *alias, const PirInst *inst,
                                     bool allow_fused, MOpcode *out_mop, uint32_t *out_aux_id,
                                     PirOperand *out_vec_op, Rv64VecScalarMatch *out_sm) {
    if (!c->target || c->target->arch != PIR_ARCH_RV64 || c->target->caps.max_simd_bits < 128u) {
        return false;
    }
    if (inst->operand_count != 2u || inst->ty.kind != PIR_TYPE_VECTOR ||
        (inst->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U | PIR_FLAG_TRAP)) != 0u ||
        !pir_scalar_is_int(pir_vec_elem_scalar(inst->ty.u.vec)) ||
        pir_vec_bits(inst->ty.u.vec) > c->target->caps.max_simd_bits) {
        return false;
    }
    uint8_t eb = pir_isel_vec_arr_elem_bytes(pir_isel_vec_to_arr(inst->ty.u.vec));
    Rv64VecScalarMatch sm;
    MOpcode mop = MI_NOP;
    bool comm = false;
    bool allow_simm5 = false;
    bool allow_uimm5 = false;

    switch ((unsigned)inst->op) {
        case PIR_OP_ADD: mop = MI_VEC_ADD; comm = true;  allow_simm5 = true;  break;
        case PIR_OP_MUL: mop = MI_VEC_MUL; comm = true;  allow_simm5 = false; break;
        case PIR_OP_AND: mop = MI_VEC_AND; comm = true;  allow_simm5 = true;  break;
        case PIR_OP_OR:  mop = MI_VEC_OR;  comm = true;  allow_simm5 = true;  break;
        case PIR_OP_XOR: mop = MI_VEC_XOR; comm = true;  allow_simm5 = true;  break;
        case PIR_OP_SHL: mop = MI_VEC_SHL; comm = false; allow_uimm5 = true;  break;
        case PIR_OP_SHR: mop = MI_VEC_SHR; comm = false; allow_uimm5 = true;  break;
        case PIR_OP_SAR: mop = MI_VEC_SAR; comm = false; allow_uimm5 = true;  break;
        case PIR_OP_SUB: {
            if (rv64_match_vec_scalar_operand(c, cur_blk, alias, inst->operands[1], eb,
                                              false, false, true, allow_fused, &sm)) {
                if (out_mop)    *out_mop    = sm.is_imm ? MI_VEC_ADD : MI_VEC_SUB;
                if (out_aux_id) *out_aux_id = 0u;
                if (out_vec_op) *out_vec_op = inst->operands[0];
                if (out_sm)     *out_sm     = sm;
                return true;
            }
            if (rv64_match_vec_scalar_operand(c, cur_blk, alias, inst->operands[0], eb,
                                              true, false, false, allow_fused, &sm)) {
                if (out_mop)    *out_mop    = MI_VEC_SUB;
                if (out_aux_id) *out_aux_id = 1u; /* vrsub.vi / vrsub.vx */
                if (out_vec_op) *out_vec_op = inst->operands[1];
                if (out_sm)     *out_sm     = sm;
                return true;
            }
            return false;
        }
        default:
            return false;
    }

    if (rv64_match_vec_scalar_operand(c, cur_blk, alias, inst->operands[1], eb,
                                      allow_simm5, allow_uimm5, false, allow_fused, &sm)) {
        if (out_mop)    *out_mop    = mop;
        if (out_aux_id) *out_aux_id = 0u;
        if (out_vec_op) *out_vec_op = inst->operands[0];
        if (out_sm)     *out_sm     = sm;
        return true;
    }
    if (comm && rv64_match_vec_scalar_operand(c, cur_blk, alias, inst->operands[0], eb,
                                              allow_simm5, allow_uimm5, false, allow_fused, &sm)) {
        if (out_mop)    *out_mop    = mop;
        if (out_aux_id) *out_aux_id = 0u;
        if (out_vec_op) *out_vec_op = inst->operands[1];
        if (out_sm)     *out_sm     = sm;
        return true;
    }
    return false;
}

/* Match RV64 RVV single-instruction vsext.vf4/vzext.vf4 (and vf8):
 *   1. Direct 4x/8x sext/zext (e.g. v8i8->v8i32, v16i8->v16i32, v4i16->v4i64, v8i8->v8i64).
 *   2. Two-stage ext2(ext1(x)) (sext(sext), zext(zext), sext(zext)).
 *   3. 128-bit half-extract chain ext2(half_extract_lo(ext1(x))) (v8i8->v8i16->v4i16->v4i32). */
static bool rv64_match_vec_ext_vf4(const Rv64ISelCtx *c, const PirValueId *alias,
                                   const PirInst *inst, PirOperand *out_src,
                                   bool *out_is_signed, uint8_t *out_factor) {
    if (!c->target || c->target->arch != PIR_ARCH_RV64 || c->target->caps.max_simd_bits < 128u) {
        return false;
    }
    if ((inst->op != PIR_OP_SEXT && inst->op != PIR_OP_ZEXT) || inst->operand_count != 1u ||
        inst->ty.kind != PIR_TYPE_VECTOR || inst->operands[0].type.kind != PIR_TYPE_VECTOR ||
        pir_vec_bits(inst->ty.u.vec) > c->target->caps.max_simd_bits) {
        return false;
    }
    PirVecType dvt = inst->ty.u.vec;
    PirVecType svt = inst->operands[0].type.u.vec;
    uint32_t db = pir_scalar_bits(pir_vec_elem_scalar(dvt), 8u);
    uint32_t sb = pir_scalar_bits(pir_vec_elem_scalar(svt), 8u);
    uint32_t dlanes = pir_vec_lanes(dvt);
    bool outer_s = (inst->op == PIR_OP_SEXT);

    /* Pattern 1: direct 4x or 8x extend */
    if ((db == sb * 4u || db == sb * 8u) && pir_vec_lanes(svt) == dlanes &&
        (db == 32u || db == 64u)) {
        if (out_src)       *out_src       = inst->operands[0];
        if (out_is_signed) *out_is_signed = outer_s;
        if (out_factor)    *out_factor    = (uint8_t)(db / sb);
        return true;
    }

    if (inst->operands[0].kind != PIR_OPER_VAL || inst->operands[0].u.val >= c->fn->values.len) {
        return false;
    }
    uint32_t nv = c->fn->values.len;
    PirValueId iv = alias ? rv64_canon_val(alias, inst->operands[0].u.val) : inst->operands[0].u.val;
    PirInstId iiid = c->val_def_inst[iv];
    if (iiid == PIR_INVALID_ID) return false;
    const PirInst *inner = &c->fn->insts.data[iiid];

    /* Pattern 3: unwrap lane-0 128b->64b half-extract if present */
    if (inner->op == PIR_OP_BITCAST) {
        PirOperand hsrc;
        uint32_t hlane = 0u;
        if (rv64_match_vec_half_extract(c, alias, inner, &hsrc, &hlane) && hlane == 0u &&
            hsrc.kind == PIR_OPER_VAL && hsrc.u.val < nv) {
            PirValueId hv = alias ? rv64_canon_val(alias, hsrc.u.val) : hsrc.u.val;
            iiid = c->val_def_inst[hv];
            if (iiid == PIR_INVALID_ID) return false;
            inner = &c->fn->insts.data[iiid];
        } else {
            return false;
        }
    }

    /* Pattern 2 & 3: inner SEXT/ZEXT with compatible signedness (reject zext(sext(x))). */
    if ((inner->op != PIR_OP_SEXT && inner->op != PIR_OP_ZEXT) || inner->operand_count != 1u ||
        inner->operands[0].type.kind != PIR_TYPE_VECTOR) {
        return false;
    }
    bool inner_s = (inner->op == PIR_OP_SEXT);
    if (!outer_s && inner_s) return false;
    PirVecType src1_vt = inner->operands[0].type.u.vec;
    uint32_t sb1 = pir_scalar_bits(pir_vec_elem_scalar(src1_vt), 8u);
    if ((db != sb1 * 4u && db != sb1 * 8u) || (db != 32u && db != 64u)) return false;
    if (pir_vec_lanes(src1_vt) < dlanes) return false;

    if (out_src)       *out_src       = inner->operands[0];
    if (out_is_signed) *out_is_signed = (outer_s && inner_s);
    if (out_factor)    *out_factor    = (uint8_t)(db / sb1);
    return true;
}

/* Match RV64 RVV horizontal reduction tree rooted at extract(v_final, 0):
 *   For step = lanes/2, lanes/4, ..., 1:
 *     sh = shuffle(cur, cur, mask)   where mask[l] == l + step for all l in 0..step-1
 *     cur = red_op(cur, sh)          (red_op in {ADD, AND, OR, XOR, FADD})
 *   res = extract(cur, 0)
 * Integer reductions lower to a single RVV 1.0 vred{sum,and,or,xor}.vs + vmv.x.s;
 * FP FADD reductions lower to pure vslidedown + vfadd + vfmv.f.s (zero dead vslideup,
 * preserving exact IEEE 754 tree parenthesization). */
static bool rv64_match_vec_hreduce(const Rv64ISelCtx *c, uint32_t cur_blk,
                                   const PirValueId *alias, const PirInst *inst,
                                   bool allow_fused, PirOperand *out_src,
                                   PirOpcode *out_red_op,
                                   PirInstId *out_fused, uint32_t *out_nfused) {
    if (!c->target || c->target->arch != PIR_ARCH_RV64 || c->target->caps.max_simd_bits < 128u) {
        return false;
    }
    if (inst->op != PIR_OP_EXTRACT || inst->operand_count != 1u ||
        inst->ty.kind != PIR_TYPE_VECTOR || inst->imm_u64 != 0u ||
        inst->operands[0].kind != PIR_OPER_VAL ||
        inst->operands[0].u.val >= c->fn->values.len) {
        return false;
    }
    PirVecType vt = inst->ty.u.vec;
    if (pir_vec_bits(vt) > c->target->caps.max_simd_bits) return false;
    uint32_t lanes = pir_vec_lanes(vt);
    bool is_fp = pir_scalar_is_float(pir_vec_elem_scalar(vt));
    if (lanes < 2u || lanes > 64u || (lanes & (lanes - 1u)) != 0u) return false;

    const PirFunction *fn = c->fn;
    uint32_t nv = fn->values.len;
    PirValueId cur_v = alias ? rv64_canon_val(alias, inst->operands[0].u.val)
                             : inst->operands[0].u.val;
    PirOpcode red_op = PIR_OP_ADD;
    bool have_red_op = false;
    uint32_t nf = 0u;

    for (uint32_t step = 1u; step < lanes; step <<= 1u) {
        if (cur_v >= nv) return false;
        PirInstId rd_iid = c->val_def_inst[cur_v];
        if (rd_iid == PIR_INVALID_ID || c->val_def_blk[cur_v] != cur_blk) return false;
        if (!allow_fused && (c->inst_fused[rd_iid] || c->is_fusion_root[rd_iid] ||
                             c->val_uses[cur_v] != 1u)) {
            return false;
        }
        const PirInst *rd = &fn->insts.data[rd_iid];
        if (rd->operand_count != 2u || rd->ty.kind != PIR_TYPE_VECTOR || rd->ty.u.vec != vt) {
            return false;
        }
        if (is_fp) {
            if (rd->op != PIR_OP_FADD) return false;
        } else {
            if (rd->op != PIR_OP_ADD && rd->op != PIR_OP_AND &&
                rd->op != PIR_OP_OR  && rd->op != PIR_OP_XOR) {
                return false;
            }
            if ((rd->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) return false;
        }
        if (!have_red_op) { red_op = rd->op; have_red_op = true; }
        else if (rd->op != red_op) return false;

        /* Identify which operand of rd is shuffle(prev, prev, mask) and which is prev. */
        PirValueId prev_v = PIR_INVALID_ID;
        PirInstId  sh_iid = PIR_INVALID_ID;
        for (uint32_t side = 0u; side < 2u; ++side) {
            const PirOperand *sh_op   = &rd->operands[side];
            const PirOperand *prev_op = &rd->operands[1u - side];
            if (sh_op->kind != PIR_OPER_VAL || prev_op->kind != PIR_OPER_VAL ||
                sh_op->u.val >= nv || prev_op->u.val >= nv) {
                continue;
            }
            PirValueId sv = alias ? rv64_canon_val(alias, sh_op->u.val) : sh_op->u.val;
            PirValueId pv = alias ? rv64_canon_val(alias, prev_op->u.val) : prev_op->u.val;
            PirInstId si = c->val_def_inst[sv];
            if (si == PIR_INVALID_ID || c->val_def_blk[sv] != cur_blk) continue;
            if (!allow_fused && (c->inst_fused[si] || c->is_fusion_root[si] ||
                                 c->val_uses[sv] != 1u)) {
                continue;
            }
            const PirInst *sh = &fn->insts.data[si];
            if (sh->op != PIR_OP_SHUFFLE || sh->operand_count != 2u ||
                sh->ty.kind != PIR_TYPE_VECTOR || sh->ty.u.vec != vt ||
                sh->shuffle_len != lanes || !sh->shuffle_mask) {
                continue;
            }
            if (sh->operands[0].kind != PIR_OPER_VAL || sh->operands[1].kind != PIR_OPER_VAL ||
                sh->operands[0].u.val >= nv || sh->operands[1].u.val >= nv) {
                continue;
            }
            PirValueId s0 = alias ? rv64_canon_val(alias, sh->operands[0].u.val) : sh->operands[0].u.val;
            PirValueId s1 = alias ? rv64_canon_val(alias, sh->operands[1].u.val) : sh->operands[1].u.val;
            if (s0 != pv || s1 != pv) continue;
            bool mask_ok = true;
            for (uint32_t l = 0u; l < step; ++l) {
                if (sh->shuffle_mask[l] != (uint8_t)(l + step)) { mask_ok = false; break; }
            }
            if (!mask_ok) continue;
            prev_v = pv;
            sh_iid = si;
            break;
        }
        if (prev_v == PIR_INVALID_ID || sh_iid == PIR_INVALID_ID) return false;
        if (out_fused && nf + 2u <= 16u) {
            out_fused[nf++] = rd_iid;
            out_fused[nf++] = sh_iid;
        } else {
            nf += 2u;
        }
        cur_v = prev_v;
    }

    if (out_src)    *out_src    = pir_op_val(cur_v, pir_type_vec(vt));
    if (out_red_op) *out_red_op = red_op;
    if (out_nfused) *out_nfused = nf;
    return true;
}

/* Check whether a v8i8 / v4i16 unit-stride load in the current block feeds a non-fused
 * 2x widening SEXT/ZEXT (vsext.vf2 / vzext.vf2) rather than vwmul/vwmacc/vwadd. */
static bool rv64_load_feeds_vf2_ext(const Rv64ISelCtx *c, const PirInst *ld_inst) {
    if (!c->target || c->target->arch != PIR_ARCH_RV64 ||
        ld_inst->results[0] == PIR_INVALID_ID || ld_inst->ty.kind != PIR_TYPE_VECTOR) {
        return false;
    }
    PirVecType vt = ld_inst->ty.u.vec;
    if (vt != PIR_VEC_V8I8 && !(vt == PIR_VEC_V4I16 && ld_inst->align >= 2u)) return false;
    uint32_t sb = pir_scalar_bits(pir_vec_elem_scalar(vt), 8u);
    PirValueId lv = ld_inst->results[0];
    const PirBlock *blk = &c->fn->blocks.data[c->cur_pblk];
    for (uint32_t j = 0u; j < blk->insts.len; ++j) {
        PirInstId uiid = blk->insts.data[j];
        if (c->inst_fused && c->inst_fused[uiid]) continue;
        const PirInst *ui = &c->fn->insts.data[uiid];
        for (uint32_t k = 0u; k < ui->operand_count; ++k) {
            if (ui->operands[k].kind == PIR_OPER_VAL && ui->operands[k].u.val == lv) {
                if ((ui->op == PIR_OP_SEXT || ui->op == PIR_OP_ZEXT) &&
                    !(c->is_fusion_root && c->is_fusion_root[uiid]) &&
                    ui->ty.kind == PIR_TYPE_VECTOR &&
                    pir_vec_lanes(ui->ty.u.vec) == pir_vec_lanes(vt) &&
                    pir_scalar_bits(pir_vec_elem_scalar(ui->ty.u.vec), 8u) == sb * 2u) {
                    return true;
                }
                return false;
            }
        }
    }
    return false;
}

/* Elide zext.w before unsigned/equality compares against constants C in [0, 0x7FFFFFFF]:
 * For any canonically sign-extended 32-bit value x_s64 = (int64_t)(int32_t)x and
 * unsigned constant 0 <= C <= 0x7FFFFFFF:
 *   - bit 31 == 0 => x_s64 == zext.w(x) <= 0x7FFFFFFF
 *   - bit 31 == 1 => x_s64 >= 0xFFFFFFFF80000000ULL > 0x7FFFFFFF >= C and
 *                    zext.w(x) >= 0x80000000ULL > 0x7FFFFFFF >= C
 * Thus all unsigned (<u, <=u, >u, >=u) and equality (==, !=) comparisons with C
 * yield identical results on x_s64 and zext.w(x) in both operand orders. */
static void rv64_cmp_resolve_operands(const Rv64ISelCtx *c, const PirInst *cmp,
                                      const PirOperand **out_lhs, const PirOperand **out_rhs,
                                      bool *out_ext_s_lhs, bool *out_ext_s_rhs) {
    uint8_t w = rv64_val_width(cmp->ty);
    bool is_s = (cmp->op == PIR_OP_CMP_LT_S || cmp->op == PIR_OP_CMP_LE_S ||
                 cmp->op == PIR_OP_CMP_GT_S || cmp->op == PIR_OP_CMP_GE_S);
    bool ext_s = is_s || (w == 4u && (cmp->op == PIR_OP_CMP_EQ || cmp->op == PIR_OP_CMP_NE));
    const PirOperand *lhs = &cmp->operands[0];
    const PirOperand *rhs = &cmp->operands[1];
    bool ext_s_l = ext_s;
    bool ext_s_r = ext_s;

    if (!is_s && c->ext_analysis_done) {
        if (w == 4u && cmp->op != PIR_OP_CMP_EQ && cmp->op != PIR_OP_CMP_NE) {
            uint64_t cv = 0u;
            if (rv64_eval_const_u64(c, rhs, &cv) &&
                (cv & UINT64_C(0xFFFFFFFF)) <= UINT64_C(0x7FFFFFFF)) {
                if (!rv64_is_already_zext_i32(c, lhs)) {
                    ext_s_l = true;
                }
                ext_s_r = true;
            } else if (rv64_eval_const_u64(c, lhs, &cv) &&
                       (cv & UINT64_C(0xFFFFFFFF)) <= UINT64_C(0x7FFFFFFF)) {
                if (!rv64_is_already_zext_i32(c, rhs)) {
                    ext_s_r = true;
                }
                ext_s_l = true;
            }
        } else if (w == 8u) {
            uint64_t cv = 0u;
            if (rv64_eval_const_u64(c, rhs, &cv) && cv <= UINT64_C(0x7FFFFFFF) &&
                lhs->kind == PIR_OPER_VAL && lhs->u.val < c->fn->values.len) {
                PirValueId lv = rv64_peel_copy(c, lhs->u.val);
                PirInstId ziid = c->val_def_inst[lv];
                if (ziid != PIR_INVALID_ID && (!c->ext_elided || !c->ext_elided[ziid])) {
                    const PirInst *zi = &c->fn->insts.data[ziid];
                    if (zi->op == PIR_OP_ZEXT && zi->ty.kind == PIR_TYPE_SCALAR &&
                        zi->operand_count == 1u && zi->operands[0].kind == PIR_OPER_VAL &&
                        rv64_val_width(zi->operands[0].type) == 4u &&
                        rv64_val_width(zi->ty) == 8u &&
                        (rv64_is_already_sext_i32(c, &zi->operands[0]) ||
                         rv64_is_already_zext_i32(c, &zi->operands[0]))) {
                        lhs = &zi->operands[0];
                    }
                }
            } else if (rv64_eval_const_u64(c, lhs, &cv) && cv <= UINT64_C(0x7FFFFFFF) &&
                       rhs->kind == PIR_OPER_VAL && rhs->u.val < c->fn->values.len) {
                PirValueId rv = rv64_peel_copy(c, rhs->u.val);
                PirInstId ziid = c->val_def_inst[rv];
                if (ziid != PIR_INVALID_ID && (!c->ext_elided || !c->ext_elided[ziid])) {
                    const PirInst *zi = &c->fn->insts.data[ziid];
                    if (zi->op == PIR_OP_ZEXT && zi->ty.kind == PIR_TYPE_SCALAR &&
                        zi->operand_count == 1u && zi->operands[0].kind == PIR_OPER_VAL &&
                        rv64_val_width(zi->operands[0].type) == 4u &&
                        rv64_val_width(zi->ty) == 8u &&
                        (rv64_is_already_sext_i32(c, &zi->operands[0]) ||
                         rv64_is_already_zext_i32(c, &zi->operands[0]))) {
                        rhs = &zi->operands[0];
                    }
                }
            }
        }
    }

    if (out_lhs)       *out_lhs       = lhs;
    if (out_rhs)       *out_rhs       = rhs;
    if (out_ext_s_lhs) *out_ext_s_lhs = ext_s_l;
    if (out_ext_s_rhs) *out_ext_s_rhs = ext_s_r;
}

static void rv64_recompute_cmp_uses(Rv64ISelCtx *c, const PirValueId *alias,
                                    const PirInst *cmp) {
    uint32_t nv = c->fn->values.len;
    if (cmp->op >= PIR_OP_CMP_EQ && cmp->op <= PIR_OP_CMP_GE_U &&
        cmp->ty.kind == PIR_TYPE_SCALAR && cmp->operand_count >= 2u) {
        const PirOperand *lop = NULL, *rop = NULL;
        rv64_cmp_resolve_operands(c, cmp, &lop, &rop, NULL, NULL);
        if (lop && lop->kind == PIR_OPER_VAL && lop->u.val < nv) {
            c->val_uses[alias ? rv64_canon_val(alias, lop->u.val) : lop->u.val]++;
        }
        if (rop && rop->kind == PIR_OPER_VAL && rop->u.val < nv) {
            c->val_uses[alias ? rv64_canon_val(alias, rop->u.val) : rop->u.val]++;
        }
        return;
    }
    for (uint32_t k = 0u; k < cmp->operand_count; ++k) {
        if (cmp->operands[k].kind == PIR_OPER_VAL && cmp->operands[k].u.val < nv) {
            PirValueId v = alias ? rv64_canon_val(alias, cmp->operands[k].u.val)
                                 : cmp->operands[k].u.val;
            c->val_uses[v]++;
        }
    }
}

static void rv64_recompute_uses(Rv64ISelCtx *c, const PirValueId *alias) {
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
            if (inst->op == PIR_OP_BR && c->is_fusion_root[iid] && inst->operands[0].kind == PIR_OPER_VAL) {
                PirValueId cv = alias ? rv64_canon_val(alias, inst->operands[0].u.val)
                                      : inst->operands[0].u.val;
                PirInstId ciid = c->val_def_inst[cv];
                if (ciid != PIR_INVALID_ID) {
                    const PirInst *cmp = &fn->insts.data[ciid];
                    if (c->is_fusion_root[iid] == 3u && cmp->operands[0].kind == PIR_OPER_VAL &&
                        cmp->operands[0].u.val < nv) {
                        PirValueId c0v = alias ? rv64_canon_val(alias, cmp->operands[0].u.val)
                                               : cmp->operands[0].u.val;
                        PirInstId c0i = c->val_def_inst[c0v];
                        if (c0i != PIR_INVALID_ID) cmp = &fn->insts.data[c0i];
                    }
                    rv64_recompute_cmp_uses(c, alias, cmp);
                }
            } else if ((inst->op == PIR_OP_FADD || inst->op == PIR_OP_FSUB) &&
                       c->fma_kind && c->fma_kind[iid] != 0u && c->fma_mul_iid[iid] != PIR_INVALID_ID) {
                const PirInst *fm = &fn->insts.data[c->fma_mul_iid[iid]];
                for (uint32_t k = 0u; k < 2u; ++k) {
                    if (fm->operands[k].kind == PIR_OPER_VAL && fm->operands[k].u.val < nv) {
                        PirValueId v = alias ? rv64_canon_val(alias, fm->operands[k].u.val)
                                             : fm->operands[k].u.val;
                        c->val_uses[v]++;
                    }
                }
                const PirOperand *acc = &inst->operands[1u - c->fma_mul_side[iid]];
                if (acc->kind == PIR_OPER_VAL && acc->u.val < nv) {
                    PirValueId v = alias ? rv64_canon_val(alias, acc->u.val) : acc->u.val;
                    c->val_uses[v]++;
                }
            } else if (inst->op == PIR_OP_FMA && c->is_fusion_root[iid]) {
                for (uint32_t k = 0u; k < inst->operand_count && k < 3u; ++k) {
                    const PirOperand *op = &inst->operands[k];
                    if (op->kind == PIR_OPER_VAL && op->u.val < nv) {
                        PirValueId v = alias ? rv64_canon_val(alias, op->u.val) : op->u.val;
                        PirInstId niid = c->val_def_inst[v];
                        if (niid != PIR_INVALID_ID && c->inst_fused[niid] &&
                            fn->insts.data[niid].op == PIR_OP_FNEG) {
                            const PirOperand *src = &fn->insts.data[niid].operands[0];
                            if (src->kind == PIR_OPER_VAL && src->u.val < nv) {
                                PirValueId sv = alias ? rv64_canon_val(alias, src->u.val) : src->u.val;
                                c->val_uses[sv]++;
                            }
                            continue;
                        }
                        c->val_uses[v]++;
                    }
                }
            } else if (inst->op == PIR_OP_SELECT && c->is_fusion_root[iid] == 2u) {
                const PirOperand *dop = NULL;
                if (rv64_match_abs_select(c, inst, NULL, NULL, &dop, NULL) && dop &&
                    dop->kind == PIR_OPER_VAL && dop->u.val < nv) {
                    c->val_uses[alias ? rv64_canon_val(alias, dop->u.val) : dop->u.val]++;
                }
            } else if (inst->op == PIR_OP_SHL && inst->ty.kind == PIR_TYPE_SCALAR &&
                       c->is_fusion_root[iid] == 1u) {
                const PirOperand *xop = NULL;
                if (rv64_match_shl_shl(c, inst, &xop, NULL, NULL) && xop &&
                    xop->kind == PIR_OPER_VAL && xop->u.val < nv) {
                    c->val_uses[alias ? rv64_canon_val(alias, xop->u.val) : xop->u.val]++;
                }
            } else if (inst->op == PIR_OP_SAR && inst->ty.kind == PIR_TYPE_SCALAR &&
                       (c->is_fusion_root[iid] == 1u || c->is_fusion_root[iid] == 2u)) {
                const PirOperand *xop = NULL;
                if (c->is_fusion_root[iid] == 2u) {
                    if (rv64_match_sar_sext(c, b, inst, false, &xop, NULL, NULL, NULL) && xop &&
                        xop->kind == PIR_OPER_VAL && xop->u.val < nv) {
                        c->val_uses[alias ? rv64_canon_val(alias, xop->u.val) : xop->u.val]++;
                    }
                } else {
                    if (rv64_match_sar_sar(c, inst, &xop, NULL, NULL) && xop &&
                        xop->kind == PIR_OPER_VAL && xop->u.val < nv) {
                        c->val_uses[alias ? rv64_canon_val(alias, xop->u.val) : xop->u.val]++;
                    }
                }
            } else if ((inst->op == PIR_OP_ADD || inst->op == PIR_OP_PTR_ADD) &&
                       c->la_alsl_sh && c->la_alsl_sh[iid] != 0u) {
                uint32_t side = (uint32_t)c->la_alsl_side[iid];
                if (inst->operands[side].kind == PIR_OPER_VAL && inst->operands[side].u.val < nv) {
                    PirInstId siid = c->val_def_inst[inst->operands[side].u.val];
                    if (siid != PIR_INVALID_ID) {
                        const PirOperand *sh_src = &fn->insts.data[siid].operands[0];
                        if (sh_src->kind == PIR_OPER_VAL && sh_src->u.val < nv) {
                            PirValueId sv = alias ? rv64_canon_val(alias, sh_src->u.val) : sh_src->u.val;
                            c->val_uses[sv]++;
                        }
                    }
                }
                const PirOperand *other = &inst->operands[1u - side];
                if (other->kind == PIR_OPER_VAL && other->u.val < nv) {
                    PirValueId ov = alias ? rv64_canon_val(alias, other->u.val) : other->u.val;
                    c->val_uses[ov]++;
                }
            } else if (inst->op == PIR_OP_ADD && c->is_fusion_root[iid] == 5u) {
                PirOperand acc_op, a_op, b_op;
                if (rv64_match_vec_wmacc(c, b, alias, inst, true,
                                         &acc_op, &a_op, &b_op, NULL, NULL, NULL, NULL, NULL)) {
                    bool zero_acc = rv64_is_vec_zero_splat(c, alias, &acc_op);
                    const PirOperand *wops[3] = { &acc_op, &a_op, &b_op };
                    for (uint32_t k = zero_acc ? 1u : 0u; k < 3u; ++k) {
                        if (wops[k]->kind == PIR_OPER_VAL && wops[k]->u.val < nv) {
                            PirValueId v = alias ? rv64_canon_val(alias, wops[k]->u.val)
                                                 : wops[k]->u.val;
                            c->val_uses[v]++;
                        }
                    }
                }
            } else if (inst->op == PIR_OP_BITCAST && c->is_fusion_root[iid] == 13u) {
                PirOperand lo_op, hi_op;
                if (rv64_match_vec_half_concat(c, alias, inst, &lo_op, &hi_op)) {
                    const PirOperand *hops[2] = { &lo_op, &hi_op };
                    for (uint32_t k = 0u; k < 2u; ++k) {
                        if (hops[k]->kind == PIR_OPER_VAL && hops[k]->u.val < nv) {
                            PirValueId v = alias ? rv64_canon_val(alias, hops[k]->u.val)
                                                 : hops[k]->u.val;
                            c->val_uses[v]++;
                        }
                    }
                }
            } else if (inst->op == PIR_OP_BITCAST && c->is_fusion_root[iid] == 6u) {
                PirOperand src_op;
                if (rv64_match_vec_half_extract(c, alias, inst, &src_op, NULL) &&
                    src_op.kind == PIR_OPER_VAL && src_op.u.val < nv) {
                    PirValueId v = alias ? rv64_canon_val(alias, src_op.u.val) : src_op.u.val;
                    c->val_uses[v]++;
                }
            } else if (inst->op == PIR_OP_MUL && c->is_fusion_root[iid] == 7u) {
                PirOperand a_op, b_op;
                if (rv64_match_vec_wmul(c, alias, inst, &a_op, &b_op, NULL, NULL, NULL, NULL)) {
                    const PirOperand *wops[2] = { &a_op, &b_op };
                    for (uint32_t k = 0u; k < 2u; ++k) {
                        if (wops[k]->kind == PIR_OPER_VAL && wops[k]->u.val < nv) {
                            PirValueId v = alias ? rv64_canon_val(alias, wops[k]->u.val)
                                                 : wops[k]->u.val;
                            c->val_uses[v]++;
                        }
                    }
                }
            } else if (inst->op == PIR_OP_ADD && c->is_fusion_root[iid] == 8u) {
                PirOperand a_op, b_op;
                if (rv64_match_vec_wadd(c, alias, inst, NULL, &a_op, &b_op, NULL)) {
                    const PirOperand *wops[2] = { &a_op, &b_op };
                    for (uint32_t k = 0u; k < 2u; ++k) {
                        if (wops[k]->kind == PIR_OPER_VAL && wops[k]->u.val < nv) {
                            PirValueId v = alias ? rv64_canon_val(alias, wops[k]->u.val)
                                                 : wops[k]->u.val;
                            c->val_uses[v]++;
                        }
                    }
                }
            } else if (inst->op == PIR_OP_INSERT && c->is_fusion_root[iid] == 9u) {
                PirOperand sl_base;
                if (rv64_match_vec_strided_load(c, b, alias, iid, true, &sl_base,
                                                NULL, NULL, NULL, NULL, NULL, NULL) &&
                    sl_base.kind == PIR_OPER_VAL && sl_base.u.val < nv) {
                    PirValueId v = alias ? rv64_canon_val(alias, sl_base.u.val) : sl_base.u.val;
                    c->val_uses[v]++;
                }
            } else if (inst->op == PIR_OP_STORE && c->is_fusion_root[iid] == 12u) {
                PirOperand ss_vec, ss_base;
                if (rv64_match_vec_strided_store(c, b, alias, iid, true, &ss_vec, &ss_base,
                                                 NULL, NULL, NULL, NULL, NULL, NULL)) {
                    const PirOperand *sops[2] = { &ss_vec, &ss_base };
                    for (uint32_t k = 0u; k < 2u; ++k) {
                        if (sops[k]->kind == PIR_OPER_VAL && sops[k]->u.val < nv) {
                            PirValueId v = alias ? rv64_canon_val(alias, sops[k]->u.val)
                                                 : sops[k]->u.val;
                            c->val_uses[v]++;
                        }
                    }
                }
            } else if (inst->op == PIR_OP_SELECT &&
                       (c->is_fusion_root[iid] == 10u || c->is_fusion_root[iid] == 11u ||
                        c->is_fusion_root[iid] == 19u)) {
                PirOperand ca, cb;
                uint32_t skind = rv64_match_vec_select_cmp(c, b, alias, inst, true,
                                                           NULL, &ca, &cb, NULL);
                if (skind >= 1u && skind <= 5u) {
                    if (c->is_fusion_root[iid] == 19u && skind <= 4u) {
                        uint8_t eb = pir_isel_vec_arr_elem_bytes(pir_isel_vec_to_arr(inst->ty.u.vec));
                        Rv64VecScalarMatch sm;
                        PirOperand vop = ca;
                        bool matched = false;
                        if (rv64_match_vec_scalar_operand(c, b, alias, cb, eb,
                                                          false, false, false, true, &sm)) {
                            vop = ca; matched = true;
                        } else if (rv64_match_vec_scalar_operand(c, b, alias, ca, eb,
                                                                 false, false, false, true, &sm)) {
                            vop = cb; matched = true;
                        }
                        if (matched) {
                            if (vop.kind == PIR_OPER_VAL && vop.u.val < nv) {
                                c->val_uses[alias ? rv64_canon_val(alias, vop.u.val) : vop.u.val]++;
                            }
                            if (!sm.is_zero && sm.scalar_op.kind == PIR_OPER_VAL && sm.scalar_op.u.val < nv) {
                                c->val_uses[alias ? rv64_canon_val(alias, sm.scalar_op.u.val)
                                                  : sm.scalar_op.u.val]++;
                            }
                            continue;
                        }
                    }
                    const PirOperand *vops[4] = { &ca, &cb, &inst->operands[1], &inst->operands[2] };
                    uint32_t nops = (skind <= 4u) ? 2u : 4u;
                    for (uint32_t k = 0u; k < nops; ++k) {
                        if (vops[k]->kind == PIR_OPER_VAL && vops[k]->u.val < nv) {
                            PirValueId v = alias ? rv64_canon_val(alias, vops[k]->u.val)
                                                 : vops[k]->u.val;
                            c->val_uses[v]++;
                        }
                    }
                }
            } else if (inst->op == PIR_OP_ADD && c->is_fusion_root[iid] == 16u) {
                PirOperand acc_op, vec_op, other_op;
                bool is_vx = false;
                Rv64VecScalarMatch sm;
                if (rv64_match_vec_imacc(c, b, alias, inst, true,
                                         &acc_op, &vec_op, &other_op, &is_vx, &sm, NULL)) {
                    if (acc_op.kind == PIR_OPER_VAL && acc_op.u.val < nv) {
                        c->val_uses[alias ? rv64_canon_val(alias, acc_op.u.val) : acc_op.u.val]++;
                    }
                    if (vec_op.kind == PIR_OPER_VAL && vec_op.u.val < nv) {
                        c->val_uses[alias ? rv64_canon_val(alias, vec_op.u.val) : vec_op.u.val]++;
                    }
                    if (is_vx) {
                        if (!sm.is_zero && sm.scalar_op.kind == PIR_OPER_VAL && sm.scalar_op.u.val < nv) {
                            c->val_uses[alias ? rv64_canon_val(alias, sm.scalar_op.u.val)
                                              : sm.scalar_op.u.val]++;
                        }
                    } else if (other_op.kind == PIR_OPER_VAL && other_op.u.val < nv) {
                        c->val_uses[alias ? rv64_canon_val(alias, other_op.u.val) : other_op.u.val]++;
                    }
                }
            } else if (inst->ty.kind == PIR_TYPE_VECTOR && c->is_fusion_root[iid] == 17u) {
                PirOperand vec_op;
                Rv64VecScalarMatch sm;
                if (rv64_match_vec_int_vx_vi(c, b, alias, inst, true,
                                             NULL, NULL, &vec_op, &sm)) {
                    if (vec_op.kind == PIR_OPER_VAL && vec_op.u.val < nv) {
                        c->val_uses[alias ? rv64_canon_val(alias, vec_op.u.val) : vec_op.u.val]++;
                    }
                    if (!sm.is_imm && !sm.is_zero && sm.scalar_op.kind == PIR_OPER_VAL &&
                        sm.scalar_op.u.val < nv) {
                        c->val_uses[alias ? rv64_canon_val(alias, sm.scalar_op.u.val)
                                          : sm.scalar_op.u.val]++;
                    }
                }
            } else if ((inst->op == PIR_OP_SEXT || inst->op == PIR_OP_ZEXT) &&
                       c->is_fusion_root[iid] == 18u) {
                PirOperand src_op;
                if (rv64_match_vec_ext_vf4(c, alias, inst, &src_op, NULL, NULL) &&
                    src_op.kind == PIR_OPER_VAL && src_op.u.val < nv) {
                    c->val_uses[alias ? rv64_canon_val(alias, src_op.u.val) : src_op.u.val]++;
                }
            } else if (inst->op == PIR_OP_EXTRACT && c->is_fusion_root[iid] == 20u) {
                PirOperand hsrc;
                if (rv64_match_vec_hreduce(c, b, alias, inst, true, &hsrc, NULL, NULL, NULL) &&
                    hsrc.kind == PIR_OPER_VAL && hsrc.u.val < nv) {
                    c->val_uses[alias ? rv64_canon_val(alias, hsrc.u.val) : hsrc.u.val]++;
                }
            } else if (inst->op == PIR_OP_SELECT && inst->ty.kind == PIR_TYPE_SCALAR &&
                       (c->is_fusion_root[iid] == 16u || c->is_fusion_root[iid] == 17u)) {
                /* Conditional negate SELECT (+ optional fused CMP when root==17). */
                PirValueId bv = PIR_INVALID_ID;
                if (rv64_match_cneg_select(c, b, alias, inst, false, &bv, NULL, NULL, NULL, NULL) &&
                    bv != PIR_INVALID_ID && bv < nv) {
                    c->val_uses[bv]++;
                }
                if (c->is_fusion_root[iid] == 17u && inst->operands[0].kind == PIR_OPER_VAL &&
                    inst->operands[0].u.val < nv) {
                    PirValueId cv = alias ? rv64_canon_val(alias, inst->operands[0].u.val)
                                          : inst->operands[0].u.val;
                    PirInstId ciid = c->val_def_inst[cv];
                    if (ciid != PIR_INVALID_ID) {
                        rv64_recompute_cmp_uses(c, alias, &fn->insts.data[ciid]);
                    }
                } else if (inst->operands[0].kind == PIR_OPER_VAL && inst->operands[0].u.val < nv) {
                    c->val_uses[alias ? rv64_canon_val(alias, inst->operands[0].u.val) : inst->operands[0].u.val]++;
                }
            } else if (inst->op == PIR_OP_SELECT &&
                       (c->is_fusion_root[iid] == 14u || c->is_fusion_root[iid] == 15u)) {
                /* Fused scalar CMP + CMOV: count CMP operands and both SELECT arms. */
                if (inst->operands[0].kind == PIR_OPER_VAL && inst->operands[0].u.val < nv) {
                    PirValueId cv = alias ? rv64_canon_val(alias, inst->operands[0].u.val)
                                          : inst->operands[0].u.val;
                    PirInstId ciid = c->val_def_inst[cv];
                    if (ciid != PIR_INVALID_ID) {
                        rv64_recompute_cmp_uses(c, alias, &fn->insts.data[ciid]);
                    }
                }
                for (uint32_t k = 1u; k <= 2u; ++k) {
                    if (inst->operands[k].kind == PIR_OPER_VAL && inst->operands[k].u.val < nv) {
                        PirValueId v = alias ? rv64_canon_val(alias, inst->operands[k].u.val)
                                             : inst->operands[k].u.val;
                        c->val_uses[v]++;
                    }
                }
            } else if (inst->op == PIR_OP_SELECT && c->is_fusion_root[iid]) {
                /* Count operands of fused bit-test cmp/and and xor. */
                PirInstId ciid = PIR_INVALID_ID, aiid = PIR_INVALID_ID, xiid = PIR_INVALID_ID;
                const PirOperand *xop = NULL, *kop = NULL;
                if (rv64_match_bittest_select(c, b, inst, &ciid, &aiid, &xop, NULL) && xop) {
                    if (xop->kind == PIR_OPER_VAL && xop->u.val < nv) {
                        c->val_uses[alias ? rv64_canon_val(alias, xop->u.val) : xop->u.val]++;
                    }
                } else if (inst->operands[0].kind == PIR_OPER_VAL && inst->operands[0].u.val < nv) {
                    c->val_uses[alias ? rv64_canon_val(alias, inst->operands[0].u.val) : inst->operands[0].u.val]++;
                }
                if (rv64_match_xor_select(c, b, inst, &xiid, &kop) && kop) {
                    if (kop->kind == PIR_OPER_VAL && kop->u.val < nv) {
                        c->val_uses[alias ? rv64_canon_val(alias, kop->u.val) : kop->u.val]++;
                    }
                } else if (inst->operands[1].kind == PIR_OPER_VAL && inst->operands[1].u.val < nv) {
                    c->val_uses[alias ? rv64_canon_val(alias, inst->operands[1].u.val) : inst->operands[1].u.val]++;
                }
                if (inst->operands[2].kind == PIR_OPER_VAL && inst->operands[2].u.val < nv) {
                    c->val_uses[alias ? rv64_canon_val(alias, inst->operands[2].u.val) : inst->operands[2].u.val]++;
                }
            } else if (inst->op >= PIR_OP_CMP_EQ && inst->op <= PIR_OP_CMP_GE_U &&
                       inst->ty.kind == PIR_TYPE_SCALAR && inst->operand_count >= 2u) {
                rv64_recompute_cmp_uses(c, alias, inst);
            } else {
                for (uint32_t k = 0u; k < inst->operand_count; ++k) {
                    if (inst->operands[k].kind == PIR_OPER_VAL && inst->operands[k].u.val < nv) {
                        PirValueId v = alias ? rv64_canon_val(alias, inst->operands[k].u.val)
                                             : inst->operands[k].u.val;
                        c->val_uses[v]++;
                        if ((inst->op == PIR_OP_LOAD && k == 0u) || (inst->op == PIR_OP_STORE && k == 1u)) {
                            PirInstId piid = c->val_def_inst[v];
                            if (piid != PIR_INVALID_ID && c->inst_fused[piid] &&
                                fn->insts.data[piid].op == PIR_OP_PTR_ADD) {
                                if (c->ptr_disp_base && c->ptr_disp_base[piid] != PIR_INVALID_ID) {
                                    PirValueId bv = alias ? rv64_canon_val(alias, c->ptr_disp_base[piid])
                                                          : c->ptr_disp_base[piid];
                                    c->val_uses[bv]++;
                                } else if (fn->insts.data[piid].operands[0].kind == PIR_OPER_VAL &&
                                           fn->insts.data[piid].operands[0].u.val < nv) {
                                    PirValueId bv = alias ? rv64_canon_val(alias, fn->insts.data[piid].operands[0].u.val)
                                                          : fn->insts.data[piid].operands[0].u.val;
                                    c->val_uses[bv]++;
                                }
                            }
                        }
                    }
                }
            }
            uint32_t nt = (inst->op == PIR_OP_BR) ? 2u
                        : (inst->op == PIR_OP_JMP || inst->op == PIR_OP_SWITCH) ? 1u : 0u;
            for (uint32_t t = 0u; t < nt; ++t) {
                for (uint32_t a = 0u; a < inst->targets[t].arg_count; ++a) {
                    if (inst->targets[t].args[a].kind == PIR_OPER_VAL &&
                        inst->targets[t].args[a].u.val < nv) {
                        PirValueId v = alias ? rv64_canon_val(alias, inst->targets[t].args[a].u.val)
                                             : inst->targets[t].args[a].u.val;
                        c->val_uses[v]++;
                    }
                }
            }
            for (uint32_t k = 0u; k < inst->switch_case_count; ++k) {
                const PirBranchTarget *bt = &inst->switch_cases[k].target;
                for (uint32_t a = 0u; a < bt->arg_count; ++a) {
                    if (bt->args[a].kind == PIR_OPER_VAL && bt->args[a].u.val < nv) {
                        PirValueId v = alias ? rv64_canon_val(alias, bt->args[a].u.val)
                                             : bt->args[a].u.val;
                        c->val_uses[v]++;
                    }
                }
            }
        }
    }
}

static void rv64_analyze_fusion(Rv64ISelCtx *c) {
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
    c->load_zext32     = (uint8_t *)calloc((size_t)ni + 1u, sizeof(uint8_t));
    c->val_demanded    = (uint64_t *)calloc((size_t)nv + 1u, sizeof(uint64_t));
    c->ext_elided      = (uint8_t *)calloc((size_t)ni + 1u, sizeof(uint8_t));
    c->val_ext_mask    = (uint8_t *)calloc((size_t)nv + 1u, sizeof(uint8_t));
    c->div_for_rem     = (uint32_t *)malloc(((size_t)ni + 1u) * sizeof(uint32_t));
    c->fma_kind        = (uint8_t *)calloc((size_t)ni + 1u, sizeof(uint8_t));
    c->fma_mul_iid     = (PirInstId *)malloc(((size_t)ni + 1u) * sizeof(PirInstId));
    c->fma_mul_side    = (uint8_t *)calloc((size_t)ni + 1u, sizeof(uint8_t));
    c->ptr_disp_base   = (PirValueId *)malloc(((size_t)ni + 1u) * sizeof(PirValueId));
    c->ptr_disp_off    = (int16_t *)calloc((size_t)ni + 1u, sizeof(int16_t));
    c->la_alsl_sh      = (uint8_t *)calloc((size_t)ni + 1u, sizeof(uint8_t));
    c->la_alsl_side    = (uint8_t *)calloc((size_t)ni + 1u, sizeof(uint8_t));
    c->cmp_inverted    = (uint8_t *)calloc((size_t)ni + 1u, sizeof(uint8_t));
    uint32_t *ptr_folded  = (uint32_t *)calloc((size_t)ni + 1u, sizeof(uint32_t));
    uint8_t  *val_is_base = (uint8_t *)calloc((size_t)nv + 1u, sizeof(uint8_t));
    PirValueId *alias     = (PirValueId *)malloc(((size_t)nv + 1u) * sizeof(PirValueId));
    if (!c->val_def_inst || !c->val_def_blk || !c->val_uses ||
        !c->inst_fused || !c->is_fusion_root || !c->load_signed_ext ||
        !c->load_zext32 || !c->val_demanded || !c->ext_elided ||
        !c->val_ext_mask || !c->div_for_rem || !c->fma_kind ||
        !c->fma_mul_iid || !c->fma_mul_side || !c->ptr_disp_base ||
        !c->ptr_disp_off || !c->la_alsl_sh || !c->la_alsl_side ||
        !c->cmp_inverted || !ptr_folded || !val_is_base || !alias) abort();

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
                inst->ty.kind == PIR_TYPE_SCALAR &&
                (inst->ty.u.scalar == PIR_SCALAR_I32 || inst->ty.u.scalar == PIR_SCALAR_I64) &&
                !(inst->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U))) {
                uint64_t c2 = 0u;
                bool is32 = (inst->ty.u.scalar == PIR_SCALAR_I32);
                if (inst->operands[0].kind == PIR_OPER_VAL &&
                    rv64_eval_const_u64(c, &inst->operands[1], &c2)) {
                    uint64_t eff2 = (inst->op == PIR_OP_ADD) ? c2 : (UINT64_C(0) - c2);
                    if (is32) eff2 = (uint64_t)(uint32_t)eff2;
                    PirValueId base = rv64_canon_val(alias, inst->operands[0].u.val);
                    if (eff2 == 0u && (!is32 || rv64_is_already_sext_i32(c, &inst->operands[0]))) {
                        alias[res] = base;
                        c->inst_fused[iid] = 1u;
                        continue;
                    }
                    PirInstId biid = c->val_def_inst[base];
                    if (biid != PIR_INVALID_ID) {
                        const PirInst *bi = &fn->insts.data[biid];
                        uint64_t c1 = 0u;
                        if ((bi->op == PIR_OP_ADD || bi->op == PIR_OP_SUB) &&
                            bi->ty.kind == PIR_TYPE_SCALAR && bi->ty.u.scalar == inst->ty.u.scalar &&
                            !(bi->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) &&
                            bi->operands[0].kind == PIR_OPER_VAL &&
                            rv64_eval_const_u64(c, &bi->operands[1], &c1)) {
                            uint64_t eff1 = (bi->op == PIR_OP_ADD) ? c1 : (UINT64_C(0) - c1);
                            uint64_t sum = is32 ? (uint64_t)(uint32_t)(eff1 + eff2) : (eff1 + eff2);
                            if (sum == 0u && (!is32 || rv64_is_already_sext_i32(c, &bi->operands[0]))) {
                                alias[res] = rv64_canon_val(alias, bi->operands[0].u.val);
                                c->inst_fused[iid] = 1u;
                                continue;
                            }
                        }
                    }
                }
            }

            if (inst->op == PIR_OP_ZEXT && inst->ty.kind == PIR_TYPE_SCALAR &&
                inst->operand_count == 1u &&
                inst->operands[0].kind == PIR_OPER_VAL) {
                uint8_t w = rv64_val_width(inst->operands[0].type);
                if (w == 1u || w == 2u) {
                    PirValueId tv = rv64_canon_val(alias, inst->operands[0].u.val);
                    PirInstId tiid = c->val_def_inst[tv];
                    if (tiid != PIR_INVALID_ID && fn->insts.data[tiid].op == PIR_OP_TRUNC &&
                        fn->insts.data[tiid].operands[0].kind == PIR_OPER_VAL) {
                        PirValueId srcv = rv64_canon_val(alias, fn->insts.data[tiid].operands[0].u.val);
                        PirOperand tmp_op = {0};
                        tmp_op.kind = PIR_OPER_VAL;
                        tmp_op.u.val = srcv;
                        if (rv64_is_already_zext_subword(c, &tmp_op, w)) {
                            alias[res] = srcv;
                            c->inst_fused[iid] = 1u;
                            continue;
                        }
                    }
                }
            }
        }
    }

    /* Pass 1b: Single-predecessor map for counted-IV non-wrapping ext elimination. */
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

    /* Pass 1b-2: Single-predecessor CSE for ptr_add(base, shl(idx, k)) (e.g. isort_i16/i32). */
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
            PirValueId base = rv64_canon_val(alias, inst->operands[0].u.val);
            PirValueId offv = rv64_canon_val(alias, inst->operands[1].u.val);
            PirInstId oiid = c->val_def_inst[offv];
            if (oiid == PIR_INVALID_ID || fn->insts.data[oiid].op != PIR_OP_SHL) continue;
            const PirInst *sh = &fn->insts.data[oiid];
            uint64_t sh_amt = 0u;
            if (sh->operands[0].kind != PIR_OPER_VAL ||
                !rv64_eval_const_u64(c, &sh->operands[1], &sh_amt)) continue;
            PirValueId idx = rv64_canon_val(alias, sh->operands[0].u.val);
            for (uint32_t pj = 0u; pj < pblk->insts.len; ++pj) {
                PirInstId piid = pblk->insts.data[pj];
                if (c->inst_fused[piid]) continue;
                const PirInst *pi = &fn->insts.data[piid];
                if (pi->op != PIR_OP_PTR_ADD || pi->results[0] == PIR_INVALID_ID) continue;
                if (pi->operands[0].kind != PIR_OPER_VAL || pi->operands[1].kind != PIR_OPER_VAL) continue;
                if (rv64_canon_val(alias, pi->operands[0].u.val) != base) continue;
                PirValueId po = rv64_canon_val(alias, pi->operands[1].u.val);
                PirInstId poiid = c->val_def_inst[po];
                if (poiid == PIR_INVALID_ID || fn->insts.data[poiid].op != PIR_OP_SHL) continue;
                const PirInst *psh = &fn->insts.data[poiid];
                uint64_t psh_amt = 0u;
                if (psh->operands[0].kind == PIR_OPER_VAL &&
                    rv64_canon_val(alias, psh->operands[0].u.val) == idx &&
                    rv64_eval_const_u64(c, &psh->operands[1], &psh_amt) &&
                    psh_amt == sh_amt) {
                    alias[inst->results[0]] = rv64_canon_val(alias, pi->results[0]);
                    c->inst_fused[iid] = 1u;
                    break;
                }
            }
        }
    }

    /* Pass 1c: Counted-IV non-wrapping zext/sext(trunc_W(iv + 1)) elimination (w = 1, 2).
     * Also aliases trunc_W(iv + 1) -> iv + 1, deduplicates narrow/wide parallel IV params
     * on the same header block, and records proved subword extension bits for Pass 2a-2! */
    uint8_t *iv_proved_ext = (uint8_t *)calloc((size_t)nv + 1u, sizeof(uint8_t));
    if (!iv_proved_ext) abort();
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
        PirValueId v_next = rv64_canon_val(alias, cmp->operands[0].u.val);
        PirInstId niid = c->val_def_inst[v_next];
        if (niid == PIR_INVALID_ID || c->val_def_blk[v_next] != b) continue;
        const PirInst *ext_i = &fn->insts.data[niid];
        if (ext_i->op != PIR_OP_ZEXT && ext_i->op != PIR_OP_SEXT) continue;
        bool is_sext = (ext_i->op == PIR_OP_SEXT);
        /* For signed subword extension, an unsigned comparison treats negative subword limits
         * (e.g. -128 -> 0xFFFFFF80) as huge positive values, allowing iv + 1 to wrap! */
        if (is_sext && cmp->op != PIR_OP_CMP_GE_S && cmp->op != PIR_OP_CMP_LT_S) continue;
        uint8_t w = rv64_val_width(ext_i->operands[0].type);
        if ((w != 1u && w != 2u) || ext_i->operands[0].kind != PIR_OPER_VAL) continue;
        PirValueId v_trunc = rv64_canon_val(alias, ext_i->operands[0].u.val);
        PirInstId tiid = c->val_def_inst[v_trunc];
        if (tiid == PIR_INVALID_ID || fn->insts.data[tiid].op != PIR_OP_TRUNC) continue;
        if (fn->insts.data[tiid].operands[0].kind != PIR_OPER_VAL) continue;
        PirValueId v_add = rv64_canon_val(alias, fn->insts.data[tiid].operands[0].u.val);
        PirInstId aiid = c->val_def_inst[v_add];
        if (aiid == PIR_INVALID_ID || c->val_def_blk[v_add] != b) continue;
        const PirInst *add_i = &fn->insts.data[aiid];
        uint8_t add_w = rv64_val_width(add_i->ty);
        if ((add_w != 4u && add_w != 8u) || rv64_val_width(ext_i->ty) != add_w) continue;
        uint64_t step = 0u;
        if (add_i->op != PIR_OP_ADD || (add_i->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) ||
            add_i->operands[0].kind != PIR_OPER_VAL ||
            !rv64_eval_const_u64(c, &add_i->operands[1], &step) || step != 1u) continue;
        PirValueId iv = add_i->operands[0].u.val;
        uint32_t param_idx = UINT32_MAX;
        for (uint32_t pi = 0u; pi < blk->params.len; ++pi) {
            if (blk->params.data[pi] == iv) { param_idx = pi; break; }
        }
        if (param_idx == UINT32_MAX) continue;

        const PirOperand *lim = &cmp->operands[1];
        bool lim_ok = is_sext ? rv64_is_already_sext_subword(c, lim, w)
                              : rv64_is_already_zext_subword(c, lim, w);
        if (!lim_ok) continue;

        uint32_t cont_blk = (cmp->op == PIR_OP_CMP_GE_S || cmp->op == PIR_OP_CMP_GE_U)
                            ? term->targets[1].target : term->targets[0].target;
        const PirBranchTarget *back_bt = NULL;
        if (cont_blk == b) {
            const PirBranchTarget *bt = (cmp->op == PIR_OP_CMP_GE_S || cmp->op == PIR_OP_CMP_GE_U)
                                        ? &term->targets[1] : &term->targets[0];
            if (param_idx < bt->arg_count && bt->args[param_idx].kind == PIR_OPER_VAL &&
                rv64_canon_val(alias, bt->args[param_idx].u.val) == v_next) {
                back_bt = bt;
            }
        } else if (cont_blk < nb && pred_cnt[cont_blk] == 1u &&
                   fn->blocks.data[cont_blk].insts.len == 1u) {
            const PirInst *ej = &fn->insts.data[fn->blocks.data[cont_blk].insts.data[0]];
            if (ej->op == PIR_OP_JMP && ej->targets[0].target == b &&
                param_idx < ej->targets[0].arg_count &&
                ej->targets[0].args[param_idx].kind == PIR_OPER_VAL &&
                rv64_canon_val(alias, ej->targets[0].args[param_idx].u.val) == v_next) {
                back_bt = &ej->targets[0];
            }
        }
        if (!back_bt) continue;

        int64_t min_c0 = is_sext ? ((w == 1u) ? INT8_MIN : INT16_MIN) : 0;
        int64_t max_c0 = is_sext ? ((w == 1u) ? (INT8_MAX - 1) : (INT16_MAX - 1))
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
                uint64_t c0_u = 0u;
                bool got_c0 = rv64_eval_const_u64(c, aop, &c0_u);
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
                                    got_c0 = rv64_eval_const_u64(c, &gpt->targets[gt].args[ppidx], &c0_u);
                                }
                            }
                        }
                    }
                }
                bool c0_ok = false;
                if (got_c0) {
                    if (add_w == 4u) {
                        int64_t c0_s = (int64_t)(int32_t)(uint32_t)c0_u;
                        c0_ok = (c0_s >= min_c0 && c0_s <= max_c0);
                    } else if (is_sext) {
                        int64_t c0_s = (int64_t)c0_u;
                        c0_ok = (c0_s >= min_c0 && c0_s <= max_c0);
                    } else {
                        c0_ok = (c0_u <= (uint64_t)max_c0);
                    }
                }
                if (!c0_ok) {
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
            uint8_t eb = is_sext
                ? ((w == 1u) ? (RV64_EXT_SEXT8 | RV64_EXT_SEXT16 | RV64_EXT_SEXT32)
                             : (RV64_EXT_SEXT16 | RV64_EXT_SEXT32))
                : ((w == 1u) ? (RV64_EXT_ZEXT8 | RV64_EXT_ZEXT16 | RV64_EXT_SEXT16 | RV64_EXT_ZEXT32 | RV64_EXT_SEXT32)
                             : (RV64_EXT_ZEXT16 | RV64_EXT_ZEXT32 | RV64_EXT_SEXT32));
            alias[v_next]  = v_add;
            alias[v_trunc] = v_add;
            c->inst_fused[niid] = 1u;
            c->inst_fused[tiid] = 1u;
            iv_proved_ext[iv]      |= eb;
            iv_proved_ext[v_add]   |= eb;
            iv_proved_ext[v_next]  |= eb;
            iv_proved_ext[v_trunc] |= eb;

            /* Deduplicate parallel narrow block param (e.g. %i16 alongside %i32 on same header). */
            for (uint32_t pi2 = 0u; pi2 < blk->params.len; ++pi2) {
                if (pi2 == param_idx || pi2 >= back_bt->arg_count) continue;
                PirValueId p2 = blk->params.data[pi2];
                if (p2 >= nv || alias[p2] != p2) continue;
                if (back_bt->args[pi2].kind != PIR_OPER_VAL ||
                    rv64_canon_val(alias, back_bt->args[pi2].u.val) != v_add) continue;
                uint8_t p2w = rv64_val_width(fn->values.data[p2].type);
                uint64_t p2mask = (p2w == 1u) ? 0xFFu : (p2w == 2u) ? 0xFFFFu
                                : (p2w == 4u) ? UINT64_C(0xFFFFFFFF) : UINT64_MAX;
                /* Verify every entry edge passes the exact same constant to pi2 as to param_idx. */
                bool dup_ok = true;
                for (uint32_t pb = 0u; pb < nb && dup_ok; ++pb) {
                    const PirBlock *pblk = &fn->blocks.data[pb];
                    if (pblk->insts.len == 0u) continue;
                    const PirInst *pt = &fn->insts.data[pblk->insts.data[pblk->insts.len - 1u]];
                    uint32_t nt = (pt->op == PIR_OP_BR) ? 2u
                                : (pt->op == PIR_OP_JMP || pt->op == PIR_OP_SWITCH) ? 1u : 0u;
                    for (uint32_t t = 0u; t < nt; ++t) {
                        if (pt->targets[t].target != b) continue;
                        if (&pt->targets[t] == back_bt) continue;
                        if (pi2 >= pt->targets[t].arg_count || param_idx >= pt->targets[t].arg_count) {
                            dup_ok = false; break;
                        }
                        uint64_t ca = 0u, cb = 0u;
                        if (!rv64_eval_const_u64(c, &pt->targets[t].args[param_idx], &ca) ||
                            !rv64_eval_const_u64(c, &pt->targets[t].args[pi2], &cb)) {
                            dup_ok = false; break;
                        }
                        if ((ca & p2mask) != (cb & p2mask)) { dup_ok = false; break; }
                    }
                }
                if (dup_ok) {
                    alias[p2] = iv;
                    iv_proved_ext[p2] |= eb;
                }
            }
        }
    }

    /* Pass 1c-2: Multi-block and unrolled bounded unsigned-subword counted IVs (w = 1, 2).
     * Proves 0 <= iv <= MAXW - S for wide IVs (i32/i64) stepped by constant S in [1..16]
     * whose backedge is guarded by iv+S < lim (lim <= MAXW) or iv+S <= orig_lim - S,
     * propagating ZEXT_W to iv, iv+k (0 <= k <= S), and deduplicating parallel narrow params. */
    for (uint32_t iv_pass = 0u; iv_pass < 2u; ++iv_pass) {
        for (uint32_t hb = 0u; hb < nb; ++hb) {
            const PirBlock *hblk = &fn->blocks.data[hb];
            if (hblk->params.len == 0u) continue;

            for (uint32_t pidx = 0u; pidx < hblk->params.len; ++pidx) {
                PirValueId iv_v = hblk->params.data[pidx];
                if (iv_v >= nv || alias[iv_v] != iv_v) continue;
                PirType iv_ty = fn->values.data[iv_v].type;
                if (iv_ty.kind != PIR_TYPE_SCALAR || pir_isel_is_fp_type(iv_ty)) continue;
                uint8_t add_w = rv64_val_width(iv_ty);
                if (add_w != 4u && add_w != 8u) continue;

                /* Find unique backedge passing add(iv_v, S) with 1 <= S <= 16. */
                const PirBranchTarget *back_bt = NULL;
                uint32_t back_pb = UINT32_MAX;
                PirValueId v_add = PIR_INVALID_ID;
                uint64_t step_s = 0u;
                uint32_t n_back = 0u;
                bool has_switch_in = false;
                uint32_t n_in_edges = 0u;

                for (uint32_t pb = 0u; pb < nb && !has_switch_in; ++pb) {
                    const PirBlock *pblk = &fn->blocks.data[pb];
                    if (pblk->insts.len == 0u) continue;
                    const PirInst *pt = &fn->insts.data[pblk->insts.data[pblk->insts.len - 1u]];
                    for (uint32_t sk = 0u; sk < pt->switch_case_count; ++sk) {
                        if (pt->switch_cases[sk].target.target == hb) {
                            has_switch_in = true;
                            break;
                        }
                    }
                    uint32_t nt = (pt->op == PIR_OP_BR) ? 2u
                                : (pt->op == PIR_OP_JMP || pt->op == PIR_OP_SWITCH) ? 1u : 0u;
                    for (uint32_t t = 0u; t < nt; ++t) {
                        if (pt->targets[t].target != hb) continue;
                        n_in_edges++;
                        if (pidx >= pt->targets[t].arg_count) continue;
                        const PirOperand *aop = &pt->targets[t].args[pidx];
                        if (aop->kind != PIR_OPER_VAL || aop->u.val >= nv) continue;
                        PirValueId av = rv64_canon_val(alias, aop->u.val);
                        PirInstId aiid = c->val_def_inst[av];
                        if (aiid == PIR_INVALID_ID) continue;
                        const PirInst *ai = &fn->insts.data[aiid];
                        uint64_t st_c = 0u;
                        if (ai->op == PIR_OP_ADD && !(ai->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) &&
                            ai->ty.kind == PIR_TYPE_SCALAR && rv64_val_width(ai->ty) == add_w &&
                            ai->operands[0].kind == PIR_OPER_VAL &&
                            rv64_canon_val(alias, ai->operands[0].u.val) == iv_v &&
                            rv64_eval_const_u64(c, &ai->operands[1], &st_c) &&
                            st_c >= 1u && st_c <= 16u) {
                            n_back++;
                            back_bt = &pt->targets[t];
                            back_pb = pb;
                            v_add   = av;
                            step_s  = st_c;
                        }
                    }
                }
                if (has_switch_in || n_back != 1u || n_in_edges < 2u || !back_bt) continue;

                /* Locate the BR instruction guarding the backedge (directly in back_pb or its sole_pred). */
                uint32_t lat_b = UINT32_MAX;
                bool back_on_true = false;
                {
                    const PirBlock *bpb = &fn->blocks.data[back_pb];
                    const PirInst *bt_term = &fn->insts.data[bpb->insts.data[bpb->insts.len - 1u]];
                    if (bt_term->op == PIR_OP_BR) {
                        lat_b = back_pb;
                        back_on_true = (&bt_term->targets[0] == back_bt);
                    } else if (bt_term->op == PIR_OP_JMP && bpb->insts.len == 1u &&
                               pred_cnt[back_pb] == 1u && sole_pred[back_pb] < nb) {
                        uint32_t spb = sole_pred[back_pb];
                        const PirBlock *spblk = &fn->blocks.data[spb];
                        if (spblk->insts.len > 0u) {
                            const PirInst *spt = &fn->insts.data[spblk->insts.data[spblk->insts.len - 1u]];
                            if (spt->op == PIR_OP_BR &&
                                (spt->targets[0].target == back_pb || spt->targets[1].target == back_pb) &&
                                spt->targets[0].target != spt->targets[1].target) {
                                lat_b = spb;
                                back_on_true = (spt->targets[0].target == back_pb);
                            }
                        }
                    }
                }
                if (lat_b == UINT32_MAX) continue;

                const PirBlock *lblk = &fn->blocks.data[lat_b];
                const PirInst *lterm = &fn->insts.data[lblk->insts.data[lblk->insts.len - 1u]];
                if (lterm->op != PIR_OP_BR || lterm->operands[0].kind != PIR_OPER_VAL ||
                    lterm->operands[0].u.val >= nv) continue;
                PirInstId lciid = c->val_def_inst[rv64_canon_val(alias, lterm->operands[0].u.val)];
                if (lciid == PIR_INVALID_ID) continue;
                const PirInst *lcmp = &fn->insts.data[lciid];
                if (lcmp->ty.kind != PIR_TYPE_SCALAR || rv64_val_width(lcmp->ty) != add_w) continue;

                /* Normalize branch guard into upper bound: v_add < lim (strict) or v_add <= lim. */
                const PirOperand *lim_op = NULL;
                bool is_strict = false;
                bool cmp_signed = false;
                bool lhs_is_add = (lcmp->operands[0].kind == PIR_OPER_VAL && lcmp->operands[0].u.val < nv &&
                                   rv64_canon_val(alias, lcmp->operands[0].u.val) == v_add);
                bool rhs_is_add = (lcmp->operands[1].kind == PIR_OPER_VAL && lcmp->operands[1].u.val < nv &&
                                   rv64_canon_val(alias, lcmp->operands[1].u.val) == v_add);
                if (lhs_is_add) {
                    lim_op = &lcmp->operands[1];
                    if ((lcmp->op == PIR_OP_CMP_LT_S || lcmp->op == PIR_OP_CMP_LT_U) && back_on_true) {
                        is_strict = true; cmp_signed = (lcmp->op == PIR_OP_CMP_LT_S);
                    } else if ((lcmp->op == PIR_OP_CMP_GE_S || lcmp->op == PIR_OP_CMP_GE_U) && !back_on_true) {
                        is_strict = true; cmp_signed = (lcmp->op == PIR_OP_CMP_GE_S);
                    } else if ((lcmp->op == PIR_OP_CMP_LE_S || lcmp->op == PIR_OP_CMP_LE_U) && back_on_true) {
                        is_strict = false; cmp_signed = (lcmp->op == PIR_OP_CMP_LE_S);
                    } else if ((lcmp->op == PIR_OP_CMP_GT_S || lcmp->op == PIR_OP_CMP_GT_U) && !back_on_true) {
                        is_strict = false; cmp_signed = (lcmp->op == PIR_OP_CMP_GT_S);
                    } else {
                        lim_op = NULL;
                    }
                } else if (rhs_is_add) {
                    lim_op = &lcmp->operands[0];
                    if ((lcmp->op == PIR_OP_CMP_GT_S || lcmp->op == PIR_OP_CMP_GT_U) && back_on_true) {
                        is_strict = true; cmp_signed = (lcmp->op == PIR_OP_CMP_GT_S);
                    } else if ((lcmp->op == PIR_OP_CMP_LE_S || lcmp->op == PIR_OP_CMP_LE_U) && !back_on_true) {
                        is_strict = true; cmp_signed = (lcmp->op == PIR_OP_CMP_LE_S);
                    } else if ((lcmp->op == PIR_OP_CMP_GE_S || lcmp->op == PIR_OP_CMP_GE_U) && back_on_true) {
                        is_strict = false; cmp_signed = (lcmp->op == PIR_OP_CMP_GE_S);
                    } else if ((lcmp->op == PIR_OP_CMP_LT_S || lcmp->op == PIR_OP_CMP_LT_U) && !back_on_true) {
                        is_strict = false; cmp_signed = (lcmp->op == PIR_OP_CMP_LT_S);
                    } else {
                        lim_op = NULL;
                    }
                }
                if (!lim_op) continue;

                /* Try tightest subword width w = 1 (u8), then w = 2 (u16). */
                uint8_t proved_w = 0u;
                for (uint8_t cand_w = 1u; cand_w <= 2u && proved_w == 0u; ++cand_w) {
                    uint64_t maxw = (cand_w == 1u) ? 255u : 65535u;
                    uint8_t zbit  = (cand_w == 1u) ? RV64_EXT_ZEXT8 : RV64_EXT_ZEXT16;
                    if (step_s > maxw) continue;
                    bool bound_ok = false;

                    uint64_t lim_c = 0u;
                    if (rv64_eval_const_u64(c, lim_op, &lim_c)) {
                        if (add_w == 4u && cmp_signed) {
                            int64_t ls = (int64_t)(int32_t)(uint32_t)lim_c;
                            int64_t max_lim = (int64_t)(maxw - step_s) + (is_strict ? 1 : 0);
                            if (ls >= 0 && ls <= max_lim) bound_ok = true;
                        } else if (cmp_signed) {
                            int64_t ls = (int64_t)lim_c;
                            int64_t max_lim = (int64_t)(maxw - step_s) + (is_strict ? 1 : 0);
                            if (ls >= 0 && ls <= max_lim) bound_ok = true;
                        } else {
                            uint64_t max_lim = (maxw - step_s) + (is_strict ? 1u : 0u);
                            if (lim_c <= max_lim) bound_ok = true;
                        }
                    } else if (is_strict && step_s == 1u) {
                        if (rv64_is_already_zext_subword(c, lim_op, cand_w) ||
                            (lim_op->kind == PIR_OPER_VAL && lim_op->u.val < nv &&
                             (iv_proved_ext[rv64_canon_val(alias, lim_op->u.val)] & zbit) != 0u)) {
                            bound_ok = true;
                        }
                    } else if (cmp_signed && lim_op->kind == PIR_OPER_VAL && lim_op->u.val < nv) {
                        /* Unrolled guard: lim = sub(orig_lim, K) with orig_lim <= MAXW and K >= S (-1 if strict). */
                        PirInstId siid = c->val_def_inst[rv64_canon_val(alias, lim_op->u.val)];
                        if (siid != PIR_INVALID_ID) {
                            const PirInst *sub_i = &fn->insts.data[siid];
                            uint64_t sub_k = 0u;
                            uint64_t need_k = is_strict ? (step_s - 1u) : step_s;
                            if (sub_i->op == PIR_OP_SUB && !(sub_i->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) &&
                                sub_i->ty.kind == PIR_TYPE_SCALAR && rv64_val_width(sub_i->ty) == add_w &&
                                rv64_eval_const_u64(c, &sub_i->operands[1], &sub_k) &&
                                sub_k >= need_k && sub_k <= maxw) {
                                const PirOperand *olim = &sub_i->operands[0];
                                if (rv64_is_already_zext_subword(c, olim, cand_w) ||
                                    (olim->kind == PIR_OPER_VAL && olim->u.val < nv &&
                                     (iv_proved_ext[rv64_canon_val(alias, olim->u.val)] & zbit) != 0u)) {
                                    bound_ok = true;
                                }
                            }
                        }
                    }
                    if (!bound_ok) continue;

                    /* Verify every entry edge (other than back_bt) passes 0 <= arg <= maxw - step_s. */
                    bool entries_ok = true;
                    uint32_t n_ent = 0u;
                    for (uint32_t pb = 0u; pb < nb && entries_ok; ++pb) {
                        const PirBlock *pblk = &fn->blocks.data[pb];
                        if (pblk->insts.len == 0u) continue;
                        const PirInst *pt = &fn->insts.data[pblk->insts.data[pblk->insts.len - 1u]];
                        uint32_t nt = (pt->op == PIR_OP_BR) ? 2u
                                    : (pt->op == PIR_OP_JMP || pt->op == PIR_OP_SWITCH) ? 1u : 0u;
                        for (uint32_t t = 0u; t < nt; ++t) {
                            if (pt->targets[t].target != hb) continue;
                            if (&pt->targets[t] == back_bt) continue;
                            if (pidx >= pt->targets[t].arg_count) { entries_ok = false; break; }
                            const PirOperand *aop = &pt->targets[t].args[pidx];
                            uint64_t c0_u = 0u;
                            bool e_ok = false;
                            if (rv64_eval_const_u64(c, aop, &c0_u)) {
                                if (add_w == 4u) {
                                    int64_t c0_s = (int64_t)(int32_t)(uint32_t)c0_u;
                                    e_ok = (c0_s >= 0 && (uint64_t)c0_s <= maxw - step_s);
                                } else {
                                    e_ok = (c0_u <= maxw - step_s);
                                }
                            } else if (step_s == 1u && aop->kind == PIR_OPER_VAL && aop->u.val < nv) {
                                PirValueId ev = rv64_canon_val(alias, aop->u.val);
                                if ((iv_proved_ext[ev] & zbit) != 0u) {
                                    /* Check if entry edge is guarded by ev < lim2 (lim2 <= maxw). */
                                    uint32_t gb = UINT32_MAX;
                                    bool g_true = false;
                                    if (pt->op == PIR_OP_BR) {
                                        gb = pb;
                                        g_true = (t == 0u);
                                    } else if (pt->op == PIR_OP_JMP && pblk->insts.len == 1u &&
                                               pred_cnt[pb] == 1u && sole_pred[pb] < nb) {
                                        uint32_t spb = sole_pred[pb];
                                        const PirBlock *spblk = &fn->blocks.data[spb];
                                        if (spblk->insts.len > 0u) {
                                            const PirInst *spt = &fn->insts.data[spblk->insts.data[spblk->insts.len - 1u]];
                                            if (spt->op == PIR_OP_BR &&
                                                (spt->targets[0].target == pb || spt->targets[1].target == pb) &&
                                                spt->targets[0].target != spt->targets[1].target) {
                                                gb = spb;
                                                g_true = (spt->targets[0].target == pb);
                                            }
                                        }
                                    }
                                    if (gb != UINT32_MAX) {
                                        const PirBlock *gblk = &fn->blocks.data[gb];
                                        const PirInst *gterm = &fn->insts.data[gblk->insts.data[gblk->insts.len - 1u]];
                                        if (gterm->operands[0].kind == PIR_OPER_VAL && gterm->operands[0].u.val < nv) {
                                            PirInstId gciid = c->val_def_inst[rv64_canon_val(alias, gterm->operands[0].u.val)];
                                            if (gciid != PIR_INVALID_ID) {
                                                const PirInst *gc = &fn->insts.data[gciid];
                                                const PirOperand *glim = NULL;
                                                if (gc->operands[0].kind == PIR_OPER_VAL && gc->operands[0].u.val < nv &&
                                                    rv64_canon_val(alias, gc->operands[0].u.val) == ev) {
                                                    if (((gc->op == PIR_OP_CMP_LT_S || gc->op == PIR_OP_CMP_LT_U) && g_true) ||
                                                        ((gc->op == PIR_OP_CMP_GE_S || gc->op == PIR_OP_CMP_GE_U) && !g_true)) {
                                                        glim = &gc->operands[1];
                                                    }
                                                } else if (gc->operands[1].kind == PIR_OPER_VAL && gc->operands[1].u.val < nv &&
                                                           rv64_canon_val(alias, gc->operands[1].u.val) == ev) {
                                                    if (((gc->op == PIR_OP_CMP_GT_S || gc->op == PIR_OP_CMP_GT_U) && g_true) ||
                                                        ((gc->op == PIR_OP_CMP_LE_S || gc->op == PIR_OP_CMP_LE_U) && !g_true)) {
                                                        glim = &gc->operands[0];
                                                    }
                                                }
                                                if (glim && (rv64_is_already_zext_subword(c, glim, cand_w) ||
                                                             (glim->kind == PIR_OPER_VAL && glim->u.val < nv &&
                                                              (iv_proved_ext[rv64_canon_val(alias, glim->u.val)] & zbit) != 0u))) {
                                                    e_ok = true;
                                                }
                                            }
                                        }
                                    }
                                }
                            }
                            if (!e_ok) { entries_ok = false; break; }
                            n_ent++;
                        }
                    }
                    if (entries_ok && n_ent > 0u) proved_w = cand_w;
                }
                if (proved_w == 0u) continue;

                uint8_t eb = (proved_w == 1u)
                    ? (RV64_EXT_ZEXT8 | RV64_EXT_ZEXT16 | RV64_EXT_SEXT16 | RV64_EXT_ZEXT32 | RV64_EXT_SEXT32)
                    : (RV64_EXT_ZEXT16 | RV64_EXT_ZEXT32 | RV64_EXT_SEXT32);
                iv_proved_ext[iv_v]  |= eb;
                iv_proved_ext[v_add] |= eb;

                /* Propagate proved ZEXT to iv_v + k (0 <= k <= step_s) and their trunc_W in hb and lat_b. */
                uint32_t scan_blks[2] = { hb, lat_b };
                uint32_t n_sblks = (lat_b == hb) ? 1u : 2u;
                for (uint32_t sb = 0u; sb < n_sblks; ++sb) {
                    const PirBlock *sblk = &fn->blocks.data[scan_blks[sb]];
                    for (uint32_t sj = 0u; sj < sblk->insts.len; ++sj) {
                        const PirInst *si = &fn->insts.data[sblk->insts.data[sj]];
                        if (si->results[0] == PIR_INVALID_ID || si->results[0] >= nv) continue;
                        if (si->op == PIR_OP_ADD && !(si->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) &&
                            si->ty.kind == PIR_TYPE_SCALAR && rv64_val_width(si->ty) == add_w &&
                            si->operands[0].kind == PIR_OPER_VAL && si->operands[0].u.val < nv &&
                            rv64_canon_val(alias, si->operands[0].u.val) == iv_v) {
                            uint64_t kv = 0u;
                            if (rv64_eval_const_u64(c, &si->operands[1], &kv) && kv <= step_s) {
                                iv_proved_ext[si->results[0]] |= eb;
                            }
                        } else if (si->op == PIR_OP_TRUNC && si->ty.kind == PIR_TYPE_SCALAR &&
                                   rv64_val_width(si->ty) == proved_w &&
                                   si->operands[0].kind == PIR_OPER_VAL && si->operands[0].u.val < nv) {
                            PirValueId tsrc = rv64_canon_val(alias, si->operands[0].u.val);
                            if ((iv_proved_ext[tsrc] & eb) == eb) {
                                iv_proved_ext[si->results[0]] |= eb;
                            }
                        }
                    }
                }

                /* Deduplicate parallel narrow block param (e.g. %up_920: i16 alongside %up_921: i32). */
                uint64_t pw_mask = (proved_w == 1u) ? 0xFFu : 0xFFFFu;
                for (uint32_t pi2 = 0u; pi2 < hblk->params.len; ++pi2) {
                    if (pi2 == pidx || pi2 >= back_bt->arg_count) continue;
                    PirValueId p2 = hblk->params.data[pi2];
                    if (p2 >= nv || alias[p2] != p2) continue;
                    if (fn->values.data[p2].type.kind != PIR_TYPE_SCALAR ||
                        rv64_val_width(fn->values.data[p2].type) != proved_w) continue;
                    /* Backedge arg for p2 must be v_add or trunc_W(v_add). */
                    if (back_bt->args[pi2].kind != PIR_OPER_VAL || back_bt->args[pi2].u.val >= nv) continue;
                    PirValueId b2v = rv64_canon_val(alias, back_bt->args[pi2].u.val);
                    bool back_match = (b2v == v_add);
                    if (!back_match) {
                        PirInstId b2i = c->val_def_inst[b2v];
                        if (b2i != PIR_INVALID_ID && fn->insts.data[b2i].op == PIR_OP_TRUNC &&
                            fn->insts.data[b2i].operands[0].kind == PIR_OPER_VAL &&
                            fn->insts.data[b2i].operands[0].u.val < nv &&
                            rv64_canon_val(alias, fn->insts.data[b2i].operands[0].u.val) == v_add) {
                            back_match = true;
                        }
                    }
                    if (!back_match) continue;

                    bool dup_ok = true;
                    for (uint32_t pb = 0u; pb < nb && dup_ok; ++pb) {
                        const PirBlock *pblk = &fn->blocks.data[pb];
                        if (pblk->insts.len == 0u) continue;
                        const PirInst *pt = &fn->insts.data[pblk->insts.data[pblk->insts.len - 1u]];
                        uint32_t nt = (pt->op == PIR_OP_BR) ? 2u
                                    : (pt->op == PIR_OP_JMP || pt->op == PIR_OP_SWITCH) ? 1u : 0u;
                        for (uint32_t t = 0u; t < nt; ++t) {
                            if (pt->targets[t].target != hb) continue;
                            if (&pt->targets[t] == back_bt) continue;
                            if (pi2 >= pt->targets[t].arg_count || pidx >= pt->targets[t].arg_count) {
                                dup_ok = false; break;
                            }
                            const PirOperand *wa = &pt->targets[t].args[pidx];
                            const PirOperand *na = &pt->targets[t].args[pi2];
                            uint64_t ca = 0u, cb = 0u;
                            if (rv64_eval_const_u64(c, wa, &ca) && rv64_eval_const_u64(c, na, &cb)) {
                                if ((ca & pw_mask) != (cb & pw_mask)) { dup_ok = false; break; }
                            } else if (wa->kind == PIR_OPER_VAL && na->kind == PIR_OPER_VAL &&
                                       wa->u.val < nv && na->u.val < nv) {
                                PirValueId wv = rv64_canon_val(alias, wa->u.val);
                                PirValueId nv2 = rv64_canon_val(alias, na->u.val);
                                bool vm = (wv == nv2);
                                if (!vm) {
                                    PirInstId ni2 = c->val_def_inst[nv2];
                                    if (ni2 != PIR_INVALID_ID && fn->insts.data[ni2].op == PIR_OP_TRUNC &&
                                        fn->insts.data[ni2].operands[0].kind == PIR_OPER_VAL &&
                                        fn->insts.data[ni2].operands[0].u.val < nv &&
                                        rv64_canon_val(alias, fn->insts.data[ni2].operands[0].u.val) == wv) {
                                        vm = true;
                                    }
                                }
                                if (!vm) { dup_ok = false; break; }
                            } else {
                                dup_ok = false; break;
                            }
                        }
                    }
                    if (dup_ok) {
                        alias[p2] = iv_v;
                        iv_proved_ext[p2] |= eb;
                    }
                }
            }
        }

        /* Propagate iv_proved_ext across non-loop merge block params (e.g. unroll epilogue)
         * and deduplicate parallel narrow merge params when all edges pass matching (trunc_W(x), x). */
        for (uint32_t mb = 0u; mb < nb; ++mb) {
            const PirBlock *mblk = &fn->blocks.data[mb];
            if (mblk->params.len == 0u) continue;
            bool has_sw = false;
            for (uint32_t pb = 0u; pb < nb && !has_sw; ++pb) {
                const PirBlock *pblk = &fn->blocks.data[pb];
                if (pblk->insts.len == 0u) continue;
                const PirInst *pt = &fn->insts.data[pblk->insts.data[pblk->insts.len - 1u]];
                for (uint32_t sk = 0u; sk < pt->switch_case_count; ++sk) {
                    if (pt->switch_cases[sk].target.target == mb) { has_sw = true; break; }
                }
            }
            if (has_sw) continue;

            for (uint32_t pi = 0u; pi < mblk->params.len; ++pi) {
                PirValueId pv = mblk->params.data[pi];
                if (pv >= nv || alias[pv] != pv) continue;
                uint8_t common = RV64_EXT_ALL;
                uint32_t n_e = 0u;
                for (uint32_t pb = 0u; pb < nb && common != 0u; ++pb) {
                    const PirBlock *pblk = &fn->blocks.data[pb];
                    if (pblk->insts.len == 0u) continue;
                    const PirInst *pt = &fn->insts.data[pblk->insts.data[pblk->insts.len - 1u]];
                    uint32_t nt = (pt->op == PIR_OP_BR) ? 2u
                                : (pt->op == PIR_OP_JMP || pt->op == PIR_OP_SWITCH) ? 1u : 0u;
                    for (uint32_t t = 0u; t < nt; ++t) {
                        if (pt->targets[t].target != mb) continue;
                        if (pi >= pt->targets[t].arg_count) { common = 0u; break; }
                        const PirOperand *aop = &pt->targets[t].args[pi];
                        uint64_t cv_u = 0u;
                        if (rv64_eval_const_u64(c, aop, &cv_u)) {
                            common &= rv64_imm_ext_mask(cv_u);
                        } else if (aop->kind == PIR_OPER_VAL && aop->u.val < nv) {
                            common &= iv_proved_ext[rv64_canon_val(alias, aop->u.val)];
                        } else {
                            common = 0u;
                        }
                        n_e++;
                    }
                }
                if (n_e > 0u && common != 0u) {
                    iv_proved_ext[pv] |= common;
                }
            }

            for (uint32_t pi = 0u; pi < mblk->params.len; ++pi) {
                PirValueId pw_v = mblk->params.data[pi];
                if (pw_v >= nv || alias[pw_v] != pw_v) continue;
                uint8_t ww = rv64_val_width(fn->values.data[pw_v].type);
                if (ww != 4u && ww != 8u) continue;
                for (uint32_t pi2 = 0u; pi2 < mblk->params.len; ++pi2) {
                    if (pi2 == pi) continue;
                    PirValueId p2 = mblk->params.data[pi2];
                    if (p2 >= nv || alias[p2] != p2) continue;
                    uint8_t nw = rv64_val_width(fn->values.data[p2].type);
                    if (nw != 1u && nw != 2u) continue;
                    uint8_t need_z = (nw == 1u) ? RV64_EXT_ZEXT8 : RV64_EXT_ZEXT16;
                    if ((iv_proved_ext[pw_v] & need_z) == 0u) continue;
                    uint64_t nmask = (nw == 1u) ? 0xFFu : 0xFFFFu;
                    bool match_all = true;
                    uint32_t n_e = 0u;
                    for (uint32_t pb = 0u; pb < nb && match_all; ++pb) {
                        const PirBlock *pblk = &fn->blocks.data[pb];
                        if (pblk->insts.len == 0u) continue;
                        const PirInst *pt = &fn->insts.data[pblk->insts.data[pblk->insts.len - 1u]];
                        uint32_t nt = (pt->op == PIR_OP_BR) ? 2u
                                    : (pt->op == PIR_OP_JMP || pt->op == PIR_OP_SWITCH) ? 1u : 0u;
                        for (uint32_t t = 0u; t < nt; ++t) {
                            if (pt->targets[t].target != mb) continue;
                            if (pi >= pt->targets[t].arg_count || pi2 >= pt->targets[t].arg_count) {
                                match_all = false; break;
                            }
                            const PirOperand *wa = &pt->targets[t].args[pi];
                            const PirOperand *na = &pt->targets[t].args[pi2];
                            uint64_t ca = 0u, cb = 0u;
                            if (rv64_eval_const_u64(c, wa, &ca) && rv64_eval_const_u64(c, na, &cb)) {
                                if ((ca & nmask) != (cb & nmask)) { match_all = false; break; }
                            } else if (wa->kind == PIR_OPER_VAL && na->kind == PIR_OPER_VAL &&
                                       wa->u.val < nv && na->u.val < nv) {
                                PirValueId wv = rv64_canon_val(alias, wa->u.val);
                                PirValueId nv2 = rv64_canon_val(alias, na->u.val);
                                bool vm = (wv == nv2);
                                if (!vm) {
                                    PirInstId ni2 = c->val_def_inst[nv2];
                                    if (ni2 != PIR_INVALID_ID && fn->insts.data[ni2].op == PIR_OP_TRUNC &&
                                        fn->insts.data[ni2].operands[0].kind == PIR_OPER_VAL &&
                                        fn->insts.data[ni2].operands[0].u.val < nv &&
                                        rv64_canon_val(alias, fn->insts.data[ni2].operands[0].u.val) == wv) {
                                        vm = true;
                                    }
                                }
                                if (!vm) { match_all = false; break; }
                            } else {
                                match_all = false; break;
                            }
                            n_e++;
                        }
                    }
                    if (match_all && n_e > 0u) {
                        alias[p2] = pw_v;
                        iv_proved_ext[p2] |= iv_proved_ext[pw_v];
                    }
                }
            }
        }
    }

    /* Apply canonical aliases directly to val_vreg[]. */
    for (uint32_t v = 0u; v < nv; ++v) {
        PirValueId r = rv64_canon_val(alias, v);
        if (r != v) c->val_vreg[v] = c->val_vreg[r];
    }

    /* Suppress dead pure ops after aliasing. */
    rv64_recompute_uses(c, alias);
    for (uint32_t pass = 0u; pass < 3u; ++pass) {
        bool any = false;
        for (uint32_t iid = 0u; iid < ni; ++iid) {
            if (c->inst_fused[iid]) continue;
            const PirInst *inst = &fn->insts.data[iid];
            if (inst->results[0] == PIR_INVALID_ID || inst->results[0] >= nv) continue;
            if (c->val_uses[rv64_canon_val(alias, inst->results[0])] > 0u) continue;
            if (!pir_isel_inst_can_trap(inst) &&
                (inst->op == PIR_OP_TRUNC || inst->op == PIR_OP_ZEXT || inst->op == PIR_OP_SEXT ||
                 inst->op == PIR_OP_SHL || inst->op == PIR_OP_PTR_ADD ||
                 inst->op == PIR_OP_ADD || inst->op == PIR_OP_SUB)) {
                c->inst_fused[iid] = 1u;
                any = true;
            }
        }
        if (!any) break;
        rv64_recompute_uses(c, alias);
    }

    /* Pass 1d: 64-bit demanded-bits backward fixed-point to elide dead subword SEXT/ZEXT. */
    bool dem_converged = false;
    for (uint32_t iter = 0u; iter < 256u; ++iter) {
        bool changed = false;
        for (uint32_t bi = nb; bi > 0u; --bi) {
            uint32_t b = bi - 1u;
            const PirBlock *blk = &fn->blocks.data[b];
            for (uint32_t j = blk->insts.len; j > 0u; --j) {
                PirInstId iid = blk->insts.data[j - 1u];
                if (c->inst_fused[iid]) continue;
                const PirInst *inst = &fn->insts.data[iid];
                uint64_t dm = (inst->results[0] != PIR_INVALID_ID && inst->results[0] < nv)
                              ? c->val_demanded[rv64_canon_val(alias, inst->results[0])] : UINT64_MAX;

                uint32_t nt = (inst->op == PIR_OP_BR) ? 2u
                            : (inst->op == PIR_OP_JMP || inst->op == PIR_OP_SWITCH) ? 1u : 0u;
                for (uint32_t t = 0u; t < nt; ++t) {
                    const PirBlock *tb = &fn->blocks.data[inst->targets[t].target];
                    for (uint32_t a = 0u; a < inst->targets[t].arg_count && a < tb->params.len; ++a) {
                        if (inst->targets[t].args[a].kind == PIR_OPER_VAL &&
                            inst->targets[t].args[a].u.val < nv && tb->params.data[a] < nv) {
                            PirValueId av = rv64_canon_val(alias, inst->targets[t].args[a].u.val);
                            uint64_t pd = c->val_demanded[rv64_canon_val(alias, tb->params.data[a])];
                            if ((c->val_demanded[av] | pd) != c->val_demanded[av]) {
                                c->val_demanded[av] |= pd;
                                changed = true;
                            }
                        }
                    }
                }
                for (uint32_t k = 0u; k < inst->switch_case_count; ++k) {
                    const PirBranchTarget *bt = &inst->switch_cases[k].target;
                    const PirBlock *tb = &fn->blocks.data[bt->target];
                    for (uint32_t a = 0u; a < bt->arg_count && a < tb->params.len; ++a) {
                        if (bt->args[a].kind == PIR_OPER_VAL &&
                            bt->args[a].u.val < nv && tb->params.data[a] < nv) {
                            PirValueId av = rv64_canon_val(alias, bt->args[a].u.val);
                            uint64_t pd = c->val_demanded[rv64_canon_val(alias, tb->params.data[a])];
                            if ((c->val_demanded[av] | pd) != c->val_demanded[av]) {
                                c->val_demanded[av] |= pd;
                                changed = true;
                            }
                        }
                    }
                }

                uint64_t op_dm[4] = { UINT64_MAX, UINT64_MAX, UINT64_MAX, UINT64_MAX };
                if (inst->ty.kind == PIR_TYPE_SCALAR || inst->op == PIR_OP_RET) {
                switch ((unsigned)inst->op) {
                    case PIR_OP_TRUNC: {
                        uint8_t dw = rv64_val_width(inst->ty);
                        uint64_t wmask = (dw == 1u) ? 0xFFu : (dw == 2u) ? 0xFFFFu
                                       : (dw == 4u) ? UINT64_C(0xFFFFFFFF) : UINT64_MAX;
                        op_dm[0] = dm & wmask;
                        break;
                    }
                    case PIR_OP_ZEXT: {
                        uint8_t sw = rv64_val_width(inst->operands[0].type);
                        uint64_t wmask = (sw == 1u) ? 0xFFu : (sw == 2u) ? 0xFFFFu
                                       : (sw == 4u) ? UINT64_C(0xFFFFFFFF) : UINT64_MAX;
                        op_dm[0] = dm & wmask;
                        break;
                    }
                    case PIR_OP_SEXT: {
                        uint8_t sw = rv64_val_width(inst->operands[0].type);
                        uint64_t wmask = (sw == 1u) ? 0xFFu : (sw == 2u) ? 0xFFFFu
                                       : (sw == 4u) ? UINT64_C(0xFFFFFFFF) : UINT64_MAX;
                        op_dm[0] = ((dm & ~wmask) == 0u) ? (dm & wmask) : wmask;
                        break;
                    }
                    case PIR_OP_ADD:
                    case PIR_OP_SUB:
                    case PIR_OP_MUL:
                        if (!(inst->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U))) {
                            uint64_t cm = rv64_demanded_carry_mask(dm);
                            op_dm[0] = cm;
                            op_dm[1] = cm;
                        }
                        break;
                    case PIR_OP_AND: {
                        uint64_t k0 = 0u, k1 = 0u;
                        bool h0 = rv64_eval_const_u64(c, &inst->operands[0], &k0);
                        bool h1 = rv64_eval_const_u64(c, &inst->operands[1], &k1);
                        if (rv64_val_width(inst->ty) == 4u) {
                            if (h0) k0 = (uint64_t)(int64_t)(int32_t)(uint32_t)k0;
                            if (h1) k1 = (uint64_t)(int64_t)(int32_t)(uint32_t)k1;
                        }
                        op_dm[0] = h1 ? (dm & k1) : dm;
                        op_dm[1] = h0 ? (dm & k0) : dm;
                        break;
                    }
                    case PIR_OP_OR:
                    case PIR_OP_XOR:
                        op_dm[0] = dm;
                        op_dm[1] = dm;
                        break;
                    case PIR_OP_SHL:
                        if (!(inst->flags & PIR_FLAG_TRAP)) {
                            uint64_t sh = 0u;
                            uint32_t bits = (uint32_t)rv64_val_width(inst->ty) * 8u;
                            if (rv64_eval_const_u64(c, &inst->operands[1], &sh) && sh < bits) {
                                uint64_t eff_dm = dm;
                                if (bits == 32u && (dm & ~UINT64_C(0xFFFFFFFF)) != 0u) {
                                    eff_dm = (dm & UINT64_C(0xFFFFFFFF)) | (UINT64_C(1) << 31u);
                                }
                                op_dm[0] = eff_dm >> sh;
                            }
                        }
                        break;
                    case PIR_OP_SELECT:
                        op_dm[0] = UINT64_MAX;
                        op_dm[1] = dm;
                        op_dm[2] = dm;
                        break;
                    case PIR_OP_STORE: {
                        uint8_t sw = rv64_val_width(inst->ty);
                        op_dm[0] = (sw == 1u) ? 0xFFu : (sw == 2u) ? 0xFFFFu
                                 : (sw == 4u) ? UINT64_C(0xFFFFFFFF) : UINT64_MAX;
                        op_dm[1] = UINT64_MAX;
                        break;
                    }
                    case PIR_OP_RET:
                        if (inst->operand_count == 1u &&
                            (fn->attrs & (PIR_FATTR_RET_SIGNEXT | PIR_FATTR_RET_ZEROEXT)) != 0u) {
                            PirType rty = pir_fn_ret_type(fn, 0u);
                            if (rty.kind == PIR_TYPE_SCALAR &&
                                (rty.u.scalar == PIR_SCALAR_I8 || rty.u.scalar == PIR_SCALAR_I16)) {
                                op_dm[0] = (rty.u.scalar == PIR_SCALAR_I8) ? 0xFFu : 0xFFFFu;
                            }
                        }
                        break;
                    default:
                        break;
                }
                }

                for (uint32_t k = 0u; k < inst->operand_count; ++k) {
                    if (inst->operands[k].kind == PIR_OPER_VAL && inst->operands[k].u.val < nv) {
                        PirValueId ov = rv64_canon_val(alias, inst->operands[k].u.val);
                        uint64_t d = (k < 4u) ? op_dm[k] : UINT64_MAX;
                        if ((c->val_demanded[ov] | d) != c->val_demanded[ov]) {
                            c->val_demanded[ov] |= d;
                            changed = true;
                        }
                    }
                }
            }
        }
        if (!changed) {
            dem_converged = true;
            break;
        }
    }

    if (!dem_converged) {
        for (uint32_t v = 0u; v < nv; ++v) c->val_demanded[v] = UINT64_MAX;
    } else {
        for (uint32_t iid = 0u; iid < ni; ++iid) {
            if (c->inst_fused[iid]) continue;
            const PirInst *inst = &fn->insts.data[iid];
            if ((inst->op == PIR_OP_SEXT || inst->op == PIR_OP_ZEXT) &&
                inst->ty.kind == PIR_TYPE_SCALAR &&
                inst->operand_count == 1u && inst->operands[0].kind == PIR_OPER_VAL &&
                inst->results[0] != PIR_INVALID_ID && inst->results[0] < nv) {
                uint8_t sw = rv64_val_width(inst->operands[0].type);
                if (sw == 1u || sw == 2u) {
                    uint64_t wmask = (sw == 1u) ? 0xFFu : 0xFFFFu;
                    if ((c->val_demanded[rv64_canon_val(alias, inst->results[0])] & ~wmask) == 0u) {
                        c->ext_elided[iid] = 1u;
                    }
                }
            }
        }
    }

    /* Pass 2a-1: Multi-use + across-block-param sext(load i8/i16) and zext.i64(load i32).
     * Backward fixed-point tracks which i8/i16 values (including block params) only feed
     * SEXT/SITOFP (plus width-neutral store/trunc/elided-ext) and never need unsigned upper bits. */
    uint8_t *val_wants_sext = (uint8_t *)calloc((size_t)nv + 1u, sizeof(uint8_t));
    uint8_t *val_wants_zext = (uint8_t *)calloc((size_t)nv + 1u, sizeof(uint8_t));
    if (!val_wants_sext || !val_wants_zext) abort();

    for (uint32_t b = 0u; b < nb; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            if (c->inst_fused[iid]) continue;
            const PirInst *inst = &fn->insts.data[iid];
            for (uint32_t k = 0u; k < inst->operand_count; ++k) {
                if (inst->operands[k].kind != PIR_OPER_VAL || inst->operands[k].u.val >= nv) continue;
                PirValueId lv = rv64_canon_val(alias, inst->operands[k].u.val);
                if (fn->values.data[lv].type.kind != PIR_TYPE_SCALAR ||
                    pir_isel_is_fp_type(fn->values.data[lv].type)) continue;
                uint8_t lw = rv64_val_width(fn->values.data[lv].type);
                if (lw != 1u && lw != 2u) continue;
                if ((inst->op == PIR_OP_ZEXT || inst->op == PIR_OP_SEXT) &&
                    k == 0u && c->ext_elided[iid]) {
                    /* Demanded-bits proved upper bits unused: neutral. */
                } else if (inst->op == PIR_OP_SEXT && k == 0u) {
                    val_wants_sext[lv] = 1u;
                } else if (inst->op == PIR_OP_SITOFP && k == 0u) {
                    val_wants_sext[lv] = 1u;
                } else if (inst->op == PIR_OP_STORE && k == 0u && rv64_val_width(inst->ty) <= lw) {
                    /* Store only reads low lw bytes. */
                } else if (inst->op == PIR_OP_TRUNC && k == 0u && rv64_val_width(inst->ty) <= lw) {
                    /* Truncate <= lw bytes. */
                } else if (inst->op == PIR_OP_COPY && k == 0u &&
                           inst->results[0] != PIR_INVALID_ID && inst->results[0] < nv &&
                           rv64_val_width(inst->ty) == lw) {
                    /* Propagated in backward fixed-point below. */
                } else {
                    val_wants_zext[lv] = 1u;
                }
            }
        }
    }
    for (uint32_t iter = 0u; iter < 64u; ++iter) {
        bool chg = false;
        for (uint32_t b = 0u; b < nb; ++b) {
            const PirBlock *blk = &fn->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                PirInstId iid = blk->insts.data[j];
                if (c->inst_fused[iid]) continue;
                const PirInst *inst = &fn->insts.data[iid];
                if (inst->op == PIR_OP_COPY && inst->operand_count >= 1u &&
                    inst->operands[0].kind == PIR_OPER_VAL && inst->operands[0].u.val < nv &&
                    inst->results[0] != PIR_INVALID_ID && inst->results[0] < nv) {
                    PirValueId sv = rv64_canon_val(alias, inst->operands[0].u.val);
                    PirValueId dv = rv64_canon_val(alias, inst->results[0]);
                    uint8_t sw = rv64_val_width(fn->values.data[sv].type);
                    if ((sw == 1u || sw == 2u) && rv64_val_width(fn->values.data[dv].type) == sw) {
                        if (val_wants_sext[dv] && !val_wants_sext[sv]) { val_wants_sext[sv] = 1u; chg = true; }
                        if (val_wants_zext[dv] && !val_wants_zext[sv]) { val_wants_zext[sv] = 1u; chg = true; }
                    }
                }
                uint32_t nt = (inst->op == PIR_OP_BR) ? 2u
                            : (inst->op == PIR_OP_JMP || inst->op == PIR_OP_SWITCH) ? 1u : 0u;
                for (uint32_t t = 0u; t < nt; ++t) {
                    const PirBlock *tb = &fn->blocks.data[inst->targets[t].target];
                    for (uint32_t a = 0u; a < inst->targets[t].arg_count && a < tb->params.len; ++a) {
                        if (inst->targets[t].args[a].kind != PIR_OPER_VAL ||
                            inst->targets[t].args[a].u.val >= nv || tb->params.data[a] >= nv) continue;
                        PirValueId av = rv64_canon_val(alias, inst->targets[t].args[a].u.val);
                        PirValueId pv = rv64_canon_val(alias, tb->params.data[a]);
                        uint8_t aw = rv64_val_width(fn->values.data[av].type);
                        if (aw != 1u && aw != 2u) continue;
                        if (rv64_val_width(fn->values.data[pv].type) != aw) {
                            if (!val_wants_zext[av]) { val_wants_zext[av] = 1u; chg = true; }
                        } else {
                            if (val_wants_sext[pv] && !val_wants_sext[av]) { val_wants_sext[av] = 1u; chg = true; }
                            if (val_wants_zext[pv] && !val_wants_zext[av]) { val_wants_zext[av] = 1u; chg = true; }
                        }
                    }
                }
                for (uint32_t k = 0u; k < inst->switch_case_count; ++k) {
                    const PirBranchTarget *bt = &inst->switch_cases[k].target;
                    const PirBlock *tb = &fn->blocks.data[bt->target];
                    for (uint32_t a = 0u; a < bt->arg_count && a < tb->params.len; ++a) {
                        if (bt->args[a].kind != PIR_OPER_VAL ||
                            bt->args[a].u.val >= nv || tb->params.data[a] >= nv) continue;
                        PirValueId av = rv64_canon_val(alias, bt->args[a].u.val);
                        PirValueId pv = rv64_canon_val(alias, tb->params.data[a]);
                        uint8_t aw = rv64_val_width(fn->values.data[av].type);
                        if (aw != 1u && aw != 2u) continue;
                        if (rv64_val_width(fn->values.data[pv].type) != aw) {
                            if (!val_wants_zext[av]) { val_wants_zext[av] = 1u; chg = true; }
                        } else {
                            if (val_wants_sext[pv] && !val_wants_sext[av]) { val_wants_sext[av] = 1u; chg = true; }
                            if (val_wants_zext[pv] && !val_wants_zext[av]) { val_wants_zext[av] = 1u; chg = true; }
                        }
                    }
                }
            }
        }
        if (!chg) break;
    }
    for (uint32_t iid = 0u; iid < ni; ++iid) {
        if (c->inst_fused[iid]) continue;
        const PirInst *ld = &fn->insts.data[iid];
        if (ld->op != PIR_OP_LOAD || ld->ty.kind != PIR_TYPE_SCALAR || pir_isel_is_fp_type(ld->ty)) continue;
        uint8_t lw = rv64_val_width(ld->ty);
        if ((lw == 1u || lw == 2u) && ld->results[0] != PIR_INVALID_ID && ld->results[0] < nv) {
            PirValueId lv = rv64_canon_val(alias, ld->results[0]);
            if (val_wants_sext[lv] && !val_wants_zext[lv]) {
                c->load_signed_ext[iid] = 1u;
            }
        }
    }
    for (uint32_t iid = 0u; iid < ni; ++iid) {
        if (c->inst_fused[iid]) continue;
        const PirInst *inst = &fn->insts.data[iid];
        if (inst->op == PIR_OP_SEXT && inst->ty.kind == PIR_TYPE_SCALAR && inst->operand_count == 1u &&
            inst->operands[0].kind == PIR_OPER_VAL && inst->operands[0].u.val < nv &&
            inst->results[0] != PIR_INVALID_ID && inst->results[0] < nv &&
            alias[inst->results[0]] == inst->results[0]) {
            PirValueId lv = rv64_canon_val(alias, inst->operands[0].u.val);
            PirInstId liid = c->val_def_inst[lv];
            if (liid != PIR_INVALID_ID && c->load_signed_ext[liid]) {
                c->val_vreg[inst->results[0]] = c->val_vreg[lv];
                alias[inst->results[0]] = lv;
                c->inst_fused[iid] = 1u;
            }
        } else if (inst->op == PIR_OP_ZEXT && inst->ty.kind == PIR_TYPE_SCALAR && inst->operand_count == 1u &&
                   inst->operands[0].kind == PIR_OPER_VAL &&
                   rv64_val_width(inst->operands[0].type) == 4u &&
                   rv64_val_width(inst->ty) == 8u) {
            PirValueId lv = rv64_canon_val(alias, inst->operands[0].u.val);
            PirInstId liid = c->val_def_inst[lv];
            if (liid != PIR_INVALID_ID && c->val_uses[lv] == 1u && !c->is_fusion_root[liid]) {
                const PirInst *ld = &fn->insts.data[liid];
                if (ld->op == PIR_OP_LOAD && ld->ty.kind == PIR_TYPE_SCALAR &&
                    rv64_val_width(ld->ty) == 4u && !pir_isel_is_fp_type(ld->ty)) {
                    c->load_zext32[liid] = 1u;
                }
            }
        }
    }
    free(val_wants_sext);
    free(val_wants_zext);

    /* Pass 2a-2: Forward iterative fixed-point extension mask (LP64D params, ops, block params). */
    uint8_t *is_bparam = (uint8_t *)calloc((size_t)nv + 1u, sizeof(uint8_t));
    uint8_t *bparam_has_edge = (uint8_t *)calloc((size_t)nv + 1u, sizeof(uint8_t));
    if (!is_bparam || !bparam_has_edge) abort();

    for (uint32_t b = 0u; b < nb; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t p = 0u; p < blk->params.len; ++p) {
            PirValueId pv = blk->params.data[p];
            if (pv < nv) {
                is_bparam[pv] = 1u;
                c->val_ext_mask[pv] = RV64_EXT_ALL;
            }
        }
    }
    for (uint32_t b = 0u; b < nb; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        if (blk->insts.len == 0u) continue;
        const PirInst *term = &fn->insts.data[blk->insts.data[blk->insts.len - 1u]];
        uint32_t nt = (term->op == PIR_OP_BR) ? 2u
                    : (term->op == PIR_OP_JMP || term->op == PIR_OP_SWITCH) ? 1u : 0u;
        for (uint32_t t = 0u; t < nt; ++t) {
            const PirBlock *tb = &fn->blocks.data[term->targets[t].target];
            for (uint32_t a = 0u; a < term->targets[t].arg_count && a < tb->params.len; ++a) {
                if (tb->params.data[a] < nv) bparam_has_edge[tb->params.data[a]] = 1u;
            }
        }
        for (uint32_t k = 0u; k < term->switch_case_count; ++k) {
            const PirBranchTarget *bt = &term->switch_cases[k].target;
            const PirBlock *tb = &fn->blocks.data[bt->target];
            for (uint32_t a = 0u; a < bt->arg_count && a < tb->params.len; ++a) {
                if (tb->params.data[a] < nv) bparam_has_edge[tb->params.data[a]] = 1u;
            }
        }
    }
    for (uint32_t v = 0u; v < nv; ++v) {
        if (is_bparam[v] && !bparam_has_edge[v]) c->val_ext_mask[v] = 0u;
    }

    /* Function parameter LP64D ABI guarantees. */
    for (uint32_t i = 0u; i < fn->param_count; ++i) {
        const PirParamDecl *pd = &fn->params[i];
        if (pd->val_id >= nv || pd->type.kind != PIR_TYPE_SCALAR || pir_isel_is_fp_type(pd->type)) continue;
        uint8_t pw = rv64_val_width(pd->type);
        uint8_t pm = 0u;
        if (pw == 4u) {
            pm = ((pd->attrs & PIR_PATTR_ZEROEXT) != 0u) ? RV64_EXT_ZEXT32 : RV64_EXT_SEXT32;
        } else if (pw == 2u) {
            if ((pd->attrs & PIR_PATTR_SIGNEXT) != 0u) pm = RV64_EXT_SEXT16 | RV64_EXT_SEXT32;
            else if ((pd->attrs & PIR_PATTR_ZEROEXT) != 0u) pm = RV64_EXT_ZEXT16 | RV64_EXT_ZEXT32 | RV64_EXT_SEXT32;
        } else if (pw == 1u) {
            if ((pd->attrs & PIR_PATTR_SIGNEXT) != 0u) pm = RV64_EXT_SEXT8 | RV64_EXT_SEXT16 | RV64_EXT_SEXT32;
            else if ((pd->attrs & PIR_PATTR_ZEROEXT) != 0u) pm = RV64_EXT_ZEXT8 | RV64_EXT_ZEXT16 | RV64_EXT_SEXT16 | RV64_EXT_ZEXT32 | RV64_EXT_SEXT32;
        }
        c->val_ext_mask[pd->val_id] = pm;
    }

    /* Flatten alias[] once so Pass 2a-2 reads canonical masks in O(1) without per-block V scans. */
    for (uint32_t v = 0u; v < nv; ++v) {
        alias[v] = rv64_canon_val(alias, v);
    }

    bool ext_converged = false;
    for (uint32_t iter = 0u; iter < 256u; ++iter) {
        bool changed = false;
        for (uint32_t b = 0u; b < nb; ++b) {
            const PirBlock *blk = &fn->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                PirInstId iid = blk->insts.data[j];
                const PirInst *inst = &fn->insts.data[iid];
                if (inst->results[0] != PIR_INVALID_ID && inst->results[0] < nv &&
                    !c->inst_fused[iid] && inst->ty.kind == PIR_TYPE_SCALAR) {
                    PirValueId rv = inst->results[0];
                    uint8_t dw = rv64_val_width(inst->ty);
                    uint8_t m = 0u;
                    switch ((unsigned)inst->op) {
                        case PIR_OP_CONST:
                            if (!pir_isel_is_fp_type(inst->ty) && inst->operands[0].kind == PIR_OPER_IMM_INT) {
                                uint64_t v = pir_isel_eval_imm_u64(&inst->operands[0]);
                                if (dw == 4u) v = (uint64_t)(int64_t)(int32_t)(uint32_t)v;
                                m = rv64_imm_ext_mask(v);
                            }
                            break;
                        case PIR_OP_LOAD:
                            if (!pir_isel_is_fp_type(inst->ty)) {
                                if (dw == 1u) {
                                    m = c->load_signed_ext[iid]
                                        ? (RV64_EXT_SEXT8 | RV64_EXT_SEXT16 | RV64_EXT_SEXT32)
                                        : (RV64_EXT_ZEXT8 | RV64_EXT_ZEXT16 | RV64_EXT_SEXT16 | RV64_EXT_ZEXT32 | RV64_EXT_SEXT32);
                                } else if (dw == 2u) {
                                    m = c->load_signed_ext[iid]
                                        ? (RV64_EXT_SEXT16 | RV64_EXT_SEXT32)
                                        : (RV64_EXT_ZEXT16 | RV64_EXT_ZEXT32 | RV64_EXT_SEXT32);
                                } else if (dw == 4u) {
                                    m = c->load_zext32[iid] ? RV64_EXT_ZEXT32 : RV64_EXT_SEXT32;
                                }
                            }
                            break;
                        case PIR_OP_ATOMIC_LOAD:
                            if (dw == 1u)      m = RV64_EXT_ZEXT8 | RV64_EXT_ZEXT16 | RV64_EXT_SEXT16 | RV64_EXT_ZEXT32 | RV64_EXT_SEXT32;
                            else if (dw == 2u) m = RV64_EXT_ZEXT16 | RV64_EXT_ZEXT32 | RV64_EXT_SEXT32;
                            else if (dw == 4u) m = RV64_EXT_SEXT32;
                            break;
                        case PIR_OP_CMP_EQ:   case PIR_OP_CMP_NE:
                        case PIR_OP_CMP_LT_S: case PIR_OP_CMP_LE_S: case PIR_OP_CMP_GT_S: case PIR_OP_CMP_GE_S:
                        case PIR_OP_CMP_LT_U: case PIR_OP_CMP_LE_U: case PIR_OP_CMP_GT_U: case PIR_OP_CMP_GE_U:
                        case PIR_OP_FCMP_OEQ: case PIR_OP_FCMP_ONE:
                        case PIR_OP_FCMP_OLT: case PIR_OP_FCMP_OLE: case PIR_OP_FCMP_OGT: case PIR_OP_FCMP_OGE:
                        case PIR_OP_FCMP_UEQ: case PIR_OP_FCMP_UNE:
                        case PIR_OP_FCMP_ULT: case PIR_OP_FCMP_ULE: case PIR_OP_FCMP_UGT: case PIR_OP_FCMP_UGE:
                            m = RV64_EXT_ALL;
                            break;
                        case PIR_OP_COPY:
                            m = rv64_op_ext_mask_aliased(c, alias, &inst->operands[0]);
                            break;
                        case PIR_OP_SUB: {
                            if (dw == 4u) m = RV64_EXT_SEXT32;
                            uint64_t k0 = 0u;
                            if ((dw == 4u || dw == 8u) &&
                                rv64_eval_const_u64(c, &inst->operands[0], &k0) &&
                                k0 <= UINT64_C(0xFFFF) &&
                                inst->operands[1].kind == PIR_OPER_VAL) {
                                PirValueId v1 = rv64_canon_val(alias, inst->operands[1].u.val);
                                PirInstId i1 = c->val_def_inst[v1];
                                uint64_t max1 = UINT64_MAX;
                                if (i1 != PIR_INVALID_ID && fn->insts.data[i1].op == PIR_OP_AND) {
                                    uint64_t am = 0u;
                                    if (rv64_eval_const_u64(c, &fn->insts.data[i1].operands[1], &am)) max1 = am;
                                    else if (rv64_eval_const_u64(c, &fn->insts.data[i1].operands[0], &am)) max1 = am;
                                }
                                if (max1 > k0) {
                                    uint8_t m1 = rv64_op_ext_mask_aliased(c, alias, &inst->operands[1]);
                                    if ((m1 & RV64_EXT_BOOL) != 0u) max1 = 1u;
                                    else if ((m1 & RV64_EXT_ZEXT8) != 0u) max1 = 255u;
                                }
                                if (max1 <= k0) {
                                    m |= RV64_EXT_ZEXT16 | RV64_EXT_ZEXT32 | RV64_EXT_SEXT32;
                                    if (k0 <= 32767u) m |= RV64_EXT_SEXT16;
                                    if (k0 <= 255u)   m |= RV64_EXT_ZEXT8;
                                    if (k0 <= 127u)   m |= RV64_EXT_SEXT8;
                                }
                            }
                            break;
                        }
                        case PIR_OP_ADD: case PIR_OP_MUL:
                        case PIR_OP_ADD_OVF_S: case PIR_OP_ADD_OVF_U:
                        case PIR_OP_SUB_OVF_S: case PIR_OP_SUB_OVF_U:
                        case PIR_OP_MUL_OVF_S: case PIR_OP_MUL_OVF_U:
                        case PIR_OP_DIV_S: case PIR_OP_REM_S:
                            if (dw == 4u) m = RV64_EXT_SEXT32;
                            break;
                        case PIR_OP_DIV_U:
                            if (dw == 1u)      m = RV64_EXT_ZEXT8 | RV64_EXT_ZEXT16 | RV64_EXT_SEXT16 | RV64_EXT_ZEXT32 | RV64_EXT_SEXT32;
                            else if (dw == 2u) m = RV64_EXT_ZEXT16 | RV64_EXT_ZEXT32 | RV64_EXT_SEXT32;
                            else if (dw == 4u) m = RV64_EXT_SEXT32;
                            break;
                        case PIR_OP_REM_U: {
                            if (dw == 1u)      m = RV64_EXT_ZEXT8 | RV64_EXT_ZEXT16 | RV64_EXT_SEXT16 | RV64_EXT_ZEXT32 | RV64_EXT_SEXT32;
                            else if (dw == 2u) m = RV64_EXT_ZEXT16 | RV64_EXT_ZEXT32 | RV64_EXT_SEXT32;
                            else if (dw == 4u) m = RV64_EXT_SEXT32;
                            uint64_t rk = 0u;
                            if (rv64_eval_const_u64(c, &inst->operands[1], &rk) && rk >= 1u) {
                                if (rk - 1u <= 0xFFu) {
                                    m |= RV64_EXT_ZEXT8 | RV64_EXT_ZEXT16 | RV64_EXT_SEXT16 | RV64_EXT_ZEXT32 | RV64_EXT_SEXT32;
                                } else if (rk - 1u <= 0xFFFFu) {
                                    m |= RV64_EXT_ZEXT16 | RV64_EXT_ZEXT32 | RV64_EXT_SEXT32;
                                }
                            }
                            break;
                        }
                        case PIR_OP_SHL: {
                            uint64_t sh = 0u;
                            bool has_sh = rv64_eval_const_u64(c, &inst->operands[1], &sh);
                            if (dw == 4u) m = RV64_EXT_SEXT32;
                            if (has_sh && (dw == 2u || dw == 4u || dw == 8u)) {
                                uint32_t s = (uint32_t)(sh & ((uint64_t)dw * 8u - 1u));
                                uint8_t m0 = rv64_op_ext_mask_aliased(c, alias, &inst->operands[0]);
                                if ((m0 & RV64_EXT_ZEXT8) != 0u && s <= 8u) {
                                    m |= RV64_EXT_ZEXT16 | RV64_EXT_ZEXT32 | RV64_EXT_SEXT32;
                                }
                            }
                            break;
                        }
                        case PIR_OP_SHR: {
                            uint64_t sh = 0u;
                            bool has_sh = rv64_eval_const_u64(c, &inst->operands[1], &sh);
                            uint8_t m0 = rv64_op_ext_mask_aliased(c, alias, &inst->operands[0]);
                            if (dw == 1u) {
                                m = RV64_EXT_ZEXT8 | RV64_EXT_ZEXT16 | RV64_EXT_SEXT16 | RV64_EXT_ZEXT32 | RV64_EXT_SEXT32;
                                if (has_sh) {
                                    uint32_t s = (uint32_t)(sh & 7u);
                                    if (s >= 1u) m |= RV64_EXT_SEXT8;
                                    if (s >= 7u) m |= RV64_EXT_BOOL;
                                }
                            } else if (dw == 2u) {
                                m = RV64_EXT_ZEXT16 | RV64_EXT_ZEXT32 | RV64_EXT_SEXT32;
                                if (has_sh) {
                                    uint32_t s = (uint32_t)(sh & 15u);
                                    if (s >= 1u)  m |= RV64_EXT_SEXT16;
                                    if (s >= 8u)  m |= RV64_EXT_ZEXT8;
                                    if (s >= 9u)  m |= RV64_EXT_SEXT8;
                                    if (s >= 15u) m |= RV64_EXT_BOOL;
                                }
                            } else if (dw == 4u) {
                                m = RV64_EXT_SEXT32;
                                if (has_sh && (sh & 31u) >= 1u) {
                                    uint32_t s = (uint32_t)(sh & 31u);
                                    m |= RV64_EXT_ZEXT32;
                                    if (s >= 16u) m |= RV64_EXT_ZEXT16;
                                    if (s >= 17u) m |= RV64_EXT_SEXT16;
                                    if (s >= 24u) m |= RV64_EXT_ZEXT8;
                                    if (s >= 25u) m |= RV64_EXT_SEXT8;
                                    if (s >= 31u) m |= RV64_EXT_BOOL;
                                }
                                /* srliw/srlw shifts in zeros, preserving ZEXT8/ZEXT16 upper zero bits. */
                                if ((m0 & RV64_EXT_ZEXT8) != 0u) {
                                    m |= RV64_EXT_ZEXT8 | RV64_EXT_ZEXT16 | RV64_EXT_SEXT16 | RV64_EXT_ZEXT32;
                                    if (has_sh && (sh & 31u) >= 1u) m |= RV64_EXT_SEXT8;
                                    if (has_sh && (sh & 31u) >= 7u) m |= RV64_EXT_ALL;
                                } else if ((m0 & RV64_EXT_ZEXT16) != 0u) {
                                    m |= RV64_EXT_ZEXT16 | RV64_EXT_ZEXT32;
                                    if (has_sh && (sh & 31u) >= 1u)  m |= RV64_EXT_SEXT16;
                                    if (has_sh && (sh & 31u) >= 8u)  m |= RV64_EXT_ZEXT8;
                                    if (has_sh && (sh & 31u) >= 9u)  m |= RV64_EXT_SEXT8;
                                    if (has_sh && (sh & 31u) >= 15u) m |= RV64_EXT_ALL;
                                }
                            } else if (dw == 8u) {
                                if ((m0 & RV64_EXT_ZEXT8) != 0u) {
                                    m |= RV64_EXT_ZEXT8 | RV64_EXT_ZEXT16 | RV64_EXT_SEXT16 | RV64_EXT_ZEXT32 | RV64_EXT_SEXT32;
                                } else if ((m0 & RV64_EXT_ZEXT16) != 0u) {
                                    m |= RV64_EXT_ZEXT16 | RV64_EXT_ZEXT32 | RV64_EXT_SEXT32;
                                } else if ((m0 & RV64_EXT_ZEXT32) != 0u) {
                                    m |= RV64_EXT_ZEXT32;
                                }
                                if (has_sh) {
                                    uint32_t s = (uint32_t)(sh & 63u);
                                    if (s >= 32u) m |= RV64_EXT_ZEXT32;
                                    if (s >= 33u) m |= RV64_EXT_SEXT32;
                                    if (s >= 48u) m |= RV64_EXT_ZEXT16;
                                    if (s >= 49u) m |= RV64_EXT_SEXT16;
                                    if (s >= 56u) m |= RV64_EXT_ZEXT8;
                                    if (s >= 57u) m |= RV64_EXT_SEXT8;
                                    if (s >= 63u) m |= RV64_EXT_BOOL;
                                    if ((m0 & RV64_EXT_ZEXT16) != 0u) {
                                        if (s >= 1u)  m |= RV64_EXT_SEXT16;
                                        if (s >= 8u)  m |= RV64_EXT_ZEXT8;
                                        if (s >= 9u)  m |= RV64_EXT_SEXT8;
                                        if (s >= 15u) m |= RV64_EXT_ALL;
                                    }
                                }
                            }
                            break;
                        }
                        case PIR_OP_SAR: {
                            uint64_t sh = 0u;
                            bool has_sh = rv64_eval_const_u64(c, &inst->operands[1], &sh);
                            if (dw == 1u) {
                                m = RV64_EXT_SEXT8 | RV64_EXT_SEXT16 | RV64_EXT_SEXT32;
                            } else if (dw == 2u) {
                                m = RV64_EXT_SEXT16 | RV64_EXT_SEXT32;
                                if (has_sh && (sh & 15u) >= 8u) m |= RV64_EXT_SEXT8;
                            } else if (dw == 4u) {
                                m = RV64_EXT_SEXT32;
                                if (has_sh) {
                                    uint32_t s = (uint32_t)(sh & 31u);
                                    if (s >= 16u) m |= RV64_EXT_SEXT16;
                                    if (s >= 24u) m |= RV64_EXT_SEXT8;
                                }
                            } else if (dw == 8u && has_sh) {
                                uint32_t s = (uint32_t)(sh & 63u);
                                if (s >= 32u) m |= RV64_EXT_SEXT32;
                                if (s >= 48u) m |= RV64_EXT_SEXT16;
                                if (s >= 56u) m |= RV64_EXT_SEXT8;
                            }
                            break;
                        }
                        case PIR_OP_AND: {
                            uint8_t m0 = rv64_op_ext_mask_aliased(c, alias, &inst->operands[0]);
                            uint8_t m1 = rv64_op_ext_mask_aliased(c, alias, &inst->operands[1]);
                            uint8_t zbits = RV64_EXT_ZEXT32 | RV64_EXT_ZEXT16 | RV64_EXT_ZEXT8 | RV64_EXT_BOOL;
                            m = (uint8_t)((m0 & m1) | ((m0 | m1) & zbits));
                            if ((m & RV64_EXT_ZEXT16) != 0u) m |= RV64_EXT_SEXT32 | RV64_EXT_ZEXT32;
                            if ((m & RV64_EXT_ZEXT8) != 0u)  m |= RV64_EXT_SEXT16 | RV64_EXT_ZEXT16 | RV64_EXT_SEXT32 | RV64_EXT_ZEXT32;
                            if ((m & RV64_EXT_BOOL) != 0u)   m = RV64_EXT_ALL;
                            if (dw == 4u) {
                                /* i32 AND emits addiw unless both operands are sext32 (or nonneg andi);
                                 * addiw sign-extends bit 31, so ZEXT32 holds only if bit 31 is known 0. */
                                bool op0_pos32 = (m0 & (RV64_EXT_SEXT32 | RV64_EXT_ZEXT32)) == (RV64_EXT_SEXT32 | RV64_EXT_ZEXT32);
                                bool op1_pos32 = (m1 & (RV64_EXT_SEXT32 | RV64_EXT_ZEXT32)) == (RV64_EXT_SEXT32 | RV64_EXT_ZEXT32);
                                if (!op0_pos32 && !op1_pos32) m &= (uint8_t)~RV64_EXT_ZEXT32;
                                m |= RV64_EXT_SEXT32;
                            }
                            break;
                        }
                        case PIR_OP_OR:
                        case PIR_OP_XOR: {
                            uint8_t m0 = rv64_op_ext_mask_aliased(c, alias, &inst->operands[0]);
                            uint8_t m1 = rv64_op_ext_mask_aliased(c, alias, &inst->operands[1]);
                            m = (uint8_t)(m0 & m1);
                            if (dw == 4u) {
                                /* If either operand lacks SEXT32, i32 OR/XOR emits addiw, destroying ZEXT32 if bit 31 can be 1. */
                                if ((m & RV64_EXT_SEXT32) == 0u) m &= (uint8_t)~RV64_EXT_ZEXT32;
                                m |= RV64_EXT_SEXT32;
                            }
                            break;
                        }
                        case PIR_OP_TRUNC:
                            if (dw == 4u) m = RV64_EXT_SEXT32;
                            else          m = rv64_op_ext_mask_aliased(c, alias, &inst->operands[0]);
                            break;
                        case PIR_OP_PTRTOINT:
                            if (dw == 4u) m = RV64_EXT_SEXT32;
                            break;
                        case PIR_OP_ZEXT:
                            if (c->ext_elided[iid]) {
                                m = rv64_op_ext_mask_aliased(c, alias, &inst->operands[0]);
                            } else {
                                uint8_t sw = rv64_val_width(inst->operands[0].type);
                                if (sw == 1u)      m = RV64_EXT_ZEXT8 | RV64_EXT_ZEXT16 | RV64_EXT_SEXT16 | RV64_EXT_ZEXT32 | RV64_EXT_SEXT32;
                                else if (sw == 2u) m = RV64_EXT_ZEXT16 | RV64_EXT_ZEXT32 | RV64_EXT_SEXT32;
                                else if (sw == 4u) m = RV64_EXT_ZEXT32;
                                else               m = rv64_op_ext_mask_aliased(c, alias, &inst->operands[0]);
                            }
                            break;
                        case PIR_OP_SEXT:
                            if (c->ext_elided[iid]) {
                                m = rv64_op_ext_mask_aliased(c, alias, &inst->operands[0]);
                            } else {
                                uint8_t sw = rv64_val_width(inst->operands[0].type);
                                if (sw == 1u)      m = RV64_EXT_SEXT8 | RV64_EXT_SEXT16 | RV64_EXT_SEXT32;
                                else if (sw == 2u) m = RV64_EXT_SEXT16 | RV64_EXT_SEXT32;
                                else if (sw == 4u) m = RV64_EXT_SEXT32;
                                else               m = rv64_op_ext_mask_aliased(c, alias, &inst->operands[0]);
                            }
                            break;
                        case PIR_OP_SELECT:
                            m = (uint8_t)(rv64_op_ext_mask_aliased(c, alias, &inst->operands[1]) &
                                          rv64_op_ext_mask_aliased(c, alias, &inst->operands[2]));
                            break;
                        case PIR_OP_FPTOSI:
                            if (dw <= 4u) m = RV64_EXT_SEXT32;
                            break;
                        case PIR_OP_EXTRACT:
                            if (c->target && c->target->arch == PIR_ARCH_RV64 &&
                                inst->ty.kind == PIR_TYPE_VECTOR &&
                                !pir_scalar_is_float(pir_vec_elem_scalar(inst->ty.u.vec))) {
                                uint32_t eb = pir_scalar_bits(pir_vec_elem_scalar(inst->ty.u.vec), 8u) / 8u;
                                if (eb == 1u) m = RV64_EXT_SEXT8 | RV64_EXT_SEXT16 | RV64_EXT_SEXT32;
                                else if (eb == 2u) m = RV64_EXT_SEXT16 | RV64_EXT_SEXT32;
                                else if (eb == 4u) m = RV64_EXT_SEXT32;
                            }
                            break;
                        case PIR_OP_CALL:
                            if (dw == 4u && !pir_isel_is_fp_type(inst->ty) &&
                                pir_inst_result_count(inst) == 1u &&
                                inst->operands[0].kind == PIR_OPER_SYM) {
                                /* Check if callee is defined in module without RET_ZEROEXT. */
                                const PirFunction *cf = NULL;
                                if (inst->operands[0].u.sym.is_func &&
                                    inst->operands[0].u.sym.id < c->mod->funcs.len) {
                                    cf = &c->mod->funcs.data[inst->operands[0].u.sym.id];
                                } else if (inst->operands[0].u.sym.name) {
                                    for (uint32_t fi = 0u; fi < c->mod->funcs.len; ++fi) {
                                        const PirFunction *cand = &c->mod->funcs.data[fi];
                                        if (cand->name && strcmp(cand->name, inst->operands[0].u.sym.name) == 0) {
                                            cf = cand;
                                            break;
                                        }
                                    }
                                }
                                if (cf && (cf->attrs & PIR_FATTR_RET_ZEROEXT) == 0u) {
                                    m = RV64_EXT_SEXT32;
                                }
                            }
                            break;
                        default:
                            break;
                    }
                    m |= iv_proved_ext[rv];
                    if (c->val_ext_mask[rv] != m) {
                        c->val_ext_mask[rv] = m;
                        changed = true;
                    }
                }
            }
            if (blk->insts.len == 0u) continue;
            const PirInst *term = &fn->insts.data[blk->insts.data[blk->insts.len - 1u]];
            uint32_t nt = (term->op == PIR_OP_BR) ? 2u
                        : (term->op == PIR_OP_JMP || term->op == PIR_OP_SWITCH) ? 1u : 0u;
            for (uint32_t t = 0u; t < nt; ++t) {
                const PirBlock *tb = &fn->blocks.data[term->targets[t].target];
                for (uint32_t a = 0u; a < term->targets[t].arg_count && a < tb->params.len; ++a) {
                    PirValueId pv = tb->params.data[a];
                    if (pv >= nv || alias[pv] != pv) continue;
                    const PirOperand *aop = &term->targets[t].args[a];
                    uint8_t am = (aop->kind == PIR_OPER_UNDEF) ? RV64_EXT_ALL : rv64_op_ext_mask_aliased(c, alias, aop);
                    uint8_t nm = (uint8_t)((c->val_ext_mask[pv] & am) | iv_proved_ext[pv]);
                    if (nm != c->val_ext_mask[pv]) {
                        c->val_ext_mask[pv] = nm;
                        changed = true;
                    }
                }
            }
            for (uint32_t k = 0u; k < term->switch_case_count; ++k) {
                const PirBranchTarget *bt = &term->switch_cases[k].target;
                const PirBlock *tb = &fn->blocks.data[bt->target];
                for (uint32_t a = 0u; a < bt->arg_count && a < tb->params.len; ++a) {
                    PirValueId pv = tb->params.data[a];
                    if (pv >= nv || alias[pv] != pv) continue;
                    const PirOperand *aop = &bt->args[a];
                    uint8_t am = (aop->kind == PIR_OPER_UNDEF) ? RV64_EXT_ALL : rv64_op_ext_mask_aliased(c, alias, aop);
                    uint8_t nm = (uint8_t)((c->val_ext_mask[pv] & am) | iv_proved_ext[pv]);
                    if (nm != c->val_ext_mask[pv]) {
                        c->val_ext_mask[pv] = nm;
                        changed = true;
                    }
                }
            }
        }
        if (!changed) {
            ext_converged = true;
            break;
        }
    }
    if (!ext_converged) {
        memset(c->val_ext_mask, 0, ((size_t)nv + 1u) * sizeof(uint8_t));
    } else {
        for (uint32_t v = 0u; v < nv; ++v) {
            PirValueId r = alias[v];
            if (r != v) c->val_ext_mask[v] = c->val_ext_mask[r];
        }
    }
    free(is_bparam);
    free(bparam_has_edge);
    free(iv_proved_ext);
    c->ext_analysis_done = true;

    /* Pass 2a-2b: Same-block indexed-displacement ptr_add(base, add(idx, imm)) -> disp(p0)
     * when p0 = ptr_add(base, idx) already exists earlier in the same block and add(idx, imm)
     * is guaranteed not to wrap 32-bit signed int (i64, subword-extended idx, or idx = shl(x, k)
     * with 0 < imm < (1 << k)). Eliminates 6+ addr-calc insns in AES & SHA256! */
    for (uint32_t b = 0u; b < nb; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            if (c->inst_fused[iid]) continue;
            const PirInst *inst = &fn->insts.data[iid];
            if (inst->op != PIR_OP_PTR_ADD || inst->results[0] == PIR_INVALID_ID) continue;
            if (inst->operands[0].kind != PIR_OPER_VAL || inst->operands[1].kind != PIR_OPER_VAL) continue;
            PirValueId base_v = rv64_canon_val(alias, inst->operands[0].u.val);
            PirValueId off_v  = rv64_canon_val(alias, inst->operands[1].u.val);
            PirInstId oiid = c->val_def_inst[off_v];
            /* Pattern B: ptr_add(base, shl(ext(add(idx, disp)), sh)) -> (disp << sh)(p0)
             * where p0 = ptr_add(base, shl(ext(idx), sh)) is in same block or sole_pred[b]. */
            uint64_t sh_amt = 0u;
            uint8_t  shl_w  = 0u;
            bool has_shl = false;
            if (oiid != PIR_INVALID_ID && fn->insts.data[oiid].op == PIR_OP_SHL &&
                !(fn->insts.data[oiid].flags & PIR_FLAG_TRAP) &&
                fn->insts.data[oiid].operands[0].kind == PIR_OPER_VAL &&
                rv64_eval_const_u64(c, &fn->insts.data[oiid].operands[1], &sh_amt) &&
                sh_amt >= 1u && sh_amt <= 3u) {
                has_shl = true;
                shl_w   = rv64_val_width(fn->insts.data[oiid].ty);
                off_v   = rv64_canon_val(alias, fn->insts.data[oiid].operands[0].u.val);
                oiid    = c->val_def_inst[off_v];
            }
            /* Unwrap i32->i64 SEXT/ZEXT between ADD.i32 and SHL/PTR_ADD.i64, preserving kind!
             * ext_kind: 0=none, 1=SEXT (i32->i64), 2=ZEXT (i32->i64). */
            uint8_t ext_kind = 0u;
            if (oiid != PIR_INVALID_ID && !c->ext_elided[oiid] &&
                (fn->insts.data[oiid].op == PIR_OP_SEXT || fn->insts.data[oiid].op == PIR_OP_ZEXT) &&
                fn->insts.data[oiid].operands[0].kind == PIR_OPER_VAL &&
                rv64_val_width(fn->insts.data[oiid].operands[0].type) == 4u &&
                rv64_val_width(fn->insts.data[oiid].ty) == 8u) {
                ext_kind = (fn->insts.data[oiid].op == PIR_OP_SEXT) ? 1u : 2u;
                off_v = rv64_canon_val(alias, fn->insts.data[oiid].operands[0].u.val);
                oiid  = c->val_def_inst[off_v];
            }
            if (oiid == PIR_INVALID_ID || c->val_def_blk[off_v] != b) continue;
            const PirInst *oi = &fn->insts.data[oiid];
            if (oi->op != PIR_OP_ADD || (oi->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U))) continue;
            if (oi->operands[0].kind != PIR_OPER_VAL || oi->operands[1].kind != PIR_OPER_IMM_INT) continue;
            uint8_t add_w = rv64_val_width(oi->ty);
            if (add_w != 4u && add_w != 8u) continue;
            if (add_w == 8u && (ext_kind != 0u || (has_shl && shl_w != 8u))) continue;
            if (add_w == 4u && ext_kind != 0u && has_shl && shl_w != 8u) continue;
            uint64_t raw = pir_isel_eval_imm_u64(&oi->operands[1]);
            int64_t disp = (add_w == 4u) ? (int64_t)(int32_t)(uint32_t)raw : (int64_t)raw;
            int64_t scaled_disp = has_shl ? (disp << sh_amt) : disp;
            if (scaled_disp == 0 || scaled_disp < -2048 || scaled_disp > 2047) continue;
            PirValueId idx_v = rv64_canon_val(alias, oi->operands[0].u.val);
            /* Direct ptr_add.i32 / shl.i32 sign-extends its i32 index to 64 bits (same as SEXT). */
            uint8_t eff_ext = (add_w == 8u) ? 0u : ((ext_kind == 2u) ? 2u : 1u);
            /* Verify overflow-free for 32-bit add under the exact extension semantics (SEXT vs ZEXT). */
            bool safe_disp = (add_w == 8u);
            if (!safe_disp && add_w == 4u) {
                uint8_t im = c->val_ext_mask[idx_v];
                if (eff_ext == 1u) {
                    /* Signed i32 -> i64: no signed 32-bit overflow. */
                    if ((im & (RV64_EXT_ZEXT16 | RV64_EXT_SEXT16 | RV64_EXT_ZEXT8 | RV64_EXT_SEXT8 | RV64_EXT_BOOL)) != 0u) {
                        safe_disp = true;
                    } else if ((!has_shl || shl_w == 8u) && (oi->flags & PIR_FLAG_UNSAFE_S) != 0u) {
                        safe_disp = true;
                    } else if (!has_shl) {
                        PirInstId iiid = c->val_def_inst[idx_v];
                        if (iiid != PIR_INVALID_ID && fn->insts.data[iiid].op == PIR_OP_SHL) {
                            uint64_t sh = 0u;
                            if (rv64_eval_const_u64(c, &fn->insts.data[iiid].operands[1], &sh) &&
                                sh >= 1u && sh <= 11u && disp > 0 && disp < (int64_t)(UINT64_C(1) << sh)) {
                                safe_disp = true;
                            }
                        }
                    }
                } else {
                    /* Unsigned i32 -> i64 (ZEXT): no unsigned 32-bit overflow/underflow.
                     * Negative disp can underflow 0 -> 0xFFFFFFFF, so require disp > 0! */
                    if (disp > 0 && (im & (RV64_EXT_ZEXT16 | RV64_EXT_ZEXT8 | RV64_EXT_BOOL)) != 0u) {
                        safe_disp = true;
                    } else if (disp > 0 && (!has_shl || shl_w == 8u) && (oi->flags & PIR_FLAG_UNSAFE_U) != 0u) {
                        safe_disp = true;
                    } else if (!has_shl) {
                        PirInstId iiid = c->val_def_inst[idx_v];
                        if (iiid != PIR_INVALID_ID && fn->insts.data[iiid].op == PIR_OP_SHL) {
                            uint64_t sh = 0u;
                            if (rv64_eval_const_u64(c, &fn->insts.data[iiid].operands[1], &sh) &&
                                sh >= 1u && sh <= 11u && disp > 0 && disp < (int64_t)(UINT64_C(1) << sh)) {
                                safe_disp = true;
                            }
                        }
                    }
                }
            }
            if (!safe_disp) continue;
            /* Search earlier in same block (and sole_pred[b] if has_shl) for matching p0 = ptr_add(base_v, ...). */
            uint32_t search_blks[2];
            uint32_t search_lims[2];
            uint32_t n_search = 1u;
            search_blks[0] = b;
            search_lims[0] = j;
            if (has_shl && pred_cnt[b] == 1u && sole_pred[b] != b && sole_pred[b] < nb) {
                search_blks[1] = sole_pred[b];
                search_lims[1] = fn->blocks.data[sole_pred[b]].insts.len;
                n_search = 2u;
            }
            bool found_p0 = false;
            for (uint32_t sb = 0u; sb < n_search && !found_p0; ++sb) {
                const PirBlock *sblk = &fn->blocks.data[search_blks[sb]];
                for (uint32_t k = 0u; k < search_lims[sb]; ++k) {
                    PirInstId piid = sblk->insts.data[k];
                    if (c->inst_fused[piid]) continue;
                    const PirInst *pi = &fn->insts.data[piid];
                    if (pi->op != PIR_OP_PTR_ADD || pi->results[0] == PIR_INVALID_ID) continue;
                    if (pi->operands[0].kind != PIR_OPER_VAL || pi->operands[1].kind != PIR_OPER_VAL) continue;
                    if (rv64_canon_val(alias, pi->operands[0].u.val) != base_v) continue;
                    PirValueId p_off = rv64_canon_val(alias, pi->operands[1].u.val);
                    if (has_shl) {
                        PirInstId pshi = c->val_def_inst[p_off];
                        uint64_t psh_a = 0u;
                        if (pshi == PIR_INVALID_ID || fn->insts.data[pshi].op != PIR_OP_SHL ||
                            rv64_val_width(fn->insts.data[pshi].ty) != shl_w ||
                            fn->insts.data[pshi].operands[0].kind != PIR_OPER_VAL ||
                            !rv64_eval_const_u64(c, &fn->insts.data[pshi].operands[1], &psh_a) ||
                            psh_a != sh_amt) continue;
                        p_off = rv64_canon_val(alias, fn->insts.data[pshi].operands[0].u.val);
                    }
                    uint8_t p_ext = 0u;
                    if (add_w == 4u) {
                        if (p_off == idx_v) {
                            if ((!has_shl && rv64_val_width(pi->ty) == 4u) || (has_shl && shl_w == 4u)) {
                                p_ext = 1u;
                            } else {
                                continue;
                            }
                        } else {
                            PirInstId poi = c->val_def_inst[p_off];
                            if (poi != PIR_INVALID_ID && !c->ext_elided[poi] &&
                                (fn->insts.data[poi].op == PIR_OP_ZEXT || fn->insts.data[poi].op == PIR_OP_SEXT) &&
                                fn->insts.data[poi].operands[0].kind == PIR_OPER_VAL &&
                                rv64_val_width(fn->insts.data[poi].ty) == 8u) {
                                uint8_t sw_p = rv64_val_width(fn->insts.data[poi].operands[0].type);
                                PirValueId psrc = rv64_canon_val(alias, fn->insts.data[poi].operands[0].u.val);
                                if (sw_p == 4u && psrc == idx_v) {
                                    p_ext = (fn->insts.data[poi].op == PIR_OP_SEXT) ? 1u : 2u;
                                    p_off = idx_v;
                                } else if (sw_p == 1u || sw_p == 2u) {
                                    PirInstId pti = c->val_def_inst[psrc];
                                    if (pti != PIR_INVALID_ID && fn->insts.data[pti].op == PIR_OP_TRUNC &&
                                        fn->insts.data[pti].operands[0].kind == PIR_OPER_VAL &&
                                        rv64_canon_val(alias, fn->insts.data[pti].operands[0].u.val) == idx_v) {
                                        uint8_t im = c->val_ext_mask[idx_v];
                                        bool ok_sub = (fn->insts.data[poi].op == PIR_OP_ZEXT)
                                            ? ((sw_p == 2u) ? ((im & RV64_EXT_ZEXT16) != 0u) : ((im & RV64_EXT_ZEXT8) != 0u))
                                            : ((sw_p == 2u) ? ((im & RV64_EXT_SEXT16) != 0u) : ((im & RV64_EXT_SEXT8) != 0u));
                                        if (ok_sub) {
                                            p_ext = (fn->insts.data[poi].op == PIR_OP_SEXT) ? 1u : 2u;
                                            p_off = idx_v;
                                        } else {
                                            continue;
                                        }
                                    } else {
                                        continue;
                                    }
                                } else {
                                    continue;
                                }
                            } else {
                                continue;
                            }
                        }
                        if (p_ext != eff_ext &&
                            (c->val_ext_mask[idx_v] & (RV64_EXT_ZEXT16 | RV64_EXT_ZEXT8 | RV64_EXT_BOOL)) == 0u) {
                            continue;
                        }
                    }
                    if (p_off == idx_v) {
                        c->ptr_disp_base[iid] = pi->results[0];
                        c->ptr_disp_off[iid]  = (int16_t)scaled_disp;
                        found_p0 = true;
                        break;
                    }
                }
            }
        }
    }
    free(pred_cnt);
    free(sole_pred);

    /* Flatten chained ptr_disp_base pointers to their root PTR_ADD regardless of block order. */
    for (uint32_t iid = 0u; iid < ni; ++iid) {
        if (c->ptr_disp_base[iid] == PIR_INVALID_ID) continue;
        PirValueId cur_base = c->ptr_disp_base[iid];
        int64_t total_off   = (int64_t)c->ptr_disp_off[iid];
        uint32_t hops       = 0u;
        bool ok             = true;
        while (hops < 32u) {
            PirInstId biid = c->val_def_inst[rv64_canon_val(alias, cur_base)];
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

    /* Pass 2a-3: ptr_add/alloca address folding, cmp/fcmp+br, bittest SELECT, RV64 FMA, DIV+REM CSE. */
    rv64_recompute_uses(c, alias);
    for (uint32_t b = 0u; b < nb; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            if (c->inst_fused[iid]) continue;
            const PirInst *inst = &fn->insts.data[iid];

            if (inst->op == PIR_OP_LOAD || inst->op == PIR_OP_STORE) {
                const PirOperand *pop = (inst->op == PIR_OP_LOAD) ? &inst->operands[0] : &inst->operands[1];
                if (pop->kind == PIR_OPER_VAL) {
                    PirValueId pv = rv64_canon_val(alias, pop->u.val);
                    PirInstId piid = c->val_def_inst[pv];
                    if (piid != PIR_INVALID_ID) {
                        const PirInst *pi = &fn->insts.data[piid];
                        if (pi->op == PIR_OP_ALLOCA_PTR && c->alloca_slot &&
                            c->alloca_slot[piid] != UINT32_MAX) {
                            ptr_folded[piid]++;
                        } else if (pi->op == PIR_OP_PTR_ADD && c->ptr_disp_base[piid] != PIR_INVALID_ID) {
                            ptr_folded[piid]++;
                            c->val_uses[rv64_canon_val(alias, c->ptr_disp_base[piid])]++;
                        } else {
                            PirIselConstPtrChain chain;
                            pir_isel_trace_const_ptr_chain(fn, alias, c->val_def_inst, pv,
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
                PirValueId cv = rv64_canon_val(alias, inst->operands[0].u.val);
                PirInstId ciid = c->val_def_inst[cv];
                if (ciid != PIR_INVALID_ID && c->val_def_blk[cv] == b &&
                    c->val_uses[cv] == 1u && !c->inst_fused[ciid] && !c->is_fusion_root[ciid]) {
                    const PirInst *cmp = &fn->insts.data[ciid];
                    if ((cmp->op >= PIR_OP_CMP_EQ && cmp->op <= PIR_OP_CMP_GE_U) ||
                        (cmp->op >= PIR_OP_FCMP_OEQ && cmp->op <= PIR_OP_FCMP_UGE &&
                         cmp->op != PIR_OP_FCMP_ONE && cmp->op != PIR_OP_FCMP_UEQ) ||
                        (cmp->op >= PIR_OP_ADD_OVF_S && cmp->op <= PIR_OP_MUL_OVF_U &&
                         cv == cmp->results[1] && j > 0u && blk->insts.data[j - 1u] == ciid)) {
                        c->inst_fused[ciid]    = 1u;
                        c->is_fusion_root[iid] = 1u;
                    } else if ((cmp->op == PIR_OP_XOR || cmp->op == PIR_OP_CMP_EQ) &&
                               cmp->operand_count == 2u && cmp->operands[0].kind == PIR_OPER_VAL) {
                        uint64_t ik = 0u;
                        bool is_inv = (cmp->op == PIR_OP_XOR && rv64_eval_const_u64(c, &cmp->operands[1], &ik) && ik == 1u) ||
                                      (cmp->op == PIR_OP_CMP_EQ && rv64_eval_const_u64(c, &cmp->operands[1], &ik) && ik == 0u);
                        if (is_inv && cmp->operands[0].u.val < nv) {
                            PirValueId c0v = rv64_canon_val(alias, cmp->operands[0].u.val);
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

            /* Branchless abs(d) and bit-test SELECT fusion. */
            if (inst->op == PIR_OP_SELECT && inst->ty.kind == PIR_TYPE_SCALAR && !pir_isel_is_fp_type(inst->ty)) {
                PirInstId abs_cmp = PIR_INVALID_ID, abs_sub = PIR_INVALID_ID;
                PirValueId abs_neg_v = PIR_INVALID_ID;
                if (rv64_match_abs_select(c, inst, &abs_cmp, &abs_sub, NULL, &abs_neg_v)) {
                    c->is_fusion_root[iid] = 2u;
                    PirValueId cv = rv64_canon_val(alias, inst->operands[0].u.val);
                    if (c->val_def_blk[cv] == b && c->val_uses[cv] == 1u &&
                        !c->inst_fused[abs_cmp] && !c->is_fusion_root[abs_cmp]) {
                        c->inst_fused[abs_cmp] = 1u;
                    }
                    PirValueId nvc = rv64_canon_val(alias, abs_neg_v);
                    if (c->val_def_blk[nvc] == b && c->val_uses[nvc] == 1u &&
                        !c->inst_fused[abs_sub] && !c->is_fusion_root[abs_sub]) {
                        c->inst_fused[abs_sub] = 1u;
                    }
                } else {
                    PirInstId ciid = PIR_INVALID_ID, aiid = PIR_INVALID_ID;
                    bool matched_bt = false;
                    if (rv64_match_bittest_select(c, b, inst, &ciid, &aiid, NULL, NULL)) {
                        matched_bt = true;
                        PirValueId cv = rv64_canon_val(alias, inst->operands[0].u.val);
                        PirValueId av = rv64_canon_val(alias, fn->insts.data[ciid].operands[0].u.val);
                        if (c->val_uses[cv] == 1u && !c->inst_fused[ciid]) {
                            c->inst_fused[ciid] = 1u;
                            c->is_fusion_root[iid] = 1u;
                            if (c->val_uses[av] == 1u && !c->inst_fused[aiid]) {
                                c->inst_fused[aiid] = 1u;
                            }
                        }
                    }
                    PirInstId xiid = PIR_INVALID_ID;
                    bool matched_xor = false;
                    if (rv64_match_xor_select(c, b, inst, &xiid, NULL) &&
                        c->val_uses[rv64_canon_val(alias, inst->operands[1].u.val)] == 1u &&
                        !c->inst_fused[xiid]) {
                        matched_xor = true;
                        c->inst_fused[xiid] = 1u;
                        c->is_fusion_root[iid] = 1u;
                    }
                    if (!matched_bt && !matched_xor) {
                        PirInstId cn_fused[5];
                        uint32_t cn_nf = 0u;
                        if (rv64_match_cneg_select(c, b, alias, inst, true,
                                                   NULL, NULL, NULL, cn_fused, &cn_nf)) {
                            for (uint32_t fk = 0u; fk < cn_nf; ++fk) c->inst_fused[cn_fused[fk]] = 1u;
                            c->is_fusion_root[iid] = 16u;
                            /* Also fuse single-use same-block integer CMP into the conditional negate! */
                            if (inst->operands[0].kind == PIR_OPER_VAL && inst->operands[0].u.val < nv) {
                                PirValueId cv = rv64_canon_val(alias, inst->operands[0].u.val);
                                PirInstId cmp_i = c->val_def_inst[cv];
                                if (cmp_i != PIR_INVALID_ID && c->val_def_blk[cv] == b &&
                                    c->val_uses[cv] == 1u && !c->inst_fused[cmp_i] && !c->is_fusion_root[cmp_i]) {
                                    const PirInst *cmp = &fn->insts.data[cmp_i];
                                    if (cmp->op >= PIR_OP_CMP_EQ && cmp->op <= PIR_OP_CMP_GE_U &&
                                        cmp->ty.kind == PIR_TYPE_SCALAR && cmp->operand_count == 2u) {
                                        c->inst_fused[cmp_i]   = 1u;
                                        c->is_fusion_root[iid] = 17u;
                                    }
                                }
                            }
                        } else {
                            PirInstId cmp_iid = PIR_INVALID_ID;
                            bool cmov_swap = false;
                            if (rv64_match_cmp_select(c, b, alias, inst, &cmp_iid, &cmov_swap)) {
                                c->inst_fused[cmp_iid] = 1u;
                                c->is_fusion_root[iid] = cmov_swap ? 15u : 14u;
                            }
                        }
                    }
                }
            }

            /* Fold consecutive constant left shifts: shl(shl(x, c1), c2) -> shl(x, c1 + c2). */
            if (inst->op == PIR_OP_SHL && !c->inst_fused[iid] && !c->is_fusion_root[iid]) {
                PirInstId inner_iid = PIR_INVALID_ID;
                if (rv64_match_shl_shl(c, inst, NULL, NULL, &inner_iid) &&
                    !c->inst_fused[inner_iid] && !c->is_fusion_root[inner_iid]) {
                    c->is_fusion_root[iid] = 1u;
                }
            }

            /* Fold sar(sext_from_i8_or_i16(x), k) -> slli 48/56; srai (48/56 + k), and
             * consecutive sar(sar(x, c1), c2) -> sar(x, min(c1 + c2, bits - 1)). */
            if (inst->op == PIR_OP_SAR && !c->inst_fused[iid] && !c->is_fusion_root[iid]) {
                PirInstId sext_iid = PIR_INVALID_ID;
                PirInstId inner_iid = PIR_INVALID_ID;
                if (rv64_match_sar_sext(c, b, inst, true, NULL, NULL, NULL, &sext_iid)) {
                    c->inst_fused[sext_iid] = 1u;
                    c->is_fusion_root[iid]  = 2u;
                } else if (rv64_match_sar_sar(c, inst, NULL, NULL, &inner_iid) &&
                           !c->inst_fused[inner_iid] && !c->is_fusion_root[inner_iid]) {
                    c->is_fusion_root[iid] = 1u;
                }
            }

            /* RV64 FMA fusion: single-use same-block [fast] FMUL feeding [fast] FADD / FSUB -> fmadd/fmsub/fnmsub.
             * Strict IEEE-754 ops (without PIR_FLAG_FAST) require double rounding and MUST NOT fuse!
             * When both operands are fusable FMULs (e.g. biquad: b1*xn - a1*yn), prefer the LATER-defined
             * FMUL so the independent earlier FMUL runs in parallel on the OoO core! */
            if (c->target && c->target->arch == PIR_ARCH_RV64 &&
                (inst->op == PIR_OP_FADD || inst->op == PIR_OP_FSUB) &&
                (inst->flags & PIR_FLAG_FAST) != 0u &&
                pir_isel_is_fp_type(inst->ty)) {
                uint8_t fw = rv64_val_width(inst->ty);
                PirInstId best_miid = PIR_INVALID_ID;
                uint32_t  best_side = 0u;
                uint32_t  best_pos  = 0u;
                for (uint32_t side = 0u; side < 2u; ++side) {
                    if (inst->operands[side].kind != PIR_OPER_VAL) continue;
                    PirValueId mv = rv64_canon_val(alias, inst->operands[side].u.val);
                    PirInstId miid = c->val_def_inst[mv];
                    if (miid == PIR_INVALID_ID || c->val_def_blk[mv] != b) continue;
                    if (c->val_uses[mv] != 1u || c->inst_fused[miid] || c->is_fusion_root[miid]) continue;
                    const PirInst *fm = &fn->insts.data[miid];
                    if (fm->op == PIR_OP_FMUL && (fm->flags & PIR_FLAG_FAST) != 0u &&
                        rv64_val_width(fm->ty) == fw) {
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

            /* LoongArch64: fuse add(a, shl(b, 1..4)) and ptr_add.i64(base, shl(idx, 1..4)) -> alsl.w/d. */
            if (c->target && c->target->arch == PIR_ARCH_LOONGARCH64 &&
                !c->inst_fused[iid] && !c->is_fusion_root[iid] &&
                ((inst->op == PIR_OP_ADD && inst->ty.kind == PIR_TYPE_SCALAR &&
                  (rv64_val_width(inst->ty) == 4u || rv64_val_width(inst->ty) == 8u) &&
                  (inst->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) == 0u) ||
                 (inst->op == PIR_OP_PTR_ADD && rv64_val_width(inst->ty) == 8u))) {
                uint32_t start_s = (inst->op == PIR_OP_PTR_ADD) ? 1u : 0u;
                for (uint32_t side = 1u; ; --side) {
                    PirIselShiftMatch sm;
                    if (pir_isel_match_const_shift_operand(fn, c->val_uses, c->inst_fused,
                                                           c->is_fusion_root, false, b,
                                                           &inst->operands[side], inst->ty,
                                                           1u, PIR_ISEL_SH_LSL, &sm) &&
                        sm.amount >= 1u && sm.amount <= 4u) {
                        c->inst_fused[sm.shift_iid] = 1u;
                        c->is_fusion_root[iid]      = 1u;
                        c->la_alsl_sh[iid]          = sm.amount;
                        c->la_alsl_side[iid]        = (uint8_t)side;
                        break;
                    }
                    if (side == start_s) break;
                }
            }

            /* RV64 RVV register-only 128b->64b half-extract and 64b+64b->128b half-concat. */
            if (inst->op == PIR_OP_BITCAST && inst->ty.kind == PIR_TYPE_VECTOR &&
                !c->inst_fused[iid] && !c->is_fusion_root[iid]) {
                if (rv64_match_vec_half_extract(c, alias, inst, NULL, NULL)) {
                    c->is_fusion_root[iid] = 6u;
                } else if (rv64_match_vec_half_concat(c, alias, inst, NULL, NULL)) {
                    c->is_fusion_root[iid] = 13u;
                }
            }

            /* RV64 RVV widening multiply-accumulate: add(acc, mul(sext/zext(a), sext/zext(b))) -> vwmacc/vwmaccu. */
            if (inst->op == PIR_OP_ADD && inst->ty.kind == PIR_TYPE_VECTOR &&
                !c->inst_fused[iid] && !c->is_fusion_root[iid]) {
                PirInstId wm_mul = PIR_INVALID_ID, wm_ea = PIR_INVALID_ID, wm_eb = PIR_INVALID_ID;
                if (rv64_match_vec_wmacc(c, b, alias, inst, false,
                                         NULL, NULL, NULL, NULL, NULL, &wm_mul, &wm_ea, &wm_eb)) {
                    c->is_fusion_root[iid] = 5u;
                    c->inst_fused[wm_mul]  = 1u;
                    if (wm_ea == wm_eb) {
                        PirValueId ev = fn->insts.data[wm_ea].results[0];
                        if (ev != PIR_INVALID_ID && c->val_def_blk[ev] == b &&
                            c->val_uses[ev] == 2u && !c->is_fusion_root[wm_ea]) {
                            c->inst_fused[wm_ea] = 1u;
                        }
                    } else {
                        PirValueId eva = fn->insts.data[wm_ea].results[0];
                        if (eva != PIR_INVALID_ID && c->val_def_blk[eva] == b &&
                            c->val_uses[eva] == 1u && !c->is_fusion_root[wm_ea]) {
                            c->inst_fused[wm_ea] = 1u;
                        }
                        PirValueId evb = fn->insts.data[wm_eb].results[0];
                        if (evb != PIR_INVALID_ID && c->val_def_blk[evb] == b &&
                            c->val_uses[evb] == 1u && !c->is_fusion_root[wm_eb]) {
                            c->inst_fused[wm_eb] = 1u;
                        }
                    }
                } else {
                    /* Single-width integer vector multiply-accumulate: add(acc, mul(a, b)) -> vmacc.{vv,vx} */
                    PirInstId im_mul = PIR_INVALID_ID;
                    bool im_vx = false;
                    Rv64VecScalarMatch im_sm;
                    if (rv64_match_vec_imacc(c, b, alias, inst, false,
                                             NULL, NULL, NULL, &im_vx, &im_sm, &im_mul)) {
                        c->is_fusion_root[iid] = 16u;
                        c->inst_fused[im_mul]  = 1u;
                        if (im_vx && im_sm.large_const_fused) {
                            c->inst_fused[im_sm.splat_iid] = 1u;
                        }
                    }
                }
            }

            /* RV64 RVV strided vector load (splat + insert chain of constant-stride scalar loads -> vlse*.v). */
            if (inst->op == PIR_OP_INSERT && inst->ty.kind == PIR_TYPE_VECTOR &&
                !c->inst_fused[iid] && !c->is_fusion_root[iid]) {
                PirOperand sl_base;
                PirInstId sl_fused[32];
                PirInstId sl_ptrs[16];
                uint32_t sl_nf = 0u, sl_nptrs = 0u;
                if (rv64_match_vec_strided_load(c, b, alias, iid, false,
                                                &sl_base, NULL, NULL,
                                                sl_fused, &sl_nf, sl_ptrs, &sl_nptrs)) {
                    c->is_fusion_root[iid] = 9u;
                    for (uint32_t fi = 0u; fi < sl_nf; ++fi) {
                        c->inst_fused[sl_fused[fi]] = 1u;
                    }
                    if (sl_base.kind == PIR_OPER_VAL && sl_base.u.val < nv) {
                        val_is_base[rv64_canon_val(alias, sl_base.u.val)] = 1u;
                    }
                    for (uint32_t pi = 0u; pi < sl_nptrs; ++pi) {
                        ptr_folded[sl_ptrs[pi]]++;
                    }
                }
            }

            /* RV64 RVV strided vector store (extract + store chain at constant stride -> vsse*.v). */
            if (inst->op == PIR_OP_STORE && inst->ty.kind == PIR_TYPE_SCALAR &&
                !c->inst_fused[iid] && !c->is_fusion_root[iid]) {
                PirOperand ss_base;
                PirInstId ss_fused[16];
                PirInstId ss_ptrs[16];
                uint32_t ss_nf = 0u, ss_nptrs = 0u;
                if (rv64_match_vec_strided_store(c, b, alias, iid, false,
                                                 NULL, &ss_base, NULL, NULL,
                                                 ss_fused, &ss_nf, ss_ptrs, &ss_nptrs)) {
                    c->is_fusion_root[iid] = 12u;
                    for (uint32_t fi = 0u; fi < ss_nf; ++fi) {
                        c->inst_fused[ss_fused[fi]] = 1u;
                    }
                    if (ss_base.kind == PIR_OPER_VAL && ss_base.u.val < nv) {
                        val_is_base[rv64_canon_val(alias, ss_base.u.val)] = 1u;
                    }
                    for (uint32_t pi = 0u; pi < ss_nptrs; ++pi) {
                        ptr_folded[ss_ptrs[pi]]++;
                    }
                }
            }

            /* RV64 RVV vector integer min/max or fused cmp+select (vmin/vmax/vmerge.vvm). */
            if (inst->op == PIR_OP_SELECT && inst->ty.kind == PIR_TYPE_VECTOR &&
                !c->inst_fused[iid] && !c->is_fusion_root[iid]) {
                PirInstId cmp_iid = PIR_INVALID_ID;
                PirOperand ca, cb;
                uint32_t skind = rv64_match_vec_select_cmp(c, b, alias, inst, false,
                                                           &cmp_iid, &ca, &cb, NULL);
                if (skind >= 1u && skind <= 5u && cmp_iid != PIR_INVALID_ID) {
                    c->inst_fused[cmp_iid] = 1u;
                    if (skind <= 4u) {
                        uint8_t eb = pir_isel_vec_arr_elem_bytes(pir_isel_vec_to_arr(inst->ty.u.vec));
                        Rv64VecScalarMatch sm;
                        if (rv64_match_vec_scalar_operand(c, b, alias, cb, eb,
                                                          false, false, false, false, &sm) ||
                            rv64_match_vec_scalar_operand(c, b, alias, ca, eb,
                                                          false, false, false, false, &sm)) {
                            c->is_fusion_root[iid] = 19u;
                            if (sm.large_const_fused) c->inst_fused[sm.splat_iid] = 1u;
                        } else {
                            c->is_fusion_root[iid] = 10u;
                        }
                    } else {
                        c->is_fusion_root[iid] = 11u;
                    }
                }
            }

            /* RV64 RVV horizontal vector reduction tree -> vred{sum,and,or,xor}.vs (or pure vslidedown for FP). */
            if (inst->op == PIR_OP_EXTRACT && inst->ty.kind == PIR_TYPE_VECTOR &&
                !c->inst_fused[iid] && !c->is_fusion_root[iid]) {
                PirInstId hr_fused[16];
                uint32_t hr_nf = 0u;
                if (rv64_match_vec_hreduce(c, b, alias, inst, false, NULL, NULL, hr_fused, &hr_nf)) {
                    c->is_fusion_root[iid] = 20u;
                    for (uint32_t fi = 0u; fi < hr_nf; ++fi) {
                        c->inst_fused[hr_fused[fi]] = 1u;
                    }
                }
            }

            /* RV64 FMA + FNEG fusion: single-use same-block FNEG feeding PIR_OP_FMA -> fmsub/fnmsub/fnmadd. */
            if (c->target && c->target->arch == PIR_ARCH_RV64 &&
                inst->op == PIR_OP_FMA && inst->operand_count == 3u &&
                pir_isel_is_fp_type(inst->ty) && !c->inst_fused[iid] && !c->is_fusion_root[iid]) {
                for (uint32_t fk = 0u; fk < 3u; ++fk) {
                    if (inst->operands[fk].kind != PIR_OPER_VAL) continue;
                    PirValueId fv = rv64_canon_val(alias, inst->operands[fk].u.val);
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

            /* Same-block DIV + REM CSE: rem = a - q * b (4c MUL+SUB vs 16c DIV!). */
            if ((inst->op == PIR_OP_REM_S || inst->op == PIR_OP_REM_U) &&
                inst->ty.kind == PIR_TYPE_SCALAR) {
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
                          rv64_canon_val(alias, di->operands[0].u.val) == rv64_canon_val(alias, inst->operands[0].u.val)) ||
                         (di->operands[0].kind == PIR_OPER_IMM_INT &&
                          pir_isel_eval_imm_u64(&di->operands[0]) == pir_isel_eval_imm_u64(&inst->operands[0]))) &&
                        ((di->operands[1].kind == PIR_OPER_VAL &&
                          rv64_canon_val(alias, di->operands[1].u.val) == rv64_canon_val(alias, inst->operands[1].u.val)) ||
                         (di->operands[1].kind == PIR_OPER_IMM_INT &&
                          pir_isel_eval_imm_u64(&di->operands[1]) == pir_isel_eval_imm_u64(&inst->operands[1])))) {
                        if (pir_isel_div_rem_flags_compat(inst->op == PIR_OP_REM_S, di->flags, inst->flags)) {
                            c->div_for_rem[iid] = diid;
                            break;
                        }
                    }
                }
            }
        }
    }

    /* Pass 2b: suppress PTR_ADD chain whose every use folded into LOAD/STORE, then ALLOCA_PTR & dead ADD. */
    for (uint32_t pass = 0u; pass < 8u; ++pass) {
        bool prog = false;
        for (uint32_t iid = 0u; iid < ni; ++iid) {
            if (c->inst_fused[iid]) continue;
            const PirInst *inst = &fn->insts.data[iid];
            if (inst->op == PIR_OP_PTR_ADD && inst->results[0] != PIR_INVALID_ID &&
                !val_is_base[rv64_canon_val(alias, inst->results[0])] &&
                c->val_uses[inst->results[0]] > 0u &&
                ptr_folded[iid] == c->val_uses[inst->results[0]]) {
                c->inst_fused[iid] = 1u;
                prog = true;
                if (inst->operands[0].kind == PIR_OPER_VAL &&
                    inst->operands[1].kind == PIR_OPER_IMM_INT &&
                    c->ptr_disp_base[iid] == PIR_INVALID_ID) {
                    PirInstId biid = c->val_def_inst[rv64_canon_val(alias, inst->operands[0].u.val)];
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

    /* Pass 2b2: standalone RV64 RVV widening mul/add, vsext/vzext.vf4, and .vx/.vi binops
     * (after vwmacc/vmacc had priority). */
    if (c->target && c->target->arch == PIR_ARCH_RV64 && c->target->caps.max_simd_bits >= 128u) {
        for (uint32_t b = 0u; b < nb; ++b) {
            const PirBlock *blk = &fn->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                PirInstId iid = blk->insts.data[j];
                if (c->inst_fused[iid] || c->is_fusion_root[iid]) continue;
                const PirInst *inst = &fn->insts.data[iid];
                if (inst->ty.kind != PIR_TYPE_VECTOR) continue;
                if (inst->op == PIR_OP_MUL &&
                    rv64_match_vec_wmul(c, alias, inst, NULL, NULL, NULL, NULL, NULL, NULL)) {
                    c->is_fusion_root[iid] = 7u;
                } else if (inst->op == PIR_OP_ADD &&
                           rv64_match_vec_wadd(c, alias, inst, NULL, NULL, NULL, NULL)) {
                    c->is_fusion_root[iid] = 8u;
                } else if ((inst->op == PIR_OP_SEXT || inst->op == PIR_OP_ZEXT) &&
                           rv64_match_vec_ext_vf4(c, alias, inst, NULL, NULL, NULL)) {
                    c->is_fusion_root[iid] = 18u;
                } else {
                    Rv64VecScalarMatch sm;
                    if (rv64_match_vec_int_vx_vi(c, b, alias, inst, false, NULL, NULL, NULL, &sm)) {
                        c->is_fusion_root[iid] = 17u;
                        if (sm.large_const_fused) c->inst_fused[sm.splat_iid] = 1u;
                    }
                }
            }
        }
    }

    /* Pass 2c: suppress dead SHL/SEXT/ZEXT/ADD/PTR_ADD/EXTRACT/INSERT/BITCAST/SPLAT/CONST left behind by fusion, and fuse CMP immediates. */
    for (uint32_t pass = 0u; pass < 4u; ++pass) {
        rv64_recompute_uses(c, alias);
        for (uint32_t iid = 0u; iid < ni; ++iid) {
            if (c->inst_fused[iid]) continue;
            const PirInst *inst = &fn->insts.data[iid];
            if (!pir_isel_inst_can_trap(inst) &&
                (inst->op == PIR_OP_SHL || inst->op == PIR_OP_SAR || inst->op == PIR_OP_SEXT || inst->op == PIR_OP_ZEXT ||
                 inst->op == PIR_OP_ADD || inst->op == PIR_OP_PTR_ADD ||
                 inst->op == PIR_OP_EXTRACT || inst->op == PIR_OP_INSERT ||
                 inst->op == PIR_OP_BITCAST || inst->op == PIR_OP_SPLAT) &&
                inst->results[0] != PIR_INVALID_ID && c->val_uses[inst->results[0]] == 0u) {
                c->inst_fused[iid] = 1u;
            }
        }
    }
    rv64_recompute_uses(c, alias);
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
            if (inst->op >= PIR_OP_CMP_EQ && inst->op <= PIR_OP_CMP_GE_U &&
                inst->ty.kind == PIR_TYPE_SCALAR) {
                uint8_t w = rv64_val_width(inst->ty);
                const PirOperand *rhs_op = NULL;
                bool ext_s_r = false;
                rv64_cmp_resolve_operands(c, inst, NULL, &rhs_op, NULL, &ext_s_r);
                int64_t imm = 0;
                PirInstId ciid = PIR_INVALID_ID;
                if (rv64_try_cmp_const(c, rhs_op, w, ext_s_r, false, &imm, &ciid) &&
                    ciid != PIR_INVALID_ID && c->val_def_blk[rhs_op->u.val] == b &&
                    rv64_cmp_imm_fits(inst->op, imm, w)) {
                    c->inst_fused[ciid] = 1u;
                }
            }
        }
    }

    /* Pass 2d: Omit trailing `xori 1` on materialized CMP_{GE,LE,GT} when EVERY use is an
     * unfused BR or RV64 short-branch CMOV/cneg SELECT (which invert their branch for free!). */
    if (c->target && c->target->arch == PIR_ARCH_RV64) {
        uint8_t *val_bad_inv = (uint8_t *)calloc((size_t)nv + 1u, sizeof(uint8_t));
        uint8_t *val_has_inv_use = (uint8_t *)calloc((size_t)nv + 1u, sizeof(uint8_t));
        if (!val_bad_inv || !val_has_inv_use) abort();
        for (uint32_t b = 0u; b < nb; ++b) {
            const PirBlock *blk = &fn->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                PirInstId iid = blk->insts.data[j];
                const PirInst *inst = &fn->insts.data[iid];
                if (c->inst_fused[iid]) {
                    /* Fused inner instructions still read their operands (e.g. a fused CMP reading another CMP). */
                    for (uint32_t k = 0u; k < inst->operand_count; ++k) {
                        if (inst->operands[k].kind == PIR_OPER_VAL && inst->operands[k].u.val < nv) {
                            val_bad_inv[rv64_canon_val(alias, inst->operands[k].u.val)] = 1u;
                        }
                    }
                    continue;
                }
                bool is_unfused_br = (inst->op == PIR_OP_BR && !c->is_fusion_root[iid]);
                bool is_inv_sel = false;
                if (inst->op == PIR_OP_SELECT && inst->ty.kind == PIR_TYPE_SCALAR &&
                    !pir_isel_is_fp_type(inst->ty)) {
                    if (c->is_fusion_root[iid] == 16u) {
                        is_inv_sel = true;
                    } else if (c->is_fusion_root[iid] == 0u) {
                        uint64_t tv_i = 0u, fv_i = 0u;
                        bool tz = rv64_eval_const_u64(c, &inst->operands[1], &tv_i) && tv_i == 0u;
                        bool fz = rv64_eval_const_u64(c, &inst->operands[2], &fv_i) && fv_i == 0u;
                        bool bt = rv64_match_bittest_select(c, b, inst, NULL, NULL, NULL, NULL);
                        bool xr = rv64_match_xor_select(c, b, inst, NULL, NULL);
                        if (!tz && !fz && !bt && !xr) is_inv_sel = true;
                    }
                }
                for (uint32_t k = 0u; k < inst->operand_count; ++k) {
                    if (inst->operands[k].kind != PIR_OPER_VAL || inst->operands[k].u.val >= nv) continue;
                    PirValueId v = rv64_canon_val(alias, inst->operands[k].u.val);
                    if (k == 0u && (is_unfused_br || is_inv_sel)) {
                        val_has_inv_use[v] = 1u;
                    } else {
                        val_bad_inv[v] = 1u;
                    }
                }
                uint32_t nt = (inst->op == PIR_OP_BR) ? 2u
                            : (inst->op == PIR_OP_JMP || inst->op == PIR_OP_SWITCH) ? 1u : 0u;
                for (uint32_t t = 0u; t < nt; ++t) {
                    for (uint32_t a = 0u; a < inst->targets[t].arg_count; ++a) {
                        if (inst->targets[t].args[a].kind == PIR_OPER_VAL &&
                            inst->targets[t].args[a].u.val < nv) {
                            val_bad_inv[rv64_canon_val(alias, inst->targets[t].args[a].u.val)] = 1u;
                        }
                    }
                }
                for (uint32_t k = 0u; k < inst->switch_case_count; ++k) {
                    const PirBranchTarget *bt = &inst->switch_cases[k].target;
                    for (uint32_t a = 0u; a < bt->arg_count; ++a) {
                        if (bt->args[a].kind == PIR_OPER_VAL && bt->args[a].u.val < nv) {
                            val_bad_inv[rv64_canon_val(alias, bt->args[a].u.val)] = 1u;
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
            PirValueId rv = rv64_canon_val(alias, inst->results[0]);
            if (val_has_inv_use[rv] && !val_bad_inv[rv]) {
                uint8_t w = rv64_val_width(inst->ty);
                const PirOperand *rhs_op = NULL;
                bool ext_s_r = false;
                rv64_cmp_resolve_operands(c, inst, NULL, &rhs_op, NULL, &ext_s_r);
                int64_t imm = 0;
                bool has_imm = rv64_try_cmp_const(c, rhs_op, w, ext_s_r, true, &imm, NULL) &&
                               rv64_cmp_imm_fits(inst->op, imm, w);
                bool emits_xori = (inst->op == PIR_OP_CMP_GE_S || inst->op == PIR_OP_CMP_GE_U) ||
                                  ((inst->op == PIR_OP_CMP_LE_S || inst->op == PIR_OP_CMP_LE_U) && !has_imm) ||
                                  ((inst->op == PIR_OP_CMP_GT_S || inst->op == PIR_OP_CMP_GT_U) && has_imm && imm != 0);
                if (emits_xori) {
                    c->cmp_inverted[iid] = 1u;
                }
            }
        }
        free(val_bad_inv);
        free(val_has_inv_use);
    }

    free(ptr_folded);
    free(val_is_base);
    free(alias);
}

static void emit_trap_if_cmp_op(Rv64ISelCtx *c, MCond cc, MOperand lhs, MOperand rhs, uint32_t loc) {
    uint32_t trap_mb = mfunc_new_block(c->mf, NULL);
    uint32_t cont_mb = mfunc_new_block(c->mf, NULL);

    emit(c, minst_make_4(MI_RV32_BCC, 8u, loc,
        lhs, rhs, mop_cond(cc), mop_block(trap_mb)));

    emit(c, minst_make_1(MI_RV32_J, 8u, loc, mop_block(cont_mb)));

    mfunc_add_edge(c->mf, c->cur_mblk, trap_mb);
    mfunc_add_edge(c->mf, c->cur_mblk, cont_mb);

    c->cur_mblk = trap_mb;
    emit(c, minst_make(MI_RV32_UNIMP, 8u, loc));

    c->cur_mblk = cont_mb;
}

static void emit_trap_if_cmp(Rv64ISelCtx *c, MCond cc, MVReg lhs, MVReg rhs, uint32_t loc) {
    emit_trap_if_cmp_op(c, cc, mop_vreg_use(lhs), mop_vreg_use(rhs), loc);
}

static void emit_trap_if_nz(Rv64ISelCtx *c, MVReg cond, uint32_t loc) {
    emit_trap_if_cmp_op(c, MCOND_NE, mop_vreg_use(cond), mop_preg_use(RV32_ZERO), loc);
}

static void emit_select(Rv64ISelCtx *c, MVReg dst, MVReg cond, MVReg tv, MVReg fv,
                        bool is_fp, uint8_t w, uint32_t loc) {
    uint32_t t_mb = mfunc_new_block(c->mf, NULL);
    uint32_t f_mb = mfunc_new_block(c->mf, NULL);
    uint32_t m_mb = mfunc_new_block(c->mf, NULL);

    emit(c, minst_make_4(MI_RV32_BCC, 8u, loc,
        mop_vreg_use(cond), mop_preg_use(RV32_ZERO), mop_cond(MCOND_NE), mop_block(t_mb)));

    emit(c, minst_make_1(MI_RV32_J, 8u, loc, mop_block(f_mb)));

    mfunc_add_edge(c->mf, c->cur_mblk, t_mb);
    mfunc_add_edge(c->mf, c->cur_mblk, f_mb);

    uint8_t cw = is_fp ? w : 8u;
    c->cur_mblk = t_mb;
    emit_copy(c, dst, tv, cw, loc);
    emit(c, minst_make_1(MI_RV32_J, 8u, loc, mop_block(m_mb)));
    mfunc_add_edge(c->mf, t_mb, m_mb);

    c->cur_mblk = f_mb;
    emit_copy(c, dst, fv, cw, loc);
    emit(c, minst_make_1(MI_RV32_J, 8u, loc, mop_block(m_mb)));
    mfunc_add_edge(c->mf, f_mb, m_mb);

    c->cur_mblk = m_mb;
}

static MCond rv64_swap_cmp_cond(MCond cc) {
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

static bool rv64_val_matches_clamp_arm(const Rv64ISelCtx *c, PirValueId x_v,
                                       const PirOperand *arm_op) {
    if (arm_op->kind != PIR_OPER_VAL || arm_op->u.val >= c->fn->values.len) return false;
    PirValueId av = rv64_peel_copy(c, arm_op->u.val);
    if (av == x_v) return true;
    /* Chained two-sided clamp: y = select(x > HI, HI, select(x < LO, LO, x)). */
    PirInstId ai = c->val_def_inst[av];
    if (ai != PIR_INVALID_ID && c->val_def_blk[av] == c->cur_pblk) {
        const PirInst *sel2 = &c->fn->insts.data[ai];
        if (sel2->op == PIR_OP_SELECT && sel2->operand_count == 3u) {
            uint64_t tmp = 0u;
            bool t_c = rv64_eval_const_u64(c, &sel2->operands[1], &tmp);
            bool f_c = rv64_eval_const_u64(c, &sel2->operands[2], &tmp);
            if (t_c && !f_c && sel2->operands[2].kind == PIR_OPER_VAL &&
                sel2->operands[2].u.val < c->fn->values.len &&
                rv64_peel_copy(c, sel2->operands[2].u.val) == x_v) {
                return true;
            }
            if (f_c && !t_c && sel2->operands[1].kind == PIR_OPER_VAL &&
                sel2->operands[1].u.val < c->fn->values.len &&
                rv64_peel_copy(c, sel2->operands[1].u.val) == x_v) {
                return true;
            }
        }
    }
    return false;
}

/* Recognize genuine constant-bound clamp patterns:
 *   select(x > K, K, x), select(x >= K, K, x), select(x < K, K, x), select(x <= K, K, x),
 *   plus inverted polarities and off-by-one canonicalizations (x >= K+1 ? K : x, x <= K-1 ? K : x),
 *   where |K| >= 16 and the common (in-range) arm is x (or a chained clamp of x).
 * Excludes 50/50 register min/max and equality selects. */
static bool rv64_is_const_clamp_select(const Rv64ISelCtx *c, const PirInst *cmp,
                                       const PirOperand *def_op, const PirOperand *cmv_op,
                                       uint8_t sel_w, MCond cc_clamp) {
    if (!c->target || c->target->arch != PIR_ARCH_RV64) return false;
    if (cmp->op < PIR_OP_CMP_LT_S || cmp->op > PIR_OP_CMP_GE_U ||
        cmp->ty.kind != PIR_TYPE_SCALAR || cmp->operand_count != 2u) {
        return false;
    }
    if (def_op->kind != PIR_OPER_VAL) return false;
    uint64_t k_cl_raw = 0u;
    if (!rv64_eval_const_u64(c, cmv_op, &k_cl_raw)) return false;

    uint64_t k_cmp_raw = 0u;
    bool l_const = rv64_eval_const_u64(c, &cmp->operands[0], &k_cmp_raw);
    bool r_const = false;
    if (!l_const) {
        r_const = rv64_eval_const_u64(c, &cmp->operands[1], &k_cmp_raw);
    }
    if (!l_const && !r_const) return false;

    const PirOperand *x_op = l_const ? &cmp->operands[1] : &cmp->operands[0];
    if (x_op->kind != PIR_OPER_VAL || x_op->u.val >= c->fn->values.len) return false;
    PirValueId x_v = rv64_peel_copy(c, x_op->u.val);
    if (!rv64_val_matches_clamp_arm(c, x_v, def_op)) return false;

    MCond x_cc = l_const ? rv64_swap_cmp_cond(cc_clamp) : cc_clamp;
    uint8_t cw = rv64_val_width(cmp->ty);
    bool is_signed = (x_cc == MCOND_LT || x_cc == MCOND_LE || x_cc == MCOND_GT || x_cc == MCOND_GE);

    if (is_signed) {
        int64_t s_cmp = (cw == 1u) ? (int64_t)(int8_t)k_cmp_raw
                      : (cw == 2u) ? (int64_t)(int16_t)k_cmp_raw
                      : (cw == 4u) ? (int64_t)(int32_t)k_cmp_raw : (int64_t)k_cmp_raw;
        int64_t s_cl  = (sel_w == 1u) ? (int64_t)(int8_t)k_cl_raw
                      : (sel_w == 2u) ? (int64_t)(int16_t)k_cl_raw
                      : (sel_w == 4u) ? (int64_t)(int32_t)k_cl_raw : (int64_t)k_cl_raw;
        if (x_cc == MCOND_GT || x_cc == MCOND_GE) {
            bool match_k = (s_cl == s_cmp) || (x_cc == MCOND_GE && s_cmp > INT64_MIN && s_cl == s_cmp - 1);
            return match_k && s_cl >= 16;
        }
        if (x_cc == MCOND_LT || x_cc == MCOND_LE) {
            bool match_k = (s_cl == s_cmp) || (x_cc == MCOND_LE && s_cmp < INT64_MAX && s_cl == s_cmp + 1);
            return match_k && (s_cl <= -16 || s_cl >= 16);
        }
        return false;
    }

    uint64_t cmask = (cw == 1u) ? UINT64_C(0xFF)
                   : (cw == 2u) ? UINT64_C(0xFFFF)
                   : (cw == 4u) ? UINT64_C(0xFFFFFFFF) : UINT64_MAX;
    uint64_t smask = (sel_w == 1u) ? UINT64_C(0xFF)
                   : (sel_w == 2u) ? UINT64_C(0xFFFF)
                   : (sel_w == 4u) ? UINT64_C(0xFFFFFFFF) : UINT64_MAX;
    uint64_t u_cmp = k_cmp_raw & cmask;
    uint64_t u_cl  = k_cl_raw & smask;
    if (x_cc == MCOND_HI || x_cc == MCOND_CS) {
        bool match_k = (u_cl == u_cmp) || (x_cc == MCOND_CS && u_cmp > 0u && u_cl == u_cmp - 1u);
        return match_k && u_cl >= 16u;
    }
    if (x_cc == MCOND_CC || x_cc == MCOND_LS) {
        bool match_k = (u_cl == u_cmp) || (x_cc == MCOND_LS && u_cmp < UINT64_MAX && u_cl == u_cmp + 1u);
        return match_k && u_cl >= 16u;
    }
    return false;
}

static void rv64_record_clamp_split(Rv64ISelCtx *c, uint32_t orig_mb,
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

/* Emit out-of-line cold-arm clamp: hot path falls through with a single not-taken b<cc> cold_mb;
 * cold_mb (placed at end of function) loads/copies clamp bound into dst and jumps back to cont_mb. */
static void rv64_emit_cold_clamp(Rv64ISelCtx *c, MVReg dst, MVReg def_v,
                                 MOperand lo, MOperand ro, MCond cc,
                                 bool reuse_lo, bool reuse_ro, uint64_t clamp_val,
                                 uint32_t loc) {
    uint32_t orig_mb = c->cur_mblk;
    uint32_t cold_mb = mfunc_new_block(c->mf, "clamp_c");
    uint32_t cont_mb = mfunc_new_block(c->mf, "clamp_k");

    emit_copy(c, dst, def_v, 8u, loc);
    MOperand b_lo = (lo.kind == MOP_VREG && lo.u.vreg == def_v) ? mop_vreg_use(dst) : lo;
    MOperand b_ro = (ro.kind == MOP_VREG && ro.u.vreg == def_v) ? mop_vreg_use(dst) : ro;
    emit(c, minst_make_4(MI_RV32_BCC, 8u, loc, b_lo, b_ro, mop_cond(cc), mop_block(cold_mb)));
    emit(c, minst_make_1(MI_RV32_J, 8u, loc, mop_block(cont_mb)));
    mfunc_add_edge(c->mf, orig_mb, cold_mb);
    mfunc_add_edge(c->mf, orig_mb, cont_mb);

    c->cur_mblk = cold_mb;
    if (reuse_lo && lo.kind == MOP_VREG) {
        emit_copy(c, dst, lo.u.vreg, 8u, loc);
    } else if (reuse_ro && ro.kind == MOP_VREG) {
        emit_copy(c, dst, ro.u.vreg, 8u, loc);
    } else {
        emit_li(c, dst, clamp_val, loc);
    }
    emit(c, minst_make_1(MI_RV32_J, 8u, loc, mop_block(cont_mb)));
    mfunc_add_edge(c->mf, cold_mb, cont_mb);

    rv64_record_clamp_split(c, orig_mb, cont_mb, cold_mb);
    c->cur_mblk = cont_mb;
}

/* Reorder mf->blocks so each clamp continuation block immediately follows its split block
 * (eliminating the hot-path jump via fallthrough) and all cold clamp blocks sit at function end. */
static void rv64_place_cold_blocks(MFunc *mf, const uint32_t *cont_of,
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
 * LP64D Argument Placement Planner (Shared by Entry Params & Call Sites)
 * ========================================================================= */

typedef struct {
    int8_t  gp_reg;     /* 0..7 for a0..a7, else -1 */
    int8_t  gp_reg2;    /* second GP reg (0..7) for 16B vector, else -1 */
    int8_t  fp_reg;     /* 0..7 for fa0..fa7, else -1 */
    int64_t soff;       /* Stack offset >= 0 if spilled (or lo half), else -1 */
    int64_t soff2;      /* Stack offset >= 0 for hi half of 16B vector, else -1 */
    uint8_t byte_size;  /* 4, 8, or 16 */
} Rv64ArgLoc;

static uint64_t rv64_plan_args(uint32_t n, uint32_t fixed_n, bool is_variadic,
                               const bool *is_fp, const uint8_t *widths,
                               const uint32_t *stk_aligns, const bool *force_stack,
                               Rv64ArgLoc *locs, uint32_t *out_gp_used,
                               uint64_t *out_raw_stk) {
    uint32_t gp_used = 0u;
    uint32_t fp_used = 0u;
    uint64_t stk_off = 0u;

    for (uint32_t i = 0u; i < n; ++i) {
        locs[i].gp_reg    = -1;
        locs[i].gp_reg2   = -1;
        locs[i].fp_reg    = -1;
        locs[i].soff      = -1;
        locs[i].soff2     = -1;
        locs[i].byte_size = is_fp[i] ? widths[i] : 8u;

        bool is_va_pos = is_variadic && (i >= fixed_n);
        bool fstk      = (force_stack && force_stack[i]);
        bool need_al16 = (stk_aligns && stk_aligns[i] >= 16u);

        if (widths[i] > 16u) {
            /* Wide 256/512-bit cc "internal" RVV vectors pass directly in vector regs
             * (v11..v18 mapped from RV32_FP(10..17)) or 16B-aligned stack slots. */
            locs[i].byte_size = widths[i];
            if (!is_va_pos && !fstk && fp_used < 8u) {
                locs[i].fp_reg = (int8_t)fp_used++;
                continue;
            }
            stk_off = (stk_off + 15u) & ~UINT64_C(15);
            locs[i].soff = (int64_t)stk_off;
            stk_off += widths[i];
            continue;
        }

        if (widths[i] == 16u && !is_fp[i]) {
            /* 16-byte SIMD vector on LP64D (RV64 & LoongArch64, matching Clang 20):
             * 2 consecutive GP regs (skip odd GP reg only in variadic position),
             * or split a7 + 0(sp), or 16B-aligned on stack. */
            locs[i].byte_size = 16u;
            if (!fstk) {
                if (is_va_pos && (gp_used & 1u) != 0u) gp_used++;
                if (gp_used < 8u) {
                    locs[i].gp_reg = (int8_t)gp_used++;
                    if (gp_used < 8u) {
                        locs[i].gp_reg2 = (int8_t)gp_used++;
                    } else {
                        locs[i].soff2 = (int64_t)stk_off;
                        stk_off += 8u;
                    }
                    continue;
                }
            }
            stk_off = (stk_off + 15u) & ~UINT64_C(15);
            locs[i].soff  = (int64_t)stk_off;
            locs[i].soff2 = (int64_t)(stk_off + 8u);
            stk_off += 16u;
            continue;
        }

        if (is_fp[i] && !is_va_pos && !fstk && fp_used < 8u) {
            locs[i].fp_reg = (int8_t)fp_used++;
            continue;
        }

        /* GP arg (or FP arg in variadic position / after fa0..fa7 exhausted).
         * Per RISC-V ELF psABI LP64D: 2*XLEN (16B) alignment skips an odd GP reg ONLY
         * in variadic argument positions; fixed args use consecutive GP regs (e.g. a1:a2
         * or a7 + 0(sp)) and align to 16B only when spilled fully to the stack. */
        if (!fstk) {
            if (is_va_pos && need_al16 && (gp_used & 1u) != 0u) gp_used++;
            if (gp_used < 8u) {
                locs[i].gp_reg = (int8_t)gp_used++;
                continue;
            }
        }

        uint64_t al = need_al16 ? 16u : 8u;
        stk_off = (stk_off + al - 1u) & ~(al - 1u);
        locs[i].soff = (int64_t)stk_off;
        stk_off += 8u;
    }

    if (out_gp_used) *out_gp_used = gp_used;
    if (out_raw_stk) *out_raw_stk = stk_off;
    return (stk_off + 15u) & ~UINT64_C(15);
}

/* =========================================================================
 * Block-Parameter Parallel Copies & Edge Splitting
 * ========================================================================= */

static MVReg mat_op_cb(void *ctx, const PirOperand *op, uint32_t loc) {
    return mat_op((Rv64ISelCtx *)ctx, op, loc);
}

static void emit_branch_pcopy(Rv64ISelCtx *c, const PirBranchTarget *bt, uint32_t loc) {
    pir_isel_emit_branch_pcopy(c->mf, c->fn, c->cur_mblk, c->val_vreg, bt, loc, mat_op_cb, c);
}

static uint32_t resolve_edge_target(Rv64ISelCtx *c, const PirBranchTarget *bt, uint32_t loc) {
    return pir_isel_resolve_edge_target(c->mf, c->fn, c->blk_map, &c->cur_mblk,
                                        c->val_vreg, bt, MI_RV32_J, loc, mat_op_cb, c);
}

static void rv64_vreg_spec(PirType ty, MRegClass *out_rc, uint8_t *out_bytes) {
    if (ty.kind == PIR_TYPE_VECTOR) {
        uint8_t vb = pir_isel_vec_arr_mem_bytes(pir_isel_vec_to_arr(ty.u.vec));
        *out_rc    = MREG_CLASS_FP;
        *out_bytes = (vb <= 16u) ? 16u : vb;
    } else if (pir_isel_is_fp_type(ty)) {
        *out_rc    = MREG_CLASS_FP;
        *out_bytes = rv64_val_width(ty);
    } else {
        *out_rc    = MREG_CLASS_GP;
        *out_bytes = 8u;
    }
}

/* =========================================================================
 * Calls (Direct, Indirect, LP64D Multi-Reg Returns, Variadic GP Promotion)
 * ========================================================================= */

static bool try_inline_rv64_mem_call(Rv64ISelCtx *c, const PirInst *inst, uint32_t loc) {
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
    uint32_t max_n = is_cpy ? 32u : 16u;
    if (n64 > max_n) return false;
    uint32_t n = (uint32_t)n64;

    MVReg dst = mat_op(c, &inst->operands[1], loc);
    MVReg src = mat_op(c, &inst->operands[2], loc);
    if (n > 0u) {
        MVReg vals[6];
        uint8_t cws[6];
        uint32_t offs[6];
        uint32_t nc = 0u, off = 0u;
        while (off < n) {
            uint8_t cw = (n - off >= 8u) ? 8u
                       : (n - off >= 4u) ? 4u
                       : (n - off >= 2u) ? 2u : 1u;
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
    if (inst->results[0] != PIR_INVALID_ID) {
        emit_copy(c, c->val_vreg[inst->results[0]], dst, 8u, loc);
    }
    return true;
}

static void isel_call(Rv64ISelCtx *c, const PirInst *inst, uint32_t loc) {
    if (try_inline_rv64_mem_call(c, inst, loc)) return;
    c->mf->has_calls = true;
    bool is_ind = (inst->op == PIR_OP_CALL_INDIRECT);

    PirCallSigInfo csig;
    pir_isel_collect_call_sig(c->mod, inst, &csig);
    bool is_variadic                  = csig.is_variadic;
    const PirParamDecl *callee_params = csig.params;
    uint32_t callee_param_count       = csig.param_count;

    uint32_t fixed_n = callee_param_count;
    uint32_t nargs   = (inst->operand_count > 1u) ? (inst->operand_count - 1u) : 0u;

    MVReg      *arg_v  = nargs ? (MVReg *)calloc(nargs, sizeof(MVReg)) : NULL;
    bool       *arg_fp = nargs ? (bool *)calloc(nargs, sizeof(bool)) : NULL;
    uint8_t    *arg_w  = nargs ? (uint8_t *)calloc(nargs, sizeof(uint8_t)) : NULL;
    uint32_t   *arg_al = nargs ? (uint32_t *)calloc(nargs, sizeof(uint32_t)) : NULL;
    bool       *arg_fs = nargs ? (bool *)calloc(nargs, sizeof(bool)) : NULL;
    Rv64ArgLoc *locs   = nargs ? (Rv64ArgLoc *)calloc(nargs, sizeof(Rv64ArgLoc)) : NULL;
    if (nargs && (!arg_v || !arg_fp || !arg_w || !arg_al || !arg_fs || !locs)) abort();

    for (uint32_t i = 0u; i < nargs; ++i) {
        const PirOperand *aop = &inst->operands[1u + i];
        bool is_vec = (aop->type.kind == PIR_TYPE_VECTOR);
        arg_v[i]  = mat_op(c, aop, loc);
        arg_fp[i] = pir_isel_is_fp_type(aop->type);
        arg_w[i]  = is_vec ? pir_isel_vec_arr_mem_bytes(pir_isel_vec_to_arr(aop->type.u.vec))
                           : rv64_val_width(aop->type);
        if (is_vec) c->mf->has_vec = true;

        uint32_t al = aop->call_stack_align;
        if (al == 0u && callee_params && i < callee_param_count) al = callee_params[i].abi_stack_align;
        arg_al[i] = al;

        arg_fs[i] = aop->call_force_stack ||
                    (callee_params && i < callee_param_count && callee_params[i].abi_force_stack);

        /* LP64D: i32 args default to sign-extension to 64 bits unless zeroext is explicitly set;
         * i8/i16 respect signext/zeroext. Skip extension if value is already extended. */
        if (!arg_fp[i] && !is_vec && arg_w[i] < 8u) {
            uint32_t pattr = (callee_params && i < callee_param_count) ? callee_params[i].attrs : 0u;
            bool sext = ((arg_w[i] == 4u) && ((pattr & PIR_PATTR_ZEROEXT) == 0u)) ||
                        ((pattr & PIR_PATTR_SIGNEXT) != 0u);
            arg_v[i] = mat_ext(c, aop, arg_w[i], sext, loc);
            arg_w[i] = 8u;
        }
    }

    uint64_t out_bytes = rv64_plan_args(nargs, fixed_n, is_variadic,
                                        arg_fp, arg_w, arg_al, arg_fs, locs, NULL, NULL);
    if (out_bytes > c->mf->max_out_args_bytes) c->mf->max_out_args_bytes = out_bytes;

    if (out_bytes > 0u) {
        emit(c, minst_make_1(MI_CALL_ADJ_DOWN, 8u, loc, mop_imm((int64_t)out_bytes)));
    }

    for (uint32_t i = 0u; i < nargs; ++i) {
        const PirOperand *aop = &inst->operands[1u + i];
        bool is_vec = (aop->type.kind == PIR_TYPE_VECTOR);
        if (is_vec) {
            MVecArr arr = pir_isel_vec_to_arr(aop->type.u.vec);
            if (arg_w[i] > 16u) {
                if (locs[i].soff >= 0) {
                    MInst so = minst_make_2(MI_STORE_OUTARG, arg_w[i], loc,
                        mop_vreg_use(arg_v[i]), mop_imm(locs[i].soff));
                    so.arr = arr;
                    emit(c, so);
                }
            } else if (arg_w[i] == 8u && locs[i].soff >= 0) {
                MVReg g = new_gp(c);
                MInst tg = minst_make_3(MI_VEC_TO_GP, 8u, loc,
                    mop_vreg_def(g), mop_vreg_use(arg_v[i]), mop_imm(0));
                tg.arr = arr;
                emit(c, tg);
                emit(c, minst_make_2(MI_STORE_OUTARG, 8u, loc, mop_vreg_use(g), mop_imm(locs[i].soff)));
            } else if (arg_w[i] == 16u && locs[i].soff >= 0) {
                MInst so = minst_make_2(MI_STORE_OUTARG, 16u, loc,
                    mop_vreg_use(arg_v[i]), mop_imm(locs[i].soff));
                so.arr = arr;
                emit(c, so);
            } else if (arg_w[i] == 16u && locs[i].soff2 >= 0) {
                MVReg hi = new_gp(c);
                MInst tg = minst_make_3(MI_VEC_TO_GP, 16u, loc,
                    mop_vreg_def(hi), mop_vreg_use(arg_v[i]), mop_imm(1));
                tg.arr = arr;
                emit(c, tg);
                emit(c, minst_make_2(MI_STORE_OUTARG, 8u, loc, mop_vreg_use(hi), mop_imm(locs[i].soff2)));
            }
            continue;
        }
        if (locs[i].soff < 0) continue;
        emit(c, minst_make_2(MI_STORE_OUTARG, locs[i].byte_size, loc,
            mop_vreg_use(arg_v[i]), mop_imm(locs[i].soff)));
    }

    MVReg ind_v = MVREG_NONE;
    if (is_ind) ind_v = mat_op(c, &inst->operands[0], loc);

    MPCopyEntry *ents = nargs ? (MPCopyEntry *)calloc((size_t)nargs * 2u, sizeof(MPCopyEntry)) : NULL;
    if (nargs && !ents) abort();
    uint32_t nents = 0u;

    for (uint32_t i = 0u; i < nargs; ++i) {
        const PirOperand *aop = &inst->operands[1u + i];
        bool is_vec = (aop->type.kind == PIR_TYPE_VECTOR);
        if (is_vec) {
            MVecArr arr = pir_isel_vec_to_arr(aop->type.u.vec);
            if (arg_w[i] > 16u) {
                if (locs[i].fp_reg >= 0) {
                    MVReg fd = new_fp(c, arg_w[i]);
                    c->mf->vregs.data[fd].fixed_preg = RV32_FP(10u + (uint32_t)locs[i].fp_reg);
                    ents[nents].dst = fd; ents[nents].src = arg_v[i];
                    ents[nents].rclass = MREG_CLASS_FP; ents[nents].byte_size = arg_w[i];
                    nents++;
                }
                continue;
            }
            if (locs[i].gp_reg >= 0) {
                MVReg lo = new_gp(c);
                MInst tg0 = minst_make_3(MI_VEC_TO_GP, arg_w[i], loc,
                    mop_vreg_def(lo), mop_vreg_use(arg_v[i]), mop_imm(0));
                tg0.arr = arr;
                emit(c, tg0);
                MVReg fd = new_gp(c);
                c->mf->vregs.data[fd].fixed_preg = RV32_GP(10u + (uint32_t)locs[i].gp_reg);
                ents[nents].dst = fd; ents[nents].src = lo;
                ents[nents].rclass = MREG_CLASS_GP; ents[nents].byte_size = 8u;
                nents++;
            }
            if (locs[i].gp_reg2 >= 0) {
                MVReg hi = new_gp(c);
                MInst tg1 = minst_make_3(MI_VEC_TO_GP, 16u, loc,
                    mop_vreg_def(hi), mop_vreg_use(arg_v[i]), mop_imm(1));
                tg1.arr = arr;
                emit(c, tg1);
                MVReg fd = new_gp(c);
                c->mf->vregs.data[fd].fixed_preg = RV32_GP(10u + (uint32_t)locs[i].gp_reg2);
                ents[nents].dst = fd; ents[nents].src = hi;
                ents[nents].rclass = MREG_CLASS_GP; ents[nents].byte_size = 8u;
                nents++;
            }
            continue;
        }
        if (locs[i].fp_reg >= 0) {
            MVReg fd = new_fp(c, arg_w[i]);
            c->mf->vregs.data[fd].fixed_preg = RV32_FP(10u + (uint32_t)locs[i].fp_reg);
            ents[nents].dst = fd; ents[nents].src = arg_v[i];
            ents[nents].rclass = MREG_CLASS_FP; ents[nents].byte_size = arg_w[i];
            nents++;
        } else if (locs[i].gp_reg >= 0) {
            MVReg src_g = arg_v[i];
            if (arg_fp[i]) {
                src_g = new_gp(c);
                emit(c, minst_make_2(MI_RV32_FMV_X_W, arg_w[i], loc,
                    mop_vreg_def(src_g), mop_vreg_use(arg_v[i])));
            }
            MVReg fd = new_gp(c);
            c->mf->vregs.data[fd].fixed_preg = RV32_GP(10u + (uint32_t)locs[i].gp_reg);
            ents[nents].dst = fd; ents[nents].src = src_g;
            ents[nents].rclass = MREG_CLASS_GP; ents[nents].byte_size = 8u;
            nents++;
        }
    }

    if (nents > 0u) {
        uint32_t pid = mfunc_add_pcopy(c->mf, ents, nents);
        MInst pc = minst_make(MI_PCOPY, 8u, loc);
        pc.aux_id = pid;
        emit(c, pc);
    }
    free(ents);

    if (is_ind) {
        MInst ci = minst_make(MI_RV32_CALL_IND, 8u, loc);
        ci.is_call = true; ci.op_count = 1u; ci.ops[0] = mop_vreg_use(ind_v);
        emit(c, ci);
    } else {
        MInst cl = minst_make(MI_RV32_CALL, 8u, loc);
        cl.is_call = true; cl.op_count = 1u;
        cl.ops[0]  = mop_sym(inst->operands[0].u.sym.name, 0, true, false, false);
        emit(c, cl);
    }

    uint32_t rc = pir_inst_result_count(inst);
    if (rc > 0u &&
        !(rc == 1u && csig.ret_type.kind == PIR_TYPE_SCALAR && csig.ret_type.u.scalar == PIR_SCALAR_VOID)) {
        uint32_t g_idx = 0u, f_idx = 0u;
        for (uint32_t k = 0u; k < rc; ++k) {
            PirValueId rvid = pir_inst_result(inst, k);
            PirType rt = (rvid != PIR_INVALID_ID)
                       ? c->fn->values.data[rvid].type
                       : (csig.callee_sig ? pir_sig_ret_type(csig.callee_sig, k)
                          : (csig.callee_fn ? pir_fn_ret_type(csig.callee_fn, k) : csig.ret_type));
            if (rt.kind == PIR_TYPE_VECTOR) {
                c->mf->has_vec = true;
                MVecArr arr = pir_isel_vec_to_arr(rt.u.vec);
                uint8_t vb = pir_isel_vec_arr_mem_bytes(arr);
                if (vb > 16u) {
                    MPReg fp_p = RV32_FP(10u + f_idx++);
                    if (rvid != PIR_INVALID_ID) {
                        MInst cp = minst_make_2(MI_COPY, vb, loc,
                            mop_vreg_def(c->val_vreg[rvid]), mop_preg_use(fp_p));
                        emit(c, cp);
                    }
                } else if (vb == 8u) {
                    MPReg gp_p = RV32_GP(10u + g_idx++);
                    if (rvid != PIR_INVALID_ID) {
                        MInst fg = minst_make_2(MI_VEC_FROM_GP, 8u, loc,
                            mop_vreg_def(c->val_vreg[rvid]), mop_preg_use(gp_p));
                        fg.arr = arr;
                        emit(c, fg);
                    }
                } else {
                    MPReg lo_p = RV32_GP(10u + g_idx++);
                    MPReg hi_p = RV32_GP(10u + g_idx++);
                    if (rvid != PIR_INVALID_ID) {
                        MInst fg = minst_make_3(MI_VEC_FROM_GP, 16u, loc,
                            mop_vreg_def(c->val_vreg[rvid]), mop_preg_use(lo_p), mop_preg_use(hi_p));
                        fg.arr = arr;
                        emit(c, fg);
                    }
                }
            } else if (pir_isel_is_fp_type(rt)) {
                MPReg fp_p = RV32_FP(10u + f_idx++);
                if (rvid != PIR_INVALID_ID) {
                    MInst cp = minst_make_2(MI_COPY, rv64_val_width(rt), loc,
                        mop_vreg_def(c->val_vreg[rvid]), mop_preg_use(fp_p));
                    emit(c, cp);
                }
            } else {
                MPReg gp_p = RV32_GP(10u + g_idx++);
                if (rvid != PIR_INVALID_ID) {
                    emit(c, minst_make_2(MI_COPY, 8u, loc,
                        mop_vreg_def(c->val_vreg[rvid]), mop_preg_use(gp_p)));
                }
            }
        }
    }

    if (out_bytes > 0u) {
        emit(c, minst_make_1(MI_CALL_ADJ_UP, 8u, loc, mop_imm((int64_t)out_bytes)));
    }

    free(arg_v); free(arg_fp); free(arg_w); free(arg_al); free(arg_fs); free(locs);
}

/* =========================================================================
 * Integer Division & Remainder (RV64M div/divu/rem/remu & divw/divuw/remw/remuw)
 * ========================================================================= */

static void isel_div_rem(Rv64ISelCtx *c, PirInstId iid, const PirInst *inst, uint32_t loc) {
    uint8_t w = rv64_val_width(inst->ty);
    bool is_s   = (inst->op == PIR_OP_DIV_S || inst->op == PIR_OP_REM_S);
    bool is_rem = (inst->op == PIR_OP_REM_S || inst->op == PIR_OP_REM_U);
    MVReg dst = c->val_vreg[inst->results[0]];
    uint8_t opw = (w <= 4u) ? 4u : 8u;

    /* Same-block DIV + REM CSE: rem = a - q * b (4c MUL+SUB vs 16c DIV!). */
    if (is_rem && c->div_for_rem && c->div_for_rem[iid] != PIR_INVALID_ID) {
        const PirInst *di = &c->fn->insts.data[c->div_for_rem[iid]];
        if (pir_isel_div_rem_flags_compat(is_s, di->flags, inst->flags)) {
            MVReg q = c->val_vreg[di->results[0]];
            MVReg a = (w < 4u) ? mat_ext(c, &inst->operands[0], w, is_s, loc) : mat_op(c, &inst->operands[0], loc);
            MVReg b = (w < 4u) ? mat_ext(c, &inst->operands[1], w, is_s, loc) : mat_op(c, &inst->operands[1], loc);
            MVReg prod = new_gp(c);
            emit(c, minst_make_3(MI_RV32_MUL, opw, loc, mop_vreg_def(prod), mop_vreg_use(q), mop_vreg_use(b)));
            emit(c, minst_make_3(MI_RV32_SUB, opw, loc, mop_vreg_def(dst), mop_vreg_use(a), mop_vreg_use(prod)));
            return;
        }
    }

    /* Power-of-2 constant divisor strength reduction. */
    uint64_t kv = 0u;
    if (rv64_eval_const_u64(c, &inst->operands[1], &kv)) {
        uint64_t k = (w == 1u) ? (kv & 0xFFu) : (w == 2u) ? (kv & 0xFFFFu)
                   : (w == 4u) ? (kv & UINT64_C(0xFFFFFFFF)) : kv;
        uint32_t sh = 0u;
        if (k != 0u && rv64_is_pow2_u64(k, &sh)) {
            if (!is_s) {
                MVReg a = (w < 4u) ? mat_ext(c, &inst->operands[0], w, false, loc)
                                   : mat_op(c, &inst->operands[0], loc);
                if (!is_rem) {
                    if (sh == 0u) {
                        if (w == 4u && !rv64_is_already_sext_i32(c, &inst->operands[0])) {
                            emit_ext(c, dst, a, 4u, true, loc);
                        } else {
                            emit_copy(c, dst, a, 8u, loc);
                        }
                    } else {
                        emit(c, minst_make_3(MI_RV32_SRLI, opw, loc,
                            mop_vreg_def(dst), mop_vreg_use(a), mop_imm((int64_t)sh)));
                    }
                    return;
                } else {
                    uint64_t mask = k - 1u;
                    if (mask == 0u) { emit_li(c, dst, 0u, loc); return; }
                    if (mask <= 2047u) {
                        emit(c, minst_make_3(MI_RV32_ANDI, 8u, loc,
                            mop_vreg_def(dst), mop_vreg_use(a), mop_imm((int64_t)mask)));
                        return;
                    }
                }
            } else if (!is_rem && sh >= 1u && sh < (uint32_t)w * 8u - 1u && (w == 4u || w == 8u)) {
                /* Signed div by 2^sh (k > 1, k != MIN_INT): add bias = (a >> (bits-1)) >>> (bits-sh). */
                uint32_t bits = (uint32_t)w * 8u;
                MVReg a = mat_op(c, &inst->operands[0], loc);
                MVReg sgn = new_gp(c), bias = new_gp(c), adj = new_gp(c);
                emit(c, minst_make_3(MI_RV32_SRAI, opw, loc,
                    mop_vreg_def(sgn), mop_vreg_use(a), mop_imm((int64_t)(bits - 1u))));
                emit(c, minst_make_3(MI_RV32_SRLI, opw, loc,
                    mop_vreg_def(bias), mop_vreg_use(sgn), mop_imm((int64_t)(bits - sh))));
                emit(c, minst_make_3(MI_RV32_ADD, opw, loc,
                    mop_vreg_def(adj), mop_vreg_use(a), mop_vreg_use(bias)));
                emit(c, minst_make_3(MI_RV32_SRAI, opw, loc,
                    mop_vreg_def(dst), mop_vreg_use(adj), mop_imm((int64_t)sh)));
                return;
            }
        }
    }

    bool need_trap = !(inst->flags & PIR_FLAG_UNSAFE);
    bool is_la64   = (c->target && c->target->arch == PIR_ARCH_LOONGARCH64);
    bool la64_u32  = (is_la64 && !is_s && w == 4u);
    /* On LoongArch64 (LA464), 32-bit div.w/mod.w/div.wu/mod.wu architecturally require
     * sign-extended 32-bit inputs (UNPREDICTABLE on zero-extended inputs). Always extend
     * operands on LA64 and execute unsigned 32-bit div/rem via 64-bit div.du/mod.du on
     * zero-extended operands, then sign-extend the 32-bit result to preserve SEXT32. */
    MVReg a = (w == 4u && !need_trap && !is_la64) ? mat_op(c, &inst->operands[0], loc)
                                                  : mat_ext(c, &inst->operands[0], w, is_s, loc);
    MVReg b = (w == 4u && !need_trap && !is_la64) ? mat_op(c, &inst->operands[1], loc)
                                                  : mat_ext(c, &inst->operands[1], w, is_s, loc);

    if (need_trap) {
        emit_trap_if_cmp_op(c, MCOND_EQ, mop_vreg_use(b), mop_preg_use(RV32_ZERO), loc);

        if (is_s && !(inst->flags & PIR_FLAG_WRAP)) {
            uint64_t min_v = (w == 1u) ? UINT64_C(0xFFFFFFFFFFFFFF80)
                           : (w == 2u) ? UINT64_C(0xFFFFFFFFFFFF8000)
                           : (w == 4u) ? UINT64_C(0xFFFFFFFF80000000)
                                       : UINT64_C(0x8000000000000000);
            MVReg min_r = new_gp(c); emit_li(c, min_r, min_v, loc);
            MVReg d1 = new_gp(c), d2 = new_gp(c), both = new_gp(c);
            emit(c, minst_make_3(MI_RV32_XOR, 8u, loc, mop_vreg_def(d1), mop_vreg_use(a), mop_vreg_use(min_r)));
            emit(c, minst_make_3(MI_RV32_ADDI, 8u, loc, mop_vreg_def(d2), mop_vreg_use(b), mop_imm(1)));
            emit(c, minst_make_3(MI_RV32_OR, 8u, loc, mop_vreg_def(both), mop_vreg_use(d1), mop_vreg_use(d2)));
            emit_trap_if_cmp_op(c, MCOND_EQ, mop_vreg_use(both), mop_preg_use(RV32_ZERO), loc);
        }
    }

    /* RISC-V div/divw/rem/remw natively produce MIN_INT / 0 for MIN_INT / -1 (matches [wrap])! */
    MOpcode mop = is_rem ? (is_s ? MI_RV32_REM : MI_RV32_REMU)
                         : (is_s ? MI_RV32_DIV : MI_RV32_DIVU);
    if (la64_u32) {
        MVReg raw = new_gp(c);
        emit(c, minst_make_3(mop, 8u, loc, mop_vreg_def(raw), mop_vreg_use(a), mop_vreg_use(b)));
        emit_ext(c, dst, raw, 4u, true, loc);
    } else {
        emit(c, minst_make_3(mop, opw, loc, mop_vreg_def(dst), mop_vreg_use(a), mop_vreg_use(b)));
    }
}

/* =========================================================================
 * Vector Scalar-Lane Fallback Callbacks (Shared by RV64 RVV & LoongArch64 LSX)
 * ========================================================================= */

static void rv64_emit_gp_select_branchless(Rv64ISelCtx *c, MVReg dst, MVReg cond01,
                                           MVReg tv, MVReg fv, uint32_t loc) {
    MVReg mask = new_gp(c), diff = new_gp(c), masked = new_gp(c);
    emit(c, minst_make_3(MI_RV32_SUB, 8u, loc,
        mop_vreg_def(mask), mop_preg_use(RV32_ZERO), mop_vreg_use(cond01)));
    emit(c, minst_make_3(MI_RV32_XOR, 8u, loc,
        mop_vreg_def(diff), mop_vreg_use(tv), mop_vreg_use(fv)));
    emit(c, minst_make_3(MI_RV32_AND, 8u, loc,
        mop_vreg_def(masked), mop_vreg_use(diff), mop_vreg_use(mask)));
    emit(c, minst_make_3(MI_RV32_XOR, 8u, loc,
        mop_vreg_def(dst), mop_vreg_use(fv), mop_vreg_use(masked)));
}

static void rv64_vec_scalar_div_rem_cb(void *vctx, PirOpcode op, PirType el_ty, uint32_t flags,
                                       MVReg la, MVReg lb, MVReg dst, uint32_t loc) {
    Rv64ISelCtx *c = (Rv64ISelCtx *)vctx;
    uint8_t w = rv64_val_width(el_ty);
    bool is_s    = (op == PIR_OP_DIV_S || op == PIR_OP_REM_S);
    bool is_rem  = (op == PIR_OP_REM_S || op == PIR_OP_REM_U);
    bool is_la64 = (c->target && c->target->arch == PIR_ARCH_LOONGARCH64);
    /* On LoongArch64 (LA464), unsigned MI_VEC_EXTRACT (vpickve2gr.{b,h,w}u) zero-extends
     * lanes to 64 bits; use 64-bit div.du/mod.du because div.wu/mod.wu require sign-extended
     * 32-bit inputs on real hardware. */
    uint8_t opw = (w > 4u || (is_la64 && !is_s)) ? 8u : 4u;
    bool need_trap = !(flags & PIR_FLAG_UNSAFE);

    if (need_trap) {
        emit_trap_if_cmp_op(c, MCOND_EQ, mop_vreg_use(lb), mop_preg_use(RV32_ZERO), loc);
        if (is_s && !(flags & PIR_FLAG_WRAP)) {
            uint64_t min_v = (w == 1u) ? UINT64_C(0xFFFFFFFFFFFFFF80)
                           : (w == 2u) ? UINT64_C(0xFFFFFFFFFFFF8000)
                           : (w == 4u) ? UINT64_C(0xFFFFFFFF80000000)
                                       : UINT64_C(0x8000000000000000);
            MVReg min_r = new_gp(c); emit_li(c, min_r, min_v, loc);
            MVReg d1 = new_gp(c), d2 = new_gp(c), both = new_gp(c);
            emit(c, minst_make_3(MI_RV32_XOR, 8u, loc, mop_vreg_def(d1), mop_vreg_use(la), mop_vreg_use(min_r)));
            emit(c, minst_make_3(MI_RV32_ADDI, 8u, loc, mop_vreg_def(d2), mop_vreg_use(lb), mop_imm(1)));
            emit(c, minst_make_3(MI_RV32_OR, 8u, loc, mop_vreg_def(both), mop_vreg_use(d1), mop_vreg_use(d2)));
            emit_trap_if_cmp_op(c, MCOND_EQ, mop_vreg_use(both), mop_preg_use(RV32_ZERO), loc);
        }
    }

    MOpcode mop = is_rem ? (is_s ? MI_RV32_REM : MI_RV32_REMU)
                         : (is_s ? MI_RV32_DIV : MI_RV32_DIVU);
    emit(c, minst_make_3(mop, opw, loc, mop_vreg_def(dst), mop_vreg_use(la), mop_vreg_use(lb)));
}

static void rv64_vec_scalar_fptoi_impl(Rv64ISelCtx *c, bool is_signed, PirType src_ty,
                                       PirType dst_ty, uint32_t flags,
                                       MVReg src, MVReg dst, uint32_t loc) {
    bool is_trp = (flags & PIR_FLAG_TRAP) != 0u;
    bool is_uns = (flags & PIR_FLAG_UNSAFE) != 0u;
    uint8_t fw  = rv64_val_width(src_ty);
    uint8_t dw  = rv64_val_width(dst_ty);

    if (is_trp) {
        MVReg fd = src;
        if (fw == 4u) {
            fd = new_fp(c, 8u);
            emit(c, minst_make_2(MI_RV32_FCVT_D_S, 8u, loc, mop_vreg_def(fd), mop_vreg_use(src)));
        }
        MVReg ord = new_gp(c);
        emit(c, minst_make_3(MI_RV32_FEQ, 8u, loc,
            mop_vreg_def(ord), mop_vreg_use(fd), mop_vreg_use(fd)));
        emit_trap_if_cmp_op(c, MCOND_EQ, mop_vreg_use(ord), mop_preg_use(RV32_ZERO), loc);

        PirFptoiBounds b = pir_isel_fptoi_bounds(is_signed, dw);
        MVReg v_lo = new_fp(c, 8u), v_hi = new_fp(c, 8u);
        emit_load_imm_fp(c, v_lo, b.lo_f64_bits, 8u, loc);
        emit_load_imm_fp(c, v_hi, b.hi_f64_bits, 8u, loc);

        MVReg bad_lo = new_gp(c), bad_hi = new_gp(c);
        emit(c, minst_make_3(b.lo_use_lt ? MI_RV32_FLT : MI_RV32_FLE, 8u, loc,
            mop_vreg_def(bad_lo), mop_vreg_use(fd), mop_vreg_use(v_lo)));
        emit_trap_if_nz(c, bad_lo, loc);

        emit(c, minst_make_3(MI_RV32_FLE, 8u, loc,
            mop_vreg_def(bad_hi), mop_vreg_use(v_hi), mop_vreg_use(fd)));
        emit_trap_if_nz(c, bad_hi, loc);

        MInst cv = minst_make(is_signed ? MI_RV32_FCVT_W_F : MI_RV32_FCVT_WU_F, fw, loc);
        cv.aux_width = (dw == 8u) ? 8u : 4u;
        cv.op_count  = 2u; cv.ops[0] = mop_vreg_def(dst); cv.ops[1] = mop_vreg_use(src);
        emit(c, cv);
        return;
    }

    if (is_uns) {
        MInst cv = minst_make(is_signed ? MI_RV32_FCVT_W_F : MI_RV32_FCVT_WU_F, fw, loc);
        cv.aux_width = (dw == 8u) ? 8u : 4u;
        cv.op_count  = 2u; cv.ops[0] = mop_vreg_def(dst); cv.ops[1] = mop_vreg_use(src);
        emit(c, cv);
        return;
    }

    /* Default & [sat]: completely branchless so cur_mblk never changes! */
    MVReg ord = new_gp(c);
    emit(c, minst_make_3(MI_RV32_FEQ, fw, loc,
        mop_vreg_def(ord), mop_vreg_use(src), mop_vreg_use(src)));

    MVReg raw = new_gp(c);
    MInst cv = minst_make(is_signed ? MI_RV32_FCVT_W_F : MI_RV32_FCVT_WU_F, fw, loc);
    cv.aux_width = (dw == 8u) ? 8u : 4u;
    cv.op_count  = 2u; cv.ops[0] = mop_vreg_def(raw); cv.ops[1] = mop_vreg_use(src);
    emit(c, cv);

    MVReg mask = new_gp(c);
    emit(c, minst_make_3(MI_RV32_SUB, 8u, loc,
        mop_vreg_def(mask), mop_preg_use(RV32_ZERO), mop_vreg_use(ord)));
    MVReg clean = (dw < 4u) ? new_gp(c) : dst;
    emit(c, minst_make_3(MI_RV32_AND, 8u, loc,
        mop_vreg_def(clean), mop_vreg_use(raw), mop_vreg_use(mask)));

    if (dw < 4u) {
        uint64_t mn = is_signed ? (dw == 1u ? UINT64_C(0xFFFFFFFFFFFFFF80) : UINT64_C(0xFFFFFFFFFFFF8000)) : 0u;
        uint64_t mx = is_signed ? (dw == 1u ? 127u : 32767u) : (dw == 1u ? 255u : 65535u);
        MVReg rmn = new_gp(c), rmx = new_gp(c);
        emit_li(c, rmn, mn, loc); emit_li(c, rmx, mx, loc);
        MVReg c_lo = new_gp(c), t1 = new_gp(c), c_hi = new_gp(c);
        emit(c, minst_make_3(is_signed ? MI_RV32_SLT : MI_RV32_SLTU, 8u, loc,
            mop_vreg_def(c_lo), mop_vreg_use(clean), mop_vreg_use(rmn)));
        rv64_emit_gp_select_branchless(c, t1, c_lo, rmn, clean, loc);
        emit(c, minst_make_3(is_signed ? MI_RV32_SLT : MI_RV32_SLTU, 8u, loc,
            mop_vreg_def(c_hi), mop_vreg_use(rmx), mop_vreg_use(t1)));
        rv64_emit_gp_select_branchless(c, dst, c_hi, rmx, t1, loc);
    }
}

static void rv64_vec_scalar_fptoi_cb(void *vctx, bool is_signed, PirType src_ty, PirType dst_ty,
                                     uint32_t flags, MVReg src, MVReg dst, uint32_t loc) {
    rv64_vec_scalar_fptoi_impl((Rv64ISelCtx *)vctx, is_signed, src_ty, dst_ty, flags, src, dst, loc);
}

static void rv64_vec_scalar_itofp_cb(void *vctx, bool is_signed, PirType src_ty, PirType dst_ty,
                                     MVReg src, MVReg dst, uint32_t loc) {
    Rv64ISelCtx *c = (Rv64ISelCtx *)vctx;
    uint8_t sw = rv64_val_width(src_ty);
    uint8_t fw = rv64_val_width(dst_ty);
    MInst f = minst_make(is_signed ? MI_RV32_FCVT_F_W : MI_RV32_FCVT_F_WU, fw, loc);
    f.aux_width = (sw == 8u) ? 8u : 4u;
    f.op_count  = 2u; f.ops[0] = mop_vreg_def(dst); f.ops[1] = mop_vreg_use(src);
    emit(c, f);
}

/* =========================================================================
 * Main Instruction Selection Dispatcher
 * ========================================================================= */

static void rv64_emit_ovf_out(Rv64ISelCtx *c, MOperand lhs, MOperand rhs, MCond cc,
                              MVReg dst_ovf, bool fuse_br, uint32_t t_mb, uint32_t f_mb,
                              uint32_t loc) {
    if (fuse_br) {
        emit(c, minst_make_4(MI_RV32_BCC, 8u, loc, lhs, rhs, mop_cond(cc), mop_block(t_mb)));
        emit(c, minst_make_1(MI_RV32_J, 8u, loc, mop_block(f_mb)));
        mfunc_add_edge(c->mf, c->cur_mblk, t_mb);
        mfunc_add_edge(c->mf, c->cur_mblk, f_mb);
        return;
    }
    if (cc == MCOND_NE) {
        if (rhs.kind == MOP_PREG && rhs.u.preg == RV32_ZERO) {
            emit(c, minst_make_3(MI_RV32_SLTU, 8u, loc,
                mop_vreg_def(dst_ovf), mop_preg_use(RV32_ZERO), lhs));
        } else {
            MVReg d = new_gp(c);
            emit(c, minst_make_3(MI_RV32_XOR, 8u, loc, mop_vreg_def(d), lhs, rhs));
            emit(c, minst_make_3(MI_RV32_SLTU, 8u, loc,
                mop_vreg_def(dst_ovf), mop_preg_use(RV32_ZERO), mop_vreg_use(d)));
        }
    } else if (cc == MCOND_LT) {
        emit(c, minst_make_3(MI_RV32_SLT, 8u, loc, mop_vreg_def(dst_ovf), lhs, rhs));
    } else {
        /* MCOND_CC: unsigned less-than */
        emit(c, minst_make_3(MI_RV32_SLTU, 8u, loc, mop_vreg_def(dst_ovf), lhs, rhs));
    }
}

static void rv64_emit_ovf_core(Rv64ISelCtx *c, const PirInst *inst, MVReg dst_val, MVReg dst_ovf,
                               bool fuse_br, uint32_t t_mb, uint32_t f_mb, uint32_t loc) {
    PirOpcode op = inst->op;
    bool is_signed = (op == PIR_OP_ADD_OVF_S || op == PIR_OP_SUB_OVF_S || op == PIR_OP_MUL_OVF_S);
    bool is_add    = (op == PIR_OP_ADD_OVF_S || op == PIR_OP_ADD_OVF_U);
    bool is_sub    = (op == PIR_OP_SUB_OVF_S || op == PIR_OP_SUB_OVF_U);
    uint8_t w      = rv64_val_width(inst->ty);
    uint32_t bits  = (uint32_t)w * 8u;

    const PirOperand *op0 = &inst->operands[0];
    const PirOperand *op1 = &inst->operands[1];
    if ((is_add || !is_sub) && op0->kind == PIR_OPER_IMM_INT && op1->kind != PIR_OPER_IMM_INT) {
        const PirOperand *tmp = op0; op0 = op1; op1 = tmp;
    }

    if (bits < 64u) {
        /* Perform exact 64-bit arithmetic on sign/zero-extended inputs (32x32 fits in 64b). */
        MVReg a = mat_ext(c, op0, w, is_signed, loc);
        MVReg s64 = new_gp(c);
        uint64_t raw_c = 0u;
        bool has_imm = (is_add || is_sub) && rv64_eval_const_u64(c, op1, &raw_c);
        bool used_imm = false;
        if (has_imm) {
            int64_t val_i = is_signed
                ? ((bits == 8u)  ? (int64_t)(int8_t)raw_c
                 : (bits == 16u) ? (int64_t)(int16_t)raw_c
                                 : (int64_t)(int32_t)raw_c)
                : (int64_t)(raw_c & ((bits == 8u) ? 0xFFu : (bits == 16u) ? 0xFFFFu : UINT64_C(0xFFFFFFFF)));
            int64_t delta = is_add ? val_i : -val_i;
            if (delta >= -2048 && delta <= 2047) {
                emit(c, minst_make_3(MI_RV32_ADDI, 8u, loc,
                    mop_vreg_def(s64), mop_vreg_use(a), mop_imm(delta)));
                used_imm = true;
            }
        }
        if (!used_imm) {
            MVReg b = mat_ext(c, op1, w, is_signed, loc);
            MOpcode mop = is_add ? MI_RV32_ADD : is_sub ? MI_RV32_SUB : MI_RV32_MUL;
            emit(c, minst_make_3(mop, 8u, loc,
                mop_vreg_def(s64), mop_vreg_use(a), mop_vreg_use(b)));
        }
        if (is_signed) {
            if (w == 4u) {
                emit(c, minst_make_3(MI_RV32_ADDI, 4u, loc,
                    mop_vreg_def(dst_val), mop_vreg_use(s64), mop_imm(0)));
            } else {
                int64_t sh = (int64_t)(64u - bits);
                MVReg tmp = new_gp(c);
                emit(c, minst_make_3(MI_RV32_SLLI, 8u, loc,
                    mop_vreg_def(tmp), mop_vreg_use(s64), mop_imm(sh)));
                emit(c, minst_make_3(MI_RV32_SRAI, 8u, loc,
                    mop_vreg_def(dst_val), mop_vreg_use(tmp), mop_imm(sh)));
            }
            rv64_emit_ovf_out(c, mop_vreg_use(s64), mop_vreg_use(dst_val), MCOND_NE,
                              dst_ovf, fuse_br, t_mb, f_mb, loc);
        } else {
            MVReg hi = new_gp(c);
            emit(c, minst_make_3(MI_RV32_SRLI, 8u, loc,
                mop_vreg_def(hi), mop_vreg_use(s64), mop_imm((int64_t)bits)));
            if (w == 4u) {
                emit(c, minst_make_3(MI_RV32_ADDI, 4u, loc,
                    mop_vreg_def(dst_val), mop_vreg_use(s64), mop_imm(0)));
            } else {
                emit_copy(c, dst_val, s64, 8u, loc);
            }
            rv64_emit_ovf_out(c, mop_vreg_use(hi), mop_preg_use(RV32_ZERO), MCOND_NE,
                              dst_ovf, fuse_br, t_mb, f_mb, loc);
        }
        return;
    }

    /* 64-bit scalar overflow operations. */
    MVReg a = mat_op(c, op0, loc);
    uint64_t raw_c = 0u;
    bool has_imm = (is_add || is_sub) && rv64_eval_const_u64(c, op1, &raw_c);
    int64_t sv = (int64_t)raw_c;

    if (op == PIR_OP_ADD_OVF_U) {
        if (has_imm && sv >= -2048 && sv <= 2047) {
            emit(c, minst_make_3(MI_RV32_ADDI, 8u, loc,
                mop_vreg_def(dst_val), mop_vreg_use(a), mop_imm(sv)));
        } else {
            MVReg b = mat_op(c, op1, loc);
            emit(c, minst_make_3(MI_RV32_ADD, 8u, loc,
                mop_vreg_def(dst_val), mop_vreg_use(a), mop_vreg_use(b)));
        }
        rv64_emit_ovf_out(c, mop_vreg_use(dst_val), mop_vreg_use(a), MCOND_CC,
                          dst_ovf, fuse_br, t_mb, f_mb, loc);
        return;
    }
    if (op == PIR_OP_SUB_OVF_U) {
        MVReg b = mat_op(c, op1, loc);
        emit(c, minst_make_3(MI_RV32_SUB, 8u, loc,
            mop_vreg_def(dst_val), mop_vreg_use(a), mop_vreg_use(b)));
        rv64_emit_ovf_out(c, mop_vreg_use(a), mop_vreg_use(b), MCOND_CC,
                          dst_ovf, fuse_br, t_mb, f_mb, loc);
        return;
    }
    if (op == PIR_OP_MUL_OVF_U) {
        MVReg b = mat_op(c, op1, loc);
        MVReg hi = new_gp(c);
        emit(c, minst_make_3(MI_RV32_MUL, 8u, loc,
            mop_vreg_def(dst_val), mop_vreg_use(a), mop_vreg_use(b)));
        emit(c, minst_make_3(MI_RV32_MULHU, 8u, loc,
            mop_vreg_def(hi), mop_vreg_use(a), mop_vreg_use(b)));
        rv64_emit_ovf_out(c, mop_vreg_use(hi), mop_preg_use(RV32_ZERO), MCOND_NE,
                          dst_ovf, fuse_br, t_mb, f_mb, loc);
        return;
    }
    if (op == PIR_OP_ADD_OVF_S) {
        if (has_imm && sv >= -2048 && sv <= 2047) {
            emit(c, minst_make_3(MI_RV32_ADDI, 8u, loc,
                mop_vreg_def(dst_val), mop_vreg_use(a), mop_imm(sv)));
            if (sv == 0) {
                if (fuse_br) {
                    emit(c, minst_make_1(MI_RV32_J, 8u, loc, mop_block(f_mb)));
                    mfunc_add_edge(c->mf, c->cur_mblk, f_mb);
                } else {
                    emit(c, minst_make_2(MI_RV32_LI, 8u, loc, mop_vreg_def(dst_ovf), mop_imm(0)));
                }
            } else if (sv > 0) {
                rv64_emit_ovf_out(c, mop_vreg_use(dst_val), mop_vreg_use(a), MCOND_LT,
                                  dst_ovf, fuse_br, t_mb, f_mb, loc);
            } else {
                rv64_emit_ovf_out(c, mop_vreg_use(a), mop_vreg_use(dst_val), MCOND_LT,
                                  dst_ovf, fuse_br, t_mb, f_mb, loc);
            }
            return;
        }
        MVReg b = mat_op(c, op1, loc);
        MVReg t1 = new_gp(c), t2 = new_gp(c);
        emit(c, minst_make_3(MI_RV32_ADD, 8u, loc,
            mop_vreg_def(dst_val), mop_vreg_use(a), mop_vreg_use(b)));
        emit(c, minst_make_3(MI_RV32_SLTI, 8u, loc,
            mop_vreg_def(t1), mop_vreg_use(b), mop_imm(0)));
        emit(c, minst_make_3(MI_RV32_SLT, 8u, loc,
            mop_vreg_def(t2), mop_vreg_use(dst_val), mop_vreg_use(a)));
        rv64_emit_ovf_out(c, mop_vreg_use(t1), mop_vreg_use(t2), MCOND_NE,
                          dst_ovf, fuse_br, t_mb, f_mb, loc);
        return;
    }
    if (op == PIR_OP_SUB_OVF_S) {
        if (has_imm && sv >= -2047 && sv <= 2048) {
            emit(c, minst_make_3(MI_RV32_ADDI, 8u, loc,
                mop_vreg_def(dst_val), mop_vreg_use(a), mop_imm(-sv)));
            if (sv == 0) {
                if (fuse_br) {
                    emit(c, minst_make_1(MI_RV32_J, 8u, loc, mop_block(f_mb)));
                    mfunc_add_edge(c->mf, c->cur_mblk, f_mb);
                } else {
                    emit(c, minst_make_2(MI_RV32_LI, 8u, loc, mop_vreg_def(dst_ovf), mop_imm(0)));
                }
            } else if (sv > 0) {
                rv64_emit_ovf_out(c, mop_vreg_use(a), mop_vreg_use(dst_val), MCOND_LT,
                                  dst_ovf, fuse_br, t_mb, f_mb, loc);
            } else {
                rv64_emit_ovf_out(c, mop_vreg_use(dst_val), mop_vreg_use(a), MCOND_LT,
                                  dst_ovf, fuse_br, t_mb, f_mb, loc);
            }
            return;
        }
        MVReg b = mat_op(c, op1, loc);
        MVReg t1 = new_gp(c), t2 = new_gp(c);
        emit(c, minst_make_3(MI_RV32_SUB, 8u, loc,
            mop_vreg_def(dst_val), mop_vreg_use(a), mop_vreg_use(b)));
        emit(c, minst_make_3(MI_RV32_SLTI, 8u, loc,
            mop_vreg_def(t1), mop_vreg_use(b), mop_imm(0)));
        emit(c, minst_make_3(MI_RV32_SLT, 8u, loc,
            mop_vreg_def(t2), mop_vreg_use(a), mop_vreg_use(dst_val)));
        rv64_emit_ovf_out(c, mop_vreg_use(t1), mop_vreg_use(t2), MCOND_NE,
                          dst_ovf, fuse_br, t_mb, f_mb, loc);
        return;
    }

    /* PIR_OP_MUL_OVF_S (i64): overflow iff mulh(a, b) != (mul(a, b) >>s 63). */
    MVReg b = mat_op(c, op1, loc);
    MVReg hi = new_gp(c), sgn = new_gp(c);
    emit(c, minst_make_3(MI_RV32_MUL, 8u, loc,
        mop_vreg_def(dst_val), mop_vreg_use(a), mop_vreg_use(b)));
    emit(c, minst_make_3(MI_RV32_MULH, 8u, loc,
        mop_vreg_def(hi), mop_vreg_use(a), mop_vreg_use(b)));
    emit(c, minst_make_3(MI_RV32_SRAI, 8u, loc,
        mop_vreg_def(sgn), mop_vreg_use(dst_val), mop_imm(63)));
    rv64_emit_ovf_out(c, mop_vreg_use(hi), mop_vreg_use(sgn), MCOND_NE,
                      dst_ovf, fuse_br, t_mb, f_mb, loc);
}

static void isel_inst(Rv64ISelCtx *c, PirInstId iid, const PirInst *inst) {
    if (c->inst_fused && c->inst_fused[iid]) return;
    uint32_t loc = inst->loc_idx;

    if (inst->op != PIR_OP_LOAD && inst->op != PIR_OP_STORE &&
        inst->op != PIR_OP_CALL && inst->op != PIR_OP_CALL_INDIRECT &&
        inst->op != PIR_OP_RET &&
        (inst->ty.kind == PIR_TYPE_VECTOR ||
         (inst->operand_count >= 1u && inst->operands[0].type.kind == PIR_TYPE_VECTOR) ||
         inst->op == PIR_OP_SPLAT || inst->op == PIR_OP_EXTRACT ||
         inst->op == PIR_OP_INSERT || inst->op == PIR_OP_SHUFFLE)) {
        MVReg dst0 = (inst->results[0] != PIR_INVALID_ID) ? c->val_vreg[inst->results[0]] : MVREG_NONE;

        if (inst->op == PIR_OP_ADD && inst->ty.kind == PIR_TYPE_VECTOR &&
            c->is_fusion_root && c->is_fusion_root[iid] == 5u &&
            inst->results[0] != PIR_INVALID_ID) {
            PirOperand acc_op, a_op, b_op;
            bool is_signed = false, is_vx = false;
            uint32_t cur_pb = c->val_def_blk[inst->results[0]];
            if (rv64_match_vec_wmacc(c, cur_pb, NULL, inst, true,
                                     &acc_op, &a_op, &b_op, &is_signed, &is_vx,
                                     NULL, NULL, NULL)) {
                MVecArr darr = pir_isel_vec_to_arr(inst->ty.u.vec);
                uint8_t vb   = pir_isel_vec_arr_mem_bytes(darr);
                MVReg va   = mat_op(c, &a_op, loc);
                MVReg vb_r = mat_op(c, &b_op, loc);
                if (rv64_is_vec_zero_splat(c, NULL, &acc_op)) {
                    MInst wm = minst_make_3(MI_VEC_WMACC, vb, loc,
                        mop_vreg_def(dst0), mop_vreg_use(va), mop_vreg_use(vb_r));
                    wm.arr       = darr;
                    wm.is_signed = is_signed;
                    wm.aux_id    = is_vx ? 5u : 1u; /* vwmul.vx / vwmul.vv */
                    emit(c, wm);
                } else {
                    MVReg vacc = mat_op(c, &acc_op, loc);
                    emit_copy(c, dst0, vacc, vb, loc);
                    MInst wm = minst_make_3(MI_VEC_WMACC, vb, loc,
                        mop_vreg_defuse(dst0), mop_vreg_use(va), mop_vreg_use(vb_r));
                    wm.arr       = darr;
                    wm.is_signed = is_signed;
                    wm.aux_id    = is_vx ? 4u : 0u; /* vwmacc.vx / vwmacc.vv */
                    emit(c, wm);
                }
                return;
            }
        }

        if (inst->op == PIR_OP_BITCAST && inst->ty.kind == PIR_TYPE_VECTOR &&
            c->is_fusion_root && c->is_fusion_root[iid] == 13u &&
            inst->results[0] != PIR_INVALID_ID) {
            PirOperand lo_op, hi_op;
            if (rv64_match_vec_half_concat(c, NULL, inst, &lo_op, &hi_op)) {
                MVReg vlo = mat_op(c, &lo_op, loc);
                MVReg vhi = mat_op(c, &hi_op, loc);
                emit_copy(c, dst0, vlo, 16u, loc);
                MInst sh = minst_make_3(MI_VEC_SHUFFLE, 16u, loc,
                    mop_vreg_defuse(dst0), mop_vreg_use(vhi), mop_vreg_use(vhi));
                sh.arr       = (inst->ty.u.vec == PIR_VEC_V8I16) ? MARR_8H : MARR_2D;
                sh.aux_id    = 1u; /* vslideup.vi */
                sh.aux_width = (inst->ty.u.vec == PIR_VEC_V8I16) ? 4u : 1u;
                emit(c, sh);
                return;
            }
        }

        if (inst->op == PIR_OP_BITCAST && inst->ty.kind == PIR_TYPE_VECTOR &&
            c->is_fusion_root && c->is_fusion_root[iid] == 6u &&
            inst->results[0] != PIR_INVALID_ID) {
            PirOperand src_op;
            uint32_t lane = 0u;
            if (rv64_match_vec_half_extract(c, NULL, inst, &src_op, &lane)) {
                MVReg vsrc = mat_op(c, &src_op, loc);
                if (lane == 0u) {
                    emit_copy(c, dst0, vsrc, 16u, loc);
                } else {
                    MVecArr sh_arr = MARR_2D;
                    uint8_t sh_k   = (uint8_t)lane;
                    if (src_op.type.kind == PIR_TYPE_VECTOR &&
                        src_op.type.u.vec == PIR_VEC_V8I16) {
                        /* Slide 4 x e16 instead of 1 x e64 to reuse active (vl=8, e16, m1) vtype! */
                        sh_arr = MARR_8H;
                        sh_k   = (uint8_t)(lane * 4u);
                    }
                    MInst sh = minst_make_3(MI_VEC_SHUFFLE, 16u, loc,
                        mop_vreg_def(dst0), mop_vreg_use(vsrc), mop_vreg_use(vsrc));
                    sh.arr       = sh_arr;
                    sh.aux_width = sh_k; /* pure vslidedown.vi by sh_k */
                    emit(c, sh);
                }
                return;
            }
        }

        if (inst->op == PIR_OP_MUL && inst->ty.kind == PIR_TYPE_VECTOR &&
            c->is_fusion_root && c->is_fusion_root[iid] == 7u &&
            inst->results[0] != PIR_INVALID_ID) {
            PirOperand a_op, b_op;
            bool is_signed = false, is_vx = false;
            if (rv64_match_vec_wmul(c, NULL, inst, &a_op, &b_op, &is_signed, &is_vx, NULL, NULL)) {
                MVecArr darr = pir_isel_vec_to_arr(inst->ty.u.vec);
                uint8_t vb   = pir_isel_vec_arr_mem_bytes(darr);
                MVReg va   = mat_op(c, &a_op, loc);
                MVReg vb_r = mat_op(c, &b_op, loc);
                MInst wm = minst_make_3(MI_VEC_WMACC, vb, loc,
                    mop_vreg_def(dst0), mop_vreg_use(va), mop_vreg_use(vb_r));
                wm.arr       = darr;
                wm.is_signed = is_signed;
                wm.aux_id    = is_vx ? 5u : 1u; /* vwmul.vx / vwmul.vv */
                emit(c, wm);
                return;
            }
        }

        if (inst->op == PIR_OP_ADD && inst->ty.kind == PIR_TYPE_VECTOR &&
            c->is_fusion_root && c->is_fusion_root[iid] == 8u &&
            inst->results[0] != PIR_INVALID_ID) {
            uint32_t wkind = 0u;
            PirOperand op0, op1;
            bool is_signed = false;
            if (rv64_match_vec_wadd(c, NULL, inst, &wkind, &op0, &op1, &is_signed)) {
                MVecArr darr = pir_isel_vec_to_arr(inst->ty.u.vec);
                uint8_t vb   = pir_isel_vec_arr_mem_bytes(darr);
                MVReg v0 = mat_op(c, &op0, loc);
                MVReg v1 = mat_op(c, &op1, loc);
                /* For aux_id=2 (vwadd.vv): ops[1]=vs1, ops[2]=vs2.
                 * For aux_id=3 (vwadd.wv): ops[1]=vs1(narrow), ops[2]=vs2(wide). */
                MVReg vs1_r = (wkind == 3u) ? v1 : v0;
                MVReg vs2_r = (wkind == 3u) ? v0 : v1;
                MInst wa = minst_make_3(MI_VEC_WMACC, vb, loc,
                    mop_vreg_def(dst0), mop_vreg_use(vs1_r), mop_vreg_use(vs2_r));
                wa.arr       = darr;
                wa.is_signed = is_signed;
                wa.aux_id    = wkind;
                emit(c, wa);
                return;
            }
        }

        if (inst->op == PIR_OP_INSERT && inst->ty.kind == PIR_TYPE_VECTOR &&
            c->is_fusion_root && c->is_fusion_root[iid] == 9u &&
            inst->results[0] != PIR_INVALID_ID) {
            PirOperand sl_base;
            int64_t sl_disp0 = 0, sl_stride = 0;
            uint32_t cur_pb = c->val_def_blk[inst->results[0]];
            if (rv64_match_vec_strided_load(c, cur_pb, NULL, iid, true,
                                            &sl_base, &sl_disp0, &sl_stride,
                                            NULL, NULL, NULL, NULL)) {
                c->mf->has_vec = true;
                MVecArr arr = pir_isel_vec_to_arr(inst->ty.u.vec);
                uint8_t vb  = pir_isel_vec_arr_mem_bytes(arr);
                MVReg ptr   = mat_op(c, &sl_base, loc);
                MInst ld = minst_make_4(MI_VEC_LD, vb, loc,
                    mop_vreg_def(dst0), mop_vreg_use(ptr),
                    mop_imm(sl_disp0), mop_imm(sl_stride));
                ld.arr = arr;
                emit(c, ld);
                return;
            }
        }

        if (inst->op == PIR_OP_SELECT && inst->ty.kind == PIR_TYPE_VECTOR &&
            c->is_fusion_root &&
            (c->is_fusion_root[iid] == 10u || c->is_fusion_root[iid] == 11u ||
             c->is_fusion_root[iid] == 19u) &&
            inst->results[0] != PIR_INVALID_ID) {
            PirOperand ca, cb;
            MCond cc = MCOND_EQ;
            uint32_t cur_pb = c->val_def_blk[inst->results[0]];
            uint32_t skind = rv64_match_vec_select_cmp(c, cur_pb, NULL, inst, true,
                                                       NULL, &ca, &cb, &cc);
            if (skind >= 1u && skind <= 5u) {
                c->mf->has_vec = true;
                MVecArr arr = pir_isel_vec_to_arr(inst->ty.u.vec);
                uint8_t vb  = pir_isel_vec_arr_mem_bytes(arr);
                uint8_t vw  = (vb <= 16u) ? 16u : vb;
                if (skind <= 4u && c->is_fusion_root[iid] == 19u) {
                    uint8_t eb = pir_isel_vec_arr_elem_bytes(arr);
                    Rv64VecScalarMatch sm;
                    PirOperand vop = ca;
                    bool matched = false;
                    if (rv64_match_vec_scalar_operand(c, cur_pb, NULL, cb, eb,
                                                      false, false, false, true, &sm)) {
                        vop = ca; matched = true;
                    } else if (rv64_match_vec_scalar_operand(c, cur_pb, NULL, ca, eb,
                                                             false, false, false, true, &sm)) {
                        vop = cb; matched = true;
                    }
                    if (matched) {
                        MVReg va = mat_op(c, &vop, loc);
                        MOperand sop = sm.is_zero ? mop_preg_use(RV32_ZERO)
                                                  : mop_vreg_use(mat_op(c, &sm.scalar_op, loc));
                        MInst mm = minst_make_3(MI_VEC_SELECT, vw, loc,
                            mop_vreg_def(dst0), mop_vreg_use(va), sop);
                        mm.arr    = arr;
                        mm.aux_id = skind;
                        emit(c, mm);
                        return;
                    }
                }
                MVReg va    = mat_op(c, &ca, loc);
                MVReg vb_r  = mat_op(c, &cb, loc);
                if (skind <= 4u) {
                    MInst mm = minst_make_3(MI_VEC_SELECT, vw, loc,
                        mop_vreg_def(dst0), mop_vreg_use(va), mop_vreg_use(vb_r));
                    mm.arr    = arr;
                    mm.aux_id = skind;
                    emit(c, mm);
                } else {
                    MVReg vtv = mat_op(c, &inst->operands[1], loc);
                    MVReg vfv = mat_op(c, &inst->operands[2], loc);
                    MInst ms = minst_make(MI_VEC_SELECT, vw, loc);
                    ms.arr      = arr;
                    ms.aux_id   = 5u;
                    ms.op_count = 6u;
                    ms.ops[0]   = mop_vreg_def(dst0);
                    ms.ops[1]   = mop_vreg_use(va);
                    ms.ops[2]   = mop_vreg_use(vb_r);
                    ms.ops[3]   = mop_cond(cc);
                    ms.ops[4]   = mop_vreg_use(vtv);
                    ms.ops[5]   = mop_vreg_use(vfv);
                    emit(c, ms);
                }
                return;
            }
        }

        if (inst->op == PIR_OP_ADD && inst->ty.kind == PIR_TYPE_VECTOR &&
            c->is_fusion_root && c->is_fusion_root[iid] == 16u &&
            inst->results[0] != PIR_INVALID_ID) {
            PirOperand acc_op, vec_op, other_op;
            bool is_vx = false;
            Rv64VecScalarMatch sm;
            uint32_t cur_pb = c->val_def_blk[inst->results[0]];
            if (rv64_match_vec_imacc(c, cur_pb, NULL, inst, true,
                                     &acc_op, &vec_op, &other_op, &is_vx, &sm, NULL)) {
                c->mf->has_vec = true;
                MVecArr arr = pir_isel_vec_to_arr(inst->ty.u.vec);
                uint8_t vb  = pir_isel_vec_arr_mem_bytes(arr);
                uint8_t vw  = (vb <= 16u) ? 16u : vb;
                MVReg vacc  = mat_op(c, &acc_op, loc);
                MVReg v2    = mat_op(c, &vec_op, loc);
                MOperand op1;
                if (is_vx) {
                    op1 = sm.is_zero ? mop_preg_use(RV32_ZERO)
                                     : mop_vreg_use(mat_op(c, &sm.scalar_op, loc));
                } else {
                    op1 = mop_vreg_use(mat_op(c, &other_op, loc));
                }
                emit_copy(c, dst0, vacc, vw, loc);
                MInst fm = minst_make_3(MI_VEC_FMA, vw, loc,
                    mop_vreg_defuse(dst0), op1, mop_vreg_use(v2));
                fm.arr    = arr;
                fm.aux_id = is_vx ? 2u : 1u; /* vmacc.vx / vmacc.vv */
                emit(c, fm);
                return;
            }
        }

        if (c->is_fusion_root && c->is_fusion_root[iid] == 17u &&
            inst->ty.kind == PIR_TYPE_VECTOR && inst->results[0] != PIR_INVALID_ID) {
            MOpcode mop = MI_NOP;
            uint32_t aux = 0u;
            PirOperand vec_op;
            Rv64VecScalarMatch sm;
            uint32_t cur_pb = c->val_def_blk[inst->results[0]];
            if (rv64_match_vec_int_vx_vi(c, cur_pb, NULL, inst, true,
                                         &mop, &aux, &vec_op, &sm)) {
                c->mf->has_vec = true;
                MVecArr arr = pir_isel_vec_to_arr(inst->ty.u.vec);
                uint8_t vb  = pir_isel_vec_arr_mem_bytes(arr);
                uint8_t vw  = (vb <= 16u) ? 16u : vb;
                MVReg v1    = mat_op(c, &vec_op, loc);
                MOperand op2 = sm.is_imm  ? mop_imm(sm.imm_val)
                             : sm.is_zero ? mop_preg_use(RV32_ZERO)
                             : mop_vreg_use(mat_op(c, &sm.scalar_op, loc));
                MInst mi = minst_make_3(mop, vw, loc,
                    mop_vreg_def(dst0), mop_vreg_use(v1), op2);
                mi.arr    = arr;
                mi.aux_id = aux;
                emit(c, mi);
                return;
            }
        }

        if ((inst->op == PIR_OP_SEXT || inst->op == PIR_OP_ZEXT) &&
            inst->ty.kind == PIR_TYPE_VECTOR &&
            c->is_fusion_root && c->is_fusion_root[iid] == 18u &&
            inst->results[0] != PIR_INVALID_ID) {
            PirOperand src_op;
            bool is_s = false;
            uint8_t factor = 0u;
            if (rv64_match_vec_ext_vf4(c, NULL, inst, &src_op, &is_s, &factor)) {
                c->mf->has_vec = true;
                MVecArr darr = pir_isel_vec_to_arr(inst->ty.u.vec);
                uint8_t vb   = pir_isel_vec_arr_mem_bytes(darr);
                uint8_t vw   = (vb <= 16u) ? 16u : vb;
                uint32_t db  = pir_scalar_bits(pir_vec_elem_scalar(inst->ty.u.vec), 8u);
                MVReg vsrc   = mat_op(c, &src_op, loc);
                MInst cv = minst_make_2(MI_VEC_CVT, vw, loc,
                    mop_vreg_def(dst0), mop_vreg_use(vsrc));
                cv.arr       = darr;
                cv.aux_id    = (uint32_t)((db == 32u) ? (is_s ? PIR_VCVT_SEXT_H2W : PIR_VCVT_ZEXT_H2W)
                                                      : (is_s ? PIR_VCVT_SEXT_W2D : PIR_VCVT_ZEXT_W2D));
                cv.aux_width = factor; /* 4 -> vf4, 8 -> vf8 */
                emit(c, cv);
                return;
            }
        }

        if (inst->op == PIR_OP_EXTRACT && inst->ty.kind == PIR_TYPE_VECTOR &&
            c->is_fusion_root && c->is_fusion_root[iid] == 20u &&
            inst->results[0] != PIR_INVALID_ID) {
            PirOperand hsrc;
            PirOpcode red_op = PIR_OP_ADD;
            uint32_t cur_pb = c->val_def_blk[inst->results[0]];
            if (rv64_match_vec_hreduce(c, cur_pb, NULL, inst, true, &hsrc, &red_op, NULL, NULL)) {
                c->mf->has_vec = true;
                PirVecType vt = inst->ty.u.vec;
                MVecArr arr = pir_isel_vec_to_arr(vt);
                uint8_t vb  = pir_isel_vec_arr_mem_bytes(arr);
                uint8_t vw  = (vb <= 16u) ? 16u : vb;
                MVReg vs    = mat_op(c, &hsrc, loc);
                if (red_op == PIR_OP_FADD) {
                    uint32_t lanes = pir_vec_lanes(vt);
                    MVReg cur_r = vs;
                    for (uint32_t step = lanes >> 1u; step >= 1u; step >>= 1u) {
                        MVReg sl = new_fp(c, vw);
                        MInst sh = minst_make_3(MI_VEC_SHUFFLE, vw, loc,
                            mop_vreg_def(sl), mop_vreg_use(cur_r), mop_vreg_use(cur_r));
                        sh.arr       = arr;
                        sh.aux_width = (uint8_t)step; /* pure vslidedown.vi (no dead vslideup!) */
                        emit(c, sh);
                        MVReg nr = new_fp(c, vw);
                        MInst fa = minst_make_3(MI_VEC_FADD, vw, loc,
                            mop_vreg_def(nr), mop_vreg_use(cur_r), mop_vreg_use(sl));
                        fa.arr = arr;
                        emit(c, fa);
                        cur_r = nr;
                    }
                    MInst ex = minst_make_3(MI_VEC_EXTRACT, vw, loc,
                        mop_vreg_def(dst0), mop_vreg_use(cur_r), mop_imm(0));
                    ex.arr    = arr;
                    ex.aux_id = 1u; /* vfmv.f.s */
                    emit(c, ex);
                    return;
                }
                MInst ex = minst_make_3(MI_VEC_EXTRACT, vw, loc,
                    mop_vreg_def(dst0), mop_vreg_use(vs), mop_imm(0));
                ex.arr       = arr;
                ex.is_signed = true; /* vmv.x.s natively sign-extends SEW -> 64b */
                ex.aux_id    = (red_op == PIR_OP_ADD) ? 2u
                             : (red_op == PIR_OP_AND) ? 3u
                             : (red_op == PIR_OP_OR)  ? 4u : 5u;
                emit(c, ex);
                return;
            }
        }

        if (inst->op == PIR_OP_EXTRACT && inst->ty.kind == PIR_TYPE_VECTOR &&
            c->target && c->target->arch == PIR_ARCH_RV64 &&
            !pir_scalar_is_float(pir_vec_elem_scalar(inst->ty.u.vec)) &&
            inst->results[0] != PIR_INVALID_ID) {
            c->mf->has_vec = true;
            MVecArr arr = pir_isel_vec_to_arr(inst->ty.u.vec);
            uint8_t vb  = pir_isel_vec_arr_mem_bytes(arr);
            uint8_t vw  = (vb <= 16u) ? 16u : vb;
            MVReg v     = mat_op(c, &inst->operands[0], loc);
            MInst ex = minst_make_3(MI_VEC_EXTRACT, vw, loc,
                mop_vreg_def(dst0), mop_vreg_use(v), mop_imm((int64_t)inst->imm_u64));
            ex.arr       = arr;
            ex.aux_id    = 0u;
            ex.is_signed = true; /* vmv.x.s natively sign-extends i8/i16/i32 -> 64b */
            emit(c, ex);
            return;
        }

        PirVecIselHooks vh;
        vh.mf                  = c->mf;
        vh.fn                  = c->fn;
        vh.cur_mblk            = &c->cur_mblk;
        vh.ctx                 = c;
        vh.mat_op              = mat_op_cb;
        vh.emit_scalar_div_rem = rv64_vec_scalar_div_rem_cb;
        vh.emit_scalar_fptoi   = rv64_vec_scalar_fptoi_cb;
        vh.emit_scalar_itofp   = rv64_vec_scalar_itofp_cb;
        if (pir_isel_emit_vec_inst(&vh, inst, dst0, loc)) {
            return;
        }
    }

    switch (inst->op) {
        case PIR_OP_CONST: {
            MVReg dst = c->val_vreg[inst->results[0]];
            if (inst->operands[0].kind == PIR_OPER_SYM) {
                emit_sym_addr(c, dst, inst->operands[0].u.sym.name,
                              inst->operands[0].u.sym.offset, loc);
            } else if (pir_isel_is_fp_type(inst->ty)) {
                emit_load_imm_fp(c, dst, inst->operands[0].u.imm_float.bits,
                                 rv64_val_width(inst->ty), loc);
            } else {
                uint64_t v = pir_isel_eval_imm_u64(&inst->operands[0]);
                if (rv64_val_width(inst->ty) == 4u) v = (uint64_t)(int64_t)(int32_t)(uint32_t)v;
                emit_li(c, dst, v, loc);
            }
            return;
        }

        case PIR_OP_COPY: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg src = mat_op(c, &inst->operands[0], loc);
            uint8_t cw = pir_isel_is_fp_type(inst->ty) ? rv64_val_width(inst->ty) : 8u;
            emit_copy(c, dst, src, cw, loc);
            return;
        }

        case PIR_OP_ADDR: {
            MVReg dst = c->val_vreg[inst->results[0]];
            emit_sym_addr(c, dst, inst->operands[0].u.sym.name, inst->operands[0].u.sym.offset, loc);
            return;
        }

        case PIR_OP_ALLOCA_PTR: {
            MVReg dst = c->val_vreg[inst->results[0]];
            emit(c, minst_make_3(MI_FRAME_ADDR, 8u, loc,
                mop_vreg_def(dst), mop_slot(c->alloca_slot[iid]), mop_imm(0)));
            return;
        }

        case PIR_OP_ALLOCA_DYN: {
            c->mf->has_alloca_dyn = true;
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t szw = rv64_val_width(inst->operands[0].type);
            MVReg sz  = (szw < 8u) ? mat_ext(c, &inst->operands[0], szw, false, loc)
                                   : mat_op(c, &inst->operands[0], loc);
            uint32_t al = (inst->align > 16u) ? inst->align : 16u;
            if ((al & (al - 1u)) != 0u) al = 16u;

            MVReg t1 = new_gp(c);
            if (al - 1u <= 2047u) {
                MInst a1 = minst_make_3(MI_RV32_ADDI, 8u, loc,
                    mop_vreg_def(t1), mop_vreg_use(sz), mop_imm((int64_t)(al - 1u)));
                emit(c, a1);
            } else {
                MVReg al_m1 = new_gp(c);
                emit_li(c, al_m1, (uint64_t)(al - 1u), loc);
                emit(c, minst_make_3(MI_RV32_ADD, 8u, loc,
                    mop_vreg_def(t1), mop_vreg_use(sz), mop_vreg_use(al_m1)));
            }

            MVReg mask_r = new_gp(c); emit_li(c, mask_r, UINT64_C(0) - (uint64_t)al, loc);
            MVReg asz = new_gp(c);
            emit(c, minst_make_3(MI_RV32_AND, 8u, loc,
                mop_vreg_def(asz), mop_vreg_use(t1), mop_vreg_use(mask_r)));

            MVReg sp0 = new_gp(c);
            emit(c, minst_make_2(MI_RV32_MOV_SP, 8u, loc, mop_vreg_def(sp0), mop_preg_use(RV32_SP)));

            MVReg sp1 = new_gp(c);
            emit(c, minst_make_3(MI_RV32_SUB, 8u, loc,
                mop_vreg_def(sp1), mop_vreg_use(sp0), mop_vreg_use(asz)));

            if (al > 16u) {
                MVReg sp2 = new_gp(c);
                emit(c, minst_make_3(MI_RV32_AND, 8u, loc,
                    mop_vreg_def(sp2), mop_vreg_use(sp1), mop_vreg_use(mask_r)));
                sp1 = sp2;
            }

            emit(c, minst_make_2(MI_RV32_MOV_SP, 8u, loc, mop_preg_def(RV32_SP), mop_vreg_use(sp1)));
            emit_copy(c, dst, sp1, 8u, loc);
            return;
        }

        case PIR_OP_STACKSAVE: {
            MVReg dst = c->val_vreg[inst->results[0]];
            emit(c, minst_make_2(MI_RV32_MOV_SP, 8u, loc, mop_vreg_def(dst), mop_preg_use(RV32_SP)));
            return;
        }

        case PIR_OP_STACKRESTORE: {
            MVReg s = mat_op(c, &inst->operands[0], loc);
            emit(c, minst_make_2(MI_RV32_MOV_SP, 8u, loc, mop_preg_def(RV32_SP), mop_vreg_use(s)));
            return;
        }

        case PIR_OP_VA_START: {
            MVReg ap = mat_op(c, &inst->operands[0], loc);
            emit(c, minst_make_1(MI_VA_START, 8u, loc, mop_vreg_use(ap)));
            return;
        }

        case PIR_OP_VA_END:
            return;

        case PIR_OP_PTR_ADD: {
            MVReg dst  = c->val_vreg[inst->results[0]];
            MVReg base = mat_op(c, &inst->operands[0], loc);
            uint8_t idx_w = rv64_val_width(inst->ty);
            if (c->la_alsl_sh && c->la_alsl_sh[iid] >= 1u && c->la_alsl_sh[iid] <= 4u &&
                inst->operands[1].kind == PIR_OPER_VAL) {
                PirInstId siid = c->val_def_inst[inst->operands[1].u.val];
                MVReg rj = mat_op(c, &c->fn->insts.data[siid].operands[0], loc);
                MInst m = minst_make_3(MI_RV32_ADD, 8u, loc,
                    mop_vreg_def(dst), mop_vreg_use(rj), mop_vreg_use(base));
                m.aux_id    = 1u;
                m.aux_width = c->la_alsl_sh[iid];
                emit(c, m);
                return;
            }
            uint64_t raw = 0u;
            if (rv64_eval_const_u64(c, &inst->operands[1], &raw)) {
                int64_t imm = (idx_w == 4u) ? (int64_t)(int32_t)(uint32_t)raw : (int64_t)raw;
                if (imm == 0) { emit_copy(c, dst, base, 8u, loc); return; }
                if (imm >= -2048 && imm <= 2047) {
                    MInst ad = minst_make_3(MI_RV32_ADDI, 8u, loc,
                        mop_vreg_def(dst), mop_vreg_use(base), mop_imm(imm));
                    emit(c, ad);
                    return;
                }
            }
            MVReg off = (idx_w < 8u) ? mat_ext(c, &inst->operands[1], idx_w, true, loc)
                                     : mat_op(c, &inst->operands[1], loc);
            emit(c, minst_make_3(MI_RV32_ADD, 8u, loc,
                mop_vreg_def(dst), mop_vreg_use(base), mop_vreg_use(off)));
            return;
        }

        case PIR_OP_LOAD: {
            MVReg dst = c->val_vreg[inst->results[0]];
            if (inst->ty.kind == PIR_TYPE_VECTOR) {
                c->mf->has_vec = true;
                MVecArr arr = pir_isel_vec_to_arr(inst->ty.u.vec);
                uint8_t vb = pir_isel_vec_arr_mem_bytes(arr);
                uint32_t slot = UINT32_MAX;
                const PirOperand *base_op = &inst->operands[0];
                PirValueId base_val = PIR_INVALID_ID;
                int64_t disp = 0;
                rv64_resolve_mem_addr(c, &inst->operands[0], &slot, &base_op, &base_val, &disp);
                uint8_t eb = pir_isel_vec_arr_elem_bytes(arr);
                uint8_t ld_aw = rv64_load_feeds_vf2_ext(c, inst) ? 0xFEu
                              : (eb >= 2u && inst->align >= eb)  ? eb : 0u;
                if (slot != UINT32_MAX) {
                    MInst ld = minst_make_3(MI_LOAD_SLOT, vb, loc,
                        mop_vreg_def(dst), mop_slot(slot), mop_imm(disp));
                    ld.arr       = arr;
                    ld.aux_width = ld_aw;
                    emit(c, ld);
                    return;
                }
                MVReg ptr = (base_val != PIR_INVALID_ID) ? c->val_vreg[base_val] : mat_op(c, base_op, loc);
                MInst ld = minst_make_3(MI_VEC_LD, vb, loc,
                    mop_vreg_def(dst), mop_vreg_use(ptr), mop_imm(disp));
                ld.arr       = arr;
                ld.aux_width = ld_aw;
                emit(c, ld);
                return;
            }
            uint8_t w = rv64_val_width(inst->ty);
            bool is_fp = pir_isel_is_fp_type(inst->ty);
            bool is_s  = (!is_fp) &&
                         ((w == 4u && !(c->load_zext32 && c->load_zext32[iid])) ||
                          (w < 4u  &&  (c->load_signed_ext && c->load_signed_ext[iid])));
            uint32_t slot = UINT32_MAX;
            const PirOperand *base_op = &inst->operands[0];
            PirValueId base_val = PIR_INVALID_ID;
            int64_t disp = 0;
            rv64_resolve_mem_addr(c, &inst->operands[0], &slot, &base_op, &base_val, &disp);
            if (slot != UINT32_MAX) {
                MInst ld = minst_make_3(MI_LOAD_SLOT, w, loc,
                    mop_vreg_def(dst), mop_slot(slot), mop_imm(disp));
                ld.is_signed = is_s;
                emit(c, ld);
                return;
            }
            MVReg ptr = (base_val != PIR_INVALID_ID) ? c->val_vreg[base_val] : mat_op(c, base_op, loc);
            if (is_fp) {
                emit(c, minst_make_3(MI_RV32_FLD, w, loc, mop_vreg_def(dst), mop_vreg_use(ptr), mop_imm(disp)));
            } else {
                MInst ld = minst_make_3(MI_RV32_LD, w, loc,
                    mop_vreg_def(dst), mop_vreg_use(ptr), mop_imm(disp));
                ld.is_signed = is_s;
                emit(c, ld);
            }
            return;
        }

        case PIR_OP_STORE: {
            if (inst->ty.kind == PIR_TYPE_SCALAR &&
                c->is_fusion_root && c->is_fusion_root[iid] == 12u) {
                PirOperand ss_vec, ss_base;
                int64_t ss_disp0 = 0, ss_stride = 0;
                if (rv64_match_vec_strided_store(c, c->cur_pblk, NULL, iid, true,
                                                 &ss_vec, &ss_base, &ss_disp0, &ss_stride,
                                                 NULL, NULL, NULL, NULL)) {
                    c->mf->has_vec = true;
                    MVecArr arr = pir_isel_vec_to_arr(ss_vec.type.u.vec);
                    uint8_t vb  = pir_isel_vec_arr_mem_bytes(arr);
                    MVReg vv    = mat_op(c, &ss_vec, loc);
                    MVReg ptr   = mat_op(c, &ss_base, loc);
                    MInst st = minst_make_4(MI_VEC_ST, vb, loc,
                        mop_vreg_use(vv), mop_vreg_use(ptr),
                        mop_imm(ss_disp0), mop_imm(ss_stride));
                    st.arr = arr;
                    emit(c, st);
                    return;
                }
            }
            if (inst->ty.kind == PIR_TYPE_VECTOR) {
                c->mf->has_vec = true;
                MVecArr arr = pir_isel_vec_to_arr(inst->ty.u.vec);
                uint8_t vb = pir_isel_vec_arr_mem_bytes(arr);
                MVReg vv = mat_op(c, &inst->operands[0], loc);
                uint32_t slot = UINT32_MAX;
                const PirOperand *base_op = &inst->operands[1];
                PirValueId base_val = PIR_INVALID_ID;
                int64_t disp = 0;
                rv64_resolve_mem_addr(c, &inst->operands[1], &slot, &base_op, &base_val, &disp);
                if (slot != UINT32_MAX) {
                    MInst st = minst_make_3(MI_STORE_SLOT, vb, loc,
                        mop_vreg_use(vv), mop_slot(slot), mop_imm(disp));
                    st.arr = arr;
                    uint8_t eb = pir_isel_vec_arr_elem_bytes(arr);
                    if (eb >= 2u && inst->align >= eb) st.aux_width = eb;
                    emit(c, st);
                    return;
                }
                MVReg ptr = (base_val != PIR_INVALID_ID) ? c->val_vreg[base_val] : mat_op(c, base_op, loc);
                MInst st = minst_make_3(MI_VEC_ST, vb, loc,
                    mop_vreg_use(vv), mop_vreg_use(ptr), mop_imm(disp));
                st.arr = arr;
                uint8_t eb = pir_isel_vec_arr_elem_bytes(arr);
                if (eb >= 2u && inst->align >= eb) st.aux_width = eb;
                emit(c, st);
                return;
            }
            uint8_t w = rv64_val_width(inst->ty);
            bool is_fp = pir_isel_is_fp_type(inst->ty);
            bool store_zero = (!is_fp && rv64_op_is_zero_int(&inst->operands[0]));
            MOperand val_op = store_zero ? mop_preg_use(RV32_ZERO)
                                         : mop_vreg_use(mat_op(c, &inst->operands[0], loc));
            uint32_t slot = UINT32_MAX;
            const PirOperand *base_op = &inst->operands[1];
            PirValueId base_val = PIR_INVALID_ID;
            int64_t disp = 0;
            rv64_resolve_mem_addr(c, &inst->operands[1], &slot, &base_op, &base_val, &disp);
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

        case PIR_OP_ADD:
        case PIR_OP_SUB: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t w = rv64_val_width(inst->ty);
            uint8_t opw = (w == 4u) ? 4u : 8u;
            bool trap_s = (inst->flags & PIR_FLAG_TRAP_S) != 0u;
            bool trap_u = (inst->flags & PIR_FLAG_TRAP_U) != 0u;
            bool is_add = (inst->op == PIR_OP_ADD);

            if (!trap_s && !trap_u) {
                if (is_add && c->la_alsl_sh && c->la_alsl_sh[iid] >= 1u && c->la_alsl_sh[iid] <= 4u) {
                    uint32_t side = (uint32_t)c->la_alsl_side[iid];
                    PirInstId siid = c->val_def_inst[inst->operands[side].u.val];
                    MVReg rj = mat_op(c, &c->fn->insts.data[siid].operands[0], loc);
                    MVReg rk = mat_op(c, &inst->operands[1u - side], loc);
                    MInst m = minst_make_3(MI_RV32_ADD, opw, loc,
                        mop_vreg_def(dst), mop_vreg_use(rj), mop_vreg_use(rk));
                    m.aux_id    = 1u;
                    m.aux_width = c->la_alsl_sh[iid];
                    emit(c, m);
                    return;
                }
                if (!is_add && rv64_op_is_zero_int(&inst->operands[0])) {
                    MVReg rhs = mat_op(c, &inst->operands[1], loc);
                    emit(c, minst_make_3(MI_RV32_SUB, opw, loc,
                        mop_vreg_def(dst), mop_preg_use(RV32_ZERO), mop_vreg_use(rhs)));
                    return;
                }
                MVReg lhs = mat_op(c, &inst->operands[0], loc);
                if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                    int64_t imm = (int64_t)pir_isel_eval_imm_u64(&inst->operands[1]);
                    if (w == 4u) imm = (int64_t)(int32_t)imm;
                    if (is_add) {
                        if (imm >= -2048 && imm <= 2047) {
                            emit(c, minst_make_3(MI_RV32_ADDI, opw, loc,
                                mop_vreg_def(dst), mop_vreg_use(lhs), mop_imm(imm)));
                            return;
                        }
                    } else if (imm >= -2047 && imm <= 2048) {
                        emit(c, minst_make_3(MI_RV32_ADDI, opw, loc,
                            mop_vreg_def(dst), mop_vreg_use(lhs), mop_imm(-imm)));
                        return;
                    }
                }
                MVReg rhs = mat_op(c, &inst->operands[1], loc);
                MInst m = minst_make_3(is_add ? MI_RV32_ADD : MI_RV32_SUB, opw, loc,
                    mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(rhs));
                emit(c, m);
                return;
            }

            MVReg lhs = mat_ext(c, &inst->operands[0], w, trap_s, loc);
            MVReg rhs = mat_ext(c, &inst->operands[1], w, trap_s, loc);
            MVReg raw = new_gp(c);
            emit(c, minst_make_3(is_add ? MI_RV32_ADD : MI_RV32_SUB, 8u, loc,
                mop_vreg_def(raw), mop_vreg_use(lhs), mop_vreg_use(rhs)));

            if (w < 8u) {
                MVReg ext_r = new_gp(c);
                emit_ext(c, ext_r, raw, w, trap_s, loc);
                emit_trap_if_cmp(c, MCOND_NE, raw, ext_r, loc);
            } else if (trap_u) {
                emit_trap_if_cmp(c, MCOND_CC, is_add ? raw : lhs, is_add ? lhs : rhs, loc);
            } else {
                MVReg x1 = new_gp(c), x2 = new_gp(c), ov = new_gp(c);
                emit(c, minst_make_3(MI_RV32_XOR, 8u, loc,
                    mop_vreg_def(x1), mop_vreg_use(is_add ? raw : lhs), mop_vreg_use(is_add ? lhs : rhs)));
                emit(c, minst_make_3(MI_RV32_XOR, 8u, loc,
                    mop_vreg_def(x2), mop_vreg_use(raw), mop_vreg_use(is_add ? rhs : lhs)));
                emit(c, minst_make_3(MI_RV32_AND, 8u, loc,
                    mop_vreg_def(ov), mop_vreg_use(x1), mop_vreg_use(x2)));
                emit_trap_if_cmp_op(c, MCOND_LT, mop_vreg_use(ov), mop_preg_use(RV32_ZERO), loc);
            }
            if (w == 4u) emit_ext(c, dst, raw, 4u, true, loc);
            else         emit_copy(c, dst, raw, 8u, loc);
            return;
        }

        case PIR_OP_MUL: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t w = rv64_val_width(inst->ty);
            bool trap_s = (inst->flags & PIR_FLAG_TRAP_S) != 0u;
            bool trap_u = (inst->flags & PIR_FLAG_TRAP_U) != 0u;

            if (!trap_s && !trap_u) {
                uint8_t opw = (w == 4u) ? 4u : 8u;
                /* Check for 0/1 boolean operand multiplied by constant or value: (-b) & other (2c ALU vs 3c MUL). */
                uint64_t kv = 0u;
                for (uint32_t side = 0u; side < 2u; ++side) {
                    const PirOperand *xop = &inst->operands[side];
                    const PirOperand *kop = &inst->operands[1u - side];
                    if ((rv64_op_ext_mask(c, xop) & RV64_EXT_BOOL) != 0u &&
                        rv64_eval_const_u64(c, kop, &kv)) {
                        int64_t sk = (w == 4u) ? (int64_t)(int32_t)(uint32_t)kv : (int64_t)kv;
                        bool fits_andi = (c->target && c->target->arch == PIR_ARCH_LOONGARCH64)
                                         ? (kv <= 4095u)
                                         : (sk >= -2048 && sk <= 2047);
                        if (fits_andi) {
                            MVReg xv = mat_op(c, xop, loc);
                            MVReg msk = new_gp(c);
                            emit(c, minst_make_3(MI_RV32_SUB, 8u, loc,
                                mop_vreg_def(msk), mop_preg_use(RV32_ZERO), mop_vreg_use(xv)));
                            int64_t enc = (c->target && c->target->arch == PIR_ARCH_LOONGARCH64)
                                          ? (int64_t)kv : sk;
                            emit(c, minst_make_3(MI_RV32_ANDI, 8u, loc,
                                mop_vreg_def(dst), mop_vreg_use(msk), mop_imm(enc)));
                            return;
                        }
                    }
                }
                /* Constant multiply strength reduction: 0, 1, -1, 2^p, 2^p+1, 2^p-1. */
                for (uint32_t side = 0u; side < 2u; ++side) {
                    const PirOperand *kop = &inst->operands[1u - side];
                    const PirOperand *xop = &inst->operands[side];
                    if (rv64_eval_const_u64(c, kop, &kv) && rv64_can_reduce_mul_const(kv, w)) {
                        uint64_t k = (w == 4u) ? (uint64_t)(uint32_t)kv : kv;
                        int64_t sk = (w == 4u) ? (int64_t)(int32_t)(uint32_t)k : (int64_t)k;
                        if (k == 0u) { emit_li(c, dst, 0u, loc); return; }
                        MVReg xv = mat_op(c, xop, loc);
                        if (k == 1u) {
                            if (w == 4u && !rv64_is_already_sext_i32(c, xop)) emit_ext(c, dst, xv, 4u, true, loc);
                            else emit_copy(c, dst, xv, 8u, loc);
                            return;
                        }
                        if (sk == -1) {
                            emit(c, minst_make_3(MI_RV32_SUB, opw, loc,
                                mop_vreg_def(dst), mop_preg_use(RV32_ZERO), mop_vreg_use(xv)));
                            return;
                        }
                        uint32_t sh = 0u;
                        if (rv64_is_pow2_u64(k, &sh)) {
                            emit(c, minst_make_3(MI_RV32_SLLI, opw, loc,
                                mop_vreg_def(dst), mop_vreg_use(xv), mop_imm((int64_t)sh)));
                            return;
                        }
                        if (k > 2u && rv64_is_pow2_u64(k - 1u, &sh)) {
                            MVReg t = new_gp(c);
                            emit(c, minst_make_3(MI_RV32_SLLI, opw, loc,
                                mop_vreg_def(t), mop_vreg_use(xv), mop_imm((int64_t)sh)));
                            emit(c, minst_make_3(MI_RV32_ADD, opw, loc,
                                mop_vreg_def(dst), mop_vreg_use(t), mop_vreg_use(xv)));
                            return;
                        }
                        if (k > 2u && rv64_is_pow2_u64(k + 1u, &sh)) {
                            MVReg t = new_gp(c);
                            emit(c, minst_make_3(MI_RV32_SLLI, opw, loc,
                                mop_vreg_def(t), mop_vreg_use(xv), mop_imm((int64_t)sh)));
                            emit(c, minst_make_3(MI_RV32_SUB, opw, loc,
                                mop_vreg_def(dst), mop_vreg_use(t), mop_vreg_use(xv)));
                            return;
                        }
                    }
                }
                MVReg lhs = mat_op(c, &inst->operands[0], loc);
                MVReg rhs = mat_op(c, &inst->operands[1], loc);
                MInst ml = minst_make_3(MI_RV32_MUL, opw, loc,
                    mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(rhs));
                emit(c, ml);
                return;
            }

            MVReg lhs = mat_ext(c, &inst->operands[0], w, trap_s, loc);
            MVReg rhs = mat_ext(c, &inst->operands[1], w, trap_s, loc);
            if (w < 8u) {
                MVReg raw = new_gp(c);
                emit(c, minst_make_3(MI_RV32_MUL, 8u, loc,
                    mop_vreg_def(raw), mop_vreg_use(lhs), mop_vreg_use(rhs)));
                MVReg ext_r = new_gp(c);
                emit_ext(c, ext_r, raw, w, trap_s, loc);
                emit_trap_if_cmp(c, MCOND_NE, raw, ext_r, loc);
                if (w == 4u) emit_ext(c, dst, raw, 4u, true, loc);
                else         emit_copy(c, dst, raw, 8u, loc);
            } else {
                MVReg lo = new_gp(c), hi = new_gp(c);
                emit(c, minst_make_3(MI_RV32_MUL, 8u, loc,
                    mop_vreg_def(lo), mop_vreg_use(lhs), mop_vreg_use(rhs)));
                emit(c, minst_make_3(trap_s ? MI_RV32_MULH : MI_RV32_MULHU, 8u, loc,
                    mop_vreg_def(hi), mop_vreg_use(lhs), mop_vreg_use(rhs)));
                if (trap_u) {
                    emit_trap_if_cmp_op(c, MCOND_NE, mop_vreg_use(hi), mop_preg_use(RV32_ZERO), loc);
                } else {
                    MVReg sgn = new_gp(c);
                    emit(c, minst_make_3(MI_RV32_SRAI, 8u, loc,
                        mop_vreg_def(sgn), mop_vreg_use(lo), mop_imm(63)));
                    emit_trap_if_cmp(c, MCOND_NE, hi, sgn, loc);
                }
                emit_copy(c, dst, lo, 8u, loc);
            }
            return;
        }

        case PIR_OP_MUL_WIDE_U:
        case PIR_OP_MUL_WIDE_S: {
            bool is_s = (inst->op == PIR_OP_MUL_WIDE_S);
            uint8_t w = rv64_val_width(inst->ty);
            MVReg dlo = c->val_vreg[inst->results[0]];
            MVReg dhi = c->val_vreg[inst->results[1]];
            MVReg lhs = mat_ext(c, &inst->operands[0], w, is_s, loc);
            MVReg rhs = mat_ext(c, &inst->operands[1], w, is_s, loc);
            if (w < 8u) {
                MVReg prod = new_gp(c);
                emit(c, minst_make_3(MI_RV32_MUL, 8u, loc,
                    mop_vreg_def(prod), mop_vreg_use(lhs), mop_vreg_use(rhs)));
                if (w == 4u) emit_ext(c, dlo, prod, 4u, true, loc);
                else         emit_copy(c, dlo, prod, 8u, loc);
                emit(c, minst_make_3(is_s ? MI_RV32_SRAI : MI_RV32_SRLI, 8u, loc,
                    mop_vreg_def(dhi), mop_vreg_use(prod), mop_imm((int64_t)(w * 8u))));
                if (w == 4u) {
                    MVReg t = new_gp(c);
                    emit_copy(c, t, dhi, 8u, loc);
                    emit_ext(c, dhi, t, 4u, true, loc);
                }
            } else {
                MVReg lo = new_gp(c), hi = new_gp(c);
                emit(c, minst_make_3(MI_RV32_MUL, 8u, loc,
                    mop_vreg_def(lo), mop_vreg_use(lhs), mop_vreg_use(rhs)));
                emit(c, minst_make_3(is_s ? MI_RV32_MULH : MI_RV32_MULHU, 8u, loc,
                    mop_vreg_def(hi), mop_vreg_use(lhs), mop_vreg_use(rhs)));
                emit_copy(c, dlo, lo, 8u, loc);
                emit_copy(c, dhi, hi, 8u, loc);
            }
            return;
        }

        case PIR_OP_DIV_S:
        case PIR_OP_DIV_U:
        case PIR_OP_REM_S:
        case PIR_OP_REM_U:
            isel_div_rem(c, iid, inst, loc);
            return;

        case PIR_OP_AND:
        case PIR_OP_OR:
        case PIR_OP_XOR: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t w = rv64_val_width(inst->ty);
            MVReg lhs = mat_op(c, &inst->operands[0], loc);
            bool lhs_sext = (w == 4u) && rv64_is_already_sext_i32(c, &inst->operands[0]);
            if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                uint64_t raw = pir_isel_eval_imm_u64(&inst->operands[1]);
                int64_t imm = (w == 4u) ? (int64_t)(int32_t)(uint32_t)raw : (int64_t)raw;
                bool fits_bit = (c->target && c->target->arch == PIR_ARCH_LOONGARCH64)
                                ? (raw <= 4095u)
                                : (imm >= -2048 && imm <= 2047);
                if (fits_bit) {
                    int64_t enc = (c->target && c->target->arch == PIR_ARCH_LOONGARCH64)
                                  ? (int64_t)raw : imm;
                    /* Non-negative ANDI mask clears upper bits, so result is already canonical sext32! */
                    bool andi_nonneg = (inst->op == PIR_OP_AND && enc >= 0);
                    bool need_sext = (w == 4u) && !lhs_sext && !andi_nonneg;
                    MVReg out_r = need_sext ? new_gp(c) : dst;
                    MOpcode mop = (inst->op == PIR_OP_AND) ? MI_RV32_ANDI
                                : (inst->op == PIR_OP_OR)  ? MI_RV32_ORI : MI_RV32_XORI;
                    emit(c, minst_make_3(mop, 8u, loc, mop_vreg_def(out_r), mop_vreg_use(lhs), mop_imm(enc)));
                    if (need_sext) emit_ext(c, dst, out_r, 4u, true, loc);
                    return;
                }
            }
            MVReg rhs = mat_op(c, &inst->operands[1], loc);
            bool need_sext = (w == 4u) && !(lhs_sext && rv64_is_already_sext_i32(c, &inst->operands[1]));
            MVReg out_r = need_sext ? new_gp(c) : dst;
            MOpcode mop = (inst->op == PIR_OP_AND) ? MI_RV32_AND
                        : (inst->op == PIR_OP_OR)  ? MI_RV32_OR : MI_RV32_XOR;
            emit(c, minst_make_3(mop, 8u, loc, mop_vreg_def(out_r), mop_vreg_use(lhs), mop_vreg_use(rhs)));
            if (need_sext) emit_ext(c, dst, out_r, 4u, true, loc);
            return;
        }

        case PIR_OP_SHL:
        case PIR_OP_SHR:
        case PIR_OP_SAR: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t w = rv64_val_width(inst->ty);
            uint32_t bits = (uint32_t)w * 8u;
            bool is_sar = (inst->op == PIR_OP_SAR);
            bool is_shr = (inst->op == PIR_OP_SHR || is_sar);
            uint8_t opw = (w == 4u) ? 4u : 8u;

            if (inst->op == PIR_OP_SHL && c->is_fusion_root && c->is_fusion_root[iid]) {
                const PirOperand *xop = NULL;
                uint64_t comb_sh = 0u;
                if (rv64_match_shl_shl(c, inst, &xop, &comb_sh, NULL) && xop) {
                    MVReg xv = mat_op(c, xop, loc);
                    emit(c, minst_make_3(MI_RV32_SLLI, opw, loc,
                        mop_vreg_def(dst), mop_vreg_use(xv), mop_imm((int64_t)comb_sh)));
                    return;
                }
            }

            if (inst->op == PIR_OP_SAR && c->is_fusion_root && c->is_fusion_root[iid] == 2u) {
                const PirOperand *xop = NULL;
                uint32_t pad = 0u, tot_sh = 0u;
                if (rv64_match_sar_sext(c, c->cur_pblk, inst, false, &xop, &pad, &tot_sh, NULL) && xop) {
                    MVReg xv = mat_op(c, xop, loc);
                    MVReg t = new_gp(c);
                    emit(c, minst_make_3(MI_RV32_SLLI, 8u, loc,
                        mop_vreg_def(t), mop_vreg_use(xv), mop_imm((int64_t)pad)));
                    emit(c, minst_make_3(MI_RV32_SRAI, 8u, loc,
                        mop_vreg_def(dst), mop_vreg_use(t), mop_imm((int64_t)tot_sh)));
                    return;
                }
            }

            if (inst->op == PIR_OP_SAR && c->is_fusion_root && c->is_fusion_root[iid] == 1u) {
                const PirOperand *xop = NULL;
                uint64_t comb_sh = 0u;
                if (rv64_match_sar_sar(c, inst, &xop, &comb_sh, NULL) && xop) {
                    MVReg xv = mat_op(c, xop, loc);
                    emit(c, minst_make_3(MI_RV32_SRAI, opw, loc,
                        mop_vreg_def(dst), mop_vreg_use(xv), mop_imm((int64_t)comb_sh)));
                    return;
                }
            }

            /* Merge subword normalization + constant right shift on RV64:
             *   sar.i16(x, k): slli 48; srai 48; srai k -> slli 48; srai (48 + k)
             *   sar.i8(x, k):  slli 56; srai 56; srai k -> slli 56; srai (56 + k)
             *   shr.i16(x, k): slli 48; srli 48; srli k -> slli 48; srli (48 + k) */
            if (is_shr && w < 4u && (is_sar || w == 2u) &&
                c->target && c->target->arch == PIR_ARCH_RV64 &&
                inst->operands[0].kind != PIR_OPER_IMM_INT &&
                inst->operands[1].kind == PIR_OPER_IMM_INT) {
                uint64_t sh = pir_isel_eval_imm_u64(&inst->operands[1]);
                if (inst->flags & PIR_FLAG_TRAP) {
                    if (sh >= bits) { emit(c, minst_make(MI_RV32_UNIMP, 8u, loc)); return; }
                } else {
                    sh &= (uint64_t)(bits - 1u);
                }
                uint8_t need_bit = is_sar ? ((w == 1u) ? RV64_EXT_SEXT8 : RV64_EXT_SEXT16)
                                          : RV64_EXT_ZEXT16;
                if (!c->ext_analysis_done || (rv64_op_ext_mask(c, &inst->operands[0]) & need_bit) == 0u) {
                    uint32_t pad = 64u - bits;
                    MVReg raw = mat_op(c, &inst->operands[0], loc);
                    MVReg t = new_gp(c);
                    emit(c, minst_make_3(MI_RV32_SLLI, 8u, loc,
                        mop_vreg_def(t), mop_vreg_use(raw), mop_imm((int64_t)pad)));
                    emit(c, minst_make_3(is_sar ? MI_RV32_SRAI : MI_RV32_SRLI, 8u, loc,
                        mop_vreg_def(dst), mop_vreg_use(t), mop_imm((int64_t)(pad + (uint32_t)sh))));
                    return;
                }
            }

            MVReg lhs = (is_shr && w < 4u) ? mat_ext(c, &inst->operands[0], w, is_sar, loc)
                                           : mat_op(c, &inst->operands[0], loc);

            if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                uint64_t sh = pir_isel_eval_imm_u64(&inst->operands[1]);
                if (inst->flags & PIR_FLAG_TRAP) {
                    if (sh >= bits) { emit(c, minst_make(MI_RV32_UNIMP, 8u, loc)); return; }
                } else {
                    sh &= (uint64_t)(bits - 1u);
                }
                MOpcode mop = (inst->op == PIR_OP_SHL) ? MI_RV32_SLLI
                            : is_sar ? MI_RV32_SRAI : MI_RV32_SRLI;
                emit(c, minst_make_3(mop, opw, loc,
                    mop_vreg_def(dst), mop_vreg_use(lhs), mop_imm((int64_t)sh)));
            } else {
                MVReg rhs = (inst->flags & PIR_FLAG_TRAP)
                            ? mat_ext(c, &inst->operands[1], w, false, loc)
                            : mat_op(c, &inst->operands[1], loc);
                if (inst->flags & PIR_FLAG_TRAP) {
                    MVReg lim = new_gp(c); emit_li(c, lim, bits, loc);
                    emit_trap_if_cmp(c, MCOND_CS, rhs, lim, loc);
                }
                MVReg shv = rhs;
                if (w < 4u) {
                    shv = new_gp(c);
                    emit(c, minst_make_3(MI_RV32_ANDI, 8u, loc,
                        mop_vreg_def(shv), mop_vreg_use(rhs), mop_imm((int64_t)(bits - 1u))));
                }

                MOpcode mop = (inst->op == PIR_OP_SHL) ? MI_RV32_SLL
                            : is_sar ? MI_RV32_SRA : MI_RV32_SRL;
                emit(c, minst_make_3(mop, opw, loc, mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(shv)));
            }
            return;
        }

        case PIR_OP_TRUNC: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg src = mat_op(c, &inst->operands[0], loc);
            if (rv64_val_width(inst->ty) == 4u && !rv64_is_already_sext_i32(c, &inst->operands[0])) {
                emit_ext(c, dst, src, 4u, true, loc);
            } else {
                emit_copy(c, dst, src, 8u, loc);
            }
            return;
        }

        case PIR_OP_PTRTOINT: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg src = mat_op(c, &inst->operands[0], loc);
            if (rv64_val_width(inst->ty) == 4u) emit_ext(c, dst, src, 4u, true, loc);
            else                                emit_copy(c, dst, src, 8u, loc);
            return;
        }

        case PIR_OP_INTTOPTR:
        case PIR_OP_ADDRSPACECAST: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t sw = rv64_val_width(inst->operands[0].type);
            if (sw < 8u) {
                MVReg ext_r = mat_ext(c, &inst->operands[0], sw, false, loc);
                emit_copy(c, dst, ext_r, 8u, loc);
            } else {
                MVReg src = mat_op(c, &inst->operands[0], loc);
                emit_copy(c, dst, src, 8u, loc);
            }
            return;
        }

        case PIR_OP_ZEXT:
        case PIR_OP_SEXT: {
            MVReg dst = c->val_vreg[inst->results[0]];
            if (c->ext_elided && c->ext_elided[iid]) {
                emit_copy(c, dst, mat_op(c, &inst->operands[0], loc), 8u, loc);
                return;
            }
            uint8_t sw = rv64_val_width(inst->operands[0].type);
            bool is_s = (inst->op == PIR_OP_SEXT);
            /* mat_ext already produces a full 64-bit sign/zero-extended value (for sw < 4,
             * the result is already canonical 64-bit & sign-extended i32; no second addiw!). */
            MVReg ext_r = mat_ext(c, &inst->operands[0], sw, is_s, loc);
            emit_copy(c, dst, ext_r, 8u, loc);
            return;
        }

        case PIR_OP_BITCAST: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg src = mat_op(c, &inst->operands[0], loc);
            bool dst_fp = pir_isel_is_fp_type(inst->ty);
            bool src_fp = pir_isel_is_fp_type(inst->operands[0].type);
            uint8_t w   = rv64_val_width(inst->ty);
            if (!dst_fp && !src_fp) {
                emit_copy(c, dst, src, 8u, loc);
            } else if (dst_fp && src_fp) {
                emit_copy(c, dst, src, w, loc);
            } else if (dst_fp && !src_fp) {
                emit(c, minst_make_2(MI_RV32_FMV_W_X, w, loc, mop_vreg_def(dst), mop_vreg_use(src)));
            } else {
                emit(c, minst_make_2(MI_RV32_FMV_X_W, w, loc, mop_vreg_def(dst), mop_vreg_use(src)));
            }
            return;
        }

        case PIR_OP_FADD: case PIR_OP_FSUB: case PIR_OP_FMUL: case PIR_OP_FDIV: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t w = rv64_val_width(inst->ty);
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
            MOpcode mop = (inst->op == PIR_OP_FADD) ? MI_RV32_FADD
                        : (inst->op == PIR_OP_FSUB) ? MI_RV32_FSUB
                        : (inst->op == PIR_OP_FMUL) ? MI_RV32_FMUL : MI_RV32_FDIV;
            emit(c, minst_make_3(mop, w, loc, mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(rhs)));
            return;
        }

        case PIR_OP_FNEG:
        case PIR_OP_FABS:
        case PIR_OP_FSQRT: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg src = mat_op(c, &inst->operands[0], loc);
            MOpcode fop = (inst->op == PIR_OP_FNEG) ? MI_RV32_FNEG
                        : (inst->op == PIR_OP_FABS) ? MI_RV32_FABS : MI_RV32_FSQRT;
            emit(c, minst_make_2(fop, rv64_val_width(inst->ty), loc, mop_vreg_def(dst), mop_vreg_use(src)));
            return;
        }

        case PIR_OP_FPEXT:
        case PIR_OP_FPTRUNC: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg src = mat_op(c, &inst->operands[0], loc);
            MOpcode mop = (inst->op == PIR_OP_FPEXT) ? MI_RV32_FCVT_D_S : MI_RV32_FCVT_S_D;
            emit(c, minst_make_2(mop, rv64_val_width(inst->ty), loc, mop_vreg_def(dst), mop_vreg_use(src)));
            return;
        }

        case PIR_OP_SITOFP:
        case PIR_OP_UITOFP: {
            bool is_s = (inst->op == PIR_OP_SITOFP);
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t sw = rv64_val_width(inst->operands[0].type);
            uint8_t fw = rv64_val_width(inst->ty);
            MVReg src = mat_ext(c, &inst->operands[0], sw, is_s, loc);
            MInst f = minst_make(is_s ? MI_RV32_FCVT_F_W : MI_RV32_FCVT_F_WU, fw, loc);
            f.aux_width = (sw == 8u) ? 8u : 4u;
            f.op_count  = 2u; f.ops[0] = mop_vreg_def(dst); f.ops[1] = mop_vreg_use(src);
            emit(c, f);
            return;
        }

        case PIR_OP_FPTOSI:
        case PIR_OP_FPTOUI: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg src = mat_op(c, &inst->operands[0], loc);
            rv64_vec_scalar_fptoi_impl(c, inst->op == PIR_OP_FPTOSI,
                                       inst->operands[0].type, inst->ty,
                                       inst->flags, src, dst, loc);
            return;
        }

        case PIR_OP_CMP_EQ: case PIR_OP_CMP_NE:
        case PIR_OP_CMP_LT_S: case PIR_OP_CMP_LE_S: case PIR_OP_CMP_GT_S: case PIR_OP_CMP_GE_S:
        case PIR_OP_CMP_LT_U: case PIR_OP_CMP_LE_U: case PIR_OP_CMP_GT_U: case PIR_OP_CMP_GE_U: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t w = rv64_val_width(inst->ty);
            bool is_s = (inst->op == PIR_OP_CMP_LT_S || inst->op == PIR_OP_CMP_LE_S ||
                         inst->op == PIR_OP_CMP_GT_S || inst->op == PIR_OP_CMP_GE_S);
            const PirOperand *lhs_op = NULL, *rhs_op = NULL;
            bool ext_s_l = false, ext_s_r = false;
            rv64_cmp_resolve_operands(c, inst, &lhs_op, &rhs_op, &ext_s_l, &ext_s_r);
            MVReg lhs = mat_ext(c, lhs_op, w, ext_s_l, loc);

            int64_t imm = 0;
            PirInstId ciid = PIR_INVALID_ID;
            bool allow_shared = (inst->op != PIR_OP_CMP_EQ && inst->op != PIR_OP_CMP_NE);
            bool has_imm = rv64_try_cmp_const(c, rhs_op, w, ext_s_r, allow_shared, &imm, &ciid) &&
                           (ciid == PIR_INVALID_ID || c->inst_fused[ciid] || allow_shared) &&
                           rv64_cmp_imm_fits(inst->op, imm, w);
            if (!has_imm && (inst->op == PIR_OP_CMP_EQ || inst->op == PIR_OP_CMP_NE) &&
                rv64_try_cmp_const(c, rhs_op, w, ext_s_r, true, &imm, NULL) && imm == 0) {
                has_imm = true;
            }
            bool inv_out = (c->cmp_inverted && c->cmp_inverted[iid] != 0u);
            if (has_imm) {
                if (inst->op == PIR_OP_CMP_EQ || inst->op == PIR_OP_CMP_NE) {
                    MOpcode zop = (inst->op == PIR_OP_CMP_EQ) ? MI_RV32_SEQZ : MI_RV32_SNEZ;
                    if (imm == 0) {
                        emit(c, minst_make_2(zop, 8u, loc, mop_vreg_def(dst), mop_vreg_use(lhs)));
                    } else {
                        MVReg df = new_gp(c);
                        emit(c, minst_make_3(MI_RV32_ADDI, 8u, loc,
                            mop_vreg_def(df), mop_vreg_use(lhs), mop_imm(-imm)));
                        emit(c, minst_make_2(zop, 8u, loc, mop_vreg_def(dst), mop_vreg_use(df)));
                    }
                } else if (inst->op == PIR_OP_CMP_LT_S || inst->op == PIR_OP_CMP_LT_U) {
                    emit(c, minst_make_3(is_s ? MI_RV32_SLTI : MI_RV32_SLTIU, 8u, loc,
                        mop_vreg_def(dst), mop_vreg_use(lhs), mop_imm(imm)));
                } else if (inst->op == PIR_OP_CMP_GE_S || inst->op == PIR_OP_CMP_GE_U) {
                    if (inv_out) {
                        emit(c, minst_make_3(is_s ? MI_RV32_SLTI : MI_RV32_SLTIU, 8u, loc,
                            mop_vreg_def(dst), mop_vreg_use(lhs), mop_imm(imm)));
                    } else {
                        MVReg t = new_gp(c);
                        emit(c, minst_make_3(is_s ? MI_RV32_SLTI : MI_RV32_SLTIU, 8u, loc,
                            mop_vreg_def(t), mop_vreg_use(lhs), mop_imm(imm)));
                        emit(c, minst_make_3(MI_RV32_XORI, 8u, loc, mop_vreg_def(dst), mop_vreg_use(t), mop_imm(1)));
                    }
                } else if (inst->op == PIR_OP_CMP_LE_S || inst->op == PIR_OP_CMP_LE_U) {
                    if (!is_s && imm == 0) {
                        emit(c, minst_make_2(MI_RV32_SEQZ, 8u, loc, mop_vreg_def(dst), mop_vreg_use(lhs)));
                    } else {
                        emit(c, minst_make_3(is_s ? MI_RV32_SLTI : MI_RV32_SLTIU, 8u, loc,
                            mop_vreg_def(dst), mop_vreg_use(lhs), mop_imm(imm + 1)));
                    }
                } else { /* GT_S / GT_U */
                    if (imm == 0) {
                        if (is_s) {
                            emit(c, minst_make_3(MI_RV32_SLT, 8u, loc,
                                mop_vreg_def(dst), mop_preg_use(RV32_ZERO), mop_vreg_use(lhs)));
                        } else {
                            emit(c, minst_make_2(MI_RV32_SNEZ, 8u, loc, mop_vreg_def(dst), mop_vreg_use(lhs)));
                        }
                    } else if (inv_out) {
                        emit(c, minst_make_3(is_s ? MI_RV32_SLTI : MI_RV32_SLTIU, 8u, loc,
                            mop_vreg_def(dst), mop_vreg_use(lhs), mop_imm(imm + 1)));
                    } else {
                        MVReg t = new_gp(c);
                        emit(c, minst_make_3(is_s ? MI_RV32_SLTI : MI_RV32_SLTIU, 8u, loc,
                            mop_vreg_def(t), mop_vreg_use(lhs), mop_imm(imm + 1)));
                        emit(c, minst_make_3(MI_RV32_XORI, 8u, loc, mop_vreg_def(dst), mop_vreg_use(t), mop_imm(1)));
                    }
                }
                return;
            }

            MVReg rhs = mat_ext(c, rhs_op, w, ext_s_r, loc);
            if (inst->op == PIR_OP_CMP_EQ || inst->op == PIR_OP_CMP_NE) {
                MVReg xr = new_gp(c);
                emit(c, minst_make_3(MI_RV32_XOR, 8u, loc,
                    mop_vreg_def(xr), mop_vreg_use(lhs), mop_vreg_use(rhs)));
                emit(c, minst_make_2(inst->op == PIR_OP_CMP_EQ ? MI_RV32_SEQZ : MI_RV32_SNEZ, 8u, loc,
                    mop_vreg_def(dst), mop_vreg_use(xr)));
            } else if (inst->op == PIR_OP_CMP_LT_S || inst->op == PIR_OP_CMP_LT_U) {
                emit(c, minst_make_3(is_s ? MI_RV32_SLT : MI_RV32_SLTU, 8u, loc,
                    mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(rhs)));
            } else if (inst->op == PIR_OP_CMP_GT_S || inst->op == PIR_OP_CMP_GT_U) {
                emit(c, minst_make_3(is_s ? MI_RV32_SLT : MI_RV32_SLTU, 8u, loc,
                    mop_vreg_def(dst), mop_vreg_use(rhs), mop_vreg_use(lhs)));
            } else if (inst->op == PIR_OP_CMP_LE_S || inst->op == PIR_OP_CMP_LE_U) {
                if (inv_out) {
                    emit(c, minst_make_3(is_s ? MI_RV32_SLT : MI_RV32_SLTU, 8u, loc,
                        mop_vreg_def(dst), mop_vreg_use(rhs), mop_vreg_use(lhs)));
                } else {
                    MVReg t = new_gp(c);
                    emit(c, minst_make_3(is_s ? MI_RV32_SLT : MI_RV32_SLTU, 8u, loc,
                        mop_vreg_def(t), mop_vreg_use(rhs), mop_vreg_use(lhs)));
                    emit(c, minst_make_3(MI_RV32_XORI, 8u, loc, mop_vreg_def(dst), mop_vreg_use(t), mop_imm(1)));
                }
            } else { /* GE_S / GE_U */
                if (inv_out) {
                    emit(c, minst_make_3(is_s ? MI_RV32_SLT : MI_RV32_SLTU, 8u, loc,
                        mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(rhs)));
                } else {
                    MVReg t = new_gp(c);
                    emit(c, minst_make_3(is_s ? MI_RV32_SLT : MI_RV32_SLTU, 8u, loc,
                        mop_vreg_def(t), mop_vreg_use(lhs), mop_vreg_use(rhs)));
                    emit(c, minst_make_3(MI_RV32_XORI, 8u, loc, mop_vreg_def(dst), mop_vreg_use(t), mop_imm(1)));
                }
            }
            return;
        }

        case PIR_OP_FCMP_OEQ: case PIR_OP_FCMP_ONE:
        case PIR_OP_FCMP_OLT: case PIR_OP_FCMP_OLE: case PIR_OP_FCMP_OGT: case PIR_OP_FCMP_OGE:
        case PIR_OP_FCMP_UEQ: case PIR_OP_FCMP_UNE:
        case PIR_OP_FCMP_ULT: case PIR_OP_FCMP_ULE: case PIR_OP_FCMP_UGT: case PIR_OP_FCMP_UGE: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t fw = rv64_val_width(inst->ty);
            MVReg lhs = mat_op(c, &inst->operands[0], loc);
            MVReg rhs = mat_op(c, &inst->operands[1], loc);
            if (inst->op == PIR_OP_FCMP_OEQ) {
                emit(c, minst_make_3(MI_RV32_FEQ, fw, loc,
                    mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(rhs)));
            } else if (inst->op == PIR_OP_FCMP_OLT) {
                emit(c, minst_make_3(MI_RV32_FLT, fw, loc,
                    mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(rhs)));
            } else if (inst->op == PIR_OP_FCMP_OLE) {
                emit(c, minst_make_3(MI_RV32_FLE, fw, loc,
                    mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(rhs)));
            } else if (inst->op == PIR_OP_FCMP_OGT) {
                emit(c, minst_make_3(MI_RV32_FLT, fw, loc,
                    mop_vreg_def(dst), mop_vreg_use(rhs), mop_vreg_use(lhs)));
            } else if (inst->op == PIR_OP_FCMP_OGE) {
                emit(c, minst_make_3(MI_RV32_FLE, fw, loc,
                    mop_vreg_def(dst), mop_vreg_use(rhs), mop_vreg_use(lhs)));
            } else if (inst->op == PIR_OP_FCMP_ONE) {
                MVReg lt = new_gp(c), gt = new_gp(c);
                emit(c, minst_make_3(MI_RV32_FLT, fw, loc,
                    mop_vreg_def(lt), mop_vreg_use(lhs), mop_vreg_use(rhs)));
                emit(c, minst_make_3(MI_RV32_FLT, fw, loc,
                    mop_vreg_def(gt), mop_vreg_use(rhs), mop_vreg_use(lhs)));
                emit(c, minst_make_3(MI_RV32_OR, 8u, loc,
                    mop_vreg_def(dst), mop_vreg_use(lt), mop_vreg_use(gt)));
            } else if (inst->op == PIR_OP_FCMP_UNE) {
                MVReg eq = new_gp(c);
                emit(c, minst_make_3(MI_RV32_FEQ, fw, loc,
                    mop_vreg_def(eq), mop_vreg_use(lhs), mop_vreg_use(rhs)));
                emit(c, minst_make_3(MI_RV32_XORI, 8u, loc, mop_vreg_def(dst), mop_vreg_use(eq), mop_imm(1)));
            } else if (inst->op == PIR_OP_FCMP_ULT) {
                MVReg ge = new_gp(c);
                emit(c, minst_make_3(MI_RV32_FLE, fw, loc,
                    mop_vreg_def(ge), mop_vreg_use(rhs), mop_vreg_use(lhs)));
                emit(c, minst_make_3(MI_RV32_XORI, 8u, loc, mop_vreg_def(dst), mop_vreg_use(ge), mop_imm(1)));
            } else if (inst->op == PIR_OP_FCMP_ULE) {
                MVReg gt = new_gp(c);
                emit(c, minst_make_3(MI_RV32_FLT, fw, loc,
                    mop_vreg_def(gt), mop_vreg_use(rhs), mop_vreg_use(lhs)));
                emit(c, minst_make_3(MI_RV32_XORI, 8u, loc, mop_vreg_def(dst), mop_vreg_use(gt), mop_imm(1)));
            } else if (inst->op == PIR_OP_FCMP_UGT) {
                MVReg le = new_gp(c);
                emit(c, minst_make_3(MI_RV32_FLE, fw, loc,
                    mop_vreg_def(le), mop_vreg_use(lhs), mop_vreg_use(rhs)));
                emit(c, minst_make_3(MI_RV32_XORI, 8u, loc, mop_vreg_def(dst), mop_vreg_use(le), mop_imm(1)));
            } else if (inst->op == PIR_OP_FCMP_UGE) {
                MVReg lt = new_gp(c);
                emit(c, minst_make_3(MI_RV32_FLT, fw, loc,
                    mop_vreg_def(lt), mop_vreg_use(lhs), mop_vreg_use(rhs)));
                emit(c, minst_make_3(MI_RV32_XORI, 8u, loc, mop_vreg_def(dst), mop_vreg_use(lt), mop_imm(1)));
            } else { /* UEQ = !ONE */
                MVReg lt = new_gp(c), gt = new_gp(c), ne = new_gp(c);
                emit(c, minst_make_3(MI_RV32_FLT, fw, loc,
                    mop_vreg_def(lt), mop_vreg_use(lhs), mop_vreg_use(rhs)));
                emit(c, minst_make_3(MI_RV32_FLT, fw, loc,
                    mop_vreg_def(gt), mop_vreg_use(rhs), mop_vreg_use(lhs)));
                emit(c, minst_make_3(MI_RV32_OR, 8u, loc,
                    mop_vreg_def(ne), mop_vreg_use(lt), mop_vreg_use(gt)));
                emit(c, minst_make_3(MI_RV32_XORI, 8u, loc, mop_vreg_def(dst), mop_vreg_use(ne), mop_imm(1)));
            }
            return;
        }

        case PIR_OP_SELECT: {
            MVReg dst = c->val_vreg[inst->results[0]];
            bool is_fp = pir_isel_is_fp_type(inst->ty);
            uint8_t w  = rv64_val_width(inst->ty);
            if (!is_fp) {
                const PirOperand *abs_dop = NULL;
                if (rv64_match_abs_select(c, inst, NULL, NULL, &abs_dop, NULL) && abs_dop) {
                    /* Branchless 3-instruction abs(d): srai(w) m, d, bits-1; xor t, d, m; sub(w) dst, t, m */
                    uint8_t opw = (w == 4u) ? 4u : 8u;
                    int64_t sh  = (w == 4u) ? 31 : 63;
                    MVReg dv    = mat_op(c, abs_dop, loc);
                    MVReg smask = new_gp(c);
                    MVReg xored = new_gp(c);
                    emit(c, minst_make_3(MI_RV32_SRAI, opw, loc,
                        mop_vreg_def(smask), mop_vreg_use(dv), mop_imm(sh)));
                    emit(c, minst_make_3(MI_RV32_XOR, 8u, loc,
                        mop_vreg_def(xored), mop_vreg_use(dv), mop_vreg_use(smask)));
                    emit(c, minst_make_3(MI_RV32_SUB, opw, loc,
                        mop_vreg_def(dst), mop_vreg_use(xored), mop_vreg_use(smask)));
                    return;
                }

                if (c->is_fusion_root &&
                    (c->is_fusion_root[iid] == 16u || c->is_fusion_root[iid] == 17u)) {
                    /* Conditional negate SELECT (+ optional single hoisted sext(trunc_W)):
                     * b<inv_cc> a, b, .L; subw/sub d, zero, d; .L: [slli+srai] */
                    uint32_t cur_pb = c->val_def_blk[inst->results[0]];
                    PirValueId base_v = PIR_INVALID_ID;
                    bool neg_on_true = true;
                    uint8_t ext_w = 0u;
                    if (rv64_match_cneg_select(c, cur_pb, NULL, inst, false,
                                               &base_v, &neg_on_true, &ext_w, NULL, NULL) &&
                        base_v != PIR_INVALID_ID) {
                        MVReg bv  = c->val_vreg[base_v];
                        MVReg pre = (ext_w != 0u) ? new_gp(c) : dst;
                        emit_copy(c, pre, bv, 8u, loc);
                        MOperand lo, ro;
                        MCond cc;
                        if (c->is_fusion_root[iid] == 17u && inst->operands[0].kind == PIR_OPER_VAL) {
                            PirValueId cv_c = rv64_peel_copy(c, inst->operands[0].u.val);
                            const PirInst *cmp = &c->fn->insts.data[c->val_def_inst[cv_c]];
                            uint8_t cw = rv64_val_width(cmp->ty);
                            const PirOperand *lhs_op = NULL, *rhs_op = NULL;
                            bool ext_s_l = false, ext_s_r = false;
                            rv64_cmp_resolve_operands(c, cmp, &lhs_op, &rhs_op, &ext_s_l, &ext_s_r);
                            cc = pir_isel_icmp_to_mcond(cmp->op);
                            if (!neg_on_true) cc = pir_asm_invert_cond(cc);
                            lo = rv64_op_is_zero_int(lhs_op)
                                 ? mop_preg_use(RV32_ZERO)
                                 : mop_vreg_use(mat_ext(c, lhs_op, cw, ext_s_l, loc));
                            ro = rv64_op_is_zero_int(rhs_op)
                                 ? mop_preg_use(RV32_ZERO)
                                 : mop_vreg_use(mat_ext(c, rhs_op, cw, ext_s_r, loc));
                        } else {
                            PirValueId cv_c = (inst->operands[0].kind == PIR_OPER_VAL)
                                              ? rv64_peel_copy(c, inst->operands[0].u.val) : PIR_INVALID_ID;
                            bool c_inv = (cv_c != PIR_INVALID_ID &&
                                          c->cmp_inverted &&
                                          c->val_def_inst[cv_c] != PIR_INVALID_ID &&
                                          c->cmp_inverted[c->val_def_inst[cv_c]] != 0u);
                            MVReg cond = ((rv64_op_ext_mask(c, &inst->operands[0]) & RV64_EXT_BOOL) != 0u)
                                         ? mat_op(c, &inst->operands[0], loc)
                                         : mat_ext(c, &inst->operands[0], 1u, false, loc);
                            lo = mop_vreg_use(cond);
                            ro = mop_preg_use(RV32_ZERO);
                            cc = (neg_on_true != c_inv) ? MCOND_NE : MCOND_EQ;
                        }
                        MInst cn = minst_make(MI_RV32_MV, (w == 4u) ? 4u : 8u, loc);
                        cn.op_count = 5u;
                        cn.aux_id   = 1u; /* conditional negate: subw/sub d, zero, s */
                        cn.ops[0]   = mop_vreg_defuse(pre);
                        cn.ops[1]   = mop_vreg_use(pre);
                        cn.ops[2]   = lo;
                        cn.ops[3]   = ro;
                        cn.ops[4]   = mop_cond(cc);
                        emit(c, cn);
                        if (ext_w != 0u) {
                            emit_ext(c, dst, pre, ext_w, true, loc);
                        }
                        return;
                    }
                }

                if (c->is_fusion_root &&
                    (c->is_fusion_root[iid] == 14u || c->is_fusion_root[iid] == 15u) &&
                    inst->operands[0].kind == PIR_OPER_VAL) {
                    /* Fused scalar CMP + short-branch CMOV (RV64). */
                    const PirInst *cmp = &c->fn->insts.data[c->val_def_inst[inst->operands[0].u.val]];
                    bool swap = (c->is_fusion_root[iid] == 15u);
                    uint8_t cw = rv64_val_width(cmp->ty);
                    const PirOperand *lhs_op = NULL, *rhs_op = NULL;
                    bool ext_s_l = false, ext_s_r = false;
                    rv64_cmp_resolve_operands(c, cmp, &lhs_op, &rhs_op, &ext_s_l, &ext_s_r);
                    MCond cc = pir_isel_icmp_to_mcond(cmp->op);
                    if (swap) cc = pir_asm_invert_cond(cc);
                    MOperand lo = rv64_op_is_zero_int(lhs_op)
                                  ? mop_preg_use(RV32_ZERO)
                                  : mop_vreg_use(mat_ext(c, lhs_op, cw, ext_s_l, loc));
                    MOperand ro = rv64_op_is_zero_int(rhs_op)
                                  ? mop_preg_use(RV32_ZERO)
                                  : mop_vreg_use(mat_ext(c, rhs_op, cw, ext_s_r, loc));

                    const PirOperand *def_op = swap ? &inst->operands[1] : &inst->operands[2];
                    const PirOperand *cmv_op = swap ? &inst->operands[2] : &inst->operands[1];

                    /* Constant-bound clamp: put the rare clamp arm out-of-line so the common
                     * in-range path falls through with a single not-taken branch (0 BR_PEN). */
                    if (rv64_is_const_clamp_select(c, cmp, def_op, cmv_op, w, cc)) {
                        uint64_t src_imm = 0u;
                        (void)rv64_eval_const_u64(c, cmv_op, &src_imm);
                        uint64_t k0 = 0u, k1 = 0u;
                        bool can_reuse_lo = (cw == w) && (cw == 8u || ext_s_l) &&
                                            lo.kind == MOP_VREG &&
                                            rv64_eval_const_u64(c, lhs_op, &k0) && k0 == src_imm;
                        bool can_reuse_ro = !can_reuse_lo && (cw == w) && (cw == 8u || ext_s_r) &&
                                            ro.kind == MOP_VREG &&
                                            rv64_eval_const_u64(c, rhs_op, &k1) && k1 == src_imm;
                        uint64_t mat_cl = (w == 4u) ? (uint64_t)(int64_t)(int32_t)(uint32_t)src_imm : src_imm;
                        MVReg def_v = mat_op(c, def_op, loc);
                        rv64_emit_cold_clamp(c, dst, def_v, lo, ro, cc,
                                             can_reuse_lo, can_reuse_ro, mat_cl, loc);
                        return;
                    }

                    emit_copy(c, dst, mat_op(c, def_op, loc), 8u, loc);

                    MOperand cmv_src;
                    uint64_t src_imm = 0u;
                    if (rv64_eval_const_u64(c, cmv_op, &src_imm)) {
                        uint64_t k0 = 0u, k1 = 0u;
                        bool can_reuse_lo = (cw == w) && (cw == 8u || ext_s_l);
                        bool can_reuse_ro = (cw == w) && (cw == 8u || ext_s_r);
                        if (can_reuse_lo && lo.kind == MOP_VREG &&
                            rv64_eval_const_u64(c, lhs_op, &k0) && k0 == src_imm) {
                            cmv_src = lo;
                        } else if (can_reuse_ro && ro.kind == MOP_VREG &&
                                   rv64_eval_const_u64(c, rhs_op, &k1) && k1 == src_imm) {
                            cmv_src = ro;
                        } else {
                            int64_t se_imm = (w == 4u) ? (int64_t)(int32_t)src_imm
                                           : (w == 2u) ? (int64_t)(int16_t)src_imm
                                           : (w == 1u) ? (int64_t)(int8_t)src_imm
                                           : (int64_t)src_imm;
                            if (se_imm >= -2048 && se_imm <= 2047) {
                                cmv_src = mop_imm(se_imm);
                            } else {
                                cmv_src = mop_vreg_use(mat_op(c, cmv_op, loc));
                            }
                        }
                    } else {
                        cmv_src = mop_vreg_use(mat_op(c, cmv_op, loc));
                    }

                    MInst cm = minst_make(MI_RV32_MV, 8u, loc);
                    cm.op_count = 5u;
                    cm.ops[0]   = mop_vreg_defuse(dst);
                    cm.ops[1]   = cmv_src;
                    cm.ops[2]   = lo;
                    cm.ops[3]   = ro;
                    cm.ops[4]   = mop_cond(cc);
                    emit(c, cm);
                    return;
                }

                uint32_t cur_pblk = (inst->results[0] != PIR_INVALID_ID && inst->results[0] < c->fn->values.len)
                                    ? c->val_def_blk[inst->results[0]] : UINT32_MAX;
                const PirOperand *xop = NULL;
                uint32_t bit = 0u;
                MVReg mask = MVREG_NONE;
                /* On RV64, prefer lean 2-3 insn short-branch CMOV (0 temp regs) over 5-insn
                 * branchless xor+and+xor when not a bit-test, xor-select, or zero-arm select. */
                bool is_bt_sel = (cur_pblk != UINT32_MAX &&
                                  rv64_match_bittest_select(c, cur_pblk, inst, NULL, NULL, NULL, NULL));
                bool is_xr_sel = (cur_pblk != UINT32_MAX &&
                                  rv64_match_xor_select(c, cur_pblk, inst, NULL, NULL));
                uint64_t zchk_t = 0u, zchk_f = 0u;
                bool is_z_arm = (rv64_eval_const_u64(c, &inst->operands[1], &zchk_t) && zchk_t == 0u) ||
                                (rv64_eval_const_u64(c, &inst->operands[2], &zchk_f) && zchk_f == 0u);
                if (c->target && c->target->arch == PIR_ARCH_RV64 &&
                    !is_bt_sel && !is_xr_sel && !is_z_arm) {
                    PirValueId cv_c = (inst->operands[0].kind == PIR_OPER_VAL)
                                      ? rv64_peel_copy(c, inst->operands[0].u.val) : PIR_INVALID_ID;
                    bool c_inv = (cv_c != PIR_INVALID_ID &&
                                  c->cmp_inverted &&
                                  c->val_def_inst[cv_c] != PIR_INVALID_ID &&
                                  c->cmp_inverted[c->val_def_inst[cv_c]] != 0u);
                    MVReg cond = ((rv64_op_ext_mask(c, &inst->operands[0]) & RV64_EXT_BOOL) != 0u)
                                 ? mat_op(c, &inst->operands[0], loc)
                                 : mat_ext(c, &inst->operands[0], 1u, false, loc);
                    uint64_t f_imm_c = 0u, t_imm_c = 0u;
                    bool f_is_c = rv64_eval_const_u64(c, &inst->operands[2], &f_imm_c);
                    bool t_is_c = rv64_eval_const_u64(c, &inst->operands[1], &t_imm_c);
                    bool swap = (f_is_c && !t_is_c);
                    const PirOperand *def_op = swap ? &inst->operands[1] : &inst->operands[2];
                    const PirOperand *cmv_op = swap ? &inst->operands[2] : &inst->operands[1];
                    MCond cc = (swap != c_inv) ? MCOND_EQ : MCOND_NE;
                    if (cv_c != PIR_INVALID_ID && c->val_def_inst[cv_c] != PIR_INVALID_ID) {
                        const PirInst *cmp = &c->fn->insts.data[c->val_def_inst[cv_c]];
                        if (cmp->op >= PIR_OP_CMP_LT_S && cmp->op <= PIR_OP_CMP_GE_U) {
                            MCond cl_cc = pir_isel_icmp_to_mcond(cmp->op);
                            if (swap) cl_cc = pir_asm_invert_cond(cl_cc);
                            if (rv64_is_const_clamp_select(c, cmp, def_op, cmv_op, w, cl_cc)) {
                                uint64_t si = 0u;
                                (void)rv64_eval_const_u64(c, cmv_op, &si);
                                uint64_t mat_cl = (w == 4u) ? (uint64_t)(int64_t)(int32_t)(uint32_t)si : si;
                                MVReg def_v = mat_op(c, def_op, loc);
                                rv64_emit_cold_clamp(c, dst, def_v, mop_vreg_use(cond),
                                                     mop_preg_use(RV32_ZERO), cc,
                                                     false, false, mat_cl, loc);
                                return;
                            }
                        }
                    }
                    emit_copy(c, dst, mat_op(c, def_op, loc), 8u, loc);
                    MOperand cmv_src;
                    uint64_t si = 0u;
                    if (rv64_eval_const_u64(c, cmv_op, &si)) {
                        int64_t se = (w == 4u) ? (int64_t)(int32_t)si
                                   : (w == 2u) ? (int64_t)(int16_t)si
                                   : (w == 1u) ? (int64_t)(int8_t)si : (int64_t)si;
                        cmv_src = (se >= -2048 && se <= 2047) ? mop_imm(se)
                                                              : mop_vreg_use(mat_op(c, cmv_op, loc));
                    } else {
                        cmv_src = mop_vreg_use(mat_op(c, cmv_op, loc));
                    }
                    MInst cm = minst_make(MI_RV32_MV, 8u, loc);
                    cm.op_count = 5u;
                    cm.ops[0]   = mop_vreg_defuse(dst);
                    cm.ops[1]   = cmv_src;
                    cm.ops[2]   = mop_vreg_use(cond);
                    cm.ops[3]   = mop_preg_use(RV32_ZERO);
                    cm.ops[4]   = mop_cond(cc);
                    emit(c, cm);
                    return;
                }

                if (cur_pblk != UINT32_MAX &&
                    rv64_match_bittest_select(c, cur_pblk, inst, NULL, NULL, &xop, &bit) && xop) {
                    /* Branchless 64-bit mask from bit `bit` of x: slli (63-bit) + srai 63 -> 0 or -1! */
                    MVReg xv = mat_op(c, xop, loc);
                    mask = new_gp(c);
                    uint32_t lsh = 63u - bit;
                    if (lsh == 0u || (bit == 31u && (rv64_op_ext_mask(c, xop) & RV64_EXT_SEXT32) != 0u)) {
                        emit(c, minst_make_3(MI_RV32_SRAI, 8u, loc,
                            mop_vreg_def(mask), mop_vreg_use(xv), mop_imm(63)));
                    } else {
                        MVReg shv = new_gp(c);
                        emit(c, minst_make_3(MI_RV32_SLLI, 8u, loc,
                            mop_vreg_def(shv), mop_vreg_use(xv), mop_imm((int64_t)lsh)));
                        emit(c, minst_make_3(MI_RV32_SRAI, 8u, loc,
                            mop_vreg_def(mask), mop_vreg_use(shv), mop_imm(63)));
                    }
                } else {
                    MVReg cond;
                    if ((rv64_op_ext_mask(c, &inst->operands[0]) & RV64_EXT_BOOL) != 0u) {
                        cond = mat_op(c, &inst->operands[0], loc);
                    } else {
                        MVReg raw_c = mat_ext(c, &inst->operands[0], 1u, false, loc);
                        cond = new_gp(c);
                        emit(c, minst_make_2(MI_RV32_SNEZ, 8u, loc, mop_vreg_def(cond), mop_vreg_use(raw_c)));
                    }
                    /* Pattern B2 fast path: select(cond01, 0, fv) -> fv & (cond01 - 1) (2 insns, no sub+xori!) */
                    uint64_t t_zero0 = 0u;
                    if (rv64_eval_const_u64(c, &inst->operands[1], &t_zero0) && t_zero0 == 0u) {
                        MVReg inv_m = new_gp(c);
                        emit(c, minst_make_3(MI_RV32_ADDI, 8u, loc,
                            mop_vreg_def(inv_m), mop_vreg_use(cond), mop_imm(-1)));
                        uint64_t f_c = 0u;
                        if (rv64_eval_const_u64(c, &inst->operands[2], &f_c)) {
                            int64_t sk = (w == 4u) ? (int64_t)(int32_t)(uint32_t)f_c : (int64_t)f_c;
                            bool fits = (c->target && c->target->arch == PIR_ARCH_LOONGARCH64)
                                        ? (f_c <= 4095u) : (sk >= -2048 && sk <= 2047);
                            if (fits) {
                                int64_t enc = (c->target && c->target->arch == PIR_ARCH_LOONGARCH64)
                                              ? (int64_t)f_c : sk;
                                emit(c, minst_make_3(MI_RV32_ANDI, 8u, loc,
                                    mop_vreg_def(dst), mop_vreg_use(inv_m), mop_imm(enc)));
                                return;
                            }
                        }
                        MVReg fv = mat_op(c, &inst->operands[2], loc);
                        emit(c, minst_make_3(MI_RV32_AND, 8u, loc,
                            mop_vreg_def(dst), mop_vreg_use(fv), mop_vreg_use(inv_m)));
                        return;
                    }
                    mask = new_gp(c);
                    emit(c, minst_make_3(MI_RV32_SUB, 8u, loc,
                        mop_vreg_def(mask), mop_preg_use(RV32_ZERO), mop_vreg_use(cond)));
                }

                /* Pattern A: select(cond, fv ^ K, fv) -> fv ^ (mask & K) (4 insns, 0 branches!) */
                const PirOperand *kop = NULL;
                if (cur_pblk != UINT32_MAX &&
                    rv64_match_xor_select(c, cur_pblk, inst, NULL, &kop) && kop) {
                    MVReg fv = mat_op(c, &inst->operands[2], loc);
                    MVReg mk = new_gp(c);
                    uint64_t kv = 0u;
                    bool used_andi = false;
                    if (rv64_eval_const_u64(c, kop, &kv)) {
                        int64_t sk = (w == 4u) ? (int64_t)(int32_t)(uint32_t)kv : (int64_t)kv;
                        bool fits = (c->target && c->target->arch == PIR_ARCH_LOONGARCH64)
                                    ? (kv <= 4095u) : (sk >= -2048 && sk <= 2047);
                        if (fits) {
                            int64_t enc = (c->target && c->target->arch == PIR_ARCH_LOONGARCH64)
                                          ? (int64_t)kv : sk;
                            emit(c, minst_make_3(MI_RV32_ANDI, 8u, loc,
                                mop_vreg_def(mk), mop_vreg_use(mask), mop_imm(enc)));
                            used_andi = true;
                        }
                    }
                    if (!used_andi) {
                        /* For i32 xor-select, Pass 2a-2 promised SEXT32 whenever fv is SEXT32;
                         * ensure K is sign-extended so fv ^ (mask & K) preserves SEXT32! */
                        MVReg kv_r = (w == 4u) ? mat_ext(c, kop, 4u, true, loc) : mat_op(c, kop, loc);
                        emit(c, minst_make_3(MI_RV32_AND, 8u, loc,
                            mop_vreg_def(mk), mop_vreg_use(mask), mop_vreg_use(kv_r)));
                    }
                    emit(c, minst_make_3(MI_RV32_XOR, 8u, loc,
                        mop_vreg_def(dst), mop_vreg_use(fv), mop_vreg_use(mk)));
                    return;
                }

                /* Pattern B: select(cond, tv, 0) -> tv & mask (3 insns, 0 branches!) */
                uint64_t f_imm = 0u;
                if (rv64_eval_const_u64(c, &inst->operands[2], &f_imm) && f_imm == 0u) {
                    uint64_t t_imm = 0u;
                    if (rv64_eval_const_u64(c, &inst->operands[1], &t_imm)) {
                        int64_t sk = (w == 4u) ? (int64_t)(int32_t)(uint32_t)t_imm : (int64_t)t_imm;
                        bool fits = (c->target && c->target->arch == PIR_ARCH_LOONGARCH64)
                                    ? (t_imm <= 4095u) : (sk >= -2048 && sk <= 2047);
                        if (fits) {
                            int64_t enc = (c->target && c->target->arch == PIR_ARCH_LOONGARCH64)
                                          ? (int64_t)t_imm : sk;
                            emit(c, minst_make_3(MI_RV32_ANDI, 8u, loc,
                                mop_vreg_def(dst), mop_vreg_use(mask), mop_imm(enc)));
                            return;
                        }
                    }
                    MVReg tv = mat_op(c, &inst->operands[1], loc);
                    emit(c, minst_make_3(MI_RV32_AND, 8u, loc,
                        mop_vreg_def(dst), mop_vreg_use(tv), mop_vreg_use(mask)));
                    return;
                }

                /* Pattern B2: select(cond, 0, fv) -> fv & ~mask (ReLU / zero-clamp in 2-3 insns!) */
                uint64_t t_zero = 0u;
                if (rv64_eval_const_u64(c, &inst->operands[1], &t_zero) && t_zero == 0u) {
                    MVReg inv_m = new_gp(c);
                    emit(c, minst_make_3(MI_RV32_XORI, 8u, loc,
                        mop_vreg_def(inv_m), mop_vreg_use(mask), mop_imm(-1)));
                    uint64_t f_c = 0u;
                    if (rv64_eval_const_u64(c, &inst->operands[2], &f_c)) {
                        int64_t sk = (w == 4u) ? (int64_t)(int32_t)(uint32_t)f_c : (int64_t)f_c;
                        bool fits = (c->target && c->target->arch == PIR_ARCH_LOONGARCH64)
                                    ? (f_c <= 4095u) : (sk >= -2048 && sk <= 2047);
                        if (fits) {
                            int64_t enc = (c->target && c->target->arch == PIR_ARCH_LOONGARCH64)
                                          ? (int64_t)f_c : sk;
                            emit(c, minst_make_3(MI_RV32_ANDI, 8u, loc,
                                mop_vreg_def(dst), mop_vreg_use(inv_m), mop_imm(enc)));
                            return;
                        }
                    }
                    MVReg fv = mat_op(c, &inst->operands[2], loc);
                    emit(c, minst_make_3(MI_RV32_AND, 8u, loc,
                        mop_vreg_def(dst), mop_vreg_use(fv), mop_vreg_use(inv_m)));
                    return;
                }

                /* Pattern C: general branchless GP select: fv ^ ((tv ^ fv) & mask) (4 insns, 0 mispredicts!) */
                MVReg tv = mat_op(c, &inst->operands[1], loc);
                MVReg fv = mat_op(c, &inst->operands[2], loc);
                MVReg diff = new_gp(c), masked = new_gp(c);
                emit(c, minst_make_3(MI_RV32_XOR, 8u, loc,
                    mop_vreg_def(diff), mop_vreg_use(tv), mop_vreg_use(fv)));
                emit(c, minst_make_3(MI_RV32_AND, 8u, loc,
                    mop_vreg_def(masked), mop_vreg_use(diff), mop_vreg_use(mask)));
                emit(c, minst_make_3(MI_RV32_XOR, 8u, loc,
                    mop_vreg_def(dst), mop_vreg_use(fv), mop_vreg_use(masked)));
                return;
            }
            MVReg cond = mat_ext(c, &inst->operands[0], 1u, false, loc);
            MVReg tv   = mat_op(c, &inst->operands[1], loc);
            MVReg fv   = mat_op(c, &inst->operands[2], loc);
            emit_select(c, dst, cond, tv, fv, true, w, loc);
            return;
        }

        case PIR_OP_FENCE: {
            if (inst->order != PIR_ORDER_RELAXED) {
                MInst f = minst_make(MI_RV32_FENCE, 8u, loc);
                f.aux_id = (uint32_t)inst->order;
                emit(c, f);
            }
            return;
        }

        case PIR_OP_ATOMIC_LOAD: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg ptr = mat_op(c, &inst->operands[0], loc);
            uint8_t w = rv64_val_width(inst->ty);
            if (inst->order == PIR_ORDER_SEQ_CST) {
                MInst f0 = minst_make(MI_RV32_FENCE, 8u, loc);
                f0.aux_id = (uint32_t)PIR_ORDER_SEQ_CST;
                emit(c, f0);
            }
            MInst ld = minst_make_3(MI_RV32_LD, w, loc, mop_vreg_def(dst), mop_vreg_use(ptr), mop_imm(0));
            ld.is_signed = (w == 4u);
            emit(c, ld);
            if (inst->order == PIR_ORDER_ACQUIRE || inst->order == PIR_ORDER_SEQ_CST) {
                MInst f1 = minst_make(MI_RV32_FENCE, 8u, loc);
                f1.aux_id = (uint32_t)PIR_ORDER_ACQUIRE;
                emit(c, f1);
            }
            return;
        }

        case PIR_OP_ATOMIC_STORE: {
            MVReg val = mat_op(c, &inst->operands[0], loc);
            MVReg ptr = mat_op(c, &inst->operands[1], loc);
            uint8_t w = rv64_val_width(inst->ty);
            if (inst->order == PIR_ORDER_RELEASE || inst->order == PIR_ORDER_SEQ_CST) {
                MInst f0 = minst_make(MI_RV32_FENCE, 8u, loc);
                f0.aux_id = (uint32_t)PIR_ORDER_RELEASE;
                emit(c, f0);
            }
            emit(c, minst_make_3(MI_RV32_ST, w, loc, mop_vreg_use(val), mop_vreg_use(ptr), mop_imm(0)));
            if (inst->order == PIR_ORDER_SEQ_CST) {
                MInst f1 = minst_make(MI_RV32_FENCE, 8u, loc);
                f1.aux_id = (uint32_t)PIR_ORDER_SEQ_CST;
                emit(c, f1);
            }
            return;
        }

        case PIR_OP_ATOMIC_RMW: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg ptr = mat_op(c, &inst->operands[0], loc);
            MVReg val = mat_op(c, &inst->operands[1], loc);

            MVReg p_dst = new_gp(c); c->mf->vregs.data[p_dst].fixed_preg = RV32_A0;
            MVReg p_ptr = new_gp(c); c->mf->vregs.data[p_ptr].fixed_preg = RV32_A1;
            MVReg p_val = new_gp(c); c->mf->vregs.data[p_val].fixed_preg = RV32_A2;
            MPCopyEntry ents[2];
            ents[0].dst = p_ptr; ents[0].src_is_imm = false; ents[0].src = ptr; ents[0].rclass = MREG_CLASS_GP; ents[0].byte_size = 8u;
            ents[1].dst = p_val; ents[1].src_is_imm = false; ents[1].src = val; ents[1].rclass = MREG_CLASS_GP; ents[1].byte_size = 8u;
            uint32_t pid = mfunc_add_pcopy(c->mf, ents, 2u);
            MInst pc = minst_make(MI_PCOPY, 8u, loc); pc.aux_id = pid; emit(c, pc);

            MInst ar = minst_make_3(MI_RV32_ATOMIC_RMW, rv64_val_width(inst->ty), loc,
                mop_vreg_def_ec(p_dst), mop_vreg_use(p_ptr), mop_vreg_use(p_val));
            ar.aux_id   = (uint32_t)inst->rmw_op;
            emit(c, ar);
            emit_copy(c, dst, p_dst, 8u, loc);
            return;
        }

        case PIR_OP_ATOMIC_CMPXCHG: {
            MVReg d_old = c->val_vreg[inst->results[0]];
            MVReg d_ok  = c->val_vreg[inst->results[1]];
            uint8_t w   = rv64_val_width(inst->ty);
            MVReg ptr   = mat_op(c, &inst->operands[0], loc);
            MVReg exp   = (w == 4u) ? mat_ext(c, &inst->operands[1], 4u, true, loc)
                                    : mat_ext(c, &inst->operands[1], w, false, loc);
            MVReg des   = mat_op(c, &inst->operands[2], loc);

            MVReg p_old = new_gp(c); c->mf->vregs.data[p_old].fixed_preg = RV32_A0;
            MVReg p_ok  = new_gp(c); c->mf->vregs.data[p_ok].fixed_preg  = RV32_A1;
            MVReg p_ptr = new_gp(c); c->mf->vregs.data[p_ptr].fixed_preg = RV32_A2;
            MVReg p_exp = new_gp(c); c->mf->vregs.data[p_exp].fixed_preg = RV32_A3;
            MVReg p_des = new_gp(c); c->mf->vregs.data[p_des].fixed_preg = RV32_A4;
            MPCopyEntry ents[3];
            ents[0].dst = p_ptr; ents[0].src_is_imm = false; ents[0].src = ptr; ents[0].rclass = MREG_CLASS_GP; ents[0].byte_size = 8u;
            ents[1].dst = p_exp; ents[1].src_is_imm = false; ents[1].src = exp; ents[1].rclass = MREG_CLASS_GP; ents[1].byte_size = 8u;
            ents[2].dst = p_des; ents[2].src_is_imm = false; ents[2].src = des; ents[2].rclass = MREG_CLASS_GP; ents[2].byte_size = 8u;
            uint32_t pid = mfunc_add_pcopy(c->mf, ents, 3u);
            MInst pc = minst_make(MI_PCOPY, 8u, loc); pc.aux_id = pid; emit(c, pc);

            MInst ac = minst_make(MI_RV32_ATOMIC_CAS, w, loc);
            ac.op_count = 5u;
            ac.ops[0] = mop_vreg_def_ec(p_old);
            ac.ops[1] = mop_vreg_def_ec(p_ok);
            ac.ops[2] = mop_vreg_use(p_ptr);
            ac.ops[3] = mop_vreg_use(p_exp);
            ac.ops[4] = mop_vreg_use(p_des);
            emit(c, ac);
            emit_copy(c, d_old, p_old, 8u, loc);
            emit_copy(c, d_ok,  p_ok,  8u, loc);
            return;
        }

        case PIR_OP_CALL:
        case PIR_OP_CALL_INDIRECT:
            isel_call(c, inst, loc);
            return;

        case PIR_OP_JMP: {
            emit_branch_pcopy(c, &inst->targets[0], loc);
            uint32_t dst_mb = c->blk_map[inst->targets[0].target];
            emit(c, minst_make_1(MI_RV32_J, 8u, loc, mop_block(dst_mb)));
            mfunc_add_edge(c->mf, c->cur_mblk, dst_mb);
            return;
        }

        case PIR_OP_BR: {
            uint32_t t_mb = resolve_edge_target(c, &inst->targets[0], loc);
            uint32_t f_mb = resolve_edge_target(c, &inst->targets[1], loc);

            if (c->is_fusion_root && c->is_fusion_root[iid] && inst->operands[0].kind == PIR_OPER_VAL) {
                PirValueId bcv = rv64_peel_copy(c, inst->operands[0].u.val);
                PirInstId ciid = c->val_def_inst[bcv];
                const PirInst *cmp = &c->fn->insts.data[ciid];
                bool br_inv = false;
                if (c->is_fusion_root[iid] == 3u && cmp->operands[0].kind == PIR_OPER_VAL) {
                    ciid = c->val_def_inst[rv64_peel_copy(c, cmp->operands[0].u.val)];
                    cmp  = &c->fn->insts.data[ciid];
                    br_inv = true;
                }
                if (cmp->op >= PIR_OP_CMP_EQ && cmp->op <= PIR_OP_CMP_GE_U) {
                    uint8_t w = rv64_val_width(cmp->ty);
                    const PirOperand *lhs_op = NULL, *rhs_op = NULL;
                    bool ext_s_l = false, ext_s_r = false;
                    rv64_cmp_resolve_operands(c, cmp, &lhs_op, &rhs_op, &ext_s_l, &ext_s_r);
                    MCond cc = pir_isel_icmp_to_mcond(cmp->op);
                    if (br_inv) cc = pir_asm_invert_cond(cc);
                    MOperand lo = rv64_op_is_zero_int(lhs_op)
                                  ? mop_preg_use(RV32_ZERO)
                                  : mop_vreg_use(mat_ext(c, lhs_op, w, ext_s_l, loc));
                    MOperand ro = rv64_op_is_zero_int(rhs_op)
                                  ? mop_preg_use(RV32_ZERO)
                                  : mop_vreg_use(mat_ext(c, rhs_op, w, ext_s_r, loc));
                    emit(c, minst_make_4(MI_RV32_BCC, 8u, loc,
                        lo, ro, mop_cond(cc), mop_block(t_mb)));
                    emit(c, minst_make_1(MI_RV32_J, 8u, loc, mop_block(f_mb)));
                    mfunc_add_edge(c->mf, c->cur_mblk, t_mb);
                    mfunc_add_edge(c->mf, c->cur_mblk, f_mb);
                    return;
                }
                if (cmp->op >= PIR_OP_ADD_OVF_S && cmp->op <= PIR_OP_MUL_OVF_U) {
                    MVReg dv = (cmp->results[0] != PIR_INVALID_ID)
                               ? c->val_vreg[cmp->results[0]]
                               : new_gp(c);
                    rv64_emit_ovf_core(c, cmp, dv, 0u, true, t_mb, f_mb, loc);
                    return;
                }
                if (cmp->op >= PIR_OP_FCMP_OEQ && cmp->op <= PIR_OP_FCMP_UGE) {
                    uint8_t fw = rv64_val_width(cmp->ty);
                    MVReg a = mat_op(c, &cmp->operands[0], loc);
                    MVReg b = mat_op(c, &cmp->operands[1], loc);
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
                    emit(c, minst_make_4(MI_RV32_BCC, 8u, loc,
                        mop_vreg_use(tmp), mop_preg_use(RV32_ZERO),
                        mop_cond(invert ? MCOND_EQ : MCOND_NE), mop_block(t_mb)));
                    emit(c, minst_make_1(MI_RV32_J, 8u, loc, mop_block(f_mb)));
                    mfunc_add_edge(c->mf, c->cur_mblk, t_mb);
                    mfunc_add_edge(c->mf, c->cur_mblk, f_mb);
                    return;
                }
            }

            PirValueId bcv_u = (inst->operands[0].kind == PIR_OPER_VAL)
                               ? rv64_peel_copy(c, inst->operands[0].u.val) : PIR_INVALID_ID;
            bool br_c_inv = (bcv_u != PIR_INVALID_ID &&
                             c->cmp_inverted &&
                             c->val_def_inst[bcv_u] != PIR_INVALID_ID &&
                             c->cmp_inverted[c->val_def_inst[bcv_u]] != 0u);
            MVReg cond = ((rv64_op_ext_mask(c, &inst->operands[0]) & RV64_EXT_BOOL) != 0u)
                         ? mat_op(c, &inst->operands[0], loc)
                         : mat_ext(c, &inst->operands[0], 1u, false, loc);
            emit(c, minst_make_4(MI_RV32_BCC, 8u, loc,
                mop_vreg_use(cond), mop_preg_use(RV32_ZERO),
                mop_cond(br_c_inv ? MCOND_EQ : MCOND_NE), mop_block(t_mb)));

            emit(c, minst_make_1(MI_RV32_J, 8u, loc, mop_block(f_mb)));

            mfunc_add_edge(c->mf, c->cur_mblk, t_mb);
            mfunc_add_edge(c->mf, c->cur_mblk, f_mb);
            return;
        }

        case PIR_OP_SWITCH: {
            uint8_t w = rv64_val_width(inst->ty);
            MVReg val = mat_ext(c, &inst->operands[0], w, true, loc);
            uint32_t nc = inst->switch_case_count;
            uint32_t def_mb = resolve_edge_target(c, &inst->targets[0], loc);

            PirSwitchPlan plan = pir_target_plan_switch(c->target, inst);
            if (plan.use_jtable) {
                uint32_t *cmblks = (uint32_t *)malloc((size_t)nc * sizeof(uint32_t));
                if (!cmblks) abort();
                for (uint32_t k = 0u; k < nc; ++k) {
                    cmblks[k] = resolve_edge_target(c, &inst->switch_cases[k].target, loc);
                }
                uint32_t jtid = pir_isel_build_jtable(c->mf, inst, &plan, def_mb, cmblks);
                free(cmblks);
                MVReg idx = val;
                if (plan.min_val != 0) {
                    idx = new_gp(c);
                    if (plan.min_val >= -2047 && plan.min_val <= 2048) {
                        emit(c, minst_make_3(MI_RV32_ADDI, 8u, loc,
                            mop_vreg_def(idx), mop_vreg_use(val), mop_imm(-plan.min_val)));
                    } else {
                        MVReg mv_r = new_gp(c); emit_li(c, mv_r, (uint64_t)plan.min_val, loc);
                        emit(c, minst_make_3(MI_RV32_SUB, 8u, loc,
                            mop_vreg_def(idx), mop_vreg_use(val), mop_vreg_use(mv_r)));
                    }
                }
                emit(c, minst_make_3(MI_RV32_SWITCH_TBL, 8u, loc,
                    mop_vreg_use(idx), mop_jtable(jtid), mop_block(def_mb)));
                mfunc_add_edge(c->mf, c->cur_mblk, def_mb);
                const MJTable *jt = &c->mf->jtables.data[jtid];
                for (uint32_t s = 0u; s < jt->num_entries; ++s) {
                    if (jt->targets[s] != def_mb) mfunc_add_edge(c->mf, c->cur_mblk, jt->targets[s]);
                }
            } else {
                for (uint32_t k = 0u; k < nc; ++k) {
                    uint64_t cv = (uint64_t)pir_isel_switch_case_s64(&inst->switch_cases[k], inst->ty);
                    uint32_t tgt = resolve_edge_target(c, &inst->switch_cases[k].target, loc);
                    if (cv == 0u) {
                        emit(c, minst_make_4(MI_RV32_BCC, 8u, loc,
                            mop_vreg_use(val), mop_preg_use(RV32_ZERO), mop_cond(MCOND_EQ), mop_block(tgt)));
                    } else {
                        MVReg kv = new_gp(c); emit_li(c, kv, cv, loc);
                        emit(c, minst_make_4(MI_RV32_BCC, 8u, loc,
                            mop_vreg_use(val), mop_vreg_use(kv), mop_cond(MCOND_EQ), mop_block(tgt)));
                    }
                    mfunc_add_edge(c->mf, c->cur_mblk, tgt);
                }
                emit(c, minst_make_1(MI_RV32_J, 8u, loc, mop_block(def_mb)));
                mfunc_add_edge(c->mf, c->cur_mblk, def_mb);
            }
            return;
        }

        case PIR_OP_RET: {
            if (inst->operand_count >= 1u) {
                uint32_t nret = inst->operand_count;
                MVReg rvs[8];
                MPReg rregs[8];
                uint8_t rws[8];
                uint32_t ncpy = 0u;
                uint32_t g_idx = 0u, f_idx = 0u;
                for (uint32_t k = 0u; k < nret && ncpy < 8u; ++k) {
                    PirType rty = pir_fn_ret_type(c->fn, k);
                    if (rty.kind == PIR_TYPE_VECTOR) {
                        c->mf->has_vec = true;
                        MVecArr arr = pir_isel_vec_to_arr(rty.u.vec);
                        uint8_t vb = pir_isel_vec_arr_mem_bytes(arr);
                        MVReg vv = mat_op(c, &inst->operands[k], loc);
                        if (vb > 16u) {
                            rvs[ncpy]   = vv;
                            rregs[ncpy] = RV32_FP(10u + f_idx++);
                            rws[ncpy]   = vb;
                            ncpy++;
                        } else {
                            MVReg lo = new_gp(c);
                            MInst tg0 = minst_make_3(MI_VEC_TO_GP, vb, loc,
                                mop_vreg_def(lo), mop_vreg_use(vv), mop_imm(0));
                            tg0.arr = arr;
                            emit(c, tg0);
                            rvs[ncpy]   = lo;
                            rregs[ncpy] = RV32_GP(10u + g_idx++);
                            rws[ncpy]   = 8u;
                            ncpy++;
                            if (vb == 16u && ncpy < 8u) {
                                MVReg hi = new_gp(c);
                                MInst tg1 = minst_make_3(MI_VEC_TO_GP, 16u, loc,
                                    mop_vreg_def(hi), mop_vreg_use(vv), mop_imm(1));
                                tg1.arr = arr;
                                emit(c, tg1);
                                rvs[ncpy]   = hi;
                                rregs[ncpy] = RV32_GP(10u + g_idx++);
                                rws[ncpy]   = 8u;
                                ncpy++;
                            }
                        }
                    } else if (pir_isel_is_fp_type(rty)) {
                        uint8_t rw = rv64_val_width(rty);
                        rvs[ncpy]   = mat_op(c, &inst->operands[k], loc);
                        rregs[ncpy] = RV32_FP(10u + f_idx++);
                        rws[ncpy]   = rw;
                        ncpy++;
                    } else {
                        uint8_t rw = rv64_val_width(rty);
                        bool sext = (nret == 1u)
                                    ? (((rw == 4u) && ((c->fn->attrs & PIR_FATTR_RET_ZEROEXT) == 0u)) ||
                                       ((c->fn->attrs & PIR_FATTR_RET_SIGNEXT) != 0u))
                                    : (rw == 4u);
                        rvs[ncpy]   = mat_ext(c, &inst->operands[k], rw, sext, loc);
                        rregs[ncpy] = RV32_GP(10u + g_idx++);
                        rws[ncpy]   = 8u;
                        ncpy++;
                    }
                }
                for (uint32_t k = 0u; k < ncpy; ++k) {
                    emit(c, minst_make_2(MI_COPY, rws[k], loc, mop_preg_def(rregs[k]), mop_vreg_use(rvs[k])));
                }
            }
            emit(c, minst_make(MI_RV32_RET, 8u, loc));
            return;
        }

        case PIR_OP_DBG_DECLARE: {
            if (inst->dbg_var == PIR_INVALID_ID || inst->operand_count < 1u) return;
            const PirOperand *op0 = &inst->operands[0];
            if (op0->kind != PIR_OPER_VAL || op0->u.val >= c->fn->values.len) return;
            PirValueId v = op0->u.val;
            MVarBinding b;
            memset(&b, 0, sizeof(b));
            b.dbg_var    = inst->dbg_var;
            b.vreg       = MVREG_NONE;
            b.exprs      = inst->dbg_expr;
            b.expr_count = inst->dbg_expr_count;
            PirInstId diid = c->val_def_inst ? c->val_def_inst[v] : c->fn->values.data[v].def_inst;
            if (diid != PIR_INVALID_ID && diid < c->fn->insts.len) {
                const PirInst *di = &c->fn->insts.data[diid];
                if (di->op == PIR_OP_ALLOCA_PTR && c->alloca_slot &&
                    c->alloca_slot[diid] != UINT32_MAX) {
                    b.kind    = MVAR_LOC_SLOT;
                    b.slot_id = c->alloca_slot[diid];
                    b.disp    = 0;
                } else if (di->op == PIR_OP_PTR_ADD && di->operand_count >= 2u &&
                           di->operands[0].kind == PIR_OPER_VAL &&
                           di->operands[0].u.val < c->fn->values.len &&
                           di->operands[1].kind == PIR_OPER_IMM_INT) {
                    PirInstId biid = c->val_def_inst
                                     ? c->val_def_inst[di->operands[0].u.val]
                                     : c->fn->values.data[di->operands[0].u.val].def_inst;
                    if (biid != PIR_INVALID_ID && biid < c->fn->insts.len &&
                        c->fn->insts.data[biid].op == PIR_OP_ALLOCA_PTR &&
                        c->alloca_slot && c->alloca_slot[biid] != UINT32_MAX) {
                        uint8_t iw = rv64_val_width(di->ty);
                        uint64_t raw = pir_isel_eval_imm_u64(&di->operands[1]);
                        b.kind    = MVAR_LOC_SLOT;
                        b.slot_id = c->alloca_slot[biid];
                        b.disp    = (iw == 4u) ? (int64_t)(int32_t)(uint32_t)raw : (int64_t)raw;
                    }
                }
            }
            if (b.kind == MVAR_LOC_NONE && c->val_vreg && c->val_vreg[v] != MVREG_NONE) {
                b.kind     = MVAR_LOC_VREG;
                b.vreg     = c->val_vreg[v];
                b.is_deref = true;
            }
            if (b.kind != MVAR_LOC_NONE) {
                mfunc_add_dbg_var(c->mf, b);
            }
            return;
        }

        case PIR_OP_DBG_VALUE: {
            if (inst->dbg_var == PIR_INVALID_ID || inst->operand_count < 1u) return;
            const PirOperand *op0 = &inst->operands[0];
            MVarBinding b;
            memset(&b, 0, sizeof(b));
            b.dbg_var    = inst->dbg_var;
            b.vreg       = MVREG_NONE;
            b.exprs      = inst->dbg_expr;
            b.expr_count = inst->dbg_expr_count;
            if (op0->kind == PIR_OPER_VAL) {
                if (op0->u.val >= c->fn->values.len) return;
                PirValueId v = op0->u.val;
                PirInstId diid = c->val_def_inst ? c->val_def_inst[v] : c->fn->values.data[v].def_inst;
                if (diid != PIR_INVALID_ID && diid < c->fn->insts.len &&
                    c->fn->insts.data[diid].op == PIR_OP_CONST &&
                    c->fn->insts.data[diid].operand_count >= 1u &&
                    c->fn->insts.data[diid].operands[0].kind == PIR_OPER_IMM_INT) {
                    b.kind = MVAR_LOC_IMM;
                    b.imm  = (int64_t)pir_isel_eval_imm_u64(&c->fn->insts.data[diid].operands[0]);
                    mfunc_add_dbg_var(c->mf, b);
                } else if (c->val_vreg && c->val_vreg[v] != MVREG_NONE) {
                    b.kind = MVAR_LOC_VREG;
                    b.vreg = c->val_vreg[v];
                    mfunc_add_dbg_var(c->mf, b);
                }
            } else if (op0->kind == PIR_OPER_IMM_INT) {
                b.kind = MVAR_LOC_IMM;
                b.imm  = (int64_t)pir_isel_eval_imm_u64(op0);
                mfunc_add_dbg_var(c->mf, b);
            }
            return;
        }

        case PIR_OP_TRAP:
        case PIR_OP_UNREACHABLE:
            emit(c, minst_make(MI_RV32_UNIMP, 8u, loc));
            return;

        case PIR_OP_ADD_OVF_S: case PIR_OP_ADD_OVF_U:
        case PIR_OP_SUB_OVF_S: case PIR_OP_SUB_OVF_U:
        case PIR_OP_MUL_OVF_S: case PIR_OP_MUL_OVF_U: {
            MVReg dv = (inst->results[0] != PIR_INVALID_ID) ? c->val_vreg[inst->results[0]] : new_gp(c);
            MVReg dov = (inst->results[1] != PIR_INVALID_ID) ? c->val_vreg[inst->results[1]] : new_gp(c);
            rv64_emit_ovf_core(c, inst, dv, dov, false, 0u, 0u, loc);
            return;
        }

        case PIR_OP_ADD_CARRY: case PIR_OP_SUB_BORROW:
        case PIR_OP_CLZ: case PIR_OP_CTZ: case PIR_OP_POPCNT: case PIR_OP_BSWAP:
        case PIR_OP_SPLAT: case PIR_OP_EXTRACT: case PIR_OP_INSERT: case PIR_OP_SHUFFLE:
        case PIR_OP_ICVT_S: case PIR_OP_ICVT_U:
        case PIR_OP_ALLOCA: case PIR_OP_FIELD_PTR: case PIR_OP_ELEM_PTR:
        case PIR_OP_MEMCPY: case PIR_OP_MEMMOVE: case PIR_OP_MEMSET:
        case PIR_OP_VA_COPY: case PIR_OP_VA_ARG: case PIR_OP_VA_ARG_BUF:
        case PIR_OP_INVOKE: case PIR_OP_INVOKE_INDIRECT: case PIR_OP_TRAP_IF: case PIR_OP_TAILCALL: case PIR_OP_TAILCALL_INDIRECT:
        case PIR_OP_NEG: case PIR_OP_NOT: case PIR_OP_ABS:
        case PIR_OP_MIN_S: case PIR_OP_MIN_U: case PIR_OP_MAX_S: case PIR_OP_MAX_U:
        case PIR_OP_ROTL:
        case PIR_OP_ROTR: {
            if (c->target->arch == PIR_ARCH_LOONGARCH64) {
                MVReg dst = c->val_vreg[inst->results[0]];
                uint8_t w = rv64_val_width(inst->ty);
                if (w == 4u || w == 8u) {
                    uint32_t bits = (uint32_t)w * 8u;
                    bool is_rotl = (inst->op == PIR_OP_ROTL);
                    MVReg lhs = mat_op(c, &inst->operands[0], loc);
                    if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                        uint32_t k  = (uint32_t)pir_isel_eval_imm_u64(&inst->operands[1]) & (bits - 1u);
                        uint32_t rk = is_rotl ? ((bits - k) & (bits - 1u)) : k;
                        if (rk == 0u && w == 8u) {
                            emit_copy(c, dst, lhs, 8u, loc);
                        } else {
                            MInst rot = minst_make_3(MI_RV32_SRLI, w, loc,
                                mop_vreg_def(dst), mop_vreg_use(lhs), mop_imm((int64_t)rk));
                            rot.aux_id = 1u; /* LoongArch64 rotri.w / rotri.d */
                            emit(c, rot);
                        }
                    } else {
                        MVReg rhs = mat_op(c, &inst->operands[1], loc);
                        MVReg cnt = rhs;
                        if (is_rotl) {
                            cnt = new_gp(c);
                            emit(c, minst_make_3(MI_RV32_SUB, w, loc,
                                mop_vreg_def(cnt), mop_preg_use(RV32_ZERO), mop_vreg_use(rhs)));
                        }
                        MInst rot = minst_make_3(MI_RV32_SRL, w, loc,
                            mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(cnt));
                        rot.aux_id = 1u; /* LoongArch64 rotr.w / rotr.d */
                        emit(c, rot);
                    }
                    return;
                }
            }
            pir_diag_error(c->diag, inst->src_line, 0u,
                           "RV64 ISel: unsupported LIR opcode %u", (unsigned)inst->op);
            c->ok = false;
            return;
        }

        case PIR_OP_FMA: {
            if (c->target && c->target->arch == PIR_ARCH_RV64) {
                MVReg dst = c->val_vreg[inst->results[0]];
                uint8_t w = rv64_val_width(inst->ty);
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
                           "RV64 ISel: unsupported LIR opcode %u", (unsigned)inst->op);
            c->ok = false;
            return;
        }

        case PIR_OP_ADD_SAT_S: case PIR_OP_ADD_SAT_U: case PIR_OP_SUB_SAT_S: case PIR_OP_SUB_SAT_U:
        case PIR_OP_BITREV:
        case PIR_OP_FMIN: case PIR_OP_FMAX:
        case PIR_OP_FLOOR: case PIR_OP_CEIL: case PIR_OP_FTRUNC: case PIR_OP_ROUND:
        case PIR_OP_RESUME:
            pir_diag_error(c->diag, inst->src_line, 0u,
                           "RV64 ISel: unsupported LIR opcode %u", (unsigned)inst->op);
            c->ok = false;
            return;
    }
}

/* =========================================================================
 * RV64 Counted-Loop LSR (Pointer IV Promotion & End-Pointer Conversion)
 * ========================================================================= */

static bool rv64_mblk_is_copy_tramp(const MBlock *blk, uint32_t target_blk) {
    if (blk->insts.len == 0u) return false;
    for (uint32_t i = 0u; i + 1u < blk->insts.len; ++i) {
        MOpcode op = blk->insts.data[i].op;
        if (op != MI_NOP && op != MI_PCOPY && op != MI_COPY) return false;
    }
    const MInst *last = &blk->insts.data[blk->insts.len - 1u];
    return last->op == MI_RV32_J && last->op_count >= 1u &&
           last->ops[0].kind == MOP_BLOCK && last->ops[0].u.block_id == target_blk;
}

static bool rv64_vreg_in_block_uses(const MFunc *mf, uint32_t bid, MVReg v, uint32_t skip_idx,
                                    bool check_pcopy) {
    const MBlock *blk = &mf->blocks.data[bid];
    for (uint32_t i = 0u; i < blk->insts.len; ++i) {
        if (i == skip_idx) continue;
        const MInst *ins = &blk->insts.data[i];
        if (ins->op == MI_NOP) continue;
        if (ins->op == MI_PCOPY) {
            if (!check_pcopy) continue;
            const MPCopyBundle *pb = &mf->pcopies.data[ins->aux_id];
            for (uint32_t e = 0u; e < pb->count; ++e) {
                if (!pb->entries[e].src_is_imm && pb->entries[e].src == v) return true;
            }
            continue;
        }
        for (uint32_t k = 0u; k < ins->op_count; ++k) {
            if (ins->ops[k].kind == MOP_VREG && ins->ops[k].is_use && ins->ops[k].u.vreg == v) {
                return true;
            }
        }
    }
    return false;
}

static bool rv64_vreg_used_in_latch(const MFunc *mf, uint32_t latch, MVReg v,
                                    MVReg excl_pcopy_dst) {
    const MBlock *blk = &mf->blocks.data[latch];
    for (uint32_t i = 0u; i < blk->insts.len; ++i) {
        const MInst *ins = &blk->insts.data[i];
        if (ins->op == MI_NOP) continue;
        if (ins->op == MI_PCOPY) {
            const MPCopyBundle *pb = &mf->pcopies.data[ins->aux_id];
            for (uint32_t e = 0u; e < pb->count; ++e) {
                if (excl_pcopy_dst != MVREG_NONE && pb->entries[e].dst == excl_pcopy_dst) continue;
                if (!pb->entries[e].src_is_imm && pb->entries[e].src == v) return true;
            }
            continue;
        }
        for (uint32_t k = 0u; k < ins->op_count; ++k) {
            if (ins->ops[k].kind == MOP_VREG && ins->ops[k].is_use && ins->ops[k].u.vreg == v) {
                return true;
            }
        }
    }
    return false;
}

static bool rv64_vreg_used_outside(const MFunc *mf, MVReg v, uint32_t b1, uint32_t b2) {
    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        if (b == b1 || b == b2) continue;
        if (rv64_vreg_in_block_uses(mf, b, v, UINT32_MAX, true)) return true;
    }
    return false;
}

static bool rv64_is_zero_vreg(const MFunc *mf, MVReg v, const uint32_t *def_cnt) {
    if (v >= mf->vregs.len || def_cnt[v] != 1u) return false;
    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t i = 0u; i < blk->insts.len; ++i) {
            const MInst *ins = &blk->insts.data[i];
            if (ins->op == MI_RV32_LI && ins->op_count >= 2u &&
                ins->ops[0].kind == MOP_VREG && ins->ops[0].u.vreg == v &&
                ins->ops[1].kind == MOP_IMM) {
                return ins->ops[1].u.imm == 0;
            }
        }
    }
    return false;
}

static bool rv64_get_pos_const_vreg(const MFunc *mf, MVReg v, const uint32_t *def_cnt,
                                    int64_t *out_val) {
    if (v >= mf->vregs.len || def_cnt[v] != 1u) return false;
    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t i = 0u; i < blk->insts.len; ++i) {
            const MInst *ins = &blk->insts.data[i];
            if (ins->op == MI_RV32_LI && ins->op_count >= 2u &&
                ins->ops[0].kind == MOP_VREG && ins->ops[0].u.vreg == v &&
                ins->ops[1].kind == MOP_IMM) {
                if (ins->ops[1].u.imm > 0 && ins->ops[1].u.imm <= INT32_MAX) {
                    if (out_val) *out_val = ins->ops[1].u.imm;
                    return true;
                }
                return false;
            }
        }
    }
    return false;
}

static bool rv64_is_pos_const_vreg(const MFunc *mf, MVReg v, const uint32_t *def_cnt) {
    return rv64_get_pos_const_vreg(mf, v, def_cnt, NULL);
}

static bool rv64_is_flag_le_zero(const MFunc *mf, MVReg flag, MVReg target,
                                 const uint32_t *def_cnt, bool allow_seqz) {
    if (flag >= mf->vregs.len || def_cnt[flag] != 1u) return false;
    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t i = 0u; i < blk->insts.len; ++i) {
            const MInst *ins = &blk->insts.data[i];
            if (ins->op == MI_RV32_SLTI && ins->op_count >= 3u &&
                ins->ops[0].kind == MOP_VREG && ins->ops[0].u.vreg == flag &&
                ins->ops[1].kind == MOP_VREG && ins->ops[1].u.vreg == target &&
                ins->ops[2].kind == MOP_IMM && ins->ops[2].u.imm == 1) {
                return true;
            }
            if (allow_seqz && ins->op == MI_RV32_SEQZ && ins->op_count >= 2u &&
                ins->ops[0].kind == MOP_VREG && ins->ops[0].u.vreg == flag &&
                ins->ops[1].kind == MOP_VREG && ins->ops[1].u.vreg == target) {
                return true;
            }
        }
    }
    return false;
}

static bool rv64_guard_proves_pos(const MFunc *mf, uint32_t pre_blk, MVReg limit,
                                  const uint32_t *def_cnt, bool limit_nonneg) {
    if (rv64_is_pos_const_vreg(mf, limit, def_cnt)) return true;
    uint32_t cur = pre_blk;
    for (uint32_t depth = 0u; depth < 3u; ++depth) {
        const MBlock *cb = &mf->blocks.data[cur];
        if (cb->preds.len != 1u) break;
        uint32_t gb_id = cb->preds.data[0];
        if (gb_id >= mf->blocks.len) break;
        const MBlock *gb = &mf->blocks.data[gb_id];
        if (gb->insts.len >= 2u) {
            const MInst *bcc = &gb->insts.data[gb->insts.len - 2u];
            const MInst *jmp = &gb->insts.data[gb->insts.len - 1u];
            if (bcc->op == MI_RV32_BCC && jmp->op == MI_RV32_J &&
                bcc->op_count >= 4u && jmp->op_count >= 1u) {
                MCond cc = bcc->ops[2].u.cond;
                uint32_t t_blk = bcc->ops[3].u.block_id;
                uint32_t f_blk = jmp->ops[0].u.block_id;
                bool a_is_lim  = (bcc->ops[0].kind == MOP_VREG && bcc->ops[0].u.vreg == limit);
                bool b_is_lim  = (bcc->ops[1].kind == MOP_VREG && bcc->ops[1].u.vreg == limit);
                bool a_is_zero = (bcc->ops[0].kind == MOP_PREG && bcc->ops[0].u.preg == RV32_ZERO) ||
                                 (bcc->ops[0].kind == MOP_VREG && rv64_is_zero_vreg(mf, bcc->ops[0].u.vreg, def_cnt));
                bool b_is_zero = (bcc->ops[1].kind == MOP_PREG && bcc->ops[1].u.preg == RV32_ZERO) ||
                                 (bcc->ops[1].kind == MOP_VREG && rv64_is_zero_vreg(mf, bcc->ops[1].u.vreg, def_cnt));
                /* zero >= limit -> exit (so cur == f_blk proves limit > 0) */
                if (a_is_zero && b_is_lim && cc == MCOND_GE && f_blk == cur && t_blk != cur) return true;
                if (a_is_zero && b_is_lim && cc == MCOND_LT && t_blk == cur && f_blk != cur) return true;
                /* limit <= zero -> exit (so cur == f_blk proves limit > 0) */
                if (a_is_lim && b_is_zero && cc == MCOND_LE && f_blk == cur && t_blk != cur) return true;
                if (a_is_lim && b_is_zero && cc == MCOND_GT && t_blk == cur && f_blk != cur) return true;
                /* limit == 0 -> exit (when limit_nonneg, proves limit >= 1) */
                if (limit_nonneg && ((a_is_lim && b_is_zero) || (a_is_zero && b_is_lim))) {
                    if (cc == MCOND_EQ && f_blk == cur && t_blk != cur) return true;
                    if (cc == MCOND_NE && t_blk == cur && f_blk != cur) return true;
                }
                /* flag = (limit < 1) or (limit == 0 when limit_nonneg); bne flag, zero, exit */
                if (bcc->ops[0].kind == MOP_VREG && b_is_zero &&
                    rv64_is_flag_le_zero(mf, bcc->ops[0].u.vreg, limit, def_cnt, limit_nonneg)) {
                    if (cc == MCOND_NE && f_blk == cur && t_blk != cur) return true;
                    if (cc == MCOND_EQ && t_blk == cur && f_blk != cur) return true;
                }
            }
        }
        cur = gb_id;
    }
    return false;
}

static uint32_t rv64_find_def_in_blk(const MBlock *blk, MVReg v, uint32_t limit_idx) {
    for (uint32_t k = 0u; k < limit_idx; ++k) {
        const MInst *d = &blk->insts.data[k];
        if (d->op != MI_NOP && d->op_count > 0u &&
            d->ops[0].kind == MOP_VREG && d->ops[0].is_def && d->ops[0].u.vreg == v) {
            return k;
        }
    }
    return UINT32_MAX;
}

static MVReg rv64_unwrap_copy_in_blk(const MBlock *blk, const uint32_t *def_cnt,
                                     uint32_t nv, MVReg v, uint32_t limit_idx) {
    for (uint32_t hop = 0u; hop < 4u; ++hop) {
        if (v >= nv || def_cnt[v] != 1u) break;
        uint32_t di = rv64_find_def_in_blk(blk, v, limit_idx);
        if (di == UINT32_MAX) break;
        const MInst *ins = &blk->insts.data[di];
        if (ins->op == MI_COPY && ins->op_count >= 2u && ins->ops[1].kind == MOP_VREG) {
            v = ins->ops[1].u.vreg;
            limit_idx = di;
        } else {
            break;
        }
    }
    return v;
}

static void rv64_insert_before_term(MBlock *blk, MInst ins) {
    uint32_t pos = blk->insts.len;
    while (pos > 0u) {
        MOpcode op = blk->insts.data[pos - 1u].op;
        if (op == MI_RV32_J || op == MI_PCOPY || op == MI_RV32_BCC) pos--;
        else break;
    }
    PIR_VEC_PUSH(&blk->insts, ins);
    for (uint32_t k = blk->insts.len - 1u; k > pos; --k) {
        blk->insts.data[k] = blk->insts.data[k - 1u];
    }
    blk->insts.data[pos] = ins;
}

static void rv64_insert_before_branch(MBlock *blk, MInst ins) {
    uint32_t pos = blk->insts.len;
    while (pos > 0u) {
        MOpcode op = blk->insts.data[pos - 1u].op;
        if (op == MI_RV32_J || op == MI_RV32_BCC) pos--;
        else break;
    }
    PIR_VEC_PUSH(&blk->insts, ins);
    for (uint32_t k = blk->insts.len - 1u; k > pos; --k) {
        blk->insts.data[k] = blk->insts.data[k - 1u];
    }
    blk->insts.data[pos] = ins;
}

static uint32_t rv64_find_term_pcopy(const MBlock *blk) {
    uint32_t i = blk->insts.len;
    while (i > 0u) {
        i--;
        MOpcode op = blk->insts.data[i].op;
        if (op == MI_NOP || op == MI_RV32_J) continue;
        if (op == MI_PCOPY) return i;
        break;
    }
    return UINT32_MAX;
}

static void rv64_append_pcopy(MFunc *mf, MBlock *blk, const MPCopyEntry *extra, uint32_t n_extra,
                              MVReg remove_dst, uint32_t loc) {
    uint32_t i = rv64_find_term_pcopy(blk);
    if (i != UINT32_MAX) {
        const MPCopyBundle *old_pb = &mf->pcopies.data[blk->insts.data[i].aux_id];
        uint32_t cap = old_pb->count + n_extra;
        MPCopyEntry *ents = (MPCopyEntry *)calloc(cap ? cap : 1u, sizeof(MPCopyEntry));
        if (!ents) abort();
        uint32_t cnt = 0u;
        for (uint32_t e = 0u; e < old_pb->count; ++e) {
            if (remove_dst != MVREG_NONE && old_pb->entries[e].dst == remove_dst) continue;
            ents[cnt++] = old_pb->entries[e];
        }
        for (uint32_t e = 0u; e < n_extra; ++e) ents[cnt++] = extra[e];
        if (cnt == 0u) {
            blk->insts.data[i].op = MI_NOP;
        } else {
            blk->insts.data[i].aux_id = mfunc_add_pcopy(mf, ents, cnt);
        }
        free(ents);
        return;
    }
    if (n_extra > 0u) {
        uint32_t pid = mfunc_add_pcopy(mf, extra, n_extra);
        MInst pc = minst_make(MI_PCOPY, 8u, loc);
        pc.aux_id = pid;
        rv64_insert_before_branch(blk, pc);
    }
}

static void rv64_dedup_pcopies(MFunc *mf) {
    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        MBlock *blk = &mf->blocks.data[b];
        for (uint32_t i = 0u; i < blk->insts.len; ++i) {
            if (blk->insts.data[i].op != MI_PCOPY) continue;
            const MPCopyBundle *old_pb = &mf->pcopies.data[blk->insts.data[i].aux_id];
            bool has_dup = false;
            for (uint32_t e = 0u; e < old_pb->count && !has_dup; ++e) {
                for (uint32_t f = 0u; f < e; ++f) {
                    if (old_pb->entries[e].dst == old_pb->entries[f].dst) {
                        has_dup = true;
                        break;
                    }
                }
            }
            if (!has_dup) continue;
            MPCopyEntry *ents = (MPCopyEntry *)calloc(old_pb->count ? old_pb->count : 1u, sizeof(MPCopyEntry));
            if (!ents) abort();
            uint32_t cnt = 0u;
            for (uint32_t e = 0u; e < old_pb->count; ++e) {
                bool dup = false;
                for (uint32_t f = 0u; f < cnt; ++f) {
                    if (ents[f].dst == old_pb->entries[e].dst) { dup = true; break; }
                }
                if (!dup) ents[cnt++] = old_pb->entries[e];
            }
            blk->insts.data[i].aux_id = mfunc_add_pcopy(mf, ents, cnt);
            free(ents);
        }
    }
}

static bool rv64_vreg_is_sext32_mir(const MFunc *mf, MVReg v, const uint8_t *vreg_sext32,
                                    uint32_t init_vregs, const uint32_t *def_cnt) {
    if (v < init_vregs && vreg_sext32[v]) return true;
    if (v >= mf->vregs.len || def_cnt[v] != 1u) return false;
    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t i = 0u; i < blk->insts.len; ++i) {
            const MInst *ins = &blk->insts.data[i];
            if (ins->op == MI_NOP || ins->op_count == 0u ||
                ins->ops[0].kind != MOP_VREG || !ins->ops[0].is_def || ins->ops[0].u.vreg != v) continue;
            switch ((unsigned)ins->op) {
                case MI_RV32_SRLI: case MI_RV32_SRAI:
                    return (ins->width == 4u) ||
                           ((ins->op == MI_RV32_SRAI || ins->aux_id == 0u) &&
                            ins->op_count >= 3u && ins->ops[2].kind == MOP_IMM && ins->ops[2].u.imm >= 33);
                case MI_RV32_ADD: case MI_RV32_ADDI: case MI_RV32_SUB: case MI_RV32_MUL:
                    return ins->width == 4u;
                case MI_RV32_LD:
                    return ins->width < 4u || (ins->width == 4u && ins->is_signed);
                case MI_RV32_LI:
                    return ins->ops[1].kind == MOP_IMM &&
                           ins->ops[1].u.imm >= INT32_MIN && ins->ops[1].u.imm <= INT32_MAX;
                case MI_COPY:
                    return ins->ops[1].kind == MOP_VREG &&
                           ins->ops[1].u.vreg < init_vregs && vreg_sext32[ins->ops[1].u.vreg];
                default:
                    return false;
            }
        }
    }
    return false;
}

static void rv64_opt_lsr(MFunc *mf, const uint8_t *vreg_sext32, const uint8_t *vreg_nonneg,
                         uint32_t init_vregs) {
    rv64_dedup_pcopies(mf);
    uint32_t nb = mf->blocks.len;
    if (nb < 2u) return;

    uint32_t *def_cnt         = NULL;
    uint32_t *use_blk         = NULL;
    uint32_t *def_in_loop_gen = NULL;
    uint32_t  def_cap         = 0u;
    uint32_t  cur_gen         = 0u;
    bool      def_cnt_dirty   = true;
    const uint32_t USE_BLK_NONE  = UINT32_MAX;
    const uint32_t USE_BLK_MULTI = UINT32_MAX - 1u;

    for (uint32_t h = 1u; h < nb; ++h) {
        MBlock *hb = &mf->blocks.data[h];
        if (hb->preds.len != 2u || hb->insts.len < 4u) continue;

        /* Identify Pre and Latch (single-pred copy trampoline back to h). */
        uint32_t pre = UINT32_MAX, latch = UINT32_MAX;
        for (uint32_t p = 0u; p < 2u; ++p) {
            uint32_t pid = hb->preds.data[p];
            if (pid >= nb) continue;
            const MBlock *pb = &mf->blocks.data[pid];
            if (pid != h && pb->preds.len == 1u && pb->preds.data[0] == h &&
                pb->succs.len == 1u && pb->succs.data[0] == h &&
                rv64_mblk_is_copy_tramp(pb, h)) {
                latch = pid;
            } else if (pid != h && pb->succs.len == 1u && pb->succs.data[0] == h) {
                const MInst *last = pb->insts.len > 0u ? &pb->insts.data[pb->insts.len - 1u] : NULL;
                if (last && last->op == MI_RV32_J && last->ops[0].u.block_id == h) {
                    pre = pid;
                }
            }
        }
        if (pre == UINT32_MAX || latch == UINT32_MAX) continue;

        /* Reject loops containing calls, switch tables, or atomics. */
        bool ok_body = true;
        for (uint32_t i = 0u; i < hb->insts.len; ++i) {
            MOpcode op = hb->insts.data[i].op;
            if (hb->insts.data[i].is_call || op == MI_RV32_SWITCH_TBL ||
                op == MI_RV32_ATOMIC_RMW || op == MI_RV32_ATOMIC_CAS) {
                ok_body = false;
                break;
            }
        }
        if (!ok_body) continue;

        /* Hoist constant strides of RVV strided loads/stores (vlse/vsse) into Pre (deduplicated). */
        if (mf->target && mf->target->arch == PIR_ARCH_RV64) {
            int64_t hoist_st[4];
            MVReg   hoist_vr[4];
            uint32_t nhoist = 0u;
            for (uint32_t i = 0u; i < hb->insts.len; ++i) {
                MInst *si = &hb->insts.data[i];
                if ((si->op != MI_VEC_LD && si->op != MI_VEC_ST) ||
                    si->op_count < 4u || si->ops[3].kind != MOP_IMM) {
                    continue;
                }
                int64_t sv = si->ops[3].u.imm;
                if (sv == 0) {
                    si->ops[3] = mop_preg_use(RV32_ZERO);
                    continue;
                }
                MVReg vr = MVREG_NONE;
                for (uint32_t k = 0u; k < nhoist; ++k) {
                    if (hoist_st[k] == sv) { vr = hoist_vr[k]; break; }
                }
                if (vr == MVREG_NONE && nhoist < 4u) {
                    vr = mfunc_new_vreg(mf, MREG_CLASS_GP, 8u);
                    rv64_insert_before_term(&mf->blocks.data[pre],
                        minst_make_2(MI_RV32_LI, 8u, si->loc_idx, mop_vreg_def(vr), mop_imm(sv)));
                    hoist_st[nhoist] = sv;
                    hoist_vr[nhoist] = vr;
                    nhoist++;
                    def_cnt_dirty = true;
                }
                if (vr != MVREG_NONE) {
                    si->ops[3] = mop_vreg_use(vr);
                }
            }
        }

        uint32_t nv = mf->vregs.len;
        if (nv + 1u > def_cap) {
            uint32_t ncap = nv + 1u + 32u;
            def_cnt         = (uint32_t *)realloc(def_cnt, (size_t)ncap * sizeof(uint32_t));
            use_blk         = (uint32_t *)realloc(use_blk, (size_t)ncap * sizeof(uint32_t));
            def_in_loop_gen = (uint32_t *)realloc(def_in_loop_gen, (size_t)ncap * sizeof(uint32_t));
            if (!def_cnt || !use_blk || !def_in_loop_gen) abort();
            memset(def_in_loop_gen, 0, (size_t)ncap * sizeof(uint32_t));
            def_cap       = ncap;
            cur_gen       = 0u;
            def_cnt_dirty = true;
        }
        if (def_cnt_dirty) {
            memset(def_cnt, 0, ((size_t)nv + 1u) * sizeof(uint32_t));
            for (uint32_t v = 0u; v <= nv; ++v) use_blk[v] = USE_BLK_NONE;
            for (uint32_t b = 0u; b < nb; ++b) {
                const MBlock *blk = &mf->blocks.data[b];
                for (uint32_t i = 0u; i < blk->insts.len; ++i) {
                    const MInst *ins = &blk->insts.data[i];
                    if (ins->op == MI_NOP) continue;
                    if (ins->op == MI_PCOPY) {
                        const MPCopyBundle *pb = &mf->pcopies.data[ins->aux_id];
                        for (uint32_t e = 0u; e < pb->count; ++e) {
                            if (pb->entries[e].dst < nv) def_cnt[pb->entries[e].dst]++;
                            if (!pb->entries[e].src_is_imm && pb->entries[e].src < nv) {
                                MVReg sv = pb->entries[e].src;
                                if (use_blk[sv] == USE_BLK_NONE) use_blk[sv] = b;
                                else if (use_blk[sv] != b)       use_blk[sv] = USE_BLK_MULTI;
                            }
                        }
                        continue;
                    }
                    for (uint32_t k = 0u; k < ins->op_count; ++k) {
                        if (ins->ops[k].kind != MOP_VREG || ins->ops[k].u.vreg >= nv) continue;
                        MVReg v = ins->ops[k].u.vreg;
                        if (ins->ops[k].is_def) def_cnt[v]++;
                        if (ins->ops[k].is_use) {
                            if (use_blk[v] == USE_BLK_NONE) use_blk[v] = b;
                            else if (use_blk[v] != b)       use_blk[v] = USE_BLK_MULTI;
                        }
                    }
                }
            }
            def_cnt_dirty = false;
        }
        cur_gen++;
        if (cur_gen == 0u) {
            memset(def_in_loop_gen, 0, (size_t)def_cap * sizeof(uint32_t));
            cur_gen = 1u;
        }
        const uint32_t lp_blks[2] = { h, latch };
        for (uint32_t bi = 0u; bi < 2u; ++bi) {
            const MBlock *blk = &mf->blocks.data[lp_blks[bi]];
            for (uint32_t i = 0u; i < blk->insts.len; ++i) {
                const MInst *ins = &blk->insts.data[i];
                if (ins->op == MI_NOP) continue;
                if (ins->op == MI_PCOPY) {
                    const MPCopyBundle *pb = &mf->pcopies.data[ins->aux_id];
                    for (uint32_t e = 0u; e < pb->count; ++e) {
                        if (pb->entries[e].dst < nv) def_in_loop_gen[pb->entries[e].dst] = cur_gen;
                    }
                    continue;
                }
                for (uint32_t k = 0u; k < ins->op_count; ++k) {
                    if (ins->ops[k].kind == MOP_VREG && ins->ops[k].is_def &&
                        ins->ops[k].u.vreg < nv) {
                        def_in_loop_gen[ins->ops[k].u.vreg] = cur_gen;
                    }
                }
            }
        }

        /* Find IV: initialized to 0 in Pre, updated by iv_next = ADDI iv, step (1..8) in H, copied in Latch. */
        MVReg iv = MVREG_NONE, iv_next = MVREG_NONE;
        uint32_t iv_add_idx = UINT32_MAX;
        int64_t iv_step = 0;
        const MBlock *lb = &mf->blocks.data[latch];
        const MBlock *pb_blk = &mf->blocks.data[pre];
        for (uint32_t i = 0u; i < hb->insts.len && iv == MVREG_NONE; ++i) {
            const MInst *ins = &hb->insts.data[i];
            if (ins->op != MI_RV32_ADDI || ins->op_count < 3u) continue;
            if (ins->ops[0].kind != MOP_VREG || ins->ops[1].kind != MOP_VREG ||
                ins->ops[2].kind != MOP_IMM) continue;
            int64_t st = ins->ops[2].u.imm;
            if (st < 1 || st > 8) continue;
            MVReg cand_next = ins->ops[0].u.vreg;
            MVReg cand_iv   = ins->ops[1].u.vreg;
            if (cand_iv >= nv || cand_next >= nv || def_cnt[cand_iv] != 2u || def_cnt[cand_next] != 1u) {
                continue;
            }
            bool latch_ok = false;
            for (uint32_t li = 0u; li < lb->insts.len; ++li) {
                const MInst *lins = &lb->insts.data[li];
                if (lins->op == MI_PCOPY) {
                    const MPCopyBundle *pc = &mf->pcopies.data[lins->aux_id];
                    for (uint32_t e = 0u; e < pc->count; ++e) {
                        if (pc->entries[e].dst == cand_iv && !pc->entries[e].src_is_imm &&
                            pc->entries[e].src == cand_next) {
                            latch_ok = true;
                        }
                    }
                }
            }
            if (!latch_ok) continue;
            bool pre_ok = false;
            uint32_t pre_pc_idx = rv64_find_term_pcopy(pb_blk);
            if (pre_pc_idx != UINT32_MAX) {
                const MPCopyBundle *pc = &mf->pcopies.data[pb_blk->insts.data[pre_pc_idx].aux_id];
                for (uint32_t e = 0u; e < pc->count; ++e) {
                    if (pc->entries[e].dst == cand_iv) {
                        if ((pc->entries[e].src_is_imm && pc->entries[e].imm_bits == 0u) ||
                            (!pc->entries[e].src_is_imm && rv64_is_zero_vreg(mf, pc->entries[e].src, def_cnt))) {
                            pre_ok = true;
                        }
                    }
                }
            }
            if (!pre_ok) continue;
            /* If the IV update is 32-bit (addiw), verify the loop exit bounds iv_next < limit
             * with signed 32-bit limit so addiw can never wrap int32_t (step == 1 for any signed
             * limit, or step in 2..8 when limit is a known constant <= INT32_MAX - step). */
            if (ins->width == 4u) {
                bool iv32_safe = false;
                if (hb->insts.len >= 2u) {
                    const MInst *tbcc = &hb->insts.data[hb->insts.len - 2u];
                    const MInst *tjmp = &hb->insts.data[hb->insts.len - 1u];
                    if (tbcc->op == MI_RV32_BCC && tjmp->op == MI_RV32_J &&
                        tbcc->op_count >= 4u && tjmp->op_count >= 1u &&
                        tbcc->ops[0].kind == MOP_VREG && tbcc->ops[0].u.vreg == cand_next &&
                        tbcc->ops[1].kind == MOP_VREG && tbcc->ops[1].u.vreg < nv &&
                        def_in_loop_gen[tbcc->ops[1].u.vreg] != cur_gen) {
                        MCond tcc = tbcc->ops[2].u.cond;
                        bool signed_exit = (tcc == MCOND_LT && tbcc->ops[3].u.block_id == latch) ||
                                           (tcc == MCOND_GE && tjmp->ops[0].u.block_id == latch);
                        if (signed_exit) {
                            if (st == 1) {
                                if (rv64_vreg_is_sext32_mir(mf, tbcc->ops[1].u.vreg, vreg_sext32, init_vregs, def_cnt)) {
                                    iv32_safe = true;
                                }
                            } else {
                                int64_t lim_c = 0;
                                if (rv64_get_pos_const_vreg(mf, tbcc->ops[1].u.vreg, def_cnt, &lim_c) &&
                                    lim_c <= (int64_t)INT32_MAX - st) {
                                    iv32_safe = true;
                                }
                            }
                        }
                    }
                }
                if (!iv32_safe) continue;
            }
            iv = cand_iv;
            iv_next = cand_next;
            iv_add_idx = i;
            iv_step = st;
        }

        if (iv == MVREG_NONE) continue;

        /* Collect derived 64-bit pointer address expressions in H to strength-reduce:
         *   1. base + (iv << sh)
         *   2. base + ((inv_off + iv) << sh)
         *   3. base + ((iv * stride) << sh)
         *   4. base + ((iv * stride + inv_off) << sh)
         */
        typedef struct {
            MVReg    base;
            MVReg    inv_off;     /* MVREG_NONE if none */
            MVReg    stride;      /* MVREG_NONE if constant step (iv_step << sh) */
            uint32_t sh;
            uint32_t add_idx;
            MVReg    addr_vreg;
            MVReg    init_ptr_vreg;
            MVReg    p_vreg;
            MVReg    p_next_vreg;
            MVReg    stride_bytes_vreg;
        } LsrCand64;

        LsrCand64 cands[8];
        uint32_t ncands = 0u;

        for (uint32_t i = 0u; i < hb->insts.len && ncands < 8u; ++i) {
            const MInst *add = &hb->insts.data[i];
            if (add->op != MI_RV32_ADD || add->width != 8u || add->op_count < 3u) continue;
            if (add->ops[0].kind != MOP_VREG || add->ops[1].kind != MOP_VREG ||
                add->ops[2].kind != MOP_VREG) continue;
            MVReg addr = add->ops[0].u.vreg;
            MVReg op1  = add->ops[1].u.vreg;
            MVReg op2  = add->ops[2].u.vreg;
            if (addr >= nv || def_cnt[addr] != 1u) continue;
            if (use_blk[addr] != USE_BLK_NONE && use_blk[addr] != h) continue;

            /* Verify addr is genuinely used ONLY as a memory base address (LD/ST/FLD/FST). */
            bool only_mem_addr = true;
            uint32_t mem_uses = 0u;
            for (uint32_t k = i + 1u; k < hb->insts.len; ++k) {
                const MInst *ui = &hb->insts.data[k];
                if (ui->op == MI_NOP) continue;
                bool is_mem = (ui->op == MI_RV32_LD || ui->op == MI_RV32_ST ||
                               ui->op == MI_RV32_FLD || ui->op == MI_RV32_FST ||
                               ui->op == MI_VEC_LD || ui->op == MI_VEC_ST);
                for (uint32_t opi = 0u; opi < ui->op_count; ++opi) {
                    if (ui->ops[opi].kind == MOP_VREG && ui->ops[opi].is_use &&
                        ui->ops[opi].u.vreg == addr) {
                        if (is_mem && opi == 1u) mem_uses++;
                        else only_mem_addr = false;
                    }
                }
            }
            if (!only_mem_addr || mem_uses == 0u) continue;

            for (uint32_t side = 0u; side < 2u; ++side) {
                /* LoongArch64 alsl.d (aux_id == 1): ops[1] is shifted by aux_width, ops[2] is base. */
                if (add->aux_id != 0u && !(add->aux_id == 1u && side == 1u && add->aux_width >= 1u && add->aux_width <= 4u)) {
                    continue;
                }
                MVReg base = (side == 0u) ? op1 : op2;
                MVReg raw_off = (side == 0u) ? op2 : op1;
                if (base >= nv || def_in_loop_gen[base] == cur_gen) continue;

                MVReg cur = rv64_unwrap_copy_in_blk(hb, def_cnt, nv, raw_off, i);
                uint32_t sh = (add->aux_id == 1u) ? (uint32_t)add->aux_width : 0u;

                /* Pattern 1a/1b: base + (iv << sh). */
                if (cur == iv) {
                    cands[ncands++] = (LsrCand64){ base, MVREG_NONE, MVREG_NONE, sh, i,
                                                   addr, MVREG_NONE, MVREG_NONE, MVREG_NONE, MVREG_NONE };
                    break;
                }

                /* Peel optional 64-bit SLLI cur, inner, sh (sh in 1..3).
                 * Never peel 32-bit slliw, whose mod-2^32 truncation & sign extension differ from 64-bit slli! */
                uint32_t cur_lim = i;
                if (sh == 0u && cur < nv && def_cnt[cur] == 1u) {
                    uint32_t di = rv64_find_def_in_blk(hb, cur, cur_lim);
                    if (di != UINT32_MAX) {
                        const MInst *oi = &hb->insts.data[di];
                        if (oi->op == MI_RV32_SLLI && oi->width == 8u &&
                            oi->ops[1].kind == MOP_VREG &&
                            oi->ops[2].kind == MOP_IMM && oi->ops[2].u.imm >= 1 && oi->ops[2].u.imm <= 6 &&
                            (iv_step << (uint32_t)oi->ops[2].u.imm) <= 2047) {
                            sh = (uint32_t)oi->ops[2].u.imm;
                            cur = rv64_unwrap_copy_in_blk(hb, def_cnt, nv, oi->ops[1].u.vreg, di);
                            cur_lim = di;
                        }
                    }
                }

                /* Pattern 1b: base + (iv << sh). */
                if (cur == iv) {
                    cands[ncands++] = (LsrCand64){ base, MVREG_NONE, MVREG_NONE, sh, i,
                                                   addr, MVREG_NONE, MVREG_NONE, MVREG_NONE, MVREG_NONE };
                    break;
                }

                /* Peel optional 64-bit ADD cur, inv_off + inner (Patterns 2 & 4).
                 * Never peel 32-bit addw, which wraps mod 2^32 and sign-extends bit 31! */
                MVReg inv_off = MVREG_NONE;
                if (cur < nv && def_cnt[cur] == 1u) {
                    uint32_t di = rv64_find_def_in_blk(hb, cur, cur_lim);
                    if (di != UINT32_MAX) {
                        const MInst *ai = &hb->insts.data[di];
                        if (ai->op == MI_RV32_ADD && ai->aux_id == 0u && ai->width == 8u && ai->op_count >= 3u &&
                            ai->ops[1].kind == MOP_VREG && ai->ops[2].kind == MOP_VREG) {
                            MVReg a1 = rv64_unwrap_copy_in_blk(hb, def_cnt, nv, ai->ops[1].u.vreg, di);
                            MVReg a2 = rv64_unwrap_copy_in_blk(hb, def_cnt, nv, ai->ops[2].u.vreg, di);
                            bool a1_inv = (a1 < nv && def_in_loop_gen[a1] != cur_gen);
                            bool a2_inv = (a2 < nv && def_in_loop_gen[a2] != cur_gen);
                            if (a1_inv && !a2_inv) {
                                inv_off = a1;
                                cur = a2;
                                cur_lim = di;
                            } else if (a2_inv && !a1_inv) {
                                inv_off = a2;
                                cur = a1;
                                cur_lim = di;
                            }
                        }
                    }
                }

                /* Pattern 2: base + ((inv_off + iv) << sh). */
                if (cur == iv) {
                    cands[ncands++] = (LsrCand64){ base, inv_off, MVREG_NONE, sh, i,
                                                   addr, MVREG_NONE, MVREG_NONE, MVREG_NONE, MVREG_NONE };
                    break;
                }

                /* Pattern 3 & 4: cur = 64-bit MUL iv, stride (with optional inv_off).
                 * Never peel 32-bit mulw, which wraps mod 2^32 and sign-extends bit 31! */
                if (cur < nv && def_cnt[cur] == 1u) {
                    uint32_t di = rv64_find_def_in_blk(hb, cur, cur_lim);
                    if (di != UINT32_MAX) {
                        const MInst *mi = &hb->insts.data[di];
                        if (mi->op == MI_RV32_MUL && mi->width == 8u && mi->op_count >= 3u &&
                            mi->ops[1].kind == MOP_VREG && mi->ops[2].kind == MOP_VREG) {
                            MVReg m1 = rv64_unwrap_copy_in_blk(hb, def_cnt, nv, mi->ops[1].u.vreg, di);
                            MVReg m2 = rv64_unwrap_copy_in_blk(hb, def_cnt, nv, mi->ops[2].u.vreg, di);
                            if (m1 == iv && m2 < nv && def_in_loop_gen[m2] != cur_gen) {
                                cands[ncands++] = (LsrCand64){ base, inv_off, m2, sh, i,
                                                               addr, MVREG_NONE, MVREG_NONE, MVREG_NONE, MVREG_NONE };
                                break;
                            }
                            if (m2 == iv && m1 < nv && def_in_loop_gen[m1] != cur_gen) {
                                cands[ncands++] = (LsrCand64){ base, inv_off, m1, sh, i,
                                                               addr, MVREG_NONE, MVREG_NONE, MVREG_NONE, MVREG_NONE };
                                break;
                            }
                        }
                    }
                }
            }
        }

        if (ncands == 0u) continue;

        /* Apply pointer IV promotion for every candidate. */
        MPCopyEntry pre_extras[8];
        MPCopyEntry latch_extras[8];
        uint32_t hdr_loc = hb->insts.data[cands[0].add_idx].loc_idx;

        for (uint32_t ci = 0u; ci < ncands; ++ci) {
            LsrCand64 *lc = &cands[ci];
            lc->p_vreg      = mfunc_new_vreg(mf, MREG_CLASS_GP, 8u);
            lc->p_next_vreg = mfunc_new_vreg(mf, MREG_CLASS_GP, 8u);
            uint32_t loc = hb->insts.data[lc->add_idx].loc_idx;

            /* Compute initial pointer in Pre: base + (inv_off << sh). */
            if (lc->inv_off != MVREG_NONE) {
                MVReg off_bytes = lc->inv_off;
                if (lc->sh > 0u) {
                    off_bytes = mfunc_new_vreg(mf, MREG_CLASS_GP, 8u);
                    rv64_insert_before_term(&mf->blocks.data[pre],
                        minst_make_3(MI_RV32_SLLI, 8u, loc,
                            mop_vreg_def(off_bytes), mop_vreg_use(lc->inv_off),
                            mop_imm((int64_t)lc->sh)));
                }
                lc->init_ptr_vreg = mfunc_new_vreg(mf, MREG_CLASS_GP, 8u);
                rv64_insert_before_term(&mf->blocks.data[pre],
                    minst_make_3(MI_RV32_ADD, 8u, loc,
                        mop_vreg_def(lc->init_ptr_vreg), mop_vreg_use(lc->base),
                        mop_vreg_use(off_bytes)));
            } else {
                lc->init_ptr_vreg = lc->base;
            }

            /* Compute byte stride in Pre if variable stride. */
            if (lc->stride != MVREG_NONE) {
                uint32_t step_sh = lc->sh;
                if (iv_step == 2) step_sh += 1u;
                else if (iv_step == 4) step_sh += 2u;
                else if (iv_step == 8) step_sh += 3u;
                else if (iv_step != 1) {
                    /* Multiply stride by iv_step first. */
                    MVReg st_r = mfunc_new_vreg(mf, MREG_CLASS_GP, 8u);
                    MVReg mul_r = mfunc_new_vreg(mf, MREG_CLASS_GP, 8u);
                    rv64_insert_before_term(&mf->blocks.data[pre],
                        minst_make_2(MI_RV32_LI, 8u, loc, mop_vreg_def(st_r), mop_imm(iv_step)));
                    rv64_insert_before_term(&mf->blocks.data[pre],
                        minst_make_3(MI_RV32_MUL, 8u, loc,
                            mop_vreg_def(mul_r), mop_vreg_use(lc->stride), mop_vreg_use(st_r)));
                    lc->stride = mul_r;
                }
                if (step_sh > 0u) {
                    lc->stride_bytes_vreg = mfunc_new_vreg(mf, MREG_CLASS_GP, 8u);
                    rv64_insert_before_term(&mf->blocks.data[pre],
                        minst_make_3(MI_RV32_SLLI, 8u, loc,
                            mop_vreg_def(lc->stride_bytes_vreg),
                            mop_vreg_use(lc->stride), mop_imm((int64_t)step_sh)));
                } else {
                    lc->stride_bytes_vreg = lc->stride;
                }
            }

            /* Replace all uses of addr_vreg in H with p_vreg directly and NOP the old ADD. */
            for (uint32_t k = lc->add_idx + 1u; k < hb->insts.len; ++k) {
                MInst *ui = &hb->insts.data[k];
                if (ui->op == MI_NOP) continue;
                for (uint32_t opi = 0u; opi < ui->op_count; ++opi) {
                    if (ui->ops[opi].kind == MOP_VREG && ui->ops[opi].is_use &&
                        !ui->ops[opi].is_def && ui->ops[opi].u.vreg == lc->addr_vreg) {
                        ui->ops[opi].u.vreg = lc->p_vreg;
                    }
                }
            }
            hb->insts.data[lc->add_idx].op = MI_NOP;

            /* Emit pointer step before loop branch in H. */
            if (lc->stride != MVREG_NONE) {
                rv64_insert_before_branch(hb, minst_make_3(MI_RV32_ADD, 8u, loc,
                    mop_vreg_def(lc->p_next_vreg), mop_vreg_use(lc->p_vreg),
                    mop_vreg_use(lc->stride_bytes_vreg)));
            } else {
                rv64_insert_before_branch(hb, minst_make_3(MI_RV32_ADDI, 8u, loc,
                    mop_vreg_def(lc->p_next_vreg), mop_vreg_use(lc->p_vreg),
                    mop_imm(iv_step << lc->sh)));
            }

            pre_extras[ci] = (MPCopyEntry){
                .dst = lc->p_vreg, .src_is_imm = false, .src = lc->init_ptr_vreg,
                .imm_bits = 0u, .rclass = MREG_CLASS_GP, .byte_size = 8u
            };
            latch_extras[ci] = (MPCopyEntry){
                .dst = lc->p_vreg, .src_is_imm = false, .src = lc->p_next_vreg,
                .imm_bits = 0u, .rclass = MREG_CLASS_GP, .byte_size = 8u
            };
        }

        /* Clean up now-dead pure address-calc instructions in H (COPY/SLLI/ADD/MUL). */
        for (uint32_t pass = 0u; pass < 4u; ++pass) {
            bool any = false;
            for (uint32_t k = 0u; k < hb->insts.len; ++k) {
                if (k == iv_add_idx) continue;
                MInst *ins = &hb->insts.data[k];
                if (ins->op != MI_COPY && ins->op != MI_RV32_SLLI &&
                    ins->op != MI_RV32_ADD && ins->op != MI_RV32_MUL) continue;
                if (ins->op_count == 0u || ins->ops[0].kind != MOP_VREG || !ins->ops[0].is_def) continue;
                MVReg dv = ins->ops[0].u.vreg;
                if (dv >= nv || def_cnt[dv] != 1u) continue;
                if (!rv64_vreg_in_block_uses(mf, h, dv, UINT32_MAX, true) &&
                    (use_blk[dv] == USE_BLK_NONE || use_blk[dv] == h)) {
                    ins->op = MI_NOP;
                    any = true;
                }
            }
            if (!any) break;
        }

        /* Case 3: End-pointer IV elimination when iv is only used for loop termination
         * (either step == 1, or step > 1 with constant positive limit divisible by step). */
        MVReg elim_iv = MVREG_NONE;
        if (hb->insts.len >= 2u) {
            MInst *bcc = &hb->insts.data[hb->insts.len - 2u];
            MInst *jmp = &hb->insts.data[hb->insts.len - 1u];
            if (bcc->op == MI_RV32_BCC && jmp->op == MI_RV32_J &&
                bcc->op_count >= 4u && bcc->ops[0].kind == MOP_VREG &&
                bcc->ops[1].kind == MOP_VREG && bcc->ops[0].u.vreg == iv_next) {
                MCond cc = bcc->ops[2].u.cond;
                MVReg limit = bcc->ops[1].u.vreg;
                int64_t lim_c = 0;
                bool step_exact = (iv_step == 1) ||
                                  (iv_step > 1 &&
                                   rv64_get_pos_const_vreg(mf, limit, def_cnt, &lim_c) &&
                                   (lim_c % iv_step) == 0);
                bool ge_exit = ((cc == MCOND_GE || cc == MCOND_CS) && jmp->ops[0].u.block_id == latch);
                bool lt_cont = ((cc == MCOND_LT || cc == MCOND_CC) && bcc->ops[3].u.block_id == latch);
                bool is_unsigned_cmp = (cc == MCOND_CS || cc == MCOND_CC);
                bool lim_sext32 = (limit < init_vregs && vreg_sext32[limit]) ||
                                  rv64_is_pos_const_vreg(mf, limit, def_cnt);
                bool lim_nonneg = (limit < init_vregs && vreg_nonneg[limit]) ||
                                  rv64_is_pos_const_vreg(mf, limit, def_cnt);
                if (step_exact && (ge_exit || lt_cont) && limit < nv && def_in_loop_gen[limit] != cur_gen && lim_sext32 &&
                    (!is_unsigned_cmp || lim_nonneg) &&
                    !rv64_vreg_in_block_uses(mf, h, iv, iv_add_idx, true) &&
                    (use_blk[iv] == USE_BLK_NONE || use_blk[iv] == h) &&
                    !rv64_vreg_in_block_uses(mf, h, iv_next, hb->insts.len - 2u, true) &&
                    (use_blk[iv_next] == USE_BLK_NONE || use_blk[iv_next] == h ||
                     use_blk[iv_next] == latch ||
                     !rv64_vreg_used_outside(mf, iv_next, h, latch)) &&
                    !rv64_vreg_used_in_latch(mf, latch, iv_next, iv) &&
                    rv64_guard_proves_pos(mf, pre, limit, def_cnt, lim_nonneg)) {
                    for (uint32_t ci = 0u; ci < ncands; ++ci) {
                        if (cands[ci].stride == MVREG_NONE) {
                            MVReg lim_bytes = limit;
                            if (cands[ci].sh > 0u) {
                                MVReg reused = MVREG_NONE;
                                for (uint32_t cj = 0u; cj < ncands; ++cj) {
                                    if (cands[cj].stride == limit && cands[cj].sh == cands[ci].sh &&
                                        cands[cj].stride_bytes_vreg != MVREG_NONE) {
                                        reused = cands[cj].stride_bytes_vreg;
                                        break;
                                    }
                                }
                                if (reused != MVREG_NONE) {
                                    lim_bytes = reused;
                                } else {
                                    lim_bytes = mfunc_new_vreg(mf, MREG_CLASS_GP, 8u);
                                    rv64_insert_before_term(&mf->blocks.data[pre],
                                        minst_make_3(MI_RV32_SLLI, 8u, bcc->loc_idx,
                                            mop_vreg_def(lim_bytes), mop_vreg_use(limit),
                                            mop_imm((int64_t)cands[ci].sh)));
                                }
                            }
                            MVReg end_p = mfunc_new_vreg(mf, MREG_CLASS_GP, 8u);
                            rv64_insert_before_term(&mf->blocks.data[pre],
                                minst_make_3(MI_RV32_ADD, 8u, bcc->loc_idx,
                                    mop_vreg_def(end_p), mop_vreg_use(cands[ci].init_ptr_vreg),
                                    mop_vreg_use(lim_bytes)));
                            bcc->ops[0]        = mop_vreg_use(cands[ci].p_next_vreg);
                            bcc->ops[1]        = mop_vreg_use(end_p);
                            bcc->ops[2].u.cond = ge_exit ? MCOND_EQ : MCOND_NE;
                            hb->insts.data[iv_add_idx].op = MI_NOP;
                            elim_iv = iv;
                            break;
                        }
                    }
                }
            }
        }

        rv64_append_pcopy(mf, &mf->blocks.data[pre], pre_extras, ncands, elim_iv, hdr_loc);
        rv64_append_pcopy(mf, &mf->blocks.data[latch], latch_extras, ncands, elim_iv, hdr_loc);
        def_cnt_dirty = true;
    }
    free(def_cnt);
    free(use_blk);
    free(def_in_loop_gen);
}

/* =========================================================================
 * RV64 RVV LMUL=m2 Paired Widening MAC/ADD Pass (128-bit --caps=rvv)
 * =========================================================================
 * Collapses paired 2x v4i32 widening chains (vwmacc.vx / vwmacc.vv / vwadd.wv
 * fed by v8i16 + vslidedown.vi 4) into a single even-aligned LMUL=m2 v8i32
 * accumulator under (vl=8, e16, m1): eliminates vslidedown, vsetivli thrashing,
 * half the widening MACs, and half the live vector accumulator registers.
 * 100% safe on both VLEN=128 (rv_cycle_sim) and VLEN=512 (QEMU test-rv64). */

typedef struct {
    uint32_t wm_lo;
    uint32_t wm_hi;
    uint32_t copy_lo;
    uint32_t copy_hi;
    MVReg    in_lo;
    MVReg    in_hi;
    MVReg    out_lo;
    MVReg    out_hi;
    MOperand w_op1;
    MOperand w_op2;
    uint32_t aux_id;
    bool     is_signed;
    uint32_t loc;
} Rv64M2Tap;

static void rv64_dedup_block_vec_strides(MFunc *mf) {
    if (!mf->has_vec || !mf->target || mf->target->arch != PIR_ARCH_RV64) return;
    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        MBlock *blk = &mf->blocks.data[b];
        int64_t  st_val[4];
        uint32_t st_cnt[4];
        uint32_t st_first[4];
        MVReg    st_vr[4];
        uint32_t nst = 0u;
        for (uint32_t i = 0u; i < blk->insts.len; ++i) {
            MInst *ins = &blk->insts.data[i];
            if ((ins->op != MI_VEC_LD && ins->op != MI_VEC_ST) ||
                ins->op_count < 4u || ins->ops[3].kind != MOP_IMM) {
                continue;
            }
            int64_t sv = ins->ops[3].u.imm;
            if (sv == 0) {
                ins->ops[3] = mop_preg_use(RV32_ZERO);
                continue;
            }
            uint32_t found = UINT32_MAX;
            for (uint32_t k = 0u; k < nst; ++k) {
                if (st_val[k] == sv) { found = k; break; }
            }
            if (found != UINT32_MAX) {
                st_cnt[found]++;
            } else if (nst < 4u) {
                st_val[nst]   = sv;
                st_cnt[nst]   = 1u;
                st_first[nst] = i;
                st_vr[nst]    = MVREG_NONE;
                nst++;
            }
        }
        bool any_dup = false;
        for (uint32_t k = 0u; k < nst; ++k) {
            if (st_cnt[k] >= 2u) {
                st_vr[k] = mfunc_new_vreg(mf, MREG_CLASS_GP, 8u);
                any_dup = true;
            }
        }
        if (!any_dup) continue;
        MInstVec nv_insts = {0};
        for (uint32_t i = 0u; i < blk->insts.len; ++i) {
            for (uint32_t k = 0u; k < nst; ++k) {
                if (st_vr[k] != MVREG_NONE && st_first[k] == i) {
                    PIR_VEC_PUSH(&nv_insts,
                        minst_make_2(MI_RV32_LI, 8u, blk->insts.data[i].loc_idx,
                                     mop_vreg_def(st_vr[k]), mop_imm(st_val[k])));
                }
            }
            MInst ins = blk->insts.data[i];
            if ((ins.op == MI_VEC_LD || ins.op == MI_VEC_ST) &&
                ins.op_count >= 4u && ins.ops[3].kind == MOP_IMM) {
                for (uint32_t k = 0u; k < nst; ++k) {
                    if (st_vr[k] != MVREG_NONE && st_val[k] == ins.ops[3].u.imm) {
                        ins.ops[3] = mop_vreg_use(st_vr[k]);
                        break;
                    }
                }
            }
            PIR_VEC_PUSH(&nv_insts, ins);
        }
        PIR_VEC_FREE(&blk->insts);
        blk->insts = nv_insts;
    }
}

static void rv64_lmul2_build_defuse(const MFunc *mf,
                                    uint32_t **p_def_cnt, uint32_t **p_use_cnt,
                                    uint32_t **p_def_blk, uint32_t **p_def_idx,
                                    uint32_t *p_cap) {
    uint32_t nv = mf->vregs.len;
    if (nv + 1u > *p_cap) {
        uint32_t ncap = nv + 64u;
        *p_def_cnt = (uint32_t *)realloc(*p_def_cnt, (size_t)ncap * sizeof(uint32_t));
        *p_use_cnt = (uint32_t *)realloc(*p_use_cnt, (size_t)ncap * sizeof(uint32_t));
        *p_def_blk = (uint32_t *)realloc(*p_def_blk, (size_t)ncap * sizeof(uint32_t));
        *p_def_idx = (uint32_t *)realloc(*p_def_idx, (size_t)ncap * sizeof(uint32_t));
        if (!*p_def_cnt || !*p_use_cnt || !*p_def_blk || !*p_def_idx) abort();
        *p_cap = ncap;
    }
    uint32_t *def_cnt = *p_def_cnt;
    uint32_t *use_cnt = *p_use_cnt;
    uint32_t *def_blk = *p_def_blk;
    uint32_t *def_idx = *p_def_idx;
    memset(def_cnt, 0, ((size_t)nv + 1u) * sizeof(uint32_t));
    memset(use_cnt, 0, ((size_t)nv + 1u) * sizeof(uint32_t));
    for (uint32_t v = 0u; v <= nv; ++v) {
        def_blk[v] = UINT32_MAX;
        def_idx[v] = UINT32_MAX;
    }
    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t i = 0u; i < blk->insts.len; ++i) {
            const MInst *ins = &blk->insts.data[i];
            if (ins->op == MI_NOP) continue;
            if (ins->op == MI_PCOPY) {
                const MPCopyBundle *pb = &mf->pcopies.data[ins->aux_id];
                for (uint32_t e = 0u; e < pb->count; ++e) {
                    MVReg dv = pb->entries[e].dst;
                    if (dv < nv) {
                        def_cnt[dv]++;
                        def_blk[dv] = UINT32_MAX;
                        def_idx[dv] = UINT32_MAX;
                    }
                    if (!pb->entries[e].src_is_imm && pb->entries[e].src < nv) {
                        use_cnt[pb->entries[e].src]++;
                    }
                }
                continue;
            }
            for (uint8_t k = 0u; k < ins->op_count; ++k) {
                if (ins->ops[k].kind != MOP_VREG || ins->ops[k].u.vreg >= nv) continue;
                MVReg v = ins->ops[k].u.vreg;
                if (ins->ops[k].is_def) {
                    def_cnt[v]++;
                    if (def_cnt[v] == 1u) {
                        def_blk[v] = b;
                        def_idx[v] = i;
                    } else {
                        def_blk[v] = UINT32_MAX;
                        def_idx[v] = UINT32_MAX;
                    }
                }
                if (ins->ops[k].is_use) use_cnt[v]++;
            }
        }
    }
}

static MVReg rv64_lmul2_follow_copy(const MFunc *mf, const uint32_t *def_cnt,
                                    const uint32_t *def_blk, const uint32_t *def_idx,
                                    MVReg v) {
    uint32_t nv = mf->vregs.len;
    for (uint32_t hop = 0u; hop < 4u; ++hop) {
        if (v >= nv || def_cnt[v] != 1u || def_blk[v] >= mf->blocks.len) break;
        const MInst *ins = &mf->blocks.data[def_blk[v]].insts.data[def_idx[v]];
        if ((ins->op == MI_COPY || ins->op == MI_RV32_FMV_RR) &&
            ins->op_count == 2u && ins->width == 16u &&
            ins->ops[0].kind == MOP_VREG && ins->ops[0].u.vreg == v &&
            ins->ops[1].kind == MOP_VREG) {
            v = ins->ops[1].u.vreg;
        } else {
            break;
        }
    }
    return v;
}

static bool rv64_lmul2_match_hi_slide(const MFunc *mf, const uint32_t *def_cnt,
                                      const uint32_t *def_blk, const uint32_t *def_idx,
                                      MVReg v_lo, MVReg v_hi, MVReg *out_w16) {
    uint32_t nv = mf->vregs.len;
    MVReg vh = rv64_lmul2_follow_copy(mf, def_cnt, def_blk, def_idx, v_hi);
    if (vh >= nv || def_cnt[vh] != 1u || def_blk[vh] >= mf->blocks.len) return false;
    const MInst *sh = &mf->blocks.data[def_blk[vh]].insts.data[def_idx[vh]];
    if (sh->op != MI_VEC_SHUFFLE || sh->arr != MARR_8H ||
        sh->aux_id != 0u || sh->aux_width != 4u ||
        sh->op_count < 2u || sh->ops[1].kind != MOP_VREG) {
        return false;
    }
    MVReg w16 = sh->ops[1].u.vreg;
    if (rv64_lmul2_follow_copy(mf, def_cnt, def_blk, def_idx, v_lo) !=
        rv64_lmul2_follow_copy(mf, def_cnt, def_blk, def_idx, w16)) {
        return false;
    }
    *out_w16 = w16;
    return true;
}

static bool rv64_lmul2_find_pre_copy(const MBlock *blk, uint32_t wm_idx, MVReg dst_v,
                                     uint32_t *out_copy_idx, MVReg *out_in_v) {
    *out_copy_idx = UINT32_MAX;
    *out_in_v     = dst_v;
    uint32_t lim = (wm_idx > 12u) ? (wm_idx - 12u) : 0u;
    for (uint32_t k = wm_idx; k-- > lim; ) {
        const MInst *ins = &blk->insts.data[k];
        if (ins->op == MI_NOP) continue;
        if (ins->op == MI_PCOPY || ins->is_call || ins->op == MI_RV32_BCC ||
            ins->op == MI_RV32_J || ins->op == MI_RV32_RET) {
            break;
        }
        if (ins->op == MI_COPY && ins->width == 16u && ins->op_count == 2u &&
            ins->ops[0].kind == MOP_VREG && ins->ops[0].is_def && !ins->ops[0].is_use &&
            ins->ops[0].u.vreg == dst_v && ins->ops[1].kind == MOP_VREG) {
            *out_copy_idx = k;
            *out_in_v     = ins->ops[1].u.vreg;
            return true;
        }
        for (uint8_t oi = 0u; oi < ins->op_count; ++oi) {
            if (ins->ops[oi].kind == MOP_VREG && ins->ops[oi].u.vreg == dst_v) return false;
        }
    }
    return false;
}

static bool rv64_lmul2_match_pair(const MFunc *mf, const MBlock *blk,
                                  const uint32_t *def_cnt, const uint32_t *def_blk,
                                  const uint32_t *def_idx,
                                  uint32_t i_lo, uint32_t i_hi, Rv64M2Tap *out) {
    const MInst *lo = &blk->insts.data[i_lo];
    const MInst *hi = &blk->insts.data[i_hi];
    if (lo->op != MI_VEC_WMACC || hi->op != MI_VEC_WMACC) return false;
    if (lo->arr != MARR_4S || hi->arr != MARR_4S) return false;
    if (lo->aux_id != hi->aux_id || lo->is_signed != hi->is_signed) return false;
    uint32_t aid = lo->aux_id;
    if (aid != 4u && aid != 0u && aid != 3u) return false;
    if (lo->op_count < 3u || hi->op_count < 3u) return false;
    if (lo->ops[0].kind != MOP_VREG || hi->ops[0].kind != MOP_VREG) return false;
    MVReg out_lo = lo->ops[0].u.vreg;
    MVReg out_hi = hi->ops[0].u.vreg;
    if (out_lo == out_hi) return false;

    memset(out, 0, sizeof(*out));
    out->wm_lo     = i_lo;
    out->wm_hi     = i_hi;
    out->copy_lo   = UINT32_MAX;
    out->copy_hi   = UINT32_MAX;
    out->out_lo    = out_lo;
    out->out_hi    = out_hi;
    out->aux_id    = aid;
    out->is_signed = lo->is_signed;
    out->loc       = lo->loc_idx;

    if (aid == 4u) {
        if (!lo->ops[0].is_use || !hi->ops[0].is_use) return false;
        if (lo->ops[1].kind != MOP_VREG || hi->ops[1].kind != MOP_VREG ||
            lo->ops[1].u.vreg != hi->ops[1].u.vreg) return false;
        if (lo->ops[2].kind != MOP_VREG || hi->ops[2].kind != MOP_VREG) return false;
        MVReg w16 = MVREG_NONE;
        if (!rv64_lmul2_match_hi_slide(mf, def_cnt, def_blk, def_idx,
                                       lo->ops[2].u.vreg, hi->ops[2].u.vreg, &w16)) {
            return false;
        }
        rv64_lmul2_find_pre_copy(blk, i_lo, out_lo, &out->copy_lo, &out->in_lo);
        rv64_lmul2_find_pre_copy(blk, i_hi, out_hi, &out->copy_hi, &out->in_hi);
        if (out->in_lo == out->in_hi) return false;
        if (out->copy_lo != UINT32_MAX && def_cnt[out_lo] != 2u) return false;
        if (out->copy_hi != UINT32_MAX && def_cnt[out_hi] != 2u) return false;
        out->w_op1 = lo->ops[1];
        out->w_op2 = mop_vreg_use(w16);
        return true;
    }
    if (aid == 0u) {
        if (!lo->ops[0].is_use || !hi->ops[0].is_use) return false;
        if (lo->ops[1].kind != MOP_VREG || hi->ops[1].kind != MOP_VREG ||
            lo->ops[2].kind != MOP_VREG || hi->ops[2].kind != MOP_VREG) return false;
        MVReg a16 = MVREG_NONE, b16 = MVREG_NONE;
        if (!rv64_lmul2_match_hi_slide(mf, def_cnt, def_blk, def_idx,
                                       lo->ops[1].u.vreg, hi->ops[1].u.vreg, &a16) ||
            !rv64_lmul2_match_hi_slide(mf, def_cnt, def_blk, def_idx,
                                       lo->ops[2].u.vreg, hi->ops[2].u.vreg, &b16)) {
            return false;
        }
        rv64_lmul2_find_pre_copy(blk, i_lo, out_lo, &out->copy_lo, &out->in_lo);
        rv64_lmul2_find_pre_copy(blk, i_hi, out_hi, &out->copy_hi, &out->in_hi);
        if (out->in_lo == out->in_hi) return false;
        if (out->copy_lo != UINT32_MAX && def_cnt[out_lo] != 2u) return false;
        if (out->copy_hi != UINT32_MAX && def_cnt[out_hi] != 2u) return false;
        out->w_op1 = mop_vreg_use(a16);
        out->w_op2 = mop_vreg_use(b16);
        return true;
    }
    /* aid == 3u: vwadd.wv dst(def), narrow(vs1), wide_acc(vs2) */
    if (lo->ops[0].is_use || hi->ops[0].is_use) return false;
    if (lo->ops[1].kind != MOP_VREG || hi->ops[1].kind != MOP_VREG ||
        lo->ops[2].kind != MOP_VREG || hi->ops[2].kind != MOP_VREG) return false;
    MVReg a16 = MVREG_NONE;
    if (!rv64_lmul2_match_hi_slide(mf, def_cnt, def_blk, def_idx,
                                   lo->ops[1].u.vreg, hi->ops[1].u.vreg, &a16)) {
        return false;
    }
    out->in_lo = lo->ops[2].u.vreg;
    out->in_hi = hi->ops[2].u.vreg;
    if (out->in_lo == out->in_hi) return false;
    if (def_cnt[out_lo] != 1u || def_cnt[out_hi] != 1u) return false;
    out->w_op1 = mop_vreg_use(a16);
    out->w_op2 = mop_vreg_use(MVREG_NONE);
    return true;
}

static MInst rv64_make_m2_wmacc(MVReg acc_pair, const Rv64M2Tap *t) {
    MOperand op2 = (t->aux_id == 3u) ? mop_vreg_use(acc_pair) : t->w_op2;
    MInst wm = minst_make_3(MI_VEC_WMACC, 32u, t->loc,
                            mop_vreg_defuse(acc_pair), t->w_op1, op2);
    wm.arr       = MARR_8S;
    wm.aux_id    = t->aux_id;
    wm.is_signed = t->is_signed;
    return wm;
}

static MInst rv64_make_m2_merge(MVReg dst_pair, MVReg lo_v, MVReg hi_v, uint32_t loc) {
    MInst m = minst_make_3(MI_VEC_SHUFFLE, 32u, loc,
                           mop_vreg_def(dst_pair), mop_vreg_use(lo_v), mop_vreg_use(hi_v));
    m.arr       = MARR_8S;
    m.aux_id    = 2u; /* LMUL=m2 pair merge */
    m.aux_width = 4u;
    return m;
}

static MInst rv64_make_m2_extract(MVReg dst_v4, MVReg src_pair, bool hi_half, uint32_t loc) {
    MInst e = minst_make_3(MI_VEC_SHUFFLE, 16u, loc,
                           mop_vreg_def(dst_v4), mop_vreg_use(src_pair), mop_vreg_use(src_pair));
    e.arr       = MARR_4S;
    e.aux_id    = 3u; /* LMUL=m2 half extract */
    e.aux_width = hi_half ? 4u : 1u;
    return e;
}

static bool rv64_lmul2_try_fuse_init_loads(MFunc *mf, uint32_t blk_id,
                                           uint32_t defuse_nv,
                                           const uint32_t *def_cnt, const uint32_t *use_cnt,
                                           const uint32_t *def_blk, const uint32_t *def_idx,
                                           MVReg init_lo, MVReg init_hi, MVReg *out_pair,
                                           uint32_t limit_idx,
                                           uint32_t expect_use_lo, uint32_t expect_use_hi) {
    if (init_lo == init_hi || init_lo >= defuse_nv || init_hi >= defuse_nv) return false;
    if (def_cnt[init_lo] != 1u || def_cnt[init_hi] != 1u) return false;
    if (use_cnt[init_lo] != expect_use_lo || use_cnt[init_hi] != expect_use_hi) return false;
    if (def_blk[init_lo] != blk_id || def_blk[init_hi] != blk_id) return false;
    uint32_t ilo = def_idx[init_lo];
    uint32_t ihi = def_idx[init_hi];
    if (ilo >= limit_idx || ihi >= limit_idx) return false;
    MBlock *blk = &mf->blocks.data[blk_id];
    const MInst *l0 = &blk->insts.data[ilo];
    const MInst *l1 = &blk->insts.data[ihi];
    if (l0->op != MI_VEC_LD || l1->op != MI_VEC_LD ||
        l0->op_count != 3u || l1->op_count != 3u ||
        l0->arr != MARR_4S || l1->arr != MARR_4S ||
        l0->is_volatile || l1->is_volatile) {
        return false;
    }
    if (l0->ops[1].kind != MOP_VREG || l1->ops[1].kind != MOP_VREG ||
        l0->ops[1].u.vreg != l1->ops[1].u.vreg) return false;
    if (l0->ops[2].kind != MOP_IMM || l1->ops[2].kind != MOP_IMM) return false;
    int64_t d0 = l0->ops[2].u.imm;
    int64_t d1 = l1->ops[2].u.imm;
    if (d1 != d0 + 16) return false;
    MVReg base_v = l0->ops[1].u.vreg;
    uint32_t lo_i = (ilo < ihi) ? ilo : ihi;
    uint32_t hi_i = (ilo < ihi) ? ihi : ilo;
    for (uint32_t k = lo_i + 1u; k < hi_i; ++k) {
        const MInst *mid = &blk->insts.data[k];
        if (mid->is_call || mid->op == MI_RV32_ST || mid->op == MI_RV32_FST ||
            mid->op == MI_VEC_ST || mid->op == MI_STORE_SLOT ||
            mid->op == MI_RV32_ATOMIC_RMW || mid->op == MI_RV32_ATOMIC_CAS ||
            mid->op == MI_RV32_FENCE) {
            return false;
        }
        for (uint8_t oi = 0u; oi < mid->op_count; ++oi) {
            if (mid->ops[oi].kind == MOP_VREG && mid->ops[oi].is_def &&
                mid->ops[oi].u.vreg == base_v) {
                return false;
            }
        }
    }
    if (*out_pair == MVREG_NONE) *out_pair = mfunc_new_vreg(mf, MREG_CLASS_FP, 32u);
    MInst ld = minst_make_3(MI_VEC_LD, 32u, l0->loc_idx,
                            mop_vreg_def(*out_pair), mop_vreg_use(base_v), mop_imm(d0));
    ld.arr       = MARR_8S;
    ld.aux_width = 0xFDu; /* (vl=8, e16, m1) + vle32.v -> hoists vsetivli for widening loop! */
    blk->insts.data[hi_i] = ld;
    blk->insts.data[lo_i] = minst_make(MI_NOP, 0u, l0->loc_idx);
    return true;
}

static bool rv64_lmul2_is_cf(const MInst *ins) {
    MOpcode op = ins->op;
    return ins->is_call || op == MI_RV32_BCC || op == MI_RV32_J ||
           op == MI_RV32_RET || op == MI_RV32_SWITCH_TBL || op == MI_PCOPY;
}

static void rv64_lmul2_nop_inst(MInst *ins, uint32_t du_nv,
                                uint32_t *def_cnt, uint32_t *use_cnt) {
    if (ins->op == MI_NOP) return;
    for (uint8_t k = 0u; k < ins->op_count; ++k) {
        if (ins->ops[k].kind != MOP_VREG || ins->ops[k].u.vreg >= du_nv) continue;
        MVReg v = ins->ops[k].u.vreg;
        if (ins->ops[k].is_def && def_cnt[v] > 0u) def_cnt[v]--;
        if (ins->ops[k].is_use && use_cnt[v] > 0u) use_cnt[v]--;
    }
    *ins = minst_make(MI_NOP, 0u, ins->loc_idx);
}

static void rv64_lmul2_insert_at(MBlock *blk, uint32_t pos,
                                 const MInst *arr, uint32_t n,
                                 uint32_t blk_id, uint32_t du_nv,
                                 uint32_t *def_cnt, uint32_t *use_cnt,
                                 const uint32_t *def_blk, uint32_t *def_idx) {
    if (n == 0u) return;
    MInstVec nv_insts = {0};
    for (uint32_t k = 0u; k < blk->insts.len; ++k) {
        if (k == pos) {
            for (uint32_t j = 0u; j < n; ++j) PIR_VEC_PUSH(&nv_insts, arr[j]);
        }
        PIR_VEC_PUSH(&nv_insts, blk->insts.data[k]);
    }
    if (pos >= blk->insts.len) {
        for (uint32_t j = 0u; j < n; ++j) PIR_VEC_PUSH(&nv_insts, arr[j]);
    }
    PIR_VEC_FREE(&blk->insts);
    blk->insts = nv_insts;
    for (uint32_t v = 0u; v < du_nv; ++v) {
        if (def_blk[v] == blk_id && def_idx[v] != UINT32_MAX && def_idx[v] >= pos) {
            def_idx[v] += n;
        }
    }
    for (uint32_t j = 0u; j < n; ++j) {
        const MInst *ins = &arr[j];
        for (uint8_t k = 0u; k < ins->op_count; ++k) {
            if (ins->ops[k].kind != MOP_VREG || ins->ops[k].u.vreg >= du_nv) continue;
            MVReg v = ins->ops[k].u.vreg;
            if (ins->ops[k].is_def) def_cnt[v]++;
            if (ins->ops[k].is_use) use_cnt[v]++;
        }
    }
}

typedef struct {
    bool     ok;
    bool     is_zero;
    bool     remat_imm;
    int64_t  imm_val;
    MOperand gp_op;
} Rv64M2ScalarInfo;

static Rv64M2ScalarInfo rv64_lmul2_extract_splat_scalar(const MFunc *mf, uint32_t du_nv,
                                                        const uint32_t *def_cnt,
                                                        const uint32_t *def_blk,
                                                        const uint32_t *def_idx,
                                                        MVReg sv) {
    Rv64M2ScalarInfo r;
    memset(&r, 0, sizeof(r));
    sv = rv64_lmul2_follow_copy(mf, def_cnt, def_blk, def_idx, sv);
    if (sv >= du_nv || def_cnt[sv] != 1u || def_blk[sv] >= mf->blocks.len) return r;
    const MInst *sins = &mf->blocks.data[def_blk[sv]].insts.data[def_idx[sv]];
    if (sins->op == MI_VEC_ZERO) {
        r.ok      = true;
        r.is_zero = true;
        return r;
    }
    if (sins->op == MI_VEC_SPLAT && sins->arr == MARR_4S && sins->aux_id == 0u &&
        sins->op_count >= 2u) {
        MOperand sop = sins->ops[1];
        if (sop.kind == MOP_PREG && sop.u.preg == RV32_ZERO) {
            r.ok      = true;
            r.is_zero = true;
            return r;
        }
        if (sop.kind == MOP_VREG && sop.u.vreg < du_nv &&
            mf->vregs.data[sop.u.vreg].rclass == MREG_CLASS_GP &&
            def_cnt[sop.u.vreg] == 1u && def_blk[sop.u.vreg] < mf->blocks.len) {
            MVReg gv = sop.u.vreg;
            const MInst *gins = &mf->blocks.data[def_blk[gv]].insts.data[def_idx[gv]];
            if (gins->op == MI_RV32_LI && gins->op_count >= 2u &&
                gins->ops[1].kind == MOP_IMM) {
                int64_t imm = gins->ops[1].u.imm;
                if (imm == 0) {
                    r.ok      = true;
                    r.is_zero = true;
                    return r;
                }
                if (imm >= -2048 && imm <= 2047) {
                    r.ok        = true;
                    r.remat_imm = true;
                    r.imm_val   = imm;
                    return r;
                }
            }
            r.ok    = true;
            r.gp_op = mop_vreg_use(gv);
            return r;
        }
    }
    return r;
}

static bool rv64_lmul2_is_gp_operand(const MFunc *mf, const MOperand *op) {
    if (op->kind == MOP_PREG) return !rv32_is_fp_preg(op->u.preg);
    if (op->kind == MOP_VREG && op->u.vreg < mf->vregs.len) {
        return mf->vregs.data[op->u.vreg].rclass == MREG_CLASS_GP;
    }
    return false;
}

static bool rv64_lmul2_same_gp_op(const MFunc *mf, const MBlock *blk,
                                  uint32_t min_u, uint32_t max_u,
                                  const MOperand *a, const MOperand *b) {
    if (!rv64_lmul2_is_gp_operand(mf, a) || a->kind != b->kind) return false;
    if (a->kind == MOP_PREG) {
        if (a->u.preg != b->u.preg) return false;
        if (a->u.preg == RV32_ZERO) return true;
        for (uint32_t k = min_u; k <= max_u; ++k) {
            const MInst *ins = &blk->insts.data[k];
            for (uint8_t oi = 0u; oi < ins->op_count; ++oi) {
                if (ins->ops[oi].kind == MOP_PREG && ins->ops[oi].is_def &&
                    ins->ops[oi].u.preg == a->u.preg) {
                    return false;
                }
            }
        }
        return true;
    }
    if (a->u.vreg != b->u.vreg) return false;
    for (uint32_t k = min_u; k <= max_u; ++k) {
        const MInst *ins = &blk->insts.data[k];
        for (uint8_t oi = 0u; oi < ins->op_count; ++oi) {
            if (ins->ops[oi].kind == MOP_VREG && ins->ops[oi].is_def &&
                ins->ops[oi].u.vreg == a->u.vreg) {
                return false;
            }
        }
    }
    return true;
}

static bool rv64_lmul2_can_fuse_pair_loads(const MFunc *mf, uint32_t blk_id,
                                           uint32_t du_nv,
                                           const uint32_t *def_cnt, const uint32_t *use_cnt,
                                           const uint32_t *def_blk, const uint32_t *def_idx,
                                           MVReg v_lo, MVReg v_hi,
                                           uint32_t u_lo, uint32_t u_hi,
                                           uint32_t *out_ilo, uint32_t *out_ihi) {
    if (v_lo == v_hi || v_lo >= du_nv || v_hi >= du_nv) return false;
    if (def_cnt[v_lo] != 1u || def_cnt[v_hi] != 1u) return false;
    if (use_cnt[v_lo] != 1u || use_cnt[v_hi] != 1u) return false;
    if (def_blk[v_lo] != blk_id || def_blk[v_hi] != blk_id) return false;
    uint32_t ilo = def_idx[v_lo];
    uint32_t ihi = def_idx[v_hi];
    if (ilo >= u_lo || ihi >= u_hi) return false;
    const MBlock *blk = &mf->blocks.data[blk_id];
    const MInst *l0 = &blk->insts.data[ilo];
    const MInst *l1 = &blk->insts.data[ihi];
    if (l0->op != MI_VEC_LD || l1->op != MI_VEC_LD ||
        l0->op_count != 3u || l1->op_count != 3u ||
        l0->arr != MARR_4S || l1->arr != MARR_4S ||
        l0->is_volatile || l1->is_volatile) {
        return false;
    }
    if (l0->ops[1].kind != MOP_VREG || l1->ops[1].kind != MOP_VREG ||
        l0->ops[1].u.vreg != l1->ops[1].u.vreg) return false;
    if (l0->ops[2].kind != MOP_IMM || l1->ops[2].kind != MOP_IMM) return false;
    if (l1->ops[2].u.imm != l0->ops[2].u.imm + 16) return false;
    MVReg base_v = l0->ops[1].u.vreg;
    uint32_t lo_i = (ilo < ihi) ? ilo : ihi;
    uint32_t hi_i = (ilo < ihi) ? ihi : ilo;
    for (uint32_t k = lo_i + 1u; k < hi_i; ++k) {
        const MInst *mid = &blk->insts.data[k];
        if (rv64_lmul2_is_cf(mid) ||
            mid->op == MI_RV32_ST || mid->op == MI_RV32_FST ||
            mid->op == MI_VEC_ST || mid->op == MI_STORE_SLOT ||
            mid->op == MI_RV32_ATOMIC_RMW || mid->op == MI_RV32_ATOMIC_CAS ||
            mid->op == MI_RV32_FENCE) {
            return false;
        }
        for (uint8_t oi = 0u; oi < mid->op_count; ++oi) {
            if (mid->ops[oi].kind == MOP_VREG && mid->ops[oi].is_def &&
                mid->ops[oi].u.vreg == base_v) {
                return false;
            }
        }
    }
    *out_ilo = ilo;
    *out_ihi = ihi;
    return true;
}

static MVReg rv64_lmul2_fuse_pair_loads(MFunc *mf, MBlock *blk, uint32_t du_nv,
                                        uint32_t *def_cnt, uint32_t *use_cnt,
                                        uint32_t ilo, uint32_t ihi) {
    MVReg base_v   = blk->insts.data[ilo].ops[1].u.vreg;
    int64_t d0     = blk->insts.data[ilo].ops[2].u.imm;
    uint32_t loc   = blk->insts.data[ilo].loc_idx;
    uint32_t lo_i  = (ilo < ihi) ? ilo : ihi;
    uint32_t hi_i  = (ilo < ihi) ? ihi : ilo;
    MVReg pair_v   = mfunc_new_vreg(mf, MREG_CLASS_FP, 32u);
    rv64_lmul2_nop_inst(&blk->insts.data[lo_i], du_nv, def_cnt, use_cnt);
    rv64_lmul2_nop_inst(&blk->insts.data[hi_i], du_nv, def_cnt, use_cnt);
    MInst ld = minst_make_3(MI_VEC_LD, 32u, loc,
                            mop_vreg_def(pair_v), mop_vreg_use(base_v), mop_imm(d0));
    ld.arr       = MARR_8S;
    ld.aux_width = 0u;
    blk->insts.data[lo_i] = ld;
    if (base_v < du_nv) use_cnt[base_v]++;
    return pair_v;
}

static bool rv64_lmul2_op_ready_before(const MOperand *op, uint32_t blk_id,
                                       uint32_t pos, uint32_t du_nv,
                                       const uint32_t *def_blk, const uint32_t *def_idx) {
    if (op->kind != MOP_VREG) return true;
    MVReg v = op->u.vreg;
    if (v >= du_nv) return true;
    if (def_blk[v] != blk_id) return true;
    return def_idx[v] < pos;
}

static bool rv64_lmul2_pick_emit_pos(const MBlock *blk, uint32_t blk_id,
                                     uint32_t min_u, uint32_t max_u,
                                     MVReg dst_min,
                                     const MOperand *ex0, const MOperand *ex1,
                                     uint32_t du_nv,
                                     const uint32_t *def_blk, const uint32_t *def_idx,
                                     uint32_t *out_pos) {
    bool ok_min = true;
    if (ex0 && !rv64_lmul2_op_ready_before(ex0, blk_id, min_u, du_nv, def_blk, def_idx)) ok_min = false;
    if (ex1 && !rv64_lmul2_op_ready_before(ex1, blk_id, min_u, du_nv, def_blk, def_idx)) ok_min = false;
    if (ok_min) {
        *out_pos = min_u;
        return true;
    }
    for (uint32_t k = min_u + 1u; k < max_u; ++k) {
        const MInst *mid = &blk->insts.data[k];
        if (mid->op == MI_NOP) continue;
        for (uint8_t oi = 0u; oi < mid->op_count; ++oi) {
            const MOperand *mo = &mid->ops[oi];
            if (mo->kind != MOP_VREG) continue;
            if (mo->is_use && mo->u.vreg == dst_min) return false;
            if (mo->is_def) {
                if (ex0 && ex0->kind == MOP_VREG && mo->u.vreg == ex0->u.vreg) return false;
                if (ex1 && ex1->kind == MOP_VREG && mo->u.vreg == ex1->u.vreg) return false;
            }
        }
    }
    *out_pos = max_u;
    return true;
}

static MOperand rv64_lmul2_emit_scalar_gp(MFunc *mf, const Rv64M2ScalarInfo *sc,
                                          uint32_t loc, MInst *out_buf, uint32_t *n_out) {
    if (sc->is_zero) return mop_preg_use(RV32_ZERO);
    if (sc->remat_imm) {
        MVReg tmp = mfunc_new_vreg(mf, MREG_CLASS_GP, 8u);
        out_buf[(*n_out)++] = minst_make_2(MI_RV32_LI, 8u, loc,
                                           mop_vreg_def(tmp), mop_imm(sc->imm_val));
        return mop_vreg_use(tmp);
    }
    return sc->gp_op;
}

static bool rv64_lmul2_empty_jmp_target(const MBlock *blk, uint32_t *out_tgt) {
    uint32_t j_cnt = 0u;
    uint32_t tgt   = UINT32_MAX;
    for (uint32_t k = 0u; k < blk->insts.len; ++k) {
        const MInst *ins = &blk->insts.data[k];
        if (ins->op == MI_NOP) continue;
        if (ins->op == MI_RV32_J && ins->op_count >= 1u &&
            ins->ops[0].kind == MOP_BLOCK) {
            tgt = ins->ops[0].u.block_id;
            j_cnt++;
        } else {
            return false;
        }
    }
    if (j_cnt == 1u) {
        *out_tgt = tgt;
        return true;
    }
    return false;
}

typedef struct {
    uint32_t ep_blk;
    MVReg    next_lo;
    MVReg    next_hi;
    uint32_t fwd_pc_blk;
    uint32_t fwd_pc_idx;
    uint32_t fwd_e_lo;
    uint32_t fwd_e_hi;
} Rv64M2TrampInfo;

static bool rv64_lmul2_check_pcopy(const MFunc *mf, const MInst *ins,
                                   MVReg cur_pair, MVReg cur_lo, MVReg cur_hi,
                                   bool allow_fwd, uint32_t du_nv,
                                   const uint32_t *def_cnt, const uint32_t *use_cnt,
                                   bool *out_is_fwd, uint32_t *out_e_lo, uint32_t *out_e_hi,
                                   MVReg *out_dst_lo, MVReg *out_dst_hi) {
    *out_is_fwd = false;
    if (ins->op != MI_PCOPY || ins->aux_id >= mf->pcopies.len) return false;
    const MPCopyBundle *pc = &mf->pcopies.data[ins->aux_id];
    uint32_t e_lo = UINT32_MAX, e_hi = UINT32_MAX;
    uint32_t lo_hits = 0u, hi_hits = 0u;
    for (uint32_t e = 0u; e < pc->count; ++e) {
        MVReg dv = pc->entries[e].dst;
        if (dv == cur_pair || dv == cur_lo || dv == cur_hi) return false;
        if (!pc->entries[e].src_is_imm) {
            MVReg sv = pc->entries[e].src;
            if (sv == cur_pair) return false;
            if (sv == cur_lo) { e_lo = e; lo_hits++; }
            if (sv == cur_hi) { e_hi = e; hi_hits++; }
        }
    }
    if (lo_hits == 0u && hi_hits == 0u) return true;
    if (!allow_fwd || lo_hits != 1u || hi_hits != 1u || e_lo == e_hi) return false;
    if (pc->entries[e_lo].byte_size != 16u || pc->entries[e_hi].byte_size != 16u) return false;
    MVReg dst_lo = pc->entries[e_lo].dst;
    MVReg dst_hi = pc->entries[e_hi].dst;
    if (dst_lo == dst_hi || dst_lo >= du_nv || dst_hi >= du_nv) return false;
    if (dst_lo == cur_pair || dst_hi == cur_pair ||
        dst_lo == cur_lo || dst_lo == cur_hi ||
        dst_hi == cur_lo || dst_hi == cur_hi) return false;
    if (def_cnt[dst_lo] != 1u || def_cnt[dst_hi] != 1u ||
        use_cnt[dst_lo] != 1u || use_cnt[dst_hi] != 1u) return false;
    for (uint32_t e = 0u; e < pc->count; ++e) {
        if (e == e_lo || e == e_hi) continue;
        if (pc->entries[e].dst == dst_lo || pc->entries[e].dst == dst_hi) return false;
        if (!pc->entries[e].src_is_imm &&
            (pc->entries[e].src == dst_lo || pc->entries[e].src == dst_hi)) return false;
    }
    *out_is_fwd = true;
    *out_e_lo   = e_lo;
    *out_e_hi   = e_hi;
    *out_dst_lo = dst_lo;
    *out_dst_hi = dst_hi;
    return true;
}

static bool rv64_lmul2_find_tramp_epilogue(const MFunc *mf, uint32_t cur_b,
                                           uint32_t ext_hi_idx, MVReg cur_pair,
                                           MVReg cur_lo, MVReg cur_hi, uint32_t du_nv,
                                           const uint32_t *def_cnt, const uint32_t *use_cnt,
                                           Rv64M2TrampInfo *out) {
    uint32_t nb = mf->blocks.len;
    const MBlock *cur_blk = &mf->blocks.data[cur_b];
    bool has_fwd = false;
    uint32_t fwd_pc_blk = UINT32_MAX, fwd_pc_idx = UINT32_MAX;
    uint32_t fwd_e_lo = UINT32_MAX, fwd_e_hi = UINT32_MAX;
    MVReg track_lo = cur_lo, track_hi = cur_hi;

    /* 1. Verify remainder of cur_blk after ext_hi_idx jumps unconditionally to next_b
     *    without interfering defs/clobbers of cur_pair/cur_lo/cur_hi. */
    bool saw_j = false;
    bool saw_pc = false;
    uint32_t next_b = UINT32_MAX;
    for (uint32_t k = ext_hi_idx + 1u; k < cur_blk->insts.len; ++k) {
        const MInst *ins = &cur_blk->insts.data[k];
        if (ins->op == MI_NOP) continue;
        if (saw_j) return false;
        if (ins->op == MI_RV32_J && ins->op_count >= 1u &&
            ins->ops[0].kind == MOP_BLOCK) {
            saw_j = true;
            next_b = ins->ops[0].u.block_id;
            continue;
        }
        if (ins->op == MI_PCOPY) {
            if (saw_pc) return false;
            saw_pc = true;
            bool is_fwd = false;
            uint32_t e_lo = UINT32_MAX, e_hi = UINT32_MAX;
            MVReg d_lo = MVREG_NONE, d_hi = MVREG_NONE;
            if (!rv64_lmul2_check_pcopy(mf, ins, cur_pair, track_lo, track_hi,
                                        !has_fwd, du_nv, def_cnt, use_cnt,
                                        &is_fwd, &e_lo, &e_hi, &d_lo, &d_hi)) {
                return false;
            }
            if (is_fwd) {
                has_fwd    = true;
                fwd_pc_blk = cur_b;
                fwd_pc_idx = k;
                fwd_e_lo   = e_lo;
                fwd_e_hi   = e_hi;
                track_lo   = d_lo;
                track_hi   = d_hi;
            }
            continue;
        }
        if (rv64_lmul2_is_cf(ins)) return false;
        for (uint8_t oi = 0u; oi < ins->op_count; ++oi) {
            if (ins->ops[oi].kind != MOP_VREG) continue;
            MVReg v = ins->ops[oi].u.vreg;
            if (ins->ops[oi].is_def && (v == cur_pair || v == track_lo || v == track_hi)) {
                return false;
            }
            if (ins->ops[oi].is_use && (v == track_lo || v == track_hi)) {
                return false;
            }
        }
    }
    if (!saw_j) return false;

    /* 2. Follow up to 4 single-predecessor jump-only or copy-only trampoline blocks. */
    uint32_t visited[6];
    uint32_t nvis = 0u;
    visited[nvis++] = cur_b;
    uint32_t prev_b = cur_b;
    uint32_t cand_b = next_b;
    uint32_t ep_b   = UINT32_MAX;

    for (uint32_t hop = 0u; hop <= 4u; ++hop) {
        if (cand_b >= nb) return false;
        for (uint32_t vi = 0u; vi < nvis; ++vi) {
            if (visited[vi] == cand_b) return false;
        }
        const MBlock *cb = &mf->blocks.data[cand_b];
        if (cb->preds.len != 1u || cb->preds.data[0] != prev_b) return false;
        visited[nvis++] = cand_b;

        if (hop < 4u) {
            uint32_t hop_next = UINT32_MAX;
            if (rv64_lmul2_empty_jmp_target(cb, &hop_next)) {
                prev_b = cand_b;
                cand_b = hop_next;
                continue;
            }
            /* Also allow a single-predecessor copy-only trampoline (NOP* + MI_PCOPY + J). */
            bool t_ok = true;
            bool t_saw_j = false;
            uint32_t t_pc_idx = UINT32_MAX;
            for (uint32_t k = 0u; k < cb->insts.len && t_ok; ++k) {
                const MInst *ins = &cb->insts.data[k];
                if (ins->op == MI_NOP) continue;
                if (t_saw_j) { t_ok = false; break; }
                if (ins->op == MI_PCOPY && t_pc_idx == UINT32_MAX) {
                    t_pc_idx = k;
                } else if (ins->op == MI_RV32_J && ins->op_count >= 1u &&
                           ins->ops[0].kind == MOP_BLOCK) {
                    t_saw_j = true;
                    hop_next = ins->ops[0].u.block_id;
                } else {
                    t_ok = false;
                }
            }
            if (t_ok && t_saw_j && t_pc_idx != UINT32_MAX) {
                bool is_fwd = false;
                uint32_t e_lo = UINT32_MAX, e_hi = UINT32_MAX;
                MVReg d_lo = MVREG_NONE, d_hi = MVREG_NONE;
                if (rv64_lmul2_check_pcopy(mf, &cb->insts.data[t_pc_idx],
                                           cur_pair, track_lo, track_hi,
                                           !has_fwd, du_nv, def_cnt, use_cnt,
                                           &is_fwd, &e_lo, &e_hi, &d_lo, &d_hi)) {
                    if (is_fwd) {
                        has_fwd    = true;
                        fwd_pc_blk = cand_b;
                        fwd_pc_idx = t_pc_idx;
                        fwd_e_lo   = e_lo;
                        fwd_e_hi   = e_hi;
                        track_lo   = d_lo;
                        track_hi   = d_hi;
                    }
                    prev_b = cand_b;
                    cand_b = hop_next;
                    continue;
                }
                return false;
            }
        }
        ep_b = cand_b;
        break;
    }
    if (ep_b == UINT32_MAX) return false;

    /* 3. Verify ep_b contains both unique consumers (u_lo, u_hi) before CF and no clobber of cur_pair. */
    const MBlock *eb = &mf->blocks.data[ep_b];
    uint32_t u_lo = UINT32_MAX, u_hi = UINT32_MAX;
    for (uint32_t k = 0u; k < eb->insts.len; ++k) {
        const MInst *ins = &eb->insts.data[k];
        if (ins->op == MI_NOP) continue;
        if (rv64_lmul2_is_cf(ins)) break;
        for (uint8_t oi = 0u; oi < ins->op_count; ++oi) {
            if (ins->ops[oi].kind != MOP_VREG) continue;
            if (ins->ops[oi].is_def && ins->ops[oi].u.vreg == cur_pair) return false;
            if (ins->ops[oi].is_use) {
                if (ins->ops[oi].u.vreg == track_lo && u_lo == UINT32_MAX) u_lo = k;
                if (ins->ops[oi].u.vreg == track_hi && u_hi == UINT32_MAX) u_hi = k;
            }
        }
        if (u_lo != UINT32_MAX && u_hi != UINT32_MAX) break;
    }
    if (u_lo == UINT32_MAX || u_hi == UINT32_MAX || u_lo == u_hi) return false;

    out->ep_blk     = ep_b;
    out->next_lo    = track_lo;
    out->next_hi    = track_hi;
    out->fwd_pc_blk = fwd_pc_blk;
    out->fwd_pc_idx = fwd_pc_idx;
    out->fwd_e_lo   = fwd_e_lo;
    out->fwd_e_hi   = fwd_e_hi;
    return true;
}

static void rv64_opt_rvv_lmul2_wmacc(MFunc *mf) {
    if (!mf->has_vec || !mf->target || mf->target->arch != PIR_ARCH_RV64) return;
    rv64_dedup_block_vec_strides(mf);
    if (mf->target->caps.max_simd_bits != 128u) return;

    uint32_t *def_cnt = NULL, *use_cnt = NULL, *def_blk = NULL, *def_idx = NULL;
    uint32_t cap = 0u;
    rv64_lmul2_build_defuse(mf, &def_cnt, &use_cnt, &def_blk, &def_idx, &cap);
    uint32_t nb = mf->blocks.len;

    /* Phase A: Loop-carried (phi_lo, phi_hi) paired widening chains in single-block loops. */
    for (uint32_t h = 1u; h < nb; ++h) {
        MBlock *hb = &mf->blocks.data[h];
        if (hb->preds.len != 2u || hb->insts.len < 4u) continue;
        uint32_t pre = UINT32_MAX, latch = UINT32_MAX;
        for (uint32_t p = 0u; p < 2u; ++p) {
            uint32_t pid = hb->preds.data[p];
            if (pid >= nb || pid == h) continue;
            const MBlock *pb = &mf->blocks.data[pid];
            if (pb->preds.len == 1u && pb->preds.data[0] == h &&
                pb->succs.len == 1u && pb->succs.data[0] == h &&
                rv64_mblk_is_copy_tramp(pb, h)) {
                latch = pid;
            } else if (pb->succs.len == 1u && pb->succs.data[0] == h &&
                       pb->insts.len >= 2u &&
                       pb->insts.data[pb->insts.len - 1u].op == MI_RV32_J &&
                       pb->insts.data[pb->insts.len - 1u].ops[0].u.block_id == h &&
                       pb->insts.data[pb->insts.len - 2u].op == MI_PCOPY) {
                pre = pid;
            }
        }
        if (pre == UINT32_MAX || latch == UINT32_MAX) continue;
        uint32_t exit_b = UINT32_MAX;
        for (uint32_t s = 0u; s < hb->succs.len; ++s) {
            uint32_t sid = hb->succs.data[s];
            if (sid != latch && sid != h && sid < nb) {
                if (exit_b != UINT32_MAX) { exit_b = UINT32_MAX; break; }
                exit_b = sid;
            }
        }
        if (exit_b == UINT32_MAX) continue;
        MBlock *eb = &mf->blocks.data[exit_b];
        if (eb->preds.len != 1u || eb->preds.data[0] != h) continue;

        MBlock *pre_b   = &mf->blocks.data[pre];
        MBlock *latch_b = &mf->blocks.data[latch];
        uint32_t l_pc_idx = UINT32_MAX;
        for (uint32_t k = 0u; k < latch_b->insts.len; ++k) {
            if (latch_b->insts.data[k].op == MI_PCOPY) { l_pc_idx = k; break; }
        }
        if (l_pc_idx == UINT32_MAX) continue;

        /* Find paired taps in `hb` and try to chain them from loop phis. */
        bool loop_changed = false;
        for (uint32_t i = 0u; i < hb->insts.len; ++i) {
            if (hb->insts.data[i].op != MI_VEC_WMACC || hb->insts.data[i].arr != MARR_4S) continue;
            Rv64M2Tap taps[16];
            uint32_t ntaps = 0u;
            uint32_t lim_hi = (i + 10u < hb->insts.len) ? (i + 10u) : hb->insts.len;
            for (uint32_t i2 = i + 1u; i2 < lim_hi; ++i2) {
                if (rv64_lmul2_match_pair(mf, hb, def_cnt, def_blk, def_idx, i, i2, &taps[0])) {
                    ntaps = 1u;
                    break;
                }
            }
            if (ntaps == 0u) continue;
            MVReg phi_lo = taps[0].in_lo;
            MVReg phi_hi = taps[0].in_hi;
            if (use_cnt[phi_lo] != 1u || use_cnt[phi_hi] != 1u) continue;

            /* Verify (phi_lo, phi_hi) are in both pre and latch MI_PCOPY. */
            const MPCopyBundle *pre_pc   = &mf->pcopies.data[pre_b->insts.data[pre_b->insts.len - 2u].aux_id];
            const MPCopyBundle *latch_pc = &mf->pcopies.data[latch_b->insts.data[l_pc_idx].aux_id];
            uint32_t pre_e_lo = UINT32_MAX, pre_e_hi = UINT32_MAX;
            uint32_t lat_e_lo = UINT32_MAX, lat_e_hi = UINT32_MAX;
            for (uint32_t e = 0u; e < pre_pc->count; ++e) {
                if (!pre_pc->entries[e].src_is_imm) {
                    if (pre_pc->entries[e].dst == phi_lo) pre_e_lo = e;
                    if (pre_pc->entries[e].dst == phi_hi) pre_e_hi = e;
                }
            }
            for (uint32_t e = 0u; e < latch_pc->count; ++e) {
                if (!latch_pc->entries[e].src_is_imm) {
                    if (latch_pc->entries[e].dst == phi_lo) lat_e_lo = e;
                    if (latch_pc->entries[e].dst == phi_hi) lat_e_hi = e;
                }
            }
            if (pre_e_lo == UINT32_MAX || pre_e_hi == UINT32_MAX ||
                lat_e_lo == UINT32_MAX || lat_e_hi == UINT32_MAX) continue;

            /* Extend chain in `hb` until reaching latch sources. */
            MVReg cur_lo = taps[0].out_lo;
            MVReg cur_hi = taps[0].out_hi;
            uint32_t scan = taps[0].wm_hi + 1u;
            bool ok_chain = true;
            while (!(cur_lo == latch_pc->entries[lat_e_lo].src &&
                     cur_hi == latch_pc->entries[lat_e_hi].src)) {
                uint32_t exp_u = (taps[ntaps - 1u].aux_id == 3u) ? 1u : 2u;
                if (use_cnt[cur_lo] != exp_u || use_cnt[cur_hi] != exp_u || ntaps >= 16u) {
                    ok_chain = false;
                    break;
                }
                bool found_next = false;
                for (uint32_t k = scan; k < hb->insts.len && !found_next; ++k) {
                    if (hb->insts.data[k].op != MI_VEC_WMACC || hb->insts.data[k].arr != MARR_4S) continue;
                    uint32_t klim = (k + 10u < hb->insts.len) ? (k + 10u) : hb->insts.len;
                    for (uint32_t k2 = k + 1u; k2 < klim; ++k2) {
                        Rv64M2Tap nt;
                        if (rv64_lmul2_match_pair(mf, hb, def_cnt, def_blk, def_idx, k, k2, &nt) &&
                            nt.in_lo == cur_lo && nt.in_hi == cur_hi) {
                            taps[ntaps++] = nt;
                            cur_lo = nt.out_lo;
                            cur_hi = nt.out_hi;
                            scan   = k2 + 1u;
                            found_next = true;
                            break;
                        }
                    }
                }
                if (!found_next) { ok_chain = false; break; }
            }
            if (!ok_chain) continue;

            /* Ensure no branch/call precedes the final tap in `hb` and fin_lo/fin_hi are not read after it. */
            MVReg fin_lo = cur_lo, fin_hi = cur_hi;
            bool bad_hb = false;
            for (uint32_t k = 0u; k <= taps[ntaps - 1u].wm_hi; ++k) {
                MOpcode op = hb->insts.data[k].op;
                if (hb->insts.data[k].is_call || op == MI_RV32_BCC || op == MI_RV32_J ||
                    op == MI_RV32_RET || op == MI_RV32_SWITCH_TBL) {
                    bad_hb = true;
                    break;
                }
            }
            for (uint32_t k = taps[ntaps - 1u].wm_hi + 1u; !bad_hb && k < hb->insts.len; ++k) {
                const MInst *ins = &hb->insts.data[k];
                if (ins->op == MI_PCOPY) {
                    const MPCopyBundle *epc = &mf->pcopies.data[ins->aux_id];
                    for (uint32_t e = 0u; e < epc->count; ++e) {
                        if (!epc->entries[e].src_is_imm &&
                            (epc->entries[e].src == fin_lo || epc->entries[e].src == fin_hi)) {
                            bad_hb = true;
                            break;
                        }
                    }
                }
                for (uint8_t oi = 0u; oi < ins->op_count; ++oi) {
                    if (ins->ops[oi].kind == MOP_VREG && ins->ops[oi].is_use &&
                        (ins->ops[oi].u.vreg == fin_lo || ins->ops[oi].u.vreg == fin_hi)) {
                        bad_hb = true;
                    }
                }
            }
            for (uint32_t e = 0u; !bad_hb && e < latch_pc->count; ++e) {
                if (e != lat_e_lo && e != lat_e_hi && !latch_pc->entries[e].src_is_imm &&
                    (latch_pc->entries[e].src == fin_lo || latch_pc->entries[e].src == fin_hi)) {
                    bad_hb = true;
                }
            }
            if (bad_hb) continue;

            /* Rewrite loop to LMUL=m2 pair accumulator! */
            uint32_t du_nv  = mf->vregs.len;
            MVReg init_lo   = pre_pc->entries[pre_e_lo].src;
            MVReg init_hi   = pre_pc->entries[pre_e_hi].src;
            MVReg phi_pair  = mfunc_new_vreg(mf, MREG_CLASS_FP, 32u);
            MVReg init_pair = mfunc_new_vreg(mf, MREG_CLASS_FP, 32u);
            uint32_t pre_pc_idx = pre_b->insts.len - 2u;
            uint32_t pre_loc = pre_b->insts.data[pre_pc_idx].loc_idx;

            bool fused_init = rv64_lmul2_try_fuse_init_loads(
                mf, pre, du_nv, def_cnt, use_cnt, def_blk, def_idx,
                init_lo, init_hi, &init_pair, pre_pc_idx, 1u, 1u);
            bool init_is_zero = false;
            if (!fused_init && init_lo == init_hi &&
                init_lo < du_nv && def_cnt[init_lo] == 1u && def_blk[init_lo] < nb) {
                MInst *zi = &mf->blocks.data[def_blk[init_lo]].insts.data[def_idx[init_lo]];
                if (zi->op == MI_VEC_ZERO) {
                    if (def_blk[init_lo] == pre && use_cnt[init_lo] == 2u && def_idx[init_lo] < pre_pc_idx) {
                        zi->width = 32u;
                        zi->arr   = MARR_8S;
                        zi->ops[0] = mop_vreg_def(init_pair);
                        fused_init = true;
                    } else {
                        /* Hoisted or shared MI_VEC_ZERO: emit fresh MARR_8S zero directly in pre
                         * (2 insns vs 3-insn vmv1r+vsetivli+vslideup, and frees hoisted zero reg). */
                        init_is_zero = true;
                    }
                } else if (zi->op == MI_VEC_SPLAT && zi->arr == MARR_4S &&
                           def_blk[init_lo] == pre && use_cnt[init_lo] == 2u && def_idx[init_lo] < pre_pc_idx) {
                    zi->width = 32u;
                    zi->arr   = MARR_8S;
                    zi->ops[0] = mop_vreg_def(init_pair);
                    fused_init = true;
                }
            }
            if (!fused_init) {
                /* Insert zero or merge right before pre's MI_PCOPY. */
                MInstVec np = {0};
                for (uint32_t k = 0u; k < pre_b->insts.len; ++k) {
                    if (k == pre_pc_idx) {
                        if (init_is_zero) {
                            MInst z0 = minst_make_1(MI_VEC_ZERO, 32u, pre_loc, mop_vreg_def(init_pair));
                            z0.arr = MARR_8S;
                            PIR_VEC_PUSH(&np, z0);
                        } else {
                            PIR_VEC_PUSH(&np, rv64_make_m2_merge(init_pair, init_lo, init_hi, pre_loc));
                        }
                    }
                    PIR_VEC_PUSH(&np, pre_b->insts.data[k]);
                }
                PIR_VEC_FREE(&pre_b->insts);
                pre_b->insts = np;
                pre_pc_idx = pre_b->insts.len - 2u;
            }

            /* Update pre's MI_PCOPY: replace (phi_lo, phi_hi) with (phi_pair <- init_pair). */
            {
                const MPCopyBundle *old_p = &mf->pcopies.data[pre_b->insts.data[pre_pc_idx].aux_id];
                MPCopyEntry *ents = (MPCopyEntry *)malloc((size_t)old_p->count * sizeof(MPCopyEntry));
                if (!ents) abort();
                uint32_t cnt = 0u;
                for (uint32_t e = 0u; e < old_p->count; ++e) {
                    if (e == pre_e_lo) {
                        MPCopyEntry pe;
                        memset(&pe, 0, sizeof(pe));
                        pe.dst = phi_pair;
                        pe.src = init_pair;
                        pe.byte_size = 32u;
                        ents[cnt++] = pe;
                    } else if (e != pre_e_hi) {
                        ents[cnt++] = old_p->entries[e];
                    }
                }
                pre_b->insts.data[pre_pc_idx].aux_id = mfunc_add_pcopy(mf, ents, cnt);
                free(ents);
            }

            /* Update latch's MI_PCOPY: remove (phi_lo, phi_hi) (phi_pair is updated in-place!). */
            {
                const MPCopyBundle *old_l = &mf->pcopies.data[latch_b->insts.data[l_pc_idx].aux_id];
                MPCopyEntry *ents = (MPCopyEntry *)malloc(((size_t)old_l->count + 1u) * sizeof(MPCopyEntry));
                if (!ents) abort();
                uint32_t cnt = 0u;
                for (uint32_t e = 0u; e < old_l->count; ++e) {
                    if (e != lat_e_lo && e != lat_e_hi) ents[cnt++] = old_l->entries[e];
                }
                if (cnt == 0u) {
                    latch_b->insts.data[l_pc_idx] = minst_make(MI_NOP, 0u, latch_b->insts.data[l_pc_idx].loc_idx);
                } else {
                    latch_b->insts.data[l_pc_idx].aux_id = mfunc_add_pcopy(mf, ents, cnt);
                }
                free(ents);
            }

            /* Rewrite taps in `hb` in-place on phi_pair. */
            for (uint32_t t = 0u; t < ntaps; ++t) {
                hb->insts.data[taps[t].wm_lo] = rv64_make_m2_wmacc(phi_pair, &taps[t]);
                hb->insts.data[taps[t].wm_hi] = minst_make(MI_NOP, 0u, taps[t].loc);
                if (taps[t].copy_lo != UINT32_MAX) {
                    hb->insts.data[taps[t].copy_lo] = minst_make(MI_NOP, 0u, taps[t].loc);
                }
                if (taps[t].copy_hi != UINT32_MAX) {
                    hb->insts.data[taps[t].copy_hi] = minst_make(MI_NOP, 0u, taps[t].loc);
                }
            }

            /* Insert extract_lo & extract_hi at entry of exit_b (or follow up to 4 single-pred
             * empty jump trampolines, keeping exit_b foldable and exposing the downstream
             * requantization block to Phase B2). */
            {
                uint32_t ext_bid = exit_b;
                uint32_t vis_ex[5];
                uint32_t nvis_ex = 0u;
                vis_ex[nvis_ex++] = h;
                vis_ex[nvis_ex++] = exit_b;
                for (uint32_t hop = 0u; hop < 4u; ++hop) {
                    uint32_t next_b = UINT32_MAX;
                    if (!rv64_lmul2_empty_jmp_target(&mf->blocks.data[ext_bid], &next_b) ||
                        next_b >= nb ||
                        mf->blocks.data[next_b].preds.len != 1u ||
                        mf->blocks.data[next_b].preds.data[0] != ext_bid) {
                        break;
                    }
                    bool seen_ex = false;
                    for (uint32_t vi = 0u; vi < nvis_ex; ++vi) {
                        if (vis_ex[vi] == next_b) { seen_ex = true; break; }
                    }
                    if (seen_ex) break;
                    ext_bid = next_b;
                    if (nvis_ex < 5u) vis_ex[nvis_ex++] = next_b;
                }
                MBlock *ext_blk = &mf->blocks.data[ext_bid];
                uint32_t eloc = (ext_blk->insts.len > 0u) ? ext_blk->insts.data[0].loc_idx
                                                          : taps[ntaps - 1u].loc;
                MInstVec ne = {0};
                PIR_VEC_PUSH(&ne, rv64_make_m2_extract(fin_lo, phi_pair, false, eloc));
                PIR_VEC_PUSH(&ne, rv64_make_m2_extract(fin_hi, phi_pair, true,  eloc));
                for (uint32_t k = 0u; k < ext_blk->insts.len; ++k) {
                    PIR_VEC_PUSH(&ne, ext_blk->insts.data[k]);
                }
                PIR_VEC_FREE(&ext_blk->insts);
                ext_blk->insts = ne;
            }

            loop_changed = true;
            rv64_lmul2_build_defuse(mf, &def_cnt, &use_cnt, &def_blk, &def_idx, &cap);
            if (latch_b->insts.data[l_pc_idx].op != MI_PCOPY) break;
        }
        (void)loop_changed;
    }

    /* Phase B: Straight-line paired widening chains inside any block (conv1d / depthwise). */
    for (uint32_t b = 0u; b < nb; ++b) {
        MBlock *blk = &mf->blocks.data[b];
        if (blk->insts.len < 4u) continue;
        bool blk_dirty = false;
        for (uint32_t i = 0u; i < blk->insts.len; ++i) {
            if (blk->insts.data[i].op != MI_VEC_WMACC || blk->insts.data[i].arr != MARR_4S) continue;
            Rv64M2Tap taps[32];
            uint32_t ntaps = 0u;
            uint32_t lim_hi = (i + 10u < blk->insts.len) ? (i + 10u) : blk->insts.len;
            for (uint32_t i2 = i + 1u; i2 < lim_hi; ++i2) {
                if (rv64_lmul2_match_pair(mf, blk, def_cnt, def_blk, def_idx, i, i2, &taps[0])) {
                    ntaps = 1u;
                    break;
                }
            }
            if (ntaps == 0u) continue;

            MVReg cur_lo = taps[0].out_lo;
            MVReg cur_hi = taps[0].out_hi;
            uint32_t scan = taps[0].wm_hi + 1u;
            while (ntaps < 32u) {
                uint32_t exp_u = (taps[ntaps - 1u].aux_id == 3u) ? 1u : 2u;
                if (use_cnt[cur_lo] != exp_u || use_cnt[cur_hi] != exp_u) break;
                bool found_next = false;
                uint32_t search_lim = (scan + 48u < blk->insts.len) ? (scan + 48u) : blk->insts.len;
                for (uint32_t k = scan; k < search_lim && !found_next; ++k) {
                    if (blk->insts.data[k].op != MI_VEC_WMACC || blk->insts.data[k].arr != MARR_4S) continue;
                    uint32_t klim = (k + 10u < blk->insts.len) ? (k + 10u) : blk->insts.len;
                    for (uint32_t k2 = k + 1u; k2 < klim; ++k2) {
                        Rv64M2Tap nt;
                        if (rv64_lmul2_match_pair(mf, blk, def_cnt, def_blk, def_idx, k, k2, &nt) &&
                            nt.in_lo == cur_lo && nt.in_hi == cur_hi) {
                            taps[ntaps++] = nt;
                            cur_lo = nt.out_lo;
                            cur_hi = nt.out_hi;
                            scan   = k2 + 1u;
                            found_next = true;
                            break;
                        }
                    }
                }
                if (!found_next) break;
            }

            MVReg init_lo = taps[0].in_lo;
            MVReg init_hi = taps[0].in_hi;
            uint32_t first_idx = (taps[0].copy_lo != UINT32_MAX && taps[0].copy_lo < taps[0].wm_lo)
                                 ? taps[0].copy_lo : taps[0].wm_lo;
            if (taps[0].copy_hi != UINT32_MAX && taps[0].copy_hi < first_idx) first_idx = taps[0].copy_hi;
            uint32_t last_idx = taps[ntaps - 1u].wm_hi;

            bool bad_mid = false;
            for (uint32_t k = first_idx; k <= last_idx; ++k) {
                MOpcode op = blk->insts.data[k].op;
                if (blk->insts.data[k].is_call || op == MI_RV32_BCC || op == MI_RV32_J ||
                    op == MI_RV32_RET || op == MI_RV32_SWITCH_TBL || op == MI_PCOPY) {
                    bad_mid = true;
                    break;
                }
            }
            if (bad_mid) continue;

            uint32_t du_nv = mf->vregs.len;
            uint32_t merge_pt = taps[0].wm_lo;
            if ((init_lo < du_nv && def_blk[init_lo] == b && def_idx[init_lo] >= merge_pt) ||
                (init_hi < du_nv && def_blk[init_hi] == b && def_idx[init_hi] >= merge_pt)) {
                continue;
            }
            MVReg acc_pair = MVREG_NONE;
            bool fused_ld = rv64_lmul2_try_fuse_init_loads(
                mf, b, du_nv, def_cnt, use_cnt, def_blk, def_idx,
                init_lo, init_hi, &acc_pair, merge_pt, 1u, 1u);
            if (!fused_ld && ntaps < 2u) {
                /* Single tap without contiguous bias load fusion: keep as-is. */
                continue;
            }
            if (acc_pair == MVREG_NONE) {
                acc_pair = mfunc_new_vreg(mf, MREG_CLASS_FP, 32u);
            }

            for (uint32_t t = 0u; t < ntaps; ++t) {
                blk->insts.data[taps[t].wm_lo] = rv64_make_m2_wmacc(acc_pair, &taps[t]);
                blk->insts.data[taps[t].wm_hi] = minst_make(MI_NOP, 0u, taps[t].loc);
                if (taps[t].copy_lo != UINT32_MAX) {
                    blk->insts.data[taps[t].copy_lo] = minst_make(MI_NOP, 0u, taps[t].loc);
                }
                if (taps[t].copy_hi != UINT32_MAX) {
                    blk->insts.data[taps[t].copy_hi] = minst_make(MI_NOP, 0u, taps[t].loc);
                }
            }

            uint32_t last_loc = taps[ntaps - 1u].loc;
            MInstVec nb_insts = {0};
            for (uint32_t k = 0u; k < blk->insts.len; ++k) {
                if (!fused_ld && k == merge_pt) {
                    PIR_VEC_PUSH(&nb_insts, rv64_make_m2_merge(acc_pair, init_lo, init_hi, taps[0].loc));
                }
                PIR_VEC_PUSH(&nb_insts, blk->insts.data[k]);
                if (k == last_idx) {
                    PIR_VEC_PUSH(&nb_insts, rv64_make_m2_extract(cur_lo, acc_pair, false, last_loc));
                    PIR_VEC_PUSH(&nb_insts, rv64_make_m2_extract(cur_hi, acc_pair, true,  last_loc));
                }
            }
            PIR_VEC_FREE(&blk->insts);
            blk->insts = nb_insts;
            blk_dirty = true;
            rv64_lmul2_build_defuse(mf, &def_cnt, &use_cnt, &def_blk, &def_idx, &cap);
            i = last_idx + (fused_ld ? 2u : 3u);
        }
        (void)blk_dirty;
    }

    /* Phase B2: Downstream LMUL=m2 (MARR_8S) requantization chain folding.
     * Pushes (extract_lo, extract_hi) pairs forward through matched MARR_4S ops
     * (FMA, ADD/SUB/MUL/SHL/SHR/SAR/AND/OR/XOR/NEG, SELECT min/max, WMACC vwadd.wv,
     * paired adjacent loads/stores) and collapses paired TRUNC_W2H + concat into a
     * single MARR_8H vnsrl.wi with zero vslidedown/vslideup splits. */
    rv64_lmul2_build_defuse(mf, &def_cnt, &use_cnt, &def_blk, &def_idx, &cap);
    for (uint32_t b = 0u; b < nb; ++b) {
        MBlock *blk = &mf->blocks.data[b];
        if (blk->insts.len < 3u) continue;
        uint32_t du_nv = mf->vregs.len;
        for (uint32_t i = 0u; i < blk->insts.len; ++i) {
            const MInst *e0 = &blk->insts.data[i];
            if (e0->op != MI_VEC_SHUFFLE || e0->arr != MARR_4S ||
                e0->aux_id != 3u || e0->aux_width != 1u ||
                e0->op_count < 2u || e0->ops[0].kind != MOP_VREG ||
                e0->ops[1].kind != MOP_VREG) {
                continue;
            }
            uint32_t ext_lo_idx = i;
            uint32_t ext_hi_idx = UINT32_MAX;
            for (uint32_t j = i + 1u; j < blk->insts.len; ++j) {
                if (blk->insts.data[j].op == MI_NOP) continue;
                const MInst *e1 = &blk->insts.data[j];
                if (e1->op == MI_VEC_SHUFFLE && e1->arr == MARR_4S &&
                    e1->aux_id == 3u && e1->aux_width == 4u &&
                    e1->op_count >= 2u && e1->ops[0].kind == MOP_VREG &&
                    e1->ops[1].kind == MOP_VREG &&
                    e1->ops[1].u.vreg == e0->ops[1].u.vreg) {
                    ext_hi_idx = j;
                }
                break;
            }
            if (ext_hi_idx == UINT32_MAX) continue;

            uint32_t cur_b  = b;
            MBlock *cur_blk = blk;
            MVReg cur_pair  = cur_blk->insts.data[ext_lo_idx].ops[1].u.vreg;
            MVReg cur_lo    = cur_blk->insts.data[ext_lo_idx].ops[0].u.vreg;
            MVReg cur_hi    = cur_blk->insts.data[ext_hi_idx].ops[0].u.vreg;
            if (cur_lo == cur_hi) continue;

            uint32_t folded_steps = 0u;
            for (uint32_t step = 0u; step < 32u; ++step) {
                if (cur_lo >= du_nv || cur_hi >= du_nv) break;
                if (use_cnt[cur_lo] != 1u || use_cnt[cur_hi] != 1u) break;

                /* Find the unique downstream consumers (u_lo, u_hi) in cur_blk. */
                uint32_t u_lo = UINT32_MAX, u_hi = UINT32_MAX;
                for (uint32_t k = ext_hi_idx + 1u; k < cur_blk->insts.len; ++k) {
                    const MInst *ins = &cur_blk->insts.data[k];
                    if (ins->op == MI_NOP) continue;
                    if (rv64_lmul2_is_cf(ins)) break;
                    for (uint8_t oi = 0u; oi < ins->op_count; ++oi) {
                        if (ins->ops[oi].kind == MOP_VREG && ins->ops[oi].is_use) {
                            if (ins->ops[oi].u.vreg == cur_lo && u_lo == UINT32_MAX) u_lo = k;
                            if (ins->ops[oi].u.vreg == cur_hi && u_hi == UINT32_MAX) u_hi = k;
                        }
                    }
                    if (u_lo != UINT32_MAX && u_hi != UINT32_MAX) break;
                }
                if (u_lo == UINT32_MAX && u_hi == UINT32_MAX) {
                    /* Follow up to 4 single-predecessor jump/copy trampoline blocks to the
                     * real epilogue block containing the LMUL=2 reduction/requant consumers. */
                    Rv64M2TrampInfo ti;
                    if (rv64_lmul2_find_tramp_epilogue(mf, cur_b, ext_hi_idx, cur_pair,
                                                       cur_lo, cur_hi, du_nv,
                                                       def_cnt, use_cnt, &ti)) {
                        MBlock *ep_blk = &mf->blocks.data[ti.ep_blk];
                        uint32_t eloc = (ep_blk->insts.len > 0u)
                                        ? ep_blk->insts.data[0].loc_idx
                                        : cur_blk->insts.data[ext_lo_idx].loc_idx;
                        rv64_lmul2_nop_inst(&cur_blk->insts.data[ext_lo_idx], du_nv, def_cnt, use_cnt);
                        rv64_lmul2_nop_inst(&cur_blk->insts.data[ext_hi_idx], du_nv, def_cnt, use_cnt);
                        if (ti.fwd_pc_blk != UINT32_MAX) {
                            MBlock *pcb = &mf->blocks.data[ti.fwd_pc_blk];
                            MInst *pci = &pcb->insts.data[ti.fwd_pc_idx];
                            const MPCopyBundle *old_pc = &mf->pcopies.data[pci->aux_id];
                            MVReg f_src_lo = old_pc->entries[ti.fwd_e_lo].src;
                            MVReg f_src_hi = old_pc->entries[ti.fwd_e_hi].src;
                            MVReg f_dst_lo = old_pc->entries[ti.fwd_e_lo].dst;
                            MVReg f_dst_hi = old_pc->entries[ti.fwd_e_hi].dst;
                            if (f_src_lo < du_nv && use_cnt[f_src_lo] > 0u) use_cnt[f_src_lo]--;
                            if (f_src_hi < du_nv && use_cnt[f_src_hi] > 0u) use_cnt[f_src_hi]--;
                            if (f_dst_lo < du_nv && def_cnt[f_dst_lo] > 0u) def_cnt[f_dst_lo]--;
                            if (f_dst_hi < du_nv && def_cnt[f_dst_hi] > 0u) def_cnt[f_dst_hi]--;
                            MPCopyEntry *ents = (MPCopyEntry *)malloc(((size_t)old_pc->count + 1u) * sizeof(MPCopyEntry));
                            if (!ents) abort();
                            uint32_t ncnt = 0u;
                            for (uint32_t e = 0u; e < old_pc->count; ++e) {
                                if (e != ti.fwd_e_lo && e != ti.fwd_e_hi) {
                                    ents[ncnt++] = old_pc->entries[e];
                                }
                            }
                            if (ncnt == 0u) {
                                *pci = minst_make(MI_NOP, 0u, pci->loc_idx);
                            } else {
                                pci->aux_id = mfunc_add_pcopy(mf, ents, ncnt);
                            }
                            free(ents);
                        }
                        MInst ex_pair[2] = {
                            rv64_make_m2_extract(ti.next_lo, cur_pair, false, eloc),
                            rv64_make_m2_extract(ti.next_hi, cur_pair, true,  eloc)
                        };
                        rv64_lmul2_insert_at(ep_blk, 0u, ex_pair, 2u, ti.ep_blk, du_nv,
                                             def_cnt, use_cnt, def_blk, def_idx);
                        if (ti.next_lo < du_nv) {
                            def_blk[ti.next_lo] = ti.ep_blk;
                            def_idx[ti.next_lo] = 0u;
                        }
                        if (ti.next_hi < du_nv) {
                            def_blk[ti.next_hi] = ti.ep_blk;
                            def_idx[ti.next_hi] = 1u;
                        }
                        cur_b      = ti.ep_blk;
                        cur_blk    = ep_blk;
                        cur_lo     = ti.next_lo;
                        cur_hi     = ti.next_hi;
                        ext_lo_idx = 0u;
                        ext_hi_idx = 1u;
                        folded_steps++;
                        continue;
                    }
                    break;
                }
                if (u_lo == UINT32_MAX || u_hi == UINT32_MAX || u_lo == u_hi) break;

                uint32_t min_u = (u_lo < u_hi) ? u_lo : u_hi;
                uint32_t max_u = (u_lo < u_hi) ? u_hi : u_lo;
                const MInst *lo = &cur_blk->insts.data[u_lo];
                const MInst *hi = &cur_blk->insts.data[u_hi];

                /* Case 1: Terminal narrowing TRUNC_W2H (4S -> 4H) + concat (8H) or adjacent 4H stores. */
                if (lo->op == MI_VEC_CVT && hi->op == MI_VEC_CVT &&
                    lo->arr == MARR_4H && hi->arr == MARR_4H &&
                    lo->aux_id == (uint32_t)PIR_VCVT_TRUNC_W2H &&
                    hi->aux_id == (uint32_t)PIR_VCVT_TRUNC_W2H &&
                    lo->op_count >= 2u && hi->op_count >= 2u &&
                    lo->ops[0].kind == MOP_VREG && hi->ops[0].kind == MOP_VREG &&
                    lo->ops[1].kind == MOP_VREG && hi->ops[1].kind == MOP_VREG &&
                    lo->ops[1].u.vreg == cur_lo && hi->ops[1].u.vreg == cur_hi) {
                    MVReg h_lo = lo->ops[0].u.vreg;
                    MVReg h_hi = hi->ops[0].u.vreg;
                    if (h_lo != h_hi && h_lo < du_nv && h_hi < du_nv &&
                        def_cnt[h_lo] == 1u && def_cnt[h_hi] == 1u) {
                        /* Subcase 1a: Concatenated into MARR_8H via copy + vslideup.vi 4. */
                        if (use_cnt[h_lo] == 1u && use_cnt[h_hi] == 2u) {
                            uint32_t sh_idx = UINT32_MAX;
                            for (uint32_t k = max_u + 1u; k < cur_blk->insts.len; ++k) {
                                const MInst *sh = &cur_blk->insts.data[k];
                                if (sh->op == MI_NOP) continue;
                                if (rv64_lmul2_is_cf(sh)) break;
                                if (sh->op == MI_VEC_SHUFFLE && sh->aux_id == 1u &&
                                    ((sh->arr == MARR_8H && sh->aux_width == 4u) ||
                                     (sh->arr == MARR_2D && sh->aux_width == 1u)) &&
                                    sh->op_count >= 3u &&
                                    sh->ops[0].kind == MOP_VREG && sh->ops[0].is_def && sh->ops[0].is_use &&
                                    sh->ops[1].kind == MOP_VREG && sh->ops[1].u.vreg == h_hi &&
                                    sh->ops[2].kind == MOP_VREG && sh->ops[2].u.vreg == h_hi) {
                                    sh_idx = k;
                                    break;
                                }
                            }
                            if (sh_idx != UINT32_MAX) {
                                MVReg h8 = cur_blk->insts.data[sh_idx].ops[0].u.vreg;
                                uint32_t copy_cat = UINT32_MAX;
                                MVReg copy_src = MVREG_NONE;
                                if (h8 < du_nv && def_cnt[h8] == 2u &&
                                    rv64_lmul2_find_pre_copy(cur_blk, sh_idx, h8, &copy_cat, &copy_src) &&
                                    copy_src == h_lo) {
                                    uint32_t sh_loc = cur_blk->insts.data[sh_idx].loc_idx;
                                    rv64_lmul2_nop_inst(&cur_blk->insts.data[ext_lo_idx], du_nv, def_cnt, use_cnt);
                                    rv64_lmul2_nop_inst(&cur_blk->insts.data[ext_hi_idx], du_nv, def_cnt, use_cnt);
                                    rv64_lmul2_nop_inst(&cur_blk->insts.data[u_lo], du_nv, def_cnt, use_cnt);
                                    rv64_lmul2_nop_inst(&cur_blk->insts.data[u_hi], du_nv, def_cnt, use_cnt);
                                    rv64_lmul2_nop_inst(&cur_blk->insts.data[copy_cat], du_nv, def_cnt, use_cnt);
                                    rv64_lmul2_nop_inst(&cur_blk->insts.data[sh_idx], du_nv, def_cnt, use_cnt);
                                    MInst cv8 = minst_make_2(MI_VEC_CVT, 16u, sh_loc,
                                                             mop_vreg_def(h8), mop_vreg_use(cur_pair));
                                    cv8.arr    = MARR_8H;
                                    cv8.aux_id = (uint32_t)PIR_VCVT_TRUNC_W2H;
                                    cur_blk->insts.data[sh_idx] = cv8;
                                    def_cnt[h8]++;
                                    folded_steps++;
                                    break;
                                }
                            }
                        }
                        /* Subcase 1b: Directly stored as two adjacent 8-byte MARR_4H stores. */
                        if (use_cnt[h_lo] == 1u && use_cnt[h_hi] == 1u) {
                            uint32_t st_lo = UINT32_MAX, st_hi = UINT32_MAX;
                            for (uint32_t k = max_u + 1u; k < cur_blk->insts.len; ++k) {
                                const MInst *st = &cur_blk->insts.data[k];
                                if (st->op == MI_NOP) continue;
                                if (rv64_lmul2_is_cf(st)) break;
                                if (st->op == MI_VEC_ST && st->arr == MARR_4H &&
                                    st->op_count == 3u && !st->is_volatile &&
                                    st->ops[0].kind == MOP_VREG) {
                                    if (st->ops[0].u.vreg == h_lo && st_lo == UINT32_MAX) st_lo = k;
                                    if (st->ops[0].u.vreg == h_hi && st_hi == UINT32_MAX) st_hi = k;
                                }
                            }
                            if (st_lo != UINT32_MAX && st_hi != UINT32_MAX && st_lo != st_hi) {
                                const MInst *s0 = &cur_blk->insts.data[st_lo];
                                const MInst *s1 = &cur_blk->insts.data[st_hi];
                                if (s0->ops[1].kind == MOP_VREG && s1->ops[1].kind == MOP_VREG &&
                                    s0->ops[1].u.vreg == s1->ops[1].u.vreg &&
                                    s0->ops[2].kind == MOP_IMM && s1->ops[2].kind == MOP_IMM &&
                                    s1->ops[2].u.imm == s0->ops[2].u.imm + 8) {
                                    MVReg base_v = s0->ops[1].u.vreg;
                                    uint32_t lo_s = (st_lo < st_hi) ? st_lo : st_hi;
                                    uint32_t hi_s = (st_lo < st_hi) ? st_hi : st_lo;
                                    bool mem_ok = true;
                                    for (uint32_t k = lo_s + 1u; k < hi_s && mem_ok; ++k) {
                                        const MInst *mid = &cur_blk->insts.data[k];
                                        if (rv64_lmul2_is_cf(mid) ||
                                            mid->op == MI_RV32_LD || mid->op == MI_RV32_FLD ||
                                            mid->op == MI_VEC_LD || mid->op == MI_LOAD_SLOT ||
                                            mid->op == MI_RV32_ST || mid->op == MI_RV32_FST ||
                                            mid->op == MI_VEC_ST || mid->op == MI_STORE_SLOT ||
                                            mid->op == MI_RV32_ATOMIC_RMW || mid->op == MI_RV32_ATOMIC_CAS ||
                                            mid->op == MI_RV32_FENCE) {
                                            mem_ok = false;
                                        }
                                        for (uint8_t oi = 0u; oi < mid->op_count && mem_ok; ++oi) {
                                            if (mid->ops[oi].kind == MOP_VREG && mid->ops[oi].is_def &&
                                                mid->ops[oi].u.vreg == base_v) {
                                                mem_ok = false;
                                            }
                                        }
                                    }
                                    if (mem_ok) {
                                        int64_t d0 = s0->ops[2].u.imm;
                                        uint32_t sloc = s0->loc_idx;
                                        MVReg h8 = mfunc_new_vreg(mf, MREG_CLASS_FP, 16u);
                                        rv64_lmul2_nop_inst(&cur_blk->insts.data[ext_lo_idx], du_nv, def_cnt, use_cnt);
                                        rv64_lmul2_nop_inst(&cur_blk->insts.data[ext_hi_idx], du_nv, def_cnt, use_cnt);
                                        rv64_lmul2_nop_inst(&cur_blk->insts.data[u_lo], du_nv, def_cnt, use_cnt);
                                        rv64_lmul2_nop_inst(&cur_blk->insts.data[u_hi], du_nv, def_cnt, use_cnt);
                                        rv64_lmul2_nop_inst(&cur_blk->insts.data[st_lo], du_nv, def_cnt, use_cnt);
                                        rv64_lmul2_nop_inst(&cur_blk->insts.data[st_hi], du_nv, def_cnt, use_cnt);
                                        MInst cv8 = minst_make_2(MI_VEC_CVT, 16u, sloc,
                                                                 mop_vreg_def(h8), mop_vreg_use(cur_pair));
                                        cv8.arr    = MARR_8H;
                                        cv8.aux_id = (uint32_t)PIR_VCVT_TRUNC_W2H;
                                        MInst st8 = minst_make_3(MI_VEC_ST, 16u, sloc,
                                                                 mop_vreg_use(h8), mop_vreg_use(base_v),
                                                                 mop_imm(d0));
                                        st8.arr       = MARR_8H;
                                        st8.aux_width = 2u;
                                        MInst pair_ins[2] = { cv8, st8 };
                                        rv64_lmul2_insert_at(cur_blk, hi_s, pair_ins, 2u, cur_b, du_nv,
                                                             def_cnt, use_cnt, def_blk, def_idx);
                                        folded_steps++;
                                        break;
                                    }
                                }
                            }
                        }
                    }
                    break;
                }

                /* Case 2: Terminal paired adjacent 16-byte MARR_4S stores -> single 32-byte MARR_8S store. */
                if (lo->op == MI_VEC_ST && hi->op == MI_VEC_ST &&
                    lo->arr == MARR_4S && hi->arr == MARR_4S &&
                    lo->op_count == 3u && hi->op_count == 3u &&
                    !lo->is_volatile && !hi->is_volatile &&
                    lo->ops[0].kind == MOP_VREG && hi->ops[0].kind == MOP_VREG &&
                    lo->ops[0].u.vreg == cur_lo && hi->ops[0].u.vreg == cur_hi &&
                    lo->ops[1].kind == MOP_VREG && hi->ops[1].kind == MOP_VREG &&
                    lo->ops[1].u.vreg == hi->ops[1].u.vreg &&
                    lo->ops[2].kind == MOP_IMM && hi->ops[2].kind == MOP_IMM &&
                    hi->ops[2].u.imm == lo->ops[2].u.imm + 16) {
                    MVReg base_v = lo->ops[1].u.vreg;
                    bool mem_ok = true;
                    for (uint32_t k = min_u + 1u; k < max_u && mem_ok; ++k) {
                        const MInst *mid = &cur_blk->insts.data[k];
                        if (rv64_lmul2_is_cf(mid) ||
                            mid->op == MI_RV32_LD || mid->op == MI_RV32_FLD ||
                            mid->op == MI_VEC_LD || mid->op == MI_LOAD_SLOT ||
                            mid->op == MI_RV32_ST || mid->op == MI_RV32_FST ||
                            mid->op == MI_VEC_ST || mid->op == MI_STORE_SLOT ||
                            mid->op == MI_RV32_ATOMIC_RMW || mid->op == MI_RV32_ATOMIC_CAS ||
                            mid->op == MI_RV32_FENCE) {
                            mem_ok = false;
                        }
                        for (uint8_t oi = 0u; oi < mid->op_count && mem_ok; ++oi) {
                            if (mid->ops[oi].kind == MOP_VREG && mid->ops[oi].is_def &&
                                mid->ops[oi].u.vreg == base_v) {
                                mem_ok = false;
                            }
                        }
                    }
                    if (mem_ok) {
                        int64_t d0    = lo->ops[2].u.imm;
                        uint32_t sloc = lo->loc_idx;
                        rv64_lmul2_nop_inst(&cur_blk->insts.data[ext_lo_idx], du_nv, def_cnt, use_cnt);
                        rv64_lmul2_nop_inst(&cur_blk->insts.data[ext_hi_idx], du_nv, def_cnt, use_cnt);
                        rv64_lmul2_nop_inst(&cur_blk->insts.data[u_lo], du_nv, def_cnt, use_cnt);
                        rv64_lmul2_nop_inst(&cur_blk->insts.data[u_hi], du_nv, def_cnt, use_cnt);
                        MInst st = minst_make_3(MI_VEC_ST, 32u, sloc,
                                                mop_vreg_use(cur_pair), mop_vreg_use(base_v), mop_imm(d0));
                        st.arr = MARR_8S;
                        cur_blk->insts.data[max_u] = st;
                        if (base_v < du_nv) use_cnt[base_v]++;
                        folded_steps++;
                        break;
                    }
                    break;
                }

                /* Case 3: Paired MI_VEC_FMA (vmacc.vv / vmacc.vx) with zero/splat accumulator. */
                if (lo->op == MI_VEC_FMA && hi->op == MI_VEC_FMA &&
                    lo->arr == MARR_4S && hi->arr == MARR_4S &&
                    lo->aux_id == hi->aux_id && (lo->aux_id == 1u || lo->aux_id == 2u) &&
                    lo->op_count >= 3u && hi->op_count >= 3u &&
                    lo->ops[0].kind == MOP_VREG && hi->ops[0].kind == MOP_VREG &&
                    lo->ops[0].is_def && lo->ops[0].is_use &&
                    hi->ops[0].is_def && hi->ops[0].is_use) {
                    MVReg dst_lo = lo->ops[0].u.vreg;
                    MVReg dst_hi = hi->ops[0].u.vreg;
                    uint32_t copy_lo = UINT32_MAX, copy_hi = UINT32_MAX;
                    MVReg acc_lo = MVREG_NONE, acc_hi = MVREG_NONE;
                    if (dst_lo != dst_hi && dst_lo < du_nv && dst_hi < du_nv &&
                        def_cnt[dst_lo] == 2u && def_cnt[dst_hi] == 2u &&
                        rv64_lmul2_find_pre_copy(cur_blk, u_lo, dst_lo, &copy_lo, &acc_lo) &&
                        rv64_lmul2_find_pre_copy(cur_blk, u_hi, dst_hi, &copy_hi, &acc_hi) &&
                        acc_lo == acc_hi) {
                        Rv64M2ScalarInfo acc_sc = rv64_lmul2_extract_splat_scalar(
                            mf, du_nv, def_cnt, def_blk, def_idx, acc_lo);
                        bool matched_other = false;
                        bool other_is_ld   = false;
                        bool other_is_vx   = false;
                        uint32_t ld_ilo = 0u, ld_ihi = 0u;
                        MOperand other_gp_op;
                        Rv64M2ScalarInfo other_sc;
                        memset(&other_gp_op, 0, sizeof(other_gp_op));
                        memset(&other_sc, 0, sizeof(other_sc));

                        if (acc_sc.ok && lo->aux_id == 2u) {
                            if (lo->ops[2].kind == MOP_VREG && hi->ops[2].kind == MOP_VREG &&
                                lo->ops[2].u.vreg == cur_lo && hi->ops[2].u.vreg == cur_hi &&
                                rv64_lmul2_same_gp_op(mf, cur_blk, min_u, max_u, &lo->ops[1], &hi->ops[1])) {
                                matched_other = true;
                                other_is_vx   = true;
                                other_gp_op   = lo->ops[1];
                            }
                        } else if (acc_sc.ok && lo->aux_id == 1u &&
                                   lo->ops[1].kind == MOP_VREG && lo->ops[2].kind == MOP_VREG &&
                                   hi->ops[1].kind == MOP_VREG && hi->ops[2].kind == MOP_VREG) {
                            MVReg olo = MVREG_NONE, ohi = MVREG_NONE;
                            if (lo->ops[1].u.vreg == cur_lo) olo = lo->ops[2].u.vreg;
                            else if (lo->ops[2].u.vreg == cur_lo) olo = lo->ops[1].u.vreg;
                            if (hi->ops[1].u.vreg == cur_hi) ohi = hi->ops[2].u.vreg;
                            else if (hi->ops[2].u.vreg == cur_hi) ohi = hi->ops[1].u.vreg;
                            if (olo != MVREG_NONE && ohi != MVREG_NONE) {
                                if (rv64_lmul2_can_fuse_pair_loads(mf, cur_b, du_nv, def_cnt, use_cnt,
                                                                   def_blk, def_idx, olo, ohi,
                                                                   u_lo, u_hi, &ld_ilo, &ld_ihi)) {
                                    matched_other = true;
                                    other_is_ld   = true;
                                } else if (olo == ohi) {
                                    other_sc = rv64_lmul2_extract_splat_scalar(
                                        mf, du_nv, def_cnt, def_blk, def_idx, olo);
                                    if (other_sc.ok) {
                                        matched_other = true;
                                        other_is_vx   = true;
                                    }
                                }
                            }
                        }

                        if (matched_other) {
                            const MOperand *ex0 = (!acc_sc.is_zero && !acc_sc.remat_imm) ? &acc_sc.gp_op : NULL;
                            const MOperand *ex1 = (other_is_vx && !other_sc.ok) ? &other_gp_op
                                                : (other_is_vx && other_sc.ok && !other_sc.is_zero && !other_sc.remat_imm)
                                                  ? &other_sc.gp_op : NULL;
                            MVReg dst_min = (min_u == u_lo) ? dst_lo : dst_hi;
                            uint32_t emit_pos = 0u;
                            if (rv64_lmul2_pick_emit_pos(cur_blk, cur_b, min_u, max_u, dst_min,
                                                         ex0, ex1, du_nv, def_blk, def_idx,
                                                         &emit_pos)) {
                                uint32_t floc = lo->loc_idx;
                                MVReg other_pair = MVREG_NONE;
                                if (other_is_ld) {
                                    other_pair = rv64_lmul2_fuse_pair_loads(
                                        mf, cur_blk, du_nv, def_cnt, use_cnt, ld_ilo, ld_ihi);
                                }
                                MVReg next_pair = mfunc_new_vreg(mf, MREG_CLASS_FP, 32u);
                                MInst emit_buf[6];
                                uint32_t ne = 0u;
                                MOperand o_op;
                                if (other_is_ld) {
                                    o_op = mop_vreg_use(other_pair);
                                } else if (other_sc.ok) {
                                    o_op = rv64_lmul2_emit_scalar_gp(mf, &other_sc, floc, emit_buf, &ne);
                                } else {
                                    o_op = other_gp_op;
                                }
                                if (acc_sc.is_zero) {
                                    MInst mul = minst_make_3(MI_VEC_MUL, 32u, floc,
                                                             mop_vreg_def(next_pair),
                                                             mop_vreg_use(cur_pair), o_op);
                                    mul.arr = MARR_8S;
                                    emit_buf[ne++] = mul;
                                } else {
                                    MOperand a_gp = rv64_lmul2_emit_scalar_gp(mf, &acc_sc, floc, emit_buf, &ne);
                                    MInst sp = minst_make_2(MI_VEC_SPLAT, 32u, floc,
                                                            mop_vreg_def(next_pair), a_gp);
                                    sp.arr    = MARR_8S;
                                    sp.aux_id = 0u;
                                    emit_buf[ne++] = sp;
                                    MInst fm = minst_make_3(MI_VEC_FMA, 32u, floc,
                                                            mop_vreg_defuse(next_pair),
                                                            o_op, mop_vreg_use(cur_pair));
                                    fm.arr    = MARR_8S;
                                    fm.aux_id = other_is_vx ? 2u : 1u;
                                    emit_buf[ne++] = fm;
                                }
                                uint32_t new_ext_lo = emit_pos + ne;
                                emit_buf[ne++] = rv64_make_m2_extract(dst_lo, next_pair, false, floc);
                                uint32_t new_ext_hi = emit_pos + ne;
                                emit_buf[ne++] = rv64_make_m2_extract(dst_hi, next_pair, true,  floc);

                                rv64_lmul2_nop_inst(&cur_blk->insts.data[ext_lo_idx], du_nv, def_cnt, use_cnt);
                                rv64_lmul2_nop_inst(&cur_blk->insts.data[ext_hi_idx], du_nv, def_cnt, use_cnt);
                                rv64_lmul2_nop_inst(&cur_blk->insts.data[copy_lo], du_nv, def_cnt, use_cnt);
                                rv64_lmul2_nop_inst(&cur_blk->insts.data[u_lo], du_nv, def_cnt, use_cnt);
                                rv64_lmul2_nop_inst(&cur_blk->insts.data[copy_hi], du_nv, def_cnt, use_cnt);
                                rv64_lmul2_nop_inst(&cur_blk->insts.data[u_hi], du_nv, def_cnt, use_cnt);

                                rv64_lmul2_insert_at(cur_blk, emit_pos, emit_buf, ne, cur_b, du_nv,
                                                     def_cnt, use_cnt, def_blk, def_idx);
                                cur_pair   = next_pair;
                                cur_lo     = dst_lo;
                                cur_hi     = dst_hi;
                                ext_lo_idx = new_ext_lo;
                                ext_hi_idx = new_ext_hi;
                                folded_steps++;
                                continue;
                            }
                        }
                    }
                    break;
                }

                /* Case 4: Paired MI_VEC_WMACC aux_id==3 (vwadd.wv / vwaddu.wv, e.g. pw_conv residual). */
                if (lo->op == MI_VEC_WMACC && hi->op == MI_VEC_WMACC &&
                    lo->arr == MARR_4S && hi->arr == MARR_4S && lo->aux_id == 3u) {
                    Rv64M2Tap tap;
                    if (rv64_lmul2_match_pair(mf, cur_blk, def_cnt, def_blk, def_idx, u_lo, u_hi, &tap) &&
                        tap.aux_id == 3u && tap.in_lo == cur_lo && tap.in_hi == cur_hi) {
                        MVReg dst_min = (min_u == u_lo) ? tap.out_lo : tap.out_hi;
                        uint32_t emit_pos = 0u;
                        if (rv64_lmul2_pick_emit_pos(cur_blk, cur_b, min_u, max_u, dst_min,
                                                     &tap.w_op1, NULL, du_nv, def_blk, def_idx,
                                                     &emit_pos)) {
                            MVReg next_pair = mfunc_new_vreg(mf, MREG_CLASS_FP, 32u);
                            MInst wa = minst_make_3(MI_VEC_WMACC, 32u, tap.loc,
                                                    mop_vreg_def(next_pair),
                                                    tap.w_op1, mop_vreg_use(cur_pair));
                            wa.arr       = MARR_8S;
                            wa.aux_id    = 3u;
                            wa.is_signed = tap.is_signed;
                            MInst emit_buf[3] = {
                                wa,
                                rv64_make_m2_extract(tap.out_lo, next_pair, false, tap.loc),
                                rv64_make_m2_extract(tap.out_hi, next_pair, true,  tap.loc)
                            };
                            rv64_lmul2_nop_inst(&cur_blk->insts.data[ext_lo_idx], du_nv, def_cnt, use_cnt);
                            rv64_lmul2_nop_inst(&cur_blk->insts.data[ext_hi_idx], du_nv, def_cnt, use_cnt);
                            rv64_lmul2_nop_inst(&cur_blk->insts.data[u_lo], du_nv, def_cnt, use_cnt);
                            rv64_lmul2_nop_inst(&cur_blk->insts.data[u_hi], du_nv, def_cnt, use_cnt);
                            rv64_lmul2_insert_at(cur_blk, emit_pos, emit_buf, 3u, cur_b, du_nv,
                                                 def_cnt, use_cnt, def_blk, def_idx);
                            cur_pair   = next_pair;
                            cur_lo     = tap.out_lo;
                            cur_hi     = tap.out_hi;
                            ext_lo_idx = emit_pos + 1u;
                            ext_hi_idx = emit_pos + 2u;
                            folded_steps++;
                            continue;
                        }
                    }
                    break;
                }

                /* Case 5: Paired MI_VEC_SELECT (aux_id 1..4: vmin/vmax/vminu/vmaxu). */
                if (lo->op == MI_VEC_SELECT && hi->op == MI_VEC_SELECT &&
                    lo->arr == MARR_4S && hi->arr == MARR_4S &&
                    lo->aux_id == hi->aux_id && lo->aux_id >= 1u && lo->aux_id <= 4u &&
                    lo->op_count >= 3u && hi->op_count >= 3u &&
                    lo->ops[0].kind == MOP_VREG && hi->ops[0].kind == MOP_VREG) {
                    MVReg dst_lo = lo->ops[0].u.vreg;
                    MVReg dst_hi = hi->ops[0].u.vreg;
                    if (dst_lo != dst_hi && dst_lo < du_nv && dst_hi < du_nv &&
                        def_cnt[dst_lo] == 1u && def_cnt[dst_hi] == 1u) {
                        bool matched = false;
                        bool rhs_is_ld = false;
                        bool rhs_is_vx = false;
                        uint32_t ld_ilo = 0u, ld_ihi = 0u;
                        MOperand rhs_gp;
                        Rv64M2ScalarInfo rhs_sc;
                        memset(&rhs_gp, 0, sizeof(rhs_gp));
                        memset(&rhs_sc, 0, sizeof(rhs_sc));

                        if (rv64_lmul2_is_gp_operand(mf, &lo->ops[2])) {
                            if (lo->ops[1].kind == MOP_VREG && hi->ops[1].kind == MOP_VREG &&
                                lo->ops[1].u.vreg == cur_lo && hi->ops[1].u.vreg == cur_hi &&
                                rv64_lmul2_same_gp_op(mf, cur_blk, min_u, max_u, &lo->ops[2], &hi->ops[2])) {
                                matched   = true;
                                rhs_is_vx = true;
                                rhs_gp    = lo->ops[2];
                            }
                        } else if (lo->ops[1].kind == MOP_VREG && lo->ops[2].kind == MOP_VREG &&
                                   hi->ops[1].kind == MOP_VREG && hi->ops[2].kind == MOP_VREG) {
                            MVReg rlo = MVREG_NONE, rhi = MVREG_NONE;
                            if (lo->ops[1].u.vreg == cur_lo) rlo = lo->ops[2].u.vreg;
                            else if (lo->ops[2].u.vreg == cur_lo) rlo = lo->ops[1].u.vreg;
                            if (hi->ops[1].u.vreg == cur_hi) rhi = hi->ops[2].u.vreg;
                            else if (hi->ops[2].u.vreg == cur_hi) rhi = hi->ops[1].u.vreg;
                            if (rlo != MVREG_NONE && rhi != MVREG_NONE) {
                                if (rlo == rhi) {
                                    rhs_sc = rv64_lmul2_extract_splat_scalar(
                                        mf, du_nv, def_cnt, def_blk, def_idx, rlo);
                                    if (rhs_sc.ok) {
                                        matched   = true;
                                        rhs_is_vx = true;
                                    }
                                } else if (rv64_lmul2_can_fuse_pair_loads(mf, cur_b, du_nv, def_cnt, use_cnt,
                                                                          def_blk, def_idx, rlo, rhi,
                                                                          u_lo, u_hi, &ld_ilo, &ld_ihi)) {
                                    matched   = true;
                                    rhs_is_ld = true;
                                }
                            }
                        }

                        if (matched) {
                            const MOperand *ex0 = (rhs_is_vx && !rhs_sc.ok) ? &rhs_gp
                                                : (rhs_is_vx && rhs_sc.ok && !rhs_sc.is_zero && !rhs_sc.remat_imm)
                                                  ? &rhs_sc.gp_op : NULL;
                            MVReg dst_min = (min_u == u_lo) ? dst_lo : dst_hi;
                            uint32_t emit_pos = 0u;
                            if (rv64_lmul2_pick_emit_pos(cur_blk, cur_b, min_u, max_u, dst_min,
                                                         ex0, NULL, du_nv, def_blk, def_idx,
                                                         &emit_pos)) {
                                uint32_t sloc = lo->loc_idx;
                                uint32_t aid  = lo->aux_id;
                                MVReg rhs_pair = MVREG_NONE;
                                if (rhs_is_ld) {
                                    rhs_pair = rv64_lmul2_fuse_pair_loads(
                                        mf, cur_blk, du_nv, def_cnt, use_cnt, ld_ilo, ld_ihi);
                                }
                                MVReg next_pair = mfunc_new_vreg(mf, MREG_CLASS_FP, 32u);
                                MInst emit_buf[4];
                                uint32_t ne = 0u;
                                MOperand r_op;
                                if (rhs_is_ld) {
                                    r_op = mop_vreg_use(rhs_pair);
                                } else if (rhs_sc.ok) {
                                    r_op = rv64_lmul2_emit_scalar_gp(mf, &rhs_sc, sloc, emit_buf, &ne);
                                } else {
                                    r_op = rhs_gp;
                                }
                                MInst sel = minst_make_3(MI_VEC_SELECT, 32u, sloc,
                                                         mop_vreg_def(next_pair),
                                                         mop_vreg_use(cur_pair), r_op);
                                sel.arr    = MARR_8S;
                                sel.aux_id = aid;
                                emit_buf[ne++] = sel;
                                uint32_t new_ext_lo = emit_pos + ne;
                                emit_buf[ne++] = rv64_make_m2_extract(dst_lo, next_pair, false, sloc);
                                uint32_t new_ext_hi = emit_pos + ne;
                                emit_buf[ne++] = rv64_make_m2_extract(dst_hi, next_pair, true,  sloc);

                                rv64_lmul2_nop_inst(&cur_blk->insts.data[ext_lo_idx], du_nv, def_cnt, use_cnt);
                                rv64_lmul2_nop_inst(&cur_blk->insts.data[ext_hi_idx], du_nv, def_cnt, use_cnt);
                                rv64_lmul2_nop_inst(&cur_blk->insts.data[u_lo], du_nv, def_cnt, use_cnt);
                                rv64_lmul2_nop_inst(&cur_blk->insts.data[u_hi], du_nv, def_cnt, use_cnt);
                                rv64_lmul2_insert_at(cur_blk, emit_pos, emit_buf, ne, cur_b, du_nv,
                                                     def_cnt, use_cnt, def_blk, def_idx);
                                cur_pair   = next_pair;
                                cur_lo     = dst_lo;
                                cur_hi     = dst_hi;
                                ext_lo_idx = new_ext_lo;
                                ext_hi_idx = new_ext_hi;
                                folded_steps++;
                                continue;
                            }
                        }
                    }
                    break;
                }

                /* Case 6: Paired unary MI_VEC_NEG (MARR_4S -> MARR_8S). */
                if (lo->op == MI_VEC_NEG && hi->op == MI_VEC_NEG &&
                    lo->arr == MARR_4S && hi->arr == MARR_4S &&
                    lo->op_count >= 2u && hi->op_count >= 2u &&
                    lo->ops[0].kind == MOP_VREG && hi->ops[0].kind == MOP_VREG &&
                    lo->ops[1].kind == MOP_VREG && hi->ops[1].kind == MOP_VREG &&
                    lo->ops[1].u.vreg == cur_lo && hi->ops[1].u.vreg == cur_hi) {
                    MVReg dst_lo = lo->ops[0].u.vreg;
                    MVReg dst_hi = hi->ops[0].u.vreg;
                    if (dst_lo != dst_hi && dst_lo < du_nv && dst_hi < du_nv &&
                        def_cnt[dst_lo] == 1u && def_cnt[dst_hi] == 1u) {
                        uint32_t nloc = lo->loc_idx;
                        MVReg next_pair = mfunc_new_vreg(mf, MREG_CLASS_FP, 32u);
                        MInst ng = minst_make_2(MI_VEC_NEG, 32u, nloc,
                                                mop_vreg_def(next_pair), mop_vreg_use(cur_pair));
                        ng.arr = MARR_8S;
                        MInst emit_buf[3] = {
                            ng,
                            rv64_make_m2_extract(dst_lo, next_pair, false, nloc),
                            rv64_make_m2_extract(dst_hi, next_pair, true,  nloc)
                        };
                        rv64_lmul2_nop_inst(&cur_blk->insts.data[ext_lo_idx], du_nv, def_cnt, use_cnt);
                        rv64_lmul2_nop_inst(&cur_blk->insts.data[ext_hi_idx], du_nv, def_cnt, use_cnt);
                        rv64_lmul2_nop_inst(&cur_blk->insts.data[u_lo], du_nv, def_cnt, use_cnt);
                        rv64_lmul2_nop_inst(&cur_blk->insts.data[u_hi], du_nv, def_cnt, use_cnt);
                        rv64_lmul2_insert_at(cur_blk, min_u, emit_buf, 3u, cur_b, du_nv,
                                             def_cnt, use_cnt, def_blk, def_idx);
                        cur_pair   = next_pair;
                        cur_lo     = dst_lo;
                        cur_hi     = dst_hi;
                        ext_lo_idx = min_u + 1u;
                        ext_hi_idx = min_u + 2u;
                        folded_steps++;
                        continue;
                    }
                    break;
                }

                /* Case 7: Paired ALU/shift/bitwise ops (ADD/SUB/MUL/SHL/SHR/SAR/AND/OR/XOR). */
                if (lo->op == hi->op && lo->arr == MARR_4S && hi->arr == MARR_4S &&
                    lo->aux_id == hi->aux_id && lo->op_count >= 3u && hi->op_count >= 3u &&
                    (lo->op == MI_VEC_ADD || lo->op == MI_VEC_SUB || lo->op == MI_VEC_MUL ||
                     lo->op == MI_VEC_SHL || lo->op == MI_VEC_SHR || lo->op == MI_VEC_SAR ||
                     lo->op == MI_VEC_AND || lo->op == MI_VEC_OR  || lo->op == MI_VEC_XOR) &&
                    lo->ops[0].kind == MOP_VREG && hi->ops[0].kind == MOP_VREG) {
                    MVReg dst_lo = lo->ops[0].u.vreg;
                    MVReg dst_hi = hi->ops[0].u.vreg;
                    if (dst_lo != dst_hi && dst_lo < du_nv && dst_hi < du_nv &&
                        def_cnt[dst_lo] == 1u && def_cnt[dst_hi] == 1u) {
                        MOpcode bop = lo->op;
                        uint32_t baux = lo->aux_id;
                        bool is_comm = (bop == MI_VEC_ADD || bop == MI_VEC_MUL ||
                                        bop == MI_VEC_AND || bop == MI_VEC_OR || bop == MI_VEC_XOR);
                        bool matched   = false;
                        bool is_imm    = false;
                        bool rhs_is_ld = false;
                        bool rhs_is_vx = false;
                        bool sub_rev   = false;
                        int64_t imm_v  = 0;
                        uint32_t ld_ilo = 0u, ld_ihi = 0u;
                        MOperand rhs_gp;
                        Rv64M2ScalarInfo rhs_sc;
                        memset(&rhs_gp, 0, sizeof(rhs_gp));
                        memset(&rhs_sc, 0, sizeof(rhs_sc));

                        if (lo->ops[2].kind == MOP_IMM && hi->ops[2].kind == MOP_IMM) {
                            if (lo->ops[1].kind == MOP_VREG && hi->ops[1].kind == MOP_VREG &&
                                lo->ops[1].u.vreg == cur_lo && hi->ops[1].u.vreg == cur_hi &&
                                lo->ops[2].u.imm == hi->ops[2].u.imm) {
                                matched = true;
                                is_imm  = true;
                                imm_v   = lo->ops[2].u.imm;
                            }
                        } else if (rv64_lmul2_is_gp_operand(mf, &lo->ops[2])) {
                            if (lo->ops[1].kind == MOP_VREG && hi->ops[1].kind == MOP_VREG &&
                                lo->ops[1].u.vreg == cur_lo && hi->ops[1].u.vreg == cur_hi &&
                                rv64_lmul2_same_gp_op(mf, cur_blk, min_u, max_u, &lo->ops[2], &hi->ops[2])) {
                                matched   = true;
                                rhs_is_vx = true;
                                rhs_gp    = lo->ops[2];
                            }
                        } else if (lo->ops[1].kind == MOP_VREG && lo->ops[2].kind == MOP_VREG &&
                                   hi->ops[1].kind == MOP_VREG && hi->ops[2].kind == MOP_VREG) {
                            MVReg rlo = MVREG_NONE, rhi = MVREG_NONE;
                            if (lo->ops[1].u.vreg == cur_lo && hi->ops[1].u.vreg == cur_hi) {
                                rlo = lo->ops[2].u.vreg;
                                rhi = hi->ops[2].u.vreg;
                            } else if (is_comm) {
                                if (lo->ops[1].u.vreg == cur_lo) rlo = lo->ops[2].u.vreg;
                                else if (lo->ops[2].u.vreg == cur_lo) rlo = lo->ops[1].u.vreg;
                                if (hi->ops[1].u.vreg == cur_hi) rhi = hi->ops[2].u.vreg;
                                else if (hi->ops[2].u.vreg == cur_hi) rhi = hi->ops[1].u.vreg;
                            } else if (bop == MI_VEC_SUB &&
                                       lo->ops[2].u.vreg == cur_lo && hi->ops[2].u.vreg == cur_hi) {
                                rlo = lo->ops[1].u.vreg;
                                rhi = hi->ops[1].u.vreg;
                                sub_rev = true;
                            }
                            if (rlo != MVREG_NONE && rhi != MVREG_NONE) {
                                if (rlo == rhi) {
                                    rhs_sc = rv64_lmul2_extract_splat_scalar(
                                        mf, du_nv, def_cnt, def_blk, def_idx, rlo);
                                    if (rhs_sc.ok) {
                                        matched   = true;
                                        rhs_is_vx = true;
                                        if (sub_rev) baux = 1u; /* vrsub.vx / vrsub.vi */
                                    }
                                } else if (rv64_lmul2_can_fuse_pair_loads(mf, cur_b, du_nv, def_cnt, use_cnt,
                                                                          def_blk, def_idx, rlo, rhi,
                                                                          u_lo, u_hi, &ld_ilo, &ld_ihi)) {
                                    matched   = true;
                                    rhs_is_ld = true;
                                }
                            }
                        }

                        if (matched) {
                            const MOperand *ex0 = (rhs_is_vx && !rhs_sc.ok) ? &rhs_gp
                                                : (rhs_is_vx && rhs_sc.ok && !rhs_sc.is_zero && !rhs_sc.remat_imm)
                                                  ? &rhs_sc.gp_op : NULL;
                            MVReg dst_min = (min_u == u_lo) ? dst_lo : dst_hi;
                            uint32_t emit_pos = 0u;
                            if (rv64_lmul2_pick_emit_pos(cur_blk, cur_b, min_u, max_u, dst_min,
                                                         ex0, NULL, du_nv, def_blk, def_idx,
                                                         &emit_pos)) {
                                uint32_t aloc = lo->loc_idx;
                                MVReg rhs_pair = MVREG_NONE;
                                if (rhs_is_ld) {
                                    rhs_pair = rv64_lmul2_fuse_pair_loads(
                                        mf, cur_blk, du_nv, def_cnt, use_cnt, ld_ilo, ld_ihi);
                                }
                                MVReg next_pair = mfunc_new_vreg(mf, MREG_CLASS_FP, 32u);
                                MInst emit_buf[4];
                                uint32_t ne = 0u;
                                MOperand op1 = mop_vreg_use(cur_pair);
                                MOperand op2;
                                if (is_imm) {
                                    op2 = mop_imm(imm_v);
                                } else if (rhs_is_ld) {
                                    if (sub_rev) {
                                        op1 = mop_vreg_use(rhs_pair);
                                        op2 = mop_vreg_use(cur_pair);
                                    } else {
                                        op2 = mop_vreg_use(rhs_pair);
                                    }
                                } else if (rhs_sc.ok) {
                                    /* Prefer .vi when immediate fits RVV 5-bit range. */
                                    bool use_vi = false;
                                    int64_t cval = rhs_sc.is_zero ? 0 : rhs_sc.imm_val;
                                    if (rhs_sc.is_zero || rhs_sc.remat_imm) {
                                        if ((bop == MI_VEC_ADD || bop == MI_VEC_AND ||
                                             bop == MI_VEC_OR  || bop == MI_VEC_XOR ||
                                             (bop == MI_VEC_SUB && sub_rev)) &&
                                            cval >= -16 && cval <= 15) {
                                            use_vi = true;
                                        } else if ((bop == MI_VEC_SHL || bop == MI_VEC_SHR ||
                                                    bop == MI_VEC_SAR) &&
                                                   cval >= 0 && cval <= 31) {
                                            use_vi = true;
                                        }
                                    }
                                    op2 = use_vi ? mop_imm(cval)
                                                 : rv64_lmul2_emit_scalar_gp(mf, &rhs_sc, aloc, emit_buf, &ne);
                                } else {
                                    op2 = rhs_gp;
                                }
                                MInst bi = minst_make_3(bop, 32u, aloc,
                                                        mop_vreg_def(next_pair), op1, op2);
                                bi.arr    = MARR_8S;
                                bi.aux_id = baux;
                                emit_buf[ne++] = bi;
                                uint32_t new_ext_lo = emit_pos + ne;
                                emit_buf[ne++] = rv64_make_m2_extract(dst_lo, next_pair, false, aloc);
                                uint32_t new_ext_hi = emit_pos + ne;
                                emit_buf[ne++] = rv64_make_m2_extract(dst_hi, next_pair, true,  aloc);

                                rv64_lmul2_nop_inst(&cur_blk->insts.data[ext_lo_idx], du_nv, def_cnt, use_cnt);
                                rv64_lmul2_nop_inst(&cur_blk->insts.data[ext_hi_idx], du_nv, def_cnt, use_cnt);
                                rv64_lmul2_nop_inst(&cur_blk->insts.data[u_lo], du_nv, def_cnt, use_cnt);
                                rv64_lmul2_nop_inst(&cur_blk->insts.data[u_hi], du_nv, def_cnt, use_cnt);
                                rv64_lmul2_insert_at(cur_blk, emit_pos, emit_buf, ne, cur_b, du_nv,
                                                     def_cnt, use_cnt, def_blk, def_idx);
                                cur_pair   = next_pair;
                                cur_lo     = dst_lo;
                                cur_hi     = dst_hi;
                                ext_lo_idx = new_ext_lo;
                                ext_hi_idx = new_ext_hi;
                                folded_steps++;
                                continue;
                            }
                        }
                    }
                    break;
                }

                /* Case 8: Paired pure 16B MI_COPY forwarding (dst_lo = copy(cur_lo)). */
                if (lo->op == MI_COPY && hi->op == MI_COPY &&
                    lo->width == 16u && hi->width == 16u &&
                    lo->op_count == 2u && hi->op_count == 2u &&
                    lo->ops[0].kind == MOP_VREG && hi->ops[0].kind == MOP_VREG &&
                    lo->ops[1].kind == MOP_VREG && hi->ops[1].kind == MOP_VREG &&
                    lo->ops[1].u.vreg == cur_lo && hi->ops[1].u.vreg == cur_hi) {
                    MVReg dst_lo = lo->ops[0].u.vreg;
                    MVReg dst_hi = hi->ops[0].u.vreg;
                    if (dst_lo != dst_hi && dst_lo < du_nv && dst_hi < du_nv &&
                        def_cnt[dst_lo] == 1u && def_cnt[dst_hi] == 1u) {
                        uint32_t cloc = lo->loc_idx;
                        MInst emit_buf[2] = {
                            rv64_make_m2_extract(dst_lo, cur_pair, false, cloc),
                            rv64_make_m2_extract(dst_hi, cur_pair, true,  cloc)
                        };
                        rv64_lmul2_nop_inst(&cur_blk->insts.data[ext_lo_idx], du_nv, def_cnt, use_cnt);
                        rv64_lmul2_nop_inst(&cur_blk->insts.data[ext_hi_idx], du_nv, def_cnt, use_cnt);
                        rv64_lmul2_nop_inst(&cur_blk->insts.data[u_lo], du_nv, def_cnt, use_cnt);
                        rv64_lmul2_nop_inst(&cur_blk->insts.data[u_hi], du_nv, def_cnt, use_cnt);
                        rv64_lmul2_insert_at(cur_blk, min_u, emit_buf, 2u, cur_b, du_nv,
                                             def_cnt, use_cnt, def_blk, def_idx);
                        cur_lo     = dst_lo;
                        cur_hi     = dst_hi;
                        ext_lo_idx = min_u;
                        ext_hi_idx = min_u + 1u;
                        folded_steps++;
                        continue;
                    }
                    break;
                }

                break;
            }

            if (folded_steps > 0u) {
                rv64_lmul2_build_defuse(mf, &def_cnt, &use_cnt, &def_blk, &def_idx, &cap);
                du_nv = mf->vregs.len;
            }
        }
    }

    /* Phase C: Global dead vslidedown.vi / dead 16B FP copy / dead MI_VEC_ZERO / SPLAT / LI sweep. */
    for (uint32_t pass = 0u; pass < 3u; ++pass) {
        rv64_lmul2_build_defuse(mf, &def_cnt, &use_cnt, &def_blk, &def_idx, &cap);
        bool any = false;
        uint32_t nv = mf->vregs.len;
        for (uint32_t b = 0u; b < nb; ++b) {
            MBlock *blk = &mf->blocks.data[b];
            for (uint32_t i = 0u; i < blk->insts.len; ++i) {
                MInst *ins = &blk->insts.data[i];
                bool is_dead_cand =
                    (ins->op == MI_VEC_SHUFFLE && ins->arr == MARR_8H &&
                     ins->aux_id == 0u && ins->aux_width == 4u) ||
                    (ins->op == MI_COPY && ins->width == 16u) ||
                    (ins->op == MI_VEC_ZERO && ins->width == 16u) ||
                    (ins->op == MI_VEC_SPLAT && ins->width == 16u) ||
                    (ins->op == MI_RV32_LI);
                if (!is_dead_cand || ins->op_count < 1u ||
                    ins->ops[0].kind != MOP_VREG || !ins->ops[0].is_def || ins->ops[0].is_use) {
                    continue;
                }
                MVReg dv = ins->ops[0].u.vreg;
                if (dv < nv && mf->vregs.data[dv].fixed_preg == MREG_NONE && use_cnt[dv] == 0u) {
                    *ins = minst_make(MI_NOP, 0u, ins->loc_idx);
                    any = true;
                }
            }
        }
        if (!any) break;
    }

    /* Phase D: Dependency-safe local RVV vtype-clustering scheduler.
     * Groups adjacent data-independent pure RVV ops with identical (vl, sew, lmul)
     * (e.g. paired vmax.vx + vnsrl.wi in requantization) to eliminate redundant vsetivli. */
    for (uint32_t b = 0u; b < nb; ++b) {
        MBlock *blk = &mf->blocks.data[b];
        if (blk->insts.len < 3u) continue;
        for (uint32_t i = 0u; i + 2u < blk->insts.len; ++i) {
            uint32_t k_a = 0u;
            const MInst *ia = &blk->insts.data[i];
            if (ia->op == MI_NOP || ia->arr == MARR_NONE) continue;
            /* Compute (vl, sew, lmul) key for pure non-v0-clobbering RVV ops. */
            bool ok_a = false;
            bool m2_a = (ia->width == 32u || pir_isel_vec_arr_mem_bytes(ia->arr) == 32u);
            if (ia->op == MI_VEC_ADD || ia->op == MI_VEC_SUB || ia->op == MI_VEC_MUL ||
                ia->op == MI_VEC_NEG || ia->op == MI_VEC_SHL || ia->op == MI_VEC_SHR ||
                ia->op == MI_VEC_SAR || ia->op == MI_VEC_FADD || ia->op == MI_VEC_FSUB ||
                ia->op == MI_VEC_FMUL || ia->op == MI_VEC_FDIV || ia->op == MI_VEC_FMA) {
                uint32_t vl = pir_isel_vec_arr_lanes(ia->arr);
                uint32_t eb = pir_isel_vec_arr_elem_bytes(ia->arr);
                uint32_t lm = m2_a ? 1u : 0u;
                k_a = (vl << 16u) | ((eb * 8u) << 8u) | lm;
                ok_a = true;
            } else if (ia->op == MI_VEC_SELECT && ia->aux_id >= 1u && ia->aux_id <= 4u) {
                uint32_t vl = pir_isel_vec_arr_lanes(ia->arr);
                uint32_t eb = pir_isel_vec_arr_elem_bytes(ia->arr);
                uint32_t lm = m2_a ? 1u : (eb * vl == 8u) ? 7u : 0u;
                k_a = (vl << 16u) | ((eb * 8u) << 8u) | lm;
                ok_a = true;
            } else if (ia->op == MI_VEC_CVT) {
                PirVecCvtKind ck = (PirVecCvtKind)ia->aux_id;
                uint32_t vl = pir_isel_vec_arr_lanes(ia->arr);
                if (ck == PIR_VCVT_TRUNC_H2B || ck == PIR_VCVT_TRUNC_W2H || ck == PIR_VCVT_TRUNC_D2W) {
                    uint32_t sew = (ck == PIR_VCVT_TRUNC_H2B) ? 8u : (ck == PIR_VCVT_TRUNC_W2H) ? 16u : 32u;
                    uint32_t lm  = (vl * (sew / 8u) == 16u) ? 0u : 7u;
                    k_a = (vl << 16u) | (sew << 8u) | lm;
                    ok_a = true;
                }
            }
            if (!ok_a) continue;

            /* Scan a small window [i+1 .. i+4] for a matching-key instruction after a differing-key op. */
            bool saw_diff = false;
            uint32_t wlim = (i + 5u < blk->insts.len) ? (i + 5u) : blk->insts.len;
            for (uint32_t j = i + 1u; j < wlim; ++j) {
                const MInst *ij = &blk->insts.data[j];
                if (ij->op == MI_NOP) continue;
                bool pure_mid = false;
                uint32_t k_j = 0u;
                bool has_key_j = false;
                bool m2_j = (ij->width == 32u ||
                             (ij->arr != MARR_NONE && pir_isel_vec_arr_mem_bytes(ij->arr) == 32u));
                if (ij->op == MI_VEC_ADD || ij->op == MI_VEC_SUB || ij->op == MI_VEC_MUL ||
                    ij->op == MI_VEC_NEG || ij->op == MI_VEC_SHL || ij->op == MI_VEC_SHR ||
                    ij->op == MI_VEC_SAR || ij->op == MI_VEC_FADD || ij->op == MI_VEC_FSUB ||
                    ij->op == MI_VEC_FMUL || ij->op == MI_VEC_FDIV || ij->op == MI_VEC_FMA) {
                    uint32_t vl = pir_isel_vec_arr_lanes(ij->arr);
                    uint32_t eb = pir_isel_vec_arr_elem_bytes(ij->arr);
                    uint32_t lm = m2_j ? 1u : 0u;
                    k_j = (vl << 16u) | ((eb * 8u) << 8u) | lm;
                    pure_mid = true; has_key_j = true;
                } else if (ij->op == MI_VEC_SELECT && ij->aux_id >= 1u && ij->aux_id <= 4u) {
                    uint32_t vl = pir_isel_vec_arr_lanes(ij->arr);
                    uint32_t eb = pir_isel_vec_arr_elem_bytes(ij->arr);
                    uint32_t lm = m2_j ? 1u : (eb * vl == 8u) ? 7u : 0u;
                    k_j = (vl << 16u) | ((eb * 8u) << 8u) | lm;
                    pure_mid = true; has_key_j = true;
                } else if (ij->op == MI_VEC_CVT) {
                    PirVecCvtKind ck = (PirVecCvtKind)ij->aux_id;
                    uint32_t vl = pir_isel_vec_arr_lanes(ij->arr);
                    if (ck == PIR_VCVT_TRUNC_H2B || ck == PIR_VCVT_TRUNC_W2H || ck == PIR_VCVT_TRUNC_D2W) {
                        uint32_t sew = (ck == PIR_VCVT_TRUNC_H2B) ? 8u : (ck == PIR_VCVT_TRUNC_W2H) ? 16u : 32u;
                        uint32_t lm  = (vl * (sew / 8u) == 16u) ? 0u : 7u;
                        k_j = (vl << 16u) | (sew << 8u) | lm;
                        pure_mid = true; has_key_j = true;
                    }
                } else if (ij->op == MI_COPY && (ij->width == 16u || ij->width == 32u)) {
                    pure_mid = true;
                }
                if (!pure_mid) break;
                if (has_key_j && k_j == k_a) {
                    if (!saw_diff) break;
                    /* Check ij has zero RAW/WAR/WAW dependence on blk[i+1 .. j-1]. */
                    bool dep = false;
                    for (uint32_t m = i + 1u; m < j && !dep; ++m) {
                        const MInst *im = &blk->insts.data[m];
                        if (im->op == MI_NOP) continue;
                        for (uint8_t oj = 0u; oj < ij->op_count && !dep; ++oj) {
                            const MOperand *opj = &ij->ops[oj];
                            if (opj->kind != MOP_VREG && opj->kind != MOP_PREG) continue;
                            for (uint8_t om = 0u; om < im->op_count && !dep; ++om) {
                                const MOperand *opm = &im->ops[om];
                                if (opm->kind != opj->kind) continue;
                                bool same = (opj->kind == MOP_VREG)
                                            ? (opj->u.vreg == opm->u.vreg)
                                            : (opj->u.preg == opm->u.preg);
                                if (same && (opj->is_def || opm->is_def)) dep = true;
                            }
                        }
                    }
                    if (!dep) {
                        MInst moved = blk->insts.data[j];
                        for (uint32_t m = j; m > i + 1u; --m) {
                            blk->insts.data[m] = blk->insts.data[m - 1u];
                        }
                        blk->insts.data[i + 1u] = moved;
                    }
                    break;
                }
                if (has_key_j) saw_diff = true;
            }
        }
    }

    free(def_cnt);
    free(use_cnt);
    free(def_blk);
    free(def_idx);
}

/* =========================================================================
 * Pre-RA GP/FP-Budgeted MIR LICM (Pure Materializations + Preheader CSE)
 * ========================================================================= */

typedef enum {
    RV64_PDEF_SYM = 0,
    RV64_PDEF_FRAME_ADDR,
    RV64_PDEF_LI,
    RV64_PDEF_FP_IMM
} Rv64PureDefKind;

typedef struct {
    Rv64PureDefKind kind;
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
} Rv64PureDef;

static bool rv64_licm_is_call(const MInst *ins) {
    return ins->is_call || ins->op == MI_RV32_CALL || ins->op == MI_RV32_CALL_IND;
}

static bool rv64_licm_doms(const uint32_t *idom, const uint32_t *rpo_num,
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

static MVReg rv64_licm_resolve_repl(const MVReg *repl, uint32_t nv, MVReg v) {
    while (v < nv && repl[v] != MVREG_NONE && repl[v] != v) {
        v = repl[v];
    }
    return v;
}

static bool rv64_licm_pure_def_eq(const Rv64PureDef *a, const Rv64PureDef *b) {
    if (a->kind != b->kind || a->width != b->width) return false;
    if (a->kind == RV64_PDEF_SYM) {
        if (a->sym_off != b->sym_off || a->sym_is_func != b->sym_is_func ||
            a->sym_use_got != b->sym_use_got) {
            return false;
        }
        if (a->sym_name && b->sym_name) return strcmp(a->sym_name, b->sym_name) == 0;
        return false;
    }
    if (a->kind == RV64_PDEF_FRAME_ADDR) {
        return a->slot_id == b->slot_id && a->imm_val == b->imm_val;
    }
    return a->imm_val == b->imm_val;
}

static bool rv64_licm_match_pure_def(const MFunc *mf, const MBlock *blk, uint32_t j,
                                     const uint32_t *def_cnt, const uint32_t *vreg_uses,
                                     bool allow_fp, Rv64PureDef *out) {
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
        out->kind        = RV64_PDEF_SYM;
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
        out->kind     = RV64_PDEF_FRAME_ADDR;
        out->dst      = d;
        out->aux_dst  = MVREG_NONE;
        out->width    = ins->width;
        out->insn_len = 1u;
        out->cost     = (ins->ops[2].u.imm < -2048 || ins->ops[2].u.imm > 2047) ? 2u : 1u;
        out->slot_id  = ins->ops[1].u.slot_id;
        out->imm_val  = ins->ops[2].u.imm;
        return true;
    }

    if (ins->op == MI_RV32_LI && ins->ops[1].kind == MOP_IMM &&
        mf->vregs.data[d].rclass == MREG_CLASS_GP) {
        int64_t imm = ins->ops[1].u.imm;
        /* Match paired LI + FMV_W_X (non-zero f32/f64 immediate) as a single FP def. */
        if (allow_fp && vreg_uses && vreg_uses[d] == 1u && j + 1u < blk->insts.len) {
            const MInst *nx = &blk->insts.data[j + 1u];
            if (nx->op == MI_RV32_FMV_W_X && !nx->is_call && !nx->is_volatile &&
                nx->op_count >= 2u &&
                nx->ops[0].kind == MOP_VREG && nx->ops[0].is_def && !nx->ops[0].is_use &&
                nx->ops[1].kind == MOP_VREG && nx->ops[1].is_use && nx->ops[1].u.vreg == d) {
                MVReg fd = nx->ops[0].u.vreg;
                if (fd < nv && def_cnt[fd] == 1u &&
                    mf->vregs.data[fd].rclass == MREG_CLASS_FP &&
                    mf->vregs.data[fd].byte_size <= 8u &&
                    mf->vregs.data[fd].fixed_preg == MREG_NONE) {
                    memset(out, 0, sizeof(*out));
                    out->kind     = RV64_PDEF_FP_IMM;
                    out->dst      = fd;
                    out->aux_dst  = d;
                    out->width    = nx->width;
                    out->insn_len = 2u;
                    out->cost     = (imm < INT32_MIN || imm > INT32_MAX) ? 4u
                                  : (imm < -2048 || imm > 2047) ? 3u : 2u;
                    out->imm_val  = imm;
                    return true;
                }
            }
        }
        if (imm >= -2048 && imm <= 2047) return false;
        memset(out, 0, sizeof(*out));
        out->kind     = RV64_PDEF_LI;
        out->dst      = d;
        out->aux_dst  = MVREG_NONE;
        out->width    = ins->width;
        out->insn_len = 1u;
        if (imm < INT32_MIN || imm > INT32_MAX) {
            out->cost = 3u;
        } else if (((uint64_t)imm & UINT64_C(0xFFF)) == 0u) {
            out->cost = 1u;
        } else {
            out->cost = 2u;
        }
        out->imm_val  = imm;
        return true;
    }

    return false;
}

static uint32_t rv64_licm_preheader_insert_pos(const MBlock *blk) {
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

static void rv64_licm_insert_many_before(MBlock *blk, uint32_t idx,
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

static void rv64_licm_pure_defs(MFunc *mf) {
    if (!mf->target || mf->target->arch != PIR_ARCH_RV64) return;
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
            if (rv64_licm_is_call(ins))        blk_has_call[b] = 1u;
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

    enum { RV64_LICM_KEY_CAP = 64u, RV64_LICM_OCC_CAP = 128u };
    typedef struct {
        Rv64PureDef rep;
        uint32_t    first_occ;
        uint32_t    hot_uses;
        bool        in_hdr;
        bool        stays_in_loop;
        bool        selected;
    } Rv64LicmKey;
    typedef struct {
        uint32_t blk;
        uint32_t idx;
        uint8_t  insn_len;
        MVReg    dst;
        MVReg    aux_dst;
        uint32_t key_idx;
    } Rv64LicmOcc;

    Rv64LicmKey keys[RV64_LICM_KEY_CAP];
    Rv64LicmOcc occs[RV64_LICM_OCC_CAP];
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
            if (p < nb && rpo_num[p] != UINT32_MAX && rv64_licm_doms(idom, rpo_num, H, p)) {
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
            if (p < nb && rpo_num[p] != UINT32_MAX && rv64_licm_doms(idom, rpo_num, H, p)) {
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
                if (!rv64_licm_doms(idom, rpo_num, H, p)) {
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
            !rv64_licm_doms(idom, rpo_num, prehdr, H)) {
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
                if (p < nb && in_cur_loop[p] == stamp && rv64_licm_doms(idom, rpo_num, u, p)) {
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

        if (alloc_gpr <= 12u && has_any_call) continue;
        bool allow_fp = (alloc_fpr >= 16u) && !has_hot_call && (!mf->has_vec || !has_any_call);

        /* Collect loop-invariant pure materialization candidates. */
        uint32_t nkeys = 0u;
        uint32_t noccs = 0u;
        kstamp++;
        for (uint32_t li = 0u; li < loop_len && noccs < RV64_LICM_OCC_CAP; ++li) {
            uint32_t u = loop_blks[li];
            if (!has_hot_call && blk_has_call[u]) continue;
            const MBlock *ub = &mf->blocks.data[u];

            bool dom_be = (u == H);
            if (!dom_be) {
                for (uint32_t pi = 0u; pi < hblk->preds.len; ++pi) {
                    uint32_t p = hblk->preds.data[pi];
                    if (p < nb && in_cur_loop[p] == stamp &&
                        rv64_licm_doms(idom, rpo_num, u, p)) {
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

            for (uint32_t j = 0u; j < ub->insts.len && noccs < RV64_LICM_OCC_CAP; ++j) {
                Rv64PureDef pd;
                if (!rv64_licm_match_pure_def(mf, ub, j, def_cnt, vreg_uses, allow_fp, &pd)) {
                    continue;
                }
                uint32_t ki = RV64_LICM_KEY_CAP;
                for (uint32_t t = 0u; t < nkeys; ++t) {
                    if (rv64_licm_pure_def_eq(&keys[t].rep, &pd)) {
                        ki = t;
                        break;
                    }
                }
                if (ki == RV64_LICM_KEY_CAP) {
                    if (nkeys >= RV64_LICM_KEY_CAP) {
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
                            MVReg rv = rv64_licm_resolve_repl(repl, nv, pc->entries[k].src);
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
                        MVReg rv = rv64_licm_resolve_repl(repl, nv, ins->ops[k].u.vreg);
                        if (rv < nv && vreg_kstamp[rv] == kstamp) {
                            keys[vreg_kid[rv]].hot_uses++;
                        }
                    }
                }
            }
        }

        /* Estimate loop-live GP and FP/RVV register pressure accurately. */
        uint32_t live_gp = 0u;
        uint32_t live_fp = 0u;
        {
            MVReg seen_gp[24];
            MVReg seen_fp[28];
            uint32_t n_gp = 0u, n_fp = 0u, fp_units = 0u;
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
                            if (!dup) {
                                seen_fp[n_fp++] = dv;
                                fp_units += (mf->vregs.data[dv].byte_size >= 32u) ? 2u : 1u;
                            }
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
                        MVReg rv = rv64_licm_resolve_repl(repl, nv, ins->ops[k].u.vreg);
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
                            if (!dup) {
                                seen_fp[n_fp++] = rv;
                                fp_units += (mf->vregs.data[rv].byte_size >= 32u) ? 2u : 1u;
                            }
                        }
                    }
                }
            }
            live_gp = n_gp;
            live_fp = fp_units;
        }

        uint32_t gp_budget = 0u, max_gp_hoist = 0u;
        if (alloc_gpr <= 12u) {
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

        uint32_t fp_budget    = !allow_fp ? 0u : (has_any_call ? 8u : 18u);
        uint32_t max_fp_hoist = !allow_fp ? 0u : (has_any_call ? 2u : 6u);
        uint32_t avail_fp     = (live_fp < fp_budget) ? (fp_budget - live_fp) : 0u;
        uint32_t fp_cap       = (avail_fp < max_fp_hoist) ? avail_fp : max_fp_hoist;

        uint32_t ins_pos   = rv64_licm_preheader_insert_pos(&mf->blocks.data[prehdr]);
        uint32_t picked_gp = 0u;
        uint32_t picked_fp = 0u;
        uint32_t total_cap = gp_cap + fp_cap;

        for (uint32_t pick = 0u; pick < total_cap; ++pick) {
            uint32_t best_k  = RV64_LICM_KEY_CAP;
            uint64_t best_sc = 0u;
            for (uint32_t ki = 0u; ki < nkeys; ++ki) {
                if (keys[ki].selected || keys[ki].hot_uses == 0u) continue;
                bool is_fp_key = (keys[ki].rep.kind == RV64_PDEF_FP_IMM);
                if (is_fp_key) {
                    if (picked_fp >= fp_cap) continue;
                    if (!keys[ki].in_hdr &&
                        (has_any_call || !keys[ki].stays_in_loop ||
                         live_fp + picked_fp + 2u > fp_budget)) {
                        continue;
                    }
                } else {
                    if (picked_gp >= gp_cap) continue;
                    if ((has_hot_call || alloc_gpr <= 12u) && !keys[ki].in_hdr) continue;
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
            if (keys[best_k].rep.kind == RV64_PDEF_FP_IMM) picked_fp++;
            else                                           picked_gp++;

            /* Preheader CSE: reuse an identical def already live at ins_pos after any call. */
            MVReg hoist_v = MVREG_NONE;
            {
                const MBlock *pb = &mf->blocks.data[prehdr];
                for (uint32_t pj = 0u; pj < ins_pos && pj < pb->insts.len; ++pj) {
                    if (rv64_licm_is_call(&pb->insts.data[pj])) {
                        hoist_v = MVREG_NONE;
                        continue;
                    }
                    Rv64PureDef ppd;
                    if (rv64_licm_match_pure_def(mf, pb, pj, def_cnt, vreg_uses, allow_fp, &ppd)) {
                        if (rv64_licm_pure_def_eq(&ppd, &keys[best_k].rep)) {
                            hoist_v = ppd.dst;
                        }
                        pj += (uint32_t)ppd.insn_len - 1u;
                    }
                }
            }

            if (hoist_v == MVREG_NONE) {
                const Rv64LicmOcc *o0 = &occs[keys[best_k].first_occ];
                MInst copy_ins[2];
                for (uint8_t di = 0u; di < o0->insn_len; ++di) {
                    copy_ins[di] = mf->blocks.data[o0->blk].insts.data[o0->idx + (uint32_t)di];
                }
                rv64_licm_insert_many_before(&mf->blocks.data[prehdr], ins_pos,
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
                            pc->entries[k].src = rv64_licm_resolve_repl(repl, nv, pc->entries[k].src);
                        }
                    }
                    continue;
                }
                for (uint8_t k = 0u; k < ins->op_count; ++k) {
                    if (ins->ops[k].kind == MOP_VREG && ins->ops[k].is_use &&
                        ins->ops[k].u.vreg < nv) {
                        ins->ops[k].u.vreg = rv64_licm_resolve_repl(repl, nv, ins->ops[k].u.vreg);
                    }
                }
            }
        }
        for (uint32_t i = 0u; i < mf->dbg_vars.len; ++i) {
            if (mf->dbg_vars.data[i].kind == MVAR_LOC_VREG && mf->dbg_vars.data[i].vreg < nv) {
                mf->dbg_vars.data[i].vreg = rv64_licm_resolve_repl(repl, nv, mf->dbg_vars.data[i].vreg);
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

/* Mark RVV 1.0 widening ops whose destination register may not overlap source
 * vector operands (vwmul/vwadd/vsext/vzext/vfwcvt) as early-clobber so regalloc
 * assigns vd != vs1, vs2 directly and eliminates vmv1r.v backup copies. */
static void rv64_mark_rvv_early_clobber(MFunc *mf) {
    if (!mf->has_vec || !mf->target || mf->target->arch != PIR_ARCH_RV64) return;
    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            MInst *ins = &blk->insts.data[j];
            if (ins->op_count == 0u || ins->ops[0].kind != MOP_VREG ||
                !ins->ops[0].is_def || ins->ops[0].is_use) {
                continue;
            }
            if (ins->op == MI_VEC_WMACC) {
                ins->ops[0].is_early_clobber = true;
            } else if (ins->op == MI_VEC_CVT) {
                PirVecCvtKind ck = (PirVecCvtKind)ins->aux_id;
                if (ck == PIR_VCVT_SEXT_B2H || ck == PIR_VCVT_SEXT_H2W || ck == PIR_VCVT_SEXT_W2D ||
                    ck == PIR_VCVT_ZEXT_B2H || ck == PIR_VCVT_ZEXT_H2W || ck == PIR_VCVT_ZEXT_W2D ||
                    ck == PIR_VCVT_FPEXT_S2D) {
                    ins->ops[0].is_early_clobber = true;
                }
            }
        }
    }
}

/* =========================================================================
 * Entry Function Driver
 * ========================================================================= */

bool pir_rv64_isel_func(const PirModule *mod, const PirFunction *fn, uint32_t fn_index,
                        const PirTargetSpec *target, MFunc *out_mf, PirDiag *diag) {
    mfunc_init(out_mf, fn, fn_index, target);
    out_mf->is_variadic = fn->is_variadic;

    Rv64ISelCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.mod            = mod;
    ctx.fn             = fn;
    ctx.target         = target;
    ctx.mf             = out_mf;
    ctx.diag           = diag;
    ctx.ok             = true;

    PirIselFuncMaps maps;
    pir_isel_init_func_maps(out_mf, fn, rv64_vreg_spec, true, PIR_ISEL_ALLOCA_BY_INST, 8u, &maps);
    ctx.val_vreg    = maps.val_vreg;
    ctx.alloca_slot = maps.alloca_slot;
    ctx.blk_map     = maps.blk_map;
    rv64_analyze_fusion(&ctx);

    ctx.cur_mblk = ctx.blk_map[0];

    uint32_t np = fn->param_count;
    if (np > 0u) {
        bool       *p_fp = (bool *)calloc(np, sizeof(bool));
        uint8_t    *p_w  = (uint8_t *)calloc(np, sizeof(uint8_t));
        uint32_t   *p_al = (uint32_t *)calloc(np, sizeof(uint32_t));
        bool       *p_fs = (bool *)calloc(np, sizeof(bool));
        Rv64ArgLoc *ploc = (Rv64ArgLoc *)calloc(np, sizeof(Rv64ArgLoc));
        if (!p_fp || !p_w || !p_al || !p_fs || !ploc) abort();

        for (uint32_t i = 0u; i < np; ++i) {
            const PirParamDecl *pd = &fn->params[i];
            bool is_vec = (pd->type.kind == PIR_TYPE_VECTOR);
            p_fp[i] = pir_isel_is_fp_type(pd->type);
            p_w[i]  = is_vec ? pir_isel_vec_arr_mem_bytes(pir_isel_vec_to_arr(pd->type.u.vec))
                             : rv64_val_width(pd->type);
            p_al[i] = pd->abi_stack_align;
            p_fs[i] = pd->abi_force_stack;
        }
        uint32_t gp_used = 0u;
        uint64_t raw_stk = 0u;
        (void)rv64_plan_args(np, np, fn->is_variadic,
                             p_fp, p_w, p_al, p_fs, ploc, &gp_used, &raw_stk);
        out_mf->va_fixed_gp          = gp_used;
        out_mf->va_fixed_stack_bytes = raw_stk;

        /* Copy incoming GP (a0..a7), FP (fa0..fa7), and LP64D vector args. */
        for (uint32_t i = 0u; i < np; ++i) {
            const PirParamDecl *pd = &fn->params[i];
            MVReg dst = ctx.val_vreg[pd->val_id];
            if (pd->type.kind == PIR_TYPE_VECTOR) {
                out_mf->has_vec = true;
                MVecArr arr = pir_isel_vec_to_arr(pd->type.u.vec);
                if (p_w[i] > 16u) {
                    if (ploc[i].fp_reg >= 0) {
                        MPReg src_p = RV32_FP(10u + (uint32_t)ploc[i].fp_reg);
                        out_mf->vregs.data[dst].hint_preg = src_p;
                        emit(&ctx, minst_make_2(MI_COPY, p_w[i], 0u,
                            mop_vreg_def(dst), mop_preg_use(src_p)));
                    } else if (ploc[i].soff >= 0) {
                        MInst li = minst_make_2(MI_LOAD_INARG, p_w[i], 0u,
                            mop_vreg_def(dst), mop_imm(ploc[i].soff));
                        li.arr = arr;
                        emit(&ctx, li);
                    }
                } else if (p_w[i] == 8u) {
                    if (ploc[i].gp_reg >= 0) {
                        MPReg src_p = RV32_GP(10u + (uint32_t)ploc[i].gp_reg);
                        MInst fg = minst_make_2(MI_VEC_FROM_GP, 8u, 0u,
                            mop_vreg_def(dst), mop_preg_use(src_p));
                        fg.arr = arr;
                        emit(&ctx, fg);
                    } else if (ploc[i].soff >= 0) {
                        MVReg g = new_gp(&ctx);
                        emit(&ctx, minst_make_2(MI_LOAD_INARG, 8u, 0u,
                            mop_vreg_def(g), mop_imm(ploc[i].soff)));
                        MInst fg = minst_make_2(MI_VEC_FROM_GP, 8u, 0u,
                            mop_vreg_def(dst), mop_vreg_use(g));
                        fg.arr = arr;
                        emit(&ctx, fg);
                    }
                } else {
                    if (ploc[i].gp_reg >= 0 && ploc[i].gp_reg2 >= 0) {
                        MPReg lo_p = RV32_GP(10u + (uint32_t)ploc[i].gp_reg);
                        MPReg hi_p = RV32_GP(10u + (uint32_t)ploc[i].gp_reg2);
                        MInst fg = minst_make_3(MI_VEC_FROM_GP, 16u, 0u,
                            mop_vreg_def(dst), mop_preg_use(lo_p), mop_preg_use(hi_p));
                        fg.arr = arr;
                        emit(&ctx, fg);
                    } else if (ploc[i].gp_reg >= 0 && ploc[i].soff2 >= 0) {
                        MPReg lo_p = RV32_GP(10u + (uint32_t)ploc[i].gp_reg);
                        MVReg hi = new_gp(&ctx);
                        emit(&ctx, minst_make_2(MI_LOAD_INARG, 8u, 0u,
                            mop_vreg_def(hi), mop_imm(ploc[i].soff2)));
                        MInst fg = minst_make_3(MI_VEC_FROM_GP, 16u, 0u,
                            mop_vreg_def(dst), mop_preg_use(lo_p), mop_vreg_use(hi));
                        fg.arr = arr;
                        emit(&ctx, fg);
                    } else if (ploc[i].soff >= 0) {
                        MInst li = minst_make_2(MI_LOAD_INARG, 16u, 0u,
                            mop_vreg_def(dst), mop_imm(ploc[i].soff));
                        li.arr = arr;
                        emit(&ctx, li);
                    }
                }
                continue;
            }
            if (ploc[i].fp_reg >= 0) {
                MPReg src_p = RV32_FP(10u + (uint32_t)ploc[i].fp_reg);
                out_mf->vregs.data[dst].hint_preg = src_p;
                emit(&ctx, minst_make_2(MI_COPY, p_w[i], 0u, mop_vreg_def(dst), mop_preg_use(src_p)));
            } else if (ploc[i].gp_reg >= 0) {
                MPReg src_p = RV32_GP(10u + (uint32_t)ploc[i].gp_reg);
                if (p_fp[i]) {
                    emit(&ctx, minst_make_2(MI_RV32_FMV_W_X, p_w[i], 0u,
                        mop_vreg_def(dst), mop_preg_use(src_p)));
                } else {
                    out_mf->vregs.data[dst].hint_preg = src_p;
                    emit(&ctx, minst_make_2(MI_COPY, 8u, 0u, mop_vreg_def(dst), mop_preg_use(src_p)));
                }
            } else if (ploc[i].soff >= 0) {
                emit(&ctx, minst_make_2(MI_LOAD_INARG, ploc[i].byte_size, 0u,
                    mop_vreg_def(dst), mop_imm(ploc[i].soff)));
            }
        }

        free(p_fp); free(p_w); free(p_al); free(p_fs); free(ploc);
    }

    /* Zero-cost vreg aliasing for lane-0 128b->64b half-extracts (eliminates vmv1r.v copies). */
    for (uint32_t iid = 0u; iid < fn->insts.len; ++iid) {
        if (!ctx.inst_fused[iid] && ctx.is_fusion_root[iid] == 6u) {
            const PirInst *hi = &fn->insts.data[iid];
            PirOperand src_op;
            uint32_t lane = 0u;
            if (hi->results[0] != PIR_INVALID_ID &&
                rv64_match_vec_half_extract(&ctx, NULL, hi, &src_op, &lane) &&
                lane == 0u && src_op.kind == PIR_OPER_VAL &&
                src_op.u.val < fn->values.len && ctx.val_vreg[src_op.u.val] != MVREG_NONE) {
                ctx.val_vreg[hi->results[0]] = ctx.val_vreg[src_op.u.val];
                ctx.inst_fused[iid] = 1u;
            }
        }
    }

    for (uint32_t i = 0u; i < maps.blk_order_len && ctx.ok; ++i) {
        uint32_t b = maps.blk_order[i];
        ctx.cur_pblk = b;
        ctx.cur_mblk = ctx.blk_map[b];
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len && ctx.ok; ++j) {
            PirInstId iid = blk->insts.data[j];
            const PirInst *pi = &fn->insts.data[iid];
            uint32_t m0 = out_mf->blocks.data[ctx.cur_mblk].insts.len;
            isel_inst(&ctx, iid, pi);
            if ((pi->flags & PIR_FLAG_VOLATILE) != 0u ||
                pi->op == PIR_OP_ATOMIC_LOAD || pi->op == PIR_OP_ATOMIC_STORE) {
                MBlock *mb = &out_mf->blocks.data[ctx.cur_mblk];
                for (uint32_t k = m0; k < mb->insts.len; ++k) mb->insts.data[k].is_volatile = true;
            }
        }
    }

    if (ctx.ok) {
        rv64_mark_rvv_early_clobber(out_mf);
        uint32_t init_vregs = out_mf->vregs.len;
        uint8_t *vreg_sext32 = (uint8_t *)calloc((size_t)init_vregs + 1u, sizeof(uint8_t));
        uint8_t *vreg_nonneg = (uint8_t *)calloc((size_t)init_vregs + 1u, sizeof(uint8_t));
        if (!vreg_sext32 || !vreg_nonneg) abort();
        for (uint32_t v = 0u; v < fn->values.len; ++v) {
            MVReg vr = ctx.val_vreg[v];
            if (vr < init_vregs) {
                uint8_t em = ctx.val_ext_mask[v];
                if ((em & RV64_EXT_SEXT32) != 0u) vreg_sext32[vr] = 1u;
                if ((em & (RV64_EXT_ZEXT16 | RV64_EXT_ZEXT8 | RV64_EXT_BOOL)) != 0u) vreg_nonneg[vr] = 1u;
            }
        }
        rv64_opt_lsr(out_mf, vreg_sext32, vreg_nonneg, init_vregs);
        rv64_opt_rvv_lmul2_wmacc(out_mf);
        rv64_licm_pure_defs(out_mf);
        rv64_mark_rvv_early_clobber(out_mf);
        rv64_place_cold_blocks(out_mf, ctx.clamp_cont_of, ctx.clamp_is_cont,
                               ctx.clamp_is_cold, ctx.clamp_map_cap, ctx.clamp_count);
        free(vreg_sext32);
        free(vreg_nonneg);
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
    free(ctx.load_zext32);
    free(ctx.val_demanded);
    free(ctx.ext_elided);
    free(ctx.val_ext_mask);
    free(ctx.div_for_rem);
    free(ctx.fma_kind);
    free(ctx.fma_mul_iid);
    free(ctx.fma_mul_side);
    free(ctx.ptr_disp_base);
    free(ctx.ptr_disp_off);
    free(ctx.la_alsl_sh);
    free(ctx.la_alsl_side);
    free(ctx.cmp_inverted);
    pir_isel_free_func_maps(&maps);
    return ctx.ok;
}

/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

#include "backend/asm_common.h"
#include "backend/backend.h"
#include "backend/isel_common.h"

#include <stdlib.h>
#include <string.h>

#include "analysis/cfg.h"
#include "lower/lower.h"
#include "opt/opt.h"

/* =========================================================================
 * Type & Register Helpers
 * ========================================================================= */

static MRegClass pir_type_rclass(PirType ty) {
    if (ty.kind == PIR_TYPE_VECTOR) return MREG_CLASS_FP;
    if (ty.kind == PIR_TYPE_SCALAR &&
        (ty.u.scalar == PIR_SCALAR_F32 || ty.u.scalar == PIR_SCALAR_F64)) {
        return MREG_CLASS_FP;
    }
    return MREG_CLASS_GP;
}

/* Storage width in register/spill slot: GP uses 4 or 8; FP uses 4, 8, or 16. */
static uint8_t pir_type_vreg_bytes(PirType ty) {
    if (ty.kind == PIR_TYPE_VECTOR) {
        return (uint8_t)(pir_vec_bits(ty.u.vec) / 8u);
    }
    if (ty.kind == PIR_TYPE_SCALAR) {
        switch (ty.u.scalar) {
            case PIR_SCALAR_I8:
            case PIR_SCALAR_I16:
            case PIR_SCALAR_I32:
            case PIR_SCALAR_F32:
                return 4u;
            case PIR_SCALAR_I64:
            case PIR_SCALAR_F64:
            case PIR_SCALAR_PTR:
                return 8u;
            case PIR_SCALAR_VOID:
            case PIR_SCALAR_I128:
            case PIR_SCALAR_IPTR: case PIR_SCALAR_F16: case PIR_SCALAR_VALIST:
                return 8u;
        }
    }
    return 8u;
}

/* Exact memory byte width: 1, 2, 4, 8, or 16. */
static uint8_t pir_type_mem_bytes(PirType ty) {
    if (ty.kind == PIR_TYPE_VECTOR) {
        return (uint8_t)(pir_vec_bits(ty.u.vec) / 8u);
    }
    if (ty.kind == PIR_TYPE_SCALAR) {
        switch (ty.u.scalar) {
            case PIR_SCALAR_I8:  return 1u;
            case PIR_SCALAR_I16: return 2u;
            case PIR_SCALAR_I32:
            case PIR_SCALAR_F32: return 4u;
            case PIR_SCALAR_I64:
            case PIR_SCALAR_F64:
            case PIR_SCALAR_PTR: return 8u;
            case PIR_SCALAR_VOID:
            case PIR_SCALAR_I128:
            case PIR_SCALAR_IPTR: case PIR_SCALAR_F16: case PIR_SCALAR_VALIST: return 0u;
        }
    }
    return 8u;
}

/* =========================================================================
 * ISel Context
 * ========================================================================= */

#define A64_PAGE_CACHE_CAP   16u
#define A64_HOISTED_PAGE_CAP  4u

typedef struct {
    MVReg   base;
    int64_t hi;
    MVReg   page_vreg;
} A64PageCacheEntry;

typedef struct {
    uint8_t vb;
    uint8_t arr;
    MVReg   vreg;
} A64VshMskEntry;

typedef struct {
    MVReg   src;
    uint8_t vb;
    uint8_t arr;
    bool    is_right;
    bool    masked;
    MVReg   vreg;
} A64VshCntEntry;

typedef struct {
    const PirModule     *mod;
    const PirFunction   *fn;
    const PirTargetSpec *target;
    MFunc               *mf;
    PirDiag             *diag;

    MVReg               *val_vreg;     /* PirValueId -> MVReg */
    uint32_t            *pir_to_mblk;  /* PirBlockId -> MBlock id */
    uint32_t            *val_uses;     /* PirValueId -> use count */
    bool                *inst_fused;   /* PirInstId -> skipped due to fusion */
    bool                *carry_skip_cset; /* PirInstId -> skip cset on fused carry producer */
    bool                *load_sign_ext;   /* PirInstId -> emit ldrsb/ldrsh/ldrsw in place */
    bool                *load_sign_ext64; /* PirInstId -> 64-bit sign-extending ldrsb/ldrsh Xt */
    bool                *inst_is_tailcall;/* PirInstId -> direct sibling PIR_OP_CALL -> MI_A64_TAIL_B */
    bool                 fn_can_sib_tailcall; /* Caller frame/ABI allows external sibling tailcall */
    bool                *val_only_low32;/* PirValueId -> all uses truncate to <=32-bit scalar */
    uint32_t            *val_slot_id;  /* PirValueId -> stack slot id (or UINT32_MAX) */
    int64_t             *val_slot_disp;/* PirValueId -> byte disp within val_slot_id */
    PirInstId            last_flags_cmp_id; /* Fused cmp/fcmp currently live in NZCV */
    PirValueId           live_carry_val;    /* Carry/borrow PirValueId live in NZCV.C */
    bool                 live_carry_is_sub; /* false=ADD_CARRY(C=carry), true=SUB_BORROW(C=!borrow) */
    A64PageCacheEntry    hoisted_pages[A64_HOISTED_PAGE_CAP];
    uint32_t             hoisted_page_len;
    A64PageCacheEntry    page_cache[A64_PAGE_CACHE_CAP];
    uint32_t             page_cache_len;
    uint32_t             page_cache_next;
    A64VshMskEntry       vsh_msk_cache[4];
    uint32_t             vsh_msk_len;
    A64VshCntEntry       vsh_cnt_cache[4];
    uint32_t             vsh_cnt_len;
    uint32_t             cur_mblk;     /* Active MBlock being populated */
    PirBlockId           cur_pir_blk;  /* Active PIR block being lowered */
} ISelCtx;

static void a64_page_cache_clear(ISelCtx *c) {
    c->page_cache_len  = 0u;
    c->page_cache_next = 0u;
    c->vsh_msk_len     = 0u;
    c->vsh_cnt_len     = 0u;
}

static MBlock *cur_blk(ISelCtx *c) {
    return &c->mf->blocks.data[c->cur_mblk];
}

static void emit(ISelCtx *c, MInst ins) {
    mblock_push(cur_blk(c), ins);
}

static MVReg new_gp(ISelCtx *c, uint8_t bytes) {
    return mfunc_new_vreg(c->mf, MREG_CLASS_GP, bytes <= 4u ? 4u : 8u);
}

static MVReg new_fp(ISelCtx *c, uint8_t bytes) {
    return mfunc_new_vreg(c->mf, MREG_CLASS_FP, bytes);
}

static MVReg new_vreg_for_type(ISelCtx *c, PirType ty) {
    return mfunc_new_vreg(c->mf, pir_type_rclass(ty), pir_type_vreg_bytes(ty));
}

static MVReg a64_find_hoisted_page(const ISelCtx *c, MVReg base, int64_t hi) {
    for (uint32_t i = 0u; i < c->hoisted_page_len; ++i) {
        if (c->hoisted_pages[i].base == base && c->hoisted_pages[i].hi == hi) {
            return c->hoisted_pages[i].page_vreg;
        }
    }
    return MVREG_NONE;
}

static MVReg a64_get_page_base(ISelCtx *c, MVReg base, int64_t hi, uint32_t loc) {
    MVReg hpv = a64_find_hoisted_page(c, base, hi);
    if (hpv != MVREG_NONE) return hpv;
    for (uint32_t i = 0u; i < c->page_cache_len; ++i) {
        if (c->page_cache[i].base == base && c->page_cache[i].hi == hi) {
            return c->page_cache[i].page_vreg;
        }
    }
    MVReg pv = new_gp(c, 8u);
    emit(c, minst_make_3(MI_A64_ADD_RI, 8u, loc,
        mop_vreg_def(pv), mop_vreg_use(base), mop_imm(hi)));
    uint32_t slot = (c->page_cache_len < A64_PAGE_CACHE_CAP)
                  ? c->page_cache_len++
                  : (c->page_cache_next++ % A64_PAGE_CACHE_CAP);
    c->page_cache[slot].base      = base;
    c->page_cache[slot].hi        = hi;
    c->page_cache[slot].page_vreg = pv;
    return pv;
}

static void a64_record_page_base(ISelCtx *c, MVReg base, int64_t hi, MVReg pv) {
    for (uint32_t i = 0u; i < c->page_cache_len; ++i) {
        if (c->page_cache[i].base == base && c->page_cache[i].hi == hi) {
            c->page_cache[i].page_vreg = pv;
            return;
        }
    }
    uint32_t slot = (c->page_cache_len < A64_PAGE_CACHE_CAP)
                  ? c->page_cache_len++
                  : (c->page_cache_next++ % A64_PAGE_CACHE_CAP);
    c->page_cache[slot].base      = base;
    c->page_cache[slot].hi        = hi;
    c->page_cache[slot].page_vreg = pv;
}

static bool is_arm64_bitmask_imm(uint64_t val, uint8_t w);
static bool eval_const_int_op(const PirFunction *fn, const PirOperand *op, uint64_t *out);

static bool a64_is_addsub_uimm(uint64_t u) {
    return u <= 4095u || (u <= (UINT64_C(4095) << 12u) && (u & 0xFFFu) == 0u);
}

/* Emit movz/movn + movk (or 1-insn orr dst, xzr, #bitmask) to load an arbitrary 32/64-bit constant. */
static void emit_imm_gp(ISelCtx *c, MVReg dst, uint64_t val, uint8_t width, uint32_t loc) {
    uint32_t bits = (width <= 4u) ? 32u : 64u;
    uint64_t full = (bits == 64u) ? UINT64_MAX : ((UINT64_C(1) << bits) - 1u);
    uint64_t v    = val & full;
    uint32_t nhw  = bits / 16u;
    uint32_t non0 = 0u, nonf = 0u;
    for (uint32_t i = 0u; i < nhw; ++i) {
        uint16_t hw = (uint16_t)((v >> (i * 16u)) & 0xFFFFu);
        if (hw != 0x0000u) non0++;
        if (hw != 0xFFFFu) nonf++;
    }
    if (non0 > 1u && nonf > 1u && is_arm64_bitmask_imm(v, width)) {
        emit(c, minst_make_3(MI_A64_ORR_RI, width <= 4u ? 4u : 8u, loc,
            mop_vreg_def(dst), mop_preg_use(A64_XZR), mop_imm((int64_t)v)));
        return;
    }
    pir_a64_emit_mov_imm(&c->mf->blocks.data[c->cur_mblk].insts,
                         mop_vreg_def(dst), mop_vreg_defuse(dst), val, width, loc);
}

static void emit_align_up_gp(ISelCtx *c, MVReg dst, MVReg src, uint64_t al,
                             uint32_t loc, MVReg *out_mask) {
    MVReg t1 = new_gp(c, 8u), msk = new_gp(c, 8u);
    if (al - 1u <= 4095u) {
        emit(c, minst_make_3(MI_A64_ADD_RI, 8u, loc,
            mop_vreg_def(t1), mop_vreg_use(src), mop_imm((int64_t)(al - 1u))));
    } else {
        MVReg am = new_gp(c, 8u);
        emit_imm_gp(c, am, al - 1u, 8u, loc);
        emit(c, minst_make_3(MI_A64_ADD_RR, 8u, loc,
            mop_vreg_def(t1), mop_vreg_use(src), mop_vreg_use(am)));
    }
    emit_imm_gp(c, msk, ~(al - 1u), 8u, loc);
    emit(c, minst_make_3(MI_A64_AND_RR, 8u, loc,
        mop_vreg_def(dst), mop_vreg_use(t1), mop_vreg_use(msk)));
    if (out_mask) *out_mask = msk;
}

static void emit_sym_addr(ISelCtx *c, MVReg dst, const char *name, int64_t offset, uint32_t loc) {
    PirSymMeta sm = pir_isel_lookup_sym(c->mod, name);
    bool is_func = sm.is_func, is_tls = sm.is_tls, use_got = sm.use_got;
    if (name && strncmp(name, "__pir_lsda_", 11) == 0) use_got = false;

    MVReg base = (offset != 0) ? new_gp(c, 8u) : dst;
    if (is_tls && pir_target_has_native_tls(c->target)) {
        if (c->target->os == PIR_OS_MACOS) {
            /* Darwin TLV thunk call returns thread variable address in x0 and clobbers caller-saved regs! */
            c->mf->has_calls = true;
            MInst t = minst_make_2(MI_A64_TLS_ADDR, 8u, loc,
                mop_preg_def(A64_GP(0u)), mop_sym(name, 0, false, true, use_got));
            t.is_call  = true;
            emit(c, t);
            a64_page_cache_clear(c);
            emit(c, minst_make_2(MI_COPY, 8u, loc, mop_vreg_def(base), mop_preg_use(A64_GP(0u))));
        } else {
            /* Linux TLS: initial-exec (:gottprel:) for extern/weak, local-exec (:tprel_hi12:) for local. */
            emit(c, minst_make_2(MI_A64_TLS_ADDR, 8u, loc,
                mop_vreg_def(base), mop_sym(name, 0, false, true, use_got)));
        }
    } else {
        emit(c, minst_make_2(MI_A64_SYM_ADDR, 8u, loc,
            mop_vreg_def(base), mop_sym(name, 0, is_func, false, use_got)));
    }

    if (offset != 0) {
        if (offset > 0 && a64_is_addsub_uimm((uint64_t)offset)) {
            emit(c, minst_make_3(MI_A64_ADD_RI, 8u, loc,
                mop_vreg_def(dst), mop_vreg_use(base), mop_imm(offset)));
        } else if (offset < 0 && a64_is_addsub_uimm(0u - (uint64_t)offset)) {
            emit(c, minst_make_3(MI_A64_SUB_RI, 8u, loc,
                mop_vreg_def(dst), mop_vreg_use(base), mop_imm(-offset)));
        } else {
            MVReg off_r = new_gp(c, 8u);
            emit_imm_gp(c, off_r, (uint64_t)offset, 8u, loc);
            emit(c, minst_make_3(MI_A64_ADD_RR, 8u, loc,
                mop_vreg_def(dst), mop_vreg_use(base), mop_vreg_use(off_r)));
        }
    }
}

/* Encode IEEE-754 f32/f64 bit pattern into ARM64 8-bit FMOV immediate (a:b:cd:efgh).
 * Returns true and writes [0..255] to *out_imm8 if representable. */
static bool a64_encode_fp_imm8(uint64_t bits, uint8_t w, uint8_t *out_imm8) {
    if (w == 8u) {
        uint64_t frac = bits & ((UINT64_C(1) << 52u) - 1u);
        if ((frac & ((UINT64_C(1) << 48u) - 1u)) != 0u) return false;
        uint64_t exp = (bits >> 52u) & 0x7FFu;
        if (exp < 1020u || exp > 1027u) return false;
        uint32_t a    = (uint32_t)((bits >> 63u) & 1u);
        uint32_t b    = (exp < 1024u) ? 1u : 0u;
        uint32_t cd   = (uint32_t)(exp & 3u);
        uint32_t efgh = (uint32_t)((frac >> 48u) & 0xFu);
        *out_imm8 = (uint8_t)((a << 7u) | (b << 6u) | (cd << 4u) | efgh);
        return true;
    }
    if (w == 4u) {
        uint32_t b32  = (uint32_t)bits;
        uint32_t frac = b32 & 0x7FFFFFu;
        if ((frac & 0x7FFFFu) != 0u) return false;
        uint32_t exp = (b32 >> 23u) & 0xFFu;
        if (exp < 124u || exp > 131u) return false;
        uint32_t a    = (b32 >> 31u) & 1u;
        uint32_t b    = (exp < 128u) ? 1u : 0u;
        uint32_t cd   = exp & 3u;
        uint32_t efgh = (frac >> 19u) & 0xFu;
        *out_imm8 = (uint8_t)((a << 7u) | (b << 6u) | (cd << 4u) | efgh);
        return true;
    }
    return false;
}

static void emit_imm_fp(ISelCtx *c, MVReg dst, uint64_t bits, uint8_t w, uint32_t loc) {
    uint8_t imm8 = 0u;
    if ((w == 4u && (uint32_t)bits == 0u) || (w == 8u && bits == 0u)) {
        emit(c, minst_make_2(MI_A64_FMOV_IMM, w, loc, mop_vreg_def(dst), mop_imm(-1)));
        return;
    }
    if (a64_encode_fp_imm8(bits, w, &imm8)) {
        emit(c, minst_make_2(MI_A64_FMOV_IMM, w, loc, mop_vreg_def(dst), mop_imm((int64_t)imm8)));
        return;
    }
    MVReg gp = new_gp(c, w);
    emit_imm_gp(c, gp, bits, w, loc);
    emit(c, minst_make_2(MI_A64_FMOV_G2F, w, loc, mop_vreg_def(dst), mop_vreg_use(gp)));
}

static MVReg mat_op(ISelCtx *c, const PirOperand *op, uint32_t loc) {
    switch (op->kind) {
        case PIR_OPER_VAL:
            return c->val_vreg[op->u.val];
        case PIR_OPER_IMM_INT: {
            uint8_t w = pir_type_vreg_bytes(op->type);
            MVReg r = new_gp(c, w);
            emit_imm_gp(c, r, pir_isel_eval_imm_u64(op), w, loc);
            return r;
        }
        case PIR_OPER_IMM_FLOAT: {
            uint8_t w = pir_type_vreg_bytes(op->type);
            MVReg fp = new_fp(c, w);
            emit_imm_fp(c, fp, op->u.imm_float.bits, w, loc);
            return fp;
        }
        case PIR_OPER_SYM: {
            MVReg r = new_gp(c, 8u);
            emit_sym_addr(c, r, op->u.sym.name, op->u.sym.offset, loc);
            return r;
        }
        case PIR_OPER_INVOKE_RET:
        case PIR_OPER_INVOKE_EXN:
            abort();
        case PIR_OPER_UNDEF: {
            if (op->type.kind == PIR_TYPE_VECTOR) {
                uint8_t vb = (uint8_t)(pir_vec_bits(op->type.u.vec) / 8u);
                MVReg vr = new_fp(c, vb);
                MVReg gp = new_gp(c, 8u);
                emit_imm_gp(c, gp, 0u, 8u, loc);
                MInst fm = minst_make_2(MI_A64_VDUP_GP, vb, loc, mop_vreg_def(vr), mop_vreg_use(gp));
                fm.arr = (vb >= 16u) ? MARR_2D : MARR_2S;
                emit(c, fm);
                return vr;
            }
            if (op->type.kind == PIR_TYPE_SCALAR && pir_scalar_is_float(op->type.u.scalar)) {
                uint8_t w = pir_type_vreg_bytes(op->type);
                MVReg gp = new_gp(c, w);
                MVReg fp = new_fp(c, w);
                emit_imm_gp(c, gp, 0u, w, loc);
                emit(c, minst_make_2(MI_A64_FMOV_G2F, w, loc, mop_vreg_def(fp), mop_vreg_use(gp)));
                return fp;
            }
            uint8_t w = pir_type_vreg_bytes(op->type);
            MVReg r = new_gp(c, w);
            emit_imm_gp(c, r, 0u, w, loc);
            return r;
        }
    }
    abort();
}

/* Normalize sub-word integer (i8/i16) into a 32-bit value (zero- or sign-extended). */
static MVReg normalize_int(ISelCtx *c, MVReg src, PirType ty, bool is_signed, uint32_t loc) {
    if (ty.kind != PIR_TYPE_SCALAR) return src;
    if (ty.u.scalar == PIR_SCALAR_I8) {
        MVReg r = new_gp(c, 4u);
        emit(c, minst_make_2(is_signed ? MI_A64_SXTB : MI_A64_UXTB, 4u, loc,
            mop_vreg_def(r), mop_vreg_use(src)));
        return r;
    }
    if (ty.u.scalar == PIR_SCALAR_I16) {
        MVReg r = new_gp(c, 4u);
        emit(c, minst_make_2(is_signed ? MI_A64_SXTH : MI_A64_UXTH, 4u, loc,
            mop_vreg_def(r), mop_vreg_use(src)));
        return r;
    }
    return src;
}

/* Emit a conditional trap: if cond holds on NZCV flags, execute udf #0. */
static void emit_cond_trap(ISelCtx *c, MCond trap_cond, uint32_t loc) {
    /* Create a tiny inline trap block + continuation block so branch target is a clean MBlock. */
    uint32_t trap_blk = mfunc_new_block(c->mf, "trap");
    uint32_t ok_blk   = mfunc_new_block(c->mf, "ok");

    emit(c, minst_make_2(MI_A64_BCOND, 4u, loc, mop_cond(trap_cond), mop_block(trap_blk)));

    emit(c, minst_make_1(MI_A64_B, 4u, loc, mop_block(ok_blk)));

    mfunc_add_edge(c->mf, c->cur_mblk, trap_blk);
    mfunc_add_edge(c->mf, c->cur_mblk, ok_blk);

    MInst udf = minst_make(MI_A64_UDF, 4u, loc);
    mblock_push(&c->mf->blocks.data[trap_blk], udf);

    c->cur_mblk = ok_blk;
    a64_page_cache_clear(c);
}

/* =========================================================================
 * Edge Parallel Copy Helper
 * ========================================================================= */

static MVReg mat_op_cb(void *ctx, const PirOperand *op, uint32_t loc) {
    return mat_op((ISelCtx *)ctx, op, loc);
}

static uint32_t prepare_branch_edge(ISelCtx *c, const PirBranchTarget *bt, uint32_t loc) {
    return pir_isel_resolve_edge_target(c->mf, c->fn, c->pir_to_mblk, &c->cur_mblk,
                                        c->val_vreg, bt, MI_A64_B, loc, mat_op_cb, c);
}

/* =========================================================================
 * Comparison Helpers (Scalar Int & Float + Branch Fusion)
 * ========================================================================= */

static bool int_cmp_is_signed(PirOpcode op) {
    return op == PIR_OP_CMP_LT_S || op == PIR_OP_CMP_LE_S ||
           op == PIR_OP_CMP_GT_S || op == PIR_OP_CMP_GE_S;
}

static bool fcmp_single_cond(PirOpcode op, MCond *out) {
    if (op == PIR_OP_FCMP_OEQ) { *out = MCOND_EQ; return true; }
    if (op == PIR_OP_FCMP_OGT) { *out = MCOND_GT; return true; }
    if (op == PIR_OP_FCMP_OGE) { *out = MCOND_GE; return true; }
    if (op == PIR_OP_FCMP_OLT) { *out = MCOND_MI; return true; }
    if (op == PIR_OP_FCMP_OLE) { *out = MCOND_LS; return true; }
    if (op == PIR_OP_FCMP_UNE) { *out = MCOND_NE; return true; }
    if (op == PIR_OP_FCMP_ULT) { *out = MCOND_LT; return true; }
    if (op == PIR_OP_FCMP_ULE) { *out = MCOND_LE; return true; }
    if (op == PIR_OP_FCMP_UGT) { *out = MCOND_HI; return true; }
    if (op == PIR_OP_FCMP_UGE) { *out = MCOND_PL; return true; }
    return false;
}

static bool is_already_zext_subword(const PirFunction *fn, const PirOperand *op, PirType ty) {
    if (pir_isel_is_already_zext_subword(fn, NULL, op, ty)) return true;
    if (ty.kind != PIR_TYPE_SCALAR) return false;
    PirScalarType sc = ty.u.scalar;
    if (sc != PIR_SCALAR_I8 && sc != PIR_SCALAR_I16) return false;
    if (op->kind != PIR_OPER_VAL || op->u.val >= fn->values.len) return false;
    PirInstId did = fn->values.data[op->u.val].def_inst;
    if (did == PIR_INVALID_ID) return false;
    const PirInst *d = &fn->insts.data[did];
    uint64_t lim = (sc == PIR_SCALAR_I8) ? 0xFFu : 0xFFFFu;
    if (d->op == PIR_OP_CLZ || d->op == PIR_OP_CTZ || d->op == PIR_OP_POPCNT) {
        return true; /* result is in [0..64] <= 255 */
    }
    if (d->op == PIR_OP_EXTRACT && d->ty.kind == PIR_TYPE_VECTOR) {
        PirScalarType el = pir_vec_elem_scalar(d->ty.u.vec);
        return el == PIR_SCALAR_I8 || (sc == PIR_SCALAR_I16 && el == PIR_SCALAR_I16);
    }
    if (sc == PIR_SCALAR_I16 && d->op == PIR_OP_ZEXT && d->operand_count == 1u &&
        d->operands[0].type.kind == PIR_TYPE_SCALAR &&
        d->operands[0].type.u.scalar == PIR_SCALAR_I8) {
        return true;
    }
    if (d->op == PIR_OP_TRUNC && d->operand_count == 1u &&
        d->operands[0].kind == PIR_OPER_VAL &&
        d->operands[0].type.kind == PIR_TYPE_SCALAR &&
        (d->operands[0].type.u.scalar == PIR_SCALAR_I32 ||
         d->operands[0].type.u.scalar == PIR_SCALAR_I64)) {
        PirValueId xv = d->operands[0].u.val;
        uint32_t sbits = (d->operands[0].type.u.scalar == PIR_SCALAR_I64) ? 64u : 32u;
        uint32_t dbits = (sc == PIR_SCALAR_I8) ? 8u : 16u;
        if (xv < fn->values.len && fn->values.data[xv].def_inst != PIR_INVALID_ID) {
            const PirInst *x = &fn->insts.data[fn->values.data[xv].def_inst];
            if (x->op == PIR_OP_CLZ || x->op == PIR_OP_CTZ || x->op == PIR_OP_POPCNT) {
                return true;
            }
            if (x->op == PIR_OP_AND && x->operand_count == 2u) {
                for (uint32_t k = 0u; k < 2u; ++k) {
                    uint64_t cv = 0u;
                    if (eval_const_int_op(fn, &x->operands[k], &cv) && cv <= lim) {
                        return true;
                    }
                }
            }
            if (x->op == PIR_OP_SHR && x->operand_count == 2u) {
                uint64_t sh = 0u;
                if (eval_const_int_op(fn, &x->operands[1], &sh) &&
                    sh >= (uint64_t)(sbits - dbits) && sh < (uint64_t)sbits) {
                    return true;
                }
            }
        }
    }
    return false;
}

static void emit_scalar_int_cmp_flags(ISelCtx *c, const PirInst *inst, uint32_t loc) {
    bool is_signed = int_cmp_is_signed(inst->op);
    uint8_t w = pir_type_vreg_bytes(inst->ty);
    MVReg lhs_raw = mat_op(c, &inst->operands[0], loc);
    MVReg lhs = (!is_signed && is_already_zext_subword(c->fn, &inst->operands[0], inst->ty))
                ? lhs_raw
                : normalize_int(c, lhs_raw, inst->ty, is_signed, loc);

    /* Use CMP_RI (cmp / cmn, unshifted or lsl #12) whenever normalized rhs immediate fits. */
    uint64_t raw_imm = 0u;
    if (eval_const_int_op(c->fn, &inst->operands[1], &raw_imm)) {
        if (w == 8u) {
            if (a64_is_addsub_uimm(raw_imm)) {
                emit(c, minst_make_2(MI_A64_CMP_RI, 8u, loc,
                    mop_vreg_use(lhs), mop_imm((int64_t)raw_imm)));
                return;
            }
            if (raw_imm != 0u) {
                uint64_t neg_u = 0u - raw_imm;
                if (a64_is_addsub_uimm(neg_u)) {
                    emit(c, minst_make_2(MI_A64_CMP_RI, 8u, loc,
                        mop_vreg_use(lhs), mop_imm(-(int64_t)neg_u)));
                    return;
                }
            }
        } else if (inst->ty.kind == PIR_TYPE_SCALAR && inst->ty.u.scalar == PIR_SCALAR_I32) {
            uint32_t u32 = (uint32_t)raw_imm;
            if (a64_is_addsub_uimm((uint64_t)u32)) {
                emit(c, minst_make_2(MI_A64_CMP_RI, 4u, loc,
                    mop_vreg_use(lhs), mop_imm((int64_t)u32)));
                return;
            }
            if (u32 != 0u) {
                uint32_t neg32 = 0u - u32;
                if (a64_is_addsub_uimm((uint64_t)neg32)) {
                    emit(c, minst_make_2(MI_A64_CMP_RI, 4u, loc,
                        mop_vreg_use(lhs), mop_imm(-(int64_t)neg32)));
                    return;
                }
            }
        } else if (inst->ty.kind == PIR_TYPE_SCALAR &&
                   (inst->ty.u.scalar == PIR_SCALAR_I8 || inst->ty.u.scalar == PIR_SCALAR_I16)) {
            int64_t norm = (inst->ty.u.scalar == PIR_SCALAR_I8)
                           ? (is_signed ? (int64_t)(int8_t)raw_imm : (int64_t)(uint8_t)raw_imm)
                           : (is_signed ? (int64_t)(int16_t)raw_imm : (int64_t)(uint16_t)raw_imm);
            uint64_t mag = (norm < 0) ? (0u - (uint64_t)norm) : (uint64_t)norm;
            if (a64_is_addsub_uimm(mag)) {
                emit(c, minst_make_2(MI_A64_CMP_RI, 4u, loc, mop_vreg_use(lhs), mop_imm(norm)));
                return;
            }
        }
    }
    MVReg rhs_raw = mat_op(c, &inst->operands[1], loc);
    MVReg rhs = (!is_signed && is_already_zext_subword(c->fn, &inst->operands[1], inst->ty))
                ? rhs_raw
                : normalize_int(c, rhs_raw, inst->ty, is_signed, loc);
    emit(c, minst_make_2(MI_A64_CMP_RR, w, loc, mop_vreg_use(lhs), mop_vreg_use(rhs)));
}

/* Return 4-bit ARM64 NZCV flags (N=8, Z=4, C=2, V=1) making `cc` evaluate to `want_true`. */
static uint8_t a64_nzcv_for_cond(MCond cc, bool want_true) {
    unsigned v = 0u;
    switch (cc) {
        case MCOND_EQ: v = want_true ? 4u : 0u; break;
        case MCOND_NE: v = want_true ? 0u : 4u; break;
        case MCOND_CS: v = want_true ? 2u : 0u; break;
        case MCOND_CC: v = want_true ? 0u : 2u; break;
        case MCOND_MI: v = want_true ? 8u : 0u; break;
        case MCOND_PL: v = want_true ? 0u : 8u; break;
        case MCOND_VS:
        case MCOND_P:  v = want_true ? 1u : 0u; break;
        case MCOND_VC:
        case MCOND_NP: v = want_true ? 0u : 1u; break;
        case MCOND_HI: v = want_true ? 2u : 0u; break;
        case MCOND_LS: v = want_true ? 0u : 2u; break;
        case MCOND_GE: v = want_true ? 0u : 8u; break;
        case MCOND_LT: v = want_true ? 8u : 0u; break;
        case MCOND_GT: v = want_true ? 0u : 4u; break;
        case MCOND_LE: v = want_true ? 4u : 0u; break;
    }
    return (uint8_t)v;
}

static bool a64_cmp_rhs_fits_ccmp_uimm5(const PirFunction *fn, const PirInst *ci, int64_t *out_u5) {
    bool is_signed = int_cmp_is_signed(ci->op);
    uint64_t raw = 0u;
    if (!eval_const_int_op(fn, &ci->operands[1], &raw)) return false;
    if (ci->ty.kind != PIR_TYPE_SCALAR) return false;
    switch (ci->ty.u.scalar) {
        case PIR_SCALAR_I8: {
            int64_t v = is_signed ? (int64_t)(int8_t)raw : (int64_t)(uint8_t)raw;
            if (v >= 0 && v <= 31) { *out_u5 = v; return true; }
            return false;
        }
        case PIR_SCALAR_I16: {
            int64_t v = is_signed ? (int64_t)(int16_t)raw : (int64_t)(uint16_t)raw;
            if (v >= 0 && v <= 31) { *out_u5 = v; return true; }
            return false;
        }
        case PIR_SCALAR_I32: {
            uint32_t u = (uint32_t)raw;
            if (u <= 31u) { *out_u5 = (int64_t)u; return true; }
            return false;
        }
        case PIR_SCALAR_I64:
        case PIR_SCALAR_PTR:
            if (raw <= 31u) { *out_u5 = (int64_t)raw; return true; }
            return false;
        case PIR_SCALAR_F32: case PIR_SCALAR_F64: case PIR_SCALAR_VOID:
        case PIR_SCALAR_I128: case PIR_SCALAR_IPTR: case PIR_SCALAR_F16:
        case PIR_SCALAR_VALIST:
            return false;
    }
    return false;
}

typedef struct {
    bool       is_ascii_alpha;
    bool       is_or;
    PirInstId  ci1_id;
    PirInstId  ci2_id;
    PirOperand alpha_c;
    PirType    alpha_ty;
    PirInstId  fused_ids[6];
    uint32_t   nfused;
} A64BoolCcmpMatch;

static bool a64_match_ascii_alpha_half(const PirFunction *fn, const uint32_t *val_uses,
                                       const bool *inst_fused, const bool *is_fusion_root,
                                       bool check_fused, PirBlockId bid, const PirInst *ci,
                                       PirInstId *out_sub_id, PirOperand *out_c, bool *out_is_lower) {
    if (ci->ty.kind != PIR_TYPE_SCALAR || ci->operand_count != 2u) return false;
    PirScalarType st = ci->ty.u.scalar;
    if (st != PIR_SCALAR_I8 && st != PIR_SCALAR_I16 &&
        st != PIR_SCALAR_I32 && st != PIR_SCALAR_I64) return false;
    uint64_t bound = 0u;
    if (!eval_const_int_op(fn, &ci->operands[1], &bound)) return false;
    uint32_t bits = pir_scalar_bits(st, 8u);
    uint64_t mask = (bits >= 64u) ? UINT64_MAX : ((UINT64_C(1) << bits) - 1u);
    bound &= mask;
    bool ok_bound = (ci->op == PIR_OP_CMP_LE_U && bound == 25u) ||
                    (ci->op == PIR_OP_CMP_LT_U && bound == 26u);
    if (!ok_bound || ci->operands[0].kind != PIR_OPER_VAL) return false;
    PirValueId sv = ci->operands[0].u.val;
    if (sv >= fn->values.len || val_uses[sv] != 1u) return false;
    const PirValueDef *svd = &fn->values.data[sv];
    if (svd->def_inst == PIR_INVALID_ID || svd->def_block != bid) return false;
    if (check_fused ? !inst_fused[svd->def_inst]
                    : (inst_fused[svd->def_inst] ||
                       (is_fusion_root && is_fusion_root[svd->def_inst]))) {
        return false;
    }
    const PirInst *subi = &fn->insts.data[svd->def_inst];
    if ((subi->op != PIR_OP_SUB && subi->op != PIR_OP_ADD) ||
        subi->operand_count != 2u || !pir_type_eq(subi->ty, ci->ty) ||
        (subi->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) {
        return false;
    }
    uint64_t k = 0u;
    if (subi->operands[0].kind != PIR_OPER_VAL ||
        !eval_const_int_op(fn, &subi->operands[1], &k)) {
        return false;
    }
    uint64_t delta = (subi->op == PIR_OP_SUB) ? (k & mask) : ((0u - k) & mask);
    if (delta == 97u) {
        *out_is_lower = true;
    } else if (delta == 65u) {
        *out_is_lower = false;
    } else {
        return false;
    }
    *out_sub_id = svd->def_inst;
    *out_c      = subi->operands[0];
    return true;
}

/* Match same-block AND/OR of two scalar integer comparisons for `ccmp` or ASCII case-fold. */
static bool a64_try_match_bool_ccmp(const PirFunction *fn, const uint32_t *val_uses,
                                    const bool *inst_fused, const bool *is_fusion_root,
                                    bool check_fused, PirBlockId bid, const PirInst *comb,
                                    A64BoolCcmpMatch *out) {
    memset(out, 0, sizeof(*out));
    out->ci1_id = PIR_INVALID_ID;
    out->ci2_id = PIR_INVALID_ID;
    if ((comb->op != PIR_OP_AND && comb->op != PIR_OP_OR) ||
        comb->ty.kind != PIR_TYPE_SCALAR || comb->operand_count != 2u ||
        pir_scalar_is_float(comb->ty.u.scalar)) {
        return false;
    }
    PirInstId cids[2] = { PIR_INVALID_ID, PIR_INVALID_ID };
    PirInstId zids[2] = { PIR_INVALID_ID, PIR_INVALID_ID };
    for (int side = 0; side < 2; ++side) {
        if (comb->operands[side].kind != PIR_OPER_VAL) return false;
        PirValueId v = comb->operands[side].u.val;
        if (v >= fn->values.len || val_uses[v] != 1u) return false;
        const PirValueDef *vd = &fn->values.data[v];
        if (vd->def_inst == PIR_INVALID_ID || vd->def_block != bid) return false;
        PirInstId did = vd->def_inst;
        if (check_fused ? !inst_fused[did]
                        : (inst_fused[did] || (is_fusion_root && is_fusion_root[did]))) {
            return false;
        }
        const PirInst *di = &fn->insts.data[did];
        if ((di->op == PIR_OP_ZEXT || di->op == PIR_OP_TRUNC) &&
            di->operand_count == 1u && di->operands[0].kind == PIR_OPER_VAL) {
            PirValueId iv = di->operands[0].u.val;
            if (iv >= fn->values.len || val_uses[iv] != 1u) return false;
            const PirValueDef *ivd = &fn->values.data[iv];
            if (ivd->def_inst == PIR_INVALID_ID || ivd->def_block != bid) return false;
            PirInstId idid = ivd->def_inst;
            if (check_fused ? !inst_fused[idid]
                            : (inst_fused[idid] || (is_fusion_root && is_fusion_root[idid]))) {
                return false;
            }
            const PirInst *ci = &fn->insts.data[idid];
            if (ci->op < PIR_OP_CMP_EQ || ci->op > PIR_OP_CMP_GE_U ||
                ci->ty.kind != PIR_TYPE_SCALAR) {
                return false;
            }
            zids[side] = did;
            cids[side] = idid;
        } else if (di->op >= PIR_OP_CMP_EQ && di->op <= PIR_OP_CMP_GE_U &&
                   di->ty.kind == PIR_TYPE_SCALAR) {
            cids[side] = did;
        } else {
            return false;
        }
    }
    if (cids[0] == cids[1]) return false;

    const PirInst *ci1 = &fn->insts.data[cids[0]];
    const PirInst *ci2 = &fn->insts.data[cids[1]];
    out->is_or = (comb->op == PIR_OP_OR);
    uint32_t nf = 0u;
    out->fused_ids[nf++] = cids[0];
    out->fused_ids[nf++] = cids[1];
    if (zids[0] != PIR_INVALID_ID) out->fused_ids[nf++] = zids[0];
    if (zids[1] != PIR_INVALID_ID) out->fused_ids[nf++] = zids[1];

    /* Special case: ASCII case-fold `(c - 'a' <=u 25) || (c - 'A' <=u 25)`. */
    if (out->is_or && pir_type_eq(ci1->ty, ci2->ty)) {
        PirInstId sub1 = PIR_INVALID_ID, sub2 = PIR_INVALID_ID;
        PirOperand c1_op, c2_op;
        bool lo1 = false, lo2 = false;
        if (a64_match_ascii_alpha_half(fn, val_uses, inst_fused, is_fusion_root, check_fused,
                                       bid, ci1, &sub1, &c1_op, &lo1) &&
            a64_match_ascii_alpha_half(fn, val_uses, inst_fused, is_fusion_root, check_fused,
                                       bid, ci2, &sub2, &c2_op, &lo2) &&
            lo1 != lo2 && sub1 != sub2 &&
            c1_op.kind == PIR_OPER_VAL && c2_op.kind == PIR_OPER_VAL &&
            c1_op.u.val == c2_op.u.val) {
            out->is_ascii_alpha  = true;
            out->alpha_c         = c1_op;
            out->alpha_ty        = ci1->ty;
            out->fused_ids[nf++] = sub1;
            out->fused_ids[nf++] = sub2;
            out->nfused          = nf;
            return true;
        }
    }

    /* Prefer putting a uimm5 (0..31) compare second so `ccmp` uses the immediate form. */
    int64_t dummy_u5 = 0;
    bool c1_u5 = a64_cmp_rhs_fits_ccmp_uimm5(fn, ci1, &dummy_u5);
    bool c2_u5 = a64_cmp_rhs_fits_ccmp_uimm5(fn, ci2, &dummy_u5);
    if (c1_u5 && !c2_u5) {
        out->ci1_id = cids[1];
        out->ci2_id = cids[0];
    } else {
        out->ci1_id = cids[0];
        out->ci2_id = cids[1];
    }
    out->nfused = nf;
    return true;
}

static MCond emit_bool_ccmp_flags(ISelCtx *c, const A64BoolCcmpMatch *m, uint32_t loc) {
    if (m->is_ascii_alpha) {
        uint8_t w = pir_type_vreg_bytes(m->alpha_ty);
        MVReg rc = mat_op(c, &m->alpha_c, loc);
        if (m->alpha_ty.kind == PIR_TYPE_SCALAR &&
            (m->alpha_ty.u.scalar == PIR_SCALAR_I8 || m->alpha_ty.u.scalar == PIR_SCALAR_I16) &&
            !is_already_zext_subword(c->fn, &m->alpha_c, m->alpha_ty)) {
            rc = normalize_int(c, rc, m->alpha_ty, false, loc);
        }
        uint64_t mask = (w <= 4u) ? (uint64_t)0xFFFFFFDFu : ~UINT64_C(0x20);
        MVReg t1 = new_gp(c, w);
        emit(c, minst_make_3(MI_A64_AND_RI, w, loc,
            mop_vreg_def(t1), mop_vreg_use(rc), mop_imm((int64_t)mask)));
        MVReg t2 = new_gp(c, w);
        emit(c, minst_make_3(MI_A64_SUB_RI, w, loc,
            mop_vreg_def(t2), mop_vreg_use(t1), mop_imm(65)));
        emit(c, minst_make_2(MI_A64_CMP_RI, w, loc, mop_vreg_use(t2), mop_imm(25)));
        return MCOND_LS;
    }

    const PirInst *ci1 = &c->fn->insts.data[m->ci1_id];
    const PirInst *ci2 = &c->fn->insts.data[m->ci2_id];

    /* Materialize ci2 operands BEFORE ci1 so NZCV from ci1 is guaranteed live at ccmp. */
    bool s2 = int_cmp_is_signed(ci2->op);
    uint8_t w2 = pir_type_vreg_bytes(ci2->ty);
    MVReg lhs2_raw = mat_op(c, &ci2->operands[0], loc);
    MVReg lhs2 = (!s2 && is_already_zext_subword(c->fn, &ci2->operands[0], ci2->ty))
                 ? lhs2_raw : normalize_int(c, lhs2_raw, ci2->ty, s2, loc);
    int64_t u5 = 0;
    bool has_u5 = a64_cmp_rhs_fits_ccmp_uimm5(c->fn, ci2, &u5);
    MVReg rhs2 = MVREG_NONE;
    if (!has_u5) {
        MVReg rhs2_raw = mat_op(c, &ci2->operands[1], loc);
        rhs2 = (!s2 && is_already_zext_subword(c->fn, &ci2->operands[1], ci2->ty))
               ? rhs2_raw : normalize_int(c, rhs2_raw, ci2->ty, s2, loc);
    }

    emit_scalar_int_cmp_flags(c, ci1, loc);

    MCond cc1 = pir_isel_icmp_to_mcond(ci1->op);
    MCond cc2 = pir_isel_icmp_to_mcond(ci2->op);
    MCond ccmp_cc = m->is_or ? pir_asm_invert_cond(cc1) : cc1;
    uint8_t nzcv  = a64_nzcv_for_cond(cc2, m->is_or);
    MInst cc_ins = minst_make_3(MI_A64_CCMP, w2, loc,
        mop_vreg_use(lhs2),
        has_u5 ? mop_imm(u5) : mop_vreg_use(rhs2),
        mop_cond(ccmp_cc));
    cc_ins.aux_width = nzcv;
    emit(c, cc_ins);
    return cc2;
}

/* =========================================================================
 * Vector (NEON) Instruction Selection Helpers
 * ========================================================================= */

static void emit_vec_lane_extract(ISelCtx *c, MVReg dst, MVReg vec, PirVecType vt,
                                  uint32_t lane, uint32_t loc) {
    PirScalarType el = pir_vec_elem_scalar(vt);
    MVecArr arr = pir_isel_vec_to_arr(vt);
    if (pir_scalar_is_float(el)) {
        MInst ex = minst_make(MI_A64_VFMOV_LANE, pir_type_vreg_bytes(pir_type_scalar(el)), loc);
        ex.arr = arr; ex.aux_width = (uint8_t)lane;
        ex.op_count = 2u; ex.ops[0] = mop_vreg_def(dst); ex.ops[1] = mop_vreg_use(vec);
        emit(c, ex);
    } else {
        MInst ex = minst_make(MI_A64_VUMOV, pir_type_vreg_bytes(pir_type_scalar(el)), loc);
        ex.arr = arr; ex.aux_width = (uint8_t)lane;
        ex.op_count = 2u; ex.ops[0] = mop_vreg_def(dst); ex.ops[1] = mop_vreg_use(vec);
        emit(c, ex);
    }
}

static void emit_vec_lane_insert(ISelCtx *c, MVReg dst, MVReg base_vec, MVReg scalar,
                                 PirVecType vt, uint32_t lane, uint32_t loc) {
    PirScalarType el = pir_vec_elem_scalar(vt);
    uint8_t vb = (uint8_t)(pir_vec_bits(vt) / 8u);
    MVecArr arr = pir_isel_vec_to_arr(vt);
    /* Copy base_vec -> dst first, then ins in-place into dst */
    emit(c, minst_make_2(MI_COPY, vb, loc, mop_vreg_def(dst), mop_vreg_use(base_vec)));
    if (pir_scalar_is_float(el)) {
        MInst ins = minst_make(MI_A64_VINS_LANE, vb, loc);
        ins.arr = arr; ins.aux_width = (uint8_t)lane; ins.aux_lane2 = 0u;
        ins.op_count = 2u; ins.ops[0] = mop_vreg_defuse(dst); ins.ops[1] = mop_vreg_use(scalar);
        emit(c, ins);
    } else {
        MInst ins = minst_make(MI_A64_VINS_GP, vb, loc);
        ins.arr = arr; ins.aux_width = (uint8_t)lane;
        ins.op_count = 2u; ins.ops[0] = mop_vreg_defuse(dst); ins.ops[1] = mop_vreg_use(scalar);
        emit(c, ins);
    }
}

static void emit_vec_select(ISelCtx *c, MVReg dst, MVReg mask, MVReg tv, MVReg fv,
                            uint8_t vbytes, uint32_t loc) {
    /* Copy fv -> dst, then bit dst, tv, mask (writes dst directly without a second copy!). */
    emit(c, minst_make_2(MI_COPY, vbytes, loc, mop_vreg_def(dst), mop_vreg_use(fv)));
    MInst bit = minst_make_3(MI_A64_VBIT, vbytes, loc,
        mop_vreg_defuse(dst), mop_vreg_use(tv), mop_vreg_use(mask));
    bit.arr = (vbytes == 8u) ? MARR_8B : MARR_16B;
    emit(c, bit);
}

static bool is_arm64_bitmask_imm(uint64_t val, uint8_t w) {
    uint32_t bits = (w <= 4u) ? 32u : 64u;
    uint64_t full = (bits == 64u) ? UINT64_MAX : ((UINT64_C(1) << bits) - 1u);
    uint64_t v = val & full;
    if (v == 0u || v == full) return false;
    if (bits == 32u) v |= (v << 32u);
    /* Check all legal ARMv8-A repeating bitmask element sizes esize in {2, 4, 8, 16, 32, 64}. */
    for (uint32_t sz = 2u; sz <= bits; sz <<= 1u) {
        uint64_t emask = (sz == 64u) ? UINT64_MAX : ((UINT64_C(1) << sz) - 1u);
        uint64_t elem  = v & emask;
        uint64_t rep   = elem;
        for (uint32_t s = sz; s < 64u; s += sz) rep |= (elem << s);
        if (rep != v) continue;
        if (elem == 0u || elem == emask) return false;
        /* Single contiguous run of 1-bits (unwrapped or wrapped within esize). */
        uint64_t lowest = elem & (0u - elem);
        uint64_t sum = elem + lowest;
        if ((sum & (sum - 1u)) == 0u) return true;
        uint64_t inv  = (~elem) & emask;
        uint64_t il   = inv & (0u - inv);
        uint64_t isum = inv + il;
        return (isum & (isum - 1u)) == 0u;
    }
    return false;
}

static uint64_t mask_scalar_u64(PirType ty, uint64_t v) {
    if (ty.kind == PIR_TYPE_SCALAR) {
        if (ty.u.scalar == PIR_SCALAR_I8)  return v & 0xFFULL;
        if (ty.u.scalar == PIR_SCALAR_I16) return v & 0xFFFFULL;
        if (ty.u.scalar == PIR_SCALAR_I32) return v & 0xFFFFFFFFULL;
    }
    return v;
}

static bool eval_const_int_op(const PirFunction *fn, const PirOperand *op, uint64_t *out) {
    if (op->kind == PIR_OPER_IMM_INT) {
        *out = mask_scalar_u64(op->type, pir_isel_eval_imm_u64(op));
        return true;
    }
    if (op->kind == PIR_OPER_VAL && op->u.val < fn->values.len) {
        PirInstId did = fn->values.data[op->u.val].def_inst;
        if (did != PIR_INVALID_ID) {
            const PirInst *d = &fn->insts.data[did];
            if (d->op == PIR_OP_CONST && d->operand_count == 1u &&
                d->operands[0].kind == PIR_OPER_IMM_INT) {
                *out = mask_scalar_u64(d->ty, pir_isel_eval_imm_u64(&d->operands[0]));
                return true;
            }
            if (d->op == PIR_OP_INTTOPTR && d->operand_count == 1u) {
                if (!eval_const_int_op(fn, &d->operands[0], out)) return false;
                *out = mask_scalar_u64(d->operands[0].type, *out);
                return true;
            }
        }
    }
    return false;
}

static bool is_already_zext_i32(const PirFunction *fn, const PirOperand *op) {
    if (op->kind != PIR_OPER_VAL || op->u.val >= fn->values.len) return false;
    PirInstId did = fn->values.data[op->u.val].def_inst;
    if (did == PIR_INVALID_ID) return false;
    const PirInst *d = &fn->insts.data[did];
    if (d->op == PIR_OP_EXTRACT && d->ty.kind == PIR_TYPE_VECTOR) {
        PirScalarType el = pir_vec_elem_scalar(d->ty.u.vec);
        return el == PIR_SCALAR_I8 || el == PIR_SCALAR_I16 || el == PIR_SCALAR_I32;
    }
    if (d->ty.kind != PIR_TYPE_SCALAR) return false;
    /* Any ARM64 instruction writing a w-register unconditionally zeros bits 32..63. */
    switch ((unsigned)d->op) {
        case PIR_OP_LOAD:
        case PIR_OP_ATOMIC_LOAD: case PIR_OP_ATOMIC_RMW: case PIR_OP_ATOMIC_CMPXCHG:
        case PIR_OP_ZEXT: case PIR_OP_SEXT:
        case PIR_OP_ADD: case PIR_OP_SUB: case PIR_OP_MUL:
        case PIR_OP_ADD_OVF_S: case PIR_OP_ADD_OVF_U:
        case PIR_OP_SUB_OVF_S: case PIR_OP_SUB_OVF_U:
        case PIR_OP_MUL_OVF_S: case PIR_OP_MUL_OVF_U:
        case PIR_OP_ADD_CARRY: case PIR_OP_SUB_BORROW:
        case PIR_OP_MUL_WIDE_U: case PIR_OP_MUL_WIDE_S:
        case PIR_OP_AND: case PIR_OP_OR:  case PIR_OP_XOR:
        case PIR_OP_SHL: case PIR_OP_SHR: case PIR_OP_SAR:
        case PIR_OP_DIV_U: case PIR_OP_DIV_S:
        case PIR_OP_REM_U: case PIR_OP_REM_S:
        case PIR_OP_CLZ: case PIR_OP_CTZ: case PIR_OP_POPCNT:
        case PIR_OP_BITREV: case PIR_OP_BSWAP:
        case PIR_OP_ROTL: case PIR_OP_ROTR:
        case PIR_OP_FPTOSI: case PIR_OP_FPTOUI:
        case PIR_OP_SELECT:
        case PIR_OP_CONST:
            return d->ty.u.scalar == PIR_SCALAR_I32 ||
                   d->ty.u.scalar == PIR_SCALAR_I16 ||
                   d->ty.u.scalar == PIR_SCALAR_I8;
        case PIR_OP_BITCAST:
            return d->ty.u.scalar == PIR_SCALAR_I32 && d->operand_count == 1u &&
                   d->operands[0].type.kind == PIR_TYPE_SCALAR &&
                   d->operands[0].type.u.scalar == PIR_SCALAR_F32;
        default:
            return (d->op >= PIR_OP_CMP_EQ && d->op <= PIR_OP_CMP_GE_U) ||
                   (d->op >= PIR_OP_FCMP_OEQ && d->op <= PIR_OP_FCMP_UGE);
    }
}

/* Match select(cond, -x, x) or select(cond, x, -x) on i32/i64 -> ARM64 cneg.
 * Recognizes both sub(0, x) and two's-complement add(xor(x, -1), 1). */
static bool try_match_cneg_select(const PirFunction *fn, const uint32_t *val_uses,
                                  PirBlockId bid, const PirInst *sel,
                                  PirInstId out_fused_ids[2], uint32_t *out_nfused,
                                  PirOperand *out_x, bool *out_inv_cond) {
    *out_nfused = 0u;
    if (sel->op != PIR_OP_SELECT || sel->ty.kind != PIR_TYPE_SCALAR ||
        sel->operand_count != 3u) return false;
    uint32_t bits = pir_scalar_bits(sel->ty.u.scalar, 8u);
    if ((bits != 32u && bits != 64u) || pir_type_is_float(sel->ty)) return false;
    uint64_t dmask = (bits == 64u) ? UINT64_MAX : 0xFFFFFFFFULL;
    for (int side = 0; side < 2; ++side) {
        const PirOperand *neg_op = (side == 0) ? &sel->operands[1] : &sel->operands[2];
        const PirOperand *pos_op = (side == 0) ? &sel->operands[2] : &sel->operands[1];
        if (neg_op->kind != PIR_OPER_VAL || neg_op->u.val >= fn->values.len) continue;
        if (pos_op->kind != PIR_OPER_VAL || val_uses[neg_op->u.val] != 1u) continue;
        const PirValueDef *nvd = &fn->values.data[neg_op->u.val];
        if (nvd->def_inst == PIR_INVALID_ID || nvd->def_block != bid) continue;
        const PirInst *ni = &fn->insts.data[nvd->def_inst];
        uint64_t zc = 0u;
        if (ni->op == PIR_OP_SUB && ni->operand_count == 2u &&
            pir_type_eq(ni->ty, sel->ty) &&
            (ni->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) == 0u &&
            eval_const_int_op(fn, &ni->operands[0], &zc) && (zc & dmask) == 0u &&
            ni->operands[1].kind == PIR_OPER_VAL &&
            ni->operands[1].u.val == pos_op->u.val) {
            out_fused_ids[0] = nvd->def_inst;
            *out_nfused      = 1u;
            *out_x           = *pos_op;
            *out_inv_cond    = (side == 1);
            return true;
        }
        if (ni->op == PIR_OP_ADD && ni->operand_count == 2u &&
            pir_type_eq(ni->ty, sel->ty) &&
            (ni->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) == 0u) {
            for (int k = 0; k < 2; ++k) {
                uint64_t oc = 0u;
                if (ni->operands[k].kind != PIR_OPER_VAL ||
                    !eval_const_int_op(fn, &ni->operands[1 - k], &oc) ||
                    (oc & dmask) != 1u) {
                    continue;
                }
                PirValueId xv = ni->operands[k].u.val;
                if (xv >= fn->values.len || val_uses[xv] != 1u) continue;
                const PirValueDef *xvd = &fn->values.data[xv];
                if (xvd->def_inst == PIR_INVALID_ID || xvd->def_block != bid) continue;
                const PirInst *xr = &fn->insts.data[xvd->def_inst];
                if (xr->op != PIR_OP_XOR || xr->operand_count != 2u ||
                    !pir_type_eq(xr->ty, sel->ty)) continue;
                for (int xk = 0; xk < 2; ++xk) {
                    uint64_t mc = 0u;
                    if (xr->operands[xk].kind == PIR_OPER_VAL &&
                        xr->operands[xk].u.val == pos_op->u.val &&
                        eval_const_int_op(fn, &xr->operands[1 - xk], &mc) &&
                        (mc & dmask) == dmask) {
                        out_fused_ids[0] = nvd->def_inst;
                        out_fused_ids[1] = xvd->def_inst;
                        *out_nfused      = 2u;
                        *out_x           = *pos_op;
                        *out_inv_cond    = (side == 1);
                        return true;
                    }
                }
            }
        }
    }
    return false;
}

static bool try_match_cinc_select(const PirFunction *fn, const uint32_t *val_uses,
                                  PirBlockId bid, const PirInst *sel,
                                  PirInstId *out_add_id, PirOperand *out_x,
                                  bool *out_inv_cond) {
    if (sel->op != PIR_OP_SELECT || sel->ty.kind != PIR_TYPE_SCALAR ||
        sel->operand_count != 3u) return false;
    uint32_t bits = pir_scalar_bits(sel->ty.u.scalar, 8u);
    if ((bits != 32u && bits != 64u) || pir_type_is_float(sel->ty)) return false;
    for (int side = 0; side < 2; ++side) {
        const PirOperand *inc_op  = (side == 0) ? &sel->operands[1] : &sel->operands[2];
        const PirOperand *base_op = (side == 0) ? &sel->operands[2] : &sel->operands[1];
        if (inc_op->kind != PIR_OPER_VAL || inc_op->u.val >= fn->values.len) continue;
        if (base_op->kind != PIR_OPER_VAL || val_uses[inc_op->u.val] != 1u) continue;
        const PirValueDef *avd = &fn->values.data[inc_op->u.val];
        if (avd->def_inst == PIR_INVALID_ID || avd->def_block != bid) continue;
        const PirInst *add = &fn->insts.data[avd->def_inst];
        if (add->op != PIR_OP_ADD || add->operand_count != 2u ||
            !pir_type_eq(add->ty, sel->ty) ||
            (add->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) continue;
        for (int k = 0; k < 2; ++k) {
            uint64_t oc = 0u;
            if (add->operands[k].kind == PIR_OPER_VAL &&
                add->operands[k].u.val == base_op->u.val &&
                eval_const_int_op(fn, &add->operands[1 - k], &oc) && oc == 1u) {
                *out_add_id   = avd->def_inst;
                *out_x        = *base_op;
                *out_inv_cond = (side == 0);
                return true;
            }
        }
    }
    return false;
}

static bool try_match_vec_abs(const PirFunction *fn, const uint32_t *val_uses,
                              PirBlockId bid, const PirInst *sel,
                              PirInstId *out_cmp_id, PirInstId *out_neg_id,
                              PirOperand *out_d) {
    static const uint32_t A64_ABS_VTS =
        (1u << PIR_VEC_V8I8)  | (1u << PIR_VEC_V16I8) |
        (1u << PIR_VEC_V4I16) | (1u << PIR_VEC_V8I16) |
        (1u << PIR_VEC_V2I32) | (1u << PIR_VEC_V4I32) |
        (1u << PIR_VEC_V2I64);
    return pir_isel_try_match_vec_abs(fn, val_uses, bid, sel, A64_ABS_VTS,
                                      out_cmp_id, out_neg_id, out_d);
}

static bool try_match_vec_u8_sad(const PirFunction *fn, const uint32_t *val_uses,
                                 PirBlockId bid, const PirOperand *d_op,
                                 PirInstId *out_sub_id, PirInstId *out_za_id,
                                 PirInstId *out_zb_id, PirOperand *out_a8,
                                 PirOperand *out_b8) {
    return pir_isel_try_match_vec_u8_sad(fn, val_uses, bid, d_op,
                                         out_sub_id, out_za_id, out_zb_id, out_a8, out_b8);
}

static bool try_match_vec_u8_sadal(const PirFunction *fn, const uint32_t *val_uses,
                                   PirBlockId bid, const PirInst *add_ins,
                                   PirInstId *out_sel_id, PirInstId *out_cmp_id,
                                   PirInstId *out_neg_id, PirInstId *out_sub_id,
                                   PirInstId *out_za_id, PirInstId *out_zb_id,
                                   PirOperand *out_acc, PirOperand *out_a8,
                                   PirOperand *out_b8) {
    if (add_ins->op != PIR_OP_ADD || add_ins->operand_count != 2u ||
        add_ins->ty.kind != PIR_TYPE_VECTOR || add_ins->ty.u.vec != PIR_VEC_V8I16 ||
        (add_ins->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) {
        return false;
    }
    for (uint32_t side = 0u; side < 2u; ++side) {
        const PirOperand *sop = &add_ins->operands[side];
        if (sop->kind != PIR_OPER_VAL || sop->u.val >= fn->values.len) continue;
        if (val_uses[sop->u.val] != 1u) continue;
        const PirValueDef *svd = &fn->values.data[sop->u.val];
        if (svd->def_inst == PIR_INVALID_ID || svd->def_block != bid) continue;
        const PirInst *sel = &fn->insts.data[svd->def_inst];
        PirInstId cmp_id = PIR_INVALID_ID, neg_id = PIR_INVALID_ID;
        PirOperand d_op;
        if (!try_match_vec_abs(fn, val_uses, bid, sel, &cmp_id, &neg_id, &d_op)) continue;
        PirInstId sub_id = PIR_INVALID_ID, za_id = PIR_INVALID_ID, zb_id = PIR_INVALID_ID;
        PirOperand a8_op, b8_op;
        if (!try_match_vec_u8_sad(fn, val_uses, bid, &d_op,
                                  &sub_id, &za_id, &zb_id, &a8_op, &b8_op)) continue;
        *out_sel_id = svd->def_inst;
        *out_cmp_id = cmp_id;
        *out_neg_id = neg_id;
        *out_sub_id = sub_id;
        *out_za_id  = za_id;
        *out_zb_id  = zb_id;
        *out_acc    = add_ins->operands[1u - side];
        *out_a8     = a8_op;
        *out_b8     = b8_op;
        return true;
    }
    return false;
}

static bool a64_vec_oper_same(const PirFunction *fn, const PirOperand *a, const PirOperand *b) {
    if (a->kind != PIR_OPER_VAL || b->kind != PIR_OPER_VAL) return false;
    if (a->u.val == b->u.val) return true;
    if (a->u.val >= fn->values.len || b->u.val >= fn->values.len) return false;
    PirInstId da = fn->values.data[a->u.val].def_inst;
    PirInstId db = fn->values.data[b->u.val].def_inst;
    if (da == PIR_INVALID_ID || db == PIR_INVALID_ID) return false;
    const PirInst *ia = &fn->insts.data[da];
    const PirInst *ib = &fn->insts.data[db];
    if (ia->op == PIR_OP_SPLAT && ib->op == PIR_OP_SPLAT &&
        ia->operand_count == 1u && ib->operand_count == 1u &&
        pir_type_eq(ia->ty, ib->ty)) {
        if (ia->operands[0].kind == PIR_OPER_VAL && ib->operands[0].kind == PIR_OPER_VAL) {
            return ia->operands[0].u.val == ib->operands[0].u.val;
        }
        uint64_t ca = 0u, cb = 0u;
        if (eval_const_int_op(fn, &ia->operands[0], &ca) &&
            eval_const_int_op(fn, &ib->operands[0], &cb)) {
            return ca == cb;
        }
    }
    return false;
}

static bool a64_eval_vec_splat_u64(const PirFunction *fn, const PirOperand *op, uint64_t *out) {
    if (op->kind != PIR_OPER_VAL || op->u.val >= fn->values.len) return false;
    PirValueId cur = op->u.val;
    bool has_ins_val = false;
    uint64_t ins_val = 0u;
    for (int depth = 0; depth < 16; ++depth) {
        const PirValueDef *vd = &fn->values.data[cur];
        if (vd->def_inst == PIR_INVALID_ID) return false;
        const PirInst *d = &fn->insts.data[vd->def_inst];
        if (d->op == PIR_OP_COPY && d->operand_count == 1u &&
            d->operands[0].kind == PIR_OPER_VAL && d->operands[0].u.val < fn->values.len) {
            cur = d->operands[0].u.val;
            continue;
        }
        if (d->op == PIR_OP_SPLAT && d->operand_count == 1u) {
            uint64_t cv = 0u;
            if (!eval_const_int_op(fn, &d->operands[0], &cv)) return false;
            PirType sty = d->operands[0].type;
            if (sty.kind == PIR_TYPE_SCALAR) {
                if (sty.u.scalar == PIR_SCALAR_I8)       cv &= 0xFFu;
                else if (sty.u.scalar == PIR_SCALAR_I16) cv &= 0xFFFFu;
                else if (sty.u.scalar == PIR_SCALAR_I32) cv &= 0xFFFFFFFFu;
            }
            if (has_ins_val && cv != ins_val) return false;
            *out = cv;
            return true;
        }
        if (d->op == PIR_OP_INSERT && d->operand_count >= 2u) {
            uint64_t cv = 0u;
            if (!eval_const_int_op(fn, &d->operands[1], &cv)) return false;
            PirType sty = d->operands[1].type;
            if (sty.kind == PIR_TYPE_SCALAR) {
                if (sty.u.scalar == PIR_SCALAR_I8)       cv &= 0xFFu;
                else if (sty.u.scalar == PIR_SCALAR_I16) cv &= 0xFFFFu;
                else if (sty.u.scalar == PIR_SCALAR_I32) cv &= 0xFFFFFFFFu;
            }
            if (!has_ins_val) {
                has_ins_val = true;
                ins_val = cv;
            } else if (cv != ins_val) {
                return false;
            }
            if (d->operands[0].kind == PIR_OPER_UNDEF) {
                *out = ins_val;
                return true;
            }
            if (d->operands[0].kind == PIR_OPER_VAL && d->operands[0].u.val < fn->values.len) {
                cur = d->operands[0].u.val;
                continue;
            }
            return false;
        }
        return false;
    }
    return false;
}

static bool a64_try_match_vec_bic_imm(const PirFunction *fn, PirType vec_ty,
                                      const PirOperand *op, MVecArr *out_arr,
                                      uint8_t *out_imm8, uint8_t *out_shift,
                                      PirInstId *out_splat_iid) {
    if (vec_ty.kind != PIR_TYPE_VECTOR) return false;
    uint32_t vbits = pir_vec_bits(vec_ty.u.vec);
    if (vbits != 64u && vbits != 128u) return false;
    uint64_t cval = 0u;
    if (!a64_eval_vec_splat_u64(fn, op, &cval)) return false;

    uint32_t ebits = pir_scalar_bits(pir_vec_elem_scalar(vec_ty.u.vec), 8u);
    uint32_t pat32 = 0u;
    if (ebits == 8u) {
        uint32_t b = (uint32_t)(cval & 0xFFu);
        pat32 = b | (b << 8u) | (b << 16u) | (b << 24u);
    } else if (ebits == 16u) {
        uint32_t h = (uint32_t)(cval & 0xFFFFu);
        pat32 = h | (h << 16u);
    } else if (ebits == 32u) {
        pat32 = (uint32_t)cval;
    } else if (ebits == 64u) {
        if ((uint32_t)cval != (uint32_t)(cval >> 32u)) return false;
        pat32 = (uint32_t)cval;
    } else {
        return false;
    }

    uint32_t inv32 = ~pat32;
    if (inv32 == 0u) return false;
    bool is_q = (vbits == 128u);
    bool matched = false;
    if ((inv32 & 0xFFFFu) == (inv32 >> 16u)) {
        uint32_t inv16 = inv32 & 0xFFFFu;
        if ((inv16 & 0xFF00u) == 0u) {
            *out_arr   = is_q ? MARR_8H : MARR_4H;
            *out_imm8  = (uint8_t)inv16;
            *out_shift = 0u;
            matched    = true;
        } else if ((inv16 & 0x00FFu) == 0u) {
            *out_arr   = is_q ? MARR_8H : MARR_4H;
            *out_imm8  = (uint8_t)(inv16 >> 8u);
            *out_shift = 8u;
            matched    = true;
        }
    }
    if (!matched) {
        for (uint32_t s = 0u; s < 32u; s += 8u) {
            if ((inv32 & ~(0xFFu << s)) == 0u) {
                *out_arr   = is_q ? MARR_4S : MARR_2S;
                *out_imm8  = (uint8_t)(inv32 >> s);
                *out_shift = (uint8_t)s;
                matched    = true;
                break;
            }
        }
    }
    if (!matched) return false;

    if (out_splat_iid) {
        *out_splat_iid = PIR_INVALID_ID;
        if (op->kind == PIR_OPER_VAL && op->u.val < fn->values.len) {
            PirInstId did = fn->values.data[op->u.val].def_inst;
            if (did != PIR_INVALID_ID && fn->insts.data[did].op == PIR_OP_SPLAT) {
                *out_splat_iid = did;
            }
        }
    }
    return true;
}

static bool a64_is_vec_zero_op(const PirFunction *fn, const PirOperand *op) {
    uint64_t cv = 0u;
    return a64_eval_vec_splat_u64(fn, op, &cv) && cv == 0u;
}

static bool a64_scalar_shift_amt_in_range(const PirFunction *fn, const PirOperand *op,
                                          uint32_t ebits, int depth) {
    if (depth > 4) return false;
    uint64_t elem_mask = (ebits == 64u) ? UINT64_MAX : ((UINT64_C(1) << ebits) - 1u);
    uint64_t cv = 0u;
    if (eval_const_int_op(fn, op, &cv)) {
        return (cv & elem_mask) < (uint64_t)ebits;
    }
    if (op->kind != PIR_OPER_VAL || op->u.val >= fn->values.len) return false;
    PirInstId did = fn->values.data[op->u.val].def_inst;
    if (did == PIR_INVALID_ID) return false;
    const PirInst *d = &fn->insts.data[did];
    if (d->op == PIR_OP_COPY && d->operand_count == 1u) {
        return a64_scalar_shift_amt_in_range(fn, &d->operands[0], ebits, depth + 1);
    }
    if (d->op == PIR_OP_AND && d->operand_count == 2u) {
        for (uint32_t k = 0u; k < 2u; ++k) {
            if (eval_const_int_op(fn, &d->operands[k], &cv) && (cv & elem_mask) < (uint64_t)ebits) {
                return true;
            }
        }
    }
    if (d->op == PIR_OP_SHR && d->operand_count == 2u && d->ty.kind == PIR_TYPE_SCALAR) {
        uint32_t sbits = pir_scalar_bits(d->ty.u.scalar, 8u);
        uint64_t smask = (sbits == 64u) ? UINT64_MAX : ((UINT64_C(1) << sbits) - 1u);
        if (eval_const_int_op(fn, &d->operands[1], &cv)) {
            uint64_t sh = cv & (uint64_t)(sbits - 1u);
            if ((smask >> sh) < (uint64_t)ebits) return true;
        }
    }
    if ((d->op == PIR_OP_ZEXT || d->op == PIR_OP_TRUNC) && d->operand_count == 1u &&
        d->operands[0].type.kind == PIR_TYPE_SCALAR &&
        !pir_scalar_is_float(d->operands[0].type.u.scalar)) {
        return a64_scalar_shift_amt_in_range(fn, &d->operands[0], ebits, depth + 1);
    }
    return false;
}

/* True if every lane of vector operand `op` is provably in [0, ebits - 1]. */
static bool a64_vec_shift_amt_in_range(const PirFunction *fn, const PirOperand *op,
                                       uint32_t ebits, int depth) {
    if (depth > 16) return false;
    if (op->kind == PIR_OPER_UNDEF) return true;
    if (op->kind != PIR_OPER_VAL || op->u.val >= fn->values.len) return false;
    PirInstId did = fn->values.data[op->u.val].def_inst;
    if (did == PIR_INVALID_ID) return false;
    const PirInst *d = &fn->insts.data[did];
    if (d->op == PIR_OP_COPY && d->operand_count == 1u) {
        return a64_vec_shift_amt_in_range(fn, &d->operands[0], ebits, depth + 1);
    }
    if (d->op == PIR_OP_SPLAT && d->operand_count == 1u) {
        return a64_scalar_shift_amt_in_range(fn, &d->operands[0], ebits, 0);
    }
    if (d->op == PIR_OP_AND && d->operand_count == 2u) {
        return a64_vec_shift_amt_in_range(fn, &d->operands[0], ebits, depth + 1) ||
               a64_vec_shift_amt_in_range(fn, &d->operands[1], ebits, depth + 1);
    }
    if (d->op == PIR_OP_INSERT && d->operand_count >= 2u) {
        return a64_scalar_shift_amt_in_range(fn, &d->operands[1], ebits, 0) &&
               a64_vec_shift_amt_in_range(fn, &d->operands[0], ebits, depth + 1);
    }
    return false;
}

static bool a64_val_def_is_fused(const PirFunction *fn, const bool *inst_fused,
                                 const PirOperand *op) {
    if (!inst_fused || op->kind != PIR_OPER_VAL || op->u.val >= fn->values.len) return false;
    PirInstId did = fn->values.data[op->u.val].def_inst;
    return did != PIR_INVALID_ID && inst_fused[did];
}

static bool try_match_vec_widening_mul(const PirFunction *fn, const uint32_t *val_uses,
                                       const bool *inst_fused, const bool *is_fusion_root,
                                       PirBlockId bid, const PirInst *mul_ins,
                                       bool *out_signed, PirOperand *out_a, PirOperand *out_b,
                                       PirInstId *fids, uint32_t *out_nf) {
    if (mul_ins->op != PIR_OP_MUL || mul_ins->operand_count != 2u ||
        mul_ins->ty.kind != PIR_TYPE_VECTOR ||
        (mul_ins->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) {
        return false;
    }
    PirVecType dvt = mul_ins->ty.u.vec;
    PirVecType nvt = (dvt == PIR_VEC_V8I16) ? PIR_VEC_V8I8
                   : (dvt == PIR_VEC_V4I32) ? PIR_VEC_V4I16
                   : (dvt == PIR_VEC_V2I64) ? PIR_VEC_V2I32 : PIR_VEC_NONE;
    if (nvt == PIR_VEC_NONE) return false;
    if (mul_ins->operands[0].kind != PIR_OPER_VAL || mul_ins->operands[1].kind != PIR_OPER_VAL) {
        return false;
    }
    PirValueId v0 = mul_ins->operands[0].u.val;
    PirValueId v1 = mul_ins->operands[1].u.val;
    if (v0 >= fn->values.len || v1 >= fn->values.len) return false;
    const PirValueDef *vd0 = &fn->values.data[v0];
    const PirValueDef *vd1 = &fn->values.data[v1];
    if (vd0->def_inst == PIR_INVALID_ID || vd1->def_inst == PIR_INVALID_ID) return false;
    const PirInst *e0 = &fn->insts.data[vd0->def_inst];
    const PirInst *e1 = &fn->insts.data[vd1->def_inst];
    bool both_s = (e0->op == PIR_OP_SEXT && e1->op == PIR_OP_SEXT);
    bool both_u = (e0->op == PIR_OP_ZEXT && e1->op == PIR_OP_ZEXT);
    if (!both_s && !both_u) return false;
    if (e0->operand_count != 1u || e1->operand_count != 1u) return false;
    if (e0->operands[0].type.kind != PIR_TYPE_VECTOR || e0->operands[0].type.u.vec != nvt ||
        e1->operands[0].type.kind != PIR_TYPE_VECTOR || e1->operands[0].type.u.vec != nvt) {
        return false;
    }
    if (a64_val_def_is_fused(fn, inst_fused, &e0->operands[0]) ||
        a64_val_def_is_fused(fn, inst_fused, &e1->operands[0])) {
        return false;
    }
    uint32_t nf = 0u;
    if (fids) {
        if (v0 == v1) {
            if (vd0->def_block == bid && val_uses[v0] == 2u &&
                !inst_fused[vd0->def_inst] && (!is_fusion_root || !is_fusion_root[vd0->def_inst])) {
                fids[nf++] = vd0->def_inst;
            }
        } else {
            if (vd0->def_block == bid && val_uses[v0] == 1u &&
                !inst_fused[vd0->def_inst] && (!is_fusion_root || !is_fusion_root[vd0->def_inst])) {
                fids[nf++] = vd0->def_inst;
            }
            if (vd1->def_block == bid && val_uses[v1] == 1u &&
                !inst_fused[vd1->def_inst] && (!is_fusion_root || !is_fusion_root[vd1->def_inst])) {
                fids[nf++] = vd1->def_inst;
            }
        }
    }
    *out_signed = both_s;
    *out_a      = e0->operands[0];
    *out_b      = e1->operands[0];
    if (out_nf) *out_nf = nf;
    return true;
}

static bool try_match_vec_widening_mac(const PirFunction *fn, const uint32_t *val_uses,
                                       const bool *inst_fused, const bool *is_fusion_root,
                                       bool check_fused, PirBlockId bid, const PirInst *ins,
                                       bool *out_signed, PirOperand *out_acc,
                                       PirOperand *out_a, PirOperand *out_b,
                                       PirInstId *fids, uint32_t *out_nf) {
    if ((ins->op != PIR_OP_ADD && ins->op != PIR_OP_SUB) || ins->operand_count != 2u ||
        ins->ty.kind != PIR_TYPE_VECTOR ||
        (ins->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) {
        return false;
    }
    PirVecType dvt = ins->ty.u.vec;
    if (dvt != PIR_VEC_V8I16 && dvt != PIR_VEC_V4I32 && dvt != PIR_VEC_V2I64) return false;
    uint32_t first_side = (ins->op == PIR_OP_SUB) ? 1u : 0u;
    for (uint32_t side = first_side; side < 2u; ++side) {
        const PirOperand *mop = &ins->operands[side];
        if (mop->kind != PIR_OPER_VAL || mop->u.val >= fn->values.len) continue;
        if (val_uses[mop->u.val] != 1u) continue;
        const PirValueDef *mvd = &fn->values.data[mop->u.val];
        if (mvd->def_inst == PIR_INVALID_ID || mvd->def_block != bid) continue;
        if (check_fused ? !inst_fused[mvd->def_inst]
                        : (inst_fused[mvd->def_inst] ||
                           (is_fusion_root && is_fusion_root[mvd->def_inst]))) {
            continue;
        }
        const PirInst *mi = &fn->insts.data[mvd->def_inst];
        uint32_t nf = 0u;
        if (try_match_vec_widening_mul(fn, val_uses, inst_fused, is_fusion_root, bid, mi,
                                       out_signed, out_a, out_b,
                                       fids ? (fids + 1) : NULL, &nf)) {
            if (a64_val_def_is_fused(fn, inst_fused, &ins->operands[1u - side])) continue;
            if (fids) fids[0] = mvd->def_inst;
            if (out_nf) *out_nf = nf + 1u;
            *out_acc = ins->operands[1u - side];
            return true;
        }
    }
    return false;
}

static bool try_match_vec_mla(const PirFunction *fn, const uint32_t *val_uses,
                              const bool *inst_fused, const bool *is_fusion_root,
                              bool check_fused, PirBlockId bid, const PirInst *ins,
                              PirInstId *out_mul_id, PirOperand *out_acc,
                              PirOperand *out_m0, PirOperand *out_m1) {
    if ((ins->op != PIR_OP_ADD && ins->op != PIR_OP_SUB) || ins->operand_count != 2u ||
        ins->ty.kind != PIR_TYPE_VECTOR ||
        (ins->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) {
        return false;
    }
    PirVecType vt = ins->ty.u.vec;
    if (vt != PIR_VEC_V8I8  && vt != PIR_VEC_V16I8 &&
        vt != PIR_VEC_V4I16 && vt != PIR_VEC_V8I16 &&
        vt != PIR_VEC_V2I32 && vt != PIR_VEC_V4I32) {
        return false;
    }
    uint32_t first_side = (ins->op == PIR_OP_SUB) ? 1u : 0u;
    for (uint32_t side = first_side; side < 2u; ++side) {
        const PirOperand *mop = &ins->operands[side];
        if (mop->kind != PIR_OPER_VAL || mop->u.val >= fn->values.len) continue;
        if (val_uses[mop->u.val] != 1u) continue;
        const PirValueDef *mvd = &fn->values.data[mop->u.val];
        if (mvd->def_inst == PIR_INVALID_ID || mvd->def_block != bid) continue;
        if (check_fused ? !inst_fused[mvd->def_inst]
                        : (inst_fused[mvd->def_inst] ||
                           (is_fusion_root && is_fusion_root[mvd->def_inst]))) {
            continue;
        }
        const PirInst *mi = &fn->insts.data[mvd->def_inst];
        if (mi->op != PIR_OP_MUL || mi->operand_count != 2u ||
            !pir_type_eq(mi->ty, ins->ty) ||
            (mi->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) {
            continue;
        }
        if (a64_val_def_is_fused(fn, inst_fused, &mi->operands[0]) ||
            a64_val_def_is_fused(fn, inst_fused, &mi->operands[1]) ||
            a64_val_def_is_fused(fn, inst_fused, &ins->operands[1u - side])) {
            continue;
        }
        *out_mul_id = mvd->def_inst;
        *out_acc    = ins->operands[1u - side];
        *out_m0     = mi->operands[0];
        *out_m1     = mi->operands[1];
        return true;
    }
    return false;
}

static bool a64_is_neon_int_vec(PirVecType vt) {
    return vt == PIR_VEC_V8I8  || vt == PIR_VEC_V16I8 ||
           vt == PIR_VEC_V4I16 || vt == PIR_VEC_V8I16 ||
           vt == PIR_VEC_V2I32 || vt == PIR_VEC_V4I32 ||
           vt == PIR_VEC_V2I64;
}

static bool try_match_vec_usub_sat_select(const PirFunction *fn, const uint32_t *val_uses,
                                          const bool *inst_fused, const bool *is_fusion_root,
                                          PirBlockId bid, const PirInst *sel,
                                          PirOperand *out_a, PirOperand *out_b,
                                          PirInstId *fids, uint32_t *out_nf) {
    if (sel->op != PIR_OP_SELECT || sel->operand_count != 3u ||
        sel->ty.kind != PIR_TYPE_VECTOR || !a64_is_neon_int_vec(sel->ty.u.vec) ||
        sel->operands[0].kind != PIR_OPER_VAL) {
        return false;
    }
    bool sub_when_true = false;
    const PirOperand *sub_op = NULL;
    if (a64_is_vec_zero_op(fn, &sel->operands[2])) {
        sub_when_true = true;
        sub_op = &sel->operands[1];
    } else if (a64_is_vec_zero_op(fn, &sel->operands[1])) {
        sub_when_true = false;
        sub_op = &sel->operands[2];
    } else {
        return false;
    }
    if (sub_op->kind != PIR_OPER_VAL || sub_op->u.val >= fn->values.len) return false;
    const PirValueDef *svd = &fn->values.data[sub_op->u.val];
    if (svd->def_inst == PIR_INVALID_ID) return false;
    const PirInst *sub = &fn->insts.data[svd->def_inst];
    if (sub->op != PIR_OP_SUB || sub->operand_count != 2u ||
        !pir_type_eq(sub->ty, sel->ty) ||
        (sub->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) {
        return false;
    }
    PirValueId cv = sel->operands[0].u.val;
    if (cv >= fn->values.len) return false;
    const PirValueDef *cvd = &fn->values.data[cv];
    if (cvd->def_inst == PIR_INVALID_ID) return false;
    const PirInst *cmp = &fn->insts.data[cvd->def_inst];
    if (cmp->operand_count != 2u || !pir_type_eq(cmp->ty, sel->ty)) return false;

    const PirOperand *a = &sub->operands[0];
    const PirOperand *b = &sub->operands[1];
    bool ok = false;
    if (a64_vec_oper_same(fn, &cmp->operands[0], a) && a64_vec_oper_same(fn, &cmp->operands[1], b)) {
        ok = sub_when_true ? (cmp->op == PIR_OP_CMP_GE_U || cmp->op == PIR_OP_CMP_GT_U)
                           : (cmp->op == PIR_OP_CMP_LT_U || cmp->op == PIR_OP_CMP_LE_U);
    } else if (a64_vec_oper_same(fn, &cmp->operands[0], b) && a64_vec_oper_same(fn, &cmp->operands[1], a)) {
        ok = sub_when_true ? (cmp->op == PIR_OP_CMP_LE_U || cmp->op == PIR_OP_CMP_LT_U)
                           : (cmp->op == PIR_OP_CMP_GT_U || cmp->op == PIR_OP_CMP_GE_U);
    }
    if (!ok) return false;
    if (a64_val_def_is_fused(fn, inst_fused, a) || a64_val_def_is_fused(fn, inst_fused, b)) {
        return false;
    }
    uint32_t nf = 0u;
    if (fids) {
        if (cvd->def_block == bid && val_uses[cv] == 1u &&
            !inst_fused[cvd->def_inst] && (!is_fusion_root || !is_fusion_root[cvd->def_inst])) {
            fids[nf++] = cvd->def_inst;
        }
        if (svd->def_block == bid && val_uses[sub_op->u.val] == 1u &&
            !inst_fused[svd->def_inst] && (!is_fusion_root || !is_fusion_root[svd->def_inst])) {
            fids[nf++] = svd->def_inst;
        }
    }
    *out_a = *a;
    *out_b = *b;
    if (out_nf) *out_nf = nf;
    return true;
}

static bool a64_match_vec_minmax_u(const PirFunction *fn, const PirInst *sel,
                                   bool want_max, PirInstId *out_cmp_id,
                                   PirValueId *out_cmp_v) {
    if (sel->op != PIR_OP_SELECT || sel->operand_count != 3u ||
        sel->ty.kind != PIR_TYPE_VECTOR || !a64_is_neon_int_vec(sel->ty.u.vec) ||
        sel->operands[0].kind != PIR_OPER_VAL) {
        return false;
    }
    PirValueId cv = sel->operands[0].u.val;
    if (cv >= fn->values.len) return false;
    const PirValueDef *cvd = &fn->values.data[cv];
    if (cvd->def_inst == PIR_INVALID_ID) return false;
    const PirInst *cmp = &fn->insts.data[cvd->def_inst];
    if (cmp->operand_count != 2u || !pir_type_eq(cmp->ty, sel->ty)) return false;
    const PirOperand *tv = &sel->operands[1];
    const PirOperand *fv = &sel->operands[2];
    bool ok = false;
    if (a64_vec_oper_same(fn, &cmp->operands[0], tv) && a64_vec_oper_same(fn, &cmp->operands[1], fv)) {
        ok = want_max ? (cmp->op == PIR_OP_CMP_GT_U || cmp->op == PIR_OP_CMP_GE_U)
                      : (cmp->op == PIR_OP_CMP_LT_U || cmp->op == PIR_OP_CMP_LE_U);
    } else if (a64_vec_oper_same(fn, &cmp->operands[0], fv) && a64_vec_oper_same(fn, &cmp->operands[1], tv)) {
        ok = want_max ? (cmp->op == PIR_OP_CMP_LT_U || cmp->op == PIR_OP_CMP_LE_U)
                      : (cmp->op == PIR_OP_CMP_GT_U || cmp->op == PIR_OP_CMP_GE_U);
    }
    if (!ok) return false;
    *out_cmp_id = cvd->def_inst;
    *out_cmp_v  = cv;
    return true;
}

static bool try_match_vec_usub_sat_sub(const PirFunction *fn, const uint32_t *val_uses,
                                       const bool *inst_fused, const bool *is_fusion_root,
                                       bool check_fused, PirBlockId bid, const PirInst *sub,
                                       PirOperand *out_a, PirOperand *out_b,
                                       PirInstId *fids, uint32_t *out_nf) {
    if (sub->op != PIR_OP_SUB || sub->operand_count != 2u ||
        sub->ty.kind != PIR_TYPE_VECTOR || !a64_is_neon_int_vec(sub->ty.u.vec) ||
        (sub->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) {
        return false;
    }
    /* Form 1: sub(max_u(x, y), b) where b == x or b == y -> uqsub(other, b) */
    if (sub->operands[0].kind == PIR_OPER_VAL && sub->operands[0].u.val < fn->values.len &&
        val_uses[sub->operands[0].u.val] == 1u) {
        const PirValueDef *svd = &fn->values.data[sub->operands[0].u.val];
        if (svd->def_inst != PIR_INVALID_ID && svd->def_block == bid &&
            (check_fused ? inst_fused[svd->def_inst]
                         : (!inst_fused[svd->def_inst] && (!is_fusion_root || !is_fusion_root[svd->def_inst])))) {
            const PirInst *sel = &fn->insts.data[svd->def_inst];
            PirInstId cid = PIR_INVALID_ID;
            PirValueId cv = PIR_INVALID_ID;
            if (a64_match_vec_minmax_u(fn, sel, true, &cid, &cv)) {
                const PirOperand *other = NULL;
                if (a64_vec_oper_same(fn, &sel->operands[2], &sub->operands[1]))      other = &sel->operands[1];
                else if (a64_vec_oper_same(fn, &sel->operands[1], &sub->operands[1])) other = &sel->operands[2];
                if (other && !a64_val_def_is_fused(fn, inst_fused, other) &&
                    !a64_val_def_is_fused(fn, inst_fused, &sub->operands[1])) {
                    uint32_t nf = 0u;
                    if (fids) {
                        fids[nf++] = svd->def_inst;
                        if (fn->values.data[cv].def_block == bid && val_uses[cv] == 1u &&
                            !inst_fused[cid] && (!is_fusion_root || !is_fusion_root[cid])) {
                            fids[nf++] = cid;
                        }
                    }
                    *out_a = *other;
                    *out_b = sub->operands[1];
                    if (out_nf) *out_nf = nf;
                    return true;
                }
            }
        }
    }
    /* Form 2: sub(a, min_u(x, y)) where a == x or a == y -> uqsub(a, other) */
    if (sub->operands[1].kind == PIR_OPER_VAL && sub->operands[1].u.val < fn->values.len &&
        val_uses[sub->operands[1].u.val] == 1u) {
        const PirValueDef *svd = &fn->values.data[sub->operands[1].u.val];
        if (svd->def_inst != PIR_INVALID_ID && svd->def_block == bid &&
            (check_fused ? inst_fused[svd->def_inst]
                         : (!inst_fused[svd->def_inst] && (!is_fusion_root || !is_fusion_root[svd->def_inst])))) {
            const PirInst *sel = &fn->insts.data[svd->def_inst];
            PirInstId cid = PIR_INVALID_ID;
            PirValueId cv = PIR_INVALID_ID;
            if (a64_match_vec_minmax_u(fn, sel, false, &cid, &cv)) {
                const PirOperand *other = NULL;
                if (a64_vec_oper_same(fn, &sel->operands[1], &sub->operands[0]))      other = &sel->operands[2];
                else if (a64_vec_oper_same(fn, &sel->operands[2], &sub->operands[0])) other = &sel->operands[1];
                if (other && !a64_val_def_is_fused(fn, inst_fused, &sub->operands[0]) &&
                    !a64_val_def_is_fused(fn, inst_fused, other)) {
                    uint32_t nf = 0u;
                    if (fids) {
                        fids[nf++] = svd->def_inst;
                        if (fn->values.data[cv].def_block == bid && val_uses[cv] == 1u &&
                            !inst_fused[cid] && (!is_fusion_root || !is_fusion_root[cid])) {
                            fids[nf++] = cid;
                        }
                    }
                    *out_a = sub->operands[0];
                    *out_b = *other;
                    if (out_nf) *out_nf = nf;
                    return true;
                }
            }
        }
    }
    return false;
}

static bool a64_is_neon_minmax_vec(PirVecType vt) {
    return vt == PIR_VEC_V8I8  || vt == PIR_VEC_V16I8 ||
           vt == PIR_VEC_V4I16 || vt == PIR_VEC_V8I16 ||
           vt == PIR_VEC_V2I32 || vt == PIR_VEC_V4I32;
}

/* Match vector `select(cmp_{lt,le,gt,ge}_{s,u}(a, b), a, b)` -> NEON smin/smax/umin/umax. */
static bool try_match_a64_vec_minmax_select(const PirFunction *fn, const bool *inst_fused,
                                            PirBlockId bid, const PirInst *sel,
                                            PirInstId *out_cmp_id, MOpcode *out_op,
                                            PirOperand *out_s1, PirOperand *out_s2) {
    if (sel->op != PIR_OP_SELECT || sel->operand_count != 3u ||
        sel->ty.kind != PIR_TYPE_VECTOR || !a64_is_neon_minmax_vec(sel->ty.u.vec) ||
        sel->operands[0].kind != PIR_OPER_VAL) {
        return false;
    }
    PirValueId cv = sel->operands[0].u.val;
    if (cv >= fn->values.len) return false;
    const PirValueDef *cvd = &fn->values.data[cv];
    if (cvd->def_inst == PIR_INVALID_ID || cvd->def_block != bid) return false;
    const PirInst *cmp = &fn->insts.data[cvd->def_inst];
    if (cmp->operand_count != 2u || !pir_type_eq(cmp->ty, sel->ty)) return false;
    if (cmp->op < PIR_OP_CMP_LT_S || cmp->op > PIR_OP_CMP_GE_U) return false;

    bool direct = a64_vec_oper_same(fn, &cmp->operands[0], &sel->operands[1]) &&
                  a64_vec_oper_same(fn, &cmp->operands[1], &sel->operands[2]);
    bool swapped = !direct &&
                   a64_vec_oper_same(fn, &cmp->operands[0], &sel->operands[2]) &&
                   a64_vec_oper_same(fn, &cmp->operands[1], &sel->operands[1]);
    if (!direct && !swapped) return false;

    PirOperand op_x = direct ? sel->operands[1] : sel->operands[2];
    PirOperand op_y = direct ? sel->operands[2] : sel->operands[1];
    if (a64_val_def_is_fused(fn, inst_fused, &op_x) ||
        a64_val_def_is_fused(fn, inst_fused, &op_y)) {
        return false;
    }

    bool is_u  = (cmp->op == PIR_OP_CMP_LT_U || cmp->op == PIR_OP_CMP_LE_U ||
                  cmp->op == PIR_OP_CMP_GT_U || cmp->op == PIR_OP_CMP_GE_U);
    bool is_lt = (cmp->op == PIR_OP_CMP_LT_S || cmp->op == PIR_OP_CMP_LE_S ||
                  cmp->op == PIR_OP_CMP_LT_U || cmp->op == PIR_OP_CMP_LE_U);
    bool want_min = direct ? is_lt : !is_lt;
    MOpcode mop = is_u ? (want_min ? MI_A64_VUMIN : MI_A64_VUMAX)
                       : (want_min ? MI_A64_VSMIN : MI_A64_VSMAX);

    if (out_cmp_id) *out_cmp_id = cvd->def_inst;
    if (out_op)     *out_op     = mop;
    if (out_s1)     *out_s1     = op_x;
    if (out_s2)     *out_s2     = op_y;
    return true;
}

static bool a64_is_addv_vec(PirVecType vt) {
    return vt == PIR_VEC_V8I8  || vt == PIR_VEC_V16I8 ||
           vt == PIR_VEC_V4I16 || vt == PIR_VEC_V8I16 ||
           vt == PIR_VEC_V4I32;
}

/* Match horizontal shuffle-add reduction tree feeding `extract(cur, 0)` -> NEON `addv`. */
static bool try_match_vec_horiz_addv_extract(const PirFunction *fn, const uint32_t *val_uses,
                                             const bool *inst_fused, const bool *is_fusion_root,
                                             bool check_fused, PirBlockId bid, const PirInst *ex,
                                             PirOperand *out_src, PirInstId fids[8], uint32_t *out_nf) {
    if (ex->op != PIR_OP_EXTRACT || ex->imm_u64 != 0u || ex->operand_count != 1u ||
        ex->ty.kind != PIR_TYPE_VECTOR || !a64_is_addv_vec(ex->ty.u.vec) ||
        ex->operands[0].kind != PIR_OPER_VAL) {
        return false;
    }
    PirVecType vt = ex->ty.u.vec;
    uint32_t lanes = pir_vec_lanes(vt);
    uint32_t steps = (lanes == 4u) ? 2u : (lanes == 8u) ? 3u : 4u;
    uint32_t seen_halves = 0u;
    uint32_t nf = 0u;
    PirValueId cur_v = ex->operands[0].u.val;
    uint32_t exp_uses = 1u;

    for (uint32_t s = 0u; s < steps; ++s) {
        if (cur_v >= fn->values.len || val_uses[cur_v] != exp_uses) return false;
        const PirValueDef *avd = &fn->values.data[cur_v];
        if (avd->def_inst == PIR_INVALID_ID || avd->def_block != bid) return false;
        if (check_fused ? !inst_fused[avd->def_inst]
                        : (inst_fused[avd->def_inst] ||
                           (is_fusion_root && is_fusion_root[avd->def_inst]))) {
            return false;
        }
        const PirInst *add = &fn->insts.data[avd->def_inst];
        if (add->op != PIR_OP_ADD || add->operand_count != 2u ||
            !pir_type_eq(add->ty, ex->ty) ||
            (add->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) {
            return false;
        }
        bool matched_step = false;
        for (uint32_t side = 0u; side < 2u && !matched_step; ++side) {
            const PirOperand *sh_op  = &add->operands[side];
            const PirOperand *prv_op = &add->operands[1u - side];
            if (sh_op->kind != PIR_OPER_VAL || prv_op->kind != PIR_OPER_VAL) continue;
            PirValueId sh_v  = sh_op->u.val;
            PirValueId prv_v = prv_op->u.val;
            if (sh_v >= fn->values.len || val_uses[sh_v] != 1u || prv_v >= fn->values.len) continue;
            const PirValueDef *svd = &fn->values.data[sh_v];
            if (svd->def_inst == PIR_INVALID_ID || svd->def_block != bid) continue;
            if (check_fused ? !inst_fused[svd->def_inst]
                            : (inst_fused[svd->def_inst] ||
                               (is_fusion_root && is_fusion_root[svd->def_inst]))) {
                continue;
            }
            const PirInst *sh = &fn->insts.data[svd->def_inst];
            if (sh->op != PIR_OP_SHUFFLE || sh->operand_count != 2u ||
                !pir_type_eq(sh->ty, ex->ty) || sh->shuffle_len != lanes || !sh->shuffle_mask) {
                continue;
            }
            bool op0_is_prv = (sh->operands[0].kind == PIR_OPER_VAL && sh->operands[0].u.val == prv_v);
            bool op1_is_prv = (sh->operands[1].kind == PIR_OPER_VAL && sh->operands[1].u.val == prv_v);
            if (!op0_is_prv && !op1_is_prv) continue;

            for (uint32_t bit = 0u; bit < steps; ++bit) {
                if ((seen_halves & (1u << bit)) != 0u) continue;
                uint32_t half = 1u << bit;
                bool ok_rot = true, ok_xor = true;
                for (uint32_t l = 0u; l < lanes; ++l) {
                    uint8_t m = sh->shuffle_mask[l];
                    bool from_a = (m < lanes);
                    if ((from_a && !op0_is_prv) || (!from_a && !op1_is_prv)) {
                        ok_rot = false; ok_xor = false; break;
                    }
                    uint32_t src_l = from_a ? (uint32_t)m : (uint32_t)(m - lanes);
                    if (src_l != ((l + half) % lanes)) ok_rot = false;
                    if (src_l != (l ^ half))           ok_xor = false;
                }
                if (ok_rot || ok_xor) {
                    seen_halves |= (1u << bit);
                    if (fids) {
                        fids[nf++] = avd->def_inst;
                        fids[nf++] = svd->def_inst;
                    }
                    exp_uses = 1u + (op0_is_prv ? 1u : 0u) + (op1_is_prv ? 1u : 0u);
                    cur_v = prv_v;
                    matched_step = true;
                    break;
                }
            }
        }
        if (!matched_step) return false;
    }
    if (seen_halves != ((1u << steps) - 1u)) return false;
    PirOperand src_op;
    memset(&src_op, 0, sizeof(src_op));
    src_op.kind = PIR_OPER_VAL;
    src_op.type = ex->ty;
    src_op.u.val = cur_v;
    if (a64_val_def_is_fused(fn, inst_fused, &src_op)) return false;
    if (out_src) *out_src = src_op;
    if (out_nf)  *out_nf  = nf;
    return true;
}

/* Match scalar `PIR_OP_ADD` reduction tree over all lanes extracted from one vector -> NEON `addv`. */
static bool try_match_vec_horiz_addv_add(const PirFunction *fn, const uint32_t *val_uses,
                                         const bool *inst_fused, const bool *is_fusion_root,
                                         bool check_fused, PirBlockId bid, const PirInst *root_add,
                                         PirVecType *out_vt, PirOperand *out_src,
                                         PirInstId fids[32], uint32_t *out_nf) {
    if (root_add->op != PIR_OP_ADD || root_add->operand_count != 2u ||
        root_add->ty.kind != PIR_TYPE_SCALAR ||
        (root_add->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) {
        return false;
    }
    PirScalarType sc = root_add->ty.u.scalar;
    if (sc != PIR_SCALAR_I8 && sc != PIR_SCALAR_I16 && sc != PIR_SCALAR_I32) return false;

    PirValueId stack[32];
    uint32_t sp = 0u;
    if (root_add->operands[0].kind != PIR_OPER_VAL || root_add->operands[1].kind != PIR_OPER_VAL) {
        return false;
    }
    stack[sp++] = root_add->operands[0].u.val;
    stack[sp++] = root_add->operands[1].u.val;

    PirVecType vt = PIR_VEC_NONE;
    PirValueId vec_val = PIR_INVALID_ID;
    uint32_t lane_mask = 0u;
    uint32_t leaf_cnt = 0u;
    uint32_t nf = 0u;

    while (sp > 0u) {
        PirValueId v = stack[--sp];
        if (v >= fn->values.len || val_uses[v] != 1u) return false;
        const PirValueDef *vd = &fn->values.data[v];
        if (vd->def_inst == PIR_INVALID_ID || vd->def_block != bid) return false;
        if (check_fused ? !inst_fused[vd->def_inst]
                        : (inst_fused[vd->def_inst] ||
                           (is_fusion_root && is_fusion_root[vd->def_inst]))) {
            return false;
        }
        const PirInst *di = &fn->insts.data[vd->def_inst];
        if (di->op == PIR_OP_ADD && di->operand_count == 2u &&
            pir_type_eq(di->ty, root_add->ty) &&
            (di->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) == 0u &&
            di->operands[0].kind == PIR_OPER_VAL && di->operands[1].kind == PIR_OPER_VAL) {
            if (nf >= 31u || sp + 2u > 32u) return false;
            if (fids) fids[nf] = vd->def_inst;
            nf++;
            stack[sp++] = di->operands[0].u.val;
            stack[sp++] = di->operands[1].u.val;
            continue;
        }
        if (di->op == PIR_OP_EXTRACT && di->operand_count == 1u &&
            di->ty.kind == PIR_TYPE_VECTOR && a64_is_addv_vec(di->ty.u.vec) &&
            pir_vec_elem_scalar(di->ty.u.vec) == sc &&
            di->operands[0].kind == PIR_OPER_VAL) {
            if (vt == PIR_VEC_NONE) {
                vt = di->ty.u.vec;
                vec_val = di->operands[0].u.val;
            } else if (di->ty.u.vec != vt || di->operands[0].u.val != vec_val) {
                return false;
            }
            uint32_t lanes = pir_vec_lanes(vt);
            if (di->imm_u64 >= (uint64_t)lanes) return false;
            uint32_t bit = 1u << (uint32_t)di->imm_u64;
            if ((lane_mask & bit) != 0u) return false;
            lane_mask |= bit;
            leaf_cnt++;
            if (nf >= 32u) return false;
            if (fids) fids[nf] = vd->def_inst;
            nf++;
            continue;
        }
        return false;
    }

    if (vt == PIR_VEC_NONE || vec_val >= fn->values.len) return false;
    uint32_t lanes = pir_vec_lanes(vt);
    if (leaf_cnt != lanes || lane_mask != ((1u << lanes) - 1u)) return false;
    PirOperand src_op;
    memset(&src_op, 0, sizeof(src_op));
    src_op.kind  = PIR_OPER_VAL;
    src_op.type  = pir_type_vec(vt);
    src_op.u.val = vec_val;
    if (a64_val_def_is_fused(fn, inst_fused, &src_op)) return false;
    if (out_vt)  *out_vt  = vt;
    if (out_src) *out_src = src_op;
    if (out_nf)  *out_nf  = nf;
    return true;
}

static bool try_match_ubfx_and(const PirFunction *fn, const uint32_t *val_uses,
                               PirBlockId bid, const PirInst *and_ins,
                               PirInstId *out_shr_id, PirOperand *out_src,
                               uint8_t *out_lsb, uint8_t *out_width) {
    if (and_ins->op != PIR_OP_AND || and_ins->ty.kind != PIR_TYPE_SCALAR ||
        and_ins->operand_count != 2u) return false;
    uint32_t bits = pir_scalar_bits(and_ins->ty.u.scalar, 8u);
    if (bits != 32u && bits != 64u) return false;
    uint64_t mask = 0u;
    PirOperand vop;
    if (eval_const_int_op(fn, &and_ins->operands[1], &mask) &&
        and_ins->operands[0].kind == PIR_OPER_VAL) {
        vop = and_ins->operands[0];
    } else if (eval_const_int_op(fn, &and_ins->operands[0], &mask) &&
               and_ins->operands[1].kind == PIR_OPER_VAL) {
        vop = and_ins->operands[1];
    } else {
        return false;
    }
    uint64_t full = (bits == 64u) ? UINT64_MAX : ((1ULL << bits) - 1ULL);
    mask &= full;
    if (mask == 0u || mask == full || (mask & (mask + 1u)) != 0u) return false;
    uint8_t width = 0u;
    for (uint64_t t = mask; t != 0u; t >>= 1u) width++;
    PirValueId sv = vop.u.val;
    if (sv >= fn->values.len || val_uses[sv] != 1u) return false;
    const PirValueDef *svd = &fn->values.data[sv];
    if (svd->def_inst == PIR_INVALID_ID || svd->def_block != bid) return false;
    const PirInst *sh = &fn->insts.data[svd->def_inst];
    if ((sh->op != PIR_OP_SHR && sh->op != PIR_OP_SAR) || sh->operand_count != 2u ||
        (sh->flags & PIR_FLAG_TRAP) != 0u || !pir_type_eq(sh->ty, and_ins->ty)) return false;
    uint64_t lsb = 0u;
    if (!eval_const_int_op(fn, &sh->operands[1], &lsb) || lsb == 0u || lsb + width > bits) return false;
    *out_shr_id = svd->def_inst;
    *out_src    = sh->operands[0];
    *out_lsb    = (uint8_t)lsb;
    *out_width  = width;
    return true;
}

static bool try_match_ubfiz_and(const PirFunction *fn, const uint32_t *val_uses,
                                PirBlockId bid, const PirInst *and_ins,
                                PirInstId *out_shl_id, PirOperand *out_src,
                                uint8_t *out_lsb, uint8_t *out_width) {
    if (and_ins->op != PIR_OP_AND || and_ins->ty.kind != PIR_TYPE_SCALAR ||
        and_ins->operand_count != 2u) return false;
    uint32_t bits = pir_scalar_bits(and_ins->ty.u.scalar, 8u);
    if (bits != 32u && bits != 64u) return false;
    uint64_t mask = 0u;
    PirOperand vop;
    if (eval_const_int_op(fn, &and_ins->operands[1], &mask) &&
        and_ins->operands[0].kind == PIR_OPER_VAL) {
        vop = and_ins->operands[0];
    } else if (eval_const_int_op(fn, &and_ins->operands[0], &mask) &&
               and_ins->operands[1].kind == PIR_OPER_VAL) {
        vop = and_ins->operands[1];
    } else {
        return false;
    }
    PirValueId sv = vop.u.val;
    if (sv >= fn->values.len || val_uses[sv] != 1u) return false;
    const PirValueDef *svd = &fn->values.data[sv];
    if (svd->def_inst == PIR_INVALID_ID || svd->def_block != bid) return false;
    const PirInst *sh = &fn->insts.data[svd->def_inst];
    if (sh->op != PIR_OP_SHL || sh->operand_count != 2u ||
        (sh->flags & PIR_FLAG_TRAP) != 0u || !pir_type_eq(sh->ty, and_ins->ty)) return false;
    uint64_t lsb = 0u;
    if (!eval_const_int_op(fn, &sh->operands[1], &lsb) || lsb == 0u || lsb >= bits) return false;
    uint64_t full = (bits == 64u) ? UINT64_MAX : ((UINT64_C(1) << bits) - 1u);
    uint64_t hi   = (mask & full) >> lsb;
    if (hi == 0u || (hi & (hi + 1u)) != 0u) return false;
    uint8_t width = 0u;
    for (uint64_t t = hi; t != 0u; t >>= 1u) width++;
    if (width == 0u || (uint32_t)lsb + (uint32_t)width >= bits) return false;
    *out_shl_id = svd->def_inst;
    *out_src    = sh->operands[0];
    *out_lsb    = (uint8_t)lsb;
    *out_width  = width;
    return true;
}

static bool try_match_funnel_or(const PirFunction *fn, const uint32_t *val_uses,
                                PirBlockId bid, const PirInst *or_ins,
                                PirInstId *out_shr_id, PirInstId *out_shl_id,
                                PirOperand *out_lo, PirOperand *out_hi,
                                uint8_t *out_k) {
    if (or_ins->op != PIR_OP_OR || or_ins->ty.kind != PIR_TYPE_SCALAR ||
        or_ins->operand_count != 2u) return false;
    uint32_t bits = pir_scalar_bits(or_ins->ty.u.scalar, 8u);
    if (bits != 32u && bits != 64u) return false;
    if (or_ins->operands[0].kind != PIR_OPER_VAL ||
        or_ins->operands[1].kind != PIR_OPER_VAL) return false;
    PirValueId v0 = or_ins->operands[0].u.val;
    PirValueId v1 = or_ins->operands[1].u.val;
    if (v0 >= fn->values.len || v1 >= fn->values.len || v0 == v1) return false;
    if (val_uses[v0] != 1u || val_uses[v1] != 1u) return false;
    const PirValueDef *d0 = &fn->values.data[v0];
    const PirValueDef *d1 = &fn->values.data[v1];
    if (d0->def_inst == PIR_INVALID_ID || d0->def_block != bid ||
        d1->def_inst == PIR_INVALID_ID || d1->def_block != bid) return false;
    const PirInst *i0 = &fn->insts.data[d0->def_inst];
    const PirInst *i1 = &fn->insts.data[d1->def_inst];
    PirInstId shr_id = PIR_INVALID_ID, shl_id = PIR_INVALID_ID;
    const PirInst *shr_i = NULL, *shl_i = NULL;
    if (i0->op == PIR_OP_SHR && i1->op == PIR_OP_SHL) {
        shr_id = d0->def_inst; shr_i = i0;
        shl_id = d1->def_inst; shl_i = i1;
    } else if (i0->op == PIR_OP_SHL && i1->op == PIR_OP_SHR) {
        shl_id = d0->def_inst; shl_i = i0;
        shr_id = d1->def_inst; shr_i = i1;
    } else {
        return false;
    }
    if (shr_i->operand_count != 2u || shl_i->operand_count != 2u ||
        (shr_i->flags & PIR_FLAG_TRAP) != 0u || (shl_i->flags & PIR_FLAG_TRAP) != 0u ||
        !pir_type_eq(shr_i->ty, or_ins->ty) || !pir_type_eq(shl_i->ty, or_ins->ty)) {
        return false;
    }
    uint64_t kr = 0u, kl = 0u;
    if (!eval_const_int_op(fn, &shr_i->operands[1], &kr) ||
        !eval_const_int_op(fn, &shl_i->operands[1], &kl)) return false;
    if (kr == 0u || kr >= bits || kl != bits - kr) return false;
    const PirOperand *lo = &shr_i->operands[0];
    const PirOperand *hi = &shl_i->operands[0];
    if (lo->kind == PIR_OPER_VAL && hi->kind == PIR_OPER_VAL && lo->u.val == hi->u.val) {
        return false; /* lo == hi is a rotate (ror) */
    }
    *out_shr_id = shr_id;
    *out_shl_id = shl_id;
    *out_lo     = *lo;
    *out_hi     = *hi;
    *out_k      = (uint8_t)kr;
    return true;
}

static bool a64_minst_preserves_flags(const MInst *ins) {
    switch ((unsigned)ins->op) {
        case MI_NOP: case MI_COPY:
        case MI_FRAME_ADDR: case MI_LOAD_SLOT: case MI_STORE_SLOT:
        case MI_LOAD_INARG: case MI_STORE_OUTARG:
        case MI_A64_MOVZ: case MI_A64_MOVN: case MI_A64_MOVK: case MI_A64_MOV_RR:
        case MI_A64_ADD_RR: case MI_A64_ADD_RI: case MI_A64_SUB_RR: case MI_A64_SUB_RI:
        case MI_A64_ADC: case MI_A64_SBC: case MI_A64_EXTR: case MI_A64_UBFX:
        case MI_A64_MUL: case MI_A64_MADD: case MI_A64_MSUB:
        case MI_A64_SMULL: case MI_A64_UMULL: case MI_A64_SMULH: case MI_A64_UMULH:
        case MI_A64_AND_RR: case MI_A64_ORR_RR: case MI_A64_EOR_RR:
        case MI_A64_AND_RI: case MI_A64_ORR_RI: case MI_A64_EOR_RI:
        case MI_A64_LSL_RR: case MI_A64_LSR_RR: case MI_A64_ASR_RR: case MI_A64_ROR_RR:
        case MI_A64_LSL_RI: case MI_A64_LSR_RI: case MI_A64_ASR_RI: case MI_A64_ROR_RI:
        case MI_A64_SXTB: case MI_A64_SXTH: case MI_A64_SXTW:
        case MI_A64_UXTB: case MI_A64_UXTH:
        case MI_A64_CSET: case MI_A64_CSEL: case MI_A64_CSINC: case MI_A64_CNEG:
        case MI_A64_FCSEL:
        case MI_A64_LDR: case MI_A64_LDR_REG: case MI_A64_STR: case MI_A64_STR_REG:
        case MI_A64_LDP: case MI_A64_STP:
        case MI_A64_SYM_ADDR:
        case MI_A64_FMOV_RR: case MI_A64_FMOV_IMM: case MI_A64_FMOV_G2F: case MI_A64_FMOV_F2G:
            return true;
        default:
            return false;
    }
}

static bool a64_op_is_uimm12_const(const PirFunction *fn, const PirOperand *op,
                                   uint8_t w, int64_t *out_imm) {
    uint64_t raw = 0u;
    if (!eval_const_int_op(fn, op, &raw)) return false;
    if (w <= 4u) raw &= 0xFFFFFFFFULL;
    if (a64_is_addsub_uimm(raw)) {
        *out_imm = (int64_t)raw;
        return true;
    }
    return false;
}

static bool a64_op_is_const_zero(const PirFunction *fn, const PirOperand *op, uint8_t w) {
    uint64_t raw = 0u;
    if (!eval_const_int_op(fn, op, &raw)) return false;
    if (w <= 4u) raw &= 0xFFFFFFFFULL;
    return raw == 0u;
}

static bool try_match_cinc_add(const PirFunction *fn, const uint32_t *val_uses,
                               PirBlockId bid, const PirInst *add_ins,
                               PirInstId *out_zext_id, PirInstId *out_cmp_id,
                               PirOperand *out_base, MCond *out_cond) {
    if (add_ins->op != PIR_OP_ADD || add_ins->ty.kind != PIR_TYPE_SCALAR ||
        add_ins->operand_count != 2u ||
        (add_ins->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) return false;
    PirScalarType sc = add_ins->ty.u.scalar;
    if (sc != PIR_SCALAR_I32 && sc != PIR_SCALAR_I64) return false;
    for (uint32_t side = 0u; side < 2u; ++side) {
        const PirOperand *op = &add_ins->operands[side];
        if (op->kind != PIR_OPER_VAL || op->u.val >= fn->values.len) continue;
        PirValueId zv = op->u.val;
        if (val_uses[zv] != 1u) continue;
        const PirValueDef *zvd = &fn->values.data[zv];
        if (zvd->def_inst == PIR_INVALID_ID || zvd->def_block != bid) continue;
        const PirInst *zi = &fn->insts.data[zvd->def_inst];
        if (zi->op != PIR_OP_ZEXT || zi->operand_count != 1u ||
            zi->operands[0].kind != PIR_OPER_VAL) continue;
        PirValueId cv = zi->operands[0].u.val;
        if (cv >= fn->values.len || val_uses[cv] != 1u) continue;
        const PirValueDef *cvd = &fn->values.data[cv];
        if (cvd->def_inst == PIR_INVALID_ID || cvd->def_block != bid) continue;
        const PirInst *ci = &fn->insts.data[cvd->def_inst];
        if (ci->ty.kind != PIR_TYPE_SCALAR) continue;
        MCond cond = MCOND_EQ;
        if (ci->op >= PIR_OP_CMP_EQ && ci->op <= PIR_OP_CMP_GE_U) {
            cond = pir_isel_icmp_to_mcond(ci->op);
        } else if (ci->op >= PIR_OP_FCMP_OEQ && ci->op <= PIR_OP_FCMP_UGE &&
                   fcmp_single_cond(ci->op, &cond)) {
            /* ok */
        } else {
            continue;
        }
        *out_zext_id = zvd->def_inst;
        *out_cmp_id  = cvd->def_inst;
        *out_base    = add_ins->operands[1u - side];
        *out_cond    = cond;
        return true;
    }
    return false;
}

static bool try_match_ubfx_select(const PirFunction *fn, const uint32_t *val_uses,
                                  PirBlockId bid, const PirInst *sel_ins,
                                  PirInstId *out_cmp_id, PirInstId *out_and_id,
                                  PirOperand *out_src, uint8_t *out_bit, uint8_t *out_src_w) {
    if (sel_ins->op != PIR_OP_SELECT || sel_ins->ty.kind != PIR_TYPE_SCALAR ||
        sel_ins->operand_count != 3u || sel_ins->operands[0].kind != PIR_OPER_VAL) return false;
    uint32_t dbits = pir_scalar_bits(sel_ins->ty.u.scalar, 8u);
    if (dbits != 8u && dbits != 16u && dbits != 32u && dbits != 64u) return false;
    uint64_t tv = 0u, fv = 0u;
    if (!eval_const_int_op(fn, &sel_ins->operands[1], &tv) ||
        !eval_const_int_op(fn, &sel_ins->operands[2], &fv)) return false;
    uint64_t dmask = (dbits == 64u) ? UINT64_MAX : ((1ULL << dbits) - 1ULL);
    tv &= dmask; fv &= dmask;
    if (!((tv == 1u && fv == 0u) || (tv == 0u && fv == 1u))) return false;
    PirValueId cv = sel_ins->operands[0].u.val;
    if (cv >= fn->values.len || val_uses[cv] != 1u) return false;
    const PirValueDef *cvd = &fn->values.data[cv];
    if (cvd->def_inst == PIR_INVALID_ID || cvd->def_block != bid) return false;
    const PirInst *ci = &fn->insts.data[cvd->def_inst];
    if ((tv == 1u && ci->op != PIR_OP_CMP_NE) || (tv == 0u && ci->op != PIR_OP_CMP_EQ)) return false;
    if (ci->ty.kind != PIR_TYPE_SCALAR || ci->operand_count != 2u) return false;
    uint32_t cbits = pir_scalar_bits(ci->ty.u.scalar, 8u);
    if (cbits != 32u && cbits != 64u) return false;
    uint64_t zc = 0u;
    PirOperand aop;
    if (eval_const_int_op(fn, &ci->operands[1], &zc) && zc == 0u &&
        ci->operands[0].kind == PIR_OPER_VAL) {
        aop = ci->operands[0];
    } else if (eval_const_int_op(fn, &ci->operands[0], &zc) && zc == 0u &&
               ci->operands[1].kind == PIR_OPER_VAL) {
        aop = ci->operands[1];
    } else {
        return false;
    }
    PirValueId av = aop.u.val;
    if (av >= fn->values.len || val_uses[av] != 1u) return false;
    const PirValueDef *avd = &fn->values.data[av];
    if (avd->def_inst == PIR_INVALID_ID || avd->def_block != bid) return false;
    const PirInst *ai = &fn->insts.data[avd->def_inst];
    if (ai->op != PIR_OP_AND || ai->operand_count != 2u || !pir_type_eq(ai->ty, ci->ty)) return false;
    uint64_t mask = 0u;
    PirOperand src;
    if (eval_const_int_op(fn, &ai->operands[1], &mask) && ai->operands[0].kind == PIR_OPER_VAL) {
        src = ai->operands[0];
    } else if (eval_const_int_op(fn, &ai->operands[0], &mask) && ai->operands[1].kind == PIR_OPER_VAL) {
        src = ai->operands[1];
    } else {
        return false;
    }
    uint64_t cmask = (cbits == 64u) ? UINT64_MAX : ((1ULL << cbits) - 1ULL);
    mask &= cmask;
    if (mask == 0u || (mask & (mask - 1u)) != 0u) return false;
    uint8_t bit = 0u;
    while ((mask >> bit) > 1u) bit++;
    *out_cmp_id = cvd->def_inst;
    *out_and_id = avd->def_inst;
    *out_src    = src;
    *out_bit    = bit;
    *out_src_w  = (cbits == 64u) ? 8u : 4u;
    return true;
}

/* Match `cmp_eq/cmp_ne(and(x, 1ULL << k), 0)` or `cmp_eq/cmp_ne(and(x, 1ULL << k), 1ULL << k)`
 * where `and` is single-use in the same block. Sets *out_is_nz = true for TBNZ (branch if bit == 1),
 * false for TBZ (branch if bit == 0). */
static bool try_match_tbz_and_cmp(const PirFunction *fn, const uint32_t *val_uses,
                                  PirBlockId bid, const PirInst *ci,
                                  PirInstId *out_and_id, PirOperand *out_src,
                                  uint8_t *out_bit, bool *out_is_nz) {
    if ((ci->op != PIR_OP_CMP_EQ && ci->op != PIR_OP_CMP_NE) ||
        ci->ty.kind != PIR_TYPE_SCALAR || ci->operand_count != 2u) {
        return false;
    }
    uint32_t cbits = pir_scalar_bits(ci->ty.u.scalar, 8u);
    if (ci->ty.u.scalar == PIR_SCALAR_PTR ||
        (cbits != 8u && cbits != 16u && cbits != 32u && cbits != 64u)) {
        return false;
    }
    uint64_t cmask = (cbits == 64u) ? UINT64_MAX : ((UINT64_C(1) << cbits) - 1u);
    for (int side = 0; side < 2; ++side) {
        uint64_t cmp_c = 0u;
        if (!eval_const_int_op(fn, &ci->operands[side], &cmp_c)) continue;
        cmp_c &= cmask;
        const PirOperand *aop = &ci->operands[1 - side];
        if (aop->kind != PIR_OPER_VAL || aop->u.val >= fn->values.len) continue;
        PirValueId av = aop->u.val;
        if (val_uses[av] != 1u) continue;
        const PirValueDef *avd = &fn->values.data[av];
        if (avd->def_inst == PIR_INVALID_ID || avd->def_block != bid) continue;
        const PirInst *ai = &fn->insts.data[avd->def_inst];
        if (ai->op != PIR_OP_AND || ai->operand_count != 2u || !pir_type_eq(ai->ty, ci->ty)) {
            continue;
        }
        uint64_t mask = 0u;
        PirOperand src;
        if (eval_const_int_op(fn, &ai->operands[1], &mask) && ai->operands[0].kind == PIR_OPER_VAL) {
            src = ai->operands[0];
        } else if (eval_const_int_op(fn, &ai->operands[0], &mask) && ai->operands[1].kind == PIR_OPER_VAL) {
            src = ai->operands[1];
        } else {
            continue;
        }
        mask &= cmask;
        if (mask == 0u || (mask & (mask - 1u)) != 0u) continue;
        if (cmp_c != 0u && cmp_c != mask) continue;
        uint8_t bit = 0u;
        while ((mask >> bit) > 1u) bit++;
        bool eq_zero = (cmp_c == 0u) ? (ci->op == PIR_OP_CMP_EQ) : (ci->op == PIR_OP_CMP_NE);
        *out_and_id = avd->def_inst;
        *out_src    = src;
        *out_bit    = bit;
        *out_is_nz  = !eq_zero;
        return true;
    }
    return false;
}

/* Match `cmp_eq/cmp_ne(and(x, shl(1, y)), 0)` on i32/i64 -> `lsr t, x, y; tbz/tbnz t, #0`.
 * On AArch64 both `lsl` and `lsr` mask the shift amount mod 32/64 identically, so
 * `(x & (1 << (y & (W-1)))) == 0` is bit-exact with `((x >> (y & (W-1))) & 1) == 0`. */
static bool try_match_dyn_tbz_cmp(const PirFunction *fn, const uint32_t *val_uses,
                                  const bool *inst_fused, const bool *is_fusion_root,
                                  bool check_fused, PirBlockId bid, const PirInst *ci,
                                  PirInstId *out_and_id, PirInstId *out_shl_id,
                                  PirOperand *out_x, PirOperand *out_y,
                                  uint8_t *out_w, bool *out_is_nz) {
    if ((ci->op != PIR_OP_CMP_EQ && ci->op != PIR_OP_CMP_NE) ||
        ci->ty.kind != PIR_TYPE_SCALAR || ci->operand_count != 2u ||
        ci->ty.u.scalar == PIR_SCALAR_PTR) {
        return false;
    }
    uint32_t cbits = pir_scalar_bits(ci->ty.u.scalar, 8u);
    if (cbits != 32u && cbits != 64u) return false;
    uint64_t cmask = (cbits == 64u) ? UINT64_MAX : 0xFFFFFFFFULL;
    for (int side = 0; side < 2; ++side) {
        uint64_t cmp_c = 0u;
        if (!eval_const_int_op(fn, &ci->operands[side], &cmp_c) || (cmp_c & cmask) != 0u) {
            continue;
        }
        const PirOperand *aop = &ci->operands[1 - side];
        if (aop->kind != PIR_OPER_VAL || aop->u.val >= fn->values.len) continue;
        PirValueId av = aop->u.val;
        if (val_uses[av] != 1u) continue;
        const PirValueDef *avd = &fn->values.data[av];
        if (avd->def_inst == PIR_INVALID_ID || avd->def_block != bid) continue;
        PirInstId and_id = avd->def_inst;
        if (check_fused ? !inst_fused[and_id]
                        : (inst_fused[and_id] || (is_fusion_root && is_fusion_root[and_id]))) {
            continue;
        }
        const PirInst *ai = &fn->insts.data[and_id];
        if (ai->op != PIR_OP_AND || ai->operand_count != 2u || !pir_type_eq(ai->ty, ci->ty)) {
            continue;
        }
        for (int as = 0; as < 2; ++as) {
            const PirOperand *sop = &ai->operands[as];
            const PirOperand *xop = &ai->operands[1 - as];
            if (sop->kind != PIR_OPER_VAL || sop->u.val >= fn->values.len) continue;
            PirValueId sv = sop->u.val;
            if (val_uses[sv] != 1u) continue;
            const PirValueDef *svd = &fn->values.data[sv];
            if (svd->def_inst == PIR_INVALID_ID || svd->def_block != bid) continue;
            PirInstId shl_id = svd->def_inst;
            if (shl_id == and_id) continue;
            if (check_fused ? !inst_fused[shl_id]
                            : (inst_fused[shl_id] || (is_fusion_root && is_fusion_root[shl_id]))) {
                continue;
            }
            const PirInst *si = &fn->insts.data[shl_id];
            uint64_t one_c = 0u;
            if (si->op == PIR_OP_SHL && si->operand_count == 2u &&
                pir_type_eq(si->ty, ci->ty) && (si->flags & PIR_FLAG_TRAP) == 0u &&
                eval_const_int_op(fn, &si->operands[0], &one_c) && (one_c & cmask) == 1u &&
                si->operands[1].kind == PIR_OPER_VAL) {
                *out_and_id = and_id;
                *out_shl_id = shl_id;
                *out_x      = *xop;
                *out_y      = si->operands[1];
                *out_w      = (cbits == 64u) ? 8u : 4u;
                *out_is_nz  = (ci->op == PIR_OP_CMP_NE);
                return true;
            }
        }
    }
    return false;
}

/* Match `cmp_eq/cmp_ne(and(x, mask), 0)` or `cmp_eq/cmp_ne(and(x, y), 0)` where `and`
 * is single-use in the same block (and not a single-bit mask better handled by tbz/tbnz). */
static bool try_match_tst_and_cmp(const PirFunction *fn, const uint32_t *val_uses,
                                  PirBlockId bid, const PirInst *ci,
                                  PirInstId *out_and_id, PirOperand *out_lhs,
                                  bool *out_is_imm, uint64_t *out_imm,
                                  PirOperand *out_rhs, uint8_t *out_w, bool *out_is_ne) {
    if ((ci->op != PIR_OP_CMP_EQ && ci->op != PIR_OP_CMP_NE) ||
        ci->ty.kind != PIR_TYPE_SCALAR || ci->operand_count != 2u) {
        return false;
    }
    uint32_t cbits = pir_scalar_bits(ci->ty.u.scalar, 8u);
    if (ci->ty.u.scalar == PIR_SCALAR_PTR ||
        (cbits != 8u && cbits != 16u && cbits != 32u && cbits != 64u)) {
        return false;
    }
    uint64_t cmask = (cbits == 64u) ? UINT64_MAX : ((UINT64_C(1) << cbits) - 1u);
    uint8_t cw = (cbits == 64u) ? 8u : 4u;
    for (int side = 0; side < 2; ++side) {
        uint64_t cmp_c = 0u;
        if (!eval_const_int_op(fn, &ci->operands[side], &cmp_c) || (cmp_c & cmask) != 0u) {
            continue;
        }
        const PirOperand *aop = &ci->operands[1 - side];
        if (aop->kind != PIR_OPER_VAL || aop->u.val >= fn->values.len) continue;
        PirValueId av = aop->u.val;
        if (val_uses[av] != 1u) continue;
        const PirValueDef *avd = &fn->values.data[av];
        if (avd->def_inst == PIR_INVALID_ID || avd->def_block != bid) continue;
        const PirInst *ai = &fn->insts.data[avd->def_inst];
        if (ai->op != PIR_OP_AND || ai->operand_count != 2u || !pir_type_eq(ai->ty, ci->ty)) {
            continue;
        }
        uint64_t mask = 0u;
        PirOperand lhs_op;
        bool has_imm = false;
        if (eval_const_int_op(fn, &ai->operands[1], &mask) && ai->operands[0].kind == PIR_OPER_VAL) {
            lhs_op = ai->operands[0];
            has_imm = true;
        } else if (eval_const_int_op(fn, &ai->operands[0], &mask) && ai->operands[1].kind == PIR_OPER_VAL) {
            lhs_op = ai->operands[1];
            has_imm = true;
        }
        if (has_imm) {
            mask &= cmask;
            if (mask == 0u || (mask & (mask - 1u)) == 0u) continue; /* single-bit -> tbz/tbnz */
            if (!is_arm64_bitmask_imm(mask, cw)) continue;
            *out_and_id = avd->def_inst;
            *out_lhs    = lhs_op;
            *out_is_imm = true;
            *out_imm    = mask;
            *out_w      = cw;
            *out_is_ne  = (ci->op == PIR_OP_CMP_NE);
            return true;
        }
        if ((cbits == 32u || cbits == 64u) &&
            ai->operands[0].kind == PIR_OPER_VAL && ai->operands[1].kind == PIR_OPER_VAL) {
            *out_and_id = avd->def_inst;
            *out_lhs    = ai->operands[0];
            *out_is_imm = false;
            *out_imm    = 0u;
            *out_rhs    = ai->operands[1];
            *out_w      = cw;
            *out_is_ne  = (ci->op == PIR_OP_CMP_NE);
            return true;
        }
    }
    return false;
}

/* Match signed comparison against 0 (or -1) on i32/i64 -> sign-bit test tbz/tbnz #31/#63. */
static bool try_match_tbz_sign_cmp(const PirFunction *fn, const PirInst *ci,
                                   PirOperand *out_src, uint8_t *out_bit, bool *out_is_nz) {
    if (ci->ty.kind != PIR_TYPE_SCALAR || ci->operand_count != 2u) return false;
    PirScalarType sc = ci->ty.u.scalar;
    if (sc != PIR_SCALAR_I32 && sc != PIR_SCALAR_I64) return false;
    uint8_t sign_bit = (sc == PIR_SCALAR_I64) ? 63u : 31u;
    for (int side = 0; side < 2; ++side) {
        uint64_t raw = 0u;
        if (!eval_const_int_op(fn, &ci->operands[side], &raw)) continue;
        int64_t cv = (sc == PIR_SCALAR_I64) ? (int64_t)raw : (int64_t)(int32_t)(uint32_t)raw;
        const PirOperand *xop = &ci->operands[1 - side];
        if (xop->kind != PIR_OPER_VAL) continue;
        bool is_neg = false;
        if (side == 1 && cv == 0) {
            if (ci->op == PIR_OP_CMP_LT_S)      is_neg = true;
            else if (ci->op == PIR_OP_CMP_GE_S) is_neg = false;
            else continue;
        } else if (side == 0 && cv == 0) {
            if (ci->op == PIR_OP_CMP_GT_S)      is_neg = true;
            else if (ci->op == PIR_OP_CMP_LE_S) is_neg = false;
            else continue;
        } else if (side == 1 && cv == -1) {
            if (ci->op == PIR_OP_CMP_LE_S)      is_neg = true;
            else if (ci->op == PIR_OP_CMP_GT_S) is_neg = false;
            else continue;
        } else if (side == 0 && cv == -1) {
            if (ci->op == PIR_OP_CMP_GE_S)      is_neg = true;
            else if (ci->op == PIR_OP_CMP_LT_S) is_neg = false;
            else continue;
        } else {
            continue;
        }
        *out_src   = *xop;
        *out_bit   = sign_bit;
        *out_is_nz = is_neg;
        return true;
    }
    return false;
}

static bool a64_sext_fused_into_load(const PirFunction *fn, const bool *load_sign_ext,
                                     const PirInst *exi) {
    if (!load_sign_ext || exi->op != PIR_OP_SEXT || exi->operand_count != 1u ||
        exi->operands[0].kind != PIR_OPER_VAL || exi->operands[0].u.val >= fn->values.len) {
        return false;
    }
    PirInstId lid = fn->values.data[exi->operands[0].u.val].def_inst;
    return lid != PIR_INVALID_ID && lid < fn->insts.len && load_sign_ext[lid];
}

/* Helper: when a 64-bit add/sub result only has low-32-bit trunc uses, elide
 * a single-use same-block sext/zext.i64(i32) (and optional single-use trunc.i32(i64))
 * on an unshifted operand because bits 32..63 cannot affect bits 0..31 of a +/- b. */
static void try_elide_low32_ext_op(const PirFunction *fn, const uint32_t *val_uses,
                                   const bool *inst_fused, const bool *is_fusion_root,
                                   const bool *load_sign_ext, bool check_fused, PirBlockId bid,
                                   PirOperand *io_op, PirInstId fused_ids[4], uint32_t *io_nf) {
    if (*io_nf >= 4u || io_op->kind != PIR_OPER_VAL || io_op->u.val >= fn->values.len) return;
    if (val_uses[io_op->u.val] != 1u) return;
    const PirValueDef *evd = &fn->values.data[io_op->u.val];
    if (evd->def_inst == PIR_INVALID_ID || evd->def_block != bid) return;
    for (uint32_t k = 0u; k < *io_nf; ++k) {
        if (fused_ids[k] == evd->def_inst) return;
    }
    if (check_fused ? !inst_fused[evd->def_inst]
                    : (inst_fused[evd->def_inst] ||
                       (is_fusion_root && is_fusion_root[evd->def_inst]))) {
        return;
    }
    const PirInst *exi = &fn->insts.data[evd->def_inst];
    if (a64_sext_fused_into_load(fn, load_sign_ext, exi)) return;
    if ((exi->op != PIR_OP_SEXT && exi->op != PIR_OP_ZEXT) ||
        exi->operand_count != 1u || exi->operands[0].kind != PIR_OPER_VAL) {
        return;
    }
    PirValueId sv = exi->operands[0].u.val;
    if (sv >= fn->values.len || fn->values.data[sv].type.kind != PIR_TYPE_SCALAR ||
        fn->values.data[sv].type.u.scalar != PIR_SCALAR_I32) {
        return;
    }
    fused_ids[(*io_nf)++] = evd->def_inst;
    *io_op = exi->operands[0];

    /* Also bypass a single-use same-block trunc.i32(i64) feeding the elided sext/zext. */
    if (*io_nf < 3u && val_uses[sv] == 1u) {
        const PirValueDef *tvd = &fn->values.data[sv];
        if (tvd->def_inst != PIR_INVALID_ID && tvd->def_block == bid) {
            bool dup = false;
            for (uint32_t k = 0u; k < *io_nf; ++k) {
                if (fused_ids[k] == tvd->def_inst) { dup = true; break; }
            }
            if (!dup &&
                (check_fused ? inst_fused[tvd->def_inst]
                             : (!inst_fused[tvd->def_inst] &&
                                (!is_fusion_root || !is_fusion_root[tvd->def_inst])))) {
                const PirInst *ti = &fn->insts.data[tvd->def_inst];
                if (ti->op == PIR_OP_TRUNC && ti->operand_count == 1u &&
                    ti->operands[0].kind == PIR_OPER_VAL &&
                    ti->operands[0].u.val < fn->values.len &&
                    fn->values.data[ti->operands[0].u.val].type.kind == PIR_TYPE_SCALAR &&
                    fn->values.data[ti->operands[0].u.val].type.u.scalar == PIR_SCALAR_I64) {
                    fused_ids[(*io_nf)++] = tvd->def_inst;
                    *io_op = ti->operands[0];
                }
            }
        }
    }
}

static bool a64_i32_scale_no_ovf(const PirFunction *fn, const PirInst *sh_ins,
                                 const PirOperand *idx_op, uint8_t sh_amt, bool is_signed) {
    if (sh_amt == 0u) return true;
    if (sh_amt > 4u) return false;
    if (is_signed) {
        if ((sh_ins->flags & PIR_FLAG_UNSAFE_S) != 0u) return true;
    } else {
        if ((sh_ins->flags & PIR_FLAG_UNSAFE_U) != 0u) return true;
    }
    if (idx_op->kind != PIR_OPER_VAL || idx_op->u.val >= fn->values.len) return false;
    PirInstId did = fn->values.data[idx_op->u.val].def_inst;
    if (did == PIR_INVALID_ID) return false;
    const PirInst *di = &fn->insts.data[did];
    if (di->op == PIR_OP_ZEXT && di->operand_count == 1u &&
        di->operands[0].type.kind == PIR_TYPE_SCALAR &&
        (di->operands[0].type.u.scalar == PIR_SCALAR_I8 ||
         di->operands[0].type.u.scalar == PIR_SCALAR_I16)) {
        return true;
    }
    if (is_signed && di->op == PIR_OP_SEXT && di->operand_count == 1u &&
        di->operands[0].type.kind == PIR_TYPE_SCALAR &&
        (di->operands[0].type.u.scalar == PIR_SCALAR_I8 ||
         di->operands[0].type.u.scalar == PIR_SCALAR_I16)) {
        return true;
    }
    if (di->op == PIR_OP_AND && di->operand_count == 2u) {
        uint64_t lim = is_signed ? (UINT64_C(0x7FFFFFFF) >> sh_amt)
                                 : (UINT64_C(0xFFFFFFFF) >> sh_amt);
        uint64_t m = 0u;
        if ((eval_const_int_op(fn, &di->operands[1], &m) && (m & 0xFFFFFFFFu) <= lim) ||
            (eval_const_int_op(fn, &di->operands[0], &m) && (m & 0xFFFFFFFFu) <= lim)) {
            return true;
        }
    }
    if (di->op == PIR_OP_SHR && di->operand_count == 2u) {
        uint64_t k = 0u;
        if (eval_const_int_op(fn, &di->operands[1], &k) &&
            (k & 31u) >= (uint64_t)sh_amt + (is_signed ? 1u : 0u)) {
            return true;
        }
    }
    if (is_signed && di->op == PIR_OP_SAR && di->operand_count == 2u) {
        uint64_t k = 0u;
        if (eval_const_int_op(fn, &di->operands[1], &k) && (k & 31u) >= (uint64_t)sh_amt) {
            return true;
        }
    }
    return false;
}

static bool try_match_shift_amt_elide(const PirFunction *fn, const uint32_t *val_uses,
                                      const bool *inst_fused, const bool *is_fusion_root,
                                      bool check_fused, PirBlockId bid, const PirInst *ins,
                                      PirOperand *out_src, PirOperand *out_add_rhs,
                                      uint8_t *out_add_w, bool *out_negate,
                                      PirInstId fused_ids[4], uint32_t *out_nfused) {
    *out_nfused = 0u;
    *out_negate = false;
    memset(out_add_rhs, 0, sizeof(*out_add_rhs));
    *out_add_w = 0u;
    if ((ins->op != PIR_OP_SHL && ins->op != PIR_OP_SHR && ins->op != PIR_OP_SAR) ||
        ins->ty.kind != PIR_TYPE_SCALAR || (ins->flags & PIR_FLAG_TRAP) != 0u ||
        ins->operand_count != 2u || ins->operands[1].kind != PIR_OPER_VAL) {
        return false;
    }
    uint32_t bits = pir_scalar_bits(ins->ty.u.scalar, 8u);
    if (bits != 32u && bits != 64u) return false;
    uint64_t sh_mask = (uint64_t)(bits - 1u);

    PirOperand cur = ins->operands[1];
    uint32_t nf = 0u;
    bool neg = false;

    for (uint32_t hop = 0u; hop < 4u && nf < 4u; ++hop) {
        if (cur.kind != PIR_OPER_VAL) break;
        PirValueId v = cur.u.val;
        if (v >= fn->values.len || val_uses[v] != 1u) break;
        const PirValueDef *vd = &fn->values.data[v];
        if (vd->def_inst == PIR_INVALID_ID || vd->def_block != bid) break;
        PirInstId did = vd->def_inst;
        if (check_fused ? !inst_fused[did]
                        : (inst_fused[did] || (is_fusion_root && is_fusion_root[did]))) {
            break;
        }
        const PirInst *di = &fn->insts.data[did];
        if (di->ty.kind != PIR_TYPE_SCALAR || pir_scalar_is_float(di->ty.u.scalar)) break;

        if (di->op == PIR_OP_AND && di->operand_count == 2u) {
            uint64_t kv = 0u;
            PirOperand inner;
            bool matched = false;
            if (di->operands[0].kind == PIR_OPER_VAL &&
                eval_const_int_op(fn, &di->operands[1], &kv) &&
                (kv & sh_mask) == sh_mask) {
                inner = di->operands[0];
                matched = true;
            } else if (di->operands[1].kind == PIR_OPER_VAL &&
                       eval_const_int_op(fn, &di->operands[0], &kv) &&
                       (kv & sh_mask) == sh_mask) {
                inner = di->operands[1];
                matched = true;
            }
            if (matched) {
                fused_ids[nf++] = did;
                cur = inner;
                continue;
            }
        } else if ((di->op == PIR_OP_ZEXT || di->op == PIR_OP_SEXT || di->op == PIR_OP_TRUNC) &&
                   di->operand_count == 1u && di->operands[0].kind == PIR_OPER_VAL &&
                   di->operands[0].type.kind == PIR_TYPE_SCALAR &&
                   !pir_scalar_is_float(di->operands[0].type.u.scalar) &&
                   pir_scalar_bits(di->operands[0].type.u.scalar, 8u) >= 8u) {
            fused_ids[nf++] = did;
            cur = di->operands[0];
            continue;
        } else if (di->op == PIR_OP_ADD && di->operand_count == 2u &&
                   (di->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) == 0u) {
            uint64_t kv = 0u;
            if (di->operands[0].kind == PIR_OPER_VAL &&
                eval_const_int_op(fn, &di->operands[1], &kv) &&
                (kv & sh_mask) == 0u) {
                fused_ids[nf++] = did;
                cur = di->operands[0];
                continue;
            }
            if (di->operands[1].kind == PIR_OPER_VAL &&
                eval_const_int_op(fn, &di->operands[0], &kv) &&
                (kv & sh_mask) == 0u) {
                fused_ids[nf++] = did;
                cur = di->operands[1];
                continue;
            }
        } else if (di->op == PIR_OP_SUB && di->operand_count == 2u &&
                   (di->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) == 0u) {
            uint64_t kv = 0u;
            if (di->operands[1].kind == PIR_OPER_VAL &&
                eval_const_int_op(fn, &di->operands[0], &kv) &&
                (kv & sh_mask) == 0u) {
                fused_ids[nf++] = did;
                neg = !neg;
                cur = di->operands[1];
                continue;
            }
            if (di->operands[0].kind == PIR_OPER_VAL &&
                eval_const_int_op(fn, &di->operands[1], &kv) &&
                (kv & sh_mask) == 0u) {
                fused_ids[nf++] = did;
                cur = di->operands[0];
                continue;
            }
            /* Fold `(W - a) - b` -> `-(a + b)` (mod W, where W & (bits-1) == 0). */
            if (nf + 2u <= 4u && di->operands[0].kind == PIR_OPER_VAL &&
                (di->operands[1].kind == PIR_OPER_VAL || di->operands[1].kind == PIR_OPER_IMM_INT)) {
                PirValueId v0 = di->operands[0].u.val;
                if (v0 < fn->values.len && val_uses[v0] == 1u) {
                    const PirValueDef *vd0 = &fn->values.data[v0];
                    if (vd0->def_inst != PIR_INVALID_ID && vd0->def_block == bid &&
                        vd0->def_inst != did) {
                        PirInstId did2 = vd0->def_inst;
                        if (check_fused ? inst_fused[did2]
                                        : (!inst_fused[did2] &&
                                           (!is_fusion_root || !is_fusion_root[did2]))) {
                            const PirInst *di2 = &fn->insts.data[did2];
                            if (di2->op == PIR_OP_SUB && di2->operand_count == 2u &&
                                pir_type_eq(di2->ty, di->ty) &&
                                (di2->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) == 0u &&
                                eval_const_int_op(fn, &di2->operands[0], &kv) &&
                                (kv & sh_mask) == 0u &&
                                di2->operands[1].kind == PIR_OPER_VAL) {
                                fused_ids[nf++] = did;
                                fused_ids[nf++] = did2;
                                neg = !neg;
                                cur = di2->operands[1];
                                *out_add_rhs = di->operands[1];
                                *out_add_w   = pir_type_vreg_bytes(di->ty);
                                break;
                            }
                        }
                    }
                }
            }
        }
        break;
    }

    if (nf == 0u || cur.kind != PIR_OPER_VAL) return false;
    *out_src    = cur;
    *out_negate = neg;
    *out_nfused = nf;
    return true;
}

static bool a64_match_and_mask_u8_u16(const PirFunction *fn, const uint32_t *val_uses,
                                      const bool *inst_fused, const bool *is_fusion_root,
                                      bool check_fused, PirBlockId bid,
                                      const PirOperand *op, PirInstId avoid_id,
                                      PirOperand *out_src, uint8_t *out_lane2,
                                      PirInstId *out_and_iid) {
    if (op->kind != PIR_OPER_VAL || op->u.val >= fn->values.len ||
        val_uses[op->u.val] != 1u) {
        return false;
    }
    const PirValueDef *vd = &fn->values.data[op->u.val];
    if (vd->def_inst == PIR_INVALID_ID || vd->def_block != bid ||
        vd->def_inst == avoid_id) {
        return false;
    }
    if (check_fused ? !inst_fused[vd->def_inst]
                    : (inst_fused[vd->def_inst] ||
                       (is_fusion_root && is_fusion_root[vd->def_inst]))) {
        return false;
    }
    const PirInst *ai = &fn->insts.data[vd->def_inst];
    if (ai->op != PIR_OP_AND || ai->operand_count != 2u ||
        ai->ty.kind != PIR_TYPE_SCALAR) {
        return false;
    }
    uint32_t abits = pir_scalar_bits(ai->ty.u.scalar, 8u);
    if (abits != 32u && abits != 64u) return false;
    uint64_t afull = (abits == 64u) ? UINT64_MAX : 0xFFFFFFFFULL;
    for (int side = 0; side < 2; ++side) {
        uint64_t cv = 0u;
        if (ai->operands[1 - side].kind == PIR_OPER_VAL &&
            eval_const_int_op(fn, &ai->operands[side], &cv)) {
            uint64_t m = cv & afull;
            if (m == 0xFFu || m == 0xFFFFu) {
                *out_src     = ai->operands[1 - side];
                *out_lane2   = (m == 0xFFu) ? 3u : 7u; /* uxtb / uxth */
                *out_and_iid = vd->def_inst;
                return true;
            }
        }
    }
    return false;
}

static bool try_match_shifted_addsub(const PirFunction *fn, const uint32_t *val_uses,
                                     const bool *inst_fused, const bool *is_fusion_root,
                                     const bool *load_sign_ext, const bool *val_only_low32,
                                     bool check_fused, PirBlockId bid, const PirInst *ins,
                                     bool *out_is_sub, PirOperand *out_a, PirOperand *out_b,
                                     uint8_t *out_lane2, uint8_t *out_sh,
                                     PirInstId fused_ids[4], uint32_t *out_nfused) {
    *out_nfused = 0u;
    *out_lane2  = 0u;
    *out_sh     = 0u;
    if (ins->ty.kind != PIR_TYPE_SCALAR || ins->operand_count != 2u) return false;

    if (ins->op == PIR_OP_PTR_ADD) {
        if (ins->ty.u.scalar != PIR_SCALAR_I64 || ins->operands[1].kind != PIR_OPER_VAL) return false;
        *out_is_sub = false;
        *out_a      = ins->operands[0];
        PirOperand cur = ins->operands[1];
        uint32_t nf = 0u;

        /* Optional outer sub.i64(0, x) -> flip ptr_add to sub! */
        if (cur.kind == PIR_OPER_VAL && cur.u.val < fn->values.len && val_uses[cur.u.val] == 1u) {
            const PirValueDef *vd = &fn->values.data[cur.u.val];
            if (vd->def_inst != PIR_INVALID_ID && vd->def_block == bid &&
                (check_fused ? inst_fused[vd->def_inst]
                             : (!inst_fused[vd->def_inst] && (!is_fusion_root || !is_fusion_root[vd->def_inst])))) {
                const PirInst *subi = &fn->insts.data[vd->def_inst];
                uint64_t zc = 0u;
                if (subi->op == PIR_OP_SUB && subi->operand_count == 2u &&
                    subi->ty.kind == PIR_TYPE_SCALAR && subi->ty.u.scalar == PIR_SCALAR_I64 &&
                    (subi->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) == 0u &&
                    eval_const_int_op(fn, &subi->operands[0], &zc) && zc == 0u &&
                    subi->operands[1].kind == PIR_OPER_VAL) {
                    *out_is_sub = true;
                    fused_ids[nf++] = vd->def_inst;
                    cur = subi->operands[1];
                }
            }
        }
        /* Optional shl.i64(y, 1..4). */
        uint8_t sh = 0u;
        if (cur.kind == PIR_OPER_VAL && cur.u.val < fn->values.len && val_uses[cur.u.val] == 1u) {
            const PirValueDef *vd = &fn->values.data[cur.u.val];
            if (vd->def_inst != PIR_INVALID_ID && vd->def_block == bid &&
                (check_fused ? inst_fused[vd->def_inst]
                             : (!inst_fused[vd->def_inst] && (!is_fusion_root || !is_fusion_root[vd->def_inst])))) {
                const PirInst *shli = &fn->insts.data[vd->def_inst];
                uint64_t amt = 0u;
                if (shli->op == PIR_OP_SHL && shli->operand_count == 2u &&
                    shli->ty.kind == PIR_TYPE_SCALAR && shli->ty.u.scalar == PIR_SCALAR_I64 &&
                    (shli->flags & PIR_FLAG_TRAP) == 0u &&
                    shli->operands[0].kind == PIR_OPER_VAL &&
                    eval_const_int_op(fn, &shli->operands[1], &amt) && amt >= 1u && amt <= 4u) {
                    sh = (uint8_t)amt;
                    fused_ids[nf++] = vd->def_inst;
                    cur = shli->operands[0];
                }
            }
        }
        /* Optional zext.i64(i32/i16/i8), sext.i64(i32), or and.i64(x, 0xff/0xffff). */
        uint8_t ext_lane = 0u;
        bool matched_ext = false;
        if (cur.kind == PIR_OPER_VAL && cur.u.val < fn->values.len && val_uses[cur.u.val] == 1u) {
            const PirValueDef *vd = &fn->values.data[cur.u.val];
            if (vd->def_inst != PIR_INVALID_ID && vd->def_block == bid &&
                (check_fused ? inst_fused[vd->def_inst]
                             : (!inst_fused[vd->def_inst] && (!is_fusion_root || !is_fusion_root[vd->def_inst])))) {
                const PirInst *exi = &fn->insts.data[vd->def_inst];
                if ((exi->op == PIR_OP_ZEXT || exi->op == PIR_OP_SEXT) &&
                    !a64_sext_fused_into_load(fn, load_sign_ext, exi) &&
                    exi->operand_count == 1u && exi->operands[0].kind == PIR_OPER_VAL &&
                    exi->operands[0].type.kind == PIR_TYPE_SCALAR) {
                    PirScalarType st = exi->operands[0].type.u.scalar;
                    if (st == PIR_SCALAR_I32) {
                        ext_lane = (exi->op == PIR_OP_ZEXT) ? 1u : 2u;
                        fused_ids[nf++] = vd->def_inst;
                        cur = exi->operands[0];
                        matched_ext = true;
                        bool fused_inner_sh32 = false;
                        /* Also fuse inner shl.i32/mul.i32 [unsafe_s/u] or shl(and(x,0xff/0xffff),1..4). */
                        if (sh == 0u && nf < 4u && cur.kind == PIR_OPER_VAL &&
                            cur.u.val < fn->values.len && val_uses[cur.u.val] == 1u) {
                            const PirValueDef *svd = &fn->values.data[cur.u.val];
                            if (svd->def_inst != PIR_INVALID_ID && svd->def_block == bid &&
                                (check_fused ? inst_fused[svd->def_inst]
                                             : (!inst_fused[svd->def_inst] &&
                                                (!is_fusion_root || !is_fusion_root[svd->def_inst])))) {
                                const PirInst *sh32 = &fn->insts.data[svd->def_inst];
                                uint64_t amt = 0u;
                                PirOperand inner_op;
                                bool has_sh32 = false;
                                if (sh32->op == PIR_OP_SHL && sh32->operand_count == 2u &&
                                    (sh32->flags & PIR_FLAG_TRAP) == 0u &&
                                    sh32->operands[0].kind == PIR_OPER_VAL &&
                                    eval_const_int_op(fn, &sh32->operands[1], &amt) &&
                                    amt >= 1u && amt <= 4u) {
                                    inner_op = sh32->operands[0];
                                    has_sh32 = true;
                                } else if (sh32->op == PIR_OP_MUL && sh32->operand_count == 2u &&
                                           (sh32->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) == 0u) {
                                    for (int ms = 0; ms < 2 && !has_sh32; ++ms) {
                                        uint64_t kv = 0u;
                                        if (sh32->operands[ms].kind == PIR_OPER_VAL &&
                                            eval_const_int_op(fn, &sh32->operands[1 - ms], &kv) &&
                                            (kv == 2u || kv == 4u || kv == 8u || kv == 16u)) {
                                            amt = (kv == 2u) ? 1u : (kv == 4u) ? 2u : (kv == 8u) ? 3u : 4u;
                                            inner_op = sh32->operands[ms];
                                            has_sh32 = true;
                                        }
                                    }
                                }
                                PirOperand and_src;
                                uint8_t and_lane = 0u;
                                PirInstId and_iid = PIR_INVALID_ID;
                                if (has_sh32 && exi->op == PIR_OP_ZEXT && nf + 2u <= 4u &&
                                    a64_match_and_mask_u8_u16(fn, val_uses, inst_fused, is_fusion_root,
                                                              check_fused, bid, &inner_op,
                                                              svd->def_inst, &and_src, &and_lane, &and_iid)) {
                                    sh = (uint8_t)amt;
                                    ext_lane = and_lane;
                                    fused_ids[nf++] = svd->def_inst;
                                    fused_ids[nf++] = and_iid;
                                    cur = and_src;
                                    fused_inner_sh32 = true;
                                } else if (has_sh32 &&
                                           a64_i32_scale_no_ovf(fn, sh32, &inner_op, (uint8_t)amt,
                                                                exi->op == PIR_OP_SEXT)) {
                                    sh = (uint8_t)amt;
                                    fused_ids[nf++] = svd->def_inst;
                                    cur = inner_op;
                                    fused_inner_sh32 = true;
                                }
                            }
                        }
                        if (exi->op == PIR_OP_ZEXT && !fused_inner_sh32) {
                            PirOperand and_src;
                            uint8_t and_lane = 0u;
                            PirInstId and_iid = PIR_INVALID_ID;
                            if (nf < 4u &&
                                a64_match_and_mask_u8_u16(fn, val_uses, inst_fused, is_fusion_root,
                                                          check_fused, bid, &cur, vd->def_inst,
                                                          &and_src, &and_lane, &and_iid)) {
                                ext_lane = and_lane;
                                fused_ids[nf++] = and_iid;
                                cur = and_src;
                            } else if (is_already_zext_i32(fn, &cur)) {
                                ext_lane = 0u;
                            }
                        }
                    } else if (st == PIR_SCALAR_I8 && exi->op == PIR_OP_ZEXT) {
                        ext_lane = (is_already_zext_subword(fn, &exi->operands[0],
                                                            pir_type_scalar(PIR_SCALAR_I8)) &&
                                    is_already_zext_i32(fn, &exi->operands[0])) ? 0u : 3u;
                        fused_ids[nf++] = vd->def_inst;
                        cur = exi->operands[0];
                        matched_ext = true;
                    } else if (st == PIR_SCALAR_I16 && exi->op == PIR_OP_ZEXT) {
                        ext_lane = (is_already_zext_subword(fn, &exi->operands[0],
                                                            pir_type_scalar(PIR_SCALAR_I16)) &&
                                    is_already_zext_i32(fn, &exi->operands[0])) ? 0u : 7u;
                        fused_ids[nf++] = vd->def_inst;
                        cur = exi->operands[0];
                        matched_ext = true;
                    }
                }
            }
        }
        if (!matched_ext && nf < 4u) {
            PirOperand and_src;
            uint8_t and_lane = 0u;
            PirInstId and_iid = PIR_INVALID_ID;
            if (a64_match_and_mask_u8_u16(fn, val_uses, inst_fused, is_fusion_root,
                                          check_fused, bid, &cur, PIR_INVALID_ID,
                                          &and_src, &and_lane, &and_iid)) {
                ext_lane = and_lane;
                fused_ids[nf++] = and_iid;
                cur = and_src;
            }
        }
        if (nf == 0u) return false;
        *out_b      = cur;
        *out_lane2  = ext_lane;
        *out_sh     = sh;
        *out_nfused = nf;
        return true;
    }

    if (ins->op == PIR_OP_ADD || ins->op == PIR_OP_SUB) {
        uint32_t bits = pir_scalar_bits(ins->ty.u.scalar, 8u);
        if ((bits != 32u && bits != 64u) ||
            (ins->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) return false;
        bool low32 = (bits == 64u && val_only_low32 != NULL &&
                      ins->results[0] != PIR_INVALID_ID && val_only_low32[ins->results[0]]);
        int max_side = (ins->op == PIR_OP_ADD) ? 2 : 1;
        for (int s = 0; s < max_side; ++s) {
            int rhs = (s == 0) ? 1 : 0;
            int lhs = 1 - rhs;
            PirIselShiftMatch sm;
            if (!pir_isel_match_const_shift_operand(fn, val_uses, NULL, NULL, false,
                                                    bid, &ins->operands[rhs], ins->ty, 1u,
                                                    PIR_ISEL_SH_LSL | PIR_ISEL_SH_LSR | PIR_ISEL_SH_ASR,
                                                    &sm)) {
                continue;
            }
            if (check_fused ? !inst_fused[sm.shift_iid]
                            : (inst_fused[sm.shift_iid] || (is_fusion_root && is_fusion_root[sm.shift_iid]))) {
                continue;
            }
            uint32_t nf = 0u;
            fused_ids[nf++] = sm.shift_iid;
            PirOperand op_a = ins->operands[lhs];
            PirOperand op_b = sm.src_op;
            uint8_t lane2 = (sm.kind == PIR_ISEL_SHIFT_LSR) ? 4u
                          : (sm.kind == PIR_ISEL_SHIFT_ASR) ? 5u : 0u;
            /* On add/sub with LSL #1..4, also fold single-use uxtw/sxtw/uxtb/uxth or and(0xff/0xffff). */
            if (sm.kind == PIR_ISEL_SHIFT_LSL && sm.amount >= 1u && sm.amount <= 4u) {
                bool folded_zext = false;
                if (bits == 64u && op_b.kind == PIR_OPER_VAL && op_b.u.val < fn->values.len &&
                    val_uses[op_b.u.val] == 1u) {
                    const PirValueDef *evd = &fn->values.data[op_b.u.val];
                    if (evd->def_inst != PIR_INVALID_ID && evd->def_block == bid &&
                        evd->def_inst != sm.shift_iid &&
                        (check_fused ? inst_fused[evd->def_inst]
                                     : (!inst_fused[evd->def_inst] &&
                                        (!is_fusion_root || !is_fusion_root[evd->def_inst])))) {
                        const PirInst *exi = &fn->insts.data[evd->def_inst];
                        if ((exi->op == PIR_OP_ZEXT || exi->op == PIR_OP_SEXT) &&
                            !a64_sext_fused_into_load(fn, load_sign_ext, exi) &&
                            exi->operand_count == 1u && exi->operands[0].kind == PIR_OPER_VAL &&
                            exi->operands[0].type.kind == PIR_TYPE_SCALAR) {
                            PirScalarType st = exi->operands[0].type.u.scalar;
                            if (st == PIR_SCALAR_I32) {
                                lane2 = (uint8_t)((exi->op == PIR_OP_ZEXT)
                                        ? (is_already_zext_i32(fn, &exi->operands[0]) ? 0u : 1u)
                                        : 2u);
                                fused_ids[nf++] = evd->def_inst;
                                op_b = exi->operands[0];
                                folded_zext = true;
                                if (exi->op == PIR_OP_ZEXT && nf < 4u) {
                                    PirOperand and_src;
                                    uint8_t and_lane = 0u;
                                    PirInstId and_iid = PIR_INVALID_ID;
                                    if (a64_match_and_mask_u8_u16(fn, val_uses, inst_fused, is_fusion_root,
                                                                  check_fused, bid, &op_b, evd->def_inst,
                                                                  &and_src, &and_lane, &and_iid)) {
                                        lane2 = and_lane;
                                        fused_ids[nf++] = and_iid;
                                        op_b = and_src;
                                    }
                                }
                            } else if (st == PIR_SCALAR_I8 && exi->op == PIR_OP_ZEXT) {
                                lane2 = (uint8_t)((is_already_zext_subword(fn, &exi->operands[0],
                                                                 pir_type_scalar(PIR_SCALAR_I8)) &&
                                         is_already_zext_i32(fn, &exi->operands[0])) ? 0u : 3u);
                                fused_ids[nf++] = evd->def_inst;
                                op_b = exi->operands[0];
                                folded_zext = true;
                            } else if (st == PIR_SCALAR_I16 && exi->op == PIR_OP_ZEXT) {
                                lane2 = (uint8_t)((is_already_zext_subword(fn, &exi->operands[0],
                                                                 pir_type_scalar(PIR_SCALAR_I16)) &&
                                         is_already_zext_i32(fn, &exi->operands[0])) ? 0u : 7u);
                                fused_ids[nf++] = evd->def_inst;
                                op_b = exi->operands[0];
                                folded_zext = true;
                            }
                        }
                    }
                }
                if (!folded_zext && nf < 4u) {
                    PirOperand and_src;
                    uint8_t and_lane = 0u;
                    PirInstId and_iid = PIR_INVALID_ID;
                    if (a64_match_and_mask_u8_u16(fn, val_uses, inst_fused, is_fusion_root,
                                                  check_fused, bid, &op_b, sm.shift_iid,
                                                  &and_src, &and_lane, &and_iid)) {
                        lane2 = and_lane;
                        fused_ids[nf++] = and_iid;
                        op_b = and_src;
                    }
                }
            }
            if (low32 && nf < 4u) {
                try_elide_low32_ext_op(fn, val_uses, inst_fused, is_fusion_root,
                                       load_sign_ext, check_fused, bid, &op_a, fused_ids, &nf);
            }
            *out_is_sub  = (ins->op == PIR_OP_SUB);
            *out_a       = op_a;
            *out_b       = op_b;
            *out_lane2   = lane2;
            *out_sh      = sm.amount;
            *out_nfused  = nf;
            return true;
        }

        /* Non-shifted add/sub with extended rhs: uxtw/sxtw/uxtb/uxth or and(x, 0xff/0xffff). */
        for (int s = 0; s < max_side; ++s) {
            int rhs = (s == 0) ? 1 : 0;
            int lhs = 1 - rhs;
            bool lhs_is_uimm = (ins->operands[lhs].kind == PIR_OPER_IMM_INT &&
                                !ins->operands[lhs].u.imm_int.is_negative &&
                                ins->operands[lhs].u.imm_int.hi == 0u &&
                                a64_is_addsub_uimm(ins->operands[lhs].u.imm_int.lo));
            if (bits == 64u) {
                /* If low32 is true and the other operand is uimm12 (or lsl #12), prefer 1-insn add/sub #imm. */
                if (!(low32 && s == 1 && lhs_is_uimm)) {
                    const PirOperand *rop = &ins->operands[rhs];
                    if (rop->kind == PIR_OPER_VAL && rop->u.val < fn->values.len &&
                        val_uses[rop->u.val] == 1u) {
                        const PirValueDef *evd = &fn->values.data[rop->u.val];
                        if (evd->def_inst != PIR_INVALID_ID && evd->def_block == bid &&
                            (check_fused ? inst_fused[evd->def_inst]
                                         : (!inst_fused[evd->def_inst] &&
                                            (!is_fusion_root || !is_fusion_root[evd->def_inst])))) {
                            const PirInst *exi = &fn->insts.data[evd->def_inst];
                            if ((exi->op == PIR_OP_ZEXT || exi->op == PIR_OP_SEXT) &&
                                !a64_sext_fused_into_load(fn, load_sign_ext, exi) &&
                                exi->operand_count == 1u && exi->operands[0].kind == PIR_OPER_VAL &&
                                exi->operands[0].type.kind == PIR_TYPE_SCALAR) {
                                PirScalarType st = exi->operands[0].type.u.scalar;
                                uint8_t lane2 = 0u;
                                uint8_t sh0 = 0u;
                                PirOperand op_b = exi->operands[0];
                                uint32_t nf = 0u;
                                bool matched_ex = false;
                                if (st == PIR_SCALAR_I32) {
                                    lane2 = (uint8_t)((exi->op == PIR_OP_ZEXT)
                                            ? (is_already_zext_i32(fn, &op_b) ? 0u : 1u)
                                            : 2u);
                                    fused_ids[nf++] = evd->def_inst;
                                    matched_ex = true;
                                    if (exi->op == PIR_OP_ZEXT) {
                                        PirOperand and_src;
                                        uint8_t and_lane = 0u;
                                        PirInstId and_iid = PIR_INVALID_ID;
                                        if (a64_match_and_mask_u8_u16(fn, val_uses, inst_fused, is_fusion_root,
                                                                      check_fused, bid, &op_b, evd->def_inst,
                                                                      &and_src, &and_lane, &and_iid)) {
                                            lane2 = and_lane;
                                            fused_ids[nf++] = and_iid;
                                            op_b = and_src;
                                        }
                                    }
                                } else if (st == PIR_SCALAR_I8 && exi->op == PIR_OP_ZEXT) {
                                    lane2 = (uint8_t)((is_already_zext_subword(fn, &op_b,
                                                                     pir_type_scalar(PIR_SCALAR_I8)) &&
                                             is_already_zext_i32(fn, &op_b)) ? 0u : 3u);
                                    fused_ids[nf++] = evd->def_inst;
                                    matched_ex = true;
                                } else if (st == PIR_SCALAR_I16 && exi->op == PIR_OP_ZEXT) {
                                    lane2 = (uint8_t)((is_already_zext_subword(fn, &op_b,
                                                                     pir_type_scalar(PIR_SCALAR_I16)) &&
                                             is_already_zext_i32(fn, &op_b)) ? 0u : 7u);
                                    fused_ids[nf++] = evd->def_inst;
                                    matched_ex = true;
                                }
                                if (matched_ex) {
                                    PirOperand op_a = ins->operands[lhs];
                                    if (low32 && nf < 4u) {
                                        try_elide_low32_ext_op(fn, val_uses, inst_fused, is_fusion_root,
                                                               load_sign_ext, check_fused, bid, &op_a, fused_ids, &nf);
                                    }
                                    *out_is_sub = (ins->op == PIR_OP_SUB);
                                    *out_a      = op_a;
                                    *out_b      = op_b;
                                    *out_lane2  = lane2;
                                    *out_sh     = sh0;
                                    *out_nfused = nf;
                                    return true;
                                }
                            }
                        }
                    }
                }
            }
            /* Match bare `and(x, 0xff/0xffff)` -> `add/sub rd, rn, wx, uxtb/uxth` (32/64-bit)
             * when the other operand is not an inline add/sub immediate. */
            if (!lhs_is_uimm) {
                PirOperand and_src;
                uint8_t and_lane = 0u;
                PirInstId and_iid = PIR_INVALID_ID;
                if (a64_match_and_mask_u8_u16(fn, val_uses, inst_fused, is_fusion_root,
                                              check_fused, bid, &ins->operands[rhs], PIR_INVALID_ID,
                                              &and_src, &and_lane, &and_iid)) {
                    uint32_t nf = 0u;
                    fused_ids[nf++] = and_iid;
                    PirOperand op_a = ins->operands[lhs];
                    if (low32 && nf < 4u) {
                        try_elide_low32_ext_op(fn, val_uses, inst_fused, is_fusion_root,
                                               load_sign_ext, check_fused, bid, &op_a, fused_ids, &nf);
                    }
                    *out_is_sub = (ins->op == PIR_OP_SUB);
                    *out_a      = op_a;
                    *out_b      = and_src;
                    *out_lane2  = and_lane;
                    *out_sh     = 0u;
                    *out_nfused = nf;
                    return true;
                }
            }
        }
        /* Low-32-bit-only sub.i64(sext/zext(i32), b): elide the lhs extension. */
        if (bits == 64u && low32) {
            uint32_t nf = 0u;
            PirOperand op_a = ins->operands[0];
            try_elide_low32_ext_op(fn, val_uses, inst_fused, is_fusion_root,
                                   load_sign_ext, check_fused, bid, &op_a, fused_ids, &nf);
            if (nf > 0u) {
                *out_is_sub = (ins->op == PIR_OP_SUB);
                *out_a      = op_a;
                *out_b      = ins->operands[1];
                *out_lane2  = 0u;
                *out_sh     = 0u;
                *out_nfused = nf;
                return true;
            }
        }
    }
    return false;
}

static bool try_match_shifted_logic(const PirFunction *fn, const uint32_t *val_uses,
                                    const bool *inst_fused, const bool *is_fusion_root,
                                    bool check_fused, PirBlockId bid, const PirInst *ins,
                                    PirOperand *out_a, PirOperand *out_b,
                                    uint8_t *out_aux_id, uint8_t *out_lane2, uint8_t *out_sh,
                                    PirInstId *fused_ids, uint32_t *out_nfused) {
    if (ins->op != PIR_OP_AND && ins->op != PIR_OP_OR && ins->op != PIR_OP_XOR) return false;
    if (ins->ty.kind != PIR_TYPE_SCALAR) return false;
    uint32_t bits = pir_scalar_bits(ins->ty.u.scalar, 8u);
    if (bits != 32u && bits != 64u) return false;

    const uint32_t all_sh = PIR_ISEL_SH_LSL | PIR_ISEL_SH_LSR | PIR_ISEL_SH_ASR | PIR_ISEL_SH_ROR;
    for (int s = 0; s < 2; ++s) {
        int rhs = 1 - s;
        int lhs = 1 - rhs;
        PirInstId nid = PIR_INVALID_ID;
        PirOperand nsrc;
        if (pir_isel_match_bitnot_operand(fn, val_uses, NULL, NULL, false,
                                          bid, &ins->operands[rhs], ins->ty, &nid, &nsrc) &&
            (check_fused ? inst_fused[nid]
                         : (!inst_fused[nid] && (!is_fusion_root || !is_fusion_root[nid])))) {
            uint32_t nf = 0u;
            fused_ids[nf++] = nid;
            PirOperand b_op = nsrc;
            uint8_t lane2 = 0u, sh_a = 0u;
            PirIselShiftMatch sm;
            if (pir_isel_match_const_shift_operand(fn, val_uses, NULL, NULL, false,
                                                   bid, &nsrc, ins->ty, 1u, all_sh, &sm) &&
                (check_fused ? inst_fused[sm.shift_iid]
                             : (!inst_fused[sm.shift_iid] &&
                                (!is_fusion_root || !is_fusion_root[sm.shift_iid])))) {
                fused_ids[nf++] = sm.shift_iid;
                b_op  = sm.src_op;
                sh_a  = sm.amount;
                lane2 = (sm.kind == PIR_ISEL_SHIFT_LSR) ? 4u
                      : (sm.kind == PIR_ISEL_SHIFT_ASR) ? 5u
                      : (sm.kind == PIR_ISEL_SHIFT_ROR) ? 6u : 0u;
            }
            *out_a      = ins->operands[lhs];
            *out_b      = b_op;
            *out_aux_id = 2u; /* bic / orn / eon */
            *out_lane2  = lane2;
            *out_sh     = sh_a;
            *out_nfused = nf;
            return true;
        }
    }
    for (int s = 0; s < 2; ++s) {
        int rhs = 1 - s;
        int lhs = 1 - rhs;
        PirIselShiftMatch sm;
        if (pir_isel_match_const_shift_operand(fn, val_uses, NULL, NULL, false,
                                               bid, &ins->operands[rhs], ins->ty, 1u, all_sh, &sm) &&
            (check_fused ? inst_fused[sm.shift_iid]
                         : (!inst_fused[sm.shift_iid] &&
                            (!is_fusion_root || !is_fusion_root[sm.shift_iid])))) {
            *out_a      = ins->operands[lhs];
            *out_b      = sm.src_op;
            *out_aux_id = 0u;
            *out_lane2  = (sm.kind == PIR_ISEL_SHIFT_LSR) ? 4u
                        : (sm.kind == PIR_ISEL_SHIFT_ASR) ? 5u
                        : (sm.kind == PIR_ISEL_SHIFT_ROR) ? 6u : 0u;
            *out_sh     = sm.amount;
            fused_ids[0] = sm.shift_iid;
            *out_nfused  = 1u;
            return true;
        }
    }
    return false;
}

static bool try_match_widening_mul_op(const PirFunction *fn, const uint32_t *val_uses,
                                      const bool *inst_fused, const bool *is_fusion_root,
                                      const bool *load_sign_ext, bool check_fused, PirBlockId bid,
                                      const PirOperand *op, bool want_signed,
                                      PirOperand *out_src, PirInstId *fids, uint32_t *nf,
                                      PirInstId *sload_ids, uint32_t *nsloads) {
    if (op->kind != PIR_OPER_VAL) return false;
    PirValueId v = op->u.val;
    if (v >= fn->values.len) return false;
    const PirValueDef *vd = &fn->values.data[v];
    if (vd->def_inst == PIR_INVALID_ID) return false;
    const PirInst *def = &fn->insts.data[vd->def_inst];
    bool can_fuse = (vd->def_block == bid && val_uses[v] == 1u &&
                     (check_fused
                          ? inst_fused[vd->def_inst]
                          : (!inst_fused[vd->def_inst] &&
                             (!is_fusion_root || !is_fusion_root[vd->def_inst]))));

    if (!want_signed) {
        if (def->op == PIR_OP_ZEXT && def->operand_count == 1u &&
            def->operands[0].kind == PIR_OPER_VAL) {
            PirValueId sv = def->operands[0].u.val;
            PirType st = fn->values.data[sv].type;
            if (st.kind == PIR_TYPE_SCALAR && st.u.scalar == PIR_SCALAR_I32) {
                if (can_fuse) {
                    fids[(*nf)++] = vd->def_inst;
                    const PirValueDef *svd = &fn->values.data[sv];
                    if (svd->def_inst != PIR_INVALID_ID && svd->def_block == bid &&
                        val_uses[sv] == 1u &&
                        fn->insts.data[svd->def_inst].op == PIR_OP_TRUNC &&
                        fn->insts.data[svd->def_inst].operand_count == 1u &&
                        fn->insts.data[svd->def_inst].operands[0].kind == PIR_OPER_VAL &&
                        fn->values.data[fn->insts.data[svd->def_inst].operands[0].u.val].type.kind == PIR_TYPE_SCALAR &&
                        fn->values.data[fn->insts.data[svd->def_inst].operands[0].u.val].type.u.scalar == PIR_SCALAR_I64 &&
                        (check_fused
                             ? inst_fused[svd->def_inst]
                             : (!inst_fused[svd->def_inst] &&
                                (!is_fusion_root || !is_fusion_root[svd->def_inst])))) {
                        fids[(*nf)++] = svd->def_inst;
                        *out_src = fn->insts.data[svd->def_inst].operands[0];
                    } else {
                        *out_src = def->operands[0];
                    }
                    return true;
                }
                *out_src = *op;
                return true;
            }
            if (st.kind == PIR_TYPE_SCALAR &&
                (st.u.scalar == PIR_SCALAR_I8 || st.u.scalar == PIR_SCALAR_I16)) {
                *out_src = *op;
                return true;
            }
        }
        if (def->op == PIR_OP_AND && def->operand_count == 2u) {
            int imm_side = -1;
            uint64_t mask = 0u;
            if (def->operands[1].kind == PIR_OPER_IMM_INT) {
                imm_side = 1;
                mask = pir_isel_eval_imm_u64(&def->operands[1]);
            } else if (def->operands[0].kind == PIR_OPER_IMM_INT) {
                imm_side = 0;
                mask = pir_isel_eval_imm_u64(&def->operands[0]);
            }
            if (imm_side >= 0 && (mask & ~0xFFFFFFFFULL) == 0u) {
                if (mask == 0xFFFFFFFFULL && can_fuse) {
                    fids[(*nf)++] = vd->def_inst;
                    *out_src = def->operands[1 - imm_side];
                    return true;
                }
                *out_src = *op;
                return true;
            }
        }
        if (def->op == PIR_OP_SHR && def->operand_count == 2u &&
            def->operands[1].kind == PIR_OPER_IMM_INT) {
            uint64_t sh = pir_isel_eval_imm_u64(&def->operands[1]);
            if (sh >= 32u && sh < 64u) {
                *out_src = *op;
                return true;
            }
        }
        return false;
    }

    if (def->op == PIR_OP_SEXT && def->operand_count == 1u &&
        def->operands[0].kind == PIR_OPER_VAL) {
        PirValueId sv = def->operands[0].u.val;
        PirType st = fn->values.data[sv].type;
        if (st.kind == PIR_TYPE_SCALAR && st.u.scalar == PIR_SCALAR_I32) {
            if (can_fuse) {
                fids[(*nf)++] = vd->def_inst;
                const PirValueDef *svd = &fn->values.data[sv];
                if (svd->def_inst != PIR_INVALID_ID && svd->def_block == bid &&
                    val_uses[sv] == 1u &&
                    fn->insts.data[svd->def_inst].op == PIR_OP_TRUNC &&
                    fn->insts.data[svd->def_inst].operand_count == 1u &&
                    fn->insts.data[svd->def_inst].operands[0].kind == PIR_OPER_VAL &&
                    fn->values.data[fn->insts.data[svd->def_inst].operands[0].u.val].type.kind == PIR_TYPE_SCALAR &&
                    fn->values.data[fn->insts.data[svd->def_inst].operands[0].u.val].type.u.scalar == PIR_SCALAR_I64 &&
                    (check_fused
                         ? inst_fused[svd->def_inst]
                         : (!inst_fused[svd->def_inst] &&
                            (!is_fusion_root || !is_fusion_root[svd->def_inst])))) {
                    fids[(*nf)++] = svd->def_inst;
                    *out_src = fn->insts.data[svd->def_inst].operands[0];
                } else {
                    *out_src = def->operands[0];
                }
                return true;
            }
            *out_src = *op;
            return true;
        }
        if (st.kind == PIR_TYPE_SCALAR &&
            (st.u.scalar == PIR_SCALAR_I8 || st.u.scalar == PIR_SCALAR_I16)) {
            /* Fuse sext.i64(load.i8/i16) into ldrsb/ldrsh Wt + smull (which reads 32-bit Wt). */
            if (can_fuse && val_uses[sv] == 1u) {
                const PirValueDef *svd = &fn->values.data[sv];
                if (svd->def_inst != PIR_INVALID_ID &&
                    !inst_fused[svd->def_inst] &&
                    (!is_fusion_root || !is_fusion_root[svd->def_inst])) {
                    const PirInst *li = &fn->insts.data[svd->def_inst];
                    if (li->op == PIR_OP_LOAD && li->ty.kind == PIR_TYPE_SCALAR &&
                        li->ty.u.scalar == st.u.scalar &&
                        (!check_fused || (load_sign_ext && load_sign_ext[svd->def_inst]))) {
                        fids[(*nf)++] = vd->def_inst;
                        if (sload_ids && nsloads) sload_ids[(*nsloads)++] = svd->def_inst;
                        *out_src = def->operands[0];
                        return true;
                    }
                }
            }
            *out_src = *op;
            return true;
        }
    }
    if (def->op == PIR_OP_SAR && def->operand_count == 2u &&
        def->operands[1].kind == PIR_OPER_IMM_INT) {
        uint64_t sh = pir_isel_eval_imm_u64(&def->operands[1]);
        if (sh >= 32u && sh < 64u) {
            *out_src = *op;
            return true;
        }
    }
    return false;
}

static bool try_match_widening_mul(const PirFunction *fn, const uint32_t *val_uses,
                                   const bool *inst_fused, const bool *is_fusion_root,
                                   const bool *load_sign_ext, bool check_fused,
                                   PirBlockId bid, const PirInst *mul_ins,
                                   bool *out_signed, PirOperand *out_m0, PirOperand *out_m1,
                                   PirInstId *fids, uint32_t *out_nf,
                                   PirInstId *sload_ids, uint32_t *out_nsloads) {
    if (out_nsloads) *out_nsloads = 0u;
    if (mul_ins->op != PIR_OP_MUL || mul_ins->ty.kind != PIR_TYPE_SCALAR ||
        mul_ins->ty.u.scalar != PIR_SCALAR_I64) return false;
    if ((mul_ins->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) return false;
    for (int s = 0; s < 2; ++s) {
        bool want_s = (s == 1);
        uint32_t nf = 0u, nsl = 0u;
        PirOperand s0, s1;
        if (try_match_widening_mul_op(fn, val_uses, inst_fused, is_fusion_root,
                                      load_sign_ext, check_fused, bid, &mul_ins->operands[0],
                                      want_s, &s0, fids, &nf, sload_ids, &nsl) &&
            try_match_widening_mul_op(fn, val_uses, inst_fused, is_fusion_root,
                                      load_sign_ext, check_fused, bid, &mul_ins->operands[1],
                                      want_s, &s1, fids, &nf, sload_ids, &nsl)) {
            *out_signed = want_s;
            *out_m0     = s0;
            *out_m1     = s1;
            *out_nf     = nf;
            if (out_nsloads) *out_nsloads = nsl;
            return true;
        }
    }
    return false;
}

static bool try_match_widening_madd(const PirFunction *fn, const uint32_t *val_uses,
                                    const bool *inst_fused, const bool *is_fusion_root,
                                    const bool *load_sign_ext, bool check_fused,
                                    PirBlockId bid, const PirInst *add_ins,
                                    bool *out_signed, PirOperand *out_m0, PirOperand *out_m1,
                                    PirOperand *out_ra, PirInstId *fids, uint32_t *out_nf,
                                    PirInstId *sload_ids, uint32_t *out_nsloads) {
    if (out_nsloads) *out_nsloads = 0u;
    if (add_ins->op != PIR_OP_ADD || add_ins->ty.kind != PIR_TYPE_SCALAR ||
        add_ins->ty.u.scalar != PIR_SCALAR_I64) return false;
    if ((add_ins->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) return false;
    for (int side = 0; side < 2; ++side) {
        PirOperand mo = add_ins->operands[side];
        if (mo.kind != PIR_OPER_VAL) continue;
        PirValueId mv = mo.u.val;
        if (mv >= fn->values.len || val_uses[mv] != 1u) continue;
        const PirValueDef *vd = &fn->values.data[mv];
        if (vd->def_inst == PIR_INVALID_ID || vd->def_block != bid) continue;
        if (check_fused ? !inst_fused[vd->def_inst]
                        : (inst_fused[vd->def_inst] ||
                           (is_fusion_root && is_fusion_root[vd->def_inst]))) {
            continue;
        }
        const PirInst *mi = &fn->insts.data[vd->def_inst];
        uint32_t nf = 0u, nsl = 0u;
        if (try_match_widening_mul(fn, val_uses, inst_fused, is_fusion_root,
                                   load_sign_ext, check_fused, bid, mi, out_signed,
                                   out_m0, out_m1, fids + 1, &nf, sload_ids, &nsl)) {
            fids[0] = vd->def_inst;
            *out_ra = add_ins->operands[1 - side];
            *out_nf = nf + 1u;
            if (out_nsloads) *out_nsloads = nsl;
            return true;
        }
    }
    return false;
}

static bool a64_match_mul_pow2_pm1(uint64_t raw_kc, uint8_t w,
                                   uint8_t *out_k, uint8_t *out_tz, bool *out_is_sub) {
    if (w != 4u && w != 8u) return false;
    uint32_t bits = (w == 4u) ? 32u : 64u;
    uint64_t mask = (bits == 64u) ? UINT64_MAX : 0xFFFFFFFFULL;
    uint64_t kc = raw_kc & mask;
    if (kc < 3u) return false;

    uint8_t tz = 0u;
    uint64_t odd = kc;
    while ((odd & 1u) == 0u) {
        odd >>= 1u;
        tz++;
    }
    if (tz >= bits) return false;

    /* Match odd == (2^k + 1) with 1 <= k < bits (3, 5, 9, 17, 33, 65, ...). */
    uint64_t m1 = odd - 1u;
    if (m1 >= 2u && (m1 & (m1 - 1u)) == 0u) {
        uint8_t k = 0u;
        while ((m1 >> k) > 1u) k++;
        if (k >= 1u && k < bits) {
            *out_k      = k;
            *out_tz     = tz;
            *out_is_sub = false;
            return true;
        }
    }

    /* Match odd == (2^k - 1) with 3 <= k < bits and tz == 0 (7, 15, 31, 63, ...). */
    if (tz == 0u && odd >= 7u && odd < mask) {
        uint64_t p1 = odd + 1u;
        if ((p1 & (p1 - 1u)) == 0u) {
            uint8_t k = 0u;
            while ((p1 >> k) > 1u) k++;
            if (k >= 3u && k < bits) {
                *out_k      = k;
                *out_tz     = 0u;
                *out_is_sub = true;
                return true;
            }
        }
    }
    return false;
}

static bool a64_const_op_is_shared_for_madd(const PirFunction *fn, const uint32_t *val_uses,
                                            PirBlockId bid, const PirOperand *const_op,
                                            const PirOperand *var_op) {
    if (const_op->kind != PIR_OPER_VAL || const_op->u.val >= fn->values.len) return false;
    uint32_t uses = (val_uses != NULL) ? val_uses[const_op->u.val] : 1u;
    /* Single-use constant (even if hoisted to a preheader, e.g. h = h * 33 + c):
     * shift-add eliminates the constant register and has 2-cycle latency vs 3-cycle madd. */
    if (uses <= 1u) return false;
    /* Loop-carried recurrence (`var_op` is a block parameter in `bid`): prefer 2-cycle
     * shift-add over 3-cycle madd when the constant isn't heavily shared (uses <= 3). */
    if (uses <= 3u && var_op != NULL && var_op->kind == PIR_OPER_VAL &&
        var_op->u.val < fn->values.len) {
        const PirValueDef *vvd = &fn->values.data[var_op->u.val];
        if (vvd->def_inst == PIR_INVALID_ID && vvd->def_block == bid) {
            return false;
        }
    }
    /* Shared constants (e.g. #3 used 9x in stb jpg_d) stay in one register for 1-insn madd. */
    return true;
}

static bool a64_mul_is_1insn_shift_add(const PirFunction *fn, const uint32_t *val_uses,
                                       PirBlockId bid, const PirInst *mi, uint8_t w) {
    uint64_t kc = 0u;
    uint8_t k = 0u, tz = 0u;
    bool is_sub = false;
    if (eval_const_int_op(fn, &mi->operands[1], &kc) &&
        !a64_const_op_is_shared_for_madd(fn, val_uses, bid, &mi->operands[1], &mi->operands[0]) &&
        a64_match_mul_pow2_pm1(kc, w, &k, &tz, &is_sub) && !is_sub && tz == 0u) {
        return true;
    }
    if (eval_const_int_op(fn, &mi->operands[0], &kc) &&
        !a64_const_op_is_shared_for_madd(fn, val_uses, bid, &mi->operands[0], &mi->operands[1]) &&
        a64_match_mul_pow2_pm1(kc, w, &k, &tz, &is_sub) && !is_sub && tz == 0u) {
        return true;
    }
    return false;
}

static void emit_madd_or_shift_add(ISelCtx *c, PirBlockId bid, MVReg dst0, uint8_t w,
                                   const PirOperand *m0, const PirOperand *m1,
                                   const PirOperand *ra, uint32_t loc) {
    const PirOperand *vop = NULL;
    uint64_t kc = 0u;
    uint8_t k = 0u, tz = 0u;
    bool is_sub = false;
    if (eval_const_int_op(c->fn, m1, &kc) &&
        !a64_const_op_is_shared_for_madd(c->fn, c->val_uses, bid, m1, m0) &&
        a64_match_mul_pow2_pm1(kc, w, &k, &tz, &is_sub)) {
        vop = m0;
    } else if (eval_const_int_op(c->fn, m0, &kc) &&
               !a64_const_op_is_shared_for_madd(c->fn, c->val_uses, bid, m0, m1) &&
               a64_match_mul_pow2_pm1(kc, w, &k, &tz, &is_sub)) {
        vop = m1;
    }
    if (vop != NULL) {
        MVReg rx  = mat_op(c, vop, loc);
        MVReg rra = mat_op(c, ra, loc);
        MVReg mid = new_gp(c, w);
        if (!is_sub) {
            /* x * ((2^k + 1) << tz) + ra == ra + ((x + (x << k)) << tz) */
            MInst m1i = minst_make_3(MI_A64_ADD_RR, w, loc,
                mop_vreg_def(mid), mop_vreg_use(rx), mop_vreg_use(rx));
            m1i.aux_lane2 = 0u;
            m1i.aux_width = k;
            emit(c, m1i);
            MInst m2i = minst_make_3(MI_A64_ADD_RR, w, loc,
                mop_vreg_def(dst0), mop_vreg_use(rra), mop_vreg_use(mid));
            m2i.aux_lane2 = 0u;
            m2i.aux_width = tz;
            emit(c, m2i);
            return;
        }
        /* x * (2^k - 1) + ra == (ra - x) + (x << k) */
        emit(c, minst_make_3(MI_A64_SUB_RR, w, loc,
            mop_vreg_def(mid), mop_vreg_use(rra), mop_vreg_use(rx)));
        MInst m2i = minst_make_3(MI_A64_ADD_RR, w, loc,
            mop_vreg_def(dst0), mop_vreg_use(mid), mop_vreg_use(rx));
        m2i.aux_lane2 = 0u;
        m2i.aux_width = k;
        emit(c, m2i);
        return;
    }
    MVReg rm0 = mat_op(c, m0, loc);
    MVReg rm1 = mat_op(c, m1, loc);
    MVReg rra = mat_op(c, ra, loc);
    emit(c, minst_make_4(MI_A64_MADD, w, loc,
        mop_vreg_def(dst0), mop_vreg_use(rm0), mop_vreg_use(rm1), mop_vreg_use(rra)));
}

static void emit_msub_or_shift_sub(ISelCtx *c, PirBlockId bid, MVReg dst0, uint8_t w,
                                   const PirOperand *m0, const PirOperand *m1,
                                   const PirOperand *ra, uint32_t loc) {
    const PirOperand *vop = NULL;
    uint64_t kc = 0u;
    uint8_t k = 0u, tz = 0u;
    bool is_sub = false;
    if (eval_const_int_op(c->fn, m1, &kc) &&
        !a64_const_op_is_shared_for_madd(c->fn, c->val_uses, bid, m1, m0) &&
        a64_match_mul_pow2_pm1(kc, w, &k, &tz, &is_sub)) {
        vop = m0;
    } else if (eval_const_int_op(c->fn, m0, &kc) &&
               !a64_const_op_is_shared_for_madd(c->fn, c->val_uses, bid, m0, m1) &&
               a64_match_mul_pow2_pm1(kc, w, &k, &tz, &is_sub)) {
        vop = m1;
    }
    if (vop != NULL) {
        MVReg rx  = mat_op(c, vop, loc);
        MVReg rra = mat_op(c, ra, loc);
        MVReg mid = new_gp(c, w);
        if (!is_sub) {
            /* ra - x * ((2^k + 1) << tz) == ra - ((x + (x << k)) << tz) */
            MInst m1i = minst_make_3(MI_A64_ADD_RR, w, loc,
                mop_vreg_def(mid), mop_vreg_use(rx), mop_vreg_use(rx));
            m1i.aux_lane2 = 0u;
            m1i.aux_width = k;
            emit(c, m1i);
            MInst m2i = minst_make_3(MI_A64_SUB_RR, w, loc,
                mop_vreg_def(dst0), mop_vreg_use(rra), mop_vreg_use(mid));
            m2i.aux_lane2 = 0u;
            m2i.aux_width = tz;
            emit(c, m2i);
            return;
        }
        /* ra - x * (2^k - 1) == (ra + x) - (x << k) */
        emit(c, minst_make_3(MI_A64_ADD_RR, w, loc,
            mop_vreg_def(mid), mop_vreg_use(rra), mop_vreg_use(rx)));
        MInst m2i = minst_make_3(MI_A64_SUB_RR, w, loc,
            mop_vreg_def(dst0), mop_vreg_use(mid), mop_vreg_use(rx));
        m2i.aux_lane2 = 0u;
        m2i.aux_width = k;
        emit(c, m2i);
        return;
    }
    MVReg rm0 = mat_op(c, m0, loc);
    MVReg rm1 = mat_op(c, m1, loc);
    uint64_t ra_c = 0u;
    MOperand op_ra;
    if (eval_const_int_op(c->fn, ra, &ra_c) &&
        ((w <= 4u ? (ra_c & 0xFFFFFFFFULL) : ra_c) == 0u)) {
        op_ra = mop_preg_use(A64_XZR);
    } else {
        MVReg rra = mat_op(c, ra, loc);
        op_ra = mop_vreg_use(rra);
    }
    emit(c, minst_make_4(MI_A64_MSUB, w, loc,
        mop_vreg_def(dst0), mop_vreg_use(rm0), mop_vreg_use(rm1), op_ra));
}

static bool try_match_msub(const PirFunction *fn, const uint32_t *val_uses,
                           PirBlockId bid, const PirInst *sub_ins,
                           PirInstId *out_mul_id, PirOperand *out_m0,
                           PirOperand *out_m1, PirOperand *out_ra) {
    if (sub_ins->op != PIR_OP_SUB || sub_ins->ty.kind != PIR_TYPE_SCALAR) return false;
    uint32_t bits = pir_scalar_bits(sub_ins->ty.u.scalar, 8u);
    if (bits != 32u && bits != 64u) return false;
    if ((sub_ins->flags & (PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) return false;
    uint8_t w = (uint8_t)(bits / 8u);
    PirOperand mo = sub_ins->operands[1];
    if (mo.kind != PIR_OPER_VAL) return false;
    PirValueId mv = mo.u.val;
    if (mv >= fn->values.len || val_uses[mv] != 1u) return false;
    const PirValueDef *vd = &fn->values.data[mv];
    if (vd->def_inst == PIR_INVALID_ID || vd->def_block != bid) return false;
    const PirInst *mi = &fn->insts.data[vd->def_inst];
    if (mi->op != PIR_OP_MUL || !pir_type_eq(mi->ty, sub_ins->ty)) return false;
    if ((mi->flags & (PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) return false;
    if (a64_mul_is_1insn_shift_add(fn, val_uses, bid, mi, w)) return false;
    *out_mul_id = vd->def_inst;
    *out_m0     = mi->operands[0];
    *out_m1     = mi->operands[1];
    *out_ra     = sub_ins->operands[0];
    return true;
}

static bool try_match_madd(const PirFunction *fn, const uint32_t *val_uses,
                           PirBlockId bid, const PirInst *add_ins,
                           PirInstId *out_mul_id, PirOperand *out_m0,
                           PirOperand *out_m1, PirOperand *out_ra) {
    if (add_ins->ty.kind != PIR_TYPE_SCALAR) return false;
    if (add_ins->op == PIR_OP_PTR_ADD) {
        if (add_ins->ty.u.scalar != PIR_SCALAR_I64) return false;
        PirOperand mo = add_ins->operands[1];
        if (mo.kind != PIR_OPER_VAL) return false;
        PirValueId mv = mo.u.val;
        if (mv >= fn->values.len || val_uses[mv] != 1u) return false;
        const PirValueDef *vd = &fn->values.data[mv];
        if (vd->def_inst == PIR_INVALID_ID || vd->def_block != bid) return false;
        const PirInst *mi = &fn->insts.data[vd->def_inst];
        if (mi->op != PIR_OP_MUL || !pir_type_eq(mi->ty, pir_type_scalar(PIR_SCALAR_I64))) return false;
        if ((mi->flags & (PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) return false;
        /* Prefer 1-insn `add t, x, x, lsl #k` + `add dst, base, t` over `mov #c; madd`. */
        if (a64_mul_is_1insn_shift_add(fn, val_uses, bid, mi, 8u)) return false;
        *out_mul_id = vd->def_inst;
        *out_m0     = mi->operands[0];
        *out_m1     = mi->operands[1];
        *out_ra     = add_ins->operands[0];
        return true;
    }
    if (add_ins->op != PIR_OP_ADD) return false;
    uint32_t bits = pir_scalar_bits(add_ins->ty.u.scalar, 8u);
    if (bits != 32u && bits != 64u) return false;
    if ((add_ins->flags & (PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) return false;
    uint8_t w = (uint8_t)(bits / 8u);
    for (int side = 0; side < 2; ++side) {
        PirOperand mo = add_ins->operands[side];
        if (mo.kind != PIR_OPER_VAL) continue;
        PirValueId mv = mo.u.val;
        if (mv >= fn->values.len || val_uses[mv] != 1u) continue;
        const PirValueDef *vd = &fn->values.data[mv];
        if (vd->def_inst == PIR_INVALID_ID || vd->def_block != bid) continue;
        const PirInst *mi = &fn->insts.data[vd->def_inst];
        if (mi->op != PIR_OP_MUL || !pir_type_eq(mi->ty, add_ins->ty)) continue;
        if ((mi->flags & (PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) continue;
        /* Prefer `add t, x, x, lsl #k; add dst, t, c` (2 cyc, 0 const reg) over `mov #c; madd`. */
        if (a64_mul_is_1insn_shift_add(fn, val_uses, bid, mi, w)) continue;
        *out_mul_id = vd->def_inst;
        *out_m0     = mi->operands[0];
        *out_m1     = mi->operands[1];
        *out_ra     = add_ins->operands[1 - side];
        return true;
    }
    return false;
}

static void emit_vec_cmp(ISelCtx *c, PirOpcode op, MVReg dst, MVReg a, MVReg b,
                         PirVecType vt, uint32_t loc) {
    MVecArr arr = pir_isel_vec_to_arr(vt);
    uint8_t vb  = (uint8_t)(pir_vec_bits(vt) / 8u);
    if (op == PIR_OP_FCMP_ONE || op == PIR_OP_FCMP_UEQ) {
        MVReg t1 = new_fp(c, vb);
        MVReg t2 = new_fp(c, vb);
        MInst c1 = minst_make_3(MI_A64_VFCMGT, vb, loc, mop_vreg_def(t1), mop_vreg_use(a), mop_vreg_use(b));
        c1.arr = arr;
        emit(c, c1);
        MInst c2 = minst_make_3(MI_A64_VFCMGT, vb, loc, mop_vreg_def(t2), mop_vreg_use(b), mop_vreg_use(a));
        c2.arr = arr;
        emit(c, c2);
        MVReg tor = (op == PIR_OP_FCMP_UEQ) ? new_fp(c, vb) : dst;
        MInst orr = minst_make_3(MI_A64_VORR, vb, loc, mop_vreg_def(tor), mop_vreg_use(t1), mop_vreg_use(t2));
        orr.arr = (vb == 8u) ? MARR_8B : MARR_16B;
        emit(c, orr);
        if (op == PIR_OP_FCMP_UEQ) {
            MInst inv = minst_make_2(MI_A64_VMVN, vb, loc, mop_vreg_def(dst), mop_vreg_use(tor));
            inv.arr = (vb == 8u) ? MARR_8B : MARR_16B;
            emit(c, inv);
        }
        return;
    }

    MOpcode mop = MI_A64_VCMEQ;
    bool swap = false, invert = false;
    if      (op == PIR_OP_CMP_EQ)   { mop = MI_A64_VCMEQ; }
    else if (op == PIR_OP_CMP_NE)   { mop = MI_A64_VCMEQ; invert = true; }
    else if (op == PIR_OP_CMP_GT_S) { mop = MI_A64_VCMGT; }
    else if (op == PIR_OP_CMP_GE_S) { mop = MI_A64_VCMGE; }
    else if (op == PIR_OP_CMP_LT_S) { mop = MI_A64_VCMGT; swap = true; }
    else if (op == PIR_OP_CMP_LE_S) { mop = MI_A64_VCMGE; swap = true; }
    else if (op == PIR_OP_CMP_GT_U) { mop = MI_A64_VCMHI; }
    else if (op == PIR_OP_CMP_GE_U) { mop = MI_A64_VCMHS; }
    else if (op == PIR_OP_CMP_LT_U) { mop = MI_A64_VCMHI; swap = true; }
    else if (op == PIR_OP_CMP_LE_U) { mop = MI_A64_VCMHS; swap = true; }
    else if (op == PIR_OP_FCMP_OEQ) { mop = MI_A64_VFCMEQ; }
    else if (op == PIR_OP_FCMP_OGT) { mop = MI_A64_VFCMGT; }
    else if (op == PIR_OP_FCMP_OGE) { mop = MI_A64_VFCMGE; }
    else if (op == PIR_OP_FCMP_OLT) { mop = MI_A64_VFCMGT; swap = true; }
    else if (op == PIR_OP_FCMP_OLE) { mop = MI_A64_VFCMGE; swap = true; }
    else if (op == PIR_OP_FCMP_UNE) { mop = MI_A64_VFCMEQ; invert = true; }
    else if (op == PIR_OP_FCMP_ULT) { mop = MI_A64_VFCMGE; invert = true; }
    else if (op == PIR_OP_FCMP_ULE) { mop = MI_A64_VFCMGT; invert = true; }
    else if (op == PIR_OP_FCMP_UGT) { mop = MI_A64_VFCMGE; swap = true; invert = true; }
    else if (op == PIR_OP_FCMP_UGE) { mop = MI_A64_VFCMGT; swap = true; invert = true; }

    MVReg out_r = invert ? new_fp(c, vb) : dst;
    MInst cmp = minst_make_3(mop, vb, loc,
        mop_vreg_def(out_r), mop_vreg_use(swap ? b : a), mop_vreg_use(swap ? a : b));
    cmp.arr = arr;
    emit(c, cmp);
    if (invert) {
        MInst inv = minst_make_2(MI_A64_VMVN, vb, loc, mop_vreg_def(dst), mop_vreg_use(out_r));
        inv.arr = (vb == 8u) ? MARR_8B : MARR_16B;
        emit(c, inv);
    }
}

/* =========================================================================
 * Scalar Arithmetic / Div / Shift / Ovf / Carry / Bitops / Conversions
 * ========================================================================= */

static void emit_scalar_div_rem_regs(ISelCtx *c, PirOpcode op, PirType ty, uint32_t flags,
                                     MVReg a_raw, MVReg b_raw, MVReg dst, uint32_t loc) {
    bool is_signed = (op == PIR_OP_DIV_S || op == PIR_OP_REM_S);
    bool is_rem    = (op == PIR_OP_REM_S || op == PIR_OP_REM_U);
    uint8_t w      = pir_type_vreg_bytes(ty);
    MVReg a = normalize_int(c, a_raw, ty, is_signed, loc);
    MVReg b = normalize_int(c, b_raw, ty, is_signed, loc);

    if ((flags & PIR_FLAG_UNSAFE) == 0u) {
        /* Trap on divisor == 0 (default, [trap], and [wrap] all trap on /0). */
        emit(c, minst_make_2(MI_A64_CMP_RI, w, loc, mop_vreg_use(b), mop_imm(0)));
        emit_cond_trap(c, MCOND_EQ, loc);

        if (is_signed && (flags & PIR_FLAG_WRAP) == 0u) {
            /* Trap on INT_MIN / -1 (default and [trap]). */
            uint32_t bits = pir_scalar_bits(ty.u.scalar, 8u);
            uint64_t int_min = (bits == 64u) ? (UINT64_C(1) << 63u)
                                             : (uint64_t)(UINT32_C(0) - (UINT32_C(1) << (bits - 1u)));
            MVReg m1 = new_gp(c, w);
            emit_imm_gp(c, m1, UINT64_MAX, w, loc);
            emit(c, minst_make_2(MI_A64_CMP_RR, w, loc, mop_vreg_use(b), mop_vreg_use(m1)));
            MVReg is_m1 = new_gp(c, 4u);
            emit(c, minst_make_2(MI_A64_CSET, 4u, loc, mop_vreg_def(is_m1), mop_cond(MCOND_EQ)));

            MVReg imin = new_gp(c, w);
            emit_imm_gp(c, imin, int_min, w, loc);
            emit(c, minst_make_2(MI_A64_CMP_RR, w, loc, mop_vreg_use(a), mop_vreg_use(imin)));
            MVReg is_min = new_gp(c, 4u);
            emit(c, minst_make_2(MI_A64_CSET, 4u, loc, mop_vreg_def(is_min), mop_cond(MCOND_EQ)));

            MVReg both = new_gp(c, 4u);
            emit(c, minst_make_3(MI_A64_AND_RR, 4u, loc,
                mop_vreg_def(both), mop_vreg_use(is_m1), mop_vreg_use(is_min)));
            emit(c, minst_make_2(MI_A64_CMP_RI, 4u, loc, mop_vreg_use(both), mop_imm(0)));
            emit_cond_trap(c, MCOND_NE, loc);
        }
    }

    MVReg q = is_rem ? new_gp(c, w) : dst;
    emit(c, minst_make_3(is_signed ? MI_A64_SDIV : MI_A64_UDIV, w, loc,
        mop_vreg_def(q), mop_vreg_use(a), mop_vreg_use(b)));
    if (is_rem) {
        emit(c, minst_make_4(MI_A64_MSUB, w, loc,
            mop_vreg_def(dst), mop_vreg_use(q), mop_vreg_use(b), mop_vreg_use(a)));
    }
}

static void emit_scalar_div_rem(ISelCtx *c, const PirInst *inst, MVReg dst, uint32_t loc) {
    /* Fast exact signed division by positive power-of-2 constant (2..4096):
     *   tmp = a + (2^k - 1); cmp a, #0; csel tmp, tmp, a, lt; asr dst, tmp, #k
     * Avoids 10-12 cycle sdiv (e.g. pointer difference (p1 - p2) / sizeof(T))! */
    if (inst->op == PIR_OP_DIV_S && inst->ty.kind == PIR_TYPE_SCALAR) {
        uint32_t bits = pir_scalar_bits(inst->ty.u.scalar, 8u);
        uint64_t dv = 0u;
        if ((bits == 32u || bits == 64u) && eval_const_int_op(c->fn, &inst->operands[1], &dv)) {
            int64_t sd = (bits == 32u) ? (int64_t)(int32_t)dv : (int64_t)dv;
            if (sd >= 2 && sd <= 4096 && ((uint64_t)sd & ((uint64_t)sd - 1u)) == 0u) {
                uint8_t w = (bits == 64u) ? 8u : 4u;
                uint32_t k = 0u;
                while (((uint64_t)sd >> k) > 1u) k++;
                MVReg a = mat_op(c, &inst->operands[0], loc);
                MVReg biased = new_gp(c, w);
                MVReg chosen = new_gp(c, w);
                emit(c, minst_make_3(MI_A64_ADD_RI, w, loc,
                    mop_vreg_def(biased), mop_vreg_use(a), mop_imm(sd - 1)));
                emit(c, minst_make_2(MI_A64_CMP_RI, w, loc, mop_vreg_use(a), mop_imm(0)));
                emit(c, minst_make_4(MI_A64_CSEL, w, loc,
                    mop_vreg_def(chosen), mop_vreg_use(biased), mop_vreg_use(a), mop_cond(MCOND_LT)));
                emit(c, minst_make_3(MI_A64_ASR_RI, w, loc,
                    mop_vreg_def(dst), mop_vreg_use(chosen), mop_imm((int64_t)k)));
                return;
            }
        }
    }
    MVReg a = mat_op(c, &inst->operands[0], loc);
    MVReg b = mat_op(c, &inst->operands[1], loc);
    emit_scalar_div_rem_regs(c, inst->op, inst->ty, inst->flags, a, b, dst, loc);
}

static void emit_scalar_fptoi_regs_rmode(ISelCtx *c, bool is_signed, PirType src_ty, PirType dst_ty,
                                         uint32_t flags, MVReg src, MVReg dst, uint32_t rmode_aux,
                                         uint32_t loc) {
    uint8_t fw     = pir_type_vreg_bytes(src_ty);
    uint8_t dst_mb = pir_type_mem_bytes(dst_ty);
    uint8_t dw     = pir_type_vreg_bytes(dst_ty);
    PirFptoiMode   mode = pir_isel_fptoi_mode(flags);
    PirFptoiBounds b    = pir_isel_fptoi_bounds_for_src(is_signed, dst_mb, fw == 8u);

    if (mode == PIR_FPTOI_TRAP) {
        /* Trap on NaN (fcmp src, src -> vs) and out-of-range (including +-Inf). */
        emit(c, minst_make_2(MI_A64_FCMP, fw, loc, mop_vreg_use(src), mop_vreg_use(src)));
        emit_cond_trap(c, MCOND_VS, loc);

        /* Upper bound: trap if src >= hi_f64_bits (exact power of 2 in both f32 and f64). */
        MVReg hi_gp = new_gp(c, fw), hi_fp = new_fp(c, fw);
        emit_imm_gp(c, hi_gp, b.hi_f64_bits, fw, loc);
        emit(c, minst_make_2(MI_A64_FMOV_G2F, fw, loc, mop_vreg_def(hi_fp), mop_vreg_use(hi_gp)));
        emit(c, minst_make_2(MI_A64_FCMP, fw, loc, mop_vreg_use(src), mop_vreg_use(hi_fp)));
        emit_cond_trap(c, MCOND_GE, loc);

        /* Lower bound: trunc(src) < min_val. For f32 -> signed i32, lo_use_lt is set. */
        MVReg lo_gp = new_gp(c, fw), lo_fp = new_fp(c, fw);
        emit_imm_gp(c, lo_gp, b.lo_f64_bits, fw, loc);
        emit(c, minst_make_2(MI_A64_FMOV_G2F, fw, loc, mop_vreg_def(lo_fp), mop_vreg_use(lo_gp)));
        emit(c, minst_make_2(MI_A64_FCMP, fw, loc, mop_vreg_use(src), mop_vreg_use(lo_fp)));
        emit_cond_trap(c, b.lo_use_lt ? MCOND_LT : MCOND_LE, loc);
    }

    /* ARM64 fcvtzs/fcvtzu (and fcvtms/fcvtmu/fcvtps/fcvtpu) natively saturate at 32/64-bit
     * bounds and map NaN -> 0! */
    bool clamp_sub32 = (dst_mb < 4u && mode == PIR_FPTOI_SAT);
    MVReg raw = clamp_sub32 ? new_gp(c, 4u) : dst;
    MInst cv = minst_make(is_signed ? MI_A64_FCVTZS : MI_A64_FCVTZU, dw, loc);
    cv.aux_width = fw;
    cv.aux_id    = rmode_aux;
    cv.op_count = 2u; cv.ops[0] = mop_vreg_def(raw); cv.ops[1] = mop_vreg_use(src);
    emit(c, cv);

    if (clamp_sub32) {
        /* Clamp 32-bit result to [b.sat_min, b.sat_max] for i8/i16 [sat]. */
        MVReg r_hi = new_gp(c, 4u), c1 = new_gp(c, 4u);
        emit_imm_gp(c, r_hi, b.sat_max, 4u, loc);
        emit(c, minst_make_2(MI_A64_CMP_RR, 4u, loc, mop_vreg_use(raw), mop_vreg_use(r_hi)));
        emit(c, minst_make_4(MI_A64_CSEL, 4u, loc,
            mop_vreg_def(c1), mop_vreg_use(r_hi), mop_vreg_use(raw), mop_cond(is_signed ? MCOND_GT : MCOND_HI)));

        if (is_signed) {
            MVReg r_lo = new_gp(c, 4u);
            emit_imm_gp(c, r_lo, b.sat_min, 4u, loc);
            emit(c, minst_make_2(MI_A64_CMP_RR, 4u, loc, mop_vreg_use(c1), mop_vreg_use(r_lo)));
            emit(c, minst_make_4(MI_A64_CSEL, 4u, loc,
                mop_vreg_def(dst), mop_vreg_use(r_lo), mop_vreg_use(c1), mop_cond(MCOND_LT)));
        } else {
            emit(c, minst_make_2(MI_COPY, 4u, loc, mop_vreg_def(dst), mop_vreg_use(c1)));
        }
    }
}

static void emit_scalar_fptoi_regs(ISelCtx *c, bool is_signed, PirType src_ty, PirType dst_ty,
                                   uint32_t flags, MVReg src, MVReg dst, uint32_t loc) {
    emit_scalar_fptoi_regs_rmode(c, is_signed, src_ty, dst_ty, flags, src, dst, 0u, loc);
}

static void emit_vec_splat_scalar(ISelCtx *c, MVReg dst, MVReg scalar, PirVecType vt, uint32_t loc) {
    uint8_t vb = (uint8_t)(pir_vec_bits(vt) / 8u);
    MOpcode mop = pir_scalar_is_float(pir_vec_elem_scalar(vt)) ? MI_A64_VDUP_LANE : MI_A64_VDUP_GP;
    MInst dp = minst_make_2(mop, vb, loc, mop_vreg_def(dst), mop_vreg_use(scalar));
    dp.arr = pir_isel_vec_to_arr(vt);
    emit(c, dp);
}

static bool op_is_uimm12(const PirOperand *op, int64_t *out_imm) {
    if (op->kind == PIR_OPER_IMM_INT && !op->u.imm_int.is_negative &&
        op->u.imm_int.hi == 0u && a64_is_addsub_uimm(op->u.imm_int.lo)) {
        *out_imm = (int64_t)op->u.imm_int.lo;
        return true;
    }
    return false;
}

static MCond emit_scalar_ovf_regs(ISelCtx *c, PirOpcode op, PirType ty,
                                  MVReg a_raw, MVReg b_raw, MVReg dst_val,
                                  MVReg dst_ovf, uint32_t loc, bool emit_cset) {
    bool is_signed = (op == PIR_OP_ADD_OVF_S || op == PIR_OP_SUB_OVF_S || op == PIR_OP_MUL_OVF_S);
    uint32_t bits  = pir_scalar_bits(ty.u.scalar, 8u);
    uint8_t w      = pir_type_vreg_bytes(ty);
    MCond ovf_cond = MCOND_NE;

    if (bits < 32u) {
        MVReg a = normalize_int(c, a_raw, ty, is_signed, loc);
        MVReg b = normalize_int(c, b_raw, ty, is_signed, loc);
        MOpcode alu = (op == PIR_OP_ADD_OVF_S || op == PIR_OP_ADD_OVF_U) ? MI_A64_ADD_RR
                    : (op == PIR_OP_SUB_OVF_S || op == PIR_OP_SUB_OVF_U) ? MI_A64_SUB_RR
                                                                         : MI_A64_MUL;
        emit(c, minst_make_3(alu, 4u, loc, mop_vreg_def(dst_val), mop_vreg_use(a), mop_vreg_use(b)));
        MVReg trunc_back = normalize_int(c, dst_val, ty, is_signed, loc);
        emit(c, minst_make_2(MI_A64_CMP_RR, 4u, loc, mop_vreg_use(dst_val), mop_vreg_use(trunc_back)));
        ovf_cond = MCOND_NE;
    } else if (op == PIR_OP_ADD_OVF_S || op == PIR_OP_ADD_OVF_U) {
        emit(c, minst_make_3(MI_A64_ADDS_RR, w, loc,
            mop_vreg_def(dst_val), mop_vreg_use(a_raw), mop_vreg_use(b_raw)));
        ovf_cond = is_signed ? MCOND_VS : MCOND_CS;
    } else if (op == PIR_OP_SUB_OVF_S || op == PIR_OP_SUB_OVF_U) {
        emit(c, minst_make_3(MI_A64_SUBS_RR, w, loc,
            mop_vreg_def(dst_val), mop_vreg_use(a_raw), mop_vreg_use(b_raw)));
        ovf_cond = is_signed ? MCOND_VS : MCOND_CC;
    } else if (bits == 32u) {
        MVReg wide = new_gp(c, 8u);
        emit(c, minst_make_3(is_signed ? MI_A64_SMULL : MI_A64_UMULL, 8u, loc,
            mop_vreg_def(wide), mop_vreg_use(a_raw), mop_vreg_use(b_raw)));
        emit(c, minst_make_2(MI_A64_MOV_RR, 4u, loc, mop_vreg_def(dst_val), mop_vreg_use(wide)));
        if (is_signed) {
            emit(c, minst_make_2(MI_A64_CMP_SXTW, 8u, loc, mop_vreg_use(wide), mop_vreg_use(dst_val)));
        } else {
            MVReg hi = new_gp(c, 8u);
            emit(c, minst_make_3(MI_A64_LSR_RI, 8u, loc, mop_vreg_def(hi), mop_vreg_use(wide), mop_imm(32)));
            emit(c, minst_make_2(MI_A64_CMP_RI, 8u, loc, mop_vreg_use(hi), mop_imm(0)));
        }
        ovf_cond = MCOND_NE;
    } else {
        MVReg hi = new_gp(c, 8u);
        emit(c, minst_make_3(is_signed ? MI_A64_SMULH : MI_A64_UMULH, 8u, loc,
            mop_vreg_def(hi), mop_vreg_use(a_raw), mop_vreg_use(b_raw)));
        emit(c, minst_make_3(MI_A64_MUL, 8u, loc,
            mop_vreg_def(dst_val), mop_vreg_use(a_raw), mop_vreg_use(b_raw)));
        if (is_signed) {
            emit(c, minst_make_2(MI_A64_CMP_ASR63, 8u, loc, mop_vreg_use(hi), mop_vreg_use(dst_val)));
        } else {
            emit(c, minst_make_2(MI_A64_CMP_RI, 8u, loc, mop_vreg_use(hi), mop_imm(0)));
        }
        ovf_cond = MCOND_NE;
    }

    if (emit_cset) {
        emit(c, minst_make_2(MI_A64_CSET, 4u, loc, mop_vreg_def(dst_ovf), mop_cond(ovf_cond)));
    }
    return ovf_cond;
}

static MCond emit_scalar_ovf_core(ISelCtx *c, PirOpcode op, PirType ty,
                                  const PirOperand *op_a, const PirOperand *op_b,
                                  MVReg dst_val, MVReg dst_ovf, uint32_t loc,
                                  bool emit_cset) {
    bool is_signed = (op == PIR_OP_ADD_OVF_S || op == PIR_OP_SUB_OVF_S || op == PIR_OP_MUL_OVF_S);
    uint32_t bits  = pir_scalar_bits(ty.u.scalar, 8u);
    uint8_t w      = pir_type_vreg_bytes(ty);
    int64_t imm    = 0;

    if (bits >= 32u && (op == PIR_OP_ADD_OVF_S || op == PIR_OP_ADD_OVF_U)) {
        bool b_imm = op_is_uimm12(op_b, &imm);
        if (b_imm || op_is_uimm12(op_a, &imm)) {
            MVReg r = mat_op(c, b_imm ? op_a : op_b, loc);
            emit(c, minst_make_3(MI_A64_ADDS_RI, w, loc,
                mop_vreg_def(dst_val), mop_vreg_use(r), mop_imm(imm)));
            MCond ovf_cond = is_signed ? MCOND_VS : MCOND_CS;
            if (emit_cset) {
                emit(c, minst_make_2(MI_A64_CSET, 4u, loc, mop_vreg_def(dst_ovf), mop_cond(ovf_cond)));
            }
            return ovf_cond;
        }
    } else if (bits >= 32u && (op == PIR_OP_SUB_OVF_S || op == PIR_OP_SUB_OVF_U) &&
               op_is_uimm12(op_b, &imm)) {
        MVReg a_raw = mat_op(c, op_a, loc);
        emit(c, minst_make_3(MI_A64_SUBS_RI, w, loc,
            mop_vreg_def(dst_val), mop_vreg_use(a_raw), mop_imm(imm)));
        MCond ovf_cond = is_signed ? MCOND_VS : MCOND_CC;
        if (emit_cset) {
            emit(c, minst_make_2(MI_A64_CSET, 4u, loc, mop_vreg_def(dst_ovf), mop_cond(ovf_cond)));
        }
        return ovf_cond;
    }

    MVReg a_raw = mat_op(c, op_a, loc);
    MVReg b_raw = mat_op(c, op_b, loc);
    return emit_scalar_ovf_regs(c, op, ty, a_raw, b_raw, dst_val, dst_ovf, loc, emit_cset);
}

static void emit_scalar_ovf(ISelCtx *c, PirOpcode op, PirType ty,
                            const PirOperand *op_a, const PirOperand *op_b,
                            MVReg dst_val, MVReg dst_ovf, uint32_t loc) {
    (void)emit_scalar_ovf_core(c, op, ty, op_a, op_b, dst_val, dst_ovf, loc, true);
}

/* =========================================================================
 * Call Lowering (AAPCS64 Darwin & Linux + __divti3 Adapter)
 * ========================================================================= */

typedef struct {
    bool    is_reg;
    MPReg   preg;
    int64_t stack_off;
    uint8_t mem_bytes;
} ArgLoc;

static void plan_call_args(const PirTargetSpec *target,
                           const PirType *arg_tys, const uint32_t *arg_aligns,
                           const bool *arg_force_stack, uint32_t arg_count,
                           bool is_variadic, uint32_t fixed_count,
                           ArgLoc *locs, uint64_t *out_stack_bytes,
                           uint32_t *out_gp_used, uint32_t *out_fp_used) {
    bool is_darwin = (target->os == PIR_OS_MACOS);
    bool is_win64  = pir_os_is_win_abi(target->os);
    uint32_t gp = 0u, fp = 0u;
    uint64_t st_off = 0u;

    for (uint32_t i = 0u; i < arg_count; ++i) {
        memset(&locs[i], 0, sizeof(locs[i]));
        PirType ty = arg_tys[i];
        bool is_va_arg = is_variadic && (i >= fixed_count);
        bool is_fp = (pir_type_rclass(ty) == MREG_CLASS_FP);
        uint8_t mb = pir_type_mem_bytes(ty);
        locs[i].mem_bytes = mb;

        if (is_darwin && is_va_arg) {
            /* Darwin ARM64: ALL variadic arguments pass strictly on the stack (min 8B; 16B if over-aligned). */
            uint64_t al = (mb >= 16u) ? 16u : 8u;
            if (arg_aligns && arg_aligns[i] > al) al = arg_aligns[i];
            st_off = pir_frame_align_up_u64(st_off, al);
            locs[i].is_reg    = false;
            locs[i].stack_off = (int64_t)st_off;
            st_off += (mb > 8u) ? pir_frame_align_up_u64(mb, 8u) : 8u;
            continue;
        }

        if (is_win64 && is_variadic) {
            /* Windows ARM64: ALL parameters of variadic functions (both fixed and variadic,
             * including floats/vectors) pass in GP x0..x7 then 8B stack slots; no v0..v7. */
            if (gp < 8u && mb <= 8u) {
                locs[i].is_reg = true;
                locs[i].preg   = A64_GP(gp++);
            } else {
                gp = 8u; /* Once spilled to stack, keep all subsequent args contiguous on stack */
                uint64_t al = 8u;
                uint64_t sz = (mb > 8u) ? pir_frame_align_up_u64(mb, 8u) : 8u;
                st_off = pir_frame_align_up_u64(st_off, al);
                locs[i].is_reg    = false;
                locs[i].stack_off = (int64_t)st_off;
                st_off += sz;
            }
            continue;
        }

        bool force_stk = (arg_force_stack && arg_force_stack[i]);
        if (is_fp) {
            if (!force_stk && fp < 8u) {
                locs[i].is_reg = true;
                locs[i].preg   = A64_FP(fp++);
            } else {
                uint64_t al = is_darwin ? (uint64_t)mb : (mb > 8u ? (uint64_t)mb : 8u);
                if (arg_aligns && arg_aligns[i] > al) al = arg_aligns[i];
                uint64_t sz = is_darwin ? (uint64_t)mb : (mb > 8u ? (uint64_t)mb : 8u);
                st_off = pir_frame_align_up_u64(st_off, al);
                locs[i].is_reg    = false;
                locs[i].stack_off = (int64_t)st_off;
                st_off += sz;
            }
        } else {
            if (!force_stk && gp < 8u) {
                locs[i].is_reg = true;
                locs[i].preg   = A64_GP(gp++);
            } else {
                uint64_t al = is_darwin ? (uint64_t)mb : 8u;
                if (arg_aligns && arg_aligns[i] > al) al = arg_aligns[i];
                uint64_t sz = is_darwin ? (uint64_t)mb : 8u;
                st_off = pir_frame_align_up_u64(st_off, al);
                locs[i].is_reg    = false;
                locs[i].stack_off = (int64_t)st_off;
                st_off += sz;
            }
        }
    }

    *out_stack_bytes = st_off;
    if (out_gp_used) *out_gp_used = gp;
    if (out_fp_used) *out_fp_used = fp;
}

static const char *ti3_host_libcall(const char *name) {
    if (strcmp(name, "__pir_divti3") == 0)  return "__divti3";
    if (strcmp(name, "__pir_udivti3") == 0) return "__udivti3";
    if (strcmp(name, "__pir_modti3") == 0)  return "__modti3";
    if (strcmp(name, "__pir_umodti3") == 0) return "__umodti3";
    return NULL;
}

static void emit_call_inst(ISelCtx *c, const PirInst *inst, uint32_t loc) {
    bool is_ind = (inst->op == PIR_OP_CALL_INDIRECT);
    uint32_t nargs = inst->operand_count - 1u;

    c->mf->has_calls = true;

    /* Native compiler-rt adapter for 5-arg (__out, alo, ahi, blo, bhi) __pir_*ti3 -> host __*ti3.
     * On Windows ARM64 (MSVC), compiler-rt __*ti3 helpers do not exist; use standard 5-arg PIR libcall. */
    const char *host_ti3 = (!pir_os_is_win_abi(c->target->os) && !is_ind &&
                            inst->operands[0].kind == PIR_OPER_SYM)
                           ? ti3_host_libcall(inst->operands[0].u.sym.name) : NULL;
    if (host_ti3 != NULL && nargs == 5u &&
        inst->results[0] == PIR_INVALID_ID) {
        MVReg out_ptr = mat_op(c, &inst->operands[1], loc);
        MVReg a0 = mat_op(c, &inst->operands[2], loc);
        MVReg a1 = mat_op(c, &inst->operands[3], loc);
        MVReg a2 = mat_op(c, &inst->operands[4], loc);
        MVReg a3 = mat_op(c, &inst->operands[5], loc);
        MVReg args4[4] = { a0, a1, a2, a3 };
        for (uint32_t k = 0u; k < 4u; ++k) {
            emit(c, minst_make_2(MI_COPY, 8u, loc, mop_preg_def(A64_GP(k)), mop_vreg_use(args4[k])));
        }
        MInst bl = minst_make_1(MI_A64_BL, 8u, loc, mop_sym(host_ti3, 0, true, false, false));
        bl.is_call  = true;
        emit(c, bl);

        /* Compiler-rt returns 128-bit result in (x0=lo, x1=hi); store into [out_ptr, #0/#8]. */
        MVReg rlo = new_gp(c, 8u);
        MVReg rhi = new_gp(c, 8u);
        emit(c, minst_make_2(MI_COPY, 8u, loc, mop_vreg_def(rlo), mop_preg_use(A64_GP(0u))));
        emit(c, minst_make_2(MI_COPY, 8u, loc, mop_vreg_def(rhi), mop_preg_use(A64_GP(1u))));

        emit(c, minst_make_3(MI_A64_STR, 8u, loc, mop_vreg_use(rlo), mop_vreg_use(out_ptr), mop_imm(0)));
        emit(c, minst_make_3(MI_A64_STR, 8u, loc, mop_vreg_use(rhi), mop_vreg_use(out_ptr), mop_imm(8)));
        return;
    }

    PirCallSigInfo csig;
    pir_isel_collect_call_sig(c->mod, inst, &csig);
    bool is_variadic              = csig.is_variadic;
    uint32_t fixed_count          = csig.fixed_count;
    PirType ret_ty                = csig.ret_type;
    PirCabiRetInfo cabi_ret       = csig.cabi_ret;
    const PirParamDecl *cal_params = csig.params;
    uint32_t cal_param_count      = csig.param_count;

    bool has_hidden_out = (cabi_ret.kind == PIR_CABI_RET_SRET_X8) && nargs > 0u;
    uint32_t arg_skip = has_hidden_out ? 1u : 0u;
    uint32_t pass_nargs = nargs - arg_skip;
    uint32_t pass_fixed = (fixed_count >= arg_skip) ? (fixed_count - arg_skip) : 0u;

    PirType  *arg_tys    = pass_nargs ? (PirType *)calloc(pass_nargs, sizeof(PirType)) : NULL;
    uint32_t *arg_aligns = pass_nargs ? (uint32_t *)calloc(pass_nargs, sizeof(uint32_t)) : NULL;
    bool     *arg_fstk   = pass_nargs ? (bool *)calloc(pass_nargs, sizeof(bool)) : NULL;
    ArgLoc   *alocs      = pass_nargs ? (ArgLoc *)calloc(pass_nargs, sizeof(ArgLoc)) : NULL;
    MVReg    *avregs     = pass_nargs ? (MVReg *)calloc(pass_nargs, sizeof(MVReg)) : NULL;
    if (pass_nargs && (!arg_tys || !arg_aligns || !arg_fstk || !alocs || !avregs)) abort();

    for (uint32_t i = 0u; i < pass_nargs; ++i) {
        arg_tys[i]   = inst->operands[i + 1u + arg_skip].type;
        if (cal_params && (i + arg_skip) < cal_param_count) {
            arg_aligns[i] = cal_params[i + arg_skip].abi_stack_align;
            arg_fstk[i]   = cal_params[i + arg_skip].abi_force_stack;
        }
        if (inst->operands[i + 1u + arg_skip].call_stack_align > arg_aligns[i]) {
            arg_aligns[i] = inst->operands[i + 1u + arg_skip].call_stack_align;
        }
        if (inst->operands[i + 1u + arg_skip].call_force_stack) {
            arg_fstk[i] = true;
        }
    }
    uint64_t stack_bytes = 0u;
    plan_call_args(c->target, arg_tys, arg_aligns, arg_fstk, pass_nargs, is_variadic, pass_fixed,
                   alocs, &stack_bytes, NULL, NULL);
    free(arg_fstk);

    if (stack_bytes > c->mf->max_out_args_bytes) {
        c->mf->max_out_args_bytes = stack_bytes;
    }

    /* Materialize callee fn_ptr (if indirect), hidden out ptr, and all args BEFORE touching ABI regs. */
    MVReg fn_ptr_v = MVREG_NONE;
    if (is_ind) {
        fn_ptr_v = mat_op(c, &inst->operands[0], loc);
    }
    MVReg hidden_out_v = MVREG_NONE;
    if (has_hidden_out) {
        hidden_out_v = mat_op(c, &inst->operands[1], loc);
    }
    for (uint32_t i = 0u; i < pass_nargs; ++i) {
        MVReg v = mat_op(c, &inst->operands[i + 1u + arg_skip], loc);
        if (alocs[i].is_reg && cal_params && (i + arg_skip) < cal_param_count &&
            arg_tys[i].kind == PIR_TYPE_SCALAR &&
            (arg_tys[i].u.scalar == PIR_SCALAR_I8 || arg_tys[i].u.scalar == PIR_SCALAR_I16)) {
            uint32_t pa = cal_params[i + arg_skip].attrs;
            if ((pa & (PIR_PATTR_SIGNEXT | PIR_PATTR_ZEROEXT)) != 0u) {
                v = normalize_int(c, v, arg_tys[i], (pa & PIR_PATTR_SIGNEXT) != 0u, loc);
            }
        } else if (is_variadic && i >= pass_fixed &&
                   arg_tys[i].kind == PIR_TYPE_SCALAR &&
                   (arg_tys[i].u.scalar == PIR_SCALAR_I8 || arg_tys[i].u.scalar == PIR_SCALAR_I16)) {
            /* Zero-extend sub-32b variadic ints and write a full 32-bit word into stack slots
             * so upper bytes never hold garbage on either Darwin or AAPCS64 Linux. */
            v = normalize_int(c, v, arg_tys[i], false, loc);
            alocs[i].mem_bytes = 4u;
        }
        avregs[i] = v;
    }

    /* If dynamic alloca is present, adjust SP down right before storing outgoing stack args. */
    if (stack_bytes > 0u) {
        emit(c, minst_make_1(MI_CALL_ADJ_DOWN, 8u, loc, mop_imm((int64_t)stack_bytes)));
    }

    /* 1. Store stack arguments first (so reg-arg physical regs don't get clobbered). */
    for (uint32_t i = 0u; i < pass_nargs; ++i) {
        if (!alocs[i].is_reg) {
            emit(c, minst_make_2(MI_STORE_OUTARG, alocs[i].mem_bytes, loc,
                mop_vreg_use(avregs[i]), mop_imm(alocs[i].stack_off)));
        }
    }

    /* 2. Move register arguments into fixed x0..x7 / v0..v7. */
    for (uint32_t i = 0u; i < pass_nargs; ++i) {
        if (alocs[i].is_reg) {
            uint8_t w = pir_type_vreg_bytes(arg_tys[i]);
            bool src_is_fp = (pir_type_rclass(arg_tys[i]) == MREG_CLASS_FP);
            bool dst_is_fp = a64_is_fp_preg(alocs[i].preg);
            MInst mv = minst_make_2((src_is_fp && !dst_is_fp) ? MI_A64_FMOV_F2G : MI_COPY, w, loc,
                mop_preg_def(alocs[i].preg), mop_vreg_use(avregs[i]));
            emit(c, mv);
        }
    }

    /* 3. Emit BL or BLR (plus x8 sret copy if needed). Use fn_ptr_v directly in BLR so
     *    regalloc allocates any non-clobbered GP register (x0..x28) without forced mov x9. */
    if (cabi_ret.kind == PIR_CABI_RET_SRET_X8 && hidden_out_v != MVREG_NONE) {
        emit(c, minst_make_2(MI_COPY, 8u, loc, mop_preg_def(A64_GP(8u)), mop_vreg_use(hidden_out_v)));
    }
    if (is_ind) {
        MInst blr = minst_make_1(MI_A64_BLR, 8u, loc, mop_vreg_use(fn_ptr_v));
        blr.is_call  = true;
        blr.aux_id   = inst->unwind_lpad_id;
        emit(c, blr);
    } else {
        MInst bl = minst_make_1(MI_A64_BL, 8u, loc,
            mop_sym(inst->operands[0].u.sym.name, 0, true, false, false));
        bl.is_call  = true;
        bl.aux_id   = inst->unwind_lpad_id;
        emit(c, bl);
    }
    a64_page_cache_clear(c);

    if (stack_bytes > 0u) {
        emit(c, minst_make_1(MI_CALL_ADJ_UP, 8u, loc, mop_imm((int64_t)stack_bytes)));
    }

    /* 4. Capture return value(s). */
    uint32_t rc = pir_inst_result_count(inst);
    if (rc > 0u &&
        !(rc == 1u && ret_ty.kind == PIR_TYPE_SCALAR && ret_ty.u.scalar == PIR_SCALAR_VOID)) {
        uint32_t gp_i = 0u, fp_i = 0u;
        for (uint32_t k = 0u; k < rc; ++k) {
            PirValueId rvid = pir_inst_result(inst, k);
            PirType rt = (rvid != PIR_INVALID_ID)
                       ? c->fn->values.data[rvid].type
                       : (csig.callee_sig ? pir_sig_ret_type(csig.callee_sig, k)
                          : (csig.callee_fn ? pir_fn_ret_type(csig.callee_fn, k) : ret_ty));
            MPReg rreg = (pir_type_rclass(rt) == MREG_CLASS_FP) ? A64_FP(fp_i++) : A64_GP(gp_i++);
            if (rvid == PIR_INVALID_ID) continue;
            MVReg dst = c->val_vreg[rvid];
            emit(c, minst_make_2(MI_COPY, pir_type_vreg_bytes(rt), loc,
                mop_vreg_def(dst), mop_preg_use(rreg)));
        }
    }

    free(arg_tys);
    free(arg_aligns);
    free(alocs);
    free(avregs);
}

/* =========================================================================
 * Integer Floor/Ceil Idiom Matchers (fcvtms / fcvtps) & External Tail-Calls
 * ========================================================================= */

/* Match `cmp` comparing `x` (f32/f64) against `fi = sitofp(i)` where `i = fptosi(x)`
 * (no trap/sat flags, i32/i64). Sets `*out_is_ceil` = false for `x < fi` (floor)
 * and true for `x > fi` (ceil). Exact bit-for-bit C semantics for all in-range inputs! */
static bool a64_match_fptosi_sitofp_fcmp(const PirFunction *fn, const uint32_t *val_uses,
                                         const bool *inst_fused, const bool *is_fusion_root,
                                         bool check_fused, PirBlockId bid,
                                         const PirInst *fcmp_i, PirValueId expected_i,
                                         bool want_neg_sense,
                                         bool *out_is_ceil, PirOperand *out_x,
                                         PirType *out_x_ty,
                                         PirInstId *out_fptosi_id, PirInstId *out_sitofp_id) {
    if (fcmp_i->ty.kind != PIR_TYPE_SCALAR || fcmp_i->operand_count != 2u) return false;
    if (fcmp_i->ty.u.scalar != PIR_SCALAR_F32 && fcmp_i->ty.u.scalar != PIR_SCALAR_F64) return false;
    /* Determine comparison direction:
     *   floor (`x < fi`): OLT(x, fi) or OGT(fi, x); negated: OGE(x, fi) or OLE(fi, x)
     *   ceil  (`x > fi`): OGT(x, fi) or OLT(fi, x); negated: OLE(x, fi) or OGE(fi, x) */
    bool is_lt_op = (!want_neg_sense && fcmp_i->op == PIR_OP_FCMP_OLT) ||
                    ( want_neg_sense && fcmp_i->op == PIR_OP_FCMP_OGE);
    bool is_gt_op = (!want_neg_sense && fcmp_i->op == PIR_OP_FCMP_OGT) ||
                    ( want_neg_sense && fcmp_i->op == PIR_OP_FCMP_OLE);
    if (!is_lt_op && !is_gt_op) return false;

    for (int fi_side = 0; fi_side < 2; ++fi_side) {
        const PirOperand *fi_op = &fcmp_i->operands[fi_side];
        const PirOperand *x_op  = &fcmp_i->operands[1 - fi_side];
        if (fi_op->kind != PIR_OPER_VAL || fi_op->u.val >= fn->values.len) continue;
        PirValueId fiv = fi_op->u.val;
        if (val_uses[fiv] != 1u) continue;
        const PirValueDef *fivd = &fn->values.data[fiv];
        if (fivd->def_inst == PIR_INVALID_ID || fivd->def_block != bid) continue;
        if (check_fused ? !inst_fused[fivd->def_inst]
                        : (inst_fused[fivd->def_inst] ||
                           (is_fusion_root && is_fusion_root[fivd->def_inst]))) {
            continue;
        }
        const PirInst *sito = &fn->insts.data[fivd->def_inst];
        if (sito->op != PIR_OP_SITOFP || sito->operand_count != 1u ||
            !pir_type_eq(sito->ty, fcmp_i->ty) ||
            sito->operands[0].kind != PIR_OPER_VAL ||
            sito->operands[0].u.val != expected_i) {
            continue;
        }
        if (expected_i >= fn->values.len) continue;
        const PirValueDef *ivd = &fn->values.data[expected_i];
        if (ivd->def_inst == PIR_INVALID_ID || ivd->def_block != bid) continue;
        const PirInst *fpto = &fn->insts.data[ivd->def_inst];
        if (fpto->op != PIR_OP_FPTOSI || fpto->operand_count != 1u ||
            (fpto->flags & (PIR_FLAG_TRAP | PIR_FLAG_UNSAFE)) != 0u ||
            pir_isel_fptoi_mode(fpto->flags) == PIR_FPTOI_SAT ||
            fpto->ty.kind != PIR_TYPE_SCALAR ||
            (fpto->ty.u.scalar != PIR_SCALAR_I32 && fpto->ty.u.scalar != PIR_SCALAR_I64) ||
            !pir_type_eq(fpto->operands[0].type, fcmp_i->ty)) {
            continue;
        }
        /* Verify fpto->operands[0] matches x_op. */
        if (fpto->operands[0].kind != x_op->kind) continue;
        if (x_op->kind == PIR_OPER_VAL && fpto->operands[0].u.val != x_op->u.val) continue;
        if (x_op->kind != PIR_OPER_VAL) continue;

        /* fi_side == 1: op(x, fi) -> is_lt_op means x < fi (floor), is_gt_op means x > fi (ceil).
         * fi_side == 0: op(fi, x) -> is_gt_op means fi > x (floor), is_lt_op means fi < x (ceil). */
        bool is_ceil = (fi_side == 1) ? is_gt_op : is_lt_op;
        *out_is_ceil   = is_ceil;
        *out_x         = *x_op;
        *out_x_ty      = fcmp_i->ty;
        *out_fptosi_id = ivd->def_inst;
        *out_sitofp_id = fivd->def_inst;
        return true;
    }
    return false;
}

/* Match `select(fcmp(x, (float)i), i -/+ 1, i)` or swapped arms -> single `fcvtms`/`fcvtps`. */
static bool try_match_int_floor_ceil_select(const PirFunction *fn, const uint32_t *val_uses,
                                            const bool *inst_fused, const bool *is_fusion_root,
                                            bool check_fused, PirBlockId bid,
                                            const PirInst *sel,
                                            uint32_t *out_rmode, PirOperand *out_x,
                                            PirType *out_x_ty,
                                            PirInstId fids[4], uint32_t *out_nf) {
    if (sel->op != PIR_OP_SELECT || sel->operand_count != 3u ||
        sel->ty.kind != PIR_TYPE_SCALAR ||
        (sel->ty.u.scalar != PIR_SCALAR_I32 && sel->ty.u.scalar != PIR_SCALAR_I64)) {
        return false;
    }
    if (sel->operands[0].kind != PIR_OPER_VAL || sel->operands[0].u.val >= fn->values.len) return false;
    PirValueId cv = sel->operands[0].u.val;
    if (val_uses[cv] != 1u) return false;
    const PirValueDef *cvd = &fn->values.data[cv];
    if (cvd->def_inst == PIR_INVALID_ID || cvd->def_block != bid) return false;
    if (check_fused ? !inst_fused[cvd->def_inst]
                    : (inst_fused[cvd->def_inst] ||
                       (is_fusion_root && is_fusion_root[cvd->def_inst]))) {
        return false;
    }
    const PirInst *ci = &fn->insts.data[cvd->def_inst];
    uint64_t mask = (sel->ty.u.scalar == PIR_SCALAR_I64) ? UINT64_MAX : 0xFFFFFFFFULL;

    for (int adj_arm = 1; adj_arm <= 2; ++adj_arm) {
        int raw_arm = 3 - adj_arm;
        if (sel->operands[raw_arm].kind != PIR_OPER_VAL ||
            sel->operands[adj_arm].kind != PIR_OPER_VAL) continue;
        PirValueId iv   = sel->operands[raw_arm].u.val;
        PirValueId adjv = sel->operands[adj_arm].u.val;
        if (iv >= fn->values.len || adjv >= fn->values.len || val_uses[adjv] != 1u) continue;
        const PirValueDef *avd = &fn->values.data[adjv];
        if (avd->def_inst == PIR_INVALID_ID || avd->def_block != bid) continue;
        if (check_fused ? !inst_fused[avd->def_inst]
                        : (inst_fused[avd->def_inst] ||
                           (is_fusion_root && is_fusion_root[avd->def_inst]))) {
            continue;
        }
        const PirInst *adji = &fn->insts.data[avd->def_inst];
        if ((adji->op != PIR_OP_ADD && adji->op != PIR_OP_SUB) ||
            (adji->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u ||
            !pir_type_eq(adji->ty, sel->ty)) {
            continue;
        }
        bool adj_is_inc = false;
        bool adj_ok     = false;
        uint64_t kc = 0u;
        if (adji->op == PIR_OP_SUB && adji->operands[0].kind == PIR_OPER_VAL &&
            adji->operands[0].u.val == iv && eval_const_int_op(fn, &adji->operands[1], &kc)) {
            if ((kc & mask) == 1u) { adj_is_inc = false; adj_ok = true; }
            else if ((kc & mask) == mask) { adj_is_inc = true; adj_ok = true; }
        } else if (adji->op == PIR_OP_ADD) {
            for (int s = 0; s < 2 && !adj_ok; ++s) {
                if (adji->operands[s].kind == PIR_OPER_VAL && adji->operands[s].u.val == iv &&
                    eval_const_int_op(fn, &adji->operands[1 - s], &kc)) {
                    if ((kc & mask) == 1u) { adj_is_inc = true; adj_ok = true; }
                    else if ((kc & mask) == mask) { adj_is_inc = false; adj_ok = true; }
                }
            }
        }
        if (!adj_ok) continue;

        bool is_ceil = false;
        PirOperand x_op;
        PirType x_ty;
        PirInstId fptosi_id = PIR_INVALID_ID, sitofp_id = PIR_INVALID_ID;
        /* adj_arm == 1: select(cond, i+-1, i) -> normal sense; adj_arm == 2 -> negated sense. */
        if (!a64_match_fptosi_sitofp_fcmp(fn, val_uses, inst_fused, is_fusion_root,
                                          check_fused, bid, ci, iv, adj_arm == 2,
                                          &is_ceil, &x_op, &x_ty, &fptosi_id, &sitofp_id)) {
            continue;
        }
        if (is_ceil != adj_is_inc) continue;
        /* Only fuse fptosi if all 3 uses of `i` are inside this pattern (sitofp, adj, sel). */
        uint32_t nf = 0u;
        fids[nf++] = cvd->def_inst;
        fids[nf++] = avd->def_inst;
        fids[nf++] = sitofp_id;
        if (val_uses[iv] == 3u) {
            if (check_fused ? !inst_fused[fptosi_id]
                            : (inst_fused[fptosi_id] ||
                               (is_fusion_root && is_fusion_root[fptosi_id]))) {
                continue;
            }
            fids[nf++] = fptosi_id;
        }
        *out_rmode = is_ceil ? 2u : 1u;
        *out_x     = x_op;
        *out_x_ty  = x_ty;
        *out_nf    = nf;
        return true;
    }
    return false;
}

/* Match `sub(i, zext(x < (float)i))` -> `fcvtms`, or `add(i, zext(x > (float)i))` -> `fcvtps`. */
static bool try_match_int_floor_ceil_addsub(const PirFunction *fn, const uint32_t *val_uses,
                                            const bool *inst_fused, const bool *is_fusion_root,
                                            bool check_fused, PirBlockId bid,
                                            const PirInst *as_ins,
                                            uint32_t *out_rmode, PirOperand *out_x,
                                            PirType *out_x_ty,
                                            PirInstId fids[4], uint32_t *out_nf) {
    if ((as_ins->op != PIR_OP_ADD && as_ins->op != PIR_OP_SUB) ||
        as_ins->operand_count != 2u || as_ins->ty.kind != PIR_TYPE_SCALAR ||
        (as_ins->ty.u.scalar != PIR_SCALAR_I32 && as_ins->ty.u.scalar != PIR_SCALAR_I64) ||
        (as_ins->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) {
        return false;
    }
    bool want_ceil = (as_ins->op == PIR_OP_ADD);
    int max_side = (as_ins->op == PIR_OP_ADD) ? 2 : 1;
    for (int s = 0; s < max_side; ++s) {
        int z_side = (s == 0) ? 1 : 0;
        int i_side = 1 - z_side;
        if (as_ins->operands[i_side].kind != PIR_OPER_VAL ||
            as_ins->operands[z_side].kind != PIR_OPER_VAL) continue;
        PirValueId iv = as_ins->operands[i_side].u.val;
        PirValueId zv = as_ins->operands[z_side].u.val;
        if (iv >= fn->values.len || zv >= fn->values.len || val_uses[zv] != 1u) continue;
        const PirValueDef *zvd = &fn->values.data[zv];
        if (zvd->def_inst == PIR_INVALID_ID || zvd->def_block != bid) continue;
        if (check_fused ? !inst_fused[zvd->def_inst]
                        : (inst_fused[zvd->def_inst] ||
                           (is_fusion_root && is_fusion_root[zvd->def_inst]))) {
            continue;
        }
        const PirInst *zi = &fn->insts.data[zvd->def_inst];
        if (zi->op != PIR_OP_ZEXT || zi->operand_count != 1u ||
            zi->operands[0].kind != PIR_OPER_VAL || zi->operands[0].u.val >= fn->values.len) {
            continue;
        }
        PirValueId cv = zi->operands[0].u.val;
        if (val_uses[cv] != 1u) continue;
        const PirValueDef *cvd = &fn->values.data[cv];
        if (cvd->def_inst == PIR_INVALID_ID || cvd->def_block != bid) continue;
        if (check_fused ? !inst_fused[cvd->def_inst]
                        : (inst_fused[cvd->def_inst] ||
                           (is_fusion_root && is_fusion_root[cvd->def_inst]))) {
            continue;
        }
        const PirInst *ci = &fn->insts.data[cvd->def_inst];
        bool is_ceil = false;
        PirOperand x_op;
        PirType x_ty;
        PirInstId fptosi_id = PIR_INVALID_ID, sitofp_id = PIR_INVALID_ID;
        if (!a64_match_fptosi_sitofp_fcmp(fn, val_uses, inst_fused, is_fusion_root,
                                          check_fused, bid, ci, iv, false,
                                          &is_ceil, &x_op, &x_ty, &fptosi_id, &sitofp_id)) {
            continue;
        }
        if (is_ceil != want_ceil) continue;
        uint32_t nf = 0u;
        fids[nf++] = zvd->def_inst;
        fids[nf++] = cvd->def_inst;
        fids[nf++] = sitofp_id;
        if (val_uses[iv] == 2u) {
            if (check_fused ? !inst_fused[fptosi_id]
                            : (inst_fused[fptosi_id] ||
                               (is_fusion_root && is_fusion_root[fptosi_id]))) {
                continue;
            }
            fids[nf++] = fptosi_id;
        }
        *out_rmode = is_ceil ? 2u : 1u;
        *out_x     = x_op;
        *out_x_ty  = x_ty;
        *out_nf    = nf;
        return true;
    }
    return false;
}

static bool a64_call_is_inlined_builtin(const PirModule *mod, const PirFunction *fn,
                                        const PirInst *inst) {
    if (inst->op != PIR_OP_CALL || inst->operand_count < 1u ||
        inst->operands[0].kind != PIR_OPER_SYM || !inst->operands[0].u.sym.is_func ||
        inst->operands[0].u.sym.offset != 0 || !inst->operands[0].u.sym.name) {
        return false;
    }
    if (ti3_host_libcall(inst->operands[0].u.sym.name) != NULL) return true;
    if (inst->sig_id != PIR_INVALID_ID || inst->operands[0].u.sym.id >= mod->funcs.len) {
        return false;
    }
    const PirFunction *callee = &mod->funcs.data[inst->operands[0].u.sym.id];
    if (callee->is_defined || callee->cc != PIR_CC_C || callee->is_variadic || !callee->name) {
        return false;
    }
    if (inst->operand_count == 2u && inst->results[0] != PIR_INVALID_ID &&
        inst->results[1] == PIR_INVALID_ID && callee->param_count == 1u &&
        pir_fn_ret_count(callee) == 1u) {
        if (strcmp(callee->name, "abs") == 0 &&
            pir_type_eq(callee->ret_type, pir_type_scalar(PIR_SCALAR_I32)) &&
            pir_type_eq(callee->params[0].type, pir_type_scalar(PIR_SCALAR_I32))) {
            return true;
        }
        if ((strcmp(callee->name, "labs") == 0 || strcmp(callee->name, "llabs") == 0) &&
            pir_type_eq(callee->ret_type, pir_type_scalar(PIR_SCALAR_I64)) &&
            pir_type_eq(callee->params[0].type, pir_type_scalar(PIR_SCALAR_I64))) {
            return true;
        }
    }
    if (inst->operand_count == 4u && inst->results[1] == PIR_INVALID_ID &&
        callee->cabi_ret.kind == PIR_CABI_RET_NONE &&
        callee->param_count == 3u && pir_fn_ret_count(callee) == 1u) {
        PirType ptr_ty = pir_type_scalar(PIR_SCALAR_PTR);
        PirType i64_ty = pir_type_scalar(PIR_SCALAR_I64);
        PirType i32_ty = pir_type_scalar(PIR_SCALAR_I32);
        uint64_t nbytes = 0u;
        if (pir_type_eq(callee->ret_type, ptr_ty) &&
            pir_type_eq(callee->params[0].type, ptr_ty) &&
            pir_type_eq(callee->params[2].type, i64_ty) &&
            eval_const_int_op(fn, &inst->operands[3], &nbytes)) {
            if (strcmp(callee->name, "memcpy") == 0 &&
                pir_type_eq(callee->params[1].type, ptr_ty) && nbytes <= 256u) {
                return true;
            }
            if (strcmp(callee->name, "memmove") == 0 &&
                pir_type_eq(callee->params[1].type, ptr_ty) && nbytes <= 128u) {
                return true;
            }
            uint64_t fill_v = 0u;
            if (strcmp(callee->name, "memset") == 0 && nbytes <= 256u &&
                pir_type_eq(callee->params[1].type, i32_ty) &&
                eval_const_int_op(fn, &inst->operands[2], &fill_v)) {
                return true;
            }
        }
    }
    return false;
}

static bool a64_sym_is_weak_alias(const PirModule *mod, const char *name) {
    if (!name) return false;
    for (uint32_t i = 0u; i < mod->aliases.len; ++i) {
        const PirAlias *al = &mod->aliases.data[i];
        if (al->linkage == PIR_LINK_WEAK && al->name && strcmp(al->name, name) == 0) {
            return true;
        }
    }
    return false;
}

static bool a64_fn_can_sib_tailcall(const PirModule *mod, const PirFunction *fn) {
    if (!fn || !fn->is_defined || fn->naked_asm != NULL) return false;
    if ((fn->attrs & (PIR_FATTR_NAKED | PIR_FATTR_RETURNS_TWICE)) != 0u) return false;
    if (fn->is_variadic || fn->cabi_ret.kind != PIR_CABI_RET_NONE) return false;
    if (fn->cc != PIR_CC_C && fn->cc != PIR_CC_INTERNAL) return false;
    uint32_t fn_rc = pir_fn_ret_count(fn);
    if (fn_rc > 8u) return false;
    if (fn_rc == 1u && (fn->attrs & (PIR_FATTR_RET_SIGNEXT | PIR_FATTR_RET_ZEROEXT)) != 0u) {
        return false;
    }
    bool has_any_alloca = false;
    bool has_cand_call  = false;
    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirOpcode op = fn->insts.data[blk->insts.data[j]].op;
            if (op == PIR_OP_CALL) has_cand_call = true;
            if (op == PIR_OP_ALLOCA_PTR) has_any_alloca = true;
            if (op == PIR_OP_ALLOCA_DYN || op == PIR_OP_STACKSAVE ||
                op == PIR_OP_STACKRESTORE || op == PIR_OP_VA_START) {
                return false;
            }
        }
    }
    if (!has_cand_call) return false;
    if (pir_fn_has_returns_twice(mod, fn)) return false;
    if (has_any_alloca) {
        bool *non_esc = pir_fn_find_nonescaping_allocas(mod, fn, true, NULL, NULL, NULL);
        bool has_esc = false;
        for (uint32_t b = 0u; b < fn->blocks.len && !has_esc; ++b) {
            const PirBlock *blk = &fn->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                PirInstId iid = blk->insts.data[j];
                if (fn->insts.data[iid].op == PIR_OP_ALLOCA_PTR && !non_esc[iid]) {
                    has_esc = true;
                    break;
                }
            }
        }
        free(non_esc);
        if (has_esc) return false;
    }
    return true;
}

static bool a64_try_match_sib_tailcall_block(const ISelCtx *c, const PirBlock *blk,
                                             uint32_t *out_call_pos, uint32_t *out_ret_pos) {
    const PirFunction *fn = c->fn;
    const PirModule *mod  = c->mod;
    if (!c->fn_can_sib_tailcall || blk->insts.len < 2u) return false;
    uint32_t ret_pos = blk->insts.len - 1u;
    const PirInst *ret = &fn->insts.data[blk->insts.data[ret_pos]];
    if (ret->op != PIR_OP_RET) return false;

    /* Find the last non-debug/non-copy instruction before `ret`. */
    uint32_t call_pos = ret_pos;
    while (call_pos > 0u) {
        PirInstId pi = blk->insts.data[call_pos - 1u];
        PirOpcode op = fn->insts.data[pi].op;
        if (op == PIR_OP_DBG_VALUE || op == PIR_OP_DBG_DECLARE || op == PIR_OP_COPY) {
            call_pos--;
            continue;
        }
        break;
    }
    if (call_pos == 0u) return false;
    call_pos--;

    PirInstId call_iid = blk->insts.data[call_pos];
    const PirInst *call = &fn->insts.data[call_iid];
    if (call->op != PIR_OP_CALL || call->unwind_lpad_id != 0u ||
        (call->flags & ~(uint32_t)PIR_FLAG_NOUNWIND) != 0u ||
        pir_call_is_returns_twice(mod, call)) {
        return false;
    }
    if (call->operand_count < 1u || call->operands[0].kind != PIR_OPER_SYM ||
        !call->operands[0].u.sym.is_func || call->operands[0].u.sym.offset != 0 ||
        !call->operands[0].u.sym.name) {
        return false;
    }
    if (a64_call_is_inlined_builtin(mod, fn, call)) return false;
    if (a64_sym_is_weak_alias(mod, call->operands[0].u.sym.name)) return false;
    if (call->operands[0].u.sym.id < mod->funcs.len) {
        const PirFunction *cfn = &mod->funcs.data[call->operands[0].u.sym.id];
        if (cfn->is_weak_extern) return false;
        if (cfn->cc != PIR_CC_C && cfn->cc != PIR_CC_INTERNAL) return false;
    }

    PirCallSigInfo csig;
    pir_isel_collect_call_sig(mod, call, &csig);
    if (csig.is_variadic || csig.cabi_ret.kind != PIR_CABI_RET_NONE) return false;
    if (csig.callee_sig && csig.callee_sig->cc != PIR_CC_C &&
        csig.callee_sig->cc != PIR_CC_INTERNAL) {
        return false;
    }

    /* Every intervening COPY must be a single-use pass-through to `ret`. */
    for (uint32_t m = call_pos + 1u; m < ret_pos; ++m) {
        const PirInst *mi = &fn->insts.data[blk->insts.data[m]];
        if (mi->op == PIR_OP_COPY) {
            if (mi->results[0] == PIR_INVALID_ID || mi->results[0] >= fn->values.len ||
                c->val_uses[mi->results[0]] != 1u || mi->operands[0].kind != PIR_OPER_VAL) {
                return false;
            }
        }
    }

    /* Check exact return value match. */
    uint32_t fn_rc = pir_fn_ret_count(fn);
    if (fn_rc == 0u) {
        if (ret->operand_count != 0u) return false;
        /* Ignore unused return values of non-void callee (x0/v0 are caller-saved on AAPCS64). */
        uint32_t crc = pir_inst_result_count(call);
        for (uint32_t r = 0u; r < crc; ++r) {
            PirValueId rv = pir_inst_result(call, r);
            if (rv != PIR_INVALID_ID && rv < fn->values.len && c->val_uses[rv] != 0u) {
                return false;
            }
        }
    } else {
        uint32_t crc = pir_inst_result_count(call);
        if (ret->operand_count != fn_rc || crc != fn_rc) return false;
        for (uint32_t r = 0u; r < fn_rc; ++r) {
            if (ret->operands[r].kind != PIR_OPER_VAL || ret->operands[r].u.val >= fn->values.len) {
                return false;
            }
            PirValueId rv = ret->operands[r].u.val;
            for (int depth = 0; depth < 4; ++depth) {
                PirInstId di = fn->values.data[rv].def_inst;
                if (di != PIR_INVALID_ID && fn->insts.data[di].op == PIR_OP_COPY &&
                    fn->insts.data[di].operands[0].kind == PIR_OPER_VAL &&
                    fn->insts.data[di].operands[0].u.val < fn->values.len) {
                    rv = fn->insts.data[di].operands[0].u.val;
                } else {
                    break;
                }
            }
            PirValueId crv = pir_inst_result(call, r);
            if (crv == PIR_INVALID_ID || rv != crv) return false;
            if (!pir_type_eq(pir_fn_ret_type(fn, r), fn->values.data[crv].type)) return false;
        }
    }

    /* Verify all outgoing arguments fit in registers (0 outgoing stack bytes). */
    uint32_t nargs = call->operand_count - 1u;
    if (nargs > 0u) {
        PirType  *arg_tys    = (PirType *)calloc(nargs, sizeof(PirType));
        uint32_t *arg_aligns = (uint32_t *)calloc(nargs, sizeof(uint32_t));
        bool     *arg_fstk   = (bool *)calloc(nargs, sizeof(bool));
        ArgLoc   *alocs      = (ArgLoc *)calloc(nargs, sizeof(ArgLoc));
        if (!arg_tys || !arg_aligns || !arg_fstk || !alocs) abort();
        for (uint32_t k = 0u; k < nargs; ++k) {
            const PirOperand *op = &call->operands[1u + k];
            arg_tys[k] = op->type;
            if (csig.params && k < csig.param_count) {
                arg_aligns[k] = csig.params[k].abi_stack_align;
                arg_fstk[k]   = csig.params[k].abi_force_stack;
            }
            if (op->call_stack_align > arg_aligns[k]) arg_aligns[k] = op->call_stack_align;
            if (op->call_force_stack) arg_fstk[k] = true;
        }
        uint64_t out_stack = 0u;
        plan_call_args(c->target, arg_tys, arg_aligns, arg_fstk, nargs, false, nargs,
                       alocs, &out_stack, NULL, NULL);
        free(arg_tys);
        free(arg_aligns);
        free(arg_fstk);
        free(alocs);
        if (out_stack != 0u) return false;
    }

    *out_call_pos = call_pos;
    *out_ret_pos  = ret_pos;
    return true;
}

static void emit_sib_tailcall(ISelCtx *c, const PirInst *inst, uint32_t loc) {
    uint32_t nargs = (inst->operand_count > 1u) ? (inst->operand_count - 1u) : 0u;
    if (nargs > 0u) {
        PirCallSigInfo csig;
        pir_isel_collect_call_sig(c->mod, inst, &csig);
        PirType  *arg_tys    = (PirType *)calloc(nargs, sizeof(PirType));
        uint32_t *arg_aligns = (uint32_t *)calloc(nargs, sizeof(uint32_t));
        bool     *arg_fstk   = (bool *)calloc(nargs, sizeof(bool));
        ArgLoc   *alocs      = (ArgLoc *)calloc(nargs, sizeof(ArgLoc));
        MVReg    *avregs     = (MVReg *)calloc(nargs, sizeof(MVReg));
        if (!arg_tys || !arg_aligns || !arg_fstk || !alocs || !avregs) abort();

        for (uint32_t k = 0u; k < nargs; ++k) {
            const PirOperand *op = &inst->operands[1u + k];
            arg_tys[k] = op->type;
            if (csig.params && k < csig.param_count) {
                arg_aligns[k] = csig.params[k].abi_stack_align;
                arg_fstk[k]   = csig.params[k].abi_force_stack;
            }
            if (op->call_stack_align > arg_aligns[k]) arg_aligns[k] = op->call_stack_align;
            if (op->call_force_stack) arg_fstk[k] = true;
        }
        uint64_t out_stack = 0u;
        plan_call_args(c->target, arg_tys, arg_aligns, arg_fstk, nargs, false, nargs,
                       alocs, &out_stack, NULL, NULL);
        free(arg_fstk);

        for (uint32_t k = 0u; k < nargs; ++k) {
            MVReg v = mat_op(c, &inst->operands[1u + k], loc);
            if (alocs[k].is_reg && csig.params && k < csig.param_count &&
                arg_tys[k].kind == PIR_TYPE_SCALAR &&
                (arg_tys[k].u.scalar == PIR_SCALAR_I8 || arg_tys[k].u.scalar == PIR_SCALAR_I16)) {
                uint32_t pa = csig.params[k].attrs;
                if ((pa & (PIR_PATTR_SIGNEXT | PIR_PATTR_ZEROEXT)) != 0u) {
                    v = normalize_int(c, v, arg_tys[k], (pa & PIR_PATTR_SIGNEXT) != 0u, loc);
                }
            }
            avregs[k] = v;
        }
        for (uint32_t k = 0u; k < nargs; ++k) {
            if (!alocs[k].is_reg) continue;
            emit(c, minst_make_2(MI_COPY, pir_type_vreg_bytes(arg_tys[k]), loc,
                mop_preg_def(alocs[k].preg), mop_vreg_use(avregs[k])));
        }
        free(arg_tys);
        free(arg_aligns);
        free(alocs);
        free(avregs);
    }
    MInst tb = minst_make_1(MI_A64_TAIL_B, 8u, loc,
        mop_sym(inst->operands[0].u.sym.name, 0, true, false, false));
    tb.is_call = true;
    emit(c, tb);
}

/* =========================================================================
 * Addressing Mode Matcher (ptr_add + load/store fusion)
 * ========================================================================= */

/* Evaluate PIR_OP_PTR_ADD immediate offset with PIR ptr_add.i32 sign-extension semantics. */
static int64_t eval_ptr_add_imm(const PirInst *pa) {
    return pir_isel_eval_ptr_add_imm(pa);
}

typedef struct {
    const ISelCtx *c;
    uint8_t        width;
} A64PtrChainCtx;

static bool a64_ptr_stop_slot(PirValueId v, void *user) {
    const A64PtrChainCtx *ac = (const A64PtrChainCtx *)user;
    return ac->c->val_slot_id[v] != UINT32_MAX;
}

static bool a64_ptr_disp_fits(int64_t off, void *user) {
    const A64PtrChainCtx *ac = (const A64PtrChainCtx *)user;
    uint8_t width = ac->width;
    return (off >= -256 && off <= 255) ||
           (off >= 0 && width > 0u && (off % (int64_t)width) == 0 && (off / (int64_t)width) <= 4095);
}

static bool a64_ptr_disp_fits_high(int64_t off, uint8_t width) {
    if (off < 4096 || off > 0xFFFFFF) return false;
    int64_t lo = off & 0xFFF;
    return (lo <= 255) || (width > 0u && (lo % (int64_t)width) == 0);
}

static bool a64_match_scale_const(const PirFunction *fn, const PirInst *ins, uint8_t width,
                                  PirValueId *out_idx, uint8_t *out_sh) {
    if (ins->op == PIR_OP_SHL && (ins->flags & PIR_FLAG_TRAP) == 0u &&
        ins->operand_count == 2u && ins->operands[0].kind == PIR_OPER_VAL &&
        ins->operands[1].kind == PIR_OPER_IMM_INT) {
        uint64_t sh = pir_isel_eval_imm_u64(&ins->operands[1]);
        if (sh == 0u || (sh < 64u && width > 1u && ((uint64_t)1u << sh) == (uint64_t)width)) {
            *out_idx = ins->operands[0].u.val;
            *out_sh  = (uint8_t)sh;
            return true;
        }
    }
    if (ins->op == PIR_OP_MUL && (ins->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) == 0u &&
        ins->operand_count == 2u && width > 1u && (width & (width - 1u)) == 0u) {
        uint8_t log2_w = 0u;
        for (uint8_t t = width; t > 1u; t >>= 1u) log2_w++;
        for (int side = 0; side < 2; ++side) {
            uint64_t kv = 0u;
            if (ins->operands[side].kind == PIR_OPER_VAL &&
                eval_const_int_op(fn, &ins->operands[1 - side], &kv) &&
                kv == (uint64_t)width) {
                *out_idx = ins->operands[side].u.val;
                *out_sh  = log2_w;
                return true;
            }
        }
    }
    return false;
}

static bool try_match_mem_addr(ISelCtx *c, const PirOperand *ptr_op, uint8_t width,
                               MVReg *out_base, int64_t *out_imm,
                               bool *out_has_idx, MVReg *out_idx, uint8_t *out_shift,
                               uint8_t *out_ext_mode, uint32_t loc) {
    *out_has_idx  = false;
    *out_imm      = 0;
    *out_shift    = 0u;
    *out_ext_mode = 0u; /* 0=lsl x, 1=sxtw w, 2=uxtw w */

    if (ptr_op->kind == PIR_OPER_VAL) {
        PirValueId vid = ptr_op->u.val;
        const PirValueDef *vd = &c->fn->values.data[vid];
        if (vd->def_inst != PIR_INVALID_ID &&
            c->fn->insts.data[vd->def_inst].op == PIR_OP_PTR_ADD) {
            const PirInst *pa = &c->fn->insts.data[vd->def_inst];
            /* Constant offset chain fusion: [base, #imm] across dominating blocks!
             * Fold whenever fused OR defined in a different (dominating) block so a
             * preheader ptr_add with non-foldable uses elsewhere doesn't stay live in loops. */
            if (pa->operands[0].kind == PIR_OPER_VAL && pa->operands[1].kind == PIR_OPER_IMM_INT &&
                (c->inst_fused[vd->def_inst] || vd->def_block != c->cur_pir_blk)) {
                A64PtrChainCtx ac = { c, width };
                PirIselConstPtrChain chain;
                pir_isel_trace_const_ptr_chain(c->fn, NULL, NULL, vid,
                                               -256, (int64_t)4095 * (int64_t)(width ? width : 1u),
                                               a64_ptr_stop_slot, a64_ptr_disp_fits, &ac, &chain);
                if (chain.steps > 0u && chain.base_val < c->fn->values.len &&
                    c->val_slot_id[chain.base_val] == UINT32_MAX) {
                    PirInstId bdef = c->fn->values.data[chain.base_val].def_inst;
                    if (bdef == PIR_INVALID_ID || !c->inst_fused[bdef]) {
                        *out_base = c->val_vreg[chain.base_val];
                        *out_imm  = chain.disp;
                        return true;
                    }
                }
                /* Same-block high-offset [4096..16MiB) hoisted page base:
                 * add xPage, xBase, #hi12, lsl #12 (cached per block!) + ldr/str [xPage, #lo12]. */
                if (c->inst_fused[vd->def_inst]) {
                    int64_t acc_off = 0;
                    PirValueId cur_b = vid;
                    uint32_t hsteps = 0u;
                    while (hsteps < 4u && cur_b < c->fn->values.len &&
                           c->val_slot_id[cur_b] == UINT32_MAX) {
                        const PirValueDef *cvd = &c->fn->values.data[cur_b];
                        if (cvd->def_inst == PIR_INVALID_ID || !c->inst_fused[cvd->def_inst]) break;
                        const PirInst *cpa = &c->fn->insts.data[cvd->def_inst];
                        if (cpa->op != PIR_OP_PTR_ADD || cpa->operands[0].kind != PIR_OPER_VAL ||
                            cpa->operands[1].kind != PIR_OPER_IMM_INT) break;
                        acc_off += eval_ptr_add_imm(cpa);
                        cur_b = cpa->operands[0].u.val;
                        hsteps++;
                    }
                    if (hsteps > 0u && cur_b < c->fn->values.len &&
                        c->val_slot_id[cur_b] == UINT32_MAX &&
                        a64_ptr_disp_fits_high(acc_off, width)) {
                        int64_t hi = acc_off & ~(int64_t)0xFFF;
                        int64_t lo = acc_off & 0xFFF;
                        MVReg pv = a64_get_page_base(c, c->val_vreg[cur_b], hi, loc);
                        *out_base = pv;
                        *out_imm  = lo;
                        return true;
                    }
                }
            }
            if (!c->inst_fused[vd->def_inst]) {
                *out_base = mat_op(c, ptr_op, loc);
                return false;
            }
            /* ptr_add.i32 -> [base, wIdx, sxtw (#scale)] */
            if (pa->operands[0].kind == PIR_OPER_VAL && pa->operands[1].kind == PIR_OPER_VAL &&
                pa->ty.kind == PIR_TYPE_SCALAR && pa->ty.u.scalar == PIR_SCALAR_I32) {
                PirValueId idx32 = pa->operands[1].u.val;
                uint8_t sh32_amt = 0u;
                const PirValueDef *ivd = &c->fn->values.data[idx32];
                if (ivd->def_inst != PIR_INVALID_ID && c->inst_fused[ivd->def_inst]) {
                    const PirInst *sh_ins = &c->fn->insts.data[ivd->def_inst];
                    PirValueId inner_v = PIR_INVALID_ID;
                    uint8_t inner_sh = 0u;
                    if (a64_match_scale_const(c->fn, sh_ins, width, &inner_v, &inner_sh)) {
                        PirOperand iop = pir_op_val(inner_v, c->fn->values.data[inner_v].type);
                        if (a64_i32_scale_no_ovf(c->fn, sh_ins, &iop, inner_sh, true)) {
                            idx32    = inner_v;
                            sh32_amt = inner_sh;
                        }
                    }
                }
                *out_base     = c->val_vreg[pa->operands[0].u.val];
                *out_has_idx  = true;
                *out_idx      = c->val_vreg[idx32];
                *out_shift    = sh32_amt;
                *out_ext_mode = 1u; /* sxtw */
                return true;
            }
            /* Scaled/extended register index fusion: [base, idx, lsl/sxtw/uxtw #scale] */
            if (pa->operands[0].kind == PIR_OPER_VAL && pa->operands[1].kind == PIR_OPER_VAL &&
                pa->ty.kind == PIR_TYPE_SCALAR && pa->ty.u.scalar == PIR_SCALAR_I64) {
                PirValueId idx_v = pa->operands[1].u.val;
                uint8_t sh_amt = 0u;
                const PirValueDef *ivd = &c->fn->values.data[idx_v];
                if (ivd->def_inst != PIR_INVALID_ID && c->inst_fused[ivd->def_inst]) {
                    PirValueId inner_v = PIR_INVALID_ID;
                    uint8_t inner_sh = 0u;
                    if (a64_match_scale_const(c->fn, &c->fn->insts.data[ivd->def_inst],
                                              width, &inner_v, &inner_sh)) {
                        sh_amt = inner_sh;
                        idx_v  = inner_v;
                    }
                }
                /* Check if idx_v is a fused sext.i64(i32) or zext.i64(i32/zext-subword),
                 * optionally wrapping a fused 32-bit shl/mul scale! */
                const PirValueDef *svd = &c->fn->values.data[idx_v];
                if (svd->def_inst != PIR_INVALID_ID && c->inst_fused[svd->def_inst]) {
                    const PirInst *exi = &c->fn->insts.data[svd->def_inst];
                    if (exi->op == PIR_OP_SEXT && exi->operand_count == 1u &&
                        exi->operands[0].kind == PIR_OPER_VAL) {
                        PirValueId raw32 = exi->operands[0].u.val;
                        PirType raw_ty = c->fn->values.data[raw32].type;
                        if (raw_ty.kind == PIR_TYPE_SCALAR && raw_ty.u.scalar == PIR_SCALAR_I32) {
                            if (sh_amt == 0u) {
                                const PirValueDef *rvd = &c->fn->values.data[raw32];
                                if (rvd->def_inst != PIR_INVALID_ID && c->inst_fused[rvd->def_inst]) {
                                    const PirInst *sh_ins = &c->fn->insts.data[rvd->def_inst];
                                    PirValueId inner_v = PIR_INVALID_ID;
                                    uint8_t inner_sh = 0u;
                                    if (a64_match_scale_const(c->fn, sh_ins, width, &inner_v, &inner_sh)) {
                                        PirOperand iop = pir_op_val(inner_v, c->fn->values.data[inner_v].type);
                                        if (a64_i32_scale_no_ovf(c->fn, sh_ins, &iop, inner_sh, true)) {
                                            raw32  = inner_v;
                                            sh_amt = inner_sh;
                                        }
                                    }
                                }
                            }
                            *out_base     = c->val_vreg[pa->operands[0].u.val];
                            *out_has_idx  = true;
                            *out_idx      = c->val_vreg[raw32];
                            *out_shift    = sh_amt;
                            *out_ext_mode = 1u; /* sxtw */
                            return true;
                        }
                    } else if (exi->op == PIR_OP_ZEXT && exi->operand_count == 1u &&
                               exi->operands[0].kind == PIR_OPER_VAL) {
                        PirValueId raw_v = exi->operands[0].u.val;
                        PirType raw_ty = c->fn->values.data[raw_v].type;
                        if (raw_ty.kind == PIR_TYPE_SCALAR &&
                            (raw_ty.u.scalar == PIR_SCALAR_I32 ||
                             ((raw_ty.u.scalar == PIR_SCALAR_I8 || raw_ty.u.scalar == PIR_SCALAR_I16) &&
                              is_already_zext_subword(c->fn, &exi->operands[0], raw_ty)))) {
                            if (sh_amt == 0u && raw_ty.u.scalar == PIR_SCALAR_I32) {
                                const PirValueDef *rvd = &c->fn->values.data[raw_v];
                                if (rvd->def_inst != PIR_INVALID_ID && c->inst_fused[rvd->def_inst]) {
                                    const PirInst *sh_ins = &c->fn->insts.data[rvd->def_inst];
                                    PirValueId inner_v = PIR_INVALID_ID;
                                    uint8_t inner_sh = 0u;
                                    if (a64_match_scale_const(c->fn, sh_ins, width, &inner_v, &inner_sh)) {
                                        PirOperand iop = pir_op_val(inner_v, c->fn->values.data[inner_v].type);
                                        if (a64_i32_scale_no_ovf(c->fn, sh_ins, &iop, inner_sh, false)) {
                                            raw_v  = inner_v;
                                            sh_amt = inner_sh;
                                        }
                                    }
                                }
                            }
                            *out_base     = c->val_vreg[pa->operands[0].u.val];
                            *out_has_idx  = true;
                            *out_idx      = c->val_vreg[raw_v];
                            *out_shift    = sh_amt;
                            *out_ext_mode = 2u; /* uxtw */
                            return true;
                        }
                    }
                }
                *out_base     = c->val_vreg[pa->operands[0].u.val];
                *out_has_idx  = true;
                *out_idx      = c->val_vreg[idx_v];
                *out_shift    = sh_amt;
                *out_ext_mode = 0u; /* lsl */
                return true;
            }
        }
    }
    *out_base = mat_op(c, ptr_op, loc);
    return false;
}

/* =========================================================================
 * Instruction Selection for Every LIR Opcode (Exhaustive Switch)
 * ========================================================================= */

static bool isel_inst(ISelCtx *c, PirInstId iid, PirBlockId cur_pir_blk) {
    if (c->inst_fused[iid]) return true;
    const PirInst *inst = &c->fn->insts.data[iid];
    if (inst->op != PIR_OP_SELECT && inst->op != PIR_OP_BR) {
        c->last_flags_cmp_id = PIR_INVALID_ID;
    }
    uint32_t loc = inst->loc_idx;
    MVReg dst0 = (inst->results[0] != PIR_INVALID_ID) ? c->val_vreg[inst->results[0]] : MVREG_NONE;
    MVReg dst1 = (inst->results[1] != PIR_INVALID_ID) ? c->val_vreg[inst->results[1]] : MVREG_NONE;

    switch (inst->op) {
        case PIR_OP_CONST: {
            const PirOperand *op = &inst->operands[0];
            if (op->kind == PIR_OPER_SYM) {
                emit_sym_addr(c, dst0, op->u.sym.name, op->u.sym.offset, loc);
            } else if (op->kind == PIR_OPER_IMM_INT) {
                emit_imm_gp(c, dst0, pir_isel_eval_imm_u64(op), pir_type_vreg_bytes(inst->ty), loc);
            } else if (op->kind == PIR_OPER_IMM_FLOAT) {
                uint8_t w = pir_type_vreg_bytes(inst->ty);
                emit_imm_fp(c, dst0, op->u.imm_float.bits, w, loc);
            } else {
                MVReg s = mat_op(c, op, loc);
                emit(c, minst_make_2(MI_COPY, pir_type_vreg_bytes(inst->ty), loc,
                    mop_vreg_def(dst0), mop_vreg_use(s)));
            }
            return true;
        }

        case PIR_OP_COPY: {
            MVReg s = mat_op(c, &inst->operands[0], loc);
            emit(c, minst_make_2(MI_COPY, pir_type_vreg_bytes(inst->ty), loc,
                mop_vreg_def(dst0), mop_vreg_use(s)));
            return true;
        }

        case PIR_OP_ADDR:
            emit_sym_addr(c, dst0, inst->operands[0].u.sym.name, inst->operands[0].u.sym.offset, loc);
            return true;

        case PIR_OP_ADD:
        case PIR_OP_SUB:
        case PIR_OP_MUL: {
            if (inst->ty.kind == PIR_TYPE_VECTOR) {
                PirVecType vt = inst->ty.u.vec;
                MVecArr arr = pir_isel_vec_to_arr(vt);
                uint8_t vb  = (uint8_t)(pir_vec_bits(vt) / 8u);
                if (inst->op == PIR_OP_ADD && vt == PIR_VEC_V8I16 &&
                    (inst->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) == 0u) {
                    PirInstId sel_id = PIR_INVALID_ID, cmp_id = PIR_INVALID_ID, neg_id = PIR_INVALID_ID;
                    PirInstId sub_id = PIR_INVALID_ID, za_id = PIR_INVALID_ID, zb_id = PIR_INVALID_ID;
                    PirOperand acc_op, a8_op, b8_op;
                    if (try_match_vec_u8_sadal(c->fn, c->val_uses, cur_pir_blk, inst,
                                               &sel_id, &cmp_id, &neg_id, &sub_id, &za_id, &zb_id,
                                               &acc_op, &a8_op, &b8_op) &&
                        c->inst_fused[sel_id] && c->inst_fused[cmp_id] && c->inst_fused[neg_id] &&
                        c->inst_fused[sub_id] && c->inst_fused[za_id]  && c->inst_fused[zb_id]) {
                        MVReg racc = mat_op(c, &acc_op, loc);
                        MVReg ra8  = mat_op(c, &a8_op, loc);
                        MVReg rb8  = mat_op(c, &b8_op, loc);
                        emit(c, minst_make_2(MI_COPY, 16u, loc, mop_vreg_def(dst0), mop_vreg_use(racc)));
                        emit(c, minst_make_3(MI_A64_VUABAL, 16u, loc,
                            mop_vreg_defuse(dst0), mop_vreg_use(ra8), mop_vreg_use(rb8)));
                        return true;
                    }
                }
                if ((inst->op == PIR_OP_ADD || inst->op == PIR_OP_SUB) &&
                    (inst->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) == 0u) {
                    bool wm_s = false;
                    PirOperand wacc, wa_op, wb_op;
                    if (try_match_vec_widening_mac(c->fn, c->val_uses, c->inst_fused, NULL, true,
                                                   cur_pir_blk, inst, &wm_s, &wacc, &wa_op, &wb_op,
                                                   NULL, NULL)) {
                        MVReg racc = mat_op(c, &wacc, loc);
                        MVReg ra   = mat_op(c, &wa_op, loc);
                        MVReg rb   = mat_op(c, &wb_op, loc);
                        emit(c, minst_make_2(MI_COPY, 16u, loc, mop_vreg_def(dst0), mop_vreg_use(racc)));
                        MInst v = minst_make_3(wm_s ? MI_A64_VSMLAL : MI_A64_VUMLAL, 16u, loc,
                            mop_vreg_defuse(dst0), mop_vreg_use(ra), mop_vreg_use(rb));
                        v.arr    = arr;
                        v.aux_id = (inst->op == PIR_OP_SUB) ? 1u : 0u;
                        emit(c, v);
                        return true;
                    }
                    PirInstId mla_mid = PIR_INVALID_ID;
                    PirOperand mla_acc, mla_m0, mla_m1;
                    if (try_match_vec_mla(c->fn, c->val_uses, c->inst_fused, NULL, true,
                                          cur_pir_blk, inst, &mla_mid, &mla_acc, &mla_m0, &mla_m1)) {
                        MVReg racc = mat_op(c, &mla_acc, loc);
                        MVReg rm0  = mat_op(c, &mla_m0, loc);
                        MVReg rm1  = mat_op(c, &mla_m1, loc);
                        emit(c, minst_make_2(MI_COPY, vb, loc, mop_vreg_def(dst0), mop_vreg_use(racc)));
                        MInst v = minst_make_3(MI_A64_VMLA, vb, loc,
                            mop_vreg_defuse(dst0), mop_vreg_use(rm0), mop_vreg_use(rm1));
                        v.arr    = arr;
                        v.aux_id = (inst->op == PIR_OP_SUB) ? 1u : 0u;
                        emit(c, v);
                        return true;
                    }
                    PirOperand us_a, us_b;
                    if (inst->op == PIR_OP_SUB &&
                        try_match_vec_usub_sat_sub(c->fn, c->val_uses, c->inst_fused, NULL, true,
                                                   cur_pir_blk, inst, &us_a, &us_b, NULL, NULL)) {
                        MVReg ra = mat_op(c, &us_a, loc);
                        MVReg rb = mat_op(c, &us_b, loc);
                        MInst v = minst_make_3(MI_A64_VUQSUB, vb, loc,
                            mop_vreg_def(dst0), mop_vreg_use(ra), mop_vreg_use(rb));
                        v.arr = arr;
                        emit(c, v);
                        return true;
                    }
                }
                if (inst->op == PIR_OP_MUL &&
                    (inst->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) == 0u) {
                    bool wm_s = false;
                    PirOperand wa_op, wb_op;
                    if (try_match_vec_widening_mul(c->fn, c->val_uses, c->inst_fused, NULL,
                                                   cur_pir_blk, inst, &wm_s, &wa_op, &wb_op,
                                                   NULL, NULL)) {
                        MVReg ra = mat_op(c, &wa_op, loc);
                        MVReg rb = mat_op(c, &wb_op, loc);
                        MInst v = minst_make_3(wm_s ? MI_A64_VSMULL : MI_A64_VUMULL, 16u, loc,
                            mop_vreg_def(dst0), mop_vreg_use(ra), mop_vreg_use(rb));
                        v.arr = arr;
                        emit(c, v);
                        return true;
                    }
                }
                MVReg a = mat_op(c, &inst->operands[0], loc);
                MVReg b = mat_op(c, &inst->operands[1], loc);
                if ((inst->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) {
                    bool is_s = (inst->flags & PIR_FLAG_TRAP_S) != 0u;
                    PirOpcode ovf_op = (inst->op == PIR_OP_ADD) ? (is_s ? PIR_OP_ADD_OVF_S : PIR_OP_ADD_OVF_U)
                                     : (inst->op == PIR_OP_SUB) ? (is_s ? PIR_OP_SUB_OVF_S : PIR_OP_SUB_OVF_U)
                                                                : (is_s ? PIR_OP_MUL_OVF_S : PIR_OP_MUL_OVF_U);
                    PirScalarType el = pir_vec_elem_scalar(vt);
                    PirType el_ty = pir_type_scalar(el);
                    uint32_t lanes = pir_vec_lanes(vt);
                    uint8_t ew = pir_type_vreg_bytes(el_ty);
                    MVReg acc = a;
                    for (uint32_t l = 0u; l < lanes; ++l) {
                        MVReg la = new_gp(c, ew), lb = new_gp(c, ew), lr = new_gp(c, ew);
                        emit_vec_lane_extract(c, la, a, vt, l, loc);
                        emit_vec_lane_extract(c, lb, b, vt, l, loc);
                        MCond ov_cond = emit_scalar_ovf_regs(c, ovf_op, el_ty, la, lb, lr, 0u, loc, false);
                        emit_cond_trap(c, ov_cond, loc);
                        MVReg nxt = (l + 1u == lanes) ? dst0 : new_fp(c, vb);
                        if (l == 0u) emit_vec_splat_scalar(c, nxt, lr, vt, loc);
                        else         emit_vec_lane_insert(c, nxt, acc, lr, vt, l, loc);
                        acc = nxt;
                    }
                    return true;
                }
                if (inst->op == PIR_OP_MUL && vt == PIR_VEC_V2I64) {
                    /* NEON has no mul.2d: lane-wise 64-bit mul */
                    MVReg acc = new_fp(c, vb);
                    for (uint32_t l = 0u; l < 2u; ++l) {
                        MVReg la = new_gp(c, 8u), lb = new_gp(c, 8u), lp = new_gp(c, 8u);
                        emit_vec_lane_extract(c, la, a, vt, l, loc);
                        emit_vec_lane_extract(c, lb, b, vt, l, loc);
                        emit(c, minst_make_3(MI_A64_MUL, 8u, loc,
                            mop_vreg_def(lp), mop_vreg_use(la), mop_vreg_use(lb)));
                        MVReg nxt = (l == 1u) ? dst0 : new_fp(c, vb);
                        emit_vec_lane_insert(c, nxt, l == 0u ? a : acc, lp, vt, l, loc);
                        acc = nxt;
                    }
                    return true;
                }
                MOpcode mop = (inst->op == PIR_OP_ADD) ? MI_A64_VADD
                            : (inst->op == PIR_OP_SUB) ? MI_A64_VSUB : MI_A64_VMUL;
                MInst v = minst_make_3(mop, vb, loc, mop_vreg_def(dst0), mop_vreg_use(a), mop_vreg_use(b));
                v.arr = arr;
                emit(c, v);
                return true;
            }
            /* Scalar add/sub/mul */
            if ((inst->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) {
                bool is_s = (inst->flags & PIR_FLAG_TRAP_S) != 0u;
                PirOpcode ovf_op = (inst->op == PIR_OP_ADD) ? (is_s ? PIR_OP_ADD_OVF_S : PIR_OP_ADD_OVF_U)
                                 : (inst->op == PIR_OP_SUB) ? (is_s ? PIR_OP_SUB_OVF_S : PIR_OP_SUB_OVF_U)
                                                            : (is_s ? PIR_OP_MUL_OVF_S : PIR_OP_MUL_OVF_U);
                MCond ov_cond = emit_scalar_ovf_core(c, ovf_op, inst->ty,
                                                     &inst->operands[0], &inst->operands[1],
                                                     dst0, 0u, loc, false);
                emit_cond_trap(c, ov_cond, loc);
                return true;
            }
            uint8_t w = pir_type_vreg_bytes(inst->ty);
            if (inst->op == PIR_OP_ADD) {
                {
                    PirVecType addv_vt = PIR_VEC_NONE;
                    PirOperand addv_src;
                    if (try_match_vec_horiz_addv_add(c->fn, c->val_uses, c->inst_fused, NULL, true,
                                                     cur_pir_blk, inst, &addv_vt, &addv_src,
                                                     NULL, NULL)) {
                        MVecArr av_arr = pir_isel_vec_to_arr(addv_vt);
                        MVReg vsrc = mat_op(c, &addv_src, loc);
                        MVReg vtmp = new_fp(c, 8u);
                        MInst av = minst_make_2(MI_A64_VADDV, 8u, loc,
                                                mop_vreg_def(vtmp), mop_vreg_use(vsrc));
                        av.arr = av_arr;
                        emit(c, av);
                        MInst ex = minst_make_2(MI_A64_VUMOV, 4u, loc,
                                                mop_vreg_def(dst0), mop_vreg_use(vtmp));
                        ex.arr       = av_arr;
                        ex.aux_width = 0u;
                        emit(c, ex);
                        return true;
                    }
                }
                bool wm_signed = false;
                PirOperand wm0, wm1, wra;
                PirInstId wfids[5];
                uint32_t wnf = 0u;
                if (try_match_widening_madd(c->fn, c->val_uses, c->inst_fused, NULL,
                                            c->load_sign_ext, true,
                                            cur_pir_blk, inst, &wm_signed, &wm0, &wm1, &wra,
                                            wfids, &wnf, NULL, NULL)) {
                    MVReg rm0 = mat_op(c, &wm0, loc);
                    MVReg rm1 = mat_op(c, &wm1, loc);
                    MVReg rra = mat_op(c, &wra, loc);
                    emit(c, minst_make_4(wm_signed ? MI_A64_SMULL : MI_A64_UMULL, 8u, loc,
                        mop_vreg_def(dst0), mop_vreg_use(rm0), mop_vreg_use(rm1), mop_vreg_use(rra)));
                    return true;
                }
                PirInstId mul_id = PIR_INVALID_ID;
                PirOperand m0, m1, ra;
                if (try_match_madd(c->fn, c->val_uses, cur_pir_blk, inst, &mul_id, &m0, &m1, &ra) &&
                    c->inst_fused[mul_id]) {
                    emit_madd_or_shift_add(c, cur_pir_blk, dst0, w, &m0, &m1, &ra, loc);
                    return true;
                }
                PirInstId zext_id = PIR_INVALID_ID, cmp_id = PIR_INVALID_ID;
                PirOperand base_op;
                MCond ccond = MCOND_EQ;
                if (try_match_cinc_add(c->fn, c->val_uses, cur_pir_blk, inst,
                                       &zext_id, &cmp_id, &base_op, &ccond) &&
                    c->inst_fused[zext_id] && c->inst_fused[cmp_id]) {
                    MVReg rb = mat_op(c, &base_op, loc);
                    const PirInst *ci = &c->fn->insts.data[cmp_id];
                    if (ci->op >= PIR_OP_CMP_EQ && ci->op <= PIR_OP_CMP_GE_U) {
                        emit_scalar_int_cmp_flags(c, ci, loc);
                    } else {
                        MVReg fa = mat_op(c, &ci->operands[0], loc);
                        MVReg fb = mat_op(c, &ci->operands[1], loc);
                        emit(c, minst_make_2(MI_A64_FCMP, pir_type_vreg_bytes(ci->ty), loc,
                            mop_vreg_use(fa), mop_vreg_use(fb)));
                    }
                    emit(c, minst_make_4(MI_A64_CSINC, w, loc,
                        mop_vreg_def(dst0), mop_vreg_use(rb), mop_vreg_use(rb),
                        mop_cond(pir_asm_invert_cond(ccond))));
                    return true;
                }
            }
            if (inst->op == PIR_OP_SUB) {
                PirInstId mul_id = PIR_INVALID_ID;
                PirOperand m0, m1, ra;
                if (try_match_msub(c->fn, c->val_uses, cur_pir_blk, inst, &mul_id, &m0, &m1, &ra) &&
                    c->inst_fused[mul_id]) {
                    emit_msub_or_shift_sub(c, cur_pir_blk, dst0, w, &m0, &m1, &ra, loc);
                    return true;
                }
            }
            if (inst->op == PIR_OP_ADD || inst->op == PIR_OP_SUB) {
                uint32_t fc_rmode = 0u;
                PirOperand fc_x;
                PirType fc_x_ty;
                PirInstId fc_fids[4];
                uint32_t fc_nf = 0u;
                if (try_match_int_floor_ceil_addsub(c->fn, c->val_uses, c->inst_fused, NULL, true,
                                                    cur_pir_blk, inst, &fc_rmode, &fc_x, &fc_x_ty,
                                                    fc_fids, &fc_nf)) {
                    MVReg fsrc = mat_op(c, &fc_x, loc);
                    emit_scalar_fptoi_regs_rmode(c, true, fc_x_ty, inst->ty, 0u,
                                                 fsrc, dst0, fc_rmode, loc);
                    return true;
                }
                bool is_sub_m = false;
                PirOperand ma, mb_op;
                uint8_t lane2 = 0u, sh_m = 0u;
                PirInstId fids[4];
                uint32_t nf = 0u;
                if (try_match_shifted_addsub(c->fn, c->val_uses, c->inst_fused, NULL,
                                             c->load_sign_ext, c->val_only_low32, true, cur_pir_blk,
                                             inst, &is_sub_m, &ma, &mb_op, &lane2, &sh_m, fids, &nf)) {
                    if (!is_sub_m && lane2 == 0u && sh_m == 0u &&
                        ma.kind == PIR_OPER_IMM_INT && !ma.u.imm_int.is_negative &&
                        ma.u.imm_int.hi == 0u && a64_is_addsub_uimm(ma.u.imm_int.lo)) {
                        PirOperand tmp_op = ma;
                        ma    = mb_op;
                        mb_op = tmp_op;
                    }
                    if (is_sub_m && (lane2 == 0u || lane2 == 4u || lane2 == 5u)) {
                        uint64_t ma_c = 0u;
                        if (eval_const_int_op(c->fn, &ma, &ma_c) &&
                            ((w <= 4u ? (ma_c & 0xFFFFFFFFULL) : ma_c) == 0u)) {
                            MVReg rb = mat_op(c, &mb_op, loc);
                            MInst ng = minst_make_3(MI_A64_SUB_RR, w, loc,
                                mop_vreg_def(dst0), mop_preg_use(A64_XZR), mop_vreg_use(rb));
                            ng.aux_id    = 1u;
                            ng.aux_lane2 = lane2;
                            ng.aux_width = sh_m;
                            emit(c, ng);
                            return true;
                        }
                    }
                    MVReg ra = mat_op(c, &ma, loc);
                    if (lane2 == 0u && sh_m == 0u &&
                        mb_op.kind == PIR_OPER_IMM_INT &&
                        !mb_op.u.imm_int.is_negative &&
                        mb_op.u.imm_int.hi == 0u &&
                        a64_is_addsub_uimm(mb_op.u.imm_int.lo)) {
                        emit(c, minst_make_3(is_sub_m ? MI_A64_SUB_RI : MI_A64_ADD_RI, w, loc,
                            mop_vreg_def(dst0), mop_vreg_use(ra),
                            mop_imm((int64_t)mb_op.u.imm_int.lo)));
                        return true;
                    }
                    MVReg rb = mat_op(c, &mb_op, loc);
                    MInst m = minst_make_3(is_sub_m ? MI_A64_SUB_RR : MI_A64_ADD_RR, w, loc,
                        mop_vreg_def(dst0), mop_vreg_use(ra), mop_vreg_use(rb));
                    m.aux_lane2 = lane2;
                    m.aux_width = sh_m;
                    emit(c, m);
                    return true;
                }
            }
            if (inst->op == PIR_OP_MUL && (w == 4u || w == 8u)) {
                if (w == 8u) {
                    bool wm_signed = false;
                    PirOperand wm0, wm1;
                    PirInstId wfids[4];
                    uint32_t wnf = 0u;
                    if (try_match_widening_mul(c->fn, c->val_uses, c->inst_fused, NULL,
                                               c->load_sign_ext, true,
                                               cur_pir_blk, inst, &wm_signed, &wm0, &wm1,
                                               wfids, &wnf, NULL, NULL)) {
                        MVReg rm0 = mat_op(c, &wm0, loc);
                        MVReg rm1 = mat_op(c, &wm1, loc);
                        emit(c, minst_make_3(wm_signed ? MI_A64_SMULL : MI_A64_UMULL, 8u, loc,
                            mop_vreg_def(dst0), mop_vreg_use(rm0), mop_vreg_use(rm1)));
                        return true;
                    }
                }
                /* Strength-reduce scalar mul by (2^k + 1) << tz or (2^k - 1) into shift-add/sub. */
                if ((inst->flags & (PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) == 0u) {
                    const PirOperand *vop = NULL;
                    uint64_t kc = 0u;
                    uint8_t k = 0u, tz = 0u;
                    bool is_sub = false;
                    if (eval_const_int_op(c->fn, &inst->operands[1], &kc) &&
                        a64_match_mul_pow2_pm1(kc, w, &k, &tz, &is_sub)) {
                        vop = &inst->operands[0];
                    } else if (eval_const_int_op(c->fn, &inst->operands[0], &kc) &&
                               a64_match_mul_pow2_pm1(kc, w, &k, &tz, &is_sub)) {
                        vop = &inst->operands[1];
                    }
                    if (vop != NULL) {
                        MVReg rv = mat_op(c, vop, loc);
                        if (!is_sub) {
                            MVReg mid = (tz == 0u) ? dst0 : new_gp(c, w);
                            MInst addm = minst_make_3(MI_A64_ADD_RR, w, loc,
                                mop_vreg_def(mid), mop_vreg_use(rv), mop_vreg_use(rv));
                            addm.aux_lane2 = 0u;
                            addm.aux_width = k;
                            emit(c, addm);
                            if (tz != 0u) {
                                emit(c, minst_make_3(MI_A64_LSL_RI, w, loc,
                                    mop_vreg_def(dst0), mop_vreg_use(mid), mop_imm((int64_t)tz)));
                            }
                        } else {
                            MVReg shv = new_gp(c, w);
                            emit(c, minst_make_3(MI_A64_LSL_RI, w, loc,
                                mop_vreg_def(shv), mop_vreg_use(rv), mop_imm((int64_t)k)));
                            emit(c, minst_make_3(MI_A64_SUB_RR, w, loc,
                                mop_vreg_def(dst0), mop_vreg_use(shv), mop_vreg_use(rv)));
                        }
                        return true;
                    }
                }
            }
            if (inst->op == PIR_OP_SUB) {
                uint64_t lhs_c = 0u;
                if (eval_const_int_op(c->fn, &inst->operands[0], &lhs_c) &&
                    ((w <= 4u ? (lhs_c & 0xFFFFFFFFULL) : lhs_c) == 0u)) {
                    MVReg b = mat_op(c, &inst->operands[1], loc);
                    MInst ng = minst_make_3(MI_A64_SUB_RR, w, loc,
                        mop_vreg_def(dst0), mop_preg_use(A64_XZR), mop_vreg_use(b));
                    ng.aux_id = 1u;
                    emit(c, ng);
                    return true;
                }
            }
            MVReg a = mat_op(c, &inst->operands[0], loc);
            if (inst->op == PIR_OP_ADD || inst->op == PIR_OP_SUB) {
                uint64_t raw_c = 0u;
                if (eval_const_int_op(c->fn, &inst->operands[1], &raw_c)) {
                    uint64_t u = (w <= 4u) ? (raw_c & 0xFFFFFFFFULL) : raw_c;
                    if (a64_is_addsub_uimm(u)) {
                        emit(c, minst_make_3(inst->op == PIR_OP_ADD ? MI_A64_ADD_RI : MI_A64_SUB_RI,
                            w, loc, mop_vreg_def(dst0), mop_vreg_use(a), mop_imm((int64_t)u)));
                        return true;
                    }
                    if (u != 0u) {
                        uint64_t neg_u = (w <= 4u) ? ((0u - (uint32_t)u) & 0xFFFFFFFFULL) : (0u - u);
                        if (a64_is_addsub_uimm(neg_u)) {
                            emit(c, minst_make_3(inst->op == PIR_OP_ADD ? MI_A64_SUB_RI : MI_A64_ADD_RI,
                                w, loc, mop_vreg_def(dst0), mop_vreg_use(a), mop_imm((int64_t)neg_u)));
                            return true;
                        }
                    }
                }
            }
            MVReg b = mat_op(c, &inst->operands[1], loc);
            MOpcode mop = (inst->op == PIR_OP_ADD) ? MI_A64_ADD_RR
                        : (inst->op == PIR_OP_SUB) ? MI_A64_SUB_RR : MI_A64_MUL;
            emit(c, minst_make_3(mop, w, loc, mop_vreg_def(dst0), mop_vreg_use(a), mop_vreg_use(b)));
            return true;
        }

        case PIR_OP_DIV_S: case PIR_OP_DIV_U:
        case PIR_OP_REM_S: case PIR_OP_REM_U: {
            if (inst->ty.kind == PIR_TYPE_VECTOR) {
                /* Lane-wise vector integer div/rem */
                PirVecType vt = inst->ty.u.vec;
                PirScalarType el = pir_vec_elem_scalar(vt);
                PirType el_ty = pir_type_scalar(el);
                uint32_t lanes = pir_vec_lanes(vt);
                uint8_t vb = (uint8_t)(pir_vec_bits(vt) / 8u);
                uint8_t ew = pir_type_vreg_bytes(el_ty);
                MVReg va = mat_op(c, &inst->operands[0], loc);
                MVReg vb_r = mat_op(c, &inst->operands[1], loc);
                MVReg acc = va;
                for (uint32_t l = 0u; l < lanes; ++l) {
                    MVReg la = new_gp(c, ew), lb = new_gp(c, ew), lr = new_gp(c, ew);
                    emit_vec_lane_extract(c, la, va, vt, l, loc);
                    emit_vec_lane_extract(c, lb, vb_r, vt, l, loc);
                    emit_scalar_div_rem_regs(c, inst->op, el_ty, inst->flags, la, lb, lr, loc);
                    MVReg nxt = (l + 1u == lanes) ? dst0 : new_fp(c, vb);
                    if (l == 0u) emit_vec_splat_scalar(c, nxt, lr, vt, loc);
                    else         emit_vec_lane_insert(c, nxt, acc, lr, vt, l, loc);
                    acc = nxt;
                }
                return true;
            }
            emit_scalar_div_rem(c, inst, dst0, loc);
            return true;
        }

        case PIR_OP_ADD_OVF_S: case PIR_OP_ADD_OVF_U:
        case PIR_OP_SUB_OVF_S: case PIR_OP_SUB_OVF_U:
        case PIR_OP_MUL_OVF_S: case PIR_OP_MUL_OVF_U: {
            emit_scalar_ovf(c, inst->op, inst->ty, &inst->operands[0], &inst->operands[1], dst0, dst1, loc);
            return true;
        }

        case PIR_OP_MUL_WIDE_U:
        case PIR_OP_MUL_WIDE_S: {
            bool is_s = (inst->op == PIR_OP_MUL_WIDE_S);
            bool need_lo = (!c->val_uses || inst->results[0] == PIR_INVALID_ID ||
                            inst->results[0] >= c->fn->values.len ||
                            c->val_uses[inst->results[0]] > 0u);
            bool need_hi = (!c->val_uses || inst->results[1] == PIR_INVALID_ID ||
                            inst->results[1] >= c->fn->values.len ||
                            c->val_uses[inst->results[1]] > 0u);
            MVReg a = mat_op(c, &inst->operands[0], loc);
            MVReg b = mat_op(c, &inst->operands[1], loc);
            if (inst->ty.u.scalar == PIR_SCALAR_I32) {
                MVReg wide = new_gp(c, 8u);
                emit(c, minst_make_3(is_s ? MI_A64_SMULL : MI_A64_UMULL, 8u, loc,
                    mop_vreg_def(wide), mop_vreg_use(a), mop_vreg_use(b)));
                if (need_lo) {
                    emit(c, minst_make_2(MI_A64_MOV_RR, 4u, loc, mop_vreg_def(dst0), mop_vreg_use(wide)));
                }
                if (need_hi) {
                    MVReg hi64 = new_gp(c, 8u);
                    emit(c, minst_make_3(MI_A64_LSR_RI, 8u, loc,
                        mop_vreg_def(hi64), mop_vreg_use(wide), mop_imm(32)));
                    emit(c, minst_make_2(MI_A64_MOV_RR, 4u, loc, mop_vreg_def(dst1), mop_vreg_use(hi64)));
                }
            } else {
                /* 64x64 -> 128: skip dead half when only lo or hi is used. */
                if (need_hi && need_lo) {
                    MVReg hi_t = new_gp(c, 8u);
                    emit(c, minst_make_3(is_s ? MI_A64_SMULH : MI_A64_UMULH, 8u, loc,
                        mop_vreg_def(hi_t), mop_vreg_use(a), mop_vreg_use(b)));
                    emit(c, minst_make_3(MI_A64_MUL, 8u, loc,
                        mop_vreg_def(dst0), mop_vreg_use(a), mop_vreg_use(b)));
                    emit(c, minst_make_2(MI_COPY, 8u, loc, mop_vreg_def(dst1), mop_vreg_use(hi_t)));
                } else if (need_hi) {
                    emit(c, minst_make_3(is_s ? MI_A64_SMULH : MI_A64_UMULH, 8u, loc,
                        mop_vreg_def(dst1), mop_vreg_use(a), mop_vreg_use(b)));
                } else if (need_lo) {
                    emit(c, minst_make_3(MI_A64_MUL, 8u, loc,
                        mop_vreg_def(dst0), mop_vreg_use(a), mop_vreg_use(b)));
                }
            }
            return true;
        }

        case PIR_OP_ADD_CARRY:
        case PIR_OP_SUB_BORROW: {
            bool is_add = (inst->op == PIR_OP_ADD_CARRY);
            uint32_t bits = pir_scalar_bits(inst->ty.u.scalar, 8u);
            uint8_t w = pir_type_vreg_bytes(inst->ty);
            if (bits < 32u) {
                MVReg a = mat_op(c, &inst->operands[0], loc);
                MVReg b = mat_op(c, &inst->operands[1], loc);
                MVReg cin_raw = mat_op(c, &inst->operands[2], loc);
                MVReg cin = new_gp(c, 4u);
                emit(c, minst_make_3(MI_A64_AND_RI, 4u, loc,
                    mop_vreg_def(cin), mop_vreg_use(cin_raw), mop_imm(1)));
                MVReg na = normalize_int(c, a, inst->ty, false, loc);
                MVReg nb = normalize_int(c, b, inst->ty, false, loc);
                MVReg t0 = new_gp(c, 4u), t1 = new_gp(c, 4u);
                if (is_add) {
                    emit(c, minst_make_3(MI_A64_ADD_RR, 4u, loc,
                        mop_vreg_def(t0), mop_vreg_use(na), mop_vreg_use(nb)));
                    emit(c, minst_make_3(MI_A64_ADD_RR, 4u, loc,
                        mop_vreg_def(t1), mop_vreg_use(t0), mop_vreg_use(cin)));
                    emit(c, minst_make_2(MI_COPY, 4u, loc, mop_vreg_def(dst0), mop_vreg_use(t1)));
                    emit(c, minst_make_3(MI_A64_LSR_RI, 4u, loc,
                        mop_vreg_def(dst1), mop_vreg_use(t1), mop_imm((int64_t)bits)));
                } else {
                    emit(c, minst_make_3(MI_A64_SUB_RR, 4u, loc,
                        mop_vreg_def(t0), mop_vreg_use(na), mop_vreg_use(nb)));
                    emit(c, minst_make_3(MI_A64_SUB_RR, 4u, loc,
                        mop_vreg_def(t1), mop_vreg_use(t0), mop_vreg_use(cin)));
                    emit(c, minst_make_2(MI_COPY, 4u, loc, mop_vreg_def(dst0), mop_vreg_use(t1)));
                    emit(c, minst_make_3(MI_A64_LSR_RI, 4u, loc,
                        mop_vreg_def(dst1), mop_vreg_use(t1), mop_imm(31)));
                }
                return true;
            }

            PirValueId cout_v = inst->results[1];
            bool cout_used = (cout_v != PIR_INVALID_ID && cout_v < c->fn->values.len &&
                              c->val_uses[cout_v] > 0u);
            bool skip_cset = !cout_used || c->carry_skip_cset[iid];
            bool need_flags = cout_used;
            MCond out_cond = is_add ? MCOND_CS : MCOND_CC;

            uint64_t cin_const = 0u;
            bool cin_is_zero = eval_const_int_op(c->fn, &inst->operands[2], &cin_const) &&
                               (cin_const & 1u) == 0u;
            bool cin_live = (!cin_is_zero &&
                             c->live_carry_val != PIR_INVALID_ID &&
                             c->live_carry_is_sub == !is_add &&
                             inst->operands[0].kind != PIR_OPER_SYM &&
                             inst->operands[1].kind != PIR_OPER_SYM &&
                             inst->operands[2].kind == PIR_OPER_VAL &&
                             inst->operands[2].u.val == c->live_carry_val);

            if (cin_is_zero) {
                int64_t imm12 = 0;
                if (is_add) {
                    bool b_imm = a64_op_is_uimm12_const(c->fn, &inst->operands[1], w, &imm12);
                    if (b_imm || a64_op_is_uimm12_const(c->fn, &inst->operands[0], w, &imm12)) {
                        MVReg r = mat_op(c, b_imm ? &inst->operands[0] : &inst->operands[1], loc);
                        emit(c, minst_make_3(need_flags ? MI_A64_ADDS_RI : MI_A64_ADD_RI, w, loc,
                            mop_vreg_def(dst0), mop_vreg_use(r), mop_imm(imm12)));
                    } else {
                        MVReg a = mat_op(c, &inst->operands[0], loc);
                        MVReg b = mat_op(c, &inst->operands[1], loc);
                        emit(c, minst_make_3(need_flags ? MI_A64_ADDS_RR : MI_A64_ADD_RR, w, loc,
                            mop_vreg_def(dst0), mop_vreg_use(a), mop_vreg_use(b)));
                    }
                } else {
                    if (a64_op_is_uimm12_const(c->fn, &inst->operands[1], w, &imm12)) {
                        MVReg a = mat_op(c, &inst->operands[0], loc);
                        emit(c, minst_make_3(need_flags ? MI_A64_SUBS_RI : MI_A64_SUB_RI, w, loc,
                            mop_vreg_def(dst0), mop_vreg_use(a), mop_imm(imm12)));
                    } else if (a64_op_is_const_zero(c->fn, &inst->operands[0], w)) {
                        MVReg b = mat_op(c, &inst->operands[1], loc);
                        MInst neg = minst_make_3(need_flags ? MI_A64_SUBS_RR : MI_A64_SUB_RR, w, loc,
                            mop_vreg_def(dst0), mop_preg_use(A64_XZR), mop_vreg_use(b));
                        neg.aux_id = 1u;
                        emit(c, neg);
                    } else {
                        MVReg a = mat_op(c, &inst->operands[0], loc);
                        MVReg b = mat_op(c, &inst->operands[1], loc);
                        emit(c, minst_make_3(need_flags ? MI_A64_SUBS_RR : MI_A64_SUB_RR, w, loc,
                            mop_vreg_def(dst0), mop_vreg_use(a), mop_vreg_use(b)));
                    }
                }
                if (!skip_cset) {
                    emit(c, minst_make_2(MI_A64_CSET, 4u, loc, mop_vreg_def(dst1), mop_cond(out_cond)));
                }
                if (need_flags) {
                    c->live_carry_val    = cout_v;
                    c->live_carry_is_sub = !is_add;
                }
                return true;
            }

            if (cin_live) {
                bool a_zero = a64_op_is_const_zero(c->fn, &inst->operands[0], w);
                bool b_zero = a64_op_is_const_zero(c->fn, &inst->operands[1], w);
                MOperand op_a = a_zero ? mop_preg_use(A64_XZR)
                                       : mop_vreg_use(mat_op(c, &inst->operands[0], loc));
                MOperand op_b = b_zero ? mop_preg_use(A64_XZR)
                                       : mop_vreg_use(mat_op(c, &inst->operands[1], loc));
                if (is_add && a_zero && !b_zero) {
                    MOperand tmp = op_a; op_a = op_b; op_b = tmp;
                }
                MOpcode mop = is_add ? (need_flags ? MI_A64_ADCS : MI_A64_ADC)
                                     : (need_flags ? MI_A64_SBCS : MI_A64_SBC);
                emit(c, minst_make_3(mop, w, loc, mop_vreg_def(dst0), op_a, op_b));
                if (!skip_cset) {
                    emit(c, minst_make_2(MI_A64_CSET, 4u, loc, mop_vreg_def(dst1), mop_cond(out_cond)));
                }
                if (need_flags) {
                    c->live_carry_val    = cout_v;
                    c->live_carry_is_sub = !is_add;
                }
                return true;
            }

            /* General carry/borrow-in from a register (not live in NZCV). */
            bool a_zero = a64_op_is_const_zero(c->fn, &inst->operands[0], w);
            bool b_zero = a64_op_is_const_zero(c->fn, &inst->operands[1], w);
            MOperand op_a = a_zero ? mop_preg_use(A64_XZR)
                                   : mop_vreg_use(mat_op(c, &inst->operands[0], loc));
            MOperand op_b = b_zero ? mop_preg_use(A64_XZR)
                                   : mop_vreg_use(mat_op(c, &inst->operands[1], loc));
            if (is_add && a_zero && !b_zero) {
                MOperand tmp = op_a; op_a = op_b; op_b = tmp;
            }
            MVReg cin_raw = mat_op(c, &inst->operands[2], loc);
            MVReg cin = new_gp(c, 4u);
            emit(c, minst_make_3(MI_A64_AND_RI, 4u, loc,
                mop_vreg_def(cin), mop_vreg_use(cin_raw), mop_imm(1)));
            if (is_add) {
                /* subs wzr, cin, #1 sets C=1 iff cin >= 1; adcs/adc dst, a, b */
                emit(c, minst_make_2(MI_A64_CMP_RI, 4u, loc, mop_vreg_use(cin), mop_imm(1)));
                emit(c, minst_make_3(need_flags ? MI_A64_ADCS : MI_A64_ADC, w, loc,
                    mop_vreg_def(dst0), op_a, op_b));
            } else {
                /* cmp wzr, cin sets C=1 iff bin==0, C=0 iff bin==1; sbcs/sbc dst, a, b */
                MVReg z = new_gp(c, 4u);
                emit_imm_gp(c, z, 0u, 4u, loc);
                emit(c, minst_make_2(MI_A64_CMP_RR, 4u, loc, mop_vreg_use(z), mop_vreg_use(cin)));
                emit(c, minst_make_3(need_flags ? MI_A64_SBCS : MI_A64_SBC, w, loc,
                    mop_vreg_def(dst0), op_a, op_b));
            }
            if (!skip_cset) {
                emit(c, minst_make_2(MI_A64_CSET, 4u, loc, mop_vreg_def(dst1), mop_cond(out_cond)));
            }
            c->live_carry_val    = need_flags ? cout_v : PIR_INVALID_ID;
            c->live_carry_is_sub = !is_add;
            return true;
        }

        case PIR_OP_AND: case PIR_OP_OR: case PIR_OP_XOR: {
            if (inst->ty.kind == PIR_TYPE_VECTOR) {
                uint8_t vb = (uint8_t)(pir_vec_bits(inst->ty.u.vec) / 8u);
                if (inst->op == PIR_OP_AND && (vb == 8u || vb == 16u)) {
                    for (int side = 1; side >= 0; --side) {
                        MVecArr bic_arr = MARR_NONE;
                        uint8_t bic_imm8 = 0u, bic_sh = 0u;
                        if (a64_try_match_vec_bic_imm(c->fn, inst->ty, &inst->operands[side],
                                                      &bic_arr, &bic_imm8, &bic_sh, NULL)) {
                            MVReg src = mat_op(c, &inst->operands[1 - side], loc);
                            emit(c, minst_make_2(MI_COPY, vb, loc,
                                mop_vreg_def(dst0), mop_vreg_use(src)));
                            MInst v = minst_make_2(MI_A64_VAND, vb, loc,
                                mop_vreg_defuse(dst0), mop_imm((int64_t)bic_imm8));
                            v.aux_id    = 1u;
                            v.arr       = bic_arr;
                            v.aux_width = bic_sh;
                            emit(c, v);
                            return true;
                        }
                    }
                }
                MVReg a = mat_op(c, &inst->operands[0], loc);
                MVReg b = mat_op(c, &inst->operands[1], loc);
                MOpcode mop = (inst->op == PIR_OP_AND) ? MI_A64_VAND
                            : (inst->op == PIR_OP_OR)  ? MI_A64_VORR : MI_A64_VEOR;
                MInst v = minst_make_3(mop, vb, loc, mop_vreg_def(dst0), mop_vreg_use(a), mop_vreg_use(b));
                v.arr = (vb == 8u) ? MARR_8B : MARR_16B;
                emit(c, v);
                return true;
            }
            uint8_t w = pir_type_vreg_bytes(inst->ty);
            if (inst->op == PIR_OP_AND || inst->op == PIR_OP_OR) {
                A64BoolCcmpMatch cm;
                if (a64_try_match_bool_ccmp(c->fn, c->val_uses, c->inst_fused, NULL, true,
                                            cur_pir_blk, inst, &cm)) {
                    MCond final_cc = emit_bool_ccmp_flags(c, &cm, loc);
                    emit(c, minst_make_2(MI_A64_CSET, w, loc,
                        mop_vreg_def(dst0), mop_cond(final_cc)));
                    return true;
                }
            }
            if (inst->op == PIR_OP_AND) {
                PirInstId sh_id = PIR_INVALID_ID;
                PirOperand usrc;
                uint8_t ulsb = 0u, uwidth = 0u;
                if (try_match_ubfx_and(c->fn, c->val_uses, cur_pir_blk, inst,
                                       &sh_id, &usrc, &ulsb, &uwidth) &&
                    c->inst_fused[sh_id]) {
                    MVReg rs = mat_op(c, &usrc, loc);
                    MInst u = minst_make_2(MI_A64_UBFX, w, loc,
                        mop_vreg_def(dst0), mop_vreg_use(rs));
                    u.aux_width = ulsb;
                    u.aux_lane2 = uwidth;
                    emit(c, u);
                    return true;
                }
                if (try_match_ubfiz_and(c->fn, c->val_uses, cur_pir_blk, inst,
                                        &sh_id, &usrc, &ulsb, &uwidth) &&
                    c->inst_fused[sh_id]) {
                    MVReg rs = mat_op(c, &usrc, loc);
                    MInst u = minst_make_2(MI_A64_UBFX, w, loc,
                        mop_vreg_def(dst0), mop_vreg_use(rs));
                    u.aux_id    = 1u; /* ubfiz */
                    u.aux_width = ulsb;
                    u.aux_lane2 = uwidth;
                    emit(c, u);
                    return true;
                }
            }
            if (inst->op == PIR_OP_OR) {
                PirInstId shr_id = PIR_INVALID_ID, shl_id = PIR_INVALID_ID;
                PirOperand flo, fhi;
                uint8_t fk = 0u;
                if (try_match_funnel_or(c->fn, c->val_uses, cur_pir_blk, inst,
                                        &shr_id, &shl_id, &flo, &fhi, &fk) &&
                    c->inst_fused[shr_id] && c->inst_fused[shl_id]) {
                    MVReg r_hi = mat_op(c, &fhi, loc);
                    MVReg r_lo = mat_op(c, &flo, loc);
                    emit(c, minst_make_4(MI_A64_EXTR, w, loc,
                        mop_vreg_def(dst0), mop_vreg_use(r_hi), mop_vreg_use(r_lo),
                        mop_imm((int64_t)fk)));
                    return true;
                }
            }
            {
                PirOperand la, lb;
                uint8_t laux = 0u, llane2 = 0u, lsh = 0u;
                PirInstId lfids[2];
                uint32_t lnf = 0u;
                if (try_match_shifted_logic(c->fn, c->val_uses, c->inst_fused, NULL, true,
                                            cur_pir_blk, inst, &la, &lb, &laux, &llane2, &lsh,
                                            lfids, &lnf)) {
                    if (inst->op == PIR_OP_XOR && laux == 0u) {
                        uint32_t lbits = (w <= 4u) ? 32u : 64u;
                        uint64_t lfull = (lbits == 64u) ? UINT64_MAX : 0xFFFFFFFFULL;
                        uint64_t la_c = 0u;
                        if (eval_const_int_op(c->fn, &la, &la_c) && (la_c & lfull) == lfull) {
                            MVReg rb = mat_op(c, &lb, loc);
                            MInst mv = minst_make_3(MI_A64_ORR_RR, w, loc,
                                mop_vreg_def(dst0), mop_preg_use(A64_XZR), mop_vreg_use(rb));
                            mv.aux_id    = 2u;
                            mv.aux_lane2 = llane2;
                            mv.aux_width = lsh;
                            emit(c, mv);
                            return true;
                        }
                    }
                    MVReg ra = mat_op(c, &la, loc);
                    MVReg rb = mat_op(c, &lb, loc);
                    MOpcode mop = (inst->op == PIR_OP_AND) ? MI_A64_AND_RR
                                : (inst->op == PIR_OP_OR)  ? MI_A64_ORR_RR : MI_A64_EOR_RR;
                    MInst m = minst_make_3(mop, w, loc,
                        mop_vreg_def(dst0), mop_vreg_use(ra), mop_vreg_use(rb));
                    m.aux_id    = laux;
                    m.aux_lane2 = llane2;
                    m.aux_width = lsh;
                    emit(c, m);
                    return true;
                }
            }
            {
                uint32_t bits = (w <= 4u) ? 32u : 64u;
                uint64_t full = (bits == 64u) ? UINT64_MAX : ((UINT64_C(1) << bits) - 1u);
                uint64_t imm_v = 0u;
                if (inst->op == PIR_OP_XOR) {
                    const PirOperand *not_op = NULL;
                    if (eval_const_int_op(c->fn, &inst->operands[1], &imm_v) &&
                        (imm_v & full) == full) {
                        not_op = &inst->operands[0];
                    } else if (eval_const_int_op(c->fn, &inst->operands[0], &imm_v) &&
                               (imm_v & full) == full) {
                        not_op = &inst->operands[1];
                    }
                    if (not_op) {
                        MVReg a = mat_op(c, not_op, loc);
                        MInst mv = minst_make_3(MI_A64_ORR_RR, w, loc,
                            mop_vreg_def(dst0), mop_preg_use(A64_XZR), mop_vreg_use(a));
                        mv.aux_id = 2u;
                        emit(c, mv);
                        return true;
                    }
                }
                const PirOperand *other_op = NULL;
                if (eval_const_int_op(c->fn, &inst->operands[1], &imm_v) &&
                    is_arm64_bitmask_imm(imm_v, w)) {
                    other_op = &inst->operands[0];
                } else if (eval_const_int_op(c->fn, &inst->operands[0], &imm_v) &&
                           is_arm64_bitmask_imm(imm_v, w)) {
                    other_op = &inst->operands[1];
                }
                if (other_op) {
                    MVReg a = mat_op(c, other_op, loc);
                    MOpcode mop = (inst->op == PIR_OP_AND) ? MI_A64_AND_RI
                                : (inst->op == PIR_OP_OR)  ? MI_A64_ORR_RI : MI_A64_EOR_RI;
                    MInst m = minst_make_3(mop, w, loc,
                        mop_vreg_def(dst0), mop_vreg_use(a), mop_imm((int64_t)(imm_v & full)));
                    emit(c, m);
                    return true;
                }
            }
            MVReg a = mat_op(c, &inst->operands[0], loc);
            MVReg b = mat_op(c, &inst->operands[1], loc);
            MOpcode mop = (inst->op == PIR_OP_AND) ? MI_A64_AND_RR
                        : (inst->op == PIR_OP_OR)  ? MI_A64_ORR_RR : MI_A64_EOR_RR;
            emit(c, minst_make_3(mop, w, loc, mop_vreg_def(dst0), mop_vreg_use(a), mop_vreg_use(b)));
            return true;
        }

        case PIR_OP_SHL: case PIR_OP_SHR: case PIR_OP_SAR: {
            if (inst->ty.kind == PIR_TYPE_VECTOR) {
                PirVecType vt = inst->ty.u.vec;
                MVecArr arr = pir_isel_vec_to_arr(vt);
                uint8_t vb  = (uint8_t)(pir_vec_bits(vt) / 8u);
                uint32_t ebits = pir_scalar_bits(pir_vec_elem_scalar(vt), 8u);
                MVReg a = mat_op(c, &inst->operands[0], loc);
                uint64_t splat_cv = 0u;
                if ((inst->flags & PIR_FLAG_TRAP) == 0u &&
                    a64_eval_vec_splat_u64(c->fn, &inst->operands[1], &splat_cv)) {
                    uint64_t elem_mask = (ebits == 64u) ? UINT64_MAX : ((UINT64_C(1) << ebits) - 1u);
                    uint64_t lane_val  = splat_cv & elem_mask;
                    uint64_t amt       = lane_val & (uint64_t)(ebits - 1u);
                    if (amt == 0u) {
                        emit(c, minst_make_2(MI_COPY, vb, loc, mop_vreg_def(dst0), mop_vreg_use(a)));
                        return true;
                    }
                    if (inst->op == PIR_OP_SHL && amt == 1u) {
                        MInst addv = minst_make_3(MI_A64_VADD, vb, loc,
                            mop_vreg_def(dst0), mop_vreg_use(a), mop_vreg_use(a));
                        addv.arr = arr;
                        emit(c, addv);
                        return true;
                    }
                    MOpcode sh_op = (inst->op == PIR_OP_SHL) ? MI_A64_VSHL_IMM
                                  : (inst->op == PIR_OP_SHR) ? MI_A64_VSHR_U_IMM
                                                             : MI_A64_VSHR_S_IMM;
                    MInst sh = minst_make_3(sh_op, vb, loc,
                        mop_vreg_def(dst0), mop_vreg_use(a), mop_imm((int64_t)amt));
                    sh.arr = arr;
                    emit(c, sh);
                    return true;
                }
                MVReg b = mat_op(c, &inst->operands[1], loc);
                if ((inst->flags & PIR_FLAG_TRAP) != 0u) {
                    PirType el_ty = pir_type_scalar(pir_vec_elem_scalar(vt));
                    uint32_t lanes = pir_vec_lanes(vt);
                    uint8_t ew = pir_type_vreg_bytes(el_ty);
                    for (uint32_t l = 0u; l < lanes; ++l) {
                        MVReg lb = new_gp(c, ew);
                        emit_vec_lane_extract(c, lb, b, vt, l, loc);
                        lb = normalize_int(c, lb, el_ty, false, loc);
                        emit(c, minst_make_2(MI_A64_CMP_RI, ew, loc,
                            mop_vreg_use(lb), mop_imm((int64_t)ebits)));
                        emit_cond_trap(c, MCOND_CS, loc);
                    }
                }
                /* Mask shift amounts mod ebits unless already proven in [0, ebits-1]
                 * (caching mask & masked/negated count per block). */
                bool is_right = (inst->op == PIR_OP_SHR || inst->op == PIR_OP_SAR);
                bool proven_in_range = a64_vec_shift_amt_in_range(c->fn, &inst->operands[1], ebits, 0);
                bool skip_mask = proven_in_range ||
                                 ((inst->flags & (PIR_FLAG_UNSAFE | PIR_FLAG_TRAP)) != 0u);
                MVReg sh_v = MVREG_NONE;
                if (skip_mask && !is_right) {
                    sh_v = b;
                } else {
                    for (uint32_t ci = 0u; ci < c->vsh_cnt_len; ++ci) {
                        if (c->vsh_cnt_cache[ci].src == b &&
                            c->vsh_cnt_cache[ci].vb == vb &&
                            c->vsh_cnt_cache[ci].arr == (uint8_t)arr &&
                            c->vsh_cnt_cache[ci].is_right == is_right &&
                            (skip_mask || c->vsh_cnt_cache[ci].masked)) {
                            sh_v = c->vsh_cnt_cache[ci].vreg;
                            break;
                        }
                    }
                }
                if (sh_v == MVREG_NONE) {
                    if (skip_mask) {
                        sh_v = b;
                    } else {
                        MVReg msk_v = MVREG_NONE;
                        for (uint32_t mi = 0u; mi < c->vsh_msk_len; ++mi) {
                            if (c->vsh_msk_cache[mi].vb == vb &&
                                c->vsh_msk_cache[mi].arr == (uint8_t)arr) {
                                msk_v = c->vsh_msk_cache[mi].vreg;
                                break;
                            }
                        }
                        if (msk_v == MVREG_NONE) {
                            MVReg msk_s = new_gp(c, ebits == 64u ? 8u : 4u);
                            emit_imm_gp(c, msk_s, ebits - 1u, ebits == 64u ? 8u : 4u, loc);
                            msk_v = new_fp(c, vb);
                            MInst dp = minst_make(MI_A64_VDUP_GP, vb, loc);
                            dp.arr = arr; dp.op_count = 2u;
                            dp.ops[0] = mop_vreg_def(msk_v); dp.ops[1] = mop_vreg_use(msk_s);
                            emit(c, dp);
                            if (c->vsh_msk_len < 4u) {
                                c->vsh_msk_cache[c->vsh_msk_len].vb   = vb;
                                c->vsh_msk_cache[c->vsh_msk_len].arr  = (uint8_t)arr;
                                c->vsh_msk_cache[c->vsh_msk_len].vreg = msk_v;
                                c->vsh_msk_len++;
                            }
                        }
                        sh_v = new_fp(c, vb);
                        MInst an = minst_make(MI_A64_VAND, vb, loc);
                        an.arr = (vb == 8u) ? MARR_8B : MARR_16B;
                        an.op_count = 3u;
                        an.ops[0] = mop_vreg_def(sh_v);
                        an.ops[1] = mop_vreg_use(b);
                        an.ops[2] = mop_vreg_use(msk_v);
                        emit(c, an);
                    }
                    if (is_right) {
                        /* NEON right shift uses negative shift count in sshl/ushl */
                        MVReg neg_v = new_fp(c, vb);
                        MInst ng = minst_make(MI_A64_VNEG, vb, loc);
                        ng.arr = arr; ng.op_count = 2u;
                        ng.ops[0] = mop_vreg_def(neg_v); ng.ops[1] = mop_vreg_use(sh_v);
                        emit(c, ng);
                        sh_v = neg_v;
                    }
                    if (c->vsh_cnt_len < 4u) {
                        c->vsh_cnt_cache[c->vsh_cnt_len].src      = b;
                        c->vsh_cnt_cache[c->vsh_cnt_len].vb       = vb;
                        c->vsh_cnt_cache[c->vsh_cnt_len].arr      = (uint8_t)arr;
                        c->vsh_cnt_cache[c->vsh_cnt_len].is_right = is_right;
                        c->vsh_cnt_cache[c->vsh_cnt_len].masked   = (!skip_mask || proven_in_range);
                        c->vsh_cnt_cache[c->vsh_cnt_len].vreg     = sh_v;
                        c->vsh_cnt_len++;
                    }
                }
                MInst sh = minst_make(inst->op == PIR_OP_SAR ? MI_A64_VSHL_S : MI_A64_VSHL_U, vb, loc);
                sh.arr = arr; sh.op_count = 3u;
                sh.ops[0] = mop_vreg_def(dst0); sh.ops[1] = mop_vreg_use(a); sh.ops[2] = mop_vreg_use(sh_v);
                emit(c, sh);
                return true;
            }
            uint32_t bits = pir_scalar_bits(inst->ty.u.scalar, 8u);
            uint8_t w     = pir_type_vreg_bytes(inst->ty);
            MVReg a = mat_op(c, &inst->operands[0], loc);
            if (inst->op == PIR_OP_SHR) a = normalize_int(c, a, inst->ty, false, loc);
            else if (inst->op == PIR_OP_SAR) a = normalize_int(c, a, inst->ty, true, loc);

            if ((inst->flags & PIR_FLAG_TRAP) != 0u) {
                MVReg b = normalize_int(c, mat_op(c, &inst->operands[1], loc), inst->ty, false, loc);
                emit(c, minst_make_2(MI_A64_CMP_RI, w, loc, mop_vreg_use(b), mop_imm((int64_t)bits)));
                emit_cond_trap(c, MCOND_CS, loc);
                MOpcode mop = (inst->op == PIR_OP_SHL) ? MI_A64_LSL_RR
                            : (inst->op == PIR_OP_SHR) ? MI_A64_LSR_RR : MI_A64_ASR_RR;
                emit(c, minst_make_3(mop, w, loc, mop_vreg_def(dst0), mop_vreg_use(a), mop_vreg_use(b)));
                return true;
            }

            if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                uint64_t amt = pir_isel_eval_imm_u64(&inst->operands[1]) & (uint64_t)(bits - 1u);
                if (amt == 0u) {
                    /* Width-4 MOV_RR clears upper 32 bits (preserving is_already_zext_i32 invariant). */
                    emit(c, minst_make_2(w <= 4u ? MI_A64_MOV_RR : MI_COPY, w <= 4u ? 4u : 8u, loc,
                                         mop_vreg_def(dst0), mop_vreg_use(a)));
                } else {
                    MOpcode mop = (inst->op == PIR_OP_SHL) ? MI_A64_LSL_RI
                                : (inst->op == PIR_OP_SHR) ? MI_A64_LSR_RI : MI_A64_ASR_RI;
                    emit(c, minst_make_3(mop, w, loc,
                        mop_vreg_def(dst0), mop_vreg_use(a), mop_imm((int64_t)amt)));
                }
                return true;
            }
            MVReg b = MVREG_NONE;
            PirOperand sh_src, sh_add_rhs;
            uint8_t sh_add_w = 0u;
            bool sh_neg = false;
            PirInstId sh_fids[4];
            uint32_t sh_nf = 0u;
            if ((bits == 32u || bits == 64u) &&
                try_match_shift_amt_elide(c->fn, c->val_uses, c->inst_fused, NULL, true,
                                          cur_pir_blk, inst, &sh_src, &sh_add_rhs, &sh_add_w,
                                          &sh_neg, sh_fids, &sh_nf)) {
                MVReg raw_b = mat_op(c, &sh_src, loc);
                if (sh_add_w > 0u) {
                    MVReg sum_b = new_gp(c, sh_add_w);
                    if (sh_add_rhs.kind == PIR_OPER_IMM_INT &&
                        !sh_add_rhs.u.imm_int.is_negative &&
                        sh_add_rhs.u.imm_int.hi == 0u &&
                        a64_is_addsub_uimm(sh_add_rhs.u.imm_int.lo)) {
                        emit(c, minst_make_3(MI_A64_ADD_RI, sh_add_w, loc,
                            mop_vreg_def(sum_b), mop_vreg_use(raw_b),
                            mop_imm((int64_t)sh_add_rhs.u.imm_int.lo)));
                    } else {
                        MVReg rb2 = mat_op(c, &sh_add_rhs, loc);
                        emit(c, minst_make_3(MI_A64_ADD_RR, sh_add_w, loc,
                            mop_vreg_def(sum_b), mop_vreg_use(raw_b), mop_vreg_use(rb2)));
                    }
                    raw_b = sum_b;
                }
                if (sh_neg) {
                    uint8_t nw = (sh_add_w > 0u) ? sh_add_w
                               : (sh_src.kind == PIR_OPER_VAL &&
                                  sh_src.u.val < c->fn->values.len &&
                                  c->mf->vregs.data[c->val_vreg[sh_src.u.val]].byte_size <= 4u)
                               ? 4u : w;
                    MVReg neg_b = new_gp(c, nw);
                    MInst neg = minst_make_3(MI_A64_SUB_RR, nw, loc,
                        mop_vreg_def(neg_b), mop_preg_use(A64_XZR), mop_vreg_use(raw_b));
                    neg.aux_id = 1u;
                    emit(c, neg);
                    b = neg_b;
                } else {
                    b = raw_b;
                }
            } else {
                /* Even for multi-use or cross-block `and(x, mask)` with redundant shift mask,
                 * bypass the mask directly without fusing it (shortens data-dep chain). */
                PirOperand amt_op = inst->operands[1];
                if ((bits == 32u || bits == 64u) && amt_op.kind == PIR_OPER_VAL &&
                    amt_op.u.val < c->fn->values.len) {
                    uint64_t sh_mask = (uint64_t)(bits - 1u);
                    PirInstId adid = c->fn->values.data[amt_op.u.val].def_inst;
                    if (adid != PIR_INVALID_ID && !c->inst_fused[adid]) {
                        const PirInst *adi = &c->fn->insts.data[adid];
                        if (adi->op == PIR_OP_AND && adi->operand_count == 2u &&
                            adi->ty.kind == PIR_TYPE_SCALAR && !pir_scalar_is_float(adi->ty.u.scalar)) {
                            uint64_t kv = 0u;
                            if (adi->operands[0].kind == PIR_OPER_VAL &&
                                eval_const_int_op(c->fn, &adi->operands[1], &kv) &&
                                (kv & sh_mask) == sh_mask &&
                                !a64_val_def_is_fused(c->fn, c->inst_fused, &adi->operands[0])) {
                                amt_op = adi->operands[0];
                            } else if (adi->operands[1].kind == PIR_OPER_VAL &&
                                       eval_const_int_op(c->fn, &adi->operands[0], &kv) &&
                                       (kv & sh_mask) == sh_mask &&
                                       !a64_val_def_is_fused(c->fn, c->inst_fused, &adi->operands[1])) {
                                amt_op = adi->operands[1];
                            }
                        }
                    }
                }
                b = mat_op(c, &amt_op, loc);
            }
            if (bits < 32u) {
                MVReg msk = new_gp(c, 4u);
                emit_imm_gp(c, msk, bits - 1u, 4u, loc);
                MVReg bm = new_gp(c, 4u);
                emit(c, minst_make_3(MI_A64_AND_RR, 4u, loc,
                    mop_vreg_def(bm), mop_vreg_use(b), mop_vreg_use(msk)));
                b = bm;
            }
            MOpcode mop = (inst->op == PIR_OP_SHL) ? MI_A64_LSL_RR
                        : (inst->op == PIR_OP_SHR) ? MI_A64_LSR_RR : MI_A64_ASR_RR;
            emit(c, minst_make_3(mop, w, loc, mop_vreg_def(dst0), mop_vreg_use(a), mop_vreg_use(b)));
            return true;
        }

        case PIR_OP_CLZ: {
            uint32_t bits = pir_scalar_bits(inst->ty.u.scalar, 8u);
            uint8_t w = pir_type_vreg_bytes(inst->ty);
            MVReg a = normalize_int(c, mat_op(c, &inst->operands[0], loc), inst->ty, false, loc);
            if (bits < 32u) {
                MVReg t = new_gp(c, 4u);
                emit(c, minst_make_2(MI_A64_CLZ, 4u, loc, mop_vreg_def(t), mop_vreg_use(a)));
                emit(c, minst_make_3(MI_A64_SUB_RI, 4u, loc,
                    mop_vreg_def(dst0), mop_vreg_use(t), mop_imm((int64_t)(32u - bits))));
            } else {
                emit(c, minst_make_2(MI_A64_CLZ, w, loc, mop_vreg_def(dst0), mop_vreg_use(a)));
            }
            return true;
        }

        case PIR_OP_CTZ: {
            uint32_t bits = pir_scalar_bits(inst->ty.u.scalar, 8u);
            uint8_t w = pir_type_vreg_bytes(inst->ty);
            MVReg a = mat_op(c, &inst->operands[0], loc);
            if (bits < 32u) {
                /* Set sentinel bit at position `bits` so rbit+clz returns `bits` when low bits are 0. */
                MVReg sbit = new_gp(c, 4u);
                emit_imm_gp(c, sbit, (uint64_t)1u << bits, 4u, loc);
                MVReg ao = new_gp(c, 4u);
                emit(c, minst_make_3(MI_A64_ORR_RR, 4u, loc,
                    mop_vreg_def(ao), mop_vreg_use(a), mop_vreg_use(sbit)));
                a = ao;
            }
            MVReg rb = new_gp(c, w);
            emit(c, minst_make_2(MI_A64_RBIT, w, loc, mop_vreg_def(rb), mop_vreg_use(a)));
            emit(c, minst_make_2(MI_A64_CLZ, w, loc, mop_vreg_def(dst0), mop_vreg_use(rb)));
            return true;
        }

        case PIR_OP_POPCNT: {
            uint8_t w = pir_type_vreg_bytes(inst->ty);
            MVReg a = normalize_int(c, mat_op(c, &inst->operands[0], loc), inst->ty, false, loc);
            MVReg a64 = a;
            if (w == 4u) {
                /* Zero-extend w -> x via mov w, w (writes 32-bit clearing upper 32 bits!). */
                a64 = new_gp(c, 8u);
                emit(c, minst_make_2(MI_A64_MOV_RR, 4u, loc, mop_vreg_def(a64), mop_vreg_use(a)));
            }
            MVReg f0 = new_fp(c, 8u), f1 = new_fp(c, 8u), f2 = new_fp(c, 8u);
            emit(c, minst_make_2(MI_A64_FMOV_G2F, 8u, loc, mop_vreg_def(f0), mop_vreg_use(a64)));
            emit(c, minst_make_2(MI_A64_VCNT, 8u, loc, mop_vreg_def(f1), mop_vreg_use(f0)));
            MInst av = minst_make_2(MI_A64_VADDV, 8u, loc, mop_vreg_def(f2), mop_vreg_use(f1));
            av.arr = MARR_8B;
            emit(c, av);
            MInst ex = minst_make(MI_A64_VUMOV, 4u, loc);
            ex.arr = MARR_8B; ex.aux_width = 0u;
            ex.op_count = 2u; ex.ops[0] = mop_vreg_def(dst0); ex.ops[1] = mop_vreg_use(f2);
            emit(c, ex);
            return true;
        }

        case PIR_OP_BSWAP: {
            MVReg a = mat_op(c, &inst->operands[0], loc);
            if (inst->ty.u.scalar == PIR_SCALAR_I16) {
                if (is_already_zext_subword(c->fn, &inst->operands[0], inst->ty)) {
                    emit(c, minst_make_2(MI_A64_REV16, 4u, loc, mop_vreg_def(dst0), mop_vreg_use(a)));
                } else {
                    MVReg t = new_gp(c, 4u);
                    emit(c, minst_make_2(MI_A64_REV16, 4u, loc, mop_vreg_def(t), mop_vreg_use(a)));
                    emit(c, minst_make_2(MI_A64_UXTH, 4u, loc, mop_vreg_def(dst0), mop_vreg_use(t)));
                }
            } else {
                uint8_t w = pir_type_vreg_bytes(inst->ty);
                emit(c, minst_make_2(MI_A64_REV, w, loc, mop_vreg_def(dst0), mop_vreg_use(a)));
            }
            return true;
        }

        case PIR_OP_FADD: case PIR_OP_FSUB: case PIR_OP_FMUL: case PIR_OP_FDIV: {
            MVReg a = mat_op(c, &inst->operands[0], loc);
            MVReg b = mat_op(c, &inst->operands[1], loc);
            if (inst->ty.kind == PIR_TYPE_VECTOR) {
                MOpcode mop = (inst->op == PIR_OP_FADD) ? MI_A64_VFADD
                            : (inst->op == PIR_OP_FSUB) ? MI_A64_VFSUB
                            : (inst->op == PIR_OP_FMUL) ? MI_A64_VFMUL : MI_A64_VFDIV;
                MInst v = minst_make(mop, pir_type_vreg_bytes(inst->ty), loc);
                v.arr = pir_isel_vec_to_arr(inst->ty.u.vec);
                v.op_count = 3u; v.ops[0] = mop_vreg_def(dst0); v.ops[1] = mop_vreg_use(a); v.ops[2] = mop_vreg_use(b);
                emit(c, v);
            } else {
                MOpcode mop = (inst->op == PIR_OP_FADD) ? MI_A64_FADD
                            : (inst->op == PIR_OP_FSUB) ? MI_A64_FSUB
                            : (inst->op == PIR_OP_FMUL) ? MI_A64_FMUL : MI_A64_FDIV;
                emit(c, minst_make_3(mop, pir_type_vreg_bytes(inst->ty), loc,
                    mop_vreg_def(dst0), mop_vreg_use(a), mop_vreg_use(b)));
            }
            return true;
        }

        case PIR_OP_ROTL: case PIR_OP_ROTR: {
            uint8_t w = pir_type_vreg_bytes(inst->ty);
            uint32_t bits = (uint32_t)w * 8u;
            MVReg a = mat_op(c, &inst->operands[0], loc);
            if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                uint32_t amt = (uint32_t)(pir_isel_eval_imm_u64(&inst->operands[1]) & (uint64_t)(bits - 1u));
                if (amt == 0u) {
                    emit(c, minst_make_2(w <= 4u ? MI_A64_MOV_RR : MI_COPY, w <= 4u ? 4u : 8u, loc,
                                         mop_vreg_def(dst0), mop_vreg_use(a)));
                } else {
                    uint32_t ror_amt = (inst->op == PIR_OP_ROTL) ? (bits - amt) : amt;
                    emit(c, minst_make_3(MI_A64_ROR_RI, w, loc,
                        mop_vreg_def(dst0), mop_vreg_use(a), mop_imm((int64_t)ror_amt)));
                }
            } else {
                MVReg b = mat_op(c, &inst->operands[1], loc);
                MVReg amt_r = b;
                if (inst->op == PIR_OP_ROTL) {
                    amt_r = new_gp(c, w);
                    MInst neg = minst_make_3(MI_A64_SUB_RR, w, loc,
                        mop_vreg_def(amt_r), mop_preg_use(A64_XZR), mop_vreg_use(b));
                    neg.aux_id = 1u; /* neg (sub dst, wzr/xzr, b) */
                    emit(c, neg);
                }
                emit(c, minst_make_3(MI_A64_ROR_RR, w, loc,
                    mop_vreg_def(dst0), mop_vreg_use(a), mop_vreg_use(amt_r)));
            }
            return true;
        }

        case PIR_OP_BITREV: {
            uint8_t w = pir_type_vreg_bytes(inst->ty);
            MVReg a = mat_op(c, &inst->operands[0], loc);
            emit(c, minst_make_2(MI_A64_RBIT, w, loc, mop_vreg_def(dst0), mop_vreg_use(a)));
            return true;
        }

        case PIR_OP_FABS: case PIR_OP_FSQRT:
        case PIR_OP_FLOOR: case PIR_OP_CEIL: case PIR_OP_FTRUNC: case PIR_OP_ROUND: {
            uint8_t w = pir_type_vreg_bytes(inst->ty);
            MVReg a = mat_op(c, &inst->operands[0], loc);
            if (inst->op == PIR_OP_FABS && inst->ty.kind == PIR_TYPE_VECTOR) {
                MInst va = minst_make_2(MI_A64_VFABS, w, loc, mop_vreg_def(dst0), mop_vreg_use(a));
                va.arr = pir_isel_vec_to_arr(inst->ty.u.vec);
                emit(c, va);
                return true;
            }
            MOpcode mop = (inst->op == PIR_OP_FABS)   ? MI_A64_FABS
                        : (inst->op == PIR_OP_FSQRT)  ? MI_A64_FSQRT
                        : (inst->op == PIR_OP_FLOOR)  ? MI_A64_FRINTM
                        : (inst->op == PIR_OP_CEIL)   ? MI_A64_FRINTP
                        : (inst->op == PIR_OP_FTRUNC) ? MI_A64_FRINTZ : MI_A64_FRINTA;
            emit(c, minst_make_2(mop, w, loc, mop_vreg_def(dst0), mop_vreg_use(a)));
            return true;
        }

        case PIR_OP_FMIN: case PIR_OP_FMAX: {
            uint8_t w = pir_type_vreg_bytes(inst->ty);
            MVReg a = mat_op(c, &inst->operands[0], loc);
            MVReg b = mat_op(c, &inst->operands[1], loc);
            emit(c, minst_make_3(inst->op == PIR_OP_FMIN ? MI_A64_FMINNM : MI_A64_FMAXNM, w, loc,
                mop_vreg_def(dst0), mop_vreg_use(a), mop_vreg_use(b)));
            return true;
        }

        case PIR_OP_FMA: {
            uint8_t w = pir_type_vreg_bytes(inst->ty);
            PirOperand op0 = inst->operands[0];
            PirOperand op1 = inst->operands[1];
            PirOperand op2 = inst->operands[2];
            bool neg_prod = false;
            bool neg_acc  = false;
            if (op0.kind == PIR_OPER_VAL && op0.u.val < c->fn->values.len) {
                PirInstId d0 = c->fn->values.data[op0.u.val].def_inst;
                if (d0 != PIR_INVALID_ID && c->inst_fused[d0] &&
                    c->fn->insts.data[d0].op == PIR_OP_FNEG) {
                    op0 = c->fn->insts.data[d0].operands[0];
                    neg_prod = !neg_prod;
                }
            }
            if (op1.kind == PIR_OPER_VAL && op1.u.val < c->fn->values.len) {
                PirInstId d1 = c->fn->values.data[op1.u.val].def_inst;
                if (d1 != PIR_INVALID_ID && c->inst_fused[d1] &&
                    c->fn->insts.data[d1].op == PIR_OP_FNEG) {
                    op1 = c->fn->insts.data[d1].operands[0];
                    neg_prod = !neg_prod;
                }
            }
            if (inst->ty.kind != PIR_TYPE_VECTOR &&
                op2.kind == PIR_OPER_VAL && op2.u.val < c->fn->values.len) {
                PirInstId d2 = c->fn->values.data[op2.u.val].def_inst;
                if (d2 != PIR_INVALID_ID && c->inst_fused[d2] &&
                    c->fn->insts.data[d2].op == PIR_OP_FNEG) {
                    op2 = c->fn->insts.data[d2].operands[0];
                    neg_acc = true;
                }
            }
            MVReg a  = mat_op(c, &op0, loc);
            MVReg b  = mat_op(c, &op1, loc);
            MVReg cv = mat_op(c, &op2, loc);
            if (inst->ty.kind == PIR_TYPE_VECTOR) {
                emit(c, minst_make_2(MI_COPY, w, loc, mop_vreg_def(dst0), mop_vreg_use(cv)));
                MInst v = minst_make_3(MI_A64_VFMLA, w, loc,
                    mop_vreg_defuse(dst0), mop_vreg_use(a), mop_vreg_use(b));
                v.arr    = pir_isel_vec_to_arr(inst->ty.u.vec);
                v.aux_id = neg_prod ? 1u : 0u;
                emit(c, v);
            } else {
                MInst fm = minst_make_4(MI_A64_FMADD, w, loc,
                    mop_vreg_def(dst0), mop_vreg_use(a), mop_vreg_use(b), mop_vreg_use(cv));
                fm.aux_id = (!neg_prod && !neg_acc) ? 0u
                          : ( neg_prod && !neg_acc) ? 1u
                          : (!neg_prod &&  neg_acc) ? 2u : 3u;
                emit(c, fm);
            }
            return true;
        }

        case PIR_OP_FNEG: {
            MVReg a = mat_op(c, &inst->operands[0], loc);
            if (inst->ty.kind == PIR_TYPE_VECTOR) {
                MInst v = minst_make(MI_A64_VFNEG, pir_type_vreg_bytes(inst->ty), loc);
                v.arr = pir_isel_vec_to_arr(inst->ty.u.vec);
                v.op_count = 2u; v.ops[0] = mop_vreg_def(dst0); v.ops[1] = mop_vreg_use(a);
                emit(c, v);
            } else {
                emit(c, minst_make_2(MI_A64_FNEG, pir_type_vreg_bytes(inst->ty), loc,
                    mop_vreg_def(dst0), mop_vreg_use(a)));
            }
            return true;
        }

        case PIR_OP_CMP_EQ:   case PIR_OP_CMP_NE:
        case PIR_OP_CMP_LT_S: case PIR_OP_CMP_LT_U:
        case PIR_OP_CMP_LE_S: case PIR_OP_CMP_LE_U:
        case PIR_OP_CMP_GT_S: case PIR_OP_CMP_GT_U:
        case PIR_OP_CMP_GE_S: case PIR_OP_CMP_GE_U: {
            if (inst->ty.kind == PIR_TYPE_VECTOR) {
                MVReg a = mat_op(c, &inst->operands[0], loc);
                MVReg b = mat_op(c, &inst->operands[1], loc);
                emit_vec_cmp(c, inst->op, dst0, a, b, inst->ty.u.vec, loc);
                return true;
            }
            emit_scalar_int_cmp_flags(c, inst, loc);
            emit(c, minst_make_2(MI_A64_CSET, 4u, loc,
                mop_vreg_def(dst0), mop_cond(pir_isel_icmp_to_mcond(inst->op))));
            c->last_flags_cmp_id = iid;
            return true;
        }

        case PIR_OP_FCMP_OEQ: case PIR_OP_FCMP_ONE: case PIR_OP_FCMP_OLT:
        case PIR_OP_FCMP_OLE: case PIR_OP_FCMP_OGT: case PIR_OP_FCMP_OGE:
        case PIR_OP_FCMP_UEQ: case PIR_OP_FCMP_UNE: case PIR_OP_FCMP_ULT:
        case PIR_OP_FCMP_ULE: case PIR_OP_FCMP_UGT: case PIR_OP_FCMP_UGE: {
            MVReg a = mat_op(c, &inst->operands[0], loc);
            MVReg b = mat_op(c, &inst->operands[1], loc);
            if (inst->ty.kind == PIR_TYPE_VECTOR) {
                emit_vec_cmp(c, inst->op, dst0, a, b, inst->ty.u.vec, loc);
                return true;
            }
            uint8_t fw = pir_type_vreg_bytes(inst->ty);
            emit(c, minst_make_2(MI_A64_FCMP, fw, loc, mop_vreg_use(a), mop_vreg_use(b)));
            MCond sc;
            if (fcmp_single_cond(inst->op, &sc)) {
                emit(c, minst_make_2(MI_A64_CSET, 4u, loc, mop_vreg_def(dst0), mop_cond(sc)));
                c->last_flags_cmp_id = iid;
            } else if (inst->op == PIR_OP_FCMP_ONE) {
                /* Ordered AND not equal: (mi || gt) */
                MVReg t1 = new_gp(c, 4u), t2 = new_gp(c, 4u);
                emit(c, minst_make_2(MI_A64_CSET, 4u, loc, mop_vreg_def(t1), mop_cond(MCOND_MI)));
                emit(c, minst_make_2(MI_A64_CSET, 4u, loc, mop_vreg_def(t2), mop_cond(MCOND_GT)));
                emit(c, minst_make_3(MI_A64_ORR_RR, 4u, loc,
                    mop_vreg_def(dst0), mop_vreg_use(t1), mop_vreg_use(t2)));
            } else {
                /* UEQ: unordered OR equal (eq || vs) */
                MVReg t1 = new_gp(c, 4u), t2 = new_gp(c, 4u);
                emit(c, minst_make_2(MI_A64_CSET, 4u, loc, mop_vreg_def(t1), mop_cond(MCOND_EQ)));
                emit(c, minst_make_2(MI_A64_CSET, 4u, loc, mop_vreg_def(t2), mop_cond(MCOND_VS)));
                emit(c, minst_make_3(MI_A64_ORR_RR, 4u, loc,
                    mop_vreg_def(dst0), mop_vreg_use(t1), mop_vreg_use(t2)));
            }
            return true;
        }

        case PIR_OP_SELECT: {
            if (inst->ty.kind == PIR_TYPE_VECTOR) {
                PirInstId vcmp_id = PIR_INVALID_ID, vneg_id = PIR_INVALID_ID;
                PirOperand abs_d;
                if (try_match_vec_abs(c->fn, c->val_uses, cur_pir_blk, inst,
                                      &vcmp_id, &vneg_id, &abs_d) &&
                    c->inst_fused[vcmp_id] && c->inst_fused[vneg_id]) {
                    PirInstId sub_id = PIR_INVALID_ID, za_id = PIR_INVALID_ID, zb_id = PIR_INVALID_ID;
                    PirOperand a8_op, b8_op;
                    if (inst->ty.u.vec == PIR_VEC_V8I16 &&
                        try_match_vec_u8_sad(c->fn, c->val_uses, cur_pir_blk, &abs_d,
                                             &sub_id, &za_id, &zb_id, &a8_op, &b8_op) &&
                        c->inst_fused[sub_id] && c->inst_fused[za_id] && c->inst_fused[zb_id]) {
                        MVReg ra8 = mat_op(c, &a8_op, loc);
                        MVReg rb8 = mat_op(c, &b8_op, loc);
                        emit(c, minst_make_3(MI_A64_VUABDL, 16u, loc,
                            mop_vreg_def(dst0), mop_vreg_use(ra8), mop_vreg_use(rb8)));
                        return true;
                    }
                    uint8_t vb = pir_type_vreg_bytes(inst->ty);
                    MVReg rd = mat_op(c, &abs_d, loc);
                    MInst va = minst_make_2(MI_A64_VABS, vb, loc, mop_vreg_def(dst0), mop_vreg_use(rd));
                    va.arr = pir_isel_vec_to_arr(inst->ty.u.vec);
                    emit(c, va);
                    return true;
                }
                PirOperand us_a, us_b;
                if (try_match_vec_usub_sat_select(c->fn, c->val_uses, c->inst_fused, NULL,
                                                  cur_pir_blk, inst, &us_a, &us_b, NULL, NULL)) {
                    uint8_t vb = pir_type_vreg_bytes(inst->ty);
                    MVReg ra = mat_op(c, &us_a, loc);
                    MVReg rb = mat_op(c, &us_b, loc);
                    MInst v = minst_make_3(MI_A64_VUQSUB, vb, loc,
                        mop_vreg_def(dst0), mop_vreg_use(ra), mop_vreg_use(rb));
                    v.arr = pir_isel_vec_to_arr(inst->ty.u.vec);
                    emit(c, v);
                    return true;
                }
                {
                    MOpcode mm_op = MI_NOP;
                    PirOperand mm_s1, mm_s2;
                    if (try_match_a64_vec_minmax_select(c->fn, c->inst_fused, cur_pir_blk, inst,
                                                        NULL, &mm_op, &mm_s1, &mm_s2)) {
                        uint8_t vb = pir_type_vreg_bytes(inst->ty);
                        MVReg ra = mat_op(c, &mm_s1, loc);
                        MVReg rb = mat_op(c, &mm_s2, loc);
                        MInst mv = minst_make_3(mm_op, vb, loc,
                            mop_vreg_def(dst0), mop_vreg_use(ra), mop_vreg_use(rb));
                        mv.arr = pir_isel_vec_to_arr(inst->ty.u.vec);
                        emit(c, mv);
                        return true;
                    }
                }
                MVReg cond = mat_op(c, &inst->operands[0], loc);
                MVReg tv   = mat_op(c, &inst->operands[1], loc);
                MVReg fv   = mat_op(c, &inst->operands[2], loc);
                emit_vec_select(c, dst0, cond, tv, fv, pir_type_vreg_bytes(inst->ty), loc);
                return true;
            }
            {
                PirInstId ucmp_id = PIR_INVALID_ID, uand_id = PIR_INVALID_ID;
                PirOperand usrc;
                uint8_t ubit = 0u, usrc_w = 4u;
                if (try_match_ubfx_select(c->fn, c->val_uses, cur_pir_blk, inst,
                                          &ucmp_id, &uand_id, &usrc, &ubit, &usrc_w) &&
                    c->inst_fused[ucmp_id] && c->inst_fused[uand_id]) {
                    MVReg rs = mat_op(c, &usrc, loc);
                    uint8_t uw = (ubit >= 32u) ? 8u : 4u;
                    MVReg ud = (uw > pir_type_vreg_bytes(inst->ty)) ? new_gp(c, 8u) : dst0;
                    MInst ub = minst_make_2(MI_A64_UBFX, uw, loc, mop_vreg_def(ud), mop_vreg_use(rs));
                    ub.aux_width = ubit;
                    ub.aux_lane2 = 1u;
                    emit(c, ub);
                    if (ud != dst0) {
                        emit(c, minst_make_2(MI_COPY, 4u, loc, mop_vreg_def(dst0), mop_vreg_use(ud)));
                    }
                    return true;
                }
            }
            {
                uint32_t fc_rmode = 0u;
                PirOperand fc_x;
                PirType fc_x_ty;
                PirInstId fc_fids[4];
                uint32_t fc_nf = 0u;
                if (try_match_int_floor_ceil_select(c->fn, c->val_uses, c->inst_fused, NULL, true,
                                                    cur_pir_blk, inst, &fc_rmode, &fc_x, &fc_x_ty,
                                                    fc_fids, &fc_nf)) {
                    MVReg fsrc = mat_op(c, &fc_x, loc);
                    emit_scalar_fptoi_regs_rmode(c, true, fc_x_ty, inst->ty, 0u,
                                                 fsrc, dst0, fc_rmode, loc);
                    return true;
                }
            }
            PirInstId cneg_fids[2];
            uint32_t cneg_nf = 0u;
            PirOperand cneg_x;
            bool cneg_inv = false;
            bool is_cneg = try_match_cneg_select(c->fn, c->val_uses, cur_pir_blk, inst,
                                                 cneg_fids, &cneg_nf, &cneg_x, &cneg_inv);
            for (uint32_t fi = 0u; is_cneg && fi < cneg_nf; ++fi) {
                if (!c->inst_fused[cneg_fids[fi]]) is_cneg = false;
            }

            PirInstId cinc_add_id = PIR_INVALID_ID;
            PirOperand cinc_x;
            bool cinc_inv = false;
            bool is_cinc = !is_cneg &&
                           try_match_cinc_select(c->fn, c->val_uses, cur_pir_blk, inst,
                                                 &cinc_add_id, &cinc_x, &cinc_inv) &&
                           c->inst_fused[cinc_add_id];

            bool is_fp = (pir_type_rclass(inst->ty) == MREG_CLASS_FP);
            bool tv_is_zero = false, fv_is_zero = false;
            bool tv_is_one  = false, fv_is_one  = false;
            if (!is_fp && !is_cneg && !is_cinc) {
                uint32_t dbits = pir_scalar_bits(inst->ty.u.scalar, 8u);
                uint64_t dmask = (dbits >= 64u) ? UINT64_MAX : ((1ULL << dbits) - 1ULL);
                uint64_t cv = 0u;
                if (eval_const_int_op(c->fn, &inst->operands[1], &cv)) {
                    cv &= dmask;
                    tv_is_zero = (cv == 0u);
                    tv_is_one  = (cv == 1u);
                }
                if (eval_const_int_op(c->fn, &inst->operands[2], &cv)) {
                    cv &= dmask;
                    fv_is_zero = (cv == 0u);
                    fv_is_one  = (cv == 1u);
                }
            }
            bool is_cset = (tv_is_one && fv_is_zero) || (tv_is_zero && fv_is_one);

            uint32_t before_mat = c->mf->blocks.data[c->cur_mblk].insts.len;
            MVReg tv = MVREG_NONE, fv = MVREG_NONE, cneg_rx = MVREG_NONE, cinc_rx = MVREG_NONE;
            if (is_cneg) {
                cneg_rx = mat_op(c, &cneg_x, loc);
            } else if (is_cinc) {
                cinc_rx = mat_op(c, &cinc_x, loc);
            } else if (!is_cset) {
                if (!tv_is_zero) tv = mat_op(c, &inst->operands[1], loc);
                if (!fv_is_zero) fv = mat_op(c, &inst->operands[2], loc);
            }
            bool mat_clean = (c->mf->blocks.data[c->cur_mblk].insts.len == before_mat);
            MCond sel_cond = MCOND_NE;
            bool fused_cmp = false;
            PirInstId next_flags_id = PIR_INVALID_ID;
            if (inst->operands[0].kind == PIR_OPER_VAL) {
                PirValueId cv = inst->operands[0].u.val;
                const PirValueDef *vd = &c->fn->values.data[cv];
                if (vd->def_inst != PIR_INVALID_ID && vd->def_block == cur_pir_blk &&
                    c->inst_fused[vd->def_inst]) {
                    const PirInst *ci = &c->fn->insts.data[vd->def_inst];
                    bool flags_live = mat_clean && (c->last_flags_cmp_id == vd->def_inst);
                    if (ci->op >= PIR_OP_CMP_EQ && ci->op <= PIR_OP_CMP_GE_U) {
                        if (!flags_live) emit_scalar_int_cmp_flags(c, ci, loc);
                        sel_cond = pir_isel_icmp_to_mcond(ci->op);
                        fused_cmp = true;
                        next_flags_id = vd->def_inst;
                    } else if (ci->op >= PIR_OP_FCMP_OEQ && ci->op <= PIR_OP_FCMP_UGE &&
                               fcmp_single_cond(ci->op, &sel_cond)) {
                        if (!flags_live) {
                            MVReg fa = mat_op(c, &ci->operands[0], loc);
                            MVReg fb = mat_op(c, &ci->operands[1], loc);
                            emit(c, minst_make_2(MI_A64_FCMP, pir_type_vreg_bytes(ci->ty), loc,
                                mop_vreg_use(fa), mop_vreg_use(fb)));
                        }
                        fused_cmp = true;
                        next_flags_id = vd->def_inst;
                    } else if (ci->op == PIR_OP_AND || ci->op == PIR_OP_OR) {
                        A64BoolCcmpMatch cm;
                        if (a64_try_match_bool_ccmp(c->fn, c->val_uses, c->inst_fused, NULL, true,
                                                    cur_pir_blk, ci, &cm)) {
                            if (!flags_live) {
                                sel_cond = emit_bool_ccmp_flags(c, &cm, loc);
                            } else {
                                sel_cond = cm.is_ascii_alpha
                                         ? MCOND_LS
                                         : pir_isel_icmp_to_mcond(c->fn->insts.data[cm.ci2_id].op);
                            }
                            fused_cmp = true;
                            next_flags_id = vd->def_inst;
                        }
                    }
                }
            }
            if (!fused_cmp) {
                MVReg cond = mat_op(c, &inst->operands[0], loc);
                PirType ti8 = pir_type_scalar(PIR_SCALAR_I8);
                MVReg cn = is_already_zext_subword(c->fn, &inst->operands[0], ti8)
                           ? cond : normalize_int(c, cond, ti8, false, loc);
                emit(c, minst_make_2(MI_A64_CMP_RI, 4u, loc, mop_vreg_use(cn), mop_imm(0)));
            }
            c->last_flags_cmp_id = next_flags_id;
            uint8_t w = pir_type_vreg_bytes(inst->ty);
            if (is_cneg) {
                MCond cneg_cc = cneg_inv ? pir_asm_invert_cond(sel_cond) : sel_cond;
                emit(c, minst_make_3(MI_A64_CNEG, w, loc,
                    mop_vreg_def(dst0), mop_vreg_use(cneg_rx), mop_cond(cneg_cc)));
            } else if (is_cinc) {
                MCond cinc_cc = cinc_inv ? pir_asm_invert_cond(sel_cond) : sel_cond;
                emit(c, minst_make_4(MI_A64_CSINC, w, loc,
                    mop_vreg_def(dst0), mop_vreg_use(cinc_rx), mop_vreg_use(cinc_rx),
                    mop_cond(cinc_cc)));
            } else if (is_cset) {
                MCond cset_cc = tv_is_one ? sel_cond : pir_asm_invert_cond(sel_cond);
                emit(c, minst_make_2(MI_A64_CSET, w, loc, mop_vreg_def(dst0), mop_cond(cset_cc)));
            } else if (is_fp) {
                MInst cs = minst_make_4(MI_A64_FCSEL, w, loc,
                    mop_vreg_def(dst0), mop_vreg_use(tv), mop_vreg_use(fv), mop_cond(sel_cond));
                emit(c, cs);
            } else {
                MOperand op_tv = tv_is_zero ? mop_preg_use(A64_XZR) : mop_vreg_use(tv);
                MOperand op_fv = fv_is_zero ? mop_preg_use(A64_XZR) : mop_vreg_use(fv);
                emit(c, minst_make_4(MI_A64_CSEL, w, loc,
                    mop_vreg_def(dst0), op_tv, op_fv, mop_cond(sel_cond)));
            }
            return true;
        }

        case PIR_OP_ZEXT:
        case PIR_OP_SEXT:
        case PIR_OP_TRUNC: {
            PirType src_ty = inst->operands[0].type;
            MVReg src = mat_op(c, &inst->operands[0], loc);
            if (inst->ty.kind == PIR_TYPE_VECTOR) {
                /* Native NEON sxtl/uxtl/xtn fast paths for single-step widen/narrow casts */
                PirVecType svt = src_ty.u.vec, dvt = inst->ty.u.vec;
                uint8_t dvb = (uint8_t)(pir_vec_bits(dvt) / 8u);
                PirVecCvtKind ck = PIR_VCVT_NONE;
                if (inst->op == PIR_OP_SEXT) {
                    ck = (svt == PIR_VEC_V8I8  && dvt == PIR_VEC_V8I16) ? PIR_VCVT_SEXT_B2H
                       : (svt == PIR_VEC_V4I16 && dvt == PIR_VEC_V4I32) ? PIR_VCVT_SEXT_H2W
                       : (svt == PIR_VEC_V2I32 && dvt == PIR_VEC_V2I64) ? PIR_VCVT_SEXT_W2D : PIR_VCVT_NONE;
                } else if (inst->op == PIR_OP_ZEXT) {
                    ck = (svt == PIR_VEC_V8I8  && dvt == PIR_VEC_V8I16) ? PIR_VCVT_ZEXT_B2H
                       : (svt == PIR_VEC_V4I16 && dvt == PIR_VEC_V4I32) ? PIR_VCVT_ZEXT_H2W
                       : (svt == PIR_VEC_V2I32 && dvt == PIR_VEC_V2I64) ? PIR_VCVT_ZEXT_W2D : PIR_VCVT_NONE;
                } else {
                    ck = (svt == PIR_VEC_V8I16 && dvt == PIR_VEC_V8I8)  ? PIR_VCVT_TRUNC_H2B
                       : (svt == PIR_VEC_V4I32 && dvt == PIR_VEC_V4I16) ? PIR_VCVT_TRUNC_W2H
                       : (svt == PIR_VEC_V2I64 && dvt == PIR_VEC_V2I32) ? PIR_VCVT_TRUNC_D2W : PIR_VCVT_NONE;
                }
                if (ck != PIR_VCVT_NONE) {
                    MInst cv = minst_make_2(MI_VEC_CVT, dvb, loc,
                                            mop_vreg_def(dst0), mop_vreg_use(src));
                    cv.arr    = pir_isel_vec_to_arr(dvt);
                    cv.aux_id = (uint32_t)ck;
                    emit(c, cv);
                    return true;
                }
                /* Generic lane-wise fallback */
                PirType sel_ty = pir_type_scalar(pir_vec_elem_scalar(svt));
                PirType del_ty = pir_type_scalar(pir_vec_elem_scalar(dvt));
                uint32_t lanes = pir_vec_lanes(dvt);
                MVReg acc = MVREG_NONE;
                for (uint32_t l = 0u; l < lanes; ++l) {
                    MVReg ls = new_gp(c, pir_type_vreg_bytes(sel_ty));
                    emit_vec_lane_extract(c, ls, src, svt, l, loc);
                    MVReg ld = new_gp(c, pir_type_vreg_bytes(del_ty));
                    if (inst->op == PIR_OP_SEXT) {
                        uint8_t dw = pir_type_vreg_bytes(del_ty);
                        MOpcode eop = (sel_ty.u.scalar == PIR_SCALAR_I8) ? MI_A64_SXTB
                                    : (sel_ty.u.scalar == PIR_SCALAR_I16) ? MI_A64_SXTH : MI_A64_SXTW;
                        emit(c, minst_make_2(eop, dw, loc, mop_vreg_def(ld), mop_vreg_use(ls)));
                    } else if (inst->op == PIR_OP_ZEXT) {
                        MVReg z = normalize_int(c, ls, sel_ty, false, loc);
                        emit(c, minst_make_2(MI_A64_MOV_RR, 4u, loc, mop_vreg_def(ld), mop_vreg_use(z)));
                    } else {
                        emit(c, minst_make_2(MI_A64_MOV_RR, 4u, loc, mop_vreg_def(ld), mop_vreg_use(ls)));
                    }
                    MVReg nxt = (l + 1u == lanes) ? dst0 : new_fp(c, dvb);
                    if (l == 0u) emit_vec_splat_scalar(c, nxt, ld, dvt, loc);
                    else         emit_vec_lane_insert(c, nxt, acc, ld, dvt, l, loc);
                    acc = nxt;
                }
                return true;
            }
            uint8_t dw = pir_type_vreg_bytes(inst->ty);
            if (inst->op == PIR_OP_TRUNC) {
                emit(c, minst_make_2(MI_COPY, 4u, loc, mop_vreg_def(dst0), mop_vreg_use(src)));
            } else if (inst->op == PIR_OP_ZEXT) {
                if (src_ty.u.scalar == PIR_SCALAR_I8 || src_ty.u.scalar == PIR_SCALAR_I16) {
                    if (is_already_zext_subword(c->fn, &inst->operands[0], src_ty)) {
                        emit(c, minst_make_2(MI_COPY, dw, loc, mop_vreg_def(dst0), mop_vreg_use(src)));
                    } else {
                        emit(c, minst_make_2(src_ty.u.scalar == PIR_SCALAR_I8 ? MI_A64_UXTB : MI_A64_UXTH, 4u, loc,
                            mop_vreg_def(dst0), mop_vreg_use(src)));
                    }
                } else {
                    /* i32 -> i64 zero-ext: elide mov w,w when source is already a 32-bit def. */
                    if (is_already_zext_i32(c->fn, &inst->operands[0])) {
                        emit(c, minst_make_2(MI_COPY, 8u, loc, mop_vreg_def(dst0), mop_vreg_use(src)));
                    } else {
                        emit(c, minst_make_2(MI_A64_MOV_RR, 4u, loc, mop_vreg_def(dst0), mop_vreg_use(src)));
                    }
                }
            } else {
                /* SEXT */
                MOpcode eop = (src_ty.u.scalar == PIR_SCALAR_I8)  ? MI_A64_SXTB
                            : (src_ty.u.scalar == PIR_SCALAR_I16) ? MI_A64_SXTH : MI_A64_SXTW;
                emit(c, minst_make_2(eop, dw, loc, mop_vreg_def(dst0), mop_vreg_use(src)));
            }
            return true;
        }

        case PIR_OP_FPEXT:
        case PIR_OP_FPTRUNC: {
            MVReg src = mat_op(c, &inst->operands[0], loc);
            if (inst->ty.kind == PIR_TYPE_VECTOR) {
                PirVecType svt = inst->operands[0].type.u.vec, dvt = inst->ty.u.vec;
                uint8_t dvb = (uint8_t)(pir_vec_bits(dvt) / 8u);
                if ((inst->op == PIR_OP_FPEXT   && svt == PIR_VEC_V2F32 && dvt == PIR_VEC_V2F64) ||
                    (inst->op == PIR_OP_FPTRUNC && svt == PIR_VEC_V2F64 && dvt == PIR_VEC_V2F32)) {
                    MInst cv = minst_make_2(MI_VEC_CVT, dvb, loc,
                                            mop_vreg_def(dst0), mop_vreg_use(src));
                    cv.arr    = pir_isel_vec_to_arr(dvt);
                    cv.aux_id = (uint32_t)((inst->op == PIR_OP_FPEXT)
                                           ? PIR_VCVT_FPEXT_S2D : PIR_VCVT_FPTRUNC_D2S);
                    emit(c, cv);
                    return true;
                }
                uint32_t lanes = pir_vec_lanes(dvt);
                uint8_t sw  = (inst->op == PIR_OP_FPEXT) ? 4u : 8u;
                uint8_t dw  = (inst->op == PIR_OP_FPEXT) ? 8u : 4u;
                MVReg acc = MVREG_NONE;
                for (uint32_t l = 0u; l < lanes; ++l) {
                    MVReg ls = new_fp(c, sw), ld = new_fp(c, dw);
                    emit_vec_lane_extract(c, ls, src, svt, l, loc);
                    emit(c, minst_make_2(MI_A64_FCVT, dw, loc, mop_vreg_def(ld), mop_vreg_use(ls)));
                    MVReg nxt = (l + 1u == lanes) ? dst0 : new_fp(c, dvb);
                    if (l == 0u) emit_vec_splat_scalar(c, nxt, ld, dvt, loc);
                    else         emit_vec_lane_insert(c, nxt, acc, ld, dvt, l, loc);
                    acc = nxt;
                }
                return true;
            }
            emit(c, minst_make_2(MI_A64_FCVT, pir_type_vreg_bytes(inst->ty), loc,
                mop_vreg_def(dst0), mop_vreg_use(src)));
            return true;
        }

        case PIR_OP_SITOFP:
        case PIR_OP_UITOFP: {
            bool is_s = (inst->op == PIR_OP_SITOFP);
            PirType src_ty = inst->operands[0].type;
            if (is_s && inst->ty.kind == PIR_TYPE_SCALAR &&
                (inst->flags & PIR_FLAG_FAST) != 0u &&
                inst->operands[0].kind == PIR_OPER_VAL &&
                inst->operands[0].u.val < c->fn->values.len) {
                PirInstId idef = c->fn->values.data[inst->operands[0].u.val].def_inst;
                if (idef != PIR_INVALID_ID && c->inst_fused[idef]) {
                    const PirInst *fi = &c->fn->insts.data[idef];
                    if (fi->op == PIR_OP_FPTOSI && fi->operand_count == 1u &&
                        pir_type_eq(fi->operands[0].type, inst->ty)) {
                        MVReg fsrc = mat_op(c, &fi->operands[0], loc);
                        emit(c, minst_make_2(MI_A64_FRINTZ, pir_type_vreg_bytes(inst->ty), loc,
                            mop_vreg_def(dst0), mop_vreg_use(fsrc)));
                        return true;
                    }
                }
            }
            MVReg src = mat_op(c, &inst->operands[0], loc);
            if (inst->ty.kind == PIR_TYPE_VECTOR) {
                PirVecType svt = src_ty.u.vec, dvt = inst->ty.u.vec;
                uint32_t sbits = pir_scalar_bits(pir_vec_elem_scalar(svt), 8u);
                uint32_t dbits = pir_scalar_bits(pir_vec_elem_scalar(dvt), 8u);
                if (sbits == dbits && (sbits == 32u || sbits == 64u)) {
                    MInst cv = minst_make(is_s ? MI_A64_VSCVTF : MI_A64_VUCVTF,
                                          pir_type_vreg_bytes(inst->ty), loc);
                    cv.arr = pir_isel_vec_to_arr(dvt);
                    cv.op_count = 2u; cv.ops[0] = mop_vreg_def(dst0); cv.ops[1] = mop_vreg_use(src);
                    emit(c, cv);
                    return true;
                }
                /* Lane-wise fallback for mismatched element widths */
                uint32_t lanes = pir_vec_lanes(dvt);
                uint8_t dvb = (uint8_t)(pir_vec_bits(dvt) / 8u);
                PirType sel_ty = pir_type_scalar(pir_vec_elem_scalar(svt));
                uint8_t dw = (uint8_t)(dbits / 8u);
                MVReg acc = MVREG_NONE;
                for (uint32_t l = 0u; l < lanes; ++l) {
                    MVReg ls = new_gp(c, pir_type_vreg_bytes(sel_ty));
                    emit_vec_lane_extract(c, ls, src, svt, l, loc);
                    ls = normalize_int(c, ls, sel_ty, is_s, loc);
                    MVReg ld = new_fp(c, dw);
                    MInst cv = minst_make(is_s ? MI_A64_SCVTF : MI_A64_UCVTF, dw, loc);
                    cv.aux_width = pir_type_vreg_bytes(sel_ty);
                    cv.op_count = 2u; cv.ops[0] = mop_vreg_def(ld); cv.ops[1] = mop_vreg_use(ls);
                    emit(c, cv);
                    MVReg nxt = (l + 1u == lanes) ? dst0 : new_fp(c, dvb);
                    if (l == 0u) emit_vec_splat_scalar(c, nxt, ld, dvt, loc);
                    else         emit_vec_lane_insert(c, nxt, acc, ld, dvt, l, loc);
                    acc = nxt;
                }
                return true;
            }
            MVReg ns = normalize_int(c, src, src_ty, is_s, loc);
            MInst cv = minst_make(is_s ? MI_A64_SCVTF : MI_A64_UCVTF, pir_type_vreg_bytes(inst->ty), loc);
            cv.aux_width = pir_type_vreg_bytes(src_ty);
            cv.op_count = 2u; cv.ops[0] = mop_vreg_def(dst0); cv.ops[1] = mop_vreg_use(ns);
            emit(c, cv);
            return true;
        }

        case PIR_OP_FPTOSI:
        case PIR_OP_FPTOUI: {
            bool is_s = (inst->op == PIR_OP_FPTOSI);
            PirType src_ty = inst->operands[0].type;
            if (inst->ty.kind == PIR_TYPE_SCALAR &&
                (inst->flags & PIR_FLAG_TRAP) == 0u &&
                inst->operands[0].kind == PIR_OPER_VAL &&
                inst->operands[0].u.val < c->fn->values.len) {
                PirInstId fdef = c->fn->values.data[inst->operands[0].u.val].def_inst;
                if (fdef != PIR_INVALID_ID && c->inst_fused[fdef]) {
                    const PirInst *fi = &c->fn->insts.data[fdef];
                    if ((fi->op == PIR_OP_FLOOR || fi->op == PIR_OP_CEIL || fi->op == PIR_OP_FTRUNC) &&
                        fi->ty.kind == PIR_TYPE_SCALAR && fi->operand_count == 1u) {
                        uint32_t rmode = (fi->op == PIR_OP_FLOOR) ? 1u
                                       : (fi->op == PIR_OP_CEIL)  ? 2u : 0u;
                        MVReg fsrc = mat_op(c, &fi->operands[0], loc);
                        emit_scalar_fptoi_regs_rmode(c, is_s, fi->ty, inst->ty, inst->flags,
                                                     fsrc, dst0, rmode, loc);
                        return true;
                    }
                }
            }
            MVReg src = mat_op(c, &inst->operands[0], loc);
            if (inst->ty.kind == PIR_TYPE_VECTOR) {
                PirVecType svt = src_ty.u.vec, dvt = inst->ty.u.vec;
                PirType sel_ty = pir_type_scalar(pir_vec_elem_scalar(svt));
                PirType del_ty = pir_type_scalar(pir_vec_elem_scalar(dvt));
                uint32_t sbits = pir_scalar_bits(sel_ty.u.scalar, 8u);
                uint32_t dbits = pir_scalar_bits(del_ty.u.scalar, 8u);
                if (sbits == dbits && (sbits == 32u || sbits == 64u) &&
                    (inst->flags & PIR_FLAG_TRAP) == 0u) {
                    MInst cv = minst_make(is_s ? MI_A64_VFCVTZS : MI_A64_VFCVTZU,
                                          pir_type_vreg_bytes(inst->ty), loc);
                    cv.arr = pir_isel_vec_to_arr(dvt);
                    cv.op_count = 2u; cv.ops[0] = mop_vreg_def(dst0); cv.ops[1] = mop_vreg_use(src);
                    emit(c, cv);
                    return true;
                }
                uint32_t lanes = pir_vec_lanes(dvt);
                uint8_t dvb = (uint8_t)(pir_vec_bits(dvt) / 8u);
                uint8_t sw  = (uint8_t)(sbits / 8u);
                uint8_t dw  = (dbits == 64u) ? 8u : 4u;
                MVReg acc = MVREG_NONE;
                for (uint32_t l = 0u; l < lanes; ++l) {
                    MVReg ls = new_fp(c, sw), ld = new_gp(c, dw);
                    emit_vec_lane_extract(c, ls, src, svt, l, loc);
                    emit_scalar_fptoi_regs(c, is_s, sel_ty, del_ty, inst->flags, ls, ld, loc);
                    MVReg nxt = (l + 1u == lanes) ? dst0 : new_fp(c, dvb);
                    if (l == 0u) emit_vec_splat_scalar(c, nxt, ld, dvt, loc);
                    else         emit_vec_lane_insert(c, nxt, acc, ld, dvt, l, loc);
                    acc = nxt;
                }
                return true;
            }
            emit_scalar_fptoi_regs(c, is_s, src_ty, inst->ty, inst->flags, src, dst0, loc);
            return true;
        }

        case PIR_OP_BITCAST: {
            PirType src_ty = inst->operands[0].type;
            MVReg src = mat_op(c, &inst->operands[0], loc);
            MRegClass src_rc = (inst->operands[0].kind == PIR_OPER_IMM_INT)
                               ? MREG_CLASS_GP
                               : (inst->operands[0].kind == PIR_OPER_IMM_FLOAT)
                                 ? MREG_CLASS_FP
                                 : pir_type_rclass(src_ty);
            MRegClass dst_rc = pir_type_rclass(inst->ty);
            uint8_t w = pir_type_vreg_bytes(inst->ty);
            if (src_rc == dst_rc) {
                emit(c, minst_make_2(MI_COPY, w, loc, mop_vreg_def(dst0), mop_vreg_use(src)));
            } else if (src_rc == MREG_CLASS_GP && dst_rc == MREG_CLASS_FP) {
                emit(c, minst_make_2(MI_A64_FMOV_G2F, w, loc, mop_vreg_def(dst0), mop_vreg_use(src)));
            } else {
                emit(c, minst_make_2(MI_A64_FMOV_F2G, w, loc, mop_vreg_def(dst0), mop_vreg_use(src)));
            }
            return true;
        }

        case PIR_OP_PTRTOINT: {
            MVReg src = mat_op(c, &inst->operands[0], loc);
            uint8_t dw = pir_type_vreg_bytes(inst->ty);
            if (dw == 8u) {
                emit(c, minst_make_2(MI_COPY, 8u, loc, mop_vreg_def(dst0), mop_vreg_use(src)));
            } else {
                emit(c, minst_make_2(MI_A64_MOV_RR, dw, loc, mop_vreg_def(dst0), mop_vreg_use(src)));
            }
            return true;
        }

        case PIR_OP_INTTOPTR:
        case PIR_OP_ADDRSPACECAST: {
            uint64_t cv = 0u;
            if (inst->op == PIR_OP_INTTOPTR && eval_const_int_op(c->fn, &inst->operands[0], &cv)) {
                cv = mask_scalar_u64(inst->operands[0].type, cv);
                emit_imm_gp(c, dst0, cv, 8u, loc);
                return true;
            }
            MVReg src = mat_op(c, &inst->operands[0], loc);
            PirType sty = inst->operands[0].type;
            uint8_t sw = pir_type_vreg_bytes(sty);
            if (sw == 8u) {
                emit(c, minst_make_2(MI_COPY, 8u, loc, mop_vreg_def(dst0), mop_vreg_use(src)));
            } else if (inst->op == PIR_OP_INTTOPTR && sty.kind == PIR_TYPE_SCALAR &&
                       (sty.u.scalar == PIR_SCALAR_I8 || sty.u.scalar == PIR_SCALAR_I16)) {
                MVReg z = normalize_int(c, src, sty, false, loc);
                emit(c, minst_make_2(MI_A64_MOV_RR, 4u, loc, mop_vreg_def(dst0), mop_vreg_use(z)));
            } else {
                emit(c, minst_make_2(MI_A64_MOV_RR, sw, loc, mop_vreg_def(dst0), mop_vreg_use(src)));
            }
            return true;
        }

        case PIR_OP_SPLAT: {
            PirVecType vt = inst->ty.u.vec;
            MVecArr arr = pir_isel_vec_to_arr(vt);
            uint8_t vb  = (uint8_t)(pir_vec_bits(vt) / 8u);
            MVReg s = mat_op(c, &inst->operands[0], loc);
            MOpcode mop = pir_scalar_is_float(pir_vec_elem_scalar(vt)) ? MI_A64_VDUP_LANE : MI_A64_VDUP_GP;
            MInst dp = minst_make_2(mop, vb, loc, mop_vreg_def(dst0), mop_vreg_use(s));
            dp.arr = arr;
            emit(c, dp);
            return true;
        }

        case PIR_OP_EXTRACT: {
            PirOperand av_src;
            if (try_match_vec_horiz_addv_extract(c->fn, c->val_uses, c->inst_fused, NULL, true,
                                                 cur_pir_blk, inst, &av_src, NULL, NULL)) {
                MVecArr av_arr = pir_isel_vec_to_arr(inst->ty.u.vec);
                MVReg vsrc = mat_op(c, &av_src, loc);
                MVReg vtmp = new_fp(c, 8u);
                MInst av = minst_make_2(MI_A64_VADDV, 8u, loc,
                                        mop_vreg_def(vtmp), mop_vreg_use(vsrc));
                av.arr = av_arr;
                emit(c, av);
                MInst ex = minst_make_2(MI_A64_VUMOV, 4u, loc,
                                        mop_vreg_def(dst0), mop_vreg_use(vtmp));
                ex.arr       = av_arr;
                ex.aux_width = 0u;
                emit(c, ex);
                return true;
            }
            MVReg v = mat_op(c, &inst->operands[0], loc);
            emit_vec_lane_extract(c, dst0, v, inst->ty.u.vec, (uint32_t)inst->imm_u64, loc);
            return true;
        }

        case PIR_OP_INSERT: {
            MVReg v = mat_op(c, &inst->operands[0], loc);
            MVReg s = mat_op(c, &inst->operands[1], loc);
            emit_vec_lane_insert(c, dst0, v, s, inst->ty.u.vec, (uint32_t)inst->imm_u64, loc);
            return true;
        }

        case PIR_OP_SHUFFLE: {
            PirVecType vt = inst->ty.u.vec;
            MVecArr arr = pir_isel_vec_to_arr(vt);
            uint32_t lanes = pir_vec_lanes(vt);
            uint8_t vb = (uint8_t)(pir_vec_bits(vt) / 8u);
            uint8_t eb = (uint8_t)(vb / lanes);
            bool uses_a = false, uses_b = false;
            for (uint32_t l = 0u; l < lanes; ++l) {
                if (inst->shuffle_mask[l] < lanes) uses_a = true;
                else uses_b = true;
            }
            MVReg va   = uses_a ? mat_op(c, &inst->operands[0], loc) : MVREG_NONE;
            MVReg vb_r = uses_b ? mat_op(c, &inst->operands[1], loc) : MVREG_NONE;

            /* Fast path: identity or single-instruction NEON EXT rotation / concat-extract! */
            if (vb == 8u || vb == 16u) {
                uint8_t m0 = inst->shuffle_mask[0];
                uint8_t rot_a = (m0 < lanes) ? m0 : (uint8_t)(m0 - lanes);
                bool is_rot_a = true, is_rot_b = true, is_cat_ab = true, is_cat_ba = true;
                for (uint32_t l = 0u; l < lanes; ++l) {
                    uint8_t m = inst->shuffle_mask[l];
                    uint32_t exp_rot = (l + rot_a) % lanes;
                    if (m != exp_rot)            is_rot_a = false;
                    if (m != lanes + exp_rot)    is_rot_b = false;
                    if (m != l + rot_a)          is_cat_ab = false;
                    uint32_t exp_ba = (l + rot_a < lanes) ? (lanes + l + rot_a) : (l + rot_a - lanes);
                    if (m != exp_ba)             is_cat_ba = false;
                }
                if (rot_a == 0u && (is_rot_a || is_rot_b)) {
                    emit(c, minst_make_2(MI_COPY, vb, loc,
                                         mop_vreg_def(dst0), mop_vreg_use(is_rot_a ? va : vb_r)));
                    return true;
                }
                if (rot_a > 0u && rot_a < lanes && (is_rot_a || is_rot_b || is_cat_ab || is_cat_ba)) {
                    MVReg sn = is_rot_a ? va : is_rot_b ? vb_r : is_cat_ab ? va : vb_r;
                    MVReg sm = is_rot_a ? va : is_rot_b ? vb_r : is_cat_ab ? vb_r : va;
                    MInst ex = minst_make_3(MI_A64_VEXT, vb, loc,
                                            mop_vreg_def(dst0), mop_vreg_use(sn), mop_vreg_use(sm));
                    ex.arr       = (vb == 8u) ? MARR_8B : MARR_16B;
                    ex.aux_width = (uint8_t)(rot_a * eb);
                    emit(c, ex);
                    return true;
                }
                /* Fast path: full-vector reversal (rev64 for 64-bit, rev64 + ext #8 for 128-bit)! */
                if (lanes >= 2u) {
                    bool is_rev_a = true, is_rev_b = true;
                    for (uint32_t l = 0u; l < lanes; ++l) {
                        uint8_t m = inst->shuffle_mask[l];
                        if (m != (uint8_t)(lanes - 1u - l))          is_rev_a = false;
                        if (m != (uint8_t)(2u * lanes - 1u - l))     is_rev_b = false;
                    }
                    if (is_rev_a || is_rev_b) {
                        MVReg src_v = is_rev_a ? va : vb_r;
                        if (vb == 8u) {
                            MInst rv = minst_make_2(MI_A64_VREV64, 8u, loc,
                                                    mop_vreg_def(dst0), mop_vreg_use(src_v));
                            rv.arr = arr;
                            emit(c, rv);
                            return true;
                        }
                        /* 128-bit lanes >= 4 (lanes == 2 swap already handled by ext #8 above). */
                        MVReg rtmp = new_fp(c, 16u);
                        MInst rv = minst_make_2(MI_A64_VREV64, 16u, loc,
                                                mop_vreg_def(rtmp), mop_vreg_use(src_v));
                        rv.arr = arr;
                        emit(c, rv);
                        MInst ex = minst_make_3(MI_A64_VEXT, 16u, loc,
                                                mop_vreg_def(dst0), mop_vreg_use(rtmp), mop_vreg_use(rtmp));
                        ex.arr       = MARR_16B;
                        ex.aux_width = 8u;
                        emit(c, ex);
                        return true;
                    }
                }
                /* Fast path: 128-bit in-place 64-bit-half reversal -> single rev64! */
                if (vb == 16u && lanes >= 4u) {
                    uint32_t half = lanes >> 1u;
                    bool is_r64_a = true, is_r64_b = true;
                    for (uint32_t l = 0u; l < lanes; ++l) {
                        uint8_t m = inst->shuffle_mask[l];
                        uint32_t exp_r = (l < half) ? (half - 1u - l) : (lanes + half - 1u - l);
                        if (m != (uint8_t)exp_r)            is_r64_a = false;
                        if (m != (uint8_t)(lanes + exp_r))  is_r64_b = false;
                    }
                    if (is_r64_a || is_r64_b) {
                        MVReg src_v = is_r64_a ? va : vb_r;
                        MInst rv = minst_make_2(MI_A64_VREV64, 16u, loc,
                                                mop_vreg_def(dst0), mop_vreg_use(src_v));
                        rv.arr = arr;
                        emit(c, rv);
                        return true;
                    }
                }
                /* Fast path: 1-instruction NEON UZP1/UZP2/ZIP1/ZIP2 interleave & deinterleave! */
                if (lanes >= 2u && (lanes & 1u) == 0u) {
                    uint32_t half = lanes >> 1u;
                    bool uzp1_ab = true, uzp1_ba = true, uzp2_ab = true, uzp2_ba = true;
                    bool zip1_ab = true, zip1_ba = true, zip2_ab = true, zip2_ba = true;
                    for (uint32_t l = 0u; l < lanes; ++l) {
                        uint8_t m = inst->shuffle_mask[l];
                        uint32_t u1 = 2u * l;
                        uint32_t u1s = (u1 < lanes) ? (lanes + u1) : (u1 - lanes);
                        uint32_t u2 = 2u * l + 1u;
                        uint32_t u2s = (u2 < lanes) ? (lanes + u2) : (u2 - lanes);
                        uint32_t k = l >> 1u;
                        uint32_t z1  = ((l & 1u) == 0u) ? k : (lanes + k);
                        uint32_t z1s = ((l & 1u) == 0u) ? (lanes + k) : k;
                        uint32_t z2  = ((l & 1u) == 0u) ? (half + k) : (lanes + half + k);
                        uint32_t z2s = ((l & 1u) == 0u) ? (lanes + half + k) : (half + k);
                        if (m != u1)  uzp1_ab = false;
                        if (m != u1s) uzp1_ba = false;
                        if (m != u2)  uzp2_ab = false;
                        if (m != u2s) uzp2_ba = false;
                        if (m != z1)  zip1_ab = false;
                        if (m != z1s) zip1_ba = false;
                        if (m != z2)  zip2_ab = false;
                        if (m != z2s) zip2_ba = false;
                    }
                    uint32_t perm_kind = 0u;
                    bool swap_ab = false;
                    if (uzp1_ab || uzp1_ba)      { perm_kind = 1u; swap_ab = !uzp1_ab; }
                    else if (uzp2_ab || uzp2_ba) { perm_kind = 2u; swap_ab = !uzp2_ab; }
                    else if (zip1_ab || zip1_ba) { perm_kind = 3u; swap_ab = !zip1_ab; }
                    else if (zip2_ab || zip2_ba) { perm_kind = 4u; swap_ab = !zip2_ab; }
                    if (perm_kind != 0u) {
                        MVReg sn = swap_ab ? vb_r : va;
                        MVReg sm = swap_ab ? va : vb_r;
                        MInst pm = minst_make_3(MI_VEC_SHUFFLE, vb, loc,
                                                mop_vreg_def(dst0), mop_vreg_use(sn), mop_vreg_use(sm));
                        pm.arr    = arr;
                        pm.aux_id = perm_kind;
                        emit(c, pm);
                        return true;
                    }
                }
            }

            /* Build into fresh temp register initialized from whichever input already has
             * more identity-positioned lanes, then insert only the remaining differing lanes. */
            uint32_t match_a = 0u, match_b = 0u;
            for (uint32_t l = 0u; l < lanes; ++l) {
                uint8_t m = inst->shuffle_mask[l];
                if (m == (uint8_t)l) match_a++;
                else if (m == (uint8_t)(lanes + l)) match_b++;
            }
            bool base_is_b = !uses_a || (uses_b && match_b > match_a);
            MVReg tmp = new_fp(c, vb);
            emit(c, minst_make_2(MI_COPY, vb, loc, mop_vreg_def(tmp),
                                 mop_vreg_use(base_is_b ? vb_r : va)));
            for (uint32_t l = 0u; l < lanes; ++l) {
                uint8_t m = inst->shuffle_mask[l];
                if (!base_is_b && m == (uint8_t)l) continue;
                if (base_is_b && m == (uint8_t)(lanes + l)) continue;
                MVReg src_v = (m < lanes) ? va : vb_r;
                uint8_t src_lane = (m < lanes) ? m : (uint8_t)(m - lanes);
                MInst ins = minst_make(MI_A64_VINS_LANE, vb, loc);
                ins.arr = arr; ins.aux_width = (uint8_t)l; ins.aux_lane2 = src_lane;
                ins.op_count = 2u; ins.ops[0] = mop_vreg_defuse(tmp); ins.ops[1] = mop_vreg_use(src_v);
                emit(c, ins);
            }
            emit(c, minst_make_2(MI_COPY, vb, loc, mop_vreg_def(dst0), mop_vreg_use(tmp)));
            return true;
        }

        case PIR_OP_ALLOCA_PTR: {
            uint32_t sid = (inst->results[0] != PIR_INVALID_ID &&
                            c->val_slot_id[inst->results[0]] != UINT32_MAX)
                           ? c->val_slot_id[inst->results[0]]
                           : mfunc_add_slot(c->mf, inst->imm_u64, inst->align, false);
            emit(c, minst_make_3(MI_FRAME_ADDR, 8u, loc, mop_vreg_def(dst0), mop_slot(sid), mop_imm(0)));
            return true;
        }

        case PIR_OP_ALLOCA_DYN: {
            c->mf->has_alloca_dyn = true;
            MVReg sz = mat_op(c, &inst->operands[0], loc);
            MVReg sz64 = sz;
            if (inst->operands[0].type.u.scalar == PIR_SCALAR_I32) {
                sz64 = new_gp(c, 8u);
                emit(c, minst_make_2(MI_A64_MOV_RR, 4u, loc, mop_vreg_def(sz64), mop_vreg_use(sz)));
            }
            uint64_t al = inst->align > 16u ? (uint64_t)inst->align : 16u;
            /* Round size up to al: (sz64 + al - 1) & ~(al - 1) */
            MVReg r2 = new_gp(c, 8u), msk = MVREG_NONE;
            emit_align_up_gp(c, r2, sz64, al, loc, &msk);

            MVReg cur_sp = new_gp(c, 8u), new_sp = new_gp(c, 8u);
            MInst gsp = minst_make(MI_A64_MOV_SP, 8u, loc);
            gsp.aux_id = 0u; gsp.op_count = 1u; gsp.ops[0] = mop_vreg_def(cur_sp);
            emit(c, gsp);
            emit(c, minst_make_3(MI_A64_SUB_RR, 8u, loc,
                mop_vreg_def(new_sp), mop_vreg_use(cur_sp), mop_vreg_use(r2)));
            if (al > 16u) {
                MVReg al_sp = new_gp(c, 8u);
                emit(c, minst_make_3(MI_A64_AND_RR, 8u, loc,
                    mop_vreg_def(al_sp), mop_vreg_use(new_sp), mop_vreg_use(msk)));
                new_sp = al_sp;
            }
            MInst ssp = minst_make(MI_A64_MOV_SP, 8u, loc);
            ssp.aux_id = 2u; ssp.op_count = 1u; ssp.ops[0] = mop_vreg_use(new_sp);
            emit(c, ssp);
            emit(c, minst_make_2(MI_COPY, 8u, loc, mop_vreg_def(dst0), mop_vreg_use(new_sp)));
            return true;
        }

        case PIR_OP_STACKSAVE: {
            c->mf->has_alloca_dyn = true;
            MInst gsp = minst_make(MI_A64_MOV_SP, 8u, loc);
            gsp.aux_id = 0u; gsp.op_count = 1u; gsp.ops[0] = mop_vreg_def(dst0);
            emit(c, gsp);
            return true;
        }

        case PIR_OP_STACKRESTORE: {
            c->mf->has_alloca_dyn = true;
            MVReg p = mat_op(c, &inst->operands[0], loc);
            MInst ssp = minst_make(MI_A64_MOV_SP, 8u, loc);
            ssp.aux_id = 1u; ssp.op_count = 1u; ssp.ops[0] = mop_vreg_use(p);
            emit(c, ssp);
            return true;
        }

        case PIR_OP_PTR_ADD: {
            if (inst->results[0] != PIR_INVALID_ID &&
                c->val_slot_id[inst->results[0]] != UINT32_MAX) {
                uint32_t sid = c->val_slot_id[inst->results[0]];
                int64_t disp = c->val_slot_disp[inst->results[0]];
                emit(c, minst_make_3(MI_FRAME_ADDR, 8u, loc,
                    mop_vreg_def(dst0), mop_slot(sid), mop_imm(disp)));
                return true;
            }
            PirInstId mul_id = PIR_INVALID_ID;
            PirOperand m0, m1, ra;
            if (try_match_madd(c->fn, c->val_uses, cur_pir_blk, inst, &mul_id, &m0, &m1, &ra) &&
                c->inst_fused[mul_id]) {
                emit_madd_or_shift_add(c, cur_pir_blk, dst0, 8u, &m0, &m1, &ra, loc);
                return true;
            }
            {
                bool is_sub_m = false;
                PirOperand ma, mb_op;
                uint8_t lane2 = 0u, sh_m = 0u;
                PirInstId fids[4];
                uint32_t nf = 0u;
                if (try_match_shifted_addsub(c->fn, c->val_uses, c->inst_fused, NULL,
                                             c->load_sign_ext, NULL, true,
                                             cur_pir_blk, inst, &is_sub_m, &ma, &mb_op,
                                             &lane2, &sh_m, fids, &nf)) {
                    MVReg sra = mat_op(c, &ma, loc);
                    MVReg srb = mat_op(c, &mb_op, loc);
                    MInst m = minst_make_3(is_sub_m ? MI_A64_SUB_RR : MI_A64_ADD_RR, 8u, loc,
                        mop_vreg_def(dst0), mop_vreg_use(sra), mop_vreg_use(srb));
                    m.aux_lane2 = lane2;
                    m.aux_width = sh_m;
                    emit(c, m);
                    return true;
                }
            }
            MVReg base = mat_op(c, &inst->operands[0], loc);
            if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                int64_t off = eval_ptr_add_imm(inst);
                if (off == 0) {
                    emit(c, minst_make_2(MI_COPY, 8u, loc, mop_vreg_def(dst0), mop_vreg_use(base)));
                    return true;
                }
                if (off > 0 && a64_is_addsub_uimm((uint64_t)off)) {
                    if (off >= 4096 && (off & 0xFFF) == 0) {
                        MVReg hpv = a64_find_hoisted_page(c, base, off);
                        if (hpv != MVREG_NONE) {
                            emit(c, minst_make_2(MI_COPY, 8u, loc,
                                mop_vreg_def(dst0), mop_vreg_use(hpv)));
                            return true;
                        }
                    }
                    emit(c, minst_make_3(MI_A64_ADD_RI, 8u, loc,
                        mop_vreg_def(dst0), mop_vreg_use(base), mop_imm(off)));
                    if (off >= 4096 && (off & 0xFFF) == 0) {
                        a64_record_page_base(c, base, off, dst0);
                    }
                    return true;
                }
                if (off > 4095 && off <= 0xFFFFFF) {
                    int64_t hi = off & ~(int64_t)0xFFF;
                    int64_t lo = off & 0xFFF;
                    MVReg pv = a64_get_page_base(c, base, hi, loc);
                    emit(c, minst_make_3(MI_A64_ADD_RI, 8u, loc,
                        mop_vreg_def(dst0), mop_vreg_use(pv), mop_imm(lo)));
                    return true;
                }
                if (off < 0 && a64_is_addsub_uimm(0u - (uint64_t)off)) {
                    emit(c, minst_make_3(MI_A64_SUB_RI, 8u, loc,
                        mop_vreg_def(dst0), mop_vreg_use(base), mop_imm(-off)));
                    return true;
                }
                MVReg oi = new_gp(c, 8u);
                emit_imm_gp(c, oi, (uint64_t)off, 8u, loc);
                emit(c, minst_make_3(MI_A64_ADD_RR, 8u, loc,
                    mop_vreg_def(dst0), mop_vreg_use(base), mop_vreg_use(oi)));
                return true;
            }
            MVReg idx = mat_op(c, &inst->operands[1], loc);
            if (inst->ty.u.scalar == PIR_SCALAR_I32) {
                /* ptr_add.i32 sign-extends the i32 byte offset */
                MVReg sx = new_gp(c, 8u);
                emit(c, minst_make_2(MI_A64_SXTW, 8u, loc, mop_vreg_def(sx), mop_vreg_use(idx)));
                idx = sx;
            }
            emit(c, minst_make_3(MI_A64_ADD_RR, 8u, loc,
                mop_vreg_def(dst0), mop_vreg_use(base), mop_vreg_use(idx)));
            return true;
        }

        case PIR_OP_LOAD: {
            uint8_t mb = pir_type_mem_bytes(inst->ty);
            bool is_vol = (inst->flags & PIR_FLAG_VOLATILE) != 0u;
            if (!is_vol && inst->operands[0].kind == PIR_OPER_VAL &&
                inst->operands[0].u.val < c->fn->values.len &&
                c->val_slot_id[inst->operands[0].u.val] != UINT32_MAX &&
                c->val_slot_disp[inst->operands[0].u.val] >= -32768 &&
                c->val_slot_disp[inst->operands[0].u.val] <= 32767) {
                uint32_t sid = c->val_slot_id[inst->operands[0].u.val];
                int64_t disp = c->val_slot_disp[inst->operands[0].u.val];
                MInst ld = minst_make_3(MI_LOAD_SLOT, mb, loc,
                    mop_vreg_def(dst0), mop_slot(sid), mop_imm(disp));
                ld.is_signed = c->load_sign_ext[iid];
                ld.aux_id2   = c->load_sign_ext64[iid] ? 8u : 0u;
                emit(c, ld);
                return true;
            }
            MVReg base = MVREG_NONE, idx = MVREG_NONE;
            int64_t off = 0;
            bool has_idx = false;
            uint8_t sh = 0u, ext_mode = 0u;
            try_match_mem_addr(c, &inst->operands[0], mb, &base, &off, &has_idx, &idx, &sh, &ext_mode, loc);
            if (has_idx) {
                MInst ld = minst_make(MI_A64_LDR_REG, mb, loc);
                ld.is_signed = c->load_sign_ext[iid];
                ld.aux_id2   = c->load_sign_ext64[iid] ? 8u : 0u;
                ld.aux_width = sh;
                ld.aux_lane2 = ext_mode;
                ld.op_count = 3u; ld.ops[0] = mop_vreg_def(dst0); ld.ops[1] = mop_vreg_use(base); ld.ops[2] = mop_vreg_use(idx);
                emit(c, ld);
            } else {
                MInst ld = minst_make_3(MI_A64_LDR, mb, loc,
                    mop_vreg_def(dst0), mop_vreg_use(base), mop_imm(off));
                ld.is_signed = c->load_sign_ext[iid];
                ld.aux_id2   = c->load_sign_ext64[iid] ? 8u : 0u;
                ld.aux_id    = is_vol ? 1u : 0u;
                emit(c, ld);
            }
            return true;
        }

        case PIR_OP_STORE: {
            uint8_t mb = pir_type_mem_bytes(inst->ty);
            bool is_vol = (inst->flags & PIR_FLAG_VOLATILE) != 0u;
            MVReg val  = mat_op(c, &inst->operands[0], loc);
            if (!is_vol && inst->operands[1].kind == PIR_OPER_VAL &&
                inst->operands[1].u.val < c->fn->values.len &&
                c->val_slot_id[inst->operands[1].u.val] != UINT32_MAX &&
                c->val_slot_disp[inst->operands[1].u.val] >= -32768 &&
                c->val_slot_disp[inst->operands[1].u.val] <= 32767) {
                uint32_t sid = c->val_slot_id[inst->operands[1].u.val];
                int64_t disp = c->val_slot_disp[inst->operands[1].u.val];
                emit(c, minst_make_3(MI_STORE_SLOT, mb, loc,
                    mop_vreg_use(val), mop_slot(sid), mop_imm(disp)));
                return true;
            }
            MVReg base = MVREG_NONE, idx = MVREG_NONE;
            int64_t off = 0;
            bool has_idx = false;
            uint8_t sh = 0u, ext_mode = 0u;
            try_match_mem_addr(c, &inst->operands[1], mb, &base, &off, &has_idx, &idx, &sh, &ext_mode, loc);
            if (has_idx) {
                MInst st = minst_make(MI_A64_STR_REG, mb, loc);
                st.aux_width = sh;
                st.aux_lane2 = ext_mode;
                st.op_count = 3u; st.ops[0] = mop_vreg_use(val); st.ops[1] = mop_vreg_use(base); st.ops[2] = mop_vreg_use(idx);
                emit(c, st);
            } else {
                MInst st = minst_make_3(MI_A64_STR, mb, loc,
                    mop_vreg_use(val), mop_vreg_use(base), mop_imm(off));
                st.aux_id = is_vol ? 1u : 0u;
                emit(c, st);
            }
            return true;
        }

        case PIR_OP_ATOMIC_LOAD: {
            uint8_t mb = pir_type_mem_bytes(inst->ty);
            MVReg ptr = mat_op(c, &inst->operands[0], loc);
            if (inst->order == PIR_ORDER_RELAXED) {
                MInst ld = minst_make_3(MI_A64_LDR, mb, loc, mop_vreg_def(dst0), mop_vreg_use(ptr), mop_imm(0));
                ld.aux_id = 1u;
                emit(c, ld);
            } else {
                emit(c, minst_make_2(MI_A64_LDAR, mb, loc, mop_vreg_def(dst0), mop_vreg_use(ptr)));
            }
            return true;
        }

        case PIR_OP_ATOMIC_STORE: {
            uint8_t mb = pir_type_mem_bytes(inst->ty);
            MVReg val = mat_op(c, &inst->operands[0], loc);
            MVReg ptr = mat_op(c, &inst->operands[1], loc);
            if (inst->order == PIR_ORDER_RELAXED) {
                MInst st = minst_make_3(MI_A64_STR, mb, loc, mop_vreg_use(val), mop_vreg_use(ptr), mop_imm(0));
                st.aux_id = 1u;
                emit(c, st);
            } else {
                emit(c, minst_make_2(MI_A64_STLR, mb, loc, mop_vreg_use(val), mop_vreg_use(ptr)));
            }
            return true;
        }

        case PIR_OP_ATOMIC_RMW: {
            uint8_t mb = pir_type_mem_bytes(inst->ty);
            uint8_t w  = pir_type_vreg_bytes(inst->ty);
            MVReg ptr = mat_op(c, &inst->operands[0], loc);
            MVReg val = mat_op(c, &inst->operands[1], loc);
            /* Pin operands to caller-saved GP regs (x9..x11) so they never spill into
             * x16/x17 which MI_A64_ATOMIC_RMW uses internally for its LL/SC loop. */
            MVReg p_old = new_gp(c, w);  c->mf->vregs.data[p_old].fixed_preg = A64_GP(9u);
            MVReg p_ptr = new_gp(c, 8u); c->mf->vregs.data[p_ptr].fixed_preg = A64_GP(10u);
            MVReg p_val = new_gp(c, w);  c->mf->vregs.data[p_val].fixed_preg = A64_GP(11u);

            emit(c, minst_make_2(MI_COPY, 8u, loc, mop_vreg_def(p_ptr), mop_vreg_use(ptr)));
            emit(c, minst_make_2(MI_COPY, w, loc, mop_vreg_def(p_val), mop_vreg_use(val)));

            MInst rmw = minst_make_3(MI_A64_ATOMIC_RMW, mb, loc,
                mop_vreg_def_ec(p_old), mop_vreg_use(p_ptr), mop_vreg_use(p_val));
            rmw.aux_id   = (uint32_t)inst->rmw_op;
            rmw.aux_id2  = (uint32_t)inst->order;
            emit(c, rmw);

            emit(c, minst_make_2(MI_COPY, w, loc, mop_vreg_def(dst0), mop_vreg_use(p_old)));
            return true;
        }

        case PIR_OP_ATOMIC_CMPXCHG: {
            uint8_t mb = pir_type_mem_bytes(inst->ty);
            uint8_t w  = pir_type_vreg_bytes(inst->ty);
            MVReg ptr = mat_op(c, &inst->operands[0], loc);
            MVReg exp = normalize_int(c, mat_op(c, &inst->operands[1], loc), inst->ty, false, loc);
            MVReg des = mat_op(c, &inst->operands[2], loc);
            /* Pin all 5 operands to distinct caller-saved GP regs (x9..x13) so high
             * register pressure can never alias early-clobber defs or clobber w16. */
            MVReg p_old = new_gp(c, w);  c->mf->vregs.data[p_old].fixed_preg = A64_GP(9u);
            MVReg p_ptr = new_gp(c, 8u); c->mf->vregs.data[p_ptr].fixed_preg = A64_GP(10u);
            MVReg p_exp = new_gp(c, w);  c->mf->vregs.data[p_exp].fixed_preg = A64_GP(11u);
            MVReg p_des = new_gp(c, w);  c->mf->vregs.data[p_des].fixed_preg = A64_GP(12u);
            MVReg p_ok  = new_gp(c, 4u); c->mf->vregs.data[p_ok].fixed_preg  = A64_GP(13u);

            emit(c, minst_make_2(MI_COPY, 8u, loc, mop_vreg_def(p_ptr), mop_vreg_use(ptr)));
            emit(c, minst_make_2(MI_COPY, w, loc, mop_vreg_def(p_exp), mop_vreg_use(exp)));
            emit(c, minst_make_2(MI_COPY, w, loc, mop_vreg_def(p_des), mop_vreg_use(des)));

            MInst cas = minst_make(MI_A64_ATOMIC_CAS, mb, loc);
            cas.aux_id   = (uint32_t)inst->order;
            cas.aux_id2  = (uint32_t)inst->fail_order;
            cas.op_count = 5u;
            cas.ops[0]   = mop_vreg_def_ec(p_old);
            cas.ops[1]   = mop_vreg_def_ec(p_ok);
            cas.ops[2]   = mop_vreg_use(p_ptr);
            cas.ops[3]   = mop_vreg_use(p_exp);
            cas.ops[4]   = mop_vreg_use(p_des);
            emit(c, cas);

            emit(c, minst_make_2(MI_COPY, w, loc, mop_vreg_def(dst0), mop_vreg_use(p_old)));
            emit(c, minst_make_2(MI_COPY, 4u, loc, mop_vreg_def(dst1), mop_vreg_use(p_ok)));
            return true;
        }

        case PIR_OP_FENCE: {
            MInst f = minst_make(MI_A64_DMB, 0u, loc);
            f.aux_id = (uint32_t)inst->order;
            emit(c, f);
            return true;
        }

        case PIR_OP_VA_START: {
            MVReg ap = mat_op(c, &inst->operands[0], loc);
            emit(c, minst_make_1(MI_VA_START, 8u, loc, mop_vreg_use(ap)));
            return true;
        }

        case PIR_OP_CALL:
            if (c->inst_is_tailcall[iid]) {
                emit_sib_tailcall(c, inst, loc);
                return true;
            }
            /* Lower external C abs/labs/llabs calls to branchless cmp #0 + cneg lt. */
            if (inst->sig_id == PIR_INVALID_ID && inst->operand_count == 2u &&
                inst->results[0] != PIR_INVALID_ID && inst->results[1] == PIR_INVALID_ID &&
                inst->operands[0].kind == PIR_OPER_SYM && inst->operands[0].u.sym.is_func &&
                inst->operands[0].u.sym.offset == 0 &&
                inst->operands[0].u.sym.id < c->mod->funcs.len) {
                const PirFunction *callee = &c->mod->funcs.data[inst->operands[0].u.sym.id];
                if (!callee->is_defined && callee->cc == PIR_CC_C && !callee->is_variadic &&
                    callee->param_count == 1u && pir_fn_ret_count(callee) == 1u && callee->name) {
                    bool is_abs32 = (strcmp(callee->name, "abs") == 0 &&
                                     pir_type_eq(callee->ret_type, pir_type_scalar(PIR_SCALAR_I32)) &&
                                     pir_type_eq(callee->params[0].type, pir_type_scalar(PIR_SCALAR_I32)));
                    bool is_abs64 = ((strcmp(callee->name, "labs") == 0 || strcmp(callee->name, "llabs") == 0) &&
                                     pir_type_eq(callee->ret_type, pir_type_scalar(PIR_SCALAR_I64)) &&
                                     pir_type_eq(callee->params[0].type, pir_type_scalar(PIR_SCALAR_I64)));
                    if (is_abs32 || is_abs64) {
                        uint8_t w = is_abs64 ? 8u : 4u;
                        MVReg a = mat_op(c, &inst->operands[1], loc);
                        emit(c, minst_make_2(MI_A64_CMP_RI, w, loc, mop_vreg_use(a), mop_imm(0)));
                        emit(c, minst_make_3(MI_A64_CNEG, w, loc,
                            mop_vreg_def(dst0), mop_vreg_use(a), mop_cond(MCOND_LT)));
                        return true;
                    }
                }
            }
            /* Lower small constant-length memcpy/memset (<= 256 B) and memmove (<= 128 B)
             * inline using 16B NEON vector chunks + scalar tail. Load-all-then-store-all
             * keeps memmove 100% overlap-safe while keeping LIR calls intact for --interp. */
            if (inst->sig_id == PIR_INVALID_ID && inst->operand_count == 4u &&
                inst->results[1] == PIR_INVALID_ID &&
                inst->operands[0].kind == PIR_OPER_SYM && inst->operands[0].u.sym.is_func &&
                inst->operands[0].u.sym.offset == 0 &&
                inst->operands[0].u.sym.id < c->mod->funcs.len) {
                const PirFunction *callee = &c->mod->funcs.data[inst->operands[0].u.sym.id];
                PirType ptr_ty = pir_type_scalar(PIR_SCALAR_PTR);
                PirType i64_ty = pir_type_scalar(PIR_SCALAR_I64);
                PirType i32_ty = pir_type_scalar(PIR_SCALAR_I32);
                uint64_t nbytes = 0u;
                if (!callee->is_defined && callee->cc == PIR_CC_C && !callee->is_variadic &&
                    callee->cabi_ret.kind == PIR_CABI_RET_NONE &&
                    callee->param_count == 3u && pir_fn_ret_count(callee) == 1u && callee->name &&
                    pir_type_eq(callee->ret_type, ptr_ty) &&
                    pir_type_eq(callee->params[0].type, ptr_ty) &&
                    pir_type_eq(callee->params[2].type, i64_ty) &&
                    eval_const_int_op(c->fn, &inst->operands[3], &nbytes)) {
                    bool is_memcpy  = (strcmp(callee->name, "memcpy") == 0 &&
                                       pir_type_eq(callee->params[1].type, ptr_ty) && nbytes <= 256u);
                    bool is_memmove = (strcmp(callee->name, "memmove") == 0 &&
                                       pir_type_eq(callee->params[1].type, ptr_ty) && nbytes <= 128u);
                    uint64_t fill_v = 0u;
                    bool is_set = (strcmp(callee->name, "memset") == 0 && nbytes <= 256u &&
                                   pir_type_eq(callee->params[1].type, i32_ty) &&
                                   eval_const_int_op(c->fn, &inst->operands[2], &fill_v));
                    if (is_memcpy || is_memmove || is_set) {
                        MVReg dstp = mat_op(c, &inst->operands[1], loc);
                        if (is_memcpy && nbytes > 0u) {
                            MVReg srcp = mat_op(c, &inst->operands[2], loc);
                            uint64_t rem = nbytes, cur = 0u;
                            while (rem > 0u) {
                                uint8_t w = (rem >= 16u) ? 16u : (rem >= 8u) ? 8u
                                          : (rem >= 4u) ? 4u : (rem >= 2u) ? 2u : 1u;
                                MVReg tv = (w == 16u) ? new_fp(c, 16u) : new_gp(c, w);
                                emit(c, minst_make_3(MI_A64_LDR, w, loc,
                                    mop_vreg_def(tv), mop_vreg_use(srcp), mop_imm((int64_t)cur)));
                                emit(c, minst_make_3(MI_A64_STR, w, loc,
                                    mop_vreg_use(tv), mop_vreg_use(dstp), mop_imm((int64_t)cur)));
                                cur += w;
                                rem -= w;
                            }
                        } else if (is_memmove && nbytes > 0u) {
                            MVReg srcp = mat_op(c, &inst->operands[2], loc);
                            /* Worst case for nbytes <= 128: 7x16 + 8 + 4 + 2 + 1 = 11 chunks. */
                            uint8_t cw[16];
                            int64_t coff[16];
                            MVReg tv[16];
                            uint32_t nc = 0u;
                            uint64_t rem = nbytes, cur = 0u;
                            while (rem > 0u) {
                                uint8_t w = (rem >= 16u) ? 16u : (rem >= 8u) ? 8u
                                          : (rem >= 4u) ? 4u : (rem >= 2u) ? 2u : 1u;
                                cw[nc]   = w;
                                coff[nc] = (int64_t)cur;
                                tv[nc]   = (w == 16u) ? new_fp(c, 16u) : new_gp(c, w);
                                emit(c, minst_make_3(MI_A64_LDR, w, loc,
                                    mop_vreg_def(tv[nc]), mop_vreg_use(srcp), mop_imm(coff[nc])));
                                nc++;
                                cur += w;
                                rem -= w;
                            }
                            for (uint32_t k = 0u; k < nc; ++k) {
                                emit(c, minst_make_3(MI_A64_STR, cw[k], loc,
                                    mop_vreg_use(tv[k]), mop_vreg_use(dstp), mop_imm(coff[k])));
                            }
                        } else if (is_set && nbytes > 0u) {
                            uint8_t b = (uint8_t)(fill_v & 0xFFu);
                            bool use_vec = (nbytes >= 64u);
                            if (b == 0u) {
                                MVReg vv = MVREG_NONE;
                                if (use_vec) {
                                    vv = new_fp(c, 16u);
                                    /* fmov dN, xzr zeroes all 128 bits of qN in 1 insn with no GP reg. */
                                    emit(c, minst_make_2(MI_A64_FMOV_IMM, 8u, loc,
                                        mop_vreg_def(vv), mop_imm(-1)));
                                }
                                uint64_t rem = nbytes, cur = 0u;
                                while (rem > 0u) {
                                    uint8_t w = (use_vec && rem >= 16u) ? 16u
                                              : (rem >= 8u) ? 8u
                                              : (rem >= 4u) ? 4u
                                              : (rem >= 2u) ? 2u : 1u;
                                    MOperand sv = (w == 16u) ? mop_vreg_use(vv)
                                                             : mop_preg_use(A64_XZR);
                                    emit(c, minst_make_3(MI_A64_STR, w, loc,
                                        sv, mop_vreg_use(dstp), mop_imm((int64_t)cur)));
                                    cur += w;
                                    rem -= w;
                                }
                            } else {
                                uint64_t rep = (uint64_t)b * UINT64_C(0x0101010101010101);
                                uint8_t maxw = (nbytes >= 8u) ? 8u : 4u;
                                MVReg fv = new_gp(c, maxw);
                                emit_imm_gp(c, fv, rep, maxw, loc);
                                MVReg vv = MVREG_NONE;
                                if (use_vec) {
                                    vv = new_fp(c, 16u);
                                    MInst dup = minst_make_2(MI_A64_VDUP_GP, 16u, loc,
                                        mop_vreg_def(vv), mop_vreg_use(fv));
                                    dup.arr = MARR_2D;
                                    emit(c, dup);
                                }
                                uint64_t rem = nbytes, cur = 0u;
                                while (rem > 0u) {
                                    uint8_t w = (use_vec && rem >= 16u) ? 16u
                                              : (rem >= 8u) ? 8u
                                              : (rem >= 4u) ? 4u
                                              : (rem >= 2u) ? 2u : 1u;
                                    MVReg sv = (w == 16u) ? vv : fv;
                                    emit(c, minst_make_3(MI_A64_STR, w, loc,
                                        mop_vreg_use(sv), mop_vreg_use(dstp), mop_imm((int64_t)cur)));
                                    cur += w;
                                    rem -= w;
                                }
                            }
                        }
                        if (dst0 != MVREG_NONE) {
                            emit(c, minst_make_2(MI_COPY, 8u, loc,
                                mop_vreg_def(dst0), mop_vreg_use(dstp)));
                        }
                        return true;
                    }
                }
            }
            emit_call_inst(c, inst, loc);
            return true;

        case PIR_OP_CALL_INDIRECT:
            emit_call_inst(c, inst, loc);
            return true;

        case PIR_OP_JMP: {
            pir_isel_emit_branch_pcopy(c->mf, c->fn, c->cur_mblk, c->val_vreg,
                                       &inst->targets[0], loc, mat_op_cb, c);
            uint32_t dst_mblk = c->pir_to_mblk[inst->targets[0].target];
            emit(c, minst_make_1(MI_A64_B, 4u, loc, mop_block(dst_mblk)));
            mfunc_add_edge(c->mf, c->cur_mblk, dst_mblk);
            return true;
        }

        case PIR_OP_BR: {
            uint32_t true_mblk  = prepare_branch_edge(c, &inst->targets[0], loc);
            uint32_t false_mblk = prepare_branch_edge(c, &inst->targets[1], loc);

            /* Check if condition came from a fused or live-flags cmp_* / fcmp_* in the same block! */
            bool fused = false;
            if (inst->operands[0].kind == PIR_OPER_VAL) {
                PirValueId cv = inst->operands[0].u.val;
                const PirValueDef *vd = &c->fn->values.data[cv];
                bool live_flags = (vd->def_inst != PIR_INVALID_ID &&
                                   vd->def_inst == c->last_flags_cmp_id);
                if (vd->def_inst != PIR_INVALID_ID && vd->def_block == cur_pir_blk &&
                    (c->inst_fused[vd->def_inst] || live_flags)) {
                    const PirInst *ci = &c->fn->insts.data[vd->def_inst];
                    if (ci->op >= PIR_OP_CMP_EQ && ci->op <= PIR_OP_CMP_GE_U) {
                        bool emitted_cbz = false;
                        if (!live_flags) {
                            PirInstId and_id = PIR_INVALID_ID;
                            PirOperand tbz_src;
                            uint8_t tbz_bit = 0u;
                            bool tbz_nz = false;
                            if (try_match_tbz_and_cmp(c->fn, c->val_uses, cur_pir_blk, ci,
                                                      &and_id, &tbz_src, &tbz_bit, &tbz_nz) &&
                                c->inst_fused[and_id]) {
                                MVReg rv = mat_op(c, &tbz_src, loc);
                                uint8_t tw = (tbz_bit >= 32u) ? 8u : 4u;
                                MOpcode top = tbz_nz ? MI_A64_TBNZ : MI_A64_TBZ;
                                emit(c, minst_make_3(top, tw, loc, mop_vreg_use(rv),
                                                     mop_imm((int64_t)tbz_bit), mop_block(true_mblk)));
                                emitted_cbz = true;
                            } else if (try_match_tbz_sign_cmp(c->fn, ci,
                                                              &tbz_src, &tbz_bit, &tbz_nz)) {
                                MVReg rv = mat_op(c, &tbz_src, loc);
                                uint8_t tw = (tbz_bit >= 32u) ? 8u : 4u;
                                MOpcode top = tbz_nz ? MI_A64_TBNZ : MI_A64_TBZ;
                                emit(c, minst_make_3(top, tw, loc, mop_vreg_use(rv),
                                                     mop_imm((int64_t)tbz_bit), mop_block(true_mblk)));
                                emitted_cbz = true;
                            } else {
                                PirInstId dyn_and_id = PIR_INVALID_ID, dyn_shl_id = PIR_INVALID_ID;
                                PirOperand dyn_x, dyn_y;
                                uint8_t dyn_w = 4u;
                                bool dyn_nz = false;
                                PirInstId tst_and_id = PIR_INVALID_ID;
                                PirOperand tst_lhs, tst_rhs;
                                bool tst_is_imm = false, tst_is_ne = false;
                                uint64_t tst_imm = 0u;
                                uint8_t tst_w = 4u;
                                if (try_match_dyn_tbz_cmp(c->fn, c->val_uses, c->inst_fused, NULL,
                                                          true, cur_pir_blk, ci,
                                                          &dyn_and_id, &dyn_shl_id,
                                                          &dyn_x, &dyn_y, &dyn_w, &dyn_nz)) {
                                    MVReg rx = mat_op(c, &dyn_x, loc);
                                    MVReg ry = mat_op(c, &dyn_y, loc);
                                    MVReg rt = new_gp(c, dyn_w);
                                    emit(c, minst_make_3(MI_A64_LSR_RR, dyn_w, loc,
                                        mop_vreg_def(rt), mop_vreg_use(rx), mop_vreg_use(ry)));
                                    MOpcode top = dyn_nz ? MI_A64_TBNZ : MI_A64_TBZ;
                                    emit(c, minst_make_3(top, 4u, loc, mop_vreg_use(rt),
                                                         mop_imm(0), mop_block(true_mblk)));
                                    emitted_cbz = true;
                                } else if (try_match_tst_and_cmp(c->fn, c->val_uses, cur_pir_blk, ci,
                                                                 &tst_and_id, &tst_lhs, &tst_is_imm,
                                                                 &tst_imm, &tst_rhs, &tst_w, &tst_is_ne) &&
                                           c->inst_fused[tst_and_id]) {
                                    MVReg rl = mat_op(c, &tst_lhs, loc);
                                    if (tst_is_imm) {
                                        MInst ts = minst_make_3(MI_A64_CMP_RI, tst_w, loc,
                                            mop_vreg_use(rl), mop_imm((int64_t)tst_imm), mop_imm(1));
                                        ts.aux_id = 1u;
                                        emit(c, ts);
                                    } else {
                                        MVReg rr = mat_op(c, &tst_rhs, loc);
                                        MInst ts = minst_make_3(MI_A64_CMP_RR, tst_w, loc,
                                            mop_vreg_use(rl), mop_vreg_use(rr), mop_imm(1));
                                        ts.aux_id = 1u;
                                        emit(c, ts);
                                    }
                                    emit(c, minst_make_2(MI_A64_BCOND, 4u, loc,
                                        mop_cond(tst_is_ne ? MCOND_NE : MCOND_EQ),
                                        mop_block(true_mblk)));
                                    emitted_cbz = true;
                                }
                            }
                        }
                        if (!emitted_cbz && !live_flags && (ci->op == PIR_OP_CMP_EQ || ci->op == PIR_OP_CMP_NE) &&
                            ci->ty.kind == PIR_TYPE_SCALAR && ci->operand_count == 2u) {
                            uint32_t cbits = pir_scalar_bits(ci->ty.u.scalar, 8u);
                            bool is_ptr = (ci->ty.u.scalar == PIR_SCALAR_PTR);
                            uint64_t cmask = (is_ptr || cbits == 64u) ? UINT64_MAX
                                           : (cbits > 0u ? ((UINT64_C(1) << cbits) - 1u) : 0u);
                            for (int side = 0; side < 2 && !emitted_cbz; ++side) {
                                uint64_t zc = 0u;
                                if (!eval_const_int_op(c->fn, &ci->operands[side], &zc) ||
                                    (zc & cmask) != 0u) continue;
                                const PirOperand *vop = &ci->operands[1 - side];
                                if (is_ptr || cbits == 32u || cbits == 64u ||
                                    is_already_zext_subword(c->fn, vop, ci->ty)) {
                                    MVReg rv = mat_op(c, vop, loc);
                                    uint8_t cw = (is_ptr || cbits == 64u) ? 8u : 4u;
                                    MOpcode cop = (ci->op == PIR_OP_CMP_EQ) ? MI_A64_CBZ : MI_A64_CBNZ;
                                    emit(c, minst_make_2(cop, cw, loc, mop_vreg_use(rv), mop_block(true_mblk)));
                                    emitted_cbz = true;
                                }
                            }
                        }
                        if (!emitted_cbz) {
                            if (!live_flags) emit_scalar_int_cmp_flags(c, ci, loc);
                            emit(c, minst_make_2(MI_A64_BCOND, 4u, loc,
                                mop_cond(pir_isel_icmp_to_mcond(ci->op)), mop_block(true_mblk)));
                        }
                        fused = true;
                    } else if (!live_flags && ci->op >= PIR_OP_ADD_OVF_S && ci->op <= PIR_OP_MUL_OVF_U) {
                        MVReg dv = (ci->results[0] != PIR_INVALID_ID) ? c->val_vreg[ci->results[0]] : new_gp(c, pir_type_vreg_bytes(ci->ty));
                        MCond ov_cond = emit_scalar_ovf_core(c, ci->op, ci->ty, &ci->operands[0], &ci->operands[1], dv, 0u, loc, false);
                        emit(c, minst_make_2(MI_A64_BCOND, 4u, loc, mop_cond(ov_cond), mop_block(true_mblk)));
                        fused = true;
                    } else if (ci->op >= PIR_OP_FCMP_OEQ && ci->op <= PIR_OP_FCMP_UGE) {
                        MCond fc_cond;
                        if (fcmp_single_cond(ci->op, &fc_cond)) {
                            if (!live_flags) {
                                MVReg fa = mat_op(c, &ci->operands[0], loc);
                                MVReg fb = mat_op(c, &ci->operands[1], loc);
                                emit(c, minst_make_2(MI_A64_FCMP, pir_type_vreg_bytes(ci->ty), loc,
                                    mop_vreg_use(fa), mop_vreg_use(fb)));
                            }
                            emit(c, minst_make_2(MI_A64_BCOND, 4u, loc,
                                mop_cond(fc_cond), mop_block(true_mblk)));
                            fused = true;
                        }
                    } else if (!live_flags && (ci->op == PIR_OP_AND || ci->op == PIR_OP_OR)) {
                        A64BoolCcmpMatch cm;
                        if (a64_try_match_bool_ccmp(c->fn, c->val_uses, c->inst_fused, NULL, true,
                                                    cur_pir_blk, ci, &cm)) {
                            MCond final_cc = emit_bool_ccmp_flags(c, &cm, loc);
                            emit(c, minst_make_2(MI_A64_BCOND, 4u, loc,
                                mop_cond(final_cc), mop_block(true_mblk)));
                            fused = true;
                        }
                    }
                }
            }
            if (!fused) {
                PirType ti8 = pir_type_scalar(PIR_SCALAR_I8);
                MVReg raw_c = mat_op(c, &inst->operands[0], loc);
                MVReg cond  = is_already_zext_subword(c->fn, &inst->operands[0], ti8)
                              ? raw_c : normalize_int(c, raw_c, ti8, false, loc);
                emit(c, minst_make_2(MI_A64_CBNZ, 4u, loc, mop_vreg_use(cond), mop_block(true_mblk)));
            }
            emit(c, minst_make_1(MI_A64_B, 4u, loc, mop_block(false_mblk)));
            mfunc_add_edge(c->mf, c->cur_mblk, true_mblk);
            mfunc_add_edge(c->mf, c->cur_mblk, false_mblk);
            return true;
        }

        case PIR_OP_SWITCH: {
            uint8_t w = pir_type_vreg_bytes(inst->ty);
            uint32_t def_mblk = prepare_branch_edge(c, &inst->targets[0], loc);
            uint32_t nc = inst->switch_case_count;

            uint32_t *case_mblks = nc ? (uint32_t *)calloc(nc, sizeof(uint32_t)) : NULL;
            if (nc && !case_mblks) abort();
            for (uint32_t i = 0u; i < nc; ++i) {
                case_mblks[i] = prepare_branch_edge(c, &inst->switch_cases[i].target, loc);
            }

            /* Unified per-target jump-table plan (non-JT switches are pre-lowered in LIR). */
            PirSwitchPlan plan = pir_target_plan_switch(c->target, inst);
            bool use_jtable = plan.use_jtable;
            bool jt_signed  = plan.use_signed;

            MVReg val = normalize_int(c, mat_op(c, &inst->operands[0], loc),
                                      inst->ty, use_jtable && jt_signed, loc);

            if (use_jtable) {
                uint32_t jt_id = pir_isel_build_jtable(c->mf, inst, &plan, def_mblk, case_mblks);
                const MJTable *jt = &c->mf->jtables.data[jt_id];

                /* Unsigned 32-bit switches with min_val in [0, UINT32_MAX] use native 32-bit
                 * sub/cmp + ldrsw [x17, wIdx, uxtw #2], avoiding redundant `mov w, w`. */
                bool use_sw32 = (w == 4u && !jt_signed &&
                                 jt->min_val >= 0 && jt->min_val <= (int64_t)UINT32_MAX);
                MVReg sw_val = val;
                if (w == 4u && !use_sw32) {
                    sw_val = new_gp(c, 8u);
                    MInst sx = minst_make(jt_signed ? MI_A64_SXTW : MI_A64_MOV_RR,
                                          jt_signed ? 8u : 4u, loc);
                    sx.op_count = 2u; sx.ops[0] = mop_vreg_def(sw_val); sx.ops[1] = mop_vreg_use(val);
                    emit(c, sx);
                }
                emit(c, minst_make_3(MI_A64_SWITCH_TBL, use_sw32 ? 4u : 8u, loc,
                    mop_vreg_use(sw_val), mop_jtable(jt_id), mop_block(def_mblk)));
                mfunc_add_edge(c->mf, c->cur_mblk, def_mblk);
                for (uint32_t i = 0u; i < nc; ++i) {
                    mfunc_add_edge(c->mf, c->cur_mblk, case_mblks[i]);
                }
            } else {
                /* Linear fallback (defensive; pir_lower_non_jt_switches handles sparse switches). */
                for (uint32_t i = 0u; i < nc; ++i) {
                    uint64_t cv = pir_isel_switch_case_u64(&inst->switch_cases[i], inst->ty);
                    uint64_t cneg = (w <= 4u) ? ((0u - (uint32_t)cv) & 0xFFFFFFFFULL) : (0u - cv);
                    if (a64_is_addsub_uimm(cv)) {
                        emit(c, minst_make_2(MI_A64_CMP_RI, w, loc, mop_vreg_use(val), mop_imm((int64_t)cv)));
                    } else if (cv != 0u && a64_is_addsub_uimm(cneg)) {
                        emit(c, minst_make_2(MI_A64_CMP_RI, w, loc, mop_vreg_use(val), mop_imm(-(int64_t)cneg)));
                    } else {
                        MVReg cv_r = new_gp(c, w);
                        emit_imm_gp(c, cv_r, cv, w, loc);
                        emit(c, minst_make_2(MI_A64_CMP_RR, w, loc, mop_vreg_use(val), mop_vreg_use(cv_r)));
                    }
                    emit(c, minst_make_2(MI_A64_BCOND, 4u, loc, mop_cond(MCOND_EQ), mop_block(case_mblks[i])));
                    mfunc_add_edge(c->mf, c->cur_mblk, case_mblks[i]);
                }
                emit(c, minst_make_1(MI_A64_B, 4u, loc, mop_block(def_mblk)));
                mfunc_add_edge(c->mf, c->cur_mblk, def_mblk);
            }
            free(case_mblks);
            return true;
        }

        case PIR_OP_RET: {
            if (inst->operand_count >= 1u) {
                uint32_t nret = inst->operand_count;
                MVReg rvs[8];
                MPReg rregs[8];
                uint8_t rws[8];
                uint32_t gp_i = 0u, fp_i = 0u;
                for (uint32_t k = 0u; k < nret && k < 8u; ++k) {
                    PirType rty = pir_fn_ret_type(c->fn, k);
                    MVReg rv = mat_op(c, &inst->operands[k], loc);
                    if (nret == 1u && rty.kind == PIR_TYPE_SCALAR &&
                        (rty.u.scalar == PIR_SCALAR_I8 || rty.u.scalar == PIR_SCALAR_I16) &&
                        (c->fn->attrs & (PIR_FATTR_RET_SIGNEXT | PIR_FATTR_RET_ZEROEXT)) != 0u) {
                        rv = normalize_int(c, rv, rty, (c->fn->attrs & PIR_FATTR_RET_SIGNEXT) != 0u, loc);
                    }
                    rvs[k]   = rv;
                    rws[k]   = pir_type_vreg_bytes(rty);
                    rregs[k] = (pir_type_rclass(rty) == MREG_CLASS_FP) ? A64_FP(fp_i++) : A64_GP(gp_i++);
                }
                for (uint32_t k = 0u; k < nret && k < 8u; ++k) {
                    emit(c, minst_make_2(MI_COPY, rws[k], loc, mop_preg_def(rregs[k]), mop_vreg_use(rvs[k])));
                }
                MInst r = minst_make(MI_A64_RET, (nret == 1u) ? rws[0] : 8u, loc);
                r.op_count = (uint8_t)(nret <= MINST_MAX_OPS ? nret : MINST_MAX_OPS);
                for (uint32_t k = 0u; k < r.op_count; ++k) {
                    r.ops[k] = mop_preg_use(rregs[k]);
                }
                emit(c, r);
            } else {
                MInst r = minst_make(MI_A64_RET, 0u, loc);
                emit(c, r);
            }
            return true;
        }

        case PIR_OP_TRAP_IF: {
            MVReg cond = normalize_int(c, mat_op(c, &inst->operands[0], loc),
                                       pir_type_scalar(PIR_SCALAR_I8), false, loc);
            emit(c, minst_make_2(MI_A64_CMP_RI, 4u, loc, mop_vreg_use(cond), mop_imm(0)));
            emit_cond_trap(c, MCOND_NE, loc);
            return true;
        }

        case PIR_OP_DBG_DECLARE: {
            if (inst->dbg_var == PIR_INVALID_ID || inst->operand_count < 1u) return true;
            const PirOperand *op0 = &inst->operands[0];
            if (op0->kind != PIR_OPER_VAL || op0->u.val >= c->fn->values.len) return true;
            PirValueId v = op0->u.val;
            MVarBinding b;
            memset(&b, 0, sizeof(b));
            b.dbg_var    = inst->dbg_var;
            b.vreg       = MVREG_NONE;
            b.exprs      = inst->dbg_expr;
            b.expr_count = inst->dbg_expr_count;
            if (c->val_slot_id && c->val_slot_id[v] != UINT32_MAX) {
                b.kind    = MVAR_LOC_SLOT;
                b.slot_id = c->val_slot_id[v];
                b.disp    = c->val_slot_disp ? c->val_slot_disp[v] : 0;
                mfunc_add_dbg_var(c->mf, b);
            } else if (c->val_vreg && c->val_vreg[v] != MVREG_NONE) {
                b.kind     = MVAR_LOC_VREG;
                b.vreg     = c->val_vreg[v];
                b.is_deref = true;
                mfunc_add_dbg_var(c->mf, b);
            }
            return true;
        }

        case PIR_OP_DBG_VALUE: {
            if (inst->dbg_var == PIR_INVALID_ID || inst->operand_count < 1u) return true;
            const PirOperand *op0 = &inst->operands[0];
            MVarBinding b;
            memset(&b, 0, sizeof(b));
            b.dbg_var    = inst->dbg_var;
            b.vreg       = MVREG_NONE;
            b.exprs      = inst->dbg_expr;
            b.expr_count = inst->dbg_expr_count;
            if (op0->kind == PIR_OPER_VAL) {
                if (op0->u.val >= c->fn->values.len) return true;
                PirValueId v = op0->u.val;
                PirInstId diid = c->fn->values.data[v].def_inst;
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
            return true;
        }

        case PIR_OP_TAILCALL:
        case PIR_OP_TAILCALL_INDIRECT: {
            c->mf->has_calls = true;
            bool is_ind = (inst->op == PIR_OP_TAILCALL_INDIRECT);
            MVReg fn_ptr_v = is_ind ? mat_op(c, &inst->operands[0], loc) : MVREG_NONE;
            uint32_t nargs = (inst->operand_count > 1u) ? (inst->operand_count - 1u) : 0u;
            if (nargs > 0u) {
                PirCallSigInfo csig;
                pir_isel_collect_call_sig(c->mod, inst, &csig);
                const PirParamDecl *cal_params = csig.params;
                uint32_t cal_param_count       = csig.param_count;
                if (is_ind && !cal_params && inst->sig_id < c->mod->sigs.len) {
                    cal_params      = c->mod->sigs.data[inst->sig_id].params;
                    cal_param_count = c->mod->sigs.data[inst->sig_id].param_count;
                }

                PirType  *arg_tys    = (PirType *)calloc(nargs, sizeof(PirType));
                uint32_t *arg_aligns = (uint32_t *)calloc(nargs, sizeof(uint32_t));
                bool     *arg_fstk   = (bool *)calloc(nargs, sizeof(bool));
                ArgLoc   *alocs      = (ArgLoc *)calloc(nargs, sizeof(ArgLoc));
                MVReg    *avregs     = (MVReg *)calloc(nargs, sizeof(MVReg));
                if (!arg_tys || !arg_aligns || !arg_fstk || !alocs || !avregs) abort();

                for (uint32_t k = 0u; k < nargs; ++k) {
                    const PirOperand *op = &inst->operands[1u + k];
                    arg_tys[k] = op->type;
                    if (cal_params && k < cal_param_count) {
                        arg_aligns[k] = cal_params[k].abi_stack_align;
                        arg_fstk[k]   = cal_params[k].abi_force_stack;
                    }
                    if (op->call_stack_align > arg_aligns[k]) {
                        arg_aligns[k] = op->call_stack_align;
                    }
                    if (op->call_force_stack) {
                        arg_fstk[k] = true;
                    }
                    avregs[k] = mat_op(c, op, loc);
                }
                uint64_t out_stack = 0u;
                uint32_t gp_used = 0u, fp_used = 0u;
                plan_call_args(c->target, arg_tys, arg_aligns, arg_fstk, nargs, false, nargs,
                               alocs, &out_stack, &gp_used, &fp_used);
                free(arg_fstk);

                /* 1. Store outgoing stack args directly into caller's incoming arg area. */
                for (uint32_t k = 0u; k < nargs; ++k) {
                    if (alocs[k].is_reg) continue;
                    MInst st = minst_make_2(MI_STORE_OUTARG, alocs[k].mem_bytes, loc,
                                            mop_vreg_use(avregs[k]), mop_imm(alocs[k].stack_off));
                    st.aux_id = 1u; /* Tailcall: store relative to caller's incoming arg base */
                    emit(c, st);
                }
                /* 2. Copy register arguments into ABI physical registers. */
                for (uint32_t k = 0u; k < nargs; ++k) {
                    if (!alocs[k].is_reg) continue;
                    emit(c, minst_make_2(MI_COPY, pir_type_vreg_bytes(arg_tys[k]), loc,
                        mop_preg_def(alocs[k].preg), mop_vreg_use(avregs[k])));
                }
                free(arg_tys);
                free(arg_aligns);
                free(alocs);
                free(avregs);
            }
            if (is_ind) {
                emit(c, minst_make_2(MI_COPY, 8u, loc, mop_preg_def(A64_SCRATCH_GP2), mop_vreg_use(fn_ptr_v)));
                MInst tb = minst_make_1(MI_A64_TAIL_BR, 8u, loc, mop_preg_use(A64_SCRATCH_GP2));
                tb.is_call = true;
                emit(c, tb);
            } else {
                MInst tb = minst_make_1(MI_A64_TAIL_B, 8u, loc,
                    mop_sym(inst->operands[0].u.sym.name, 0, true, false, false));
                tb.is_call = true;
                emit(c, tb);
            }
            return true;
        }

        case PIR_OP_TRAP:
        case PIR_OP_UNREACHABLE: {
            MInst u = minst_make(MI_A64_UDF, 4u, loc);
            emit(c, u);
            return true;
        }

        case PIR_OP_MIN_S: case PIR_OP_MIN_U: case PIR_OP_MAX_S: case PIR_OP_MAX_U:
            if (inst->ty.kind == PIR_TYPE_VECTOR) {
                PirVecType vt = inst->ty.u.vec;
                uint8_t vb = (uint8_t)(pir_vec_bits(vt) / 8u);
                MVReg a = mat_op(c, &inst->operands[0], loc);
                MVReg b = mat_op(c, &inst->operands[1], loc);
                if (a64_is_neon_minmax_vec(vt)) {
                    MOpcode mm = (inst->op == PIR_OP_MIN_S) ? MI_A64_VSMIN
                               : (inst->op == PIR_OP_MAX_S) ? MI_A64_VSMAX
                               : (inst->op == PIR_OP_MIN_U) ? MI_A64_VUMIN : MI_A64_VUMAX;
                    MInst v = minst_make_3(mm, vb, loc, mop_vreg_def(dst0), mop_vreg_use(a), mop_vreg_use(b));
                    v.arr = pir_isel_vec_to_arr(vt);
                    emit(c, v);
                } else {
                    PirOpcode cop = (inst->op == PIR_OP_MIN_S) ? PIR_OP_CMP_LT_S
                                  : (inst->op == PIR_OP_MIN_U) ? PIR_OP_CMP_LT_U
                                  : (inst->op == PIR_OP_MAX_S) ? PIR_OP_CMP_GT_S : PIR_OP_CMP_GT_U;
                    MVReg msk = new_fp(c, vb);
                    emit_vec_cmp(c, cop, msk, a, b, vt, loc);
                    emit_vec_select(c, dst0, msk, a, b, vb, loc);
                }
                return true;
            }
            pir_diag_error(c->diag, inst->src_line, 0u,
                           "ARM64 ISel encountered unlowered HIR opcode %u", (unsigned)inst->op);
            return false;

        /* Always-lowered / HIR-only opcodes (forbidden in verified LIR) */
        case PIR_OP_NEG: case PIR_OP_NOT: case PIR_OP_ABS:
        case PIR_OP_ADD_SAT_S: case PIR_OP_ADD_SAT_U:
        case PIR_OP_SUB_SAT_S: case PIR_OP_SUB_SAT_U:
        case PIR_OP_ICVT_S:
        case PIR_OP_ICVT_U:
        case PIR_OP_ALLOCA:
        case PIR_OP_FIELD_PTR:
        case PIR_OP_ELEM_PTR:
        case PIR_OP_MEMCPY:
        case PIR_OP_MEMMOVE:
        case PIR_OP_MEMSET:
        case PIR_OP_VA_ARG:
        case PIR_OP_VA_ARG_BUF:
        case PIR_OP_VA_COPY:
        case PIR_OP_VA_END:
        case PIR_OP_INVOKE:
        case PIR_OP_INVOKE_INDIRECT:
        case PIR_OP_RESUME:
            pir_diag_error(c->diag, inst->src_line, 0u,
                           "ARM64 ISel encountered unlowered HIR opcode %u", (unsigned)inst->op);
            return false;
    }
    return false;
}

/* =========================================================================
 * Pre-Pass: Use Counts & Fusion Marking (cmp+br, ptr_add+load/store)
 * ========================================================================= */

static void count_uses_in_ops(const PirOperand *ops, uint32_t n, uint32_t *uses) {
    for (uint32_t i = 0u; i < n; ++i) {
        if (ops[i].kind == PIR_OPER_VAL) uses[ops[i].u.val]++;
    }
}

static void analyze_fusion(ISelCtx *c, const PirCfg *cfg) {
    const PirFunction *fn = c->fn;
    for (uint32_t ri = 0u; ri < cfg->rpo_len; ++ri) {
        const PirBlock *blk = &fn->blocks.data[cfg->rpo[ri]];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            count_uses_in_ops(ins->operands, ins->operand_count, c->val_uses);
            count_uses_in_ops(ins->targets[0].args, ins->targets[0].arg_count, c->val_uses);
            count_uses_in_ops(ins->targets[1].args, ins->targets[1].arg_count, c->val_uses);
            for (uint32_t k = 0u; k < ins->switch_case_count; ++k) {
                count_uses_in_ops(ins->switch_cases[k].target.args,
                                  ins->switch_cases[k].target.arg_count, c->val_uses);
            }
        }
    }

    /* Identify values whose every use in the function immediately truncates to <=32-bit scalar. */
    {
        uint32_t *trunc32_uses = (uint32_t *)calloc((size_t)fn->values.len + 1u, sizeof(uint32_t));
        if (!trunc32_uses) abort();
        for (uint32_t ri = 0u; ri < cfg->rpo_len; ++ri) {
            const PirBlock *blk = &fn->blocks.data[cfg->rpo[ri]];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
                if (ins->op == PIR_OP_TRUNC && ins->operand_count == 1u &&
                    ins->operands[0].kind == PIR_OPER_VAL &&
                    ins->ty.kind == PIR_TYPE_SCALAR &&
                    (ins->ty.u.scalar == PIR_SCALAR_I8 ||
                     ins->ty.u.scalar == PIR_SCALAR_I16 ||
                     ins->ty.u.scalar == PIR_SCALAR_I32)) {
                    PirValueId sv = ins->operands[0].u.val;
                    if (sv < fn->values.len) trunc32_uses[sv]++;
                }
            }
        }
        for (uint32_t v = 0u; v < fn->values.len; ++v) {
            if (c->val_uses[v] > 0u && trunc32_uses[v] == c->val_uses[v]) {
                c->val_only_low32[v] = true;
            }
        }
        free(trunc32_uses);
    }

    /* Pre-pass for multi-use constant ptr_add(base, #imm) chain folding across loads/stores. */
    uint32_t *const_pa_ok_uses = (uint32_t *)calloc((size_t)fn->values.len + 1u, sizeof(uint32_t));
    uint8_t  *const_pa_is_base = (uint8_t *)calloc((size_t)fn->values.len + 1u, sizeof(uint8_t));
    if (!const_pa_ok_uses || !const_pa_is_base) abort();
    for (uint32_t ri = 0u; ri < cfg->rpo_len; ++ri) {
        const PirBlock *blk = &fn->blocks.data[cfg->rpo[ri]];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            if (ins->op == PIR_OP_LOAD || ins->op == PIR_OP_STORE) {
                const PirOperand *pop = (ins->op == PIR_OP_LOAD) ? &ins->operands[0] : &ins->operands[1];
                uint8_t mb = pir_type_mem_bytes(ins->ty);
                if (pop->kind == PIR_OPER_VAL && mb > 0u) {
                    PirValueId pv = pop->u.val;
                    if (pv < fn->values.len && c->val_slot_id[pv] == UINT32_MAX) {
                        A64PtrChainCtx ac = { c, mb };
                        PirIselConstPtrChain chain;
                        pir_isel_trace_const_ptr_chain(fn, NULL, NULL, pv,
                                                       -256, (int64_t)4095 * (int64_t)mb,
                                                       a64_ptr_stop_slot, a64_ptr_disp_fits,
                                                       &ac, &chain);
                        if (chain.steps > 0u && chain.base_val < fn->values.len &&
                            c->val_slot_id[chain.base_val] == UINT32_MAX) {
                            const_pa_ok_uses[pv]++;
                            const_pa_is_base[chain.base_val] = 1u;
                        }
                    }
                }
            }
        }
    }
    for (uint32_t pass = 0u; pass < 8u; ++pass) {
        bool prog = false;
        for (uint32_t ri = 0u; ri < cfg->rpo_len; ++ri) {
            const PirBlock *blk = &fn->blocks.data[cfg->rpo[ri]];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                PirInstId iid = blk->insts.data[j];
                if (c->inst_fused[iid]) continue;
                const PirInst *ins = &fn->insts.data[iid];
                if (ins->op == PIR_OP_PTR_ADD && ins->results[0] != PIR_INVALID_ID &&
                    !const_pa_is_base[ins->results[0]] &&
                    c->val_slot_id[ins->results[0]] == UINT32_MAX &&
                    ins->operands[0].kind == PIR_OPER_VAL && ins->operands[1].kind == PIR_OPER_IMM_INT &&
                    c->val_uses[ins->results[0]] > 0u &&
                    const_pa_ok_uses[ins->results[0]] == c->val_uses[ins->results[0]]) {
                    c->inst_fused[iid] = true;
                    prog = true;
                    const_pa_ok_uses[ins->operands[0].u.val]++;
                }
            }
        }
        if (!prog) break;
    }
    free(const_pa_ok_uses);
    free(const_pa_is_base);

    /* Hoist per-block scratch arrays out of the RPO loop (O(N) total instead of O(B*V)).
     * `is_fusion_root` enforces a structural invariant: an instruction that fused a child
     * can never fuse a second conflicting child or itself be fused by an outer instruction. */
    bool     *is_fusion_root = (bool *)calloc((size_t)fn->insts.len + 1u, sizeof(bool));
    uint32_t *pa_uses        = (uint32_t *)calloc((size_t)fn->values.len + 1u, sizeof(uint32_t));
    uint8_t  *pa_mb          = (uint8_t *)calloc((size_t)fn->values.len + 1u, sizeof(uint8_t));
    uint32_t *shl_uses       = (uint32_t *)calloc((size_t)fn->values.len + 1u, sizeof(uint32_t));
    uint32_t *sx_uses        = (uint32_t *)calloc((size_t)fn->values.len + 1u, sizeof(uint32_t));
    if (!is_fusion_root || !pa_uses || !pa_mb || !shl_uses || !sx_uses) abort();

    for (uint32_t ri = 0u; ri < cfg->rpo_len; ++ri) {
        PirBlockId bid = cfg->rpo[ri];
        const PirBlock *blk = &fn->blocks.data[bid];

        /* Linear pre-count of scalar SELECT condition uses in this block (reusing pa_uses). */
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *si = &fn->insts.data[blk->insts.data[j]];
            if (si->op == PIR_OP_SELECT && si->ty.kind == PIR_TYPE_SCALAR &&
                si->operands[0].kind == PIR_OPER_VAL) {
                PirValueId cv = si->operands[0].u.val;
                if (cv < fn->values.len && fn->values.data[cv].def_block == bid) {
                    pa_uses[cv]++;
                }
            }
        }

        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            const PirInst *ins = &fn->insts.data[iid];

            /* Fuse cmp/fcmp + br for any single-use scalar cmp in the same block (SSA operands are immutable). */
            if (ins->op == PIR_OP_BR && ins->operands[0].kind == PIR_OPER_VAL) {
                PirValueId cv = ins->operands[0].u.val;
                const PirValueDef *vd = &fn->values.data[cv];
                if (vd->def_inst != PIR_INVALID_ID && vd->def_block == bid && c->val_uses[cv] == 1u &&
                    !c->inst_fused[vd->def_inst] && !is_fusion_root[vd->def_inst]) {
                    const PirInst *prev = &fn->insts.data[vd->def_inst];
                    if (prev->ty.kind == PIR_TYPE_SCALAR) {
                        MCond dummy;
                        if ((prev->op >= PIR_OP_CMP_EQ && prev->op <= PIR_OP_CMP_GE_U) ||
                            (prev->op >= PIR_OP_FCMP_OEQ && prev->op <= PIR_OP_FCMP_UGE &&
                             fcmp_single_cond(prev->op, &dummy)) ||
                            (prev->op >= PIR_OP_ADD_OVF_S && prev->op <= PIR_OP_MUL_OVF_U &&
                             cv == prev->results[1] && j > 0u && blk->insts.data[j - 1u] == vd->def_inst)) {
                            c->inst_fused[vd->def_inst] = true;
                            is_fusion_root[iid] = true;
                            PirInstId and_id = PIR_INVALID_ID;
                            PirOperand tbz_src;
                            uint8_t tbz_bit = 0u;
                            bool tbz_nz = false;
                            if (try_match_tbz_and_cmp(fn, c->val_uses, bid, prev,
                                                      &and_id, &tbz_src, &tbz_bit, &tbz_nz) &&
                                !c->inst_fused[and_id] && !is_fusion_root[and_id]) {
                                c->inst_fused[and_id] = true;
                            } else {
                                PirInstId dyn_and_id = PIR_INVALID_ID, dyn_shl_id = PIR_INVALID_ID;
                                PirOperand dyn_x, dyn_y;
                                uint8_t dyn_w = 4u;
                                bool dyn_nz = false;
                                PirInstId tst_and_id = PIR_INVALID_ID;
                                PirOperand tst_lhs, tst_rhs;
                                bool tst_is_imm = false, tst_is_ne = false;
                                uint64_t tst_imm = 0u;
                                uint8_t tst_w = 4u;
                                if (try_match_dyn_tbz_cmp(fn, c->val_uses, c->inst_fused,
                                                          is_fusion_root, false, bid, prev,
                                                          &dyn_and_id, &dyn_shl_id,
                                                          &dyn_x, &dyn_y, &dyn_w, &dyn_nz)) {
                                    c->inst_fused[dyn_and_id] = true;
                                    c->inst_fused[dyn_shl_id] = true;
                                } else if (try_match_tst_and_cmp(fn, c->val_uses, bid, prev,
                                                                 &tst_and_id, &tst_lhs, &tst_is_imm,
                                                                 &tst_imm, &tst_rhs, &tst_w, &tst_is_ne) &&
                                           !c->inst_fused[tst_and_id] && !is_fusion_root[tst_and_id]) {
                                    c->inst_fused[tst_and_id] = true;
                                }
                            }
                        } else if (prev->op == PIR_OP_AND || prev->op == PIR_OP_OR) {
                            A64BoolCcmpMatch cm;
                            if (a64_try_match_bool_ccmp(fn, c->val_uses, c->inst_fused, is_fusion_root,
                                                        false, bid, prev, &cm)) {
                                c->inst_fused[vd->def_inst] = true;
                                for (uint32_t fi = 0u; fi < cm.nfused; ++fi) {
                                    c->inst_fused[cm.fused_ids[fi]] = true;
                                }
                                is_fusion_root[iid] = true;
                            }
                        }
                    }
                }
            }

            /* Fuse horizontal shuffle-add reduction tree into `extract(cur, 0)` -> NEON `addv`. */
            if (ins->op == PIR_OP_EXTRACT && !c->inst_fused[iid] && !is_fusion_root[iid]) {
                PirInstId av_fids[8];
                uint32_t av_nf = 0u;
                if (try_match_vec_horiz_addv_extract(fn, c->val_uses, c->inst_fused, is_fusion_root,
                                                     false, bid, ins, NULL, av_fids, &av_nf)) {
                    for (uint32_t fi = 0u; fi < av_nf; ++fi) c->inst_fused[av_fids[fi]] = true;
                    is_fusion_root[iid] = true;
                }
            }

            /* Fuse single-use same-block constant splat into immediate NEON vector shift,
             * or elide redundant shift-mask / fold sub(bits, amt) -> neg(amt) on scalar shifts. */
            if ((ins->op == PIR_OP_SHL || ins->op == PIR_OP_SHR || ins->op == PIR_OP_SAR) &&
                (ins->flags & PIR_FLAG_TRAP) == 0u &&
                ins->operand_count == 2u && ins->operands[1].kind == PIR_OPER_VAL &&
                !c->inst_fused[iid] && !is_fusion_root[iid]) {
                if (ins->ty.kind == PIR_TYPE_VECTOR) {
                    PirValueId sv = ins->operands[1].u.val;
                    if (sv < fn->values.len && c->val_uses[sv] == 1u) {
                        const PirValueDef *svd = &fn->values.data[sv];
                        uint64_t splat_cv = 0u;
                        if (svd->def_inst != PIR_INVALID_ID && svd->def_block == bid &&
                            !c->inst_fused[svd->def_inst] && !is_fusion_root[svd->def_inst] &&
                            fn->insts.data[svd->def_inst].op == PIR_OP_SPLAT &&
                            a64_eval_vec_splat_u64(fn, &ins->operands[1], &splat_cv)) {
                            c->inst_fused[svd->def_inst] = true;
                            is_fusion_root[iid] = true;
                        }
                    }
                } else if (ins->ty.kind == PIR_TYPE_SCALAR) {
                    PirOperand sh_src, sh_add_rhs;
                    uint8_t sh_add_w = 0u;
                    bool sh_neg = false;
                    PirInstId sh_fids[4];
                    uint32_t sh_nf = 0u;
                    if (try_match_shift_amt_elide(fn, c->val_uses, c->inst_fused, is_fusion_root,
                                                  false, bid, ins, &sh_src, &sh_add_rhs, &sh_add_w,
                                                  &sh_neg, sh_fids, &sh_nf)) {
                        for (uint32_t fi = 0u; fi < sh_nf; ++fi) c->inst_fused[sh_fids[fi]] = true;
                        is_fusion_root[iid] = true;
                    }
                }
            }

            /* Fuse select(cmp_ne/eq(and(x, 1<<k), 0), 1, 0) -> ARM64 ubfx,
             * or integer floor/ceil idiom select(x < (float)(int)x, i-1, i) -> fcvtms/fcvtps. */
            if (ins->op == PIR_OP_SELECT && ins->ty.kind == PIR_TYPE_SCALAR &&
                !c->inst_fused[iid] && !is_fusion_root[iid]) {
                PirInstId ucmp_id = PIR_INVALID_ID, uand_id = PIR_INVALID_ID;
                PirOperand usrc;
                uint8_t ubit = 0u, usrc_w = 4u;
                uint32_t fc_rmode = 0u;
                PirOperand fc_x;
                PirType fc_x_ty;
                PirInstId fc_fids[4];
                uint32_t fc_nf = 0u;
                if (try_match_ubfx_select(fn, c->val_uses, bid, ins,
                                          &ucmp_id, &uand_id, &usrc, &ubit, &usrc_w) &&
                    !c->inst_fused[ucmp_id] && !is_fusion_root[ucmp_id] &&
                    !c->inst_fused[uand_id] && !is_fusion_root[uand_id]) {
                    c->inst_fused[ucmp_id] = true;
                    c->inst_fused[uand_id] = true;
                    is_fusion_root[iid]    = true;
                } else if (try_match_int_floor_ceil_select(fn, c->val_uses, c->inst_fused,
                                                           is_fusion_root, false, bid, ins,
                                                           &fc_rmode, &fc_x, &fc_x_ty,
                                                           fc_fids, &fc_nf)) {
                    for (uint32_t fi = 0u; fi < fc_nf; ++fi) c->inst_fused[fc_fids[fi]] = true;
                    is_fusion_root[iid] = true;
                }
            }

            /* Fuse cmp/fcmp + scalar select (csel/fcsel). */
            if (ins->op == PIR_OP_SELECT && ins->ty.kind == PIR_TYPE_SCALAR &&
                !is_fusion_root[iid] && ins->operands[0].kind == PIR_OPER_VAL) {
                PirValueId cv = ins->operands[0].u.val;
                const PirValueDef *vd = &fn->values.data[cv];
                if (vd->def_inst != PIR_INVALID_ID && vd->def_block == bid &&
                    c->val_uses[cv] >= 1u && c->val_uses[cv] <= 4u &&
                    !c->inst_fused[vd->def_inst] && !is_fusion_root[vd->def_inst] &&
                    pa_uses[cv] == c->val_uses[cv]) {
                    const PirInst *prev = &fn->insts.data[vd->def_inst];
                    if (prev->ty.kind == PIR_TYPE_SCALAR) {
                        MCond dummy;
                        if ((prev->op >= PIR_OP_CMP_EQ && prev->op <= PIR_OP_CMP_GE_U) ||
                            (prev->op >= PIR_OP_FCMP_OEQ && prev->op <= PIR_OP_FCMP_UGE &&
                             fcmp_single_cond(prev->op, &dummy))) {
                            c->inst_fused[vd->def_inst] = true;
                            is_fusion_root[iid] = true;
                        } else if ((prev->op == PIR_OP_AND || prev->op == PIR_OP_OR) &&
                                   c->val_uses[cv] == 1u) {
                            A64BoolCcmpMatch cm;
                            if (a64_try_match_bool_ccmp(fn, c->val_uses, c->inst_fused, is_fusion_root,
                                                        false, bid, prev, &cm)) {
                                c->inst_fused[vd->def_inst] = true;
                                for (uint32_t fi = 0u; fi < cm.nfused; ++fi) {
                                    c->inst_fused[cm.fused_ids[fi]] = true;
                                }
                                is_fusion_root[iid] = true;
                            }
                        }
                    }
                }
            }

            /* Fuse single-use same-block sub(0, x) -> cneg, add(x, 1) -> cinc, or vec abs/uabdl. */
            if (ins->op == PIR_OP_SELECT && !c->inst_fused[iid]) {
                if (ins->ty.kind == PIR_TYPE_VECTOR && !is_fusion_root[iid]) {
                    PirInstId vcmp_id = PIR_INVALID_ID, vneg_id = PIR_INVALID_ID;
                    PirOperand abs_d;
                    if (try_match_vec_abs(fn, c->val_uses, bid, ins,
                                          &vcmp_id, &vneg_id, &abs_d) &&
                        !c->inst_fused[vcmp_id] && !is_fusion_root[vcmp_id] &&
                        !c->inst_fused[vneg_id] && !is_fusion_root[vneg_id]) {
                        c->inst_fused[vcmp_id] = true;
                        c->inst_fused[vneg_id] = true;
                        is_fusion_root[iid]    = true;
                        PirInstId sub_id = PIR_INVALID_ID, za_id = PIR_INVALID_ID, zb_id = PIR_INVALID_ID;
                        PirOperand a8_op, b8_op;
                        if (ins->ty.u.vec == PIR_VEC_V8I16 &&
                            try_match_vec_u8_sad(fn, c->val_uses, bid, &abs_d,
                                                 &sub_id, &za_id, &zb_id, &a8_op, &b8_op) &&
                            !c->inst_fused[sub_id] && !is_fusion_root[sub_id] &&
                            !c->inst_fused[za_id]  && !is_fusion_root[za_id]  &&
                            !c->inst_fused[zb_id]  && !is_fusion_root[zb_id]) {
                            c->inst_fused[sub_id] = true;
                            c->inst_fused[za_id]  = true;
                            c->inst_fused[zb_id]  = true;
                        }
                    } else {
                        PirOperand us_a, us_b;
                        PirInstId ufids[2];
                        uint32_t unf = 0u;
                        if (try_match_vec_usub_sat_select(fn, c->val_uses, c->inst_fused, is_fusion_root,
                                                          bid, ins, &us_a, &us_b, ufids, &unf)) {
                            for (uint32_t fi = 0u; fi < unf; ++fi) c->inst_fused[ufids[fi]] = true;
                            is_fusion_root[iid] = true;
                        }
                    }
                } else if (ins->ty.kind == PIR_TYPE_SCALAR) {
                    PirInstId cneg_fids[2];
                    uint32_t cneg_nf = 0u;
                    PirOperand cneg_x;
                    bool cneg_inv = false;
                    if (try_match_cneg_select(fn, c->val_uses, bid, ins,
                                              cneg_fids, &cneg_nf, &cneg_x, &cneg_inv)) {
                        bool ok_cneg = (cneg_nf > 0u);
                        for (uint32_t fi = 0u; ok_cneg && fi < cneg_nf; ++fi) {
                            if (c->inst_fused[cneg_fids[fi]] || is_fusion_root[cneg_fids[fi]]) {
                                ok_cneg = false;
                            }
                        }
                        if (ok_cneg) {
                            for (uint32_t fi = 0u; fi < cneg_nf; ++fi) {
                                c->inst_fused[cneg_fids[fi]] = true;
                            }
                            is_fusion_root[iid] = true;
                        }
                    } else {
                        PirInstId cinc_add_id = PIR_INVALID_ID;
                        PirOperand cinc_x;
                        bool cinc_inv = false;
                        if (try_match_cinc_select(fn, c->val_uses, bid, ins,
                                                  &cinc_add_id, &cinc_x, &cinc_inv) &&
                            !c->inst_fused[cinc_add_id] && !is_fusion_root[cinc_add_id]) {
                            c->inst_fused[cinc_add_id] = true;
                            is_fusion_root[iid]        = true;
                        }
                    }
                }
            }

            /* Fuse single-use same-block fneg into scalar/vector fma -> fmsub/fnmsub/fnmadd/fmls. */
            if (ins->op == PIR_OP_FMA && ins->operand_count == 3u &&
                !c->inst_fused[iid] && !is_fusion_root[iid]) {
                uint32_t max_k = (ins->ty.kind == PIR_TYPE_VECTOR) ? 2u : 3u;
                for (uint32_t fk = 0u; fk < max_k; ++fk) {
                    if (ins->operands[fk].kind != PIR_OPER_VAL) continue;
                    PirValueId fv = ins->operands[fk].u.val;
                    if (fv >= fn->values.len || c->val_uses[fv] != 1u) continue;
                    const PirValueDef *fvd = &fn->values.data[fv];
                    if (fvd->def_inst != PIR_INVALID_ID && fvd->def_block == bid &&
                        !c->inst_fused[fvd->def_inst] && !is_fusion_root[fvd->def_inst] &&
                        fn->insts.data[fvd->def_inst].op == PIR_OP_FNEG) {
                        c->inst_fused[fvd->def_inst] = true;
                        is_fusion_root[iid]          = true;
                    }
                }
            }

            /* Fuse single-use mul + add -> ARM64 madd, add(x, zext(cmp)) -> csinc,
             * or vector uabal / smlal / umlal / mla. */
            if (ins->op == PIR_OP_ADD && !c->inst_fused[iid] && !is_fusion_root[iid]) {
                if (ins->ty.kind == PIR_TYPE_VECTOR) {
                    bool matched_vec_add = false;
                    if (ins->ty.u.vec == PIR_VEC_V8I16) {
                        PirInstId sel_id = PIR_INVALID_ID, cmp_id = PIR_INVALID_ID, neg_id = PIR_INVALID_ID;
                        PirInstId sub_id = PIR_INVALID_ID, za_id = PIR_INVALID_ID, zb_id = PIR_INVALID_ID;
                        PirOperand acc_op, a8_op, b8_op;
                        if (try_match_vec_u8_sadal(fn, c->val_uses, bid, ins,
                                                   &sel_id, &cmp_id, &neg_id, &sub_id, &za_id, &zb_id,
                                                   &acc_op, &a8_op, &b8_op) &&
                            !c->inst_fused[sel_id]) {
                            bool already_uabdl = c->inst_fused[cmp_id] && c->inst_fused[neg_id] &&
                                                 c->inst_fused[sub_id] && c->inst_fused[za_id] &&
                                                 c->inst_fused[zb_id];
                            bool none_fused    = !c->inst_fused[cmp_id] && !is_fusion_root[cmp_id] &&
                                                 !c->inst_fused[neg_id] && !is_fusion_root[neg_id] &&
                                                 !c->inst_fused[sub_id] && !is_fusion_root[sub_id] &&
                                                 !c->inst_fused[za_id]  && !is_fusion_root[za_id]  &&
                                                 !c->inst_fused[zb_id]  && !is_fusion_root[zb_id];
                            if (already_uabdl || none_fused) {
                                c->inst_fused[sel_id] = true;
                                c->inst_fused[cmp_id] = true;
                                c->inst_fused[neg_id] = true;
                                c->inst_fused[sub_id] = true;
                                c->inst_fused[za_id]  = true;
                                c->inst_fused[zb_id]  = true;
                                is_fusion_root[iid]   = true;
                                matched_vec_add       = true;
                            }
                        }
                    }
                    if (!matched_vec_add) {
                        bool wm_s = false;
                        PirOperand wacc, wa_op, wb_op;
                        PirInstId wfids[3];
                        uint32_t wnf = 0u;
                        PirInstId mla_mid = PIR_INVALID_ID;
                        PirOperand mla_acc, mla_m0, mla_m1;
                        if (try_match_vec_widening_mac(fn, c->val_uses, c->inst_fused, is_fusion_root,
                                                       false, bid, ins, &wm_s, &wacc, &wa_op, &wb_op,
                                                       wfids, &wnf)) {
                            for (uint32_t fi = 0u; fi < wnf; ++fi) c->inst_fused[wfids[fi]] = true;
                            is_fusion_root[iid] = true;
                        } else if (try_match_vec_mla(fn, c->val_uses, c->inst_fused, is_fusion_root,
                                                     false, bid, ins, &mla_mid, &mla_acc, &mla_m0, &mla_m1)) {
                            c->inst_fused[mla_mid] = true;
                            is_fusion_root[iid]    = true;
                        }
                    }
                } else {
                    PirInstId av_fids[32];
                    uint32_t av_nf = 0u;
                    bool wm_signed = false;
                    PirOperand wm0, wm1, wra;
                    PirInstId wfids[5], wslids[2];
                    uint32_t wnf = 0u, wnsl = 0u;
                    PirInstId mul_id = PIR_INVALID_ID;
                    PirOperand m0, m1, ra;
                    if (try_match_vec_horiz_addv_add(fn, c->val_uses, c->inst_fused, is_fusion_root,
                                                     false, bid, ins, NULL, NULL, av_fids, &av_nf)) {
                        for (uint32_t fi = 0u; fi < av_nf; ++fi) c->inst_fused[av_fids[fi]] = true;
                        is_fusion_root[iid] = true;
                    } else if (try_match_widening_madd(fn, c->val_uses, c->inst_fused, is_fusion_root,
                                                c->load_sign_ext, false, bid, ins, &wm_signed,
                                                &wm0, &wm1, &wra, wfids, &wnf, wslids, &wnsl)) {
                        for (uint32_t fi = 0u; fi < wnf; ++fi) c->inst_fused[wfids[fi]] = true;
                        for (uint32_t si = 0u; si < wnsl; ++si) c->load_sign_ext[wslids[si]] = true;
                        is_fusion_root[iid] = true;
                    } else if (try_match_madd(fn, c->val_uses, bid, ins, &mul_id, &m0, &m1, &ra) &&
                        !c->inst_fused[mul_id] && !is_fusion_root[mul_id]) {
                        c->inst_fused[mul_id] = true;
                        is_fusion_root[iid]   = true;
                    } else {
                        PirInstId zext_id = PIR_INVALID_ID, cmp_id = PIR_INVALID_ID;
                        PirOperand base_op;
                        MCond ccond = MCOND_EQ;
                        uint32_t fc_rmode = 0u;
                        PirOperand fc_x;
                        PirType fc_x_ty;
                        PirInstId fc_fids[4];
                        uint32_t fc_nf = 0u;
                        if (try_match_int_floor_ceil_addsub(fn, c->val_uses, c->inst_fused,
                                                            is_fusion_root, false, bid, ins,
                                                            &fc_rmode, &fc_x, &fc_x_ty,
                                                            fc_fids, &fc_nf)) {
                            for (uint32_t fi = 0u; fi < fc_nf; ++fi) c->inst_fused[fc_fids[fi]] = true;
                            is_fusion_root[iid] = true;
                        } else if (try_match_cinc_add(fn, c->val_uses, bid, ins,
                                               &zext_id, &cmp_id, &base_op, &ccond) &&
                            !c->inst_fused[zext_id] && !is_fusion_root[zext_id] &&
                            !c->inst_fused[cmp_id]  && !is_fusion_root[cmp_id]) {
                            c->inst_fused[zext_id] = true;
                            c->inst_fused[cmp_id]  = true;
                            is_fusion_root[iid]    = true;
                        }
                    }
                }
            }

            /* Fuse scalar sub -> msub (`ra - m0 * m1`) or integer floor `sub(i, zext(x < fi))`. */
            if (ins->op == PIR_OP_SUB && ins->ty.kind == PIR_TYPE_SCALAR &&
                !c->inst_fused[iid] && !is_fusion_root[iid]) {
                PirInstId mul_id = PIR_INVALID_ID;
                PirOperand m0, m1, ra;
                uint32_t fc_rmode = 0u;
                PirOperand fc_x;
                PirType fc_x_ty;
                PirInstId fc_fids[4];
                uint32_t fc_nf = 0u;
                if (try_match_msub(fn, c->val_uses, bid, ins, &mul_id, &m0, &m1, &ra) &&
                    !c->inst_fused[mul_id] && !is_fusion_root[mul_id]) {
                    c->inst_fused[mul_id] = true;
                    is_fusion_root[iid]   = true;
                } else if (try_match_int_floor_ceil_addsub(fn, c->val_uses, c->inst_fused,
                                                           is_fusion_root, false, bid, ins,
                                                           &fc_rmode, &fc_x, &fc_x_ty,
                                                           fc_fids, &fc_nf)) {
                    for (uint32_t fi = 0u; fi < fc_nf; ++fi) c->inst_fused[fc_fids[fi]] = true;
                    is_fusion_root[iid] = true;
                }
            }

            /* Fuse vector sub -> NEON smlsl/umlsl, mls, or uqsub(max_u/min_u). */
            if (ins->op == PIR_OP_SUB && ins->ty.kind == PIR_TYPE_VECTOR &&
                !c->inst_fused[iid] && !is_fusion_root[iid]) {
                bool wm_s = false;
                PirOperand wacc, wa_op, wb_op;
                PirInstId wfids[3];
                uint32_t wnf = 0u;
                PirInstId mla_mid = PIR_INVALID_ID;
                PirOperand mla_acc, mla_m0, mla_m1;
                PirOperand us_a, us_b;
                PirInstId ufids[2];
                uint32_t unf = 0u;
                if (try_match_vec_widening_mac(fn, c->val_uses, c->inst_fused, is_fusion_root,
                                               false, bid, ins, &wm_s, &wacc, &wa_op, &wb_op,
                                               wfids, &wnf)) {
                    for (uint32_t fi = 0u; fi < wnf; ++fi) c->inst_fused[wfids[fi]] = true;
                    is_fusion_root[iid] = true;
                } else if (try_match_vec_mla(fn, c->val_uses, c->inst_fused, is_fusion_root,
                                             false, bid, ins, &mla_mid, &mla_acc, &mla_m0, &mla_m1)) {
                    c->inst_fused[mla_mid] = true;
                    is_fusion_root[iid]    = true;
                } else if (try_match_vec_usub_sat_sub(fn, c->val_uses, c->inst_fused, is_fusion_root,
                                                      false, bid, ins, &us_a, &us_b, ufids, &unf)) {
                    for (uint32_t fi = 0u; fi < unf; ++fi) c->inst_fused[ufids[fi]] = true;
                    is_fusion_root[iid] = true;
                }
            }

            /* Fuse and(shr(x, lsb), (1<<w)-1) -> ARM64 ubfx, and
             * and(shl(x, lsb), mask) -> ARM64 ubfiz. */
            if (ins->op == PIR_OP_AND && !c->inst_fused[iid] && !is_fusion_root[iid]) {
                PirInstId sh_id = PIR_INVALID_ID;
                PirOperand usrc;
                uint8_t ulsb = 0u, uwidth = 0u;
                if (try_match_ubfx_and(fn, c->val_uses, bid, ins,
                                       &sh_id, &usrc, &ulsb, &uwidth) &&
                    !c->inst_fused[sh_id] && !is_fusion_root[sh_id]) {
                    c->inst_fused[sh_id] = true;
                    is_fusion_root[iid]  = true;
                } else if (try_match_ubfiz_and(fn, c->val_uses, bid, ins,
                                               &sh_id, &usrc, &ulsb, &uwidth) &&
                           !c->inst_fused[sh_id] && !is_fusion_root[sh_id]) {
                    c->inst_fused[sh_id] = true;
                    is_fusion_root[iid]  = true;
                }
            }

            /* Fuse or(shr(lo, k), shl(hi, W - k)) -> ARM64 extr. */
            if (ins->op == PIR_OP_OR && !c->inst_fused[iid] && !is_fusion_root[iid]) {
                PirInstId shr_id = PIR_INVALID_ID, shl_id = PIR_INVALID_ID;
                PirOperand flo, fhi;
                uint8_t fk = 0u;
                if (try_match_funnel_or(fn, c->val_uses, bid, ins,
                                        &shr_id, &shl_id, &flo, &fhi, &fk) &&
                    !c->inst_fused[shr_id] && !is_fusion_root[shr_id] &&
                    !c->inst_fused[shl_id] && !is_fusion_root[shl_id]) {
                    c->inst_fused[shr_id] = true;
                    c->inst_fused[shl_id] = true;
                    is_fusion_root[iid]   = true;
                }
            }

            /* Fuse fptosi/fptoui(floor/ceil/ftrunc(x)) -> single fcvtms/fcvtps/fcvtzs. */
            if ((ins->op == PIR_OP_FPTOSI || ins->op == PIR_OP_FPTOUI) &&
                !c->inst_fused[iid] && !is_fusion_root[iid] &&
                ins->ty.kind == PIR_TYPE_SCALAR &&
                (ins->flags & PIR_FLAG_TRAP) == 0u &&
                ins->operand_count == 1u && ins->operands[0].kind == PIR_OPER_VAL) {
                PirValueId fv = ins->operands[0].u.val;
                if (fv < fn->values.len && c->val_uses[fv] == 1u) {
                    const PirValueDef *fvd = &fn->values.data[fv];
                    if (fvd->def_inst != PIR_INVALID_ID && fvd->def_block == bid &&
                        !c->inst_fused[fvd->def_inst] && !is_fusion_root[fvd->def_inst]) {
                        const PirInst *fi = &fn->insts.data[fvd->def_inst];
                        if ((fi->op == PIR_OP_FLOOR || fi->op == PIR_OP_CEIL || fi->op == PIR_OP_FTRUNC) &&
                            fi->ty.kind == PIR_TYPE_SCALAR && fi->operand_count == 1u &&
                            pir_type_eq(fi->ty, ins->operands[0].type)) {
                            c->inst_fused[fvd->def_inst] = true;
                            is_fusion_root[iid] = true;
                        }
                    }
                }
            }

            /* Fuse fast-math sitofp(fptosi(x)) -> frintz(x). */
            if (ins->op == PIR_OP_SITOFP && !c->inst_fused[iid] && !is_fusion_root[iid] &&
                ins->ty.kind == PIR_TYPE_SCALAR &&
                (ins->flags & PIR_FLAG_FAST) != 0u &&
                ins->operand_count == 1u && ins->operands[0].kind == PIR_OPER_VAL) {
                PirValueId iv = ins->operands[0].u.val;
                if (iv < fn->values.len && c->val_uses[iv] == 1u) {
                    const PirValueDef *ivd = &fn->values.data[iv];
                    if (ivd->def_inst != PIR_INVALID_ID && ivd->def_block == bid &&
                        !c->inst_fused[ivd->def_inst] && !is_fusion_root[ivd->def_inst]) {
                        const PirInst *fi = &fn->insts.data[ivd->def_inst];
                        if (fi->op == PIR_OP_FPTOSI && fi->operand_count == 1u &&
                            (fi->flags & PIR_FLAG_TRAP) == 0u &&
                            pir_isel_fptoi_mode(fi->flags) != PIR_FPTOI_SAT &&
                            pir_type_eq(fi->operands[0].type, ins->ty)) {
                            c->inst_fused[ivd->def_inst] = true;
                            is_fusion_root[iid] = true;
                        }
                    }
                }
            }

            /* Fuse sext(load.i8/i16/i32) in-place by upgrading the load to ldrsb/ldrsh/ldrsw
             * (valid even across blocks because SSA load dominates its uses). */
            if (ins->op == PIR_OP_SEXT && ins->operand_count == 1u &&
                !c->inst_fused[iid] && !is_fusion_root[iid] &&
                ins->results[0] != PIR_INVALID_ID &&
                ins->ty.kind == PIR_TYPE_SCALAR &&
                (ins->ty.u.scalar == PIR_SCALAR_I16 ||
                 ins->ty.u.scalar == PIR_SCALAR_I32 ||
                 ins->ty.u.scalar == PIR_SCALAR_I64) &&
                ins->operands[0].kind == PIR_OPER_VAL) {
                PirValueId lv = ins->operands[0].u.val;
                if (lv < fn->values.len && c->val_uses[lv] == 1u) {
                    const PirValueDef *lvd = &fn->values.data[lv];
                    if (lvd->def_inst != PIR_INVALID_ID && !c->inst_fused[lvd->def_inst] &&
                        !is_fusion_root[lvd->def_inst]) {
                        const PirInst *li = &fn->insts.data[lvd->def_inst];
                        if (li->op == PIR_OP_LOAD && li->ty.kind == PIR_TYPE_SCALAR) {
                            PirScalarType ls = li->ty.u.scalar;
                            PirScalarType ds = ins->ty.u.scalar;
                            if ((ds == PIR_SCALAR_I16 && ls == PIR_SCALAR_I8) ||
                                (ds == PIR_SCALAR_I32 && (ls == PIR_SCALAR_I8 || ls == PIR_SCALAR_I16))) {
                                c->load_sign_ext[lvd->def_inst] = true;
                                c->inst_fused[iid] = true;
                                c->val_vreg[ins->results[0]] = c->val_vreg[lv];
                            } else if (ds == PIR_SCALAR_I64 &&
                                       (ls == PIR_SCALAR_I8 || ls == PIR_SCALAR_I16 ||
                                        ls == PIR_SCALAR_I32)) {
                                c->load_sign_ext[lvd->def_inst] = true;
                                if (ls != PIR_SCALAR_I32) {
                                    c->load_sign_ext64[lvd->def_inst] = true;
                                }
                                c->inst_fused[iid] = true;
                                /* Upgrade load's vreg to the 64-bit destination vreg. */
                                c->val_vreg[lv] = c->val_vreg[ins->results[0]];
                            }
                        }
                    }
                }
            }
        }

        /* External sibling tail-call detection: `call @sym(...); [dbg/copy]; ret` -> `b _sym`. */
        {
            uint32_t tc_call_pos = 0u, tc_ret_pos = 0u;
            if (a64_try_match_sib_tailcall_block(c, blk, &tc_call_pos, &tc_ret_pos)) {
                PirInstId call_iid = blk->insts.data[tc_call_pos];
                PirInstId ret_iid  = blk->insts.data[tc_ret_pos];
                if (!c->inst_fused[call_iid] && !c->inst_fused[ret_iid]) {
                    c->inst_is_tailcall[call_iid] = true;
                    c->inst_fused[ret_iid]        = true;
                    for (uint32_t m = tc_call_pos + 1u; m < tc_ret_pos; ++m) {
                        PirInstId miid = blk->insts.data[m];
                        if (fn->insts.data[miid].op == PIR_OP_COPY) {
                            c->inst_fused[miid] = true;
                        }
                    }
                }
            }
        }

        /* Reset pa_uses entries touched by SELECT pre-count before high-offset & Pass A. */
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirValueId rv = fn->insts.data[blk->insts.data[j]].results[0];
            if (rv != PIR_INVALID_ID) pa_uses[rv] = 0u;
        }

        /* Same-block high-offset [4096..16MiB) const ptr_add -> load/store fusion
         * (materializes shared `add xPage, xBase, #hi12, lsl #12` + `[xPage, #lo12]`). */
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            if (ins->op != PIR_OP_LOAD && ins->op != PIR_OP_STORE) continue;
            const PirOperand *pop = (ins->op == PIR_OP_LOAD) ? &ins->operands[0] : &ins->operands[1];
            uint8_t mb = pir_type_mem_bytes(ins->ty);
            if (pop->kind != PIR_OPER_VAL || mb == 0u) continue;
            PirValueId pv = pop->u.val;
            if (pv >= fn->values.len || c->val_slot_id[pv] != UINT32_MAX) continue;
            const PirValueDef *vd = &fn->values.data[pv];
            if (vd->def_inst == PIR_INVALID_ID || vd->def_block != bid ||
                c->inst_fused[vd->def_inst] || is_fusion_root[vd->def_inst]) continue;
            const PirInst *pa = &fn->insts.data[vd->def_inst];
            if (pa->op != PIR_OP_PTR_ADD || pa->operands[0].kind != PIR_OPER_VAL ||
                pa->operands[1].kind != PIR_OPER_IMM_INT) continue;
            if (c->val_slot_id[pa->operands[0].u.val] != UINT32_MAX ||
                a64_val_def_is_fused(fn, c->inst_fused, &pa->operands[0])) continue;
            int64_t off = eval_ptr_add_imm(pa);
            if (a64_ptr_disp_fits_high(off, mb)) {
                pa_uses[pv]++;
            }
        }
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            const PirInst *pa = &fn->insts.data[iid];
            if (pa->op != PIR_OP_PTR_ADD || pa->results[0] == PIR_INVALID_ID) continue;
            PirValueId pv = pa->results[0];
            if (!c->inst_fused[iid] && !is_fusion_root[iid] &&
                pa_uses[pv] > 0u && pa_uses[pv] == c->val_uses[pv]) {
                c->inst_fused[iid] = true;
            }
            pa_uses[pv] = 0u;
        }

        /* Multi-use (1..8) same-block register-indexed ptr_add -> load/store fusion,
         * followed by shl/mul(idx, mb) and sext/zext.i64(i32) fusion. */
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            if (ins->op != PIR_OP_LOAD && ins->op != PIR_OP_STORE) continue;
            const PirOperand *pop = (ins->op == PIR_OP_LOAD) ? &ins->operands[0] : &ins->operands[1];
            uint8_t mb = pir_type_mem_bytes(ins->ty);
            if (pop->kind != PIR_OPER_VAL || mb == 0u) continue;
            PirValueId pv = pop->u.val;
            if (c->val_uses[pv] == 0u || c->val_uses[pv] > 8u) continue;
            const PirValueDef *vd = &fn->values.data[pv];
            if (vd->def_inst == PIR_INVALID_ID || vd->def_block != bid ||
                c->inst_fused[vd->def_inst] || is_fusion_root[vd->def_inst]) continue;
            const PirInst *pa = &fn->insts.data[vd->def_inst];
            if (pa->op != PIR_OP_PTR_ADD || pa->operands[0].kind != PIR_OPER_VAL ||
                pa->operands[1].kind != PIR_OPER_VAL || pa->ty.kind != PIR_TYPE_SCALAR ||
                (pa->ty.u.scalar != PIR_SCALAR_I32 && pa->ty.u.scalar != PIR_SCALAR_I64)) continue;
            if (pa_mb[pv] == 0u) pa_mb[pv] = mb;
            else if (pa_mb[pv] != mb) pa_mb[pv] = 0xFFu;
            pa_uses[pv]++;
        }
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            const PirInst *pa = &fn->insts.data[iid];
            if (pa->op != PIR_OP_PTR_ADD || pa->results[0] == PIR_INVALID_ID) continue;
            PirValueId pv = pa->results[0];
            if (!c->inst_fused[iid] && !is_fusion_root[iid] &&
                pa_uses[pv] > 0u && pa_uses[pv] == c->val_uses[pv]) {
                c->inst_fused[iid] = true;
            }
        }
        /* Pass B: fuse shl/mul(idx, mb) when all its uses (1..4) are fused ptr_add.i64
         * or (when no-ovf) fused ptr_add.i32 of matching width. */
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            const PirInst *pa = &fn->insts.data[iid];
            if (!c->inst_fused[iid] || pa->op != PIR_OP_PTR_ADD || pa->results[0] == PIR_INVALID_ID ||
                pa->operands[1].kind != PIR_OPER_VAL || pa->ty.kind != PIR_TYPE_SCALAR ||
                (pa->ty.u.scalar != PIR_SCALAR_I64 && pa->ty.u.scalar != PIR_SCALAR_I32)) continue;
            uint8_t mb = pa_mb[pa->results[0]];
            if (mb == 0u || mb == 0xFFu) continue;
            PirValueId iv = pa->operands[1].u.val;
            if (c->val_uses[iv] == 0u || c->val_uses[iv] > 4u) continue;
            const PirValueDef *ivd = &fn->values.data[iv];
            if (ivd->def_inst == PIR_INVALID_ID || ivd->def_block != bid ||
                c->inst_fused[ivd->def_inst] || is_fusion_root[ivd->def_inst]) continue;
            const PirInst *sh = &fn->insts.data[ivd->def_inst];
            PirValueId dummy_v = PIR_INVALID_ID;
            uint8_t dummy_sh = 0u;
            if (a64_match_scale_const(fn, sh, mb, &dummy_v, &dummy_sh)) {
                if (pa->ty.u.scalar == PIR_SCALAR_I32) {
                    PirOperand iop = pir_op_val(dummy_v, fn->values.data[dummy_v].type);
                    if (!a64_i32_scale_no_ovf(fn, sh, &iop, dummy_sh, true)) continue;
                }
                shl_uses[iv]++;
            }
        }
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            const PirInst *sh = &fn->insts.data[iid];
            if ((sh->op == PIR_OP_SHL || sh->op == PIR_OP_MUL) && sh->results[0] != PIR_INVALID_ID &&
                !c->inst_fused[iid] && !is_fusion_root[iid] &&
                shl_uses[sh->results[0]] > 0u && shl_uses[sh->results[0]] == c->val_uses[sh->results[0]]) {
                c->inst_fused[iid] = true;
            }
        }
        /* Pass C: fuse sext.i64(i32) / zext.i64(i32/zext-subword) when all its uses (1..4)
         * are Pass-B fused shl/mul or Pass-A fused ptr_add.i64. */
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            if (!c->inst_fused[iid]) continue;
            const PirInst *ins = &fn->insts.data[iid];
            PirValueId cand = PIR_INVALID_ID;
            uint8_t direct_mb = 0u;
            if ((ins->op == PIR_OP_SHL || ins->op == PIR_OP_MUL) && ins->results[0] != PIR_INVALID_ID &&
                shl_uses[ins->results[0]] > 0u &&
                ins->ty.kind == PIR_TYPE_SCALAR && ins->ty.u.scalar == PIR_SCALAR_I64) {
                if (ins->op == PIR_OP_SHL && ins->operands[0].kind == PIR_OPER_VAL) {
                    cand = ins->operands[0].u.val;
                } else if (ins->op == PIR_OP_MUL) {
                    if (ins->operands[0].kind == PIR_OPER_VAL &&
                        ins->operands[1].kind == PIR_OPER_IMM_INT) {
                        cand = ins->operands[0].u.val;
                    } else if (ins->operands[1].kind == PIR_OPER_VAL &&
                               ins->operands[0].kind == PIR_OPER_IMM_INT) {
                        cand = ins->operands[1].u.val;
                    } else if (ins->operands[0].kind == PIR_OPER_VAL) {
                        uint64_t dummy_c = 0u;
                        if (eval_const_int_op(fn, &ins->operands[1], &dummy_c)) cand = ins->operands[0].u.val;
                        else if (ins->operands[1].kind == PIR_OPER_VAL &&
                                 eval_const_int_op(fn, &ins->operands[0], &dummy_c)) cand = ins->operands[1].u.val;
                    }
                }
            } else if (ins->op == PIR_OP_PTR_ADD && ins->results[0] != PIR_INVALID_ID &&
                       pa_uses[ins->results[0]] > 0u && ins->operands[1].kind == PIR_OPER_VAL &&
                       ins->ty.kind == PIR_TYPE_SCALAR && ins->ty.u.scalar == PIR_SCALAR_I64) {
                PirValueId iv = ins->operands[1].u.val;
                const PirValueDef *ivd = &fn->values.data[iv];
                if (ivd->def_inst == PIR_INVALID_ID || !c->inst_fused[ivd->def_inst]) {
                    cand = iv;
                    direct_mb = pa_mb[ins->results[0]];
                }
            }
            if (cand != PIR_INVALID_ID && c->val_uses[cand] > 0u && c->val_uses[cand] <= 4u) {
                const PirValueDef *svd = &fn->values.data[cand];
                if (svd->def_inst != PIR_INVALID_ID && svd->def_block == bid &&
                    !c->inst_fused[svd->def_inst] && !is_fusion_root[svd->def_inst]) {
                    const PirInst *sx = &fn->insts.data[svd->def_inst];
                    bool matched_sx = false;
                    if (sx->op == PIR_OP_SEXT && sx->operand_count == 1u &&
                        sx->operands[0].kind == PIR_OPER_VAL) {
                        PirType raw_ty = fn->values.data[sx->operands[0].u.val].type;
                        if (raw_ty.kind == PIR_TYPE_SCALAR && raw_ty.u.scalar == PIR_SCALAR_I32) {
                            matched_sx = true;
                        }
                    } else if (sx->op == PIR_OP_ZEXT && sx->operand_count == 1u &&
                               sx->operands[0].kind == PIR_OPER_VAL) {
                        PirType raw_ty = fn->values.data[sx->operands[0].u.val].type;
                        if (raw_ty.kind == PIR_TYPE_SCALAR &&
                            (raw_ty.u.scalar == PIR_SCALAR_I32 ||
                             ((raw_ty.u.scalar == PIR_SCALAR_I8 || raw_ty.u.scalar == PIR_SCALAR_I16) &&
                              is_already_zext_subword(fn, &sx->operands[0], raw_ty)))) {
                            matched_sx = true;
                        }
                    }
                    if (matched_sx) {
                        sx_uses[cand]++;
                        if (direct_mb != 0u && direct_mb != 0xFFu) {
                            if (pa_mb[cand] == 0u) pa_mb[cand] = direct_mb;
                            else if (pa_mb[cand] != direct_mb) pa_mb[cand] = 0xFFu;
                        } else {
                            pa_mb[cand] = 0xFFu;
                        }
                    }
                }
            }
        }
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            const PirInst *sx = &fn->insts.data[iid];
            if ((sx->op == PIR_OP_SEXT || sx->op == PIR_OP_ZEXT) && sx->results[0] != PIR_INVALID_ID &&
                !c->inst_fused[iid] && !is_fusion_root[iid] &&
                sx_uses[sx->results[0]] > 0u && sx_uses[sx->results[0]] == c->val_uses[sx->results[0]]) {
                c->inst_fused[iid] = true;
            }
        }
        /* Pass C2: fuse 32-bit shl/mul [unsafe_s/u] inside Pass-C fused sext.i64 / zext.i64
         * feeding Pass-A fused ptr_add.i64 directly (e.g. [xBase, wIdx, sxtw #1]). */
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            if (!c->inst_fused[iid]) continue;
            const PirInst *sx = &fn->insts.data[iid];
            if ((sx->op != PIR_OP_SEXT && sx->op != PIR_OP_ZEXT) ||
                sx->results[0] == PIR_INVALID_ID || sx_uses[sx->results[0]] == 0u ||
                sx->operand_count != 1u || sx->operands[0].kind != PIR_OPER_VAL) continue;
            uint8_t mb = pa_mb[sx->results[0]];
            if (mb == 0u || mb == 0xFFu) continue;
            PirValueId iv = sx->operands[0].u.val;
            if (c->val_uses[iv] == 0u || c->val_uses[iv] > 4u) continue;
            const PirValueDef *ivd = &fn->values.data[iv];
            if (ivd->def_inst == PIR_INVALID_ID || ivd->def_block != bid ||
                c->inst_fused[ivd->def_inst] || is_fusion_root[ivd->def_inst]) continue;
            const PirInst *sh32 = &fn->insts.data[ivd->def_inst];
            if (sh32->ty.kind != PIR_TYPE_SCALAR || sh32->ty.u.scalar != PIR_SCALAR_I32) continue;
            PirValueId inner_v = PIR_INVALID_ID;
            uint8_t inner_sh = 0u;
            if (a64_match_scale_const(fn, sh32, mb, &inner_v, &inner_sh)) {
                PirOperand iop = pir_op_val(inner_v, fn->values.data[inner_v].type);
                if (a64_i32_scale_no_ovf(fn, sh32, &iop, inner_sh, sx->op == PIR_OP_SEXT)) {
                    shl_uses[iv]++;
                }
            }
        }
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            const PirInst *sh = &fn->insts.data[iid];
            if ((sh->op == PIR_OP_SHL || sh->op == PIR_OP_MUL) && sh->results[0] != PIR_INVALID_ID &&
                !c->inst_fused[iid] && !is_fusion_root[iid] &&
                shl_uses[sh->results[0]] > 0u && shl_uses[sh->results[0]] == c->val_uses[sh->results[0]]) {
                c->inst_fused[iid] = true;
            }
        }
        /* Pass D: fuse non-address-fused ptr_add.i64 -> madd or shifted/extended add/sub. */
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            const PirInst *ins = &fn->insts.data[iid];
            if (ins->op == PIR_OP_PTR_ADD && !c->inst_fused[iid] && !is_fusion_root[iid] &&
                (ins->results[0] == PIR_INVALID_ID || c->val_slot_id[ins->results[0]] == UINT32_MAX)) {
                PirInstId mul_id = PIR_INVALID_ID;
                PirOperand m0, m1, ra;
                if (try_match_madd(fn, c->val_uses, bid, ins, &mul_id, &m0, &m1, &ra) &&
                    !c->inst_fused[mul_id] && !is_fusion_root[mul_id]) {
                    c->inst_fused[mul_id] = true;
                    is_fusion_root[iid]   = true;
                } else {
                    bool is_sub_m = false;
                    PirOperand ma, mb_op;
                    uint8_t lane2 = 0u, sh_m = 0u;
                    PirInstId fids[4];
                    uint32_t nf = 0u;
                    if (try_match_shifted_addsub(fn, c->val_uses, c->inst_fused, is_fusion_root,
                                                 c->load_sign_ext, NULL, false, bid, ins, &is_sub_m, &ma, &mb_op,
                                                 &lane2, &sh_m, fids, &nf)) {
                        for (uint32_t fi = 0u; fi < nf; ++fi) c->inst_fused[fids[fi]] = true;
                        is_fusion_root[iid] = true;
                    }
                }
            }
        }
        /* Pass E: fuse non-fused, non-root add/sub + single-use shl -> add/sub reg, lsl #imm,
         * and non-fused, non-root mul.i64(w32, w32) -> umull/smull. */
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            const PirInst *ins = &fn->insts.data[iid];
            if ((ins->op == PIR_OP_ADD || ins->op == PIR_OP_SUB) &&
                !c->inst_fused[iid] && !is_fusion_root[iid]) {
                bool is_sub_m = false;
                PirOperand ma, mb_op;
                uint8_t lane2 = 0u, sh_m = 0u;
                PirInstId fids[4];
                uint32_t nf = 0u;
                if (try_match_shifted_addsub(fn, c->val_uses, c->inst_fused, is_fusion_root,
                                             c->load_sign_ext, c->val_only_low32, false, bid, ins, &is_sub_m,
                                             &ma, &mb_op, &lane2, &sh_m, fids, &nf)) {
                    for (uint32_t fi = 0u; fi < nf; ++fi) c->inst_fused[fids[fi]] = true;
                    is_fusion_root[iid] = true;
                }
            } else if ((ins->op == PIR_OP_AND || ins->op == PIR_OP_OR || ins->op == PIR_OP_XOR) &&
                       !c->inst_fused[iid] && !is_fusion_root[iid]) {
                if (ins->op == PIR_OP_AND && ins->ty.kind == PIR_TYPE_VECTOR) {
                    for (int side = 1; side >= 0; --side) {
                        MVecArr bic_arr = MARR_NONE;
                        uint8_t bic_imm8 = 0u, bic_sh = 0u;
                        PirInstId splat_id = PIR_INVALID_ID;
                        if (a64_try_match_vec_bic_imm(fn, ins->ty, &ins->operands[side],
                                                      &bic_arr, &bic_imm8, &bic_sh, &splat_id)) {
                            if (splat_id != PIR_INVALID_ID &&
                                ins->operands[side].kind == PIR_OPER_VAL &&
                                ins->operands[side].u.val < fn->values.len &&
                                c->val_uses[ins->operands[side].u.val] == 1u &&
                                fn->values.data[ins->operands[side].u.val].def_block == bid &&
                                !c->inst_fused[splat_id] && !is_fusion_root[splat_id]) {
                                c->inst_fused[splat_id] = true;
                                is_fusion_root[iid]     = true;
                            }
                            break;
                        }
                    }
                    continue;
                }
                A64BoolCcmpMatch cm;
                if ((ins->op == PIR_OP_AND || ins->op == PIR_OP_OR) &&
                    a64_try_match_bool_ccmp(fn, c->val_uses, c->inst_fused, is_fusion_root,
                                            false, bid, ins, &cm)) {
                    for (uint32_t fi = 0u; fi < cm.nfused; ++fi) c->inst_fused[cm.fused_ids[fi]] = true;
                    is_fusion_root[iid] = true;
                    continue;
                }
                PirOperand la, lb;
                uint8_t laux = 0u, llane2 = 0u, lsh = 0u;
                PirInstId lfids[2];
                uint32_t lnf = 0u;
                if (try_match_shifted_logic(fn, c->val_uses, c->inst_fused, is_fusion_root, false,
                                            bid, ins, &la, &lb, &laux, &llane2, &lsh, lfids, &lnf)) {
                    for (uint32_t fi = 0u; fi < lnf; ++fi) c->inst_fused[lfids[fi]] = true;
                    is_fusion_root[iid] = true;
                }
            } else if (ins->op == PIR_OP_MUL && !c->inst_fused[iid] && !is_fusion_root[iid]) {
                bool wm_signed = false;
                PirOperand wm0, wm1;
                PirInstId wfids[4], wslids[2];
                uint32_t wnf = 0u, wnsl = 0u;
                if (ins->ty.kind == PIR_TYPE_VECTOR) {
                    if (try_match_vec_widening_mul(fn, c->val_uses, c->inst_fused, is_fusion_root,
                                                   bid, ins, &wm_signed, &wm0, &wm1, wfids, &wnf) &&
                        wnf > 0u) {
                        for (uint32_t fi = 0u; fi < wnf; ++fi) c->inst_fused[wfids[fi]] = true;
                        is_fusion_root[iid] = true;
                    }
                } else if (try_match_widening_mul(fn, c->val_uses, c->inst_fused, is_fusion_root,
                                                  c->load_sign_ext, false, bid, ins, &wm_signed,
                                                  &wm0, &wm1, wfids, &wnf, wslids, &wnsl) &&
                           wnf > 0u) {
                    for (uint32_t fi = 0u; fi < wnf; ++fi) c->inst_fused[wfids[fi]] = true;
                    for (uint32_t si = 0u; si < wnsl; ++si) c->load_sign_ext[wslids[si]] = true;
                    is_fusion_root[iid] = true;
                }
            } else if (ins->op == PIR_OP_SELECT && ins->ty.kind == PIR_TYPE_VECTOR &&
                       !c->inst_fused[iid] && !is_fusion_root[iid]) {
                /* Run after PIR_OP_SUB so uqsub(max_u/min_u) keeps priority over bare umin/umax. */
                PirInstId mm_cid = PIR_INVALID_ID;
                if (try_match_a64_vec_minmax_select(fn, c->inst_fused, bid, ins,
                                                    &mm_cid, NULL, NULL, NULL) &&
                    ins->operands[0].kind == PIR_OPER_VAL &&
                    ins->operands[0].u.val < fn->values.len &&
                    c->val_uses[ins->operands[0].u.val] == 1u &&
                    !c->inst_fused[mm_cid] && !is_fusion_root[mm_cid]) {
                    c->inst_fused[mm_cid] = true;
                    is_fusion_root[iid]   = true;
                }
            }
        }

        /* Pass F: skip cset on ADD_CARRY/SUB_BORROW whose sole carry-out use is a same-block
         * same-op carry-in separated only by guaranteed flag-preserving instructions. */
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            if (c->inst_fused[iid]) continue;
            const PirInst *ins = &fn->insts.data[iid];
            if ((ins->op != PIR_OP_ADD_CARRY && ins->op != PIR_OP_SUB_BORROW) ||
                ins->ty.kind != PIR_TYPE_SCALAR ||
                pir_scalar_bits(ins->ty.u.scalar, 8u) < 32u) continue;
            PirValueId cout_v = ins->results[1];
            if (cout_v == PIR_INVALID_ID || cout_v >= fn->values.len ||
                c->val_uses[cout_v] != 1u) continue;
            for (uint32_t k = j + 1u; k < blk->insts.len; ++k) {
                PirInstId kid = blk->insts.data[k];
                if (c->inst_fused[kid]) continue;
                const PirInst *ki = &fn->insts.data[kid];
                if (ki->op == ins->op && ki->ty.kind == PIR_TYPE_SCALAR &&
                    pir_scalar_bits(ki->ty.u.scalar, 8u) >= 32u &&
                    ki->operand_count == 3u &&
                    ki->operands[0].kind != PIR_OPER_SYM &&
                    ki->operands[1].kind != PIR_OPER_SYM &&
                    ki->operands[2].kind == PIR_OPER_VAL && ki->operands[2].u.val == cout_v &&
                    !(ki->operands[0].kind == PIR_OPER_VAL && ki->operands[0].u.val == cout_v) &&
                    !(ki->operands[1].kind == PIR_OPER_VAL && ki->operands[1].u.val == cout_v)) {
                    c->carry_skip_cset[iid] = true;
                    break;
                }
                bool uses_cout_or_sym = false;
                for (uint32_t oi = 0u; oi < ki->operand_count; ++oi) {
                    if (ki->operands[oi].kind == PIR_OPER_SYM ||
                        (ki->operands[oi].kind == PIR_OPER_VAL && ki->operands[oi].u.val == cout_v)) {
                        uses_cout_or_sym = true;
                        break;
                    }
                }
                if (uses_cout_or_sym) break;
                bool safe_mid = false;
                if (ki->op == PIR_OP_CONST || ki->op == PIR_OP_COPY) {
                    safe_mid = true;
                } else if ((ki->op == PIR_OP_LOAD || ki->op == PIR_OP_STORE) &&
                           (ki->flags & PIR_FLAG_VOLATILE) == 0u &&
                           ki->ty.kind == PIR_TYPE_SCALAR) {
                    safe_mid = true;
                } else if ((ki->op == PIR_OP_MUL_WIDE_U || ki->op == PIR_OP_MUL_WIDE_S) &&
                           ki->ty.kind == PIR_TYPE_SCALAR &&
                           pir_scalar_bits(ki->ty.u.scalar, 8u) >= 32u) {
                    safe_mid = true;
                } else if ((ki->op == PIR_OP_ZEXT || ki->op == PIR_OP_SEXT || ki->op == PIR_OP_TRUNC) &&
                           ki->ty.kind == PIR_TYPE_SCALAR && !pir_scalar_is_float(ki->ty.u.scalar) &&
                           ki->operands[0].type.kind == PIR_TYPE_SCALAR &&
                           !pir_scalar_is_float(ki->operands[0].type.u.scalar)) {
                    safe_mid = true;
                } else if (ki->op == PIR_OP_PTR_ADD && !is_fusion_root[kid] &&
                           ki->ty.kind == PIR_TYPE_SCALAR) {
                    safe_mid = true;
                } else if ((ki->op == PIR_OP_ADD || ki->op == PIR_OP_SUB || ki->op == PIR_OP_MUL ||
                            ki->op == PIR_OP_AND || ki->op == PIR_OP_OR  || ki->op == PIR_OP_XOR ||
                            ki->op == PIR_OP_SHL || ki->op == PIR_OP_SHR || ki->op == PIR_OP_SAR) &&
                           !is_fusion_root[kid] && ki->ty.kind == PIR_TYPE_SCALAR &&
                           (ki->flags & (PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) == 0u) {
                    safe_mid = true;
                }
                if (!safe_mid) break;
            }
        }

        /* Clear only this block's value entries (O(block_len)). */
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirValueId rv = fn->insts.data[blk->insts.data[j]].results[0];
            if (rv != PIR_INVALID_ID) {
                pa_uses[rv]  = 0u;
                pa_mb[rv]    = 0u;
                shl_uses[rv] = 0u;
                sx_uses[rv]  = 0u;
            }
        }
    }

    free(is_fusion_root);
    free(pa_uses);
    free(pa_mb);
    free(shl_uses);
    free(sx_uses);
}

/* =========================================================================
 * Pre-RA MIR Peephole Pass
 *   1. Redundant UXTB / UXTH / 32-bit MOV_RR -> MI_COPY after zero-extending defs.
 *   2. Single-use AND_RI/AND_RR + CBZ/CBNZ -> TST + B.EQ/B.NE.
 *   3. Cross-block live CMP NZCV reuse across b.<cond> (eliminates duplicate cmp).
 *   4. Coalesce `cset tmp, cc; [copy ...;] copy w0, tmp; ret` -> `cset w0, cc; ret`.
 *   5. Tail-merge identical 2-insn `cset w0, cc; ret` exit blocks.
 * ========================================================================= */

static bool a64_mcond_swap(MCond cc, MCond *out) {
    switch (cc) {
        case MCOND_EQ: *out = MCOND_EQ; return true;
        case MCOND_NE: *out = MCOND_NE; return true;
        case MCOND_GT: *out = MCOND_LT; return true;
        case MCOND_LT: *out = MCOND_GT; return true;
        case MCOND_GE: *out = MCOND_LE; return true;
        case MCOND_LE: *out = MCOND_GE; return true;
        case MCOND_HI: *out = MCOND_CC; return true;
        case MCOND_CC: *out = MCOND_HI; return true;
        case MCOND_CS: *out = MCOND_LS; return true;
        case MCOND_LS: *out = MCOND_CS; return true;
        case MCOND_MI: case MCOND_PL: case MCOND_VS:
        case MCOND_VC: case MCOND_P:  case MCOND_NP:
            return false;
    }
    return false;
}

static bool a64_is_pure_cmp_inst(const MInst *ins) {
    return (ins->op == MI_A64_CMP_RR || ins->op == MI_A64_CMP_RI || ins->op == MI_A64_FCMP) &&
           ins->aux_id == 0u && ins->op_count == 2u && ins->ops[0].kind == MOP_VREG;
}

static MVReg a64_canon_vreg(const MVReg *copy_src, uint32_t nv, MVReg v) {
    for (uint32_t hop = 0u; hop < 4u && v < nv; ++hop) {
        MVReg next = copy_src[v];
        if (next == MVREG_NONE || next == v) break;
        v = next;
    }
    return v;
}

static bool a64_cmp_inst_eq(const MInst *a, const MInst *b,
                            const MVReg *copy_src, uint32_t nv) {
    if (a->op != b->op || a->width != b->width ||
        a->aux_id != b->aux_id || a->op_count != b->op_count || a->op_count != 2u) {
        return false;
    }
    if (a->ops[0].kind != MOP_VREG || b->ops[0].kind != MOP_VREG) return false;
    if (a64_canon_vreg(copy_src, nv, a->ops[0].u.vreg) !=
        a64_canon_vreg(copy_src, nv, b->ops[0].u.vreg)) {
        return false;
    }
    if (a->op == MI_A64_CMP_RI) {
        return a->ops[1].kind == MOP_IMM && b->ops[1].kind == MOP_IMM &&
               a->ops[1].u.imm == b->ops[1].u.imm;
    }
    if (a->ops[1].kind != MOP_VREG || b->ops[1].kind != MOP_VREG) return false;
    return a64_canon_vreg(copy_src, nv, a->ops[1].u.vreg) ==
           a64_canon_vreg(copy_src, nv, b->ops[1].u.vreg);
}

static bool a64_cmp_rr_swapped(const MInst *a, const MInst *b,
                               const MVReg *copy_src, uint32_t nv) {
    if (a->op != MI_A64_CMP_RR || b->op != MI_A64_CMP_RR ||
        a->width != b->width || a->aux_id != 0u || b->aux_id != 0u ||
        a->op_count != 2u || b->op_count != 2u ||
        a->ops[0].kind != MOP_VREG || a->ops[1].kind != MOP_VREG ||
        b->ops[0].kind != MOP_VREG || b->ops[1].kind != MOP_VREG) {
        return false;
    }
    return a64_canon_vreg(copy_src, nv, a->ops[0].u.vreg) ==
           a64_canon_vreg(copy_src, nv, b->ops[1].u.vreg) &&
           a64_canon_vreg(copy_src, nv, a->ops[1].u.vreg) ==
           a64_canon_vreg(copy_src, nv, b->ops[0].u.vreg);
}

static void a64_count_vreg_uses(const MFunc *mf, uint32_t *uses) {
    uint32_t nv = mf->vregs.len;
    memset(uses, 0, (size_t)nv * sizeof(uint32_t));
    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const MInst *ins = &blk->insts.data[j];
            if (ins->op == MI_NOP) continue;
            if (ins->op == MI_PCOPY && ins->aux_id < mf->pcopies.len) {
                const MPCopyBundle *pc = &mf->pcopies.data[ins->aux_id];
                for (uint32_t k = 0u; k < pc->count; ++k) {
                    if (!pc->entries[k].src_is_imm && pc->entries[k].src < nv) {
                        uses[pc->entries[k].src]++;
                    }
                }
                continue;
            }
            for (uint8_t k = 0u; k < ins->op_count; ++k) {
                if (ins->ops[k].kind == MOP_VREG && ins->ops[k].is_use &&
                    ins->ops[k].u.vreg < nv) {
                    uses[ins->ops[k].u.vreg]++;
                }
            }
        }
    }
}

static void a64_compact_block_nops(MBlock *blk) {
    uint32_t w = 0u;
    for (uint32_t j = 0u; j < blk->insts.len; ++j) {
        if (blk->insts.data[j].op != MI_NOP) {
            blk->insts.data[w++] = blk->insts.data[j];
        }
    }
    blk->insts.len = w;
}

static void a64_rebuild_cfg_edges(MFunc *mf) {
    uint32_t nb = mf->blocks.len;
    for (uint32_t b = 0u; b < nb; ++b) {
        mf->blocks.data[b].succs.len = 0u;
        mf->blocks.data[b].preds.len = 0u;
    }
    for (uint32_t b = 0u; b < nb; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const MInst *ins = &blk->insts.data[j];
            for (uint8_t k = 0u; k < ins->op_count; ++k) {
                if (ins->ops[k].kind == MOP_BLOCK && ins->ops[k].u.block_id < nb) {
                    mfunc_add_edge(mf, b, ins->ops[k].u.block_id);
                } else if (ins->ops[k].kind == MOP_JTABLE &&
                           ins->ops[k].u.jtable_id < mf->jtables.len) {
                    const MJTable *jt = &mf->jtables.data[ins->ops[k].u.jtable_id];
                    if (jt->default_blk < nb) mfunc_add_edge(mf, b, jt->default_blk);
                    for (uint32_t ti = 0u; ti < jt->num_entries; ++ti) {
                        if (jt->targets[ti] < nb) mfunc_add_edge(mf, b, jt->targets[ti]);
                    }
                }
            }
        }
    }
}

static void a64_collect_pred_info(const MFunc *mf, bool *is_jt,
                                  uint32_t *pred_cnt, uint32_t *sole_pred) {
    uint32_t nb = mf->blocks.len;
    memset(is_jt, 0, (size_t)nb * sizeof(bool));
    memset(pred_cnt, 0, (size_t)nb * sizeof(uint32_t));
    for (uint32_t b = 0u; b < nb; ++b) sole_pred[b] = MBLOCK_NONE;

    for (uint32_t j = 0u; j < mf->jtables.len; ++j) {
        const MJTable *jt = &mf->jtables.data[j];
        if (jt->default_blk < nb) is_jt[jt->default_blk] = true;
        for (uint32_t k = 0u; k < jt->num_entries; ++k) {
            if (jt->targets[k] < nb) is_jt[jt->targets[k]] = true;
        }
    }
    for (uint32_t b = 0u; b < nb; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const MInst *ins = &blk->insts.data[j];
            if (ins->op == MI_NOP) continue;
            uint32_t tgt = MBLOCK_NONE;
            if (ins->op == MI_A64_B && ins->op_count >= 1u && ins->ops[0].kind == MOP_BLOCK) {
                tgt = ins->ops[0].u.block_id;
            } else if ((ins->op == MI_A64_BCOND || ins->op == MI_A64_CBZ || ins->op == MI_A64_CBNZ) &&
                       ins->op_count >= 2u && ins->ops[1].kind == MOP_BLOCK) {
                tgt = ins->ops[1].u.block_id;
            } else if ((ins->op == MI_A64_TBZ || ins->op == MI_A64_TBNZ) &&
                       ins->op_count >= 3u && ins->ops[2].kind == MOP_BLOCK) {
                tgt = ins->ops[2].u.block_id;
            }
            if (tgt < nb) {
                pred_cnt[tgt]++;
                sole_pred[tgt] = (pred_cnt[tgt] == 1u) ? b : MBLOCK_NONE;
            }
        }
    }
}

/* Iterative Tarjan SCC: marks every block belonging to a cycle (SCC size > 1 or self-loop). */
static void a64_compute_in_loop(const MFunc *mf, bool *in_loop) {
    uint32_t nb = mf->blocks.len;
    memset(in_loop, 0, (size_t)nb * sizeof(bool));
    if (nb == 0u) return;
    uint32_t *disc    = (uint32_t *)calloc((size_t)nb, sizeof(uint32_t));
    uint32_t *low     = (uint32_t *)calloc((size_t)nb, sizeof(uint32_t));
    uint32_t *scc_stk = (uint32_t *)malloc((size_t)nb * sizeof(uint32_t));
    uint32_t *dfs_u   = (uint32_t *)malloc((size_t)nb * sizeof(uint32_t));
    uint32_t *dfs_ei  = (uint32_t *)malloc((size_t)nb * sizeof(uint32_t));
    uint8_t  *on_stk  = (uint8_t *)calloc((size_t)nb, sizeof(uint8_t));
    if (!disc || !low || !scc_stk || !dfs_u || !dfs_ei || !on_stk) abort();

    uint32_t timer = 0u, scc_top = 0u;
    for (uint32_t start = 0u; start < nb; ++start) {
        if (disc[start] != 0u) continue;
        uint32_t dtop = 0u;
        disc[start] = low[start] = ++timer;
        scc_stk[scc_top++] = start;
        on_stk[start] = 1u;
        dfs_u[dtop]  = start;
        dfs_ei[dtop] = 0u;
        dtop++;
        while (dtop > 0u) {
            uint32_t u  = dfs_u[dtop - 1u];
            uint32_t ei = dfs_ei[dtop - 1u];
            const MBlock *ub = &mf->blocks.data[u];
            if (ei < ub->succs.len) {
                dfs_ei[dtop - 1u] = ei + 1u;
                uint32_t v = ub->succs.data[ei];
                if (v >= nb) continue;
                if (v == u) in_loop[u] = true;
                if (disc[v] == 0u) {
                    disc[v] = low[v] = ++timer;
                    scc_stk[scc_top++] = v;
                    on_stk[v] = 1u;
                    dfs_u[dtop]  = v;
                    dfs_ei[dtop] = 0u;
                    dtop++;
                } else if (on_stk[v]) {
                    if (disc[v] < low[u]) low[u] = disc[v];
                }
            } else {
                dtop--;
                if (dtop > 0u) {
                    uint32_t p = dfs_u[dtop - 1u];
                    if (low[u] < low[p]) low[p] = low[u];
                }
                if (low[u] == disc[u]) {
                    uint32_t cnt = 0u;
                    uint32_t s_start = scc_top;
                    for (;;) {
                        uint32_t w = scc_stk[--scc_top];
                        on_stk[w] = 0u;
                        cnt++;
                        if (w == u) break;
                    }
                    if (cnt > 1u) {
                        for (uint32_t k = scc_top; k < s_start; ++k) {
                            in_loop[scc_stk[k]] = true;
                        }
                    }
                }
            }
        }
    }
    free(disc);
    free(low);
    free(scc_stk);
    free(dfs_u);
    free(dfs_ei);
    free(on_stk);
}

static bool a64_is_pure_ccmp_prefix_inst(const MInst *ins) {
    if (ins->is_call || ins->is_volatile) return false;
    switch ((unsigned)ins->op) {
        case MI_COPY:
        case MI_A64_MOVZ: case MI_A64_MOVN: case MI_A64_MOV_RR:
        case MI_A64_ADD_RI: case MI_A64_SUB_RI:
        case MI_A64_ADD_RR: case MI_A64_SUB_RR:
        case MI_A64_AND_RI: case MI_A64_ORR_RI: case MI_A64_EOR_RI:
        case MI_A64_AND_RR: case MI_A64_ORR_RR: case MI_A64_EOR_RR:
        case MI_A64_LSL_RI: case MI_A64_LSR_RI: case MI_A64_ASR_RI: case MI_A64_ROR_RI:
        case MI_A64_UXTB: case MI_A64_UXTH: case MI_A64_SXTB: case MI_A64_SXTH: case MI_A64_SXTW:
        case MI_A64_UBFX:
            break;
        default:
            return false;
    }
    if (ins->op_count < 1u || ins->ops[0].kind != MOP_VREG ||
        !ins->ops[0].is_def || ins->ops[0].is_use) {
        return false;
    }
    for (uint8_t k = 1u; k < ins->op_count; ++k) {
        if (ins->ops[k].kind == MOP_PREG && ins->ops[k].u.preg != A64_XZR) return false;
        if (ins->ops[k].is_def) return false;
    }
    return true;
}

typedef struct {
    bool     is_cbz;
    bool     is_cmp;
    uint32_t cmp_idx;
    uint32_t cond_idx;
    uint32_t uncond_idx;
    MCond    cc;
    uint32_t t_blk;
    uint32_t f_blk;
} A64BranchTail;

static bool a64_parse_branch_tail(const MBlock *blk, bool require_int_cmp2,
                                  A64BranchTail *out) {
    memset(out, 0, sizeof(*out));
    out->cmp_idx = UINT32_MAX;
    uint32_t len = blk->insts.len;
    if (len < 2u) return false;

    uint32_t ui = len;
    while (ui > 0u && blk->insts.data[ui - 1u].op == MI_NOP) ui--;
    if (ui < 2u) return false;
    ui--;
    const MInst *ub = &blk->insts.data[ui];
    if (ub->op != MI_A64_B || ub->op_count != 1u || ub->ops[0].kind != MOP_BLOCK) return false;

    uint32_t ci = ui;
    while (ci > 0u && blk->insts.data[ci - 1u].op == MI_NOP) ci--;
    if (ci == 0u) return false;
    ci--;
    const MInst *cb = &blk->insts.data[ci];
    out->uncond_idx = ui;
    out->cond_idx   = ci;
    out->f_blk      = ub->ops[0].u.block_id;

    if ((cb->op == MI_A64_CBZ || cb->op == MI_A64_CBNZ) &&
        (cb->width == 4u || cb->width == 8u) && cb->op_count == 2u &&
        cb->ops[0].kind == MOP_VREG && cb->ops[1].kind == MOP_BLOCK) {
        out->is_cbz = true;
        out->cc     = (cb->op == MI_A64_CBZ) ? MCOND_EQ : MCOND_NE;
        out->t_blk  = cb->ops[1].u.block_id;
        return out->t_blk != out->f_blk;
    }

    if (cb->op != MI_A64_BCOND || cb->op_count != 2u ||
        cb->ops[0].kind != MOP_COND || cb->ops[1].kind != MOP_BLOCK) {
        return false;
    }
    out->cc    = cb->ops[0].u.cond;
    out->t_blk = cb->ops[1].u.block_id;
    if (out->t_blk == out->f_blk) return false;

    /* Find the immediately preceding flag-setting instruction in this block. */
    uint32_t fi = ci;
    while (fi > 0u) {
        fi--;
        const MInst *mi = &blk->insts.data[fi];
        if (mi->op == MI_NOP) continue;
        if (require_int_cmp2) {
            if ((mi->op == MI_A64_CMP_RR || mi->op == MI_A64_CMP_RI) &&
                mi->aux_id == 0u && (mi->width == 4u || mi->width == 8u) &&
                mi->op_count == 2u && mi->ops[0].kind == MOP_VREG) {
                if (mi->op == MI_A64_CMP_RI) {
                    if (mi->ops[1].kind != MOP_IMM ||
                        mi->ops[1].u.imm < 0 || mi->ops[1].u.imm > 65535) {
                        return false;
                    }
                } else {
                    if (mi->ops[1].kind != MOP_VREG) return false;
                }
                out->is_cmp  = true;
                out->cmp_idx = fi;
                return true;
            }
            return false;
        }
        if (mi->op == MI_A64_CMP_RR || mi->op == MI_A64_CMP_RI || mi->op == MI_A64_CCMP ||
            mi->op == MI_A64_CMP_SXTW || mi->op == MI_A64_CMP_ASR63 ||
            mi->op == MI_A64_ADDS_RR || mi->op == MI_A64_ADDS_RI ||
            mi->op == MI_A64_SUBS_RR || mi->op == MI_A64_SUBS_RI ||
            mi->op == MI_A64_FCMP) {
            out->is_cmp  = true;
            out->cmp_idx = fi;
            return true;
        }
        if (!a64_minst_preserves_flags(mi)) return false;
    }
    return false;
}

static bool a64_match_mir_ascii_alpha_half(const MBlock *blk, uint32_t cmp_idx,
                                           MCond cc_in_range, const uint32_t *vreg_uses,
                                           uint32_t nv, uint32_t *out_sub_idx,
                                           MVReg *out_c, uint8_t *out_w, bool *out_is_lower) {
    const MInst *ci = &blk->insts.data[cmp_idx];
    if (ci->op != MI_A64_CMP_RI || ci->aux_id != 0u ||
        (ci->width != 4u && ci->width != 8u) || ci->op_count != 2u ||
        ci->ops[0].kind != MOP_VREG || ci->ops[1].kind != MOP_IMM) {
        return false;
    }
    int64_t bound = ci->ops[1].u.imm;
    if (!((bound == 25 && cc_in_range == MCOND_LS) ||
          (bound == 26 && cc_in_range == MCOND_CC))) {
        return false;
    }
    MVReg tmp = ci->ops[0].u.vreg;
    if (tmp >= nv || vreg_uses[tmp] != 1u) return false;
    uint32_t si = cmp_idx;
    while (si > 0u && blk->insts.data[si - 1u].op == MI_NOP) si--;
    if (si == 0u) return false;
    si--;
    const MInst *subi = &blk->insts.data[si];
    if ((subi->op != MI_A64_SUB_RI && subi->op != MI_A64_ADD_RI) ||
        subi->width != ci->width || subi->op_count != 3u ||
        subi->ops[0].kind != MOP_VREG || subi->ops[0].u.vreg != tmp ||
        subi->ops[1].kind != MOP_VREG || subi->ops[2].kind != MOP_IMM) {
        return false;
    }
    int64_t delta = (subi->op == MI_A64_SUB_RI) ? subi->ops[2].u.imm : -subi->ops[2].u.imm;
    if (delta == 97)      *out_is_lower = true;
    else if (delta == 65) *out_is_lower = false;
    else                  return false;
    *out_sub_idx = si;
    *out_c       = subi->ops[1].u.vreg;
    *out_w       = ci->width;
    return true;
}

static void a64_block_insert_before(MBlock *blk, uint32_t idx, MInst ins) {
    mblock_push(blk, ins);
    for (uint32_t j = blk->insts.len - 1u; j > idx; --j) {
        blk->insts.data[j] = blk->insts.data[j - 1u];
    }
    blk->insts.data[idx] = ins;
}

static bool a64_block_range_uses_vreg(const MFunc *mf, const MBlock *blk,
                                      uint32_t start, uint32_t end, MVReg v) {
    for (uint32_t j = start; j < end && j < blk->insts.len; ++j) {
        const MInst *ins = &blk->insts.data[j];
        if (ins->op == MI_NOP) continue;
        if (ins->op == MI_PCOPY && ins->aux_id < mf->pcopies.len) {
            const MPCopyBundle *pc = &mf->pcopies.data[ins->aux_id];
            for (uint32_t k = 0u; k < pc->count; ++k) {
                if (!pc->entries[k].src_is_imm && pc->entries[k].src == v) return true;
            }
            continue;
        }
        for (uint8_t k = 0u; k < ins->op_count; ++k) {
            if (ins->ops[k].kind == MOP_VREG && ins->ops[k].is_use &&
                ins->ops[k].u.vreg == v) {
                return true;
            }
        }
    }
    return false;
}

static bool a64_block_range_defs_vreg(const MFunc *mf, const MBlock *blk,
                                      uint32_t start, uint32_t end, MVReg v) {
    for (uint32_t j = start; j < end && j < blk->insts.len; ++j) {
        const MInst *ins = &blk->insts.data[j];
        if (ins->op == MI_NOP) continue;
        if (ins->op == MI_PCOPY && ins->aux_id < mf->pcopies.len) {
            const MPCopyBundle *pc = &mf->pcopies.data[ins->aux_id];
            for (uint32_t k = 0u; k < pc->count; ++k) {
                if (pc->entries[k].dst == v) return true;
            }
            continue;
        }
        for (uint8_t k = 0u; k < ins->op_count; ++k) {
            if (ins->ops[k].kind == MOP_VREG && ins->ops[k].is_def &&
                ins->ops[k].u.vreg == v) {
                return true;
            }
        }
    }
    return false;
}

static bool a64_is_post_idx_mem_cand(const MFunc *mf, const MInst *mem,
                                     const uint32_t *vreg_uses, uint32_t nv,
                                     MVReg *out_base) {
    if ((mem->op != MI_A64_LDR && mem->op != MI_A64_STR) ||
        mem->aux_id != 0u || mem->is_volatile || mem->addr_mode != MADDR_OFFSET ||
        mem->op_count != 3u ||
        (mem->width != 1u && mem->width != 2u && mem->width != 4u &&
         mem->width != 8u && mem->width != 16u) ||
        mem->ops[1].kind != MOP_VREG ||
        mem->ops[2].kind != MOP_IMM || mem->ops[2].u.imm != 0) {
        return false;
    }
    MVReg base = mem->ops[1].u.vreg;
    if (base >= nv || vreg_uses[base] < 2u) return false;
    if (mf->vregs.data[base].rclass != MREG_CLASS_GP ||
        mf->vregs.data[base].byte_size != 8u ||
        mf->vregs.data[base].fixed_preg != MREG_NONE) {
        return false;
    }
    if (mem->op == MI_A64_LDR) {
        if (mem->ops[0].kind != MOP_VREG || mem->ops[0].u.vreg == base) return false;
    } else {
        if (mem->ops[0].kind == MOP_VREG && mem->ops[0].u.vreg == base) return false;
        if (mem->ops[0].kind == MOP_PREG && mem->ops[0].u.preg != A64_XZR) return false;
    }
    *out_base = base;
    return true;
}

static bool a64_is_post_idx_add_cand(const MFunc *mf, const MInst *add,
                                     const uint32_t *vreg_uses, const uint32_t *def_cnt,
                                     uint32_t nv, MVReg *out_new_base, MVReg *out_base,
                                     int64_t *out_step) {
    if ((add->op != MI_A64_ADD_RI && add->op != MI_A64_SUB_RI) ||
        add->width != 8u || add->op_count != 3u ||
        add->ops[0].kind != MOP_VREG || add->ops[1].kind != MOP_VREG ||
        add->ops[2].kind != MOP_IMM) {
        return false;
    }
    MVReg nb_v = add->ops[0].u.vreg;
    MVReg b_v  = add->ops[1].u.vreg;
    int64_t step = (add->op == MI_A64_ADD_RI) ? add->ops[2].u.imm : -add->ops[2].u.imm;
    if (step == 0 || step < -256 || step > 255) return false;
    if (nb_v >= nv || b_v >= nv || nb_v == b_v) return false;
    if (vreg_uses[b_v] < 2u || def_cnt[nb_v] != 1u || vreg_uses[nb_v] == 0u) return false;
    if (mf->vregs.data[b_v].rclass != MREG_CLASS_GP ||
        mf->vregs.data[b_v].byte_size != 8u ||
        mf->vregs.data[b_v].fixed_preg != MREG_NONE ||
        mf->vregs.data[nb_v].rclass != MREG_CLASS_GP ||
        mf->vregs.data[nb_v].byte_size != 8u ||
        mf->vregs.data[nb_v].fixed_preg != MREG_NONE) {
        return false;
    }
    *out_new_base = nb_v;
    *out_base     = b_v;
    *out_step     = step;
    return true;
}

/* Scan `blk[start..end)` for vreg `v`: returns +1 if used before any redef (live),
 * -1 if redefined before any use (killed), or 0 if neither read nor written. */
static int a64_block_vreg_liveness_scan(const MFunc *mf, const MBlock *blk,
                                        uint32_t start, uint32_t end, MVReg v,
                                        uint32_t ignore_idx) {
    for (uint32_t j = start; j < end && j < blk->insts.len; ++j) {
        if (j == ignore_idx) continue;
        const MInst *ins = &blk->insts.data[j];
        if (ins->op == MI_NOP) continue;
        if (ins->op == MI_PCOPY && ins->aux_id < mf->pcopies.len) {
            const MPCopyBundle *pc = &mf->pcopies.data[ins->aux_id];
            for (uint32_t k = 0u; k < pc->count; ++k) {
                if (!pc->entries[k].src_is_imm && pc->entries[k].src == v) return 1;
            }
            for (uint32_t k = 0u; k < pc->count; ++k) {
                if (pc->entries[k].dst == v) return -1;
            }
            continue;
        }
        bool reads = false, writes = false;
        for (uint8_t k = 0u; k < ins->op_count; ++k) {
            if (ins->ops[k].kind == MOP_VREG && ins->ops[k].u.vreg == v) {
                if (ins->ops[k].is_use) reads  = true;
                if (ins->ops[k].is_def) writes = true;
            }
        }
        if (reads)  return 1;
        if (writes) return -1;
    }
    return 0;
}

/* Exact CFG live-out test: returns true if `v` can reach any use starting from successors
 * of `blk_id` without passing through a redefinition of `v` (optionally ignoring one
 * instruction `(ignore_blk, ignore_idx)` being folded away). */
static bool a64_vreg_live_out_of_block(const MFunc *mf, uint32_t blk_id, MVReg v,
                                       uint32_t *bfs_q, uint32_t *vis, uint32_t stamp,
                                       uint32_t ignore_blk, uint32_t ignore_idx) {
    uint32_t nb = mf->blocks.len;
    const MBlock *sb = &mf->blocks.data[blk_id];
    uint32_t qh = 0u, qt = 0u;
    for (uint32_t si = 0u; si < sb->succs.len; ++si) {
        uint32_t s = sb->succs.data[si];
        if (s < nb && vis[s] != stamp) {
            vis[s] = stamp;
            bfs_q[qt++] = s;
        }
    }
    while (qh < qt) {
        uint32_t u = bfs_q[qh++];
        const MBlock *ub = &mf->blocks.data[u];
        int st = a64_block_vreg_liveness_scan(mf, ub, 0u, ub->insts.len, v,
                                              (u == ignore_blk) ? ignore_idx : UINT32_MAX);
        if (st > 0) return true;
        if (st < 0) continue; /* killed along this path */
        for (uint32_t si = 0u; si < ub->succs.len; ++si) {
            uint32_t s = ub->succs.data[si];
            if (s < nb && vis[s] != stamp) {
                vis[s] = stamp;
                bfs_q[qt++] = s;
            }
        }
    }
    return false;
}

/* True iff `v` is provably dead immediately after index `after_idx` in block `blk_id`. */
static bool a64_vreg_dead_after(const MFunc *mf, uint32_t blk_id, uint32_t after_idx,
                                MVReg v, uint32_t *bfs_q, uint32_t *vis, uint32_t stamp) {
    const MBlock *blk = &mf->blocks.data[blk_id];
    int st = a64_block_vreg_liveness_scan(mf, blk, after_idx + 1u, blk->insts.len, v, UINT32_MAX);
    if (st > 0) return false;
    if (st < 0) return true;
    return !a64_vreg_live_out_of_block(mf, blk_id, v, bfs_q, vis, stamp, MBLOCK_NONE, UINT32_MAX);
}

static void a64_rewrite_to_post_index(MFunc *mf, MBlock *mem_blk, uint32_t mem_idx,
                                      MVReg base, MVReg new_base, int64_t step) {
    MInst mem = mem_blk->insts.data[mem_idx];
    mem.addr_mode = MADDR_POST_INDEX;
    mem.ops[1]    = mop_vreg_defuse(new_base);
    mem.ops[2]    = mop_imm(step);
    if (mem.op == MI_A64_LDR && mem.ops[0].kind == MOP_VREG &&
        mem.ops[0].u.vreg < mf->vregs.len &&
        mf->vregs.data[mem.ops[0].u.vreg].rclass == MREG_CLASS_GP) {
        mem.ops[0].is_early_clobber = true;
    }
    mem_blk->insts.data[mem_idx] = mem;
    a64_block_insert_before(mem_blk, mem_idx,
        minst_make_2(MI_COPY, 8u, mem.loc_idx, mop_vreg_def(new_base), mop_vreg_use(base)));
}

typedef enum {
    A64_PDEF_NONE = 0,
    A64_PDEF_SYM,
    A64_PDEF_IMM,
    A64_PDEF_FRAME_ADDR,
    A64_PDEF_FP_IMM
} A64PureDefKind;

typedef struct {
    A64PureDefKind kind;
    MVReg          dst;
    MVReg          aux_dst;    /* Intermediate GP temp for fused MOV*+FMOV_G2F / VDUP_GP */
    uint8_t        width;      /* 4u, 8u, or 16u */
    uint8_t        vreg_bytes; /* mf->vregs.data[dst].byte_size */
    uint8_t        insn_len;   /* 1..5 contiguous instructions */
    uint8_t        fp_subkind; /* 0=FMOV_IMM, 1=GP+FMOV_G2F, 2=GP+VDUP_GP */
    MVecArr        arr;        /* NEON arrangement for VDUP_GP */
    uint64_t       imm_val;
    uint32_t       slot_id;
    int64_t        slot_off;
    const char    *sym_name;
    int64_t        sym_off;
    bool           sym_is_func;
    bool           sym_use_got;
} A64PureDef;

static bool a64_is_call_inst(const MInst *ins) {
    return ins->is_call || ins->op == MI_A64_BL || ins->op == MI_A64_BLR ||
           ins->op == MI_A64_TAIL_B || ins->op == MI_A64_TAIL_BR;
}

static void a64_count_vreg_defs_ex(const MFunc *mf, uint32_t *def_cnt, uint32_t *def_blk) {
    uint32_t nv = mf->vregs.len;
    memset(def_cnt, 0, (size_t)nv * sizeof(uint32_t));
    if (def_blk) {
        for (uint32_t v = 0u; v < nv; ++v) def_blk[v] = MBLOCK_NONE;
    }
    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const MInst *ins = &blk->insts.data[j];
            if (ins->op == MI_NOP) continue;
            if (ins->op == MI_PCOPY && ins->aux_id < mf->pcopies.len) {
                const MPCopyBundle *pc = &mf->pcopies.data[ins->aux_id];
                for (uint32_t k = 0u; k < pc->count; ++k) {
                    if (pc->entries[k].dst < nv) {
                        def_cnt[pc->entries[k].dst] += 16u;
                        if (def_blk) def_blk[pc->entries[k].dst] = b;
                    }
                }
                continue;
            }
            for (uint8_t k = 0u; k < ins->op_count; ++k) {
                if (ins->ops[k].kind == MOP_VREG && ins->ops[k].is_def &&
                    ins->ops[k].u.vreg < nv) {
                    def_cnt[ins->ops[k].u.vreg]++;
                    if (def_blk) def_blk[ins->ops[k].u.vreg] = b;
                }
            }
        }
    }
}

static void a64_count_vreg_defs(const MFunc *mf, uint32_t *def_cnt) {
    a64_count_vreg_defs_ex(mf, def_cnt, NULL);
}

static bool a64_pure_def_eq(const A64PureDef *a, const A64PureDef *b) {
    if (a->kind != b->kind || a->width != b->width || a->vreg_bytes != b->vreg_bytes) {
        return false;
    }
    if (a->kind == A64_PDEF_SYM) {
        return a->sym_off == b->sym_off &&
               a->sym_use_got == b->sym_use_got &&
               a->sym_is_func == b->sym_is_func &&
               a->sym_name != NULL && b->sym_name != NULL &&
               strcmp(a->sym_name, b->sym_name) == 0;
    }
    if (a->kind == A64_PDEF_IMM) {
        return a->imm_val == b->imm_val;
    }
    if (a->kind == A64_PDEF_FRAME_ADDR) {
        return a->slot_id == b->slot_id && a->slot_off == b->slot_off;
    }
    if (a->kind == A64_PDEF_FP_IMM) {
        return a->fp_subkind == b->fp_subkind && a->arr == b->arr && a->imm_val == b->imm_val;
    }
    return false;
}

static bool a64_match_pure_def(const MFunc *mf, const MBlock *blk, uint32_t j,
                               const uint32_t *def_cnt, const uint32_t *vreg_uses,
                               bool allow_fp_fuse, A64PureDef *out) {
    const MInst *ins = &blk->insts.data[j];
    if (ins->op == MI_NOP || ins->is_call || ins->is_volatile) return false;
    uint32_t nv = mf->vregs.len;

    if (ins->op == MI_FRAME_ADDR && !mf->has_alloca_dyn) {
        if (ins->op_count != 3u ||
            ins->ops[0].kind != MOP_VREG || !ins->ops[0].is_def || ins->ops[0].is_use ||
            ins->ops[1].kind != MOP_SLOT || ins->ops[2].kind != MOP_IMM) {
            return false;
        }
        MVReg d = ins->ops[0].u.vreg;
        if (d >= nv || def_cnt[d] != 1u ||
            mf->vregs.data[d].rclass != MREG_CLASS_GP ||
            mf->vregs.data[d].byte_size != 8u ||
            mf->vregs.data[d].fixed_preg != MREG_NONE) {
            return false;
        }
        memset(out, 0, sizeof(*out));
        out->kind       = A64_PDEF_FRAME_ADDR;
        out->dst        = d;
        out->aux_dst    = MVREG_NONE;
        out->width      = 8u;
        out->vreg_bytes = 8u;
        out->insn_len   = 1u;
        out->slot_id    = ins->ops[1].u.slot_id;
        out->slot_off   = ins->ops[2].u.imm;
        return true;
    }

    if (ins->op == MI_A64_FMOV_IMM) {
        if (ins->op_count != 2u || (ins->width != 4u && ins->width != 8u) ||
            ins->ops[0].kind != MOP_VREG || !ins->ops[0].is_def || ins->ops[0].is_use ||
            ins->ops[1].kind != MOP_IMM) {
            return false;
        }
        MVReg d = ins->ops[0].u.vreg;
        if (d >= nv || def_cnt[d] != 1u ||
            mf->vregs.data[d].rclass != MREG_CLASS_FP ||
            mf->vregs.data[d].fixed_preg != MREG_NONE) {
            return false;
        }
        memset(out, 0, sizeof(*out));
        out->kind       = A64_PDEF_FP_IMM;
        out->dst        = d;
        out->aux_dst    = MVREG_NONE;
        out->width      = ins->width;
        out->vreg_bytes = mf->vregs.data[d].byte_size;
        out->insn_len   = 1u;
        out->fp_subkind = 0u;
        out->imm_val    = (uint64_t)ins->ops[1].u.imm;
        return true;
    }

    if (ins->op == MI_A64_SYM_ADDR) {
        if (ins->op_count != 2u ||
            ins->ops[0].kind != MOP_VREG || !ins->ops[0].is_def || ins->ops[0].is_use ||
            ins->ops[1].kind != MOP_SYM || ins->ops[1].u.sym.is_tls ||
            ins->ops[1].u.sym.name == NULL) {
            return false;
        }
        MVReg d = ins->ops[0].u.vreg;
        if (d >= nv || def_cnt[d] != 1u ||
            mf->vregs.data[d].rclass != MREG_CLASS_GP ||
            mf->vregs.data[d].byte_size != 8u ||
            mf->vregs.data[d].fixed_preg != MREG_NONE) {
            return false;
        }
        memset(out, 0, sizeof(*out));
        out->kind        = A64_PDEF_SYM;
        out->dst         = d;
        out->aux_dst     = MVREG_NONE;
        out->width       = 8u;
        out->vreg_bytes  = 8u;
        out->insn_len    = 1u;
        out->sym_name    = ins->ops[1].u.sym.name;
        out->sym_off     = ins->ops[1].u.sym.offset;
        out->sym_is_func = ins->ops[1].u.sym.is_func;
        out->sym_use_got = ins->ops[1].u.sym.use_got;
        return true;
    }

    bool matched_gp_imm = false;
    MVReg gp_d = MVREG_NONE;
    uint8_t gp_w = 0u;
    uint8_t gp_len = 0u;
    uint64_t gp_val = 0u;

    if (ins->op == MI_A64_ORR_RI) {
        if (ins->op_count == 3u && (ins->width == 4u || ins->width == 8u) &&
            ins->ops[0].kind == MOP_VREG && ins->ops[0].is_def && !ins->ops[0].is_use &&
            ins->ops[1].kind == MOP_PREG && ins->ops[1].u.preg == A64_XZR &&
            ins->ops[2].kind == MOP_IMM) {
            MVReg d = ins->ops[0].u.vreg;
            if (d < nv && def_cnt[d] == 1u &&
                mf->vregs.data[d].rclass == MREG_CLASS_GP &&
                mf->vregs.data[d].fixed_preg == MREG_NONE) {
                gp_w   = (ins->width <= 4u) ? 4u : 8u;
                gp_val = (uint64_t)ins->ops[2].u.imm;
                if (gp_w == 4u) gp_val &= 0xFFFFFFFFULL;
                gp_d   = d;
                gp_len = 1u;
                matched_gp_imm = true;
            }
        }
    } else if (ins->op == MI_A64_MOVZ || ins->op == MI_A64_MOVN) {
        if (ins->op_count == 2u && (ins->width == 4u || ins->width == 8u) &&
            ins->ops[0].kind == MOP_VREG && ins->ops[0].is_def && !ins->ops[0].is_use &&
            ins->ops[1].kind == MOP_IMM) {
            uint8_t w  = (ins->width <= 4u) ? 4u : 8u;
            uint8_t sh = ins->aux_width;
            MVReg d = ins->ops[0].u.vreg;
            if (((w == 4u && (sh == 0u || sh == 16u)) ||
                 (w == 8u && (sh == 0u || sh == 16u || sh == 32u || sh == 48u))) &&
                d < nv &&
                mf->vregs.data[d].rclass == MREG_CLASS_GP &&
                mf->vregs.data[d].fixed_preg == MREG_NONE) {
                uint64_t imm16 = (uint64_t)ins->ops[1].u.imm & 0xFFFFULL;
                uint64_t val = (ins->op == MI_A64_MOVZ) ? (imm16 << sh) : ~(imm16 << sh);
                uint8_t len = 1u;
                while (len < 4u && j + (uint32_t)len < blk->insts.len) {
                    const MInst *ki = &blk->insts.data[j + (uint32_t)len];
                    if (ki->op != MI_A64_MOVK || ki->is_call || ki->is_volatile ||
                        ki->op_count != 2u || ki->width != ins->width ||
                        ki->ops[0].kind != MOP_VREG || !ki->ops[0].is_def || !ki->ops[0].is_use ||
                        ki->ops[0].u.vreg != d || ki->ops[1].kind != MOP_IMM) {
                        break;
                    }
                    uint8_t ksh = ki->aux_width;
                    if ((w == 4u && ksh != 0u && ksh != 16u) ||
                        (w == 8u && ksh != 0u && ksh != 16u && ksh != 32u && ksh != 48u)) {
                        break;
                    }
                    uint64_t kimm = (uint64_t)ki->ops[1].u.imm & 0xFFFFULL;
                    val = (val & ~(UINT64_C(0xFFFF) << ksh)) | (kimm << ksh);
                    len++;
                }
                if (def_cnt[d] == (uint32_t)len) {
                    if (w == 4u) val &= 0xFFFFFFFFULL;
                    gp_d   = d;
                    gp_w   = w;
                    gp_len = len;
                    gp_val = val;
                    matched_gp_imm = true;
                }
            }
        }
    }

    if (!matched_gp_imm) return false;

    /* Check if this GP constant feeds a single-use adjacent FMOV_G2F or VDUP_GP! */
    if (allow_fp_fuse && vreg_uses != NULL &&
        vreg_uses[gp_d] == (uint32_t)gp_len && /* only MOVK self-uses + 1 real use */
        j + (uint32_t)gp_len < blk->insts.len) {
        const MInst *nx = &blk->insts.data[j + (uint32_t)gp_len];
        if ((nx->op == MI_A64_FMOV_G2F || nx->op == MI_A64_VDUP_GP) &&
            !nx->is_call && !nx->is_volatile && nx->op_count == 2u &&
            nx->ops[0].kind == MOP_VREG && nx->ops[0].is_def && !nx->ops[0].is_use &&
            nx->ops[1].kind == MOP_VREG && nx->ops[1].is_use && nx->ops[1].u.vreg == gp_d) {
            MVReg fd = nx->ops[0].u.vreg;
            if (fd < nv && def_cnt[fd] == 1u &&
                mf->vregs.data[fd].rclass == MREG_CLASS_FP &&
                mf->vregs.data[fd].fixed_preg == MREG_NONE) {
                memset(out, 0, sizeof(*out));
                out->kind       = A64_PDEF_FP_IMM;
                out->dst        = fd;
                out->aux_dst    = gp_d;
                out->width      = nx->width;
                out->vreg_bytes = mf->vregs.data[fd].byte_size;
                out->insn_len   = (uint8_t)(gp_len + 1u);
                out->fp_subkind = (nx->op == MI_A64_FMOV_G2F) ? 1u : 2u;
                out->arr        = (nx->op == MI_A64_VDUP_GP) ? nx->arr : MARR_NONE;
                out->imm_val    = gp_val;
                return true;
            }
        }
    }

    memset(out, 0, sizeof(*out));
    out->kind       = A64_PDEF_IMM;
    out->dst        = gp_d;
    out->aux_dst    = MVREG_NONE;
    out->width      = gp_w;
    out->vreg_bytes = mf->vregs.data[gp_d].byte_size;
    out->insn_len   = gp_len;
    out->imm_val    = gp_val;
    return true;
}

static MVReg a64_resolve_repl(const MVReg *repl, uint32_t nv, MVReg v) {
    while (v < nv && repl[v] != MVREG_NONE && repl[v] != v) {
        v = repl[v];
    }
    return v;
}

static void a64_apply_vreg_repl(MFunc *mf, const MVReg *repl, uint32_t nv) {
    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            MInst *ins = &blk->insts.data[j];
            if (ins->op == MI_NOP) continue;
            if (ins->op == MI_PCOPY && ins->aux_id < mf->pcopies.len) {
                MPCopyBundle *pc = &mf->pcopies.data[ins->aux_id];
                for (uint32_t k = 0u; k < pc->count; ++k) {
                    if (!pc->entries[k].src_is_imm && pc->entries[k].src < nv) {
                        pc->entries[k].src = a64_resolve_repl(repl, nv, pc->entries[k].src);
                    }
                }
                continue;
            }
            for (uint8_t k = 0u; k < ins->op_count; ++k) {
                if (ins->ops[k].kind == MOP_VREG && ins->ops[k].is_use &&
                    ins->ops[k].u.vreg < nv) {
                    ins->ops[k].u.vreg = a64_resolve_repl(repl, nv, ins->ops[k].u.vreg);
                }
            }
        }
    }
    for (uint32_t i = 0u; i < mf->dbg_vars.len; ++i) {
        if (mf->dbg_vars.data[i].kind == MVAR_LOC_VREG && mf->dbg_vars.data[i].vreg < nv) {
            mf->dbg_vars.data[i].vreg = a64_resolve_repl(repl, nv, mf->dbg_vars.data[i].vreg);
        }
    }
}

static void a64_block_insert_many_before(MBlock *blk, uint32_t idx,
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

static uint32_t a64_preheader_insert_pos(const MBlock *blk) {
    uint32_t pos = blk->insts.len;
    while (pos > 0u) {
        const MInst *ins = &blk->insts.data[pos - 1u];
        if (ins->op == MI_NOP || ins->op == MI_PCOPY ||
            ins->op == MI_A64_B || ins->op == MI_A64_BCOND ||
            ins->op == MI_A64_CBZ || ins->op == MI_A64_CBNZ ||
            ins->op == MI_A64_TBZ || ins->op == MI_A64_TBNZ ||
            ins->op == MI_A64_RET || ins->op == MI_A64_TAIL_B ||
            ins->op == MI_A64_TAIL_BR || ins->op == MI_A64_UDF) {
            pos--;
            continue;
        }
        break;
    }
    /* Keep CMP/FCMP adjacent to a trailing BCOND for macro-op fusion. */
    if (pos > 0u && pos < blk->insts.len &&
        blk->insts.data[pos].op == MI_A64_BCOND) {
        const MInst *prev = &blk->insts.data[pos - 1u];
        if ((prev->op == MI_A64_CMP_RR || prev->op == MI_A64_CMP_RI ||
             prev->op == MI_A64_FCMP) &&
            !prev->is_call && !prev->is_volatile) {
            bool has_preg = false;
            for (uint8_t k = 0u; k < prev->op_count; ++k) {
                if (prev->ops[k].kind == MOP_PREG && prev->ops[k].u.preg != A64_XZR) {
                    has_preg = true;
                    break;
                }
            }
            if (!has_preg) pos--;
        }
    }
    return pos;
}

static bool a64_doms(const uint32_t *idom, const uint32_t *rpo_num, uint32_t a, uint32_t b) {
    if (a == b) return true;
    uint32_t ra = rpo_num[a];
    while (b != a && rpo_num[b] > ra) {
        uint32_t p = idom[b];
        if (p == b || p == UINT32_MAX) return false;
        b = p;
    }
    return b == a;
}

/* Step 6a: Intra-block CSE for MI_A64_SYM_ADDR and GP integer constants (between calls). */
static void a64_cse_pure_defs(MFunc *mf) {
    uint32_t nb = mf->blocks.len;
    uint32_t nv = mf->vregs.len;
    if (nb == 0u || nv == 0u) return;

    uint32_t *def_cnt = (uint32_t *)calloc((size_t)nv, sizeof(uint32_t));
    MVReg    *repl    = (MVReg *)malloc((size_t)nv * sizeof(MVReg));
    if (!def_cnt || !repl) abort();
    for (uint32_t v = 0u; v < nv; ++v) repl[v] = MVREG_NONE;
    a64_count_vreg_defs(mf, def_cnt);

    enum { CSE_CAP = 32u };
    A64PureDef tab[CSE_CAP];
    uint32_t   tab_idx[CSE_CAP];
    bool       any_repl = false;

    for (uint32_t b = 0u; b < nb; ++b) {
        MBlock *blk = &mf->blocks.data[b];
        uint32_t tab_len  = 0u;
        uint32_t tab_next = 0u;
        bool blk_mod = false;

        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const MInst *ins = &blk->insts.data[j];
            if (ins->op == MI_NOP) continue;
            if (a64_is_call_inst(ins)) {
                tab_len  = 0u;
                tab_next = 0u;
                continue;
            }
            A64PureDef pd;
            if (!a64_match_pure_def(mf, blk, j, def_cnt, NULL, false, &pd)) continue;

            uint32_t hit        = CSE_CAP;
            uint32_t stale_slot = CSE_CAP;
            for (uint32_t ti = 0u; ti < tab_len; ++ti) {
                if (!a64_pure_def_eq(&tab[ti], &pd)) continue;
                /* Cap reuse distance for cheap 1-insn immediates so we don't inflate live ranges. */
                if ((pd.kind == A64_PDEF_IMM || pd.kind == A64_PDEF_FP_IMM) &&
                    pd.insn_len == 1u && (j - tab_idx[ti]) > 64u) {
                    stale_slot = ti;
                    continue;
                }
                hit = ti;
                break;
            }

            if (hit < tab_len && tab[hit].dst != pd.dst) {
                repl[pd.dst] = tab[hit].dst;
                tab_idx[hit] = j;
                for (uint8_t di = 0u; di < pd.insn_len; ++di) {
                    blk->insts.data[j + (uint32_t)di].op       = MI_NOP;
                    blk->insts.data[j + (uint32_t)di].op_count = 0u;
                }
                def_cnt[pd.dst] = 0u;
                blk_mod  = true;
                any_repl = true;
            } else if (hit == CSE_CAP) {
                uint32_t slot = (stale_slot < tab_len) ? stale_slot
                              : (tab_len < CSE_CAP)    ? tab_len++
                                                       : (tab_next++ % CSE_CAP);
                tab[slot]     = pd;
                tab_idx[slot] = j;
            }
            j += (uint32_t)pd.insn_len - 1u;
        }
        if (blk_mod) {
            a64_compact_block_nops(blk);
        }
    }

    if (any_repl) {
        a64_apply_vreg_repl(mf, repl, nv);
    }
    free(def_cnt);
    free(repl);
}

/* Step 6b: Single-preheader Loop LICM for MI_A64_SYM_ADDR and multi-insn MOVZ/MOVN+MOVK*. */
static void a64_licm_pure_defs(MFunc *mf) {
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
            rpo[po_len++] = u; /* Temporarily post-order */
        }
    }
    /* Reverse post-order in place. */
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

    /* 2. Precompute per-block call / switch flags, per-vreg def counts/blocks, and use counts. */
    uint8_t  *blk_has_call = (uint8_t *)calloc((size_t)nb, sizeof(uint8_t));
    uint8_t  *blk_has_sw   = (uint8_t *)calloc((size_t)nb, sizeof(uint8_t));
    uint8_t  *blk_is_exit  = (uint8_t *)calloc((size_t)nb, sizeof(uint8_t));
    uint32_t *def_cnt      = (uint32_t *)calloc((size_t)nv, sizeof(uint32_t));
    uint32_t *def_blk      = (uint32_t *)malloc((size_t)nv * sizeof(uint32_t));
    uint32_t *vreg_uses    = (uint32_t *)calloc((size_t)nv, sizeof(uint32_t));
    MVReg    *repl         = (MVReg *)malloc((size_t)nv * sizeof(MVReg));
    uint32_t *in_cur_loop  = (uint32_t *)calloc((size_t)nb, sizeof(uint32_t));
    uint32_t *loop_blks    = (uint32_t *)malloc((size_t)nb * sizeof(uint32_t));
    uint32_t *bfs_q        = (uint32_t *)malloc((size_t)nb * sizeof(uint32_t));
    uint32_t *cf_vis       = (uint32_t *)calloc((size_t)nb, sizeof(uint32_t));
    uint32_t *vreg_kstamp  = (uint32_t *)calloc((size_t)nv, sizeof(uint32_t));
    uint32_t *vreg_kid     = (uint32_t *)calloc((size_t)nv, sizeof(uint32_t));
    if (!blk_has_call || !blk_has_sw || !blk_is_exit || !def_cnt || !def_blk ||
        !vreg_uses || !repl || !in_cur_loop || !loop_blks || !bfs_q || !cf_vis ||
        !vreg_kstamp || !vreg_kid) abort();
    for (uint32_t v = 0u; v < nv; ++v) repl[v] = MVREG_NONE;
    a64_count_vreg_defs_ex(mf, def_cnt, def_blk);
    a64_count_vreg_uses(mf, vreg_uses);

    for (uint32_t b = 0u; b < nb; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const MInst *ins = &blk->insts.data[j];
            if (a64_is_call_inst(ins))         blk_has_call[b] = 1u;
            if (ins->op == MI_A64_SWITCH_TBL)  blk_has_sw[b]   = 1u;
            if (ins->op == MI_A64_RET || ins->op == MI_A64_TAIL_B ||
                ins->op == MI_A64_TAIL_BR || ins->op == MI_A64_UDF) {
                blk_is_exit[b] = 1u;
            }
        }
    }

    enum { LICM_KEY_CAP = 64u, LICM_OCC_CAP = 128u };
    typedef struct {
        A64PureDef rep;
        uint32_t   first_occ;
        uint32_t   hot_uses;
        bool       in_hdr;
        bool       stays_in_loop;
        bool       selected;
    } A64LicmKey;
    typedef struct {
        uint32_t blk;
        uint32_t idx;
        uint8_t  insn_len;
        MVReg    dst;
        MVReg    aux_dst;
        uint32_t key_idx;
    } A64LicmOcc;

    A64LicmKey keys[LICM_KEY_CAP];
    A64LicmOcc occs[LICM_OCC_CAP];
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
            if (p < nb && rpo_num[p] != UINT32_MAX && a64_doms(idom, rpo_num, H, p)) {
                has_backedge = true;
                break;
            }
        }
        if (!has_backedge) continue;

        stamp++;
        uint32_t loop_len = 0u;
        in_cur_loop[H]    = stamp;
        loop_blks[loop_len++] = H;

        uint32_t qh = 0u, qt = 0u;
        for (uint32_t pi = 0u; pi < hblk->preds.len; ++pi) {
            uint32_t p = hblk->preds.data[pi];
            if (p < nb && rpo_num[p] != UINT32_MAX && a64_doms(idom, rpo_num, H, p)) {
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

        /* Verify single-entry header H and unique reachable external preheader. */
        uint32_t prehdr = MBLOCK_NONE;
        bool loop_ok    = true;
        for (uint32_t pi = 0u; pi < hblk->preds.len; ++pi) {
            uint32_t p = hblk->preds.data[pi];
            if (p >= nb || rpo_num[p] == UINT32_MAX) continue;
            if (in_cur_loop[p] == stamp) {
                if (!a64_doms(idom, rpo_num, H, p)) {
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
            !a64_doms(idom, rpo_num, prehdr, H)) {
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

        /* Classify call structure:
         * - !has_any_call: call-free loop (full GP + FP/SIMD + invariant NEON hoisting).
         * - has_any_call && !has_hot_call: cold-branch call with call-free cycle back to H.
         * - has_hot_call: call-containing loop (conservative in_hdr GP SYM/multi-imm/FRAME_ADDR
         *   hoisting only when CSR pressure is low). */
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
                if (p < nb && in_cur_loop[p] == stamp && a64_doms(idom, rpo_num, u, p)) {
                    has_hot_call = true;
                    break;
                }
            }
            if (has_hot_call) break;
        }

        if (has_any_call && !has_hot_call) {
            /* Verify there is a call-free path within loop_blks from H to a backedge pred;
             * if not, treat as has_hot_call. */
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
                    if (s == H) {
                        found_cf_be = true;
                        break;
                    }
                    if (s < nb && in_cur_loop[s] == stamp && !blk_has_call[s] &&
                        cf_vis[s] != cfstamp) {
                        cf_vis[s] = cfstamp;
                        bfs_q[cqt++] = s;
                    }
                }
            }
            if (!found_cf_be) has_hot_call = true;
        }

        /* Collect pure def candidates:
         * - GP: MI_A64_SYM_ADDR, MI_FRAME_ADDR, multi-insn (>= 2 insn) MOVZ/MOVN+MOVK*
         * - FP/SIMD (when !has_hot_call): FMOV_IMM, GP+FMOV_G2F, GP+VDUP_GP */
        uint32_t nkeys = 0u;
        uint32_t noccs = 0u;
        kstamp++;
        for (uint32_t li = 0u; li < loop_len && noccs < LICM_OCC_CAP; ++li) {
            uint32_t u = loop_blks[li];
            if (!has_hot_call && blk_has_call[u]) continue;
            const MBlock *ub = &mf->blocks.data[u];

            bool dom_be = (u == H);
            if (!dom_be) {
                for (uint32_t pi = 0u; pi < hblk->preds.len; ++pi) {
                    uint32_t p = hblk->preds.data[pi];
                    if (p < nb && in_cur_loop[p] == stamp &&
                        a64_doms(idom, rpo_num, u, p)) {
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

            for (uint32_t j = 0u; j < ub->insts.len && noccs < LICM_OCC_CAP; ++j) {
                A64PureDef pd;
                if (!a64_match_pure_def(mf, ub, j, def_cnt, vreg_uses, !has_hot_call, &pd)) {
                    continue;
                }
                if (pd.kind == A64_PDEF_IMM && pd.insn_len < 2u) {
                    j += (uint32_t)pd.insn_len - 1u;
                    continue;
                }
                if (pd.kind == A64_PDEF_FP_IMM) {
                    if (has_hot_call) {
                        j += (uint32_t)pd.insn_len - 1u;
                        continue;
                    }
                    /* Never hoist 128-bit NEON vectors across loops with calls (q8..q15 not CSR). */
                    if (has_any_call && pd.vreg_bytes > 8u) {
                        j += (uint32_t)pd.insn_len - 1u;
                        continue;
                    }
                }
                uint32_t ki = LICM_KEY_CAP;
                for (uint32_t t = 0u; t < nkeys; ++t) {
                    if (a64_pure_def_eq(&keys[t].rep, &pd)) {
                        ki = t;
                        break;
                    }
                }
                if (ki == LICM_KEY_CAP) {
                    if (nkeys >= LICM_KEY_CAP) {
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

        /* Count hot loop uses for matched keys (ignoring MOVK self-use). */
        if (nkeys > 0u) {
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
                                MVReg rv = a64_resolve_repl(repl, nv, pc->entries[k].src);
                                if (rv < nv && vreg_kstamp[rv] == kstamp) {
                                    keys[vreg_kid[rv]].hot_uses++;
                                }
                            }
                        }
                        continue;
                    }
                    for (uint8_t k = 0u; k < ins->op_count; ++k) {
                        if (ins->op == MI_A64_MOVK && k == 0u) continue;
                        if (ins->ops[k].kind == MOP_VREG && ins->ops[k].is_use &&
                            ins->ops[k].u.vreg < nv) {
                            MVReg rv = a64_resolve_repl(repl, nv, ins->ops[k].u.vreg);
                            if (rv < nv && vreg_kstamp[rv] == kstamp) {
                                keys[vreg_kid[rv]].hot_uses++;
                            }
                        }
                    }
                }
            }
        }

        /* Estimate loop-live GP and FP/SIMD pressure (header PHI dsts + loop-external vregs
         * used in loop) so hoisting never causes spills or unwanted CSR saves. */
        uint32_t live_gp = 0u;
        uint32_t live_fp = 0u;
        {
            MVReg seen_gp[16];
            MVReg seen_fp[24];
            uint32_t n_gp = 0u, n_fp = 0u;
            const uint32_t max_gp = 16u, max_fp = 24u;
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
                        MVReg rv = a64_resolve_repl(repl, nv, ins->ops[k].u.vreg);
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

        uint32_t gp_budget    = has_hot_call ? 6u : (has_any_call ? 7u : 11u);
        uint32_t max_gp_hoist = has_hot_call ? 2u : (has_any_call ? 2u : 4u);
        uint32_t avail_gp     = (live_gp < gp_budget) ? (gp_budget - live_gp) : 0u;
        uint32_t gp_cap       = (avail_gp < max_gp_hoist) ? avail_gp : max_gp_hoist;

        uint32_t fp_budget    = has_hot_call ? 0u : (has_any_call ? 6u : 14u);
        uint32_t max_fp_hoist = has_hot_call ? 0u : (has_any_call ? 2u : 6u);
        uint32_t avail_fp     = (live_fp < fp_budget) ? (fp_budget - live_fp) : 0u;
        uint32_t fp_cap       = (avail_fp < max_fp_hoist) ? avail_fp : max_fp_hoist;

        uint32_t ins_pos = a64_preheader_insert_pos(&mf->blocks.data[prehdr]);
        uint32_t picked_gp = 0u;
        uint32_t picked_fp = 0u;

        /* Select top GP and FP/SIMD pure-def candidates within their separate budgets. */
        uint32_t total_cap = gp_cap + fp_cap;
        for (uint32_t pick = 0u; pick < total_cap && nkeys > 0u; ++pick) {
            uint32_t best_k  = LICM_KEY_CAP;
            uint64_t best_sc = 0u;
            for (uint32_t ki = 0u; ki < nkeys; ++ki) {
                if (keys[ki].selected || keys[ki].hot_uses == 0u) continue;
                bool is_fp_key = (keys[ki].rep.kind == A64_PDEF_FP_IMM);
                if (is_fp_key) {
                    if (picked_fp >= fp_cap) continue;
                    /* Non-header FP hoisting only in call-free in-loop blocks with headroom. */
                    if (!keys[ki].in_hdr &&
                        (has_any_call || !keys[ki].stays_in_loop ||
                         live_fp + picked_fp + 2u > fp_budget)) {
                        continue;
                    }
                } else {
                    if (picked_gp >= gp_cap) continue;
                    /* In call-containing loops, only hoist guaranteed-executed header defs. */
                    if (has_hot_call && !keys[ki].in_hdr) continue;
                    /* Multi-insn constants in non-header blocks: only in call-free non-exit
                     * in-loop blocks when GP pressure has comfortable headroom. */
                    if (keys[ki].rep.kind == A64_PDEF_IMM && !keys[ki].in_hdr) {
                        if (has_any_call || !keys[ki].stays_in_loop ||
                            live_gp + picked_gp + 2u > gp_budget) {
                            continue;
                        }
                    }
                    if (keys[ki].rep.kind == A64_PDEF_FRAME_ADDR && !keys[ki].in_hdr) {
                        if (has_any_call || !keys[ki].stays_in_loop ||
                            live_gp + picked_gp + 2u > gp_budget) {
                            continue;
                        }
                    }
                }
                uint64_t cost = (keys[ki].rep.kind == A64_PDEF_SYM)        ? 2u
                              : (keys[ki].rep.kind == A64_PDEF_FRAME_ADDR) ? 1u
                              : (uint64_t)keys[ki].rep.insn_len;
                uint64_t sc = (uint64_t)keys[ki].hot_uses * cost +
                              (keys[ki].in_hdr ? 4u : 0u);
                if (sc > best_sc) {
                    best_sc = sc;
                    best_k  = ki;
                }
            }
            if (best_k >= nkeys) break;
            keys[best_k].selected = true;
            bool is_fp_key = (keys[best_k].rep.kind == A64_PDEF_FP_IMM);
            if (is_fp_key) picked_fp++;
            else           picked_gp++;

            /* Reuse an identical def already live at ins_pos in prehdr (after any call). */
            MVReg hoist_v = MVREG_NONE;
            {
                const MBlock *pb = &mf->blocks.data[prehdr];
                for (uint32_t pj = 0u; pj < ins_pos && pj < pb->insts.len; ++pj) {
                    if (a64_is_call_inst(&pb->insts.data[pj])) {
                        hoist_v = MVREG_NONE;
                        continue;
                    }
                    A64PureDef ppd;
                    if (a64_match_pure_def(mf, pb, pj, def_cnt, vreg_uses, !has_hot_call, &ppd)) {
                        if (a64_pure_def_eq(&ppd, &keys[best_k].rep)) {
                            hoist_v = ppd.dst;
                        }
                        pj += (uint32_t)ppd.insn_len - 1u;
                    }
                }
            }

            if (hoist_v == MVREG_NONE) {
                const A64LicmOcc *o0 = &occs[keys[best_k].first_occ];
                MInst copy_ins[5];
                for (uint8_t di = 0u; di < o0->insn_len; ++di) {
                    copy_ins[di] = mf->blocks.data[o0->blk].insts.data[o0->idx + (uint32_t)di];
                }
                a64_block_insert_many_before(&mf->blocks.data[prehdr], ins_pos,
                                             copy_ins, (uint32_t)o0->insn_len);
                ins_pos += (uint32_t)o0->insn_len;
                hoist_v  = o0->dst;
                def_blk[hoist_v] = prehdr;
                if (o0->aux_dst != MVREG_NONE && o0->aux_dst < nv) {
                    def_blk[o0->aux_dst] = prehdr;
                }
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
                    any_repl              = true;
                }
                any_mod = true;
            }
        }

        /* Step 3b: In call-free loops, hoist loop-invariant pure FP/SIMD preparation defs
         * (e.g. NEON shift-count `VDUP_GP` / `VDUP_LANE` / `VAND` / `VNEG` / `VMVN` / `FMOV_G2F`)
         * in up to 4 fixpoint rounds within the FP register budget. */
        if (!has_any_call && live_fp + picked_fp <= fp_budget) {
            for (uint32_t round = 0u; round < 4u; ++round) {
                bool round_changed = false;
                for (uint32_t li = 0u; li < loop_len; ++li) {
                    uint32_t u = loop_blks[li];
                    if (blk_has_call[u] || blk_is_exit[u]) continue;
                    MBlock *ub = &mf->blocks.data[u];
                    bool dom_be = (u == H);
                    if (!dom_be) {
                        for (uint32_t pi = 0u; pi < hblk->preds.len; ++pi) {
                            uint32_t p = hblk->preds.data[pi];
                            if (p < nb && in_cur_loop[p] == stamp &&
                                a64_doms(idom, rpo_num, u, p)) {
                                dom_be = true;
                                break;
                            }
                        }
                    }
                    if (!dom_be) {
                        bool stays_in = false;
                        for (uint32_t si = 0u; si < ub->succs.len; ++si) {
                            uint32_t s = ub->succs.data[si];
                            if (s < nb && in_cur_loop[s] == stamp) {
                                stays_in = true;
                                break;
                            }
                        }
                        if (!stays_in || live_fp + picked_fp + 2u > fp_budget) continue;
                    }

                    for (uint32_t j = 0u; j < ub->insts.len; ++j) {
                        MInst *ins = &ub->insts.data[j];
                        if (ins->is_call || ins->is_volatile) continue;
                        bool is_cand = (ins->op == MI_A64_FMOV_G2F ||
                                        ins->op == MI_A64_VDUP_GP  ||
                                        ins->op == MI_A64_VDUP_LANE ||
                                        ins->op == MI_A64_VNEG     ||
                                        ins->op == MI_A64_VMVN     ||
                                        ins->op == MI_A64_VAND);
                        if (!is_cand || ins->op_count < 2u ||
                            ins->ops[0].kind != MOP_VREG || !ins->ops[0].is_def || ins->ops[0].is_use) {
                            continue;
                        }
                        MVReg d = ins->ops[0].u.vreg;
                        if (d >= nv || def_cnt[d] != 1u ||
                            mf->vregs.data[d].rclass != MREG_CLASS_FP ||
                            mf->vregs.data[d].fixed_preg != MREG_NONE) {
                            continue;
                        }

                        bool ops_inv = true;
                        bool consumes_single_prehdr_fp = false;
                        for (uint8_t k = 1u; k < ins->op_count; ++k) {
                            if (ins->ops[k].kind != MOP_VREG || !ins->ops[k].is_use) {
                                ops_inv = false;
                                break;
                            }
                            MVReg sv = a64_resolve_repl(repl, nv, ins->ops[k].u.vreg);
                            if (sv >= nv || def_cnt[sv] != 1u ||
                                mf->vregs.data[sv].fixed_preg != MREG_NONE) {
                                ops_inv = false;
                                break;
                            }
                            uint32_t db = def_blk[sv];
                            if (db >= nb || in_cur_loop[db] == stamp ||
                                !a64_doms(idom, rpo_num, db, prehdr)) {
                                ops_inv = false;
                                break;
                            }
                            if (db == prehdr) {
                                /* Ensure `sv` is defined strictly before `ins_pos` in prehdr. */
                                const MBlock *pb = &mf->blocks.data[prehdr];
                                if (a64_block_range_defs_vreg(mf, pb, ins_pos, pb->insts.len, sv)) {
                                    ops_inv = false;
                                    break;
                                }
                                if (mf->vregs.data[sv].rclass == MREG_CLASS_FP &&
                                    vreg_uses[sv] <= 1u) {
                                    consumes_single_prehdr_fp = true;
                                }
                            }
                        }
                        if (!ops_inv) continue;

                        uint32_t net_fp = consumes_single_prehdr_fp ? 0u : 1u;
                        if (live_fp + picked_fp + net_fp > fp_budget) continue;

                        MInst copy_i = *ins;
                        for (uint8_t k = 1u; k < copy_i.op_count; ++k) {
                            if (copy_i.ops[k].kind == MOP_VREG && copy_i.ops[k].is_use) {
                                copy_i.ops[k].u.vreg = a64_resolve_repl(repl, nv, copy_i.ops[k].u.vreg);
                            }
                        }
                        a64_block_insert_before(&mf->blocks.data[prehdr], ins_pos, copy_i);
                        ins_pos++;
                        ins->op       = MI_NOP;
                        ins->op_count = 0u;
                        def_blk[d]    = prehdr;
                        picked_fp    += net_fp;
                        any_mod       = true;
                        round_changed = true;
                    }
                }
                if (!round_changed) break;
            }
        }
    }

    if (any_repl) {
        a64_apply_vreg_repl(mf, repl, nv);
    }
    if (any_mod) {
        for (uint32_t b = 0u; b < nb; ++b) {
            a64_compact_block_nops(&mf->blocks.data[b]);
        }
    }

    free(rpo);
    free(rpo_num);
    free(idom);
    free(blk_has_call);
    free(blk_has_sw);
    free(blk_is_exit);
    free(def_cnt);
    free(def_blk);
    free(vreg_uses);
    free(repl);
    free(in_cur_loop);
    free(loop_blks);
    free(bfs_q);
    free(cf_vis);
    free(vreg_kstamp);
    free(vreg_kid);
}

enum { A64_K_U8 = 1u, A64_K_U16 = 2u, A64_K_U32 = 4u };

static uint8_t a64_get_zext_state(const MFunc *mf, MVReg s,
                                  const uint8_t *vstate, const uint32_t *vstate_gen,
                                  uint32_t gen, const uint8_t *gstate) {
    if (s >= mf->vregs.len || mf->vregs.data[s].rclass != MREG_CLASS_GP) return 0u;
    if (vstate && vstate_gen && vstate_gen[s] == gen) return vstate[s];
    return gstate ? gstate[s] : 0u;
}

static uint8_t a64_eval_zext_state(const MFunc *mf, const MInst *ins,
                                   const uint8_t *vstate, const uint32_t *vstate_gen,
                                   uint32_t gen, const uint8_t *gstate) {
    uint8_t st = 0u;
    switch ((unsigned)ins->op) {
        case MI_COPY:
            if (ins->op_count >= 2u && ins->ops[1].kind == MOP_VREG) {
                st = a64_get_zext_state(mf, ins->ops[1].u.vreg, vstate, vstate_gen, gen, gstate);
            }
            break;
        case MI_A64_MOV_RR:
            if (ins->op_count >= 2u) {
                if (ins->ops[1].kind == MOP_VREG) {
                    st = a64_get_zext_state(mf, ins->ops[1].u.vreg, vstate, vstate_gen, gen, gstate);
                } else if (ins->ops[1].kind == MOP_PREG && ins->ops[1].u.preg == A64_XZR) {
                    st = A64_K_U8 | A64_K_U16 | A64_K_U32;
                }
            }
            if (ins->width <= 4u) st |= A64_K_U32;
            break;
        case MI_A64_LDR: case MI_A64_LDR_REG:
        case MI_LOAD_SLOT: case MI_LOAD_INARG:
        case MI_A64_LDAR:
            if (ins->width == 1u && !ins->is_signed)      st = A64_K_U8 | A64_K_U16 | A64_K_U32;
            else if (ins->width == 2u && !ins->is_signed) st = A64_K_U16 | A64_K_U32;
            else if (ins->width <= 4u &&
                     !(ins->is_signed && (ins->width == 4u || ins->aux_id2 == 8u))) {
                st = A64_K_U32;
            }
            break;
        case MI_A64_AND_RI: {
            uint64_t m = (ins->width <= 4u)
                       ? ((uint64_t)ins->ops[2].u.imm & 0xFFFFFFFFULL)
                       : (uint64_t)ins->ops[2].u.imm;
            if (m <= 0xFFu)        st = A64_K_U8 | A64_K_U16 | A64_K_U32;
            else if (m <= 0xFFFFu) st = A64_K_U16 | A64_K_U32;
            else {
                if (ins->op_count >= 2u && ins->ops[1].kind == MOP_VREG) {
                    st = a64_get_zext_state(mf, ins->ops[1].u.vreg, vstate, vstate_gen, gen, gstate);
                }
                if (ins->width <= 4u) st |= A64_K_U32;
            }
            break;
        }
        case MI_A64_AND_RR:
            if (ins->aux_id == 0u && ins->aux_width == 0u && ins->op_count >= 3u) {
                uint8_t sa = (ins->ops[1].kind == MOP_VREG)
                    ? a64_get_zext_state(mf, ins->ops[1].u.vreg, vstate, vstate_gen, gen, gstate) : 0u;
                uint8_t sb = (ins->ops[2].kind == MOP_VREG)
                    ? a64_get_zext_state(mf, ins->ops[2].u.vreg, vstate, vstate_gen, gen, gstate) : 0u;
                st = (uint8_t)(sa | sb);
            }
            if (ins->width <= 4u) st |= A64_K_U32;
            break;
        case MI_A64_ORR_RR: case MI_A64_EOR_RR:
            if (ins->aux_id == 0u && ins->aux_width == 0u && ins->op_count >= 3u) {
                uint8_t sa = (ins->ops[1].kind == MOP_VREG)
                    ? a64_get_zext_state(mf, ins->ops[1].u.vreg, vstate, vstate_gen, gen, gstate) : 0u;
                uint8_t sb = (ins->ops[2].kind == MOP_VREG)
                    ? a64_get_zext_state(mf, ins->ops[2].u.vreg, vstate, vstate_gen, gen, gstate) : 0u;
                st = (uint8_t)(sa & sb);
            }
            if (ins->width <= 4u) st |= A64_K_U32;
            break;
        case MI_A64_CSEL:
            if (ins->op_count >= 3u) {
                uint8_t sa = (ins->ops[1].kind == MOP_VREG)
                    ? a64_get_zext_state(mf, ins->ops[1].u.vreg, vstate, vstate_gen, gen, gstate)
                    : ((ins->ops[1].kind == MOP_PREG && ins->ops[1].u.preg == A64_XZR)
                       ? (A64_K_U8 | A64_K_U16 | A64_K_U32) : 0u);
                uint8_t sb = (ins->ops[2].kind == MOP_VREG)
                    ? a64_get_zext_state(mf, ins->ops[2].u.vreg, vstate, vstate_gen, gen, gstate)
                    : ((ins->ops[2].kind == MOP_PREG && ins->ops[2].u.preg == A64_XZR)
                       ? (A64_K_U8 | A64_K_U16 | A64_K_U32) : 0u);
                st = (uint8_t)(sa & sb);
            }
            if (ins->width <= 4u) st |= A64_K_U32;
            break;
        case MI_A64_UBFX:
            if (ins->aux_id == 0u) {
                if (ins->aux_lane2 <= 8u)       st = A64_K_U8 | A64_K_U16 | A64_K_U32;
                else if (ins->aux_lane2 <= 16u) st = A64_K_U16 | A64_K_U32;
                else if (ins->width <= 4u || ins->aux_lane2 <= 32u) st = A64_K_U32;
            } else if (ins->width <= 4u) {
                st = A64_K_U32;
            }
            break;
        case MI_A64_CLZ: case MI_A64_CSET: case MI_A64_UXTB:
            st = A64_K_U8 | A64_K_U16 | A64_K_U32;
            break;
        case MI_A64_UXTH:
            st = A64_K_U16 | A64_K_U32;
            break;
        case MI_A64_MOVZ:
            if (ins->aux_width == 0u && ins->ops[1].kind == MOP_IMM &&
                ins->ops[1].u.imm >= 0 && ins->ops[1].u.imm <= 0xFF) {
                st = A64_K_U8 | A64_K_U16 | A64_K_U32;
            } else if (ins->aux_width == 0u && ins->ops[1].kind == MOP_IMM &&
                       ins->ops[1].u.imm >= 0 && ins->ops[1].u.imm <= 0xFFFF) {
                st = A64_K_U16 | A64_K_U32;
            } else if (ins->width <= 4u) {
                st = A64_K_U32;
            }
            break;
        case MI_A64_VUMOV:
            if (ins->arr == MARR_8B || ins->arr == MARR_16B)      st = A64_K_U8 | A64_K_U16 | A64_K_U32;
            else if (ins->arr == MARR_4H || ins->arr == MARR_8H)  st = A64_K_U16 | A64_K_U32;
            else if (ins->arr != MARR_2D)                         st = A64_K_U32;
            break;
        case MI_A64_LSR_RI:
            if (ins->ops[2].kind == MOP_IMM) {
                int64_t sh = ins->ops[2].u.imm;
                if ((ins->width == 4u && sh >= 24) || (ins->width == 8u && sh >= 56))
                    st = A64_K_U8 | A64_K_U16 | A64_K_U32;
                else if ((ins->width == 4u && sh >= 16) || (ins->width == 8u && sh >= 48))
                    st = A64_K_U16 | A64_K_U32;
                else if (ins->width == 4u || (ins->width == 8u && sh >= 32))
                    st = A64_K_U32;
            }
            break;
        case MI_A64_MOVN: case MI_A64_MOVK:
        case MI_A64_ADD_RR: case MI_A64_ADD_RI: case MI_A64_ADDS_RR: case MI_A64_ADDS_RI:
        case MI_A64_SUB_RR: case MI_A64_SUB_RI: case MI_A64_SUBS_RR: case MI_A64_SUBS_RI:
        case MI_A64_ADCS: case MI_A64_SBCS: case MI_A64_ADC: case MI_A64_SBC:
        case MI_A64_EXTR: case MI_A64_MUL: case MI_A64_MADD: case MI_A64_MSUB:
        case MI_A64_SDIV: case MI_A64_UDIV:
        case MI_A64_ORR_RI: case MI_A64_EOR_RI:
        case MI_A64_LSL_RR: case MI_A64_LSR_RR: case MI_A64_ASR_RR: case MI_A64_ROR_RR:
        case MI_A64_LSL_RI: case MI_A64_ASR_RI: case MI_A64_ROR_RI:
        case MI_A64_RBIT: case MI_A64_REV: case MI_A64_REV16:
        case MI_A64_SXTB: case MI_A64_SXTH:
        case MI_A64_CSINC: case MI_A64_CNEG:
        case MI_A64_FMOV_F2G: case MI_A64_FCVTZS: case MI_A64_FCVTZU:
        case MI_A64_ATOMIC_RMW: case MI_A64_ATOMIC_CAS:
            if (ins->width <= 4u) st = A64_K_U32;
            break;
        default:
            break;
    }
    return st;
}

static bool a64_mir_match_u8_u16_prod(const MInst *ins, MVReg *out_src, uint8_t *out_lane2) {
    if (ins->op == MI_A64_AND_RI && ins->op_count == 3u &&
        ins->ops[1].kind == MOP_VREG && ins->ops[2].kind == MOP_IMM) {
        uint64_t m = (ins->width <= 4u)
                   ? ((uint64_t)ins->ops[2].u.imm & 0xFFFFFFFFULL)
                   : (uint64_t)ins->ops[2].u.imm;
        if (m == 0xFFu || m == 0xFFFFu) {
            *out_src   = ins->ops[1].u.vreg;
            *out_lane2 = (m == 0xFFu) ? 3u : 7u;
            return true;
        }
    } else if ((ins->op == MI_A64_UXTB || ins->op == MI_A64_UXTH) &&
               ins->op_count == 2u && ins->ops[1].kind == MOP_VREG) {
        *out_src   = ins->ops[1].u.vreg;
        *out_lane2 = (ins->op == MI_A64_UXTB) ? 3u : 7u;
        return true;
    } else if (ins->op == MI_A64_UBFX && ins->aux_id == 0u && ins->aux_width == 0u &&
               (ins->aux_lane2 == 8u || ins->aux_lane2 == 16u) &&
               ins->op_count == 2u && ins->ops[1].kind == MOP_VREG) {
        *out_src   = ins->ops[1].u.vreg;
        *out_lane2 = (ins->aux_lane2 == 8u) ? 3u : 7u;
        return true;
    }
    return false;
}

static uint32_t a64_find_def_in_block(const MBlock *blk, uint32_t before_idx, MVReg v) {
    for (uint32_t k = before_idx; k-- > 0u; ) {
        const MInst *ins = &blk->insts.data[k];
        if (ins->op == MI_NOP || ins->op == MI_PCOPY) continue;
        if (ins->op_count >= 1u && ins->ops[0].kind == MOP_VREG &&
            ins->ops[0].is_def && !ins->ops[0].is_use && ins->ops[0].u.vreg == v) {
            return k;
        }
    }
    return UINT32_MAX;
}

static void a64_pre_ra_peephole(MFunc *mf) {
    uint32_t nb = mf->blocks.len;
    uint32_t nv = mf->vregs.len;
    if (nb == 0u || nv == 0u) return;

    /* 1. Global + local redundant UXTB / UXTH / 32-bit MOV_RR elimination.
     *    First compute a sound global greatest-fixpoint over all instructions and
     *    MI_PCOPY joins for unpinned GP vregs; then run the per-block pass falling
     *    back to `gstate` for cross-block definitions. */
    {
        uint8_t  *gstate     = (uint8_t *)calloc((size_t)nv, sizeof(uint8_t));
        uint8_t  *has_def    = (uint8_t *)calloc((size_t)nv, sizeof(uint8_t));
        uint8_t  *vstate     = (uint8_t *)calloc((size_t)nv, sizeof(uint8_t));
        uint32_t *vstate_gen = (uint32_t *)calloc((size_t)nv, sizeof(uint32_t));
        if (!gstate || !has_def || !vstate || !vstate_gen) abort();

        for (uint32_t b = 0u; b < nb; ++b) {
            const MBlock *blk = &mf->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                const MInst *ins = &blk->insts.data[j];
                if (ins->op == MI_NOP) continue;
                if (ins->op == MI_PCOPY && ins->aux_id < mf->pcopies.len) {
                    const MPCopyBundle *pc = &mf->pcopies.data[ins->aux_id];
                    for (uint32_t k = 0u; k < pc->count; ++k) {
                        MVReg dv = pc->entries[k].dst;
                        if (dv < nv) has_def[dv] = 1u;
                    }
                    continue;
                }
                for (uint8_t oi = 0u; oi < ins->op_count; ++oi) {
                    if (ins->ops[oi].kind == MOP_VREG && ins->ops[oi].is_def &&
                        ins->ops[oi].u.vreg < nv) {
                        has_def[ins->ops[oi].u.vreg] = 1u;
                    }
                }
            }
        }
        for (uint32_t v = 0u; v < nv; ++v) {
            if (has_def[v] && mf->vregs.data[v].rclass == MREG_CLASS_GP &&
                mf->vregs.data[v].fixed_preg == MREG_NONE) {
                gstate[v] = A64_K_U8 | A64_K_U16 | A64_K_U32;
            }
        }
        bool fp_converged = false;
        for (uint32_t iter = 0u; iter < 64u; ++iter) {
            bool changed = false;
            for (uint32_t b = 0u; b < nb; ++b) {
                const MBlock *blk = &mf->blocks.data[b];
                for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                    const MInst *ins = &blk->insts.data[j];
                    if (ins->op == MI_NOP) continue;
                    if (ins->op == MI_PCOPY && ins->aux_id < mf->pcopies.len) {
                        const MPCopyBundle *pc = &mf->pcopies.data[ins->aux_id];
                        for (uint32_t k = 0u; k < pc->count; ++k) {
                            const MPCopyEntry *e = &pc->entries[k];
                            if (e->dst >= nv || gstate[e->dst] == 0u) continue;
                            uint8_t est = 0u;
                            if (e->src_is_imm) {
                                uint8_t dsz = mf->vregs.data[e->dst].byte_size;
                                uint64_t u = (dsz <= 4u)
                                           ? (e->imm_bits & 0xFFFFFFFFULL) : e->imm_bits;
                                if (u <= 0xFFu)        est = A64_K_U8 | A64_K_U16 | A64_K_U32;
                                else if (u <= 0xFFFFu) est = A64_K_U16 | A64_K_U32;
                                else if (dsz <= 4u)    est = A64_K_U32;
                            } else if (e->src < nv &&
                                       mf->vregs.data[e->src].rclass == MREG_CLASS_GP) {
                                est = gstate[e->src];
                            }
                            uint8_t ns = (uint8_t)(gstate[e->dst] & est);
                            if (ns != gstate[e->dst]) {
                                gstate[e->dst] = ns;
                                changed = true;
                            }
                        }
                        continue;
                    }
                    for (uint8_t oi = 0u; oi < ins->op_count; ++oi) {
                        if (ins->ops[oi].kind != MOP_VREG || !ins->ops[oi].is_def) continue;
                        MVReg d = ins->ops[oi].u.vreg;
                        if (d >= nv || gstate[d] == 0u) continue;
                        uint8_t ist = (oi == 0u)
                            ? a64_eval_zext_state(mf, ins, NULL, NULL, 0u, gstate) : 0u;
                        uint8_t ns = (uint8_t)(gstate[d] & ist);
                        if (ns != gstate[d]) {
                            gstate[d] = ns;
                            changed = true;
                        }
                    }
                }
            }
            if (!changed) {
                fp_converged = true;
                break;
            }
        }
        if (!fp_converged) {
            memset(gstate, 0, (size_t)nv * sizeof(uint8_t));
        }
        free(has_def);

        uint32_t gen = 0u;
        for (uint32_t b = 0u; b < nb; ++b) {
            gen++;
            if (gen == 0u) {
                memset(vstate_gen, 0, (size_t)nv * sizeof(uint32_t));
                gen = 1u;
            }
            MBlock *blk = &mf->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                MInst *ins = &blk->insts.data[j];
                if (ins->op == MI_NOP) continue;
                if (ins->op == MI_PCOPY && ins->aux_id < mf->pcopies.len) {
                    const MPCopyBundle *pc = &mf->pcopies.data[ins->aux_id];
                    for (uint32_t k = 0u; k < pc->count; ++k) {
                        if (pc->entries[k].dst < nv) vstate_gen[pc->entries[k].dst] = 0u;
                    }
                    continue;
                }

                if ((ins->op == MI_A64_UXTB || ins->op == MI_A64_UXTH ||
                     (ins->op == MI_A64_MOV_RR && ins->width == 4u)) &&
                    ins->op_count == 2u &&
                    ins->ops[0].kind == MOP_VREG && ins->ops[1].kind == MOP_VREG) {
                    MVReg d = ins->ops[0].u.vreg;
                    MVReg s = ins->ops[1].u.vreg;
                    if (d < nv && s < nv &&
                        mf->vregs.data[d].rclass == MREG_CLASS_GP &&
                        mf->vregs.data[s].rclass == MREG_CLASS_GP) {
                        uint8_t s_st = a64_get_zext_state(mf, s, vstate, vstate_gen, gen, gstate);
                        uint8_t req = (ins->op == MI_A64_UXTB) ? A64_K_U8
                                    : (ins->op == MI_A64_UXTH) ? A64_K_U16 : A64_K_U32;
                        if ((s_st & req) != 0u) {
                            ins->op    = MI_COPY;
                            ins->width = mf->vregs.data[d].byte_size;
                            vstate[d]     = s_st;
                            vstate_gen[d] = gen;
                            continue;
                        }
                    }
                }

                /* Elide redundant uxtb/uxth/uxtw on 64-bit add/sub when rhs is already zero-extended. */
                if ((ins->op == MI_A64_ADD_RR || ins->op == MI_A64_SUB_RR) &&
                    ins->width == 8u && ins->aux_id == 0u &&
                    (ins->aux_lane2 == 1u || ins->aux_lane2 == 3u || ins->aux_lane2 == 7u) &&
                    ins->op_count == 3u && ins->ops[2].kind == MOP_VREG) {
                    MVReg s = ins->ops[2].u.vreg;
                    if (s < nv && mf->vregs.data[s].rclass == MREG_CLASS_GP) {
                        uint8_t s_st = a64_get_zext_state(mf, s, vstate, vstate_gen, gen, gstate);
                        uint8_t req = (ins->aux_lane2 == 3u) ? A64_K_U8
                                    : (ins->aux_lane2 == 7u) ? A64_K_U16 : A64_K_U32;
                        if ((s_st & req) != 0u) {
                            ins->aux_lane2 = 0u;
                        }
                    }
                }

                /* Update zero-extension state for all defined GP vregs. */
                if (ins->op_count >= 1u && ins->ops[0].kind == MOP_VREG && ins->ops[0].is_def) {
                    MVReg d = ins->ops[0].u.vreg;
                    if (d < nv && mf->vregs.data[d].rclass == MREG_CLASS_GP) {
                        vstate[d]     = a64_eval_zext_state(mf, ins, vstate, vstate_gen, gen, gstate);
                        vstate_gen[d] = gen;
                    }
                }
                for (uint8_t oi = 1u; oi < ins->op_count; ++oi) {
                    if (ins->ops[oi].kind == MOP_VREG && ins->ops[oi].is_def &&
                        ins->ops[oi].u.vreg < nv) {
                        vstate_gen[ins->ops[oi].u.vreg] = 0u;
                    }
                }
            }
        }
        free(gstate);
        free(vstate);
        free(vstate_gen);
    }

    uint32_t *vreg_uses = (uint32_t *)calloc((size_t)nv, sizeof(uint32_t));
    if (!vreg_uses) abort();
    a64_count_vreg_uses(mf, vreg_uses);

    /* 1b. Single-use unsigned LDR/LDR_REG/LOAD_SLOT (1/2/4B) + SXTB/SXTH/SXTW -> signed load. */
    {
        uint32_t *sxt_def_cnt = (uint32_t *)calloc((size_t)nv, sizeof(uint32_t));
        if (!sxt_def_cnt) abort();
        a64_count_vreg_defs(mf, sxt_def_cnt);
        for (uint32_t b = 0u; b < nb; ++b) {
            MBlock *blk = &mf->blocks.data[b];
            for (uint32_t j = 0u; j + 1u < blk->insts.len; ++j) {
                MInst *ld = &blk->insts.data[j];
                if ((ld->op != MI_A64_LDR && ld->op != MI_A64_LDR_REG && ld->op != MI_LOAD_SLOT) ||
                    ld->is_signed || ld->is_volatile ||
                    (ld->op == MI_A64_LDR && ld->aux_id != 0u) ||
                    (ld->width != 1u && ld->width != 2u && ld->width != 4u) ||
                    ld->op_count < 2u || ld->ops[0].kind != MOP_VREG || !ld->ops[0].is_def) {
                    continue;
                }
                MVReg dv = ld->ops[0].u.vreg;
                if (dv >= nv || vreg_uses[dv] != 1u || sxt_def_cnt[dv] != 1u ||
                    mf->vregs.data[dv].rclass != MREG_CLASS_GP ||
                    mf->vregs.data[dv].fixed_preg != MREG_NONE) {
                    continue;
                }
                MOpcode want_sxt = (ld->width == 1u) ? MI_A64_SXTB
                                 : (ld->width == 2u) ? MI_A64_SXTH : MI_A64_SXTW;
                for (uint32_t k = j + 1u; k < blk->insts.len; ++k) {
                    MInst *sx = &blk->insts.data[k];
                    if (sx->op == MI_NOP) continue;
                    if (sx->op == want_sxt && sx->op_count == 2u &&
                        sx->ops[0].kind == MOP_VREG && sx->ops[1].kind == MOP_VREG &&
                        sx->ops[1].u.vreg == dv &&
                        (ld->width < 4u || sx->width == 8u)) {
                        ld->is_signed = true;
                        if (sx->width == 8u) {
                            if (ld->width < 4u) ld->aux_id2 = 8u;
                            mf->vregs.data[dv].byte_size = 8u;
                        }
                        sx->op = MI_COPY;
                        break;
                    }
                    bool touches_dv = false;
                    for (uint8_t oi = 0u; oi < sx->op_count; ++oi) {
                        if (sx->ops[oi].kind == MOP_VREG && sx->ops[oi].u.vreg == dv) {
                            touches_dv = true;
                            break;
                        }
                    }
                    if (touches_dv) break;
                }
            }
        }

        /* 1c. Pre-RA extended-register ADD/SUB fusion:
         *   - `and #0xff/#0xffff` / `uxtb` / `uxth` / `ubfx #0,#8/#16` + `add/sub [, lsl/uxtw #0..4]`
         *     -> `add/sub rd, rn, wx, uxtb/uxth #0..4`
         *   - `ubfiz #k, #8/#16` (1..4) + `add/sub` -> `add/sub rd, rn, wx, uxtb/uxth #k`
         *   - `and/uxtb/uxth` + `lsl #k` (1..4) + `add/sub` -> `add/sub rd, rn, wx, uxtb/uxth #k`
         *   - `lsr #r` + `and #(0xff/0xffff << k)` (1..4) + `add/sub`
         *     -> `lsr #(r+k)` + `add/sub rd, rn, wt, uxtb/uxth #k` */
        for (uint32_t b = 0u; b < nb; ++b) {
            MBlock *blk = &mf->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                MInst *ins = &blk->insts.data[j];
                if ((ins->op != MI_A64_ADD_RR && ins->op != MI_A64_SUB_RR) ||
                    ins->aux_id != 0u || (ins->width != 4u && ins->width != 8u) ||
                    (ins->aux_lane2 != 0u && ins->aux_lane2 != 1u) ||
                    ins->aux_width > 4u || ins->op_count != 3u ||
                    ins->ops[0].kind != MOP_VREG || ins->ops[1].kind != MOP_VREG ||
                    ins->ops[2].kind != MOP_VREG) {
                    continue;
                }
                bool can_commute = (ins->op == MI_A64_ADD_RR &&
                                    ins->aux_lane2 == 0u && ins->aux_width == 0u);
                for (int attempt = 0; attempt < (can_commute ? 2 : 1); ++attempt) {
                    uint8_t cand_oi = (attempt == 0) ? 2u : 1u;
                    MVReg v_rhs = ins->ops[cand_oi].u.vreg;
                    if (v_rhs >= nv || mf->vregs.data[v_rhs].rclass != MREG_CLASS_GP ||
                        mf->vregs.data[v_rhs].fixed_preg != MREG_NONE ||
                        sxt_def_cnt[v_rhs] != 1u || vreg_uses[v_rhs] != 1u) {
                        continue;
                    }
                    uint32_t copy_idx = UINT32_MAX;
                    MVReg    copy_v   = MVREG_NONE;
                    uint32_t p_idx    = a64_find_def_in_block(blk, j, v_rhs);
                    if (p_idx == UINT32_MAX) continue;
                    if (blk->insts.data[p_idx].op == MI_COPY &&
                        blk->insts.data[p_idx].op_count == 2u &&
                        blk->insts.data[p_idx].ops[1].kind == MOP_VREG) {
                        MVReg vm = blk->insts.data[p_idx].ops[1].u.vreg;
                        if (vm < nv && mf->vregs.data[vm].rclass == MREG_CLASS_GP &&
                            mf->vregs.data[vm].fixed_preg == MREG_NONE &&
                            sxt_def_cnt[vm] == 1u && vreg_uses[vm] == 1u) {
                            uint32_t p2 = a64_find_def_in_block(blk, p_idx, vm);
                            if (p2 != UINT32_MAX) {
                                copy_idx = p_idx;
                                copy_v   = v_rhs;
                                v_rhs    = vm;
                                p_idx    = p2;
                            }
                        }
                    }

                    MInst *p_ins = &blk->insts.data[p_idx];
                    bool fused = false;
                    MVReg rx = MVREG_NONE;
                    uint8_t new_lane2 = 0u;

                    /* Case A: and #0xff/#0xffff, uxtb, uxth, or ubfx #0,#8/#16. */
                    if (a64_mir_match_u8_u16_prod(p_ins, &rx, &new_lane2) &&
                        rx < nv && mf->vregs.data[rx].rclass == MREG_CLASS_GP &&
                        mf->vregs.data[rx].fixed_preg == MREG_NONE &&
                        (sxt_def_cnt[rx] == 1u ||
                         !a64_block_range_defs_vreg(mf, blk, p_idx + 1u, j, rx))) {
                        if (cand_oi == 1u) {
                            MOperand tmp_o = ins->ops[1];
                            ins->ops[1] = ins->ops[2];
                            ins->ops[2] = tmp_o;
                        }
                        ins->ops[2]    = mop_vreg_use(rx);
                        ins->aux_lane2 = new_lane2;
                        p_ins->op       = MI_NOP;
                        p_ins->op_count = 0u;
                        vreg_uses[v_rhs] = 0u;
                        if (copy_idx != UINT32_MAX) {
                            blk->insts.data[copy_idx].op       = MI_NOP;
                            blk->insts.data[copy_idx].op_count = 0u;
                            vreg_uses[copy_v] = 0u;
                        }
                        fused = true;
                    }
                    /* Case B: ubfiz #k,#8/#16 (1..4) + unshifted add/sub. */
                    else if (ins->aux_width == 0u &&
                             p_ins->op == MI_A64_UBFX && p_ins->aux_id == 1u &&
                             p_ins->aux_width >= 1u && p_ins->aux_width <= 4u &&
                             (p_ins->aux_lane2 == 8u || p_ins->aux_lane2 == 16u) &&
                             p_ins->op_count == 2u && p_ins->ops[1].kind == MOP_VREG) {
                        rx = p_ins->ops[1].u.vreg;
                        if (rx < nv && mf->vregs.data[rx].rclass == MREG_CLASS_GP &&
                            mf->vregs.data[rx].fixed_preg == MREG_NONE &&
                            (sxt_def_cnt[rx] == 1u ||
                             !a64_block_range_defs_vreg(mf, blk, p_idx + 1u, j, rx))) {
                            if (cand_oi == 1u) {
                                MOperand tmp_o = ins->ops[1];
                                ins->ops[1] = ins->ops[2];
                                ins->ops[2] = tmp_o;
                            }
                            ins->ops[2]    = mop_vreg_use(rx);
                            ins->aux_lane2 = (p_ins->aux_lane2 == 8u) ? 3u : 7u;
                            ins->aux_width = p_ins->aux_width;
                            p_ins->op       = MI_NOP;
                            p_ins->op_count = 0u;
                            vreg_uses[v_rhs] = 0u;
                            if (copy_idx != UINT32_MAX) {
                                blk->insts.data[copy_idx].op       = MI_NOP;
                                blk->insts.data[copy_idx].op_count = 0u;
                                vreg_uses[copy_v] = 0u;
                            }
                            fused = true;
                        }
                    }
                    /* Case C: (and/uxtb/uxth/ubfx) + lsl #k (1..4) + unshifted add/sub. */
                    else if (ins->aux_width == 0u &&
                             p_ins->op == MI_A64_LSL_RI && p_ins->op_count == 3u &&
                             p_ins->ops[1].kind == MOP_VREG && p_ins->ops[2].kind == MOP_IMM &&
                             p_ins->ops[2].u.imm >= 1 && p_ins->ops[2].u.imm <= 4) {
                        MVReg rmid = p_ins->ops[1].u.vreg;
                        if (rmid < nv && mf->vregs.data[rmid].rclass == MREG_CLASS_GP &&
                            mf->vregs.data[rmid].fixed_preg == MREG_NONE &&
                            sxt_def_cnt[rmid] == 1u && vreg_uses[rmid] == 1u) {
                            uint32_t m_idx = a64_find_def_in_block(blk, p_idx, rmid);
                            if (m_idx != UINT32_MAX &&
                                a64_mir_match_u8_u16_prod(&blk->insts.data[m_idx], &rx, &new_lane2) &&
                                rx < nv && mf->vregs.data[rx].rclass == MREG_CLASS_GP &&
                                mf->vregs.data[rx].fixed_preg == MREG_NONE &&
                                (sxt_def_cnt[rx] == 1u ||
                                 !a64_block_range_defs_vreg(mf, blk, m_idx + 1u, j, rx))) {
                                if (cand_oi == 1u) {
                                    MOperand tmp_o = ins->ops[1];
                                    ins->ops[1] = ins->ops[2];
                                    ins->ops[2] = tmp_o;
                                }
                                ins->ops[2]    = mop_vreg_use(rx);
                                ins->aux_lane2 = new_lane2;
                                ins->aux_width = (uint8_t)p_ins->ops[2].u.imm;
                                blk->insts.data[m_idx].op       = MI_NOP;
                                blk->insts.data[m_idx].op_count = 0u;
                                p_ins->op       = MI_NOP;
                                p_ins->op_count = 0u;
                                vreg_uses[rmid]  = 0u;
                                vreg_uses[v_rhs] = 0u;
                                if (copy_idx != UINT32_MAX) {
                                    blk->insts.data[copy_idx].op       = MI_NOP;
                                    blk->insts.data[copy_idx].op_count = 0u;
                                    vreg_uses[copy_v] = 0u;
                                }
                                fused = true;
                            }
                        }
                    }
                    /* Case D: lsr #r + and #(0xff/0xffff << k) (1..4) + unshifted add/sub
                     *      -> lsr #(r+k) + add/sub ..., uxtb/uxth #k. */
                    else if (ins->aux_width == 0u &&
                             p_ins->op == MI_A64_AND_RI && p_ins->op_count == 3u &&
                             p_ins->ops[1].kind == MOP_VREG && p_ins->ops[2].kind == MOP_IMM) {
                        uint64_t m = (p_ins->width <= 4u)
                                   ? ((uint64_t)p_ins->ops[2].u.imm & 0xFFFFFFFFULL)
                                   : (uint64_t)p_ins->ops[2].u.imm;
                        uint8_t mk = 0u;
                        uint8_t mlane = 0u;
                        for (uint8_t k = 1u; k <= 4u; ++k) {
                            if (m == (UINT64_C(0xFF) << k)) {
                                mk = k; mlane = 3u; break;
                            }
                            if (m == (UINT64_C(0xFFFF) << k)) {
                                mk = k; mlane = 7u; break;
                            }
                        }
                        if (mk != 0u) {
                            MVReg r1 = p_ins->ops[1].u.vreg;
                            if (r1 < nv && mf->vregs.data[r1].rclass == MREG_CLASS_GP &&
                                mf->vregs.data[r1].fixed_preg == MREG_NONE &&
                                sxt_def_cnt[r1] == 1u && vreg_uses[r1] == 1u) {
                                uint32_t lsr_idx = a64_find_def_in_block(blk, p_idx, r1);
                                if (lsr_idx != UINT32_MAX) {
                                    MInst *lsr_ins = &blk->insts.data[lsr_idx];
                                    int64_t lsr_bits = (lsr_ins->width <= 4u) ? 32 : 64;
                                    if (lsr_ins->op == MI_A64_LSR_RI && lsr_ins->op_count == 3u &&
                                        lsr_ins->ops[1].kind == MOP_VREG &&
                                        lsr_ins->ops[2].kind == MOP_IMM &&
                                        lsr_ins->ops[2].u.imm >= 1 &&
                                        lsr_ins->ops[2].u.imm + (int64_t)mk < lsr_bits) {
                                        lsr_ins->ops[2] = mop_imm(lsr_ins->ops[2].u.imm + (int64_t)mk);
                                        if (cand_oi == 1u) {
                                            MOperand tmp_o = ins->ops[1];
                                            ins->ops[1] = ins->ops[2];
                                            ins->ops[2] = tmp_o;
                                        }
                                        ins->ops[2]    = mop_vreg_use(r1);
                                        ins->aux_lane2 = mlane;
                                        ins->aux_width = mk;
                                        p_ins->op       = MI_NOP;
                                        p_ins->op_count = 0u;
                                        vreg_uses[v_rhs] = 0u;
                                        if (copy_idx != UINT32_MAX) {
                                            blk->insts.data[copy_idx].op       = MI_NOP;
                                            blk->insts.data[copy_idx].op_count = 0u;
                                            vreg_uses[copy_v] = 0u;
                                        }
                                        fused = true;
                                    }
                                }
                            }
                        }
                    }

                    if (fused) break;
                }
            }
        }
        free(sxt_def_cnt);
    }

    /* 2. Single-use AND_RI/AND_RR + adjacent CBZ/CBNZ -> TST + B.EQ/B.NE,
     *    and single-use AND_RI/AND_RR + CMP_RI #, #0 -> TST (when consumers don't read C). */
    for (uint32_t b = 0u; b < nb; ++b) {
        MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j + 1u < blk->insts.len; ++j) {
            MInst *a = &blk->insts.data[j];
            bool is_ri = (a->op == MI_A64_AND_RI && a->op_count == 3u &&
                          a->ops[0].kind == MOP_VREG && a->ops[1].kind == MOP_VREG &&
                          a->ops[2].kind == MOP_IMM);
            bool is_rr = (a->op == MI_A64_AND_RR && a->aux_id == 0u && a->aux_width == 0u &&
                          a->op_count == 3u && a->ops[0].kind == MOP_VREG &&
                          a->ops[1].kind == MOP_VREG && a->ops[2].kind == MOP_VREG);
            if (!is_ri && !is_rr) continue;
            MVReg tmp = a->ops[0].u.vreg;
            if (tmp >= nv || vreg_uses[tmp] != 1u ||
                mf->vregs.data[tmp].fixed_preg != MREG_NONE) {
                continue;
            }
            MVReg src1 = a->ops[1].u.vreg;
            MVReg src2 = is_rr ? a->ops[2].u.vreg : MVREG_NONE;

            uint32_t lim = (j + 12u < blk->insts.len) ? (j + 12u) : blk->insts.len;
            for (uint32_t k = j + 1u; k < lim; ++k) {
                MInst *nx = &blk->insts.data[k];
                if (nx->op == MI_NOP) continue;
                /* Adjacent AND + CBZ/CBNZ -> TST + B.EQ/B.NE. */
                if ((nx->op == MI_A64_CBZ || nx->op == MI_A64_CBNZ) &&
                    nx->width == a->width && nx->op_count == 2u &&
                    nx->ops[0].kind == MOP_VREG && nx->ops[0].u.vreg == tmp &&
                    nx->ops[1].kind == MOP_BLOCK) {
                    bool all_nops_between = true;
                    for (uint32_t m = j + 1u; m < k; ++m) {
                        if (blk->insts.data[m].op != MI_NOP) { all_nops_between = false; break; }
                    }
                    if (all_nops_between) {
                        bool is_nz = (nx->op == MI_A64_CBNZ);
                        MInst ts = minst_make_3(is_ri ? MI_A64_CMP_RI : MI_A64_CMP_RR, a->width,
                                                a->loc_idx, a->ops[1], a->ops[2], mop_imm(1));
                        ts.aux_id = 1u;
                        *a  = ts;
                        *nx = minst_make_2(MI_A64_BCOND, 4u, nx->loc_idx,
                                           mop_cond(is_nz ? MCOND_NE : MCOND_EQ), nx->ops[1]);
                        vreg_uses[tmp] = 0u;
                    }
                    break;
                }
                /* Single-use AND + CMP_RI tmp, #0 -> TST src1, #imm/src2 in-place. */
                if (nx->op == MI_A64_CMP_RI && nx->aux_id == 0u &&
                    nx->width == a->width && nx->op_count == 2u &&
                    nx->ops[0].kind == MOP_VREG && nx->ops[0].u.vreg == tmp &&
                    nx->ops[1].kind == MOP_IMM && nx->ops[1].u.imm == 0) {
                    /* Verify no flag consumer after `nx` reads C (carry) flag. */
                    bool c_safe = true;
                    for (uint32_t m = k + 1u; m < blk->insts.len; ++m) {
                        const MInst *ci = &blk->insts.data[m];
                        if (ci->op == MI_NOP) continue;
                        if (ci->op == MI_A64_CSEL || ci->op == MI_A64_FCSEL ||
                            ci->op == MI_A64_CSINC || ci->op == MI_A64_CNEG ||
                            ci->op == MI_A64_CSET || ci->op == MI_A64_BCOND) {
                            uint8_t cidx = (ci->op == MI_A64_BCOND) ? 0u : (uint8_t)(ci->op_count - 1u);
                            if (cidx >= ci->op_count || ci->ops[cidx].kind != MOP_COND) {
                                c_safe = false;
                                break;
                            }
                            MCond cc = ci->ops[cidx].u.cond;
                            if (cc != MCOND_EQ && cc != MCOND_NE && cc != MCOND_MI &&
                                cc != MCOND_PL && cc != MCOND_LT && cc != MCOND_GE &&
                                cc != MCOND_GT && cc != MCOND_LE) {
                                c_safe = false;
                                break;
                            }
                            continue;
                        }
                        if (ci->op == MI_A64_CCMP || ci->op == MI_A64_ADC || ci->op == MI_A64_SBC ||
                            ci->op == MI_A64_ADCS || ci->op == MI_A64_SBCS) {
                            c_safe = false;
                            break;
                        }
                        if (a64_minst_preserves_flags(ci) || ci->op == MI_PCOPY ||
                            ci->op == MI_A64_B || ci->op == MI_A64_CBZ || ci->op == MI_A64_CBNZ ||
                            ci->op == MI_A64_TBZ || ci->op == MI_A64_TBNZ) {
                            continue;
                        }
                        break; /* Flags overwritten or exit */
                    }
                    if (c_safe) {
                        MInst ts = minst_make_3(is_ri ? MI_A64_CMP_RI : MI_A64_CMP_RR, a->width,
                                                nx->loc_idx, a->ops[1], a->ops[2], mop_imm(1));
                        ts.aux_id   = 1u;
                        *nx         = ts;
                        a->op       = MI_NOP;
                        a->op_count = 0u;
                        vreg_uses[tmp] = 0u;
                    }
                    break;
                }
                /* Stop if `nx` redefines src1/src2 or touches tmp, or is a call/branch. */
                if (nx->is_call || nx->is_volatile || nx->op == MI_PCOPY ||
                    nx->op == MI_A64_B || nx->op == MI_A64_BCOND ||
                    nx->op == MI_A64_CBZ || nx->op == MI_A64_CBNZ ||
                    nx->op == MI_A64_TBZ || nx->op == MI_A64_TBNZ ||
                    nx->op == MI_A64_RET || nx->op == MI_A64_UDF ||
                    nx->op == MI_A64_SWITCH_TBL) {
                    break;
                }
                bool bad = false;
                for (uint8_t oi = 0u; oi < nx->op_count; ++oi) {
                    if (nx->ops[oi].kind != MOP_VREG) continue;
                    MVReg v = nx->ops[oi].u.vreg;
                    if (v == tmp) { bad = true; break; }
                    if (nx->ops[oi].is_def && (v == src1 || (src2 != MVREG_NONE && v == src2))) {
                        bad = true;
                        break;
                    }
                }
                if (bad) break;
            }
        }
    }

    /* 2b. Redundant `cset v, cc; ...; cmp v, #0; csel/fcsel/csinc/cneg/cset/b.cond`
     *     (and `cset v, cc; ...; cbz/cbnz v, tgt`) elimination while NZCV is preserved.
     *     Runs BEFORE Step 3 so NZCV is guaranteed never live-out across blocks. */
    for (uint32_t b = 0u; b < nb; ++b) {
        MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j + 1u < blk->insts.len; ++j) {
            MInst *cs = &blk->insts.data[j];
            if (cs->op != MI_A64_CSET || cs->op_count != 2u ||
                cs->ops[0].kind != MOP_VREG || !cs->ops[0].is_def ||
                cs->ops[1].kind != MOP_COND) {
                continue;
            }
            MVReg cv = cs->ops[0].u.vreg;
            if (cv >= nv || mf->vregs.data[cv].fixed_preg != MREG_NONE) continue;
            MCond cc = cs->ops[1].u.cond;
            MVReg alias_v   = MVREG_NONE;
            uint32_t alias_idx = UINT32_MAX;

            for (uint32_t k = j + 1u; k < blk->insts.len; ++k) {
                MInst *ins = &blk->insts.data[k];
                if (ins->op == MI_NOP) continue;

                /* Track a single-step `MI_COPY alias_v, cv` (e.g. elided zext/trunc). */
                if (ins->op == MI_COPY && ins->op_count == 2u &&
                    (ins->width == 4u || ins->width == 8u) &&
                    ins->ops[0].kind == MOP_VREG && ins->ops[1].kind == MOP_VREG &&
                    ins->ops[1].u.vreg == cv && alias_v == MVREG_NONE &&
                    ins->ops[0].u.vreg < nv && ins->ops[0].u.vreg != cv &&
                    mf->vregs.data[ins->ops[0].u.vreg].rclass == MREG_CLASS_GP &&
                    mf->vregs.data[ins->ops[0].u.vreg].fixed_preg == MREG_NONE) {
                    alias_v   = ins->ops[0].u.vreg;
                    alias_idx = k;
                    continue;
                }

                /* Fold `cmp cv, #0` when all subsequent flag consumers only test EQ/NE. */
                if (ins->op == MI_A64_CMP_RI && ins->aux_id == 0u && ins->op_count == 2u &&
                    ins->ops[0].kind == MOP_VREG && ins->ops[1].kind == MOP_IMM &&
                    ins->ops[1].u.imm == 0 &&
                    (ins->ops[0].u.vreg == cv ||
                     (alias_v != MVREG_NONE && ins->ops[0].u.vreg == alias_v))) {
                    MVReg tested_v = ins->ops[0].u.vreg;
                    bool all_eq_ne = true;
                    uint32_t end_m = blk->insts.len;
                    for (uint32_t m = k + 1u; m < blk->insts.len; ++m) {
                        const MInst *mi = &blk->insts.data[m];
                        if (mi->op == MI_NOP) continue;
                        if (mi->op == MI_A64_CSEL || mi->op == MI_A64_FCSEL ||
                            mi->op == MI_A64_CSINC || mi->op == MI_A64_CNEG ||
                            mi->op == MI_A64_CSET || mi->op == MI_A64_BCOND) {
                            uint8_t cidx = (mi->op == MI_A64_BCOND) ? 0u : (uint8_t)(mi->op_count - 1u);
                            if (cidx >= mi->op_count || mi->ops[cidx].kind != MOP_COND ||
                                (mi->ops[cidx].u.cond != MCOND_NE &&
                                 mi->ops[cidx].u.cond != MCOND_EQ)) {
                                all_eq_ne = false;
                                break;
                            }
                            continue;
                        }
                        if (mi->op == MI_A64_CCMP || mi->op == MI_A64_ADC || mi->op == MI_A64_SBC ||
                            mi->op == MI_A64_ADCS || mi->op == MI_A64_SBCS) {
                            all_eq_ne = false;
                            break;
                        }
                        if (a64_minst_preserves_flags(mi) || mi->op == MI_PCOPY ||
                            mi->op == MI_A64_B || mi->op == MI_A64_CBZ || mi->op == MI_A64_CBNZ ||
                            mi->op == MI_A64_TBZ || mi->op == MI_A64_TBNZ) {
                            continue;
                        }
                        end_m = m;
                        break;
                    }
                    if (!all_eq_ne) break; /* `cmp` clobbered NZCV */

                    for (uint32_t m = k + 1u; m < end_m; ++m) {
                        MInst *mi = &blk->insts.data[m];
                        if (mi->op == MI_A64_CSEL || mi->op == MI_A64_FCSEL ||
                            mi->op == MI_A64_CSINC || mi->op == MI_A64_CNEG ||
                            mi->op == MI_A64_CSET || mi->op == MI_A64_BCOND) {
                            uint8_t cidx = (mi->op == MI_A64_BCOND) ? 0u : (uint8_t)(mi->op_count - 1u);
                            MCond old_cc = mi->ops[cidx].u.cond;
                            mi->ops[cidx] = mop_cond(old_cc == MCOND_NE
                                                     ? cc : pir_asm_invert_cond(cc));
                        }
                    }
                    ins->op       = MI_NOP;
                    ins->op_count = 0u;
                    if (vreg_uses[tested_v] > 0u) vreg_uses[tested_v]--;
                    if (tested_v == alias_v && vreg_uses[alias_v] == 0u && alias_idx < blk->insts.len) {
                        blk->insts.data[alias_idx].op       = MI_NOP;
                        blk->insts.data[alias_idx].op_count = 0u;
                        if (vreg_uses[cv] > 0u) vreg_uses[cv]--;
                        alias_v   = MVREG_NONE;
                        alias_idx = UINT32_MAX;
                    }
                    if (vreg_uses[cv] == 0u) {
                        cs->op       = MI_NOP;
                        cs->op_count = 0u;
                    }
                    continue; /* NZCV is still live! */
                }

                /* Fold `cbz/cbnz cv, tgt` -> `b.!cc / b.cc tgt` while NZCV is still live. */
                if ((ins->op == MI_A64_CBZ || ins->op == MI_A64_CBNZ) &&
                    ins->op_count == 2u && ins->ops[0].kind == MOP_VREG &&
                    ins->ops[1].kind == MOP_BLOCK &&
                    (ins->ops[0].u.vreg == cv ||
                     (alias_v != MVREG_NONE && ins->ops[0].u.vreg == alias_v))) {
                    MVReg tested_v = ins->ops[0].u.vreg;
                    bool is_nz = (ins->op == MI_A64_CBNZ);
                    *ins = minst_make_2(MI_A64_BCOND, 4u, ins->loc_idx,
                                        mop_cond(is_nz ? cc : pir_asm_invert_cond(cc)),
                                        ins->ops[1]);
                    if (vreg_uses[tested_v] > 0u) vreg_uses[tested_v]--;
                    if (tested_v == alias_v && vreg_uses[alias_v] == 0u && alias_idx < blk->insts.len) {
                        blk->insts.data[alias_idx].op       = MI_NOP;
                        blk->insts.data[alias_idx].op_count = 0u;
                        if (vreg_uses[cv] > 0u) vreg_uses[cv]--;
                        alias_v   = MVREG_NONE;
                        alias_idx = UINT32_MAX;
                    }
                    if (vreg_uses[cv] == 0u) {
                        cs->op       = MI_NOP;
                        cs->op_count = 0u;
                    }
                    continue;
                }

                if (!a64_minst_preserves_flags(ins)) break;
                bool redefs_cv = false;
                for (uint8_t oi = 0u; oi < ins->op_count; ++oi) {
                    if (ins->ops[oi].kind == MOP_VREG && ins->ops[oi].is_def) {
                        if (ins->ops[oi].u.vreg == cv) { redefs_cv = true; break; }
                        if (alias_v != MVREG_NONE && ins->ops[oi].u.vreg == alias_v) {
                            alias_v   = MVREG_NONE;
                            alias_idx = UINT32_MAX;
                        }
                    }
                }
                if (redefs_cv) break;
            }
        }
    }

    /* 3. Cross-block live CMP NZCV reuse across conditional branches. */
    {
        uint32_t *def_cnt  = (uint32_t *)calloc((size_t)nv, sizeof(uint32_t));
        MVReg    *copy_src = (MVReg *)malloc((size_t)nv * sizeof(MVReg));
        if (!def_cnt || !copy_src) abort();
        for (uint32_t v = 0u; v < nv; ++v) copy_src[v] = MVREG_NONE;

        for (uint32_t b = 0u; b < nb; ++b) {
            const MBlock *blk = &mf->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                const MInst *ins = &blk->insts.data[j];
                if (ins->op == MI_NOP) continue;
                if (ins->op == MI_PCOPY && ins->aux_id < mf->pcopies.len) {
                    const MPCopyBundle *pc = &mf->pcopies.data[ins->aux_id];
                    for (uint32_t k = 0u; k < pc->count; ++k) {
                        if (pc->entries[k].dst < nv) def_cnt[pc->entries[k].dst] += 2u;
                    }
                    continue;
                }
                for (uint8_t k = 0u; k < ins->op_count; ++k) {
                    if (ins->ops[k].kind == MOP_VREG && ins->ops[k].is_def &&
                        ins->ops[k].u.vreg < nv) {
                        def_cnt[ins->ops[k].u.vreg]++;
                    }
                }
                if (ins->op == MI_COPY && ins->op_count == 2u &&
                    ins->ops[0].kind == MOP_VREG && ins->ops[1].kind == MOP_VREG &&
                    ins->ops[0].u.vreg < nv && ins->ops[1].u.vreg < nv &&
                    (ins->width == 8u ||
                     (mf->vregs.data[ins->ops[0].u.vreg].byte_size == 4u &&
                      mf->vregs.data[ins->ops[1].u.vreg].byte_size == 4u))) {
                    copy_src[ins->ops[0].u.vreg] = ins->ops[1].u.vreg;
                }
            }
        }
        for (uint32_t v = 0u; v < nv; ++v) {
            if (def_cnt[v] != 1u) copy_src[v] = MVREG_NONE;
        }
        free(def_cnt);

        typedef struct {
            uint32_t count;
            bool     valid;
            bool     is_jt;
            MInst    cmp;
        } A64LiveInCmp;

        A64LiveInCmp *in_cmp = (A64LiveInCmp *)calloc((size_t)nb, sizeof(A64LiveInCmp));
        if (!in_cmp) abort();

        for (uint32_t j = 0u; j < mf->jtables.len; ++j) {
            const MJTable *jt = &mf->jtables.data[j];
            if (jt->default_blk < nb) in_cmp[jt->default_blk].is_jt = true;
            for (uint32_t k = 0u; k < jt->num_entries; ++k) {
                if (jt->targets[k] < nb) in_cmp[jt->targets[k]].is_jt = true;
            }
        }

        for (uint32_t p = 0u; p < nb; ++p) {
            const MBlock *pb = &mf->blocks.data[p];
            for (uint32_t j = 0u; j < pb->insts.len; ++j) {
                const MInst *br = &pb->insts.data[j];
                uint32_t tgt = MBLOCK_NONE;
                if (br->op == MI_A64_B && br->op_count >= 1u && br->ops[0].kind == MOP_BLOCK) {
                    tgt = br->ops[0].u.block_id;
                } else if ((br->op == MI_A64_BCOND || br->op == MI_A64_CBZ || br->op == MI_A64_CBNZ) &&
                           br->op_count >= 2u && br->ops[1].kind == MOP_BLOCK) {
                    tgt = br->ops[1].u.block_id;
                } else if ((br->op == MI_A64_TBZ || br->op == MI_A64_TBNZ) &&
                           br->op_count >= 3u && br->ops[2].kind == MOP_BLOCK) {
                    tgt = br->ops[2].u.block_id;
                }
                if (tgt >= nb) continue;

                in_cmp[tgt].count++;
                if (tgt == p) {
                    in_cmp[tgt].valid = false;
                    continue;
                }
                bool found_cmp = false;
                MInst live_c;
                memset(&live_c, 0, sizeof(live_c));

                for (uint32_t k = j; k-- > 0u; ) {
                    const MInst *mi = &pb->insts.data[k];
                    if (mi->op == MI_NOP || mi->op == MI_A64_BCOND ||
                        mi->op == MI_A64_CBZ || mi->op == MI_A64_CBNZ ||
                        mi->op == MI_A64_TBZ || mi->op == MI_A64_TBNZ ||
                        a64_minst_preserves_flags(mi)) {
                        continue;
                    }
                    if (a64_is_pure_cmp_inst(mi)) {
                        MVReg c0 = a64_canon_vreg(copy_src, nv, mi->ops[0].u.vreg);
                        MVReg c1 = (mi->ops[1].kind == MOP_VREG)
                                 ? a64_canon_vreg(copy_src, nv, mi->ops[1].u.vreg) : MVREG_NONE;
                        bool clob = false;
                        for (uint32_t m = k + 1u; m < j && !clob; ++m) {
                            const MInst *mid = &pb->insts.data[m];
                            for (uint8_t oi = 0u; oi < mid->op_count; ++oi) {
                                if (mid->ops[oi].kind == MOP_VREG && mid->ops[oi].is_def) {
                                    MVReg dv = a64_canon_vreg(copy_src, nv, mid->ops[oi].u.vreg);
                                    if (dv == c0 || (c1 != MVREG_NONE && dv == c1)) {
                                        clob = true;
                                        break;
                                    }
                                }
                            }
                        }
                        if (!clob) {
                            found_cmp = true;
                            live_c = *mi;
                        }
                    }
                    break;
                }

                if (!found_cmp) {
                    in_cmp[tgt].valid = false;
                } else if (in_cmp[tgt].count == 1u) {
                    in_cmp[tgt].valid = true;
                    in_cmp[tgt].cmp   = live_c;
                } else if (in_cmp[tgt].valid &&
                           !a64_cmp_inst_eq(&in_cmp[tgt].cmp, &live_c, copy_src, nv)) {
                    in_cmp[tgt].valid = false;
                }
            }
        }

        for (uint32_t e = 1u; e < nb; ++e) {
            if (in_cmp[e].is_jt || in_cmp[e].count == 0u || !in_cmp[e].valid) continue;
            MBlock *eb = &mf->blocks.data[e];
            uint32_t f = 0u;
            while (f < eb->insts.len && eb->insts.data[f].op == MI_NOP) f++;
            if (f >= eb->insts.len) continue;
            MInst *ci = &eb->insts.data[f];
            if (!a64_is_pure_cmp_inst(ci)) continue;
            if (a64_cmp_inst_eq(ci, &in_cmp[e].cmp, copy_src, nv)) {
                ci->op       = MI_NOP;
                ci->op_count = 0u;
            } else if (a64_cmp_rr_swapped(ci, &in_cmp[e].cmp, copy_src, nv)) {
                /* Swapped cmp_rr(b, a) -> flip sole cset if block returns directly. */
                uint32_t cset_idx = UINT32_MAX;
                bool ok_swap = true;
                bool ends_ret = false;
                for (uint32_t m = f + 1u; m < eb->insts.len; ++m) {
                    const MInst *mi = &eb->insts.data[m];
                    if (mi->op == MI_NOP) continue;
                    if (mi->op == MI_A64_CSET && mi->op_count == 2u && mi->ops[1].kind == MOP_COND) {
                        MCond dummy_sw;
                        if (cset_idx != UINT32_MAX || !a64_mcond_swap(mi->ops[1].u.cond, &dummy_sw)) {
                            ok_swap = false;
                            break;
                        }
                        cset_idx = m;
                    } else if (mi->op == MI_A64_CSEL || mi->op == MI_A64_CSINC ||
                               mi->op == MI_A64_CNEG || mi->op == MI_A64_FCSEL ||
                               mi->op == MI_A64_BCOND || mi->op == MI_A64_ADC ||
                               mi->op == MI_A64_SBC || mi->op == MI_A64_ADCS ||
                               mi->op == MI_A64_SBCS) {
                        ok_swap = false;
                        break;
                    } else if (mi->op == MI_A64_RET) {
                        ends_ret = true;
                        break;
                    } else if (!a64_minst_preserves_flags(mi)) {
                        ends_ret = true; /* Flags overwritten before leaving block */
                        break;
                    }
                }
                if (ok_swap && ends_ret && cset_idx != UINT32_MAX) {
                    MCond sw_cc = MCOND_EQ;
                    if (a64_mcond_swap(eb->insts.data[cset_idx].ops[1].u.cond, &sw_cc)) {
                        eb->insts.data[cset_idx].ops[1] = mop_cond(sw_cc);
                        ci->op       = MI_NOP;
                        ci->op_count = 0u;
                    }
                }
            }
        }

        free(in_cmp);
        free(copy_src);
    }

    /* 4. Compact NOPs, merge short-circuit compare chains into CCMP / ASCII case-fold,
     *    fold pointer-stepping loads/stores into post-index addressing, and coalesce
     *    `cset tmp, cc; [copy ...;] copy w0/x0, tmp; ret [w0/x0]`. */
    for (uint32_t b = 0u; b < nb; ++b) {
        a64_compact_block_nops(&mf->blocks.data[b]);
    }
    a64_count_vreg_uses(mf, vreg_uses);

    /* 4a. Short-circuit block-to-CCMP & ASCII case-fold merging. */
    {
        bool     *is_jt     = (bool *)calloc((size_t)nb, sizeof(bool));
        bool     *in_loop   = (bool *)calloc((size_t)nb, sizeof(bool));
        uint32_t *pred_cnt  = (uint32_t *)calloc((size_t)nb, sizeof(uint32_t));
        uint32_t *sole_pred = (uint32_t *)malloc((size_t)nb * sizeof(uint32_t));
        uint32_t *cc_def_cnt = (uint32_t *)calloc((size_t)nv, sizeof(uint32_t));
        if (!is_jt || !in_loop || !pred_cnt || !sole_pred || !cc_def_cnt) abort();
        a64_collect_pred_info(mf, is_jt, pred_cnt, sole_pred);
        a64_compute_in_loop(mf, in_loop);
        for (uint32_t b = 0u; b < nb; ++b) {
            const MBlock *blk = &mf->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                const MInst *ins = &blk->insts.data[j];
                if (ins->op == MI_NOP) continue;
                if (ins->op == MI_PCOPY && ins->aux_id < mf->pcopies.len) {
                    const MPCopyBundle *pc = &mf->pcopies.data[ins->aux_id];
                    for (uint32_t k = 0u; k < pc->count; ++k) {
                        if (pc->entries[k].dst < nv) cc_def_cnt[pc->entries[k].dst] += 2u;
                    }
                    continue;
                }
                for (uint8_t k = 0u; k < ins->op_count; ++k) {
                    if (ins->ops[k].kind == MOP_VREG && ins->ops[k].is_def &&
                        ins->ops[k].u.vreg < nv) {
                        cc_def_cnt[ins->ops[k].u.vreg]++;
                    }
                }
            }
        }

        bool any_ccmp_merged = false;
        for (uint32_t b1 = 0u; b1 < nb; ++b1) {
            if (b1 > 0u && pred_cnt[b1] == 0u) continue;
            for (uint32_t chain = 0u; chain < 8u; ++chain) {
                MBlock *blk1 = &mf->blocks.data[b1];
                A64BranchTail t1;
                if (!a64_parse_branch_tail(blk1, false, &t1)) break;

                bool merged_this = false;
                for (int dir = 0; dir < 2 && !merged_this; ++dir) {
                    /* dir=0: fall into F1 when !cc1 (shared = T1, cc_exit = cc1)
                     * dir=1: fall into T1 when  cc1 (shared = F1, cc_exit = !cc1) */
                    uint32_t b2     = (dir == 0) ? t1.f_blk : t1.t_blk;
                    uint32_t shared = (dir == 0) ? t1.t_blk : t1.f_blk;
                    MCond cc_exit   = (dir == 0) ? t1.cc    : pir_asm_invert_cond(t1.cc);

                    if (b2 == 0u || b2 >= nb || b2 == b1 || is_jt[b2] ||
                        pred_cnt[b2] != 1u || sole_pred[b2] != b1) {
                        continue;
                    }
                    MBlock *blk2 = &mf->blocks.data[b2];
                    A64BranchTail t2;
                    if (!a64_parse_branch_tail(blk2, true, &t2)) continue;

                    uint32_t other = MBLOCK_NONE;
                    MCond cc2_to_shared = MCOND_EQ;
                    if (t2.t_blk == shared) {
                        cc2_to_shared = t2.cc;
                        other         = t2.f_blk;
                    } else if (t2.f_blk == shared) {
                        cc2_to_shared = pir_asm_invert_cond(t2.cc);
                        other         = t2.t_blk;
                    } else {
                        continue;
                    }
                    if (other == b2 || other >= nb) continue;

                    /* Validate prefix instructions in blk2 before cmp2 / cbz2 (<= 3 pure ALU ops;
                     * allow at most 2 single-def unpinned vregs to remain live along the continuation
                     * edge `other` when provably dead on the short-circuit exit edge `shared`). */
                    uint32_t pfx_end = t2.is_cbz ? t2.cond_idx : t2.cmp_idx;
                    uint32_t pfx_cnt = 0u;
                    uint32_t pfx_ext_cnt = 0u;
                    bool pfx_ok = true;
                    for (uint32_t j = 0u; j < pfx_end; ++j) {
                        const MInst *pi = &blk2->insts.data[j];
                        if (pi->op == MI_NOP) continue;
                        if (pfx_cnt >= 3u || !a64_is_pure_ccmp_prefix_inst(pi)) {
                            pfx_ok = false;
                            break;
                        }
                        MVReg dv = pi->ops[0].u.vreg;
                        if (dv >= nv) { pfx_ok = false; break; }
                        uint32_t local_uses = 0u;
                        for (uint32_t m = j + 1u; m < blk2->insts.len; ++m) {
                            const MInst *mi = &blk2->insts.data[m];
                            for (uint8_t oi = 0u; oi < mi->op_count; ++oi) {
                                if (mi->ops[oi].kind == MOP_VREG && mi->ops[oi].is_use &&
                                    mi->ops[oi].u.vreg == dv) {
                                    local_uses++;
                                }
                            }
                        }
                        if (local_uses == 0u) {
                            pfx_ok = false;
                            break;
                        }
                        if (local_uses != vreg_uses[dv]) {
                            if (pfx_ext_cnt >= 2u || cc_def_cnt[dv] != 1u ||
                                mf->vregs.data[dv].fixed_preg != MREG_NONE ||
                                shared >= nb ||
                                a64_block_range_uses_vreg(mf, &mf->blocks.data[shared],
                                                          0u, mf->blocks.data[shared].insts.len,
                                                          dv)) {
                                pfx_ok = false;
                                break;
                            }
                            pfx_ext_cnt++;
                        }
                        pfx_cnt++;
                    }
                    if (!pfx_ok) continue;

                    /* Check ASCII case-fold: `(c - 'a' <=u 25) || (c - 'A' <=u 25)` across b1+b2. */
                    bool did_ascii_fold = false;
                    if (t1.is_cmp && t2.is_cmp && pfx_cnt == 1u && pfx_ext_cnt == 0u &&
                        t1.cmp_idx + 1u == t1.cond_idx) {
                        uint32_t sub1_idx = 0u, sub2_idx = 0u;
                        MVReg c1_v = MVREG_NONE, c2_v = MVREG_NONE;
                        uint8_t w1 = 0u, w2 = 0u;
                        bool lo1 = false, lo2 = false;
                        if (a64_match_mir_ascii_alpha_half(blk1, t1.cmp_idx, cc_exit, vreg_uses, nv,
                                                           &sub1_idx, &c1_v, &w1, &lo1) &&
                            a64_match_mir_ascii_alpha_half(blk2, t2.cmp_idx, cc2_to_shared, vreg_uses, nv,
                                                           &sub2_idx, &c2_v, &w2, &lo2) &&
                            c1_v == c2_v && w1 == w2 && lo1 != lo2) {
                            uint32_t loc1 = blk1->insts.data[t1.cmp_idx].loc_idx;
                            uint64_t mask = (w1 <= 4u) ? (uint64_t)0xFFFFFFDFu : ~UINT64_C(0x20);
                            MVReg tm = mfunc_new_vreg(mf, MREG_CLASS_GP, w1);
                            MVReg ts = mfunc_new_vreg(mf, MREG_CLASS_GP, w1);
                            blk1->insts.len = sub1_idx;
                            mblock_push(blk1, minst_make_3(MI_A64_AND_RI, w1, loc1,
                                mop_vreg_def(tm), mop_vreg_use(c1_v), mop_imm((int64_t)mask)));
                            mblock_push(blk1, minst_make_3(MI_A64_SUB_RI, w1, loc1,
                                mop_vreg_def(ts), mop_vreg_use(tm), mop_imm(65)));
                            mblock_push(blk1, minst_make_2(MI_A64_CMP_RI, w1, loc1,
                                mop_vreg_use(ts), mop_imm(25)));
                            mblock_push(blk1, minst_make_2(MI_A64_BCOND, 4u, loc1,
                                mop_cond(MCOND_LS), mop_block(shared)));
                            mblock_push(blk1, minst_make_1(MI_A64_B, 4u, loc1, mop_block(other)));
                            did_ascii_fold = true;
                        }
                    }

                    if (!did_ascii_fold) {
                        MInst b2_cmp_or_cbz = blk2->insts.data[t2.is_cbz ? t2.cond_idx : t2.cmp_idx];
                        /* Inside loops, don't fuse `cmp #imm > 31` into `ccmp`, which forces
                         * materializing a register constant (`mov w, #imm`) every iteration. */
                        if (in_loop[b1] && !t2.is_cbz && b2_cmp_or_cbz.op == MI_A64_CMP_RI &&
                            (b2_cmp_or_cbz.ops[1].u.imm < 0 || b2_cmp_or_cbz.ops[1].u.imm > 31)) {
                            continue;
                        }
                        uint32_t loc2 = blk2->insts.data[t2.cond_idx].loc_idx;
                        MInst pfx_copy[3];
                        uint32_t npfx = 0u;
                        for (uint32_t j = 0u; j < pfx_end; ++j) {
                            if (blk2->insts.data[j].op != MI_NOP) {
                                pfx_copy[npfx++] = blk2->insts.data[j];
                            }
                        }

                        /* If b1 ended with cbz/cbnz, materialize `cmp r1, #0` in its place. */
                        MInst b1_cbz_copy = blk1->insts.data[t1.cond_idx];
                        blk1->insts.len = t1.cond_idx;
                        if (t1.is_cbz) {
                            mblock_push(blk1, minst_make_2(MI_A64_CMP_RI, b1_cbz_copy.width,
                                b1_cbz_copy.loc_idx, b1_cbz_copy.ops[0], mop_imm(0)));
                        }
                        for (uint32_t pi = 0u; pi < npfx; ++pi) {
                            mblock_push(blk1, pfx_copy[pi]);
                        }

                        MOperand cc_op0 = b2_cmp_or_cbz.ops[0];
                        MOperand cc_op1;
                        uint8_t cc_w = b2_cmp_or_cbz.width;
                        if (t2.is_cbz) {
                            cc_op1 = mop_imm(0);
                        } else if (b2_cmp_or_cbz.op == MI_A64_CMP_RI) {
                            int64_t imm2 = b2_cmp_or_cbz.ops[1].u.imm;
                            if (imm2 >= 0 && imm2 <= 31) {
                                cc_op1 = mop_imm(imm2);
                            } else {
                                MVReg itmp = mfunc_new_vreg(mf, MREG_CLASS_GP, cc_w);
                                mblock_push(blk1, minst_make_2(MI_A64_MOVZ, cc_w, loc2,
                                    mop_vreg_def(itmp), mop_imm(imm2)));
                                cc_op1 = mop_vreg_use(itmp);
                            }
                        } else {
                            cc_op1 = b2_cmp_or_cbz.ops[1];
                        }

                        MInst ccmp = minst_make_3(MI_A64_CCMP, cc_w, loc2,
                            cc_op0, cc_op1, mop_cond(pir_asm_invert_cond(cc_exit)));
                        ccmp.aux_width = a64_nzcv_for_cond(cc2_to_shared, true);
                        mblock_push(blk1, ccmp);
                        mblock_push(blk1, minst_make_2(MI_A64_BCOND, 4u, loc2,
                            mop_cond(cc2_to_shared), mop_block(shared)));
                        mblock_push(blk1, minst_make_1(MI_A64_B, 4u, loc2, mop_block(other)));
                    }

                    /* Turn consumed blk2 into a dead trampoline so blk_redir skips it cleanly. */
                    blk2->insts.len = 0u;
                    mblock_push(blk2, minst_make_1(MI_A64_B, 4u, 0u, mop_block(other)));
                    pred_cnt[b2]  = 0u;
                    sole_pred[b2] = MBLOCK_NONE;
                    if (pred_cnt[shared] > 0u) pred_cnt[shared]--;
                    if (pred_cnt[shared] == 1u) sole_pred[shared] = b1;
                    else if (sole_pred[shared] == b2) sole_pred[shared] = MBLOCK_NONE;
                    if (sole_pred[other] == b2) sole_pred[other] = b1;

                    any_ccmp_merged = true;
                    merged_this     = true;
                }
                if (!merged_this) break;
            }
        }
        free(is_jt);
        free(in_loop);
        free(pred_cnt);
        free(sole_pred);
        free(cc_def_cnt);
        if (any_ccmp_merged) {
            a64_rebuild_cfg_edges(mf);
        }
    }

    /* 4b. Loop post-index addressing: fold `ldr/str [base, #0]` + `add/sub new_base, base, #step`
     *     (same-block either order, or cross-block unique sole-pred chain) -> `ldr/str [base], #step`
     *     whenever `base` is provably dead after the pair (exact CFG liveness). */
    {
        uint32_t nv2 = mf->vregs.len;
        uint32_t *pi_uses  = (uint32_t *)calloc((size_t)nv2, sizeof(uint32_t));
        uint32_t *def_cnt  = (uint32_t *)calloc((size_t)nv2, sizeof(uint32_t));
        uint32_t *ld_blk   = (uint32_t *)malloc((size_t)nv2 * sizeof(uint32_t));
        uint32_t *ld_idx   = (uint32_t *)malloc((size_t)nv2 * sizeof(uint32_t));
        bool     *is_jt    = (bool *)calloc((size_t)nb, sizeof(bool));
        uint32_t *pred_cnt = (uint32_t *)calloc((size_t)nb, sizeof(uint32_t));
        uint32_t *sole_pred = (uint32_t *)malloc((size_t)nb * sizeof(uint32_t));
        uint32_t *pi_bfs_q = (uint32_t *)malloc((size_t)nb * sizeof(uint32_t));
        uint32_t *pi_vis   = (uint32_t *)calloc((size_t)nb, sizeof(uint32_t));
        if (!pi_uses || !def_cnt || !ld_blk || !ld_idx || !is_jt || !pred_cnt ||
            !sole_pred || !pi_bfs_q || !pi_vis) abort();
        for (uint32_t v = 0u; v < nv2; ++v) { ld_blk[v] = MBLOCK_NONE; ld_idx[v] = 0u; }
        uint32_t pi_stamp = 0u;

        a64_count_vreg_uses(mf, pi_uses);
        a64_collect_pred_info(mf, is_jt, pred_cnt, sole_pred);

        for (uint32_t b = 0u; b < nb; ++b) {
            const MBlock *blk = &mf->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                const MInst *ins = &blk->insts.data[j];
                if (ins->op == MI_NOP) continue;
                if (ins->op == MI_PCOPY && ins->aux_id < mf->pcopies.len) {
                    const MPCopyBundle *pc = &mf->pcopies.data[ins->aux_id];
                    for (uint32_t k = 0u; k < pc->count; ++k) {
                        if (pc->entries[k].dst < nv2) def_cnt[pc->entries[k].dst] += 2u;
                    }
                    continue;
                }
                for (uint8_t k = 0u; k < ins->op_count; ++k) {
                    if (ins->ops[k].kind == MOP_VREG && ins->ops[k].is_def &&
                        ins->ops[k].u.vreg < nv2) {
                        def_cnt[ins->ops[k].u.vreg]++;
                    }
                }
            }
        }

        /* Pass 1: same-block folding (both ldr/str->add and add->ldr/str) + record cross-block candidates. */
        for (uint32_t b = 0u; b < nb; ++b) {
            if (b > 0u && pred_cnt[b] == 0u) continue;
            MBlock *blk = &mf->blocks.data[b];
            for (uint32_t i = 0u; i < blk->insts.len; ++i) {
                MInst *mi = &blk->insts.data[i];
                if (mi->op == MI_NOP) continue;

                MVReg base = MVREG_NONE;
                if (a64_is_post_idx_mem_cand(mf, mi, pi_uses, nv2, &base)) {
                    bool folded = false;
                    for (uint32_t k = i + 1u; k < blk->insts.len; ++k) {
                        MInst *ak = &blk->insts.data[k];
                        if (ak->op == MI_NOP) continue;
                        MVReg nb_v = MVREG_NONE, ab_v = MVREG_NONE;
                        int64_t step = 0;
                        if (a64_is_post_idx_add_cand(mf, ak, pi_uses, def_cnt, nv2,
                                                     &nb_v, &ab_v, &step) && ab_v == base) {
                            if (mi->op == MI_A64_LDR && mi->ops[0].u.vreg == nb_v) break;
                            /* When base has other uses elsewhere, require base to be dead
                             * immediately after `k` (so MI_COPY new_base, base coalesces!). */
                            if (pi_uses[base] > 2u &&
                                !a64_vreg_dead_after(mf, b, k, base, pi_bfs_q, pi_vis, ++pi_stamp)) {
                                break;
                            }
                            ak->op       = MI_NOP;
                            ak->op_count = 0u;
                            a64_rewrite_to_post_index(mf, blk, i, base, nb_v, step);
                            if (pi_uses[base] > 0u) pi_uses[base]--;
                            i++; /* Skip newly inserted MI_COPY */
                            folded = true;
                            break;
                        }
                        /* Must not have any intervening use or redef of `base` between mem and add. */
                        if (ak->is_call || ak->is_volatile || ak->op == MI_PCOPY ||
                            ak->op == MI_A64_B || ak->op == MI_A64_BCOND ||
                            ak->op == MI_A64_CBZ || ak->op == MI_A64_CBNZ ||
                            ak->op == MI_A64_TBZ || ak->op == MI_A64_TBNZ ||
                            ak->op == MI_A64_RET || ak->op == MI_A64_UDF ||
                            ak->op == MI_A64_SWITCH_TBL ||
                            a64_block_range_defs_vreg(mf, blk, k, k + 1u, base) ||
                            a64_block_range_uses_vreg(mf, blk, k, k + 1u, base)) {
                            break;
                        }
                    }
                    if (!folded && ld_blk[base] == MBLOCK_NONE) {
                        ld_blk[base] = b;
                        ld_idx[base] = i;
                    }
                    continue;
                }

                MVReg nb_v = MVREG_NONE, ab_v = MVREG_NONE;
                int64_t step = 0;
                if (a64_is_post_idx_add_cand(mf, mi, pi_uses, def_cnt, nv2,
                                             &nb_v, &ab_v, &step)) {
                    for (uint32_t k = i + 1u; k < blk->insts.len; ++k) {
                        MInst *mk = &blk->insts.data[k];
                        if (mk->op == MI_NOP) continue;
                        MVReg mbase = MVREG_NONE;
                        if (a64_is_post_idx_mem_cand(mf, mk, pi_uses, nv2, &mbase) &&
                            mbase == ab_v) {
                            if (mk->op == MI_A64_LDR && mk->ops[0].u.vreg == nb_v) break;
                            if (mk->op == MI_A64_STR && mk->ops[0].kind == MOP_VREG &&
                                mk->ops[0].u.vreg == nb_v) break;
                            if (pi_uses[ab_v] > 2u &&
                                !a64_vreg_dead_after(mf, b, k, ab_v, pi_bfs_q, pi_vis, ++pi_stamp)) {
                                break;
                            }
                            mi->op       = MI_NOP;
                            mi->op_count = 0u;
                            a64_rewrite_to_post_index(mf, blk, k, ab_v, nb_v, step);
                            if (pi_uses[ab_v] > 0u) pi_uses[ab_v]--;
                            break;
                        }
                        if (mk->is_call || mk->is_volatile || mk->op == MI_PCOPY ||
                            mk->op == MI_A64_B || mk->op == MI_A64_BCOND ||
                            mk->op == MI_A64_CBZ || mk->op == MI_A64_CBNZ ||
                            mk->op == MI_A64_TBZ || mk->op == MI_A64_TBNZ ||
                            mk->op == MI_A64_RET || mk->op == MI_A64_UDF ||
                            mk->op == MI_A64_SWITCH_TBL ||
                            a64_block_range_defs_vreg(mf, blk, k, k + 1u, ab_v) ||
                            a64_block_range_defs_vreg(mf, blk, k, k + 1u, nb_v)) {
                            break;
                        }
                        bool uses_nb = false;
                        for (uint8_t oi = 0u; oi < mk->op_count; ++oi) {
                            if (mk->ops[oi].kind == MOP_VREG && mk->ops[oi].is_use &&
                                mk->ops[oi].u.vreg == nb_v) {
                                uses_nb = true;
                                break;
                            }
                        }
                        if (uses_nb) break;
                    }
                }
            }
        }

        /* Pass 2: cross-block folding when B2's `add new_base, base, #step` is reached
         * from B1's `ldr/str [base, #0]` via a unique sole-pred chain (1..3 hops). */
        for (uint32_t b2 = 1u; b2 < nb; ++b2) {
            if (pred_cnt[b2] != 1u || is_jt[b2]) continue;
            MBlock *blk2 = &mf->blocks.data[b2];
            for (uint32_t k = 0u; k < blk2->insts.len; ++k) {
                MInst *ak = &blk2->insts.data[k];
                if (ak->op == MI_NOP) continue;
                MVReg nb_v = MVREG_NONE, ab_v = MVREG_NONE;
                int64_t step = 0;
                if (!a64_is_post_idx_add_cand(mf, ak, pi_uses, def_cnt, nv2,
                                              &nb_v, &ab_v, &step)) {
                    continue;
                }
                uint32_t b1 = ld_blk[ab_v];
                if (b1 == MBLOCK_NONE || b1 == b2) continue;

                /* Verify unique sole-pred chain b2 <- ... <- b1 (max 3 hops). */
                uint32_t path[4];
                uint32_t plen = 0u;
                uint32_t cur  = b2;
                bool reached_b1 = false;
                for (uint32_t hop = 0u; hop < 3u; ++hop) {
                    if (cur >= nb || pred_cnt[cur] != 1u || is_jt[cur]) break;
                    uint32_t p = sole_pred[cur];
                    if (p == MBLOCK_NONE || p >= nb || p == b2) break;
                    if (p == b1) {
                        reached_b1 = true;
                        break;
                    }
                    bool dup = false;
                    for (uint32_t pi = 0u; pi < plen; ++pi) {
                        if (path[pi] == p) { dup = true; break; }
                    }
                    if (dup) break;
                    path[plen++] = p;
                    cur = p;
                }
                if (!reached_b1) continue;

                MBlock *blk1 = &mf->blocks.data[b1];
                uint32_t mi_idx = ld_idx[ab_v];
                if (mi_idx >= blk1->insts.len) continue;
                const MInst *mem = &blk1->insts.data[mi_idx];
                MVReg chk_base = MVREG_NONE;
                if (!a64_is_post_idx_mem_cand(mf, mem, pi_uses, nv2, &chk_base) ||
                    chk_base != ab_v) {
                    continue;
                }
                if (mem->op == MI_A64_LDR && mem->ops[0].u.vreg == nb_v) continue;

                /* Ensure `ab_v` is never redefined and `nb_v` is never used between mem (b1) and add (b2). */
                if (a64_block_range_defs_vreg(mf, blk1, mi_idx + 1u, blk1->insts.len, ab_v) ||
                    a64_block_range_defs_vreg(mf, blk2, 0u, k, ab_v) ||
                    a64_block_range_uses_vreg(mf, blk1, mi_idx + 1u, blk1->insts.len, nb_v) ||
                    a64_block_range_uses_vreg(mf, blk2, 0u, k, nb_v)) {
                    continue;
                }
                bool mid_bad = false;
                for (uint32_t pi = 0u; pi < plen; ++pi) {
                    const MBlock *mb = &mf->blocks.data[path[pi]];
                    if (a64_block_range_defs_vreg(mf, mb, 0u, mb->insts.len, ab_v) ||
                        a64_block_range_uses_vreg(mf, mb, 0u, mb->insts.len, nb_v)) {
                        mid_bad = true;
                        break;
                    }
                }
                if (mid_bad) continue;

                /* When ab_v has other uses in the function, require ab_v to be completely dead
                 * after mem in b1 along ALL outgoing paths (except the single folded add at b2[k]). */
                if (pi_uses[ab_v] > 2u) {
                    if (a64_block_range_uses_vreg(mf, blk1, mi_idx + 1u, blk1->insts.len, ab_v)) {
                        continue;
                    }
                    if (a64_vreg_live_out_of_block(mf, b1, ab_v, pi_bfs_q, pi_vis, ++pi_stamp, b2, k)) {
                        continue;
                    }
                }

                ak->op       = MI_NOP;
                ak->op_count = 0u;
                a64_rewrite_to_post_index(mf, blk1, mi_idx, ab_v, nb_v, step);
                if (pi_uses[ab_v] > 0u) pi_uses[ab_v]--;
                ld_blk[ab_v]  = MBLOCK_NONE;
                /* Adjust other recorded indices in blk1 shifted by +1 from insert_before. */
                for (uint32_t v = 0u; v < nv2; ++v) {
                    if (ld_blk[v] == b1 && ld_idx[v] > mi_idx) {
                        ld_idx[v]++;
                    }
                }
            }
        }

        for (uint32_t b = 0u; b < nb; ++b) {
            a64_compact_block_nops(&mf->blocks.data[b]);
        }
        free(pi_uses);
        free(def_cnt);
        free(ld_blk);
        free(ld_idx);
        free(is_jt);
        free(pred_cnt);
        free(sole_pred);
        free(pi_bfs_q);
        free(pi_vis);
    }

    /* Recompute vreg_uses for Step 4c (mf->vregs.len may have grown during 4a). */
    nv = mf->vregs.len;
    free(vreg_uses);
    vreg_uses = (uint32_t *)calloc((size_t)nv, sizeof(uint32_t));
    if (!vreg_uses) abort();
    a64_count_vreg_uses(mf, vreg_uses);

    for (uint32_t b = 0u; b < nb; ++b) {
        MBlock *blk = &mf->blocks.data[b];
        uint32_t len = blk->insts.len;
        if (len < 3u) continue;
        const MInst *ret_i = &blk->insts.data[len - 1u];
        const MInst *cp_i  = &blk->insts.data[len - 2u];
        if (ret_i->op != MI_A64_RET || ret_i->op_count != 1u ||
            ret_i->ops[0].kind != MOP_PREG || ret_i->ops[0].u.preg != A64_GP(0u)) {
            continue;
        }
        if (cp_i->op != MI_COPY || cp_i->op_count != 2u ||
            (cp_i->width != 4u && cp_i->width != 8u) ||
            cp_i->ops[0].kind != MOP_PREG || cp_i->ops[0].u.preg != A64_GP(0u) ||
            cp_i->ops[1].kind != MOP_VREG) {
            continue;
        }
        uint8_t ret_w = cp_i->width;
        MVReg cur_v = cp_i->ops[1].u.vreg;
        uint32_t pos = len - 3u;
        for (uint32_t steps = 0u; steps < 8u; ++steps) {
            if (cur_v >= nv || vreg_uses[cur_v] != 1u) break;
            MInst *mi = &blk->insts.data[pos];
            if (mi->op == MI_COPY && mi->op_count == 2u &&
                mi->ops[0].kind == MOP_VREG && mi->ops[0].u.vreg == cur_v &&
                mi->ops[1].kind == MOP_VREG && mi->ops[1].u.vreg < nv &&
                mf->vregs.data[mi->ops[1].u.vreg].rclass == MREG_CLASS_GP) {
                cur_v = mi->ops[1].u.vreg;
                if (pos == 0u) break;
                pos--;
                continue;
            }
            if (mi->op == MI_A64_CSET && mi->op_count == 2u &&
                mi->ops[0].kind == MOP_VREG && mi->ops[0].u.vreg == cur_v &&
                mi->ops[1].kind == MOP_COND) {
                mi->width  = ret_w;
                mi->ops[0] = mop_preg_def(A64_GP(0u));
                for (uint32_t k = pos + 1u; k <= len - 2u; ++k) {
                    blk->insts.data[k].op       = MI_NOP;
                    blk->insts.data[k].op_count = 0u;
                }
                a64_compact_block_nops(blk);
            }
            break;
        }
    }
    free(vreg_uses);

    /* 5. Tail-merge identical 2-insn `cset w0/x0, cc; ret [w0/x0]` exit blocks
     *    into the highest-index canonical block so hot cascades fall through cleanly. */
    {
        uint32_t *exit_key = (uint32_t *)calloc((size_t)nb, sizeof(uint32_t));
        uint32_t *merge_to = (uint32_t *)malloc((size_t)nb * sizeof(uint32_t));
        if (!exit_key || !merge_to) abort();
        for (uint32_t b = 0u; b < nb; ++b) merge_to[b] = b;

        for (uint32_t b = 1u; b < nb; ++b) {
            const MBlock *blk = &mf->blocks.data[b];
            if (blk->insts.len != 2u) continue;
            const MInst *i0 = &blk->insts.data[0];
            const MInst *i1 = &blk->insts.data[1];
            if (i0->op == MI_A64_CSET && i0->op_count == 2u &&
                i0->ops[0].kind == MOP_PREG && i0->ops[0].u.preg == A64_GP(0u) &&
                i0->ops[1].kind == MOP_COND &&
                i1->op == MI_A64_RET && i1->op_count == 1u &&
                i1->ops[0].kind == MOP_PREG && i1->ops[0].u.preg == A64_GP(0u)) {
                exit_key[b] = 1u | ((uint32_t)i0->ops[1].u.cond << 1u)
                            | ((uint32_t)i0->width << 8u) | ((uint32_t)i1->width << 16u);
            }
        }

        bool any_merged = false;
        for (uint32_t b = nb; b-- > 1u; ) {
            uint32_t key = exit_key[b];
            if (key == 0u || merge_to[b] != b) continue;
            for (uint32_t a = b; a-- > 1u; ) {
                if (exit_key[a] == key) {
                    merge_to[a] = b;
                    any_merged = true;
                }
            }
        }

        if (any_merged) {
            for (uint32_t b = 0u; b < nb; ++b) {
                MBlock *blk = &mf->blocks.data[b];
                if (merge_to[b] != b) {
                    blk->insts.len = 0u;
                    mblock_push(blk, minst_make_1(MI_A64_B, 4u, 0u, mop_block(merge_to[b])));
                    continue;
                }
                for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                    MInst *ins = &blk->insts.data[j];
                    for (uint8_t k = 0u; k < ins->op_count; ++k) {
                        if (ins->ops[k].kind == MOP_BLOCK && ins->ops[k].u.block_id < nb) {
                            ins->ops[k].u.block_id = merge_to[ins->ops[k].u.block_id];
                        }
                    }
                }
            }
            for (uint32_t j = 0u; j < mf->jtables.len; ++j) {
                MJTable *jt = &mf->jtables.data[j];
                if (jt->default_blk < nb) jt->default_blk = merge_to[jt->default_blk];
                for (uint32_t k = 0u; k < jt->num_entries; ++k) {
                    if (jt->targets[k] < nb) jt->targets[k] = merge_to[jt->targets[k]];
                }
            }
            a64_rebuild_cfg_edges(mf);
        }
        free(exit_key);
        free(merge_to);
    }

    /* 6. Intra-block CSE & single-preheader Loop LICM for MI_A64_SYM_ADDR and constants. */
    a64_cse_pure_defs(mf);
    a64_licm_pure_defs(mf);
}

/* Pre-scan function for pointer parameters accessed with the same large 4KB page offset
 * (>= 4096) across >= 4 distinct reachable blocks; hoist up to A64_HOISTED_PAGE_CAP
 * `add xPage, xParam, #hi12, lsl #12` bases once into entry block MBlock 0. */
static void a64_hoist_param_pages(ISelCtx *c, const PirCfg *cfg) {
    const PirFunction *fn = c->fn;
    if (cfg->rpo_len < 4u || fn->param_count == 0u) return;

    enum { CAND_CAP = 64u };
    struct {
        PirValueId base_val;
        int64_t    hi;
        uint32_t   blk_count;
        PirBlockId last_blk;
    } cands[CAND_CAP];
    uint32_t ncands = 0u;

    for (uint32_t ri = 0u; ri < cfg->rpo_len; ++ri) {
        PirBlockId bid = cfg->rpo[ri];
        const PirBlock *blk = &fn->blocks.data[bid];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            if (ins->op != PIR_OP_PTR_ADD || ins->operand_count != 2u ||
                ins->operands[0].kind != PIR_OPER_VAL ||
                ins->operands[1].kind != PIR_OPER_IMM_INT) {
                continue;
            }
            if (ins->results[0] != PIR_INVALID_ID &&
                c->val_slot_id[ins->results[0]] != UINT32_MAX) {
                continue;
            }
            int64_t acc_off = eval_ptr_add_imm(ins);
            PirValueId cur_b = ins->operands[0].u.val;
            for (uint32_t h = 0u; h < 3u && cur_b < fn->values.len; ++h) {
                const PirValueDef *cvd = &fn->values.data[cur_b];
                if (cvd->def_inst == PIR_INVALID_ID) break;
                const PirInst *cpa = &fn->insts.data[cvd->def_inst];
                if (cpa->op != PIR_OP_PTR_ADD || cpa->operand_count != 2u ||
                    cpa->operands[0].kind != PIR_OPER_VAL ||
                    cpa->operands[1].kind != PIR_OPER_IMM_INT) break;
                acc_off += eval_ptr_add_imm(cpa);
                cur_b = cpa->operands[0].u.val;
            }
            if (acc_off < 4096 || acc_off > 0xFFFFFF) continue;
            if (cur_b >= fn->values.len || c->val_slot_id[cur_b] != UINT32_MAX) continue;
            /* Only hoist bases that are function parameters (defined in block 0, live everywhere). */
            bool is_param = false;
            for (uint32_t pi = 0u; pi < fn->param_count; ++pi) {
                if (fn->params[pi].val_id == cur_b) {
                    is_param = (fn->params[pi].type.kind == PIR_TYPE_SCALAR &&
                                fn->params[pi].type.u.scalar == PIR_SCALAR_PTR);
                    break;
                }
            }
            if (!is_param) continue;

            int64_t hi = acc_off & ~(int64_t)0xFFF;
            if (hi <= 0 || !a64_is_addsub_uimm((uint64_t)hi)) continue;

            uint32_t found = CAND_CAP;
            for (uint32_t ci = 0u; ci < ncands; ++ci) {
                if (cands[ci].base_val == cur_b && cands[ci].hi == hi) {
                    found = ci;
                    break;
                }
            }
            if (found < ncands) {
                if (cands[found].last_blk != bid) {
                    cands[found].blk_count++;
                    cands[found].last_blk = bid;
                }
            } else if (ncands < CAND_CAP) {
                cands[ncands].base_val  = cur_b;
                cands[ncands].hi        = hi;
                cands[ncands].blk_count = 1u;
                cands[ncands].last_blk  = bid;
                ncands++;
            }
        }
    }

    for (uint32_t slot = 0u; slot < A64_HOISTED_PAGE_CAP; ++slot) {
        uint32_t best = CAND_CAP;
        uint32_t best_cnt = 3u; /* Require >= 4 distinct blocks */
        for (uint32_t ci = 0u; ci < ncands; ++ci) {
            if (cands[ci].blk_count > best_cnt) {
                best_cnt = cands[ci].blk_count;
                best     = ci;
            }
        }
        if (best >= ncands) break;
        MVReg base_v = c->val_vreg[cands[best].base_val];
        MVReg pv     = new_gp(c, 8u);
        emit(c, minst_make_3(MI_A64_ADD_RI, 8u, 0u,
            mop_vreg_def(pv), mop_vreg_use(base_v), mop_imm(cands[best].hi)));
        c->hoisted_pages[c->hoisted_page_len].base      = base_v;
        c->hoisted_pages[c->hoisted_page_len].hi        = cands[best].hi;
        c->hoisted_pages[c->hoisted_page_len].page_vreg = pv;
        c->hoisted_page_len++;
        cands[best].blk_count = 0u;
    }
}

/* =========================================================================
 * Public Function ISel Entry Point
 * ========================================================================= */

bool pir_arm64_isel_func(const PirModule *mod, const PirFunction *fn, uint32_t fn_index,
                         const PirTargetSpec *target, MFunc *out_mf, PirDiag *diag) {
    mfunc_init(out_mf, fn, fn_index, target);

    PirCfg cfg;
    pir_cfg_build(&cfg, fn);
    pir_isel_reorder_cfg_hot_cold(mod, fn, &cfg);

    ISelCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.mod            = mod;
    ctx.fn             = fn;
    ctx.target         = target;
    ctx.mf             = out_mf;
    ctx.diag           = diag;

    ctx.val_vreg      = (MVReg *)malloc(((size_t)fn->values.len + 1u) * sizeof(MVReg));
    ctx.pir_to_mblk   = (uint32_t *)malloc(((size_t)fn->blocks.len + 1u) * sizeof(uint32_t));
    ctx.val_uses      = (uint32_t *)calloc((size_t)fn->values.len + 1u, sizeof(uint32_t));
    ctx.inst_fused      = (bool *)calloc((size_t)fn->insts.len + 1u, sizeof(bool));
    ctx.carry_skip_cset = (bool *)calloc((size_t)fn->insts.len + 1u, sizeof(bool));
    ctx.load_sign_ext   = (bool *)calloc((size_t)fn->insts.len + 1u, sizeof(bool));
    ctx.load_sign_ext64 = (bool *)calloc((size_t)fn->insts.len + 1u, sizeof(bool));
    ctx.inst_is_tailcall = (bool *)calloc((size_t)fn->insts.len + 1u, sizeof(bool));
    ctx.fn_can_sib_tailcall = a64_fn_can_sib_tailcall(mod, fn);
    ctx.val_only_low32  = (bool *)calloc((size_t)fn->values.len + 1u, sizeof(bool));
    ctx.val_slot_id     = (uint32_t *)malloc(((size_t)fn->values.len + 1u) * sizeof(uint32_t));
    ctx.val_slot_disp   = (int64_t *)calloc((size_t)fn->values.len + 1u, sizeof(int64_t));
    if (!ctx.val_vreg || !ctx.pir_to_mblk || !ctx.val_uses || !ctx.inst_fused ||
        !ctx.carry_skip_cset || !ctx.load_sign_ext || !ctx.load_sign_ext64 ||
        !ctx.inst_is_tailcall || !ctx.val_only_low32 ||
        !ctx.val_slot_id || !ctx.val_slot_disp) abort();
    for (uint32_t v = 0u; v <= fn->values.len; ++v) ctx.val_slot_id[v] = UINT32_MAX;

    /* Pre-assign stack slots for alloca.ptr and propagate constant ptr_add displacements
     * so loads/stores directly emit [x29, #off] without materializing MI_FRAME_ADDR. */
    for (uint32_t ri = 0u; ri < cfg.rpo_len; ++ri) {
        const PirBlock *blk = &fn->blocks.data[cfg.rpo[ri]];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            if (ins->op == PIR_OP_ALLOCA_PTR && ins->results[0] != PIR_INVALID_ID) {
                uint32_t sid = mfunc_add_slot(out_mf, ins->imm_u64, ins->align, false);
                ctx.val_slot_id[ins->results[0]]   = sid;
                ctx.val_slot_disp[ins->results[0]] = 0;
            }
        }
    }
    for (uint32_t pass = 0u; pass < 4u; ++pass) {
        bool changed = false;
        for (uint32_t ri = 0u; ri < cfg.rpo_len; ++ri) {
            const PirBlock *blk = &fn->blocks.data[cfg.rpo[ri]];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
                if (ins->op == PIR_OP_PTR_ADD && ins->operand_count == 2u &&
                    ins->results[0] != PIR_INVALID_ID &&
                    ctx.val_slot_id[ins->results[0]] == UINT32_MAX &&
                    ins->operands[0].kind == PIR_OPER_VAL &&
                    ins->operands[0].u.val < fn->values.len &&
                    ctx.val_slot_id[ins->operands[0].u.val] != UINT32_MAX) {
                    uint64_t raw = 0u;
                    if (eval_const_int_op(fn, &ins->operands[1], &raw)) {
                        int64_t d = (ins->ty.kind == PIR_TYPE_SCALAR && ins->ty.u.scalar == PIR_SCALAR_I32)
                                  ? (int64_t)(int32_t)(uint32_t)raw
                                  : (ins->ty.kind == PIR_TYPE_SCALAR && ins->ty.u.scalar == PIR_SCALAR_I16)
                                    ? (int64_t)(int16_t)(uint16_t)raw
                                    : (int64_t)raw;
                        int64_t base_d = ctx.val_slot_disp[ins->operands[0].u.val];
                        if (d >= -32768 && d <= 32767 && base_d + d >= -32768 && base_d + d <= 32767) {
                            ctx.val_slot_id[ins->results[0]]   = ctx.val_slot_id[ins->operands[0].u.val];
                            ctx.val_slot_disp[ins->results[0]] = base_d + d;
                            changed = true;
                        }
                    }
                }
            }
        }
        if (!changed) break;
    }

    for (uint32_t v = 0u; v < fn->values.len; ++v) {
        PirType vt = fn->values.data[v].type;
        if (vt.kind == PIR_TYPE_SCALAR && vt.u.scalar == PIR_SCALAR_VOID) {
            ctx.val_vreg[v] = MVREG_NONE;
        } else {
            ctx.val_vreg[v] = new_vreg_for_type(&ctx, vt);
        }
    }

    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        ctx.pir_to_mblk[b] = MBLOCK_NONE;
    }
    for (uint32_t ri = 0u; ri < cfg.rpo_len; ++ri) {
        PirBlockId bid = cfg.rpo[ri];
        ctx.pir_to_mblk[bid] = mfunc_new_block(out_mf, fn->blocks.data[bid].label);
    }

    analyze_fusion(&ctx, &cfg);

    /* Fuse alloca.ptr and constant ptr_add from alloca when every use is a folded slot load/store
     * or a slot-offset ptr_add (which emits MI_FRAME_ADDR directly without reading its base). */
    {
        uint32_t *slot_folded_uses = (uint32_t *)calloc((size_t)fn->values.len + 1u, sizeof(uint32_t));
        if (!slot_folded_uses) abort();
        for (uint32_t ri = 0u; ri < cfg.rpo_len; ++ri) {
            const PirBlock *blk = &fn->blocks.data[cfg.rpo[ri]];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
                if ((ins->op == PIR_OP_LOAD || ins->op == PIR_OP_STORE) &&
                    (ins->flags & PIR_FLAG_VOLATILE) == 0u) {
                    const PirOperand *pop = (ins->op == PIR_OP_LOAD) ? &ins->operands[0] : &ins->operands[1];
                    if (pop->kind == PIR_OPER_VAL && pop->u.val < fn->values.len &&
                        ctx.val_slot_id[pop->u.val] != UINT32_MAX &&
                        ctx.val_slot_disp[pop->u.val] >= -32768 &&
                        ctx.val_slot_disp[pop->u.val] <= 32767) {
                        slot_folded_uses[pop->u.val]++;
                    }
                } else if (ins->op == PIR_OP_PTR_ADD && ins->results[0] != PIR_INVALID_ID &&
                           ctx.val_slot_id[ins->results[0]] != UINT32_MAX &&
                           ins->operands[0].kind == PIR_OPER_VAL &&
                           ins->operands[0].u.val < fn->values.len) {
                    slot_folded_uses[ins->operands[0].u.val]++;
                }
            }
        }
        for (uint32_t ri = 0u; ri < cfg.rpo_len; ++ri) {
            const PirBlock *blk = &fn->blocks.data[cfg.rpo[ri]];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                PirInstId iid = blk->insts.data[j];
                const PirInst *ins = &fn->insts.data[iid];
                if (ctx.inst_fused[iid] || ins->results[0] == PIR_INVALID_ID) continue;
                PirValueId rv = ins->results[0];
                if (ctx.val_slot_id[rv] == UINT32_MAX) continue;
                if (ins->op != PIR_OP_ALLOCA_PTR && ins->op != PIR_OP_PTR_ADD) continue;
                if (slot_folded_uses[rv] == ctx.val_uses[rv]) {
                    ctx.inst_fused[iid] = true;
                }
            }
        }
        free(slot_folded_uses);
    }

    /* Emit incoming parameter copies at start of entry block (MBlock 0).
     * IMPORTANT: Copy ALL incoming ABI registers (x0..x7, v0..v7, x8) FIRST before
     * emitting any slot address / zero-init instructions that could clobber x0..x7! */
    ctx.cur_mblk = 0u;
    if (fn->param_count > 0u) {
        uint32_t entry_loc = 0u;
        bool has_hidden_out = (fn->cabi_ret.kind == PIR_CABI_RET_SRET_X8);
        uint32_t p_skip = has_hidden_out ? 1u : 0u;

        if (fn->cabi_ret.kind == PIR_CABI_RET_SRET_X8) {
            PirValueId pv0 = fn->params[0].val_id;
            if (pv0 != PIR_INVALID_ID) {
                MVReg dst0 = ctx.val_vreg[pv0];
                out_mf->vregs.data[dst0].hint_preg = A64_GP(8u);
                emit(&ctx, minst_make_2(MI_COPY, 8u, entry_loc, mop_vreg_def(dst0), mop_preg_use(A64_GP(8u))));
            }
        }

        uint32_t n_in = fn->param_count - p_skip;
        if (n_in > 0u) {
            PirType  *ptys    = (PirType *)calloc(n_in, sizeof(PirType));
            uint32_t *paligns = (uint32_t *)calloc(n_in, sizeof(uint32_t));
            bool     *pfstk   = (bool *)calloc(n_in, sizeof(bool));
            ArgLoc   *plocs   = (ArgLoc *)calloc(n_in, sizeof(ArgLoc));
            if (!ptys || !paligns || !pfstk || !plocs) abort();
            for (uint32_t i = 0u; i < n_in; ++i) {
                ptys[i]    = fn->params[i + p_skip].type;
                paligns[i] = fn->params[i + p_skip].abi_stack_align;
                pfstk[i]   = fn->params[i + p_skip].abi_force_stack;
            }
            uint64_t in_stack = 0u;
            uint32_t gp_used = 0u, fp_used = 0u;
            plan_call_args(target, ptys, paligns, pfstk, n_in, out_mf->is_variadic, n_in,
                           plocs, &in_stack, &gp_used, &fp_used);
            free(pfstk);
            out_mf->va_fixed_gp          = gp_used;
            out_mf->va_fixed_fp          = fp_used;
            out_mf->va_fixed_stack_bytes = in_stack;

            /* Copy register params first, then load stack params. */
            for (uint32_t i = 0u; i < n_in; ++i) {
                PirValueId pv = fn->params[i + p_skip].val_id;
                if (pv == PIR_INVALID_ID || !plocs[i].is_reg) continue;
                MVReg dst = ctx.val_vreg[pv];
                bool dst_is_fp = (pir_type_rclass(ptys[i]) == MREG_CLASS_FP);
                bool src_is_fp = a64_is_fp_preg(plocs[i].preg);
                uint8_t w = pir_type_vreg_bytes(ptys[i]);
                if (dst_is_fp && !src_is_fp) {
                    emit(&ctx, minst_make_2(MI_A64_FMOV_G2F, w, entry_loc,
                        mop_vreg_def(dst), mop_preg_use(plocs[i].preg)));
                } else {
                    out_mf->vregs.data[dst].hint_preg = plocs[i].preg;
                    emit(&ctx, minst_make_2(MI_COPY, w, entry_loc,
                        mop_vreg_def(dst), mop_preg_use(plocs[i].preg)));
                }
            }
            for (uint32_t i = 0u; i < n_in; ++i) {
                PirValueId pv = fn->params[i + p_skip].val_id;
                if (pv == PIR_INVALID_ID || plocs[i].is_reg) continue;
                MVReg dst = ctx.val_vreg[pv];
                emit(&ctx, minst_make_2(MI_LOAD_INARG, plocs[i].mem_bytes, entry_loc,
                    mop_vreg_def(dst), mop_imm(plocs[i].stack_off)));
            }
            free(ptys);
            free(paligns);
            free(plocs);
        }
    }

    /* Hoist hot large-struct 4KB page bases for pointer parameters into entry block 0. */
    a64_hoist_param_pages(&ctx, &cfg);

    /* Select instructions for every reachable block in RPO order. */
    bool ok = true;
    for (uint32_t ri = 0u; ri < cfg.rpo_len && ok; ++ri) {
        PirBlockId bid = cfg.rpo[ri];
        ctx.cur_mblk    = ctx.pir_to_mblk[bid];
        ctx.cur_pir_blk = bid;
        ctx.last_flags_cmp_id = PIR_INVALID_ID;
        ctx.live_carry_val    = PIR_INVALID_ID;
        ctx.live_carry_is_sub = false;
        a64_page_cache_clear(&ctx);
        const PirBlock *blk = &fn->blocks.data[bid];
        for (uint32_t j = 0u; j < blk->insts.len && ok; ++j) {
            uint32_t start_mblk = ctx.cur_mblk;
            uint32_t m0 = out_mf->blocks.data[start_mblk].insts.len;
            PirValueId prev_carry = ctx.live_carry_val;
            ok = isel_inst(&ctx, blk->insts.data[j], bid);
            if (ok && ctx.live_carry_val != PIR_INVALID_ID && ctx.live_carry_val == prev_carry) {
                if (ctx.cur_mblk != start_mblk) {
                    ctx.live_carry_val = PIR_INVALID_ID;
                } else {
                    const MBlock *mb = &out_mf->blocks.data[start_mblk];
                    for (uint32_t k = m0; k < mb->insts.len; ++k) {
                        if (!a64_minst_preserves_flags(&mb->insts.data[k])) {
                            ctx.live_carry_val = PIR_INVALID_ID;
                            break;
                        }
                    }
                }
            }
        }
    }

    if (ok) {
        a64_pre_ra_peephole(out_mf);
    }

    free(ctx.val_vreg);
    free(ctx.pir_to_mblk);
    free(ctx.val_uses);
    free(ctx.inst_fused);
    free(ctx.carry_skip_cset);
    free(ctx.load_sign_ext);
    free(ctx.load_sign_ext64);
    free(ctx.inst_is_tailcall);
    free(ctx.val_only_low32);
    free(ctx.val_slot_id);
    free(ctx.val_slot_disp);
    pir_cfg_destroy(&cfg);
    return ok;
}

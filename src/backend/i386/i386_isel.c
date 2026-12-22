/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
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
#include "backend/isel_common.h"
#include "lower/lower.h"
#include "opt/opt.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>

#define I386_MAX_LOOP_SR_PTRS 4u

typedef struct {
    PirInstId  ptr_iid;
    PirInstId  mul_iid;
    PirInstId  shl_iid;
    PirOperand base_op;
    bool       has_mul_inv;
    PirOperand inv_op;
    uint8_t    shift;
    MVReg      ptr_vreg;
    MVReg      stride_vreg;
} I386PtrSR;

typedef struct {
    bool       active;
    uint32_t   hdr_blk;
    uint32_t   back_blk;
    bool       exit_on_true;
    uint32_t   iv_param_idx;
    PirValueId iv_val;
    PirInstId  inc_iid;
    PirInstId  trunc_iid;
    PirInstId  ext_iid;
    PirInstId  cmp_iid;
    PirInstId  br_iid;
    bool       countdown;
    PirOperand bound_op;
    MVReg      rem_vreg;
    uint32_t   num_ptrs;
    I386PtrSR  ptrs[I386_MAX_LOOP_SR_PTRS];
} I386LoopSR;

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

    /* O(N) fusion metadata. */
    uint32_t *val_def_inst;
    uint32_t *val_def_blk;
    uint32_t *val_uses;
    uint8_t  *inst_fused;
    uint8_t  *load_signed_ext;

    /* Demand-bits, range, rotr32, test-imm, div+rem pairing, and loop-SR metadata. */
    uint32_t   *val_demanded;
    uint8_t    *val_nonneg;
    uint8_t    *or_rotr_sh;
    PirValueId *or_rotr_src;
    uint8_t    *cmp_is_test_ri;
    PirValueId *cmp_test_x;
    uint32_t   *cmp_test_mask;
    PirInstId  *div_pair_iid;
    I386LoopSR *blk_sr;
    uint8_t    *inst_sr_ptr;

    /* Per-block div-by-0 deduplication. */
    uint32_t   div_chk_blk;
    PirValueId div_chk_val;

    /* Hidden sret pointer vreg (for SysV i386 retbuf(@Struct) -> eax + ret $4). */
    MVReg     sret_ptr_vreg;
} I386ISelCtx;

static uint8_t i386_val_width(PirType ty) {
    if (ty.kind == PIR_TYPE_SCALAR) {
        switch (ty.u.scalar) {
            case PIR_SCALAR_I8:  return 1u;
            case PIR_SCALAR_I16: return 2u;
            case PIR_SCALAR_I32: case PIR_SCALAR_F32: case PIR_SCALAR_PTR:
            case PIR_SCALAR_IPTR: case PIR_SCALAR_F16: case PIR_SCALAR_VALIST: case PIR_SCALAR_VOID:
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

static void emit_mov_ri(I386ISelCtx *c, MVReg dst, uint32_t val, uint32_t loc) {
    MInst m = minst_make_2(MI_X64_MOV_RI, 4u, loc, mop_vreg_def(dst), mop_imm((int64_t)val));
    if (val == 0u) m.aux_id = 1u; /* Safe to emit `xor reg, reg` during ISel (remat forces 0). */
    emit(c, m);
}

static void emit_copy(I386ISelCtx *c, MVReg dst, MVReg src, uint8_t w, uint32_t loc) {
    emit(c, minst_make_2(MI_COPY, w, loc, mop_vreg_def(dst), mop_vreg_use(src)));
}

static void emit_fp_imm(I386ISelCtx *c, MVReg dst, uint64_t bits, uint8_t w, uint32_t loc) {
    emit(c, minst_make_2(MI_RV32_LOAD_IMM_F64, w, loc, mop_vreg_def(dst), mop_imm((int64_t)bits)));
}

static bool i386_is_same_blk_single_use(const I386ISelCtx *c, const PirOperand *op, uint32_t cur_blk) {
    if (op->kind != PIR_OPER_VAL) return false;
    PirValueId v = op->u.val;
    if (v >= c->fn->values.len || c->val_uses[v] != 1u) return false;
    return c->val_def_inst[v] != PIR_INVALID_ID && c->val_def_blk[v] == cur_blk;
}

static bool i386_is_same_blk_load(const I386ISelCtx *c, const PirOperand *op, uint32_t cur_blk) {
    if (op->kind != PIR_OPER_VAL) return false;
    PirValueId v = op->u.val;
    if (v >= c->fn->values.len) return false;
    uint32_t di = c->val_def_inst[v];
    return di != PIR_INVALID_ID && c->val_def_blk[v] == cur_blk &&
           c->fn->insts.data[di].op == PIR_OP_LOAD;
}

static bool i386_should_commute_2addr(const I386ISelCtx *c, const PirOperand *lhs,
                                      const PirOperand *rhs, uint32_t cur_blk) {
    bool l1 = i386_is_same_blk_single_use(c, lhs, cur_blk);
    bool r1 = i386_is_same_blk_single_use(c, rhs, cur_blk);
    if (!l1 && r1) return true;
    if (l1 && r1 && i386_is_same_blk_load(c, lhs, cur_blk) && !i386_is_same_blk_load(c, rhs, cur_blk)) {
        return true;
    }
    return false;
}

static void emit_ext32(I386ISelCtx *c, MVReg dst, MVReg src, uint8_t from_w, bool is_signed, uint32_t loc) {
    if (from_w >= 4u) {
        emit_copy(c, dst, src, 4u, loc);
        return;
    }
    if (from_w == 2u) {
        /* 16-bit subregisters (ax..di) exist on ALL 8 i386 GP regs including esi/edi. */
        MInst ex = minst_make_2(is_signed ? MI_X64_MOVSX : MI_X64_MOVZX, 4u, loc,
            mop_vreg_def(dst), mop_vreg_use(src));
        ex.aux_width = 2u;
        emit(c, ex);
        return;
    }
    emit_copy(c, dst, src, 4u, loc);
    if (!is_signed) {
        emit(c, minst_make_2(MI_X64_AND_RI, 4u, loc, mop_vreg_defuse(dst), mop_imm(0xFF)));
    } else {
        emit(c, minst_make_2(MI_X64_SHL_RI, 4u, loc, mop_vreg_defuse(dst), mop_imm(24)));
        emit(c, minst_make_2(MI_X64_SAR_RI, 4u, loc, mop_vreg_defuse(dst), mop_imm(24)));
    }
}

static bool i386_eval_const_u32(const I386ISelCtx *c, const PirOperand *op, uint32_t *out) {
    if (op->kind == PIR_OPER_IMM_INT) {
        *out = pir_isel_eval_imm_u32(op);
        return true;
    }
    if (op->kind == PIR_OPER_VAL && c->val_def_inst && op->u.val < c->fn->values.len) {
        uint32_t di = c->val_def_inst[op->u.val];
        if (di != PIR_INVALID_ID) {
            const PirInst *d = &c->fn->insts.data[di];
            if (d->op == PIR_OP_CONST && d->operands[0].kind == PIR_OPER_IMM_INT) {
                *out = pir_isel_eval_imm_u32(&d->operands[0]);
                return true;
            }
        }
    }
    return false;
}

static bool i386_is_known_zext(const I386ISelCtx *c, const PirOperand *op, uint8_t w) {
    uint32_t mask = (w == 1u) ? 0xFFu : (w == 2u) ? 0xFFFFu : 0xFFFFFFFFu;
    uint32_t cv = 0u;
    if (i386_eval_const_u32(c, op, &cv)) return cv <= mask;
    if (op->kind != PIR_OPER_VAL || !c->val_def_inst) return false;
    uint32_t di = c->val_def_inst[op->u.val];
    if (di == PIR_INVALID_ID) return false;
    const PirInst *d = &c->fn->insts.data[di];
    if (d->op >= PIR_OP_CMP_EQ && d->op <= PIR_OP_FCMP_UGE) return true;
    if ((d->op == PIR_OP_LOAD || d->op == PIR_OP_ATOMIC_LOAD) &&
        !pir_isel_is_fp_type(d->ty) && i386_val_width(d->ty) <= w &&
        (!c->load_signed_ext || !c->load_signed_ext[di])) {
        return true;
    }
    if (d->op == PIR_OP_ZEXT && i386_val_width(d->operands[0].type) <= w) return true;
    if (d->op == PIR_OP_AND) {
        uint32_t m = 0u;
        if (i386_eval_const_u32(c, &d->operands[1], &m) && m <= mask) return true;
        if (i386_eval_const_u32(c, &d->operands[0], &m) && m <= mask) return true;
    }
    return false;
}

static bool i386_is_known_sext(const I386ISelCtx *c, const PirOperand *op, uint8_t w) {
    if (op->kind != PIR_OPER_VAL || !c->val_def_inst || !c->load_signed_ext) return false;
    uint32_t di = c->val_def_inst[op->u.val];
    if (di == PIR_INVALID_ID) return false;
    const PirInst *d = &c->fn->insts.data[di];
    return d->op == PIR_OP_LOAD && !pir_isel_is_fp_type(d->ty) &&
           i386_val_width(d->ty) == w && c->load_signed_ext[di] != 0u;
}

static bool i386_op_is_nonneg_i32(const I386ISelCtx *c, const PirOperand *op) {
    uint32_t cv = 0u;
    if (i386_eval_const_u32(c, op, &cv)) return cv <= 0x7FFFFFFFu;
    if (op->kind == PIR_OPER_VAL && c->val_nonneg && op->u.val < c->fn->values.len) {
        return c->val_nonneg[op->u.val] != 0u;
    }
    return false;
}

static bool i386_op_fits_uwidth(const I386ISelCtx *c, const PirOperand *op, uint8_t w) {
    if (w >= 4u) return i386_op_is_nonneg_i32(c, op);
    return i386_is_known_zext(c, op, w);
}

static uint32_t i386_ext_imm32(const PirOperand *op, uint8_t w, bool is_signed) {
    uint32_t u = pir_isel_eval_imm_u32(op);
    if (w == 1u) return is_signed ? (uint32_t)(int32_t)(int8_t)u : (u & 0xFFu);
    if (w == 2u) return is_signed ? (uint32_t)(int32_t)(int16_t)u : (u & 0xFFFFu);
    return u;
}

static bool i386_is_int_cmp(PirOpcode op) {
    return op >= PIR_OP_CMP_EQ && op <= PIR_OP_CMP_GE_U;
}

static bool i386_is_fp_cmp(PirOpcode op) {
    return op >= PIR_OP_FCMP_OEQ && op <= PIR_OP_FCMP_UGE;
}

static MCond i386_int_cmp_cc(PirOpcode op) {
    switch ((unsigned)op) {
        case PIR_OP_CMP_EQ:   return MCOND_EQ;
        case PIR_OP_CMP_NE:   return MCOND_NE;
        case PIR_OP_CMP_LT_S: return MCOND_LT;
        case PIR_OP_CMP_LE_S: return MCOND_LE;
        case PIR_OP_CMP_GT_S: return MCOND_GT;
        case PIR_OP_CMP_GE_S: return MCOND_GE;
        case PIR_OP_CMP_LT_U: return MCOND_CC;
        case PIR_OP_CMP_LE_U: return MCOND_LS;
        case PIR_OP_CMP_GT_U: return MCOND_HI;
        default:              return MCOND_CS;
    }
}

static bool i386_def_is_fused(const I386ISelCtx *c, PirValueId vid) {
    if (!c->val_def_inst || !c->inst_fused) return false;
    uint32_t di = c->val_def_inst[vid];
    return di != PIR_INVALID_ID && c->inst_fused[di] != 0u;
}

static bool i386_match_shl_scale(const I386ISelCtx *c, const PirOperand *off_op,
                                 PirValueId *out_idx_val, uint8_t *out_scale_log2,
                                 uint32_t *out_shl_di) {
    if (off_op->kind != PIR_OPER_VAL || !c->val_def_inst) return false;
    PirValueId ov = off_op->u.val;
    uint32_t sdi = c->val_def_inst[ov];
    if (sdi == PIR_INVALID_ID) return false;
    const PirInst *sh = &c->fn->insts.data[sdi];
    if (sh->op != PIR_OP_SHL || i386_val_width(sh->ty) != 4u ||
        (sh->flags & PIR_FLAG_TRAP) != 0u ||
        sh->operands[0].kind != PIR_OPER_VAL ||
        sh->operands[1].kind != PIR_OPER_IMM_INT) {
        return false;
    }
    uint32_t k = pir_isel_eval_imm_u32(&sh->operands[1]);
    if (k < 1u || k > 3u) return false;
    PirValueId iv = sh->operands[0].u.val;
    if (c->alloca_slot[iv] != UINT32_MAX || i386_def_is_fused(c, iv)) return false;
    *out_idx_val    = iv;
    *out_scale_log2 = (uint8_t)k;
    *out_shl_di     = sdi;
    return true;
}

static bool i386_resolve_sib_addr(const I386ISelCtx *c, const PirOperand *ptr_op,
                                  MVReg *out_base, MVReg *out_idx,
                                  uint8_t *out_scale_log2, int64_t *out_disp) {
    if (ptr_op->kind != PIR_OPER_VAL || !c->val_def_inst) return false;
    PirValueId pv = ptr_op->u.val;
    if (c->alloca_slot[pv] != UINT32_MAX) return false;
    uint32_t di = c->val_def_inst[pv];
    if (di == PIR_INVALID_ID) return false;
    if (c->inst_sr_ptr && c->inst_sr_ptr[di] != 0u) return false;
    const PirInst *pa = &c->fn->insts.data[di];
    if (pa->op != PIR_OP_PTR_ADD ||
        pa->operands[0].kind != PIR_OPER_VAL ||
        pa->operands[1].kind != PIR_OPER_VAL) {
        return false;
    }
    PirValueId bvid = pa->operands[0].u.val;
    if (c->alloca_slot[bvid] != UINT32_MAX || i386_def_is_fused(c, bvid)) return false;

    PirValueId idx_val = PIR_INVALID_ID;
    uint8_t sc = 0u;
    uint32_t shl_di = PIR_INVALID_ID;
    if (i386_match_shl_scale(c, &pa->operands[1], &idx_val, &sc, &shl_di)) {
        *out_base       = c->val_vreg[bvid];
        *out_idx        = c->val_vreg[idx_val];
        *out_scale_log2 = sc;
        *out_disp       = 0;
        return true;
    }
    PirValueId ovid = pa->operands[1].u.val;
    if (c->alloca_slot[ovid] != UINT32_MAX || i386_def_is_fused(c, ovid)) return false;
    *out_base       = c->val_vreg[bvid];
    *out_idx        = c->val_vreg[ovid];
    *out_scale_log2 = 0u;
    *out_disp       = 0;
    return true;
}

static bool i386_ptr_stop_sr(PirValueId v, void *user) {
    const I386ISelCtx *c = (const I386ISelCtx *)user;
    if (c->alloca_slot[v] != UINT32_MAX) return true;
    uint32_t di = c->val_def_inst[v];
    return di != PIR_INVALID_ID && c->inst_sr_ptr && c->inst_sr_ptr[di] != 0u;
}

static bool i386_resolve_mem_addr(const I386ISelCtx *c, const PirOperand *ptr_op,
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
    uint32_t di = c->val_def_inst[vid];
    if (di == PIR_INVALID_ID) return false;
    if (c->inst_sr_ptr && c->inst_sr_ptr[di] != 0u && c->blk_sr) {
        uint32_t db = c->val_def_blk[vid];
        if (db < c->fn->blocks.len && c->blk_sr[db].active) {
            uint32_t pi = (uint32_t)c->inst_sr_ptr[di] - 1u;
            *out_base = c->blk_sr[db].ptrs[pi].ptr_vreg;
            *out_disp = 0;
            return true;
        }
    }
    PirIselConstPtrChain chain;
    pir_isel_trace_const_ptr_chain(c->fn, NULL, c->val_def_inst, vid,
                                   INT32_MIN, INT32_MAX, i386_ptr_stop_sr, NULL, (void *)c, &chain);
    if (chain.steps > 0u) {
        PirValueId bvid = chain.base_val;
        if (c->alloca_slot[bvid] != UINT32_MAX) {
            *out_is_slot = true;
            *out_sid = c->alloca_slot[bvid];
            *out_disp = chain.disp;
            return true;
        }
        uint32_t bdi = c->val_def_inst[bvid];
        if (bdi != PIR_INVALID_ID && c->inst_sr_ptr && c->inst_sr_ptr[bdi] != 0u && c->blk_sr) {
            uint32_t db = c->val_def_blk[bvid];
            if (db < c->fn->blocks.len && c->blk_sr[db].active) {
                uint32_t pi = (uint32_t)c->inst_sr_ptr[bdi] - 1u;
                *out_base = c->blk_sr[db].ptrs[pi].ptr_vreg;
                *out_disp = chain.disp;
                return true;
            }
        }
        /* Fold base + const_disp even across multiple uses / blocks (SSA base dominates!). */
        *out_base = c->val_vreg[bvid];
        *out_disp = chain.disp;
        return true;
    }
    return false;
}

static void lookup_symbol_meta(const PirModule *mod, const char *name,
                               bool *out_is_tls, bool *out_is_local, bool *out_is_func) {
    PirSymMeta sm = pir_isel_lookup_sym(mod, name);
    *out_is_tls = sm.is_tls; *out_is_local = sm.is_local; *out_is_func = sm.is_func;
}

static void emit_sym_addr(I386ISelCtx *c, MVReg dst, const char *name, int64_t off, uint32_t loc) {
    bool is_tls = false, is_local = false, is_func = false;
    lookup_symbol_meta(c->mod, name, &is_tls, &is_local, &is_func);
    if (is_tls) {
        emit(c, minst_make_2(MI_X64_TLS_ADDR, 4u, loc,
            mop_vreg_def(dst), mop_sym(name, 0, is_func, true, false)));
    } else {
        emit(c, minst_make_2(MI_X64_SYM_ADDR, 4u, loc,
            mop_vreg_def(dst), mop_sym(name, 0, is_func, false, false)));
    }
    if (off != 0) {
        emit(c, minst_make_2(MI_X64_ADD_RI, 4u, loc, mop_vreg_defuse(dst), mop_imm((int64_t)(int32_t)off)));
    }
}

static MVReg mat_op(I386ISelCtx *c, const PirOperand *op, uint32_t loc) {
    switch (op->kind) {
        case PIR_OPER_VAL:
            return c->val_vreg[op->u.val];
        case PIR_OPER_IMM_INT: {
            MVReg r = new_gp(c);
            emit_mov_ri(c, r, pir_isel_eval_imm_u32(op), loc);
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

static MVReg mat_ext(I386ISelCtx *c, const PirOperand *op, uint8_t w, bool is_signed, uint32_t loc) {
    if (op->kind == PIR_OPER_IMM_INT) {
        MVReg r = new_gp(c);
        emit_mov_ri(c, r, i386_ext_imm32(op, w, is_signed), loc);
        return r;
    }
    MVReg v = mat_op(c, op, loc);
    if (w >= 4u) return v;
    if (!is_signed && i386_is_known_zext(c, op, w)) return v;
    if (is_signed && i386_is_known_sext(c, op, w)) return v;
    MVReg e = new_gp(c);
    emit_ext32(c, e, v, w, is_signed, loc);
    return e;
}

static MCond emit_i386_int_cmp_ex(I386ISelCtx *c, uint32_t cmp_idx, const PirInst *cmp, uint32_t loc) {
    if (cmp_idx != PIR_INVALID_ID && c->cmp_is_test_ri && c->cmp_is_test_ri[cmp_idx]) {
        MVReg xv = c->val_vreg[c->cmp_test_x[cmp_idx]];
        uint32_t mask = c->cmp_test_mask[cmp_idx];
        emit(c, minst_make_2(MI_X64_TEST_RI, 4u, loc,
            mop_vreg_use(xv), mop_imm((int64_t)(int32_t)mask)));
        return i386_int_cmp_cc(cmp->op);
    }
    uint8_t w = i386_val_width(cmp->ty);
    bool is_s = (cmp->op == PIR_OP_CMP_LT_S || cmp->op == PIR_OP_CMP_LE_S ||
                 cmp->op == PIR_OP_CMP_GT_S || cmp->op == PIR_OP_CMP_GE_S);
    MVReg lhs = mat_ext(c, &cmp->operands[0], w, is_s, loc);
    if (cmp->operands[1].kind == PIR_OPER_IMM_INT) {
        uint32_t rv = i386_ext_imm32(&cmp->operands[1], w, is_s);
        if (rv == 0u) {
            emit(c, minst_make_2(MI_X64_TEST_RR, 4u, loc, mop_vreg_use(lhs), mop_vreg_use(lhs)));
        } else {
            emit(c, minst_make_2(MI_X64_CMP_RI, 4u, loc, mop_vreg_use(lhs), mop_imm((int64_t)(int32_t)rv)));
        }
    } else {
        MVReg rhs = mat_ext(c, &cmp->operands[1], w, is_s, loc);
        emit(c, minst_make_2(MI_X64_CMP_RR, 4u, loc, mop_vreg_use(lhs), mop_vreg_use(rhs)));
    }
    return i386_int_cmp_cc(cmp->op);
}

static MCond emit_i386_int_cmp(I386ISelCtx *c, const PirInst *cmp, uint32_t loc) {
    return emit_i386_int_cmp_ex(c, PIR_INVALID_ID, cmp, loc);
}

/* Emit SETCC into fixed eax (al -> movzbl eax, al) and copy to dst vreg. */
static void emit_setcc_to(I386ISelCtx *c, MVReg dst, MCond cc, uint32_t loc) {
    emit(c, minst_make_2(MI_X64_SETCC, 1u, loc, mop_preg_def(X64_RAX), mop_cond(cc)));

    MInst zx = minst_make_2(MI_X64_MOVZX, 4u, loc, mop_preg_def(X64_RAX), mop_preg_use(X64_RAX));
    zx.aux_width = 1u;
    emit(c, zx);

    emit(c, minst_make_2(MI_COPY, 4u, loc, mop_vreg_def(dst), mop_preg_use(X64_RAX)));
}

static void emit_trap_if_cc(I386ISelCtx *c, MCond cc, uint32_t loc) {
    uint32_t trap_mb = mfunc_new_block(c->mf, NULL);
    uint32_t cont_mb = mfunc_new_block(c->mf, NULL);

    emit(c, minst_make_2(MI_X64_JCC, 4u, loc, mop_cond(cc), mop_block(trap_mb)));

    emit(c, minst_make_1(MI_X64_JMP, 4u, loc, mop_block(cont_mb)));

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

    emit(c, minst_make_2(MI_X64_TEST_RR, 4u, loc, mop_vreg_use(cond), mop_vreg_use(cond)));

    emit(c, minst_make_2(MI_X64_JCC, 4u, loc, mop_cond(MCOND_NE), mop_block(t_mb)));

    emit(c, minst_make_1(MI_X64_JMP, 4u, loc, mop_block(f_mb)));

    mfunc_add_edge(c->mf, c->cur_mblk, t_mb);
    mfunc_add_edge(c->mf, c->cur_mblk, f_mb);

    c->cur_mblk = t_mb;
    emit_copy(c, dst, tv, w, loc);
    emit(c, minst_make_1(MI_X64_JMP, 4u, loc, mop_block(m_mb)));
    mfunc_add_edge(c->mf, t_mb, m_mb);

    c->cur_mblk = f_mb;
    emit_copy(c, dst, fv, w, loc);
    emit(c, minst_make_1(MI_X64_JMP, 4u, loc, mop_block(m_mb)));
    mfunc_add_edge(c->mf, f_mb, m_mb);

    c->cur_mblk = m_mb;
}

/* =========================================================================
 * Block-Parameter Parallel Copies
 * ========================================================================= */

static MVReg mat_op_cb(void *ctx, const PirOperand *op, uint32_t loc) {
    return mat_op((I386ISelCtx *)ctx, op, loc);
}

static void i386_emit_sr_preheader_init(I386ISelCtx *c, const I386LoopSR *sr, uint32_t loc) {
    for (uint32_t k = 0u; k < sr->num_ptrs; ++k) {
        const I386PtrSR *ps = &sr->ptrs[k];
        MVReg bv = mat_op(c, &ps->base_op, loc);
        emit_copy(c, ps->ptr_vreg, bv, 4u, loc);
        if (ps->has_mul_inv) {
            MVReg iv = mat_op(c, &ps->inv_op, loc);
            emit_copy(c, ps->stride_vreg, iv, 4u, loc);
            if (ps->shift > 0u) {
                emit(c, minst_make_2(MI_X64_SHL_RI, 4u, loc,
                    mop_vreg_defuse(ps->stride_vreg), mop_imm((int64_t)ps->shift)));
            }
        }
    }
    if (sr->countdown) {
        uint32_t bc = 0u;
        if (i386_eval_const_u32(c, &sr->bound_op, &bc)) {
            emit_mov_ri(c, sr->rem_vreg, bc, loc);
        } else {
            MVReg bv = mat_op(c, &sr->bound_op, loc);
            emit_copy(c, sr->rem_vreg, bv, 4u, loc);
        }
    }
}

static void emit_branch_pcopy(I386ISelCtx *c, const PirBranchTarget *bt, uint32_t loc) {
    const I386LoopSR *sr = (c->blk_sr && bt->target < c->fn->blocks.len && c->blk_sr[bt->target].active)
                           ? &c->blk_sr[bt->target] : NULL;
    if (sr && c->cur_pblk != sr->back_blk) {
        i386_emit_sr_preheader_init(c, sr, loc);
    }
    if (!sr || !sr->countdown) {
        pir_isel_emit_branch_pcopy(c->mf, c->fn, c->cur_mblk, c->val_vreg, bt, loc, mat_op_cb, c);
        return;
    }
    const PirBlock *tb = &c->fn->blocks.data[bt->target];
    uint32_t n = bt->arg_count;
    if (n > tb->params.len) n = tb->params.len;
    if (n == 0u) return;
    MPCopyEntry *ents = (MPCopyEntry *)calloc(n, sizeof(MPCopyEntry));
    if (!ents) abort();
    uint32_t ne = 0u;
    for (uint32_t i = 0u; i < n; ++i) {
        if (i == sr->iv_param_idx) continue;
        PirValueId pv = tb->params.data[i];
        MVReg dst = c->val_vreg[pv];
        bool is_fp = (c->mf->vregs.data[dst].rclass == MREG_CLASS_FP);
        ents[ne].dst        = dst;
        ents[ne].src_is_imm = false;
        ents[ne].src        = mat_op(c, &bt->args[i], loc);
        ents[ne].rclass     = is_fp ? MREG_CLASS_FP : MREG_CLASS_GP;
        ents[ne].byte_size  = c->mf->vregs.data[dst].byte_size;
        ne++;
    }
    if (ne > 0u) {
        uint32_t pid = mfunc_add_pcopy(c->mf, ents, ne);
        MInst pc = minst_make(MI_PCOPY, 4u, loc);
        pc.aux_id = pid;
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
    (void)fixed_n; (void)is_variadic; (void)no_f32_prom;
    uint64_t off = 0u;
    for (uint32_t i = 0u; i < n; ++i) {
        uint64_t sz = 4u;
        if (byval_sz && byval_sz[i] > 0u) {
            sz = (byval_sz[i] + 3u) & ~UINT64_C(3);
            if (sz == 0u) sz = 4u;
        } else if (is_fp[i] && widths[i] == 8u) {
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

    PirCallSigInfo csig;
    pir_isel_collect_call_sig(c->mod, inst, &csig);
    PirCabiRetInfo cabi_ret        = csig.cabi_ret;
    uint32_t fixed_n               = csig.fixed_count;
    bool is_variadic               = csig.is_variadic;
    PirType ret_ty                 = csig.ret_type;
    const PirParamDecl *cal_params = csig.params;
    uint32_t cal_param_cnt         = csig.param_count;

    bool is_sret_pop4 = (cabi_ret.kind == PIR_CABI_RET_SRET_RAX);
    uint32_t nargs = (inst->operand_count > 1u) ? (inst->operand_count - 1u) : 0u;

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
        const PirOperand *aop = &inst->operands[1u + i];
        widths[i]   = i386_val_width(aop->type);
        is_fp[i]    = pir_isel_is_fp_type(aop->type);
        if (cal_params && i < cal_param_cnt && cal_params[i].abi_byval_size > 0u) {
            byval_sz[i] = cal_params[i].abi_byval_size;
        }
        if (aop->call_byval_size > 0u) {
            byval_sz[i] = aop->call_byval_size;
        }
        no_f32p[i]  = false;
        arg_vregs[i] = mat_op(c, aop, loc);
    }

    c->mf->has_calls = true;
    uint64_t out_bytes = i386_plan_stack_args(nargs, fixed_n, is_variadic,
                                              widths, is_fp, byval_sz, no_f32p, arg_off, NULL);
    /* Ensure at least 16B outgoing area if sret_pop4 so sub/add esp stay aligned. */
    if (is_sret_pop4 && out_bytes < 16u) out_bytes = 16u;
    if (out_bytes > c->mf->max_out_args_bytes) c->mf->max_out_args_bytes = out_bytes;

    if (out_bytes > 0u) {
        emit(c, minst_make_1(MI_CALL_ADJ_DOWN, 4u, loc, mop_imm((int64_t)out_bytes)));
    }

    for (uint32_t i = 0u; i < nargs; ++i) {
        if (byval_sz[i] > 0u) {
            MInst cp = minst_make_2(MI_COPY_OUTARG_MEM, 4u, loc,
                mop_vreg_use(arg_vregs[i]), mop_imm(arg_off[i]));
            cp.aux_id   = (uint32_t)byval_sz[i];
            emit(c, cp);
        } else if (is_fp[i]) {
            emit(c, minst_make_2(MI_STORE_OUTARG, widths[i], loc,
                mop_vreg_use(arg_vregs[i]), mop_imm(arg_off[i])));
        } else {
            MVReg val = arg_vregs[i];
            if (widths[i] < 4u) {
                uint32_t pattr = (cal_params && i < cal_param_cnt) ? cal_params[i].attrs : 0u;
                bool is_s = ((pattr & PIR_PATTR_SIGNEXT) != 0u);
                if (is_s || (pattr & PIR_PATTR_ZEROEXT) != 0u) {
                    MVReg ext = new_gp(c);
                    emit_ext32(c, ext, val, widths[i], is_s, loc);
                    val = ext;
                }
            }
            emit(c, minst_make_2(MI_STORE_OUTARG, 4u, loc, mop_vreg_use(val), mop_imm(arg_off[i])));
        }
    }

    uint32_t rc = pir_inst_result_count(inst);
    uint32_t fp_ret_w = (rc == 1u && pir_isel_is_fp_type(ret_ty)) ? (uint32_t)i386_val_width(ret_ty) : 0u;
    uint32_t call_aux = (is_sret_pop4 ? 4u : 0u) | (fp_ret_w << 8u);

    if (is_ind) {
        MInst ci = minst_make_1(MI_X64_CALL_IND, 4u, loc, mop_vreg_use(ind_target));
        ci.is_call  = true;
        ci.aux_id   = call_aux;
        emit(c, ci);
    } else {
        MInst cl = minst_make_1(MI_X64_CALL, 4u, loc,
            mop_sym(inst->operands[0].u.sym.name, 0, true, false, false));
        cl.is_call  = true;
        cl.aux_id   = call_aux;
        emit(c, cl);
    }

    if (out_bytes > 0u) {
        emit(c, minst_make_1(MI_CALL_ADJ_UP, 4u, loc, mop_imm((int64_t)out_bytes)));
    }

    if (rc >= 2u) {
        /* Multi-value GP return in eax (index 0) and edx (index 1) (e.g. i64 -> (i32, i32)). */
        static const MPReg RET_GP[2] = { X64_RAX, X64_RDX };
        for (uint32_t k = 0u; k < rc && k < 2u; ++k) {
            PirValueId rvid = pir_inst_result(inst, k);
            if (rvid == PIR_INVALID_ID) continue;
            MVReg dst = c->val_vreg[rvid];
            if (c->mf->vregs.data[dst].hint_preg == MREG_NONE) {
                c->mf->vregs.data[dst].hint_preg = RET_GP[k];
            }
            emit(c, minst_make_2(MI_COPY, 4u, loc, mop_vreg_def(dst), mop_preg_use(RET_GP[k])));
        }
    } else if (inst->results[0] != PIR_INVALID_ID) {
        MVReg dst = c->val_vreg[inst->results[0]];
        if (pir_isel_is_fp_type(ret_ty)) {
            /* i386_asm.c pops x87 st(0) into xmm0 right after call. */
            MInst cp = minst_make_2(MI_COPY, i386_val_width(ret_ty), loc,
                mop_vreg_def(dst), mop_preg_use(X64_XMM(0u)));
            emit(c, cp);
        } else {
            emit(c, minst_make_2(MI_COPY, 4u, loc, mop_vreg_def(dst), mop_preg_use(X64_RAX)));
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
    PirFptoiMode mode = pir_isel_fptoi_mode(inst->flags);

    if (mode == PIR_FPTOI_UNSAFE) {
        emit(c, minst_make_2(fw == 4u ? MI_X64_CVTTSS2SI : MI_X64_CVTTSD2SI, 4u, loc,
            mop_vreg_def(dst), mop_vreg_use(src)));
        return;
    }

    /* Promote f32 -> f64 so boundary constants (-128..127, -32768..32767, -2^31..2^31) are exact. */
    MVReg fd = src;
    if (fw == 4u) {
        fd = new_fp(c, 8u);
        emit(c, minst_make_2(MI_X64_CVTSS2SD, 8u, loc, mop_vreg_def(fd), mop_vreg_use(src)));
    }

    PirFptoiBounds b = pir_isel_fptoi_bounds(true, dw);
    uint64_t lo_bits = b.lo_f64_bits;
    uint64_t hi_bits = b.hi_f64_bits;
    uint32_t lo_val  = (uint32_t)b.sat_min;
    uint32_t hi_val  = (uint32_t)b.sat_max;

    if (mode == PIR_FPTOI_TRAP) {
        MVReg vlo = new_fp(c, 8u); emit_fp_imm(c, vlo, lo_bits, 8u, loc);
        emit(c, minst_make_2(MI_X64_UCOMISD, 8u, loc, mop_vreg_use(fd), mop_vreg_use(vlo)));
        emit_trap_if_cc(c, MCOND_LS, loc); /* CF=1 or ZF=1 (NaN or <= lo_excl) */

        MVReg vhi = new_fp(c, 8u); emit_fp_imm(c, vhi, hi_bits, 8u, loc);
        emit(c, minst_make_2(MI_X64_UCOMISD, 8u, loc, mop_vreg_use(fd), mop_vreg_use(vhi)));
        emit_trap_if_cc(c, MCOND_CS, loc); /* CF=0 (ordered and >= hi_excl) */

        emit(c, minst_make_2(MI_X64_CVTTSD2SI, 4u, loc, mop_vreg_def(dst), mop_vreg_use(fd)));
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

    emit(c, minst_make_2(MI_X64_UCOMISD, 8u, loc, mop_vreg_use(fd), mop_vreg_use(fd)));
    emit(c, minst_make_2(MI_X64_JCC, 4u, loc, mop_cond(MCOND_P), mop_block(b_nan)));
    emit(c, minst_make_1(MI_X64_JMP, 4u, loc, mop_block(b_chk)));
    mfunc_add_edge(c->mf, c->cur_mblk, b_nan);
    mfunc_add_edge(c->mf, c->cur_mblk, b_chk);

    c->cur_mblk = b_nan;
    emit_mov_ri(c, dst, 0u, loc);
    MInst jn1 = minst_make(MI_X64_JMP, 4u, loc); jn1.op_count = 1u; jn1.ops[0] = mop_block(b_end);
    emit(c, jn1);
    mfunc_add_edge(c->mf, b_nan, b_end);

    c->cur_mblk = b_chk;
    MVReg vlo = new_fp(c, 8u); emit_fp_imm(c, vlo, lo_bits, 8u, loc);
    emit(c, minst_make_2(MI_X64_UCOMISD, 8u, loc, mop_vreg_use(fd), mop_vreg_use(vlo)));
    emit(c, minst_make_2(MI_X64_JCC, 4u, loc, mop_cond(MCOND_LS), mop_block(b_lo)));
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
    emit(c, minst_make_2(MI_X64_UCOMISD, 8u, loc, mop_vreg_use(fd), mop_vreg_use(vhi)));
    emit(c, minst_make_2(MI_X64_JCC, 4u, loc, mop_cond(MCOND_CS), mop_block(b_hi)));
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
    emit(c, minst_make_2(MI_X64_CVTTSD2SI, 4u, loc, mop_vreg_def(dst), mop_vreg_use(fd)));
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
    PirFptoiMode mode = pir_isel_fptoi_mode(inst->flags);

    MVReg fd = src;
    if (fw == 4u) {
        fd = new_fp(c, 8u);
        emit(c, minst_make_2(MI_X64_CVTSS2SD, 8u, loc, mop_vreg_def(fd), mop_vreg_use(src)));
    }

    PirFptoiBounds b = pir_isel_fptoi_bounds(false, dw);
    uint64_t lo_bits  = b.lo_f64_bits;
    uint64_t hi_bits  = b.hi_f64_bits;
    uint64_t mid_bits = UINT64_C(0x41E0000000000000); /* 2147483648.0 */
    uint32_t hi_max   = (uint32_t)b.sat_max;

    if (mode == PIR_FPTOI_TRAP) {
        MVReg vlo = new_fp(c, 8u); emit_fp_imm(c, vlo, lo_bits, 8u, loc);
        emit(c, minst_make_2(MI_X64_UCOMISD, 8u, loc, mop_vreg_use(fd), mop_vreg_use(vlo)));
        emit_trap_if_cc(c, MCOND_LS, loc);

        MVReg vhi = new_fp(c, 8u); emit_fp_imm(c, vhi, hi_bits, 8u, loc);
        emit(c, minst_make_2(MI_X64_UCOMISD, 8u, loc, mop_vreg_use(fd), mop_vreg_use(vhi)));
        emit_trap_if_cc(c, MCOND_CS, loc);
    }

    uint32_t b_end = mfunc_new_block(c->mf, NULL);

    if (mode == PIR_FPTOI_SAT) {
        uint32_t b_zero   = mfunc_new_block(c->mf, NULL);
        uint32_t b_chk_hi = mfunc_new_block(c->mf, NULL);
        uint32_t b_max    = mfunc_new_block(c->mf, NULL);
        uint32_t b_conv   = mfunc_new_block(c->mf, NULL);
        MVReg vlo = new_fp(c, 8u); emit_fp_imm(c, vlo, lo_bits, 8u, loc);
        emit(c, minst_make_2(MI_X64_UCOMISD, 8u, loc, mop_vreg_use(fd), mop_vreg_use(vlo)));
        emit(c, minst_make_2(MI_X64_JCC, 4u, loc, mop_cond(MCOND_LS), mop_block(b_zero)));
        MInst j1 = minst_make(MI_X64_JMP, 4u, loc); j1.op_count = 1u; j1.ops[0] = mop_block(b_chk_hi);
        emit(c, j1);
        mfunc_add_edge(c->mf, c->cur_mblk, b_zero);
        mfunc_add_edge(c->mf, c->cur_mblk, b_chk_hi);

        c->cur_mblk = b_chk_hi;
        MVReg vhi = new_fp(c, 8u); emit_fp_imm(c, vhi, hi_bits, 8u, loc);
        emit(c, minst_make_2(MI_X64_UCOMISD, 8u, loc, mop_vreg_use(fd), mop_vreg_use(vhi)));
        emit(c, minst_make_2(MI_X64_JCC, 4u, loc, mop_cond(MCOND_CS), mop_block(b_max)));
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
        emit(c, minst_make_2(MI_X64_CVTTSD2SI, 4u, loc, mop_vreg_def(dst), mop_vreg_use(fd)));
        MInst je = minst_make(MI_X64_JMP, 4u, loc); je.op_count = 1u; je.ops[0] = mop_block(b_end);
        emit(c, je);
        mfunc_add_edge(c->mf, c->cur_mblk, b_end);
    } else {
        uint32_t b_hi31 = mfunc_new_block(c->mf, NULL);
        uint32_t b_lo31 = mfunc_new_block(c->mf, NULL);
        MVReg vmid = new_fp(c, 8u); emit_fp_imm(c, vmid, mid_bits, 8u, loc);
        emit(c, minst_make_2(MI_X64_UCOMISD, 8u, loc, mop_vreg_use(fd), mop_vreg_use(vmid)));
        emit(c, minst_make_2(MI_X64_JCC, 4u, loc, mop_cond(MCOND_CS), mop_block(b_hi31)));
        MInst jlt = minst_make(MI_X64_JMP, 4u, loc); jlt.op_count = 1u; jlt.ops[0] = mop_block(b_lo31);
        emit(c, jlt);
        mfunc_add_edge(c->mf, c->cur_mblk, b_hi31);
        mfunc_add_edge(c->mf, c->cur_mblk, b_lo31);

        c->cur_mblk = b_lo31;
        emit(c, minst_make_2(MI_X64_CVTTSD2SI, 4u, loc, mop_vreg_def(dst), mop_vreg_use(fd)));
        MInst je0 = minst_make(MI_X64_JMP, 4u, loc); je0.op_count = 1u; je0.ops[0] = mop_block(b_end);
        emit(c, je0);
        mfunc_add_edge(c->mf, b_lo31, b_end);

        c->cur_mblk = b_hi31;
        MVReg fsub = new_fp(c, 8u);
        emit_copy(c, fsub, fd, 8u, loc);
        emit(c, minst_make_2(MI_X64_SUBSD, 8u, loc, mop_vreg_defuse(fsub), mop_vreg_use(vmid)));
        emit(c, minst_make_2(MI_X64_CVTTSD2SI, 4u, loc, mop_vreg_def(dst), mop_vreg_use(fsub)));
        emit(c, minst_make_2(MI_X64_XOR_RI, 4u, loc,
            mop_vreg_defuse(dst), mop_imm((int64_t)(int32_t)0x80000000u)));
        MInst je1 = minst_make(MI_X64_JMP, 4u, loc); je1.op_count = 1u; je1.ops[0] = mop_block(b_end);
        emit(c, je1);
        mfunc_add_edge(c->mf, b_hi31, b_end);
    }

    c->cur_mblk = b_end;
}

/* =========================================================================
 * Instruction Selection Switch
 * ========================================================================= */

static void select_inst(I386ISelCtx *c, uint32_t cur_blk, uint32_t inst_idx, const PirInst *inst) {
    uint32_t loc = inst->loc_idx;
    if (c->inst_fused && c->inst_fused[inst_idx]) return;

    switch (inst->op) {
        case PIR_OP_CONST: {
            MVReg dst = c->val_vreg[inst->results[0]];
            if (inst->operands[0].kind == PIR_OPER_SYM) {
                emit_sym_addr(c, dst, inst->operands[0].u.sym.name,
                              inst->operands[0].u.sym.offset, loc);
            } else if (pir_isel_is_fp_type(inst->ty)) {
                emit_fp_imm(c, dst, inst->operands[0].u.imm_float.bits, i386_val_width(inst->ty), loc);
            } else {
                emit_mov_ri(c, dst, pir_isel_eval_imm_u32(&inst->operands[0]), loc);
            }
            return;
        }

        case PIR_OP_COPY: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg src = mat_op(c, &inst->operands[0], loc);
            uint8_t cw = pir_isel_is_fp_type(inst->ty) ? i386_val_width(inst->ty) : 4u;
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
            uint32_t sid = c->alloca_slot[inst->results[0]];
            emit(c, minst_make_2(MI_FRAME_ADDR, 4u, loc, mop_vreg_def(dst), mop_slot(sid)));
            return;
        }

        case PIR_OP_ALLOCA_DYN: {
            c->mf->has_alloca_dyn = true;
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg sz  = mat_op(c, &inst->operands[0], loc);
            uint32_t al = (inst->align > 16u) ? inst->align : 16u;
            MVReg adj = new_gp(c);
            emit_copy(c, adj, sz, 4u, loc);
            emit(c, minst_make_2(MI_X64_ADD_RI, 4u, loc, mop_vreg_defuse(adj), mop_imm((int64_t)(al - 1u))));
            emit(c, minst_make_2(MI_X64_AND_RI, 4u, loc, mop_vreg_defuse(adj), mop_imm(-(int64_t)al)));

            MVReg spv = new_gp(c);
            MInst r1 = minst_make(MI_X64_MOV_RSP, 4u, loc);
            r1.aux_id = 0u; /* dst = esp */
            r1.op_count = 1u; r1.ops[0] = mop_vreg_def(spv);
            emit(c, r1);

            emit(c, minst_make_2(MI_X64_SUB_RR, 4u, loc, mop_vreg_defuse(spv), mop_vreg_use(adj)));

            if (al > 16u) {
                emit(c, minst_make_2(MI_X64_AND_RI, 4u, loc, mop_vreg_defuse(spv), mop_imm(-(int64_t)al)));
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
            MInst r1 = minst_make_1(MI_X64_MOV_RSP, 4u, loc, mop_vreg_def(dst));
            r1.aux_id = 0u;
            emit(c, r1);
            return;
        }

        case PIR_OP_STACKRESTORE: {
            c->mf->has_alloca_dyn = true;
            MVReg src = mat_op(c, &inst->operands[0], loc);
            MInst w1 = minst_make_1(MI_X64_MOV_RSP, 4u, loc, mop_vreg_use(src));
            w1.aux_id = 1u;
            emit(c, w1);
            return;
        }

        case PIR_OP_PTR_ADD: {
            MVReg dst = c->val_vreg[inst->results[0]];
            if (c->inst_sr_ptr && c->inst_sr_ptr[inst_idx] != 0u && c->blk_sr &&
                c->blk_sr[cur_blk].active) {
                uint32_t pi = (uint32_t)c->inst_sr_ptr[inst_idx] - 1u;
                emit_copy(c, dst, c->blk_sr[cur_blk].ptrs[pi].ptr_vreg, 4u, loc);
                return;
            }
            MVReg base = mat_op(c, &inst->operands[0], loc);
            if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                int32_t off = (int32_t)pir_isel_eval_imm_u32(&inst->operands[1]);
                if (off == 0) {
                    emit_copy(c, dst, base, 4u, loc);
                } else {
                    emit(c, minst_make_3(MI_X64_LEA, 4u, loc,
                        mop_vreg_def(dst), mop_vreg_use(base), mop_imm((int64_t)off)));
                }
            } else {
                PirValueId idx_val = PIR_INVALID_ID;
                uint8_t sc = 0u;
                uint32_t shl_di = PIR_INVALID_ID;
                if (i386_match_shl_scale(c, &inst->operands[1], &idx_val, &sc, &shl_di)) {
                    MInst lea = minst_make_4(MI_X64_LEA_IDX, 4u, loc,
                        mop_vreg_def(dst), mop_vreg_use(base),
                        mop_vreg_use(c->val_vreg[idx_val]), mop_imm(0));
                    lea.aux_width = sc;
                    emit(c, lea);
                } else {
                    MVReg idx = mat_op(c, &inst->operands[1], loc);
                    MInst lea = minst_make_4(MI_X64_LEA_IDX, 4u, loc,
                        mop_vreg_def(dst), mop_vreg_use(base), mop_vreg_use(idx), mop_imm(0));
                    lea.aux_width = 0u;
                    emit(c, lea);
                }
            }
            return;
        }

        case PIR_OP_LOAD:
        case PIR_OP_ATOMIC_LOAD: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t w = i386_val_width(inst->ty);
            bool is_fp = pir_isel_is_fp_type(inst->ty);
            bool is_sext = (!is_fp && c->load_signed_ext && c->load_signed_ext[inst_idx]);
            bool is_slot = false;
            uint32_t sid = UINT32_MAX;
            MVReg base = MVREG_NONE;
            int64_t disp = 0;
            if (inst->op == PIR_OP_LOAD &&
                i386_resolve_mem_addr(c, &inst->operands[0], cur_blk, &is_slot, &sid, &base, &disp)) {
                if (is_slot) {
                    MInst ld = minst_make_3(MI_LOAD_SLOT, w, loc,
                        mop_vreg_def(dst), mop_slot(sid), mop_imm(disp));
                    ld.is_signed = is_sext;
                    emit(c, ld);
                    return;
                }
                MInst ld = minst_make_3(is_fp ? MI_X64_MOVX_RM : MI_X64_MOV_RM, w, loc,
                    mop_vreg_def(dst), mop_vreg_use(base), mop_imm(disp));
                ld.is_signed = is_sext;
                emit(c, ld);
                return;
            }
            MVReg sib_idx = MVREG_NONE;
            uint8_t sib_sc = 0u;
            if (inst->op == PIR_OP_LOAD &&
                i386_resolve_sib_addr(c, &inst->operands[0], &base, &sib_idx, &sib_sc, &disp)) {
                MInst ld = minst_make_4(is_fp ? MI_X64_MOVX_RM_IDX : MI_X64_MOV_RM_IDX, w, loc,
                    mop_vreg_def(dst), mop_vreg_use(base), mop_vreg_use(sib_idx), mop_imm(disp));
                ld.aux_width = sib_sc;
                ld.is_signed = is_sext;
                emit(c, ld);
                return;
            }
            MVReg ptr = mat_op(c, &inst->operands[0], loc);
            MInst ld = minst_make_3(is_fp ? MI_X64_MOVX_RM : MI_X64_MOV_RM, w, loc,
                mop_vreg_def(dst), mop_vreg_use(ptr), mop_imm(0));
            ld.is_signed = is_sext;
            emit(c, ld);
            if (inst->op == PIR_OP_ATOMIC_LOAD && inst->order == PIR_ORDER_SEQ_CST) {
                emit(c, minst_make(MI_X64_MFENCE, 4u, loc));
            }
            return;
        }

        case PIR_OP_STORE:
        case PIR_OP_ATOMIC_STORE: {
            uint8_t w = i386_val_width(inst->ty);
            bool is_fp = pir_isel_is_fp_type(inst->ty);
            bool imm_val = (!is_fp && inst->operands[0].kind == PIR_OPER_IMM_INT);
            int64_t imm32 = imm_val ? (int64_t)(int32_t)pir_isel_eval_imm_u32(&inst->operands[0]) : 0;
            bool is_slot = false;
            uint32_t sid = UINT32_MAX;
            MVReg base = MVREG_NONE;
            int64_t disp = 0;
            if (inst->op == PIR_OP_STORE &&
                i386_resolve_mem_addr(c, &inst->operands[1], cur_blk, &is_slot, &sid, &base, &disp)) {
                if (is_slot) {
                    if (imm_val) {
                        emit(c, minst_make_3(MI_STORE_SLOT, w, loc,
                            mop_imm(imm32), mop_slot(sid), mop_imm(disp)));
                    } else {
                        MVReg val = mat_op(c, &inst->operands[0], loc);
                        emit(c, minst_make_3(MI_STORE_SLOT, w, loc,
                            mop_vreg_use(val), mop_slot(sid), mop_imm(disp)));
                    }
                    return;
                }
                if (imm_val) {
                    emit(c, minst_make_3(MI_X64_MOV_MI, w, loc,
                        mop_imm(imm32), mop_vreg_use(base), mop_imm(disp)));
                } else {
                    MVReg val = mat_op(c, &inst->operands[0], loc);
                    emit(c, minst_make_3(is_fp ? MI_X64_MOVX_MR : MI_X64_MOV_MR, w, loc,
                        mop_vreg_use(val), mop_vreg_use(base), mop_imm(disp)));
                }
                return;
            }
            MVReg sib_idx = MVREG_NONE;
            uint8_t sib_sc = 0u;
            if (inst->op == PIR_OP_STORE && (is_fp || imm_val) &&
                i386_resolve_sib_addr(c, &inst->operands[1], &base, &sib_idx, &sib_sc, &disp)) {
                if (imm_val) {
                    MInst st = minst_make_4(MI_X64_MOV_MI_IDX, w, loc,
                        mop_imm(imm32), mop_vreg_use(base), mop_vreg_use(sib_idx), mop_imm(disp));
                    st.aux_width = sib_sc;
                    emit(c, st);
                } else {
                    MVReg val = mat_op(c, &inst->operands[0], loc);
                    MInst st = minst_make_4(MI_X64_MOVX_MR_IDX, w, loc,
                        mop_vreg_use(val), mop_vreg_use(base), mop_vreg_use(sib_idx), mop_imm(disp));
                    st.aux_width = sib_sc;
                    emit(c, st);
                }
                return;
            }
            MVReg ptr = mat_op(c, &inst->operands[1], loc);
            if (imm_val) {
                emit(c, minst_make_3(MI_X64_MOV_MI, w, loc,
                    mop_imm(imm32), mop_vreg_use(ptr), mop_imm(0)));
            } else {
                MVReg val = mat_op(c, &inst->operands[0], loc);
                emit(c, minst_make_3(is_fp ? MI_X64_MOVX_MR : MI_X64_MOV_MR, w, loc,
                    mop_vreg_use(val), mop_vreg_use(ptr), mop_imm(0)));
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

            MInst rmw = minst_make_3(MI_X64_ATOMIC_RMW, w, loc,
                mop_vreg_def_ec(p_dst), mop_vreg_use(p_ptr), mop_vreg_use(p_val));
            rmw.aux_id   = (uint32_t)inst->rmw_op;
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

            emit(c, minst_make_4(MI_X64_ATOMIC_CAS, w, loc,
                mop_vreg_defuse(p_old), mop_vreg_def_ec(p_ok), mop_vreg_use(p_ptr), mop_vreg_use(p_des)));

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

            if (!trap_s && !trap_u) {
                if (inst->op == PIR_OP_SUB && inst->operands[0].kind == PIR_OPER_IMM_INT &&
                    pir_isel_eval_imm_u32(&inst->operands[0]) == 0u) {
                    MVReg rhs = mat_op(c, &inst->operands[1], loc);
                    emit_copy(c, dst, rhs, 4u, loc);
                    emit(c, minst_make_1(MI_X64_NEG, 4u, loc, mop_vreg_defuse(dst)));
                    return;
                }
                if (inst->op == PIR_OP_MUL) {
                    uint32_t cv = 0u;
                    const PirOperand *rop = NULL;
                    if (i386_eval_const_u32(c, &inst->operands[1], &cv)) rop = &inst->operands[0];
                    else if (i386_eval_const_u32(c, &inst->operands[0], &cv)) rop = &inst->operands[1];
                    if (rop) {
                        if (cv == 0u) { emit_mov_ri(c, dst, 0u, loc); return; }
                        MVReg v = mat_op(c, rop, loc);
                        if (cv == 1u) { emit_copy(c, dst, v, 4u, loc); return; }
                        if (cv == 0xFFFFFFFFu) {
                            emit_copy(c, dst, v, 4u, loc);
                            emit(c, minst_make_1(MI_X64_NEG, 4u, loc, mop_vreg_defuse(dst)));
                            return;
                        }
                        if ((cv & (cv - 1u)) == 0u) {
                            uint32_t sh = 0u;
                            while ((cv >> sh) > 1u) sh++;
                            emit_copy(c, dst, v, 4u, loc);
                            emit(c, minst_make_2(MI_X64_SHL_RI, 4u, loc,
                                mop_vreg_defuse(dst), mop_imm((int64_t)sh)));
                            return;
                        }
                        if (cv == 3u || cv == 5u || cv == 9u) {
                            MInst lea = minst_make_3(MI_X64_LEA, 4u, loc,
                                mop_vreg_def(dst), mop_vreg_use(v), mop_imm(0));
                            lea.aux_id = cv; /* 3=[r+r*2], 5=[r+r*4], 9=[r+r*8] */
                            emit(c, lea);
                            return;
                        }
                        if (cv == 6u || cv == 10u) {
                            MInst lea = minst_make_3(MI_X64_LEA, 4u, loc,
                                mop_vreg_def(dst), mop_vreg_use(v), mop_imm(0));
                            lea.aux_id = (cv == 6u) ? 3u : 5u;
                            emit(c, lea);
                            emit(c, minst_make_2(MI_X64_SHL_RI, 4u, loc,
                                mop_vreg_defuse(dst), mop_imm(1)));
                            return;
                        }
                        if (cv == 7u) {
                            emit_copy(c, dst, v, 4u, loc);
                            emit(c, minst_make_2(MI_X64_SHL_RI, 4u, loc,
                                mop_vreg_defuse(dst), mop_imm(3)));
                            emit(c, minst_make_2(MI_X64_SUB_RR, 4u, loc,
                                mop_vreg_defuse(dst), mop_vreg_use(v)));
                            return;
                        }
                    }
                }
                if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                    int32_t imm = (int32_t)pir_isel_eval_imm_u32(&inst->operands[1]);
                    if (inst->op == PIR_OP_ADD || inst->op == PIR_OP_SUB) {
                        int32_t adj = (inst->op == PIR_OP_ADD) ? imm : (int32_t)(0u - (uint32_t)imm);
                        /* Post-increment cancellation: (x + c1) + c2 -> x when (c1 + c2) == 0 (mod w). */
                        if (inst->operands[0].kind == PIR_OPER_VAL && c->val_def_inst) {
                            PirValueId lv = inst->operands[0].u.val;
                            uint32_t di = (lv < c->fn->values.len) ? c->val_def_inst[lv] : PIR_INVALID_ID;
                            while (di != PIR_INVALID_ID && c->fn->insts.data[di].op == PIR_OP_TRUNC &&
                                   c->fn->insts.data[di].operands[0].kind == PIR_OPER_VAL) {
                                lv = c->fn->insts.data[di].operands[0].u.val;
                                di = (lv < c->fn->values.len) ? c->val_def_inst[lv] : PIR_INVALID_ID;
                            }
                            if (di != PIR_INVALID_ID) {
                                const PirInst *d = &c->fn->insts.data[di];
                                if ((d->op == PIR_OP_ADD || d->op == PIR_OP_SUB) &&
                                    (d->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) == 0u &&
                                    d->operands[0].kind == PIR_OPER_VAL &&
                                    d->operands[1].kind == PIR_OPER_IMM_INT) {
                                    int32_t imm1 = (int32_t)pir_isel_eval_imm_u32(&d->operands[1]);
                                    int32_t adj1 = (d->op == PIR_OP_ADD) ? imm1 : (int32_t)(0u - (uint32_t)imm1);
                                    uint32_t sum = (uint32_t)adj1 + (uint32_t)adj;
                                    uint32_t wmask = (w == 1u) ? 0xFFu : (w == 2u) ? 0xFFFFu : 0xFFFFFFFFu;
                                    if ((sum & wmask) == 0u) {
                                        MVReg orig = mat_op(c, &d->operands[0], loc);
                                        emit_copy(c, dst, orig, 4u, loc);
                                        return;
                                    }
                                }
                            }
                        }
                    }
                    MVReg lhs = mat_op(c, &inst->operands[0], loc);
                    if (inst->op == PIR_OP_ADD) {
                        if (imm == 0) {
                            emit_copy(c, dst, lhs, 4u, loc);
                        } else {
                            /* 3-address LEA avoids an extra reg-reg copy on 4-GP i386! */
                            emit(c, minst_make_3(MI_X64_LEA, 4u, loc,
                                mop_vreg_def(dst), mop_vreg_use(lhs), mop_imm((int64_t)imm)));
                        }
                        return;
                    }
                    if (inst->op == PIR_OP_SUB) {
                        if (imm == 0) {
                            emit_copy(c, dst, lhs, 4u, loc);
                        } else if (imm != INT32_MIN) {
                            emit(c, minst_make_3(MI_X64_LEA, 4u, loc,
                                mop_vreg_def(dst), mop_vreg_use(lhs), mop_imm(-(int64_t)imm)));
                        } else {
                            emit_copy(c, dst, lhs, 4u, loc);
                            emit(c, minst_make_2(MI_X64_SUB_RI, 4u, loc,
                                mop_vreg_defuse(dst), mop_imm((int64_t)imm)));
                        }
                        return;
                    }
                    /* PIR_OP_MUL with immediate -> 3-address IMUL_RRI. */
                    emit(c, minst_make_3(MI_X64_IMUL_RRI, 4u, loc,
                        mop_vreg_def(dst), mop_vreg_use(lhs), mop_imm((int64_t)imm)));
                    return;
                }
            }

            MVReg lhs   = (trap_s || trap_u) ? mat_ext(c, &inst->operands[0], w, is_s, loc)
                                             : mat_op(c, &inst->operands[0], loc);
            MVReg rhs   = (trap_s || trap_u) ? mat_ext(c, &inst->operands[1], w, is_s, loc)
                                             : mat_op(c, &inst->operands[1], loc);

            if (inst->op == PIR_OP_MUL && trap_u && w == 4u) {
                /* 32x32 unsigned mul overflow iff edx != 0. */
                emit(c, minst_make_2(MI_COPY, 4u, loc, mop_preg_def(X64_RAX), mop_vreg_use(lhs)));
                emit(c, minst_make_3(MI_X64_MUL_1, 4u, loc,
                    mop_preg_defuse(X64_RAX), mop_preg_def(X64_RDX), mop_vreg_use(rhs)));
                emit_trap_if_cc(c, MCOND_VS, loc); /* OF=CF=1 iff edx != 0 */
                emit(c, minst_make_2(MI_COPY, 4u, loc, mop_vreg_def(dst), mop_preg_use(X64_RAX)));
                return;
            }

            MOpcode op = (inst->op == PIR_OP_ADD) ? MI_X64_ADD_RR
                       : (inst->op == PIR_OP_SUB) ? MI_X64_SUB_RR : MI_X64_IMUL_RR;
            if ((inst->op == PIR_OP_ADD || inst->op == PIR_OP_MUL) && !trap_s && !trap_u &&
                i386_should_commute_2addr(c, &inst->operands[0], &inst->operands[1], cur_blk)) {
                MVReg tmp = lhs; lhs = rhs; rhs = tmp;
            }
            emit_copy(c, dst, lhs, 4u, loc);
            emit(c, minst_make_2(op, 4u, loc, mop_vreg_defuse(dst), mop_vreg_use(rhs)));

            if (trap_s || trap_u) {
                if (w == 4u) {
                    emit_trap_if_cc(c, trap_s ? MCOND_VS : MCOND_CC, loc);
                } else {
                    MVReg chk = new_gp(c);
                    emit_ext32(c, chk, dst, w, trap_s, loc);
                    emit(c, minst_make_2(MI_X64_CMP_RR, 4u, loc, mop_vreg_use(chk), mop_vreg_use(dst)));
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
                emit(c, minst_make_2(MI_COPY, 4u, loc, mop_preg_def(X64_RAX), mop_vreg_use(lhs)));
                emit(c, minst_make_3(MI_X64_MUL_1, 4u, loc,
                    mop_preg_defuse(X64_RAX), mop_preg_def(X64_RDX), mop_vreg_use(rhs)));
                emit(c, minst_make_2(MI_COPY, 4u, loc, mop_vreg_def(d_val), mop_preg_use(X64_RAX)));
                emit_setcc_to(c, d_ovf, MCOND_VS, loc);
                return;
            }

            MOpcode op = (inst->op == PIR_OP_ADD_OVF_S || inst->op == PIR_OP_ADD_OVF_U) ? MI_X64_ADD_RR
                       : (inst->op == PIR_OP_SUB_OVF_S || inst->op == PIR_OP_SUB_OVF_U) ? MI_X64_SUB_RR
                                                                                        : MI_X64_IMUL_RR;
            emit_copy(c, d_val, lhs, 4u, loc);
            emit(c, minst_make_2(op, 4u, loc, mop_vreg_defuse(d_val), mop_vreg_use(rhs)));

            if (w == 4u) {
                emit_setcc_to(c, d_ovf, is_s ? MCOND_VS : MCOND_CC, loc);
            } else {
                MVReg chk = new_gp(c);
                emit_ext32(c, chk, d_val, w, is_s, loc);
                emit(c, minst_make_2(MI_X64_CMP_RR, 4u, loc, mop_vreg_use(chk), mop_vreg_use(d_val)));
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
                emit(c, minst_make_2(MI_COPY, 4u, loc, mop_preg_def(X64_RAX), mop_vreg_use(lhs)));
                emit(c, minst_make_3(is_s ? MI_X64_IMUL_1 : MI_X64_MUL_1, 4u, loc,
                    mop_preg_defuse(X64_RAX), mop_preg_def(X64_RDX), mop_vreg_use(rhs)));
                emit(c, minst_make_2(MI_COPY, 4u, loc, mop_vreg_def(d_lo), mop_preg_use(X64_RAX)));
                emit(c, minst_make_2(MI_COPY, 4u, loc, mop_vreg_def(d_hi), mop_preg_use(X64_RDX)));
            } else {
                MVReg prod = new_gp(c);
                emit_copy(c, prod, lhs, 4u, loc);
                emit(c, minst_make_2(MI_X64_IMUL_RR, 4u, loc, mop_vreg_defuse(prod), mop_vreg_use(rhs)));
                emit_copy(c, d_lo, prod, 4u, loc);
                emit_copy(c, d_hi, prod, 4u, loc);
                emit(c, minst_make_2(is_s ? MI_X64_SAR_RI : MI_X64_SHR_RI, 4u, loc,
                    mop_vreg_defuse(d_hi), mop_imm((int64_t)(w * 8u))));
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
                emit(c, minst_make_2(MI_X64_ADD_RI, 4u, loc, mop_vreg_defuse(ct), mop_imm(-1)));
                emit(c, minst_make_2(is_sub ? MI_X64_SBB_RR : MI_X64_ADC_RR, 4u, loc,
                    mop_vreg_defuse(d_res), mop_vreg_use(rhs)));
                emit_setcc_to(c, d_co, MCOND_CC, loc);
            } else {
                MVReg tmp = new_gp(c);
                emit_copy(c, tmp, lhs, 4u, loc);
                emit(c, minst_make_2(is_sub ? MI_X64_SUB_RR : MI_X64_ADD_RR, 4u, loc,
                    mop_vreg_defuse(tmp), mop_vreg_use(rhs)));
                emit(c, minst_make_2(is_sub ? MI_X64_SUB_RR : MI_X64_ADD_RR, 4u, loc,
                    mop_vreg_defuse(tmp), mop_vreg_use(cin)));
                emit_copy(c, d_res, tmp, 4u, loc);
                emit_copy(c, d_co, tmp, 4u, loc);
                emit(c, minst_make_2(MI_X64_SHR_RI, 4u, loc,
                    mop_vreg_defuse(d_co), mop_imm((int64_t)(w * 8u))));
                emit(c, minst_make_2(MI_X64_AND_RI, 4u, loc, mop_vreg_defuse(d_co), mop_imm(1)));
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

            /* Check if paired with a same-block div/rem sharing identical (lhs, rhs, signed, w). */
            MVReg pair_dst = MVREG_NONE;
            if (c->div_pair_iid && c->div_pair_iid[inst_idx] != PIR_INVALID_ID) {
                const PirInst *pi = &c->fn->insts.data[c->div_pair_iid[inst_idx]];
                if (pi->results[0] != PIR_INVALID_ID) pair_dst = c->val_vreg[pi->results[0]];
            }

            bool rhs_is_const = false;
            uint32_t rhs_cval = 0u;
            if (i386_eval_const_u32(c, &inst->operands[1], &rhs_cval)) {
                rhs_is_const = true;
                if (w == 1u) rhs_cval = is_s ? (uint32_t)(int32_t)(int8_t)rhs_cval : (rhs_cval & 0xFFu);
                else if (w == 2u) rhs_cval = is_s ? (uint32_t)(int32_t)(int16_t)rhs_cval : (rhs_cval & 0xFFFFu);
            }

            bool skip_z = (rhs_is_const && rhs_cval != 0u) ||
                          (inst->operands[1].kind == PIR_OPER_VAL &&
                           c->div_chk_blk == cur_blk &&
                           c->div_chk_val == inst->operands[1].u.val);
            if (trap_z && !skip_z) {
                emit(c, minst_make_2(MI_X64_TEST_RR, 4u, loc, mop_vreg_use(rhs), mop_vreg_use(rhs)));
                emit_trap_if_cc(c, MCOND_EQ, loc);
                if (inst->operands[1].kind == PIR_OPER_VAL) {
                    c->div_chk_blk = cur_blk;
                    c->div_chk_val = inst->operands[1].u.val;
                }
            }

            if (is_s) {
                bool no_ovf = (rhs_is_const && rhs_cval != 0xFFFFFFFFu) ||
                              (w == 4u && (i386_op_is_nonneg_i32(c, &inst->operands[0]) ||
                                           i386_op_is_nonneg_i32(c, &inst->operands[1])));
                if (no_ovf) {
                    emit(c, minst_make_2(MI_COPY, 4u, loc, mop_preg_def(X64_RAX), mop_vreg_use(lhs)));
                    MInst cdq = minst_make(MI_X64_CQO, 4u, loc);
                    cdq.op_count = 2u; cdq.ops[0] = mop_preg_def(X64_RDX); cdq.ops[1] = mop_preg_use(X64_RAX);
                    emit(c, cdq);
                    emit(c, minst_make_3(MI_X64_IDIV, 4u, loc,
                        mop_preg_defuse(X64_RAX), mop_preg_defuse(X64_RDX), mop_vreg_use(rhs)));
                    emit(c, minst_make_2(MI_COPY, 4u, loc,
                        mop_vreg_def(dst), mop_preg_use(is_rem ? X64_RDX : X64_RAX)));
                    if (pair_dst != MVREG_NONE) {
                        emit(c, minst_make_2(MI_COPY, 4u, loc,
                            mop_vreg_def(pair_dst), mop_preg_use(is_rem ? X64_RAX : X64_RDX)));
                    }
                    return;
                }
                /* Signed INT_MIN / -1: trap if trap_o, else wrap (INT_MIN for div, 0 for rem). */
                uint32_t min_v = (w == 1u) ? 0xFFFFFF80u : (w == 2u) ? 0xFFFF8000u : 0x80000000u;
                uint32_t b_chk_m1 = mfunc_new_block(c->mf, NULL);
                uint32_t b_ovf    = mfunc_new_block(c->mf, NULL);
                uint32_t b_do     = mfunc_new_block(c->mf, NULL);
                uint32_t b_end    = mfunc_new_block(c->mf, NULL);

                emit(c, minst_make_2(MI_X64_CMP_RI, 4u, loc, mop_vreg_use(lhs), mop_imm((int64_t)(int32_t)min_v)));
                emit(c, minst_make_2(MI_X64_JCC, 4u, loc, mop_cond(MCOND_EQ), mop_block(b_chk_m1)));
                MInst jd1 = minst_make(MI_X64_JMP, 4u, loc); jd1.op_count = 1u; jd1.ops[0] = mop_block(b_do);
                emit(c, jd1);
                mfunc_add_edge(c->mf, c->cur_mblk, b_chk_m1);
                mfunc_add_edge(c->mf, c->cur_mblk, b_do);

                c->cur_mblk = b_chk_m1;
                emit(c, minst_make_2(MI_X64_CMP_RI, 4u, loc, mop_vreg_use(rhs), mop_imm(-1)));
                emit(c, minst_make_2(MI_X64_JCC, 4u, loc, mop_cond(MCOND_EQ), mop_block(b_ovf)));
                MInst jd2 = minst_make(MI_X64_JMP, 4u, loc); jd2.op_count = 1u; jd2.ops[0] = mop_block(b_do);
                emit(c, jd2);
                mfunc_add_edge(c->mf, b_chk_m1, b_ovf);
                mfunc_add_edge(c->mf, b_chk_m1, b_do);

                c->cur_mblk = b_ovf;
                if (trap_o) {
                    emit(c, minst_make(MI_X64_UD2, 4u, loc));
                } else {
                    emit_mov_ri(c, dst, is_rem ? 0u : min_v, loc);
                    if (pair_dst != MVREG_NONE) {
                        emit_mov_ri(c, pair_dst, is_rem ? min_v : 0u, loc);
                    }
                    MInst jw = minst_make(MI_X64_JMP, 4u, loc); jw.op_count = 1u; jw.ops[0] = mop_block(b_end);
                    emit(c, jw);
                    mfunc_add_edge(c->mf, b_ovf, b_end);
                }

                c->cur_mblk = b_do;
                emit(c, minst_make_2(MI_COPY, 4u, loc, mop_preg_def(X64_RAX), mop_vreg_use(lhs)));
                MInst cdq = minst_make(MI_X64_CQO, 4u, loc); /* cdq: edx:eax = sext(eax) */
                cdq.op_count = 2u; cdq.ops[0] = mop_preg_def(X64_RDX); cdq.ops[1] = mop_preg_use(X64_RAX);
                emit(c, cdq);
                emit(c, minst_make_3(MI_X64_IDIV, 4u, loc,
                    mop_preg_defuse(X64_RAX), mop_preg_defuse(X64_RDX), mop_vreg_use(rhs)));
                emit(c, minst_make_2(MI_COPY, 4u, loc,
                    mop_vreg_def(dst), mop_preg_use(is_rem ? X64_RDX : X64_RAX)));
                if (pair_dst != MVREG_NONE) {
                    emit(c, minst_make_2(MI_COPY, 4u, loc,
                        mop_vreg_def(pair_dst), mop_preg_use(is_rem ? X64_RAX : X64_RDX)));
                }
                MInst je = minst_make(MI_X64_JMP, 4u, loc); je.op_count = 1u; je.ops[0] = mop_block(b_end);
                emit(c, je);
                mfunc_add_edge(c->mf, b_do, b_end);

                c->cur_mblk = b_end;
                return;
            }

            /* Unsigned division/remainder. */
            emit(c, minst_make_2(MI_COPY, 4u, loc, mop_preg_def(X64_RAX), mop_vreg_use(lhs)));
            MInst zdx = minst_make_2(MI_X64_MOV_RI, 4u, loc, mop_preg_def(X64_RDX), mop_imm(0));
            zdx.aux_id = 1u;
            emit(c, zdx);
            emit(c, minst_make_3(MI_X64_DIV, 4u, loc,
                mop_preg_defuse(X64_RAX), mop_preg_defuse(X64_RDX), mop_vreg_use(rhs)));
            emit(c, minst_make_2(MI_COPY, 4u, loc,
                mop_vreg_def(dst), mop_preg_use(is_rem ? X64_RDX : X64_RAX)));
            if (pair_dst != MVREG_NONE) {
                emit(c, minst_make_2(MI_COPY, 4u, loc,
                    mop_vreg_def(pair_dst), mop_preg_use(is_rem ? X64_RAX : X64_RDX)));
            }
            return;
        }

        case PIR_OP_AND:
        case PIR_OP_OR:
        case PIR_OP_XOR: {
            MVReg dst = c->val_vreg[inst->results[0]];
            if (inst->op == PIR_OP_OR && c->or_rotr_sh && c->or_rotr_sh[inst_idx] != 0u) {
                MVReg src = c->val_vreg[c->or_rotr_src[inst_idx]];
                emit_copy(c, dst, src, 4u, loc);
                emit(c, minst_make_2(MI_X64_ROR_RI, 4u, loc,
                    mop_vreg_defuse(dst), mop_imm((int64_t)c->or_rotr_sh[inst_idx])));
                return;
            }
            const PirOperand *op0 = &inst->operands[0];
            const PirOperand *op1 = &inst->operands[1];
            if (op0->kind == PIR_OPER_IMM_INT && op1->kind != PIR_OPER_IMM_INT) {
                const PirOperand *tmp = op0; op0 = op1; op1 = tmp;
            }
            MVReg lhs = mat_op(c, op0, loc);
            if (op1->kind == PIR_OPER_IMM_INT) {
                emit_copy(c, dst, lhs, 4u, loc);
                uint32_t imm = pir_isel_eval_imm_u32(op1);
                if (inst->op == PIR_OP_XOR && imm == 0xFFFFFFFFu) {
                    emit(c, minst_make_1(MI_X64_NOT, 4u, loc, mop_vreg_defuse(dst)));
                } else {
                    MOpcode op = (inst->op == PIR_OP_AND) ? MI_X64_AND_RI
                               : (inst->op == PIR_OP_OR)  ? MI_X64_OR_RI : MI_X64_XOR_RI;
                    MInst al = minst_make_2(op, 4u, loc,
                        mop_vreg_defuse(dst), mop_imm((int64_t)(int32_t)imm));
                    emit(c, al);
                }
            } else {
                MVReg rhs = mat_op(c, op1, loc);
                if (i386_should_commute_2addr(c, op0, op1, cur_blk)) {
                    MVReg tmp = lhs; lhs = rhs; rhs = tmp;
                }
                emit_copy(c, dst, lhs, 4u, loc);
                MOpcode op = (inst->op == PIR_OP_AND) ? MI_X64_AND_RR
                           : (inst->op == PIR_OP_OR)  ? MI_X64_OR_RR : MI_X64_XOR_RR;
                emit(c, minst_make_2(op, 4u, loc, mop_vreg_defuse(dst), mop_vreg_use(rhs)));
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

            if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                uint32_t raw_s = i386_ext_imm32(&inst->operands[1], w, false);
                if (trap_sh && raw_s >= bw) {
                    emit(c, minst_make(MI_X64_UD2, 4u, loc));
                    return;
                }
                uint32_t s = raw_s & (bw - 1u);
                emit_copy(c, dst, lhs, 4u, loc);
                if (s != 0u) {
                    MOpcode op = (inst->op == PIR_OP_SHL) ? MI_X64_SHL_RI
                               : (inst->op == PIR_OP_SHR) ? MI_X64_SHR_RI : MI_X64_SAR_RI;
                    emit(c, minst_make_2(op, 4u, loc, mop_vreg_defuse(dst), mop_imm((int64_t)s)));
                }
                return;
            }

            MVReg amt  = mat_ext(c, &inst->operands[1], w, false, loc);
            if (trap_sh) {
                emit(c, minst_make_2(MI_X64_CMP_RI, 4u, loc, mop_vreg_use(amt), mop_imm((int64_t)bw)));
                emit_trap_if_cc(c, MCOND_CS, loc);
            }

            MVReg sm = amt;
            if (w < 4u) {
                sm = new_gp(c);
                emit_copy(c, sm, amt, 4u, loc);
                emit(c, minst_make_2(MI_X64_AND_RI, 4u, loc,
                    mop_vreg_defuse(sm), mop_imm((int64_t)(bw - 1u))));
            }

            emit_copy(c, dst, lhs, 4u, loc);
            emit(c, minst_make_2(MI_COPY, 4u, loc, mop_preg_def(X64_RCX), mop_vreg_use(sm)));

            MOpcode op = (inst->op == PIR_OP_SHL) ? MI_X64_SHL_CL
                       : (inst->op == PIR_OP_SHR) ? MI_X64_SHR_CL : MI_X64_SAR_CL;
            emit(c, minst_make_2(op, 4u, loc, mop_vreg_defuse(dst), mop_preg_use(X64_RCX)));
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

            emit(c, minst_make_2(MI_X64_TEST_RR, 4u, loc, mop_vreg_use(src), mop_vreg_use(src)));
            emit(c, minst_make_2(MI_X64_JCC, 4u, loc, mop_cond(MCOND_EQ), mop_block(b_z)));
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
            emit(c, minst_make_2(inst->op == PIR_OP_CLZ ? MI_X64_BSR : MI_X64_BSF, 4u, loc,
                mop_vreg_def(dst), mop_vreg_use(src)));
            if (inst->op == PIR_OP_CLZ) {
                emit(c, minst_make_2(MI_X64_XOR_RI, 4u, loc, mop_vreg_defuse(dst), mop_imm(31)));
                if (w < 4u) {
                    emit(c, minst_make_2(MI_X64_SUB_RI, 4u, loc,
                        mop_vreg_defuse(dst), mop_imm((int64_t)(32u - bw))));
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
                emit(c, minst_make_1(MI_X64_BSWAP, 4u, loc, mop_vreg_defuse(dst)));
            } else if (w == 2u) {
                emit(c, minst_make_1(MI_X64_BSWAP, 4u, loc, mop_vreg_defuse(dst)));
                emit(c, minst_make_2(MI_X64_SHR_RI, 4u, loc, mop_vreg_defuse(dst), mop_imm(16)));
            }
            return;
        }

        case PIR_OP_ZEXT:
        case PIR_OP_SEXT: {
            MVReg dst  = c->val_vreg[inst->results[0]];
            uint8_t sw = i386_val_width(inst->operands[0].type);
            MVReg src  = mat_op(c, &inst->operands[0], loc);
            if (sw < 4u &&
                pir_isel_demanded_within_bytes(c->val_demanded, c->fn->values.len, inst->results[0], sw)) {
                emit_copy(c, dst, src, 4u, loc);
                return;
            }
            if (inst->op == PIR_OP_SEXT && inst->operands[0].kind == PIR_OPER_VAL && c->val_def_inst) {
                uint32_t di = c->val_def_inst[inst->operands[0].u.val];
                if (di != PIR_INVALID_ID && c->load_signed_ext && c->load_signed_ext[di]) {
                    emit_copy(c, dst, src, 4u, loc);
                    return;
                }
            }
            if (inst->op == PIR_OP_ZEXT && i386_is_known_zext(c, &inst->operands[0], sw)) {
                emit_copy(c, dst, src, 4u, loc);
                return;
            }
            emit_ext32(c, dst, src, sw, inst->op == PIR_OP_SEXT, loc);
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

        case PIR_OP_BITCAST: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg src = mat_op(c, &inst->operands[0], loc);
            bool d_fp = pir_isel_is_fp_type(inst->ty);
            bool s_fp = pir_isel_is_fp_type(inst->operands[0].type);
            if (d_fp && !s_fp) {
                emit(c, minst_make_2(MI_X64_MOV_G2X, 4u, loc, mop_vreg_def(dst), mop_vreg_use(src)));
            } else if (!d_fp && s_fp) {
                emit(c, minst_make_2(MI_X64_MOV_X2G, 4u, loc, mop_vreg_def(dst), mop_vreg_use(src)));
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
            emit(c, minst_make_2(op, w, loc, mop_vreg_defuse(dst), mop_vreg_use(rhs)));
            return;
        }

        case PIR_OP_FNEG: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t w = i386_val_width(inst->ty);
            MVReg src = mat_op(c, &inst->operands[0], loc);
            MVReg sgn = new_fp(c, w);
            emit_fp_imm(c, sgn, (w == 4u) ? UINT64_C(0x80000000) : UINT64_C(0x8000000000000000), w, loc);
            emit_copy(c, dst, src, w, loc);
            emit(c, minst_make_2(MI_X64_PXOR, w, loc, mop_vreg_defuse(dst), mop_vreg_use(sgn)));
            return;
        }

        case PIR_OP_FABS: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t w = i386_val_width(inst->ty);
            MVReg src = mat_op(c, &inst->operands[0], loc);
            MVReg msk = new_fp(c, w);
            emit_fp_imm(c, msk, (w == 4u) ? UINT64_C(0x7FFFFFFF) : UINT64_C(0x7FFFFFFFFFFFFFFF), w, loc);
            emit_copy(c, dst, src, w, loc);
            emit(c, minst_make_2(MI_X64_ANDPS, w, loc, mop_vreg_defuse(dst), mop_vreg_use(msk)));
            return;
        }

        case PIR_OP_FSQRT: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t w = i386_val_width(inst->ty);
            MVReg src = mat_op(c, &inst->operands[0], loc);
            emit(c, minst_make_2(w == 4u ? MI_X64_SQRTSS : MI_X64_SQRTSD, w, loc,
                mop_vreg_def(dst), mop_vreg_use(src)));
            return;
        }

        case PIR_OP_FPEXT: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg src = mat_op(c, &inst->operands[0], loc);
            emit(c, minst_make_2(MI_X64_CVTSS2SD, 8u, loc, mop_vreg_def(dst), mop_vreg_use(src)));
            return;
        }

        case PIR_OP_FPTRUNC: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg src = mat_op(c, &inst->operands[0], loc);
            emit(c, minst_make_2(MI_X64_CVTSD2SS, 4u, loc, mop_vreg_def(dst), mop_vreg_use(src)));
            return;
        }

        case PIR_OP_SITOFP: {
            MVReg dst  = c->val_vreg[inst->results[0]];
            uint8_t dw = i386_val_width(inst->ty);
            uint8_t sw = i386_val_width(inst->operands[0].type);
            MVReg src  = mat_ext(c, &inst->operands[0], sw, true, loc);
            emit(c, minst_make_2(dw == 4u ? MI_X64_CVTSI2SS : MI_X64_CVTSI2SD, 4u, loc,
                mop_vreg_def(dst), mop_vreg_use(src)));
            return;
        }

        case PIR_OP_UITOFP: {
            MVReg dst  = c->val_vreg[inst->results[0]];
            uint8_t dw = i386_val_width(inst->ty);
            uint8_t sw = i386_val_width(inst->operands[0].type);
            MVReg src  = mat_ext(c, &inst->operands[0], sw, false, loc);
            if (sw < 4u) {
                emit(c, minst_make_2(dw == 4u ? MI_X64_CVTSI2SS : MI_X64_CVTSI2SD, 4u, loc,
                    mop_vreg_def(dst), mop_vreg_use(src)));
                return;
            }
            /* Exact u32 -> f64 (and single-rounding u32 -> f32 via f64):
             * cvtsi2sd(src); if (src <s 0) res += 2^32. */
            MVReg fd = (dw == 8u) ? dst : new_fp(c, 8u);
            emit(c, minst_make_2(MI_X64_CVTSI2SD, 4u, loc, mop_vreg_def(fd), mop_vreg_use(src)));

            uint32_t b_fix = mfunc_new_block(c->mf, NULL);
            uint32_t b_end = mfunc_new_block(c->mf, NULL);
            emit(c, minst_make_2(MI_X64_TEST_RR, 4u, loc, mop_vreg_use(src), mop_vreg_use(src)));
            emit(c, minst_make_2(MI_X64_JCC, 4u, loc, mop_cond(MCOND_PL), mop_block(b_end)));
            MInst jf = minst_make(MI_X64_JMP, 4u, loc); jf.op_count = 1u; jf.ops[0] = mop_block(b_fix);
            emit(c, jf);
            mfunc_add_edge(c->mf, c->cur_mblk, b_end);
            mfunc_add_edge(c->mf, c->cur_mblk, b_fix);

            c->cur_mblk = b_fix;
            double two32 = 4294967296.0;
            uint64_t t32_bits = 0u;
            memcpy(&t32_bits, &two32, 8u);
            MVReg c32 = new_fp(c, 8u); emit_fp_imm(c, c32, t32_bits, 8u, loc);
            emit(c, minst_make_2(MI_X64_ADDSD, 8u, loc, mop_vreg_defuse(fd), mop_vreg_use(c32)));
            MInst je = minst_make(MI_X64_JMP, 4u, loc); je.op_count = 1u; je.ops[0] = mop_block(b_end);
            emit(c, je);
            mfunc_add_edge(c->mf, b_fix, b_end);

            c->cur_mblk = b_end;
            if (dw == 4u) {
                emit(c, minst_make_2(MI_X64_CVTSD2SS, 4u, loc, mop_vreg_def(dst), mop_vreg_use(fd)));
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
            MCond cc = emit_i386_int_cmp(c, inst, loc);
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
            emit(c, minst_make_2(uco, fw, loc,
                mop_vreg_use(swap ? rhs : lhs), mop_vreg_use(swap ? lhs : rhs)));

            if (inst->op == PIR_OP_FCMP_OEQ) {
                MVReg t1 = new_gp(c), t2 = new_gp(c);
                emit_setcc_to(c, t1, MCOND_EQ, loc);
                emit_setcc_to(c, t2, MCOND_NP, loc); /* setnp */
                emit_copy(c, dst, t1, 4u, loc);
                emit(c, minst_make_2(MI_X64_AND_RR, 4u, loc, mop_vreg_defuse(dst), mop_vreg_use(t2)));
            } else if (inst->op == PIR_OP_FCMP_UNE) {
                MVReg t1 = new_gp(c), t2 = new_gp(c);
                emit_setcc_to(c, t1, MCOND_NE, loc);
                emit_setcc_to(c, t2, MCOND_P, loc); /* setp */
                emit_copy(c, dst, t1, 4u, loc);
                emit(c, minst_make_2(MI_X64_OR_RR, 4u, loc, mop_vreg_defuse(dst), mop_vreg_use(t2)));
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
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg tv  = mat_op(c, &inst->operands[1], loc);
            MVReg fv  = mat_op(c, &inst->operands[2], loc);
            const PirInst *fcmp = NULL;
            uint32_t fcmp_idx = PIR_INVALID_ID;
            if (inst->operands[0].kind == PIR_OPER_VAL && c->val_def_inst) {
                uint32_t di = c->val_def_inst[inst->operands[0].u.val];
                if (di != PIR_INVALID_ID && c->inst_fused && c->inst_fused[di] &&
                    i386_is_int_cmp(c->fn->insts.data[di].op)) {
                    fcmp = &c->fn->insts.data[di];
                    fcmp_idx = di;
                }
            }
            if (pir_isel_is_fp_type(inst->ty)) {
                if (fcmp) {
                    uint8_t fw = i386_val_width(inst->ty);
                    uint32_t t_mb = mfunc_new_block(c->mf, NULL);
                    uint32_t f_mb = mfunc_new_block(c->mf, NULL);
                    uint32_t m_mb = mfunc_new_block(c->mf, NULL);
                    MCond cc = emit_i386_int_cmp_ex(c, fcmp_idx, fcmp, loc);
                    emit(c, minst_make_2(MI_X64_JCC, 4u, loc, mop_cond(cc), mop_block(t_mb)));
                    emit(c, minst_make_1(MI_X64_JMP, 4u, loc, mop_block(f_mb)));
                    mfunc_add_edge(c->mf, c->cur_mblk, t_mb);
                    mfunc_add_edge(c->mf, c->cur_mblk, f_mb);
                    c->cur_mblk = t_mb;
                    emit_copy(c, dst, tv, fw, loc);
                    emit(c, minst_make_1(MI_X64_JMP, 4u, loc, mop_block(m_mb)));
                    mfunc_add_edge(c->mf, t_mb, m_mb);
                    c->cur_mblk = f_mb;
                    emit_copy(c, dst, fv, fw, loc);
                    emit(c, minst_make_1(MI_X64_JMP, 4u, loc, mop_block(m_mb)));
                    mfunc_add_edge(c->mf, f_mb, m_mb);
                    c->cur_mblk = m_mb;
                } else {
                    MVReg cond = mat_ext(c, &inst->operands[0], 1u, false, loc);
                    emit_select_fp(c, dst, cond, tv, fv, i386_val_width(inst->ty), loc);
                }
            } else {
                emit_copy(c, dst, fv, 4u, loc);
                MCond cc;
                if (fcmp) {
                    cc = emit_i386_int_cmp_ex(c, fcmp_idx, fcmp, loc);
                } else {
                    MVReg cond = mat_ext(c, &inst->operands[0], 1u, false, loc);
                    emit(c, minst_make_2(MI_X64_TEST_RR, 4u, loc, mop_vreg_use(cond), mop_vreg_use(cond)));
                    cc = MCOND_NE;
                }
                emit(c, minst_make_3(MI_X64_CMOVCC, 4u, loc,
                    mop_vreg_defuse(dst), mop_vreg_use(tv), mop_cond(cc)));
            }
            return;
        }

        case PIR_OP_VA_START: {
            MVReg ap = mat_op(c, &inst->operands[0], loc);
            emit(c, minst_make_1(MI_VA_START, 4u, loc, mop_vreg_use(ap)));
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
            emit(c, minst_make_1(MI_X64_JMP, 4u, loc, mop_block(tb)));
            mfunc_add_edge(c->mf, c->cur_mblk, tb);
            return;
        }

        case PIR_OP_BR: {
            const I386LoopSR *sr = (c->blk_sr && cur_blk < c->fn->blocks.len &&
                                    c->blk_sr[cur_blk].active &&
                                    c->blk_sr[cur_blk].br_iid == inst_idx)
                                   ? &c->blk_sr[cur_blk] : NULL;
            if (sr) {
                for (uint32_t k = 0u; k < sr->num_ptrs; ++k) {
                    const I386PtrSR *ps = &sr->ptrs[k];
                    if (ps->has_mul_inv) {
                        emit(c, minst_make_2(MI_X64_ADD_RR, 4u, loc,
                            mop_vreg_defuse(ps->ptr_vreg), mop_vreg_use(ps->stride_vreg)));
                    } else {
                        emit(c, minst_make_2(MI_X64_ADD_RI, 4u, loc,
                            mop_vreg_defuse(ps->ptr_vreg), mop_imm((int64_t)(1u << ps->shift))));
                    }
                }
            }

            uint32_t t_pb = inst->targets[0].target;
            uint32_t f_pb = inst->targets[1].target;
            uint32_t t_mb = c->blk_map[t_pb];
            uint32_t f_mb = c->blk_map[f_pb];

            bool t_sr_init = (c->blk_sr && t_pb < c->fn->blocks.len && c->blk_sr[t_pb].active &&
                              cur_blk != c->blk_sr[t_pb].back_blk);
            bool f_sr_init = (c->blk_sr && f_pb < c->fn->blocks.len && c->blk_sr[f_pb].active &&
                              cur_blk != c->blk_sr[f_pb].back_blk);
            bool t_has_args = (inst->targets[0].arg_count > 0u) || t_sr_init;
            bool f_has_args = (inst->targets[1].arg_count > 0u) || f_sr_init;
            if (!t_sr_init && c->blk_sr && t_pb < c->fn->blocks.len && c->blk_sr[t_pb].active &&
                c->blk_sr[t_pb].countdown && inst->targets[0].arg_count == 1u) {
                t_has_args = false;
            }
            if (!f_sr_init && c->blk_sr && f_pb < c->fn->blocks.len && c->blk_sr[f_pb].active &&
                c->blk_sr[f_pb].countdown && inst->targets[1].arg_count == 1u) {
                f_has_args = false;
            }
            uint32_t t_tramp = t_has_args ? mfunc_new_block(c->mf, NULL) : t_mb;
            uint32_t f_tramp = f_has_args ? mfunc_new_block(c->mf, NULL) : f_mb;

            if (sr && sr->countdown) {
                /* rem = bound; dec rem; jle exit (inverted in asm to jg loop!). */
                emit(c, minst_make_2(MI_X64_SUB_RI, 4u, loc,
                    mop_vreg_defuse(sr->rem_vreg), mop_imm(1)));
                MCond cc = sr->exit_on_true ? MCOND_LE : MCOND_GT;
                emit(c, minst_make_2(MI_X64_JCC, 4u, loc, mop_cond(cc), mop_block(t_tramp)));
                emit(c, minst_make_1(MI_X64_JMP, 4u, loc, mop_block(f_tramp)));
                mfunc_add_edge(c->mf, c->cur_mblk, t_tramp);
                mfunc_add_edge(c->mf, c->cur_mblk, f_tramp);
            } else {
                const PirInst *fcmp = NULL;
                uint32_t fcmp_idx = PIR_INVALID_ID;
                if (inst->operands[0].kind == PIR_OPER_VAL && c->val_def_inst) {
                    uint32_t di = c->val_def_inst[inst->operands[0].u.val];
                    if (di != PIR_INVALID_ID && c->inst_fused && c->inst_fused[di]) {
                        fcmp = &c->fn->insts.data[di];
                        fcmp_idx = di;
                    }
                }

                if (fcmp && i386_is_int_cmp(fcmp->op)) {
                    MCond cc = emit_i386_int_cmp_ex(c, fcmp_idx, fcmp, loc);
                    emit(c, minst_make_2(MI_X64_JCC, 4u, loc, mop_cond(cc), mop_block(t_tramp)));
                    emit(c, minst_make_1(MI_X64_JMP, 4u, loc, mop_block(f_tramp)));
                    mfunc_add_edge(c->mf, c->cur_mblk, t_tramp);
                    mfunc_add_edge(c->mf, c->cur_mblk, f_tramp);
                } else if (fcmp && i386_is_fp_cmp(fcmp->op)) {
                    uint8_t fw = i386_val_width(fcmp->ty);
                    MVReg lhs = mat_op(c, &fcmp->operands[0], loc);
                    MVReg rhs = mat_op(c, &fcmp->operands[1], loc);
                    MOpcode uco = (fw == 4u) ? MI_X64_UCOMISS : MI_X64_UCOMISD;
                    bool swap = (fcmp->op == PIR_OP_FCMP_OLT || fcmp->op == PIR_OP_FCMP_OLE ||
                                 fcmp->op == PIR_OP_FCMP_UGT || fcmp->op == PIR_OP_FCMP_UGE);
                    emit(c, minst_make_2(uco, fw, loc,
                        mop_vreg_use(swap ? rhs : lhs), mop_vreg_use(swap ? lhs : rhs)));
                    if (fcmp->op == PIR_OP_FCMP_OEQ) {
                        /* Ordered equal iff PF==0 && ZF==1: jp f_tramp; je t_tramp; jmp f_tramp. */
                        emit(c, minst_make_2(MI_X64_JCC, 4u, loc, mop_cond(MCOND_P), mop_block(f_tramp)));
                        emit(c, minst_make_2(MI_X64_JCC, 4u, loc, mop_cond(MCOND_EQ), mop_block(t_tramp)));
                        emit(c, minst_make_1(MI_X64_JMP, 4u, loc, mop_block(f_tramp)));
                    } else if (fcmp->op == PIR_OP_FCMP_UNE) {
                        /* Unordered or not equal iff PF==1 || ZF==0: jp t_tramp; jne t_tramp; jmp f_tramp. */
                        emit(c, minst_make_2(MI_X64_JCC, 4u, loc, mop_cond(MCOND_P), mop_block(t_tramp)));
                        emit(c, minst_make_2(MI_X64_JCC, 4u, loc, mop_cond(MCOND_NE), mop_block(t_tramp)));
                        emit(c, minst_make_1(MI_X64_JMP, 4u, loc, mop_block(f_tramp)));
                    } else {
                        MCond cc = (fcmp->op == PIR_OP_FCMP_ONE) ? MCOND_NE
                                 : (fcmp->op == PIR_OP_FCMP_OGT || fcmp->op == PIR_OP_FCMP_OLT) ? MCOND_HI
                                 : (fcmp->op == PIR_OP_FCMP_OGE || fcmp->op == PIR_OP_FCMP_OLE) ? MCOND_CS
                                 : (fcmp->op == PIR_OP_FCMP_UEQ) ? MCOND_EQ
                                 : (fcmp->op == PIR_OP_FCMP_ULT || fcmp->op == PIR_OP_FCMP_UGT) ? MCOND_CC
                                                                                                 : MCOND_LS;
                        emit(c, minst_make_2(MI_X64_JCC, 4u, loc, mop_cond(cc), mop_block(t_tramp)));
                        emit(c, minst_make_1(MI_X64_JMP, 4u, loc, mop_block(f_tramp)));
                    }
                    mfunc_add_edge(c->mf, c->cur_mblk, t_tramp);
                    mfunc_add_edge(c->mf, c->cur_mblk, f_tramp);
                } else {
                    MVReg cond = mat_ext(c, &inst->operands[0], 1u, false, loc);
                    emit(c, minst_make_2(MI_X64_TEST_RR, 4u, loc, mop_vreg_use(cond), mop_vreg_use(cond)));
                    emit(c, minst_make_2(MI_X64_JCC, 4u, loc, mop_cond(MCOND_NE), mop_block(t_tramp)));
                    emit(c, minst_make_1(MI_X64_JMP, 4u, loc, mop_block(f_tramp)));
                    mfunc_add_edge(c->mf, c->cur_mblk, t_tramp);
                    mfunc_add_edge(c->mf, c->cur_mblk, f_tramp);
                }
            }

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
            uint32_t def_mb = pir_isel_resolve_edge_target(c->mf, c->fn, c->blk_map, &c->cur_mblk,
                                                           c->val_vreg, &inst->targets[0], MI_X64_JMP,
                                                           loc, mat_op_cb, c);
            uint32_t ncases = inst->switch_case_count;
            if (ncases == 0u) {
                MInst jd = minst_make(MI_X64_JMP, 4u, loc); jd.op_count = 1u; jd.ops[0] = mop_block(def_mb);
                emit(c, jd);
                mfunc_add_edge(c->mf, c->cur_mblk, def_mb);
                return;
            }

            PirSwitchPlan plan = pir_target_plan_switch(c->target, inst);
            if (plan.use_jtable) {
                uint32_t *cmblks = (uint32_t *)malloc((size_t)ncases * sizeof(uint32_t));
                if (!cmblks) abort();
                for (uint32_t k = 0u; k < ncases; ++k) {
                    cmblks[k] = pir_isel_resolve_edge_target(c->mf, c->fn, c->blk_map, &c->cur_mblk,
                                                             c->val_vreg, &inst->switch_cases[k].target,
                                                             MI_X64_JMP, loc, mat_op_cb, c);
                }
                uint32_t jtid = pir_isel_build_jtable(c->mf, inst, &plan, def_mb, cmblks);
                free(cmblks);

                MVReg idx = new_gp(c);
                emit_copy(c, idx, val, 4u, loc);
                if (plan.min_val != 0) {
                    emit(c, minst_make_2(MI_X64_SUB_RI, 4u, loc, mop_vreg_defuse(idx), mop_imm(plan.min_val)));
                }
                emit(c, minst_make_2(MI_X64_SWITCH_TBL, 4u, loc, mop_vreg_use(idx), mop_jtable(jtid)));

                mfunc_add_edge(c->mf, c->cur_mblk, def_mb);
                const MJTable *jt = &c->mf->jtables.data[jtid];
                for (uint32_t s = 0u; s < jt->num_entries; ++s) {
                    if (jt->targets[s] != def_mb) mfunc_add_edge(c->mf, c->cur_mblk, jt->targets[s]);
                }
                return;
            }

            /* Sparse compare-and-branch chain. */
            for (uint32_t k = 0u; k < ncases; ++k) {
                int64_t cv = pir_isel_switch_case_s64(&inst->switch_cases[k], inst->ty);
                uint32_t cb = pir_isel_resolve_edge_target(c->mf, c->fn, c->blk_map, &c->cur_mblk,
                                                           c->val_vreg, &inst->switch_cases[k].target,
                                                           MI_X64_JMP, loc, mat_op_cb, c);
                uint32_t next_b = (k + 1u < ncases) ? mfunc_new_block(c->mf, NULL) : def_mb;
                emit(c, minst_make_2(MI_X64_CMP_RI, 4u, loc, mop_vreg_use(val), mop_imm(cv)));
                emit(c, minst_make_2(MI_X64_JCC, 4u, loc, mop_cond(MCOND_EQ), mop_block(cb)));
                emit(c, minst_make_1(MI_X64_JMP, 4u, loc, mop_block(next_b)));
                mfunc_add_edge(c->mf, c->cur_mblk, cb);
                mfunc_add_edge(c->mf, c->cur_mblk, next_b);
                c->cur_mblk = next_b;
            }
            return;
        }

        case PIR_OP_RET: {
            if (c->fn->cabi_ret.kind == PIR_CABI_RET_SRET_RAX) {
                /* SysV i386: return hidden sret pointer in eax and pop 4B with `ret 4`. */
                emit(c, minst_make_2(MI_COPY, 4u, loc, mop_preg_def(X64_RAX), mop_vreg_use(c->sret_ptr_vreg)));
                MInst rt = minst_make(MI_X64_RET, 0u, loc);
                rt.aux_id   = 4u; /* ret 4 */
                rt.op_count = 1u;
                rt.ops[0]   = mop_preg_use(X64_RAX);
                emit(c, rt);
                return;
            }
            if (inst->operand_count >= 2u) {
                /* Multi-value GP return in eax (index 0) and edx (index 1) (e.g. i64 -> (i32, i32)). */
                MVReg rv0 = mat_op(c, &inst->operands[0], loc);
                MVReg rv1 = mat_op(c, &inst->operands[1], loc);
                MVReg p_eax = new_gp(c); c->mf->vregs.data[p_eax].fixed_preg = X64_RAX;
                MVReg p_edx = new_gp(c); c->mf->vregs.data[p_edx].fixed_preg = X64_RDX;
                MPCopyEntry ents[2];
                memset(ents, 0, sizeof(ents));
                ents[0].dst = p_eax; ents[0].src = rv0; ents[0].rclass = MREG_CLASS_GP; ents[0].byte_size = 4u;
                ents[1].dst = p_edx; ents[1].src = rv1; ents[1].rclass = MREG_CLASS_GP; ents[1].byte_size = 4u;
                uint32_t pid = mfunc_add_pcopy(c->mf, ents, 2u);
                MInst pc = minst_make(MI_PCOPY, 4u, loc);
                pc.aux_id = pid;
                emit(c, pc);
                emit(c, minst_make_2(MI_X64_RET, 0u, loc, mop_vreg_use(p_eax), mop_vreg_use(p_edx)));
                return;
            }
            if (inst->operand_count == 1u) {
                if (pir_isel_is_fp_type(c->fn->ret_type)) {
                    MVReg rv = mat_op(c, &inst->operands[0], loc);
                    uint8_t fw = i386_val_width(c->fn->ret_type);
                    emit(c, minst_make_2(MI_COPY, fw, loc, mop_preg_def(X64_XMM(0u)), mop_vreg_use(rv)));
                    MInst rt = minst_make(MI_X64_RET, fw, loc); /* width=4/8 -> push xmm0 to st(0) */
                    rt.op_count = 1u; rt.ops[0] = mop_preg_use(X64_XMM(0u));
                    emit(c, rt);
                } else {
                    uint8_t rw = i386_val_width(c->fn->ret_type);
                    bool sext = ((c->fn->attrs & PIR_FATTR_RET_SIGNEXT) != 0u);
                    MVReg rv = (rw < 4u && (sext || (c->fn->attrs & PIR_FATTR_RET_ZEROEXT) != 0u))
                               ? mat_ext(c, &inst->operands[0], rw, sext, loc)
                               : mat_op(c, &inst->operands[0], loc);
                    emit(c, minst_make_2(MI_COPY, 4u, loc, mop_preg_def(X64_RAX), mop_vreg_use(rv)));
                    emit(c, minst_make_1(MI_X64_RET, 0u, loc, mop_preg_use(X64_RAX)));
                }
            } else {
                emit(c, minst_make(MI_X64_RET, 0u, loc));
            }
            return;
        }

        case PIR_OP_DBG_DECLARE:
        case PIR_OP_DBG_VALUE:
            return;

        case PIR_OP_ROTL:
        case PIR_OP_ROTR: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t w = i386_val_width(inst->ty);
            bool is_rotl = (inst->op == PIR_OP_ROTL);
            if (w == 4u) {
                MVReg lhs = mat_op(c, &inst->operands[0], loc);
                if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                    uint32_t k  = pir_isel_eval_imm_u32(&inst->operands[1]) & 31u;
                    uint32_t rk = is_rotl ? ((32u - k) & 31u) : k;
                    emit_copy(c, dst, lhs, 4u, loc);
                    if (rk != 0u) {
                        emit(c, minst_make_2(MI_X64_ROR_RI, 4u, loc,
                            mop_vreg_defuse(dst), mop_imm((int64_t)rk)));
                    }
                } else {
                    MVReg amt = mat_op(c, &inst->operands[1], loc);
                    MVReg cnt = amt;
                    if (is_rotl) {
                        cnt = new_gp(c);
                        emit_copy(c, cnt, amt, 4u, loc);
                        emit(c, minst_make_1(MI_X64_NEG, 4u, loc, mop_vreg_defuse(cnt)));
                    }
                    emit_copy(c, dst, lhs, 4u, loc);
                    emit(c, minst_make_2(MI_COPY, 4u, loc, mop_preg_def(X64_RCX), mop_vreg_use(cnt)));
                    emit(c, minst_make_2(MI_X64_ROR_CL, 4u, loc,
                        mop_vreg_defuse(dst), mop_preg_use(X64_RCX)));
                }
                return;
            }
            pir_diag_error(c->diag, inst->src_line, 0u,
                           "i386 ISel: unsupported rotate width %u", (unsigned)w);
            c->ok = false;
            return;
        }

        case PIR_OP_TRAP:
        case PIR_OP_UNREACHABLE:
            emit(c, minst_make(MI_X64_UD2, 4u, loc));
            return;

        case PIR_OP_SPLAT: case PIR_OP_EXTRACT: case PIR_OP_INSERT: case PIR_OP_SHUFFLE:
        case PIR_OP_ICVT_S: case PIR_OP_ICVT_U:
        case PIR_OP_ALLOCA: case PIR_OP_FIELD_PTR: case PIR_OP_ELEM_PTR:
        case PIR_OP_MEMCPY: case PIR_OP_MEMMOVE: case PIR_OP_MEMSET:
        case PIR_OP_VA_COPY: case PIR_OP_VA_ARG: case PIR_OP_VA_ARG_BUF:
        case PIR_OP_INVOKE: case PIR_OP_INVOKE_INDIRECT: case PIR_OP_TRAP_IF: case PIR_OP_TAILCALL: case PIR_OP_TAILCALL_INDIRECT:
        case PIR_OP_NEG: case PIR_OP_NOT: case PIR_OP_ABS:
        case PIR_OP_MIN_S: case PIR_OP_MIN_U: case PIR_OP_MAX_S: case PIR_OP_MAX_U:
        case PIR_OP_ADD_SAT_S: case PIR_OP_ADD_SAT_U: case PIR_OP_SUB_SAT_S: case PIR_OP_SUB_SAT_U:
        case PIR_OP_BITREV:
        case PIR_OP_FMIN: case PIR_OP_FMAX: case PIR_OP_FMA:
        case PIR_OP_FLOOR: case PIR_OP_CEIL: case PIR_OP_FTRUNC: case PIR_OP_ROUND:
        case PIR_OP_RESUME:
            pir_diag_error(c->diag, inst->src_line, 0u,
                           "i386 ISel: unsupported LIR opcode %u", (unsigned)inst->op);
            c->ok = false;
            return;
    }
}

/* =========================================================================
 * Entry Point: pir_i386_isel_func
 * ========================================================================= */

static void i386_analyze_demand_and_ranges(I386ISelCtx *c) {
    const PirFunction *fn = c->fn;
    uint32_t nv = fn->values.len;
    uint32_t nb = fn->blocks.len;

    c->val_demanded = (uint32_t *)calloc((size_t)nv + 1u, sizeof(uint32_t));
    c->val_nonneg   = (uint8_t *)calloc((size_t)nv + 1u, sizeof(uint8_t));
    if (!c->val_demanded || !c->val_nonneg) abort();

    for (uint32_t b = 0u; b < nb; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            const PirInst *inst = &fn->insts.data[iid];
            if (inst->results[0] == PIR_INVALID_ID || inst->results[0] >= nv) continue;
            PirValueId rv = inst->results[0];
            switch ((unsigned)inst->op) {
                case PIR_OP_CONST:
                    if (!pir_isel_is_fp_type(inst->ty) && inst->operands[0].kind == PIR_OPER_IMM_INT &&
                        pir_isel_eval_imm_u32(&inst->operands[0]) <= 0x7FFFFFFFu) {
                        c->val_nonneg[rv] = 1u;
                    }
                    break;
                case PIR_OP_ZEXT:
                    if (i386_val_width(inst->operands[0].type) < 4u) c->val_nonneg[rv] = 1u;
                    break;
                case PIR_OP_LOAD:
                case PIR_OP_ATOMIC_LOAD:
                    if (!pir_isel_is_fp_type(inst->ty) && i386_val_width(inst->ty) < 4u &&
                        (!c->load_signed_ext || !c->load_signed_ext[iid])) {
                        c->val_nonneg[rv] = 1u;
                    }
                    break;
                case PIR_OP_AND: {
                    uint32_t m = 0u;
                    if ((i386_eval_const_u32(c, &inst->operands[1], &m) && m <= 0x7FFFFFFFu) ||
                        (i386_eval_const_u32(c, &inst->operands[0], &m) && m <= 0x7FFFFFFFu)) {
                        c->val_nonneg[rv] = 1u;
                    }
                    break;
                }
                case PIR_OP_SHR: {
                    uint32_t sh = 0u;
                    if (i386_eval_const_u32(c, &inst->operands[1], &sh) && (sh & 31u) >= 1u) {
                        c->val_nonneg[rv] = 1u;
                    }
                    break;
                }
                case PIR_OP_CMP_EQ: case PIR_OP_CMP_NE:
                case PIR_OP_CMP_LT_S: case PIR_OP_CMP_LE_S: case PIR_OP_CMP_GT_S: case PIR_OP_CMP_GE_S:
                case PIR_OP_CMP_LT_U: case PIR_OP_CMP_LE_U: case PIR_OP_CMP_GT_U: case PIR_OP_CMP_GE_U:
                    c->val_nonneg[rv] = 1u;
                    break;
                default:
                    break;
            }
        }
    }

    pir_isel_compute_demanded_bits32(fn, NULL, NULL, c->val_demanded);
}

static bool i386_is_loop_inv_op(const I386ISelCtx *c, const PirOperand *op, uint32_t loop_blk) {
    if (op->kind != PIR_OPER_VAL) return true;
    PirValueId v = op->u.val;
    if (v >= c->fn->values.len) return false;
    if (c->val_def_blk[v] == loop_blk) return false;
    const PirBlock *blk = &c->fn->blocks.data[loop_blk];
    for (uint32_t p = 0u; p < blk->params.len; ++p) {
        if (blk->params.data[p] == v) return false;
    }
    return true;
}

static bool i386_trace_iv_inc(const I386ISelCtx *c, uint32_t loop_blk, PirValueId iv_val,
                              PirValueId cand, PirInstId *out_inc, PirInstId *out_trunc,
                              PirInstId *out_ext, uint8_t *out_trunc_w) {
    *out_inc = PIR_INVALID_ID;
    *out_trunc = PIR_INVALID_ID;
    *out_ext = PIR_INVALID_ID;
    *out_trunc_w = 4u;
    PirValueId cur = cand;
    if (cur >= c->fn->values.len || c->val_def_blk[cur] != loop_blk) return false;
    uint32_t di = c->val_def_inst[cur];
    if (di == PIR_INVALID_ID) return false;
    const PirInst *d = &c->fn->insts.data[di];
    if (d->op == PIR_OP_ZEXT && d->operands[0].kind == PIR_OPER_VAL) {
        *out_ext = di;
        *out_trunc_w = i386_val_width(d->operands[0].type);
        cur = d->operands[0].u.val;
        if (cur >= c->fn->values.len || c->val_def_blk[cur] != loop_blk) return false;
        di = c->val_def_inst[cur];
        if (di == PIR_INVALID_ID) return false;
        d = &c->fn->insts.data[di];
    }
    if (d->op == PIR_OP_TRUNC && d->operands[0].kind == PIR_OPER_VAL) {
        *out_trunc = di;
        uint8_t tw = i386_val_width(d->ty);
        if (tw < *out_trunc_w) *out_trunc_w = tw;
        cur = d->operands[0].u.val;
        if (cur >= c->fn->values.len || c->val_def_blk[cur] != loop_blk) return false;
        di = c->val_def_inst[cur];
        if (di == PIR_INVALID_ID) return false;
        d = &c->fn->insts.data[di];
    }
    if (d->op == PIR_OP_ADD && (d->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) == 0u) {
        uint32_t cv = 0u;
        if (d->operands[0].kind == PIR_OPER_VAL && d->operands[0].u.val == iv_val &&
            i386_eval_const_u32(c, &d->operands[1], &cv) && cv == 1u) {
            *out_inc = di;
            return true;
        }
        if (d->operands[1].kind == PIR_OPER_VAL && d->operands[1].u.val == iv_val &&
            i386_eval_const_u32(c, &d->operands[0], &cv) && cv == 1u) {
            *out_inc = di;
            return true;
        }
    }
    return false;
}

static void i386_analyze_loop_sr(I386ISelCtx *c) {
    const PirFunction *fn = c->fn;
    uint32_t nb = fn->blocks.len;
    uint32_t ni = fn->insts.len;
    uint32_t nv = fn->values.len;

    c->blk_sr      = nb ? (I386LoopSR *)calloc(nb, sizeof(I386LoopSR)) : NULL;
    c->inst_sr_ptr = (uint8_t *)calloc((size_t)ni + 1u, sizeof(uint8_t));
    if ((nb && !c->blk_sr) || !c->inst_sr_ptr) abort();

    uint32_t *pred_cnt = nb ? (uint32_t *)calloc(nb, sizeof(uint32_t)) : NULL;
    if (nb && !pred_cnt) abort();
    for (uint32_t b = 0u; b < nb; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        if (blk->insts.len == 0u) continue;
        const PirInst *term = &fn->insts.data[blk->insts.data[blk->insts.len - 1u]];
        uint32_t nt = (term->op == PIR_OP_BR || term->op == PIR_OP_INVOKE ||
                       term->op == PIR_OP_INVOKE_INDIRECT) ? 2u
                    : (term->op == PIR_OP_JMP || term->op == PIR_OP_SWITCH) ? 1u : 0u;
        for (uint32_t t = 0u; t < nt; ++t) {
            if (term->targets[t].target < nb) pred_cnt[term->targets[t].target]++;
        }
        for (uint32_t k = 0u; k < term->switch_case_count; ++k) {
            if (term->switch_cases[k].target.target < nb) {
                pred_cnt[term->switch_cases[k].target.target]++;
            }
        }
    }

    for (uint32_t b = 0u; b < nb; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        if (blk->insts.len < 2u || blk->params.len == 0u) continue;
        PirInstId br_iid = blk->insts.data[blk->insts.len - 1u];
        const PirInst *br = &fn->insts.data[br_iid];
        if (br->op != PIR_OP_BR || br->operands[0].kind != PIR_OPER_VAL) continue;

        int back_side = -1;
        uint32_t back_blk = b;
        const PirBranchTarget *back_bt = NULL;
        for (int side = 0; side < 2; ++side) {
            uint32_t tgt = br->targets[side].target;
            if (tgt == b) {
                back_side = side; back_blk = b; back_bt = &br->targets[side]; break;
            }
            if (tgt < nb && pred_cnt[tgt] == 1u && br->targets[side].arg_count == 0u) {
                const PirBlock *tb = &fn->blocks.data[tgt];
                if (tb->insts.len == 1u) {
                    const PirInst *tj = &fn->insts.data[tb->insts.data[0]];
                    if (tj->op == PIR_OP_JMP && tj->targets[0].target == b) {
                        back_side = side; back_blk = tgt; back_bt = &tj->targets[0]; break;
                    }
                }
            }
        }
        if (back_side < 0 || !back_bt || back_bt->arg_count != blk->params.len) continue;

        PirValueId cond_v = br->operands[0].u.val;
        uint32_t cmp_iid = (cond_v < nv) ? c->val_def_inst[cond_v] : PIR_INVALID_ID;
        if (cmp_iid == PIR_INVALID_ID || c->val_def_blk[cond_v] != b || c->val_uses[cond_v] != 1u) continue;
        const PirInst *cmp = &fn->insts.data[cmp_iid];
        if (!i386_is_int_cmp(cmp->op) || i386_val_width(cmp->ty) != 4u) continue;

        bool exit_on_true = (back_side == 1);
        PirOpcode cont_op = exit_on_true ? (PirOpcode)0 : cmp->op;
        if (exit_on_true) {
            switch ((unsigned)cmp->op) {
                case PIR_OP_CMP_GE_S: cont_op = PIR_OP_CMP_LT_S; break;
                case PIR_OP_CMP_LE_S: cont_op = PIR_OP_CMP_GT_S; break;
                case PIR_OP_CMP_GE_U: cont_op = PIR_OP_CMP_LT_U; break;
                case PIR_OP_CMP_LE_U: cont_op = PIR_OP_CMP_GT_U; break;
                case PIR_OP_CMP_EQ:   cont_op = PIR_OP_CMP_NE;   break;
                case PIR_OP_CMP_NE:   cont_op = PIR_OP_CMP_EQ;   break;
                default: continue;
            }
        }
        if (cont_op != PIR_OP_CMP_LT_S && cont_op != PIR_OP_CMP_LT_U &&
            cont_op != PIR_OP_CMP_GT_S && cont_op != PIR_OP_CMP_GT_U) continue;

        int iv_p = -1;
        PirInstId inc_iid = PIR_INVALID_ID, trunc_iid = PIR_INVALID_ID, ext_iid = PIR_INVALID_ID;
        PirOperand bound_op;
        memset(&bound_op, 0, sizeof(bound_op));

        for (uint32_t p = 0u; p < blk->params.len; ++p) {
            PirValueId pval = blk->params.data[p];
            if (back_bt->args[p].kind != PIR_OPER_VAL) continue;
            PirValueId bval = back_bt->args[p].u.val;
            PirInstId ii = PIR_INVALID_ID, ti = PIR_INVALID_ID, ei = PIR_INVALID_ID;
            uint8_t tw = 4u;
            if (!i386_trace_iv_inc(c, b, pval, bval, &ii, &ti, &ei, &tw)) continue;

            bool is_lt = (cont_op == PIR_OP_CMP_LT_S || cont_op == PIR_OP_CMP_LT_U);
            const PirOperand *iv_side = is_lt ? &cmp->operands[0] : &cmp->operands[1];
            const PirOperand *bd_side = is_lt ? &cmp->operands[1] : &cmp->operands[0];
            if (iv_side->kind != PIR_OPER_VAL || iv_side->u.val != bval) continue;
            if (!i386_is_loop_inv_op(c, bd_side, b)) continue;
            if (!i386_op_is_nonneg_i32(c, bd_side)) continue;
            if (tw < 4u && !i386_op_fits_uwidth(c, bd_side, tw)) continue;

            bool all_zero = true;
            uint32_t ext_in = 0u;
            for (uint32_t ob = 0u; ob < nb && all_zero; ++ob) {
                const PirBlock *oblk = &fn->blocks.data[ob];
                for (uint32_t j = 0u; j < oblk->insts.len && all_zero; ++j) {
                    const PirInst *oi = &fn->insts.data[oblk->insts.data[j]];
                    uint32_t nt = (oi->op == PIR_OP_BR || oi->op == PIR_OP_INVOKE ||
                                   oi->op == PIR_OP_INVOKE_INDIRECT) ? 2u
                                : (oi->op == PIR_OP_JMP || oi->op == PIR_OP_SWITCH) ? 1u : 0u;
                    for (uint32_t t = 0u; t < nt; ++t) {
                        if (oi->targets[t].target == b) {
                            if (&oi->targets[t] == back_bt) continue;
                            ext_in++;
                            uint32_t cv = 0u;
                            if (p >= oi->targets[t].arg_count ||
                                !i386_eval_const_u32(c, &oi->targets[t].args[p], &cv) || cv != 0u) {
                                all_zero = false;
                            }
                        }
                    }
                    for (uint32_t k = 0u; k < oi->switch_case_count; ++k) {
                        if (oi->switch_cases[k].target.target == b) { ext_in++; all_zero = false; }
                    }
                }
            }
            if (!all_zero || ext_in == 0u) continue;

            iv_p = (int)p;
            inc_iid = ii; trunc_iid = ti; ext_iid = ei;
            bound_op = *bd_side;
            break;
        }
        if (iv_p < 0) continue;

        PirValueId iv_val = blk->params.data[(uint32_t)iv_p];
        PirValueId bval   = back_bt->args[(uint32_t)iv_p].u.val;

        I386LoopSR sr;
        memset(&sr, 0, sizeof(sr));
        sr.hdr_blk      = b;
        sr.back_blk     = back_blk;
        sr.exit_on_true = exit_on_true;
        sr.iv_param_idx = (uint32_t)iv_p;
        sr.iv_val       = iv_val;
        sr.inc_iid      = inc_iid;
        sr.trunc_iid    = trunc_iid;
        sr.ext_iid      = ext_iid;
        sr.cmp_iid      = cmp_iid;
        sr.br_iid       = br_iid;
        sr.bound_op     = bound_op;

        uint32_t iv_sr_uses = 0u;
        for (uint32_t j = 0u; j < blk->insts.len && sr.num_ptrs < I386_MAX_LOOP_SR_PTRS; ++j) {
            PirInstId piid = blk->insts.data[j];
            const PirInst *pi = &fn->insts.data[piid];
            if (pi->op != PIR_OP_PTR_ADD || c->inst_fused[piid]) continue;
            if (!i386_is_loop_inv_op(c, &pi->operands[0], b)) continue;
            if (pi->operands[1].kind != PIR_OPER_VAL) continue;

            PirValueId off_v = pi->operands[1].u.val;
            PirInstId shl_iid = PIR_INVALID_ID, mul_iid = PIR_INVALID_ID;
            uint8_t sh = 0u;
            bool has_mul = false;
            PirOperand inv_op;
            memset(&inv_op, 0, sizeof(inv_op));

            bool matched = false;
            if (off_v == iv_val) {
                matched = true;
            } else if (c->val_def_blk[off_v] == b && c->val_def_inst[off_v] != PIR_INVALID_ID) {
                uint32_t di = c->val_def_inst[off_v];
                const PirInst *d = &fn->insts.data[di];
                PirValueId cur = off_v;
                if (d->op == PIR_OP_SHL && d->operands[0].kind == PIR_OPER_VAL &&
                    (d->flags & PIR_FLAG_TRAP) == 0u) {
                    uint32_t sc = 0u;
                    if (i386_eval_const_u32(c, &d->operands[1], &sc) && sc >= 1u && sc <= 3u) {
                        sh = (uint8_t)sc; shl_iid = di; cur = d->operands[0].u.val;
                    }
                }
                if (cur == iv_val) {
                    matched = true;
                } else if (c->val_def_blk[cur] == b && c->val_def_inst[cur] != PIR_INVALID_ID) {
                    uint32_t mi = c->val_def_inst[cur];
                    const PirInst *m = &fn->insts.data[mi];
                    if (m->op == PIR_OP_MUL && (m->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) == 0u) {
                        if (m->operands[0].kind == PIR_OPER_VAL && m->operands[0].u.val == iv_val &&
                            i386_is_loop_inv_op(c, &m->operands[1], b)) {
                            has_mul = true; inv_op = m->operands[1]; mul_iid = mi; matched = true;
                        } else if (m->operands[1].kind == PIR_OPER_VAL && m->operands[1].u.val == iv_val &&
                                   i386_is_loop_inv_op(c, &m->operands[0], b)) {
                            has_mul = true; inv_op = m->operands[0]; mul_iid = mi; matched = true;
                        }
                    }
                }
            }
            if (!matched) continue;

            I386PtrSR *ps = &sr.ptrs[sr.num_ptrs++];
            ps->ptr_iid     = piid;
            ps->shl_iid     = shl_iid;
            ps->mul_iid     = mul_iid;
            ps->base_op     = pi->operands[0];
            ps->has_mul_inv = has_mul;
            ps->inv_op      = inv_op;
            ps->shift       = sh;
            ps->ptr_vreg    = new_gp(c);
            ps->stride_vreg = has_mul ? new_gp(c) : MVREG_NONE;
        }

        uint32_t *shl_sr_uses = (uint32_t *)calloc(sr.num_ptrs + 1u, sizeof(uint32_t));
        if (!shl_sr_uses) abort();
        for (uint32_t k = 0u; k < sr.num_ptrs; ++k) {
            if (sr.ptrs[k].shl_iid != PIR_INVALID_ID) {
                for (uint32_t m = 0u; m < sr.num_ptrs; ++m) {
                    if (sr.ptrs[m].shl_iid == sr.ptrs[k].shl_iid) shl_sr_uses[k]++;
                }
            }
        }
        /* Pass 1: register SR pointers, fuse direct-mem PTR_ADDs and dead SHLs. */
        for (uint32_t k = 0u; k < sr.num_ptrs; ++k) {
            PirInstId piid = sr.ptrs[k].ptr_iid;
            c->inst_sr_ptr[piid] = (uint8_t)(k + 1u);
            /* If every use of this SR'd PTR_ADD is a direct LOAD/STORE pointer in block b,
             * fuse the PTR_ADD completely so LOAD/STORE uses ptr_vreg directly with zero copy! */
            PirValueId pv = fn->insts.data[piid].results[0];
            if (pv != PIR_INVALID_ID && c->val_uses[pv] > 0u) {
                uint32_t mem_uses = 0u;
                for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                    const PirInst *ui = &fn->insts.data[blk->insts.data[j]];
                    if (ui->op == PIR_OP_LOAD && ui->operands[0].kind == PIR_OPER_VAL &&
                        ui->operands[0].u.val == pv) {
                        mem_uses++;
                    } else if (ui->op == PIR_OP_STORE && ui->operands[1].kind == PIR_OPER_VAL &&
                               ui->operands[1].u.val == pv) {
                        mem_uses++;
                    }
                }
                if (mem_uses == c->val_uses[pv]) {
                    c->inst_fused[piid] = 1u;
                }
            }
            PirInstId si = sr.ptrs[k].shl_iid;
            PirInstId mi = sr.ptrs[k].mul_iid;
            if (si == PIR_INVALID_ID && mi == PIR_INVALID_ID) {
                iv_sr_uses++;
            } else if (si != PIR_INVALID_ID) {
                PirValueId sv = fn->insts.data[si].results[0];
                if (sv != PIR_INVALID_ID && c->val_uses[sv] == shl_sr_uses[k] && !c->inst_fused[si]) {
                    c->inst_fused[si] = 1u;
                    if (mi == PIR_INVALID_ID) {
                        iv_sr_uses++;
                    }
                }
            }
        }
        /* Pass 2: fuse a shared mul(iv, inv) only when ALL of its users are eliminated by SR
         * (counting each distinct fused shl user once, plus direct mul->ptr_add users). */
        for (uint32_t k = 0u; k < sr.num_ptrs; ++k) {
            PirInstId mi = sr.ptrs[k].mul_iid;
            if (mi == PIR_INVALID_ID || c->inst_fused[mi]) continue;
            PirValueId mv = fn->insts.data[mi].results[0];
            if (mv == PIR_INVALID_ID) continue;
            uint32_t dead_mul_uses = 0u;
            for (uint32_t m = 0u; m < sr.num_ptrs; ++m) {
                if (sr.ptrs[m].mul_iid != mi) continue;
                PirInstId msi = sr.ptrs[m].shl_iid;
                if (msi == PIR_INVALID_ID) {
                    dead_mul_uses++;
                } else if (c->inst_fused[msi]) {
                    bool seen = false;
                    for (uint32_t q = 0u; q < m; ++q) {
                        if (sr.ptrs[q].mul_iid == mi && sr.ptrs[q].shl_iid == msi) {
                            seen = true;
                            break;
                        }
                    }
                    if (!seen) dead_mul_uses++;
                }
            }
            if (dead_mul_uses == c->val_uses[mv]) {
                c->inst_fused[mi] = 1u;
                iv_sr_uses++;
            }
        }
        free(shl_sr_uses);

        bool iv_dead = (c->val_uses[iv_val] == iv_sr_uses + 1u);
        if (iv_dead) {
            PirValueId inc_v = fn->insts.data[inc_iid].results[0];
            bool chain_ok = true;
            if (trunc_iid != PIR_INVALID_ID) {
                if (c->val_uses[inc_v] != 1u) chain_ok = false;
                PirValueId tr_v = fn->insts.data[trunc_iid].results[0];
                if (ext_iid != PIR_INVALID_ID) {
                    if (c->val_uses[tr_v] != 1u) chain_ok = false;
                } else {
                    if (tr_v != bval || c->val_uses[tr_v] != 2u) chain_ok = false;
                }
            } else if (ext_iid != PIR_INVALID_ID) {
                if (c->val_uses[inc_v] != 1u) chain_ok = false;
            }
            if (bval != PIR_INVALID_ID && c->val_uses[bval] != 2u) chain_ok = false;

            if (chain_ok) {
                sr.countdown = true;
                sr.rem_vreg  = new_gp(c);
                c->inst_fused[inc_iid] = 1u;
                if (trunc_iid != PIR_INVALID_ID) c->inst_fused[trunc_iid] = 1u;
                if (ext_iid != PIR_INVALID_ID)   c->inst_fused[ext_iid]   = 1u;
            }
        }

        if (sr.num_ptrs > 0u || sr.countdown) {
            sr.active = true;
            c->blk_sr[b] = sr;
        }
    }
    free(pred_cnt);
}

static bool i386_ops_same_val_or_imm(const PirOperand *a, const PirOperand *b) {
    if (a->kind != b->kind) return false;
    if (a->kind == PIR_OPER_VAL) return a->u.val == b->u.val;
    if (a->kind == PIR_OPER_IMM_INT) return pir_isel_eval_imm_u32(a) == pir_isel_eval_imm_u32(b);
    return false;
}

static void i386_vreg_spec(PirType ty, MRegClass *out_rc, uint8_t *out_bytes) {
    if (pir_isel_is_fp_type(ty)) {
        *out_rc = MREG_CLASS_FP; *out_bytes = i386_val_width(ty);
    } else {
        *out_rc = MREG_CLASS_GP; *out_bytes = 4u;
    }
}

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
    ctx.sret_ptr_vreg  = MVREG_NONE;
    ctx.div_chk_blk    = UINT32_MAX;
    ctx.div_chk_val    = PIR_INVALID_ID;

    uint32_t nblks = fn->blocks.len;
    PirIselFuncMaps maps;
    pir_isel_init_func_maps(out_mf, fn, i386_vreg_spec, true, PIR_ISEL_ALLOCA_BY_VAL, 4u, &maps);
    ctx.val_vreg    = maps.val_vreg;
    ctx.alloca_slot = maps.alloca_slot;
    ctx.blk_map     = maps.blk_map;

    /* Build O(N) def/use & fusion metadata. */
    uint32_t nvals = fn->values.len;
    uint32_t ninsts = fn->insts.len;
    ctx.val_def_inst    = (uint32_t *)malloc(((size_t)nvals + 1u) * sizeof(uint32_t));
    ctx.val_def_blk     = (uint32_t *)malloc(((size_t)nvals + 1u) * sizeof(uint32_t));
    ctx.val_uses        = (uint32_t *)calloc((size_t)nvals + 1u, sizeof(uint32_t));
    ctx.inst_fused      = (uint8_t *)calloc((size_t)ninsts + 1u, sizeof(uint8_t));
    ctx.load_signed_ext = (uint8_t *)calloc((size_t)ninsts + 1u, sizeof(uint8_t));
    ctx.or_rotr_sh      = (uint8_t *)calloc((size_t)ninsts + 1u, sizeof(uint8_t));
    ctx.or_rotr_src     = (PirValueId *)malloc(((size_t)ninsts + 1u) * sizeof(PirValueId));
    ctx.cmp_is_test_ri  = (uint8_t *)calloc((size_t)ninsts + 1u, sizeof(uint8_t));
    ctx.cmp_test_x      = (PirValueId *)malloc(((size_t)ninsts + 1u) * sizeof(PirValueId));
    ctx.cmp_test_mask   = (uint32_t *)calloc((size_t)ninsts + 1u, sizeof(uint32_t));
    ctx.div_pair_iid    = (PirInstId *)malloc(((size_t)ninsts + 1u) * sizeof(PirInstId));
    uint32_t *ptr_folded  = (uint32_t *)calloc((size_t)ninsts + 1u, sizeof(uint32_t));
    uint8_t  *val_is_base = (uint8_t *)calloc((size_t)nvals + 1u, sizeof(uint8_t));
    if (!ctx.val_def_inst || !ctx.val_def_blk || !ctx.val_uses ||
        !ctx.inst_fused || !ctx.load_signed_ext || !ctx.or_rotr_sh || !ctx.or_rotr_src ||
        !ctx.cmp_is_test_ri || !ctx.cmp_test_x || !ctx.cmp_test_mask ||
        !ctx.div_pair_iid || !ptr_folded || !val_is_base) abort();
    for (uint32_t v = 0u; v < nvals; ++v) {
        ctx.val_def_inst[v] = PIR_INVALID_ID;
        ctx.val_def_blk[v]  = PIR_INVALID_ID;
    }
    for (uint32_t i = 0u; i <= ninsts; ++i) {
        ctx.or_rotr_src[i]  = PIR_INVALID_ID;
        ctx.cmp_test_x[i]   = PIR_INVALID_ID;
        ctx.div_pair_iid[i] = PIR_INVALID_ID;
    }
    for (uint32_t b = 0u; b < nblks; ++b) {
        const PirBlock *pb = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < pb->insts.len; ++j) {
            uint32_t ii = pb->insts.data[j];
            const PirInst *in = &fn->insts.data[ii];
            uint32_t rc = pir_inst_result_count(in);
            for (uint32_t r = 0u; r < rc; ++r) {
                PirValueId rv = pir_inst_result(in, r);
                if (rv != PIR_INVALID_ID) {
                    ctx.val_def_inst[rv] = ii;
                    ctx.val_def_blk[rv]  = b;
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
    for (uint32_t b = 0u; b < nblks; ++b) {
        const PirBlock *pb = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < pb->insts.len; ++j) {
            uint32_t ii = pb->insts.data[j];
            const PirInst *in = &fn->insts.data[ii];
            if (in->op == PIR_OP_SEXT && in->operands[0].kind == PIR_OPER_VAL) {
                PirValueId sv = in->operands[0].u.val;
                uint32_t di = ctx.val_def_inst[sv];
                if (di != PIR_INVALID_ID && ctx.val_def_blk[sv] == b && ctx.val_uses[sv] == 1u) {
                    const PirInst *ld = &fn->insts.data[di];
                    if (ld->op == PIR_OP_LOAD && !pir_isel_is_fp_type(ld->ty) &&
                        i386_val_width(ld->ty) < 4u) {
                        ctx.load_signed_ext[di] = 1u;
                    }
                }
            }
            if ((in->op == PIR_OP_LOAD || in->op == PIR_OP_STORE)) {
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
                                                           INT32_MIN, INT32_MAX,
                                                           i386_ptr_stop_sr, NULL, &ctx, &chain);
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
            /* Recognize 32-bit rotr: OR(SHR(x, n), SHL(x, 32-n)) -> ROR. */
            if (in->op == PIR_OP_OR && i386_val_width(in->ty) == 4u &&
                in->operands[0].kind == PIR_OPER_VAL && in->operands[1].kind == PIR_OPER_VAL) {
                PirValueId v0 = in->operands[0].u.val, v1 = in->operands[1].u.val;
                uint32_t i0 = ctx.val_def_inst[v0], i1 = ctx.val_def_inst[v1];
                if (i0 != PIR_INVALID_ID && i1 != PIR_INVALID_ID && i0 != i1 &&
                    ctx.val_def_blk[v0] == b && ctx.val_def_blk[v1] == b &&
                    ctx.val_uses[v0] == 1u && ctx.val_uses[v1] == 1u &&
                    !ctx.inst_fused[i0] && !ctx.inst_fused[i1]) {
                    const PirInst *a0 = &fn->insts.data[i0], *a1 = &fn->insts.data[i1];
                    const PirInst *sr_i = NULL, *sl_i = NULL;
                    if (a0->op == PIR_OP_SHR && a1->op == PIR_OP_SHL) { sr_i = a0; sl_i = a1; }
                    else if (a1->op == PIR_OP_SHR && a0->op == PIR_OP_SHL) { sr_i = a1; sl_i = a0; }
                    if (sr_i && sl_i && i386_val_width(sr_i->ty) == 4u && i386_val_width(sl_i->ty) == 4u &&
                        (sr_i->flags & PIR_FLAG_TRAP) == 0u && (sl_i->flags & PIR_FLAG_TRAP) == 0u &&
                        sr_i->operands[0].kind == PIR_OPER_VAL && sl_i->operands[0].kind == PIR_OPER_VAL &&
                        sr_i->operands[0].u.val == sl_i->operands[0].u.val) {
                        uint32_t rsh = 0u, lsh = 0u;
                        if (i386_eval_const_u32(&ctx, &sr_i->operands[1], &rsh) &&
                            i386_eval_const_u32(&ctx, &sl_i->operands[1], &lsh) &&
                            rsh >= 1u && rsh <= 31u && rsh + lsh == 32u) {
                            ctx.inst_fused[i0]  = 1u;
                            ctx.inst_fused[i1]  = 1u;
                            ctx.or_rotr_sh[ii]  = (uint8_t)rsh;
                            ctx.or_rotr_src[ii] = sr_i->operands[0].u.val;
                        }
                    }
                }
            }
            /* Pair same-block DIV + REM (or REM + DIV) with identical operands into ONE idiv/div! */
            if ((in->op == PIR_OP_DIV_S || in->op == PIR_OP_DIV_U ||
                 in->op == PIR_OP_REM_S || in->op == PIR_OP_REM_U) && !ctx.inst_fused[ii]) {
                PirOpcode want = (in->op == PIR_OP_DIV_S) ? PIR_OP_REM_S
                               : (in->op == PIR_OP_DIV_U) ? PIR_OP_REM_U
                               : (in->op == PIR_OP_REM_S) ? PIR_OP_DIV_S : PIR_OP_DIV_U;
                for (uint32_t k = j + 1u; k < pb->insts.len; ++k) {
                    uint32_t ki = pb->insts.data[k];
                    const PirInst *kn = &fn->insts.data[ki];
                    if (kn->op == want && !ctx.inst_fused[ki] &&
                        i386_val_width(kn->ty) == i386_val_width(in->ty) &&
                        pir_isel_div_rem_flags_compat(
                            in->op == PIR_OP_DIV_S || in->op == PIR_OP_REM_S,
                            in->flags, kn->flags) &&
                        i386_ops_same_val_or_imm(&kn->operands[0], &in->operands[0]) &&
                        i386_ops_same_val_or_imm(&kn->operands[1], &in->operands[1])) {
                        ctx.div_pair_iid[ii] = ki;
                        ctx.inst_fused[ki]   = 1u;
                        break;
                    }
                }
            }
            if ((in->op == PIR_OP_BR || in->op == PIR_OP_SELECT) &&
                in->operands[0].kind == PIR_OPER_VAL) {
                PirValueId cv = in->operands[0].u.val;
                uint32_t di = ctx.val_def_inst[cv];
                if (di != PIR_INVALID_ID && ctx.val_def_blk[cv] == b && ctx.val_uses[cv] == 1u) {
                    const PirInst *cmp = &fn->insts.data[di];
                    if (i386_is_int_cmp(cmp->op) || (in->op == PIR_OP_BR && i386_is_fp_cmp(cmp->op))) {
                        ctx.inst_fused[di] = 1u;
                        /* Fuse CMP_EQ/NE(AND(x, mask), 0) -> TEST x, mask! */
                        if ((cmp->op == PIR_OP_CMP_EQ || cmp->op == PIR_OP_CMP_NE) &&
                            cmp->operands[1].kind == PIR_OPER_IMM_INT &&
                            i386_ext_imm32(&cmp->operands[1], i386_val_width(cmp->ty), false) == 0u &&
                            cmp->operands[0].kind == PIR_OPER_VAL) {
                            PirValueId av = cmp->operands[0].u.val;
                            uint32_t ai = ctx.val_def_inst[av];
                            if (ai != PIR_INVALID_ID && ctx.val_def_blk[av] == b &&
                                ctx.val_uses[av] == 1u && !ctx.inst_fused[ai] &&
                                fn->insts.data[ai].op == PIR_OP_AND) {
                                const PirInst *an = &fn->insts.data[ai];
                                uint32_t mask = 0u;
                                const PirOperand *xop = NULL;
                                if (i386_eval_const_u32(&ctx, &an->operands[1], &mask)) xop = &an->operands[0];
                                else if (i386_eval_const_u32(&ctx, &an->operands[0], &mask)) xop = &an->operands[1];
                                uint8_t cw = i386_val_width(cmp->ty);
                                uint32_t wmask = (cw == 1u) ? 0xFFu : (cw == 2u) ? 0xFFFFu : 0xFFFFFFFFu;
                                if (xop && xop->kind == PIR_OPER_VAL) {
                                    ctx.inst_fused[ai]     = 1u;
                                    ctx.cmp_is_test_ri[di] = 1u;
                                    ctx.cmp_test_x[di]     = xop->u.val;
                                    ctx.cmp_test_mask[di]  = mask & wmask;
                                }
                            }
                        }
                    }
                }
            }
        }
    }
    /* Suppress PTR_ADD chain / ALLOCA_PTR whose every use folded into LOAD/STORE. */
    for (uint32_t pass = 0u; pass < 8u; ++pass) {
        bool prog = false;
        for (uint32_t ii = 0u; ii < ninsts; ++ii) {
            if (ctx.inst_fused[ii]) continue;
            const PirInst *pa = &fn->insts.data[ii];
            if (pa->op == PIR_OP_PTR_ADD && pa->results[0] != PIR_INVALID_ID &&
                !val_is_base[pa->results[0]] &&
                ctx.val_uses[pa->results[0]] > 0u &&
                ptr_folded[ii] == ctx.val_uses[pa->results[0]]) {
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
        const PirInst *pa = &fn->insts.data[ii];
        if (pa->op == PIR_OP_ALLOCA_PTR && pa->results[0] != PIR_INVALID_ID &&
            !val_is_base[pa->results[0]] &&
            ctx.val_uses[pa->results[0]] > 0u &&
            ptr_folded[ii] == ctx.val_uses[pa->results[0]]) {
            ctx.inst_fused[ii] = 1u;
        }
    }
    free(ptr_folded);
    free(val_is_base);

    i386_analyze_demand_and_ranges(&ctx);
    i386_analyze_loop_sr(&ctx);

    /* Fold variable-index PTR_ADD (and its SHL scale 1..3) into SIB LOAD/imm-STORE/fp-STORE/LEA_IDX. */
    {
        uint32_t *sib_pa_folded = (uint32_t *)calloc((size_t)ninsts + 1u, sizeof(uint32_t));
        uint32_t *shl_folded    = (uint32_t *)calloc((size_t)ninsts + 1u, sizeof(uint32_t));
        if (!sib_pa_folded || !shl_folded) abort();

        for (uint32_t b = 0u; b < nblks; ++b) {
            const PirBlock *pb = &fn->blocks.data[b];
            for (uint32_t j = 0u; j < pb->insts.len; ++j) {
                uint32_t ii = pb->insts.data[j];
                const PirInst *in = &fn->insts.data[ii];
                bool is_sib_load = (in->op == PIR_OP_LOAD);
                bool is_sib_store = (in->op == PIR_OP_STORE &&
                                     (pir_isel_is_fp_type(in->ty) || in->operands[0].kind == PIR_OPER_IMM_INT));
                if (!is_sib_load && !is_sib_store) continue;
                const PirOperand *po = is_sib_load ? &in->operands[0] : &in->operands[1];
                MVReg mb = MVREG_NONE, mi = MVREG_NONE;
                uint8_t msc = 0u;
                int64_t md = 0;
                if (i386_resolve_sib_addr(&ctx, po, &mb, &mi, &msc, &md)) {
                    uint32_t pdi = ctx.val_def_inst[po->u.val];
                    if (pdi != PIR_INVALID_ID && !ctx.inst_fused[pdi]) {
                        sib_pa_folded[pdi]++;
                    }
                }
            }
        }
        /* Only fuse a SIB PTR_ADD if all its uses folded AND its base/index defs are not
         * themselves being fused in this same sweep. */
        for (uint32_t ii = 0u; ii < ninsts; ++ii) {
            const PirInst *pa = &fn->insts.data[ii];
            if (pa->op == PIR_OP_PTR_ADD && !ctx.inst_fused[ii] &&
                pa->results[0] != PIR_INVALID_ID &&
                ctx.val_def_inst[pa->results[0]] == ii &&
                ctx.val_uses[pa->results[0]] > 0u &&
                sib_pa_folded[ii] == ctx.val_uses[pa->results[0]]) {
                uint32_t bdi = ctx.val_def_inst[pa->operands[0].u.val];
                uint32_t odi = ctx.val_def_inst[pa->operands[1].u.val];
                if ((bdi != PIR_INVALID_ID && (ctx.inst_fused[bdi] || sib_pa_folded[bdi] > 0u)) ||
                    (odi != PIR_INVALID_ID && (ctx.inst_fused[odi] || sib_pa_folded[odi] > 0u))) {
                    continue;
                }
                ctx.inst_fused[ii] = 1u;
            }
        }
        /* Suppress SHL(idx, 1..3) whose every live use is a SIB PTR_ADD (fused or LEA_IDX).
         * Must iterate live block instructions only (fn->insts retains dead/removed insts). */
        for (uint32_t b = 0u; b < nblks; ++b) {
            const PirBlock *pb = &fn->blocks.data[b];
            for (uint32_t j = 0u; j < pb->insts.len; ++j) {
                uint32_t ii = pb->insts.data[j];
                const PirInst *pa = &fn->insts.data[ii];
                if (pa->op != PIR_OP_PTR_ADD || (ctx.inst_sr_ptr && ctx.inst_sr_ptr[ii] != 0u)) continue;
                if (pa->operands[0].kind != PIR_OPER_VAL || pa->operands[1].kind != PIR_OPER_VAL) continue;
                PirValueId bvid = pa->operands[0].u.val;
                if (ctx.alloca_slot[bvid] != UINT32_MAX || i386_def_is_fused(&ctx, bvid)) continue;
                PirValueId iv = PIR_INVALID_ID;
                uint8_t sc = 0u;
                uint32_t sdi = PIR_INVALID_ID;
                if (i386_match_shl_scale(&ctx, &pa->operands[1], &iv, &sc, &sdi) && !ctx.inst_fused[sdi]) {
                    shl_folded[sdi]++;
                }
            }
        }
        for (uint32_t ii = 0u; ii < ninsts; ++ii) {
            const PirInst *sh = &fn->insts.data[ii];
            if (sh->op == PIR_OP_SHL && !ctx.inst_fused[ii] &&
                sh->results[0] != PIR_INVALID_ID &&
                ctx.val_def_inst[sh->results[0]] == ii &&
                ctx.val_uses[sh->results[0]] > 0u &&
                shl_folded[ii] == ctx.val_uses[sh->results[0]]) {
                ctx.inst_fused[ii] = 1u;
            }
        }
        free(sib_pa_folded);
        free(shl_folded);
    }

    /* Lower incoming parameters in entry block (all on stack starting at [ebp + 8]). */
    ctx.cur_mblk = ctx.blk_map[0];
    bool is_sret_pop4 = (fn->cabi_ret.kind == PIR_CABI_RET_SRET_RAX);

    uint32_t np = fn->param_count;
    uint8_t  *pw   = np ? (uint8_t *)calloc(np, sizeof(uint8_t)) : NULL;
    bool     *pfp  = np ? (bool *)calloc(np, sizeof(bool)) : NULL;
    uint64_t *pbv  = np ? (uint64_t *)calloc(np, sizeof(uint64_t)) : NULL;
    int64_t  *poff = np ? (int64_t *)calloc(np, sizeof(int64_t)) : NULL;
    uint64_t *psz  = np ? (uint64_t *)calloc(np, sizeof(uint64_t)) : NULL;
    if (np && (!pw || !pfp || !pbv || !poff || !psz)) abort();

    for (uint32_t i = 0u; i < np; ++i) {
        const PirParamDecl *pd = &fn->params[i];
        pw[i]  = i386_val_width(pd->type);
        pfp[i] = pir_isel_is_fp_type(pd->type);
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
        const PirParamDecl *pd = &fn->params[i];
        MVReg pv = ctx.val_vreg[pd->val_id];
        if (pbv[i] > 0u) {
            emit(&ctx, minst_make_2(MI_INARG_ADDR, 4u, 0u, mop_vreg_def(pv), mop_imm(poff[i])));
        } else {
            emit(&ctx, minst_make_2(MI_LOAD_INARG, pfp[i] ? pw[i] : 4u, 0u,
                mop_vreg_def(pv), mop_imm(poff[i])));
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
        ctx.cur_pblk = b;
        ctx.cur_mblk = ctx.blk_map[b];
        const PirBlock *pb = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < pb->insts.len && ctx.ok; ++j) {
            uint32_t ii = pb->insts.data[j];
            const PirInst *pi = &fn->insts.data[ii];
            uint32_t m0 = out_mf->blocks.data[ctx.cur_mblk].insts.len;
            select_inst(&ctx, b, ii, pi);
            if ((pi->flags & PIR_FLAG_VOLATILE) != 0u ||
                pi->op == PIR_OP_ATOMIC_LOAD || pi->op == PIR_OP_ATOMIC_STORE) {
                MBlock *mb = &out_mf->blocks.data[ctx.cur_mblk];
                for (uint32_t k = m0; k < mb->insts.len; ++k) mb->insts.data[k].is_volatile = true;
            }
        }
    }

    free(ctx.val_def_inst);
    free(ctx.val_def_blk);
    free(ctx.val_uses);
    free(ctx.inst_fused);
    free(ctx.load_signed_ext);
    free(ctx.val_demanded);
    free(ctx.val_nonneg);
    free(ctx.or_rotr_sh);
    free(ctx.or_rotr_src);
    free(ctx.cmp_is_test_ri);
    free(ctx.cmp_test_x);
    free(ctx.cmp_test_mask);
    free(ctx.div_pair_iid);
    free(ctx.blk_sr);
    free(ctx.inst_sr_ptr);
    pir_isel_free_func_maps(&maps);
    return ctx.ok;
}

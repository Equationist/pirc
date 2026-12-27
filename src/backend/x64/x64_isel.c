/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

#include "backend/backend.h"
#include "backend/asm_common.h"
#include "backend/isel_common.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>

#include "analysis/cfg.h"
#include "lower/lower.h"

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
            case PIR_SCALAR_VOID:
            case PIR_SCALAR_I128:
            case PIR_SCALAR_IPTR: case PIR_SCALAR_F16: case PIR_SCALAR_VALIST:
                return 8u;
        }
    }
    return 8u;
}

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

static bool fits_simm32(uint64_t val, uint8_t width) {
    if (width <= 4u) return true;
    int64_t sv = (int64_t)val;
    return sv >= INT32_MIN && sv <= INT32_MAX;
}

static int64_t sign_ext_imm(uint64_t val, uint8_t width) {
    if (width <= 4u) return (int64_t)(int32_t)(uint32_t)val;
    return (int64_t)val;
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
    uint32_t            *pir_to_mblk;
    uint32_t            *val_uses;
    bool                *inst_fused;
    PirInstId           *carry_chain_next;/* PirInstId -> next fused carry/borrow in chain */
    bool                *carry_skip_setcc;/* PirInstId -> skip setc on fused carry producer */
    uint8_t             *load_sign_ext;  /* 0=none, 1=sext32, 2=sext64 */
    int8_t              *memop_fold_op;  /* -1=none, 0/1/2=operand index of folded LOAD */
    uint8_t             *fma_sign;       /* 0=fmadd, 1=fmsub, 2=fnmadd, 3=fnmsub */
    uint8_t             *fma_neg_mask;   /* bit k set iff FMA operand k peels a PIR_OP_FNEG */
    uint8_t             *trunc_usub_root;/* 1 iff PIR_OP_TRUNC is a fused widened usub_sat root */
    PirVecType          *usub_splat_dvt; /* != PIR_VEC_NONE iff PIR_OP_SPLAT hoists narrow b */
    uint8_t             *usub_splat_flags;/* bit0=skip wide, bit1=clamp, bit2=const */
    uint8_t             *usub_splat_sb;  /* wide scalar bytes (2/4/8) for hoisted clamp */
    uint64_t            *usub_splat_cval;/* saturated constant value when bit2 is set */
    MVReg               *usub_splat_vreg;/* PirValueId -> hoisted narrow b MVReg */
    PirVecType          *wmul_splat_nvt; /* != PIR_VEC_NONE iff PIR_OP_SPLAT hoists narrow i16 splat */
    bool                *wmul_splat_skip_wide; /* true iff all uses of PIR_OP_SPLAT are fused wmul */
    MVReg               *wmul_splat_vreg;/* PirValueId -> hoisted narrow i16 splat MVReg */
    bool                *blk_in_loop;    /* PirBlockId -> true if inside a natural loop */
    uint32_t            *val_slot_id;    /* UINT32_MAX if not an alloca+disp value */
    int64_t             *val_slot_disp;  /* Constant byte offset from val_slot_id */
    const char         **val_sym_name;   /* Direct RIP-relative data symbol (NULL if none) */
    int64_t             *val_sym_disp;   /* Constant byte offset from val_sym_name */
    PirInstId            last_flags_cmp_id;
    MCond                last_flags_cond;
    PirValueId           live_carry_val; /* Carry/borrow PirValueId currently live in CF */
    uint32_t             cur_mblk;
    PirBlockId           cur_pir_blk;
    MVReg                sret_ptr_vreg;
    uint32_t             vec_tmp_slot[3]; /* Reusable 16B stack scratch slots for baseline SSE2 lanes */
} X64ISelCtx;

static bool eval_const_int_op(const PirFunction *fn, const PirOperand *op, uint64_t *out) {
    if (op->kind == PIR_OPER_IMM_INT) {
        *out = pir_isel_eval_imm_u64(op);
        return true;
    }
    if (op->kind == PIR_OPER_VAL && op->u.val < fn->values.len) {
        PirInstId did = fn->values.data[op->u.val].def_inst;
        if (did != PIR_INVALID_ID) {
            const PirInst *d = &fn->insts.data[did];
            if (d->op == PIR_OP_CONST && d->operand_count == 1u &&
                d->operands[0].kind == PIR_OPER_IMM_INT) {
                *out = pir_isel_eval_imm_u64(&d->operands[0]);
                return true;
            }
        }
    }
    return false;
}

static bool is_cur_blk_single_use_param(const X64ISelCtx *c, const PirOperand *op,
                                        PirBlockId cur_blk_id) {
    if (op->kind != PIR_OPER_VAL) return false;
    PirValueId v = op->u.val;
    if (v >= c->fn->values.len || c->val_uses[v] != 1u) return false;
    const PirValueDef *vd = &c->fn->values.data[v];
    return vd->def_inst == PIR_INVALID_ID && vd->def_block == cur_blk_id;
}

static bool is_same_blk_single_use(const X64ISelCtx *c, const PirOperand *op, PirBlockId cur_blk_id) {
    if (op->kind != PIR_OPER_VAL) return false;
    PirValueId v = op->u.val;
    if (v >= c->fn->values.len || c->val_uses[v] != 1u) return false;
    const PirValueDef *vd = &c->fn->values.data[v];
    return vd->def_inst != PIR_INVALID_ID && vd->def_block == cur_blk_id;
}

static bool is_same_blk_load(const X64ISelCtx *c, const PirOperand *op, PirBlockId cur_blk_id) {
    if (op->kind != PIR_OPER_VAL) return false;
    PirValueId v = op->u.val;
    if (v >= c->fn->values.len) return false;
    const PirValueDef *vd = &c->fn->values.data[v];
    return vd->def_inst != PIR_INVALID_ID && vd->def_block == cur_blk_id &&
           c->fn->insts.data[vd->def_inst].op == PIR_OP_LOAD;
}

static bool should_commute_2addr(const X64ISelCtx *c, const PirOperand *lhs,
                                 const PirOperand *rhs, PirBlockId cur_blk_id) {
    /* Strongly prefer tying 2-address dst to a single-use current-block parameter
     * (e.g. loop-carried reduction accumulator): it is dead right after this op and
     * typically feeds straight back into the same block param on the backedge. */
    bool lp = is_cur_blk_single_use_param(c, lhs, cur_blk_id);
    bool rp = is_cur_blk_single_use_param(c, rhs, cur_blk_id);
    if (lp && !rp) return false;
    if (!lp && rp) return true;
    bool l1 = is_same_blk_single_use(c, lhs, cur_blk_id);
    bool r1 = is_same_blk_single_use(c, rhs, cur_blk_id);
    if (!l1 && r1) return true;
    if (l1 && r1 && is_same_blk_load(c, lhs, cur_blk_id) && !is_same_blk_load(c, rhs, cur_blk_id)) {
        return true;
    }
    return false;
}

static uint32_t count_val_uses_in_inst(const PirInst *ins, PirValueId v) {
    uint32_t n = 0u;
    if (!ins) return 0u;
    for (uint32_t i = 0u; i < ins->operand_count; ++i) {
        if (ins->operands[i].kind == PIR_OPER_VAL && ins->operands[i].u.val == v) n++;
    }
    return n;
}

/* Choose 2-address tie target for scalar SELECT (dst = fv; cmov dst, tv).
 * Returns true to commute (tie dst to tv = operands[1]), false to keep fv = operands[2].
 * Accounts for uses of fv/tv inside the preceding same-block condition compare so
 * min/max idioms `select (cmp acc, cand), acc, cand` still tie dst to loop-carried `acc`. */
static bool should_commute_select(const X64ISelCtx *c, const PirInst *sel, PirBlockId cur_blk_id) {
    const PirInst *ci = NULL;
    if (sel->operands[0].kind == PIR_OPER_VAL) {
        PirValueId cv = sel->operands[0].u.val;
        if (cv < c->fn->values.len) {
            const PirValueDef *cvd = &c->fn->values.data[cv];
            if (cvd->def_inst != PIR_INVALID_ID && cvd->def_block == cur_blk_id &&
                (c->val_uses[cv] == 1u || !c->inst_fused[cvd->def_inst])) {
                ci = &c->fn->insts.data[cvd->def_inst];
            }
        }
    }
    const PirOperand *lhs = &sel->operands[2]; /* fv */
    const PirOperand *rhs = &sel->operands[1]; /* tv */
    bool lp = false, rp = false, l1 = false, r1 = false;
    if (lhs->kind == PIR_OPER_VAL && lhs->u.val < c->fn->values.len) {
        PirValueId lv = lhs->u.val;
        const PirValueDef *vd = &c->fn->values.data[lv];
        if (vd->def_block == cur_blk_id &&
            c->val_uses[lv] == 1u + count_val_uses_in_inst(ci, lv)) {
            if (vd->def_inst == PIR_INVALID_ID) lp = true;
            else                                l1 = true;
        }
    }
    if (rhs->kind == PIR_OPER_VAL && rhs->u.val < c->fn->values.len) {
        PirValueId rv = rhs->u.val;
        const PirValueDef *vd = &c->fn->values.data[rv];
        if (vd->def_block == cur_blk_id &&
            c->val_uses[rv] == 1u + count_val_uses_in_inst(ci, rv)) {
            if (vd->def_inst == PIR_INVALID_ID) rp = true;
            else                                r1 = true;
        }
    }
    if (lp && !rp) return false;
    if (!lp && rp) return true;
    if (!l1 && r1) return true;
    if (l1 && r1 && is_same_blk_load(c, lhs, cur_blk_id) && !is_same_blk_load(c, rhs, cur_blk_id)) {
        return true;
    }
    return false;
}

static bool is_inline_memop_call(const PirModule *mod, const PirFunction *fn, const PirInst *inst,
                                 bool *out_is_copy, bool *out_is_move, bool *out_is_set,
                                 uint64_t *out_nbytes, uint64_t *out_fill_v) {
    if (inst->op != PIR_OP_CALL || inst->sig_id != PIR_INVALID_ID ||
        inst->operand_count != 4u || inst->results[1] != PIR_INVALID_ID ||
        inst->operands[0].kind != PIR_OPER_SYM || !inst->operands[0].u.sym.is_func ||
        inst->operands[0].u.sym.offset != 0 ||
        inst->operands[0].u.sym.id >= mod->funcs.len) {
        return false;
    }
    const PirFunction *callee = &mod->funcs.data[inst->operands[0].u.sym.id];
    PirType ptr_ty = pir_type_scalar(PIR_SCALAR_PTR);
    PirType i64_ty = pir_type_scalar(PIR_SCALAR_I64);
    PirType i32_ty = pir_type_scalar(PIR_SCALAR_I32);
    uint64_t nbytes = 0u;
    if (callee->is_defined || callee->cc != PIR_CC_C || callee->is_variadic ||
        callee->cabi_ret.kind != PIR_CABI_RET_NONE ||
        callee->param_count != 3u || pir_fn_ret_count(callee) != 1u || !callee->name ||
        !pir_type_eq(callee->ret_type, ptr_ty) ||
        !pir_type_eq(callee->params[0].type, ptr_ty) ||
        !pir_type_eq(callee->params[2].type, i64_ty) ||
        !eval_const_int_op(fn, &inst->operands[3], &nbytes)) {
        return false;
    }
    bool is_copy = (strcmp(callee->name, "memcpy") == 0 &&
                    pir_type_eq(callee->params[1].type, ptr_ty) && nbytes <= 256u);
    bool is_move = (strcmp(callee->name, "memmove") == 0 &&
                    pir_type_eq(callee->params[1].type, ptr_ty) && nbytes <= 128u);
    uint64_t fill_v = 0u;
    bool is_set = (strcmp(callee->name, "memset") == 0 && nbytes <= 256u &&
                   pir_type_eq(callee->params[1].type, i32_ty) &&
                   eval_const_int_op(fn, &inst->operands[2], &fill_v));
    if (!is_copy && !is_move && !is_set) return false;
    if (out_is_copy) *out_is_copy = is_copy;
    if (out_is_move) *out_is_move = is_move;
    if (out_is_set)  *out_is_set  = is_set;
    if (out_nbytes)  *out_nbytes  = nbytes;
    if (out_fill_v)  *out_fill_v  = fill_v;
    return true;
}

/* Decompose constant nbytes (1..256) into <= 16 power-of-two chunks up to max_vw (16/32/64).
 * Exact power-of-two remainders stay non-overlapping; non-power-of-two tails use one
 * overlapping chunk at [nbytes - tw, nbytes), keeping all accesses within [0, nbytes). */
static uint32_t x64_pick_memop_chunks(uint64_t nbytes, uint8_t max_vw,
                                      uint8_t *cw, int64_t *coff) {
    uint32_t nc = 0u;
    uint64_t cur = 0u, rem = nbytes;
    while (rem >= (uint64_t)max_vw) {
        cw[nc]   = max_vw;
        coff[nc] = (int64_t)cur;
        nc++;
        cur += max_vw;
        rem -= max_vw;
    }
    if (rem == 0u) return nc;
    if ((rem & (rem - 1u)) == 0u) {
        cw[nc]   = (uint8_t)rem;
        coff[nc] = (int64_t)cur;
        return nc + 1u;
    }
    if (nc == 0u) {
        uint8_t w = (rem >= 32u && max_vw >= 32u) ? 32u
                  : (rem >= 16u) ? 16u
                  : (rem >= 8u)  ? 8u
                  : (rem >= 4u)  ? 4u : 2u;
        cw[nc]   = w;
        coff[nc] = 0;
        nc++;
        cur = w;
        rem -= w;
        if ((rem & (rem - 1u)) == 0u) {
            cw[nc]   = (uint8_t)rem;
            coff[nc] = (int64_t)cur;
            return nc + 1u;
        }
    }
    uint8_t tw = 1u;
    while ((uint64_t)tw < rem) tw = (uint8_t)(tw << 1u);
    cw[nc]   = tw;
    coff[nc] = (int64_t)(nbytes - (uint64_t)tw);
    return nc + 1u;
}

static MBlock *cur_blk(X64ISelCtx *c) {
    return &c->mf->blocks.data[c->cur_mblk];
}

static void emit(X64ISelCtx *c, MInst ins) {
    mblock_push(cur_blk(c), ins);
}

static MVReg new_gp(X64ISelCtx *c, uint8_t bytes) {
    return mfunc_new_vreg(c->mf, MREG_CLASS_GP, bytes <= 4u ? 4u : 8u);
}

static MVReg new_fp(X64ISelCtx *c, uint8_t bytes) {
    return mfunc_new_vreg(c->mf, MREG_CLASS_FP, bytes);
}

static MVReg new_vreg_for_type(X64ISelCtx *c, PirType ty) {
    return mfunc_new_vreg(c->mf, pir_type_rclass(ty), pir_type_vreg_bytes(ty));
}

static uint32_t get_vec_tmp_slot(X64ISelCtx *c, uint32_t idx, uint32_t min_bytes) {
    uint32_t need = (min_bytes >= 64u) ? 64u : (min_bytes >= 32u) ? 32u : 16u;
    if (c->vec_tmp_slot[idx] == UINT32_MAX) {
        c->vec_tmp_slot[idx] = mfunc_add_slot(c->mf, need, 16u, false);
    } else if (c->mf->slots.data[c->vec_tmp_slot[idx]].size < need) {
        c->mf->slots.data[c->vec_tmp_slot[idx]].size = need;
    }
    return c->vec_tmp_slot[idx];
}

static bool x64_is_fp_pos_zero(const X64ISelCtx *c, const PirOperand *op, uint8_t w) {
    uint64_t mask = (w == 4u) ? UINT64_C(0xFFFFFFFF) : ~UINT64_C(0);
    if (op->kind == PIR_OPER_IMM_FLOAT) {
        return (op->u.imm_float.bits & mask) == 0u;
    }
    if (op->kind == PIR_OPER_VAL && op->u.val < c->fn->values.len) {
        PirInstId did = c->fn->values.data[op->u.val].def_inst;
        if (did != PIR_INVALID_ID) {
            const PirInst *d = &c->fn->insts.data[did];
            if (d->op == PIR_OP_CONST && d->operand_count == 1u &&
                d->operands[0].kind == PIR_OPER_IMM_FLOAT) {
                return (d->operands[0].u.imm_float.bits & mask) == 0u;
            }
        }
    }
    return false;
}

static bool x64_cond_is_bool01(const X64ISelCtx *c, const PirOperand *op) {
    if (op->kind != PIR_OPER_VAL || op->u.val >= c->fn->values.len) return false;
    PirInstId did = c->fn->values.data[op->u.val].def_inst;
    if (did == PIR_INVALID_ID || c->inst_fused[did]) return false;
    const PirInst *d = &c->fn->insts.data[did];
    if (d->ty.kind != PIR_TYPE_SCALAR) return false;
    return (d->op >= PIR_OP_CMP_EQ && d->op <= PIR_OP_CMP_GE_U) ||
           (d->op >= PIR_OP_FCMP_OEQ && d->op <= PIR_OP_FCMP_UGE);
}

static void emit_copy(X64ISelCtx *c, MVReg dst, MVReg src, uint8_t w, uint32_t loc) {
    emit(c, minst_make_2(MI_COPY, w, loc, mop_vreg_def(dst), mop_vreg_use(src)));
}

static void emit_imm_gp(X64ISelCtx *c, MVReg dst, uint64_t val, uint8_t width, uint32_t loc) {
    uint8_t w = width <= 4u ? 4u : 8u;
    uint64_t v = (w == 4u) ? (val & 0xFFFFFFFFu) : val;
    MInst mi = minst_make_2(MI_X64_MOV_RI, w, loc, mop_vreg_def(dst), mop_imm((int64_t)v));
    if (v == 0u) mi.aux_id = 1u; /* Safe for xor r32, r32 zeroing idiom */
    emit(c, mi);
}

static void emit_imm_fp(X64ISelCtx *c, MVReg dst, uint64_t bits, uint8_t width, uint32_t loc) {
    emit(c, minst_make_2(MI_X64_MOVX_RI, width, loc, mop_vreg_def(dst), mop_imm((int64_t)bits)));
}

static void lookup_symbol_meta(const PirModule *mod, const char *name,
                               bool *out_is_func, bool *out_is_tls, bool *out_use_got) {
    PirSymMeta sm = pir_isel_lookup_sym(mod, name);
    *out_is_func = sm.is_func; *out_is_tls = sm.is_tls; *out_use_got = sm.use_got;
}

static bool sym_is_direct_rip(const X64ISelCtx *c, const char *name, int64_t offset) {
    if (!name || strncmp(name, "__pir_lsda_", 11) == 0) return false;
    if (offset < -(INT64_C(1) << 29) || offset > (INT64_C(1) << 29)) return false;
    bool is_func = false, is_tls = false, use_got = false;
    lookup_symbol_meta(c->mod, name, &is_func, &is_tls, &use_got);
    return !is_func && !is_tls && !use_got;
}

static void emit_sym_addr(X64ISelCtx *c, MVReg dst, const char *name, int64_t offset, uint32_t loc) {
    bool is_func = false, is_tls = false, use_got = false;
    lookup_symbol_meta(c->mod, name, &is_func, &is_tls, &use_got);
    if (name && strncmp(name, "__pir_lsda_", 11) == 0) use_got = false;

    if (!use_got && (!is_tls || !pir_target_has_native_tls(c->target)) &&
        offset >= -(INT64_C(1) << 29) && offset <= (INT64_C(1) << 29)) {
        emit(c, minst_make_2(MI_X64_SYM_ADDR, 8u, loc,
            mop_vreg_def(dst), mop_sym(name, offset, is_func, false, false)));
        return;
    }

    MVReg base = (offset != 0) ? new_gp(c, 8u) : dst;
    if (is_tls && pir_target_has_native_tls(c->target)) {
        if (c->target->os == PIR_OS_MACOS) {
            /* Darwin x86-64 TLV thunk call: mov rdi, [rip+_sym@TLVP]; call [rdi] -> rax. */
            c->mf->has_calls = true;
            MInst t = minst_make_2(MI_X64_TLS_ADDR, 8u, loc,
                mop_preg_def(X64_RAX), mop_sym(name, 0, false, true, use_got));
            t.is_call  = true;
            emit(c, t);
            emit(c, minst_make_2(MI_COPY, 8u, loc, mop_vreg_def(base), mop_preg_use(X64_RAX)));
        } else {
            emit(c, minst_make_2(MI_X64_TLS_ADDR, 8u, loc,
                mop_vreg_def(base), mop_sym(name, 0, false, true, use_got)));
        }
    } else {
        emit(c, minst_make_2(MI_X64_SYM_ADDR, 8u, loc,
            mop_vreg_def(base), mop_sym(name, 0, is_func, false, use_got)));
    }

    if (offset != 0) {
        if (offset >= INT32_MIN && offset <= INT32_MAX) {
            emit(c, minst_make_3(MI_X64_LEA, 8u, loc, mop_vreg_def(dst), mop_vreg_use(base), mop_imm(offset)));
        } else {
            MVReg off_r = new_gp(c, 8u);
            emit_imm_gp(c, off_r, (uint64_t)offset, 8u, loc);
            emit_copy(c, dst, base, 8u, loc);
            emit(c, minst_make_2(MI_X64_ADD_RR, 8u, loc, mop_vreg_defuse(dst), mop_vreg_use(off_r)));
        }
    }
}

static MVReg mat_op(X64ISelCtx *c, const PirOperand *op, uint32_t loc) {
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
                uint8_t w = pir_type_vreg_bytes(op->type);
                MVReg vr = new_fp(c, w);
                emit(c, minst_make_1(MI_X64_XORPS, w, loc, mop_vreg_def(vr)));
                return vr;
            }
            if (op->type.kind == PIR_TYPE_SCALAR && pir_scalar_is_float(op->type.u.scalar)) {
                uint8_t w = pir_type_vreg_bytes(op->type);
                MVReg fp = new_fp(c, w);
                emit_imm_fp(c, fp, 0u, w, loc);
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

static MVReg normalize_int(X64ISelCtx *c, MVReg src, PirType ty, bool is_signed, uint32_t loc) {
    if (ty.kind != PIR_TYPE_SCALAR) return src;
    if (ty.u.scalar == PIR_SCALAR_I8 || ty.u.scalar == PIR_SCALAR_I16) {
        MVReg r = new_gp(c, 4u);
        MInst e = minst_make(is_signed ? MI_X64_MOVSX : MI_X64_MOVZX, 4u, loc);
        e.aux_width = (ty.u.scalar == PIR_SCALAR_I8) ? 1u : 2u;
        e.op_count = 2u; e.ops[0] = mop_vreg_def(r); e.ops[1] = mop_vreg_use(src);
        emit(c, e);
        return r;
    }
    return src;
}

static void emit_cond_trap(X64ISelCtx *c, MCond trap_cond, uint32_t loc) {
    uint32_t trap_blk = mfunc_new_block(c->mf, "trap");
    uint32_t ok_blk   = mfunc_new_block(c->mf, "ok");

    emit(c, minst_make_2(MI_X64_JCC, 4u, loc, mop_cond(trap_cond), mop_block(trap_blk)));

    emit(c, minst_make_1(MI_X64_JMP, 4u, loc, mop_block(ok_blk)));

    mfunc_add_edge(c->mf, c->cur_mblk, trap_blk);
    mfunc_add_edge(c->mf, c->cur_mblk, ok_blk);

    MInst ud2 = minst_make(MI_X64_UD2, 4u, loc);
    mblock_push(&c->mf->blocks.data[trap_blk], ud2);

    c->cur_mblk = ok_blk;
}

/* =========================================================================
 * Edge Parallel Copy Helper
 * ========================================================================= */

static uint32_t build_edge_pcopy(X64ISelCtx *c, const PirBranchTarget *bt, uint32_t loc) {
    const PirBlock *dst_pblk = &c->fn->blocks.data[bt->target];
    if (bt->arg_count == 0u || dst_pblk->params.len == 0u) {
        return UINT32_MAX;
    }
    MPCopyEntry *entries = (MPCopyEntry *)calloc(bt->arg_count, sizeof(MPCopyEntry));
    if (!entries) abort();
    uint32_t cnt = 0u;
    for (uint32_t i = 0u; i < bt->arg_count; ++i) {
        PirValueId pv = dst_pblk->params.data[i];
        PirType pty   = c->fn->values.data[pv].type;
        entries[cnt].dst       = c->val_vreg[pv];
        entries[cnt].rclass    = pir_type_rclass(pty);
        entries[cnt].byte_size = pir_type_vreg_bytes(pty);
        if (bt->args[i].kind == PIR_OPER_VAL) {
            entries[cnt].src_is_imm = false;
            entries[cnt].src        = c->val_vreg[bt->args[i].u.val];
        } else if (bt->args[i].kind == PIR_OPER_IMM_INT) {
            entries[cnt].src_is_imm = true;
            entries[cnt].imm_bits   = pir_isel_eval_imm_u64(&bt->args[i]);
        } else if (bt->args[i].kind == PIR_OPER_IMM_FLOAT) {
            entries[cnt].src_is_imm = true;
            entries[cnt].imm_bits   = bt->args[i].u.imm_float.bits;
        } else {
            entries[cnt].src_is_imm = false;
            entries[cnt].src        = mat_op(c, &bt->args[i], loc);
        }
        cnt++;
    }
    uint32_t id = mfunc_add_pcopy(c->mf, entries, cnt);
    free(entries);
    return id;
}

static uint32_t prepare_branch_edge(X64ISelCtx *c, const PirBranchTarget *bt, uint32_t loc) {
    uint32_t dst_mblk = c->pir_to_mblk[bt->target];
    if (bt->arg_count == 0u) return dst_mblk;

    uint32_t saved_blk = c->cur_mblk;
    uint32_t tramp = mfunc_new_block(c->mf, "edge");
    c->cur_mblk = tramp;
    uint32_t pc_id = build_edge_pcopy(c, bt, loc);
    if (pc_id != UINT32_MAX) {
        MInst pc = minst_make(MI_PCOPY, 0u, loc);
        pc.aux_id = pc_id;
        emit(c, pc);
    }
    emit(c, minst_make_1(MI_X64_JMP, 4u, loc, mop_block(dst_mblk)));
    mfunc_add_edge(c->mf, tramp, dst_mblk);
    c->cur_mblk = saved_blk;
    return tramp;
}

/* =========================================================================
 * Comparison Helpers (Int & Float + Fusion)
 * ========================================================================= */

static MCond int_cmp_to_cond(PirOpcode op) {
    if (op == PIR_OP_CMP_EQ)   return MCOND_EQ;
    if (op == PIR_OP_CMP_NE)   return MCOND_NE;
    if (op == PIR_OP_CMP_LT_S) return MCOND_LT;
    if (op == PIR_OP_CMP_LE_S) return MCOND_LE;
    if (op == PIR_OP_CMP_GT_S) return MCOND_GT;
    if (op == PIR_OP_CMP_GE_S) return MCOND_GE;
    if (op == PIR_OP_CMP_LT_U) return MCOND_CC;
    if (op == PIR_OP_CMP_LE_U) return MCOND_LS;
    if (op == PIR_OP_CMP_GT_U) return MCOND_HI;
    if (op == PIR_OP_CMP_GE_U) return MCOND_CS;
    return MCOND_EQ;
}

static bool int_cmp_is_signed(PirOpcode op) {
    return op == PIR_OP_CMP_LT_S || op == PIR_OP_CMP_LE_S ||
           op == PIR_OP_CMP_GT_S || op == PIR_OP_CMP_GE_S;
}

/* x86-64 ucomisd/ucomiss single-cc predicates:
 *   NaN: ZF=1,PF=1,CF=1;  ==: ZF=1,PF=0,CF=0;  <: ZF=0,PF=0,CF=1;  >: ZF=0,PF=0,CF=0.
 */
static bool x64_fcmp_single(PirOpcode op, MCond *out_cond, bool *out_swap) {
    *out_swap = false;
    if (op == PIR_OP_FCMP_OGT) { *out_cond = MCOND_HI; return true; }
    if (op == PIR_OP_FCMP_OGE) { *out_cond = MCOND_CS; return true; }
    if (op == PIR_OP_FCMP_OLT) { *out_cond = MCOND_HI; *out_swap = true; return true; }
    if (op == PIR_OP_FCMP_OLE) { *out_cond = MCOND_CS; *out_swap = true; return true; }
    if (op == PIR_OP_FCMP_ULT) { *out_cond = MCOND_CC; return true; }
    if (op == PIR_OP_FCMP_ULE) { *out_cond = MCOND_LS; return true; }
    if (op == PIR_OP_FCMP_UGT) { *out_cond = MCOND_CC; *out_swap = true; return true; }
    if (op == PIR_OP_FCMP_UGE) { *out_cond = MCOND_LS; *out_swap = true; return true; }
    if (op == PIR_OP_FCMP_ONE) { *out_cond = MCOND_NE; return true; }
    if (op == PIR_OP_FCMP_UEQ) { *out_cond = MCOND_EQ; return true; }
    return false;
}

static bool is_already_zext_subword(const X64ISelCtx *c, const PirOperand *op, PirType ty) {
    return pir_isel_is_already_zext_subword(c->fn, c->load_sign_ext, op, ty);
}

/* Returns true iff `op` (of scalar i32 type) is guaranteed to have its upper 32 bits
 * already zeroed by its defining 32-bit x86-64 instruction. */
static bool is_already_zext_i32_d(const X64ISelCtx *c, const PirOperand *op, uint32_t depth) {
    if (op->kind != PIR_OPER_VAL) return false;
    PirValueId v = op->u.val;
    if (v >= c->fn->values.len) return false;
    PirInstId did = c->fn->values.data[v].def_inst;
    if (did == PIR_INVALID_ID) return false; /* Function/block params may have dirty upper 32 bits */
    const PirInst *d = &c->fn->insts.data[did];
    if (d->ty.kind != PIR_TYPE_SCALAR || d->ty.u.scalar != PIR_SCALAR_I32) return false;
    switch ((unsigned)d->op) {
        case PIR_OP_LOAD:
        case PIR_OP_ATOMIC_LOAD:
            return c->load_sign_ext[did] != 2u;
        case PIR_OP_CONST:
            return d->operand_count == 1u && d->operands[0].kind == PIR_OPER_IMM_INT;
        case PIR_OP_COPY:
            return depth < 3u && d->operand_count >= 1u &&
                   is_already_zext_i32_d(c, &d->operands[0], depth + 1u);
        case PIR_OP_BITCAST:
            if (d->operand_count >= 1u && d->operands[0].type.kind == PIR_TYPE_SCALAR &&
                d->operands[0].type.u.scalar == PIR_SCALAR_F32) {
                return true; /* movd r32, xmm zeroes upper 32 bits */
            }
            return depth < 3u && d->operand_count >= 1u &&
                   is_already_zext_i32_d(c, &d->operands[0], depth + 1u);
        case PIR_OP_ZEXT:
        case PIR_OP_SEXT:
        case PIR_OP_TRUNC:
        case PIR_OP_PTRTOINT:
        case PIR_OP_ADD:
        case PIR_OP_SUB:
        case PIR_OP_MUL:
        case PIR_OP_DIV_S:
        case PIR_OP_DIV_U:
        case PIR_OP_REM_S:
        case PIR_OP_REM_U:
        case PIR_OP_ADD_OVF_S:
        case PIR_OP_ADD_OVF_U:
        case PIR_OP_SUB_OVF_S:
        case PIR_OP_SUB_OVF_U:
        case PIR_OP_MUL_OVF_S:
        case PIR_OP_MUL_OVF_U:
        case PIR_OP_ADD_CARRY:
        case PIR_OP_SUB_BORROW:
        case PIR_OP_ADD_SAT_S:
        case PIR_OP_ADD_SAT_U:
        case PIR_OP_SUB_SAT_S:
        case PIR_OP_SUB_SAT_U:
        case PIR_OP_AND:
        case PIR_OP_OR:
        case PIR_OP_XOR:
        case PIR_OP_SHL:
        case PIR_OP_SHR:
        case PIR_OP_SAR:
        case PIR_OP_ROTL:
        case PIR_OP_ROTR:
        case PIR_OP_CLZ:
        case PIR_OP_CTZ:
        case PIR_OP_POPCNT:
        case PIR_OP_BSWAP:
        case PIR_OP_CMP_EQ:
        case PIR_OP_CMP_NE:
        case PIR_OP_CMP_LT_S:
        case PIR_OP_CMP_LT_U:
        case PIR_OP_CMP_LE_S:
        case PIR_OP_CMP_LE_U:
        case PIR_OP_CMP_GT_S:
        case PIR_OP_CMP_GT_U:
        case PIR_OP_CMP_GE_S:
        case PIR_OP_CMP_GE_U:
        case PIR_OP_FCMP_OEQ:
        case PIR_OP_FCMP_ONE:
        case PIR_OP_FCMP_OLT:
        case PIR_OP_FCMP_OLE:
        case PIR_OP_FCMP_OGT:
        case PIR_OP_FCMP_OGE:
        case PIR_OP_FCMP_UEQ:
        case PIR_OP_FCMP_UNE:
        case PIR_OP_FCMP_ULT:
        case PIR_OP_FCMP_ULE:
        case PIR_OP_FCMP_UGT:
        case PIR_OP_FCMP_UGE:
        case PIR_OP_FPTOSI:
        case PIR_OP_FPTOUI:
        case PIR_OP_ATOMIC_RMW:
        case PIR_OP_SELECT:
            return true;
        default:
            return false;
    }
}

static bool is_already_zext_i32(const X64ISelCtx *c, const PirOperand *op) {
    return is_already_zext_i32_d(c, op, 0u);
}

/* Returns true iff scalar i32 operand `op` is provably in [0, 0x7FFFFFFF]. */
static bool is_nonneg_i32(const PirFunction *fn, const PirOperand *op) {
    if (op->kind == PIR_OPER_IMM_INT) {
        return (uint32_t)pir_isel_eval_imm_u64(op) <= 0x7FFFFFFFu;
    }
    if (op->kind != PIR_OPER_VAL || op->u.val >= fn->values.len) return false;
    PirInstId did = fn->values.data[op->u.val].def_inst;
    if (did == PIR_INVALID_ID) return false;
    const PirInst *d = &fn->insts.data[did];
    if (d->op == PIR_OP_CONST && d->operand_count == 1u &&
        d->operands[0].kind == PIR_OPER_IMM_INT) {
        return (uint32_t)pir_isel_eval_imm_u64(&d->operands[0]) <= 0x7FFFFFFFu;
    }
    if (d->op == PIR_OP_ZEXT && d->operand_count == 1u &&
        d->operands[0].type.kind == PIR_TYPE_SCALAR &&
        (d->operands[0].type.u.scalar == PIR_SCALAR_I8 ||
         d->operands[0].type.u.scalar == PIR_SCALAR_I16)) {
        return true;
    }
    if (d->op == PIR_OP_SHR && d->ty.kind == PIR_TYPE_SCALAR &&
        d->ty.u.scalar == PIR_SCALAR_I32 && d->operands[1].kind == PIR_OPER_IMM_INT) {
        uint64_t amt = pir_isel_eval_imm_u64(&d->operands[1]) & 31u;
        return amt >= 1u;
    }
    if (d->op == PIR_OP_AND && d->ty.kind == PIR_TYPE_SCALAR && d->ty.u.scalar == PIR_SCALAR_I32) {
        for (uint32_t k = 0u; k < 2u; ++k) {
            if (d->operands[k].kind == PIR_OPER_IMM_INT &&
                (uint32_t)pir_isel_eval_imm_u64(&d->operands[k]) <= 0x7FFFFFFFu) {
                return true;
            }
        }
    }
    return false;
}

/* Match `cmp_eq/ne(and(shl(1, idx), mask), 0)` or `cmp_eq/ne(and(shr(mask, idx), 1), 0)`
 * for i32/i64 (non-trapping shift) -> x86-64 `bt r_mask, r_idx` + jae/jb!
 * PIR shl/shr mask the shift count modulo bitwidth, matching x86-64 `bt r32/64, r32/64`. */
static bool try_match_bt_cmp(const PirFunction *fn, const uint32_t *val_uses,
                             PirBlockId bid, const PirInst *ci,
                             PirInstId *out_and_id, PirInstId *out_sh_id,
                             PirOperand *out_mask, PirOperand *out_idx,
                             uint8_t *out_w, MCond *out_cond) {
    if ((ci->op != PIR_OP_CMP_EQ && ci->op != PIR_OP_CMP_NE) ||
        ci->ty.kind != PIR_TYPE_SCALAR || ci->operand_count != 2u) return false;
    PirScalarType sc = ci->ty.u.scalar;
    if (sc != PIR_SCALAR_I32 && sc != PIR_SCALAR_I64) return false;
    uint8_t w = (sc == PIR_SCALAR_I64) ? 8u : 4u;

    uint64_t zc = 0u;
    PirValueId av = PIR_INVALID_ID;
    if (ci->operands[0].kind == PIR_OPER_VAL && eval_const_int_op(fn, &ci->operands[1], &zc) && zc == 0u) {
        av = ci->operands[0].u.val;
    } else if (ci->operands[1].kind == PIR_OPER_VAL && eval_const_int_op(fn, &ci->operands[0], &zc) && zc == 0u) {
        av = ci->operands[1].u.val;
    } else {
        return false;
    }
    if (av >= fn->values.len || val_uses[av] != 1u) return false;
    const PirValueDef *avd = &fn->values.data[av];
    if (avd->def_inst == PIR_INVALID_ID || avd->def_block != bid) return false;
    const PirInst *ai = &fn->insts.data[avd->def_inst];
    if (ai->op != PIR_OP_AND || ai->operand_count != 2u || !pir_type_eq(ai->ty, ci->ty)) return false;

    for (uint32_t side = 0u; side < 2u; ++side) {
        const PirOperand *sh_op  = &ai->operands[side];
        const PirOperand *oth_op = &ai->operands[1u - side];
        if (sh_op->kind != PIR_OPER_VAL || sh_op->u.val >= fn->values.len) continue;
        PirValueId sv = sh_op->u.val;
        if (val_uses[sv] != 1u) continue;
        const PirValueDef *svd = &fn->values.data[sv];
        if (svd->def_inst == PIR_INVALID_ID || svd->def_block != bid) continue;
        const PirInst *si = &fn->insts.data[svd->def_inst];
        if (si->operand_count != 2u || !pir_type_eq(si->ty, ci->ty)) continue;
        if ((si->flags & PIR_FLAG_TRAP) != 0u) continue;

        uint64_t c1 = 0u;
        if (si->op == PIR_OP_SHL && eval_const_int_op(fn, &si->operands[0], &c1) && c1 == 1u) {
            if (out_and_id) *out_and_id = avd->def_inst;
            if (out_sh_id)  *out_sh_id  = svd->def_inst;
            if (out_mask)   *out_mask   = *oth_op;
            if (out_idx)    *out_idx    = si->operands[1];
            if (out_w)      *out_w      = w;
            if (out_cond)   *out_cond   = (ci->op == PIR_OP_CMP_EQ) ? MCOND_CS : MCOND_CC;
            return true;
        }
        if (si->op == PIR_OP_SHR && eval_const_int_op(fn, oth_op, &c1) && c1 == 1u) {
            if (out_and_id) *out_and_id = avd->def_inst;
            if (out_sh_id)  *out_sh_id  = svd->def_inst;
            if (out_mask)   *out_mask   = si->operands[0];
            if (out_idx)    *out_idx    = si->operands[1];
            if (out_w)      *out_w      = w;
            if (out_cond)   *out_cond   = (ci->op == PIR_OP_CMP_EQ) ? MCOND_CS : MCOND_CC;
            return true;
        }
    }
    return false;
}

/* Match cmp_eq/ne(and(x, y), 0) -> x86-64 `test` instruction (same-block single-use AND). */
static bool try_match_test_and(const PirFunction *fn, const uint32_t *val_uses,
                               PirBlockId bid, const PirInst *ci,
                               PirInstId *out_and_id, PirOperand *out_x, PirOperand *out_y,
                               bool *out_y_is_imm, int64_t *out_imm, uint8_t *out_test_w) {
    if ((ci->op != PIR_OP_CMP_EQ && ci->op != PIR_OP_CMP_NE) ||
        ci->ty.kind != PIR_TYPE_SCALAR || ci->operand_count != 2u) return false;
    PirScalarType sc = ci->ty.u.scalar;
    if (sc != PIR_SCALAR_I8 && sc != PIR_SCALAR_I16 &&
        sc != PIR_SCALAR_I32 && sc != PIR_SCALAR_I64) return false;
    uint8_t w = pir_type_vreg_bytes(ci->ty);
    uint64_t tmask = (sc == PIR_SCALAR_I8) ? 0xFFu : (sc == PIR_SCALAR_I16) ? 0xFFFFu
                   : (sc == PIR_SCALAR_I32) ? 0xFFFFFFFFu : UINT64_MAX;

    for (uint32_t side = 0u; side < 2u; ++side) {
        uint64_t zc = 0u;
        if (!eval_const_int_op(fn, &ci->operands[side], &zc) || (zc & tmask) != 0u) continue;
        const PirOperand *aop = &ci->operands[1u - side];
        if (aop->kind != PIR_OPER_VAL) continue;
        PirValueId av = aop->u.val;
        if (av >= fn->values.len || val_uses[av] != 1u) continue;
        const PirValueDef *avd = &fn->values.data[av];
        if (avd->def_inst == PIR_INVALID_ID || avd->def_block != bid) continue;
        const PirInst *ai = &fn->insts.data[avd->def_inst];
        if (ai->op != PIR_OP_AND || !pir_type_eq(ai->ty, ci->ty)) continue;

        /* Immediate mask case: test r, imm32 */
        for (uint32_t k = 0u; k < 2u; ++k) {
            if (ai->operands[k].kind == PIR_OPER_IMM_INT) {
                uint64_t raw = pir_isel_eval_imm_u64(&ai->operands[k]) & tmask;
                if (sc == PIR_SCALAR_I8 || sc == PIR_SCALAR_I16) {
                    *out_and_id   = avd->def_inst;
                    *out_x        = ai->operands[1u - k];
                    *out_y        = ai->operands[k];
                    *out_y_is_imm = true;
                    *out_imm      = (int64_t)raw;
                    *out_test_w   = 4u;
                    return true;
                }
                if (w == 4u) {
                    *out_and_id   = avd->def_inst;
                    *out_x        = ai->operands[1u - k];
                    *out_y        = ai->operands[k];
                    *out_y_is_imm = true;
                    *out_imm      = (int64_t)(int32_t)(uint32_t)raw;
                    *out_test_w   = 4u;
                    return true;
                }
                /* 64-bit: if upper 32 bits of mask are 0, 32-bit `test r32, imm32` tests exact same bits! */
                if ((raw >> 32u) == 0u) {
                    *out_and_id   = avd->def_inst;
                    *out_x        = ai->operands[1u - k];
                    *out_y        = ai->operands[k];
                    *out_y_is_imm = true;
                    *out_imm      = (int64_t)(int32_t)(uint32_t)raw;
                    *out_test_w   = 4u;
                    return true;
                }
                if (fits_simm32(raw, 8u)) {
                    *out_and_id   = avd->def_inst;
                    *out_x        = ai->operands[1u - k];
                    *out_y        = ai->operands[k];
                    *out_y_is_imm = true;
                    *out_imm      = (int64_t)raw;
                    *out_test_w   = 8u;
                    return true;
                }
            }
        }
        /* Register-register test (i32/i64): test r, r */
        if (sc == PIR_SCALAR_I32 || sc == PIR_SCALAR_I64) {
            *out_and_id   = avd->def_inst;
            *out_x        = ai->operands[0];
            *out_y        = ai->operands[1];
            *out_y_is_imm = false;
            *out_imm      = 0;
            *out_test_w   = w;
            return true;
        }
    }
    return false;
}

/* Match add(base, zext(cmp_lt_u/gt_u or nonneg i32 cmp_lt_s/gt_s)) -> cmp + adc dst, 0. */
static bool try_match_adc_add(const X64ISelCtx *c, PirBlockId bid, const PirInst *inst,
                              PirInstId *out_zext_id, PirInstId *out_cmp_id,
                              PirOperand *out_base, bool *out_swap_cmp) {
    if (inst->op != PIR_OP_ADD || inst->ty.kind != PIR_TYPE_SCALAR ||
        (inst->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) return false;
    PirScalarType sc = inst->ty.u.scalar;
    if (sc != PIR_SCALAR_I32 && sc != PIR_SCALAR_I64) return false;

    for (uint32_t side = 0u; side < 2u; ++side) {
        const PirOperand *zop = &inst->operands[side];
        if (zop->kind != PIR_OPER_VAL) continue;
        PirValueId zv = zop->u.val;
        if (zv >= c->fn->values.len || c->val_uses[zv] != 1u) continue;
        const PirValueDef *zvd = &c->fn->values.data[zv];
        if (zvd->def_inst == PIR_INVALID_ID || zvd->def_block != bid) continue;
        const PirInst *zi = &c->fn->insts.data[zvd->def_inst];
        if (zi->op != PIR_OP_ZEXT || zi->operand_count != 1u ||
            zi->operands[0].kind != PIR_OPER_VAL) continue;

        PirValueId cv = zi->operands[0].u.val;
        if (cv >= c->fn->values.len || c->val_uses[cv] != 1u) continue;
        const PirValueDef *cvd = &c->fn->values.data[cv];
        if (cvd->def_inst == PIR_INVALID_ID || cvd->def_block != bid) continue;
        const PirInst *ci = &c->fn->insts.data[cvd->def_inst];
        if (ci->ty.kind != PIR_TYPE_SCALAR) continue;
        bool ok = false, swap = false;
        if (ci->op == PIR_OP_CMP_LT_U) {
            ok = true; swap = false;
        } else if (ci->op == PIR_OP_CMP_GT_U) {
            ok = true; swap = true;
        } else if ((ci->op == PIR_OP_CMP_LT_S || ci->op == PIR_OP_CMP_GT_S) &&
                   ci->ty.u.scalar == PIR_SCALAR_I32 &&
                   is_nonneg_i32(c->fn, &ci->operands[0]) &&
                   is_nonneg_i32(c->fn, &ci->operands[1])) {
            ok = true; swap = (ci->op == PIR_OP_CMP_GT_S);
        }
        if (!ok) continue;

        *out_zext_id  = zvd->def_inst;
        *out_cmp_id   = cvd->def_inst;
        *out_base     = inst->operands[1u - side];
        *out_swap_cmp = swap;
        return true;
    }
    return false;
}

/* Match `add(xor(x, -1), 1)` (scalar non-trapping) -> single `neg x`. */
static bool try_match_add_not1_neg(const PirFunction *fn, PirBlockId bid, const PirInst *inst,
                                   PirInstId *out_xor_id, PirOperand *out_x) {
    if (inst->op != PIR_OP_ADD || inst->operand_count != 2u ||
        inst->ty.kind != PIR_TYPE_SCALAR ||
        (inst->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) {
        return false;
    }
    PirScalarType sc = inst->ty.u.scalar;
    uint64_t ty_mask = 0u;
    if      (sc == PIR_SCALAR_I8)  ty_mask = 0xFFu;
    else if (sc == PIR_SCALAR_I16) ty_mask = 0xFFFFu;
    else if (sc == PIR_SCALAR_I32) ty_mask = 0xFFFFFFFFu;
    else if (sc == PIR_SCALAR_I64 || sc == PIR_SCALAR_PTR) ty_mask = UINT64_MAX;
    else return false;

    for (uint32_t side = 0u; side < 2u; ++side) {
        uint64_t c1 = 0u;
        if (!eval_const_int_op(fn, &inst->operands[1u - side], &c1) || (c1 & ty_mask) != 1u) {
            continue;
        }
        const PirOperand *xo = &inst->operands[side];
        if (xo->kind != PIR_OPER_VAL || xo->u.val >= fn->values.len) continue;
        const PirValueDef *xvd = &fn->values.data[xo->u.val];
        if (xvd->def_inst == PIR_INVALID_ID || xvd->def_block != bid) continue;
        const PirInst *xi = &fn->insts.data[xvd->def_inst];
        if (xi->op != PIR_OP_XOR || xi->operand_count != 2u || !pir_type_eq(xi->ty, inst->ty)) {
            continue;
        }
        for (uint32_t xs = 0u; xs < 2u; ++xs) {
            uint64_t cm1 = 0u;
            if (eval_const_int_op(fn, &xi->operands[1u - xs], &cm1) &&
                (cm1 & ty_mask) == ty_mask) {
                if (out_xor_id) *out_xor_id = xvd->def_inst;
                if (out_x)      *out_x      = xi->operands[xs];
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
    static const uint32_t X64_ABS_VTS =
        (1u << PIR_VEC_V8I16)  | (1u << PIR_VEC_V4I32) |
        (1u << PIR_VEC_V16I16) | (1u << PIR_VEC_V8I32) |
        (1u << PIR_VEC_V32I16) | (1u << PIR_VEC_V16I32);
    return pir_isel_try_match_vec_abs(fn, val_uses, bid, sel, X64_ABS_VTS,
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

static bool x64_vec_oper_same(const PirFunction *fn, const PirOperand *a, const PirOperand *b) {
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

/* Match vector `select(cmp(a, b), a, b)` -> native `[v]pmin*`/`[v]pmax*` / `[v]minp*`/`[v]maxp*`. */
static bool try_match_x64_vec_minmax_select(const X64ISelCtx *c, PirBlockId bid,
                                            const PirInst *sel,
                                            PirInstId *out_cmp_id, MOpcode *out_op,
                                            PirOperand *out_s1, PirOperand *out_s2) {
    if (sel->op != PIR_OP_SELECT || sel->operand_count != 3u ||
        sel->ty.kind != PIR_TYPE_VECTOR || sel->operands[0].kind != PIR_OPER_VAL) {
        return false;
    }
    PirValueId cv = sel->operands[0].u.val;
    if (cv >= c->fn->values.len) return false;
    const PirValueDef *cvd = &c->fn->values.data[cv];
    if (cvd->def_inst == PIR_INVALID_ID || cvd->def_block != bid) return false;
    const PirInst *cmp = &c->fn->insts.data[cvd->def_inst];
    if (cmp->operand_count != 2u || !pir_type_eq(cmp->ty, sel->ty)) return false;

    bool direct = x64_vec_oper_same(c->fn, &cmp->operands[0], &sel->operands[1]) &&
                  x64_vec_oper_same(c->fn, &cmp->operands[1], &sel->operands[2]);
    bool swapped = !direct &&
                   x64_vec_oper_same(c->fn, &cmp->operands[0], &sel->operands[2]) &&
                   x64_vec_oper_same(c->fn, &cmp->operands[1], &sel->operands[1]);
    if (!direct && !swapped) return false;

    PirOperand op_x = direct ? sel->operands[1] : sel->operands[2];
    PirOperand op_y = direct ? sel->operands[2] : sel->operands[1];

    PirVecType vt = sel->ty.u.vec;
    PirScalarType el = pir_vec_elem_scalar(vt);
    uint8_t vb = pir_type_vreg_bytes(sel->ty);
    if (vb == 32u && c->target->caps.max_simd_bits < 256u) return false;
    if (vb == 64u && c->target->caps.max_simd_bits < 512u) return false;
    bool has_sse41 = (vb >= 32u || c->target->caps.has_sse4_1 || pir_x64_use_vex(c->target));

    if (cmp->op >= PIR_OP_CMP_LT_S && cmp->op <= PIR_OP_CMP_GE_U) {
        bool is_u  = (cmp->op == PIR_OP_CMP_LT_U || cmp->op == PIR_OP_CMP_LE_U ||
                      cmp->op == PIR_OP_CMP_GT_U || cmp->op == PIR_OP_CMP_GE_U);
        bool is_lt = (cmp->op == PIR_OP_CMP_LT_S || cmp->op == PIR_OP_CMP_LE_S ||
                      cmp->op == PIR_OP_CMP_LT_U || cmp->op == PIR_OP_CMP_LE_U);
        bool want_min = direct ? is_lt : !is_lt;
        MOpcode mop = MI_NOP;
        if (el == PIR_SCALAR_I8) {
            if (is_u)           mop = want_min ? MI_X64_PMINUB : MI_X64_PMAXUB;
            else if (has_sse41) mop = want_min ? MI_X64_PMINSB : MI_X64_PMAXSB;
        } else if (el == PIR_SCALAR_I16) {
            if (!is_u)          mop = want_min ? MI_X64_PMINSW : MI_X64_PMAXSW;
            else if (has_sse41) mop = want_min ? MI_X64_PMINUW : MI_X64_PMAXUW;
        } else if (el == PIR_SCALAR_I32 && has_sse41) {
            if (is_u)           mop = want_min ? MI_X64_PMINUD : MI_X64_PMAXUD;
            else                mop = want_min ? MI_X64_PMINSD : MI_X64_PMAXSD;
        }
        if (mop == MI_NOP) return false;
        if (out_cmp_id) *out_cmp_id = cvd->def_inst;
        if (out_op)     *out_op     = mop;
        if (out_s1)     *out_s1     = op_x;
        if (out_s2)     *out_s2     = op_y;
        return true;
    }

    if (cmp->op >= PIR_OP_FCMP_OEQ && cmp->op <= PIR_OP_FCMP_UGE &&
        (el == PIR_SCALAR_F32 || el == PIR_SCALAR_F64)) {
        MOpcode min_op = (el == PIR_SCALAR_F64) ? MI_X64_MINPD : MI_X64_MINPS;
        MOpcode max_op = (el == PIR_SCALAR_F64) ? MI_X64_MAXPD : MI_X64_MAXPS;
        bool fast = ((cmp->flags | sel->flags) & PIR_FLAG_FAST) != 0u;
        MOpcode mop = MI_NOP;
        PirOperand s1 = op_x, s2 = op_y;
        /* x86 min(s1,s2) = (s1 < s2) ? s1 : s2; max(s1,s2) = (s1 > s2) ? s1 : s2.
         * Exact IEEE-754 match (including NaN & +/-0.0) for olt/ogt/ule/uge;
         * also allow ole/oge/ult/ugt under [fast]. */
        if (direct) {
            if      (cmp->op == PIR_OP_FCMP_OLT) { mop = min_op; s1 = op_x; s2 = op_y; }
            else if (cmp->op == PIR_OP_FCMP_OGT) { mop = max_op; s1 = op_x; s2 = op_y; }
            else if (cmp->op == PIR_OP_FCMP_ULE) { mop = min_op; s1 = op_y; s2 = op_x; }
            else if (cmp->op == PIR_OP_FCMP_UGE) { mop = max_op; s1 = op_y; s2 = op_x; }
            else if (fast && (cmp->op == PIR_OP_FCMP_OLE || cmp->op == PIR_OP_FCMP_ULT)) {
                mop = min_op; s1 = op_x; s2 = op_y;
            } else if (fast && (cmp->op == PIR_OP_FCMP_OGE || cmp->op == PIR_OP_FCMP_UGT)) {
                mop = max_op; s1 = op_x; s2 = op_y;
            }
        } else {
            if      (cmp->op == PIR_OP_FCMP_OGT) { mop = min_op; s1 = op_y; s2 = op_x; }
            else if (cmp->op == PIR_OP_FCMP_OLT) { mop = max_op; s1 = op_y; s2 = op_x; }
            else if (cmp->op == PIR_OP_FCMP_UGE) { mop = min_op; s1 = op_x; s2 = op_y; }
            else if (cmp->op == PIR_OP_FCMP_ULE) { mop = max_op; s1 = op_x; s2 = op_y; }
            else if (fast && (cmp->op == PIR_OP_FCMP_OGE || cmp->op == PIR_OP_FCMP_UGT)) {
                mop = min_op; s1 = op_y; s2 = op_x;
            } else if (fast && (cmp->op == PIR_OP_FCMP_OLE || cmp->op == PIR_OP_FCMP_ULT)) {
                mop = max_op; s1 = op_y; s2 = op_x;
            }
        }
        if (mop == MI_NOP) return false;
        if (out_cmp_id) *out_cmp_id = cvd->def_inst;
        if (out_op)     *out_op     = mop;
        if (out_s1)     *out_s1     = s1;
        if (out_s2)     *out_s2     = s2;
        return true;
    }

    return false;
}

static bool x64_avx512_fcmp_pred(PirOpcode op, uint8_t *out_pred) {
    /* AVX / AVX-512 5-bit quiet (non-signaling on QNaN) FP comparison predicates:
     *   0x00 EQ_OQ  (OEQ), 0x0C NEQ_OQ (ONE), 0x11 LT_OQ  (OLT), 0x12 LE_OQ  (OLE),
     *   0x1E GT_OQ  (OGT), 0x1D GE_OQ  (OGE), 0x08 EQ_UQ  (UEQ), 0x04 NEQ_UQ (UNE),
     *   0x19 NGE_UQ (ULT), 0x1A NGT_UQ (ULE), 0x16 NLE_UQ (UGT), 0x15 NLT_UQ (UGE).
     * Bit 2 (0x04) is the exact IEEE-754 logical negation for all 12 predicates. */
    if      (op == PIR_OP_FCMP_OEQ) { *out_pred = 0x00u; return true; }
    else if (op == PIR_OP_FCMP_ONE) { *out_pred = 0x0Cu; return true; }
    else if (op == PIR_OP_FCMP_OLT) { *out_pred = 0x11u; return true; }
    else if (op == PIR_OP_FCMP_OLE) { *out_pred = 0x12u; return true; }
    else if (op == PIR_OP_FCMP_OGT) { *out_pred = 0x1Eu; return true; }
    else if (op == PIR_OP_FCMP_OGE) { *out_pred = 0x1Du; return true; }
    else if (op == PIR_OP_FCMP_UEQ) { *out_pred = 0x08u; return true; }
    else if (op == PIR_OP_FCMP_UNE) { *out_pred = 0x04u; return true; }
    else if (op == PIR_OP_FCMP_ULT) { *out_pred = 0x19u; return true; }
    else if (op == PIR_OP_FCMP_ULE) { *out_pred = 0x1Au; return true; }
    else if (op == PIR_OP_FCMP_UGT) { *out_pred = 0x16u; return true; }
    else if (op == PIR_OP_FCMP_UGE) { *out_pred = 0x15u; return true; }
    return false;
}

static bool x64_avx512_cmp_kind_pred(PirOpcode op, PirScalarType el,
                                     uint32_t *out_kind, uint8_t *out_pred, bool *out_swap) {
    *out_swap = false;
    if (pir_scalar_is_float(el)) {
        if (!x64_avx512_fcmp_pred(op, out_pred)) return false;
        *out_kind = (el == PIR_SCALAR_F32) ? 8u : 9u;
        return true;
    }
    if (op < PIR_OP_CMP_EQ || op > PIR_OP_CMP_GE_U) return false;
    bool is_u = (op == PIR_OP_CMP_LT_U || op == PIR_OP_CMP_LE_U ||
                 op == PIR_OP_CMP_GT_U || op == PIR_OP_CMP_GE_U);
    uint32_t base_k = (el == PIR_SCALAR_I8)  ? 0u
                    : (el == PIR_SCALAR_I16) ? 1u
                    : (el == PIR_SCALAR_I32) ? 2u : 3u;
    *out_kind = base_k + (is_u ? 4u : 0u);
    *out_pred = (op == PIR_OP_CMP_EQ)                     ? 0u
              : (op == PIR_OP_CMP_LT_S || op == PIR_OP_CMP_LT_U) ? 1u
              : (op == PIR_OP_CMP_LE_S || op == PIR_OP_CMP_LE_U) ? 2u
              : (op == PIR_OP_CMP_NE)                     ? 4u
              : (op == PIR_OP_CMP_GE_S || op == PIR_OP_CMP_GE_U) ? 5u : 6u;
    return true;
}

/* Match AVX-512 `select(single_use_cmp(a, b), tv, fv)` -> `vpcmp* k1 + vmov*{k1} dst, tv`. */
static bool try_match_x64_avx512_masked_select(const X64ISelCtx *c, PirBlockId bid,
                                               const PirInst *sel, PirInstId *out_cmp_id,
                                               uint32_t *out_kind, uint8_t *out_pred,
                                               bool *out_swap) {
    if (sel->op != PIR_OP_SELECT || sel->operand_count != 3u ||
        sel->ty.kind != PIR_TYPE_VECTOR || sel->operands[0].kind != PIR_OPER_VAL) {
        return false;
    }
    if (c->target->caps.max_simd_bits < 512u) return false;
    uint8_t vb = pir_type_vreg_bytes(sel->ty);
    if (!(vb == 64u || (c->target->caps.has_avx512_vl && (vb == 16u || vb == 32u)))) {
        return false;
    }
    PirValueId cv = sel->operands[0].u.val;
    if (cv >= c->fn->values.len || c->val_uses[cv] != 1u) return false;
    const PirValueDef *cvd = &c->fn->values.data[cv];
    if (cvd->def_inst == PIR_INVALID_ID || cvd->def_block != bid) return false;
    const PirInst *cmp = &c->fn->insts.data[cvd->def_inst];
    if (cmp->operand_count != 2u || cmp->ty.kind != PIR_TYPE_VECTOR) return false;
    if (pir_vec_bits(cmp->ty.u.vec) != pir_vec_bits(sel->ty.u.vec) ||
        pir_vec_lanes(cmp->ty.u.vec) != pir_vec_lanes(sel->ty.u.vec)) {
        return false;
    }
    uint32_t kind = 0u;
    uint8_t pred = 0u;
    bool swap = false;
    if (!x64_avx512_cmp_kind_pred(cmp->op, pir_vec_elem_scalar(cmp->ty.u.vec),
                                  &kind, &pred, &swap)) {
        return false;
    }
    if (out_cmp_id) *out_cmp_id = cvd->def_inst;
    if (out_kind)   *out_kind   = kind;
    if (out_pred)   *out_pred   = pred;
    if (out_swap)   *out_swap   = swap;
    return true;
}

static bool x64_is_vec_zero_op(const PirFunction *fn, const PirOperand *op) {
    if (op->kind != PIR_OPER_VAL || op->u.val >= fn->values.len) return false;
    PirValueId cur = op->u.val;
    for (int depth = 0; depth < 4; ++depth) {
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
                if (sty.u.scalar == PIR_SCALAR_I8)  cv &= 0xFFu;
                else if (sty.u.scalar == PIR_SCALAR_I16) cv &= 0xFFFFu;
                else if (sty.u.scalar == PIR_SCALAR_I32) cv &= 0xFFFFFFFFu;
            }
            return cv == 0u;
        }
        return false;
    }
    return false;
}

static bool x64_val_def_is_fused(const PirFunction *fn, const bool *inst_fused,
                                 const PirOperand *op) {
    if (!inst_fused || op->kind != PIR_OPER_VAL || op->u.val >= fn->values.len) return false;
    PirInstId did = fn->values.data[op->u.val].def_inst;
    return did != PIR_INVALID_ID && inst_fused[did];
}

static bool x64_is_usub_sat_vec(PirVecType vt) {
    return vt == PIR_VEC_V8I8   || vt == PIR_VEC_V16I8  ||
           vt == PIR_VEC_V32I8  || vt == PIR_VEC_V64I8  ||
           vt == PIR_VEC_V4I16  || vt == PIR_VEC_V8I16  ||
           vt == PIR_VEC_V16I16 || vt == PIR_VEC_V32I16;
}

static bool try_match_x64_vec_usub_sat_select(const PirFunction *fn, const uint32_t *val_uses,
                                              const bool *inst_fused, const bool *is_fusion_root,
                                              PirBlockId bid, const PirInst *sel,
                                              PirOperand *out_a, PirOperand *out_b,
                                              PirInstId *fids, uint32_t *out_nf) {
    if (sel->op != PIR_OP_SELECT || sel->operand_count != 3u ||
        sel->ty.kind != PIR_TYPE_VECTOR || !x64_is_usub_sat_vec(sel->ty.u.vec) ||
        sel->operands[0].kind != PIR_OPER_VAL) {
        return false;
    }
    bool sub_when_true = false;
    const PirOperand *sub_op = NULL;
    if (x64_is_vec_zero_op(fn, &sel->operands[2])) {
        sub_when_true = true;
        sub_op = &sel->operands[1];
    } else if (x64_is_vec_zero_op(fn, &sel->operands[1])) {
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
    if (x64_vec_oper_same(fn, &cmp->operands[0], a) && x64_vec_oper_same(fn, &cmp->operands[1], b)) {
        ok = sub_when_true ? (cmp->op == PIR_OP_CMP_GE_U || cmp->op == PIR_OP_CMP_GT_U)
                           : (cmp->op == PIR_OP_CMP_LT_U || cmp->op == PIR_OP_CMP_LE_U);
    } else if (x64_vec_oper_same(fn, &cmp->operands[0], b) && x64_vec_oper_same(fn, &cmp->operands[1], a)) {
        ok = sub_when_true ? (cmp->op == PIR_OP_CMP_LE_U || cmp->op == PIR_OP_CMP_LT_U)
                           : (cmp->op == PIR_OP_CMP_GT_U || cmp->op == PIR_OP_CMP_GE_U);
    }
    if (!ok) return false;
    if (x64_val_def_is_fused(fn, inst_fused, a) || x64_val_def_is_fused(fn, inst_fused, b)) {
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

static bool x64_match_vec_minmax_u(const PirFunction *fn, const PirInst *sel,
                                   bool want_max, PirInstId *out_cmp_id,
                                   PirValueId *out_cmp_v) {
    if (sel->op != PIR_OP_SELECT || sel->operand_count != 3u ||
        sel->ty.kind != PIR_TYPE_VECTOR || !x64_is_usub_sat_vec(sel->ty.u.vec) ||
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
    if (x64_vec_oper_same(fn, &cmp->operands[0], tv) && x64_vec_oper_same(fn, &cmp->operands[1], fv)) {
        ok = want_max ? (cmp->op == PIR_OP_CMP_GT_U || cmp->op == PIR_OP_CMP_GE_U)
                      : (cmp->op == PIR_OP_CMP_LT_U || cmp->op == PIR_OP_CMP_LE_U);
    } else if (x64_vec_oper_same(fn, &cmp->operands[0], fv) && x64_vec_oper_same(fn, &cmp->operands[1], tv)) {
        ok = want_max ? (cmp->op == PIR_OP_CMP_LT_U || cmp->op == PIR_OP_CMP_LE_U)
                      : (cmp->op == PIR_OP_CMP_GT_U || cmp->op == PIR_OP_CMP_GE_U);
    }
    if (!ok) return false;
    *out_cmp_id = cvd->def_inst;
    *out_cmp_v  = cv;
    return true;
}

static bool try_match_x64_vec_usub_sat_sub(const PirFunction *fn, const uint32_t *val_uses,
                                           const bool *inst_fused, const bool *is_fusion_root,
                                           bool check_fused, PirBlockId bid, const PirInst *sub,
                                           PirOperand *out_a, PirOperand *out_b,
                                           PirInstId *fids, uint32_t *out_nf) {
    if (sub->op != PIR_OP_SUB || sub->operand_count != 2u ||
        sub->ty.kind != PIR_TYPE_VECTOR || !x64_is_usub_sat_vec(sub->ty.u.vec) ||
        (sub->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) {
        return false;
    }
    if (sub->operands[0].kind == PIR_OPER_VAL && sub->operands[0].u.val < fn->values.len &&
        val_uses[sub->operands[0].u.val] == 1u) {
        const PirValueDef *svd = &fn->values.data[sub->operands[0].u.val];
        if (svd->def_inst != PIR_INVALID_ID && svd->def_block == bid &&
            (check_fused ? inst_fused[svd->def_inst]
                         : (!inst_fused[svd->def_inst] && (!is_fusion_root || !is_fusion_root[svd->def_inst])))) {
            const PirInst *sel = &fn->insts.data[svd->def_inst];
            PirInstId cid = PIR_INVALID_ID;
            PirValueId cv = PIR_INVALID_ID;
            if (x64_match_vec_minmax_u(fn, sel, true, &cid, &cv)) {
                const PirOperand *other = NULL;
                if (x64_vec_oper_same(fn, &sel->operands[2], &sub->operands[1]))      other = &sel->operands[1];
                else if (x64_vec_oper_same(fn, &sel->operands[1], &sub->operands[1])) other = &sel->operands[2];
                if (other && !x64_val_def_is_fused(fn, inst_fused, other) &&
                    !x64_val_def_is_fused(fn, inst_fused, &sub->operands[1])) {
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
    if (sub->operands[1].kind == PIR_OPER_VAL && sub->operands[1].u.val < fn->values.len &&
        val_uses[sub->operands[1].u.val] == 1u) {
        const PirValueDef *svd = &fn->values.data[sub->operands[1].u.val];
        if (svd->def_inst != PIR_INVALID_ID && svd->def_block == bid &&
            (check_fused ? inst_fused[svd->def_inst]
                         : (!inst_fused[svd->def_inst] && (!is_fusion_root || !is_fusion_root[svd->def_inst])))) {
            const PirInst *sel = &fn->insts.data[svd->def_inst];
            PirInstId cid = PIR_INVALID_ID;
            PirValueId cv = PIR_INVALID_ID;
            if (x64_match_vec_minmax_u(fn, sel, false, &cid, &cv)) {
                const PirOperand *other = NULL;
                if (x64_vec_oper_same(fn, &sel->operands[1], &sub->operands[0]))      other = &sel->operands[2];
                else if (x64_vec_oper_same(fn, &sel->operands[2], &sub->operands[0])) other = &sel->operands[1];
                if (other && !x64_val_def_is_fused(fn, inst_fused, &sub->operands[0]) &&
                    !x64_val_def_is_fused(fn, inst_fused, other)) {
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

static bool x64_splat_fits_i16(const PirFunction *fn, const PirInst *si, bool is_signed) {
    if (si->op != PIR_OP_SPLAT || si->operand_count != 1u) return false;
    uint64_t cv = 0u;
    if (eval_const_int_op(fn, &si->operands[0], &cv)) {
        if (is_signed) {
            int32_t sv = (int32_t)(uint32_t)cv;
            return sv >= INT16_MIN && sv <= INT16_MAX;
        }
        return (uint32_t)cv <= 65535u;
    }
    if (si->operands[0].kind == PIR_OPER_VAL && si->operands[0].u.val < fn->values.len) {
        PirInstId sd = fn->values.data[si->operands[0].u.val].def_inst;
        if (sd != PIR_INVALID_ID) {
            const PirInst *sdef = &fn->insts.data[sd];
            if (sdef->operand_count == 1u && sdef->operands[0].type.kind == PIR_TYPE_SCALAR) {
                PirScalarType sc = sdef->operands[0].type.u.scalar;
                if (is_signed) {
                    if (sdef->op == PIR_OP_SEXT && (sc == PIR_SCALAR_I8 || sc == PIR_SCALAR_I16)) {
                        return true;
                    }
                    if (sdef->op == PIR_OP_ZEXT && sc == PIR_SCALAR_I8) {
                        return true;
                    }
                } else {
                    if (sdef->op == PIR_OP_ZEXT && (sc == PIR_SCALAR_I8 || sc == PIR_SCALAR_I16)) {
                        return true;
                    }
                }
            }
        }
    }
    return false;
}

typedef struct {
    bool       is_signed;
    bool       b_is_splat;
    PirOperand a;       /* Narrow vector operand (v4i16 or v8i16) */
    PirOperand b;       /* Narrow vector operand if !b_is_splat, else wide SPLAT PirOperand */
    PirValueId ev0;     /* Wide SEXT/ZEXT result PirValueId for a */
    PirValueId ev1;     /* Wide SEXT/ZEXT result PirValueId for b (PIR_INVALID_ID if b_is_splat) */
} X64WmulMatch;

static bool try_match_x64_wmul_i16(const PirFunction *fn, const bool *inst_fused,
                                   const PirInst *mul_ins, bool allow_unsigned,
                                   X64WmulMatch *out) {
    if (mul_ins->op != PIR_OP_MUL || mul_ins->operand_count != 2u ||
        mul_ins->ty.kind != PIR_TYPE_VECTOR ||
        (mul_ins->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) {
        return false;
    }
    PirVecType dvt = mul_ins->ty.u.vec;
    PirVecType nvt = (dvt == PIR_VEC_V4I32) ? PIR_VEC_V4I16
                   : (dvt == PIR_VEC_V8I32) ? PIR_VEC_V8I16 : PIR_VEC_NONE;
    if (nvt == PIR_VEC_NONE) return false;
    if (mul_ins->operands[0].kind != PIR_OPER_VAL || mul_ins->operands[1].kind != PIR_OPER_VAL) {
        return false;
    }
    PirValueId v0 = mul_ins->operands[0].u.val;
    PirValueId v1 = mul_ins->operands[1].u.val;
    if (v0 >= fn->values.len || v1 >= fn->values.len) return false;
    PirInstId d0 = fn->values.data[v0].def_inst;
    PirInstId d1 = fn->values.data[v1].def_inst;
    if (d0 == PIR_INVALID_ID || d1 == PIR_INVALID_ID) return false;
    const PirInst *e0 = &fn->insts.data[d0];
    const PirInst *e1 = &fn->insts.data[d1];

    bool e0_s = (e0->op == PIR_OP_SEXT && e0->operand_count == 1u &&
                 e0->operands[0].type.kind == PIR_TYPE_VECTOR && e0->operands[0].type.u.vec == nvt);
    bool e1_s = (e1->op == PIR_OP_SEXT && e1->operand_count == 1u &&
                 e1->operands[0].type.kind == PIR_TYPE_VECTOR && e1->operands[0].type.u.vec == nvt);
    bool e0_u = allow_unsigned && (e0->op == PIR_OP_ZEXT && e0->operand_count == 1u &&
                 e0->operands[0].type.kind == PIR_TYPE_VECTOR && e0->operands[0].type.u.vec == nvt);
    bool e1_u = allow_unsigned && (e1->op == PIR_OP_ZEXT && e1->operand_count == 1u &&
                 e1->operands[0].type.kind == PIR_TYPE_VECTOR && e1->operands[0].type.u.vec == nvt);

    if ((e0_s && e1_s) || (e0_u && e1_u)) {
        if (x64_val_def_is_fused(fn, inst_fused, &e0->operands[0]) ||
            x64_val_def_is_fused(fn, inst_fused, &e1->operands[0])) {
            return false;
        }
        if (out) {
            out->is_signed  = e0_s;
            out->b_is_splat = false;
            out->a          = e0->operands[0];
            out->b          = e1->operands[0];
            out->ev0        = v0;
            out->ev1        = v1;
        }
        return true;
    }

    /* One operand is sext/zext(v4i16/v8i16) and the other is splat(const_i16 or sext/zext(i16)). */
    for (uint32_t side = 0u; side < 2u; ++side) {
        bool is_s = (side == 0u) ? e0_s : e1_s;
        bool is_u = (side == 0u) ? e0_u : e1_u;
        if (!is_s && !is_u) continue;
        const PirInst *ext_i = (side == 0u) ? e0 : e1;
        PirValueId     ext_v = (side == 0u) ? v0 : v1;
        PirInstId      sp_id = (side == 0u) ? d1 : d0;
        const PirInst *sp_i  = (side == 0u) ? e1 : e0;
        if (inst_fused && inst_fused[sp_id]) continue;
        if (!x64_splat_fits_i16(fn, sp_i, is_s)) continue;
        if (x64_val_def_is_fused(fn, inst_fused, &ext_i->operands[0])) continue;
        if (out) {
            out->is_signed  = is_s;
            out->b_is_splat = true;
            out->a          = ext_i->operands[0];
            out->b          = mul_ins->operands[1u - side];
            out->ev0        = ext_v;
            out->ev1        = PIR_INVALID_ID;
        }
        return true;
    }
    return false;
}

static void x64_collect_ext_fids(const PirFunction *fn, const uint32_t *val_uses,
                                 const bool *inst_fused, const bool *is_fusion_root,
                                 PirBlockId bid, const PirValueId *evs, uint32_t nevs,
                                 PirInstId *fids, uint32_t *io_nf) {
    if (!fids) return;
    for (uint32_t i = 0u; i < nevs; ++i) {
        PirValueId v = evs[i];
        bool seen = false;
        for (uint32_t p = 0u; p < i; ++p) {
            if (evs[p] == v) { seen = true; break; }
        }
        if (seen || v >= fn->values.len) continue;
        uint32_t cnt = 0u;
        for (uint32_t k = i; k < nevs; ++k) {
            if (evs[k] == v) cnt++;
        }
        const PirValueDef *vd = &fn->values.data[v];
        if (vd->def_inst != PIR_INVALID_ID && vd->def_block == bid &&
            val_uses[v] == cnt && !inst_fused[vd->def_inst] &&
            (!is_fusion_root || !is_fusion_root[vd->def_inst])) {
            fids[(*io_nf)++] = vd->def_inst;
        }
    }
}

enum {
    X64_USUB_B_VEC    = 0u,
    X64_USUB_B_CONST  = 1u,
    X64_USUB_B_SCALAR = 2u
};

typedef struct {
    PirOperand a_n;
    uint8_t    b_kind;
    bool       b_need_clamp;
    uint8_t    b_scalar_bytes;
    PirOperand b_op;
    uint64_t   b_const;
    PirInstId  sel_id;
    PirInstId  cmp_id;
    PirInstId  sub_id;
    PirValueId zero_val;
    PirValueId cmp_b_val;
    PirValueId sub_b_val;
} X64TruncUsubMatch;

static bool try_match_x64_vec_trunc_usub_sat(const PirFunction *fn, const uint32_t *val_uses,
                                             const bool *inst_fused, const bool *is_fusion_root,
                                             bool check_fused, PirBlockId bid, const PirInst *tr,
                                             X64TruncUsubMatch *out,
                                             PirInstId *fids, uint32_t *out_nf) {
    if (tr->op != PIR_OP_TRUNC || tr->operand_count != 1u ||
        tr->ty.kind != PIR_TYPE_VECTOR || !x64_is_usub_sat_vec(tr->ty.u.vec) ||
        tr->operands[0].kind != PIR_OPER_VAL ||
        tr->operands[0].type.kind != PIR_TYPE_VECTOR) {
        return false;
    }
    PirVecType dvt = tr->ty.u.vec;
    PirVecType svt = tr->operands[0].type.u.vec;
    if (pir_vec_lanes(svt) != pir_vec_lanes(dvt)) return false;
    PirScalarType del = pir_vec_elem_scalar(dvt);
    PirScalarType sel_el = pir_vec_elem_scalar(svt);
    if (!pir_scalar_is_int(sel_el)) return false;
    uint8_t deb = pir_type_mem_bytes(pir_type_scalar(del));
    uint8_t seb = pir_type_mem_bytes(pir_type_scalar(sel_el));
    if (seb <= deb) return false;
    uint64_t max_u = (deb == 1u) ? 255u : 65535u;

    PirValueId sel_v = tr->operands[0].u.val;
    if (sel_v >= fn->values.len) return false;
    const PirValueDef *sel_vd = &fn->values.data[sel_v];
    if (sel_vd->def_inst == PIR_INVALID_ID) return false;
    PirInstId sel_id = sel_vd->def_inst;
    if (!check_fused && (inst_fused[sel_id] || (is_fusion_root && is_fusion_root[sel_id]))) {
        return false;
    }
    const PirInst *sel = &fn->insts.data[sel_id];
    if (sel->op != PIR_OP_SELECT || sel->operand_count != 3u ||
        !pir_type_eq(sel->ty, tr->operands[0].type) ||
        sel->operands[0].kind != PIR_OPER_VAL) {
        return false;
    }

    bool sub_when_true = false;
    const PirOperand *sub_op = NULL;
    const PirOperand *zero_op = NULL;
    if (x64_is_vec_zero_op(fn, &sel->operands[2])) {
        sub_when_true = true;
        sub_op  = &sel->operands[1];
        zero_op = &sel->operands[2];
    } else if (x64_is_vec_zero_op(fn, &sel->operands[1])) {
        sub_when_true = false;
        sub_op  = &sel->operands[2];
        zero_op = &sel->operands[1];
    } else {
        return false;
    }

    if (sub_op->kind != PIR_OPER_VAL || sub_op->u.val >= fn->values.len) return false;
    const PirValueDef *svd = &fn->values.data[sub_op->u.val];
    if (svd->def_inst == PIR_INVALID_ID) return false;
    PirInstId sub_id = svd->def_inst;
    const PirInst *sub = &fn->insts.data[sub_id];
    if (sub->op != PIR_OP_SUB || sub->operand_count != 2u ||
        !pir_type_eq(sub->ty, sel->ty) ||
        (sub->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) {
        return false;
    }

    PirValueId cmp_v = sel->operands[0].u.val;
    if (cmp_v >= fn->values.len) return false;
    const PirValueDef *cvd = &fn->values.data[cmp_v];
    if (cvd->def_inst == PIR_INVALID_ID) return false;
    PirInstId cmp_id = cvd->def_inst;
    const PirInst *cmp = &fn->insts.data[cmp_id];
    if (cmp->operand_count != 2u || !pir_type_eq(cmp->ty, sel->ty)) return false;

    const PirOperand *a_w = &sub->operands[0];
    const PirOperand *b_w = &sub->operands[1];
    bool is_u = false, is_s = false;
    PirValueId cmp_b_val = PIR_INVALID_ID;
    if (x64_vec_oper_same(fn, &cmp->operands[0], a_w) && x64_vec_oper_same(fn, &cmp->operands[1], b_w)) {
        is_u = sub_when_true ? (cmp->op == PIR_OP_CMP_GE_U || cmp->op == PIR_OP_CMP_GT_U)
                             : (cmp->op == PIR_OP_CMP_LT_U || cmp->op == PIR_OP_CMP_LE_U);
        is_s = sub_when_true ? (cmp->op == PIR_OP_CMP_GE_S || cmp->op == PIR_OP_CMP_GT_S)
                             : (cmp->op == PIR_OP_CMP_LT_S || cmp->op == PIR_OP_CMP_LE_S);
        if (cmp->operands[1].kind == PIR_OPER_VAL) cmp_b_val = cmp->operands[1].u.val;
    } else if (x64_vec_oper_same(fn, &cmp->operands[0], b_w) && x64_vec_oper_same(fn, &cmp->operands[1], a_w)) {
        is_u = sub_when_true ? (cmp->op == PIR_OP_CMP_LE_U || cmp->op == PIR_OP_CMP_LT_U)
                             : (cmp->op == PIR_OP_CMP_GT_U || cmp->op == PIR_OP_CMP_GE_U);
        is_s = sub_when_true ? (cmp->op == PIR_OP_CMP_LE_S || cmp->op == PIR_OP_CMP_LT_S)
                             : (cmp->op == PIR_OP_CMP_GT_S || cmp->op == PIR_OP_CMP_GE_S);
        if (cmp->operands[0].kind == PIR_OPER_VAL) cmp_b_val = cmp->operands[0].u.val;
    }
    if (!is_u && !is_s) return false;

    /* LHS a_w must be zext from narrow destination vector type dvt */
    if (a_w->kind != PIR_OPER_VAL || a_w->u.val >= fn->values.len) return false;
    PirInstId za_id = fn->values.data[a_w->u.val].def_inst;
    if (za_id == PIR_INVALID_ID) return false;
    const PirInst *za = &fn->insts.data[za_id];
    if (za->op != PIR_OP_ZEXT || za->operand_count != 1u ||
        !pir_type_eq(za->operands[0].type, tr->ty)) {
        return false;
    }
    if (x64_val_def_is_fused(fn, inst_fused, &za->operands[0])) return false;

    /* RHS b_w must be zext(b_narrow), splat(const), or splat(scalar) */
    if (b_w->kind != PIR_OPER_VAL || b_w->u.val >= fn->values.len) return false;
    PirInstId bi_id = fn->values.data[b_w->u.val].def_inst;
    if (bi_id == PIR_INVALID_ID) return false;
    const PirInst *bi = &fn->insts.data[bi_id];

    X64TruncUsubMatch m;
    memset(&m, 0, sizeof(m));
    m.a_n            = za->operands[0];
    m.b_scalar_bytes = seb;
    m.sel_id         = sel_id;
    m.cmp_id         = cmp_id;
    m.sub_id         = sub_id;
    m.zero_val       = PIR_INVALID_ID;
    m.cmp_b_val      = cmp_b_val;
    m.sub_b_val      = b_w->u.val;

    if (zero_op->kind == PIR_OPER_VAL && zero_op->u.val < fn->values.len) {
        PirInstId zid = fn->values.data[zero_op->u.val].def_inst;
        if (zid != PIR_INVALID_ID && fn->insts.data[zid].op == PIR_OP_SPLAT) {
            m.zero_val = zero_op->u.val;
        }
    }

    if (bi->op == PIR_OP_ZEXT && bi->operand_count == 1u &&
        pir_type_eq(bi->operands[0].type, tr->ty)) {
        if (x64_val_def_is_fused(fn, inst_fused, &bi->operands[0])) return false;
        m.b_kind = X64_USUB_B_VEC;
        m.b_op   = bi->operands[0];
    } else if (bi->op == PIR_OP_SPLAT && bi->operand_count == 1u) {
        uint64_t cv = 0u;
        if (eval_const_int_op(fn, &bi->operands[0], &cv)) {
            uint64_t uval = (seb == 2u) ? (cv & 0xFFFFu)
                          : (seb == 4u) ? (cv & 0xFFFFFFFFu) : cv;
            if (is_s && uval > max_u) return false;
            m.b_kind  = X64_USUB_B_CONST;
            m.b_const = (uval > max_u) ? max_u : uval;
        } else {
            if (x64_val_def_is_fused(fn, inst_fused, &bi->operands[0])) return false;
            bool s_in_range = false;
            if (bi->operands[0].kind == PIR_OPER_VAL && bi->operands[0].u.val < fn->values.len) {
                PirInstId sd = fn->values.data[bi->operands[0].u.val].def_inst;
                if (sd != PIR_INVALID_ID) {
                    const PirInst *si = &fn->insts.data[sd];
                    if (si->op == PIR_OP_ZEXT && si->operand_count == 1u &&
                        si->operands[0].type.kind == PIR_TYPE_SCALAR) {
                        uint8_t ssrc_b = pir_type_mem_bytes(si->operands[0].type);
                        if (ssrc_b > 0u && ssrc_b <= deb) s_in_range = true;
                    }
                }
            }
            if (is_s && !s_in_range) return false;
            m.b_kind       = X64_USUB_B_SCALAR;
            m.b_op         = bi->operands[0];
            m.b_need_clamp = !s_in_range;
        }
    } else {
        return false;
    }

    uint32_t nf = 0u;
    if (fids) {
        bool fuse_sel = (sel_vd->def_block == bid && val_uses[sel_v] == 1u &&
                         !inst_fused[sel_id] && (!is_fusion_root || !is_fusion_root[sel_id]));
        bool fuse_cmp = (fuse_sel && cvd->def_block == bid && val_uses[cmp_v] == 1u &&
                         !inst_fused[cmp_id] && (!is_fusion_root || !is_fusion_root[cmp_id]));
        bool fuse_sub = (fuse_sel && svd->def_block == bid && val_uses[sub_op->u.val] == 1u &&
                         !inst_fused[sub_id] && (!is_fusion_root || !is_fusion_root[sub_id]));
        if (fuse_sel) fids[nf++] = sel_id;
        if (fuse_cmp) fids[nf++] = cmp_id;
        if (fuse_sub) fids[nf++] = sub_id;
        if (fuse_cmp && fuse_sub) {
            PirValueId evs[4];
            uint32_t nevs = 0u;
            evs[nevs++] = a_w->u.val;
            evs[nevs++] = a_w->u.val;
            if (m.b_kind == X64_USUB_B_VEC) {
                evs[nevs++] = b_w->u.val;
                evs[nevs++] = b_w->u.val;
            }
            x64_collect_ext_fids(fn, val_uses, inst_fused, is_fusion_root, bid, evs, nevs, fids, &nf);
        }
    }

    if (out) *out = m;
    if (out_nf) *out_nf = nf;
    return true;
}

typedef struct {
    bool       has_acc;
    bool       b0_splat;
    bool       b1_splat;
    PirOperand acc;
    PirOperand a0, b0, a1, b1;
} X64PmaddPairMatch;

static bool try_match_x64_pmaddwd_pair(const PirFunction *fn, const uint32_t *val_uses,
                                       const bool *inst_fused, const bool *is_fusion_root,
                                       bool check_fused, PirBlockId bid, const PirInst *add_ins,
                                       X64PmaddPairMatch *out, PirInstId *fids, uint32_t *out_nf) {
    if (add_ins->op != PIR_OP_ADD || add_ins->operand_count != 2u ||
        add_ins->ty.kind != PIR_TYPE_VECTOR ||
        (add_ins->ty.u.vec != PIR_VEC_V4I32 && add_ins->ty.u.vec != PIR_VEC_V8I32) ||
        (add_ins->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) {
        return false;
    }
    /* Form A: add(wmul0, wmul1) */
    if (add_ins->operands[0].kind == PIR_OPER_VAL && add_ins->operands[1].kind == PIR_OPER_VAL) {
        PirValueId v0 = add_ins->operands[0].u.val;
        PirValueId v1 = add_ins->operands[1].u.val;
        if (v0 != v1 && v0 < fn->values.len && v1 < fn->values.len &&
            val_uses[v0] == 1u && val_uses[v1] == 1u) {
            const PirValueDef *d0 = &fn->values.data[v0];
            const PirValueDef *d1 = &fn->values.data[v1];
            if (d0->def_inst != PIR_INVALID_ID && d0->def_block == bid &&
                d1->def_inst != PIR_INVALID_ID && d1->def_block == bid &&
                (check_fused ? (inst_fused[d0->def_inst] && inst_fused[d1->def_inst])
                             : (!inst_fused[d0->def_inst] && !inst_fused[d1->def_inst] &&
                                (!is_fusion_root || (!is_fusion_root[d0->def_inst] && !is_fusion_root[d1->def_inst]))))) {
                X64WmulMatch wm0, wm1;
                if (try_match_x64_wmul_i16(fn, inst_fused, &fn->insts.data[d0->def_inst], false, &wm0) &&
                    try_match_x64_wmul_i16(fn, inst_fused, &fn->insts.data[d1->def_inst], false, &wm1)) {
                    PirValueId evs[4] = { wm0.ev0, wm0.ev1, wm1.ev0, wm1.ev1 };
                    uint32_t nf = 0u;
                    if (fids) {
                        fids[nf++] = d0->def_inst;
                        fids[nf++] = d1->def_inst;
                        x64_collect_ext_fids(fn, val_uses, inst_fused, is_fusion_root, bid, evs, 4u, fids, &nf);
                    }
                    out->has_acc  = false;
                    out->b0_splat = wm0.b_is_splat;
                    out->b1_splat = wm1.b_is_splat;
                    out->a0 = wm0.a; out->b0 = wm0.b;
                    out->a1 = wm1.a; out->b1 = wm1.b;
                    if (out_nf) *out_nf = nf;
                    return true;
                }
            }
        }
    }
    /* Form B: add(add(acc, wmul0), wmul1) */
    for (uint32_t outer = 0u; outer < 2u; ++outer) {
        const PirOperand *op_in = &add_ins->operands[outer];
        const PirOperand *op_m1 = &add_ins->operands[1u - outer];
        if (op_in->kind != PIR_OPER_VAL || op_m1->kind != PIR_OPER_VAL) continue;
        PirValueId vin = op_in->u.val, vm1 = op_m1->u.val;
        if (vin == vm1 || vin >= fn->values.len || vm1 >= fn->values.len) continue;
        if (val_uses[vin] != 1u || val_uses[vm1] != 1u) continue;
        const PirValueDef *din = &fn->values.data[vin];
        const PirValueDef *dm1 = &fn->values.data[vm1];
        if (din->def_inst == PIR_INVALID_ID || din->def_block != bid ||
            dm1->def_inst == PIR_INVALID_ID || dm1->def_block != bid) continue;
        if (check_fused ? (!inst_fused[din->def_inst] || !inst_fused[dm1->def_inst])
                        : (inst_fused[din->def_inst] || inst_fused[dm1->def_inst] ||
                           (is_fusion_root && (is_fusion_root[din->def_inst] || is_fusion_root[dm1->def_inst])))) {
            continue;
        }
        const PirInst *in_add = &fn->insts.data[din->def_inst];
        if (in_add->op != PIR_OP_ADD || in_add->operand_count != 2u ||
            !pir_type_eq(in_add->ty, add_ins->ty) ||
            (in_add->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) {
            continue;
        }
        X64WmulMatch wm1;
        if (!try_match_x64_wmul_i16(fn, inst_fused, &fn->insts.data[dm1->def_inst], false, &wm1)) {
            continue;
        }
        for (uint32_t inner = 0u; inner < 2u; ++inner) {
            const PirOperand *op_m0 = &in_add->operands[inner];
            if (op_m0->kind != PIR_OPER_VAL || op_m0->u.val >= fn->values.len) continue;
            PirValueId vm0 = op_m0->u.val;
            if (vm0 == vm1 || val_uses[vm0] != 1u) continue;
            const PirValueDef *dm0 = &fn->values.data[vm0];
            if (dm0->def_inst == PIR_INVALID_ID || dm0->def_block != bid) continue;
            if (check_fused ? !inst_fused[dm0->def_inst]
                            : (inst_fused[dm0->def_inst] || (is_fusion_root && is_fusion_root[dm0->def_inst]))) {
                continue;
            }
            X64WmulMatch wm0;
            if (!try_match_x64_wmul_i16(fn, inst_fused, &fn->insts.data[dm0->def_inst], false, &wm0)) {
                continue;
            }
            const PirOperand *acc_op = &in_add->operands[1u - inner];
            if (x64_val_def_is_fused(fn, inst_fused, acc_op)) continue;
            PirValueId evs[4] = { wm0.ev0, wm0.ev1, wm1.ev0, wm1.ev1 };
            uint32_t nf = 0u;
            if (fids) {
                fids[nf++] = din->def_inst;
                fids[nf++] = dm0->def_inst;
                fids[nf++] = dm1->def_inst;
                x64_collect_ext_fids(fn, val_uses, inst_fused, is_fusion_root, bid, evs, 4u, fids, &nf);
            }
            out->has_acc  = true;
            out->b0_splat = wm0.b_is_splat;
            out->b1_splat = wm1.b_is_splat;
            out->acc = *acc_op;
            out->a0 = wm0.a; out->b0 = wm0.b;
            out->a1 = wm1.a; out->b1 = wm1.b;
            if (out_nf) *out_nf = nf;
            return true;
        }
    }
    return false;
}

typedef struct {
    bool       is_two_vec; /* true: add(shuf(p0,p1,even), shuf(p0,p1,odd)); false: add(p0, shuf(p0,[1,0,3,2])) */
    bool       b0_splat;
    bool       b1_splat;
    PirOperand a0, b0, a1, b1;
} X64PmaddHaddMatch;

static bool try_match_x64_pmaddwd_hadd(const PirFunction *fn, const uint32_t *val_uses,
                                       const bool *inst_fused, const bool *is_fusion_root,
                                       bool check_fused, PirBlockId bid, const PirInst *add_ins,
                                       X64PmaddHaddMatch *out, PirInstId *fids, uint32_t *out_nf) {
    if (add_ins->op != PIR_OP_ADD || add_ins->operand_count != 2u ||
        add_ins->ty.kind != PIR_TYPE_VECTOR ||
        (add_ins->ty.u.vec != PIR_VEC_V4I32 && add_ins->ty.u.vec != PIR_VEC_V8I32) ||
        (add_ins->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) {
        return false;
    }
    if (add_ins->operands[0].kind != PIR_OPER_VAL || add_ins->operands[1].kind != PIR_OPER_VAL) {
        return false;
    }
    PirValueId v0 = add_ins->operands[0].u.val;
    PirValueId v1 = add_ins->operands[1].u.val;
    if (v0 == v1 || v0 >= fn->values.len || v1 >= fn->values.len) return false;
    const PirValueDef *d0 = &fn->values.data[v0];
    const PirValueDef *d1 = &fn->values.data[v1];
    if (d0->def_inst == PIR_INVALID_ID || d0->def_block != bid ||
        d1->def_inst == PIR_INVALID_ID || d1->def_block != bid) return false;
    const PirInst *i0 = &fn->insts.data[d0->def_inst];
    const PirInst *i1 = &fn->insts.data[d1->def_inst];
    uint8_t nlanes = (add_ins->ty.u.vec == PIR_VEC_V4I32) ? 4u : 8u;

    /* C1: add.v{4,8}i32(shuffle(p0, p1, even), shuffle(p0, p1, odd)) */
    if (i0->op == PIR_OP_SHUFFLE && i1->op == PIR_OP_SHUFFLE &&
        i0->shuffle_len == nlanes && i1->shuffle_len == nlanes &&
        val_uses[v0] == 1u && val_uses[v1] == 1u &&
        (check_fused ? (inst_fused[d0->def_inst] && inst_fused[d1->def_inst])
                     : (!inst_fused[d0->def_inst] && !inst_fused[d1->def_inst] &&
                        (!is_fusion_root || (!is_fusion_root[d0->def_inst] && !is_fusion_root[d1->def_inst]))))) {
        static const uint8_t EVEN_M[8] = { 0u, 2u, 4u, 6u, 8u, 10u, 12u, 14u };
        static const uint8_t ODD_M[8]  = { 1u, 3u, 5u, 7u, 9u, 11u, 13u, 15u };
        const PirInst *se = NULL, *so = NULL;
        if (memcmp(i0->shuffle_mask, EVEN_M, nlanes) == 0 && memcmp(i1->shuffle_mask, ODD_M, nlanes) == 0) {
            se = i0; so = i1;
        } else if (memcmp(i1->shuffle_mask, EVEN_M, nlanes) == 0 && memcmp(i0->shuffle_mask, ODD_M, nlanes) == 0) {
            se = i1; so = i0;
        }
        if (se && so &&
            se->operands[0].kind == PIR_OPER_VAL && se->operands[1].kind == PIR_OPER_VAL &&
            so->operands[0].kind == PIR_OPER_VAL && so->operands[1].kind == PIR_OPER_VAL &&
            se->operands[0].u.val == so->operands[0].u.val &&
            se->operands[1].u.val == so->operands[1].u.val) {
            PirValueId p0v = se->operands[0].u.val;
            PirValueId p1v = se->operands[1].u.val;
            if (p0v != p1v && p0v < fn->values.len && p1v < fn->values.len &&
                val_uses[p0v] == 2u && val_uses[p1v] == 2u) {
                const PirValueDef *dp0 = &fn->values.data[p0v];
                const PirValueDef *dp1 = &fn->values.data[p1v];
                if (dp0->def_inst != PIR_INVALID_ID && dp0->def_block == bid &&
                    dp1->def_inst != PIR_INVALID_ID && dp1->def_block == bid &&
                    (check_fused ? (inst_fused[dp0->def_inst] && inst_fused[dp1->def_inst])
                                 : (!inst_fused[dp0->def_inst] && !inst_fused[dp1->def_inst] &&
                                    (!is_fusion_root || (!is_fusion_root[dp0->def_inst] && !is_fusion_root[dp1->def_inst]))))) {
                    X64WmulMatch wm0, wm1;
                    if (try_match_x64_wmul_i16(fn, inst_fused, &fn->insts.data[dp0->def_inst], false, &wm0) &&
                        try_match_x64_wmul_i16(fn, inst_fused, &fn->insts.data[dp1->def_inst], false, &wm1)) {
                        PirValueId evs[4] = { wm0.ev0, wm0.ev1, wm1.ev0, wm1.ev1 };
                        uint32_t nf = 0u;
                        if (fids) {
                            fids[nf++] = d0->def_inst;
                            fids[nf++] = d1->def_inst;
                            fids[nf++] = dp0->def_inst;
                            fids[nf++] = dp1->def_inst;
                            x64_collect_ext_fids(fn, val_uses, inst_fused, is_fusion_root, bid, evs, 4u, fids, &nf);
                        }
                        out->is_two_vec = true;
                        out->b0_splat   = wm0.b_is_splat;
                        out->b1_splat   = wm1.b_is_splat;
                        out->a0 = wm0.a; out->b0 = wm0.b;
                        out->a1 = wm1.a; out->b1 = wm1.b;
                        if (out_nf) *out_nf = nf;
                        return true;
                    }
                }
            }
        }
    }

    if (add_ins->ty.u.vec != PIR_VEC_V4I32) return false;

    /* C2: add.v4i32(p, shuffle(p, *, [1, 0, 3, 2])) */
    for (uint32_t side = 0u; side < 2u; ++side) {
        PirValueId pv = (side == 0u) ? v0 : v1;
        PirValueId sv = (side == 0u) ? v1 : v0;
        const PirValueDef *dp = (side == 0u) ? d0 : d1;
        const PirValueDef *ds = (side == 0u) ? d1 : d0;
        const PirInst *sh = &fn->insts.data[ds->def_inst];
        static const uint8_t SWAP_M[4] = { 1u, 0u, 3u, 2u };
        if (sh->op != PIR_OP_SHUFFLE || sh->shuffle_len != 4u ||
            memcmp(sh->shuffle_mask, SWAP_M, 4u) != 0 ||
            sh->operands[0].kind != PIR_OPER_VAL || sh->operands[0].u.val != pv) {
            continue;
        }
        uint32_t exp_p_uses = 2u + ((sh->operands[1].kind == PIR_OPER_VAL && sh->operands[1].u.val == pv) ? 1u : 0u);
        if (val_uses[sv] != 1u || val_uses[pv] != exp_p_uses) continue;
        if (check_fused ? (!inst_fused[ds->def_inst] || !inst_fused[dp->def_inst])
                        : (inst_fused[ds->def_inst] || inst_fused[dp->def_inst] ||
                           (is_fusion_root && (is_fusion_root[ds->def_inst] || is_fusion_root[dp->def_inst])))) {
            continue;
        }
        X64WmulMatch wm0;
        if (try_match_x64_wmul_i16(fn, inst_fused, &fn->insts.data[dp->def_inst], false, &wm0)) {
            PirValueId evs[2] = { wm0.ev0, wm0.ev1 };
            uint32_t nf = 0u;
            if (fids) {
                fids[nf++] = ds->def_inst;
                fids[nf++] = dp->def_inst;
                x64_collect_ext_fids(fn, val_uses, inst_fused, is_fusion_root, bid, evs, 2u, fids, &nf);
            }
            out->is_two_vec = false;
            out->b0_splat   = wm0.b_is_splat;
            out->b1_splat   = false;
            out->a0 = wm0.a; out->b0 = wm0.b;
            if (out_nf) *out_nf = nf;
            return true;
        }
    }
    return false;
}

typedef struct {
    bool        is_slot;
    uint32_t    slot_id;
    bool        is_sym;
    const char *sym_name;
    bool        has_idx;
    MVReg       base;
    MVReg       idx;
    uint8_t     shift;
    int64_t     disp;
} X64Addr;

static inline MOperand x64_addr_base_op(const X64Addr *a) {
    return a->is_sym ? mop_sym(a->sym_name, 0, false, false, false)
                     : mop_vreg_use(a->base);
}

static void match_mem_addr(X64ISelCtx *c, const PirOperand *ptr_op, X64Addr *out, uint32_t loc);

static void emit_alu_mem_op(X64ISelCtx *c, MOpcode alu_op, uint8_t w, MVReg dst,
                            const X64Addr *addr, uint32_t loc) {
    MInst mi;
    if (addr->is_slot) {
        mi = minst_make_3(MI_X64_ALU_RM, w, loc,
            mop_vreg_defuse(dst), mop_slot(addr->slot_id), mop_imm(addr->disp));
    } else if (addr->has_idx) {
        mi = minst_make_4(MI_X64_ALU_RM_IDX, w, loc,
            mop_vreg_defuse(dst), mop_vreg_use(addr->base), mop_vreg_use(addr->idx), mop_imm(addr->disp));
        mi.aux_width = addr->shift;
    } else {
        mi = minst_make_3(MI_X64_ALU_RM, w, loc,
            mop_vreg_defuse(dst), x64_addr_base_op(addr), mop_imm(addr->disp));
    }
    mi.aux_id = (uint32_t)alu_op;
    emit(c, mi);
}

static void emit_vex_bin(X64ISelCtx *c, MOpcode mop, uint8_t w,
                         MVReg dst, MVReg a, MVReg b, uint32_t loc) {
    if (pir_x64_use_vex(c->target) || w >= 32u) {
        emit(c, minst_make_3(mop, w, loc, mop_vreg_def(dst), mop_vreg_use(a), mop_vreg_use(b)));
    } else {
        emit_copy(c, dst, a, w, loc);
        emit(c, minst_make_2(mop, w, loc, mop_vreg_defuse(dst), mop_vreg_use(b)));
    }
}

static void emit_vex_shift_imm(X64ISelCtx *c, MOpcode sop, uint8_t w,
                               MVReg dst, MVReg src, uint8_t amt, uint32_t loc) {
    if (pir_x64_use_vex(c->target) || w >= 32u) {
        MInst sh = minst_make_2(sop, w, loc, mop_vreg_def(dst), mop_vreg_use(src));
        sh.aux_width = amt;
        emit(c, sh);
    } else {
        emit_copy(c, dst, src, w, loc);
        MInst sh = minst_make_1(sop, w, loc, mop_vreg_defuse(dst));
        sh.aux_width = amt;
        emit(c, sh);
    }
}

static void emit_fp_mem_op(X64ISelCtx *c, MOpcode fp_op, uint8_t w, MVReg dst, bool is_ucomi,
                           const X64Addr *addr, uint32_t loc) {
    MOperand op0 = is_ucomi ? mop_vreg_use(dst) : mop_vreg_defuse(dst);
    MInst mi;
    if (addr->is_slot) {
        mi = minst_make_3(MI_X64_FP_RM, w, loc, op0, mop_slot(addr->slot_id), mop_imm(addr->disp));
    } else if (addr->has_idx) {
        mi = minst_make_4(MI_X64_FP_RM_IDX, w, loc,
            op0, mop_vreg_use(addr->base), mop_vreg_use(addr->idx), mop_imm(addr->disp));
        mi.aux_width = addr->shift;
    } else {
        mi = minst_make_3(MI_X64_FP_RM, w, loc, op0, x64_addr_base_op(addr), mop_imm(addr->disp));
    }
    mi.aux_id = (uint32_t)fp_op;
    emit(c, mi);
}

static void emit_vex_fp_mem_op(X64ISelCtx *c, MOpcode fp_op, uint8_t w, MVReg dst, MVReg src1,
                               const X64Addr *addr, uint32_t loc) {
    if (!pir_x64_use_vex(c->target) && w < 32u) {
        emit_copy(c, dst, src1, w, loc);
        emit_fp_mem_op(c, fp_op, w, dst, false, addr, loc);
        return;
    }
    MInst mi;
    if (addr->is_slot) {
        mi = minst_make_4(MI_X64_FP_RM, w, loc,
            mop_vreg_def(dst), mop_vreg_use(src1), mop_slot(addr->slot_id), mop_imm(addr->disp));
    } else if (addr->has_idx) {
        mi = minst_make_5(MI_X64_FP_RM_IDX, w, loc,
            mop_vreg_def(dst), mop_vreg_use(src1),
            mop_vreg_use(addr->base), mop_vreg_use(addr->idx), mop_imm(addr->disp));
        mi.aux_width = addr->shift;
    } else {
        mi = minst_make_4(MI_X64_FP_RM, w, loc,
            mop_vreg_def(dst), mop_vreg_use(src1), x64_addr_base_op(addr), mop_imm(addr->disp));
    }
    mi.aux_id = (uint32_t)fp_op;
    emit(c, mi);
}

static void emit_fma_mem_op(X64ISelCtx *c, uint8_t w, uint8_t eb, uint32_t fma_aux_id,
                            MVReg dst, MVReg src1, const X64Addr *addr, uint32_t loc) {
    MInst mi;
    if (addr->is_slot) {
        mi = minst_make_4(MI_X64_VFMADD213_RM, w, loc,
            mop_vreg_defuse(dst), mop_vreg_use(src1), mop_slot(addr->slot_id), mop_imm(addr->disp));
    } else if (addr->has_idx) {
        mi = minst_make_5(MI_X64_VFMADD213_RM_IDX, w, loc,
            mop_vreg_defuse(dst), mop_vreg_use(src1),
            mop_vreg_use(addr->base), mop_vreg_use(addr->idx), mop_imm(addr->disp));
        mi.aux_lane2 = addr->shift;
    } else {
        mi = minst_make_4(MI_X64_VFMADD213_RM, w, loc,
            mop_vreg_defuse(dst), mop_vreg_use(src1), x64_addr_base_op(addr), mop_imm(addr->disp));
    }
    mi.aux_width = eb;
    mi.aux_id    = fma_aux_id;
    emit(c, mi);
}

static const PirOperand *x64_fma_peel_op(const X64ISelCtx *c, PirInstId iid,
                                         const PirInst *fma_ins, uint32_t k) {
    if ((c->fma_neg_mask[iid] & (1u << k)) != 0u &&
        fma_ins->operands[k].kind == PIR_OPER_VAL) {
        PirInstId nid = c->fn->values.data[fma_ins->operands[k].u.val].def_inst;
        if (nid != PIR_INVALID_ID && c->fn->insts.data[nid].op == PIR_OP_FNEG) {
            return &c->fn->insts.data[nid].operands[0];
        }
    }
    return &fma_ins->operands[k];
}

static bool x64_op_is_single_use(const X64ISelCtx *c, const PirOperand *op) {
    return op->kind == PIR_OPER_VAL && op->u.val < c->fn->values.len &&
           c->val_uses[op->u.val] == 1u;
}

static void emit_cmp_mem_reg(X64ISelCtx *c, uint8_t w, MVReg reg, bool mem_is_lhs,
                             const X64Addr *addr, uint32_t loc) {
    MInst mi;
    if (addr->is_slot) {
        mi = minst_make_3(MI_X64_CMP_RM, w, loc,
            mop_vreg_use(reg), mop_slot(addr->slot_id), mop_imm(addr->disp));
    } else if (addr->has_idx) {
        mi = minst_make_4(MI_X64_CMP_RM_IDX, w, loc,
            mop_vreg_use(reg), mop_vreg_use(addr->base), mop_vreg_use(addr->idx), mop_imm(addr->disp));
        mi.aux_width = addr->shift;
    } else {
        mi = minst_make_3(MI_X64_CMP_RM, w, loc,
            mop_vreg_use(reg), x64_addr_base_op(addr), mop_imm(addr->disp));
    }
    mi.aux_id = mem_is_lhs ? 1u : 0u;
    emit(c, mi);
}

static void emit_cmp_mem_imm(X64ISelCtx *c, uint8_t mb, int64_t simm,
                             const X64Addr *addr, uint32_t loc) {
    MInst mi;
    if (addr->is_slot) {
        mi = minst_make_3(MI_X64_CMP_MI, mb, loc,
            mop_imm(simm), mop_slot(addr->slot_id), mop_imm(addr->disp));
    } else if (addr->has_idx) {
        mi = minst_make_4(MI_X64_CMP_MI_IDX, mb, loc,
            mop_imm(simm), mop_vreg_use(addr->base), mop_vreg_use(addr->idx), mop_imm(addr->disp));
        mi.aux_width = addr->shift;
    } else {
        mi = minst_make_3(MI_X64_CMP_MI, mb, loc,
            mop_imm(simm), x64_addr_base_op(addr), mop_imm(addr->disp));
    }
    emit(c, mi);
}

static void emit_scalar_fp_ucomi(X64ISelCtx *c, const PirInst *ci, PirInstId cmp_iid,
                                 bool swap, uint32_t loc) {
    uint8_t fw = pir_type_vreg_bytes(ci->ty);
    MOpcode ucomi = (fw == 8u) ? MI_X64_UCOMISD : MI_X64_UCOMISS;
    int8_t fop = c->memop_fold_op[cmp_iid];
    int8_t rhs_idx = swap ? 0 : 1;
    if (fop == rhs_idx && ci->operands[rhs_idx].kind == PIR_OPER_VAL) {
        const PirInst *li = &c->fn->insts.data[c->fn->values.data[ci->operands[rhs_idx].u.val].def_inst];
        MVReg lhs = mat_op(c, &ci->operands[1 - rhs_idx], loc);
        X64Addr addr;
        match_mem_addr(c, &li->operands[0], &addr, loc);
        emit_fp_mem_op(c, ucomi, fw, lhs, true, &addr, loc);
        return;
    }
    MVReg fa = mat_op(c, &ci->operands[0], loc);
    MVReg fb = mat_op(c, &ci->operands[1], loc);
    emit(c, minst_make_2(ucomi, fw, loc,
        mop_vreg_use(swap ? fb : fa), mop_vreg_use(swap ? fa : fb)));
}

static MCond emit_scalar_int_cmp_flags(X64ISelCtx *c, const PirInst *inst, PirInstId cmp_iid,
                                       PirBlockId cur_pir_blk, uint32_t loc) {
    /* Fused cmp_eq/ne(and(shl(1, idx), mask), 0) / cmp_eq/ne(and(shr(mask, idx), 1), 0) -> bt! */
    {
        PirInstId and_id = PIR_INVALID_ID, sh_id = PIR_INVALID_ID;
        PirOperand bmask, bidx;
        uint8_t bw = 4u;
        MCond bcond = MCOND_CS;
        if (try_match_bt_cmp(c->fn, c->val_uses, cur_pir_blk, inst,
                             &and_id, &sh_id, &bmask, &bidx, &bw, &bcond) &&
            c->inst_fused[and_id] && c->inst_fused[sh_id]) {
            MVReg rm = mat_op(c, &bmask, loc);
            MVReg ri = mat_op(c, &bidx, loc);
            emit(c, minst_make_2(MI_X64_BT_RR, bw, loc, mop_vreg_use(rm), mop_vreg_use(ri)));
            return bcond;
        }
    }

    /* Fused cmp_eq/ne(and(x, y), 0) -> single `test` instruction! */
    PirInstId and_id = PIR_INVALID_ID;
    PirOperand tx, ty_op;
    bool y_imm = false;
    int64_t timm = 0;
    uint8_t tw = 4u;
    if (try_match_test_and(c->fn, c->val_uses, cur_pir_blk, inst,
                           &and_id, &tx, &ty_op, &y_imm, &timm, &tw) &&
        c->inst_fused[and_id]) {
        MVReg rx = mat_op(c, &tx, loc);
        if (y_imm) {
            emit(c, minst_make_2(MI_X64_TEST_RI, tw, loc, mop_vreg_use(rx), mop_imm(timm)));
        } else {
            MVReg ry = mat_op(c, &ty_op, loc);
            emit(c, minst_make_2(MI_X64_TEST_RR, tw, loc, mop_vreg_use(rx), mop_vreg_use(ry)));
        }
        return int_cmp_to_cond(inst->op);
    }

    /* Folded memory-operand comparison: cmp [mem], imm / cmp [mem], reg / cmp reg, [mem]. */
    int8_t fop = c->memop_fold_op[cmp_iid];
    if (fop == 0 || fop == 1) {
        const PirInst *li = &c->fn->insts.data[c->fn->values.data[inst->operands[fop].u.val].def_inst];
        uint8_t mb = pir_type_mem_bytes(inst->ty);
        X64Addr addr;
        match_mem_addr(c, &li->operands[0], &addr, loc);
        if (fop == 0 && inst->operands[1].kind == PIR_OPER_IMM_INT) {
            uint64_t raw = pir_isel_eval_imm_u64(&inst->operands[1]);
            int64_t simm = (mb == 1u) ? (int64_t)(int8_t)raw
                         : (mb == 2u) ? (int64_t)(int16_t)raw
                         : (mb == 4u) ? (int64_t)(int32_t)raw : (int64_t)raw;
            emit_cmp_mem_imm(c, mb, simm, &addr, loc);
            return int_cmp_to_cond(inst->op);
        }
        MVReg other = mat_op(c, &inst->operands[1 - fop], loc);
        emit_cmp_mem_reg(c, mb, other, fop == 0, &addr, loc);
        return int_cmp_to_cond(inst->op);
    }

    bool is_signed = int_cmp_is_signed(inst->op);
    uint8_t w = pir_type_vreg_bytes(inst->ty);
    MVReg lhs_raw = mat_op(c, &inst->operands[0], loc);
    MVReg lhs = (!is_signed && is_already_zext_subword(c, &inst->operands[0], inst->ty))
                ? lhs_raw
                : normalize_int(c, lhs_raw, inst->ty, is_signed, loc);

    if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
        uint64_t raw = pir_isel_eval_imm_u64(&inst->operands[1]);
        if (w == 8u || (inst->ty.kind == PIR_TYPE_SCALAR && inst->ty.u.scalar == PIR_SCALAR_I32)) {
            if (raw == 0u && (inst->op == PIR_OP_CMP_EQ || inst->op == PIR_OP_CMP_NE ||
                              inst->op == PIR_OP_CMP_LT_S || inst->op == PIR_OP_CMP_GE_S ||
                              inst->op == PIR_OP_CMP_GT_S || inst->op == PIR_OP_CMP_LE_S)) {
                emit(c, minst_make_2(MI_X64_TEST_RR, w, loc, mop_vreg_use(lhs), mop_vreg_use(lhs)));
                return int_cmp_to_cond(inst->op);
            }
            if (fits_simm32(raw, w)) {
                MInst cmp = minst_make_2(MI_X64_CMP_RI, w, loc,
                    mop_vreg_use(lhs), mop_imm(sign_ext_imm(raw, w)));
                emit(c, cmp);
                return int_cmp_to_cond(inst->op);
            }
        } else if (inst->ty.kind == PIR_TYPE_SCALAR &&
                   (inst->ty.u.scalar == PIR_SCALAR_I8 || inst->ty.u.scalar == PIR_SCALAR_I16)) {
            int64_t norm = (inst->ty.u.scalar == PIR_SCALAR_I8)
                           ? (is_signed ? (int64_t)(int8_t)raw : (int64_t)(uint8_t)raw)
                           : (is_signed ? (int64_t)(int16_t)raw : (int64_t)(uint16_t)raw);
            if (norm == 0 && (inst->op == PIR_OP_CMP_EQ || inst->op == PIR_OP_CMP_NE || is_signed)) {
                emit(c, minst_make_2(MI_X64_TEST_RR, 4u, loc, mop_vreg_use(lhs), mop_vreg_use(lhs)));
                return int_cmp_to_cond(inst->op);
            }
            emit(c, minst_make_2(MI_X64_CMP_RI, 4u, loc, mop_vreg_use(lhs), mop_imm(norm)));
            return int_cmp_to_cond(inst->op);
        }
    }
    MVReg rhs_raw = mat_op(c, &inst->operands[1], loc);
    MVReg rhs = (!is_signed && is_already_zext_subword(c, &inst->operands[1], inst->ty))
                ? rhs_raw
                : normalize_int(c, rhs_raw, inst->ty, is_signed, loc);
    emit(c, minst_make_2(MI_X64_CMP_RR, w, loc, mop_vreg_use(lhs), mop_vreg_use(rhs)));
    return int_cmp_to_cond(inst->op);
}

/* =========================================================================
 * Vector (Baseline SSE2) Helpers
 * ========================================================================= */

static void emit_vec_store_slot(X64ISelCtx *c, MVReg v, uint32_t slot_id, uint8_t vb, uint32_t loc) {
    emit(c, minst_make_2(MI_STORE_SLOT, vb, loc, mop_vreg_use(v), mop_slot(slot_id)));
}

static void emit_vec_load_slot(X64ISelCtx *c, MVReg dst, uint32_t slot_id, uint8_t vb, uint32_t loc) {
    emit(c, minst_make_2(MI_LOAD_SLOT, vb, loc, mop_vreg_def(dst), mop_slot(slot_id)));
}

static MVReg emit_slot_addr(X64ISelCtx *c, uint32_t slot_id, int64_t off, uint32_t loc) {
    MVReg p = new_gp(c, 8u);
    emit(c, minst_make_3(MI_FRAME_ADDR, 8u, loc, mop_vreg_def(p), mop_slot(slot_id), mop_imm(off)));
    return p;
}

static bool try_emit_x64_vpmovx(X64ISelCtx *c, MVReg dst0, MVReg src,
                                PirOpcode op, PirVecType svt, PirVecType dvt, uint32_t loc) {
    uint8_t seb = pir_type_mem_bytes(pir_type_scalar(pir_vec_elem_scalar(svt)));
    uint8_t deb = pir_type_mem_bytes(pir_type_scalar(pir_vec_elem_scalar(dvt)));
    uint8_t dvb = (uint8_t)(pir_vec_bits(dvt) / 8u);
    bool can = (dvb == 16u && pir_x64_use_vex(c->target)) ||
               (dvb == 32u && c->target->caps.max_simd_bits >= 256u) ||
               (dvb == 64u && c->target->caps.max_simd_bits >= 512u);
    if (!can) return false;
    bool is_sx = (op == PIR_OP_SEXT);
    uint32_t kind = UINT32_MAX;
    if      (seb == 1u && deb == 2u) kind = is_sx ? 1u : 0u;
    else if (seb == 2u && deb == 4u) kind = is_sx ? 3u : 2u;
    else if (seb == 4u && deb == 8u) kind = is_sx ? 5u : 4u;
    else if (seb == 1u && deb == 4u) kind = is_sx ? 7u : 6u;
    else if (seb == 2u && deb == 8u) kind = is_sx ? 9u : 8u;
    else if (seb == 1u && deb == 8u) kind = is_sx ? 11u : 10u;
    if (kind == UINT32_MAX) return false;
    MInst pm = minst_make_2(MI_X64_VPMOVX, dvb, loc, mop_vreg_def(dst0), mop_vreg_use(src));
    pm.aux_id = kind;
    emit(c, pm);
    return true;
}

static bool try_emit_x64_vec_trunc(X64ISelCtx *c, MVReg dst0, MVReg src,
                                   PirVecType svt, PirVecType dvt, uint32_t loc) {
    uint8_t svb = (uint8_t)(pir_vec_bits(svt) / 8u);
    /* 1. AVX-512 512-bit source narrowing via single vpmov{wb,dw,qd,db,qw,qb} */
    if (svb == 64u && c->target->caps.max_simd_bits >= 512u) {
        uint8_t seb = pir_type_mem_bytes(pir_type_scalar(pir_vec_elem_scalar(svt)));
        uint8_t deb = pir_type_mem_bytes(pir_type_scalar(pir_vec_elem_scalar(dvt)));
        uint32_t kind = UINT32_MAX;
        if      (seb == 2u && deb == 1u) kind = 0u; /* vpmovwb ymm, zmm */
        else if (seb == 4u && deb == 2u) kind = 1u; /* vpmovdw ymm, zmm */
        else if (seb == 8u && deb == 4u) kind = 2u; /* vpmovqd ymm, zmm */
        else if (seb == 4u && deb == 1u) kind = 3u; /* vpmovdb xmm, zmm */
        else if (seb == 8u && deb == 2u) kind = 4u; /* vpmovqw xmm, zmm */
        else if (seb == 8u && deb == 1u) kind = 5u; /* vpmovqb xmm, zmm */
        if (kind != UINT32_MAX) {
            MInst pm = minst_make_2(MI_X64_VPMOV_TRUNC, 64u, loc,
                                    mop_vreg_def(dst0), mop_vreg_use(src));
            pm.aux_id = kind;
            emit(c, pm);
            return true;
        }
    }
    /* 2. 64->32 narrowing */
    if (svt == PIR_VEC_V2I64 && dvt == PIR_VEC_V2I32) {
        MInst sh = minst_make_2(MI_X64_PSHUFD, 16u, loc, mop_vreg_def(dst0), mop_vreg_use(src));
        sh.aux_width = 0x08u; /* [0, 2, 0, 0] */
        emit(c, sh);
        return true;
    }
    if (svt == PIR_VEC_V4I64 && dvt == PIR_VEC_V4I32 && c->target->caps.max_simd_bits >= 256u) {
        MVReg t1 = new_fp(c, 32u), t2 = new_fp(c, 32u);
        MInst sh = minst_make_2(MI_X64_PSHUFD, 32u, loc, mop_vreg_def(t1), mop_vreg_use(src));
        sh.aux_width = 0x08u; /* [0, 2, 0, 0] per 128b lane */
        emit(c, sh);
        MInst pq = minst_make_2(MI_X64_VPERMQ, 32u, loc, mop_vreg_def(t2), mop_vreg_use(t1));
        pq.aux_width = 0xD8u; /* [0, 2, 1, 3] -> low 128b = [d0_lo, d1_lo, d2_lo, d3_lo] */
        emit(c, pq);
        emit_copy(c, dst0, t2, 16u, loc);
        return true;
    }
    /* 3. 32->16 and 16->8 narrowing (128b -> 64b, SSE2 & AVX2, zero constants) */
    if ((svt == PIR_VEC_V4I32 && dvt == PIR_VEC_V4I16) ||
        (svt == PIR_VEC_V8I16 && dvt == PIR_VEC_V8I8)) {
        bool is_w2h = (svt == PIR_VEC_V4I32);
        uint8_t amt = is_w2h ? 16u : 8u;
        MOpcode pack_op = is_w2h ? MI_X64_PACKSSDW : MI_X64_PACKSSWB;
        MVReg t1 = new_fp(c, 16u), t2 = new_fp(c, 16u), pk = new_fp(c, 16u);
        emit_vex_shift_imm(c, is_w2h ? MI_X64_PSLLD_I : MI_X64_PSLLW_I, 16u, t1, src, amt, loc);
        emit_vex_shift_imm(c, is_w2h ? MI_X64_PSRAD_I : MI_X64_PSRAW_I, 16u, t2, t1, amt, loc);
        if (pir_x64_use_vex(c->target)) {
            emit(c, minst_make_3(pack_op, 16u, loc,
                                 mop_vreg_def(pk), mop_vreg_use(t2), mop_vreg_use(t2)));
        } else {
            emit_copy(c, pk, t2, 16u, loc);
            emit(c, minst_make_2(pack_op, 16u, loc, mop_vreg_defuse(pk), mop_vreg_use(pk)));
        }
        emit_copy(c, dst0, pk, 8u, loc);
        return true;
    }
    /* 4. 32->16 and 16->8 narrowing (256b -> 128b, AVX2, zero constants) */
    if (((svt == PIR_VEC_V8I32  && dvt == PIR_VEC_V8I16) ||
         (svt == PIR_VEC_V16I16 && dvt == PIR_VEC_V16I8)) &&
        c->target->caps.max_simd_bits >= 256u) {
        bool is_w2h = (svt == PIR_VEC_V8I32);
        uint8_t amt = is_w2h ? 16u : 8u;
        MOpcode pack_op = is_w2h ? MI_X64_PACKSSDW : MI_X64_PACKSSWB;
        MVReg t1 = new_fp(c, 32u), t2 = new_fp(c, 32u), pk = new_fp(c, 32u), pq_d = new_fp(c, 32u);
        emit_vex_shift_imm(c, is_w2h ? MI_X64_PSLLD_I : MI_X64_PSLLW_I, 32u, t1, src, amt, loc);
        emit_vex_shift_imm(c, is_w2h ? MI_X64_PSRAD_I : MI_X64_PSRAW_I, 32u, t2, t1, amt, loc);
        emit(c, minst_make_3(pack_op, 32u, loc,
                             mop_vreg_def(pk), mop_vreg_use(t2), mop_vreg_use(t2)));
        MInst pq = minst_make_2(MI_X64_VPERMQ, 32u, loc, mop_vreg_def(pq_d), mop_vreg_use(pk));
        pq.aux_width = 0xD8u; /* [0, 2, 1, 3] -> low 128b = all packed lanes */
        emit(c, pq);
        emit_copy(c, dst0, pq_d, 16u, loc);
        return true;
    }
    /* 5. Multi-step narrowing chains (v8i32->v8i8, v4i64->v4i16) */
    if (svt == PIR_VEC_V8I32 && dvt == PIR_VEC_V8I8 && c->target->caps.max_simd_bits >= 256u) {
        MVReg mid = new_fp(c, 16u);
        try_emit_x64_vec_trunc(c, mid, src, PIR_VEC_V8I32, PIR_VEC_V8I16, loc);
        try_emit_x64_vec_trunc(c, dst0, mid, PIR_VEC_V8I16, PIR_VEC_V8I8, loc);
        return true;
    }
    if (svt == PIR_VEC_V4I64 && dvt == PIR_VEC_V4I16 && c->target->caps.max_simd_bits >= 256u) {
        MVReg mid = new_fp(c, 16u);
        try_emit_x64_vec_trunc(c, mid, src, PIR_VEC_V4I64, PIR_VEC_V4I32, loc);
        try_emit_x64_vec_trunc(c, dst0, mid, PIR_VEC_V4I32, PIR_VEC_V4I16, loc);
        return true;
    }
    return false;
}

static uint32_t x64_movx_domain(PirType ty) {
    if (ty.kind != PIR_TYPE_VECTOR || pir_vec_bits(ty.u.vec) < 128u) return 0u;
    PirScalarType el = pir_vec_elem_scalar(ty.u.vec);
    if (el == PIR_SCALAR_F32) return 1u;
    if (el == PIR_SCALAR_F64) return 2u;
    return 3u;
}

static uint8_t pack_perm4(const uint8_t p[4]) {
    return (uint8_t)(p[0] | (p[1] << 2u) | (p[2] << 4u) | (p[3] << 6u));
}

/* Match an in-place 32-bit/64-bit blend of two vectors (128-bit or 256-bit) -> single vpblendd. */
static bool try_emit_x64_vpblendd(X64ISelCtx *c, MVReg dst0, MVReg va, MVReg vb_r,
                                  const uint8_t *mask, uint32_t lanes,
                                  uint8_t eb, uint8_t vb, uint32_t loc) {
    if ((vb != 16u && vb != 32u) || c->target->caps.max_simd_bits < 256u) return false;
    uint8_t imm = 0u;
    if (eb == 8u) {
        for (uint32_t q = 0u; q < lanes; ++q) {
            if (mask[q] == q) {
                /* select from va (bits 00) */
            } else if (mask[q] == lanes + q) {
                imm = (uint8_t)(imm | (3u << (2u * q)));
            } else {
                return false;
            }
        }
    } else if (eb == 1u || eb == 2u || eb == 4u) {
        uint32_t nd  = (uint32_t)vb / 4u;
        uint32_t epd = 4u / (uint32_t)eb;
        for (uint32_t d = 0u; d < nd; ++d) {
            uint32_t base_l = d * epd;
            bool from_a = true, from_b = true;
            for (uint32_t s = 0u; s < epd; ++s) {
                if (mask[base_l + s] != base_l + s)         from_a = false;
                if (mask[base_l + s] != lanes + base_l + s) from_b = false;
            }
            if (from_b) {
                imm = (uint8_t)(imm | (1u << d));
            } else if (!from_a) {
                return false;
            }
        }
    } else {
        return false;
    }
    MInst bl = minst_make_3(MI_X64_VPBLENDD, vb, loc,
                            mop_vreg_def(dst0), mop_vreg_use(va), mop_vreg_use(vb_r));
    bl.aux_width = imm;
    emit(c, bl);
    return true;
}

static void emit_x64_shufps(X64ISelCtx *c, uint8_t vb, MVReg dst, MVReg s0, MVReg s1,
                            uint8_t imm, uint32_t loc) {
    if (pir_x64_use_vex(c->target) || vb >= 32u) {
        MInst sh = minst_make_3(MI_X64_SHUFPS, vb, loc,
                                mop_vreg_def(dst), mop_vreg_use(s0), mop_vreg_use(s1));
        sh.aux_width = imm;
        emit(c, sh);
        return;
    }
    emit_copy(c, dst, s0, vb, loc);
    MInst sh = minst_make_2(MI_X64_SHUFPS, vb, loc,
                            mop_vreg_defuse(dst), mop_vreg_use(s1));
    sh.aux_width = imm;
    emit(c, sh);
}

static void emit_x64_vec2(X64ISelCtx *c, MOpcode op, uint8_t vb, MVReg dst,
                          MVReg s0, MVReg s1, uint32_t loc) {
    if (pir_x64_use_vex(c->target) || vb >= 32u) {
        emit(c, minst_make_3(op, vb, loc,
                             mop_vreg_def(dst), mop_vreg_use(s0), mop_vreg_use(s1)));
        return;
    }
    emit_copy(c, dst, s0, vb, loc);
    emit(c, minst_make_2(op, vb, loc, mop_vreg_defuse(dst), mop_vreg_use(s1)));
}

/* General 128-bit 4x32-bit shuffle of (va, vb_r) with m[0..3] in 0..7 (1-2 insns, zero stack). */
static void emit_x64_128_shuf4x32(X64ISelCtx *c, MVReg dst0, MVReg va, MVReg vb_r,
                                  const uint8_t m[4], uint32_t loc) {
    uint32_t na = 0u;
    for (uint32_t l = 0u; l < 4u; ++l) {
        if (m[l] < 4u) na++;
    }
    if (na == 4u || na == 0u) {
        MVReg sv = (na == 4u) ? va : vb_r;
        uint8_t off = (na == 4u) ? 0u : 4u;
        bool ident = (m[0] == off && m[1] == off + 1u && m[2] == off + 2u && m[3] == off + 3u);
        if (ident) {
            emit_copy(c, dst0, sv, 16u, loc);
            return;
        }
        uint8_t p4[4] = {
            (uint8_t)((m[0] - off) & 3u), (uint8_t)((m[1] - off) & 3u),
            (uint8_t)((m[2] - off) & 3u), (uint8_t)((m[3] - off) & 3u)
        };
        MInst sh = minst_make_2(MI_X64_PSHUFD, 16u, loc, mop_vreg_def(dst0), mop_vreg_use(sv));
        sh.aux_width = pack_perm4(p4);
        emit(c, sh);
        return;
    }
    if (try_emit_x64_vpblendd(c, dst0, va, vb_r, m, 4u, 4u, 16u, loc)) {
        return;
    }
    bool lo_a = (m[0] < 4u && m[1] < 4u && m[2] >= 4u && m[3] >= 4u);
    bool lo_b = (m[0] >= 4u && m[1] >= 4u && m[2] < 4u && m[3] < 4u);
    if (lo_a || lo_b) {
        MVReg s0 = lo_a ? va : vb_r;
        MVReg s1 = lo_a ? vb_r : va;
        uint8_t imm = (uint8_t)((m[0] & 3u) | ((m[1] & 3u) << 2u) |
                                ((m[2] & 3u) << 4u) | ((m[3] & 3u) << 6u));
        emit_x64_shufps(c, 16u, dst0, s0, s1, imm, loc);
        return;
    }
    if (m[0] == 0u && m[1] == 4u && m[2] == 1u && m[3] == 5u) {
        emit_x64_vec2(c, MI_X64_UNPCKLPS, 16u, dst0, va, vb_r, loc);
        return;
    }
    if (m[0] == 4u && m[1] == 0u && m[2] == 5u && m[3] == 1u) {
        emit_x64_vec2(c, MI_X64_UNPCKLPS, 16u, dst0, vb_r, va, loc);
        return;
    }
    if (m[0] == 2u && m[1] == 6u && m[2] == 3u && m[3] == 7u) {
        emit_x64_vec2(c, MI_X64_UNPCKHPS, 16u, dst0, va, vb_r, loc);
        return;
    }
    if (m[0] == 6u && m[1] == 2u && m[2] == 7u && m[3] == 3u) {
        emit_x64_vec2(c, MI_X64_UNPCKHPS, 16u, dst0, vb_r, va, loc);
        return;
    }
    if (na == 2u) {
        uint8_t a_l[2] = { 0u, 0u }, b_l[2] = { 0u, 0u }, perm[4] = { 0u, 0u, 0u, 0u };
        uint32_t ai = 0u, bi = 0u;
        for (uint32_t l = 0u; l < 4u; ++l) {
            if (m[l] < 4u) {
                perm[l] = (uint8_t)ai;
                a_l[ai++] = (uint8_t)(m[l] & 3u);
            } else {
                perm[l] = (uint8_t)(2u + bi);
                b_l[bi++] = (uint8_t)(m[l] & 3u);
            }
        }
        MVReg t = new_fp(c, 16u);
        uint8_t simm = (uint8_t)(a_l[0] | (a_l[1] << 2u) | (b_l[0] << 4u) | (b_l[1] << 6u));
        emit_x64_shufps(c, 16u, t, va, vb_r, simm, loc);
        MInst ps = minst_make_2(MI_X64_PSHUFD, 16u, loc, mop_vreg_def(dst0), mop_vreg_use(t));
        ps.aux_width = pack_perm4(perm);
        emit(c, ps);
        return;
    }
    /* na == 1u || na == 3u */
    bool maj_a = (na == 3u);
    MVReg s_maj = maj_a ? va : vb_r;
    MVReg s_min = maj_a ? vb_r : va;
    uint32_t k_min = 0u;
    for (uint32_t l = 0u; l < 4u; ++l) {
        if ((maj_a && m[l] >= 4u) || (!maj_a && m[l] < 4u)) {
            k_min = l;
            break;
        }
    }
    uint32_t k_pair = k_min ^ 1u;
    uint8_t l_min  = (uint8_t)(m[k_min] & 3u);
    uint8_t l_pair = (uint8_t)(m[k_pair] & 3u);
    MVReg t = new_fp(c, 16u);
    uint8_t imm1 = (uint8_t)(l_pair | (l_pair << 2u) | (l_min << 4u) | (l_min << 6u));
    emit_x64_shufps(c, 16u, t, s_maj, s_min, imm1, loc);
    if (k_min < 2u) {
        unsigned p0 = (k_min == 0u) ? 2u : 0u;
        unsigned p1 = (k_min == 0u) ? 0u : 2u;
        uint8_t imm2 = (uint8_t)(p0 | (p1 << 2u) |
                                 (((unsigned)m[2] & 3u) << 4u) |
                                 (((unsigned)m[3] & 3u) << 6u));
        emit_x64_shufps(c, 16u, dst0, t, s_maj, imm2, loc);
    } else {
        unsigned p2 = (k_min == 2u) ? 2u : 0u;
        unsigned p3 = (k_min == 2u) ? 0u : 2u;
        uint8_t imm2 = (uint8_t)(((unsigned)m[0] & 3u) |
                                 (((unsigned)m[1] & 3u) << 2u) |
                                 (p2 << 4u) | (p3 << 6u));
        emit_x64_shufps(c, 16u, dst0, s_maj, t, imm2, loc);
    }
}

/* Match a shuffle mask that permutes `n_chunks` (<=4) contiguous `chunk_bytes`-sized
 * chunks identically within every `outer_bytes` block at byte sub-offset `sub_off`. */
static bool match_uniform_chunk_perm(const uint8_t *mask, uint32_t base_off, uint8_t eb,
                                     uint32_t vb, uint32_t outer_bytes, uint32_t sub_off,
                                     uint32_t chunk_bytes, uint32_t n_chunks, uint8_t perm[4]) {
    if (eb > chunk_bytes || (chunk_bytes % eb) != 0u || (outer_bytes % eb) != 0u) return false;
    uint32_t l_outer = outer_bytes / eb;
    uint32_t l_sub   = sub_off / eb;
    uint32_t l_chunk = chunk_bytes / eb;
    uint32_t l_span  = n_chunks * l_chunk;
    uint32_t n_outer = vb / outer_bytes;
    for (uint32_t blk = 0u; blk < n_outer; ++blk) {
        uint32_t win = blk * l_outer + l_sub;
        for (uint32_t ch = 0u; ch < n_chunks; ++ch) {
            uint32_t m0 = (uint32_t)(mask[win + ch * l_chunk] - base_off);
            if (m0 < win || m0 >= win + l_span || ((m0 - win) % l_chunk) != 0u) return false;
            uint8_t src_ch = (uint8_t)((m0 - win) / l_chunk);
            for (uint32_t s = 1u; s < l_chunk; ++s) {
                if ((uint32_t)(mask[win + ch * l_chunk + s] - base_off) != m0 + s) return false;
            }
            if (blk == 0u) perm[ch] = src_ch;
            else if (perm[ch] != src_ch) return false;
        }
    }
    return true;
}

/* Fast paths for 256-bit (AVX2) and 512-bit (AVX-512) single-source shuffles. */
static bool try_emit_x64_wide_shuffle(X64ISelCtx *c, MVReg dst0, MVReg va, MVReg vb_r,
                                      const PirInst *inst, uint32_t lanes,
                                      uint8_t eb, uint8_t vb, uint32_t loc) {
    const uint8_t *mask = inst->shuffle_mask;
    bool all_a = true, all_b = true;
    for (uint32_t l = 0u; l < lanes; ++l) {
        if (mask[l] >= lanes) all_a = false;
        else                  all_b = false;
    }
    if (!all_a && !all_b) {
        /* 2-source 256-bit (AVX2) register-only shuffles:
         *  1. In-lane 32b/64b blend -> single vpblendd (all element widths)
         *  2. 128-bit half selection/concat -> single vperm2i128 (all element widths)
         *  3. uzp1/uzp2, zip1/zip2 (eb=2/4/8)
         *  4. All 2-source v4i64/v4f64 (vpunpckl/hqdq or vpermq + vpblendd)
         *  5. In-lane & 2-half-per-output 2-source v8i32/v8f32 (vunpck/vshufps/vpshufd+vpblendd/vextracti128+vinserti128)
         *  6. In-lane v16i16/v32i8 punpck */
        if (vb == 32u && c->target->caps.max_simd_bits >= 256u) {
            /* 1. Single-instruction vpblendd for in-place 32b/64b blends (all eb). */
            if (try_emit_x64_vpblendd(c, dst0, va, vb_r, mask, lanes, eb, 32u, loc)) {
                return true;
            }
            /* 2. Whole 128-bit half selection/concat -> single vperm2i128 (all eb). */
            uint32_t hl = lanes >> 1u;
            uint8_t sel[2] = { 0xFFu, 0xFFu };
            for (uint32_t h = 0u; h < 2u; ++h) {
                for (uint8_t cand = 0u; cand < 4u; ++cand) {
                    uint32_t cbase = (cand < 2u) ? ((uint32_t)cand * hl)
                                                 : (lanes + (uint32_t)(cand - 2u) * hl);
                    bool ok_h = true;
                    for (uint32_t l = 0u; l < hl; ++l) {
                        if (mask[h * hl + l] != cbase + l) { ok_h = false; break; }
                    }
                    if (ok_h) { sel[h] = cand; break; }
                }
            }
            if (sel[0] != 0xFFu && sel[1] != 0xFFu) {
                MInst vp = minst_make_3(MI_X64_VPERM2I128, 32u, loc,
                                        mop_vreg_def(dst0), mop_vreg_use(va), mop_vreg_use(vb_r));
                vp.aux_width = (uint8_t)(sel[0] | (sel[1] << 4u));
                emit(c, vp);
                return true;
            }
            /* 3. uzp1/uzp2 and zip1/zip2 (eb == 2, 4, 8). */
            if (eb == 2u || eb == 4u || eb == 8u) {
                bool uzp1_ab = (eb >= 4u), uzp1_ba = (eb >= 4u);
                bool uzp2_ab = (eb >= 4u), uzp2_ba = (eb >= 4u);
                bool zip1_ab = true, zip1_ba = true, zip2_ab = true, zip2_ba = true;
                for (uint32_t l = 0u; l < lanes; ++l) {
                    uint8_t m = mask[l];
                    if (eb >= 4u) {
                        uint32_t u1  = 2u * l;
                        uint32_t u1s = (u1 < lanes) ? (lanes + u1) : (u1 - lanes);
                        uint32_t u2  = 2u * l + 1u;
                        uint32_t u2s = (u2 < lanes) ? (lanes + u2) : (u2 - lanes);
                        if (m != u1)  uzp1_ab = false;
                        if (m != u1s) uzp1_ba = false;
                        if (m != u2)  uzp2_ab = false;
                        if (m != u2s) uzp2_ba = false;
                    }
                    uint32_t k   = l >> 1u;
                    uint32_t z1  = ((l & 1u) == 0u) ? k : (lanes + k);
                    uint32_t z1s = ((l & 1u) == 0u) ? (lanes + k) : k;
                    uint32_t z2  = ((l & 1u) == 0u) ? (hl + k) : (lanes + hl + k);
                    uint32_t z2s = ((l & 1u) == 0u) ? (lanes + hl + k) : (hl + k);
                    if (m != z1)  zip1_ab = false;
                    if (m != z1s) zip1_ba = false;
                    if (m != z2)  zip2_ab = false;
                    if (m != z2s) zip2_ba = false;
                }
                if (uzp1_ab || uzp1_ba || uzp2_ab || uzp2_ba) {
                    bool is_odd = (uzp2_ab || uzp2_ba);
                    bool swap   = (uzp1_ba || uzp2_ba);
                    MVReg sa = swap ? vb_r : va;
                    MVReg sb = swap ? va   : vb_r;
                    MVReg t0 = new_fp(c, 32u);
                    if (eb == 4u) {
                        emit_x64_shufps(c, 32u, t0, sa, sb, is_odd ? 0xDDu : 0x88u, loc);
                    } else {
                        emit_x64_vec2(c, is_odd ? MI_X64_PUNPCKHQDQ : MI_X64_PUNPCKLQDQ,
                                      32u, t0, sa, sb, loc);
                    }
                    MInst pq = minst_make_2(MI_X64_VPERMQ, 32u, loc,
                                            mop_vreg_def(dst0), mop_vreg_use(t0));
                    pq.aux_width = 0xD8u; /* [0, 2, 1, 3] */
                    emit(c, pq);
                    return true;
                }
                if (zip1_ab || zip1_ba || zip2_ab || zip2_ba) {
                    bool is_hi = (zip2_ab || zip2_ba);
                    bool swap  = (zip1_ba || zip2_ba);
                    MVReg sa = swap ? vb_r : va;
                    MVReg sb = swap ? va   : vb_r;
                    MVReg t0 = new_fp(c, 32u);
                    MVReg t1 = new_fp(c, 32u);
                    MOpcode lo_op = (eb == 2u) ? MI_X64_PUNPCKLWD
                                  : (eb == 4u) ? MI_X64_UNPCKLPS : MI_X64_PUNPCKLQDQ;
                    MOpcode hi_op = (eb == 2u) ? MI_X64_PUNPCKHWD
                                  : (eb == 4u) ? MI_X64_UNPCKHPS : MI_X64_PUNPCKHQDQ;
                    emit_x64_vec2(c, lo_op, 32u, t0, sa, sb, loc);
                    emit_x64_vec2(c, hi_op, 32u, t1, sa, sb, loc);
                    MInst vp = minst_make_3(MI_X64_VPERM2I128, 32u, loc,
                                            mop_vreg_def(dst0), mop_vreg_use(t0), mop_vreg_use(t1));
                    vp.aux_width = is_hi ? 0x31u : 0x20u;
                    emit(c, vp);
                    return true;
                }
            }
            /* 4. ALL 2-source v4i64 / v4f64 (eb == 8u, lanes == 4u):
             *    1 insn for in-lane punpckl/hqdq, else <= 3 insns via vpermq + vpblendd. */
            if (eb == 8u && lanes == 4u) {
                if (mask[0] == 0u && mask[1] == 4u && mask[2] == 2u && mask[3] == 6u) {
                    emit_x64_vec2(c, MI_X64_PUNPCKLQDQ, 32u, dst0, va, vb_r, loc);
                    return true;
                }
                if (mask[0] == 4u && mask[1] == 0u && mask[2] == 6u && mask[3] == 2u) {
                    emit_x64_vec2(c, MI_X64_PUNPCKLQDQ, 32u, dst0, vb_r, va, loc);
                    return true;
                }
                if (mask[0] == 1u && mask[1] == 5u && mask[2] == 3u && mask[3] == 7u) {
                    emit_x64_vec2(c, MI_X64_PUNPCKHQDQ, 32u, dst0, va, vb_r, loc);
                    return true;
                }
                if (mask[0] == 5u && mask[1] == 1u && mask[2] == 7u && mask[3] == 3u) {
                    emit_x64_vec2(c, MI_X64_PUNPCKHQDQ, 32u, dst0, vb_r, va, loc);
                    return true;
                }
                uint8_t pa_p[4] = { 0u, 1u, 2u, 3u };
                uint8_t pb_p[4] = { 0u, 1u, 2u, 3u };
                bool need_pa = false, need_pb = false;
                uint8_t bmask = 0u;
                for (uint32_t q = 0u; q < 4u; ++q) {
                    uint8_t mq = mask[q];
                    if (mq < 4u) {
                        pa_p[q] = mq;
                        if (mq != q) need_pa = true;
                    } else {
                        uint8_t bm = (uint8_t)(mq - 4u);
                        pb_p[q] = bm;
                        if (bm != q) need_pb = true;
                        bmask = (uint8_t)(bmask | (3u << (2u * q)));
                    }
                }
                MVReg sa = va, sb = vb_r;
                if (need_pa) {
                    sa = new_fp(c, 32u);
                    MInst pq = minst_make_2(MI_X64_VPERMQ, 32u, loc, mop_vreg_def(sa), mop_vreg_use(va));
                    pq.aux_width = pack_perm4(pa_p);
                    emit(c, pq);
                }
                if (need_pb) {
                    sb = new_fp(c, 32u);
                    MInst pq = minst_make_2(MI_X64_VPERMQ, 32u, loc, mop_vreg_def(sb), mop_vreg_use(vb_r));
                    pq.aux_width = pack_perm4(pb_p);
                    emit(c, pq);
                }
                MInst bl = minst_make_3(MI_X64_VPBLENDD, 32u, loc,
                                        mop_vreg_def(dst0), mop_vreg_use(sa), mop_vreg_use(sb));
                bl.aux_width = bmask;
                emit(c, bl);
                return true;
            }
            /* 5. 2-source v8i32 / v8f32 (eb == 4u, lanes == 8u). */
            if (eb == 4u && lanes == 8u) {
                bool in_lane = true;
                uint8_t lo4[4], hi4[4];
                for (uint32_t l = 0u; l < 4u; ++l) {
                    uint8_t ml = mask[l];
                    uint8_t mh = mask[4u + l];
                    if (ml < 4u)                      lo4[l] = ml;
                    else if (ml >= 8u && ml < 12u)    lo4[l] = (uint8_t)(ml - 4u);
                    else                              { in_lane = false; break; }
                    if (mh >= 4u && mh < 8u)          hi4[l] = (uint8_t)(mh - 4u);
                    else if (mh >= 12u && mh < 16u)   hi4[l] = (uint8_t)(mh - 8u);
                    else                              { in_lane = false; break; }
                }
                if (in_lane) {
                    bool same_halves = (lo4[0] == hi4[0] && lo4[1] == hi4[1] &&
                                        lo4[2] == hi4[2] && lo4[3] == hi4[3]);
                    if (same_halves) {
                        if (lo4[0] == 0u && lo4[1] == 4u && lo4[2] == 1u && lo4[3] == 5u) {
                            emit_x64_vec2(c, MI_X64_UNPCKLPS, 32u, dst0, va, vb_r, loc);
                            return true;
                        }
                        if (lo4[0] == 4u && lo4[1] == 0u && lo4[2] == 5u && lo4[3] == 1u) {
                            emit_x64_vec2(c, MI_X64_UNPCKLPS, 32u, dst0, vb_r, va, loc);
                            return true;
                        }
                        if (lo4[0] == 2u && lo4[1] == 6u && lo4[2] == 3u && lo4[3] == 7u) {
                            emit_x64_vec2(c, MI_X64_UNPCKHPS, 32u, dst0, va, vb_r, loc);
                            return true;
                        }
                        if (lo4[0] == 6u && lo4[1] == 2u && lo4[2] == 7u && lo4[3] == 3u) {
                            emit_x64_vec2(c, MI_X64_UNPCKHPS, 32u, dst0, vb_r, va, loc);
                            return true;
                        }
                        bool lo_a = (lo4[0] < 4u && lo4[1] < 4u && lo4[2] >= 4u && lo4[3] >= 4u);
                        bool lo_b = (lo4[0] >= 4u && lo4[1] >= 4u && lo4[2] < 4u && lo4[3] < 4u);
                        if (lo_a || lo_b) {
                            MVReg s0 = lo_a ? va : vb_r;
                            MVReg s1 = lo_a ? vb_r : va;
                            uint8_t imm = (uint8_t)((lo4[0] & 3u) | ((lo4[1] & 3u) << 2u) |
                                                    ((lo4[2] & 3u) << 4u) | ((lo4[3] & 3u) << 6u));
                            emit_x64_shufps(c, 32u, dst0, s0, s1, imm, loc);
                            return true;
                        }
                    }
                    /* Per-source uniform vpshufd + vpblendd (2-3 insns). */
                    uint8_t pa_p[4] = { 0u, 1u, 2u, 3u };
                    uint8_t pb_p[4] = { 0u, 1u, 2u, 3u };
                    bool has_a[4] = { false, false, false, false };
                    bool has_b[4] = { false, false, false, false };
                    bool ok_unif = true, need_pa = false, need_pb = false;
                    uint8_t bmask = 0u;
                    for (uint32_t h = 0u; h < 2u && ok_unif; ++h) {
                        const uint8_t *hm = (h == 0u) ? lo4 : hi4;
                        for (uint32_t l = 0u; l < 4u; ++l) {
                            if (hm[l] < 4u) {
                                if (has_a[l] && pa_p[l] != hm[l]) { ok_unif = false; break; }
                                has_a[l] = true;
                                pa_p[l] = hm[l];
                                if (hm[l] != l) need_pa = true;
                            } else {
                                uint8_t bm = (uint8_t)(hm[l] - 4u);
                                if (has_b[l] && pb_p[l] != bm) { ok_unif = false; break; }
                                has_b[l] = true;
                                pb_p[l] = bm;
                                if (bm != l) need_pb = true;
                                bmask = (uint8_t)(bmask | (1u << (h * 4u + l)));
                            }
                        }
                    }
                    if (ok_unif) {
                        MVReg sa = va, sb = vb_r;
                        if (need_pa) {
                            sa = new_fp(c, 32u);
                            MInst pd = minst_make_2(MI_X64_PSHUFD, 32u, loc,
                                                    mop_vreg_def(sa), mop_vreg_use(va));
                            pd.aux_width = pack_perm4(pa_p);
                            emit(c, pd);
                        }
                        if (need_pb) {
                            sb = new_fp(c, 32u);
                            MInst pd = minst_make_2(MI_X64_PSHUFD, 32u, loc,
                                                    mop_vreg_def(sb), mop_vreg_use(vb_r));
                            pd.aux_width = pack_perm4(pb_p);
                            emit(c, pd);
                        }
                        MInst bl = minst_make_3(MI_X64_VPBLENDD, 32u, loc,
                                                mop_vreg_def(dst0), mop_vreg_use(sa), mop_vreg_use(sb));
                        bl.aux_width = bmask;
                        emit(c, bl);
                        return true;
                    }
                }
                /* General 2-source v8i32/v8f32 where each output 128-bit half draws from <= 2
                 * of the 4 source 128-bit halves {a_lo, a_hi, b_lo, b_hi} (zero stack spills!). */
                uint8_t h_srcs[2][2] = { { 0xFFu, 0xFFu }, { 0xFFu, 0xFFu } };
                uint32_t h_cnt[2] = { 0u, 0u };
                uint8_t remap[2][4];
                bool ok_2h = true;
                for (uint32_t h = 0u; h < 2u && ok_2h; ++h) {
                    for (uint32_t l = 0u; l < 4u; ++l) {
                        uint8_t ml = mask[h * 4u + l];
                        uint8_t sh_id = (uint8_t)(ml >> 2u); /* 0=a_lo, 1=a_hi, 2=b_lo, 3=b_hi */
                        uint8_t sub_l = (uint8_t)(ml & 3u);
                        uint32_t slot = 0u;
                        while (slot < h_cnt[h] && h_srcs[h][slot] != sh_id) slot++;
                        if (slot == h_cnt[h]) {
                            if (h_cnt[h] >= 2u) { ok_2h = false; break; }
                            h_srcs[h][h_cnt[h]++] = sh_id;
                        }
                        remap[h][l] = (uint8_t)(slot * 4u + sub_l);
                    }
                }
                if (ok_2h) {
                    MVReg halves[4] = { va, MVREG_NONE, vb_r, MVREG_NONE };
                    for (uint32_t h = 0u; h < 2u; ++h) {
                        for (uint32_t si = 0u; si < h_cnt[h]; ++si) {
                            uint8_t sh_id = h_srcs[h][si];
                            if ((sh_id == 1u || sh_id == 3u) && halves[sh_id] == MVREG_NONE) {
                                MVReg ex_r = new_fp(c, 16u);
                                MInst ex = minst_make_2(MI_X64_VEXTRACTI128, 32u, loc,
                                                        mop_vreg_def(ex_r),
                                                        mop_vreg_use(sh_id == 1u ? va : vb_r));
                                ex.aux_width = 1u;
                                emit(c, ex);
                                halves[sh_id] = ex_r;
                            }
                        }
                    }
                    MVReg lo_r = new_fp(c, 16u), hi_r = new_fp(c, 16u);
                    MVReg lo_s0 = halves[h_srcs[0][0]];
                    MVReg lo_s1 = (h_cnt[0] > 1u) ? halves[h_srcs[0][1]] : lo_s0;
                    MVReg hi_s0 = halves[h_srcs[1][0]];
                    MVReg hi_s1 = (h_cnt[1] > 1u) ? halves[h_srcs[1][1]] : hi_s0;
                    emit_x64_128_shuf4x32(c, lo_r, lo_s0, lo_s1, remap[0], loc);
                    emit_x64_128_shuf4x32(c, hi_r, hi_s0, hi_s1, remap[1], loc);
                    MInst ins128 = minst_make_3(MI_X64_VINSERTI128, 32u, loc,
                                                mop_vreg_def(dst0), mop_vreg_use(lo_r),
                                                mop_vreg_use(hi_r));
                    ins128.aux_width = 1u;
                    emit(c, ins128);
                    return true;
                }
            }
            /* 6. In-128b-lane punpck for v16i16 (eb=2) and v32i8 (eb=1). */
            if (eb == 2u && lanes == 16u) {
                bool l_ab = true, l_ba = true, h_ab = true, h_ba = true;
                for (uint32_t h = 0u; h < 2u; ++h) {
                    uint32_t hb = h * 8u;
                    for (uint32_t l = 0u; l < 8u; ++l) {
                        uint8_t ml = mask[hb + l];
                        uint32_t k = l >> 1u;
                        uint32_t e_la = ((l & 1u) == 0u) ? (hb + k) : (16u + hb + k);
                        uint32_t e_lb = ((l & 1u) == 0u) ? (16u + hb + k) : (hb + k);
                        uint32_t e_ha = ((l & 1u) == 0u) ? (hb + 4u + k) : (16u + hb + 4u + k);
                        uint32_t e_hb = ((l & 1u) == 0u) ? (16u + hb + 4u + k) : (hb + 4u + k);
                        if (ml != e_la) l_ab = false;
                        if (ml != e_lb) l_ba = false;
                        if (ml != e_ha) h_ab = false;
                        if (ml != e_hb) h_ba = false;
                    }
                }
                if (l_ab || l_ba || h_ab || h_ba) {
                    MOpcode op = (l_ab || l_ba) ? MI_X64_PUNPCKLWD : MI_X64_PUNPCKHWD;
                    bool swap = (l_ba || h_ba);
                    emit_x64_vec2(c, op, 32u, dst0, swap ? vb_r : va, swap ? va : vb_r, loc);
                    return true;
                }
            }
            if (eb == 1u && lanes == 32u) {
                bool l_ab = true, l_ba = true;
                for (uint32_t h = 0u; h < 2u; ++h) {
                    uint32_t hb = h * 16u;
                    for (uint32_t l = 0u; l < 16u; ++l) {
                        uint8_t ml = mask[hb + l];
                        uint32_t k = l >> 1u;
                        uint32_t e_la = ((l & 1u) == 0u) ? (hb + k) : (32u + hb + k);
                        uint32_t e_lb = ((l & 1u) == 0u) ? (32u + hb + k) : (hb + k);
                        if (ml != e_la) l_ab = false;
                        if (ml != e_lb) l_ba = false;
                    }
                }
                if (l_ab || l_ba) {
                    emit_x64_vec2(c, MI_X64_PUNPCKLBW, 32u, dst0,
                                  l_ba ? vb_r : va, l_ba ? va : vb_r, loc);
                    return true;
                }
            }
        }
        return false;
    }
    MVReg src_v = all_a ? va : vb_r;
    uint32_t base_off = all_a ? 0u : lanes;

    bool is_ident = true;
    for (uint32_t l = 0u; l < lanes; ++l) {
        if ((uint32_t)(mask[l] - base_off) != l) { is_ident = false; break; }
    }
    if (is_ident) {
        emit_copy(c, dst0, src_v, vb, loc);
        return true;
    }

    uint8_t p[4] = { 0u, 0u, 0u, 0u };
    /* 1. Uniform in-128b-lane 32-bit/64-bit shuffle -> single vpshufd ymm/zmm */
    if ((eb <= 4u && match_uniform_chunk_perm(mask, base_off, eb, vb, 16u, 0u, 4u, 4u, p)) ||
        (eb == 8u && match_uniform_chunk_perm(mask, base_off, eb, vb, 16u, 0u, 8u, 2u, p))) {
        uint8_t dp[4];
        if (eb == 8u) {
            dp[0] = (uint8_t)(p[0] * 2u); dp[1] = (uint8_t)(p[0] * 2u + 1u);
            dp[2] = (uint8_t)(p[1] * 2u); dp[3] = (uint8_t)(p[1] * 2u + 1u);
        } else {
            memcpy(dp, p, 4u);
        }
        MInst sh = minst_make_2(MI_X64_PSHUFD, vb, loc, mop_vreg_def(dst0), mop_vreg_use(src_v));
        sh.aux_width = pack_perm4(dp);
        emit(c, sh);
        return true;
    }
    /* 2. Whole 128-bit lane permutation -> vperm2i128 (256b) / vshufi64x2 (512b) */
    if (match_uniform_chunk_perm(mask, base_off, eb, vb, vb, 0u, 16u, (uint32_t)(vb / 16u), p)) {
        MInst sh = minst_make_3(vb == 32u ? MI_X64_VPERM2I128 : MI_X64_VSHUFI64X2, vb, loc,
                                mop_vreg_def(dst0), mop_vreg_use(src_v), mop_vreg_use(src_v));
        sh.aux_width = (uint8_t)((vb == 32u) ? (p[0] | (p[1] << 4u)) : pack_perm4(p));
        emit(c, sh);
        return true;
    }
    /* 3. Uniform in-256b-lane 64-bit chunk permutation -> single vpermq ymm/zmm */
    if (match_uniform_chunk_perm(mask, base_off, eb, vb, 32u, 0u, 8u, 4u, p)) {
        MInst sh = minst_make_2(MI_X64_VPERMQ, vb, loc, mop_vreg_def(dst0), mop_vreg_use(src_v));
        sh.aux_width = pack_perm4(p);
        emit(c, sh);
        return true;
    }
    /* 4. Uniform in-64b-half 16-bit word permutation -> vpshuflw / vpshufhw */
    uint8_t hi_p[4] = { 0u, 0u, 0u, 0u };
    if (eb <= 2u &&
        match_uniform_chunk_perm(mask, base_off, eb, vb, 16u, 0u, 2u, 4u, p) &&
        match_uniform_chunk_perm(mask, base_off, eb, vb, 16u, 8u, 2u, 4u, hi_p)) {
        uint8_t lo_imm = pack_perm4(p);
        uint8_t hi_imm = pack_perm4(hi_p);
        MVReg cur = src_v;
        if (lo_imm != 0xE4u) {
            MVReg d = (hi_imm != 0xE4u) ? new_fp(c, vb) : dst0;
            MInst sh = minst_make_2(MI_X64_VPSHUFLW, vb, loc, mop_vreg_def(d), mop_vreg_use(cur));
            sh.aux_width = lo_imm;
            emit(c, sh);
            cur = d;
        }
        if (hi_imm != 0xE4u) {
            MInst sh = minst_make_2(MI_X64_VPSHUFHW, vb, loc, mop_vreg_def(dst0), mop_vreg_use(cur));
            sh.aux_width = hi_imm;
            emit(c, sh);
        }
        return true;
    }
    /* 5. Arbitrary single-source 256-bit v8i32/v8f32 (zero stack spills):
     *    2 insns (vperm2i128 + vpshufd) if halves are uniform, else vextracti128 + 2x128b + vinserti128. */
    if (vb == 32u && eb == 4u && lanes == 8u && c->target->caps.max_simd_bits >= 256u) {
        uint8_t m8[8];
        for (uint32_t l = 0u; l < 8u; ++l) {
            m8[l] = (uint8_t)((uint32_t)mask[l] - base_off);
        }
        uint8_t h0 = (uint8_t)(m8[0] >> 2u), h1 = (uint8_t)(m8[4] >> 2u);
        bool lo_one = ((m8[1] >> 2u) == h0 && (m8[2] >> 2u) == h0 && (m8[3] >> 2u) == h0);
        bool hi_one = ((m8[5] >> 2u) == h1 && (m8[6] >> 2u) == h1 && (m8[7] >> 2u) == h1);
        if (lo_one && hi_one &&
            (m8[0] & 3u) == (m8[4] & 3u) && (m8[1] & 3u) == (m8[5] & 3u) &&
            (m8[2] & 3u) == (m8[6] & 3u) && (m8[3] & 3u) == (m8[7] & 3u)) {
            MVReg t = new_fp(c, 32u);
            MInst vp = minst_make_3(MI_X64_VPERM2I128, 32u, loc,
                                    mop_vreg_def(t), mop_vreg_use(src_v), mop_vreg_use(src_v));
            vp.aux_width = (uint8_t)(h0 | (h1 << 4u));
            emit(c, vp);
            uint8_t dp[4] = {
                (uint8_t)(m8[0] & 3u), (uint8_t)(m8[1] & 3u),
                (uint8_t)(m8[2] & 3u), (uint8_t)(m8[3] & 3u)
            };
            MInst pd = minst_make_2(MI_X64_PSHUFD, 32u, loc, mop_vreg_def(dst0), mop_vreg_use(t));
            pd.aux_width = pack_perm4(dp);
            emit(c, pd);
            return true;
        }
        MVReg hi_v = new_fp(c, 16u);
        MInst ex = minst_make_2(MI_X64_VEXTRACTI128, 32u, loc,
                                mop_vreg_def(hi_v), mop_vreg_use(src_v));
        ex.aux_width = 1u;
        emit(c, ex);
        MVReg lo_r = new_fp(c, 16u), hi_r = new_fp(c, 16u);
        emit_x64_128_shuf4x32(c, lo_r, src_v, hi_v, &m8[0], loc);
        emit_x64_128_shuf4x32(c, hi_r, src_v, hi_v, &m8[4], loc);
        MInst ins128 = minst_make_3(MI_X64_VINSERTI128, 32u, loc,
                                    mop_vreg_def(dst0), mop_vreg_use(lo_r), mop_vreg_use(hi_r));
        ins128.aux_width = 1u;
        emit(c, ins128);
        return true;
    }
    return false;
}

static void emit_vec_lane_extract(X64ISelCtx *c, MVReg dst, MVReg vec, PirVecType vt,
                                  uint32_t lane, uint32_t loc) {
    PirScalarType el = pir_vec_elem_scalar(vt);
    uint8_t eb = pir_type_mem_bytes(pir_type_scalar(el));
    uint8_t vb = (uint8_t)(pir_vec_bits(vt) / 8u);
    if (lane == 0u) {
        if (pir_scalar_is_float(el)) {
            emit_copy(c, dst, vec, eb, loc);
            return;
        }
        if (eb == 4u || eb == 8u) {
            emit(c, minst_make_2(MI_X64_MOV_X2G, eb, loc, mop_vreg_def(dst), mop_vreg_use(vec)));
            return;
        }
        if (eb == 1u || eb == 2u) {
            MVReg raw = new_gp(c, 4u);
            emit(c, minst_make_2(MI_X64_MOV_X2G, 4u, loc, mop_vreg_def(raw), mop_vreg_use(vec)));
            MInst zx = minst_make_2(MI_X64_MOVZX, 4u, loc, mop_vreg_def(dst), mop_vreg_use(raw));
            zx.aux_width = eb;
            emit(c, zx);
            return;
        }
    }
    /* AVX2 256-bit register-only lane extract via vextracti128 + 128-bit lane extract. */
    if (vb == 32u && c->target->caps.max_simd_bits >= 256u) {
        uint32_t half_elems = 16u / (uint32_t)eb;
        uint8_t hi = (lane >= half_elems) ? 1u : 0u;
        uint32_t sub_lane = lane % half_elems;
        if (eb == 4u || eb == 8u || sub_lane == 0u) {
            MVReg half_v = vec;
            if (hi == 1u) {
                half_v = new_fp(c, 16u);
                MInst ex = minst_make_2(MI_X64_VEXTRACTI128, 32u, loc,
                                        mop_vreg_def(half_v), mop_vreg_use(vec));
                ex.aux_width = 1u;
                emit(c, ex);
            }
            if (sub_lane == 0u) {
                if (pir_scalar_is_float(el)) {
                    emit_copy(c, dst, half_v, eb, loc);
                } else if (eb == 4u || eb == 8u) {
                    emit(c, minst_make_2(MI_X64_MOV_X2G, eb, loc,
                                         mop_vreg_def(dst), mop_vreg_use(half_v)));
                } else {
                    MVReg raw = new_gp(c, 4u);
                    emit(c, minst_make_2(MI_X64_MOV_X2G, 4u, loc,
                                         mop_vreg_def(raw), mop_vreg_use(half_v)));
                    MInst zx = minst_make_2(MI_X64_MOVZX, 4u, loc,
                                            mop_vreg_def(dst), mop_vreg_use(raw));
                    zx.aux_width = eb;
                    emit(c, zx);
                }
                return;
            }
            uint8_t imm = (eb == 8u) ? 0x4Eu : (uint8_t)sub_lane;
            if (pir_scalar_is_float(el)) {
                MInst sh = minst_make_2(MI_X64_PSHUFD, 16u, loc,
                                        mop_vreg_def(dst), mop_vreg_use(half_v));
                sh.aux_width = imm;
                emit(c, sh);
                return;
            }
            MVReg tmp = new_fp(c, 16u);
            MInst sh = minst_make_2(MI_X64_PSHUFD, 16u, loc,
                                    mop_vreg_def(tmp), mop_vreg_use(half_v));
            sh.aux_width = imm;
            emit(c, sh);
            emit(c, minst_make_2(MI_X64_MOV_X2G, eb, loc, mop_vreg_def(dst), mop_vreg_use(tmp)));
            return;
        }
    }
    /* Pure SSE2 register-to-register extract for 32/64-bit lanes in 64/128-bit vectors
     * (avoids 16B->4B/8B stack store-forwarding stalls!). */
    if ((vb == 8u || vb == 16u) && ((eb == 4u && lane < 4u) || (eb == 8u && lane == 1u))) {
        uint8_t imm = (eb == 8u) ? 0x4Eu : (uint8_t)lane;
        if (pir_scalar_is_float(el)) {
            MInst sh = minst_make_2(MI_X64_PSHUFD, 16u, loc, mop_vreg_def(dst), mop_vreg_use(vec));
            sh.aux_width = imm;
            emit(c, sh);
            return;
        }
        MVReg tmp = new_fp(c, 16u);
        MInst sh = minst_make_2(MI_X64_PSHUFD, 16u, loc, mop_vreg_def(tmp), mop_vreg_use(vec));
        sh.aux_width = imm;
        emit(c, sh);
        emit(c, minst_make_2(MI_X64_MOV_X2G, eb, loc, mop_vreg_def(dst), mop_vreg_use(tmp)));
        return;
    }
    uint32_t sl = get_vec_tmp_slot(c, 0u, vb);
    emit_vec_store_slot(c, vec, sl, vb, loc);
    emit(c, minst_make_3(MI_LOAD_SLOT, eb, loc,
        mop_vreg_def(dst), mop_slot(sl), mop_imm((int64_t)(lane * eb))));
}

static void emit_vec_lane_insert(X64ISelCtx *c, MVReg dst, MVReg base_vec, MVReg scalar,
                                 PirVecType vt, uint32_t lane, uint32_t loc) {
    PirScalarType el = pir_vec_elem_scalar(vt);
    uint8_t eb = pir_type_mem_bytes(pir_type_scalar(el));
    uint8_t vb = (uint8_t)(pir_vec_bits(vt) / 8u);
    /* AVX2 256-bit register-only lane insert: vextracti128 + vpinsr{b,w,d,q} + vinserti128
     * (eliminates 32B stack bounce & STLF stalls for ALL element types!). */
    if (vb == 32u && c->target->caps.max_simd_bits >= 256u &&
        (eb == 1u || eb == 2u || eb == 4u || eb == 8u) && lane < (32u / (uint32_t)eb)) {
        uint32_t half_elems = 16u / (uint32_t)eb;
        uint8_t hi = (lane >= half_elems) ? 1u : 0u;
        uint8_t sub_lane = (uint8_t)(lane % half_elems);
        MVReg half_in = base_vec;
        if (hi == 1u) {
            half_in = new_fp(c, 16u);
            MInst ex = minst_make_2(MI_X64_VEXTRACTI128, 32u, loc,
                                    mop_vreg_def(half_in), mop_vreg_use(base_vec));
            ex.aux_width = 1u;
            emit(c, ex);
        }
        MVReg gp_val = scalar;
        if (pir_scalar_is_float(el)) {
            gp_val = new_gp(c, eb);
            emit(c, minst_make_2(MI_X64_MOV_X2G, eb, loc,
                                 mop_vreg_def(gp_val), mop_vreg_use(scalar)));
        }
        MVReg half_out = new_fp(c, 16u);
        MInst pin = minst_make_3(MI_X64_VPINSR, 16u, loc,
                                 mop_vreg_def(half_out), mop_vreg_use(half_in),
                                 mop_vreg_use(gp_val));
        pin.aux_width = sub_lane;
        pin.aux_lane2 = eb;
        emit(c, pin);
        MInst ins128 = minst_make_3(MI_X64_VINSERTI128, 32u, loc,
                                    mop_vreg_def(dst), mop_vreg_use(base_vec),
                                    mop_vreg_use(half_out));
        ins128.aux_width = hi;
        emit(c, ins128);
        return;
    }
    /* VEX/AVX 64/128-bit single-instruction vpinsr{b,w,d,q} (zero stack traffic for i8/i16/i32/i64/f32/f64). */
    if ((vb == 8u || vb == 16u) && pir_x64_use_vex(c->target) &&
        (eb == 1u || eb == 2u || eb == 4u || eb == 8u) && lane < ((uint32_t)vb / (uint32_t)eb)) {
        if (eb == 8u && lane == 1u && pir_scalar_is_float(el)) {
            emit_x64_vec2(c, MI_X64_PUNPCKLQDQ, 16u, dst, base_vec, scalar, loc);
            return;
        }
        MVReg gp_val = scalar;
        if (pir_scalar_is_float(el)) {
            gp_val = new_gp(c, eb);
            emit(c, minst_make_2(MI_X64_MOV_X2G, eb, loc,
                                 mop_vreg_def(gp_val), mop_vreg_use(scalar)));
        }
        MInst pin = minst_make_3(MI_X64_VPINSR, 16u, loc,
                                 mop_vreg_def(dst), mop_vreg_use(base_vec),
                                 mop_vreg_use(gp_val));
        pin.aux_width = (uint8_t)lane;
        pin.aux_lane2 = eb;
        emit(c, pin);
        return;
    }
    /* Pure SSE2 register-to-register insert for 32/64-bit lanes in 64/128-bit vectors
     * (eliminates stack bounce + store-forwarding stalls!). */
    if ((vb == 8u || vb == 16u) && ((eb == 4u && lane < 4u) || (eb == 8u && lane < 2u))) {
        MVReg sv = scalar;
        if (!pir_scalar_is_float(el)) {
            sv = new_fp(c, 16u);
            emit(c, minst_make_2(MI_X64_MOV_G2X, eb, loc, mop_vreg_def(sv), mop_vreg_use(scalar)));
        }
        if (eb == 8u) {
            if (lane == 1u) {
                emit_copy(c, dst, base_vec, 16u, loc);
                emit(c, minst_make_2(MI_X64_PUNPCKLQDQ, 16u, loc, mop_vreg_defuse(dst), mop_vreg_use(sv)));
            } else {
                MVReg hi = new_fp(c, 16u);
                MInst sh = minst_make_2(MI_X64_PSHUFD, 16u, loc, mop_vreg_def(hi), mop_vreg_use(base_vec));
                sh.aux_width = 0x4Eu;
                emit(c, sh);
                emit_copy(c, dst, sv, 16u, loc);
                emit(c, minst_make_2(MI_X64_PUNPCKLQDQ, 16u, loc, mop_vreg_defuse(dst), mop_vreg_use(hi)));
            }
            return;
        }
        if (vb == 8u) {
            if (lane == 1u) {
                emit_copy(c, dst, base_vec, 8u, loc);
                emit(c, minst_make_2(MI_X64_PUNPCKLDQ, 16u, loc, mop_vreg_defuse(dst), mop_vreg_use(sv)));
            } else {
                MVReg b1 = new_fp(c, 16u);
                MInst sh = minst_make_2(MI_X64_PSHUFD, 16u, loc, mop_vreg_def(b1), mop_vreg_use(base_vec));
                sh.aux_width = 0x55u;
                emit(c, sh);
                emit_copy(c, dst, sv, 8u, loc);
                emit(c, minst_make_2(MI_X64_PUNPCKLDQ, 16u, loc, mop_vreg_defuse(dst), mop_vreg_use(b1)));
            }
            return;
        }
        /* vb == 16u, eb == 4u (v4i32 / v4f32) */
        if (lane == 0u) {
            MVReg b1 = new_fp(c, 16u);
            MInst s1 = minst_make_2(MI_X64_PSHUFD, 16u, loc, mop_vreg_def(b1), mop_vreg_use(base_vec));
            s1.aux_width = 0x55u;
            emit(c, s1);
            MVReg lo = new_fp(c, 16u);
            emit_copy(c, lo, sv, 16u, loc);
            emit(c, minst_make_2(MI_X64_PUNPCKLDQ, 16u, loc, mop_vreg_defuse(lo), mop_vreg_use(b1)));
            MVReg hi = new_fp(c, 16u);
            MInst s2 = minst_make_2(MI_X64_PSHUFD, 16u, loc, mop_vreg_def(hi), mop_vreg_use(base_vec));
            s2.aux_width = 0xEEu;
            emit(c, s2);
            emit_copy(c, dst, lo, 16u, loc);
            emit(c, minst_make_2(MI_X64_PUNPCKLQDQ, 16u, loc, mop_vreg_defuse(dst), mop_vreg_use(hi)));
        } else if (lane == 1u) {
            MVReg lo = new_fp(c, 16u);
            emit_copy(c, lo, base_vec, 16u, loc);
            emit(c, minst_make_2(MI_X64_PUNPCKLDQ, 16u, loc, mop_vreg_defuse(lo), mop_vreg_use(sv)));
            MVReg hi = new_fp(c, 16u);
            MInst s2 = minst_make_2(MI_X64_PSHUFD, 16u, loc, mop_vreg_def(hi), mop_vreg_use(base_vec));
            s2.aux_width = 0xEEu;
            emit(c, s2);
            emit_copy(c, dst, lo, 16u, loc);
            emit(c, minst_make_2(MI_X64_PUNPCKLQDQ, 16u, loc, mop_vreg_defuse(dst), mop_vreg_use(hi)));
        } else if (lane == 2u) {
            MVReg b3 = new_fp(c, 16u);
            MInst s1 = minst_make_2(MI_X64_PSHUFD, 16u, loc, mop_vreg_def(b3), mop_vreg_use(base_vec));
            s1.aux_width = 0xFFu;
            emit(c, s1);
            MVReg hi = new_fp(c, 16u);
            emit_copy(c, hi, sv, 16u, loc);
            emit(c, minst_make_2(MI_X64_PUNPCKLDQ, 16u, loc, mop_vreg_defuse(hi), mop_vreg_use(b3)));
            emit_copy(c, dst, base_vec, 16u, loc);
            emit(c, minst_make_2(MI_X64_PUNPCKLQDQ, 16u, loc, mop_vreg_defuse(dst), mop_vreg_use(hi)));
        } else { /* lane == 3u */
            MVReg b2 = new_fp(c, 16u);
            MInst s1 = minst_make_2(MI_X64_PSHUFD, 16u, loc, mop_vreg_def(b2), mop_vreg_use(base_vec));
            s1.aux_width = 0xAAu;
            emit(c, s1);
            MVReg hi = new_fp(c, 16u);
            emit_copy(c, hi, b2, 16u, loc);
            emit(c, minst_make_2(MI_X64_PUNPCKLDQ, 16u, loc, mop_vreg_defuse(hi), mop_vreg_use(sv)));
            emit_copy(c, dst, base_vec, 16u, loc);
            emit(c, minst_make_2(MI_X64_PUNPCKLQDQ, 16u, loc, mop_vreg_defuse(dst), mop_vreg_use(hi)));
        }
        return;
    }
    uint32_t sl = get_vec_tmp_slot(c, 0u, vb);
    emit_vec_store_slot(c, base_vec, sl, vb, loc);
    emit(c, minst_make_3(MI_STORE_SLOT, eb, loc,
        mop_vreg_use(scalar), mop_slot(sl), mop_imm((int64_t)(lane * eb))));
    emit_vec_load_slot(c, dst, sl, vb, loc);
}

static void emit_vec_splat(X64ISelCtx *c, MVReg dst, MVReg scalar, PirVecType vt, uint32_t loc) {
    PirScalarType el = pir_vec_elem_scalar(vt);
    uint8_t eb = pir_type_mem_bytes(pir_type_scalar(el));
    uint8_t vb = (uint8_t)(pir_vec_bits(vt) / 8u);
    if (vb == 32u || vb == 64u) {
        MVReg v0 = scalar;
        if (!pir_scalar_is_float(el)) {
            v0 = new_fp(c, 16u);
            emit(c, minst_make_2(MI_X64_MOV_G2X, eb <= 4u ? 4u : 8u, loc,
                mop_vreg_def(v0), mop_vreg_use(scalar)));
        }
        MInst br = minst_make_2(MI_X64_VPBROADCAST, vb, loc, mop_vreg_def(dst), mop_vreg_use(v0));
        br.aux_width = eb;
        emit(c, br);
        return;
    }
    if (eb == 4u) {
        MVReg v0 = scalar;
        if (!pir_scalar_is_float(el)) {
            v0 = new_fp(c, vb);
            emit(c, minst_make_2(MI_X64_MOV_G2X, 4u, loc, mop_vreg_def(v0), mop_vreg_use(scalar)));
        }
        MInst sh = minst_make_2(MI_X64_PSHUFD, vb, loc, mop_vreg_def(dst), mop_vreg_use(v0));
        sh.aux_width = 0x00u;
        emit(c, sh);
        return;
    }
    if (eb == 8u) {
        MVReg v0 = scalar;
        if (!pir_scalar_is_float(el)) {
            v0 = new_fp(c, vb);
            emit(c, minst_make_2(MI_X64_MOV_G2X, 8u, loc, mop_vreg_def(v0), mop_vreg_use(scalar)));
        }
        emit_copy(c, dst, v0, vb, loc);
        emit(c, minst_make_2(MI_X64_PUNPCKLQDQ, vb, loc, mop_vreg_defuse(dst), mop_vreg_use(dst)));
        return;
    }
    /* i8 or i16 splat via movd + punpcklbw/punpcklwd + pshufd */
    MVReg t = new_fp(c, vb);
    emit(c, minst_make_2(MI_X64_MOV_G2X, 4u, loc, mop_vreg_def(t), mop_vreg_use(scalar)));
    if (eb == 1u) {
        emit(c, minst_make_2(MI_X64_PUNPCKLBW, vb, loc, mop_vreg_defuse(t), mop_vreg_use(t)));
    }
    emit(c, minst_make_2(MI_X64_PUNPCKLWD, vb, loc, mop_vreg_defuse(t), mop_vreg_use(t)));
    MInst sh = minst_make_2(MI_X64_PSHUFD, vb, loc, mop_vreg_def(dst), mop_vreg_use(t));
    sh.aux_width = 0x00u;
    emit(c, sh);
}

static void emit_x64_usub_narrow_b(X64ISelCtx *c, MVReg dst, PirVecType dvt,
                                   bool is_const, uint64_t c_sat,
                                   const PirOperand *s_op, uint8_t scalar_bytes,
                                   bool need_clamp, uint32_t loc) {
    uint8_t dvb = (uint8_t)(pir_vec_bits(dvt) / 8u);
    uint8_t deb = pir_type_mem_bytes(pir_type_scalar(pir_vec_elem_scalar(dvt)));
    uint64_t max_u = (deb == 1u) ? 255u : 65535u;
    if (is_const) {
        if (c_sat == 0u) {
            emit(c, minst_make_1(MI_X64_PXOR, dvb, loc, mop_vreg_def(dst)));
            return;
        }
        MVReg sc = new_gp(c, 4u);
        emit_imm_gp(c, sc, c_sat, 4u, loc);
        emit_vec_splat(c, dst, sc, dvt, loc);
        return;
    }
    MVReg sr = mat_op(c, s_op, loc);
    if (need_clamp) {
        uint8_t sw = (scalar_bytes == 8u) ? 8u : 4u;
        if (scalar_bytes == 2u) {
            sr = normalize_int(c, sr, pir_type_scalar(PIR_SCALAR_I16), false, loc);
        }
        MVReg lim = new_gp(c, sw);
        emit_imm_gp(c, lim, max_u, sw, loc);
        emit(c, minst_make_2(MI_X64_CMP_RI, sw, loc, mop_vreg_use(sr), mop_imm((int64_t)max_u)));
        MVReg clamped = new_gp(c, sw);
        emit_copy(c, clamped, sr, sw, loc);
        emit(c, minst_make_3(MI_X64_CMOVCC, sw, loc,
                             mop_vreg_defuse(clamped), mop_vreg_use(lim), mop_cond(MCOND_HI)));
        sr = clamped;
    }
    emit_vec_splat(c, dst, sr, dvt, loc);
}

static void emit_vec_all_ones(X64ISelCtx *c, MVReg dst, uint8_t vb, uint32_t loc) {
    emit(c, minst_make_1(MI_X64_PCMPEQD, vb, loc, mop_vreg_def(dst)));
}

static void emit_vec_select(X64ISelCtx *c, MVReg dst, MVReg mask, MVReg tv, MVReg fv,
                            uint8_t vb, uint32_t loc) {
    MVReg t1 = new_fp(c, vb);
    MVReg t2 = new_fp(c, vb);
    emit_vex_bin(c, MI_X64_PAND, vb, t1, mask, tv, loc);
    emit_vex_bin(c, MI_X64_PANDN, vb, t2, mask, fv, loc);
    if ((vb <= 16u && pir_x64_use_vex(c->target)) ||
        (vb == 32u && c->target->caps.max_simd_bits >= 256u) ||
        (vb == 64u && c->target->caps.max_simd_bits >= 512u)) {
        MInst por = minst_make_3(MI_X64_POR, vb, loc,
            mop_vreg_def(dst), mop_vreg_use(t1), mop_vreg_use(t2));
        por.aux_id = 1u; /* Lane-mask select: post-RA folds vpand+vpandn+vpor -> vpblendvb / vpternlogd */
        emit(c, por);
        return;
    }
    emit_vex_bin(c, MI_X64_POR, vb, dst, t1, t2, loc);
}

static void emit_vec_cmp(X64ISelCtx *c, PirOpcode op, MVReg dst, MVReg a, MVReg b,
                         PirVecType vt, uint32_t loc) {
    PirScalarType el = pir_vec_elem_scalar(vt);
    uint8_t vb = (uint8_t)(pir_vec_bits(vt) / 8u);

    /* AVX-512 (64B) native masked compares for ALL float and signed/unsigned int widths! */
    if (vb == 64u) {
        if (pir_scalar_is_float(el)) {
            uint32_t kind = (el == PIR_SCALAR_F32) ? 8u : 9u;
            bool swap = false, need_and = false, need_or = false;
            uint8_t pred = 0u, p1 = 0u, p2 = 0u;
            if      (op == PIR_OP_FCMP_OEQ) { pred = 0u; }
            else if (op == PIR_OP_FCMP_OLT) { pred = 1u; }
            else if (op == PIR_OP_FCMP_OLE) { pred = 2u; }
            else if (op == PIR_OP_FCMP_OGT) { pred = 1u; swap = true; }
            else if (op == PIR_OP_FCMP_OGE) { pred = 2u; swap = true; }
            else if (op == PIR_OP_FCMP_UNE) { pred = 4u; }
            else if (op == PIR_OP_FCMP_UGE) { pred = 5u; }
            else if (op == PIR_OP_FCMP_UGT) { pred = 6u; }
            else if (op == PIR_OP_FCMP_ULE) { pred = 5u; swap = true; }
            else if (op == PIR_OP_FCMP_ULT) { pred = 6u; swap = true; }
            else if (op == PIR_OP_FCMP_ONE) { need_and = true; p1 = 4u; p2 = 7u; }
            else                            { need_or  = true; p1 = 0u; p2 = 3u; }
            if (need_and || need_or) {
                MVReg t1 = new_fp(c, 64u), t2 = new_fp(c, 64u);
                MInst c1 = minst_make_3(MI_X64_VPCMP_MASK, 64u, loc,
                    mop_vreg_def(t1), mop_vreg_use(a), mop_vreg_use(b));
                c1.aux_id = kind; c1.aux_width = p1;
                emit(c, c1);
                MInst c2 = minst_make_3(MI_X64_VPCMP_MASK, 64u, loc,
                    mop_vreg_def(t2), mop_vreg_use(a), mop_vreg_use(b));
                c2.aux_id = kind; c2.aux_width = p2;
                emit(c, c2);
                emit_vex_bin(c, need_and ? MI_X64_PAND : MI_X64_POR, 64u, dst, t1, t2, loc);
                return;
            }
            MInst cm = minst_make_3(MI_X64_VPCMP_MASK, 64u, loc,
                mop_vreg_def(dst), mop_vreg_use(swap ? b : a), mop_vreg_use(swap ? a : b));
            cm.aux_id = kind; cm.aux_width = pred;
            emit(c, cm);
            return;
        }
        bool is_u = (op == PIR_OP_CMP_LT_U || op == PIR_OP_CMP_LE_U ||
                     op == PIR_OP_CMP_GT_U || op == PIR_OP_CMP_GE_U);
        uint32_t base_k = (el == PIR_SCALAR_I8)  ? 0u
                        : (el == PIR_SCALAR_I16) ? 1u
                        : (el == PIR_SCALAR_I32) ? 2u : 3u;
        uint32_t kind = base_k + (is_u ? 4u : 0u);
        /* vpcmp{b,w,d,q,ub,uw,ud,uq} imm8: 0=EQ, 1=LT, 2=LE, 4=NEQ, 5=NLT(GE), 6=NLE(GT) */
        uint8_t pred = (op == PIR_OP_CMP_EQ)                     ? 0u
                     : (op == PIR_OP_CMP_LT_S || op == PIR_OP_CMP_LT_U) ? 1u
                     : (op == PIR_OP_CMP_LE_S || op == PIR_OP_CMP_LE_U) ? 2u
                     : (op == PIR_OP_CMP_NE)                     ? 4u
                     : (op == PIR_OP_CMP_GE_S || op == PIR_OP_CMP_GE_U) ? 5u : 6u;
        MInst cm = minst_make_3(MI_X64_VPCMP_MASK, 64u, loc,
            mop_vreg_def(dst), mop_vreg_use(a), mop_vreg_use(b));
        cm.aux_id = kind; cm.aux_width = pred;
        emit(c, cm);
        return;
    }

    /* Floating-point vector comparisons via baseline SSE2/AVX2 cmpps / cmppd! */
    if (pir_scalar_is_float(el)) {
        MOpcode cmop = (el == PIR_SCALAR_F32) ? MI_X64_CMPPS : MI_X64_CMPPD;
        /* SSE2 cmpps/cmppd imm8: 0=eq(OEQ), 1=lt(OLT), 2=le(OLE), 3=unord, 4=neq(UNE), 5=nlt(UGE), 6=nle(UGT), 7=ord */
        bool swap = false;
        uint8_t pred = 0u;
        bool need_and = false, need_or = false;
        uint8_t p1 = 0u, p2 = 0u;
        if      (op == PIR_OP_FCMP_OEQ) { pred = 0u; }
        else if (op == PIR_OP_FCMP_OLT) { pred = 1u; }
        else if (op == PIR_OP_FCMP_OLE) { pred = 2u; }
        else if (op == PIR_OP_FCMP_OGT) { pred = 1u; swap = true; }
        else if (op == PIR_OP_FCMP_OGE) { pred = 2u; swap = true; }
        else if (op == PIR_OP_FCMP_UNE) { pred = 4u; }
        else if (op == PIR_OP_FCMP_UGE) { pred = 5u; }
        else if (op == PIR_OP_FCMP_UGT) { pred = 6u; }
        else if (op == PIR_OP_FCMP_ULE) { pred = 5u; swap = true; }
        else if (op == PIR_OP_FCMP_ULT) { pred = 6u; swap = true; }
        else if (op == PIR_OP_FCMP_ONE) { need_and = true; p1 = 4u; p2 = 7u; }
        else                            { need_or  = true; p1 = 0u; p2 = 3u; } /* UEQ */

        bool use_vex = pir_x64_use_vex(c->target) || vb >= 32u;
        if (need_and || need_or) {
            MVReg t1 = new_fp(c, vb), t2 = new_fp(c, vb);
            if (use_vex) {
                MInst c1 = minst_make_3(cmop, vb, loc, mop_vreg_def(t1), mop_vreg_use(a), mop_vreg_use(b));
                c1.aux_width = p1; emit(c, c1);
                MInst c2 = minst_make_3(cmop, vb, loc, mop_vreg_def(t2), mop_vreg_use(a), mop_vreg_use(b));
                c2.aux_width = p2; emit(c, c2);
            } else {
                emit_copy(c, t1, a, vb, loc);
                MInst c1 = minst_make_2(cmop, vb, loc, mop_vreg_defuse(t1), mop_vreg_use(b));
                c1.aux_width = p1; emit(c, c1);
                emit_copy(c, t2, a, vb, loc);
                MInst c2 = minst_make_2(cmop, vb, loc, mop_vreg_defuse(t2), mop_vreg_use(b));
                c2.aux_width = p2; emit(c, c2);
            }
            emit_vex_bin(c, need_and ? MI_X64_PAND : MI_X64_POR, vb, dst, t1, t2, loc);
            return;
        }
        if (use_vex) {
            MInst cm = minst_make_3(cmop, vb, loc,
                mop_vreg_def(dst), mop_vreg_use(swap ? b : a), mop_vreg_use(swap ? a : b));
            cm.aux_width = pred;
            emit(c, cm);
        } else {
            emit_copy(c, dst, swap ? b : a, vb, loc);
            MInst cm = minst_make_2(cmop, vb, loc, mop_vreg_defuse(dst), mop_vreg_use(swap ? a : b));
            cm.aux_width = pred;
            emit(c, cm);
        }
        return;
    }

    /* Native SSE2/SSE4/AVX2 integer comparisons (signed, eq/ne, and branchless unsigned) */
    bool is_eq_ne = (op == PIR_OP_CMP_EQ || op == PIR_OP_CMP_NE);
    bool is_s_ord = (op == PIR_OP_CMP_GT_S || op == PIR_OP_CMP_LT_S ||
                     op == PIR_OP_CMP_GE_S || op == PIR_OP_CMP_LE_S);
    bool is_u_ord = (op == PIR_OP_CMP_GT_U || op == PIR_OP_CMP_LT_U ||
                     op == PIR_OP_CMP_GE_U || op == PIR_OP_CMP_LE_U);
    bool has_i64_eq = (vb == 32u || c->target->caps.has_sse4_1);
    bool has_i64_gt = (vb == 32u || c->target->caps.has_sse4_2);

    if ((is_eq_ne && (el != PIR_SCALAR_I64 || has_i64_eq)) ||
        (is_s_ord && (el != PIR_SCALAR_I64 || has_i64_gt))) {
        MOpcode eq_op = (el == PIR_SCALAR_I8)  ? MI_X64_PCMPEQB
                      : (el == PIR_SCALAR_I16) ? MI_X64_PCMPEQW
                      : (el == PIR_SCALAR_I32) ? MI_X64_PCMPEQD : MI_X64_PCMPEQQ;
        MOpcode gt_op = (el == PIR_SCALAR_I8)  ? MI_X64_PCMPGTB
                      : (el == PIR_SCALAR_I16) ? MI_X64_PCMPGTW
                      : (el == PIR_SCALAR_I32) ? MI_X64_PCMPGTD : MI_X64_PCMPGTQ;
        bool swap = (op == PIR_OP_CMP_LT_S || op == PIR_OP_CMP_GE_S);
        bool inv  = (op == PIR_OP_CMP_NE || op == PIR_OP_CMP_GE_S || op == PIR_OP_CMP_LE_S);
        MOpcode mop = is_eq_ne ? eq_op : gt_op;
        if (inv) {
            MVReg tmp = new_fp(c, vb);
            emit_vex_bin(c, mop, vb, tmp, swap ? b : a, swap ? a : b, loc);
            MVReg ones = new_fp(c, vb);
            emit_vec_all_ones(c, ones, vb, loc);
            emit_vex_bin(c, MI_X64_PXOR, vb, dst, tmp, ones, loc);
        } else {
            emit_vex_bin(c, mop, vb, dst, swap ? b : a, swap ? a : b, loc);
        }
        return;
    }

    if (is_u_ord && (el != PIR_SCALAR_I64 || has_i64_gt)) {
        /* 2-insn (GE_U/LE_U) / 4-insn (LT_U/GT_U) pmaxu/pminu + pcmpeq path (zero constants):
         * always available for i8 (SSE2/AVX2), and for i16/i32 on SSE4.1/AVX2. */
        if (el == PIR_SCALAR_I8 ||
            ((el == PIR_SCALAR_I16 || el == PIR_SCALAR_I32) &&
             (vb == 32u || c->target->caps.has_sse4_1))) {
            bool want_max = (op == PIR_OP_CMP_GE_U || op == PIR_OP_CMP_LT_U);
            bool inv      = (op == PIR_OP_CMP_LT_U || op == PIR_OP_CMP_GT_U);
            MOpcode mmop = (el == PIR_SCALAR_I8)  ? (want_max ? MI_X64_PMAXUB : MI_X64_PMINUB)
                         : (el == PIR_SCALAR_I16) ? (want_max ? MI_X64_PMAXUW : MI_X64_PMINUW)
                                                  : (want_max ? MI_X64_PMAXUD : MI_X64_PMINUD);
            MOpcode eq_op = (el == PIR_SCALAR_I8)  ? MI_X64_PCMPEQB
                          : (el == PIR_SCALAR_I16) ? MI_X64_PCMPEQW : MI_X64_PCMPEQD;
            MVReg mm = new_fp(c, vb);
            emit_vex_bin(c, mmop, vb, mm, a, b, loc);
            if (inv) {
                MVReg eq = new_fp(c, vb);
                emit_vex_bin(c, eq_op, vb, eq, mm, a, loc);
                MVReg ones = new_fp(c, vb);
                emit_vec_all_ones(c, ones, vb, loc);
                emit_vex_bin(c, MI_X64_PXOR, vb, dst, eq, ones, loc);
            } else {
                emit_vex_bin(c, eq_op, vb, dst, mm, a, loc);
            }
            return;
        }
        /* Pure-SIMD sign-bit flip (baseline SSE2 i16/i32, SSE4.2/AVX2 i64; zero memory loads):
         * ones = ~0; sign = ones << (W-1); compare (a ^ sign) vs (b ^ sign) with pcmpgt. */
        MVReg ones = new_fp(c, vb);
        emit_vec_all_ones(c, ones, vb, loc);
        MVReg sign = new_fp(c, vb);
        MOpcode sh_op = (el == PIR_SCALAR_I16) ? MI_X64_PSLLW_I
                      : (el == PIR_SCALAR_I32) ? MI_X64_PSLLD_I : MI_X64_PSLLQ_I;
        uint8_t sh_amt = (el == PIR_SCALAR_I16) ? 15u
                       : (el == PIR_SCALAR_I32) ? 31u : 63u;
        emit_vex_shift_imm(c, sh_op, vb, sign, ones, sh_amt, loc);
        MVReg af = new_fp(c, vb), bf = new_fp(c, vb);
        emit_vex_bin(c, MI_X64_PXOR, vb, af, a, sign, loc);
        emit_vex_bin(c, MI_X64_PXOR, vb, bf, b, sign, loc);
        MOpcode gt_op = (el == PIR_SCALAR_I16) ? MI_X64_PCMPGTW
                      : (el == PIR_SCALAR_I32) ? MI_X64_PCMPGTD : MI_X64_PCMPGTQ;
        bool swap = (op == PIR_OP_CMP_LT_U || op == PIR_OP_CMP_GE_U);
        bool inv  = (op == PIR_OP_CMP_GE_U || op == PIR_OP_CMP_LE_U);
        if (inv) {
            MVReg tmp = new_fp(c, vb);
            emit_vex_bin(c, gt_op, vb, tmp, swap ? bf : af, swap ? af : bf, loc);
            emit_vex_bin(c, MI_X64_PXOR, vb, dst, tmp, ones, loc);
        } else {
            emit_vex_bin(c, gt_op, vb, dst, swap ? bf : af, swap ? af : bf, loc);
        }
        return;
    }

    /* Generic lane-wise comparison (v2i64 or unsigned integer vectors) */
    uint32_t lanes = pir_vec_lanes(vt);
    uint8_t eb = pir_type_mem_bytes(pir_type_scalar(el));
    uint8_t ew = (eb == 8u) ? 8u : 4u;
    bool is_signed = int_cmp_is_signed(op);
    uint32_t sl_a = get_vec_tmp_slot(c, 0u, vb);
    uint32_t sl_b = get_vec_tmp_slot(c, 1u, vb);
    uint32_t sl_d = get_vec_tmp_slot(c, 2u, vb);
    emit_vec_store_slot(c, a, sl_a, vb, loc);
    emit_vec_store_slot(c, b, sl_b, vb, loc);
    MVReg ba = emit_slot_addr(c, sl_a, 0, loc);
    MVReg bb = emit_slot_addr(c, sl_b, 0, loc);
    MVReg bd = emit_slot_addr(c, sl_d, 0, loc);
    for (uint32_t l = 0u; l < lanes; ++l) {
        int64_t off = (int64_t)(l * eb);
        MVReg la = new_gp(c, ew), lb = new_gp(c, ew);
        MInst lda = minst_make_3(MI_X64_MOV_RM, eb, loc, mop_vreg_def(la), mop_vreg_use(ba), mop_imm(off));
        lda.is_signed = is_signed;
        emit(c, lda);
        MInst ldb = minst_make_3(MI_X64_MOV_RM, eb, loc, mop_vreg_def(lb), mop_vreg_use(bb), mop_imm(off));
        ldb.is_signed = is_signed;
        emit(c, ldb);

        emit(c, minst_make_2(MI_X64_CMP_RR, ew, loc, mop_vreg_use(la), mop_vreg_use(lb)));

        MVReg msk = new_gp(c, ew);
        emit(c, minst_make_2(MI_X64_SETCC, 4u, loc, mop_vreg_def(msk), mop_cond(int_cmp_to_cond(op))));
        /* Convert 0/1 to 0 / all-ones via neg! */
        emit(c, minst_make_1(MI_X64_NEG, ew, loc, mop_vreg_defuse(msk)));

        emit(c, minst_make_3(MI_X64_MOV_MR, eb, loc, mop_vreg_use(msk), mop_vreg_use(bd), mop_imm(off)));
    }
    emit_vec_load_slot(c, dst, sl_d, vb, loc);
}

static void emit_x64_wmul_splat_i16(X64ISelCtx *c, MVReg dst, const PirOperand *scalar_op,
                                    uint32_t loc) {
    uint64_t cv = 0u;
    if (eval_const_int_op(c->fn, scalar_op, &cv)) {
        if ((cv & 0xFFFFu) == 0u) {
            emit(c, minst_make_1(MI_X64_PXOR, 16u, loc, mop_vreg_def(dst)));
            return;
        }
        uint32_t pair16 = (uint32_t)((cv & 0xFFFFu) | ((cv & 0xFFFFu) << 16u));
        MVReg gp = new_gp(c, 4u);
        emit_imm_gp(c, gp, pair16, 4u, loc);
        MVReg v0 = new_fp(c, 16u);
        emit(c, minst_make_2(MI_X64_MOV_G2X, 4u, loc, mop_vreg_def(v0), mop_vreg_use(gp)));
        MInst sh = minst_make_2(MI_X64_PSHUFD, 16u, loc, mop_vreg_def(dst), mop_vreg_use(v0));
        sh.aux_width = 0x00u;
        emit(c, sh);
        return;
    }
    MVReg s = mat_op(c, scalar_op, loc);
    emit_vec_splat(c, dst, s, PIR_VEC_V8I16, loc);
}

static MVReg x64_mat_wmul_b(X64ISelCtx *c, const PirOperand *op, bool is_splat,
                            PirVecType nvt, uint32_t loc) {
    if (!is_splat) return mat_op(c, op, loc);
    if (op->kind == PIR_OPER_VAL && op->u.val < c->fn->values.len &&
        c->wmul_splat_vreg[op->u.val] != MVREG_NONE) {
        return c->wmul_splat_vreg[op->u.val];
    }
    MVReg nb = new_fp(c, 16u);
    if (nvt == PIR_VEC_V4I16) {
        MVReg wide = mat_op(c, op, loc);
        MInst sh = minst_make_2(MI_X64_VPSHUFLW, 16u, loc, mop_vreg_def(nb), mop_vreg_use(wide));
        sh.aux_width = 0x00u;
        emit(c, sh);
        return nb;
    }
    const PirInst *si = &c->fn->insts.data[c->fn->values.data[op->u.val].def_inst];
    emit_x64_wmul_splat_i16(c, nb, &si->operands[0], loc);
    return nb;
}

/* =========================================================================
 * Scalar Arithmetic, Div/Rem, Overflow, Bitops, Float Conversions
 * ========================================================================= */

static void emit_signed_div_intmin_trap(X64ISelCtx *c, PirType ty, uint8_t w,
                                        MVReg a, MVReg b, uint32_t loc) {
    uint32_t bits = pir_scalar_bits(ty.u.scalar, 8u);
    uint64_t int_min = (bits == 64u) ? (UINT64_C(1) << 63u)
                                     : (uint64_t)(UINT32_C(0) - (UINT32_C(1) << (bits - 1u)));
    emit(c, minst_make_2(MI_X64_CMP_RI, w, loc, mop_vreg_use(b), mop_imm(-1)));
    MVReg is_m1 = new_gp(c, 4u);
    emit(c, minst_make_2(MI_X64_SETCC, 4u, loc, mop_vreg_def(is_m1), mop_cond(MCOND_EQ)));

    MVReg imin = new_gp(c, w);
    emit_imm_gp(c, imin, int_min, w, loc);
    emit(c, minst_make_2(MI_X64_CMP_RR, w, loc, mop_vreg_use(a), mop_vreg_use(imin)));
    MVReg is_min = new_gp(c, 4u);
    emit(c, minst_make_2(MI_X64_SETCC, 4u, loc, mop_vreg_def(is_min), mop_cond(MCOND_EQ)));

    emit(c, minst_make_2(MI_X64_TEST_RR, 4u, loc, mop_vreg_use(is_m1), mop_vreg_use(is_min)));
    emit_cond_trap(c, MCOND_NE, loc);
}

static void emit_scalar_div_rem_core(X64ISelCtx *c, bool is_signed, bool is_rem, uint32_t flags,
                                     uint8_t w, MVReg a, MVReg b, MVReg dst, uint32_t loc) {
    uint32_t done_blk = MBLOCK_NONE;
    if (is_signed && (flags & PIR_FLAG_WRAP) != 0u) {
        /* x86-64 idiv raises SIGFPE on INT_MIN / -1, whereas PIR [wrap]/default
         * defines INT_MIN / -1 == INT_MIN and INT_MIN % -1 == 0.
         * Fast 1-branch guard: when divisor == -1, quotient is -a (wraps INT_MIN) and rem is 0! */
        uint32_t neg1_blk = mfunc_new_block(c->mf, "div_m1");
        uint32_t div_blk  = mfunc_new_block(c->mf, "div_do");
        done_blk          = mfunc_new_block(c->mf, "div_dn");

        emit(c, minst_make_2(MI_X64_CMP_RI, w, loc, mop_vreg_use(b), mop_imm(-1)));
        emit(c, minst_make_2(MI_X64_JCC, 4u, loc, mop_cond(MCOND_EQ), mop_block(neg1_blk)));
        emit(c, minst_make_1(MI_X64_JMP, 4u, loc, mop_block(div_blk)));
        mfunc_add_edge(c->mf, c->cur_mblk, neg1_blk);
        mfunc_add_edge(c->mf, c->cur_mblk, div_blk);

        c->cur_mblk = neg1_blk;
        if (is_rem) {
            emit_imm_gp(c, dst, 0u, w, loc);
        } else {
            emit_copy(c, dst, a, w, loc);
            emit(c, minst_make_1(MI_X64_NEG, w, loc, mop_vreg_defuse(dst)));
        }
        emit(c, minst_make_1(MI_X64_JMP, 4u, loc, mop_block(done_blk)));
        mfunc_add_edge(c->mf, neg1_blk, done_blk);

        c->cur_mblk = div_blk;
    }

    /* Copy a -> rax, sign/zero extend into rdx, then idiv/div b. */
    emit(c, minst_make_2(MI_COPY, w, loc, mop_preg_def(X64_RAX), mop_vreg_use(a)));

    if (is_signed) {
        emit(c, minst_make_2(MI_X64_CQO, w, loc, mop_preg_def(X64_RDX), mop_preg_use(X64_RAX)));
    } else {
        MInst zr = minst_make_2(MI_X64_MOV_RI, 4u, loc, mop_preg_def(X64_RDX), mop_imm(0));
        zr.aux_id = 1u;
        emit(c, zr);
    }

    emit(c, minst_make_3(is_signed ? MI_X64_IDIV : MI_X64_DIV, w, loc,
        mop_vreg_use(b), mop_preg_defuse(X64_RAX), mop_preg_defuse(X64_RDX)));

    emit(c, minst_make_2(MI_COPY, w, loc, mop_vreg_def(dst), mop_preg_use(is_rem ? X64_RDX : X64_RAX)));

    if (done_blk != MBLOCK_NONE) {
        emit(c, minst_make_1(MI_X64_JMP, 4u, loc, mop_block(done_blk)));
        mfunc_add_edge(c->mf, c->cur_mblk, done_blk);
        c->cur_mblk = done_blk;
    }
}

static void emit_scalar_div_rem_regs(X64ISelCtx *c, PirOpcode op, PirType ty, uint32_t flags,
                                     MVReg a_raw, MVReg b_raw, MVReg dst, bool allow_bypass,
                                     uint32_t loc) {
    bool is_signed = (op == PIR_OP_DIV_S || op == PIR_OP_REM_S);
    bool is_rem    = (op == PIR_OP_REM_S || op == PIR_OP_REM_U);
    uint8_t w      = pir_type_vreg_bytes(ty);
    MVReg a = normalize_int(c, a_raw, ty, is_signed, loc);
    MVReg b = normalize_int(c, b_raw, ty, is_signed, loc);

    if ((flags & PIR_FLAG_UNSAFE) == 0u) {
        emit(c, minst_make_2(MI_X64_TEST_RR, w, loc, mop_vreg_use(b), mop_vreg_use(b)));
        emit_cond_trap(c, MCOND_EQ, loc);
    }

    if (allow_bypass && w == 8u) {
        /* BypassSlowDivision: 64-bit idiv/div takes ~40-90 cycles on x86-64 vs ~15-25
         * for 32-bit unsigned div. If ((uint64_t)(a | b) >> 32) == 0, both a and b lie
         * in [0, 2^32 - 1] (non-negative for BOTH signed and unsigned i64, and b != -1
         * so INT64_MIN/-1 is impossible), so 32-bit `xor edx, edx; div b32` produces
         * the exact 64-bit quotient (rax) and remainder (rdx), zero-extended to 64 bits. */
        uint32_t slow_blk = mfunc_new_block(c->mf, "div64");
        uint32_t fast_blk = mfunc_new_block(c->mf, "div32");
        uint32_t done_blk = mfunc_new_block(c->mf, "div_dn");

        MVReg tmp = new_gp(c, 8u);
        emit_copy(c, tmp, a, 8u, loc);
        emit(c, minst_make_2(MI_X64_OR_RR, 8u, loc, mop_vreg_defuse(tmp), mop_vreg_use(b)));
        emit(c, minst_make_2(MI_X64_SHR_RI, 8u, loc, mop_vreg_defuse(tmp), mop_imm(32)));
        emit(c, minst_make_2(MI_X64_JCC, 4u, loc, mop_cond(MCOND_NE), mop_block(slow_blk)));
        emit(c, minst_make_1(MI_X64_JMP, 4u, loc, mop_block(fast_blk)));
        mfunc_add_edge(c->mf, c->cur_mblk, slow_blk);
        mfunc_add_edge(c->mf, c->cur_mblk, fast_blk);

        /* Cold slow path: full 64-bit division with INT64_MIN/-1 trap/wrap guard. */
        c->cur_mblk = slow_blk;
        if ((flags & PIR_FLAG_UNSAFE) == 0u && is_signed && (flags & PIR_FLAG_WRAP) == 0u) {
            emit_signed_div_intmin_trap(c, ty, w, a, b, loc);
        }
        emit_scalar_div_rem_core(c, is_signed, is_rem, flags, w, a, b, dst, loc);
        emit(c, minst_make_1(MI_X64_JMP, 4u, loc, mop_block(done_blk)));
        mfunc_add_edge(c->mf, c->cur_mblk, done_blk);

        /* Hot fast path: 32-bit unsigned division (falls straight through to done_blk). */
        c->cur_mblk = fast_blk;
        emit(c, minst_make_2(MI_COPY, 8u, loc, mop_preg_def(X64_RAX), mop_vreg_use(a)));
        {
            MInst zr = minst_make_2(MI_X64_MOV_RI, 4u, loc, mop_preg_def(X64_RDX), mop_imm(0));
            zr.aux_id = 1u;
            emit(c, zr);
        }
        emit(c, minst_make_3(MI_X64_DIV, 4u, loc,
            mop_vreg_use(b), mop_preg_defuse(X64_RAX), mop_preg_defuse(X64_RDX)));
        emit(c, minst_make_2(MI_COPY, 8u, loc,
            mop_vreg_def(dst), mop_preg_use(is_rem ? X64_RDX : X64_RAX)));
        emit(c, minst_make_1(MI_X64_JMP, 4u, loc, mop_block(done_blk)));
        mfunc_add_edge(c->mf, fast_blk, done_blk);

        c->cur_mblk = done_blk;
        return;
    }

    if ((flags & PIR_FLAG_UNSAFE) == 0u && is_signed && (flags & PIR_FLAG_WRAP) == 0u) {
        emit_signed_div_intmin_trap(c, ty, w, a, b, loc);
    }
    emit_scalar_div_rem_core(c, is_signed, is_rem, flags, w, a, b, dst, loc);
}

static void emit_scalar_div_rem(X64ISelCtx *c, const PirInst *inst, MVReg dst, uint32_t loc) {
    MVReg a = mat_op(c, &inst->operands[0], loc);
    MVReg b = mat_op(c, &inst->operands[1], loc);
    uint64_t dummy_c = 0u;
    bool allow_bypass = (inst->ty.kind == PIR_TYPE_SCALAR &&
                         inst->ty.u.scalar == PIR_SCALAR_I64 &&
                         c->blk_in_loop != NULL && c->blk_in_loop[c->cur_pir_blk] &&
                         !eval_const_int_op(c->fn, &inst->operands[1], &dummy_c));
    emit_scalar_div_rem_regs(c, inst->op, inst->ty, inst->flags, a, b, dst, allow_bypass, loc);
}

static MCond emit_scalar_ovf_core(X64ISelCtx *c, PirOpcode op, PirType ty,
                                  const PirOperand *a_op, const PirOperand *b_op,
                                  MVReg dst_val, MVReg dst_ovf, uint32_t loc, bool emit_setcc) {
    bool is_signed = (op == PIR_OP_ADD_OVF_S || op == PIR_OP_SUB_OVF_S || op == PIR_OP_MUL_OVF_S);
    uint32_t bits  = pir_scalar_bits(ty.u.scalar, 8u);
    uint8_t w      = pir_type_vreg_bytes(ty);

    if (bits < 32u) {
        MVReg a_raw = mat_op(c, a_op, loc);
        MVReg b_raw = mat_op(c, b_op, loc);
        MVReg a = normalize_int(c, a_raw, ty, is_signed, loc);
        MVReg b = normalize_int(c, b_raw, ty, is_signed, loc);
        emit_copy(c, dst_val, a, 4u, loc);
        MOpcode alu = (op == PIR_OP_ADD_OVF_S || op == PIR_OP_ADD_OVF_U) ? MI_X64_ADD_RR
                    : (op == PIR_OP_SUB_OVF_S || op == PIR_OP_SUB_OVF_U) ? MI_X64_SUB_RR
                                                                         : MI_X64_IMUL_RR;
        emit(c, minst_make_2(alu, 4u, loc, mop_vreg_defuse(dst_val), mop_vreg_use(b)));
        MVReg trunc_back = normalize_int(c, dst_val, ty, is_signed, loc);
        emit(c, minst_make_2(MI_X64_CMP_RR, 4u, loc, mop_vreg_use(dst_val), mop_vreg_use(trunc_back)));
        if (emit_setcc) {
            emit(c, minst_make_2(MI_X64_SETCC, 4u, loc, mop_vreg_def(dst_ovf), mop_cond(MCOND_NE)));
        }
        return MCOND_NE;
    }

    if (op == PIR_OP_ADD_OVF_S || op == PIR_OP_ADD_OVF_U ||
        op == PIR_OP_SUB_OVF_S || op == PIR_OP_SUB_OVF_U) {
        bool is_add = (op == PIR_OP_ADD_OVF_S || op == PIR_OP_ADD_OVF_U);
        const PirOperand *lhs_op = a_op;
        const PirOperand *rhs_op = b_op;
        if (is_add && lhs_op->kind == PIR_OPER_IMM_INT && rhs_op->kind != PIR_OPER_IMM_INT) {
            lhs_op = b_op;
            rhs_op = a_op;
        }
        MVReg a_raw = mat_op(c, lhs_op, loc);
        emit_copy(c, dst_val, a_raw, w, loc);
        if (rhs_op->kind == PIR_OPER_IMM_INT) {
            uint64_t imm = pir_isel_eval_imm_u64(rhs_op);
            if (fits_simm32(imm, w)) {
                int64_t simm = sign_ext_imm(imm, w);
                emit(c, minst_make_2(is_add ? MI_X64_ADD_RI : MI_X64_SUB_RI, w, loc,
                    mop_vreg_defuse(dst_val), mop_imm(simm)));
            } else {
                MVReg b_raw = mat_op(c, rhs_op, loc);
                emit(c, minst_make_2(is_add ? MI_X64_ADD_RR : MI_X64_SUB_RR, w, loc,
                    mop_vreg_defuse(dst_val), mop_vreg_use(b_raw)));
            }
        } else {
            MVReg b_raw = mat_op(c, rhs_op, loc);
            emit(c, minst_make_2(is_add ? MI_X64_ADD_RR : MI_X64_SUB_RR, w, loc,
                mop_vreg_defuse(dst_val), mop_vreg_use(b_raw)));
        }
        /* Signed overflow -> OF (MCOND_VS); unsigned carry/borrow -> CF (MCOND_CC) */
        MCond ov_cc = is_signed ? MCOND_VS : MCOND_CC;
        if (emit_setcc) {
            MInst sc = minst_make(MI_X64_SETCC, 4u, loc);
            sc.op_count = 2u; sc.ops[0] = mop_vreg_def(dst_ovf);
            sc.ops[1] = mop_cond(ov_cc);
            emit(c, sc);
        }
        return ov_cc;
    }

    if (op == PIR_OP_MUL_OVF_S) {
        const PirOperand *lhs_op = a_op;
        const PirOperand *rhs_op = b_op;
        if (lhs_op->kind == PIR_OPER_IMM_INT && rhs_op->kind != PIR_OPER_IMM_INT) {
            lhs_op = b_op;
            rhs_op = a_op;
        }
        MVReg a_raw = mat_op(c, lhs_op, loc);
        if (rhs_op->kind == PIR_OPER_IMM_INT && fits_simm32(pir_isel_eval_imm_u64(rhs_op), w)) {
            int64_t simm = sign_ext_imm(pir_isel_eval_imm_u64(rhs_op), w);
            emit(c, minst_make_3(MI_X64_IMUL_RRI, w, loc,
                mop_vreg_def(dst_val), mop_vreg_use(a_raw), mop_imm(simm)));
        } else {
            MVReg b_raw = mat_op(c, rhs_op, loc);
            emit_copy(c, dst_val, a_raw, w, loc);
            emit(c, minst_make_2(MI_X64_IMUL_RR, w, loc, mop_vreg_defuse(dst_val), mop_vreg_use(b_raw)));
        }
        if (emit_setcc) {
            emit(c, minst_make_2(MI_X64_SETCC, 4u, loc, mop_vreg_def(dst_ovf), mop_cond(MCOND_VS)));
        }
        return MCOND_VS;
    }

    /* MUL_OVF_U: 1-op unsigned mul sets OF=CF=1 iff upper half (rdx) != 0!
     * Copy RAX -> dst_val BEFORE seto/jo (mov preserves OF/CF) so a dead dst_ovf
     * allocated to RAX cannot clobber the low product! */
    MVReg a_raw = mat_op(c, a_op, loc);
    MVReg b_raw = mat_op(c, b_op, loc);
    emit(c, minst_make_2(MI_COPY, w, loc, mop_preg_def(X64_RAX), mop_vreg_use(a_raw)));
    emit(c, minst_make_3(MI_X64_MUL_1, w, loc,
        mop_vreg_use(b_raw), mop_preg_defuse(X64_RAX), mop_preg_def(X64_RDX)));
    emit(c, minst_make_2(MI_COPY, w, loc, mop_vreg_def(dst_val), mop_preg_use(X64_RAX)));
    if (emit_setcc) {
        emit(c, minst_make_2(MI_X64_SETCC, 4u, loc, mop_vreg_def(dst_ovf), mop_cond(MCOND_VS)));
    }
    return MCOND_VS;
}

static void emit_scalar_ovf(X64ISelCtx *c, PirOpcode op, PirType ty,
                            MVReg a_raw, MVReg b_raw,
                            MVReg dst_val, MVReg dst_ovf, uint32_t loc) {
    bool is_signed = (op == PIR_OP_ADD_OVF_S || op == PIR_OP_SUB_OVF_S || op == PIR_OP_MUL_OVF_S);
    uint32_t bits  = pir_scalar_bits(ty.u.scalar, 8u);
    uint8_t w      = pir_type_vreg_bytes(ty);

    if (bits < 32u) {
        MVReg a = normalize_int(c, a_raw, ty, is_signed, loc);
        MVReg b = normalize_int(c, b_raw, ty, is_signed, loc);
        emit_copy(c, dst_val, a, 4u, loc);
        MOpcode alu = (op == PIR_OP_ADD_OVF_S || op == PIR_OP_ADD_OVF_U) ? MI_X64_ADD_RR
                    : (op == PIR_OP_SUB_OVF_S || op == PIR_OP_SUB_OVF_U) ? MI_X64_SUB_RR
                                                                         : MI_X64_IMUL_RR;
        emit(c, minst_make_2(alu, 4u, loc, mop_vreg_defuse(dst_val), mop_vreg_use(b)));
        MVReg trunc_back = normalize_int(c, dst_val, ty, is_signed, loc);
        emit(c, minst_make_2(MI_X64_CMP_RR, 4u, loc, mop_vreg_use(dst_val), mop_vreg_use(trunc_back)));
        emit(c, minst_make_2(MI_X64_SETCC, 4u, loc, mop_vreg_def(dst_ovf), mop_cond(MCOND_NE)));
        return;
    }

    if (op == PIR_OP_ADD_OVF_S || op == PIR_OP_ADD_OVF_U ||
        op == PIR_OP_SUB_OVF_S || op == PIR_OP_SUB_OVF_U) {
        bool is_add = (op == PIR_OP_ADD_OVF_S || op == PIR_OP_ADD_OVF_U);
        emit_copy(c, dst_val, a_raw, w, loc);
        emit(c, minst_make_2(is_add ? MI_X64_ADD_RR : MI_X64_SUB_RR, w, loc,
            mop_vreg_defuse(dst_val), mop_vreg_use(b_raw)));
        MInst sc = minst_make(MI_X64_SETCC, 4u, loc);
        sc.op_count = 2u; sc.ops[0] = mop_vreg_def(dst_ovf);
        sc.ops[1] = mop_cond(is_signed ? MCOND_VS : MCOND_CC);
        emit(c, sc);
        return;
    }

    if (op == PIR_OP_MUL_OVF_S) {
        emit_copy(c, dst_val, a_raw, w, loc);
        emit(c, minst_make_2(MI_X64_IMUL_RR, w, loc, mop_vreg_defuse(dst_val), mop_vreg_use(b_raw)));
        emit(c, minst_make_2(MI_X64_SETCC, 4u, loc, mop_vreg_def(dst_ovf), mop_cond(MCOND_VS)));
        return;
    }

    emit(c, minst_make_2(MI_COPY, w, loc, mop_preg_def(X64_RAX), mop_vreg_use(a_raw)));
    emit(c, minst_make_3(MI_X64_MUL_1, w, loc,
        mop_vreg_use(b_raw), mop_preg_defuse(X64_RAX), mop_preg_def(X64_RDX)));
    emit(c, minst_make_2(MI_COPY, w, loc, mop_vreg_def(dst_val), mop_preg_use(X64_RAX)));
    emit(c, minst_make_2(MI_X64_SETCC, 4u, loc, mop_vreg_def(dst_ovf), mop_cond(MCOND_VS)));
}

static void emit_scalar_uitofp(X64ISelCtx *c, MVReg dst, MVReg src, PirType src_ty,
                               PirType dst_ty, uint32_t loc) {
    bool is_f64 = (dst_ty.u.scalar == PIR_SCALAR_F64);
    uint8_t fw = is_f64 ? 8u : 4u;
    MOpcode cvt = is_f64 ? MI_X64_CVTSI2SD : MI_X64_CVTSI2SS;
    if (src_ty.u.scalar != PIR_SCALAR_I64) {
        MVReg z = normalize_int(c, src, src_ty, false, loc);
        if (src_ty.u.scalar == PIR_SCALAR_I32) {
            /* mov r32, r32 zero-extends to 64-bit! */
            MVReg z64 = new_gp(c, 8u);
            emit(c, minst_make_2(MI_X64_MOV_RR, 4u, loc, mop_vreg_def(z64), mop_vreg_use(z)));
            z = z64;
        }
        MInst cv = minst_make_2(cvt, fw, loc, mop_vreg_def(dst), mop_vreg_use(z));
        cv.aux_width = 8u;
        emit(c, cv);
        return;
    }
    /* Unsigned i64 -> f32/f64 exact IEEE-754 conversion */
    uint32_t big_blk  = mfunc_new_block(c->mf, "u2f_big");
    uint32_t sm_blk   = mfunc_new_block(c->mf, "u2f_sm");
    uint32_t done_blk = mfunc_new_block(c->mf, "u2f_done");

    emit(c, minst_make_2(MI_X64_TEST_RR, 8u, loc, mop_vreg_use(src), mop_vreg_use(src)));
    emit(c, minst_make_2(MI_X64_JCC, 4u, loc, mop_cond(MCOND_MI), mop_block(big_blk)));
    emit(c, minst_make_1(MI_X64_JMP, 4u, loc, mop_block(sm_blk)));
    mfunc_add_edge(c->mf, c->cur_mblk, big_blk);
    mfunc_add_edge(c->mf, c->cur_mblk, sm_blk);

    /* sm_blk: src < 2^63 -> single signed cvtsi2sd/ss */
    c->cur_mblk = sm_blk;
    MInst cvs = minst_make(cvt, fw, loc);
    cvs.aux_width = 8u; cvs.op_count = 2u; cvs.ops[0] = mop_vreg_def(dst); cvs.ops[1] = mop_vreg_use(src);
    emit(c, cvs);
    emit(c, minst_make_1(MI_X64_JMP, 4u, loc, mop_block(done_blk)));
    mfunc_add_edge(c->mf, sm_blk, done_blk);

    /* big_blk: ((src >> 1) | (src & 1)) -> cvt -> double */
    c->cur_mblk = big_blk;
    MVReg half = new_gp(c, 8u), lsb = new_gp(c, 8u);
    emit_copy(c, half, src, 8u, loc);
    emit(c, minst_make_2(MI_X64_SHR_RI, 8u, loc, mop_vreg_defuse(half), mop_imm(1)));
    emit_copy(c, lsb, src, 8u, loc);
    emit(c, minst_make_2(MI_X64_AND_RI, 8u, loc, mop_vreg_defuse(lsb), mop_imm(1)));
    emit(c, minst_make_2(MI_X64_OR_RR, 8u, loc, mop_vreg_defuse(half), mop_vreg_use(lsb)));
    MInst cvb = minst_make(cvt, fw, loc);
    cvb.aux_width = 8u; cvb.op_count = 2u; cvb.ops[0] = mop_vreg_def(dst); cvb.ops[1] = mop_vreg_use(half);
    emit(c, cvb);
    emit(c, minst_make_2(is_f64 ? MI_X64_ADDSD : MI_X64_ADDSS, fw, loc,
        mop_vreg_defuse(dst), mop_vreg_use(dst)));
    emit(c, minst_make_1(MI_X64_JMP, 4u, loc, mop_block(done_blk)));
    mfunc_add_edge(c->mf, big_blk, done_blk);

    c->cur_mblk = done_blk;
}

static void emit_scalar_fptoi(X64ISelCtx *c, MVReg dst, MVReg src, PirType src_ty,
                              PirType dst_ty, bool is_signed, uint32_t flags, uint32_t loc) {
    bool is_f64    = (src_ty.u.scalar == PIR_SCALAR_F64);
    uint8_t fw     = is_f64 ? 8u : 4u;
    uint8_t dst_mb = pir_type_mem_bytes(dst_ty);
    uint8_t dw     = pir_type_vreg_bytes(dst_ty);
    MOpcode ucomi  = is_f64 ? MI_X64_UCOMISD : MI_X64_UCOMISS;
    MOpcode cvt    = is_f64 ? MI_X64_CVTTSD2SI : MI_X64_CVTTSS2SI;

    PirFptoiMode   mode = pir_isel_fptoi_mode(flags);
    PirFptoiBounds b    = pir_isel_fptoi_bounds_for_src(is_signed, dst_mb, is_f64);
    uint64_t lo_fp_bits = b.lo_f64_bits;
    uint64_t hi_fp_bits = b.hi_f64_bits;
    MCond lo_cc         = b.lo_use_lt ? MCOND_CC : MCOND_LS;

    if (mode == PIR_FPTOI_TRAP) {
        /* Trap on NaN, trunc(src) < min_val, or trunc(src) >= hi_excl_bound. */
        emit(c, minst_make_2(ucomi, fw, loc, mop_vreg_use(src), mop_vreg_use(src)));
        emit_cond_trap(c, MCOND_P, loc);

        MVReg flo = new_fp(c, fw);
        emit_imm_fp(c, flo, lo_fp_bits, fw, loc);
        emit(c, minst_make_2(ucomi, fw, loc, mop_vreg_use(src), mop_vreg_use(flo)));
        emit_cond_trap(c, lo_cc, loc);

        MVReg fhi = new_fp(c, fw);
        emit_imm_fp(c, fhi, hi_fp_bits, fw, loc);
        emit(c, minst_make_2(ucomi, fw, loc, mop_vreg_use(src), mop_vreg_use(fhi)));
        emit_cond_trap(c, MCOND_CS, loc);
    }

    uint32_t sat_done = MBLOCK_NONE;
    if (mode == PIR_FPTOI_SAT) {
        /* Saturating bounds: NaN -> 0, out-of-range low -> sat_min, >= hi_excl -> sat_max */
        uint32_t nan_blk = mfunc_new_block(c->mf, "f2i_nan");
        uint32_t chk_lo  = mfunc_new_block(c->mf, "f2i_clo");
        uint32_t lo_blk  = mfunc_new_block(c->mf, "f2i_lo");
        uint32_t chk_hi  = mfunc_new_block(c->mf, "f2i_chi");
        uint32_t hi_blk  = mfunc_new_block(c->mf, "f2i_hi");
        uint32_t cvt_blk = mfunc_new_block(c->mf, "f2i_cvt");
        sat_done         = mfunc_new_block(c->mf, "f2i_done");

        emit(c, minst_make_2(ucomi, fw, loc, mop_vreg_use(src), mop_vreg_use(src)));
        emit(c, minst_make_2(MI_X64_JCC, 4u, loc, mop_cond(MCOND_P), mop_block(nan_blk)));
        emit(c, minst_make_1(MI_X64_JMP, 4u, loc, mop_block(chk_lo)));
        mfunc_add_edge(c->mf, c->cur_mblk, nan_blk);
        mfunc_add_edge(c->mf, c->cur_mblk, chk_lo);

        c->cur_mblk = nan_blk;
        emit_imm_gp(c, dst, 0u, dw, loc);
        emit(c, minst_make_1(MI_X64_JMP, 4u, loc, mop_block(sat_done)));
        mfunc_add_edge(c->mf, nan_blk, sat_done);

        c->cur_mblk = chk_lo;
        MVReg flo = new_fp(c, fw);
        emit_imm_fp(c, flo, lo_fp_bits, fw, loc);
        emit(c, minst_make_2(ucomi, fw, loc, mop_vreg_use(src), mop_vreg_use(flo)));
        emit(c, minst_make_2(MI_X64_JCC, 4u, loc, mop_cond(lo_cc), mop_block(lo_blk)));
        emit(c, minst_make_1(MI_X64_JMP, 4u, loc, mop_block(chk_hi)));
        mfunc_add_edge(c->mf, chk_lo, lo_blk);
        mfunc_add_edge(c->mf, chk_lo, chk_hi);

        c->cur_mblk = lo_blk;
        emit_imm_gp(c, dst, b.sat_min, dw, loc);
        emit(c, minst_make_1(MI_X64_JMP, 4u, loc, mop_block(sat_done)));
        mfunc_add_edge(c->mf, lo_blk, sat_done);

        c->cur_mblk = chk_hi;
        MVReg fhi = new_fp(c, fw);
        emit_imm_fp(c, fhi, hi_fp_bits, fw, loc);
        emit(c, minst_make_2(ucomi, fw, loc, mop_vreg_use(src), mop_vreg_use(fhi)));
        emit(c, minst_make_2(MI_X64_JCC, 4u, loc, mop_cond(MCOND_CS), mop_block(hi_blk)));
        emit(c, minst_make_1(MI_X64_JMP, 4u, loc, mop_block(cvt_blk)));
        mfunc_add_edge(c->mf, chk_hi, hi_blk);
        mfunc_add_edge(c->mf, chk_hi, cvt_blk);

        c->cur_mblk = hi_blk;
        emit_imm_gp(c, dst, b.sat_max, dw, loc);
        emit(c, minst_make_1(MI_X64_JMP, 4u, loc, mop_block(sat_done)));
        mfunc_add_edge(c->mf, hi_blk, sat_done);

        c->cur_mblk = cvt_blk;
    }

    if (!is_signed && dst_mb == 8u) {
        /* Unsigned i64 conversion: split around 2^63 */
        uint32_t big_blk  = mfunc_new_block(c->mf, "f2u_big");
        uint32_t sm_blk   = mfunc_new_block(c->mf, "f2u_sm");
        uint32_t done_blk = (sat_done != MBLOCK_NONE) ? sat_done : mfunc_new_block(c->mf, "f2u_done");

        MVReg p63 = new_fp(c, fw);
        emit_imm_fp(c, p63, pir_isel_fptoi_bounds_for_src(true, 8u, is_f64).hi_f64_bits, fw, loc);
        emit(c, minst_make_2(ucomi, fw, loc, mop_vreg_use(src), mop_vreg_use(p63)));
        emit(c, minst_make_2(MI_X64_JCC, 4u, loc, mop_cond(MCOND_CS), mop_block(big_blk)));
        emit(c, minst_make_1(MI_X64_JMP, 4u, loc, mop_block(sm_blk)));
        mfunc_add_edge(c->mf, c->cur_mblk, big_blk);
        mfunc_add_edge(c->mf, c->cur_mblk, sm_blk);

        c->cur_mblk = sm_blk;
        emit(c, minst_make_2(cvt, 8u, loc, mop_vreg_def(dst), mop_vreg_use(src)));
        emit(c, minst_make_1(MI_X64_JMP, 4u, loc, mop_block(done_blk)));
        mfunc_add_edge(c->mf, sm_blk, done_blk);

        c->cur_mblk = big_blk;
        MVReg adj = new_fp(c, fw);
        emit_copy(c, adj, src, fw, loc);
        emit(c, minst_make_2(is_f64 ? MI_X64_SUBSD : MI_X64_SUBSS, fw, loc,
            mop_vreg_defuse(adj), mop_vreg_use(p63)));
        emit(c, minst_make_2(cvt, 8u, loc, mop_vreg_def(dst), mop_vreg_use(adj)));
        MVReg hib = new_gp(c, 8u);
        emit_imm_gp(c, hib, (uint64_t)1u << 63u, 8u, loc);
        emit(c, minst_make_2(MI_X64_XOR_RR, 8u, loc, mop_vreg_defuse(dst), mop_vreg_use(hib)));
        emit(c, minst_make_1(MI_X64_JMP, 4u, loc, mop_block(done_blk)));
        mfunc_add_edge(c->mf, big_blk, done_blk);

        c->cur_mblk = done_blk;
        return;
    }

    /* Signed (any width) or unsigned i8/i16/i32 -> 64-bit cvttsd2si/cvttss2si handles all cleanly! */
    MVReg tmp64 = (dw == 8u) ? dst : new_gp(c, 8u);
    emit(c, minst_make_2(cvt, 8u, loc, mop_vreg_def(tmp64), mop_vreg_use(src)));
    if (dw != 8u) {
        emit(c, minst_make_2(MI_X64_MOV_RR, 4u, loc, mop_vreg_def(dst), mop_vreg_use(tmp64)));
    }

    if (sat_done != MBLOCK_NONE) {
        emit(c, minst_make_1(MI_X64_JMP, 4u, loc, mop_block(sat_done)));
        mfunc_add_edge(c->mf, c->cur_mblk, sat_done);
        c->cur_mblk = sat_done;
    }
}

/* =========================================================================
 * Call Lowering (SysV AMD64 + Compiler-RT __divti3 Adapter)
 * ========================================================================= */

static const MPReg SYSV_GP_ARGS[6] = {
    X64_RDI, X64_RSI, X64_RDX, X64_RCX, X64_R8, X64_R9
};

static const MPReg WIN64_GP_ARGS[4] = {
    X64_RCX, X64_RDX, X64_R8, X64_R9
};

typedef struct {
    bool     is_reg;
    bool     is_stack_byval;
    MPReg    preg;
    MPReg    win64_va_gp_mirror;
    int64_t  stack_off;
    uint8_t  mem_bytes;
    uint64_t byval_size;
} X64ArgLoc;

static void plan_call_args_x64(const PirTargetSpec *target,
                               const PirType *arg_tys, const uint32_t *arg_aligns,
                               const uint64_t *byval_sizes, const uint32_t *byval_aligns,
                               const bool *force_stack,
                               uint32_t arg_count, bool is_variadic, uint32_t fixed_count,
                               X64ArgLoc *locs, uint64_t *out_stack_bytes,
                               uint32_t *out_gp_used, uint32_t *out_fp_used) {
    (void)fixed_count;
    bool is_win64 = (target && pir_os_is_win_abi(target->os));
    uint32_t gp = 0u, fp = 0u;
    uint64_t st_off = is_win64 ? 32u : 0u;

    for (uint32_t i = 0u; i < arg_count; ++i) {
        memset(&locs[i], 0, sizeof(locs[i]));
        locs[i].win64_va_gp_mirror = MREG_NONE;
        PirType ty = arg_tys[i];

        if (byval_sizes && byval_sizes[i] > 0u) {
            /* SysV AMD64 MEMORY-class struct passed inline on stack; consumes 0 GP/FP regs! */
            uint64_t al = (byval_aligns && byval_aligns[i] > 8u) ? (uint64_t)byval_aligns[i] : 8u;
            uint64_t sz = pir_frame_align_up_u64(byval_sizes[i], 8u);
            st_off = pir_frame_align_up_u64(st_off, al);
            locs[i].is_reg         = false;
            locs[i].is_stack_byval = true;
            locs[i].stack_off      = (int64_t)st_off;
            locs[i].byval_size     = byval_sizes[i];
            st_off += sz;
            continue;
        }

        bool is_fp = (pir_type_rclass(ty) == MREG_CLASS_FP);
        uint8_t mb = pir_type_mem_bytes(ty);
        locs[i].mem_bytes = mb;

        if (is_win64) {
            /* Win64: unified 4-slot register file (rcx/xmm0, rdx/xmm1, r8/xmm2, r9/xmm3)
             * + 32-byte home/shadow space at [rsp+0..31]; overflow args start at [rsp+32]. */
            if (gp < 4u) {
                locs[i].is_reg = true;
                if (is_fp) {
                    locs[i].preg = X64_XMM(gp);
                    if (is_variadic) {
                        /* Win64 variadic rule: FP args in slots 0..3 must be mirrored in GP reg too. */
                        locs[i].win64_va_gp_mirror = WIN64_GP_ARGS[gp];
                    }
                    fp++;
                } else {
                    locs[i].preg = WIN64_GP_ARGS[gp];
                }
                gp++;
            } else {
                uint64_t al = (mb > 8u) ? (uint64_t)mb : 8u;
                if (arg_aligns && arg_aligns[i] > al) al = arg_aligns[i];
                uint64_t sz = (mb > 8u) ? (uint64_t)mb : 8u;
                st_off = pir_frame_align_up_u64(st_off, al);
                locs[i].is_reg    = false;
                locs[i].stack_off = (int64_t)st_off;
                st_off += sz;
            }
            continue;
        }

        bool forced = (force_stack && force_stack[i]);
        if (is_fp) {
            if (!forced && fp < 8u) {
                locs[i].is_reg = true;
                locs[i].preg   = X64_XMM(fp++);
            } else {
                uint64_t al = (mb > 8u) ? (uint64_t)mb : 8u;
                if (arg_aligns && arg_aligns[i] > al) al = arg_aligns[i];
                uint64_t sz = (mb > 8u) ? (uint64_t)mb : 8u;
                st_off = pir_frame_align_up_u64(st_off, al);
                locs[i].is_reg    = false;
                locs[i].stack_off = (int64_t)st_off;
                st_off += sz;
            }
        } else {
            if (!forced && gp < 6u) {
                locs[i].is_reg = true;
                locs[i].preg   = SYSV_GP_ARGS[gp++];
            } else {
                uint64_t al = 8u;
                if (arg_aligns && arg_aligns[i] > al) al = arg_aligns[i];
                st_off = pir_frame_align_up_u64(st_off, al);
                locs[i].is_reg    = false;
                locs[i].stack_off = (int64_t)st_off;
                st_off += 8u;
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

static void emit_call_inst(X64ISelCtx *c, const PirInst *inst, uint32_t loc) {
    bool is_ind = (inst->op == PIR_OP_CALL_INDIRECT);
    uint32_t nargs = inst->operand_count - 1u;

    c->mf->has_calls = true;

    /* Native compiler-rt adapter for __pir_*ti3 -> host __*ti3:
     * SysV AMD64 passes (alo, ahi, blo, bhi) in (rdi, rsi, rdx, rcx) and returns (lo=rax, hi=rdx).
     * On Windows x64, use the standard 5-arg PIR libcall (out_ptr, alo, ahi, blo, bhi). */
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
            emit(c, minst_make_2(MI_COPY, 8u, loc, mop_preg_def(SYSV_GP_ARGS[k]), mop_vreg_use(args4[k])));
        }
        MInst call = minst_make_1(MI_X64_CALL, 8u, loc, mop_sym(host_ti3, 0, true, false, false));
        call.is_call = true;
        call.aux_id2 = 0x80000000u | (1u << 7u) | (1u << 6u) | (1u << 2u) | (1u << 1u);
        emit(c, call);

        MVReg rlo = new_gp(c, 8u), rhi = new_gp(c, 8u);
        emit(c, minst_make_2(MI_COPY, 8u, loc, mop_vreg_def(rlo), mop_preg_use(X64_RAX)));
        emit(c, minst_make_2(MI_COPY, 8u, loc, mop_vreg_def(rhi), mop_preg_use(X64_RDX)));

        emit(c, minst_make_3(MI_X64_MOV_MR, 8u, loc, mop_vreg_use(rlo), mop_vreg_use(out_ptr), mop_imm(0)));
        emit(c, minst_make_3(MI_X64_MOV_MR, 8u, loc, mop_vreg_use(rhi), mop_vreg_use(out_ptr), mop_imm(8)));
        return;
    }

    PirCallSigInfo csig;
    pir_isel_collect_call_sig(c->mod, inst, &csig);
    bool is_variadic              = csig.is_variadic;
    uint32_t fixed_count          = csig.fixed_count;
    PirType ret_ty                = csig.ret_type;
    const PirParamDecl *cal_params = csig.params;
    uint32_t cal_param_count      = csig.param_count;

    /* For PIR_CABI_RET_SRET_RAX, arg 0 IS passed normally in rdi. */
    uint32_t pass_nargs = nargs;
    uint32_t pass_fixed = fixed_count;

    PirType   *arg_tys     = pass_nargs ? (PirType *)calloc(pass_nargs, sizeof(PirType)) : NULL;
    uint32_t  *arg_aligns  = pass_nargs ? (uint32_t *)calloc(pass_nargs, sizeof(uint32_t)) : NULL;
    uint64_t  *byval_sizes = pass_nargs ? (uint64_t *)calloc(pass_nargs, sizeof(uint64_t)) : NULL;
    uint32_t  *byval_als   = pass_nargs ? (uint32_t *)calloc(pass_nargs, sizeof(uint32_t)) : NULL;
    bool      *force_stk   = pass_nargs ? (bool *)calloc(pass_nargs, sizeof(bool)) : NULL;
    X64ArgLoc *alocs       = pass_nargs ? (X64ArgLoc *)calloc(pass_nargs, sizeof(X64ArgLoc)) : NULL;
    MVReg     *avregs      = pass_nargs ? (MVReg *)calloc(pass_nargs, sizeof(MVReg)) : NULL;
    if (pass_nargs && (!arg_tys || !arg_aligns || !byval_sizes || !byval_als ||
                       !force_stk || !alocs || !avregs)) abort();

    for (uint32_t i = 0u; i < pass_nargs; ++i) {
        const PirOperand *op = &inst->operands[i + 1u];
        arg_tys[i] = op->type;
        if (cal_params && i < cal_param_count) {
            arg_aligns[i]  = cal_params[i].abi_stack_align;
            byval_sizes[i] = cal_params[i].abi_byval_size;
            byval_als[i]   = cal_params[i].abi_byval_align;
            force_stk[i]   = cal_params[i].abi_force_stack;
        }
        if (op->call_byval_size > 0u) {
            byval_sizes[i] = op->call_byval_size;
            byval_als[i]   = op->call_byval_align;
        }
        if (op->call_stack_align > arg_aligns[i]) {
            arg_aligns[i] = op->call_stack_align;
        }
        if (op->call_force_stack) {
            force_stk[i] = true;
        }
    }

    uint64_t stack_bytes = 0u;
    uint32_t fp_used = 0u;
    plan_call_args_x64(c->target, arg_tys, arg_aligns, byval_sizes, byval_als, force_stk,
                       pass_nargs, is_variadic, pass_fixed,
                       alocs, &stack_bytes, NULL, &fp_used);

    if (stack_bytes > c->mf->max_out_args_bytes) {
        c->mf->max_out_args_bytes = stack_bytes;
    }
    for (uint32_t i = 0u; i < pass_nargs; ++i) {
        if (!alocs[i].is_reg) {
            uint32_t al = (byval_als[i] > arg_aligns[i]) ? byval_als[i] : arg_aligns[i];
            if (alocs[i].mem_bytes > al) al = alocs[i].mem_bytes;
            if (al > c->mf->max_out_args_align) {
                c->mf->max_out_args_align = al;
            }
        }
    }

    /* Materialize fn_ptr and all arguments BEFORE touching ABI regs. */
    MVReg fn_ptr_v = MVREG_NONE;
    if (is_ind) fn_ptr_v = mat_op(c, &inst->operands[0], loc);

    for (uint32_t i = 0u; i < pass_nargs; ++i) {
        MVReg v = mat_op(c, &inst->operands[i + 1u], loc);
        if (alocs[i].is_reg && cal_params && i < cal_param_count &&
            arg_tys[i].kind == PIR_TYPE_SCALAR &&
            (arg_tys[i].u.scalar == PIR_SCALAR_I8 || arg_tys[i].u.scalar == PIR_SCALAR_I16)) {
            uint32_t pa = cal_params[i].attrs;
            if ((pa & (PIR_PATTR_SIGNEXT | PIR_PATTR_ZEROEXT)) != 0u) {
                v = normalize_int(c, v, arg_tys[i], (pa & PIR_PATTR_SIGNEXT) != 0u, loc);
            }
        } else if (is_variadic && i >= pass_fixed && alocs[i].is_reg &&
                   arg_tys[i].kind == PIR_TYPE_SCALAR &&
                   (arg_tys[i].u.scalar == PIR_SCALAR_I8 || arg_tys[i].u.scalar == PIR_SCALAR_I16)) {
            /* Zero-extend sub-32b variadic GP register args so upper register bits hold 0. */
            v = normalize_int(c, v, arg_tys[i], false, loc);
        }
        avregs[i] = v;
    }

    if (stack_bytes > 0u) {
        emit(c, minst_make_1(MI_CALL_ADJ_DOWN, 8u, loc, mop_imm((int64_t)stack_bytes)));
    }

    /* 1. Store stack arguments (and copy inline MEMORY byval structs) first. */
    for (uint32_t i = 0u; i < pass_nargs; ++i) {
        if (alocs[i].is_reg) continue;
        if (alocs[i].is_stack_byval) {
            if (alocs[i].byval_size > (uint64_t)UINT32_MAX) {
                pir_diag_error(c->diag, inst->src_line, 0u,
                               "x86-64 outgoing byval_size exceeds 32-bit copy limit");
                free(arg_tys);
                free(arg_aligns);
                free(byval_sizes);
                free(byval_als);
                free(force_stk);
                free(alocs);
                free(avregs);
                return;
            }
            MInst cp = minst_make_2(MI_COPY_OUTARG_MEM, 8u, loc,
                mop_vreg_use(avregs[i]), mop_imm(alocs[i].stack_off));
            cp.aux_id   = (uint32_t)alocs[i].byval_size;
            emit(c, cp);
        } else {
            uint8_t sw = alocs[i].mem_bytes;
            MVReg sv = avregs[i];
            if (pir_type_rclass(arg_tys[i]) == MREG_CLASS_GP && sw < 4u) {
                bool is_sext = (cal_params && i < cal_param_count &&
                                (cal_params[i].attrs & PIR_PATTR_SIGNEXT) != 0u);
                sv = normalize_int(c, sv, arg_tys[i], is_sext, loc);
                sw = 4u;
            }
            emit(c, minst_make_2(MI_STORE_OUTARG, sw, loc, mop_vreg_use(sv), mop_imm(alocs[i].stack_off)));
        }
    }

    /* 2. Move register arguments into SysV/Win64 GP & XMM registers. */
    bool has_wide_reg_arg = false;
    uint32_t call_arg_mask = 0x80000000u; /* Valid bit + implicit GP(0..15) & XMM(16..30) arg regs */
    for (uint32_t i = 0u; i < pass_nargs; ++i) {
        if (alocs[i].is_reg) {
            uint8_t w = pir_type_vreg_bytes(arg_tys[i]);
            if (w >= 32u) has_wide_reg_arg = true;
            if (x64_is_fp_preg(alocs[i].preg)) {
                uint32_t xn = x64_reg_num(alocs[i].preg) & 15u;
                if (xn < 15u) call_arg_mask |= (1u << (16u + xn));
            } else {
                call_arg_mask |= (1u << (x64_reg_num(alocs[i].preg) & 15u));
            }
            if (pir_type_rclass(arg_tys[i]) == MREG_CLASS_GP && w < 4u) {
                bool norm_fixed = (cal_params && i < cal_param_count &&
                                   (cal_params[i].attrs &
                                    (PIR_PATTR_SIGNEXT | PIR_PATTR_ZEROEXT)) != 0u);
                if (norm_fixed || (is_variadic && i >= pass_fixed)) {
                    w = 4u;
                }
            }
            emit(c, minst_make_2(MI_COPY, w, loc, mop_preg_def(alocs[i].preg), mop_vreg_use(avregs[i])));
            if (alocs[i].win64_va_gp_mirror != MREG_NONE) {
                call_arg_mask |= (1u << (x64_reg_num(alocs[i].win64_va_gp_mirror) & 15u));
                emit(c, minst_make_2(MI_X64_MOV_X2G, (w <= 4u) ? 4u : 8u, loc,
                    mop_preg_def(alocs[i].win64_va_gp_mirror), mop_vreg_use(avregs[i])));
            }
        }
    }

    /* 3. SysV AMD64 variadic rule: set al = count of XMM argument registers (0..8). */
    if (is_variadic && !pir_os_is_win_abi(c->target->os)) {
        call_arg_mask |= (1u << (x64_reg_num(X64_RAX) & 15u));
        emit(c, minst_make_2(MI_X64_MOV_RI, 4u, loc, mop_preg_def(X64_RAX), mop_imm((int64_t)fp_used)));
    }

    /* 4. Emit direct or indirect call (indirect target via r10 scratch, never clobbers args or al!). */
    if (is_ind) {
        emit(c, minst_make_2(MI_COPY, 8u, loc, mop_preg_def(X64_SCRATCH_GP0), mop_vreg_use(fn_ptr_v)));
        MInst ci = minst_make_1(MI_X64_CALL_IND, 8u, loc, mop_preg_use(X64_SCRATCH_GP0));
        ci.is_call   = true;
        ci.aux_id    = inst->unwind_lpad_id;
        ci.aux_id2   = call_arg_mask;
        ci.aux_width = has_wide_reg_arg ? 1u : 0u;
        emit(c, ci);
    } else {
        MInst cl = minst_make_1(MI_X64_CALL, 8u, loc,
            mop_sym(inst->operands[0].u.sym.name, 0, true, false, false));
        cl.is_call   = true;
        cl.aux_id    = inst->unwind_lpad_id;
        cl.aux_id2   = call_arg_mask;
        cl.aux_width = has_wide_reg_arg ? 1u : 0u;
        emit(c, cl);
    }

    if (stack_bytes > 0u) {
        emit(c, minst_make_1(MI_CALL_ADJ_UP, 8u, loc, mop_imm((int64_t)stack_bytes)));
    }

    /* 5. Capture return value(s). */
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
            MPReg rreg = (pir_type_rclass(rt) == MREG_CLASS_FP)
                         ? X64_XMM(fp_i++)
                         : ((gp_i++ == 0u) ? X64_RAX : X64_RDX);
            if (rvid == PIR_INVALID_ID) continue;
            MVReg dst = c->val_vreg[rvid];
            emit(c, minst_make_2(MI_COPY, pir_type_vreg_bytes(rt), loc,
                mop_vreg_def(dst), mop_preg_use(rreg)));
        }
    }

    free(arg_tys);
    free(arg_aligns);
    free(byval_sizes);
    free(byval_als);
    free(force_stk);
    free(alocs);
    free(avregs);
}

/* =========================================================================
 * Addressing Mode Matcher & Pattern Matchers
 * ========================================================================= */

/* Safe half-range for combining up to 3 offsets into a single x86-64 disp32. */
#define X64_DISP_COMB_MIN (-(INT64_C(1) << 29))
#define X64_DISP_COMB_MAX ((INT64_C(1) << 29) - 1)

static void unwrap_sib_index(const X64ISelCtx *c, PirValueId idx_v,
                             MVReg *out_idx, uint8_t *out_shift, int64_t *io_disp) {
    uint8_t sh_amt = 0u;
    const PirValueDef *ivd = &c->fn->values.data[idx_v];
    if (ivd->def_inst != PIR_INVALID_ID && c->inst_fused[ivd->def_inst]) {
        const PirInst *sh = &c->fn->insts.data[ivd->def_inst];
        if (sh->op == PIR_OP_SHL && sh->operands[0].kind == PIR_OPER_VAL &&
            sh->operands[1].kind == PIR_OPER_IMM_INT) {
            uint64_t amt = pir_isel_eval_imm_u64(&sh->operands[1]);
            if (amt <= 3u) {
                sh_amt = (uint8_t)amt;
                idx_v  = sh->operands[0].u.val;
            }
        }
    }
    const PirValueDef *kvd = &c->fn->values.data[idx_v];
    if (kvd->def_inst != PIR_INVALID_ID && c->inst_fused[kvd->def_inst]) {
        const PirInst *ki = &c->fn->insts.data[kvd->def_inst];
        if ((ki->op == PIR_OP_ADD || ki->op == PIR_OP_SUB) &&
            ki->ty.kind == PIR_TYPE_SCALAR && ki->ty.u.scalar == PIR_SCALAR_I64 &&
            ki->operands[0].kind == PIR_OPER_VAL && ki->operands[1].kind == PIR_OPER_IMM_INT) {
            int64_t kv = (int64_t)pir_isel_eval_imm_u64(&ki->operands[1]);
            if (ki->op == PIR_OP_SUB) kv = -kv;
            *io_disp += kv * ((int64_t)1 << sh_amt);
            idx_v = ki->operands[0].u.val;
        }
    }
    *out_idx   = c->val_vreg[idx_v];
    *out_shift = sh_amt;
}

static bool x64_ptr_stop_slot_sym(PirValueId v, void *user) {
    const X64ISelCtx *c = (const X64ISelCtx *)user;
    return c->val_slot_id[v] != UINT32_MAX || c->val_sym_name[v] != NULL;
}

/* Trace dominating const ptr_add(base, imm) chains across blocks into a materialized base vreg
 * plus displacement in [min_d, max_d]. When `require_fused_or_xblk` is true, only peels if the
 * outermost ptr_add was fused or is defined in a different (dominating) block. */
static bool x64_peel_const_base(const X64ISelCtx *c, PirValueId bv,
                                int64_t min_d, int64_t max_d,
                                bool require_fused_or_xblk,
                                PirValueId *out_base, int64_t *io_disp) {
    PirIselConstPtrChain chain;
    pir_isel_trace_const_ptr_chain(c->fn, NULL, NULL, bv, min_d, max_d,
                                   x64_ptr_stop_slot_sym, NULL, (void *)c, &chain);
    if (chain.steps == 0u) return false;
    PirValueId b0 = chain.base_val;
    if (b0 >= c->fn->values.len || c->val_slot_id[b0] != UINT32_MAX ||
        c->val_sym_name[b0] != NULL) {
        return false;
    }
    PirInstId b0_def = c->fn->values.data[b0].def_inst;
    if (b0_def != PIR_INVALID_ID && c->inst_fused[b0_def]) return false;
    if (require_fused_or_xblk) {
        PirInstId outer_iid = chain.chain_iids[0];
        if (!c->inst_fused[outer_iid] && c->fn->values.data[bv].def_block == c->cur_pir_blk) {
            return false;
        }
    }
    *out_base = b0;
    *io_disp += chain.disp;
    return true;
}

static void match_mem_addr(X64ISelCtx *c, const PirOperand *ptr_op, X64Addr *out, uint32_t loc) {
    memset(out, 0, sizeof(*out));
    out->slot_id = UINT32_MAX;
    out->base    = MVREG_NONE;
    out->idx     = MVREG_NONE;

    if (ptr_op->kind == PIR_OPER_SYM &&
        sym_is_direct_rip(c, ptr_op->u.sym.name, ptr_op->u.sym.offset)) {
        out->is_sym   = true;
        out->sym_name = ptr_op->u.sym.name;
        out->disp     = ptr_op->u.sym.offset;
        return;
    }

    if (ptr_op->kind == PIR_OPER_VAL) {
        PirValueId vid = ptr_op->u.val;
        if (vid < c->fn->values.len && c->val_slot_id[vid] != UINT32_MAX) {
            out->is_slot = true;
            out->slot_id = c->val_slot_id[vid];
            out->disp    = c->val_slot_disp[vid];
            return;
        }
        if (vid < c->fn->values.len && c->val_sym_name[vid] != NULL) {
            out->is_sym   = true;
            out->sym_name = c->val_sym_name[vid];
            out->disp     = c->val_sym_disp[vid];
            return;
        }
        const PirValueDef *vd = &c->fn->values.data[vid];
        if (vd->def_inst != PIR_INVALID_ID && c->inst_fused[vd->def_inst] &&
            c->fn->insts.data[vd->def_inst].op == PIR_OP_PTR_ADD) {
            const PirInst *pa = &c->fn->insts.data[vd->def_inst];
            if (pa->operands[0].kind == PIR_OPER_VAL && pa->operands[1].kind == PIR_OPER_IMM_INT) {
                int64_t off = pir_isel_eval_ptr_add_imm(pa);
                PirValueId base_v = pa->operands[0].u.val;
                const PirValueDef *bvd = &c->fn->values.data[base_v];
                if (bvd->def_inst != PIR_INVALID_ID && c->inst_fused[bvd->def_inst] &&
                    c->fn->insts.data[bvd->def_inst].op == PIR_OP_PTR_ADD) {
                    const PirInst *inner = &c->fn->insts.data[bvd->def_inst];
                    if (inner->operands[0].kind == PIR_OPER_VAL &&
                        inner->operands[1].kind == PIR_OPER_VAL &&
                        inner->ty.kind == PIR_TYPE_SCALAR &&
                        inner->ty.u.scalar == PIR_SCALAR_I64) {
                        int64_t total_disp = off;
                        PirValueId ib_v = inner->operands[0].u.val;
                        x64_peel_const_base(c, ib_v, X64_DISP_COMB_MIN, X64_DISP_COMB_MAX,
                                            true, &ib_v, &total_disp);
                        out->base    = c->val_vreg[ib_v];
                        out->has_idx = true;
                        unwrap_sib_index(c, inner->operands[1].u.val, &out->idx, &out->shift, &total_disp);
                        out->disp    = total_disp;
                        return;
                    }
                }
                PirValueId b0 = base_v;
                int64_t total_disp = 0;
                if (x64_peel_const_base(c, vid, INT32_MIN, INT32_MAX, false, &b0, &total_disp)) {
                    out->base = c->val_vreg[b0];
                    out->disp = total_disp;
                    return;
                }
                if (off >= INT32_MIN && off <= INT32_MAX) {
                    out->base = c->val_vreg[base_v];
                    out->disp = off;
                    return;
                }
            }
            if (pa->operands[0].kind == PIR_OPER_VAL && pa->operands[1].kind == PIR_OPER_VAL &&
                pa->ty.kind == PIR_TYPE_SCALAR && pa->ty.u.scalar == PIR_SCALAR_I64) {
                int64_t total_disp = 0;
                PirValueId ib_v = pa->operands[0].u.val;
                x64_peel_const_base(c, ib_v, X64_DISP_COMB_MIN, X64_DISP_COMB_MAX,
                                    true, &ib_v, &total_disp);
                out->base    = c->val_vreg[ib_v];
                out->has_idx = true;
                unwrap_sib_index(c, pa->operands[1].u.val, &out->idx, &out->shift, &total_disp);
                out->disp    = total_disp;
                return;
            }
        }
        /* Cross-block dominating const ptr_add(base, imm) with non-foldable uses elsewhere:
         * still fold [base + disp] directly so the ptr_add vreg does not stay live across loops. */
        PirValueId b0 = vid;
        int64_t xdisp = 0;
        if (x64_peel_const_base(c, vid, INT32_MIN, INT32_MAX, true, &b0, &xdisp)) {
            out->base = c->val_vreg[b0];
            out->disp = xdisp;
            return;
        }
    }
    out->base = mat_op(c, ptr_op, loc);
}

static bool try_match_bzhi(const X64ISelCtx *c, const PirInst *inst,
                           PirInstId *out_sub, PirInstId *out_shl,
                           const PirOperand **out_x, const PirOperand **out_n) {
    if (inst->op != PIR_OP_AND || !c->target->caps.has_bmi2 ||
        inst->ty.kind != PIR_TYPE_SCALAR ||
        (inst->ty.u.scalar != PIR_SCALAR_I32 && inst->ty.u.scalar != PIR_SCALAR_I64)) {
        return false;
    }
    for (uint32_t side = 0u; side < 2u; ++side) {
        const PirOperand *mop_cand = &inst->operands[side];
        const PirOperand *x_op     = &inst->operands[1u - side];
        if (mop_cand->kind != PIR_OPER_VAL) continue;
        PirInstId sub_id = c->fn->values.data[mop_cand->u.val].def_inst;
        if (sub_id == PIR_INVALID_ID) continue;
        const PirInst *sub_i = &c->fn->insts.data[sub_id];
        if (sub_i->op != PIR_OP_SUB || (sub_i->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u ||
            sub_i->operand_count != 2u ||
            sub_i->operands[1].kind != PIR_OPER_IMM_INT ||
            pir_isel_eval_imm_u64(&sub_i->operands[1]) != 1u ||
            sub_i->operands[0].kind != PIR_OPER_VAL) continue;
        PirInstId shl_id = c->fn->values.data[sub_i->operands[0].u.val].def_inst;
        if (shl_id == PIR_INVALID_ID) continue;
        const PirInst *shl_i = &c->fn->insts.data[shl_id];
        if (shl_i->op != PIR_OP_SHL || (shl_i->flags & PIR_FLAG_TRAP) != 0u ||
            shl_i->operand_count != 2u ||
            shl_i->operands[0].kind != PIR_OPER_IMM_INT ||
            pir_isel_eval_imm_u64(&shl_i->operands[0]) != 1u ||
            shl_i->operands[1].kind != PIR_OPER_VAL) continue;
        if (out_sub) *out_sub = sub_id;
        if (out_shl) *out_shl = shl_id;
        if (out_x)   *out_x   = x_op;
        if (out_n)   *out_n   = &shl_i->operands[1];
        return true;
    }
    return false;
}

static bool try_match_bmi1_blsr(const X64ISelCtx *c, const PirInst *inst,
                                PirInstId *out_sub, const PirOperand **out_x) {
    if (inst->op != PIR_OP_AND || !c->target->caps.has_bmi1 ||
        inst->ty.kind != PIR_TYPE_SCALAR ||
        (inst->ty.u.scalar != PIR_SCALAR_I32 && inst->ty.u.scalar != PIR_SCALAR_I64)) {
        return false;
    }
    uint64_t full = (inst->ty.u.scalar == PIR_SCALAR_I64) ? UINT64_MAX : UINT64_C(0xFFFFFFFF);
    for (uint32_t side = 0u; side < 2u; ++side) {
        const PirOperand *cand  = &inst->operands[side];
        const PirOperand *other = &inst->operands[1u - side];
        if (cand->kind != PIR_OPER_VAL || other->kind != PIR_OPER_VAL) continue;
        PirInstId def_id = c->fn->values.data[cand->u.val].def_inst;
        if (def_id == PIR_INVALID_ID || c->memop_fold_op[def_id] >= 0) continue;
        const PirInst *si = &c->fn->insts.data[def_id];
        if ((si->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u || si->operand_count != 2u) {
            continue;
        }
        bool match = false;
        if (si->op == PIR_OP_SUB &&
            si->operands[0].kind == PIR_OPER_VAL && si->operands[0].u.val == other->u.val &&
            si->operands[1].kind == PIR_OPER_IMM_INT &&
            pir_isel_eval_imm_u64(&si->operands[1]) == 1u) {
            match = true;
        } else if (si->op == PIR_OP_ADD) {
            if ((si->operands[0].kind == PIR_OPER_VAL && si->operands[0].u.val == other->u.val &&
                 si->operands[1].kind == PIR_OPER_IMM_INT &&
                 (pir_isel_eval_imm_u64(&si->operands[1]) & full) == full) ||
                (si->operands[1].kind == PIR_OPER_VAL && si->operands[1].u.val == other->u.val &&
                 si->operands[0].kind == PIR_OPER_IMM_INT &&
                 (pir_isel_eval_imm_u64(&si->operands[0]) & full) == full)) {
                match = true;
            }
        }
        if (match) {
            if (out_sub) *out_sub = def_id;
            if (out_x)   *out_x   = other;
            return true;
        }
    }
    return false;
}

static bool try_match_bmi1_blsi(const X64ISelCtx *c, const PirInst *inst,
                                PirInstId *out_neg, const PirOperand **out_x) {
    if (inst->op != PIR_OP_AND || !c->target->caps.has_bmi1 ||
        inst->ty.kind != PIR_TYPE_SCALAR ||
        (inst->ty.u.scalar != PIR_SCALAR_I32 && inst->ty.u.scalar != PIR_SCALAR_I64)) {
        return false;
    }
    for (uint32_t side = 0u; side < 2u; ++side) {
        const PirOperand *cand  = &inst->operands[side];
        const PirOperand *other = &inst->operands[1u - side];
        if (cand->kind != PIR_OPER_VAL || other->kind != PIR_OPER_VAL) continue;
        PirInstId def_id = c->fn->values.data[cand->u.val].def_inst;
        if (def_id == PIR_INVALID_ID || c->memop_fold_op[def_id] >= 0) continue;
        const PirInst *ni = &c->fn->insts.data[def_id];
        if ((ni->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) continue;
        bool match = false;
        if (ni->op == PIR_OP_NEG && ni->operand_count == 1u &&
            ni->operands[0].kind == PIR_OPER_VAL && ni->operands[0].u.val == other->u.val) {
            match = true;
        } else if (ni->op == PIR_OP_SUB && ni->operand_count == 2u &&
                   ni->operands[0].kind == PIR_OPER_IMM_INT &&
                   pir_isel_eval_imm_u64(&ni->operands[0]) == 0u &&
                   ni->operands[1].kind == PIR_OPER_VAL && ni->operands[1].u.val == other->u.val) {
            match = true;
        }
        if (match) {
            if (out_neg) *out_neg = def_id;
            if (out_x)   *out_x   = other;
            return true;
        }
    }
    return false;
}

static bool bmi1_is_not_inst(const PirInst *ni, uint64_t full, const PirOperand **out_inv) {
    if (ni->op == PIR_OP_NOT && ni->operand_count == 1u) {
        *out_inv = &ni->operands[0];
        return true;
    }
    if (ni->op == PIR_OP_XOR && ni->operand_count == 2u) {
        if (ni->operands[1].kind == PIR_OPER_IMM_INT &&
            (pir_isel_eval_imm_u64(&ni->operands[1]) & full) == full) {
            *out_inv = &ni->operands[0];
            return true;
        }
        if (ni->operands[0].kind == PIR_OPER_IMM_INT &&
            (pir_isel_eval_imm_u64(&ni->operands[0]) & full) == full) {
            *out_inv = &ni->operands[1];
            return true;
        }
    }
    return false;
}

static bool try_match_bmi1_andn(const X64ISelCtx *c, const PirInst *inst,
                                bool prefer_fused,
                                PirInstId *out_not,
                                const PirOperand **out_inv, const PirOperand **out_other) {
    if (inst->op != PIR_OP_AND || !c->target->caps.has_bmi1 ||
        inst->ty.kind != PIR_TYPE_SCALAR ||
        (inst->ty.u.scalar != PIR_SCALAR_I32 && inst->ty.u.scalar != PIR_SCALAR_I64)) {
        return false;
    }
    uint64_t full = (inst->ty.u.scalar == PIR_SCALAR_I64) ? UINT64_MAX : UINT64_C(0xFFFFFFFF);
    for (uint32_t pass = 0u; pass < 2u; ++pass) {
        for (uint32_t side = 0u; side < 2u; ++side) {
            const PirOperand *cand  = &inst->operands[side];
            const PirOperand *other = &inst->operands[1u - side];
            if (cand->kind != PIR_OPER_VAL || other->kind != PIR_OPER_VAL) continue;
            PirInstId def_id = c->fn->values.data[cand->u.val].def_inst;
            if (def_id == PIR_INVALID_ID || c->memop_fold_op[def_id] >= 0) continue;
            if (prefer_fused) {
                if (pass == 0u && !c->inst_fused[def_id]) continue;
                if (pass == 1u && c->inst_fused[def_id]) continue;
            } else {
                if (pass == 0u && c->val_uses[cand->u.val] != 1u) continue;
                if (pass == 1u && c->val_uses[cand->u.val] == 1u) continue;
            }
            const PirInst *ni = &c->fn->insts.data[def_id];
            const PirOperand *inv = NULL;
            if (!bmi1_is_not_inst(ni, full, &inv) || inv->kind != PIR_OPER_VAL) continue;
            PirInstId inv_def = c->fn->values.data[inv->u.val].def_inst;
            if (inv_def != PIR_INVALID_ID && c->inst_fused[inv_def]) continue;
            PirInstId oth_def = c->fn->values.data[other->u.val].def_inst;
            if (oth_def != PIR_INVALID_ID && c->inst_fused[oth_def]) continue;
            if (out_not)   *out_not   = def_id;
            if (out_inv)   *out_inv   = inv;
            if (out_other) *out_other = other;
            return true;
        }
    }
    return false;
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

static bool x64_minst_preserves_flags(const MInst *ins) {
    switch ((unsigned)ins->op) {
        case MI_NOP: case MI_COPY:
        case MI_X64_MOV_RR: case MI_X64_MOVSX: case MI_X64_MOVZX:
        case MI_X64_MOV_RM: case MI_X64_MOV_RM_IDX:
        case MI_X64_MOV_MR: case MI_X64_MOV_MR_IDX:
        case MI_X64_MOVBE_RM: case MI_X64_MOVBE_RM_IDX:
        case MI_X64_MOVBE_MR: case MI_X64_MOVBE_MR_IDX:
        case MI_X64_MOV_MI: case MI_X64_MOV_MI_IDX:
        case MI_X64_LEA: case MI_X64_LEA_IDX: case MI_X64_SYM_ADDR:
        case MI_X64_SETCC: case MI_X64_CMOVCC:
        case MI_X64_BSWAP: case MI_X64_NOT:
        case MI_X64_MULX: case MI_X64_SHLX: case MI_X64_SHRX:
        case MI_X64_SARX: case MI_X64_RORX:
        case MI_X64_MOVX_RR: case MI_X64_MOVX_RI:
        case MI_X64_MOVX_RM: case MI_X64_MOVX_RM_IDX:
        case MI_X64_MOVX_MR: case MI_X64_MOVX_MR_IDX:
        case MI_X64_MOV_G2X: case MI_X64_MOV_X2G:
        case MI_X64_ANDPS: case MI_X64_XORPS:
        case MI_X64_ADDSS: case MI_X64_ADDSD: case MI_X64_SUBSS: case MI_X64_SUBSD:
        case MI_X64_MULSS: case MI_X64_MULSD: case MI_X64_DIVSS: case MI_X64_DIVSD:
        case MI_X64_SQRTSS: case MI_X64_SQRTSD:
        case MI_X64_ROUNDSS: case MI_X64_ROUNDSD:
        case MI_X64_CVTSS2SD: case MI_X64_CVTSD2SS:
        case MI_X64_CVTSI2SS: case MI_X64_CVTSI2SD:
        case MI_X64_CVTTSS2SI: case MI_X64_CVTTSD2SI:
        case MI_X64_PADDB: case MI_X64_PADDW: case MI_X64_PADDD: case MI_X64_PADDQ:
        case MI_X64_PSUBB: case MI_X64_PSUBW: case MI_X64_PSUBD: case MI_X64_PSUBQ:
        case MI_X64_PSUBUSB: case MI_X64_PSUBUSW:
        case MI_X64_PMULLW: case MI_X64_PMULHW: case MI_X64_PMULHUW: case MI_X64_PMADDWD:
        case MI_X64_VPMULLD: case MI_X64_VPMULLQ:
        case MI_X64_VPBROADCAST: case MI_X64_VPOPCNT:
        case MI_X64_VFMADD213: case MI_X64_VFMADD213_RM: case MI_X64_VFMADD213_RM_IDX:
        case MI_X64_VPSLLV: case MI_X64_VPSRLV: case MI_X64_VPSRAV:
        case MI_X64_PAND: case MI_X64_POR: case MI_X64_PXOR: case MI_X64_PANDN:
        case MI_X64_ADDPS: case MI_X64_ADDPD: case MI_X64_SUBPS: case MI_X64_SUBPD:
        case MI_X64_MULPS: case MI_X64_MULPD: case MI_X64_DIVPS: case MI_X64_DIVPD:
        case MI_X64_PCMPEQB: case MI_X64_PCMPEQW: case MI_X64_PCMPEQD: case MI_X64_PCMPEQQ:
        case MI_X64_PCMPGTB: case MI_X64_PCMPGTW: case MI_X64_PCMPGTD: case MI_X64_PCMPGTQ:
        case MI_X64_CMPPS: case MI_X64_CMPPD: case MI_X64_VPCMP_MASK:
        case MI_X64_PSHUFD: case MI_X64_SHUFPS: case MI_X64_UNPCKLPS: case MI_X64_UNPCKHPS:
        case MI_X64_VPSHUFLW: case MI_X64_VPSHUFHW:
        case MI_X64_VPMOVX: case MI_X64_VPMOV_TRUNC:
        case MI_X64_PACKSSWB: case MI_X64_PACKSSDW:
        case MI_X64_VPERM2I128: case MI_X64_VPERMQ: case MI_X64_VSHUFI64X2:
        case MI_X64_PUNPCKLBW: case MI_X64_PUNPCKLWD: case MI_X64_PUNPCKHWD:
        case MI_X64_PUNPCKLDQ: case MI_X64_PUNPCKLQDQ: case MI_X64_PUNPCKHQDQ:
        case MI_X64_CVTDQ2PS: case MI_X64_CVTTPS2DQ:
        case MI_X64_PMAXUB: case MI_X64_PMINUB:
        case MI_X64_PMAXUW: case MI_X64_PMINUW:
        case MI_X64_PMAXUD: case MI_X64_PMINUD:
        case MI_X64_PMINSB: case MI_X64_PMAXSB:
        case MI_X64_PMINSW: case MI_X64_PMAXSW:
        case MI_X64_PMINSD: case MI_X64_PMAXSD:
        case MI_X64_MINPS:  case MI_X64_MAXPS:
        case MI_X64_MINPD:  case MI_X64_MAXPD:
        case MI_X64_PBLENDVB:
        case MI_X64_VEXTRACTI128: case MI_X64_VINSERTI128:
        case MI_X64_VPINSR: case MI_X64_VPBLENDD:
        case MI_X64_PSLLW_I: case MI_X64_PSLLD_I: case MI_X64_PSLLQ_I:
        case MI_X64_PSRLW_I: case MI_X64_PSRLD_I: case MI_X64_PSRLQ_I:
        case MI_X64_PSRAW_I: case MI_X64_PSRAD_I:
            return true;
        case MI_FRAME_ADDR: case MI_LOAD_SLOT: case MI_STORE_SLOT:
            return ins->op_count < 3u ||
                   (ins->ops[2].kind == MOP_IMM &&
                    ins->ops[2].u.imm >= -1048576 && ins->ops[2].u.imm <= 1048576);
        case MI_LOAD_INARG: case MI_STORE_OUTARG:
            return ins->op_count < 2u ||
                   (ins->ops[1].kind == MOP_IMM &&
                    ins->ops[1].u.imm >= -1048576 && ins->ops[1].u.imm <= 1048576);
        case MI_X64_MOV_RI:
            return ins->aux_id == 0u && ins->ops[1].u.imm != 0;
        case MI_X64_FP_RM: case MI_X64_FP_RM_IDX:
            return ins->aux_id != (uint32_t)MI_X64_UCOMISS &&
                   ins->aux_id != (uint32_t)MI_X64_UCOMISD;
        default:
            return false;
    }
}

static bool x64_mblk_range_preserves_flags(const MBlock *mb, uint32_t m0, uint32_t m1) {
    for (uint32_t k = m0; k < m1; ++k) {
        if (!x64_minst_preserves_flags(&mb->insts.data[k])) return false;
    }
    return true;
}

static bool x64_minst_preserves_cf(const MInst *ins) {
    return x64_minst_preserves_flags(ins);
}

/* =========================================================================
 * Instruction Selection for Every LIR Opcode (Exhaustive Switch)
 * ========================================================================= */

static bool isel_inst(X64ISelCtx *c, PirInstId iid, PirBlockId cur_pir_blk) {
    if (c->inst_fused[iid]) return true;
    const PirInst *inst = &c->fn->insts.data[iid];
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
                emit_imm_fp(c, dst0, op->u.imm_float.bits, pir_type_vreg_bytes(inst->ty), loc);
            } else {
                MVReg s = mat_op(c, op, loc);
                emit_copy(c, dst0, s, pir_type_vreg_bytes(inst->ty), loc);
            }
            return true;
        }

        case PIR_OP_COPY: {
            MVReg s = mat_op(c, &inst->operands[0], loc);
            emit_copy(c, dst0, s, pir_type_vreg_bytes(inst->ty), loc);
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
                PirScalarType el = pir_vec_elem_scalar(vt);
                uint8_t vb = (uint8_t)(pir_vec_bits(vt) / 8u);
                if ((inst->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) == 0u) {
                    if (inst->op == PIR_OP_SUB) {
                        PirOperand us_a, us_b;
                        if (try_match_x64_vec_usub_sat_sub(c->fn, c->val_uses, c->inst_fused, NULL, true,
                                                           cur_pir_blk, inst, &us_a, &us_b, NULL, NULL)) {
                            MVReg ra = mat_op(c, &us_a, loc);
                            MVReg rb = mat_op(c, &us_b, loc);
                            MOpcode uop = (el == PIR_SCALAR_I8) ? MI_X64_PSUBUSB : MI_X64_PSUBUSW;
                            emit_vex_bin(c, uop, vb, dst0, ra, rb, loc);
                            return true;
                        }
                    } else if (inst->op == PIR_OP_ADD) {
                        X64PmaddPairMatch pm;
                        if (try_match_x64_pmaddwd_pair(c->fn, c->val_uses, c->inst_fused, NULL, true,
                                                       cur_pir_blk, inst, &pm, NULL, NULL)) {
                            PirVecType nvt = (vt == PIR_VEC_V4I32) ? PIR_VEC_V4I16 : PIR_VEC_V8I16;
                            MVReg ra0 = mat_op(c, &pm.a0, loc);
                            MVReg rb0 = x64_mat_wmul_b(c, &pm.b0, pm.b0_splat, nvt, loc);
                            MVReg ra1 = mat_op(c, &pm.a1, loc);
                            MVReg rb1 = x64_mat_wmul_b(c, &pm.b1, pm.b1_splat, nvt, loc);
                            MVReg tP  = pm.has_acc ? new_fp(c, vb) : dst0;
                            if (vt == PIR_VEC_V4I32) {
                                MVReg tA = new_fp(c, 16u);
                                MVReg tB = new_fp(c, 16u);
                                emit_vex_bin(c, MI_X64_PUNPCKLWD, 16u, tA, ra0, ra1, loc);
                                emit_vex_bin(c, MI_X64_PUNPCKLWD, 16u, tB, rb0, rb1, loc);
                                emit_vex_bin(c, MI_X64_PMADDWD, 16u, tP, tA, tB, loc);
                            } else {
                                MVReg loA = new_fp(c, 16u), hiA = new_fp(c, 16u), fullA = new_fp(c, 32u);
                                MVReg loB = new_fp(c, 16u), hiB = new_fp(c, 16u), fullB = new_fp(c, 32u);
                                emit_vex_bin(c, MI_X64_PUNPCKLWD, 16u, loA, ra0, ra1, loc);
                                emit_vex_bin(c, MI_X64_PUNPCKHWD, 16u, hiA, ra0, ra1, loc);
                                MInst pA = minst_make_3(MI_X64_VPERM2I128, 32u, loc,
                                                        mop_vreg_def(fullA), mop_vreg_use(loA), mop_vreg_use(hiA));
                                pA.aux_width = 0x20u;
                                emit(c, pA);
                                emit_vex_bin(c, MI_X64_PUNPCKLWD, 16u, loB, rb0, rb1, loc);
                                emit_vex_bin(c, MI_X64_PUNPCKHWD, 16u, hiB, rb0, rb1, loc);
                                MInst pB = minst_make_3(MI_X64_VPERM2I128, 32u, loc,
                                                        mop_vreg_def(fullB), mop_vreg_use(loB), mop_vreg_use(hiB));
                                pB.aux_width = 0x20u;
                                emit(c, pB);
                                emit_vex_bin(c, MI_X64_PMADDWD, 32u, tP, fullA, fullB, loc);
                            }
                            if (pm.has_acc) {
                                MVReg racc = mat_op(c, &pm.acc, loc);
                                emit_vex_bin(c, MI_X64_PADDD, vb, dst0, racc, tP, loc);
                            }
                            return true;
                        }
                        X64PmaddHaddMatch hm;
                        if (try_match_x64_pmaddwd_hadd(c->fn, c->val_uses, c->inst_fused, NULL, true,
                                                       cur_pir_blk, inst, &hm, NULL, NULL)) {
                            PirVecType nvt = (vt == PIR_VEC_V4I32) ? PIR_VEC_V4I16 : PIR_VEC_V8I16;
                            MVReg ra0 = mat_op(c, &hm.a0, loc);
                            MVReg rb0 = x64_mat_wmul_b(c, &hm.b0, hm.b0_splat, nvt, loc);
                            if (hm.is_two_vec) {
                                MVReg ra1 = mat_op(c, &hm.a1, loc);
                                MVReg rb1 = x64_mat_wmul_b(c, &hm.b1, hm.b1_splat, nvt, loc);
                                if (vt == PIR_VEC_V4I32) {
                                    MVReg tA  = new_fp(c, 16u);
                                    MVReg tB  = new_fp(c, 16u);
                                    emit_vex_bin(c, MI_X64_PUNPCKLQDQ, 16u, tA, ra0, ra1, loc);
                                    emit_vex_bin(c, MI_X64_PUNPCKLQDQ, 16u, tB, rb0, rb1, loc);
                                    emit_vex_bin(c, MI_X64_PMADDWD, 16u, dst0, tA, tB, loc);
                                } else {
                                    MVReg fullA = new_fp(c, 32u);
                                    MVReg fullB = new_fp(c, 32u);
                                    MInst pA = minst_make_3(MI_X64_VPERM2I128, 32u, loc,
                                                            mop_vreg_def(fullA), mop_vreg_use(ra0), mop_vreg_use(ra1));
                                    pA.aux_width = 0x20u;
                                    emit(c, pA);
                                    MInst pB = minst_make_3(MI_X64_VPERM2I128, 32u, loc,
                                                            mop_vreg_def(fullB), mop_vreg_use(rb0), mop_vreg_use(rb1));
                                    pB.aux_width = 0x20u;
                                    emit(c, pB);
                                    emit_vex_bin(c, MI_X64_PMADDWD, 32u, dst0, fullA, fullB, loc);
                                }
                            } else {
                                MVReg t = new_fp(c, 16u);
                                emit_vex_bin(c, MI_X64_PMADDWD, 16u, t, ra0, rb0, loc);
                                MInst sh = minst_make_2(MI_X64_PSHUFD, 16u, loc,
                                                        mop_vreg_def(dst0), mop_vreg_use(t));
                                sh.aux_width = 0x50u;
                                emit(c, sh);
                            }
                            return true;
                        }
                    } else if (inst->op == PIR_OP_MUL && vt == PIR_VEC_V4I32 &&
                               !pir_x64_use_vex(c->target) && c->target->caps.max_simd_bits < 256u) {
                        X64WmulMatch wm;
                        if (try_match_x64_wmul_i16(c->fn, c->inst_fused, inst, true, &wm)) {
                            MVReg ra = mat_op(c, &wm.a, loc);
                            MVReg rb = x64_mat_wmul_b(c, &wm.b, wm.b_is_splat, PIR_VEC_V4I16, loc);
                            MVReg hi = new_fp(c, 16u);
                            emit_copy(c, dst0, ra, 16u, loc);
                            emit(c, minst_make_2(MI_X64_PMULLW, 16u, loc,
                                                 mop_vreg_defuse(dst0), mop_vreg_use(rb)));
                            emit_copy(c, hi, ra, 16u, loc);
                            emit(c, minst_make_2(wm.is_signed ? MI_X64_PMULHW : MI_X64_PMULHUW, 16u, loc,
                                                 mop_vreg_defuse(hi), mop_vreg_use(rb)));
                            emit(c, minst_make_2(MI_X64_PUNPCKLWD, 16u, loc,
                                                 mop_vreg_defuse(dst0), mop_vreg_use(hi)));
                            return true;
                        }
                    }
                }
                MVReg a = mat_op(c, &inst->operands[0], loc);
                MVReg b = mat_op(c, &inst->operands[1], loc);

                if ((inst->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) {
                    bool is_s = (inst->flags & PIR_FLAG_TRAP_S) != 0u;
                    PirOpcode ovf_op = (inst->op == PIR_OP_ADD) ? (is_s ? PIR_OP_ADD_OVF_S : PIR_OP_ADD_OVF_U)
                                     : (inst->op == PIR_OP_SUB) ? (is_s ? PIR_OP_SUB_OVF_S : PIR_OP_SUB_OVF_U)
                                                                : (is_s ? PIR_OP_MUL_OVF_S : PIR_OP_MUL_OVF_U);
                    PirType el_ty = pir_type_scalar(el);
                    uint32_t lanes = pir_vec_lanes(vt);
                    uint8_t eb = pir_type_mem_bytes(el_ty);
                    uint8_t ew = (eb == 8u) ? 8u : 4u;
                    uint32_t sa = get_vec_tmp_slot(c, 0u, vb), sb = get_vec_tmp_slot(c, 1u, vb), sd = get_vec_tmp_slot(c, 2u, vb);
                    emit_vec_store_slot(c, a, sa, vb, loc);
                    emit_vec_store_slot(c, b, sb, vb, loc);
                    MVReg ba = emit_slot_addr(c, sa, 0, loc);
                    MVReg bb = emit_slot_addr(c, sb, 0, loc);
                    MVReg bd = emit_slot_addr(c, sd, 0, loc);
                    for (uint32_t l = 0u; l < lanes; ++l) {
                        int64_t off = (int64_t)(l * eb);
                        MVReg la = new_gp(c, ew), lb = new_gp(c, ew), lr = new_gp(c, ew), ovf = new_gp(c, 4u);
                        emit(c, minst_make_3(MI_X64_MOV_RM, eb, loc,
                            mop_vreg_def(la), mop_vreg_use(ba), mop_imm(off)));
                        emit(c, minst_make_3(MI_X64_MOV_RM, eb, loc,
                            mop_vreg_def(lb), mop_vreg_use(bb), mop_imm(off)));
                        emit_scalar_ovf(c, ovf_op, el_ty, la, lb, lr, ovf, loc);
                        emit(c, minst_make_2(MI_X64_TEST_RR, 4u, loc, mop_vreg_use(ovf), mop_vreg_use(ovf)));
                        emit_cond_trap(c, MCOND_NE, loc);
                        emit(c, minst_make_3(MI_X64_MOV_MR, eb, loc,
                            mop_vreg_use(lr), mop_vreg_use(bd), mop_imm(off)));
                    }
                    emit_vec_load_slot(c, dst0, sd, vb, loc);
                    return true;
                }

                if (inst->op == PIR_OP_ADD || inst->op == PIR_OP_SUB) {
                    MOpcode mop = (inst->op == PIR_OP_ADD)
                        ? ((el == PIR_SCALAR_I8) ? MI_X64_PADDB
                           : (el == PIR_SCALAR_I16) ? MI_X64_PADDW
                           : (el == PIR_SCALAR_I32) ? MI_X64_PADDD : MI_X64_PADDQ)
                        : ((el == PIR_SCALAR_I8) ? MI_X64_PSUBB
                           : (el == PIR_SCALAR_I16) ? MI_X64_PSUBW
                           : (el == PIR_SCALAR_I32) ? MI_X64_PSUBD : MI_X64_PSUBQ);
                    int8_t fop = c->memop_fold_op[iid];
                    if (fop == 0 || fop == 1) {
                        const PirInst *li = &c->fn->insts.data[c->fn->values.data[inst->operands[fop].u.val].def_inst];
                        MVReg lhs = mat_op(c, &inst->operands[1 - fop], loc);
                        X64Addr addr;
                        match_mem_addr(c, &li->operands[0], &addr, loc);
                        emit_vex_fp_mem_op(c, mop, vb, dst0, lhs, &addr, loc);
                        return true;
                    }
                    if (!pir_x64_use_vex(c->target) && vb < 32u && inst->op == PIR_OP_ADD &&
                        should_commute_2addr(c, &inst->operands[0], &inst->operands[1], cur_pir_blk)) {
                        MVReg tmp = a; a = b; b = tmp;
                    }
                    emit_vex_bin(c, mop, vb, dst0, a, b, loc);
                    return true;
                }
                if (el == PIR_SCALAR_I16) {
                    if (!pir_x64_use_vex(c->target) && vb < 32u &&
                        should_commute_2addr(c, &inst->operands[0], &inst->operands[1], cur_pir_blk)) {
                        MVReg tmp = a; a = b; b = tmp;
                    }
                    emit_vex_bin(c, MI_X64_PMULLW, vb, dst0, a, b, loc);
                    return true;
                }
                if (el == PIR_SCALAR_I32 && (vb == 32u || vb == 64u ||
                    (vb == 16u && c->target->caps.max_simd_bits >= 256u))) {
                    emit_vex_bin(c, MI_X64_VPMULLD, vb, dst0, a, b, loc);
                    return true;
                }
                if (el == PIR_SCALAR_I64 &&
                    (vb == 64u || ((vb == 16u || vb == 32u) && c->target->caps.has_avx512_vl))) {
                    emit_vex_bin(c, MI_X64_VPMULLQ, vb, dst0, a, b, loc);
                    return true;
                }
                if (vt == PIR_VEC_V4I32) {
                    /* Native baseline SSE2 mul.v4i32 via pmuludq (6 insns, zero stack spill):
                     *   even  = pmuludq(a, b)               -> [a0*b0, hi, a2*b2, hi]
                     *   a_odd = pshufd(a, 0xF5), b_odd = pshufd(b, 0xF5)
                     *   a_odd = pmuludq(a_odd, b_odd)       -> [a1*b1, hi, a3*b3, hi]
                     *   dst0  = punpckldq(pshufd(even, 0x08), pshufd(a_odd, 0x08)) */
                    MVReg even  = new_fp(c, 16u);
                    MVReg a_odd = new_fp(c, 16u);
                    MVReg b_odd = new_fp(c, 16u);
                    emit_copy(c, even, a, 16u, loc);
                    emit(c, minst_make_2(MI_VEC_MUL, 16u, loc, mop_vreg_defuse(even), mop_vreg_use(b)));
                    MInst sa_i = minst_make_2(MI_X64_PSHUFD, 16u, loc, mop_vreg_def(a_odd), mop_vreg_use(a));
                    sa_i.aux_width = 0xF5u;
                    emit(c, sa_i);
                    MInst sb_i = minst_make_2(MI_X64_PSHUFD, 16u, loc, mop_vreg_def(b_odd), mop_vreg_use(b));
                    sb_i.aux_width = 0xF5u;
                    emit(c, sb_i);
                    emit(c, minst_make_2(MI_VEC_MUL, 16u, loc, mop_vreg_defuse(a_odd), mop_vreg_use(b_odd)));
                    MInst pe = minst_make_2(MI_X64_PSHUFD, 16u, loc, mop_vreg_def(dst0), mop_vreg_use(even));
                    pe.aux_width = 0x08u;
                    emit(c, pe);
                    MVReg po = new_fp(c, 16u);
                    MInst po_i = minst_make_2(MI_X64_PSHUFD, 16u, loc, mop_vreg_def(po), mop_vreg_use(a_odd));
                    po_i.aux_width = 0x08u;
                    emit(c, po_i);
                    emit(c, minst_make_2(MI_X64_PUNPCKLDQ, 16u, loc, mop_vreg_defuse(dst0), mop_vreg_use(po)));
                    return true;
                }
                if (vt == PIR_VEC_V2I32) {
                    MVReg a_odd = new_fp(c, 16u);
                    MVReg b_odd = new_fp(c, 16u);
                    MInst sa_i = minst_make_2(MI_X64_PSHUFD, 16u, loc, mop_vreg_def(a_odd), mop_vreg_use(a));
                    sa_i.aux_width = 0x01u;
                    emit(c, sa_i);
                    MInst sb_i = minst_make_2(MI_X64_PSHUFD, 16u, loc, mop_vreg_def(b_odd), mop_vreg_use(b));
                    sb_i.aux_width = 0x01u;
                    emit(c, sb_i);
                    emit(c, minst_make_2(MI_VEC_MUL, 16u, loc, mop_vreg_defuse(a_odd), mop_vreg_use(b_odd)));
                    emit_copy(c, dst0, a, 16u, loc);
                    emit(c, minst_make_2(MI_VEC_MUL, 16u, loc, mop_vreg_defuse(dst0), mop_vreg_use(b)));
                    emit(c, minst_make_2(MI_X64_PUNPCKLDQ, 16u, loc, mop_vreg_defuse(dst0), mop_vreg_use(a_odd)));
                    return true;
                }
                /* Lane-wise vector integer mul (i8, i64) under baseline SSE2 */
                uint32_t lanes = pir_vec_lanes(vt);
                uint8_t eb = pir_type_mem_bytes(pir_type_scalar(el));
                uint8_t ew = (eb == 8u) ? 8u : 4u;
                uint32_t sa = get_vec_tmp_slot(c, 0u, vb), sb = get_vec_tmp_slot(c, 1u, vb), sd = get_vec_tmp_slot(c, 2u, vb);
                emit_vec_store_slot(c, a, sa, vb, loc);
                emit_vec_store_slot(c, b, sb, vb, loc);
                MVReg ba = emit_slot_addr(c, sa, 0, loc);
                MVReg bb = emit_slot_addr(c, sb, 0, loc);
                MVReg bd = emit_slot_addr(c, sd, 0, loc);
                for (uint32_t l = 0u; l < lanes; ++l) {
                    int64_t off = (int64_t)(l * eb);
                    MVReg la = new_gp(c, ew), lb = new_gp(c, ew);
                    emit(c, minst_make_3(MI_X64_MOV_RM, eb, loc,
                        mop_vreg_def(la), mop_vreg_use(ba), mop_imm(off)));
                    emit(c, minst_make_3(MI_X64_MOV_RM, eb, loc,
                        mop_vreg_def(lb), mop_vreg_use(bb), mop_imm(off)));
                    emit(c, minst_make_2(MI_X64_IMUL_RR, ew, loc, mop_vreg_defuse(la), mop_vreg_use(lb)));
                    emit(c, minst_make_3(MI_X64_MOV_MR, eb, loc,
                        mop_vreg_use(la), mop_vreg_use(bd), mop_imm(off)));
                }
                emit_vec_load_slot(c, dst0, sd, vb, loc);
                return true;
            }

            /* Scalar add/sub/mul */
            if ((inst->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) {
                MVReg a = mat_op(c, &inst->operands[0], loc);
                MVReg b = mat_op(c, &inst->operands[1], loc);
                bool is_s = (inst->flags & PIR_FLAG_TRAP_S) != 0u;
                PirOpcode ovf_op = (inst->op == PIR_OP_ADD) ? (is_s ? PIR_OP_ADD_OVF_S : PIR_OP_ADD_OVF_U)
                                 : (inst->op == PIR_OP_SUB) ? (is_s ? PIR_OP_SUB_OVF_S : PIR_OP_SUB_OVF_U)
                                                            : (is_s ? PIR_OP_MUL_OVF_S : PIR_OP_MUL_OVF_U);
                MVReg ovf = new_gp(c, 4u);
                emit_scalar_ovf(c, ovf_op, inst->ty, a, b, dst0, ovf, loc);
                emit(c, minst_make_2(MI_X64_TEST_RR, 4u, loc, mop_vreg_use(ovf), mop_vreg_use(ovf)));
                emit_cond_trap(c, MCOND_NE, loc);
                return true;
            }

            uint8_t w = pir_type_vreg_bytes(inst->ty);

            /* Folded memory-operand ALU: add/sub/imul dst, [mem]. */
            int8_t fop = c->memop_fold_op[iid];
            if (fop == 0 || fop == 1) {
                const PirInst *li = &c->fn->insts.data[c->fn->values.data[inst->operands[fop].u.val].def_inst];
                MVReg lhs = mat_op(c, &inst->operands[1 - fop], loc);
                X64Addr addr;
                match_mem_addr(c, &li->operands[0], &addr, loc);
                emit_copy(c, dst0, lhs, w, loc);
                MOpcode mop = (inst->op == PIR_OP_ADD) ? MI_X64_ADD_RR
                            : (inst->op == PIR_OP_SUB) ? MI_X64_SUB_RR : MI_X64_IMUL_RR;
                emit_alu_mem_op(c, mop, w, dst0, &addr, loc);
                return true;
            }
            /* Funnel shift pattern: or(shr(lo, k), shl(hi, W - k)) -> shrd / shld. */
            if (inst->op == PIR_OP_OR) {
                PirInstId shr_id = PIR_INVALID_ID, shl_id = PIR_INVALID_ID;
                PirOperand flo, fhi;
                uint8_t fk = 0u;
                if (try_match_funnel_or(c->fn, c->val_uses, cur_pir_blk, inst,
                                        &shr_id, &shl_id, &flo, &fhi, &fk) &&
                    c->inst_fused[shr_id] && c->inst_fused[shl_id]) {
                    uint32_t bits = (w == 8u) ? 64u : 32u;
                    MVReg r_lo = mat_op(c, &flo, loc);
                    MVReg r_hi = mat_op(c, &fhi, loc);
                    bool hi_one = (fhi.kind == PIR_OPER_VAL && fhi.u.val < c->fn->values.len &&
                                   c->val_uses[fhi.u.val] == 1u);
                    bool lo_one = (flo.kind == PIR_OPER_VAL && flo.u.val < c->fn->values.len &&
                                   c->val_uses[flo.u.val] == 1u);
                    if ((hi_one && !lo_one) || should_commute_2addr(c, &flo, &fhi, cur_pir_blk)) {
                        emit_copy(c, dst0, r_hi, w, loc);
                        emit(c, minst_make_3(MI_X64_SHLD_RI, w, loc,
                            mop_vreg_defuse(dst0), mop_vreg_use(r_lo),
                            mop_imm((int64_t)(bits - (uint32_t)fk))));
                    } else {
                        emit_copy(c, dst0, r_lo, w, loc);
                        emit(c, minst_make_3(MI_X64_SHRD_RI, w, loc,
                            mop_vreg_defuse(dst0), mop_vreg_use(r_hi),
                            mop_imm((int64_t)fk)));
                    }
                    return true;
                }
            }

            /* Fused add(base, zext(cmp_lt_u/gt_u or nonneg cmp_lt_s/gt_s)) -> cmp + adc dst, 0. */
            if (inst->op == PIR_OP_ADD) {
                PirInstId zext_id = PIR_INVALID_ID, cmp_id = PIR_INVALID_ID;
                PirOperand base_op;
                bool swap_cmp = false;
                if (try_match_adc_add(c, cur_pir_blk, inst, &zext_id, &cmp_id, &base_op, &swap_cmp) &&
                    c->inst_fused[zext_id] && c->inst_fused[cmp_id]) {
                    const PirInst *ci = &c->fn->insts.data[cmp_id];
                    MVReg base_r = mat_op(c, &base_op, loc);
                    uint8_t cw = pir_type_vreg_bytes(ci->ty);
                    const PirOperand *cl_op = swap_cmp ? &ci->operands[1] : &ci->operands[0];
                    const PirOperand *cr_op = swap_cmp ? &ci->operands[0] : &ci->operands[1];
                    MVReg cl_raw = mat_op(c, cl_op, loc);
                    MVReg cl = is_already_zext_subword(c, cl_op, ci->ty)
                               ? cl_raw : normalize_int(c, cl_raw, ci->ty, false, loc);
                    bool emitted_cmp = false;
                    if (cr_op->kind == PIR_OPER_IMM_INT) {
                        uint64_t raw = pir_isel_eval_imm_u64(cr_op);
                        if (cw == 8u || (ci->ty.kind == PIR_TYPE_SCALAR && ci->ty.u.scalar == PIR_SCALAR_I32)) {
                            if (fits_simm32(raw, cw)) {
                                emit_copy(c, dst0, base_r, w, loc);
                                emit(c, minst_make_2(MI_X64_CMP_RI, cw, loc,
                                    mop_vreg_use(cl), mop_imm(sign_ext_imm(raw, cw))));
                                emitted_cmp = true;
                            }
                        } else if (ci->ty.kind == PIR_TYPE_SCALAR &&
                                   (ci->ty.u.scalar == PIR_SCALAR_I8 || ci->ty.u.scalar == PIR_SCALAR_I16)) {
                            int64_t norm = (ci->ty.u.scalar == PIR_SCALAR_I8)
                                           ? (int64_t)(uint8_t)raw : (int64_t)(uint16_t)raw;
                            emit_copy(c, dst0, base_r, w, loc);
                            emit(c, minst_make_2(MI_X64_CMP_RI, 4u, loc, mop_vreg_use(cl), mop_imm(norm)));
                            emitted_cmp = true;
                        }
                    }
                    if (!emitted_cmp) {
                        MVReg cr_raw = mat_op(c, cr_op, loc);
                        MVReg cr = is_already_zext_subword(c, cr_op, ci->ty)
                                   ? cr_raw : normalize_int(c, cr_raw, ci->ty, false, loc);
                        emit_copy(c, dst0, base_r, w, loc);
                        emit(c, minst_make_2(MI_X64_CMP_RR, cw, loc, mop_vreg_use(cl), mop_vreg_use(cr)));
                    }
                    emit(c, minst_make_2(MI_X64_ADC_RI, w, loc, mop_vreg_defuse(dst0), mop_imm(0)));
                    return true;
                }
            }

            /* add(xor(x, -1), 1) -> neg dst (when xor was fused). */
            if (inst->op == PIR_OP_ADD) {
                PirInstId xor_id = PIR_INVALID_ID;
                PirOperand neg_x;
                if (try_match_add_not1_neg(c->fn, cur_pir_blk, inst, &xor_id, &neg_x) &&
                    c->inst_fused[xor_id]) {
                    MVReg xr = mat_op(c, &neg_x, loc);
                    emit_copy(c, dst0, xr, w, loc);
                    emit(c, minst_make_1(MI_X64_NEG, w, loc, mop_vreg_defuse(dst0)));
                    return true;
                }
            }

            /* sub(0, x) -> neg dst */
            if (inst->op == PIR_OP_SUB && inst->operands[0].kind == PIR_OPER_IMM_INT &&
                pir_isel_eval_imm_u64(&inst->operands[0]) == 0u &&
                inst->operands[1].kind != PIR_OPER_IMM_INT) {
                MVReg b = mat_op(c, &inst->operands[1], loc);
                emit_copy(c, dst0, b, w, loc);
                emit(c, minst_make_1(MI_X64_NEG, w, loc, mop_vreg_defuse(dst0)));
                return true;
            }

            const PirOperand *op0 = &inst->operands[0];
            const PirOperand *op1 = &inst->operands[1];
            if ((inst->op == PIR_OP_ADD || inst->op == PIR_OP_MUL) &&
                op0->kind == PIR_OPER_IMM_INT && op1->kind != PIR_OPER_IMM_INT) {
                const PirOperand *tmp = op0; op0 = op1; op1 = tmp;
            }

            MVReg a = mat_op(c, op0, loc);

            if (op1->kind == PIR_OPER_IMM_INT) {
                uint64_t imm = pir_isel_eval_imm_u64(op1);
                if (fits_simm32(imm, w)) {
                    int64_t simm = sign_ext_imm(imm, w);
                    if (inst->op == PIR_OP_MUL) {
                        /* Fast 1-cycle LEA for small multipliers 3, 5, 9! */
                        if (simm == 3 || simm == 5 || simm == 9) {
                            uint8_t sh = (simm == 3) ? 1u : (simm == 5) ? 2u : 3u;
                            MInst lea = minst_make_4(MI_X64_LEA_IDX, w, loc,
                                mop_vreg_def(dst0), mop_vreg_use(a), mop_vreg_use(a), mop_imm(0));
                            lea.aux_width = sh;
                            emit(c, lea);
                            return true;
                        }
                        emit(c, minst_make_3(MI_X64_IMUL_RRI, w, loc,
                            mop_vreg_def(dst0), mop_vreg_use(a), mop_imm(simm)));
                        return true;
                    }
                    if (inst->op == PIR_OP_ADD) {
                        if (simm == 0) {
                            /* Sound 32-bit zero-extension when w == 4u */
                            emit(c, minst_make_2(w == 4u ? MI_X64_MOV_RR : MI_COPY, w, loc,
                                mop_vreg_def(dst0), mop_vreg_use(a)));
                            return true;
                        }
                        /* 3-address non-destructive lea dst, [a + imm] (32-bit & 64-bit!) */
                        emit(c, minst_make_3(MI_X64_LEA, w, loc,
                            mop_vreg_def(dst0), mop_vreg_use(a), mop_imm(simm)));
                        return true;
                    }
                    if (inst->op == PIR_OP_SUB && simm != INT32_MIN) {
                        if (simm == 0) {
                            emit(c, minst_make_2(w == 4u ? MI_X64_MOV_RR : MI_COPY, w, loc,
                                mop_vreg_def(dst0), mop_vreg_use(a)));
                            return true;
                        }
                        emit(c, minst_make_3(MI_X64_LEA, w, loc,
                            mop_vreg_def(dst0), mop_vreg_use(a), mop_imm(-simm)));
                        return true;
                    }
                    emit_copy(c, dst0, a, w, loc);
                    emit(c, minst_make_2(inst->op == PIR_OP_ADD ? MI_X64_ADD_RI : MI_X64_SUB_RI, w, loc,
                        mop_vreg_defuse(dst0), mop_imm(simm)));
                    return true;
                }
            }

            MVReg b = mat_op(c, op1, loc);
            if (inst->op == PIR_OP_ADD) {
                /* 3-address non-destructive lea dst, [a + b] (32-bit & 64-bit!) */
                MInst lea = minst_make_4(MI_X64_LEA_IDX, w, loc,
                    mop_vreg_def(dst0), mop_vreg_use(a), mop_vreg_use(b), mop_imm(0));
                lea.aux_width = 0u;
                emit(c, lea);
                return true;
            }
            if (inst->op == PIR_OP_MUL && should_commute_2addr(c, op0, op1, cur_pir_blk)) {
                MVReg tmp = a; a = b; b = tmp;
            }
            emit_copy(c, dst0, a, w, loc);
            MOpcode mop = (inst->op == PIR_OP_SUB) ? MI_X64_SUB_RR : MI_X64_IMUL_RR;
            emit(c, minst_make_2(mop, w, loc, mop_vreg_defuse(dst0), mop_vreg_use(b)));
            return true;
        }

        case PIR_OP_DIV_S: case PIR_OP_DIV_U:
        case PIR_OP_REM_S: case PIR_OP_REM_U: {
            if (inst->ty.kind == PIR_TYPE_VECTOR) {
                PirVecType vt = inst->ty.u.vec;
                PirScalarType el = pir_vec_elem_scalar(vt);
                PirType el_ty = pir_type_scalar(el);
                uint32_t lanes = pir_vec_lanes(vt);
                uint8_t eb = pir_type_mem_bytes(el_ty);
                uint8_t ew = (eb == 8u) ? 8u : 4u;
                uint8_t vb = (uint8_t)(pir_vec_bits(vt) / 8u);
                bool is_s = (inst->op == PIR_OP_DIV_S || inst->op == PIR_OP_REM_S);
                MVReg va = mat_op(c, &inst->operands[0], loc);
                MVReg vb_r = mat_op(c, &inst->operands[1], loc);
                uint32_t sa = get_vec_tmp_slot(c, 0u, vb), sb = get_vec_tmp_slot(c, 1u, vb), sd = get_vec_tmp_slot(c, 2u, vb);
                emit_vec_store_slot(c, va, sa, vb, loc);
                emit_vec_store_slot(c, vb_r, sb, vb, loc);
                MVReg ba = emit_slot_addr(c, sa, 0, loc);
                MVReg bb = emit_slot_addr(c, sb, 0, loc);
                MVReg bd = emit_slot_addr(c, sd, 0, loc);
                for (uint32_t l = 0u; l < lanes; ++l) {
                    int64_t off = (int64_t)(l * eb);
                    MVReg la = new_gp(c, ew), lb = new_gp(c, ew), lr = new_gp(c, ew);
                    MInst lda = minst_make(MI_X64_MOV_RM, eb, loc);
                    lda.is_signed = is_s; lda.op_count = 3u;
                    lda.ops[0] = mop_vreg_def(la); lda.ops[1] = mop_vreg_use(ba); lda.ops[2] = mop_imm(off);
                    emit(c, lda);
                    MInst ldb = minst_make(MI_X64_MOV_RM, eb, loc);
                    ldb.is_signed = is_s; ldb.op_count = 3u;
                    ldb.ops[0] = mop_vreg_def(lb); ldb.ops[1] = mop_vreg_use(bb); ldb.ops[2] = mop_imm(off);
                    emit(c, ldb);

                    emit_scalar_div_rem_regs(c, inst->op, el_ty, inst->flags, la, lb, lr, false, loc);

                    emit(c, minst_make_3(MI_X64_MOV_MR, eb, loc,
                        mop_vreg_use(lr), mop_vreg_use(bd), mop_imm(off)));
                }
                emit_vec_load_slot(c, dst0, sd, vb, loc);
                return true;
            }
            emit_scalar_div_rem(c, inst, dst0, loc);
            return true;
        }

        case PIR_OP_ADD_OVF_S: case PIR_OP_ADD_OVF_U:
        case PIR_OP_SUB_OVF_S: case PIR_OP_SUB_OVF_U:
        case PIR_OP_MUL_OVF_S: case PIR_OP_MUL_OVF_U: {
            (void)emit_scalar_ovf_core(c, inst->op, inst->ty,
                &inst->operands[0], &inst->operands[1], dst0, dst1, loc, true);
            return true;
        }

        case PIR_OP_MUL_WIDE_U:
        case PIR_OP_MUL_WIDE_S: {
            bool is_s = (inst->op == PIR_OP_MUL_WIDE_S);
            uint32_t bits = pir_scalar_bits(inst->ty.u.scalar, 8u);
            uint8_t w = pir_type_vreg_bytes(inst->ty);
            MVReg a = mat_op(c, &inst->operands[0], loc);
            MVReg b = mat_op(c, &inst->operands[1], loc);
            if (!is_s && c->target->caps.has_bmi2 && (bits == 32u || bits == 64u)) {
                /* BMI2 flagless unsigned wide multiply: mulx dst_hi, dst_lo, b (implicit rdx = a). */
                emit(c, minst_make_2(MI_COPY, w, loc, mop_preg_def(X64_RDX), mop_vreg_use(a)));
                emit(c, minst_make_4(MI_X64_MULX, w, loc,
                    mop_vreg_def(dst1), mop_vreg_def(dst0), mop_vreg_use(b), mop_preg_use(X64_RDX)));
                return true;
            }
            emit(c, minst_make_2(MI_COPY, w, loc, mop_preg_def(X64_RAX), mop_vreg_use(a)));
            emit(c, minst_make_3(is_s ? MI_X64_IMUL_1 : MI_X64_MUL_1, w, loc,
                mop_vreg_use(b), mop_preg_defuse(X64_RAX), mop_preg_def(X64_RDX)));
            emit(c, minst_make_2(MI_COPY, w, loc, mop_vreg_def(dst0), mop_preg_use(X64_RAX)));
            emit(c, minst_make_2(MI_COPY, w, loc, mop_vreg_def(dst1), mop_preg_use(X64_RDX)));
            return true;
        }

        case PIR_OP_ADD_CARRY:
        case PIR_OP_SUB_BORROW: {
            bool is_add = (inst->op == PIR_OP_ADD_CARRY);
            uint32_t bits = pir_scalar_bits(inst->ty.u.scalar, 8u);
            if (bits < 32u) {
                MVReg a = mat_op(c, &inst->operands[0], loc);
                MVReg b = mat_op(c, &inst->operands[1], loc);
                MVReg cin_raw = mat_op(c, &inst->operands[2], loc);
                MVReg cin = new_gp(c, 4u);
                emit_copy(c, cin, cin_raw, 4u, loc);
                emit(c, minst_make_2(MI_X64_AND_RI, 4u, loc, mop_vreg_defuse(cin), mop_imm(1)));
                MVReg na = normalize_int(c, a, inst->ty, false, loc);
                MVReg nb = normalize_int(c, b, inst->ty, false, loc);
                MVReg t = new_gp(c, 4u);
                emit_copy(c, t, na, 4u, loc);
                emit(c, minst_make_2(is_add ? MI_X64_ADD_RR : MI_X64_SUB_RR, 4u, loc,
                    mop_vreg_defuse(t), mop_vreg_use(nb)));
                emit(c, minst_make_2(is_add ? MI_X64_ADD_RR : MI_X64_SUB_RR, 4u, loc,
                    mop_vreg_defuse(t), mop_vreg_use(cin)));
                emit_copy(c, dst0, t, 4u, loc);
                emit_copy(c, dst1, t, 4u, loc);
                emit(c, minst_make_2(MI_X64_SHR_RI, 4u, loc,
                    mop_vreg_defuse(dst1), mop_imm(is_add ? (int64_t)bits : 31)));
                c->live_carry_val = PIR_INVALID_ID;
                return true;
            }

            /* Collect fused carry/borrow chain [0..chain_len-1] and pre-materialize all
             * operands + destination copies BEFORE the first flag-setting ADD/SUB so that
             * zero-idiom `xor` can NEVER run between chained `add/sub` and `adc/sbb`. */
            PirInstId chain[16];
            uint32_t chain_len = 0u;
            chain[chain_len++] = iid;
            while (chain_len < 16u && c->carry_chain_next[chain[chain_len - 1u]] != PIR_INVALID_ID) {
                chain[chain_len] = c->carry_chain_next[chain[chain_len - 1u]];
                chain_len++;
            }

            uint8_t  cw[16];
            MVReg    cdst0[16], cdst1[16], cb_vreg[16];
            bool     cb_is_imm[16];
            int64_t  cb_imm[16];

            uint64_t cin0_const = 0u;
            bool cin0_is_zero = eval_const_int_op(c->fn, &inst->operands[2], &cin0_const) &&
                                (cin0_const & 1u) == 0u;
            bool cin0_live_cf = (!cin0_is_zero &&
                                 c->live_carry_val != PIR_INVALID_ID &&
                                 inst->operands[2].kind == PIR_OPER_VAL &&
                                 inst->operands[2].u.val == c->live_carry_val);

            uint32_t m_pre = cur_blk(c)->insts.len;
            for (uint32_t ci_idx = 0u; ci_idx < chain_len; ++ci_idx) {
                const PirInst *ci = &c->fn->insts.data[chain[ci_idx]];
                uint8_t w_i = pir_type_vreg_bytes(ci->ty);
                cw[ci_idx]    = w_i;
                cdst0[ci_idx] = (ci->results[0] != PIR_INVALID_ID) ? c->val_vreg[ci->results[0]] : MVREG_NONE;
                cdst1[ci_idx] = (ci->results[1] != PIR_INVALID_ID) ? c->val_vreg[ci->results[1]] : MVREG_NONE;

                PirOperand op_a = ci->operands[0];
                PirOperand op_b = ci->operands[1];
                if (is_add) {
                    uint64_t tmp_v = 0u;
                    bool b_simm = eval_const_int_op(c->fn, &op_b, &tmp_v) && fits_simm32(tmp_v, w_i);
                    bool a_simm = !b_simm && eval_const_int_op(c->fn, &op_a, &tmp_v) && fits_simm32(tmp_v, w_i);
                    if (a_simm || (!b_simm && should_commute_2addr(c, &op_a, &op_b, cur_pir_blk))) {
                        PirOperand tmp = op_a; op_a = op_b; op_b = tmp;
                    }
                }

                uint64_t b_raw = 0u;
                if (eval_const_int_op(c->fn, &op_b, &b_raw) && fits_simm32(b_raw, w_i)) {
                    cb_is_imm[ci_idx] = true;
                    cb_imm[ci_idx]    = sign_ext_imm(b_raw, w_i);
                    cb_vreg[ci_idx]   = MVREG_NONE;
                } else {
                    cb_is_imm[ci_idx] = false;
                    cb_imm[ci_idx]    = 0;
                    cb_vreg[ci_idx]   = mat_op(c, &op_b, ci->loc_idx);
                }

                MVReg a_v = mat_op(c, &op_a, ci->loc_idx);
                emit_copy(c, cdst0[ci_idx], a_v, w_i, ci->loc_idx);
            }

            if (cin0_live_cf) {
                const MBlock *mb = cur_blk(c);
                for (uint32_t k = m_pre; k < mb->insts.len; ++k) {
                    if (!x64_minst_preserves_cf(&mb->insts.data[k])) {
                        cin0_live_cf = false;
                        break;
                    }
                }
            }

            if (!cin0_is_zero && !cin0_live_cf) {
                MVReg cin_raw = mat_op(c, &inst->operands[2], loc);
                MVReg cin = new_gp(c, 4u);
                emit_copy(c, cin, cin_raw, 4u, loc);
                emit(c, minst_make_2(MI_X64_AND_RI, 4u, loc, mop_vreg_defuse(cin), mop_imm(1)));
                emit(c, minst_make_1(MI_X64_NEG, 4u, loc, mop_vreg_defuse(cin)));
            }

            PirValueId last_cout_v = PIR_INVALID_ID;
            bool last_cout_used = false;
            for (uint32_t ci_idx = 0u; ci_idx < chain_len; ++ci_idx) {
                const PirInst *ci = &c->fn->insts.data[chain[ci_idx]];
                uint8_t w_i = cw[ci_idx];
                bool use_carry = (ci_idx > 0u) || !cin0_is_zero;
                if (cb_is_imm[ci_idx]) {
                    MOpcode mop = use_carry
                        ? (is_add ? MI_X64_ADC_RI : MI_X64_SBB_RI)
                        : (is_add ? MI_X64_ADD_RI : MI_X64_SUB_RI);
                    emit(c, minst_make_2(mop, w_i, ci->loc_idx,
                        mop_vreg_defuse(cdst0[ci_idx]), mop_imm(cb_imm[ci_idx])));
                } else {
                    MOpcode mop = use_carry
                        ? (is_add ? MI_X64_ADC_RR : MI_X64_SBB_RR)
                        : (is_add ? MI_X64_ADD_RR : MI_X64_SUB_RR);
                    emit(c, minst_make_2(mop, w_i, ci->loc_idx,
                        mop_vreg_defuse(cdst0[ci_idx]), mop_vreg_use(cb_vreg[ci_idx])));
                }

                PirValueId cout_v = ci->results[1];
                bool cout_used = (cout_v != PIR_INVALID_ID && cout_v < c->fn->values.len &&
                                  c->val_uses[cout_v] > 0u);
                bool skip_setcc = !cout_used || c->carry_skip_setcc[chain[ci_idx]];
                if (!skip_setcc) {
                    emit(c, minst_make_2(MI_X64_SETCC, 4u, ci->loc_idx,
                        mop_vreg_def(cdst1[ci_idx]), mop_cond(MCOND_CC)));
                }
                last_cout_v    = cout_v;
                last_cout_used = cout_used;
            }

            c->live_carry_val = last_cout_used ? last_cout_v : PIR_INVALID_ID;
            return true;
        }

        case PIR_OP_AND: case PIR_OP_OR: case PIR_OP_XOR: {
            if (inst->ty.kind == PIR_TYPE_VECTOR) {
                uint8_t vb = (uint8_t)(pir_vec_bits(inst->ty.u.vec) / 8u);
                MOpcode mop = (inst->op == PIR_OP_AND) ? MI_X64_PAND
                            : (inst->op == PIR_OP_OR)  ? MI_X64_POR : MI_X64_PXOR;
                int8_t fop = c->memop_fold_op[iid];
                if (fop == 0 || fop == 1) {
                    const PirInst *li = &c->fn->insts.data[c->fn->values.data[inst->operands[fop].u.val].def_inst];
                    MVReg lhs = mat_op(c, &inst->operands[1 - fop], loc);
                    X64Addr addr;
                    match_mem_addr(c, &li->operands[0], &addr, loc);
                    emit_vex_fp_mem_op(c, mop, vb, dst0, lhs, &addr, loc);
                    return true;
                }
                MVReg a = mat_op(c, &inst->operands[0], loc);
                MVReg b = mat_op(c, &inst->operands[1], loc);
                if (!pir_x64_use_vex(c->target) && vb < 32u &&
                    should_commute_2addr(c, &inst->operands[0], &inst->operands[1], cur_pir_blk)) {
                    MVReg tmp = a; a = b; b = tmp;
                }
                emit_vex_bin(c, mop, vb, dst0, a, b, loc);
                return true;
            }
            uint8_t w = pir_type_vreg_bytes(inst->ty);
            int8_t fop = c->memop_fold_op[iid];
            if (fop == 0 || fop == 1) {
                const PirInst *li = &c->fn->insts.data[c->fn->values.data[inst->operands[fop].u.val].def_inst];
                MVReg lhs = mat_op(c, &inst->operands[1 - fop], loc);
                X64Addr addr;
                match_mem_addr(c, &li->operands[0], &addr, loc);
                emit_copy(c, dst0, lhs, w, loc);
                MOpcode mop = (inst->op == PIR_OP_AND) ? MI_X64_AND_RR
                            : (inst->op == PIR_OP_OR)  ? MI_X64_OR_RR : MI_X64_XOR_RR;
                emit_alu_mem_op(c, mop, w, dst0, &addr, loc);
                return true;
            }
            /* Funnel shift pattern: or(shr(lo, k), shl(hi, W - k)) -> shrd / shld. */
            if (inst->op == PIR_OP_OR) {
                PirInstId shr_id = PIR_INVALID_ID, shl_id = PIR_INVALID_ID;
                PirOperand flo, fhi;
                uint8_t fk = 0u;
                if (try_match_funnel_or(c->fn, c->val_uses, cur_pir_blk, inst,
                                        &shr_id, &shl_id, &flo, &fhi, &fk) &&
                    c->inst_fused[shr_id] && c->inst_fused[shl_id]) {
                    uint32_t bits = (w == 8u) ? 64u : 32u;
                    MVReg r_lo = mat_op(c, &flo, loc);
                    MVReg r_hi = mat_op(c, &fhi, loc);
                    bool hi_one = (fhi.kind == PIR_OPER_VAL && fhi.u.val < c->fn->values.len &&
                                   c->val_uses[fhi.u.val] == 1u);
                    bool lo_one = (flo.kind == PIR_OPER_VAL && flo.u.val < c->fn->values.len &&
                                   c->val_uses[flo.u.val] == 1u);
                    if ((hi_one && !lo_one) || should_commute_2addr(c, &flo, &fhi, cur_pir_blk)) {
                        emit_copy(c, dst0, r_hi, w, loc);
                        emit(c, minst_make_3(MI_X64_SHLD_RI, w, loc,
                            mop_vreg_defuse(dst0), mop_vreg_use(r_lo),
                            mop_imm((int64_t)(bits - (uint32_t)fk))));
                    } else {
                        emit_copy(c, dst0, r_lo, w, loc);
                        emit(c, minst_make_3(MI_X64_SHRD_RI, w, loc,
                            mop_vreg_defuse(dst0), mop_vreg_use(r_hi),
                            mop_imm((int64_t)fk)));
                    }
                    return true;
                }
            }
            /* BMI2 BZHI pattern: `x & ((1 << n) - 1)` -> `bzhi dst, x, (n & (bits - 1))`. */
            {
                const PirOperand *x_op = NULL, *n_op = NULL;
                if (try_match_bzhi(c, inst, NULL, NULL, &x_op, &n_op)) {
                    uint32_t bits = (w == 8u) ? 64u : 32u;
                    MVReg xv = mat_op(c, x_op, loc);
                    MVReg nv = mat_op(c, n_op, loc);
                    /* Ensure shift count < bits (matching PIR shl modulo semantics). */
                    bool known_lt = false;
                    PirInstId n_def = c->fn->values.data[n_op->u.val].def_inst;
                    if (n_def != PIR_INVALID_ID) {
                        const PirInst *ni = &c->fn->insts.data[n_def];
                        if (ni->op == PIR_OP_AND && ni->operand_count == 2u &&
                            ni->operands[1].kind == PIR_OPER_IMM_INT &&
                            pir_isel_eval_imm_u64(&ni->operands[1]) < bits) {
                            known_lt = true;
                        }
                    }
                    MVReg idx_r = nv;
                    if (!known_lt) {
                        idx_r = new_gp(c, w);
                        emit_copy(c, idx_r, nv, w, loc);
                        emit(c, minst_make_2(MI_X64_AND_RI, w, loc,
                            mop_vreg_defuse(idx_r), mop_imm((int64_t)(bits - 1u))));
                    }
                    emit(c, minst_make_3(MI_X64_BZHI, w, loc,
                        mop_vreg_def(dst0), mop_vreg_use(xv), mop_vreg_use(idx_r)));
                    return true;
                }
            }
            /* BMI1 BLSR / BLSI / ANDN patterns on i32/i64. */
            if (inst->op == PIR_OP_AND && c->target->caps.has_bmi1) {
                const PirOperand *bx_op = NULL, *inv_op = NULL, *oth_op = NULL;
                if (try_match_bmi1_blsr(c, inst, NULL, &bx_op)) {
                    MVReg xv = mat_op(c, bx_op, loc);
                    emit(c, minst_make_2(MI_X64_BLSR, w, loc,
                        mop_vreg_def(dst0), mop_vreg_use(xv)));
                    return true;
                }
                if (try_match_bmi1_blsi(c, inst, NULL, &bx_op)) {
                    MVReg xv = mat_op(c, bx_op, loc);
                    emit(c, minst_make_2(MI_X64_BLSI, w, loc,
                        mop_vreg_def(dst0), mop_vreg_use(xv)));
                    return true;
                }
                if (try_match_bmi1_andn(c, inst, true, NULL, &inv_op, &oth_op)) {
                    MVReg iv = mat_op(c, inv_op, loc);
                    MVReg ov = mat_op(c, oth_op, loc);
                    emit(c, minst_make_3(MI_X64_ANDN, w, loc,
                        mop_vreg_def(dst0), mop_vreg_use(iv), mop_vreg_use(ov)));
                    return true;
                }
            }
            const PirOperand *op0 = &inst->operands[0];
            const PirOperand *op1 = &inst->operands[1];
            if (op0->kind == PIR_OPER_IMM_INT && op1->kind != PIR_OPER_IMM_INT) {
                const PirOperand *tmp = op0; op0 = op1; op1 = tmp;
            }
            MVReg a = mat_op(c, op0, loc);
            if (op1->kind == PIR_OPER_IMM_INT) {
                uint64_t imm = pir_isel_eval_imm_u64(op1);
                if (inst->op == PIR_OP_AND && w >= 4u) {
                    if (imm == 0xFFu) {
                        MInst zx = minst_make_2(MI_X64_MOVZX, 4u, loc, mop_vreg_def(dst0), mop_vreg_use(a));
                        zx.aux_width = 1u;
                        emit(c, zx);
                        return true;
                    }
                    if (imm == 0xFFFFu) {
                        MInst zx = minst_make_2(MI_X64_MOVZX, 4u, loc, mop_vreg_def(dst0), mop_vreg_use(a));
                        zx.aux_width = 2u;
                        emit(c, zx);
                        return true;
                    }
                    if (w == 8u && imm == 0xFFFFFFFFULL) {
                        emit(c, minst_make_2(MI_X64_MOV_RR, 4u, loc, mop_vreg_def(dst0), mop_vreg_use(a)));
                        return true;
                    }
                }
                if (inst->op == PIR_OP_XOR) {
                    uint32_t bits = pir_scalar_bits(inst->ty.u.scalar, 8u);
                    uint64_t full = (bits == 64u) ? UINT64_MAX : ((UINT64_C(1) << bits) - 1u);
                    if ((imm & full) == full) {
                        emit_copy(c, dst0, a, w, loc);
                        emit(c, minst_make_1(MI_X64_NOT, w, loc, mop_vreg_defuse(dst0)));
                        return true;
                    }
                }
                if (fits_simm32(imm, w)) {
                    emit_copy(c, dst0, a, w, loc);
                    MOpcode mop = (inst->op == PIR_OP_AND) ? MI_X64_AND_RI
                                : (inst->op == PIR_OP_OR)  ? MI_X64_OR_RI : MI_X64_XOR_RI;
                    emit(c, minst_make_2(mop, w, loc, mop_vreg_defuse(dst0), mop_imm(sign_ext_imm(imm, w))));
                    return true;
                }
            }
            MVReg b = mat_op(c, op1, loc);
            if (should_commute_2addr(c, op0, op1, cur_pir_blk)) {
                MVReg tmp = a; a = b; b = tmp;
            }
            emit_copy(c, dst0, a, w, loc);
            MOpcode mop = (inst->op == PIR_OP_AND) ? MI_X64_AND_RR
                        : (inst->op == PIR_OP_OR)  ? MI_X64_OR_RR : MI_X64_XOR_RR;
            emit(c, minst_make_2(mop, w, loc, mop_vreg_defuse(dst0), mop_vreg_use(b)));
            return true;
        }

        case PIR_OP_SHL: case PIR_OP_SHR: case PIR_OP_SAR: {
            if (inst->ty.kind == PIR_TYPE_VECTOR) {
                PirVecType vt = inst->ty.u.vec;
                PirScalarType el = pir_vec_elem_scalar(vt);
                uint32_t lanes = pir_vec_lanes(vt);
                uint32_t ebits = pir_scalar_bits(el, 8u);
                uint8_t eb = (uint8_t)(ebits / 8u);
                uint8_t ew = (eb == 8u) ? 8u : 4u;
                uint8_t vb = (uint8_t)(pir_vec_bits(vt) / 8u);
                MVReg va = mat_op(c, &inst->operands[0], loc);

                /* Native 1-instruction immediate vector shifts (SSE2/AVX2/AVX-512):
                 * [v]psll{w,d,q} / [v]psrl{w,d,q} / [v]psra{w,d} when RHS is a constant splat. */
                if ((vb == 16u || vb == 32u || vb == 64u) &&
                    (eb == 2u || eb == 4u || (eb == 8u && inst->op != PIR_OP_SAR)) &&
                    inst->operands[1].kind == PIR_OPER_VAL) {
                    PirInstId bid = c->fn->values.data[inst->operands[1].u.val].def_inst;
                    if (bid != PIR_INVALID_ID) {
                        const PirInst *bi = &c->fn->insts.data[bid];
                        if (bi->op == PIR_OP_SPLAT && bi->operand_count == 1u &&
                            bi->operands[0].kind == PIR_OPER_IMM_INT) {
                            uint64_t raw_amt = pir_isel_eval_imm_u64(&bi->operands[0]);
                            if ((inst->flags & PIR_FLAG_TRAP) != 0u && raw_amt >= ebits) {
                                emit(c, minst_make(MI_X64_UD2, 0u, loc));
                                return true;
                            }
                            uint8_t amt = (uint8_t)(raw_amt & (uint64_t)(ebits - 1u));
                            if (amt == 0u) {
                                emit_copy(c, dst0, va, vb, loc);
                            } else {
                                MOpcode sop_i = MI_NOP;
                                if (inst->op == PIR_OP_SHL) {
                                    sop_i = (eb == 2u) ? MI_X64_PSLLW_I
                                          : (eb == 4u) ? MI_X64_PSLLD_I : MI_X64_PSLLQ_I;
                                } else if (inst->op == PIR_OP_SHR) {
                                    sop_i = (eb == 2u) ? MI_X64_PSRLW_I
                                          : (eb == 4u) ? MI_X64_PSRLD_I : MI_X64_PSRLQ_I;
                                } else {
                                    sop_i = (eb == 2u) ? MI_X64_PSRAW_I : MI_X64_PSRAD_I;
                                }
                                if (pir_x64_use_vex(c->target) || vb >= 32u) {
                                    MInst sh = minst_make_2(sop_i, vb, loc,
                                        mop_vreg_def(dst0), mop_vreg_use(va));
                                    sh.aux_width = amt;
                                    emit(c, sh);
                                } else {
                                    emit_copy(c, dst0, va, vb, loc);
                                    MInst sh = minst_make_1(sop_i, vb, loc, mop_vreg_defuse(dst0));
                                    sh.aux_width = amt;
                                    emit(c, sh);
                                }
                            }
                            return true;
                        }
                    }
                }

                MVReg vb_r = mat_op(c, &inst->operands[1], loc);

                /* Native AVX2/AVX-512 per-lane variable shifts: vpsllv{d,q}, vpsrlv{d,q}, vpsrav{d,q}.
                 * PIR shifts mask lane counts modulo elem_bits, whereas x86 vps*v saturates >= elem_bits;
                 * mask shift counts with (ebits - 1) unless known < ebits from a constant splat. */
                bool native_vshift = ((inst->flags & PIR_FLAG_TRAP) == 0u) &&
                                     (c->target->caps.max_simd_bits >= 256u) &&
                                     (vb == 16u || vb == 32u || vb == 64u) &&
                                     ((eb == 4u) ||
                                      (eb == 8u && (inst->op != PIR_OP_SAR || vb == 64u)));
                if (native_vshift) {
                    bool cnt_known_masked = false;
                    if (inst->operands[1].kind == PIR_OPER_VAL) {
                        PirInstId bid = c->fn->values.data[inst->operands[1].u.val].def_inst;
                        if (bid != PIR_INVALID_ID) {
                            const PirInst *bi = &c->fn->insts.data[bid];
                            if (bi->op == PIR_OP_SPLAT && bi->operand_count == 1u &&
                                bi->operands[0].kind == PIR_OPER_IMM_INT &&
                                pir_isel_eval_imm_u64(&bi->operands[0]) < ebits) {
                                cnt_known_masked = true;
                            }
                        }
                    }
                    MVReg cnt_v = vb_r;
                    if (!cnt_known_masked) {
                        MVReg m_sc = new_gp(c, eb);
                        emit_imm_gp(c, m_sc, (uint64_t)(ebits - 1u), eb, loc);
                        MVReg m_v = new_fp(c, vb);
                        emit_vec_splat(c, m_v, m_sc, vt, loc);
                        cnt_v = new_fp(c, vb);
                        emit_copy(c, cnt_v, vb_r, vb, loc);
                        emit(c, minst_make_2(MI_X64_PAND, vb, loc,
                            mop_vreg_defuse(cnt_v), mop_vreg_use(m_v)));
                    }
                    MOpcode vop = (inst->op == PIR_OP_SHL) ? MI_X64_VPSLLV
                                : (inst->op == PIR_OP_SHR) ? MI_X64_VPSRLV : MI_X64_VPSRAV;
                    MInst sh = minst_make_3(vop, vb, loc,
                        mop_vreg_def(dst0), mop_vreg_use(va), mop_vreg_use(cnt_v));
                    sh.aux_width = eb;
                    emit(c, sh);
                    return true;
                }

                /* Per-lane scalar fallback for baseline SSE2 or byte/word/trapping vector shifts. */
                uint32_t sa = get_vec_tmp_slot(c, 0u, vb), sb = get_vec_tmp_slot(c, 1u, vb), sd = get_vec_tmp_slot(c, 2u, vb);
                emit_vec_store_slot(c, va, sa, vb, loc);
                emit_vec_store_slot(c, vb_r, sb, vb, loc);
                MVReg ba = emit_slot_addr(c, sa, 0, loc);
                MVReg bb = emit_slot_addr(c, sb, 0, loc);
                MVReg bd = emit_slot_addr(c, sd, 0, loc);
                MOpcode sop = (inst->op == PIR_OP_SHL) ? MI_X64_SHL_CL
                            : (inst->op == PIR_OP_SHR) ? MI_X64_SHR_CL : MI_X64_SAR_CL;
                for (uint32_t l = 0u; l < lanes; ++l) {
                    int64_t off = (int64_t)(l * eb);
                    MVReg la = new_gp(c, ew), lb = new_gp(c, ew);
                    MInst lda = minst_make(MI_X64_MOV_RM, eb, loc);
                    lda.is_signed = (inst->op == PIR_OP_SAR);
                    lda.op_count = 3u; lda.ops[0] = mop_vreg_def(la); lda.ops[1] = mop_vreg_use(ba); lda.ops[2] = mop_imm(off);
                    emit(c, lda);
                    emit(c, minst_make_3(MI_X64_MOV_RM, eb, loc,
                        mop_vreg_def(lb), mop_vreg_use(bb), mop_imm(off)));
                    if ((inst->flags & PIR_FLAG_TRAP) != 0u) {
                        emit(c, minst_make_2(MI_X64_CMP_RI, ew, loc,
                            mop_vreg_use(lb), mop_imm((int64_t)ebits)));
                        emit_cond_trap(c, MCOND_CS, loc);
                    }
                    emit(c, minst_make_2(MI_X64_AND_RI, 4u, loc,
                        mop_vreg_defuse(lb), mop_imm((int64_t)(ebits - 1u))));
                    emit(c, minst_make_2(MI_COPY, 4u, loc, mop_preg_def(X64_RCX), mop_vreg_use(lb)));
                    emit(c, minst_make_2(sop, ew, loc, mop_vreg_defuse(la), mop_preg_use(X64_RCX)));
                    emit(c, minst_make_3(MI_X64_MOV_MR, eb, loc,
                        mop_vreg_use(la), mop_vreg_use(bd), mop_imm(off)));
                }
                emit_vec_load_slot(c, dst0, sd, vb, loc);
                return true;
            }
            uint32_t bits = pir_scalar_bits(inst->ty.u.scalar, 8u);
            uint8_t w = pir_type_vreg_bytes(inst->ty);
            MVReg a = mat_op(c, &inst->operands[0], loc);
            if (inst->op == PIR_OP_SHR)      a = normalize_int(c, a, inst->ty, false, loc);
            else if (inst->op == PIR_OP_SAR) a = normalize_int(c, a, inst->ty, true, loc);

            if ((inst->flags & PIR_FLAG_TRAP) != 0u) {
                MVReg b = normalize_int(c, mat_op(c, &inst->operands[1], loc), inst->ty, false, loc);
                emit(c, minst_make_2(MI_X64_CMP_RI, w, loc, mop_vreg_use(b), mop_imm((int64_t)bits)));
                emit_cond_trap(c, MCOND_CS, loc);
                if (c->target->caps.has_bmi2) {
                    MOpcode bmop = (inst->op == PIR_OP_SHL) ? MI_X64_SHLX
                                 : (inst->op == PIR_OP_SHR) ? MI_X64_SHRX : MI_X64_SARX;
                    emit(c, minst_make_3(bmop, w, loc,
                        mop_vreg_def(dst0), mop_vreg_use(a), mop_vreg_use(b)));
                    return true;
                }
                emit_copy(c, dst0, a, w, loc);
                emit(c, minst_make_2(MI_COPY, 4u, loc, mop_preg_def(X64_RCX), mop_vreg_use(b)));
                MOpcode mop = (inst->op == PIR_OP_SHL) ? MI_X64_SHL_CL
                            : (inst->op == PIR_OP_SHR) ? MI_X64_SHR_CL : MI_X64_SAR_CL;
                emit(c, minst_make_2(mop, w, loc, mop_vreg_defuse(dst0), mop_preg_use(X64_RCX)));
                return true;
            }

            if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                uint64_t amt = pir_isel_eval_imm_u64(&inst->operands[1]) & (uint64_t)(bits - 1u);
                if (amt == 0u) {
                    /* Keep 32-bit mov when w == 4u so upper 32 bits are guaranteed zeroed! */
                    emit(c, minst_make_2(w == 4u ? MI_X64_MOV_RR : MI_COPY, w, loc,
                        mop_vreg_def(dst0), mop_vreg_use(a)));
                    return true;
                }
                /* 3-address non-destructive LEA for shl by 1 (and shl by 2..3 when a is multi-use). */
                if (inst->op == PIR_OP_SHL && amt == 1u) {
                    MInst lea = minst_make_4(MI_X64_LEA_IDX, w, loc,
                        mop_vreg_def(dst0), mop_vreg_use(a), mop_vreg_use(a), mop_imm(0));
                    lea.aux_width = 0u;
                    emit(c, lea);
                    return true;
                }
                if (inst->op == PIR_OP_SHL && (amt == 2u || amt == 3u) &&
                    !is_same_blk_single_use(c, &inst->operands[0], cur_pir_blk)) {
                    MInst lea = minst_make_3(MI_X64_LEA_IDX, w, loc,
                        mop_vreg_def(dst0), mop_vreg_use(a), mop_imm(0));
                    lea.aux_width = (uint8_t)amt;
                    emit(c, lea);
                    return true;
                }
                emit_copy(c, dst0, a, w, loc);
                MOpcode mop = (inst->op == PIR_OP_SHL) ? MI_X64_SHL_RI
                            : (inst->op == PIR_OP_SHR) ? MI_X64_SHR_RI : MI_X64_SAR_RI;
                emit(c, minst_make_2(mop, w, loc, mop_vreg_defuse(dst0), mop_imm((int64_t)amt)));
                return true;
            }
            MVReg b = mat_op(c, &inst->operands[1], loc);
            if (bits < 32u) {
                MVReg bm = new_gp(c, 4u);
                emit_copy(c, bm, b, 4u, loc);
                emit(c, minst_make_2(MI_X64_AND_RI, 4u, loc,
                    mop_vreg_defuse(bm), mop_imm((int64_t)(bits - 1u))));
                b = bm;
            }
            if (c->target->caps.has_bmi2) {
                MOpcode bmop = (inst->op == PIR_OP_SHL) ? MI_X64_SHLX
                             : (inst->op == PIR_OP_SHR) ? MI_X64_SHRX : MI_X64_SARX;
                emit(c, minst_make_3(bmop, w, loc,
                    mop_vreg_def(dst0), mop_vreg_use(a), mop_vreg_use(b)));
                return true;
            }
            emit_copy(c, dst0, a, w, loc);
            emit(c, minst_make_2(MI_COPY, 4u, loc, mop_preg_def(X64_RCX), mop_vreg_use(b)));
            MOpcode mop = (inst->op == PIR_OP_SHL) ? MI_X64_SHL_CL
                        : (inst->op == PIR_OP_SHR) ? MI_X64_SHR_CL : MI_X64_SAR_CL;
            emit(c, minst_make_2(mop, w, loc, mop_vreg_defuse(dst0), mop_preg_use(X64_RCX)));
            return true;
        }

        case PIR_OP_CLZ: {
            uint32_t bits = pir_scalar_bits(inst->ty.u.scalar, 8u);
            uint8_t w = pir_type_vreg_bytes(inst->ty);
            MVReg a = normalize_int(c, mat_op(c, &inst->operands[0], loc), inst->ty, false, loc);
            if (c->target->caps.has_lzcnt) {
                emit(c, minst_make_2(MI_X64_LZCNT, w, loc, mop_vreg_def(dst0), mop_vreg_use(a)));
                if (bits < 32u) {
                    emit(c, minst_make_2(MI_X64_SUB_RI, 4u, loc,
                        mop_vreg_defuse(dst0), mop_imm((int64_t)(32u - bits))));
                }
                return true;
            }
            MVReg r = new_gp(c, w);
            emit(c, minst_make_2(MI_X64_BSR, w, loc, mop_vreg_def(r), mop_vreg_use(a)));
            emit(c, minst_make_2(MI_X64_XOR_RI, w, loc, mop_vreg_defuse(r), mop_imm((int64_t)(w * 8u - 1u))));
            if ((inst->flags & PIR_FLAG_NONZERO) == 0u) {
                MVReg zval = new_gp(c, w);
                emit_imm_gp(c, zval, (uint64_t)(w * 8u), w, loc);
                emit(c, minst_make_2(MI_X64_TEST_RR, w, loc, mop_vreg_use(a), mop_vreg_use(a)));
                emit(c, minst_make_3(MI_X64_CMOVCC, w, loc,
                    mop_vreg_defuse(r), mop_vreg_use(zval), mop_cond(MCOND_EQ)));
            }
            if (bits < 32u) {
                emit(c, minst_make_2(MI_X64_SUB_RI, 4u, loc,
                    mop_vreg_defuse(r), mop_imm((int64_t)(32u - bits))));
            }
            emit_copy(c, dst0, r, w, loc);
            return true;
        }

        case PIR_OP_CTZ: {
            uint32_t bits = pir_scalar_bits(inst->ty.u.scalar, 8u);
            uint8_t w = pir_type_vreg_bytes(inst->ty);
            MVReg a = mat_op(c, &inst->operands[0], loc);
            if (bits < 32u) {
                MVReg ao = new_gp(c, 4u);
                emit_copy(c, ao, a, 4u, loc);
                emit(c, minst_make_2(MI_X64_OR_RI, 4u, loc,
                    mop_vreg_defuse(ao), mop_imm((int64_t)((uint64_t)1u << bits))));
                emit(c, minst_make_2(c->target->caps.has_bmi1 ? MI_X64_TZCNT : MI_X64_BSF, 4u, loc,
                    mop_vreg_def(dst0), mop_vreg_use(ao)));
                return true;
            }
            if (c->target->caps.has_bmi1) {
                emit(c, minst_make_2(MI_X64_TZCNT, w, loc, mop_vreg_def(dst0), mop_vreg_use(a)));
                return true;
            }
            MVReg r = new_gp(c, w);
            emit(c, minst_make_2(MI_X64_BSF, w, loc, mop_vreg_def(r), mop_vreg_use(a)));
            if ((inst->flags & PIR_FLAG_NONZERO) == 0u) {
                MVReg zval = new_gp(c, w);
                emit_imm_gp(c, zval, (uint64_t)bits, w, loc);
                emit(c, minst_make_2(MI_X64_TEST_RR, w, loc, mop_vreg_use(a), mop_vreg_use(a)));
                emit(c, minst_make_3(MI_X64_CMOVCC, w, loc,
                    mop_vreg_defuse(r), mop_vreg_use(zval), mop_cond(MCOND_EQ)));
            }
            emit_copy(c, dst0, r, w, loc);
            return true;
        }

        case PIR_OP_POPCNT: {
            if (inst->ty.kind == PIR_TYPE_VECTOR && c->target->caps.has_avx512_vpopcntdq) {
                PirVecType vt = inst->ty.u.vec;
                PirScalarType el = pir_vec_elem_scalar(vt);
                uint8_t vb = (uint8_t)(pir_vec_bits(vt) / 8u);
                uint8_t eb = (el == PIR_SCALAR_I64) ? 8u : (el == PIR_SCALAR_I32) ? 4u : 0u;
                if (eb != 0u && (vb == 64u || ((vb == 16u || vb == 32u) && c->target->caps.has_avx512_vl))) {
                    MVReg src = mat_op(c, &inst->operands[0], loc);
                    MInst vp = minst_make_2(MI_X64_VPOPCNT, vb, loc,
                        mop_vreg_def(dst0), mop_vreg_use(src));
                    vp.aux_width = eb;
                    emit(c, vp);
                    return true;
                }
            }
            uint8_t w = pir_type_vreg_bytes(inst->ty);
            MVReg a = normalize_int(c, mat_op(c, &inst->operands[0], loc), inst->ty, false, loc);
            if (c->target->caps.has_hw_popcnt64) {
                emit(c, minst_make_2(MI_X64_POPCNT, w, loc, mop_vreg_def(dst0), mop_vreg_use(a)));
                return true;
            }
            /* Portable branchless SWAR popcnt (works on every baseline x86-64 CPU & Rosetta 2). */
            MVReg x = new_gp(c, w);
            emit_copy(c, x, a, w, loc);
            MVReg t = new_gp(c, w), m = new_gp(c, w);

            /* x = x - ((x >> 1) & 0x5555...) */
            emit_copy(c, t, x, w, loc);
            emit(c, minst_make_2(MI_X64_SHR_RI, w, loc, mop_vreg_defuse(t), mop_imm(1)));
            emit_imm_gp(c, m, w == 8u ? 0x5555555555555555ULL : 0x55555555ULL, w, loc);
            emit(c, minst_make_2(MI_X64_AND_RR, w, loc, mop_vreg_defuse(t), mop_vreg_use(m)));
            emit(c, minst_make_2(MI_X64_SUB_RR, w, loc, mop_vreg_defuse(x), mop_vreg_use(t)));

            /* x = (x & 0x3333...) + ((x >> 2) & 0x3333...) */
            emit_imm_gp(c, m, w == 8u ? 0x3333333333333333ULL : 0x33333333ULL, w, loc);
            emit_copy(c, t, x, w, loc);
            emit(c, minst_make_2(MI_X64_SHR_RI, w, loc, mop_vreg_defuse(t), mop_imm(2)));
            emit(c, minst_make_2(MI_X64_AND_RR, w, loc, mop_vreg_defuse(x), mop_vreg_use(m)));
            emit(c, minst_make_2(MI_X64_AND_RR, w, loc, mop_vreg_defuse(t), mop_vreg_use(m)));
            emit(c, minst_make_2(MI_X64_ADD_RR, w, loc, mop_vreg_defuse(x), mop_vreg_use(t)));

            /* x = ((x + (x >> 4)) & 0x0F0F...) * 0x0101... >> (w*8 - 8) */
            emit_copy(c, t, x, w, loc);
            emit(c, minst_make_2(MI_X64_SHR_RI, w, loc, mop_vreg_defuse(t), mop_imm(4)));
            emit(c, minst_make_2(MI_X64_ADD_RR, w, loc, mop_vreg_defuse(x), mop_vreg_use(t)));
            emit_imm_gp(c, m, w == 8u ? 0x0F0F0F0F0F0F0F0FULL : 0x0F0F0F0FULL, w, loc);
            emit(c, minst_make_2(MI_X64_AND_RR, w, loc, mop_vreg_defuse(x), mop_vreg_use(m)));
            emit_imm_gp(c, m, w == 8u ? 0x0101010101010101ULL : 0x01010101ULL, w, loc);
            emit(c, minst_make_2(MI_X64_IMUL_RR, w, loc, mop_vreg_defuse(x), mop_vreg_use(m)));
            emit(c, minst_make_2(MI_X64_SHR_RI, w, loc, mop_vreg_defuse(x), mop_imm(w == 8u ? 56 : 24)));
            emit_copy(c, dst0, x, w, loc);
            return true;
        }

        case PIR_OP_BSWAP: {
            if (c->memop_fold_op[iid] == 0) {
                const PirInst *li = &c->fn->insts.data[c->fn->values.data[inst->operands[0].u.val].def_inst];
                uint8_t mb = pir_type_mem_bytes(inst->ty);
                X64Addr addr;
                match_mem_addr(c, &li->operands[0], &addr, loc);
                if (addr.is_slot) {
                    MVReg sp = new_gp(c, 8u);
                    emit(c, minst_make_3(MI_FRAME_ADDR, 8u, loc,
                        mop_vreg_def(sp), mop_slot(addr.slot_id), mop_imm(addr.disp)));
                    emit(c, minst_make_3(MI_X64_MOVBE_RM, mb, loc,
                        mop_vreg_def(dst0), mop_vreg_use(sp), mop_imm(0)));
                } else if (addr.has_idx) {
                    MInst ld = minst_make_4(MI_X64_MOVBE_RM_IDX, mb, loc,
                        mop_vreg_def(dst0), mop_vreg_use(addr.base), mop_vreg_use(addr.idx), mop_imm(addr.disp));
                    ld.aux_width = addr.shift;
                    emit(c, ld);
                } else {
                    emit(c, minst_make_3(MI_X64_MOVBE_RM, mb, loc,
                        mop_vreg_def(dst0), x64_addr_base_op(&addr), mop_imm(addr.disp)));
                }
                return true;
            }
            MVReg a = mat_op(c, &inst->operands[0], loc);
            uint8_t w = pir_type_vreg_bytes(inst->ty);
            emit_copy(c, dst0, a, w, loc);
            emit(c, minst_make_1(MI_X64_BSWAP, inst->ty.u.scalar == PIR_SCALAR_I16 ? 2u : w, loc,
                mop_vreg_defuse(dst0)));
            return true;
        }

        case PIR_OP_FADD: case PIR_OP_FSUB: case PIR_OP_FMUL: case PIR_OP_FDIV: {
            uint8_t w = pir_type_vreg_bytes(inst->ty);
            MOpcode mop;
            if (inst->ty.kind == PIR_TYPE_VECTOR) {
                bool is_f64 = (pir_vec_elem_scalar(inst->ty.u.vec) == PIR_SCALAR_F64);
                mop = (inst->op == PIR_OP_FADD) ? (is_f64 ? MI_X64_ADDPD : MI_X64_ADDPS)
                    : (inst->op == PIR_OP_FSUB) ? (is_f64 ? MI_X64_SUBPD : MI_X64_SUBPS)
                    : (inst->op == PIR_OP_FMUL) ? (is_f64 ? MI_X64_MULPD : MI_X64_MULPS)
                                                : (is_f64 ? MI_X64_DIVPD : MI_X64_DIVPS);
            } else {
                bool is_f64 = (inst->ty.u.scalar == PIR_SCALAR_F64);
                mop = (inst->op == PIR_OP_FADD) ? (is_f64 ? MI_X64_ADDSD : MI_X64_ADDSS)
                    : (inst->op == PIR_OP_FSUB) ? (is_f64 ? MI_X64_SUBSD : MI_X64_SUBSS)
                    : (inst->op == PIR_OP_FMUL) ? (is_f64 ? MI_X64_MULSD : MI_X64_MULSS)
                                                : (is_f64 ? MI_X64_DIVSD : MI_X64_DIVSS);
            }
            int8_t fop = c->memop_fold_op[iid];
            if (fop == 0 || fop == 1) {
                const PirInst *li = &c->fn->insts.data[c->fn->values.data[inst->operands[fop].u.val].def_inst];
                MVReg lhs = mat_op(c, &inst->operands[1 - fop], loc);
                X64Addr addr;
                match_mem_addr(c, &li->operands[0], &addr, loc);
                emit_vex_fp_mem_op(c, mop, w, dst0, lhs, &addr, loc);
                return true;
            }
            MVReg a = mat_op(c, &inst->operands[0], loc);
            MVReg b = mat_op(c, &inst->operands[1], loc);
            if (!pir_x64_use_vex(c->target) && w < 32u &&
                (inst->op == PIR_OP_FADD || inst->op == PIR_OP_FMUL) &&
                should_commute_2addr(c, &inst->operands[0], &inst->operands[1], cur_pir_blk)) {
                MVReg tmp = a; a = b; b = tmp;
            }
            emit_vex_bin(c, mop, w, dst0, a, b, loc);
            return true;
        }

        case PIR_OP_ROTL: case PIR_OP_ROTR: {
            uint8_t w = pir_type_vreg_bytes(inst->ty);
            uint32_t bits = (uint32_t)w * 8u;
            MVReg a = mat_op(c, &inst->operands[0], loc);
            if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                uint32_t amt = (uint32_t)(pir_isel_eval_imm_u64(&inst->operands[1]) & (uint64_t)(bits - 1u));
                if (amt == 0u) {
                    emit(c, minst_make_2(w == 4u ? MI_X64_MOV_RR : MI_COPY, w, loc,
                        mop_vreg_def(dst0), mop_vreg_use(a)));
                } else if (c->target->caps.has_bmi2) {
                    uint32_t ror_amt = (inst->op == PIR_OP_ROTL) ? (bits - amt) : amt;
                    emit(c, minst_make_3(MI_X64_RORX, w, loc,
                        mop_vreg_def(dst0), mop_vreg_use(a), mop_imm((int64_t)ror_amt)));
                } else {
                    emit_copy(c, dst0, a, w, loc);
                    emit(c, minst_make_2(inst->op == PIR_OP_ROTL ? MI_X64_ROL_RI : MI_X64_ROR_RI, w, loc,
                        mop_vreg_defuse(dst0), mop_imm((int64_t)amt)));
                }
            } else {
                emit_copy(c, dst0, a, w, loc);
                MVReg b = mat_op(c, &inst->operands[1], loc);
                emit(c, minst_make_2(MI_COPY, 4u, loc, mop_preg_def(X64_RCX), mop_vreg_use(b)));
                emit(c, minst_make_2(inst->op == PIR_OP_ROTL ? MI_X64_ROL_CL : MI_X64_ROR_CL, w, loc,
                    mop_vreg_defuse(dst0), mop_preg_use(X64_RCX)));
            }
            return true;
        }

        case PIR_OP_FMA: {
            const PirOperand *op_a = x64_fma_peel_op(c, iid, inst, 0u);
            const PirOperand *op_b = x64_fma_peel_op(c, iid, inst, 1u);
            const PirOperand *op_c = x64_fma_peel_op(c, iid, inst, 2u);
            uint32_t sign = (uint32_t)(c->fma_sign[iid] & 3u);
            int8_t fop = c->memop_fold_op[iid];

            uint8_t w = (inst->ty.kind == PIR_TYPE_VECTOR)
                ? (uint8_t)(pir_vec_bits(inst->ty.u.vec) / 8u)
                : pir_type_vreg_bytes(inst->ty);
            uint8_t eb = (inst->ty.kind == PIR_TYPE_VECTOR)
                ? ((pir_vec_elem_scalar(inst->ty.u.vec) == PIR_SCALAR_F64) ? 8u : 4u)
                : w;

            if (inst->ty.kind == PIR_TYPE_VECTOR && w == 8u) {
                /* v2f32: widen to 16B vregs so VFMADD213_RM spill fallback never reads past 8B slot. */
                MVReg a  = mat_op(c, op_a, loc);
                MVReg b  = mat_op(c, op_b, loc);
                MVReg cv = mat_op(c, op_c, loc);
                MVReg ta = new_fp(c, 16u), tb = new_fp(c, 16u), tc = new_fp(c, 16u);
                emit_copy(c, ta, a, 16u, loc);
                emit_copy(c, tb, b, 16u, loc);
                emit_copy(c, tc, cv, 16u, loc);
                MInst fma = minst_make_3(MI_X64_VFMADD213, 16u, loc,
                    mop_vreg_defuse(ta), mop_vreg_use(tb), mop_vreg_use(tc));
                fma.aux_width = eb;
                fma.aux_id    = sign;
                emit(c, fma);
                emit_copy(c, dst0, ta, 8u, loc);
                return true;
            }

            if (fop == 2) {
                /* Memory operand is c -> form 213 (0): dst = +/-(dst * src1) +/- [mem_c]. */
                const PirInst *li = &c->fn->insts.data[c->fn->values.data[op_c->u.val].def_inst];
                if (!x64_op_is_single_use(c, op_a) &&
                    (x64_op_is_single_use(c, op_b) || should_commute_2addr(c, op_a, op_b, cur_pir_blk))) {
                    const PirOperand *tmp = op_a; op_a = op_b; op_b = tmp;
                }
                MVReg a = mat_op(c, op_a, loc);
                MVReg b = mat_op(c, op_b, loc);
                X64Addr addr;
                match_mem_addr(c, &li->operands[0], &addr, loc);
                emit_copy(c, dst0, a, w, loc);
                emit_fma_mem_op(c, w, eb, sign /* form=0 (213) */, dst0, b, &addr, loc);
                return true;
            }
            if (fop == 0 || fop == 1) {
                /* Memory operand is a or b -> form 231 (dst=c) or 132 (dst=other_mul). */
                const PirOperand *op_mem = (fop == 0) ? op_a : op_b;
                const PirOperand *op_mul = (fop == 0) ? op_b : op_a;
                const PirInst *li = &c->fn->insts.data[c->fn->values.data[op_mem->u.val].def_inst];
                bool use_132 = !x64_op_is_single_use(c, op_c) && x64_op_is_single_use(c, op_mul);
                X64Addr addr;
                if (use_132) {
                    MVReg m_r = mat_op(c, op_mul, loc);
                    MVReg c_r = mat_op(c, op_c, loc);
                    match_mem_addr(c, &li->operands[0], &addr, loc);
                    emit_copy(c, dst0, m_r, w, loc);
                    emit_fma_mem_op(c, w, eb, (2u << 2u) | sign /* 132 */, dst0, c_r, &addr, loc);
                } else {
                    MVReg c_r = mat_op(c, op_c, loc);
                    MVReg m_r = mat_op(c, op_mul, loc);
                    match_mem_addr(c, &li->operands[0], &addr, loc);
                    emit_copy(c, dst0, c_r, w, loc);
                    emit_fma_mem_op(c, w, eb, (1u << 2u) | sign /* 231 */, dst0, m_r, &addr, loc);
                }
                return true;
            }

            MVReg a  = mat_op(c, op_a, loc);
            MVReg b  = mat_op(c, op_b, loc);
            MVReg cv = mat_op(c, op_c, loc);
            bool dead_a = x64_op_is_single_use(c, op_a);
            bool dead_b = x64_op_is_single_use(c, op_b);
            bool dead_c = x64_op_is_single_use(c, op_c);
            bool c_is_bparam = (op_c->kind == PIR_OPER_VAL && op_c->u.val < c->fn->values.len &&
                                c->fn->values.data[op_c->u.val].def_inst == PIR_INVALID_ID &&
                                c->fn->values.data[op_c->u.val].def_block == cur_pir_blk);
            if (dead_c || c_is_bparam || (!dead_a && !dead_b)) {
                /* Form 231: overwrite accumulator c in place! */
                emit_copy(c, dst0, cv, w, loc);
                MInst fma = minst_make_3(MI_X64_VFMADD213, w, loc,
                    mop_vreg_defuse(dst0), mop_vreg_use(a), mop_vreg_use(b));
                fma.aux_width = eb;
                fma.aux_id    = (1u << 2u) | sign;
                emit(c, fma);
            } else if (dead_a) {
                emit_copy(c, dst0, a, w, loc);
                MInst fma = minst_make_3(MI_X64_VFMADD213, w, loc,
                    mop_vreg_defuse(dst0), mop_vreg_use(b), mop_vreg_use(cv));
                fma.aux_width = eb;
                fma.aux_id    = sign;
                emit(c, fma);
            } else {
                emit_copy(c, dst0, b, w, loc);
                MInst fma = minst_make_3(MI_X64_VFMADD213, w, loc,
                    mop_vreg_defuse(dst0), mop_vreg_use(a), mop_vreg_use(cv));
                fma.aux_width = eb;
                fma.aux_id    = sign;
                emit(c, fma);
            }
            return true;
        }

        case PIR_OP_FSQRT: {
            uint8_t fw = pir_type_vreg_bytes(inst->ty);
            MVReg src = mat_op(c, &inst->operands[0], loc);
            emit(c, minst_make_2(fw == 8u ? MI_X64_SQRTSD : MI_X64_SQRTSS, fw, loc,
                mop_vreg_def(dst0), mop_vreg_use(src)));
            return true;
        }

        case PIR_OP_FLOOR: case PIR_OP_CEIL: case PIR_OP_FTRUNC: {
            uint8_t fw = pir_type_vreg_bytes(inst->ty);
            MVReg src = mat_op(c, &inst->operands[0], loc);
            MInst r = minst_make_2(fw == 8u ? MI_X64_ROUNDSD : MI_X64_ROUNDSS, fw, loc,
                mop_vreg_def(dst0), mop_vreg_use(src));
            r.aux_width = (inst->op == PIR_OP_FLOOR) ? 9u
                        : (inst->op == PIR_OP_CEIL)  ? 10u : 11u;
            emit(c, r);
            return true;
        }

        case PIR_OP_ROUND: {
            /* C99 round/roundf (ties away from zero): trunc(x + copysign(nextafter(0.5, 0.0), x)). */
            uint8_t fw = pir_type_vreg_bytes(inst->ty);
            bool is_f64 = (fw == 8u);
            MVReg src = mat_op(c, &inst->operands[0], loc);
            int64_t sign_mask = (int64_t)(is_f64 ? 0x8000000000000000ULL : 0x80000000ULL);
            int64_t prev_half = (int64_t)(is_f64 ? 0x3FDFFFFFFFFFFFFFULL : 0x3EFFFFFFULL);
            MVReg sgn = new_fp(c, fw);
            MVReg sh  = new_fp(c, fw);
            if (pir_x64_use_vex(c->target)) {
                MInst m1 = minst_make_3(MI_X64_ANDPS, fw, loc,
                    mop_vreg_def(sgn), mop_vreg_use(src), mop_imm(sign_mask));
                m1.aux_width = fw;
                emit(c, m1);
                MInst m2 = minst_make_3(MI_X64_XORPS, fw, loc,
                    mop_vreg_def(sh), mop_vreg_use(sgn), mop_imm(prev_half));
                m2.aux_width = fw;
                emit(c, m2);
            } else {
                emit_copy(c, sgn, src, fw, loc);
                MInst m1 = minst_make_2(MI_X64_ANDPS, fw, loc,
                    mop_vreg_defuse(sgn), mop_imm(sign_mask));
                m1.aux_width = fw;
                emit(c, m1);
                emit_copy(c, sh, sgn, fw, loc);
                MInst m2 = minst_make_2(MI_X64_XORPS, fw, loc,
                    mop_vreg_defuse(sh), mop_imm(prev_half));
                m2.aux_width = fw;
                emit(c, m2);
            }
            MVReg sum = new_fp(c, fw);
            emit_vex_bin(c, is_f64 ? MI_X64_ADDSD : MI_X64_ADDSS, fw, sum, src, sh, loc);
            MInst r = minst_make_2(is_f64 ? MI_X64_ROUNDSD : MI_X64_ROUNDSS, fw, loc,
                mop_vreg_def(dst0), mop_vreg_use(sum));
            r.aux_width = 11u; /* truncate toward zero, suppress inexact */
            emit(c, r);
            return true;
        }

        case PIR_OP_FABS: {
            uint8_t w = pir_type_vreg_bytes(inst->ty);
            MVReg src = mat_op(c, &inst->operands[0], loc);
            bool is_f64 = (inst->ty.kind == PIR_TYPE_VECTOR)
                ? (pir_vec_elem_scalar(inst->ty.u.vec) == PIR_SCALAR_F64)
                : (inst->ty.u.scalar == PIR_SCALAR_F64);
            int64_t mask = (int64_t)(is_f64 ? 0x7FFFFFFFFFFFFFFFULL : 0x7FFFFFFFULL);
            if (pir_x64_use_vex(c->target) || w >= 32u) {
                MInst m = minst_make_3(MI_X64_ANDPS, w, loc,
                    mop_vreg_def(dst0), mop_vreg_use(src), mop_imm(mask));
                m.aux_width = is_f64 ? 8u : 4u;
                emit(c, m);
            } else {
                emit_copy(c, dst0, src, w, loc);
                MInst m = minst_make_2(MI_X64_ANDPS, w, loc, mop_vreg_defuse(dst0), mop_imm(mask));
                m.aux_width = is_f64 ? 8u : 4u;
                emit(c, m);
            }
            return true;
        }

        case PIR_OP_FNEG: {
            MVReg a = mat_op(c, &inst->operands[0], loc);
            uint8_t w = pir_type_vreg_bytes(inst->ty);
            bool is_f64 = (inst->ty.kind == PIR_TYPE_VECTOR)
                ? (pir_vec_elem_scalar(inst->ty.u.vec) == PIR_SCALAR_F64)
                : (inst->ty.u.scalar == PIR_SCALAR_F64);
            int64_t mask = (int64_t)(is_f64 ? 0x8000000000000000ULL : 0x80000000ULL);
            if (pir_x64_use_vex(c->target) || w >= 32u) {
                MInst m = minst_make_3(MI_X64_XORPS, w, loc,
                    mop_vreg_def(dst0), mop_vreg_use(a), mop_imm(mask));
                m.aux_width = is_f64 ? 8u : 4u;
                emit(c, m);
            } else {
                emit_copy(c, dst0, a, w, loc);
                MInst m = minst_make_2(MI_X64_XORPS, w, loc, mop_vreg_defuse(dst0), mop_imm(mask));
                m.aux_width = is_f64 ? 8u : 4u;
                emit(c, m);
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
            MCond cc = emit_scalar_int_cmp_flags(c, inst, iid, cur_pir_blk, loc);
            emit(c, minst_make_2(MI_X64_SETCC, 4u, loc, mop_vreg_def(dst0), mop_cond(cc)));
            /* SETCC (setcc + movzx) preserves EFLAGS, so an immediately following br/select
             * on this multi-use cmp can branch/cmov directly without emitting `test`. */
            c->last_flags_cmp_id = iid;
            c->last_flags_cond   = cc;
            return true;
        }

        case PIR_OP_FCMP_OEQ: case PIR_OP_FCMP_ONE: case PIR_OP_FCMP_OLT:
        case PIR_OP_FCMP_OLE: case PIR_OP_FCMP_OGT: case PIR_OP_FCMP_OGE:
        case PIR_OP_FCMP_UEQ: case PIR_OP_FCMP_UNE: case PIR_OP_FCMP_ULT:
        case PIR_OP_FCMP_ULE: case PIR_OP_FCMP_UGT: case PIR_OP_FCMP_UGE: {
            if (inst->ty.kind == PIR_TYPE_VECTOR) {
                MVReg a = mat_op(c, &inst->operands[0], loc);
                MVReg b = mat_op(c, &inst->operands[1], loc);
                emit_vec_cmp(c, inst->op, dst0, a, b, inst->ty.u.vec, loc);
                return true;
            }
            uint8_t fw = pir_type_vreg_bytes(inst->ty);
            MOpcode ucomi = (fw == 8u) ? MI_X64_UCOMISD : MI_X64_UCOMISS;
            MCond sc;
            bool swap = false;
            if (x64_fcmp_single(inst->op, &sc, &swap)) {
                emit_scalar_fp_ucomi(c, inst, iid, swap, loc);
                emit(c, minst_make_2(MI_X64_SETCC, 4u, loc, mop_vreg_def(dst0), mop_cond(sc)));
                c->last_flags_cmp_id = iid;
                c->last_flags_cond   = sc;
            } else if (inst->op == PIR_OP_FCMP_OEQ) {
                /* OEQ: ZF=1 && PF=0 -> sete & setnp */
                MVReg a = mat_op(c, &inst->operands[0], loc);
                MVReg b = mat_op(c, &inst->operands[1], loc);
                emit(c, minst_make_2(ucomi, fw, loc, mop_vreg_use(a), mop_vreg_use(b)));
                MVReg t1 = new_gp(c, 4u), t2 = new_gp(c, 4u);
                emit(c, minst_make_2(MI_X64_SETCC, 4u, loc, mop_vreg_def(t1), mop_cond(MCOND_EQ)));
                emit(c, minst_make_2(MI_X64_SETCC, 4u, loc, mop_vreg_def(t2), mop_cond(MCOND_NP)));
                emit_copy(c, dst0, t1, 4u, loc);
                emit(c, minst_make_2(MI_X64_AND_RR, 4u, loc, mop_vreg_defuse(dst0), mop_vreg_use(t2)));
            } else {
                /* UNE: ZF=0 || PF=1 -> setne | setp */
                MVReg a = mat_op(c, &inst->operands[0], loc);
                MVReg b = mat_op(c, &inst->operands[1], loc);
                emit(c, minst_make_2(ucomi, fw, loc, mop_vreg_use(a), mop_vreg_use(b)));
                MVReg t1 = new_gp(c, 4u), t2 = new_gp(c, 4u);
                emit(c, minst_make_2(MI_X64_SETCC, 4u, loc, mop_vreg_def(t1), mop_cond(MCOND_NE)));
                emit(c, minst_make_2(MI_X64_SETCC, 4u, loc, mop_vreg_def(t2), mop_cond(MCOND_P)));
                emit_copy(c, dst0, t1, 4u, loc);
                emit(c, minst_make_2(MI_X64_OR_RR, 4u, loc, mop_vreg_defuse(dst0), mop_vreg_use(t2)));
            }
            return true;
        }

        case PIR_OP_SELECT: {
            if (inst->ty.kind == PIR_TYPE_VECTOR) {
                c->last_flags_cmp_id = PIR_INVALID_ID;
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
                        MVReg ra   = mat_op(c, &a8_op, loc);
                        MVReg rb   = mat_op(c, &b8_op, loc);
                        MVReg tmin = new_fp(c, 16u);
                        MVReg z    = new_fp(c, 16u);
                        emit_copy(c, dst0, ra, 16u, loc);
                        emit(c, minst_make_2(MI_X64_PMAXUB, 16u, loc, mop_vreg_defuse(dst0), mop_vreg_use(rb)));
                        emit_copy(c, tmin, ra, 16u, loc);
                        emit(c, minst_make_2(MI_X64_PMINUB, 16u, loc, mop_vreg_defuse(tmin), mop_vreg_use(rb)));
                        emit(c, minst_make_2(MI_X64_PSUBB, 16u, loc, mop_vreg_defuse(dst0), mop_vreg_use(tmin)));
                        emit(c, minst_make_1(MI_X64_PXOR, 16u, loc, mop_vreg_def(z)));
                        emit(c, minst_make_2(MI_X64_PUNPCKLBW, 16u, loc, mop_vreg_defuse(dst0), mop_vreg_use(z)));
                        return true;
                    }
                    uint8_t vb  = pir_type_vreg_bytes(inst->ty);
                    bool is_i16 = (pir_vec_elem_scalar(inst->ty.u.vec) == PIR_SCALAR_I16);
                    MVReg rd    = mat_op(c, &abs_d, loc);
                    MVReg mask  = new_fp(c, vb);
                    emit_copy(c, mask, rd, vb, loc);
                    MInst sh = minst_make_1(is_i16 ? MI_X64_PSRAW_I : MI_X64_PSRAD_I, vb, loc,
                                            mop_vreg_defuse(mask));
                    sh.aux_width = is_i16 ? 15u : 31u;
                    emit(c, sh);
                    emit_copy(c, dst0, rd, vb, loc);
                    emit(c, minst_make_2(MI_X64_PXOR, vb, loc, mop_vreg_defuse(dst0), mop_vreg_use(mask)));
                    emit(c, minst_make_2(is_i16 ? MI_X64_PSUBW : MI_X64_PSUBD, vb, loc,
                                         mop_vreg_defuse(dst0), mop_vreg_use(mask)));
                    return true;
                }
                PirOperand us_a, us_b;
                if (try_match_x64_vec_usub_sat_select(c->fn, c->val_uses, c->inst_fused, NULL,
                                                      cur_pir_blk, inst, &us_a, &us_b, NULL, NULL)) {
                    uint8_t vb = (uint8_t)(pir_vec_bits(inst->ty.u.vec) / 8u);
                    PirScalarType el = pir_vec_elem_scalar(inst->ty.u.vec);
                    MVReg ra = mat_op(c, &us_a, loc);
                    MVReg rb = mat_op(c, &us_b, loc);
                    MOpcode uop = (el == PIR_SCALAR_I8) ? MI_X64_PSUBUSB : MI_X64_PSUBUSW;
                    emit_vex_bin(c, uop, vb, dst0, ra, rb, loc);
                    return true;
                }
                MOpcode mm_op = MI_NOP;
                PirOperand mm_s1, mm_s2;
                if (try_match_x64_vec_minmax_select(c, cur_pir_blk, inst,
                                                    NULL, &mm_op, &mm_s1, &mm_s2)) {
                    uint8_t vb = pir_type_vreg_bytes(inst->ty);
                    MVReg r1 = mat_op(c, &mm_s1, loc);
                    MVReg r2 = mat_op(c, &mm_s2, loc);
                    emit_vex_bin(c, mm_op, vb, dst0, r1, r2, loc);
                    return true;
                }
                PirInstId ms_cmp_id = PIR_INVALID_ID;
                uint32_t  ms_kind = 0u;
                uint8_t   ms_pred = 0u;
                bool      ms_swap = false;
                if (try_match_x64_avx512_masked_select(c, cur_pir_blk, inst, &ms_cmp_id,
                                                       &ms_kind, &ms_pred, &ms_swap) &&
                    c->inst_fused[ms_cmp_id]) {
                    const PirInst *cmp_i = &c->fn->insts.data[ms_cmp_id];
                    uint8_t vb = pir_type_vreg_bytes(inst->ty);
                    MVReg ra = mat_op(c, &cmp_i->operands[0], loc);
                    MVReg rb = mat_op(c, &cmp_i->operands[1], loc);
                    MVReg tv = mat_op(c, &inst->operands[1], loc);
                    MVReg fv = mat_op(c, &inst->operands[2], loc);
                    emit_copy(c, dst0, fv, vb, loc);
                    MInst cm = minst_make_2(MI_X64_VPCMP_MASK, vb, loc,
                        mop_vreg_use(ms_swap ? rb : ra), mop_vreg_use(ms_swap ? ra : rb));
                    cm.aux_id    = ms_kind;
                    cm.aux_width = ms_pred;
                    cm.aux_lane2 = 1u; /* compare to k1 only */
                    emit(c, cm);
                    MInst mg = minst_make_2(MI_X64_VPCMP_MASK, vb, loc,
                        mop_vreg_defuse(dst0), mop_vreg_use(tv));
                    mg.aux_id    = ms_kind;
                    mg.aux_lane2 = 2u; /* masked merge dst{k1}, tv */
                    emit(c, mg);
                    return true;
                }
                MVReg cond = mat_op(c, &inst->operands[0], loc);
                MVReg tv   = mat_op(c, &inst->operands[1], loc);
                MVReg fv   = mat_op(c, &inst->operands[2], loc);
                emit_vec_select(c, dst0, cond, tv, fv, pir_type_vreg_bytes(inst->ty), loc);
                return true;
            }
            uint8_t w = pir_type_vreg_bytes(inst->ty);
            bool is_fp = (pir_type_rclass(inst->ty) == MREG_CLASS_FP);
            bool has_vex = pir_x64_use_vex(c->target);
            bool has_avx512_vl = (c->target->caps.max_simd_bits >= 512u &&
                                  c->target->caps.has_avx512_vl);
            bool avx512_scalar_fp = (is_fp && (w == 4u || w == 8u) && has_avx512_vl);
            bool fv_zero = avx512_scalar_fp && x64_is_fp_pos_zero(c, &inst->operands[2], w);
            bool tv_zero = avx512_scalar_fp && !fv_zero && x64_is_fp_pos_zero(c, &inst->operands[1], w);
            uint32_t before_mat = c->mf->blocks.data[c->cur_mblk].insts.len;
            MVReg tv = tv_zero ? MVREG_NONE : mat_op(c, &inst->operands[1], loc);
            MVReg fv = fv_zero ? MVREG_NONE : mat_op(c, &inst->operands[2], loc);
            bool mat_clean = x64_mblk_range_preserves_flags(
                &c->mf->blocks.data[c->cur_mblk], before_mat,
                c->mf->blocks.data[c->cur_mblk].insts.len);

            /* AVX-512VL / AVX branchless scalar f32/f64 select from scalar fcmp:
             *   - AVX-512VL: vcmpss/vcmpsd k1 + vmovss/vmovsd {k1} (or {k1}{z} when arm is +0.0)
             *   - AVX / x86-64-v3: vcmpps/vcmppd mask (+ vpshufd if f32->f64)
             *     + emit_vec_select(16B) (folds post-RA to vpblendvb dst, fv, tv, mask). */
            if (is_fp && (w == 4u || w == 8u) && (has_avx512_vl || has_vex) &&
                inst->operands[0].kind == PIR_OPER_VAL) {
                PirValueId cv = inst->operands[0].u.val;
                const PirValueDef *vd = &c->fn->values.data[cv];
                if (vd->def_inst != PIR_INVALID_ID && vd->def_block == cur_pir_blk &&
                    c->memop_fold_op[vd->def_inst] < 0) {
                    const PirInst *ci = &c->fn->insts.data[vd->def_inst];
                    uint8_t fpred = 0u;
                    if (ci->operand_count == 2u && ci->ty.kind == PIR_TYPE_SCALAR &&
                        (ci->ty.u.scalar == PIR_SCALAR_F32 || ci->ty.u.scalar == PIR_SCALAR_F64) &&
                        x64_avx512_fcmp_pred(ci->op, &fpred)) {
                        uint8_t cmp_w = pir_type_vreg_bytes(ci->ty);
                        MVReg ra = mat_op(c, &ci->operands[0], loc);
                        MVReg rb = mat_op(c, &ci->operands[1], loc);
                        if (has_avx512_vl) {
                            uint32_t cmp_kind = (cmp_w == 4u) ? 8u : 9u;
                            uint32_t sel_kind = (w == 4u) ? 8u : 9u;
                            if (fv_zero || tv_zero) {
                                MVReg val = fv_zero ? tv : fv;
                                MInst cm = minst_make_2(MI_X64_VPCMP_MASK, cmp_w, loc,
                                    mop_vreg_use(ra), mop_vreg_use(rb));
                                cm.aux_id    = cmp_kind;
                                cm.aux_width = tv_zero ? (uint8_t)(fpred ^ 0x04u) : fpred;
                                cm.aux_lane2 = 1u; /* compare to k1 only (vcmpss/vcmpsd) */
                                emit(c, cm);
                                MInst mg = minst_make_2(MI_X64_VPCMP_MASK, w, loc,
                                    mop_vreg_def(dst0), mop_vreg_use(val));
                                mg.aux_id    = sel_kind;
                                mg.aux_lane2 = 4u; /* zero-masked vmov{ss,sd} dst{k1}{z}, val, val */
                                emit(c, mg);
                                return true;
                            }
                            bool comm = should_commute_select(c, inst, cur_pir_blk);
                            emit_copy(c, dst0, comm ? tv : fv, w, loc);
                            MInst cm = minst_make_2(MI_X64_VPCMP_MASK, cmp_w, loc,
                                mop_vreg_use(ra), mop_vreg_use(rb));
                            cm.aux_id    = cmp_kind;
                            cm.aux_width = comm ? (uint8_t)(fpred ^ 0x04u) : fpred;
                            cm.aux_lane2 = 1u; /* compare to k1 only (vcmpss/vcmpsd) */
                            emit(c, cm);
                            MInst mg = minst_make_2(MI_X64_VPCMP_MASK, w, loc,
                                mop_vreg_defuse(dst0), mop_vreg_use(comm ? fv : tv));
                            mg.aux_id    = sel_kind;
                            mg.aux_lane2 = 2u; /* masked merge dst{k1}, dst, tv (vmovss/vmovsd) */
                            emit(c, mg);
                            return true;
                        }
                        MVReg mask = new_fp(c, 16u);
                        MInst cm = minst_make_3((cmp_w == 4u) ? MI_X64_CMPPS : MI_X64_CMPPD,
                            16u, loc, mop_vreg_def(mask), mop_vreg_use(ra), mop_vreg_use(rb));
                        cm.aux_width = fpred;
                        emit(c, cm);
                        if (cmp_w == 4u && w == 8u) {
                            MVReg mask64 = new_fp(c, 16u);
                            MInst sh = minst_make_2(MI_X64_PSHUFD, 16u, loc,
                                mop_vreg_def(mask64), mop_vreg_use(mask));
                            sh.aux_width = 0u;
                            emit(c, sh);
                            mask = mask64;
                        }
                        emit_vec_select(c, dst0, mask, tv, fv, 16u, loc);
                        return true;
                    }
                }
            }

            MCond sel_cond = MCOND_NE;
            bool fused_cmp = false;
            PirInstId next_flags_id = PIR_INVALID_ID;
            if (inst->operands[0].kind == PIR_OPER_VAL) {
                PirValueId cv = inst->operands[0].u.val;
                const PirValueDef *vd = &c->fn->values.data[cv];
                if (vd->def_inst != PIR_INVALID_ID && vd->def_block == cur_pir_blk) {
                    const PirInst *ci = &c->fn->insts.data[vd->def_inst];
                    bool flags_live = mat_clean && (c->last_flags_cmp_id == vd->def_inst);
                    if (flags_live) {
                        sel_cond      = c->last_flags_cond;
                        fused_cmp     = true;
                        next_flags_id = vd->def_inst;
                    } else if (c->inst_fused[vd->def_inst]) {
                        if (ci->op >= PIR_OP_CMP_EQ && ci->op <= PIR_OP_CMP_GE_U) {
                            sel_cond = emit_scalar_int_cmp_flags(c, ci, vd->def_inst, cur_pir_blk, loc);
                            fused_cmp = true;
                            next_flags_id = vd->def_inst;
                            c->last_flags_cond = sel_cond;
                        } else if (ci->op >= PIR_OP_FCMP_OEQ && ci->op <= PIR_OP_FCMP_UGE) {
                            bool swap = false;
                            if (x64_fcmp_single(ci->op, &sel_cond, &swap)) {
                                emit_scalar_fp_ucomi(c, ci, vd->def_inst, swap, loc);
                                fused_cmp = true;
                                next_flags_id = vd->def_inst;
                                c->last_flags_cond = sel_cond;
                            }
                        }
                    }
                }
            }
            bool cond_bool01 = avx512_scalar_fp && !fused_cmp &&
                               x64_cond_is_bool01(c, &inst->operands[0]);
            bool avx512_comm = avx512_scalar_fp && !fv_zero && !tv_zero && !cond_bool01 &&
                               should_commute_select(c, inst, cur_pir_blk);
            bool avx512_inv  = tv_zero || avx512_comm;
            bool direct_bool01 = cond_bool01 && !avx512_inv;
            if (!fused_cmp && !direct_bool01) {
                MVReg cond = mat_op(c, &inst->operands[0], loc);
                emit(c, minst_make_2(MI_X64_TEST_RR, 1u, loc, mop_vreg_use(cond), mop_vreg_use(cond)));
            }

            if (is_fp) {
                if (avx512_scalar_fp) {
                    /* AVX-512VL branchless integer/general-cond scalar FP select:
                     * [setcc k_src;] kmovw k1, k_src; vmov{ss,sd} dst{k1}[{z}], ...
                     * Preserves EFLAGS across select for back-to-back selects on same cmp. */
                    c->last_flags_cmp_id = next_flags_id;
                    uint32_t sel_kind = (w == 4u) ? 8u : 9u;
                    MVReg k_src;
                    if (direct_bool01) {
                        k_src = mat_op(c, &inst->operands[0], loc);
                    } else {
                        MCond want_cc = avx512_inv ? pir_asm_invert_cond(sel_cond) : sel_cond;
                        k_src = new_gp(c, 4u);
                        emit(c, minst_make_2(MI_X64_SETCC, 4u, loc,
                            mop_vreg_def(k_src), mop_cond(want_cc)));
                    }
                    if (fv_zero || tv_zero) {
                        MVReg val = fv_zero ? tv : fv;
                        MInst km = minst_make_1(MI_X64_VPCMP_MASK, 4u, loc, mop_vreg_use(k_src));
                        km.aux_id    = sel_kind;
                        km.aux_lane2 = 3u; /* kmovw k1, r32 */
                        emit(c, km);
                        MInst mg = minst_make_2(MI_X64_VPCMP_MASK, w, loc,
                            mop_vreg_def(dst0), mop_vreg_use(val));
                        mg.aux_id    = sel_kind;
                        mg.aux_lane2 = 4u; /* zero-masked vmov{ss,sd} dst{k1}{z}, val, val */
                        emit(c, mg);
                    } else {
                        emit_copy(c, dst0, avx512_comm ? tv : fv, w, loc);
                        MInst km = minst_make_1(MI_X64_VPCMP_MASK, 4u, loc, mop_vreg_use(k_src));
                        km.aux_id    = sel_kind;
                        km.aux_lane2 = 3u; /* kmovw k1, r32 */
                        emit(c, km);
                        MInst mg = minst_make_2(MI_X64_VPCMP_MASK, w, loc,
                            mop_vreg_defuse(dst0), mop_vreg_use(avx512_comm ? fv : tv));
                        mg.aux_id    = sel_kind;
                        mg.aux_lane2 = 2u; /* masked merge dst{k1}, dst, tv (vmovss/vmovsd) */
                        emit(c, mg);
                    }
                    return true;
                }
                c->last_flags_cmp_id = PIR_INVALID_ID;
                if ((w == 4u || w == 8u) && has_vex) {
                    /* AVX / AVX2 branchless integer/general-cond scalar FP select:
                     * setcc tmp; neg tmp (0 / -1); vmovd/vmovq mask, tmp;
                     * emit_vec_select(16B) -> post-RA vpblendvb. */
                    MVReg m_gp = new_gp(c, w);
                    MVReg mask = new_fp(c, 16u);
                    emit(c, minst_make_2(MI_X64_SETCC, 4u, loc,
                        mop_vreg_def(m_gp), mop_cond(sel_cond)));
                    emit(c, minst_make_1(MI_X64_NEG, w, loc, mop_vreg_defuse(m_gp)));
                    emit(c, minst_make_2(MI_X64_MOV_G2X, w, loc,
                        mop_vreg_def(mask), mop_vreg_use(m_gp)));
                    emit_vec_select(c, dst0, mask, tv, fv, 16u, loc);
                    return true;
                }
                /* Baseline SSE2 fallback: tiny branch select diamond. */
                uint32_t t_blk = mfunc_new_block(c->mf, "fsel_t");
                uint32_t f_blk = mfunc_new_block(c->mf, "fsel_f");
                uint32_t d_blk = mfunc_new_block(c->mf, "fsel_d");
                emit(c, minst_make_2(MI_X64_JCC, 4u, loc, mop_cond(sel_cond), mop_block(t_blk)));
                emit(c, minst_make_1(MI_X64_JMP, 4u, loc, mop_block(f_blk)));
                mfunc_add_edge(c->mf, c->cur_mblk, t_blk);
                mfunc_add_edge(c->mf, c->cur_mblk, f_blk);

                c->cur_mblk = t_blk;
                emit_copy(c, dst0, tv, w, loc);
                emit(c, minst_make_1(MI_X64_JMP, 4u, loc, mop_block(d_blk)));
                mfunc_add_edge(c->mf, t_blk, d_blk);

                c->cur_mblk = f_blk;
                emit_copy(c, dst0, fv, w, loc);
                emit(c, minst_make_1(MI_X64_JMP, 4u, loc, mop_block(d_blk)));
                mfunc_add_edge(c->mf, f_blk, d_blk);

                c->cur_mblk = d_blk;
            } else {
                c->last_flags_cmp_id = next_flags_id;
                /* Commute cmovcc to tie dst to single-use loop-header param or dead local temp. */
                if (should_commute_select(c, inst, cur_pir_blk)) {
                    emit_copy(c, dst0, tv, w, loc);
                    emit(c, minst_make_3(MI_X64_CMOVCC, w, loc,
                        mop_vreg_defuse(dst0), mop_vreg_use(fv), mop_cond(pir_asm_invert_cond(sel_cond))));
                } else {
                    emit_copy(c, dst0, fv, w, loc);
                    emit(c, minst_make_3(MI_X64_CMOVCC, w, loc,
                        mop_vreg_defuse(dst0), mop_vreg_use(tv), mop_cond(sel_cond)));
                }
            }
            return true;
        }

        case PIR_OP_ZEXT:
        case PIR_OP_SEXT:
        case PIR_OP_TRUNC: {
            if (inst->op == PIR_OP_TRUNC && c->trunc_usub_root[iid]) {
                X64TruncUsubMatch um;
                if (try_match_x64_vec_trunc_usub_sat(c->fn, c->val_uses, c->inst_fused, NULL,
                                                     true, cur_pir_blk, inst, &um, NULL, NULL)) {
                    PirVecType dvt = inst->ty.u.vec;
                    uint8_t dvb = (uint8_t)(pir_vec_bits(dvt) / 8u);
                    PirScalarType del = pir_vec_elem_scalar(dvt);
                    MVReg ra = mat_op(c, &um.a_n, loc);
                    MVReg rb = MVREG_NONE;
                    if (um.b_kind == X64_USUB_B_VEC) {
                        rb = mat_op(c, &um.b_op, loc);
                    } else if (um.sub_b_val != PIR_INVALID_ID &&
                               c->usub_splat_vreg[um.sub_b_val] != MVREG_NONE) {
                        rb = c->usub_splat_vreg[um.sub_b_val];
                    } else {
                        rb = new_fp(c, dvb);
                        emit_x64_usub_narrow_b(c, rb, dvt,
                                               um.b_kind == X64_USUB_B_CONST, um.b_const,
                                               &um.b_op, um.b_scalar_bytes, um.b_need_clamp, loc);
                    }
                    MOpcode uop = (del == PIR_SCALAR_I8) ? MI_X64_PSUBUSB : MI_X64_PSUBUSW;
                    emit_vex_bin(c, uop, dvb, dst0, ra, rb, loc);
                    return true;
                }
            }
            PirType src_ty = inst->operands[0].type;
            MVReg src = mat_op(c, &inst->operands[0], loc);
            if (inst->ty.kind == PIR_TYPE_VECTOR) {
                PirVecType svt = src_ty.u.vec, dvt = inst->ty.u.vec;
                if ((inst->op == PIR_OP_ZEXT || inst->op == PIR_OP_SEXT) &&
                    try_emit_x64_vpmovx(c, dst0, src, inst->op, svt, dvt, loc)) {
                    return true;
                }
                if (inst->op == PIR_OP_TRUNC &&
                    try_emit_x64_vec_trunc(c, dst0, src, svt, dvt, loc)) {
                    return true;
                }
                /* Native baseline SSE2 sext/zext fast paths for 64<->128-bit casts */
                if (inst->op == PIR_OP_ZEXT &&
                    ((svt == PIR_VEC_V8I8  && dvt == PIR_VEC_V8I16) ||
                     (svt == PIR_VEC_V4I16 && dvt == PIR_VEC_V4I32) ||
                     (svt == PIR_VEC_V2I32 && dvt == PIR_VEC_V2I64))) {
                    MVReg z = new_fp(c, 16u);
                    emit(c, minst_make_1(MI_X64_PXOR, 16u, loc, mop_vreg_def(z)));
                    emit_copy(c, dst0, src, 16u, loc);
                    MOpcode uop = (svt == PIR_VEC_V8I8)  ? MI_X64_PUNPCKLBW
                                : (svt == PIR_VEC_V4I16) ? MI_X64_PUNPCKLWD : MI_X64_PUNPCKLDQ;
                    emit(c, minst_make_2(uop, 16u, loc, mop_vreg_defuse(dst0), mop_vreg_use(z)));
                    return true;
                }
                if (inst->op == PIR_OP_SEXT &&
                    ((svt == PIR_VEC_V8I8  && dvt == PIR_VEC_V8I16) ||
                     (svt == PIR_VEC_V4I16 && dvt == PIR_VEC_V4I32))) {
                    emit_copy(c, dst0, src, 16u, loc);
                    MOpcode uop = (svt == PIR_VEC_V8I8) ? MI_X64_PUNPCKLBW : MI_X64_PUNPCKLWD;
                    emit(c, minst_make_2(uop, 16u, loc, mop_vreg_defuse(dst0), mop_vreg_use(dst0)));
                    MInst sar = minst_make_2(MI_VEC_SAR, 16u, loc, mop_vreg_defuse(dst0),
                                             mop_imm((svt == PIR_VEC_V8I8) ? 8 : 16));
                    sar.arr = (svt == PIR_VEC_V8I8) ? MARR_8H : MARR_4S;
                    emit(c, sar);
                    return true;
                }
                if (inst->op == PIR_OP_SEXT && svt == PIR_VEC_V2I32 && dvt == PIR_VEC_V2I64) {
                    MVReg sign = new_fp(c, 16u);
                    emit_copy(c, sign, src, 16u, loc);
                    MInst sar = minst_make_2(MI_VEC_SAR, 16u, loc, mop_vreg_defuse(sign), mop_imm(31));
                    sar.arr = MARR_4S;
                    emit(c, sar);
                    emit_copy(c, dst0, src, 16u, loc);
                    emit(c, minst_make_2(MI_X64_PUNPCKLDQ, 16u, loc, mop_vreg_defuse(dst0), mop_vreg_use(sign)));
                    return true;
                }
                PirType sel_ty = pir_type_scalar(pir_vec_elem_scalar(svt));
                PirType del_ty = pir_type_scalar(pir_vec_elem_scalar(dvt));
                uint32_t lanes = pir_vec_lanes(dvt);
                uint8_t seb = pir_type_mem_bytes(sel_ty);
                uint8_t deb = pir_type_mem_bytes(del_ty);
                uint8_t svb = (uint8_t)(pir_vec_bits(svt) / 8u);
                uint8_t dvb = (uint8_t)(pir_vec_bits(dvt) / 8u);
                uint32_t ss = get_vec_tmp_slot(c, 0u, svb), sd = get_vec_tmp_slot(c, 1u, dvb);
                emit_vec_store_slot(c, src, ss, svb, loc);
                MVReg bs = emit_slot_addr(c, ss, 0, loc);
                MVReg bd = emit_slot_addr(c, sd, 0, loc);
                for (uint32_t l = 0u; l < lanes; ++l) {
                    MVReg ls = new_gp(c, seb == 8u ? 8u : 4u);
                    MInst ld = minst_make_3(MI_X64_MOV_RM, seb, loc,
                        mop_vreg_def(ls), mop_vreg_use(bs), mop_imm((int64_t)(l * seb)));
                    ld.is_signed = (inst->op == PIR_OP_SEXT);
                    emit(c, ld);
                    MVReg out_v = ls;
                    if (inst->op == PIR_OP_SEXT && deb == 8u && seb < 8u) {
                        out_v = new_gp(c, 8u);
                        MInst sx = minst_make(MI_X64_MOVSX, 8u, loc);
                        sx.aux_width = 4u; /* ls already sign-extended to 32-bit by movsx */
                        sx.op_count = 2u; sx.ops[0] = mop_vreg_def(out_v); sx.ops[1] = mop_vreg_use(ls);
                        emit(c, sx);
                    } else if (inst->op == PIR_OP_ZEXT && deb == 8u && seb == 4u) {
                        out_v = new_gp(c, 8u);
                        emit(c, minst_make_2(MI_X64_MOV_RR, 4u, loc, mop_vreg_def(out_v), mop_vreg_use(ls)));
                    }
                    emit(c, minst_make_3(MI_X64_MOV_MR, deb, loc,
                        mop_vreg_use(out_v), mop_vreg_use(bd), mop_imm((int64_t)(l * deb))));
                }
                emit_vec_load_slot(c, dst0, sd, dvb, loc);
                return true;
            }
            uint8_t dw = pir_type_vreg_bytes(inst->ty);
            if (inst->op == PIR_OP_TRUNC) {
                if (inst->ty.u.scalar == PIR_SCALAR_I8 || inst->ty.u.scalar == PIR_SCALAR_I16) {
                    emit_copy(c, dst0, src, 4u, loc);
                } else {
                    emit(c, minst_make_2(MI_X64_MOV_RR, 4u, loc, mop_vreg_def(dst0), mop_vreg_use(src)));
                }
            } else if (inst->op == PIR_OP_ZEXT) {
                if (src_ty.u.scalar == PIR_SCALAR_I8 || src_ty.u.scalar == PIR_SCALAR_I16) {
                    if (is_already_zext_subword(c, &inst->operands[0], src_ty)) {
                        emit_copy(c, dst0, src, dw, loc);
                    } else {
                        MInst e = minst_make_2(MI_X64_MOVZX, 4u, loc, mop_vreg_def(dst0), mop_vreg_use(src));
                        e.aux_width = (src_ty.u.scalar == PIR_SCALAR_I8) ? 1u : 2u;
                        emit(c, e);
                    }
                } else {
                    /* i32 -> i64 zero-ext: elide mov r32, r32 if producer already zero-extended to 64 bits! */
                    if (is_already_zext_i32(c, &inst->operands[0])) {
                        emit_copy(c, dst0, src, 8u, loc);
                    } else {
                        emit(c, minst_make_2(MI_X64_MOV_RR, 4u, loc, mop_vreg_def(dst0), mop_vreg_use(src)));
                    }
                }
            } else {
                MInst e = minst_make_2(MI_X64_MOVSX, dw, loc, mop_vreg_def(dst0), mop_vreg_use(src));
                e.aux_width = pir_type_mem_bytes(src_ty);
                emit(c, e);
            }
            return true;
        }

        case PIR_OP_FPEXT:
        case PIR_OP_FPTRUNC: {
            MVReg src = mat_op(c, &inst->operands[0], loc);
            if (inst->ty.kind == PIR_TYPE_VECTOR) {
                PirVecType svt = inst->operands[0].type.u.vec, dvt = inst->ty.u.vec;
                if ((inst->op == PIR_OP_FPEXT   && svt == PIR_VEC_V2F32 && dvt == PIR_VEC_V2F64) ||
                    (inst->op == PIR_OP_FPTRUNC && svt == PIR_VEC_V2F64 && dvt == PIR_VEC_V2F32)) {
                    MInst cv = minst_make_2(MI_VEC_CVT, (uint8_t)(pir_vec_bits(dvt) / 8u), loc,
                                            mop_vreg_def(dst0), mop_vreg_use(src));
                    cv.aux_id = (uint32_t)((inst->op == PIR_OP_FPEXT)
                                           ? PIR_VCVT_FPEXT_S2D : PIR_VCVT_FPTRUNC_D2S);
                    emit(c, cv);
                    return true;
                }
                uint32_t lanes = pir_vec_lanes(dvt);
                uint8_t svb = (uint8_t)(pir_vec_bits(svt) / 8u);
                uint8_t dvb = (uint8_t)(pir_vec_bits(dvt) / 8u);
                uint8_t sw  = (inst->op == PIR_OP_FPEXT) ? 4u : 8u;
                uint8_t dw  = (inst->op == PIR_OP_FPEXT) ? 8u : 4u;
                uint32_t ss = get_vec_tmp_slot(c, 0u, svb), sd = get_vec_tmp_slot(c, 1u, dvb);
                emit_vec_store_slot(c, src, ss, svb, loc);
                MVReg bs = emit_slot_addr(c, ss, 0, loc);
                MVReg bd = emit_slot_addr(c, sd, 0, loc);
                for (uint32_t l = 0u; l < lanes; ++l) {
                    MVReg ls = new_fp(c, sw), ld = new_fp(c, dw);
                    emit(c, minst_make_3(MI_X64_MOVX_RM, sw, loc,
                        mop_vreg_def(ls), mop_vreg_use(bs), mop_imm((int64_t)(l * sw))));
                    emit(c, minst_make_2(inst->op == PIR_OP_FPEXT ? MI_X64_CVTSS2SD : MI_X64_CVTSD2SS, dw, loc,
                        mop_vreg_def(ld), mop_vreg_use(ls)));
                    emit(c, minst_make_3(MI_X64_MOVX_MR, dw, loc,
                        mop_vreg_use(ld), mop_vreg_use(bd), mop_imm((int64_t)(l * dw))));
                }
                emit_vec_load_slot(c, dst0, sd, dvb, loc);
                return true;
            }
            MInst cv = minst_make(inst->op == PIR_OP_FPEXT ? MI_X64_CVTSS2SD : MI_X64_CVTSD2SS,
                                  pir_type_vreg_bytes(inst->ty), loc);
            cv.op_count = 2u; cv.ops[0] = mop_vreg_def(dst0); cv.ops[1] = mop_vreg_use(src);
            emit(c, cv);
            return true;
        }

        case PIR_OP_SITOFP:
        case PIR_OP_UITOFP: {
            bool is_s = (inst->op == PIR_OP_SITOFP);
            PirType src_ty = inst->operands[0].type;
            MVReg src = mat_op(c, &inst->operands[0], loc);
            if (inst->ty.kind == PIR_TYPE_VECTOR) {
                PirVecType svt = src_ty.u.vec, dvt = inst->ty.u.vec;
                if (is_s && ((svt == PIR_VEC_V4I32 && dvt == PIR_VEC_V4F32) ||
                             (svt == PIR_VEC_V8I32 && dvt == PIR_VEC_V8F32) ||
                             (svt == PIR_VEC_V16I32 && dvt == PIR_VEC_V16F32))) {
                    emit(c, minst_make_2(MI_X64_CVTDQ2PS, (uint8_t)(pir_vec_bits(dvt) / 8u), loc,
                        mop_vreg_def(dst0), mop_vreg_use(src)));
                    return true;
                }
                uint32_t lanes = pir_vec_lanes(dvt);
                PirType sel_ty = pir_type_scalar(pir_vec_elem_scalar(svt));
                PirType del_ty = pir_type_scalar(pir_vec_elem_scalar(dvt));
                uint8_t seb = pir_type_mem_bytes(sel_ty);
                uint8_t deb = pir_type_mem_bytes(del_ty);
                uint8_t svb = (uint8_t)(pir_vec_bits(svt) / 8u);
                uint8_t dvb = (uint8_t)(pir_vec_bits(dvt) / 8u);
                uint32_t ss = get_vec_tmp_slot(c, 0u, svb), sd = get_vec_tmp_slot(c, 1u, dvb);
                emit_vec_store_slot(c, src, ss, svb, loc);
                MVReg bs = emit_slot_addr(c, ss, 0, loc);
                MVReg bd = emit_slot_addr(c, sd, 0, loc);
                for (uint32_t l = 0u; l < lanes; ++l) {
                    MVReg ls = new_gp(c, seb == 8u ? 8u : 4u);
                    MInst ld = minst_make(MI_X64_MOV_RM, seb, loc);
                    ld.is_signed = is_s; ld.op_count = 3u;
                    ld.ops[0] = mop_vreg_def(ls); ld.ops[1] = mop_vreg_use(bs); ld.ops[2] = mop_imm((int64_t)(l * seb));
                    emit(c, ld);
                    MVReg lf = new_fp(c, deb);
                    if (is_s) {
                        MInst cv = minst_make(deb == 8u ? MI_X64_CVTSI2SD : MI_X64_CVTSI2SS, deb, loc);
                        cv.aux_width = (seb == 8u) ? 8u : 4u;
                        cv.op_count = 2u; cv.ops[0] = mop_vreg_def(lf); cv.ops[1] = mop_vreg_use(ls);
                        emit(c, cv);
                    } else {
                        emit_scalar_uitofp(c, lf, ls, sel_ty, del_ty, loc);
                    }
                    emit(c, minst_make_3(MI_X64_MOVX_MR, deb, loc,
                        mop_vreg_use(lf), mop_vreg_use(bd), mop_imm((int64_t)(l * deb))));
                }
                emit_vec_load_slot(c, dst0, sd, dvb, loc);
                return true;
            }
            if (is_s) {
                MVReg ns = normalize_int(c, src, src_ty, true, loc);
                uint8_t fw = pir_type_vreg_bytes(inst->ty);
                MInst cv = minst_make(fw == 8u ? MI_X64_CVTSI2SD : MI_X64_CVTSI2SS, fw, loc);
                cv.aux_width = pir_type_vreg_bytes(src_ty);
                cv.op_count = 2u; cv.ops[0] = mop_vreg_def(dst0); cv.ops[1] = mop_vreg_use(ns);
                emit(c, cv);
            } else {
                emit_scalar_uitofp(c, dst0, src, src_ty, inst->ty, loc);
            }
            return true;
        }

        case PIR_OP_FPTOSI:
        case PIR_OP_FPTOUI: {
            bool is_s = (inst->op == PIR_OP_FPTOSI);
            PirType src_ty = inst->operands[0].type;
            MVReg src = mat_op(c, &inst->operands[0], loc);
            if (inst->ty.kind == PIR_TYPE_VECTOR) {
                PirVecType svt = src_ty.u.vec, dvt = inst->ty.u.vec;
                if (is_s && ((svt == PIR_VEC_V4F32 && dvt == PIR_VEC_V4I32) ||
                             (svt == PIR_VEC_V8F32 && dvt == PIR_VEC_V8I32) ||
                             (svt == PIR_VEC_V16F32 && dvt == PIR_VEC_V16I32)) &&
                    (inst->flags & PIR_FLAG_UNSAFE) != 0u) {
                    emit(c, minst_make_2(MI_X64_CVTTPS2DQ, (uint8_t)(pir_vec_bits(dvt) / 8u), loc,
                        mop_vreg_def(dst0), mop_vreg_use(src)));
                    return true;
                }
                uint32_t lanes = pir_vec_lanes(dvt);
                PirType sel_ty = pir_type_scalar(pir_vec_elem_scalar(svt));
                PirType del_ty = pir_type_scalar(pir_vec_elem_scalar(dvt));
                uint8_t seb = pir_type_mem_bytes(sel_ty);
                uint8_t deb = pir_type_mem_bytes(del_ty);
                uint8_t svb = (uint8_t)(pir_vec_bits(svt) / 8u);
                uint8_t dvb = (uint8_t)(pir_vec_bits(dvt) / 8u);
                uint32_t ss = get_vec_tmp_slot(c, 0u, svb), sd = get_vec_tmp_slot(c, 1u, dvb);
                emit_vec_store_slot(c, src, ss, svb, loc);
                MVReg bs = emit_slot_addr(c, ss, 0, loc);
                MVReg bd = emit_slot_addr(c, sd, 0, loc);
                for (uint32_t l = 0u; l < lanes; ++l) {
                    MVReg ls = new_fp(c, seb);
                    emit(c, minst_make_3(MI_X64_MOVX_RM, seb, loc,
                        mop_vreg_def(ls), mop_vreg_use(bs), mop_imm((int64_t)(l * seb))));
                    MVReg li = new_gp(c, deb == 8u ? 8u : 4u);
                    emit_scalar_fptoi(c, li, ls, sel_ty, del_ty, is_s, inst->flags, loc);
                    emit(c, minst_make_3(MI_X64_MOV_MR, deb, loc,
                        mop_vreg_use(li), mop_vreg_use(bd), mop_imm((int64_t)(l * deb))));
                }
                emit_vec_load_slot(c, dst0, sd, dvb, loc);
                return true;
            }
            emit_scalar_fptoi(c, dst0, src, src_ty, inst->ty, is_s, inst->flags, loc);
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
                emit_copy(c, dst0, src, w, loc);
            } else if (src_rc == MREG_CLASS_GP && dst_rc == MREG_CLASS_FP) {
                emit(c, minst_make_2(MI_X64_MOV_G2X, w, loc, mop_vreg_def(dst0), mop_vreg_use(src)));
            } else {
                emit(c, minst_make_2(MI_X64_MOV_X2G, w, loc, mop_vreg_def(dst0), mop_vreg_use(src)));
            }
            return true;
        }

        case PIR_OP_PTRTOINT: {
            MVReg src = mat_op(c, &inst->operands[0], loc);
            uint8_t dw = pir_type_vreg_bytes(inst->ty);
            if (dw == 8u) {
                emit_copy(c, dst0, src, 8u, loc);
            } else {
                emit(c, minst_make_2(MI_X64_MOV_RR, dw, loc, mop_vreg_def(dst0), mop_vreg_use(src)));
            }
            return true;
        }

        case PIR_OP_INTTOPTR:
        case PIR_OP_ADDRSPACECAST: {
            MVReg src = mat_op(c, &inst->operands[0], loc);
            PirType sty = inst->operands[0].type;
            uint8_t sw = pir_type_vreg_bytes(sty);
            if (sw == 8u) {
                emit_copy(c, dst0, src, 8u, loc);
            } else if (inst->op == PIR_OP_INTTOPTR && sty.kind == PIR_TYPE_SCALAR &&
                       (sty.u.scalar == PIR_SCALAR_I8 || sty.u.scalar == PIR_SCALAR_I16)) {
                MVReg z = normalize_int(c, src, sty, false, loc);
                emit(c, minst_make_2(MI_X64_MOV_RR, 4u, loc, mop_vreg_def(dst0), mop_vreg_use(z)));
            } else if (sw == 4u && is_already_zext_i32(c, &inst->operands[0])) {
                emit_copy(c, dst0, src, 8u, loc);
            } else {
                emit(c, minst_make_2(MI_X64_MOV_RR, sw, loc, mop_vreg_def(dst0), mop_vreg_use(src)));
            }
            return true;
        }

        case PIR_OP_SPLAT: {
            if (c->usub_splat_dvt[iid] != PIR_VEC_NONE && inst->results[0] != PIR_INVALID_ID) {
                uint8_t fl = c->usub_splat_flags[iid];
                MVReg nb = c->usub_splat_vreg[inst->results[0]];
                emit_x64_usub_narrow_b(c, nb, c->usub_splat_dvt[iid],
                                       (fl & 4u) != 0u, c->usub_splat_cval[iid],
                                       &inst->operands[0], c->usub_splat_sb[iid],
                                       (fl & 2u) != 0u, loc);
                if ((fl & 1u) != 0u) return true;
            }
            if (c->wmul_splat_nvt[iid] != PIR_VEC_NONE && inst->results[0] != PIR_INVALID_ID) {
                MVReg nb = c->wmul_splat_vreg[inst->results[0]];
                emit_x64_wmul_splat_i16(c, nb, &inst->operands[0], loc);
                if (c->wmul_splat_skip_wide[iid]) return true;
            }
            MVReg s = mat_op(c, &inst->operands[0], loc);
            emit_vec_splat(c, dst0, s, inst->ty.u.vec, loc);
            return true;
        }

        case PIR_OP_EXTRACT: {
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
            uint32_t lanes = pir_vec_lanes(vt);
            uint8_t eb = pir_type_mem_bytes(pir_type_scalar(pir_vec_elem_scalar(vt)));
            uint8_t vb = (uint8_t)(pir_vec_bits(vt) / 8u);
            MVReg va = mat_op(c, &inst->operands[0], loc);
            MVReg vb_r = mat_op(c, &inst->operands[1], loc);

            if ((vb == 32u || vb == 64u) &&
                try_emit_x64_wide_shuffle(c, dst0, va, vb_r, inst, lanes, eb, vb, loc)) {
                return true;
            }

            /* Fast paths for 64-bit and 128-bit SSE2 shuffles (pshufd / punpcklqdq / psrldq+pslldq) */
            if (vb == 8u || vb == 16u) {
                bool all_a = true, all_b = true;
                for (uint32_t l = 0u; l < lanes; ++l) {
                    if (inst->shuffle_mask[l] >= lanes) all_a = false;
                    else                                all_b = false;
                }
                /* Single-source 4x32-bit, 2x64-bit, or 2x32-bit -> single pshufd (or copy if identity) */
                if ((all_a || all_b) &&
                    ((lanes == 4u && eb == 4u) || (lanes == 2u && (eb == 8u || eb == 4u)))) {
                    MVReg src_v = all_a ? va : vb_r;
                    bool is_ident = true;
                    for (uint32_t l = 0u; l < lanes; ++l) {
                        uint8_t m = (uint8_t)(inst->shuffle_mask[l] - (all_a ? 0u : lanes));
                        if (m != l) is_ident = false;
                    }
                    if (is_ident) {
                        emit_copy(c, dst0, src_v, vb, loc);
                        return true;
                    }
                    uint8_t imm = 0u;
                    if (lanes == 4u) {
                        for (uint32_t l = 0u; l < 4u; ++l) {
                            uint8_t m = (uint8_t)(inst->shuffle_mask[l] - (all_a ? 0u : 4u)) & 3u;
                            imm |= (uint8_t)(m << (l * 2u));
                        }
                    } else if (eb == 8u) {
                        uint8_t m0 = (uint8_t)(inst->shuffle_mask[0] - (all_a ? 0u : 2u)) & 1u;
                        uint8_t m1 = (uint8_t)(inst->shuffle_mask[1] - (all_a ? 0u : 2u)) & 1u;
                        imm = (uint8_t)((m0 * 2u) | ((m0 * 2u + 1u) << 2u) |
                                        ((m1 * 2u) << 4u) | ((m1 * 2u + 1u) << 6u));
                    } else {
                        uint8_t m0 = (uint8_t)(inst->shuffle_mask[0] - (all_a ? 0u : 2u)) & 1u;
                        uint8_t m1 = (uint8_t)(inst->shuffle_mask[1] - (all_a ? 0u : 2u)) & 1u;
                        imm = (uint8_t)(m0 | (m1 << 2u));
                    }
                    MInst sh = minst_make_2(MI_X64_PSHUFD, 16u, loc,
                                            mop_vreg_def(dst0), mop_vreg_use(src_v));
                    sh.aux_width = imm;
                    emit(c, sh);
                    return true;
                }
                /* 2-source 64-bit low/high-lane interleave/deinterleave -> punpcklqdq / punpckhqdq */
                if (lanes == 2u && eb == 8u) {
                    if (inst->shuffle_mask[0] == 0u && inst->shuffle_mask[1] == 2u) {
                        emit_copy(c, dst0, va, 16u, loc);
                        emit(c, minst_make_2(MI_X64_PUNPCKLQDQ, 16u, loc,
                                             mop_vreg_defuse(dst0), mop_vreg_use(vb_r)));
                        return true;
                    }
                    if (inst->shuffle_mask[0] == 2u && inst->shuffle_mask[1] == 0u) {
                        emit_copy(c, dst0, vb_r, 16u, loc);
                        emit(c, minst_make_2(MI_X64_PUNPCKLQDQ, 16u, loc,
                                             mop_vreg_defuse(dst0), mop_vreg_use(va)));
                        return true;
                    }
                    if (inst->shuffle_mask[0] == 1u && inst->shuffle_mask[1] == 3u) {
                        emit_copy(c, dst0, va, 16u, loc);
                        emit(c, minst_make_2(MI_X64_PUNPCKHQDQ, 16u, loc,
                                             mop_vreg_defuse(dst0), mop_vreg_use(vb_r)));
                        return true;
                    }
                    if (inst->shuffle_mask[0] == 3u && inst->shuffle_mask[1] == 1u) {
                        emit_copy(c, dst0, vb_r, 16u, loc);
                        emit(c, minst_make_2(MI_X64_PUNPCKHQDQ, 16u, loc,
                                             mop_vreg_defuse(dst0), mop_vreg_use(va)));
                        return true;
                    }
                }
                /* 2-source 2x32-bit (v2f32 / v2i32) -> unpcklps or shufps+pshufd */
                if (vb == 8u && lanes == 2u && eb == 4u) {
                    const uint8_t *m = inst->shuffle_mask;
                    if (m[0] == 0u && m[1] == 2u) {
                        emit_copy(c, dst0, va, 16u, loc);
                        emit(c, minst_make_2(MI_X64_UNPCKLPS, 16u, loc,
                                             mop_vreg_defuse(dst0), mop_vreg_use(vb_r)));
                        return true;
                    }
                    if (m[0] == 2u && m[1] == 0u) {
                        emit_copy(c, dst0, vb_r, 16u, loc);
                        emit(c, minst_make_2(MI_X64_UNPCKLPS, 16u, loc,
                                             mop_vreg_defuse(dst0), mop_vreg_use(va)));
                        return true;
                    }
                    MVReg s0 = (m[0] < 2u) ? va : vb_r;
                    MVReg s1 = (m[0] < 2u) ? vb_r : va;
                    uint8_t l0 = (uint8_t)(m[0] & 1u);
                    uint8_t l1 = (uint8_t)(m[1] & 1u);
                    uint8_t imm = (uint8_t)(l0 | (l0 << 2u) | (l1 << 4u) | (l1 << 6u));
                    MVReg t = new_fp(c, 16u);
                    emit_copy(c, t, s0, 16u, loc);
                    MInst sh = minst_make_2(MI_X64_SHUFPS, 16u, loc,
                                            mop_vreg_defuse(t), mop_vreg_use(s1));
                    sh.aux_width = imm;
                    emit(c, sh);
                    MInst ps = minst_make_2(MI_X64_PSHUFD, 16u, loc,
                                            mop_vreg_def(dst0), mop_vreg_use(t));
                    ps.aux_width = 0x08u; /* lanes [0, 2, 0, 0] */
                    emit(c, ps);
                    return true;
                }
                /* AVX2 128-bit in-place 32b/64b blend -> single vpblendd (all eb). */
                if (!all_a && !all_b && vb == 16u &&
                    try_emit_x64_vpblendd(c, dst0, va, vb_r, inst->shuffle_mask, lanes, eb, 16u, loc)) {
                    return true;
                }
                /* 2-source 4x32-bit deinterleave/interleave/blend -> 1-2 insns (zero stack traffic). */
                if (vb == 16u && lanes == 4u && eb == 4u) {
                    emit_x64_128_shuf4x32(c, dst0, va, vb_r, inst->shuffle_mask, loc);
                    return true;
                }
                /* Cyclic rotation or 2-source concat-extract (loop_vec reduction shuffles!) */
                uint8_t m0 = inst->shuffle_mask[0];
                uint8_t rot = (m0 < lanes) ? m0 : (uint8_t)(m0 - lanes);
                bool is_rot_a = true, is_rot_b = true, is_cat_ab = true, is_cat_ba = true;
                for (uint32_t l = 0u; l < lanes; ++l) {
                    uint8_t m = inst->shuffle_mask[l];
                    uint32_t exp_rot = (l + rot) % lanes;
                    if (m != exp_rot)         is_rot_a = false;
                    if (m != lanes + exp_rot) is_rot_b = false;
                    if (m != l + rot)         is_cat_ab = false;
                    uint32_t exp_ba = (l + rot < lanes) ? (lanes + l + rot) : (l + rot - lanes);
                    if (m != exp_ba)          is_cat_ba = false;
                }
                if (rot == 0u && (is_rot_a || is_rot_b)) {
                    emit_copy(c, dst0, is_rot_a ? va : vb_r, vb, loc);
                    return true;
                }
                if (rot > 0u && rot < lanes && (is_rot_a || is_rot_b || is_cat_ab || is_cat_ba)) {
                    uint8_t k = (uint8_t)(rot * eb);
                    MVReg sn = is_rot_a ? va : is_rot_b ? vb_r : is_cat_ab ? va : vb_r;
                    MVReg sm = is_rot_a ? va : is_rot_b ? vb_r : is_cat_ab ? vb_r : va;
                    if (vb == 16u) {
                        if ((is_rot_a || is_rot_b) && (k % 4u) == 0u) {
                            /* 4B/8B/12B cyclic rotation of 16B vector -> single pshufd! */
                            uint8_t imm = (k == 4u) ? 0x39u : (k == 8u) ? 0x4Eu : 0x93u;
                            MInst sh = minst_make_2(MI_X64_PSHUFD, 16u, loc,
                                                    mop_vreg_def(dst0), mop_vreg_use(sn));
                            sh.aux_width = imm;
                            emit(c, sh);
                            return true;
                        }
                        /* Byte-shift rotate/concat: psrldq(sn, k) | pslldq(sm, 16 - k) */
                        MVReg hi_v = new_fp(c, 16u);
                        emit_copy(c, hi_v, sm, 16u, loc);
                        MInst sl = minst_make_2(MI_VEC_SHL, 16u, loc, mop_vreg_defuse(hi_v),
                                                mop_imm((int64_t)(16u - k)));
                        sl.arr = MARR_16B;
                        emit(c, sl);
                        emit_copy(c, dst0, sn, 16u, loc);
                        MInst sr = minst_make_2(MI_VEC_SHR, 16u, loc, mop_vreg_defuse(dst0),
                                                mop_imm((int64_t)k));
                        sr.arr = MARR_16B;
                        emit(c, sr);
                        emit(c, minst_make_2(MI_X64_POR, 16u, loc,
                                             mop_vreg_defuse(dst0), mop_vreg_use(hi_v)));
                        return true;
                    } else {
                        /* 64-bit vector rotate/concat: punpcklqdq(sn, sm) + psrldq(k) (or pshufd for k==4) */
                        if ((is_rot_a || is_rot_b) && k == 4u) {
                            MInst sh = minst_make_2(MI_X64_PSHUFD, 16u, loc,
                                                    mop_vreg_def(dst0), mop_vreg_use(sn));
                            sh.aux_width = 0x01u; /* [1, 0, 0, 0] */
                            emit(c, sh);
                            return true;
                        }
                        MVReg t = new_fp(c, 16u);
                        emit_copy(c, t, sn, 16u, loc);
                        emit(c, minst_make_2(MI_X64_PUNPCKLQDQ, 16u, loc,
                                             mop_vreg_defuse(t), mop_vreg_use(sm)));
                        MInst sr = minst_make_2(MI_VEC_SHR, 16u, loc, mop_vreg_defuse(t),
                                                mop_imm((int64_t)k));
                        sr.arr = MARR_16B;
                        emit(c, sr);
                        emit_copy(c, dst0, t, 8u, loc);
                        return true;
                    }
                }
            }

            uint32_t sa = get_vec_tmp_slot(c, 0u, vb), sb = get_vec_tmp_slot(c, 1u, vb), sd = get_vec_tmp_slot(c, 2u, vb);
            emit_vec_store_slot(c, va, sa, vb, loc);
            emit_vec_store_slot(c, vb_r, sb, vb, loc);
            MVReg ba = emit_slot_addr(c, sa, 0, loc);
            MVReg bb = emit_slot_addr(c, sb, 0, loc);
            MVReg bd = emit_slot_addr(c, sd, 0, loc);
            for (uint32_t l = 0u; l < lanes; ++l) {
                uint8_t m = inst->shuffle_mask[l];
                MVReg src_b = (m < lanes) ? ba : bb;
                uint32_t sl = (m < lanes) ? m : (uint32_t)(m - lanes);
                MVReg tmp = new_gp(c, eb == 8u ? 8u : 4u);
                emit(c, minst_make_3(MI_X64_MOV_RM, eb, loc,
                    mop_vreg_def(tmp), mop_vreg_use(src_b), mop_imm((int64_t)(sl * eb))));
                emit(c, minst_make_3(MI_X64_MOV_MR, eb, loc,
                    mop_vreg_use(tmp), mop_vreg_use(bd), mop_imm((int64_t)(l * eb))));
            }
            emit_vec_load_slot(c, dst0, sd, vb, loc);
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
            MVReg sz64 = new_gp(c, 8u);
            if (inst->operands[0].type.u.scalar == PIR_SCALAR_I32) {
                emit(c, minst_make_2(MI_X64_MOV_RR, 4u, loc, mop_vreg_def(sz64), mop_vreg_use(sz)));
            } else {
                emit_copy(c, sz64, sz, 8u, loc);
            }
            uint64_t al = inst->align > 16u ? (uint64_t)inst->align : 16u;
            emit(c, minst_make_2(MI_X64_ADD_RI, 8u, loc, mop_vreg_defuse(sz64), mop_imm((int64_t)(al - 1u))));
            emit(c, minst_make_2(MI_X64_AND_RI, 8u, loc, mop_vreg_defuse(sz64), mop_imm(-(int64_t)al)));

            MVReg sp_v = new_gp(c, 8u);
            MInst gsp = minst_make(MI_X64_MOV_RSP, 8u, loc);
            gsp.aux_id = 0u; gsp.op_count = 1u; gsp.ops[0] = mop_vreg_def(sp_v);
            emit(c, gsp);
            emit(c, minst_make_2(MI_X64_SUB_RR, 8u, loc, mop_vreg_defuse(sp_v), mop_vreg_use(sz64)));
            if (al > 16u) {
                emit(c, minst_make_2(MI_X64_AND_RI, 8u, loc, mop_vreg_defuse(sp_v), mop_imm(-(int64_t)al)));
            }
            MInst ssp = minst_make(MI_X64_MOV_RSP, 8u, loc);
            ssp.aux_id = 2u; ssp.op_count = 1u; ssp.ops[0] = mop_vreg_use(sp_v);
            emit(c, ssp);
            emit_copy(c, dst0, sp_v, 8u, loc);
            return true;
        }

        case PIR_OP_STACKSAVE: {
            c->mf->has_alloca_dyn = true;
            MInst gsp = minst_make(MI_X64_MOV_RSP, 8u, loc);
            gsp.aux_id = 0u; gsp.op_count = 1u; gsp.ops[0] = mop_vreg_def(dst0);
            emit(c, gsp);
            return true;
        }

        case PIR_OP_STACKRESTORE: {
            c->mf->has_alloca_dyn = true;
            MVReg p = mat_op(c, &inst->operands[0], loc);
            MInst ssp = minst_make(MI_X64_MOV_RSP, 8u, loc);
            ssp.aux_id = 1u; ssp.op_count = 1u; ssp.ops[0] = mop_vreg_use(p);
            emit(c, ssp);
            return true;
        }

        case PIR_OP_PTR_ADD: {
            /* Direct [rbp + slot_off + disp] LEA when rooted at an alloca_ptr! */
            if (inst->results[0] != PIR_INVALID_ID &&
                c->val_slot_id[inst->results[0]] != UINT32_MAX) {
                emit(c, minst_make_3(MI_FRAME_ADDR, 8u, loc,
                    mop_vreg_def(dst0),
                    mop_slot(c->val_slot_id[inst->results[0]]),
                    mop_imm(c->val_slot_disp[inst->results[0]])));
                return true;
            }
            /* Direct [rip + sym + disp] LEA when rooted at a direct non-TLS global symbol! */
            if (inst->results[0] != PIR_INVALID_ID &&
                c->val_sym_name[inst->results[0]] != NULL) {
                emit(c, minst_make_2(MI_X64_SYM_ADDR, 8u, loc,
                    mop_vreg_def(dst0),
                    mop_sym(c->val_sym_name[inst->results[0]],
                            c->val_sym_disp[inst->results[0]], false, false, false)));
                return true;
            }
            MVReg base = mat_op(c, &inst->operands[0], loc);
            if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                int64_t off = (inst->ty.u.scalar == PIR_SCALAR_I32)
                              ? (int64_t)(int32_t)pir_isel_eval_imm_u64(&inst->operands[1])
                              : (int64_t)pir_isel_eval_imm_u64(&inst->operands[1]);
                if (off == 0) {
                    emit_copy(c, dst0, base, 8u, loc);
                    return true;
                }
                if (off >= INT32_MIN && off <= INT32_MAX) {
                    MInst lea = minst_make_3(MI_X64_LEA, 8u, loc,
                        mop_vreg_def(dst0), mop_vreg_use(base), mop_imm(off));
                    emit(c, lea);
                    return true;
                }
                MVReg oi = new_gp(c, 8u);
                emit_imm_gp(c, oi, (uint64_t)off, 8u, loc);
                MInst lea = minst_make_4(MI_X64_LEA_IDX, 8u, loc,
                    mop_vreg_def(dst0), mop_vreg_use(base), mop_vreg_use(oi), mop_imm(0));
                lea.aux_width = 0u;
                emit(c, lea);
                return true;
            }
            if (inst->ty.u.scalar == PIR_SCALAR_I64 && inst->operands[1].kind == PIR_OPER_VAL) {
                MVReg idx = MVREG_NONE;
                uint8_t sh = 0u;
                int64_t disp = 0;
                if (inst->operands[0].kind == PIR_OPER_VAL) {
                    PirValueId b0 = inst->operands[0].u.val;
                    if (x64_peel_const_base(c, b0, X64_DISP_COMB_MIN, X64_DISP_COMB_MAX,
                                            true, &b0, &disp)) {
                        base = c->val_vreg[b0];
                    }
                }
                unwrap_sib_index(c, inst->operands[1].u.val, &idx, &sh, &disp);
                MInst lea = minst_make_4(MI_X64_LEA_IDX, 8u, loc,
                    mop_vreg_def(dst0), mop_vreg_use(base), mop_vreg_use(idx), mop_imm(disp));
                lea.aux_width = sh;
                emit(c, lea);
                return true;
            }
            MVReg idx = mat_op(c, &inst->operands[1], loc);
            if (inst->ty.u.scalar == PIR_SCALAR_I32) {
                MVReg sx = new_gp(c, 8u);
                MInst e = minst_make(MI_X64_MOVSX, 8u, loc);
                e.aux_width = 4u; e.op_count = 2u; e.ops[0] = mop_vreg_def(sx); e.ops[1] = mop_vreg_use(idx);
                emit(c, e);
                idx = sx;
            }
            MInst lea = minst_make_4(MI_X64_LEA_IDX, 8u, loc,
                mop_vreg_def(dst0), mop_vreg_use(base), mop_vreg_use(idx), mop_imm(0));
            lea.aux_width = 0u;
            emit(c, lea);
            return true;
        }

        case PIR_OP_LOAD: {
            uint8_t mb = pir_type_mem_bytes(inst->ty);
            bool is_fp = (pir_type_rclass(inst->ty) == MREG_CLASS_FP);
            uint8_t sext_mode = c->load_sign_ext[iid];
            X64Addr addr;
            match_mem_addr(c, &inst->operands[0], &addr, loc);
            if (addr.is_slot) {
                MInst ld = minst_make_3(MI_LOAD_SLOT, mb, loc,
                    mop_vreg_def(dst0), mop_slot(addr.slot_id), mop_imm(addr.disp));
                ld.is_signed = (sext_mode != 0u);
                ld.aux_lane2 = (sext_mode == 2u) ? 8u : 0u;
                emit(c, ld);
            } else if (addr.has_idx) {
                MInst ld = minst_make_4(is_fp ? MI_X64_MOVX_RM_IDX : MI_X64_MOV_RM_IDX, mb, loc,
                    mop_vreg_def(dst0), mop_vreg_use(addr.base), mop_vreg_use(addr.idx), mop_imm(addr.disp));
                ld.aux_width = addr.shift;
                ld.is_signed = (sext_mode != 0u);
                ld.aux_lane2 = (sext_mode == 2u) ? 8u : 0u;
                if (is_fp) ld.aux_id = x64_movx_domain(inst->ty);
                emit(c, ld);
            } else {
                MInst ld = minst_make_3(is_fp ? MI_X64_MOVX_RM : MI_X64_MOV_RM, mb, loc,
                    mop_vreg_def(dst0), x64_addr_base_op(&addr), mop_imm(addr.disp));
                ld.is_signed = (sext_mode != 0u);
                ld.aux_lane2 = (sext_mode == 2u) ? 8u : 0u;
                if (is_fp) ld.aux_id = x64_movx_domain(inst->ty);
                emit(c, ld);
            }
            return true;
        }

        case PIR_OP_STORE: {
            uint8_t mb = pir_type_mem_bytes(inst->ty);
            bool is_fp = (pir_type_rclass(inst->ty) == MREG_CLASS_FP);
            X64Addr addr;
            match_mem_addr(c, &inst->operands[1], &addr, loc);

            if (c->memop_fold_op[iid] == 0) {
                const PirInst *bi = &c->fn->insts.data[c->fn->values.data[inst->operands[0].u.val].def_inst];
                MVReg val = mat_op(c, &bi->operands[0], loc);
                if (addr.is_slot) {
                    MVReg sp = new_gp(c, 8u);
                    emit(c, minst_make_3(MI_FRAME_ADDR, 8u, loc,
                        mop_vreg_def(sp), mop_slot(addr.slot_id), mop_imm(addr.disp)));
                    emit(c, minst_make_3(MI_X64_MOVBE_MR, mb, loc,
                        mop_vreg_use(val), mop_vreg_use(sp), mop_imm(0)));
                } else if (addr.has_idx) {
                    MInst st = minst_make_4(MI_X64_MOVBE_MR_IDX, mb, loc,
                        mop_vreg_use(val), mop_vreg_use(addr.base), mop_vreg_use(addr.idx), mop_imm(addr.disp));
                    st.aux_width = addr.shift;
                    emit(c, st);
                } else {
                    emit(c, minst_make_3(MI_X64_MOVBE_MR, mb, loc,
                        mop_vreg_use(val), x64_addr_base_op(&addr), mop_imm(addr.disp)));
                }
                return true;
            }

            /* Store-immediate fast path: mov [mem], imm32 (zero registers used!). */
            if (!is_fp && inst->operands[0].kind == PIR_OPER_IMM_INT) {
                uint64_t raw = pir_isel_eval_imm_u64(&inst->operands[0]);
                if (mb < 8u || fits_simm32(raw, 8u)) {
                    int64_t simm = (mb == 1u) ? (int64_t)(int8_t)raw
                                 : (mb == 2u) ? (int64_t)(int16_t)raw
                                 : (mb == 4u) ? (int64_t)(int32_t)raw : (int64_t)raw;
                    if (addr.is_slot) {
                        emit(c, minst_make_3(MI_STORE_SLOT, mb, loc,
                            mop_imm(simm), mop_slot(addr.slot_id), mop_imm(addr.disp)));
                    } else if (addr.has_idx) {
                        MInst st = minst_make_4(MI_X64_MOV_MI_IDX, mb, loc,
                            mop_imm(simm), mop_vreg_use(addr.base), mop_vreg_use(addr.idx), mop_imm(addr.disp));
                        st.aux_width = addr.shift;
                        emit(c, st);
                    } else {
                        emit(c, minst_make_3(MI_X64_MOV_MI, mb, loc,
                            mop_imm(simm), x64_addr_base_op(&addr), mop_imm(addr.disp)));
                    }
                    return true;
                }
            }

            MVReg val = mat_op(c, &inst->operands[0], loc);
            if (addr.is_slot) {
                emit(c, minst_make_3(MI_STORE_SLOT, mb, loc,
                    mop_vreg_use(val), mop_slot(addr.slot_id), mop_imm(addr.disp)));
            } else if (addr.has_idx) {
                MInst st = minst_make_4(is_fp ? MI_X64_MOVX_MR_IDX : MI_X64_MOV_MR_IDX, mb, loc,
                    mop_vreg_use(val), mop_vreg_use(addr.base), mop_vreg_use(addr.idx), mop_imm(addr.disp));
                st.aux_width = addr.shift;
                if (is_fp) st.aux_id = x64_movx_domain(inst->ty);
                emit(c, st);
            } else {
                MInst st = minst_make_3(is_fp ? MI_X64_MOVX_MR : MI_X64_MOV_MR, mb, loc,
                    mop_vreg_use(val), x64_addr_base_op(&addr), mop_imm(addr.disp));
                if (is_fp) st.aux_id = x64_movx_domain(inst->ty);
                emit(c, st);
            }
            return true;
        }

        case PIR_OP_ATOMIC_LOAD: {
            /* x86-64 TSO: aligned mov provides relaxed/acquire/seq_cst load semantics! */
            uint8_t mb = pir_type_mem_bytes(inst->ty);
            MVReg ptr = mat_op(c, &inst->operands[0], loc);
            emit(c, minst_make_3(MI_X64_MOV_RM, mb, loc, mop_vreg_def(dst0), mop_vreg_use(ptr), mop_imm(0)));
            return true;
        }

        case PIR_OP_ATOMIC_STORE: {
            uint8_t mb = pir_type_mem_bytes(inst->ty);
            MVReg val = mat_op(c, &inst->operands[0], loc);
            MVReg ptr = mat_op(c, &inst->operands[1], loc);
            emit(c, minst_make_3(MI_X64_MOV_MR, mb, loc, mop_vreg_use(val), mop_vreg_use(ptr), mop_imm(0)));
            if (inst->order == PIR_ORDER_SEQ_CST) {
                MInst mf = minst_make(MI_X64_MFENCE, 0u, loc);
                emit(c, mf);
            }
            return true;
        }

        case PIR_OP_ATOMIC_RMW: {
            uint8_t mb = pir_type_mem_bytes(inst->ty);
            uint8_t w  = pir_type_vreg_bytes(inst->ty);
            MVReg ptr = mat_op(c, &inst->operands[0], loc);
            MVReg val = mat_op(c, &inst->operands[1], loc);
            if (inst->rmw_op == PIR_RMW_ADD || inst->rmw_op == PIR_RMW_SUB ||
                inst->rmw_op == PIR_RMW_XCHG) {
                emit_copy(c, dst0, val, w, loc);
                if (inst->rmw_op == PIR_RMW_SUB) {
                    emit(c, minst_make_1(MI_X64_NEG, w, loc, mop_vreg_defuse(dst0)));
                }
                MInst rmw = minst_make_2(MI_X64_ATOMIC_RMW, mb, loc, mop_vreg_defuse(dst0), mop_vreg_use(ptr));
                rmw.aux_id   = (uint32_t)inst->rmw_op;
                rmw.aux_id2  = (uint32_t)inst->order;
                emit(c, rmw);
                if (mb < 4u) {
                    MVReg zx = new_gp(c, 4u);
                    MInst z = minst_make(MI_X64_MOVZX, 4u, loc);
                    z.aux_width = mb; z.op_count = 2u; z.ops[0] = mop_vreg_def(zx); z.ops[1] = mop_vreg_use(dst0);
                    emit(c, z);
                    emit_copy(c, dst0, zx, 4u, loc);
                }
            } else {
                /* AND / OR / XOR via lock cmpxchg loop using fixed rax + fixed early-clobber rcx */
                MOperand rcx_ec = mop_preg_def(X64_RCX);
                rcx_ec.is_early_clobber = true;
                MInst rmw = minst_make_4(MI_X64_ATOMIC_RMW, mb, loc,
                    mop_vreg_use(ptr), mop_vreg_use(val), mop_preg_defuse(X64_RAX), rcx_ec);
                rmw.aux_id   = (uint32_t)inst->rmw_op;
                rmw.aux_id2  = (uint32_t)inst->order;
                emit(c, rmw);
                emit(c, minst_make_2(MI_COPY, w, loc, mop_vreg_def(dst0), mop_preg_use(X64_RAX)));
                if (mb < 4u) {
                    MVReg zx = new_gp(c, 4u);
                    MInst z = minst_make(MI_X64_MOVZX, 4u, loc);
                    z.aux_width = mb; z.op_count = 2u; z.ops[0] = mop_vreg_def(zx); z.ops[1] = mop_vreg_use(dst0);
                    emit(c, z);
                    emit_copy(c, dst0, zx, 4u, loc);
                }
            }
            return true;
        }

        case PIR_OP_ATOMIC_CMPXCHG: {
            uint8_t mb = pir_type_mem_bytes(inst->ty);
            uint8_t w  = pir_type_vreg_bytes(inst->ty);
            MVReg ptr = mat_op(c, &inst->operands[0], loc);
            MVReg exp = normalize_int(c, mat_op(c, &inst->operands[1], loc), inst->ty, false, loc);
            MVReg des = mat_op(c, &inst->operands[2], loc);

            emit(c, minst_make_2(MI_COPY, w, loc, mop_preg_def(X64_RAX), mop_vreg_use(exp)));

            MInst cas = minst_make(MI_X64_ATOMIC_CAS, mb, loc);
            cas.aux_id   = (uint32_t)inst->order;
            cas.aux_id2  = (uint32_t)inst->fail_order;
            cas.op_count = 4u;
            cas.ops[0]   = mop_vreg_def(dst1); /* dst_ok (written by sete AFTER cmpxchg reads ptr/des) */
            cas.ops[1]   = mop_vreg_use(ptr);
            cas.ops[2]   = mop_vreg_use(des);
            cas.ops[3]   = mop_preg_defuse(X64_RAX);
            emit(c, cas);

            emit(c, minst_make_2(MI_COPY, w, loc, mop_vreg_def(dst0), mop_preg_use(X64_RAX)));
            return true;
        }

        case PIR_OP_FENCE: {
            if (inst->order == PIR_ORDER_SEQ_CST) {
                MInst f = minst_make(MI_X64_MFENCE, 0u, loc);
                emit(c, f);
            }
            return true;
        }

        case PIR_OP_VA_START: {
            MVReg ap = mat_op(c, &inst->operands[0], loc);
            emit(c, minst_make_1(MI_VA_START, 8u, loc, mop_vreg_use(ap)));
            return true;
        }

        case PIR_OP_CALL: {
            /* Lower standard C abs/labs/llabs inline: mov dst, a; neg dst; cmovs dst, a. */
            if (inst->sig_id == PIR_INVALID_ID && inst->operand_count == 2u &&
                dst0 != MVREG_NONE && inst->results[1] == PIR_INVALID_ID &&
                inst->operands[0].kind == PIR_OPER_SYM && inst->operands[0].u.sym.is_func &&
                inst->operands[0].u.sym.offset == 0 &&
                inst->operands[0].u.sym.id < c->mod->funcs.len) {
                const PirFunction *callee = &c->mod->funcs.data[inst->operands[0].u.sym.id];
                if (!callee->is_defined && callee->cc == PIR_CC_C && !callee->is_variadic &&
                    callee->cabi_ret.kind == PIR_CABI_RET_NONE &&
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
                        emit_copy(c, dst0, a, w, loc);
                        emit(c, minst_make_1(MI_X64_NEG, w, loc, mop_vreg_defuse(dst0)));
                        emit(c, minst_make_3(MI_X64_CMOVCC, w, loc,
                            mop_vreg_defuse(dst0), mop_vreg_use(a), mop_cond(MCOND_MI)));
                        return true;
                    }
                }
            }
            /* Lower small constant-length memcpy/memset (<= 256 B) and memmove (<= 128 B) inline!
             * Load-all-then-store-all is 100% overlap-safe for memmove and keeps
             * LIR calls intact for --interp provenance/uninit checking. */
            bool is_copy = false, is_move = false, is_set = false;
            uint64_t nbytes = 0u, fill_v = 0u;
            if (is_inline_memop_call(c->mod, c->fn, inst, &is_copy, &is_move, &is_set, &nbytes, &fill_v)) {
                X64Addr dst_a;
                match_mem_addr(c, &inst->operands[1], &dst_a, loc);
                /* Keep <= 128B memops on 128-bit XMM so scalar functions do not
                 * pay AVX/AVX-512 upper-half transitions & vzeroupper at every call/ret;
                 * gate >128B ZMM on preferred vector width so x86-64-v4 stays on YMM. */
                uint16_t pref_vb = pir_target_prefer_vec_bits(c->target);
                uint8_t max_vw = (nbytes > 128u && pref_vb >= 512u) ? 64u
                               : (nbytes > 128u && pref_vb >= 256u) ? 32u
                               : 16u;
                if (is_copy && nbytes > 0u) {
                    X64Addr src_a;
                    match_mem_addr(c, &inst->operands[2], &src_a, loc);
                    uint8_t cw[16];
                    int64_t coff[16];
                    uint32_t nc = x64_pick_memop_chunks(nbytes, max_vw, cw, coff);
                    for (uint32_t k = 0u; k < nc; ++k) {
                        uint8_t w = cw[k];
                        bool fp = (w >= 16u);
                        MVReg tv = fp ? new_fp(c, w) : new_gp(c, w);
                        if (src_a.is_slot) {
                            emit(c, minst_make_3(MI_LOAD_SLOT, w, loc,
                                mop_vreg_def(tv), mop_slot(src_a.slot_id),
                                mop_imm(src_a.disp + coff[k])));
                        } else {
                            emit(c, minst_make_3(fp ? MI_X64_MOVX_RM : MI_X64_MOV_RM, w, loc,
                                mop_vreg_def(tv), x64_addr_base_op(&src_a),
                                mop_imm(src_a.disp + coff[k])));
                        }
                        if (dst_a.is_slot) {
                            emit(c, minst_make_3(MI_STORE_SLOT, w, loc,
                                mop_vreg_use(tv), mop_slot(dst_a.slot_id),
                                mop_imm(dst_a.disp + coff[k])));
                        } else {
                            emit(c, minst_make_3(fp ? MI_X64_MOVX_MR : MI_X64_MOV_MR, w, loc,
                                mop_vreg_use(tv), x64_addr_base_op(&dst_a),
                                mop_imm(dst_a.disp + coff[k])));
                        }
                    }
                } else if (is_move && nbytes > 0u) {
                    X64Addr src_a;
                    match_mem_addr(c, &inst->operands[2], &src_a, loc);
                    uint8_t cw[16];
                    int64_t coff[16];
                    uint32_t nc = x64_pick_memop_chunks(nbytes, max_vw, cw, coff);
                    MVReg tv[16];
                    for (uint32_t k = 0u; k < nc; ++k) {
                        uint8_t w = cw[k];
                        bool fp = (w >= 16u);
                        tv[k] = fp ? new_fp(c, w) : new_gp(c, w);
                        if (src_a.is_slot) {
                            emit(c, minst_make_3(MI_LOAD_SLOT, w, loc,
                                mop_vreg_def(tv[k]), mop_slot(src_a.slot_id),
                                mop_imm(src_a.disp + coff[k])));
                        } else {
                            emit(c, minst_make_3(fp ? MI_X64_MOVX_RM : MI_X64_MOV_RM, w, loc,
                                mop_vreg_def(tv[k]), x64_addr_base_op(&src_a),
                                mop_imm(src_a.disp + coff[k])));
                        }
                    }
                    for (uint32_t k = 0u; k < nc; ++k) {
                        bool fp = (cw[k] >= 16u);
                        if (dst_a.is_slot) {
                            emit(c, minst_make_3(MI_STORE_SLOT, cw[k], loc,
                                mop_vreg_use(tv[k]), mop_slot(dst_a.slot_id),
                                mop_imm(dst_a.disp + coff[k])));
                        } else {
                            emit(c, minst_make_3(fp ? MI_X64_MOVX_MR : MI_X64_MOV_MR, cw[k], loc,
                                mop_vreg_use(tv[k]), x64_addr_base_op(&dst_a),
                                mop_imm(dst_a.disp + coff[k])));
                        }
                    }
                } else if (is_set && nbytes > 0u) {
                    uint8_t b = (uint8_t)(fill_v & 0xFFu);
                    uint64_t rep = (uint64_t)b * UINT64_C(0x0101010101010101);
                    uint8_t cw[16];
                    int64_t coff[16];
                    uint32_t nc = x64_pick_memop_chunks(nbytes, max_vw, cw, coff);
                    uint8_t vec_w = (uint8_t)((cw[0] >= 16u) ? cw[0] : 0u);
                    bool need_gp_tail = false;
                    for (uint32_t k = 0u; k < nc; ++k) {
                        if (cw[k] == 8u && b != 0u && b != 0xFFu) {
                            need_gp_tail = true;
                            break;
                        }
                    }
                    bool need_fv = need_gp_tail || (vec_w > 0u && b != 0u && b != 0xFFu);
                    MVReg fv = MVREG_NONE;
                    MVReg vv = MVREG_NONE;
                    if (need_fv) {
                        fv = new_gp(c, 8u);
                        emit_imm_gp(c, fv, rep, 8u, loc);
                    }
                    if (vec_w > 0u) {
                        vv = new_fp(c, vec_w);
                        if (b == 0u) {
                            emit(c, minst_make_1(MI_X64_PXOR, vec_w, loc, mop_vreg_def(vv)));
                        } else if (b == 0xFFu) {
                            emit_vec_all_ones(c, vv, vec_w, loc);
                        } else if (vec_w >= 32u) {
                            MVReg v0 = new_fp(c, 16u);
                            emit(c, minst_make_2(MI_X64_MOV_G2X, 8u, loc,
                                mop_vreg_def(v0), mop_vreg_use(fv)));
                            MInst br = minst_make_2(MI_X64_VPBROADCAST, vec_w, loc,
                                mop_vreg_def(vv), mop_vreg_use(v0));
                            br.aux_width = 8u;
                            emit(c, br);
                        } else {
                            emit(c, minst_make_2(MI_X64_MOV_G2X, 8u, loc,
                                mop_vreg_def(vv), mop_vreg_use(fv)));
                            emit(c, minst_make_2(MI_X64_PUNPCKLQDQ, 16u, loc,
                                mop_vreg_defuse(vv), mop_vreg_use(vv)));
                        }
                    }
                    for (uint32_t k = 0u; k < nc; ++k) {
                        uint8_t w = cw[k];
                        int64_t off = dst_a.disp + coff[k];
                        if (w >= 16u) {
                            if (dst_a.is_slot) {
                                emit(c, minst_make_3(MI_STORE_SLOT, w, loc,
                                    mop_vreg_use(vv), mop_slot(dst_a.slot_id), mop_imm(off)));
                            } else {
                                emit(c, minst_make_3(MI_X64_MOVX_MR, w, loc,
                                    mop_vreg_use(vv), x64_addr_base_op(&dst_a), mop_imm(off)));
                            }
                        } else if (w < 8u || b == 0u || b == 0xFFu) {
                            int64_t simm = (w == 1u) ? (int64_t)(int8_t)rep
                                         : (w == 2u) ? (int64_t)(int16_t)rep
                                         : (w == 4u) ? (int64_t)(int32_t)rep
                                                     : (b == 0u ? 0 : -1);
                            if (dst_a.is_slot) {
                                emit(c, minst_make_3(MI_STORE_SLOT, w, loc,
                                    mop_imm(simm), mop_slot(dst_a.slot_id), mop_imm(off)));
                            } else {
                                emit(c, minst_make_3(MI_X64_MOV_MI, w, loc,
                                    mop_imm(simm), x64_addr_base_op(&dst_a), mop_imm(off)));
                            }
                        } else if (dst_a.is_slot) {
                            emit(c, minst_make_3(MI_STORE_SLOT, w, loc,
                                mop_vreg_use(fv), mop_slot(dst_a.slot_id), mop_imm(off)));
                        } else {
                            emit(c, minst_make_3(MI_X64_MOV_MR, w, loc,
                                mop_vreg_use(fv), x64_addr_base_op(&dst_a), mop_imm(off)));
                        }
                    }
                }
                if (dst0 != MVREG_NONE && c->val_uses[inst->results[0]] > 0u) {
                    if (dst_a.is_slot) {
                        emit(c, minst_make_3(MI_FRAME_ADDR, 8u, loc,
                            mop_vreg_def(dst0), mop_slot(dst_a.slot_id), mop_imm(dst_a.disp)));
                    } else if (dst_a.is_sym) {
                        emit(c, minst_make_2(MI_X64_SYM_ADDR, 8u, loc,
                            mop_vreg_def(dst0),
                            mop_sym(dst_a.sym_name, dst_a.disp, false, false, false)));
                    } else if (dst_a.disp != 0) {
                        emit(c, minst_make_3(MI_X64_LEA, 8u, loc,
                            mop_vreg_def(dst0), mop_vreg_use(dst_a.base), mop_imm(dst_a.disp)));
                    } else {
                        emit_copy(c, dst0, dst_a.base, 8u, loc);
                    }
                }
                return true;
            }
            emit_call_inst(c, inst, loc);
            return true;
        }

        case PIR_OP_CALL_INDIRECT:
            emit_call_inst(c, inst, loc);
            return true;

        case PIR_OP_JMP: {
            uint32_t pc_id = build_edge_pcopy(c, &inst->targets[0], loc);
            if (pc_id != UINT32_MAX) {
                MInst pc = minst_make(MI_PCOPY, 0u, loc);
                pc.aux_id = pc_id;
                emit(c, pc);
            }
            uint32_t dst_mblk = c->pir_to_mblk[inst->targets[0].target];
            emit(c, minst_make_1(MI_X64_JMP, 4u, loc, mop_block(dst_mblk)));
            mfunc_add_edge(c->mf, c->cur_mblk, dst_mblk);
            return true;
        }

        case PIR_OP_BR: {
            uint32_t true_mblk  = prepare_branch_edge(c, &inst->targets[0], loc);
            uint32_t false_mblk = prepare_branch_edge(c, &inst->targets[1], loc);

            bool fused = false;
            if (inst->operands[0].kind == PIR_OPER_VAL) {
                PirValueId cv = inst->operands[0].u.val;
                const PirValueDef *vd = &c->fn->values.data[cv];
                if (vd->def_inst != PIR_INVALID_ID && vd->def_block == cur_pir_blk) {
                    if (c->last_flags_cmp_id == vd->def_inst) {
                        /* Multi-use cmp immediately preceded br: SETCC preserved EFLAGS! */
                        emit(c, minst_make_2(MI_X64_JCC, 4u, loc,
                            mop_cond(c->last_flags_cond), mop_block(true_mblk)));
                        fused = true;
                    } else if (c->inst_fused[vd->def_inst]) {
                        const PirInst *ci = &c->fn->insts.data[vd->def_inst];
                        if (ci->op >= PIR_OP_CMP_EQ && ci->op <= PIR_OP_CMP_GE_U) {
                            MCond cc = emit_scalar_int_cmp_flags(c, ci, vd->def_inst, cur_pir_blk, loc);
                            emit(c, minst_make_2(MI_X64_JCC, 4u, loc,
                                mop_cond(cc), mop_block(true_mblk)));
                            fused = true;
                        } else if (ci->op >= PIR_OP_ADD_OVF_S && ci->op <= PIR_OP_MUL_OVF_U) {
                            MVReg dv = (ci->results[0] != PIR_INVALID_ID)
                                       ? c->val_vreg[ci->results[0]]
                                       : new_gp(c, pir_type_vreg_bytes(ci->ty));
                            MCond ov_cond = emit_scalar_ovf_core(c, ci->op, ci->ty,
                                &ci->operands[0], &ci->operands[1], dv, 0u, loc, false);
                            emit(c, minst_make_2(MI_X64_JCC, 4u, loc,
                                mop_cond(ov_cond), mop_block(true_mblk)));
                            fused = true;
                        } else if (ci->op >= PIR_OP_FCMP_OEQ && ci->op <= PIR_OP_FCMP_UGE) {
                            MCond fc_cond;
                            bool swap = false;
                            if (x64_fcmp_single(ci->op, &fc_cond, &swap)) {
                                emit_scalar_fp_ucomi(c, ci, vd->def_inst, swap, loc);
                                emit(c, minst_make_2(MI_X64_JCC, 4u, loc,
                                    mop_cond(fc_cond), mop_block(true_mblk)));
                                fused = true;
                            }
                        }
                    }
                }
            }
            if (!fused) {
                MVReg cond = mat_op(c, &inst->operands[0], loc);
                emit(c, minst_make_2(MI_X64_TEST_RR, 1u, loc, mop_vreg_use(cond), mop_vreg_use(cond)));
                emit(c, minst_make_2(MI_X64_JCC, 4u, loc, mop_cond(MCOND_NE), mop_block(true_mblk)));
            }
            emit(c, minst_make_1(MI_X64_JMP, 4u, loc, mop_block(false_mblk)));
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

            PirSwitchPlan plan = pir_target_plan_switch(c->target, inst);
            bool use_jtable = plan.use_jtable;
            bool jt_signed  = plan.use_signed;

            uint64_t sw_max_u = UINT64_MAX;
            uint32_t sw_bits  = 0u;
            if (use_jtable && inst->ty.kind == PIR_TYPE_SCALAR) {
                PirScalarType sc = inst->ty.u.scalar;
                sw_bits = (sc == PIR_SCALAR_I8)  ? 8u
                        : (sc == PIR_SCALAR_I16) ? 16u
                        : (sc == PIR_SCALAR_I32) ? 32u
                        : (sc == PIR_SCALAR_I64) ? 64u : 0u;
                if (sw_bits > 0u) {
                    uint64_t cur_mask = (sw_bits >= 64u) ? UINT64_MAX : ((UINT64_C(1) << sw_bits) - 1u);
                    sw_max_u = cur_mask;
                    PirOperand cur = inst->operands[0];
                    uint32_t cur_bits = sw_bits;
                    for (uint32_t depth = 0u; depth < 6u; ++depth) {
                        uint64_t cv = 0u;
                        if (eval_const_int_op(c->fn, &cur, &cv)) {
                            cv &= cur_mask;
                            if (cv < sw_max_u) sw_max_u = cv;
                            break;
                        }
                        if (cur.kind != PIR_OPER_VAL || cur.u.val >= c->fn->values.len) break;
                        PirInstId did = c->fn->values.data[cur.u.val].def_inst;
                        if (did == PIR_INVALID_ID || did >= c->fn->insts.len) break;
                        const PirInst *d = &c->fn->insts.data[did];
                        if (d->op == PIR_OP_COPY && d->operand_count >= 1u) {
                            cur = d->operands[0];
                            continue;
                        }
                        if (d->op == PIR_OP_ZEXT && d->operand_count >= 1u) {
                            PirType sty = (d->operands[0].kind == PIR_OPER_VAL &&
                                           d->operands[0].u.val < c->fn->values.len)
                                          ? c->fn->values.data[d->operands[0].u.val].type
                                          : d->operands[0].type;
                            uint32_t sbits = (sty.kind == PIR_TYPE_SCALAR)
                                           ? (sty.u.scalar == PIR_SCALAR_I8  ? 8u
                                            : sty.u.scalar == PIR_SCALAR_I16 ? 16u
                                            : sty.u.scalar == PIR_SCALAR_I32 ? 32u : 0u) : 0u;
                            if (sbits == 0u || sbits >= cur_bits) break;
                            uint64_t smask = (UINT64_C(1) << sbits) - 1u;
                            if (smask < sw_max_u) sw_max_u = smask;
                            cur = d->operands[0];
                            cur_bits = sbits;
                            cur_mask = smask;
                            continue;
                        }
                        if (d->op == PIR_OP_AND && d->operand_count == 2u) {
                            uint64_t m0 = 0u, m1 = 0u;
                            bool c0 = eval_const_int_op(c->fn, &d->operands[0], &m0);
                            bool c1 = eval_const_int_op(c->fn, &d->operands[1], &m1);
                            if (c0 && (m0 & cur_mask) < sw_max_u) sw_max_u = m0 & cur_mask;
                            if (c1 && (m1 & cur_mask) < sw_max_u) sw_max_u = m1 & cur_mask;
                            if (c1 && !c0) { cur = d->operands[0]; continue; }
                            if (c0 && !c1) { cur = d->operands[1]; continue; }
                            break;
                        }
                        if (d->op == PIR_OP_SHR && d->operand_count == 2u) {
                            uint64_t sh = 0u;
                            if (eval_const_int_op(c->fn, &d->operands[1], &sh)) {
                                sh &= cur_mask;
                                if (sh > 0u && sh < cur_bits) {
                                    uint64_t sm = (UINT64_C(1) << (cur_bits - (uint32_t)sh)) - 1u;
                                    if (sm < sw_max_u) sw_max_u = sm;
                                }
                            }
                            break;
                        }
                        if (d->op == PIR_OP_REM_U && d->operand_count == 2u) {
                            uint64_t dv = 0u;
                            if (eval_const_int_op(c->fn, &d->operands[1], &dv)) {
                                dv &= cur_mask;
                                if (dv > 0u && dv - 1u < sw_max_u) sw_max_u = dv - 1u;
                            }
                            break;
                        }
                        if ((d->op >= PIR_OP_CMP_EQ && d->op <= PIR_OP_CMP_GE_U) ||
                            (d->op >= PIR_OP_FCMP_OEQ && d->op <= PIR_OP_FCMP_UGE)) {
                            if (1u < sw_max_u) sw_max_u = 1u;
                            break;
                        }
                        break;
                    }
                    if (plan.min_val == 0 && plan.span > 0u) {
                        if (sw_max_u < (uint64_t)plan.span) {
                            if (jt_signed && sw_bits <= 8u && sw_max_u >= (UINT64_C(1) << (sw_bits - 1u))) {
                                plan.use_signed = false;
                                jt_signed = false;
                            }
                        } else if (sw_max_u < 256u && (sw_max_u + 1u) <= (uint64_t)plan.span * 2u) {
                            /* Pad dense u8 / small-mask table to [0, sw_max_u] to elide bounds check! */
                            plan.span = (uint32_t)(sw_max_u + 1u);
                            plan.use_signed = false;
                            jt_signed = false;
                        }
                    }
                }
            }

            MVReg raw_val = mat_op(c, &inst->operands[0], loc);
            bool need_norm = !(use_jtable && !jt_signed &&
                               is_already_zext_subword(c, &inst->operands[0], inst->ty));
            MVReg val = need_norm
                      ? normalize_int(c, raw_val, inst->ty, use_jtable && jt_signed, loc)
                      : raw_val;

            if (use_jtable) {
                uint32_t prev_jt_len = c->mf->jtables.len;
                uint32_t jt_id = pir_isel_build_jtable(c->mf, inst, &plan, def_mblk, case_mblks);
                if (jt_id >= prev_jt_len && plan.min_val == 0 && sw_max_u < (uint64_t)plan.span &&
                    (!jt_signed || (sw_bits > 1u && sw_max_u < (UINT64_C(1) << (sw_bits - 1u))))) {
                    c->mf->jtables.data[jt_id].skip_bounds_check = true;
                }

                MVReg val64 = val;
                if (w == 4u) {
                    val64 = new_gp(c, 8u);
                    if (jt_signed) {
                        MInst sx = minst_make_2(MI_X64_MOVSX, 8u, loc, mop_vreg_def(val64), mop_vreg_use(val));
                        sx.aux_width = 4u;
                        emit(c, sx);
                    } else if ((inst->ty.kind == PIR_TYPE_SCALAR &&
                                (inst->ty.u.scalar == PIR_SCALAR_I8 || inst->ty.u.scalar == PIR_SCALAR_I16)) ||
                               is_already_zext_i32(c, &inst->operands[0])) {
                        emit_copy(c, val64, val, 8u, loc);
                    } else {
                        emit(c, minst_make_2(MI_X64_MOV_RR, 4u, loc, mop_vreg_def(val64), mop_vreg_use(val)));
                    }
                }
                emit(c, minst_make_3(MI_X64_SWITCH_TBL, 8u, loc,
                    mop_vreg_use(val64), mop_jtable(jt_id), mop_block(def_mblk)));
                mfunc_add_edge(c->mf, c->cur_mblk, def_mblk);
                for (uint32_t i = 0u; i < nc; ++i) {
                    mfunc_add_edge(c->mf, c->cur_mblk, case_mblks[i]);
                }
            } else {
                for (uint32_t i = 0u; i < nc; ++i) {
                    uint64_t cv = pir_isel_switch_case_u64(&inst->switch_cases[i], inst->ty);
                    if (fits_simm32(cv, w)) {
                        emit(c, minst_make_2(MI_X64_CMP_RI, w, loc,
                            mop_vreg_use(val), mop_imm(sign_ext_imm(cv, w))));
                    } else {
                        MVReg cv_r = new_gp(c, w);
                        emit_imm_gp(c, cv_r, cv, w, loc);
                        emit(c, minst_make_2(MI_X64_CMP_RR, w, loc, mop_vreg_use(val), mop_vreg_use(cv_r)));
                    }
                    emit(c, minst_make_2(MI_X64_JCC, 4u, loc, mop_cond(MCOND_EQ), mop_block(case_mblks[i])));
                    mfunc_add_edge(c->mf, c->cur_mblk, case_mblks[i]);
                }
                emit(c, minst_make_1(MI_X64_JMP, 4u, loc, mop_block(def_mblk)));
                mfunc_add_edge(c->mf, c->cur_mblk, def_mblk);
            }
            free(case_mblks);
            return true;
        }

        case PIR_OP_RET: {
            if (c->fn->cabi_ret.kind == PIR_CABI_RET_SRET_RAX && c->sret_ptr_vreg != MVREG_NONE) {
                /* SysV AMD64 §3.2.3: sret callee MUST return hidden pointer in rax! */
                emit(c, minst_make_2(MI_COPY, 8u, loc, mop_preg_def(X64_RAX), mop_vreg_use(c->sret_ptr_vreg)));
                emit(c, minst_make_1(MI_X64_RET, 8u, loc, mop_preg_use(X64_RAX)));
            } else if (inst->operand_count >= 1u) {
                uint32_t nret = inst->operand_count;
                MVReg    rvs[4];
                MPReg    rregs[4];
                uint8_t  rws[4];
                bool     is_imm_gp[4] = { false, false, false, false };
                uint64_t imm_vals[4]  = { 0u, 0u, 0u, 0u };
                uint32_t gp_i = 0u, fp_i = 0u;
                for (uint32_t k = 0u; k < nret && k < 4u; ++k) {
                    PirType rty = pir_fn_ret_type(c->fn, k);
                    rws[k]   = pir_type_vreg_bytes(rty);
                    rregs[k] = (pir_type_rclass(rty) == MREG_CLASS_FP)
                               ? X64_XMM(fp_i++)
                               : ((gp_i++ == 0u) ? X64_RAX : X64_RDX);
                    const PirOperand *rop = &inst->operands[k];
                    if (rop->kind == PIR_OPER_IMM_INT && pir_type_rclass(rty) == MREG_CLASS_GP) {
                        uint64_t v = pir_isel_eval_imm_u64(rop);
                        if (nret == 1u && rty.kind == PIR_TYPE_SCALAR &&
                            (rty.u.scalar == PIR_SCALAR_I8 || rty.u.scalar == PIR_SCALAR_I16) &&
                            (c->fn->attrs & (PIR_FATTR_RET_SIGNEXT | PIR_FATTR_RET_ZEROEXT)) != 0u) {
                            bool sx = (c->fn->attrs & PIR_FATTR_RET_SIGNEXT) != 0u;
                            if (rty.u.scalar == PIR_SCALAR_I8) {
                                v = sx ? (uint64_t)(uint32_t)(int32_t)(int8_t)v : (v & 0xFFu);
                            } else {
                                v = sx ? (uint64_t)(uint32_t)(int32_t)(int16_t)v : (v & 0xFFFFu);
                            }
                        }
                        is_imm_gp[k] = true;
                        imm_vals[k]  = v;
                        rvs[k]       = MVREG_NONE;
                        continue;
                    }
                    MVReg rv = mat_op(c, rop, loc);
                    bool did_norm = false;
                    if (nret == 1u && rty.kind == PIR_TYPE_SCALAR &&
                        (rty.u.scalar == PIR_SCALAR_I8 || rty.u.scalar == PIR_SCALAR_I16) &&
                        (c->fn->attrs & (PIR_FATTR_RET_SIGNEXT | PIR_FATTR_RET_ZEROEXT)) != 0u) {
                        rv = normalize_int(c, rv, rty, (c->fn->attrs & PIR_FATTR_RET_SIGNEXT) != 0u, loc);
                        did_norm = true;
                    }
                    if (rv < c->mf->vregs.len && c->mf->vregs.data[rv].hint_preg == MREG_NONE &&
                        (did_norm || rop->kind != PIR_OPER_VAL ||
                         (rop->u.val < c->fn->values.len && c->val_uses[rop->u.val] == 1u))) {
                        c->mf->vregs.data[rv].hint_preg = rregs[k];
                    }
                    rvs[k] = rv;
                }
                for (uint32_t k = 0u; k < nret && k < 4u; ++k) {
                    if (is_imm_gp[k]) {
                        uint8_t mw = (rws[k] <= 4u) ? 4u : 8u;
                        uint64_t v = (mw == 4u) ? (imm_vals[k] & 0xFFFFFFFFu) : imm_vals[k];
                        MInst mi = minst_make_2(MI_X64_MOV_RI, mw, loc,
                                                mop_preg_def(rregs[k]), mop_imm((int64_t)v));
                        if (v == 0u) mi.aux_id = 1u;
                        emit(c, mi);
                    } else {
                        emit(c, minst_make_2(MI_COPY, rws[k], loc,
                                             mop_preg_def(rregs[k]), mop_vreg_use(rvs[k])));
                    }
                }
                MInst r = minst_make(MI_X64_RET, (nret == 1u) ? rws[0] : 8u, loc);
                r.op_count = (uint8_t)(nret <= 4u ? nret : 4u);
                for (uint32_t k = 0u; k < r.op_count; ++k) {
                    r.ops[k] = mop_preg_use(rregs[k]);
                }
                emit(c, r);
            } else {
                MInst r = minst_make(MI_X64_RET, 0u, loc);
                emit(c, r);
            }
            return true;
        }

        case PIR_OP_TRAP_IF: {
            MVReg cond = mat_op(c, &inst->operands[0], loc);
            emit(c, minst_make_2(MI_X64_TEST_RR, 1u, loc, mop_vreg_use(cond), mop_vreg_use(cond)));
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
            bool has_wide_reg_arg = false;
            if (nargs > 0u) {
                PirCallSigInfo csig;
                pir_isel_collect_call_sig(c->mod, inst, &csig);
                const PirParamDecl *cal_params = csig.params;
                uint32_t cal_param_count       = csig.param_count;
                if (is_ind && !cal_params && inst->sig_id < c->mod->sigs.len) {
                    cal_params      = c->mod->sigs.data[inst->sig_id].params;
                    cal_param_count = c->mod->sigs.data[inst->sig_id].param_count;
                }

                PirType   *arg_tys    = (PirType *)calloc(nargs, sizeof(PirType));
                uint32_t  *arg_aligns = (uint32_t *)calloc(nargs, sizeof(uint32_t));
                bool      *arg_fstk   = (bool *)calloc(nargs, sizeof(bool));
                X64ArgLoc *alocs      = (X64ArgLoc *)calloc(nargs, sizeof(X64ArgLoc));
                MVReg     *avregs     = (MVReg *)calloc(nargs, sizeof(MVReg));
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
                plan_call_args_x64(c->target, arg_tys, arg_aligns, NULL, NULL, arg_fstk,
                                   nargs, false, nargs, alocs, &out_stack, &gp_used, &fp_used);
                free(arg_fstk);

                /* 1. Store outgoing stack args directly into caller's incoming arg area. */
                for (uint32_t k = 0u; k < nargs; ++k) {
                    if (alocs[k].is_reg) continue;
                    uint8_t sw = alocs[k].mem_bytes;
                    MVReg sv = avregs[k];
                    if (pir_type_rclass(arg_tys[k]) == MREG_CLASS_GP && sw < 4u) {
                        sv = normalize_int(c, sv, arg_tys[k], false, loc);
                        sw = 4u;
                    }
                    MInst st = minst_make_2(MI_STORE_OUTARG, sw, loc,
                                            mop_vreg_use(sv), mop_imm(alocs[k].stack_off));
                    st.aux_id = 1u; /* Tailcall: store relative to caller's incoming arg base */
                    emit(c, st);
                }
                /* 2. Copy register arguments into ABI physical registers. */
                for (uint32_t k = 0u; k < nargs; ++k) {
                    if (!alocs[k].is_reg) continue;
                    uint8_t aw = pir_type_vreg_bytes(arg_tys[k]);
                    if (aw >= 32u) has_wide_reg_arg = true;
                    emit(c, minst_make_2(MI_COPY, aw, loc,
                        mop_preg_def(alocs[k].preg), mop_vreg_use(avregs[k])));
                }
                free(arg_tys);
                free(arg_aligns);
                free(alocs);
                free(avregs);
            }
            if (is_ind) {
                emit(c, minst_make_2(MI_COPY, 8u, loc, mop_preg_def(X64_SCRATCH_GP1), mop_vreg_use(fn_ptr_v)));
                MInst tj = minst_make_1(MI_X64_TAIL_JMP_IND, 8u, loc, mop_preg_use(X64_SCRATCH_GP1));
                tj.is_call   = true;
                tj.aux_width = has_wide_reg_arg ? 1u : 0u;
                emit(c, tj);
            } else {
                MInst tj = minst_make_1(MI_X64_TAIL_JMP, 8u, loc,
                    mop_sym(inst->operands[0].u.sym.name, 0, true, false, false));
                tj.is_call   = true;
                tj.aux_width = has_wide_reg_arg ? 1u : 0u;
                emit(c, tj);
            }
            return true;
        }

        case PIR_OP_TRAP:
        case PIR_OP_UNREACHABLE: {
            MInst u = minst_make(MI_X64_UD2, 4u, loc);
            emit(c, u);
            return true;
        }

        case PIR_OP_NEG: case PIR_OP_NOT: case PIR_OP_ABS:
        case PIR_OP_MIN_S: case PIR_OP_MIN_U: case PIR_OP_MAX_S: case PIR_OP_MAX_U:
        case PIR_OP_ADD_SAT_S: case PIR_OP_ADD_SAT_U:
        case PIR_OP_SUB_SAT_S: case PIR_OP_SUB_SAT_U:
        case PIR_OP_BITREV:
        case PIR_OP_FMIN: case PIR_OP_FMAX:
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
                           "x86-64 ISel encountered unlowered HIR opcode %u", (unsigned)inst->op);
            return false;
    }
    return false;
}

/* =========================================================================
 * Pre-Pass: Use Counts & Fusion Marking
 * ========================================================================= */

static void count_uses_in_ops(const PirOperand *ops, uint32_t n, uint32_t *uses) {
    for (uint32_t i = 0u; i < n; ++i) {
        if (ops[i].kind == PIR_OPER_VAL) uses[ops[i].u.val]++;
    }
}

static bool inst_may_write_mem_or_trap(const PirInst *ins) {
    if ((ins->flags & (PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U | PIR_FLAG_VOLATILE)) != 0u) {
        return true;
    }
    switch ((unsigned)ins->op) {
        case PIR_OP_STORE:
        case PIR_OP_ATOMIC_LOAD:
        case PIR_OP_ATOMIC_STORE:
        case PIR_OP_ATOMIC_RMW:
        case PIR_OP_ATOMIC_CMPXCHG:
        case PIR_OP_FENCE:
        case PIR_OP_CALL:
        case PIR_OP_CALL_INDIRECT:
        case PIR_OP_TAILCALL:
        case PIR_OP_TAILCALL_INDIRECT:
        case PIR_OP_ALLOCA_DYN:
        case PIR_OP_STACKRESTORE:
        case PIR_OP_VA_START:
        case PIR_OP_TRAP:
        case PIR_OP_TRAP_IF:
        case PIR_OP_UNREACHABLE:
            return true;
        case PIR_OP_DIV_S:
        case PIR_OP_DIV_U:
        case PIR_OP_REM_S:
        case PIR_OP_REM_U:
            return (ins->flags & PIR_FLAG_UNSAFE) == 0u;
        default:
            return false;
    }
}

static bool no_mem_write_between(const PirFunction *fn, const PirBlock *blk,
                                 uint32_t from_pos, uint32_t to_pos) {
    if (to_pos <= from_pos) return false;
    for (uint32_t k = from_pos + 1u; k < to_pos; ++k) {
        if (inst_may_write_mem_or_trap(&fn->insts.data[blk->insts.data[k]])) {
            return false;
        }
    }
    return true;
}

static void analyze_fusion(X64ISelCtx *c, const PirCfg *cfg) {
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

    /* Pass 1: Pre-allocate ALLOCA_PTR stack slots and track direct RIP-relative data
     * globals, propagating constant ptr_add offsets in RPO order so local and global
     * loads/stores/inline-memops address [rbp + slot_off + disp] or [rip + sym + disp]
     * directly with zero LEA overhead. */
    PirValueId *val_sym_root = (PirValueId *)malloc(((size_t)fn->values.len + 1u) * sizeof(PirValueId));
    if (!val_sym_root) abort();
    for (uint32_t v = 0u; v <= fn->values.len; ++v) val_sym_root[v] = PIR_INVALID_ID;

    for (uint32_t ri = 0u; ri < cfg->rpo_len; ++ri) {
        const PirBlock *blk = &fn->blocks.data[cfg->rpo[ri]];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            if (ins->op == PIR_OP_ALLOCA_PTR && ins->results[0] != PIR_INVALID_ID) {
                uint32_t sid = mfunc_add_slot(c->mf, ins->imm_u64, ins->align, false);
                c->val_slot_id[ins->results[0]]   = sid;
                c->val_slot_disp[ins->results[0]] = 0;
            } else if (ins->op == PIR_OP_ADDR && ins->results[0] != PIR_INVALID_ID &&
                       ins->operand_count == 1u && ins->operands[0].kind == PIR_OPER_SYM &&
                       sym_is_direct_rip(c, ins->operands[0].u.sym.name,
                                         ins->operands[0].u.sym.offset)) {
                c->val_sym_name[ins->results[0]] = ins->operands[0].u.sym.name;
                c->val_sym_disp[ins->results[0]] = ins->operands[0].u.sym.offset;
                val_sym_root[ins->results[0]]    = ins->results[0];
            } else if (ins->op == PIR_OP_PTR_ADD && ins->results[0] != PIR_INVALID_ID &&
                       ins->operands[1].kind == PIR_OPER_IMM_INT) {
                int64_t off = (ins->ty.u.scalar == PIR_SCALAR_I32)
                              ? (int64_t)(int32_t)pir_isel_eval_imm_u64(&ins->operands[1])
                              : (int64_t)pir_isel_eval_imm_u64(&ins->operands[1]);
                if (ins->operands[0].kind == PIR_OPER_VAL) {
                    PirValueId bv = ins->operands[0].u.val;
                    if (bv < fn->values.len && c->val_slot_id[bv] != UINT32_MAX) {
                        if (off >= INT32_MIN && off <= INT32_MAX) {
                            int64_t total = c->val_slot_disp[bv] + off;
                            if (total >= INT32_MIN && total <= INT32_MAX) {
                                c->val_slot_id[ins->results[0]]   = c->val_slot_id[bv];
                                c->val_slot_disp[ins->results[0]] = total;
                            }
                        }
                    } else if (bv < fn->values.len && c->val_sym_name[bv] != NULL &&
                               off >= -(INT64_C(1) << 29) && off <= (INT64_C(1) << 29)) {
                        int64_t total = c->val_sym_disp[bv] + off;
                        if (total >= -(INT64_C(1) << 29) && total <= (INT64_C(1) << 29)) {
                            c->val_sym_name[ins->results[0]] = c->val_sym_name[bv];
                            c->val_sym_disp[ins->results[0]] = total;
                            val_sym_root[ins->results[0]]    = val_sym_root[bv];
                        }
                    }
                } else if (ins->operands[0].kind == PIR_OPER_SYM &&
                           sym_is_direct_rip(c, ins->operands[0].u.sym.name,
                                             ins->operands[0].u.sym.offset) &&
                           off >= -(INT64_C(1) << 29) && off <= (INT64_C(1) << 29)) {
                    int64_t total = ins->operands[0].u.sym.offset + off;
                    if (total >= -(INT64_C(1) << 29) && total <= (INT64_C(1) << 29)) {
                        c->val_sym_name[ins->results[0]] = ins->operands[0].u.sym.name;
                        c->val_sym_disp[ins->results[0]] = total;
                    }
                }
            }
        }
    }

    /* Shared symbol-base addressing: x86-64 cannot encode [rip + sym + disp + idx*scale]
     * in one instruction. When a PIR_OP_ADDR root feeds offset ptr_add(root, disp) chains
     * used by indexed ptr_add.i64(..., idx) accesses (either >= 2 indexed accesses or a
     * cross-block offset ptr_add, e.g. unrolled 2D global array rows inside a loop), keep
     * the root PIR_OP_ADDR materialized ONCE in a GP base register (`lea rBase, [rip + sym]`)
     * so Pass B2 folds every offset ptr_add directly into `[rBase + idx*scale + disp]` with
     * zero inner-loop LEAs. */
    {
        uint32_t *sym_root_idx_uses    = (uint32_t *)calloc((size_t)fn->values.len + 1u, sizeof(uint32_t));
        bool     *sym_root_has_off_idx = (bool *)calloc((size_t)fn->values.len + 1u, sizeof(bool));
        bool     *sym_root_xblk_idx    = (bool *)calloc((size_t)fn->values.len + 1u, sizeof(bool));
        if (!sym_root_idx_uses || !sym_root_has_off_idx || !sym_root_xblk_idx) abort();
        bool any_demote = false;
        for (uint32_t ri = 0u; ri < cfg->rpo_len; ++ri) {
            const PirBlock *blk = &fn->blocks.data[cfg->rpo[ri]];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
                if (ins->op != PIR_OP_PTR_ADD ||
                    ins->operands[0].kind != PIR_OPER_VAL ||
                    ins->operands[1].kind != PIR_OPER_VAL ||
                    ins->ty.kind != PIR_TYPE_SCALAR ||
                    ins->ty.u.scalar != PIR_SCALAR_I64) {
                    continue;
                }
                PirValueId bv = ins->operands[0].u.val;
                if (bv >= fn->values.len || c->val_sym_name[bv] == NULL) continue;
                PirValueId root = val_sym_root[bv];
                if (root == PIR_INVALID_ID || root >= fn->values.len) continue;
                int64_t rel_disp = c->val_sym_disp[bv] - c->val_sym_disp[root];
                if (rel_disp < X64_DISP_COMB_MIN || rel_disp > X64_DISP_COMB_MAX) continue;
                sym_root_idx_uses[root]++;
                if (bv != root) {
                    sym_root_has_off_idx[root] = true;
                    if (fn->values.data[bv].def_block != fn->values.data[root].def_block) {
                        sym_root_xblk_idx[root] = true;
                    }
                    if (sym_root_idx_uses[root] >= 2u || sym_root_xblk_idx[root]) {
                        any_demote = true;
                    }
                } else if (sym_root_has_off_idx[root] && sym_root_idx_uses[root] >= 2u) {
                    any_demote = true;
                }
            }
        }
        if (any_demote) {
            for (uint32_t v = 0u; v < fn->values.len; ++v) {
                PirValueId root = val_sym_root[v];
                if (root != PIR_INVALID_ID && root < fn->values.len &&
                    sym_root_has_off_idx[root] &&
                    (sym_root_idx_uses[root] >= 2u || sym_root_xblk_idx[root])) {
                    c->val_sym_name[v] = NULL;
                    c->val_sym_disp[v] = 0;
                }
            }
        }
        free(sym_root_idx_uses);
        free(sym_root_has_off_idx);
        free(sym_root_xblk_idx);
    }
    free(val_sym_root);

    uint32_t *slot_ok_uses     = (uint32_t *)calloc((size_t)fn->values.len + 1u, sizeof(uint32_t));
    uint32_t *sym_ok_uses      = (uint32_t *)calloc((size_t)fn->values.len + 1u, sizeof(uint32_t));
    uint32_t *const_pa_ok_uses = (uint32_t *)calloc((size_t)fn->values.len + 1u, sizeof(uint32_t));
    uint8_t  *const_pa_is_base = (uint8_t *)calloc((size_t)fn->values.len + 1u, sizeof(uint8_t));
    bool     *const_pa_memop   = (bool *)calloc((size_t)fn->values.len + 1u, sizeof(bool));
    if (!slot_ok_uses || !sym_ok_uses || !const_pa_ok_uses || !const_pa_is_base || !const_pa_memop) abort();

    for (uint32_t ri = 0u; ri < cfg->rpo_len; ++ri) {
        const PirBlock *blk = &fn->blocks.data[cfg->rpo[ri]];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            if (ins->op == PIR_OP_PTR_ADD && ins->results[0] != PIR_INVALID_ID &&
                ins->operands[0].kind == PIR_OPER_VAL) {
                if (c->val_slot_id[ins->results[0]] != UINT32_MAX) {
                    /* Non-fused child ptr_add emits MI_FRAME_ADDR directly without parent vreg! */
                    slot_ok_uses[ins->operands[0].u.val]++;
                    continue;
                }
                if (c->val_sym_name[ins->results[0]] != NULL) {
                    /* Non-fused child ptr_add emits MI_X64_SYM_ADDR directly without parent vreg! */
                    sym_ok_uses[ins->operands[0].u.val]++;
                    continue;
                }
            }
            if (ins->op == PIR_OP_LOAD || ins->op == PIR_OP_STORE) {
                const PirOperand *pop = (ins->op == PIR_OP_LOAD) ? &ins->operands[0] : &ins->operands[1];
                if (pop->kind == PIR_OPER_VAL) {
                    PirValueId pv = pop->u.val;
                    if (c->val_slot_id[pv] != UINT32_MAX) {
                        slot_ok_uses[pv]++;
                    } else if (c->val_sym_name[pv] != NULL) {
                        sym_ok_uses[pv]++;
                    } else {
                        PirIselConstPtrChain chain;
                        pir_isel_trace_const_ptr_chain(fn, NULL, NULL, pv, INT32_MIN, INT32_MAX,
                                                       x64_ptr_stop_slot_sym, NULL, c, &chain);
                        if (chain.steps > 0u) {
                            const_pa_ok_uses[pv]++;
                            if (chain.base_val < fn->values.len) const_pa_is_base[chain.base_val] = 1u;
                        }
                    }
                }
                continue;
            }
            bool is_copy = false, is_move = false, is_set = false;
            if (is_inline_memop_call(c->mod, fn, ins, &is_copy, &is_move, &is_set, NULL, NULL)) {
                uint32_t nptrs = (is_copy || is_move) ? 2u : 1u;
                for (uint32_t pi = 0u; pi < nptrs; ++pi) {
                    const PirOperand *pop = &ins->operands[1u + pi];
                    if (pop->kind != PIR_OPER_VAL) continue;
                    PirValueId pv = pop->u.val;
                    if (c->val_slot_id[pv] != UINT32_MAX) {
                        if (c->val_slot_disp[pv] <= (int64_t)INT32_MAX - 256) {
                            slot_ok_uses[pv]++;
                        }
                    } else if (c->val_sym_name[pv] != NULL) {
                        sym_ok_uses[pv]++;
                    } else {
                        PirIselConstPtrChain chain;
                        pir_isel_trace_const_ptr_chain(fn, NULL, NULL, pv,
                                                       INT32_MIN, (int64_t)INT32_MAX - 256,
                                                       x64_ptr_stop_slot_sym, NULL, c, &chain);
                        if (chain.steps > 0u) {
                            const_pa_ok_uses[pv]++;
                            const_pa_memop[pv] = true;
                            if (chain.base_val < fn->values.len) const_pa_is_base[chain.base_val] = 1u;
                        }
                    }
                }
            }
        }
    }
    for (uint32_t ri = 0u; ri < cfg->rpo_len; ++ri) {
        const PirBlock *blk = &fn->blocks.data[cfg->rpo[ri]];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            const PirInst *ins = &fn->insts.data[iid];
            if ((ins->op == PIR_OP_ALLOCA_PTR || ins->op == PIR_OP_PTR_ADD) &&
                ins->results[0] != PIR_INVALID_ID &&
                c->val_slot_id[ins->results[0]] != UINT32_MAX &&
                c->val_uses[ins->results[0]] > 0u &&
                slot_ok_uses[ins->results[0]] == c->val_uses[ins->results[0]]) {
                c->inst_fused[iid] = true;
            } else if ((ins->op == PIR_OP_ADDR || ins->op == PIR_OP_PTR_ADD) &&
                       ins->results[0] != PIR_INVALID_ID &&
                       c->val_sym_name[ins->results[0]] != NULL &&
                       c->val_uses[ins->results[0]] > 0u &&
                       sym_ok_uses[ins->results[0]] == c->val_uses[ins->results[0]]) {
                c->inst_fused[iid] = true;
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
                    c->val_sym_name[ins->results[0]] == NULL &&
                    ins->operands[0].kind == PIR_OPER_VAL &&
                    ins->operands[1].kind == PIR_OPER_IMM_INT &&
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
    free(slot_ok_uses);
    free(sym_ok_uses);

    bool     *is_fusion_root = (bool *)calloc((size_t)fn->insts.len + 1u, sizeof(bool));
    bool     *cmp_no_memop   = (bool *)calloc((size_t)fn->insts.len + 1u, sizeof(bool));
    uint32_t *inst_pos       = (uint32_t *)calloc((size_t)fn->insts.len + 1u, sizeof(uint32_t));
    uint32_t *cmp_emit_pos   = (uint32_t *)calloc((size_t)fn->insts.len + 1u, sizeof(uint32_t));
    uint32_t *blk_uses       = (uint32_t *)calloc((size_t)fn->values.len + 1u, sizeof(uint32_t));
    uint32_t *fp_sel_uses    = (uint32_t *)calloc((size_t)fn->values.len + 1u, sizeof(uint32_t));
    uint32_t *shl_uses       = (uint32_t *)calloc((size_t)fn->values.len + 1u, sizeof(uint32_t));
    if (!is_fusion_root || !cmp_no_memop || !inst_pos || !cmp_emit_pos ||
        !blk_uses || !fp_sel_uses || !shl_uses) abort();
    bool has_avx512_vl = (c->target->caps.max_simd_bits >= 512u && c->target->caps.has_avx512_vl);
    bool has_vex_fp_sel = has_avx512_vl || pir_x64_use_vex(c->target);

    for (uint32_t ri = 0u; ri < cfg->rpo_len; ++ri) {
        PirBlockId bid = cfg->rpo[ri];
        const PirBlock *blk = &fn->blocks.data[bid];

        /* Linear pre-count of scalar SELECT condition uses + record block positions. */
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId jiid = blk->insts.data[j];
            inst_pos[jiid]     = j;
            cmp_emit_pos[jiid] = j;
            const PirInst *si = &fn->insts.data[jiid];
            if (si->op == PIR_OP_SELECT && si->ty.kind == PIR_TYPE_SCALAR &&
                si->operands[0].kind == PIR_OPER_VAL) {
                PirValueId cv = si->operands[0].u.val;
                if (cv < fn->values.len && fn->values.data[cv].def_block == bid) {
                    blk_uses[cv]++;
                    if (pir_type_rclass(si->ty) == MREG_CLASS_FP) {
                        fp_sel_uses[cv]++;
                    }
                }
            }
        }

        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            const PirInst *ins = &fn->insts.data[iid];

            if (ins->op == PIR_OP_BR && ins->operands[0].kind == PIR_OPER_VAL) {
                PirValueId cv = ins->operands[0].u.val;
                const PirValueDef *vd = &fn->values.data[cv];
                if (vd->def_inst != PIR_INVALID_ID && vd->def_block == bid && c->val_uses[cv] == 1u &&
                    !c->inst_fused[vd->def_inst] && !is_fusion_root[vd->def_inst]) {
                    const PirInst *prev = &fn->insts.data[vd->def_inst];
                    if (prev->ty.kind == PIR_TYPE_SCALAR) {
                        MCond dummy;
                        bool dswap;
                        if ((prev->op >= PIR_OP_CMP_EQ && prev->op <= PIR_OP_CMP_GE_U) ||
                            (prev->op >= PIR_OP_FCMP_OEQ && prev->op <= PIR_OP_FCMP_UGE &&
                             x64_fcmp_single(prev->op, &dummy, &dswap)) ||
                            (prev->op >= PIR_OP_ADD_OVF_S && prev->op <= PIR_OP_MUL_OVF_U &&
                             cv == prev->results[1] && j > 0u && blk->insts.data[j - 1u] == vd->def_inst)) {
                            c->inst_fused[vd->def_inst] = true;
                            cmp_emit_pos[vd->def_inst]  = j;
                            is_fusion_root[iid] = true;
                        }
                    }
                }
            }

            if (ins->op == PIR_OP_SELECT && ins->ty.kind == PIR_TYPE_SCALAR &&
                !is_fusion_root[iid] && ins->operands[0].kind == PIR_OPER_VAL) {
                PirValueId cv = ins->operands[0].u.val;
                const PirValueDef *vd = &fn->values.data[cv];
                if (vd->def_inst != PIR_INVALID_ID && vd->def_block == bid &&
                    c->val_uses[cv] >= 1u && c->val_uses[cv] <= 4u &&
                    !c->inst_fused[vd->def_inst] && !is_fusion_root[vd->def_inst] &&
                    blk_uses[cv] == c->val_uses[cv]) {
                    const PirInst *prev = &fn->insts.data[vd->def_inst];
                    if (prev->ty.kind == PIR_TYPE_SCALAR) {
                        MCond dummy;
                        bool dswap;
                        bool prev_is_fcmp = (prev->op >= PIR_OP_FCMP_OEQ && prev->op <= PIR_OP_FCMP_UGE);
                        bool vex_fp_sel = has_vex_fp_sel && prev_is_fcmp &&
                                          prev->operand_count == 2u &&
                                          (prev->ty.u.scalar == PIR_SCALAR_F32 ||
                                           prev->ty.u.scalar == PIR_SCALAR_F64) &&
                                          fp_sel_uses[cv] == c->val_uses[cv];
                        if ((prev->op >= PIR_OP_CMP_EQ && prev->op <= PIR_OP_CMP_GE_U) ||
                            (prev_is_fcmp && (x64_fcmp_single(prev->op, &dummy, &dswap) || vex_fp_sel))) {
                            c->inst_fused[vd->def_inst] = true;
                            cmp_emit_pos[vd->def_inst]  = j;
                            if (c->val_uses[cv] > 1u ||
                                (has_vex_fp_sel && prev_is_fcmp && fp_sel_uses[cv] > 0u)) {
                                cmp_no_memop[vd->def_inst] = true;
                            }
                            is_fusion_root[iid] = true;
                        }
                    }
                }
            }

            if (ins->op == PIR_OP_SELECT && ins->ty.kind == PIR_TYPE_VECTOR &&
                !c->inst_fused[iid] && !is_fusion_root[iid]) {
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
                    PirInstId mm_cmp_id = PIR_INVALID_ID;
                    if (try_match_x64_vec_usub_sat_select(fn, c->val_uses, c->inst_fused, is_fusion_root,
                                                          bid, ins, &us_a, &us_b, ufids, &unf)) {
                        for (uint32_t fi = 0u; fi < unf; ++fi) c->inst_fused[ufids[fi]] = true;
                        is_fusion_root[iid] = true;
                    } else if (try_match_x64_vec_minmax_select(c, bid, ins, &mm_cmp_id, NULL, NULL, NULL)) {
                        PirValueId mcv = ins->operands[0].u.val;
                        if (c->val_uses[mcv] == 1u &&
                            !c->inst_fused[mm_cmp_id] && !is_fusion_root[mm_cmp_id]) {
                            c->inst_fused[mm_cmp_id] = true;
                            is_fusion_root[iid] = true;
                        }
                    } else if (try_match_x64_avx512_masked_select(c, bid, ins, &mm_cmp_id,
                                                                  NULL, NULL, NULL) &&
                               !c->inst_fused[mm_cmp_id] && !is_fusion_root[mm_cmp_id]) {
                        c->inst_fused[mm_cmp_id] = true;
                        is_fusion_root[iid] = true;
                    }
                }
            }

            if (ins->op == PIR_OP_SUB && ins->ty.kind == PIR_TYPE_VECTOR &&
                !c->inst_fused[iid] && !is_fusion_root[iid]) {
                PirOperand us_a, us_b;
                PirInstId ufids[2];
                uint32_t unf = 0u;
                if (try_match_x64_vec_usub_sat_sub(fn, c->val_uses, c->inst_fused, is_fusion_root,
                                                   false, bid, ins, &us_a, &us_b, ufids, &unf)) {
                    for (uint32_t fi = 0u; fi < unf; ++fi) c->inst_fused[ufids[fi]] = true;
                    is_fusion_root[iid] = true;
                }
            }

            if (ins->op == PIR_OP_TRUNC && ins->ty.kind == PIR_TYPE_VECTOR &&
                !c->inst_fused[iid] && !is_fusion_root[iid]) {
                PirInstId tfids[6];
                uint32_t tnf = 0u;
                if (try_match_x64_vec_trunc_usub_sat(fn, c->val_uses, c->inst_fused, is_fusion_root,
                                                     false, bid, ins, NULL, tfids, &tnf)) {
                    for (uint32_t fi = 0u; fi < tnf; ++fi) c->inst_fused[tfids[fi]] = true;
                    is_fusion_root[iid]   = true;
                    c->trunc_usub_root[iid] = 1u;
                }
            }

            /* Fuse vector add -> [v]pmaddwd, or scalar add(base, zext(cmp)) -> cmp + adc dst, 0. */
            if (ins->op == PIR_OP_ADD && !c->inst_fused[iid] && !is_fusion_root[iid]) {
                if (ins->ty.kind == PIR_TYPE_VECTOR) {
                    X64PmaddPairMatch pm;
                    X64PmaddHaddMatch hm;
                    PirInstId pfids[8];
                    uint32_t pnf = 0u;
                    if (try_match_x64_pmaddwd_pair(fn, c->val_uses, c->inst_fused, is_fusion_root,
                                                   false, bid, ins, &pm, pfids, &pnf)) {
                        for (uint32_t fi = 0u; fi < pnf; ++fi) c->inst_fused[pfids[fi]] = true;
                        is_fusion_root[iid] = true;
                    } else if (try_match_x64_pmaddwd_hadd(fn, c->val_uses, c->inst_fused, is_fusion_root,
                                                          false, bid, ins, &hm, pfids, &pnf)) {
                        for (uint32_t fi = 0u; fi < pnf; ++fi) c->inst_fused[pfids[fi]] = true;
                        is_fusion_root[iid] = true;
                    }
                } else {
                    PirInstId zext_id = PIR_INVALID_ID, cmp_id = PIR_INVALID_ID;
                    PirInstId neg_xor_id = PIR_INVALID_ID;
                    PirOperand base_op;
                    bool swap_cmp = false;
                    if (try_match_adc_add(c, bid, ins, &zext_id, &cmp_id, &base_op, &swap_cmp) &&
                        !c->inst_fused[zext_id] && !is_fusion_root[zext_id] &&
                        !c->inst_fused[cmp_id]  && !is_fusion_root[cmp_id]) {
                        c->inst_fused[zext_id] = true;
                        c->inst_fused[cmp_id]  = true;
                        cmp_no_memop[cmp_id]   = true;
                        is_fusion_root[iid]    = true;
                    } else if (try_match_add_not1_neg(fn, bid, ins, &neg_xor_id, NULL) &&
                               !c->inst_fused[neg_xor_id] && !is_fusion_root[neg_xor_id]) {
                        PirValueId xv = fn->insts.data[neg_xor_id].results[0];
                        if (xv != PIR_INVALID_ID && xv < fn->values.len && c->val_uses[xv] == 1u) {
                            c->inst_fused[neg_xor_id] = true;
                            is_fusion_root[iid]       = true;
                        }
                    }
                }
            }

            /* Fuse sext.i32/i64(load.i8/i16/i32) in-place into movsx/movsxd load! */
            if (ins->op == PIR_OP_SEXT && ins->operand_count == 1u &&
                ins->results[0] != PIR_INVALID_ID &&
                ins->ty.kind == PIR_TYPE_SCALAR &&
                (ins->ty.u.scalar == PIR_SCALAR_I32 || ins->ty.u.scalar == PIR_SCALAR_I64) &&
                ins->operands[0].kind == PIR_OPER_VAL &&
                !c->inst_fused[iid] && !is_fusion_root[iid]) {
                PirValueId lv = ins->operands[0].u.val;
                if (lv < fn->values.len && c->val_uses[lv] == 1u) {
                    const PirValueDef *lvd = &fn->values.data[lv];
                    if (lvd->def_inst != PIR_INVALID_ID && lvd->def_block == bid &&
                        !c->inst_fused[lvd->def_inst]) {
                        const PirInst *li = &fn->insts.data[lvd->def_inst];
                        if (li->op == PIR_OP_LOAD && li->ty.kind == PIR_TYPE_SCALAR) {
                            PirScalarType lsc = li->ty.u.scalar;
                            if (ins->ty.u.scalar == PIR_SCALAR_I32 &&
                                (lsc == PIR_SCALAR_I8 || lsc == PIR_SCALAR_I16)) {
                                c->load_sign_ext[lvd->def_inst] = 1u;
                                c->inst_fused[iid] = true;
                                c->val_vreg[ins->results[0]] = c->val_vreg[lv];
                            } else if (ins->ty.u.scalar == PIR_SCALAR_I64 &&
                                       (lsc == PIR_SCALAR_I8 || lsc == PIR_SCALAR_I16 ||
                                        lsc == PIR_SCALAR_I32)) {
                                c->load_sign_ext[lvd->def_inst] = 2u;
                                c->inst_fused[iid] = true;
                                /* Redirect load to write directly into the 64-bit vreg! */
                                c->val_vreg[lv] = c->val_vreg[ins->results[0]];
                            }
                        }
                    }
                }
            }
        }

        /* Baseline SSE2: fuse standalone mul.v4i32(sext/zext(v4i16), sext/zext(v4i16) or splat(i16))
         * -> pmullw + pmulhw/pmulhuw + punpcklwd (after pmaddwd pair/hadd fusion). */
        if (!pir_x64_use_vex(c->target) && c->target->caps.max_simd_bits < 256u) {
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                PirInstId iid = blk->insts.data[j];
                if (c->inst_fused[iid] || is_fusion_root[iid]) continue;
                const PirInst *ins = &fn->insts.data[iid];
                if (ins->op != PIR_OP_MUL || ins->ty.kind != PIR_TYPE_VECTOR ||
                    ins->ty.u.vec != PIR_VEC_V4I32) continue;
                X64WmulMatch wm;
                if (try_match_x64_wmul_i16(fn, c->inst_fused, ins, true, &wm)) {
                    PirValueId evs[2] = { wm.ev0, wm.ev1 };
                    PirInstId efids[2];
                    uint32_t enf = 0u;
                    x64_collect_ext_fids(fn, c->val_uses, c->inst_fused, is_fusion_root,
                                         bid, evs, 2u, efids, &enf);
                    for (uint32_t fi = 0u; fi < enf; ++fi) c->inst_fused[efids[fi]] = true;
                    if (enf > 0u || wm.b_is_splat) {
                        is_fusion_root[iid] = true;
                    }
                }
            }
        }

        /* Fuse FMA + FNEG: peel same-block PIR_OP_FNEG operands into FMA3 sign bits
         * (vfmadd/vfmsub/vfnmadd/vfnmsub), and elide the fneg when all uses are peeled! */
        if (c->target->caps.has_hw_fma || c->target->caps.has_hw_vec_fma) {
            uint32_t *fneg_peels = NULL;
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                PirInstId iid = blk->insts.data[j];
                const PirInst *ins = &fn->insts.data[iid];
                if (ins->op != PIR_OP_FMA || ins->operand_count != 3u) continue;
                if (ins->ty.kind == PIR_TYPE_VECTOR && pir_vec_bits(ins->ty.u.vec) == 64u) continue;
                uint8_t sign = 0u, nmask = 0u;
                for (uint32_t k = 0u; k < 3u; ++k) {
                    if (ins->operands[k].kind != PIR_OPER_VAL) continue;
                    PirValueId fv = ins->operands[k].u.val;
                    if (fv >= fn->values.len) continue;
                    const PirValueDef *fvd = &fn->values.data[fv];
                    if (fvd->def_inst == PIR_INVALID_ID || fvd->def_block != bid) continue;
                    PirInstId nid = fvd->def_inst;
                    if (c->inst_fused[nid] || is_fusion_root[nid]) continue;
                    const PirInst *ni = &fn->insts.data[nid];
                    if (ni->op != PIR_OP_FNEG || ni->operand_count != 1u ||
                        !pir_type_eq(ni->ty, ins->ty)) continue;
                    if (!fneg_peels) {
                        fneg_peels = (uint32_t *)calloc((size_t)blk->insts.len, sizeof(uint32_t));
                        if (!fneg_peels) abort();
                    }
                    nmask |= (uint8_t)(1u << k);
                    sign  ^= (k < 2u) ? 2u : 1u;
                    fneg_peels[inst_pos[nid]]++;
                }
                c->fma_sign[iid]     = sign;
                c->fma_neg_mask[iid] = nmask;
                if (nmask != 0u) is_fusion_root[iid] = true;
            }
            if (fneg_peels) {
                for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                    if (fneg_peels[j] == 0u) continue;
                    PirInstId nid = blk->insts.data[j];
                    const PirInst *ni = &fn->insts.data[nid];
                    PirValueId rv = ni->results[0];
                    bool elided = (rv != PIR_INVALID_ID && rv < fn->values.len &&
                                   fneg_peels[j] == c->val_uses[rv]);
                    if (elided) {
                        c->inst_fused[nid] = true;
                    }
                    if (ni->operands[0].kind == PIR_OPER_VAL) {
                        PirValueId xv = ni->operands[0].u.val;
                        if (xv < fn->values.len) {
                            /* Each peeled FMA operand adds a direct use of xv;
                             * eliding the FNEG itself removes its 1 use of xv. */
                            c->val_uses[xv] += elided ? (fneg_peels[j] - 1u) : fneg_peels[j];
                        }
                    }
                }
                free(fneg_peels);
            }
        }

        /* Fuse cmp_eq/ne(and(shl(1, idx), mask), 0) / cmp_eq/ne(and(shr(mask, idx), 1), 0) -> bt,
         * and cmp_eq/ne(and(x, y), 0) -> single `test` instruction. */
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            const PirInst *ins = &fn->insts.data[iid];
            if (ins->op != PIR_OP_CMP_EQ && ins->op != PIR_OP_CMP_NE) continue;
            PirInstId and_id = PIR_INVALID_ID, sh_id = PIR_INVALID_ID;
            if (try_match_bt_cmp(fn, c->val_uses, bid, ins,
                                 &and_id, &sh_id, NULL, NULL, NULL, NULL) &&
                !c->inst_fused[and_id] && !is_fusion_root[and_id] &&
                !c->inst_fused[sh_id]  && !is_fusion_root[sh_id]) {
                c->inst_fused[and_id] = true;
                c->inst_fused[sh_id]  = true;
                cmp_no_memop[iid]     = true;
                continue;
            }
            PirOperand tx, ty_op;
            bool y_imm = false;
            int64_t timm = 0;
            uint8_t tw = 4u;
            if (try_match_test_and(fn, c->val_uses, bid, ins,
                                   &and_id, &tx, &ty_op, &y_imm, &timm, &tw) &&
                !c->inst_fused[and_id] && !is_fusion_root[and_id]) {
                c->inst_fused[and_id] = true;
                cmp_no_memop[iid]     = true;
            }
        }

        /* Fold single-use same-block non-volatile LOAD directly into x86-64 CISC memory-operand
         * ALU / CMP / scalar & VEX packed FP/SIMD / FMA3 instructions (only when no intervening
         * memory write or trap!). */
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            const PirInst *ins = &fn->insts.data[iid];
            if (ins->operand_count < 2u) continue;
            if ((ins->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) continue;

            int8_t try_ops[3] = { -1, -1, -1 };
            uint32_t ntry = 0u;
            bool is_int_alu = (ins->op == PIR_OP_ADD || ins->op == PIR_OP_SUB ||
                               ins->op == PIR_OP_MUL || ins->op == PIR_OP_AND ||
                               ins->op == PIR_OP_OR  || ins->op == PIR_OP_XOR);
            bool is_fp_alu  = (ins->op == PIR_OP_FADD || ins->op == PIR_OP_FSUB ||
                               ins->op == PIR_OP_FMUL || ins->op == PIR_OP_FDIV);
            bool is_fma     = (ins->op == PIR_OP_FMA &&
                               (c->target->caps.has_hw_fma || c->target->caps.has_hw_vec_fma) &&
                               ins->operand_count == 3u);
            bool is_icmp    = (ins->op >= PIR_OP_CMP_EQ && ins->op <= PIR_OP_CMP_GE_U);
            bool is_fcmp    = (ins->op >= PIR_OP_FCMP_OEQ && ins->op <= PIR_OP_FCMP_UGE);
            uint32_t eff_pos = j;

            if (is_fma) {
                if (c->inst_fused[iid]) continue;
                bool ok_ty = (ins->ty.kind == PIR_TYPE_SCALAR &&
                              (ins->ty.u.scalar == PIR_SCALAR_F32 || ins->ty.u.scalar == PIR_SCALAR_F64)) ||
                             (ins->ty.kind == PIR_TYPE_VECTOR && pir_vec_bits(ins->ty.u.vec) >= 128u);
                if (!ok_ty) continue;
                /* Prefer folding c (2 -> 213), then b (1 -> 231/132), then a (0 -> 231/132). */
                try_ops[ntry++] = 2;
                try_ops[ntry++] = 1;
                try_ops[ntry++] = 0;
            } else if (ins->ty.kind == PIR_TYPE_VECTOR) {
                if (!pir_x64_use_vex(c->target) || pir_vec_bits(ins->ty.u.vec) < 128u) continue;
                if (c->inst_fused[iid] || is_fusion_root[iid]) continue;
                if (is_fp_alu) {
                    if (ins->op == PIR_OP_FSUB || ins->op == PIR_OP_FDIV) {
                        try_ops[ntry++] = 1;
                    } else {
                        try_ops[ntry++] = 1;
                        try_ops[ntry++] = 0;
                    }
                } else if (ins->op == PIR_OP_ADD || ins->op == PIR_OP_SUB ||
                           ins->op == PIR_OP_AND || ins->op == PIR_OP_OR  ||
                           ins->op == PIR_OP_XOR) {
                    if (ins->op == PIR_OP_SUB) {
                        try_ops[ntry++] = 1;
                    } else {
                        try_ops[ntry++] = 1;
                        try_ops[ntry++] = 0;
                    }
                } else {
                    continue;
                }
            } else if (is_int_alu) {
                if (c->inst_fused[iid] || is_fusion_root[iid]) continue;
                PirScalarType sc = ins->ty.u.scalar;
                if (sc != PIR_SCALAR_I32 && sc != PIR_SCALAR_I64) continue;
                if (ins->op == PIR_OP_SUB) {
                    if (ins->operands[0].kind != PIR_OPER_IMM_INT) try_ops[ntry++] = 1;
                } else {
                    if (ins->operands[0].kind != PIR_OPER_IMM_INT) try_ops[ntry++] = 1;
                    if (ins->operands[1].kind != PIR_OPER_IMM_INT) try_ops[ntry++] = 0;
                }
            } else if (is_fp_alu) {
                if (c->inst_fused[iid] || is_fusion_root[iid]) continue;
                PirScalarType sc = ins->ty.u.scalar;
                if (sc != PIR_SCALAR_F32 && sc != PIR_SCALAR_F64) continue;
                if (ins->op == PIR_OP_FSUB || ins->op == PIR_OP_FDIV) {
                    try_ops[ntry++] = 1;
                } else {
                    try_ops[ntry++] = 1;
                    try_ops[ntry++] = 0;
                }
            } else if (is_icmp) {
                if (cmp_no_memop[iid] || is_fusion_root[iid]) continue;
                eff_pos = cmp_emit_pos[iid];
                PirScalarType sc = ins->ty.u.scalar;
                if (ins->operands[1].kind == PIR_OPER_IMM_INT) {
                    uint64_t raw = pir_isel_eval_imm_u64(&ins->operands[1]);
                    uint8_t mb = pir_type_mem_bytes(ins->ty);
                    if ((sc == PIR_SCALAR_I8 || sc == PIR_SCALAR_I16 || sc == PIR_SCALAR_I32 ||
                         ((sc == PIR_SCALAR_I64 || sc == PIR_SCALAR_PTR) && fits_simm32(raw, 8u))) &&
                        mb > 0u) {
                        try_ops[ntry++] = 0;
                    }
                } else if (sc == PIR_SCALAR_I32 || sc == PIR_SCALAR_I64 || sc == PIR_SCALAR_PTR) {
                    try_ops[ntry++] = 1;
                    try_ops[ntry++] = 0;
                }
            } else if (is_fcmp) {
                if (cmp_no_memop[iid] || is_fusion_root[iid]) continue;
                MCond dc;
                bool dswap = false;
                if (!x64_fcmp_single(ins->op, &dc, &dswap)) continue;
                eff_pos = cmp_emit_pos[iid];
                try_ops[ntry++] = dswap ? 0 : 1;
            } else {
                continue;
            }

            for (uint32_t ti = 0u; ti < ntry; ++ti) {
                int8_t oi = try_ops[ti];
                const PirOperand *op = is_fma ? x64_fma_peel_op(c, iid, ins, (uint32_t)oi)
                                              : &ins->operands[oi];
                if (op->kind != PIR_OPER_VAL) continue;
                PirValueId lv = op->u.val;
                if (lv >= fn->values.len || c->val_uses[lv] != 1u) continue;
                const PirValueDef *lvd = &fn->values.data[lv];
                if (lvd->def_inst == PIR_INVALID_ID || lvd->def_block != bid) continue;
                PirInstId li_id = lvd->def_inst;
                if (c->inst_fused[li_id] || is_fusion_root[li_id] || c->load_sign_ext[li_id] != 0u) continue;
                const PirInst *li = &fn->insts.data[li_id];
                if (li->op != PIR_OP_LOAD || (li->flags & PIR_FLAG_VOLATILE) != 0u ||
                    !pir_type_eq(li->ty, ins->ty)) continue;
                if (!no_mem_write_between(fn, blk, inst_pos[li_id], eff_pos)) continue;

                c->inst_fused[li_id]    = true;
                c->memop_fold_op[iid]   = oi;
                if (!is_icmp && !is_fcmp) is_fusion_root[iid] = true;
                break;
            }
        }

        /* Fuse single-use sub/shl into BMI2 BZHI `x & ((1 << n) - 1)` so dead mask setup isn't emitted. */
        if (c->target->caps.has_bmi2) {
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                PirInstId iid = blk->insts.data[j];
                if (c->inst_fused[iid] || is_fusion_root[iid] || c->memop_fold_op[iid] >= 0) continue;
                const PirInst *ins = &fn->insts.data[iid];
                PirInstId sub_id = PIR_INVALID_ID, shl_id = PIR_INVALID_ID;
                if (!try_match_bzhi(c, ins, &sub_id, &shl_id, NULL, NULL)) continue;
                PirValueId sub_v = fn->insts.data[sub_id].results[0];
                if (sub_v != PIR_INVALID_ID && c->val_uses[sub_v] == 1u &&
                    !c->inst_fused[sub_id] && !is_fusion_root[sub_id] &&
                    c->memop_fold_op[sub_id] < 0) {
                    c->inst_fused[sub_id] = true;
                    is_fusion_root[iid]   = true;
                    PirValueId shl_v = fn->insts.data[shl_id].results[0];
                    if (shl_v != PIR_INVALID_ID && c->val_uses[shl_v] == 1u &&
                        !c->inst_fused[shl_id] && !is_fusion_root[shl_id]) {
                        c->inst_fused[shl_id] = true;
                    }
                }
            }
        }

        /* Fuse single-use sub/neg/not into BMI1 BLSR / BLSI / ANDN. */
        if (c->target->caps.has_bmi1) {
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                PirInstId iid = blk->insts.data[j];
                if (c->inst_fused[iid] || is_fusion_root[iid] || c->memop_fold_op[iid] >= 0) continue;
                const PirInst *ins = &fn->insts.data[iid];
                if (ins->op != PIR_OP_AND) continue;
                PirInstId child_id = PIR_INVALID_ID;
                if (try_match_bmi1_blsr(c, ins, &child_id, NULL) ||
                    try_match_bmi1_blsi(c, ins, &child_id, NULL) ||
                    try_match_bmi1_andn(c, ins, false, &child_id, NULL, NULL)) {
                    PirValueId cv = fn->insts.data[child_id].results[0];
                    if (cv != PIR_INVALID_ID && c->val_uses[cv] == 1u &&
                        fn->values.data[cv].def_block == bid &&
                        !c->inst_fused[child_id] && !is_fusion_root[child_id] &&
                        c->memop_fold_op[child_id] < 0) {
                        c->inst_fused[child_id] = true;
                        is_fusion_root[iid]     = true;
                    }
                }
            }
        }

        /* Fuse bswap(load) -> movbe load and store(bswap) -> movbe store. */
        if (c->target->caps.has_movbe) {
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                PirInstId iid = blk->insts.data[j];
                if (c->inst_fused[iid] || is_fusion_root[iid]) continue;
                const PirInst *ins = &fn->insts.data[iid];
                if (ins->op == PIR_OP_BSWAP && ins->operand_count == 1u &&
                    ins->ty.kind == PIR_TYPE_SCALAR &&
                    (ins->ty.u.scalar == PIR_SCALAR_I16 || ins->ty.u.scalar == PIR_SCALAR_I32 ||
                     ins->ty.u.scalar == PIR_SCALAR_I64) &&
                    ins->operands[0].kind == PIR_OPER_VAL) {
                    PirValueId lv = ins->operands[0].u.val;
                    if (lv < fn->values.len && c->val_uses[lv] == 1u) {
                        const PirValueDef *lvd = &fn->values.data[lv];
                        if (lvd->def_inst != PIR_INVALID_ID && lvd->def_block == bid &&
                            !c->inst_fused[lvd->def_inst] && !is_fusion_root[lvd->def_inst] &&
                            c->load_sign_ext[lvd->def_inst] == 0u) {
                            const PirInst *li = &fn->insts.data[lvd->def_inst];
                            if (li->op == PIR_OP_LOAD && (li->flags & PIR_FLAG_VOLATILE) == 0u &&
                                pir_type_eq(li->ty, ins->ty) &&
                                !(li->operands[0].kind == PIR_OPER_VAL &&
                                  li->operands[0].u.val < fn->values.len &&
                                  c->val_slot_id[li->operands[0].u.val] != UINT32_MAX) &&
                                no_mem_write_between(fn, blk, inst_pos[lvd->def_inst], j)) {
                                c->inst_fused[lvd->def_inst] = true;
                                c->memop_fold_op[iid]        = 0;
                                is_fusion_root[iid]          = true;
                            }
                        }
                    }
                }
            }
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                PirInstId iid = blk->insts.data[j];
                if (c->inst_fused[iid] || is_fusion_root[iid]) continue;
                const PirInst *ins = &fn->insts.data[iid];
                if (ins->op == PIR_OP_STORE && (ins->flags & PIR_FLAG_VOLATILE) == 0u &&
                    ins->operand_count >= 2u &&
                    ins->ty.kind == PIR_TYPE_SCALAR &&
                    (ins->ty.u.scalar == PIR_SCALAR_I16 || ins->ty.u.scalar == PIR_SCALAR_I32 ||
                     ins->ty.u.scalar == PIR_SCALAR_I64) &&
                    ins->operands[0].kind == PIR_OPER_VAL &&
                    !(ins->operands[1].kind == PIR_OPER_VAL &&
                      ins->operands[1].u.val < fn->values.len &&
                      c->val_slot_id[ins->operands[1].u.val] != UINT32_MAX)) {
                    PirValueId bv = ins->operands[0].u.val;
                    if (bv < fn->values.len && c->val_uses[bv] == 1u) {
                        const PirValueDef *bvd = &fn->values.data[bv];
                        if (bvd->def_inst != PIR_INVALID_ID && bvd->def_block == bid &&
                            !c->inst_fused[bvd->def_inst] && !is_fusion_root[bvd->def_inst]) {
                            const PirInst *bi = &fn->insts.data[bvd->def_inst];
                            if (bi->op == PIR_OP_BSWAP && bi->operand_count == 1u &&
                                pir_type_eq(bi->ty, ins->ty)) {
                                c->inst_fused[bvd->def_inst] = true;
                                c->memop_fold_op[iid]        = 0;
                                is_fusion_root[iid]          = true;
                            }
                        }
                    }
                }
            }
        }

        /* Fuse or(shr(lo, k), shl(hi, W - k)) -> x86-64 shrd/shld. */
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            if (c->inst_fused[iid] || is_fusion_root[iid] || c->memop_fold_op[iid] >= 0) continue;
            const PirInst *ins = &fn->insts.data[iid];
            PirInstId shr_id = PIR_INVALID_ID, shl_id = PIR_INVALID_ID;
            PirOperand flo, fhi;
            uint8_t fk = 0u;
            if (!try_match_funnel_or(fn, c->val_uses, bid, ins,
                                     &shr_id, &shl_id, &flo, &fhi, &fk)) continue;
            if (!c->inst_fused[shr_id] && !is_fusion_root[shr_id] && c->memop_fold_op[shr_id] < 0 &&
                !c->inst_fused[shl_id] && !is_fusion_root[shl_id] && c->memop_fold_op[shl_id] < 0) {
                c->inst_fused[shr_id] = true;
                c->inst_fused[shl_id] = true;
                is_fusion_root[iid]   = true;
            }
        }

        /* Reset blk_uses before Pass A (multi-use SIB ptr_add.i64 + disp32). */
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirValueId rv = fn->insts.data[blk->insts.data[j]].results[0];
            if (rv != PIR_INVALID_ID) blk_uses[rv] = 0u;
        }

        /* Pass A: Multi-use (1..8) same-block SIB ptr_add.i64(base, idx) into LOAD/STORE
         * or into fused const ptr_add(inner_pa, disp32)! */
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            const PirInst *ins = &fn->insts.data[iid];
            PirValueId cand = PIR_INVALID_ID;
            if (ins->op == PIR_OP_LOAD || ins->op == PIR_OP_STORE) {
                const PirOperand *pop = (ins->op == PIR_OP_LOAD) ? &ins->operands[0] : &ins->operands[1];
                if (pop->kind == PIR_OPER_VAL) cand = pop->u.val;
            } else if (ins->op == PIR_OP_PTR_ADD && c->inst_fused[iid] &&
                       ins->results[0] != PIR_INVALID_ID &&
                       c->val_slot_id[ins->results[0]] == UINT32_MAX &&
                       c->val_sym_name[ins->results[0]] == NULL &&
                       !const_pa_memop[ins->results[0]] &&
                       ins->operands[0].kind == PIR_OPER_VAL &&
                       ins->operands[1].kind == PIR_OPER_IMM_INT) {
                int64_t off = (ins->ty.u.scalar == PIR_SCALAR_I32)
                              ? (int64_t)(int32_t)pir_isel_eval_imm_u64(&ins->operands[1])
                              : (int64_t)pir_isel_eval_imm_u64(&ins->operands[1]);
                if (off >= X64_DISP_COMB_MIN && off <= X64_DISP_COMB_MAX) {
                    cand = ins->operands[0].u.val;
                }
            }
            if (cand == PIR_INVALID_ID || c->val_uses[cand] == 0u || c->val_uses[cand] > 8u) continue;
            const PirValueDef *vd = &fn->values.data[cand];
            if (vd->def_inst == PIR_INVALID_ID || vd->def_block != bid ||
                c->inst_fused[vd->def_inst] || is_fusion_root[vd->def_inst]) continue;
            const PirInst *pa = &fn->insts.data[vd->def_inst];
            if (pa->op == PIR_OP_PTR_ADD && pa->operands[0].kind == PIR_OPER_VAL &&
                pa->operands[1].kind == PIR_OPER_VAL &&
                pa->ty.kind == PIR_TYPE_SCALAR && pa->ty.u.scalar == PIR_SCALAR_I64) {
                blk_uses[cand]++;
            }
        }
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            const PirInst *pa = &fn->insts.data[iid];
            if (pa->op == PIR_OP_PTR_ADD && pa->results[0] != PIR_INVALID_ID &&
                !c->inst_fused[iid] && !is_fusion_root[iid] &&
                blk_uses[pa->results[0]] > 0u &&
                blk_uses[pa->results[0]] == c->val_uses[pa->results[0]]) {
                c->inst_fused[iid] = true;
            }
        }

        /* Pass B: Multi-use (1..4) same-block shl(idx, 0..3) into any ptr_add.i64 (fused SIB or LEA_IDX)! */
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            const PirInst *pa = &fn->insts.data[iid];
            if (pa->op != PIR_OP_PTR_ADD || pa->operands[0].kind != PIR_OPER_VAL ||
                pa->operands[1].kind != PIR_OPER_VAL ||
                pa->ty.kind != PIR_TYPE_SCALAR || pa->ty.u.scalar != PIR_SCALAR_I64) continue;
            PirValueId iv = pa->operands[1].u.val;
            if (c->val_uses[iv] == 0u || c->val_uses[iv] > 4u) continue;
            const PirValueDef *ivd = &fn->values.data[iv];
            if (ivd->def_inst == PIR_INVALID_ID || ivd->def_block != bid ||
                c->inst_fused[ivd->def_inst] || is_fusion_root[ivd->def_inst]) continue;
            const PirInst *sh = &fn->insts.data[ivd->def_inst];
            if (sh->op == PIR_OP_SHL && (sh->flags & PIR_FLAG_TRAP) == 0u &&
                sh->operands[0].kind == PIR_OPER_VAL && sh->operands[1].kind == PIR_OPER_IMM_INT) {
                uint64_t amt = pir_isel_eval_imm_u64(&sh->operands[1]);
                if (amt <= 3u) shl_uses[iv]++;
            }
        }
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            const PirInst *sh = &fn->insts.data[iid];
            if (sh->op == PIR_OP_SHL && sh->results[0] != PIR_INVALID_ID &&
                !c->inst_fused[iid] && !is_fusion_root[iid] &&
                shl_uses[sh->results[0]] > 0u &&
                shl_uses[sh->results[0]] == c->val_uses[sh->results[0]]) {
                c->inst_fused[iid] = true;
            }
        }

        /* Pass C: Single-use same-block i64 add/sub(idx, const_k) inside fused shl or ptr_add.i64
         * -> [base + idx*scale + k*scale + disp]! */
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            const PirInst *ins = &fn->insts.data[iid];
            PirValueId kcand = PIR_INVALID_ID;
            uint8_t ksh = 0u;
            if (ins->op == PIR_OP_SHL && c->inst_fused[iid] &&
                ins->results[0] != PIR_INVALID_ID && shl_uses[ins->results[0]] > 0u &&
                ins->operands[0].kind == PIR_OPER_VAL && ins->operands[1].kind == PIR_OPER_IMM_INT) {
                kcand = ins->operands[0].u.val;
                ksh   = (uint8_t)pir_isel_eval_imm_u64(&ins->operands[1]);
            } else if (ins->op == PIR_OP_PTR_ADD && ins->operands[0].kind == PIR_OPER_VAL &&
                       ins->operands[1].kind == PIR_OPER_VAL &&
                       ins->ty.kind == PIR_TYPE_SCALAR && ins->ty.u.scalar == PIR_SCALAR_I64) {
                PirValueId iv = ins->operands[1].u.val;
                const PirValueDef *ivd = &fn->values.data[iv];
                if (ivd->def_inst == PIR_INVALID_ID || !c->inst_fused[ivd->def_inst]) {
                    kcand = iv;
                    ksh   = 0u;
                }
            }
            if (kcand == PIR_INVALID_ID || c->val_uses[kcand] != 1u) continue;
            const PirValueDef *kvd = &fn->values.data[kcand];
            if (kvd->def_inst == PIR_INVALID_ID || kvd->def_block != bid ||
                c->inst_fused[kvd->def_inst] || is_fusion_root[kvd->def_inst]) continue;
            const PirInst *ki = &fn->insts.data[kvd->def_inst];
            if ((ki->op == PIR_OP_ADD || ki->op == PIR_OP_SUB) &&
                (ki->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) == 0u &&
                ki->ty.kind == PIR_TYPE_SCALAR && ki->ty.u.scalar == PIR_SCALAR_I64 &&
                ki->operands[0].kind == PIR_OPER_VAL && ki->operands[1].kind == PIR_OPER_IMM_INT) {
                int64_t kv = (int64_t)pir_isel_eval_imm_u64(&ki->operands[1]);
                if (kv >= -(INT64_C(1) << 26) && kv <= (INT64_C(1) << 26)) {
                    int64_t scaled = (ki->op == PIR_OP_SUB ? -kv : kv) * ((int64_t)1 << ksh);
                    if (scaled >= X64_DISP_COMB_MIN && scaled <= X64_DISP_COMB_MAX) {
                        c->inst_fused[kvd->def_inst] = true;
                    }
                }
            }
        }

        /* Pass C: Fuse adjacent ADD_CARRY / SUB_BORROW chains so operands are pre-materialized
         * before the first ADD/SUB and carry flows directly via CF into back-to-back ADC/SBB. */
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId head_id = blk->insts.data[j];
            if (c->inst_fused[head_id]) continue;
            const PirInst *hi = &fn->insts.data[head_id];
            if ((hi->op != PIR_OP_ADD_CARRY && hi->op != PIR_OP_SUB_BORROW) ||
                hi->ty.kind != PIR_TYPE_SCALAR ||
                pir_scalar_bits(hi->ty.u.scalar, 8u) < 32u) continue;
            PirInstId chain_ids[16];
            uint32_t clen = 0u;
            chain_ids[clen++] = head_id;
            uint32_t cur_j = j;
            while (clen < 16u) {
                const PirInst *prev = &fn->insts.data[chain_ids[clen - 1u]];
                PirValueId prev_cout = prev->results[1];
                if (prev_cout == PIR_INVALID_ID || prev_cout >= fn->values.len) break;
                uint32_t nk = cur_j + 1u;
                while (nk < blk->insts.len && c->inst_fused[blk->insts.data[nk]]) nk++;
                if (nk >= blk->insts.len) break;
                PirInstId nid = blk->insts.data[nk];
                const PirInst *ni = &fn->insts.data[nid];
                if (ni->op != hi->op || ni->ty.kind != PIR_TYPE_SCALAR ||
                    pir_scalar_bits(ni->ty.u.scalar, 8u) < 32u ||
                    ni->operand_count != 3u ||
                    ni->operands[2].kind != PIR_OPER_VAL || ni->operands[2].u.val != prev_cout) {
                    break;
                }
                bool self_dep = false;
                for (uint32_t p = 0u; p < clen && !self_dep; ++p) {
                    const PirInst *pi = &fn->insts.data[chain_ids[p]];
                    for (uint32_t r = 0u; r < 2u; ++r) {
                        PirValueId rv = pi->results[r];
                        if (rv == PIR_INVALID_ID) continue;
                        if ((ni->operands[0].kind == PIR_OPER_VAL && ni->operands[0].u.val == rv) ||
                            (ni->operands[1].kind == PIR_OPER_VAL && ni->operands[1].u.val == rv)) {
                            self_dep = true;
                            break;
                        }
                    }
                }
                if (self_dep) break;
                c->carry_chain_next[chain_ids[clen - 1u]] = nid;
                c->inst_fused[nid] = true;
                if (c->val_uses[prev_cout] == 1u) {
                    c->carry_skip_setcc[chain_ids[clen - 1u]] = true;
                }
                chain_ids[clen++] = nid;
                cur_j = nk;
            }
        }

        /* Reset per-block scratch entries touched in this block. */
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirValueId rv = fn->insts.data[blk->insts.data[j]].results[0];
            if (rv != PIR_INVALID_ID) {
                blk_uses[rv] = 0u;
                shl_uses[rv] = 0u;
            }
        }
    }

    /* Function-wide Pass S: fuse PIR_OP_SPLAT(imm) when ALL uses are native immediate
     * vector shifts ([v]psll/[v]psrl/[v]psra), eliminating dead splat materializations. */
    {
        uint32_t *splat_sh_uses = (uint32_t *)calloc((size_t)fn->values.len + 1u, sizeof(uint32_t));
        if (!splat_sh_uses) abort();
        for (uint32_t ri = 0u; ri < cfg->rpo_len; ++ri) {
            const PirBlock *blk = &fn->blocks.data[cfg->rpo[ri]];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                PirInstId iid = blk->insts.data[j];
                const PirInst *ins = &fn->insts.data[iid];
                if ((ins->op != PIR_OP_SHL && ins->op != PIR_OP_SHR && ins->op != PIR_OP_SAR) ||
                    ins->ty.kind != PIR_TYPE_VECTOR || ins->operand_count < 2u ||
                    ins->operands[1].kind != PIR_OPER_VAL) {
                    continue;
                }
                PirVecType vt = ins->ty.u.vec;
                uint8_t eb = (uint8_t)(pir_scalar_bits(pir_vec_elem_scalar(vt), 8u) / 8u);
                uint8_t vb = (uint8_t)(pir_vec_bits(vt) / 8u);
                if ((vb != 16u && vb != 32u && vb != 64u) ||
                    !(eb == 2u || eb == 4u || (eb == 8u && ins->op != PIR_OP_SAR))) {
                    continue;
                }
                PirValueId sv = ins->operands[1].u.val;
                if (sv < fn->values.len) {
                    PirInstId sid = fn->values.data[sv].def_inst;
                    if (sid != PIR_INVALID_ID) {
                        const PirInst *si = &fn->insts.data[sid];
                        if (si->op == PIR_OP_SPLAT && si->operand_count == 1u &&
                            si->operands[0].kind == PIR_OPER_IMM_INT) {
                            splat_sh_uses[sv]++;
                        }
                    }
                }
            }
        }
        for (uint32_t ri = 0u; ri < cfg->rpo_len; ++ri) {
            const PirBlock *blk = &fn->blocks.data[cfg->rpo[ri]];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                PirInstId iid = blk->insts.data[j];
                const PirInst *si = &fn->insts.data[iid];
                if (si->op == PIR_OP_SPLAT && si->results[0] != PIR_INVALID_ID &&
                    !c->inst_fused[iid] &&
                    splat_sh_uses[si->results[0]] > 0u &&
                    splat_sh_uses[si->results[0]] == c->val_uses[si->results[0]]) {
                    c->inst_fused[iid] = true;
                }
            }
        }
        free(splat_sh_uses);
    }

    /* Function-wide Pass U: hoist narrow saturated splats & kill dead zero/wide splats
     * consumed by fused widened trunc(select(cmp_u, sub, 0)) -> [v]psubus{b,w} roots. */
    {
        uint32_t *usub_splat_uses  = (uint32_t *)calloc((size_t)fn->values.len + 1u, sizeof(uint32_t));
        uint8_t  *usub_splat_state = (uint8_t  *)calloc((size_t)fn->insts.len + 1u, sizeof(uint8_t));
        if (!usub_splat_uses || !usub_splat_state) abort();
        for (uint32_t ri = 0u; ri < cfg->rpo_len; ++ri) {
            PirBlockId bid = cfg->rpo[ri];
            const PirBlock *blk = &fn->blocks.data[bid];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                PirInstId iid = blk->insts.data[j];
                if (!c->trunc_usub_root[iid]) continue;
                const PirInst *tr = &fn->insts.data[iid];
                X64TruncUsubMatch um;
                if (!try_match_x64_vec_trunc_usub_sat(fn, c->val_uses, c->inst_fused, NULL,
                                                      true, bid, tr, &um, NULL, NULL)) {
                    continue;
                }
                if (c->inst_fused[um.sel_id] && um.zero_val != PIR_INVALID_ID) {
                    usub_splat_uses[um.zero_val]++;
                }
                if (um.b_kind == X64_USUB_B_CONST || um.b_kind == X64_USUB_B_SCALAR) {
                    if (c->inst_fused[um.cmp_id] && um.cmp_b_val != PIR_INVALID_ID) {
                        usub_splat_uses[um.cmp_b_val]++;
                    }
                    if (c->inst_fused[um.sub_id] && um.sub_b_val != PIR_INVALID_ID) {
                        usub_splat_uses[um.sub_b_val]++;
                    }
                    if (um.sub_b_val != PIR_INVALID_ID && um.sub_b_val < fn->values.len) {
                        PirInstId sid = fn->values.data[um.sub_b_val].def_inst;
                        if (sid != PIR_INVALID_ID && !c->inst_fused[sid]) {
                            uint8_t fl = (uint8_t)((um.b_need_clamp ? 2u : 0u) |
                                                   ((um.b_kind == X64_USUB_B_CONST) ? 4u : 0u));
                            if (usub_splat_state[sid] == 0u) {
                                usub_splat_state[sid] = 1u;
                                c->usub_splat_dvt[sid]   = tr->ty.u.vec;
                                c->usub_splat_flags[sid] = fl;
                                c->usub_splat_sb[sid]    = um.b_scalar_bytes;
                                c->usub_splat_cval[sid]  = um.b_const;
                            } else if (usub_splat_state[sid] == 1u) {
                                if (c->usub_splat_dvt[sid] != tr->ty.u.vec ||
                                    c->usub_splat_flags[sid] != fl ||
                                    c->usub_splat_sb[sid] != um.b_scalar_bytes ||
                                    c->usub_splat_cval[sid] != um.b_const) {
                                    usub_splat_state[sid]  = 2u;
                                    c->usub_splat_dvt[sid] = PIR_VEC_NONE;
                                }
                            }
                        }
                    }
                }
            }
        }
        for (uint32_t ri = 0u; ri < cfg->rpo_len; ++ri) {
            const PirBlock *blk = &fn->blocks.data[cfg->rpo[ri]];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                PirInstId sid = blk->insts.data[j];
                const PirInst *si = &fn->insts.data[sid];
                if (si->op != PIR_OP_SPLAT || si->results[0] == PIR_INVALID_ID) continue;
                PirValueId sv = si->results[0];
                if (usub_splat_state[sid] == 1u && c->usub_splat_dvt[sid] != PIR_VEC_NONE) {
                    uint8_t dvb = (uint8_t)(pir_vec_bits(c->usub_splat_dvt[sid]) / 8u);
                    c->usub_splat_vreg[sv] = new_fp(c, dvb);
                    if (!c->inst_fused[sid] && usub_splat_uses[sv] == c->val_uses[sv]) {
                        c->usub_splat_flags[sid] |= 1u; /* All uses fused -> skip wide splat */
                    }
                } else if (!c->inst_fused[sid] &&
                           usub_splat_uses[sv] > 0u &&
                           usub_splat_uses[sv] == c->val_uses[sv]) {
                    c->inst_fused[sid] = true;
                }
            }
        }
        free(usub_splat_uses);
        free(usub_splat_state);
    }

    /* Function-wide Pass W: hoist narrow i16 splats & skip dead wide v{4,8}i32 splats
     * consumed by fused wmul_i16 / pmaddwd roots (e.g., vec_mpy1 `* 3` or fir coeff splats). */
    {
        uint32_t *wmul_splat_uses = (uint32_t *)calloc((size_t)fn->values.len + 1u, sizeof(uint32_t));
        if (!wmul_splat_uses) abort();
        bool baseline_sse2 = (!pir_x64_use_vex(c->target) && c->target->caps.max_simd_bits < 256u);
        for (uint32_t ri = 0u; ri < cfg->rpo_len; ++ri) {
            PirBlockId bid = cfg->rpo[ri];
            const PirBlock *blk = &fn->blocks.data[bid];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                PirInstId iid = blk->insts.data[j];
                if (c->inst_fused[iid]) continue;
                const PirInst *ins = &fn->insts.data[iid];
                if (ins->ty.kind != PIR_TYPE_VECTOR ||
                    (ins->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) {
                    continue;
                }
                if (ins->op == PIR_OP_ADD) {
                    X64PmaddPairMatch pm;
                    X64PmaddHaddMatch hm;
                    if (try_match_x64_pmaddwd_pair(fn, c->val_uses, c->inst_fused, NULL, true,
                                                   bid, ins, &pm, NULL, NULL)) {
                        if (pm.b0_splat && pm.b0.kind == PIR_OPER_VAL && pm.b0.u.val < fn->values.len) {
                            wmul_splat_uses[pm.b0.u.val]++;
                        }
                        if (pm.b1_splat && pm.b1.kind == PIR_OPER_VAL && pm.b1.u.val < fn->values.len) {
                            wmul_splat_uses[pm.b1.u.val]++;
                        }
                    } else if (try_match_x64_pmaddwd_hadd(fn, c->val_uses, c->inst_fused, NULL, true,
                                                          bid, ins, &hm, NULL, NULL)) {
                        if (hm.b0_splat && hm.b0.kind == PIR_OPER_VAL && hm.b0.u.val < fn->values.len) {
                            wmul_splat_uses[hm.b0.u.val]++;
                        }
                        if (hm.is_two_vec && hm.b1_splat && hm.b1.kind == PIR_OPER_VAL &&
                            hm.b1.u.val < fn->values.len) {
                            wmul_splat_uses[hm.b1.u.val]++;
                        }
                    }
                } else if (baseline_sse2 && ins->op == PIR_OP_MUL && ins->ty.u.vec == PIR_VEC_V4I32) {
                    X64WmulMatch wm;
                    if (try_match_x64_wmul_i16(fn, c->inst_fused, ins, true, &wm) &&
                        wm.b_is_splat && wm.b.kind == PIR_OPER_VAL && wm.b.u.val < fn->values.len) {
                        wmul_splat_uses[wm.b.u.val]++;
                    }
                }
            }
        }
        for (uint32_t ri = 0u; ri < cfg->rpo_len; ++ri) {
            const PirBlock *blk = &fn->blocks.data[cfg->rpo[ri]];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                PirInstId sid = blk->insts.data[j];
                const PirInst *si = &fn->insts.data[sid];
                if (si->op != PIR_OP_SPLAT || si->results[0] == PIR_INVALID_ID) continue;
                PirValueId sv = si->results[0];
                if (wmul_splat_uses[sv] == 0u || c->inst_fused[sid] ||
                    c->usub_splat_dvt[sid] != PIR_VEC_NONE) {
                    continue;
                }
                PirVecType nvt = (si->ty.u.vec == PIR_VEC_V4I32) ? PIR_VEC_V4I16 : PIR_VEC_V8I16;
                c->wmul_splat_nvt[sid]  = nvt;
                c->wmul_splat_vreg[sv]  = new_fp(c, 16u);
                if (wmul_splat_uses[sv] == c->val_uses[sv]) {
                    c->wmul_splat_skip_wide[sid] = true;
                }
            }
        }
        free(wmul_splat_uses);
    }

    /* Function-wide cross-block Pass B2: fold dominating const ptr_add(b0, d0) chains
     * into any SIB ptr_add.i64 (both fused memory-op SIB and non-fused MI_X64_LEA_IDX)
     * -> [b0 + idx*scale + d0 + disp], and suppress dead const ptr_adds when all uses fold. */
    for (uint32_t ri = 0u; ri < cfg->rpo_len; ++ri) {
        const PirBlock *blk = &fn->blocks.data[cfg->rpo[ri]];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *pa = &fn->insts.data[blk->insts.data[j]];
            if (pa->op != PIR_OP_PTR_ADD || pa->operands[0].kind != PIR_OPER_VAL ||
                pa->operands[1].kind != PIR_OPER_VAL ||
                pa->ty.kind != PIR_TYPE_SCALAR || pa->ty.u.scalar != PIR_SCALAR_I64) {
                continue;
            }
            PirValueId bv = pa->operands[0].u.val;
            if (bv >= fn->values.len || c->val_slot_id[bv] != UINT32_MAX ||
                c->val_sym_name[bv] != NULL) {
                continue;
            }
            PirIselConstPtrChain chain;
            pir_isel_trace_const_ptr_chain(fn, NULL, NULL, bv,
                                           X64_DISP_COMB_MIN, X64_DISP_COMB_MAX,
                                           x64_ptr_stop_slot_sym, NULL, c, &chain);
            if (chain.steps == 0u) continue;
            PirValueId b0 = chain.base_val;
            if (b0 >= fn->values.len || c->val_slot_id[b0] != UINT32_MAX ||
                c->val_sym_name[b0] != NULL) {
                continue;
            }
            PirInstId b0_def = fn->values.data[b0].def_inst;
            if (b0_def != PIR_INVALID_ID && c->inst_fused[b0_def]) continue;
            const_pa_ok_uses[bv]++;
            const_pa_is_base[b0] = 1u;
        }
    }
    for (uint32_t pass = 0u; pass < 8u; ++pass) {
        bool prog = false;
        for (uint32_t ri = cfg->rpo_len; ri > 0u; --ri) {
            const PirBlock *blk = &fn->blocks.data[cfg->rpo[ri - 1u]];
            for (uint32_t j = blk->insts.len; j > 0u; --j) {
                PirInstId iid = blk->insts.data[j - 1u];
                if (c->inst_fused[iid] || is_fusion_root[iid]) continue;
                const PirInst *ins = &fn->insts.data[iid];
                if (ins->op == PIR_OP_PTR_ADD && ins->results[0] != PIR_INVALID_ID &&
                    !const_pa_is_base[ins->results[0]] &&
                    c->val_slot_id[ins->results[0]] == UINT32_MAX &&
                    c->val_sym_name[ins->results[0]] == NULL &&
                    ins->operands[0].kind == PIR_OPER_VAL &&
                    ins->operands[1].kind == PIR_OPER_IMM_INT &&
                    c->val_uses[ins->results[0]] > 0u &&
                    const_pa_ok_uses[ins->results[0]] == c->val_uses[ins->results[0]]) {
                    PirValueId pv = ins->operands[0].u.val;
                    PirInstId pdef = (pv < fn->values.len) ? fn->values.data[pv].def_inst : PIR_INVALID_ID;
                    if (pdef != PIR_INVALID_ID && c->inst_fused[pdef]) continue;
                    c->inst_fused[iid] = true;
                    prog = true;
                    const_pa_ok_uses[pv]++;
                }
            }
        }
        if (!prog) break;
    }

    free(const_pa_ok_uses);
    free(const_pa_is_base);
    free(const_pa_memop);
    free(is_fusion_root);
    free(cmp_no_memop);
    free(inst_pos);
    free(cmp_emit_pos);
    free(blk_uses);
    free(fp_sel_uses);
    free(shl_uses);
}

static void compute_blk_in_loop(const PirCfg *cfg, bool *in_loop) {
    uint32_t nb = cfg->num_blocks;
    if (nb == 0u || cfg->rpo_len == 0u) return;
    uint32_t   *seen_stamp = (uint32_t *)calloc(nb, sizeof(uint32_t));
    PirBlockId *work       = (PirBlockId *)malloc(nb * sizeof(PirBlockId));
    if (!seen_stamp || !work) abort();
    uint32_t stamp = 0u;
    for (uint32_t ri = 0u; ri < cfg->rpo_len; ++ri) {
        PirBlockId u = cfg->rpo[ri];
        uint32_t u_rpo = cfg->rpo_num[u];
        const PirBlockIdVec *sv = &cfg->succs[u];
        for (uint32_t s = 0u; s < sv->len; ++s) {
            PirBlockId h = sv->data[s];
            if (h >= nb || cfg->rpo_num[h] == PIR_INVALID_ID || cfg->rpo_num[h] > u_rpo) {
                continue;
            }
            stamp++;
            in_loop[h] = true;
            seen_stamp[h] = stamp;
            uint32_t wlen = 0u;
            if (u != h) {
                in_loop[u] = true;
                seen_stamp[u] = stamp;
                work[wlen++] = u;
            }
            for (uint32_t wi = 0u; wi < wlen; ++wi) {
                PirBlockId cur = work[wi];
                const PirBlockIdVec *pv = &cfg->preds[cur];
                for (uint32_t p = 0u; p < pv->len; ++p) {
                    PirBlockId pr = pv->data[p];
                    if (pr >= nb || !cfg->reachable[pr] || seen_stamp[pr] == stamp) continue;
                    if (cfg->rpo_num[pr] < cfg->rpo_num[h]) continue;
                    seen_stamp[pr] = stamp;
                    in_loop[pr] = true;
                    work[wlen++] = pr;
                }
            }
        }
    }
    free(seen_stamp);
    free(work);
}

/* =========================================================================
 * Public Function ISel Entry Point
 * ========================================================================= */

bool pir_x64_isel_func(const PirModule *mod, const PirFunction *fn, uint32_t fn_index,
                       const PirTargetSpec *target, MFunc *out_mf, PirDiag *diag) {
    mfunc_init(out_mf, fn, fn_index, target);

    PirCfg cfg;
    pir_cfg_build(&cfg, fn);
    bool *blk_in_loop = (bool *)calloc((size_t)fn->blocks.len + 1u, sizeof(bool));
    if (!blk_in_loop) abort();
    compute_blk_in_loop(&cfg, blk_in_loop);
    pir_isel_reorder_cfg_hot_cold(mod, fn, &cfg);

    X64ISelCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.mod             = mod;
    ctx.fn              = fn;
    ctx.target          = target;
    ctx.mf              = out_mf;
    ctx.diag            = diag;
    ctx.blk_in_loop     = blk_in_loop;
    ctx.sret_ptr_vreg   = MVREG_NONE;
    ctx.vec_tmp_slot[0] = UINT32_MAX;
    ctx.vec_tmp_slot[1] = UINT32_MAX;
    ctx.vec_tmp_slot[2] = UINT32_MAX;

    ctx.val_vreg      = (MVReg *)malloc(((size_t)fn->values.len + 1u) * sizeof(MVReg));
    ctx.pir_to_mblk   = (uint32_t *)malloc(((size_t)fn->blocks.len + 1u) * sizeof(uint32_t));
    ctx.val_uses      = (uint32_t *)calloc((size_t)fn->values.len + 1u, sizeof(uint32_t));
    ctx.inst_fused       = (bool *)calloc((size_t)fn->insts.len + 1u, sizeof(bool));
    ctx.carry_chain_next = (PirInstId *)malloc(((size_t)fn->insts.len + 1u) * sizeof(PirInstId));
    ctx.carry_skip_setcc = (bool *)calloc((size_t)fn->insts.len + 1u, sizeof(bool));
    ctx.load_sign_ext    = (uint8_t *)calloc((size_t)fn->insts.len + 1u, sizeof(uint8_t));
    ctx.memop_fold_op    = (int8_t *)malloc(((size_t)fn->insts.len + 1u) * sizeof(int8_t));
    ctx.fma_sign         = (uint8_t *)calloc((size_t)fn->insts.len + 1u, sizeof(uint8_t));
    ctx.fma_neg_mask     = (uint8_t *)calloc((size_t)fn->insts.len + 1u, sizeof(uint8_t));
    ctx.trunc_usub_root  = (uint8_t *)calloc((size_t)fn->insts.len + 1u, sizeof(uint8_t));
    ctx.usub_splat_dvt   = (PirVecType *)calloc((size_t)fn->insts.len + 1u, sizeof(PirVecType));
    ctx.usub_splat_flags = (uint8_t *)calloc((size_t)fn->insts.len + 1u, sizeof(uint8_t));
    ctx.usub_splat_sb    = (uint8_t *)calloc((size_t)fn->insts.len + 1u, sizeof(uint8_t));
    ctx.usub_splat_cval  = (uint64_t *)calloc((size_t)fn->insts.len + 1u, sizeof(uint64_t));
    ctx.usub_splat_vreg  = (MVReg *)malloc(((size_t)fn->values.len + 1u) * sizeof(MVReg));
    ctx.wmul_splat_nvt   = (PirVecType *)calloc((size_t)fn->insts.len + 1u, sizeof(PirVecType));
    ctx.wmul_splat_skip_wide = (bool *)calloc((size_t)fn->insts.len + 1u, sizeof(bool));
    ctx.wmul_splat_vreg  = (MVReg *)malloc(((size_t)fn->values.len + 1u) * sizeof(MVReg));
    ctx.val_slot_id      = (uint32_t *)malloc(((size_t)fn->values.len + 1u) * sizeof(uint32_t));
    ctx.val_slot_disp    = (int64_t *)calloc((size_t)fn->values.len + 1u, sizeof(int64_t));
    ctx.val_sym_name     = (const char **)calloc((size_t)fn->values.len + 1u, sizeof(const char *));
    ctx.val_sym_disp     = (int64_t *)calloc((size_t)fn->values.len + 1u, sizeof(int64_t));
    if (!ctx.val_vreg || !ctx.pir_to_mblk || !ctx.val_uses || !ctx.inst_fused ||
        !ctx.carry_chain_next || !ctx.carry_skip_setcc ||
        !ctx.load_sign_ext || !ctx.memop_fold_op || !ctx.fma_sign || !ctx.fma_neg_mask ||
        !ctx.trunc_usub_root || !ctx.usub_splat_dvt || !ctx.usub_splat_flags ||
        !ctx.usub_splat_sb || !ctx.usub_splat_cval || !ctx.usub_splat_vreg ||
        !ctx.wmul_splat_nvt || !ctx.wmul_splat_skip_wide || !ctx.wmul_splat_vreg ||
        !ctx.val_slot_id || !ctx.val_slot_disp ||
        !ctx.val_sym_name || !ctx.val_sym_disp) abort();
    for (uint32_t ii = 0u; ii <= fn->insts.len; ++ii) ctx.carry_chain_next[ii] = PIR_INVALID_ID;
    memset(ctx.memop_fold_op, -1, ((size_t)fn->insts.len + 1u) * sizeof(int8_t));
    for (uint32_t v = 0u; v <= fn->values.len; ++v) {
        ctx.val_slot_id[v]     = UINT32_MAX;
        ctx.usub_splat_vreg[v] = MVREG_NONE;
        ctx.wmul_splat_vreg[v] = MVREG_NONE;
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

    /* Emit incoming parameter copies at start of entry block (MBlock 0). */
    ctx.cur_mblk = 0u;
    if (fn->param_count > 0u) {
        uint32_t entry_loc = 0u;
        uint32_t n_in      = fn->param_count;

        PirType   *ptys     = (PirType *)calloc(n_in, sizeof(PirType));
        uint32_t  *paligns  = (uint32_t *)calloc(n_in, sizeof(uint32_t));
        uint64_t  *pbyval_s = (uint64_t *)calloc(n_in, sizeof(uint64_t));
        uint32_t  *pbyval_a = (uint32_t *)calloc(n_in, sizeof(uint32_t));
        bool      *pforce   = (bool *)calloc(n_in, sizeof(bool));
        X64ArgLoc *plocs    = (X64ArgLoc *)calloc(n_in, sizeof(X64ArgLoc));
        if (!ptys || !paligns || !pbyval_s || !pbyval_a || !pforce || !plocs) abort();

        for (uint32_t i = 0u; i < n_in; ++i) {
            const PirParamDecl *pd = &fn->params[i];
            ptys[i]     = pd->type;
            paligns[i]  = pd->abi_stack_align;
            pbyval_s[i] = pd->abi_byval_size;
            pbyval_a[i] = pd->abi_byval_align;
            pforce[i]   = pd->abi_force_stack;
        }
        uint64_t in_stack = 0u;
        uint32_t gp_used = 0u, fp_used = 0u;
        plan_call_args_x64(target, ptys, paligns, pbyval_s, pbyval_a, pforce,
                           n_in, false, n_in, plocs, &in_stack, &gp_used, &fp_used);
        out_mf->va_fixed_gp          = gp_used;
        out_mf->va_fixed_fp          = fp_used;
        out_mf->va_fixed_stack_bytes = in_stack;

        /* Copy register params FIRST before any stack loads. */
        for (uint32_t i = 0u; i < n_in; ++i) {
            PirValueId pv = fn->params[i].val_id;
            if (pv == PIR_INVALID_ID || !plocs[i].is_reg) continue;
            MVReg dst = ctx.val_vreg[pv];
            out_mf->vregs.data[dst].hint_preg = plocs[i].preg;
            emit(&ctx, minst_make_2(MI_COPY, pir_type_vreg_bytes(ptys[i]), entry_loc,
                mop_vreg_def(dst), mop_preg_use(plocs[i].preg)));
        }
        for (uint32_t i = 0u; i < n_in; ++i) {
            PirValueId pv = fn->params[i].val_id;
            if (pv == PIR_INVALID_ID || plocs[i].is_reg) continue;
            MVReg dst = ctx.val_vreg[pv];
            if (plocs[i].is_stack_byval) {
                emit(&ctx, minst_make_2(MI_INARG_ADDR, 8u, entry_loc,
                    mop_vreg_def(dst), mop_imm(plocs[i].stack_off)));
            } else {
                emit(&ctx, minst_make_2(MI_LOAD_INARG, plocs[i].mem_bytes, entry_loc,
                    mop_vreg_def(dst), mop_imm(plocs[i].stack_off)));
            }
        }

        if (fn->cabi_ret.kind == PIR_CABI_RET_SRET_RAX && fn->params[0].val_id != PIR_INVALID_ID) {
            ctx.sret_ptr_vreg = ctx.val_vreg[fn->params[0].val_id];
        }

        free(ptys);
        free(paligns);
        free(pbyval_s);
        free(pbyval_a);
        free(pforce);
        free(plocs);
    }

    bool ok = true;
    for (uint32_t ri = 0u; ri < cfg.rpo_len && ok; ++ri) {
        PirBlockId bid = cfg.rpo[ri];
        ctx.cur_mblk    = ctx.pir_to_mblk[bid];
        ctx.cur_pir_blk = bid;
        ctx.last_flags_cmp_id = PIR_INVALID_ID;
        ctx.live_carry_val    = PIR_INVALID_ID;
        const PirBlock *blk = &fn->blocks.data[bid];
        for (uint32_t j = 0u; j < blk->insts.len && ok; ++j) {
            PirInstId iid = blk->insts.data[j];
            const PirInst *pi = &fn->insts.data[iid];
            uint32_t start_mblk = ctx.cur_mblk;
            uint32_t m0 = out_mf->blocks.data[start_mblk].insts.len;
            PirValueId prev_carry = ctx.live_carry_val;
            PirInstId  prev_flags = ctx.last_flags_cmp_id;
            ok = isel_inst(&ctx, iid, bid);
            if (ok && ((pi->flags & PIR_FLAG_VOLATILE) != 0u ||
                       pi->op == PIR_OP_ATOMIC_LOAD || pi->op == PIR_OP_ATOMIC_STORE)) {
                MBlock *mb = &out_mf->blocks.data[ctx.cur_mblk];
                for (uint32_t k = m0; k < mb->insts.len; ++k) mb->insts.data[k].is_volatile = true;
            }
            if (ok && ctx.live_carry_val != PIR_INVALID_ID && ctx.live_carry_val == prev_carry) {
                if (ctx.cur_mblk != start_mblk ||
                    !x64_mblk_range_preserves_flags(&out_mf->blocks.data[start_mblk], m0,
                                                    out_mf->blocks.data[start_mblk].insts.len)) {
                    ctx.live_carry_val = PIR_INVALID_ID;
                }
            }
            if (ok && ctx.last_flags_cmp_id != PIR_INVALID_ID &&
                ctx.last_flags_cmp_id == prev_flags) {
                if (ctx.cur_mblk != start_mblk ||
                    !x64_mblk_range_preserves_flags(&out_mf->blocks.data[start_mblk], m0,
                                                    out_mf->blocks.data[start_mblk].insts.len)) {
                    ctx.last_flags_cmp_id = PIR_INVALID_ID;
                }
            }
        }
    }

    for (uint32_t vi = 0u; vi < out_mf->vregs.len; ++vi) {
        if (out_mf->vregs.data[vi].rclass == MREG_CLASS_FP &&
            out_mf->vregs.data[vi].byte_size >= 32u) {
            out_mf->x64_uses_wide_vec = true;
            break;
        }
    }
    if (fn->ret_type.kind == PIR_TYPE_VECTOR && pir_vec_bits(fn->ret_type.u.vec) >= 256u) {
        out_mf->x64_ret_wide_vec = true;
    } else if (fn->ret_count > 1u && fn->ret_types) {
        for (uint32_t k = 0u; k < fn->ret_count; ++k) {
            if (fn->ret_types[k].kind == PIR_TYPE_VECTOR &&
                pir_vec_bits(fn->ret_types[k].u.vec) >= 256u) {
                out_mf->x64_ret_wide_vec = true;
                break;
            }
        }
    }

    free(ctx.val_vreg);
    free(ctx.pir_to_mblk);
    free(ctx.val_uses);
    free(ctx.inst_fused);
    free(ctx.carry_chain_next);
    free(ctx.carry_skip_setcc);
    free(ctx.load_sign_ext);
    free(ctx.memop_fold_op);
    free(ctx.fma_sign);
    free(ctx.fma_neg_mask);
    free(ctx.trunc_usub_root);
    free(ctx.usub_splat_dvt);
    free(ctx.usub_splat_flags);
    free(ctx.usub_splat_sb);
    free(ctx.usub_splat_cval);
    free(ctx.usub_splat_vreg);
    free(ctx.wmul_splat_nvt);
    free(ctx.wmul_splat_skip_wide);
    free(ctx.wmul_splat_vreg);
    free(ctx.blk_in_loop);
    free(ctx.val_slot_id);
    free(ctx.val_slot_disp);
    free(ctx.val_sym_name);
    free(ctx.val_sym_disp);
    pir_cfg_destroy(&cfg);
    return ok && !pir_diag_has_errors(diag);
}

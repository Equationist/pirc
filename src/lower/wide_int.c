/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * Unified Wide-Integer Legalization Pass (i128 -> i64, i64 -> i32, i32 -> i16).
 *
 * Parameterized by WideIntSpec so all three width-halving passes share a single
 * implementation of pair splitting, memory load/store expansion, ABI signature
 * & call-site rewriting, arithmetic/shift/comparison/division/float/atomic
 * lowering, and typed global flattening.
 */

#include "lower/lower.h"
#include "target/abi.h"
#include "target/target.h"

#include <stdlib.h>
#include <string.h>

typedef enum {
    WIDE_KIND_I128 = 0,
    WIDE_KIND_I64  = 1,
    WIDE_KIND_I32  = 2
} WideIntKind;

typedef struct {
    WideIntKind   kind;
    PirScalarType wide_sc;
    PirScalarType half_sc;
    uint32_t      wide_bits;
    uint32_t      half_bits;
    uint32_t      wide_bytes;
    uint32_t      half_bytes;
    uint32_t      min_max_int;    /* 0 = always run; else run if max_int_bits < min_max_int */
    uint64_t      half_mask;
    uint64_t      half_sign_bit;
    uint64_t      half_smax;
    const char   *pass_name;
    const char   *hi_pfx;
    const char   *out_pfx;
    const char   *cout_pfx;
    const char   *div_s_fn;
    const char   *div_u_fn;
    const char   *rem_s_fn;
    const char   *rem_u_fn;
    const char   *atomic_load_fn;
    const char   *atomic_store_fn;
    const char   *atomic_rmw_fn;
    const char   *atomic_cmpxchg_fn;
    /* IEEE-754 f64 bit-pattern constants for fptoui/fptosi (i128 & i64) */
    uint64_t      f64_u_max;      /* 2^W */
    uint64_t      f64_s_min;      /* -2^(W-1) */
    uint64_t      f64_s_max;      /* +2^(W-1) */
    uint64_t      f64_inv_half;   /* 2^(-H) */
    uint64_t      f64_two_half;   /* 2^H */
} WideIntSpec;

static const WideIntSpec SPEC_I128 = {
    WIDE_KIND_I128,
    PIR_SCALAR_I128, PIR_SCALAR_I64,
    128u, 64u, 16u, 8u, 0u,
    UINT64_MAX, UINT64_C(0x8000000000000000), UINT64_C(0x7FFFFFFFFFFFFFFF),
    "i128", "hi", "i128_out", "c128_out",
    "__pir_divti3", "__pir_udivti3", "__pir_modti3", "__pir_umodti3",
    "__pir_atomic_load_16", "__pir_atomic_store_16",
    "__pir_atomic_rmw_16", "__pir_atomic_cmpxchg_16",
    UINT64_C(0x47F0000000000000), UINT64_C(0xC7E0000000000000),
    UINT64_C(0x47E0000000000000), UINT64_C(0x3BF0000000000000),
    UINT64_C(0x43F0000000000000)
};

static const WideIntSpec SPEC_I64 = {
    WIDE_KIND_I64,
    PIR_SCALAR_I64, PIR_SCALAR_I32,
    64u, 32u, 8u, 4u, 64u,
    UINT64_C(0xFFFFFFFF), UINT64_C(0x80000000), UINT64_C(0x7FFFFFFF),
    "i64", "h32", "i64_out", "c64_out",
    "__divdi3", "__udivdi3", "__moddi3", "__umoddi3",
    "__pir_atomic_load_8", "__pir_atomic_store_8",
    "__pir_atomic_rmw_8", "__pir_atomic_cmpxchg_8",
    UINT64_C(0x43F0000000000000), UINT64_C(0xC3E0000000000000),
    UINT64_C(0x43E0000000000000), UINT64_C(0x3DF0000000000000),
    UINT64_C(0x41F0000000000000)
};

static const WideIntSpec SPEC_I32 = {
    WIDE_KIND_I32,
    PIR_SCALAR_I32, PIR_SCALAR_I16,
    32u, 16u, 4u, 2u, 32u,
    UINT64_C(0xFFFF), UINT64_C(0x8000), UINT64_C(0x7FFF),
    "i32", "h16", "i32_out", "c32_out",
    "__divsi3", "__udivsi3", "__modsi3", "__umodsi3",
    "__pir_atomic_load_4", "__pir_atomic_store_4",
    "__pir_atomic_rmw_4", "__pir_atomic_cmpxchg_4",
    0u, 0u, 0u, 0u, 0u
};

enum {
    WIDE_INFO_SEXT  = 1u, /* Known to fit in signed half-width int */
    WIDE_INFO_ZEXT  = 2u, /* Known to fit in unsigned half-width int */
    WIDE_INFO_CONST = 4u  /* Known constant (value stored in val_const[]) */
};

typedef struct {
    PirValueId lo;
    PirValueId hi;
} WidePair;

typedef PIR_VEC(PirAliasPair) AliasPairVec;

typedef struct {
    const char *names[16];
    PirFuncId   ids[16];
    uint32_t    count;
} WideHelperCache;

static PirFuncId wide_cache_find(const WideHelperCache *hc, const char *name) {
    if (!hc) return PIR_INVALID_ID;
    for (uint32_t i = 0u; i < hc->count; ++i) {
        if (strcmp(hc->names[i], name) == 0) return hc->ids[i];
    }
    return PIR_INVALID_ID;
}

static void wide_cache_put(WideHelperCache *hc, const char *name, PirFuncId id) {
    if (!hc || id == PIR_INVALID_ID || hc->count >= 16u) return;
    hc->names[hc->count] = name;
    hc->ids[hc->count]   = id;
    hc->count++;
}

typedef struct {
    PirModule           *mod;
    const PirTargetSpec *target;
    const WideIntSpec   *spec;
    PirDiag             *diag;
    WideHelperCache     *hcache;
    PirFunction         *fn;
    PirFuncId            fi;
    PirBlockId           blk;
    PirInstIdVec        *out;
    PirInstIdVec        *entry_allocas;
    AliasPairVec        *aliases;
    const WidePair      *map;
    uint32_t             orig_vals;
    const uint8_t       *val_info;
    const uint64_t      *val_const;
    PirType              thalf;
    PirType              t8;
    PirType              tptr;
    PirType              tvoid;
    PirType              idx_ty;
    uint32_t             def_al;
    uint32_t             ln;
    uint32_t             lc;
} WideCtx;

/* =========================================================================
 * Target & Type Query Helpers
 * ========================================================================= */

static bool is_wide(const WideIntSpec *spec, PirType t) {
    return t.kind == PIR_TYPE_SCALAR && t.u.scalar == spec->wide_sc;
}

static bool is_16bit_mcu(PirArch arch) {
    return arch == PIR_ARCH_AVR || pir_arch_is_mcu16(arch);
}

static bool i64_needs_align8(PirArch arch) {
    return arch == PIR_ARCH_PPC32  || arch == PIR_ARCH_THUMB2 ||
           arch == PIR_ARCH_THUMB1 || arch == PIR_ARCH_ARM32  ||
           arch == PIR_ARCH_MIPS32 || arch == PIR_ARCH_XTENSA;
}

static uint32_t default_half_align(const WideIntSpec *spec, const PirTargetSpec *target) {
    if (spec->kind == WIDE_KIND_I32 && target->arch == PIR_ARCH_AVR) {
        return 1u;
    }
    return spec->half_bytes;
}

static uint32_t clamp_align(uint32_t align, uint32_t def_al) {
    return (align > 0u && align < def_al) ? align : def_al;
}

static uint32_t scalar_int_bits(PirScalarType sc) {
    switch (sc) {
        case PIR_SCALAR_I8:   return 8u;
        case PIR_SCALAR_I16:  return 16u;
        case PIR_SCALAR_I32:  return 32u;
        case PIR_SCALAR_I64:  return 64u;
        case PIR_SCALAR_I128: return 128u;
        case PIR_SCALAR_VOID:
        case PIR_SCALAR_F16:
        case PIR_SCALAR_F32:
        case PIR_SCALAR_F64:
        case PIR_SCALAR_PTR:
        case PIR_SCALAR_IPTR:
        case PIR_SCALAR_VALIST:
        default:              return 0u;
    }
}

static void split_wide_imm(const WideIntSpec *spec, const PirOperand *op,
                           uint64_t *out_lo, uint64_t *out_hi) {
    uint64_t lo = op->u.imm_int.lo;
    uint64_t hi = op->u.imm_int.hi;
    if (spec->kind == WIDE_KIND_I128) {
        if (op->u.imm_int.is_negative) {
            uint64_t nlo = ~lo + 1u;
            uint64_t cy  = (nlo == 0u) ? 1u : 0u;
            lo = nlo;
            hi = ~hi + cy;
        }
        *out_lo = lo;
        *out_hi = hi;
    } else {
        uint64_t v = op->u.imm_int.is_negative ? (UINT64_C(0) - lo) : lo;
        *out_lo = v & spec->half_mask;
        *out_hi = (v >> spec->half_bits) & spec->half_mask;
    }
}

static void operand_to_pair(const WideIntSpec *spec, const PirOperand *op,
                            const WidePair *map, PirOperand *out_lo, PirOperand *out_hi) {
    PirType thalf = pir_type_scalar(spec->half_sc);
    if (op->kind == PIR_OPER_VAL) {
        *out_lo = pir_op_val(map[op->u.val].lo, thalf);
        *out_hi = pir_op_val(map[op->u.val].hi, thalf);
    } else {
        uint64_t lo = 0u, hi = 0u;
        split_wide_imm(spec, op, &lo, &hi);
        *out_lo = pir_op_imm_i(lo, false, thalf);
        *out_hi = pir_op_imm_i(hi, false, thalf);
    }
}

static uint8_t classify_imm_halves(const WideIntSpec *spec, uint64_t lo, uint64_t hi) {
    uint8_t info = WIDE_INFO_CONST;
    if (hi == 0u) info |= WIDE_INFO_ZEXT;
    if ((hi == 0u && (lo & spec->half_sign_bit) == 0u) ||
        (hi == spec->half_mask && (lo & spec->half_sign_bit) != 0u)) {
        info |= WIDE_INFO_SEXT;
    }
    return info;
}

static uint8_t query_operand_info(const WideCtx *ctx, const PirOperand *op, uint64_t *out_const) {
    if (op->kind == PIR_OPER_IMM_INT) {
        uint64_t lo = 0u, hi = 0u;
        split_wide_imm(ctx->spec, op, &lo, &hi);
        if (out_const && ctx->spec->kind != WIDE_KIND_I128) {
            *out_const = lo | (hi << ctx->spec->half_bits);
        }
        return classify_imm_halves(ctx->spec, lo, hi);
    }
    if (op->kind == PIR_OPER_VAL && ctx->val_info && op->u.val < ctx->orig_vals) {
        uint8_t info = ctx->val_info[op->u.val];
        if (out_const && (info & WIDE_INFO_CONST) != 0u) {
            *out_const = ctx->val_const[op->u.val];
        }
        return info;
    }
    return 0u;
}

/* =========================================================================
 * Concise IR Emission & Shared Pair Load/Store Helpers
 * ========================================================================= */

static PirValueId w_bin(WideCtx *ctx, PirOpcode op, PirType ty, uint32_t flags,
                        PirOperand lhs, PirOperand rhs, PirValueId preset) {
    return pir_lower_emit_bin(ctx->mod, ctx->fn, ctx->blk, ctx->out,
                              op, ty, flags, lhs, rhs, ctx->ln, ctx->lc, preset);
}

static PirValueId w_un(WideCtx *ctx, PirOpcode op, PirType ty,
                       PirOperand src, PirValueId preset) {
    return pir_lower_emit_un(ctx->mod, ctx->fn, ctx->blk, ctx->out,
                             op, ty, src, ctx->ln, ctx->lc, preset);
}

static PirValueId w_sel(WideCtx *ctx, PirType ty, PirOperand cond,
                        PirOperand tv, PirOperand fv, PirValueId preset) {
    return pir_lower_emit_sel(ctx->mod, ctx->fn, ctx->blk, ctx->out,
                              ty, cond, tv, fv, ctx->ln, ctx->lc, preset);
}

static PirOperand w_ensure_val(WideCtx *ctx, PirOperand op) {
    if (op.kind == PIR_OPER_VAL) return op;
    PirValueId v = pir_lower_ensure_val(ctx->mod, ctx->fn, ctx->blk, ctx->out,
                                        op, op.type, ctx->ln, ctx->lc);
    return pir_op_val(v, op.type);
}

static void w_trap_if(WideCtx *ctx, PirValueId cond_i8) {
    pir_lower_emit_trap_if(ctx->mod, ctx->fn, ctx->blk, ctx->out, cond_i8, ctx->ln, ctx->lc);
}

static PirValueId w_alloca(WideCtx *ctx, const char *pfx, uint32_t bytes, uint32_t align) {
    return pir_fn_emit_entry_alloca(ctx->mod, ctx->fn, pfx, bytes, align,
                                    ctx->ln, ctx->lc, ctx->entry_allocas);
}

static void w_alias_or_const(WideCtx *ctx, PirValueId dst, PirOperand src, PirType ty) {
    if (src.kind == PIR_OPER_VAL) {
        PirAliasPair al = { dst, src.u.val };
        PIR_VEC_PUSH(ctx->aliases, al);
    } else {
        w_un(ctx, PIR_OP_CONST, ty, src, dst);
    }
}

static PirValueId w_ptr_add_half(WideCtx *ctx, PirOperand base_ptr, PirType pty) {
    if (base_ptr.kind == PIR_OPER_VAL) {
        return pir_emit_ptr_add_const(ctx->mod, ctx->fn, ctx->blk, ctx->out,
                                      base_ptr.u.val, ctx->spec->half_bytes,
                                      ctx->target, ctx->ln, ctx->lc);
    }
    PirInst pa = pir_make_inst(PIR_OP_PTR_ADD, ctx->idx_ty, ctx->ln, ctx->lc);
    pa.flags         = PIR_FLAG_INBOUNDS;
    pa.operand_count = 2u;
    pa.operands      = pir_alloc_ops(ctx->mod, 2u);
    pa.operands[0]   = base_ptr;
    pa.operands[1]   = pir_op_imm_i(ctx->spec->half_bytes, false, ctx->idx_ty);
    pa.results[0]    = pir_fn_new_val(ctx->mod, ctx->fn, "wp", pty,
                                      ctx->blk, PIR_INVALID_ID, 0u);
    pir_fn_append_inst(ctx->fn, ctx->out, pa);
    return pa.results[0];
}

static void emit_pair_load(WideCtx *ctx, PirOperand base_ptr, uint32_t align,
                           uint32_t flags, PirValueId rlo, PirValueId rhi) {
    bool be     = ctx->target->is_big_endian;
    PirType pty = pir_lower_resolve_ptr_type(ctx->mod, ctx->fn, base_ptr);
    PirInst l0  = pir_make_inst(PIR_OP_LOAD, ctx->thalf, ctx->ln, ctx->lc);
    l0.flags         = flags;
    l0.align         = align;
    l0.operand_count = 1u;
    l0.operands      = pir_alloc_ops(ctx->mod, 1u);
    l0.operands[0]   = base_ptr;
    l0.results[0]    = be ? rhi : rlo;
    pir_fn_append_inst(ctx->fn, ctx->out, l0);

    PirValueId p1 = w_ptr_add_half(ctx, base_ptr, pty);

    PirInst l1 = pir_make_inst(PIR_OP_LOAD, ctx->thalf, ctx->ln, ctx->lc);
    l1.flags         = flags;
    l1.align         = align;
    l1.operand_count = 1u;
    l1.operands      = pir_alloc_ops(ctx->mod, 1u);
    l1.operands[0]   = pir_op_val(p1, pty);
    l1.results[0]    = be ? rlo : rhi;
    pir_fn_append_inst(ctx->fn, ctx->out, l1);
}

static void emit_pair_store(WideCtx *ctx, PirOperand base_ptr, PirOperand vlo, PirOperand vhi,
                            uint32_t align, uint32_t flags) {
    bool be     = ctx->target->is_big_endian;
    PirType pty = pir_lower_resolve_ptr_type(ctx->mod, ctx->fn, base_ptr);
    PirInst s0  = pir_make_inst(PIR_OP_STORE, ctx->thalf, ctx->ln, ctx->lc);
    s0.flags         = flags;
    s0.align         = align;
    s0.operand_count = 2u;
    s0.operands      = pir_alloc_ops(ctx->mod, 2u);
    s0.operands[0]   = be ? vhi : vlo;
    s0.operands[1]   = base_ptr;
    pir_fn_append_inst(ctx->fn, ctx->out, s0);

    PirValueId p1 = w_ptr_add_half(ctx, base_ptr, pty);

    PirInst s1 = pir_make_inst(PIR_OP_STORE, ctx->thalf, ctx->ln, ctx->lc);
    s1.flags         = flags;
    s1.align         = align;
    s1.operand_count = 2u;
    s1.operands      = pir_alloc_ops(ctx->mod, 2u);
    s1.operands[0]   = be ? vlo : vhi;
    s1.operands[1]   = pir_op_val(p1, pty);
    pir_fn_append_inst(ctx->fn, ctx->out, s1);
}

static void expand_branch_target(PirModule *mod, const WideIntSpec *spec,
                                 PirBranchTarget *bt, const WidePair *map) {
    if (bt->arg_count == 0u) return;
    bool has_any = false;
    for (uint32_t k = 0u; k < bt->arg_count; ++k) {
        if (is_wide(spec, bt->args[k].type)) { has_any = true; break; }
    }
    if (!has_any) return;
    PIR_VEC(PirOperand) nargs = {0};
    for (uint32_t k = 0u; k < bt->arg_count; ++k) {
        if (is_wide(spec, bt->args[k].type)) {
            PirOperand lo, hi;
            operand_to_pair(spec, &bt->args[k], map, &lo, &hi);
            PIR_VEC_PUSH(&nargs, lo);
            PIR_VEC_PUSH(&nargs, hi);
        } else {
            PIR_VEC_PUSH(&nargs, bt->args[k]);
        }
    }
    bt->arg_count = nargs.len;
    bt->args      = pir_alloc_ops(mod, nargs.len);
    memcpy(bt->args, nargs.data, nargs.len * sizeof(PirOperand));
    PIR_VEC_FREE(&nargs);
}

#define WIDE_MAX_RET_SLOTS 16u

typedef struct {
    uint32_t ret_count;
    PirType  ret_types[WIDE_MAX_RET_SLOTS];
    bool     has_wide;
    bool     uses_multiret;
    uint32_t orig_params;
} WideRetSnapshot;

static bool wide_ret_uses_multiret(const PirTargetSpec *target,
                                   const WideIntSpec *spec,
                                   PirCallingConv cc,
                                   uint32_t orig_rc) {
    if (cc != PIR_CC_C) {
        /* For internal PIR functions on 32-bit ARM/Thumb/RV32 returning a single i64,
         * return as native (i32, i32) pair in r0:r1 / a0:a1 instead of a stack retbuf,
         * avoiding stack slots and enabling tail-recursion elimination in callers. */
        if (spec->kind == WIDE_KIND_I64 && orig_rc == 1u &&
            (target->arch == PIR_ARCH_THUMB1 || target->arch == PIR_ARCH_THUMB2 ||
             target->arch == PIR_ARCH_RV32   || target->arch == PIR_ARCH_RV32EC)) {
            return true;
        }
        return false;
    }
    if (spec->kind == WIDE_KIND_I128 &&
        pir_abi_ret_uses_hidden_sret(target, pir_type_scalar(PIR_SCALAR_I128))) {
        return false;
    }
    if (spec->kind == WIDE_KIND_I64 && target->arch == PIR_ARCH_I8086) {
        return false;
    }
    return true;
}

static bool ret_list_has_wide(const WideIntSpec *spec, PirType ret_type,
                              const PirType *ret_types, uint32_t ret_count) {
    uint32_t rc = pir_ret_list_count(ret_type, ret_count);
    for (uint32_t r = 0u; r < rc; ++r) {
        if (is_wide(spec, pir_ret_list_type(ret_type, ret_types, ret_count, r))) {
            return true;
        }
    }
    return false;
}

/* =========================================================================
 * Unified Function / Signature Parameter & Return Splitter
 * ========================================================================= */

static void apply_split_param_abi(const PirTargetSpec *target, const WideIntSpec *spec,
                                  bool is_c, uint32_t *in_group_rem, uint8_t orig_gw,
                                  uint32_t *first_align, uint8_t *first_gw, uint8_t *second_gw) {
    if (spec->kind == WIDE_KIND_I32) {
        if (*in_group_rem > 0u) {
            *first_gw = 0u;
            (*in_group_rem)--;
        } else if (orig_gw >= 2u) {
            *first_gw = (uint8_t)(orig_gw * 2u);
            *in_group_rem = (uint32_t)orig_gw - 1u;
        } else if (target->arch == PIR_ARCH_AVR && is_c) {
            *first_gw = 2u;
        }
        *second_gw = 0u;
    } else if (spec->kind == WIDE_KIND_I64) {
        if (i64_needs_align8(target->arch) && is_c && *first_align < 8u) {
            *first_align = 8u;
        }
        if (is_16bit_mcu(target->arch) && is_c) {
            *first_gw  = 2u;
            *second_gw = 0u;
        }
    }
}

/* Splits wide params and wide return for both defined functions (fn != NULL, map != NULL)
 * and extern declarations / PirSigDef (fn == NULL, map == NULL). Returns ret_out_val
 * (or PIR_INVALID_ID if not returning wide or not a defined function). */
static PirValueId split_wide_signature(PirModule *mod, const PirTargetSpec *target,
                                       const WideIntSpec *spec, PirFunction *fn,
                                       const WidePair *map, PirCallingConv cc,
                                       uint32_t *attrs_io, PirParamDecl **params_io,
                                       uint32_t *count_io, PirType *ret_ty_io,
                                       PirType **ret_types_io, uint32_t *ret_count_io,
                                       PirCabiRetInfo *cabi_ret_io) {
    PirParamDecl *old_p = *params_io;
    uint32_t      old_n = *count_io;
    bool ret_has_wide   = ret_list_has_wide(spec, *ret_ty_io, *ret_types_io, *ret_count_io);
    bool has_any        = ret_has_wide;
    for (uint32_t i = 0u; i < old_n && !has_any; ++i) {
        if (is_wide(spec, old_p[i].type)) has_any = true;
    }
    if (!has_any) return PIR_INVALID_ID;

    PirType thalf = pir_type_scalar(spec->half_sc);
    PirType tptr  = pir_type_scalar(PIR_SCALAR_PTR);
    PirType tvoid = pir_type_scalar(PIR_SCALAR_VOID);
    bool swap_be  = target->is_big_endian;
    bool is_c     = (cc == PIR_CC_C);

    PIR_VEC(PirParamDecl) np = {0};
    PirValueId ret_out_val = PIR_INVALID_ID;

    if (ret_has_wide) {
        uint32_t orig_rc = pir_ret_list_count(*ret_ty_io, *ret_count_io);
        if (wide_ret_uses_multiret(target, spec, cc, orig_rc)) {
            PirType new_rets[WIDE_MAX_RET_SLOTS];
            uint32_t new_rc = 0u;
            for (uint32_t r = 0u; r < orig_rc; ++r) {
                PirType rt = pir_ret_list_type(*ret_ty_io, *ret_types_io, *ret_count_io, r);
                if (is_wide(spec, rt)) {
                    if (new_rc + 2u <= WIDE_MAX_RET_SLOTS) {
                        new_rets[new_rc++] = thalf;
                        new_rets[new_rc++] = thalf;
                    }
                } else if (new_rc < WIDE_MAX_RET_SLOTS) {
                    new_rets[new_rc++] = rt;
                }
            }
            pir_set_ret_types(mod, ret_ty_io, ret_types_io, ret_count_io, new_rets, new_rc);
            if (spec->kind == WIDE_KIND_I32) {
                *attrs_io &= ~(uint32_t)(PIR_FATTR_RET_SIGNEXT | PIR_FATTR_RET_ZEROEXT);
            }
        } else {
            PirParamDecl op;
            memset(&op, 0, sizeof(op));
            op.type = tptr; op.abi_type = tvoid; op.val_id = PIR_INVALID_ID;
            if (fn) {
                ret_out_val = pir_fn_new_val(mod, fn, spec->out_pfx, tptr, PIR_INVALID_ID, PIR_INVALID_ID, 0u);
                op.name   = fn->values.data[ret_out_val].name;
                op.val_id = ret_out_val;
            }
            PIR_VEC_PUSH(&np, op);
            pir_set_ret_types(mod, ret_ty_io, ret_types_io, ret_count_io, NULL, 0u);
            uint32_t clear_ret = (spec->kind == WIDE_KIND_I32)
                                 ? (uint32_t)(PIR_FATTR_RET_SIGNEXT | PIR_FATTR_RET_ZEROEXT | PIR_FATTR_READONLY)
                                 : (uint32_t)PIR_FATTR_READONLY;
            *attrs_io &= ~clear_ret;
            if (is_c) {
                pir_abi_set_hidden_sret_cabi(target, spec->wide_bytes, pir_i128_align(target), cabi_ret_io);
            }
        }
    }

    uint32_t in_group_rem = 0u;
    for (uint32_t i = 0u; i < old_n; ++i) {
        if (is_wide(spec, old_p[i].type)) {
            PirParamDecl p0 = old_p[i];
            PirParamDecl p1 = old_p[i];
            p0.type = thalf; p1.type = thalf;
            if (spec->kind == WIDE_KIND_I32) {
                uint32_t clear_p = (uint32_t)(PIR_PATTR_SIGNEXT | PIR_PATTR_ZEROEXT);
                p0.attrs &= ~clear_p; p1.attrs &= ~clear_p;
            }
            apply_split_param_abi(target, spec, is_c, &in_group_rem, old_p[i].abi_group_words,
                                  &p0.abi_stack_align, &p0.abi_group_words, &p1.abi_group_words);
            p1.abi_stack_align = 0u;
            if (fn && map) {
                PirValueId lo_id = old_p[i].val_id;
                PirValueId hi_id = map[lo_id].hi;
                p0.val_id = swap_be ? hi_id : lo_id;
                p0.name   = fn->values.data[p0.val_id].name;
                p1.val_id = swap_be ? lo_id : hi_id;
                p1.name   = fn->values.data[p1.val_id].name;
            } else {
                p1.name = NULL; p1.val_id = PIR_INVALID_ID;
            }
            PIR_VEC_PUSH(&np, p0);
            PIR_VEC_PUSH(&np, p1);
        } else {
            if (in_group_rem > 0u) in_group_rem--;
            PIR_VEC_PUSH(&np, old_p[i]);
        }
    }

    if (fn) {
        for (uint32_t k = 0u; k < np.len; ++k) {
            if (np.data[k].val_id != PIR_INVALID_ID) fn->values.data[np.data[k].val_id].param_index = k;
        }
    }
    *count_io = np.len;
    if (np.len > 0u) {
        *params_io = PIR_ARENA_NEW_ARRAY(&mod->arena, PirParamDecl, np.len);
        memcpy(*params_io, np.data, np.len * sizeof(PirParamDecl));
    } else {
        *params_io = NULL;
    }
    PIR_VEC_FREE(&np);
    return ret_out_val;
}

/* =========================================================================
 * Arithmetic, Multiply, Shift, Comparison & Division Emitters
 * ========================================================================= */

static PirValueId emit_carry_op(WideCtx *ctx, PirOpcode op, PirOperand a, PirOperand b,
                                PirOperand cin, PirValueId r0_preset, PirValueId r1_preset,
                                PirValueId *out_carry) {
    PirInst ins = pir_make_inst(op, ctx->thalf, ctx->ln, ctx->lc);
    ins.operand_count = 3u;
    ins.operands      = pir_alloc_ops(ctx->mod, 3u);
    ins.operands[0]   = a;
    ins.operands[1]   = b;
    ins.operands[2]   = cin;
    ins.results[0]    = (r0_preset != PIR_INVALID_ID)
                        ? r0_preset
                        : pir_fn_new_val(ctx->mod, ctx->fn, "cw", ctx->thalf, ctx->blk, PIR_INVALID_ID, 0u);
    ins.results[1]    = (r1_preset != PIR_INVALID_ID)
                        ? r1_preset
                        : pir_fn_new_val(ctx->mod, ctx->fn, "cy", ctx->t8, ctx->blk, PIR_INVALID_ID, 1u);
    pir_fn_append_inst(ctx->fn, ctx->out, ins);
    if (out_carry) *out_carry = ins.results[1];
    return ins.results[0];
}

static void emit_wide_addsub_pair(WideCtx *ctx, bool is_add,
                                  PirOperand alo, PirOperand ahi,
                                  PirOperand blo, PirOperand bhi,
                                  PirValueId rlo_preset, PirValueId rhi_preset,
                                  PirValueId *out_lo, PirValueId *out_hi,
                                  PirValueId *out_ovf_u) {
    PirType th = ctx->thalf;
    PirType t8 = ctx->t8;
    PirOpcode op = is_add ? PIR_OP_ADD : PIR_OP_SUB;
    PirValueId lo = w_bin(ctx, op, th, 0u, alo, blo, rlo_preset);
    PirValueId c0 = is_add
        ? w_bin(ctx, PIR_OP_CMP_LT_U, th, 0u, pir_op_val(lo, th), alo, PIR_INVALID_ID)
        : w_bin(ctx, PIR_OP_CMP_LT_U, th, 0u, alo, blo, PIR_INVALID_ID);
    PirValueId c_ext = w_un(ctx, PIR_OP_ZEXT, th, pir_op_val(c0, t8), PIR_INVALID_ID);
    PirValueId h0    = w_bin(ctx, op, th, 0u, ahi, bhi, PIR_INVALID_ID);
    PirValueId hi    = w_bin(ctx, op, th, 0u, pir_op_val(h0, th), pir_op_val(c_ext, th), rhi_preset);
    if (out_lo) *out_lo = lo;
    if (out_hi) *out_hi = hi;
    if (out_ovf_u) {
        PirValueId o1 = is_add
            ? w_bin(ctx, PIR_OP_CMP_LT_U, th, 0u, pir_op_val(h0, th), ahi, PIR_INVALID_ID)
            : w_bin(ctx, PIR_OP_CMP_LT_U, th, 0u, ahi, bhi, PIR_INVALID_ID);
        PirValueId o2 = is_add
            ? w_bin(ctx, PIR_OP_CMP_LT_U, th, 0u, pir_op_val(hi, th), pir_op_val(h0, th), PIR_INVALID_ID)
            : w_bin(ctx, PIR_OP_CMP_LT_U, th, 0u, pir_op_val(h0, th), pir_op_val(c_ext, th), PIR_INVALID_ID);
        *out_ovf_u = w_bin(ctx, PIR_OP_OR, t8, 0u, pir_op_val(o1, t8), pir_op_val(o2, t8), PIR_INVALID_ID);
    }
}

static void emit_neg_wide(WideCtx *ctx, PirOperand lo, PirOperand hi,
                          PirValueId *out_lo, PirValueId *out_hi) {
    PirType th = ctx->thalf;
    PirType t8 = ctx->t8;
    PirOperand zero = pir_op_imm_i(0u, false, th);
    if (ctx->spec->kind == WIDE_KIND_I128) {
        PirValueId bw = PIR_INVALID_ID;
        *out_lo = emit_carry_op(ctx, PIR_OP_SUB_BORROW, zero, lo,
                                pir_op_imm_i(0u, false, t8), PIR_INVALID_ID, PIR_INVALID_ID, &bw);
        *out_hi = emit_carry_op(ctx, PIR_OP_SUB_BORROW, zero, hi,
                                pir_op_val(bw, t8), PIR_INVALID_ID, PIR_INVALID_ID, NULL);
        return;
    }
    emit_wide_addsub_pair(ctx, false, zero, zero, lo, hi,
                          PIR_INVALID_ID, PIR_INVALID_ID, out_lo, out_hi, NULL);
}

static PirValueId emit_signed_addsub_ovf(WideCtx *ctx, bool is_add, PirOperand ahi,
                                         PirOperand bhi, PirValueId rhi, PirValueId preset) {
    PirType th = ctx->thalf;
    PirValueId x1 = w_bin(ctx, PIR_OP_XOR, th, 0u, ahi, is_add ? pir_op_val(rhi, th) : bhi, PIR_INVALID_ID);
    PirValueId x2 = w_bin(ctx, PIR_OP_XOR, th, 0u, is_add ? bhi : ahi, pir_op_val(rhi, th), PIR_INVALID_ID);
    PirValueId an = w_bin(ctx, PIR_OP_AND, th, 0u, pir_op_val(x1, th), pir_op_val(x2, th), PIR_INVALID_ID);
    return w_bin(ctx, PIR_OP_CMP_LT_S, th, 0u, pir_op_val(an, th), pir_op_imm_i(0u, false, th), preset);
}

static void emit_add_sub_wide(WideCtx *ctx, const PirInst *copy,
                              PirValueId rlo, PirValueId rhi) {
    PirType t8 = ctx->t8;
    PirOperand alo, ahi, blo, bhi;
    operand_to_pair(ctx->spec, &copy->operands[0], ctx->map, &alo, &ahi);
    operand_to_pair(ctx->spec, &copy->operands[1], ctx->map, &blo, &bhi);

    bool is_add = (copy->op == PIR_OP_ADD || copy->op == PIR_OP_ADD_CARRY ||
                   copy->op == PIR_OP_ADD_OVF_U || copy->op == PIR_OP_ADD_OVF_S);

    if (ctx->spec->kind == WIDE_KIND_I128 ||
        copy->op == PIR_OP_ADD_CARRY || copy->op == PIR_OP_SUB_BORROW ||
        copy->op == PIR_OP_ADD_OVF_U || copy->op == PIR_OP_SUB_OVF_U ||
        copy->op == PIR_OP_ADD_OVF_S || copy->op == PIR_OP_SUB_OVF_S) {
        PirOpcode cop = is_add ? PIR_OP_ADD_CARRY : PIR_OP_SUB_BORROW;
        bool has_cin  = (copy->op == PIR_OP_ADD_CARRY || copy->op == PIR_OP_SUB_BORROW);
        bool ret_u_ov = (copy->op == PIR_OP_ADD_OVF_U || copy->op == PIR_OP_SUB_OVF_U);
        bool ret_s_ov = (copy->op == PIR_OP_ADD_OVF_S || copy->op == PIR_OP_SUB_OVF_S);
        PirOperand cin = has_cin ? copy->operands[2] : pir_op_imm_i(0u, false, t8);
        PirValueId c_mid = PIR_INVALID_ID, c_out = PIR_INVALID_ID;
        (void)emit_carry_op(ctx, cop, alo, blo, cin, rlo, PIR_INVALID_ID, &c_mid);
        (void)emit_carry_op(ctx, cop, ahi, bhi, pir_op_val(c_mid, t8), rhi,
                            (has_cin || ret_u_ov) ? copy->results[1] : PIR_INVALID_ID, &c_out);
        if (ret_s_ov) {
            (void)emit_signed_addsub_ovf(ctx, is_add, ahi, bhi, rhi, copy->results[1]);
        } else if (!has_cin && !ret_u_ov) {
            if (copy->flags & PIR_FLAG_TRAP_U) {
                w_trap_if(ctx, c_out);
            } else if (copy->flags & PIR_FLAG_TRAP_S) {
                w_trap_if(ctx, emit_signed_addsub_ovf(ctx, is_add, ahi, bhi, rhi, PIR_INVALID_ID));
            }
        }
        return;
    }

    /* Post-optional_ops path (i64 & i32): explicit carry/borrow via CMP_LT_U. */
    PirValueId ovf_u = PIR_INVALID_ID;
    emit_wide_addsub_pair(ctx, is_add, alo, ahi, blo, bhi, rlo, rhi, NULL, NULL,
                          (copy->flags & PIR_FLAG_TRAP_U) ? &ovf_u : NULL);
    if (copy->flags & PIR_FLAG_TRAP_U) {
        w_trap_if(ctx, ovf_u);
    } else if (copy->flags & PIR_FLAG_TRAP_S) {
        w_trap_if(ctx, emit_signed_addsub_ovf(ctx, is_add, ahi, bhi, rhi, PIR_INVALID_ID));
    }
}

/* Half x Half -> Full unsigned multiply: uses HW mul_wide_u when available (or always for i128
 * since optional_ops runs after i128), else schoolbook quarter-width decomposition with compact
 * constant fast paths for !has_mul_wide targets (MSP430, PIC16, RV32, Thumb1, etc.). */
static void emit_mul_half_wide_u(WideCtx *ctx, PirOperand a, PirOperand b,
                                 PirValueId rlo_preset, PirValueId *out_lo, PirValueId *out_hi) {
    PirType th = ctx->thalf;
    if (ctx->spec->kind == WIDE_KIND_I128 || ctx->target->caps.has_mul_wide) {
        PirInst mw = pir_make_inst(PIR_OP_MUL_WIDE_U, th, ctx->ln, ctx->lc);
        mw.operand_count = 2u; mw.operands = pir_alloc_ops(ctx->mod, 2u);
        mw.operands[0] = a; mw.operands[1] = b;
        mw.results[0]  = (rlo_preset != PIR_INVALID_ID)
                         ? rlo_preset
                         : pir_fn_new_val(ctx->mod, ctx->fn, "mwl", th, ctx->blk, PIR_INVALID_ID, 0u);
        mw.results[1]  = pir_fn_new_val(ctx->mod, ctx->fn, "mwh", th, ctx->blk, PIR_INVALID_ID, 1u);
        pir_fn_append_inst(ctx->fn, ctx->out, mw);
        *out_lo = mw.results[0];
        *out_hi = mw.results[1];
        return;
    }

    uint32_t qbits = ctx->spec->half_bits / 2u;
    uint64_t qmask = (UINT64_C(1) << qbits) - 1u;
    PirOperand mq = pir_op_imm_i(qmask, false, th);
    PirOperand sq = pir_op_imm_i(qbits, false, th);

    /* Compact constant fast paths when decomposing without HW mul_wide. */
    if (a.kind == PIR_OPER_IMM_INT && b.kind != PIR_OPER_IMM_INT) {
        PirOperand tmp = a; a = b; b = tmp;
    }
    if (b.kind == PIR_OPER_IMM_INT) {
        uint64_t bv = (b.u.imm_int.is_negative ? (UINT64_C(0) - b.u.imm_int.lo) : b.u.imm_int.lo)
                      & ctx->spec->half_mask;
        if (bv == 0u) {
            *out_lo = w_un(ctx, PIR_OP_CONST, th, pir_op_imm_i(0u, false, th), rlo_preset);
            *out_hi = w_un(ctx, PIR_OP_CONST, th, pir_op_imm_i(0u, false, th), PIR_INVALID_ID);
            return;
        }
        if (bv == 1u) {
            *out_lo = w_bin(ctx, PIR_OP_OR, th, 0u, a, pir_op_imm_i(0u, false, th), rlo_preset);
            *out_hi = w_un(ctx, PIR_OP_CONST, th, pir_op_imm_i(0u, false, th), PIR_INVALID_ID);
            return;
        }
        if ((bv & (bv - 1u)) == 0u) {
            uint32_t sh = 0u;
            while ((bv >> sh) > 1u) sh++;
            *out_lo = w_bin(ctx, PIR_OP_SHL, th, 0u,
                            a, pir_op_imm_i(sh, false, th), rlo_preset);
            *out_hi = w_bin(ctx, PIR_OP_SHR, th, 0u,
                            a, pir_op_imm_i(ctx->spec->half_bits - sh, false, th), PIR_INVALID_ID);
            return;
        }
        if (bv <= qmask) {
            /* Half x Quarter multiply: only two quarter-width products (b1 == 0). */
            PirValueId a0     = w_bin(ctx, PIR_OP_AND, th, 0u, a, mq, PIR_INVALID_ID);
            PirValueId a1     = w_bin(ctx, PIR_OP_SHR, th, 0u, a, sq, PIR_INVALID_ID);
            PirValueId p00    = w_bin(ctx, PIR_OP_MUL, th, 0u, pir_op_val(a0, th), b, PIR_INVALID_ID);
            PirValueId p10    = w_bin(ctx, PIR_OP_MUL, th, 0u, pir_op_val(a1, th), b, PIR_INVALID_ID);
            PirValueId p00_hi = w_bin(ctx, PIR_OP_SHR, th, 0u, pir_op_val(p00, th), sq, PIR_INVALID_ID);
            PirValueId mid    = w_bin(ctx, PIR_OP_ADD, th, 0u, pir_op_val(p10, th), pir_op_val(p00_hi, th), PIR_INVALID_ID);
            PirValueId p00_lo = w_bin(ctx, PIR_OP_AND, th, 0u, pir_op_val(p00, th), mq, PIR_INVALID_ID);
            PirValueId mid_sh = w_bin(ctx, PIR_OP_SHL, th, 0u, pir_op_val(mid, th), sq, PIR_INVALID_ID);
            *out_lo = w_bin(ctx, PIR_OP_OR,  th, 0u, pir_op_val(p00_lo, th), pir_op_val(mid_sh, th), rlo_preset);
            *out_hi = w_bin(ctx, PIR_OP_SHR, th, 0u, pir_op_val(mid, th), sq, PIR_INVALID_ID);
            return;
        }
    }

    pir_lower_emit_schoolbook_mul_u(ctx->mod, ctx->fn, ctx->blk, ctx->out,
                                    th, ctx->spec->half_bits, a, b,
                                    rlo_preset, PIR_INVALID_ID, out_lo, out_hi,
                                    ctx->ln, ctx->lc);
}

static PirValueId emit_mul_ovf_u(WideCtx *ctx, PirOperand alo, PirOperand ahi,
                                 PirOperand blo, PirOperand bhi,
                                 PirValueId rlo, PirValueId rhi) {
    PirType th = ctx->thalf;
    PirType t8 = ctx->t8;
    PirValueId m0l = PIR_INVALID_ID, m0h = PIR_INVALID_ID;
    PirValueId m1l = PIR_INVALID_ID, m1h = PIR_INVALID_ID;
    PirValueId m2l = PIR_INVALID_ID, m2h = PIR_INVALID_ID;
    emit_mul_half_wide_u(ctx, alo, blo, rlo, &m0l, &m0h);
    emit_mul_half_wide_u(ctx, alo, bhi, PIR_INVALID_ID, &m1l, &m1h);
    emit_mul_half_wide_u(ctx, ahi, blo, PIR_INVALID_ID, &m2l, &m2h);

    PirValueId c1 = PIR_INVALID_ID, c2 = PIR_INVALID_ID;
    if (ctx->spec->kind == WIDE_KIND_I128) {
        PirValueId mt0 = emit_carry_op(ctx, PIR_OP_ADD_CARRY, pir_op_val(m0h, th), pir_op_val(m1l, th),
                                       pir_op_imm_i(0u, false, t8), PIR_INVALID_ID, PIR_INVALID_ID, &c1);
        (void)emit_carry_op(ctx, PIR_OP_ADD_CARRY, pir_op_val(mt0, th), pir_op_val(m2l, th),
                            pir_op_imm_i(0u, false, t8), rhi, PIR_INVALID_ID, &c2);
    } else {
        PirValueId mt0 = w_bin(ctx, PIR_OP_ADD, th, 0u,
                               pir_op_val(m0h, th), pir_op_val(m1l, th), PIR_INVALID_ID);
        c1 = w_bin(ctx, PIR_OP_CMP_LT_U, th, 0u, pir_op_val(mt0, th), pir_op_val(m0h, th), PIR_INVALID_ID);
        PirValueId mhi = w_bin(ctx, PIR_OP_ADD, th, 0u,
                               pir_op_val(mt0, th), pir_op_val(m2l, th), rhi);
        c2 = w_bin(ctx, PIR_OP_CMP_LT_U, th, 0u, pir_op_val(mhi, th), pir_op_val(mt0, th), PIR_INVALID_ID);
    }

    PirValueId ah_nz   = w_bin(ctx, PIR_OP_CMP_NE, th, 0u, ahi, pir_op_imm_i(0u, false, th), PIR_INVALID_ID);
    PirValueId bh_nz   = w_bin(ctx, PIR_OP_CMP_NE, th, 0u, bhi, pir_op_imm_i(0u, false, th), PIR_INVALID_ID);
    PirValueId both_hi = w_bin(ctx, PIR_OP_AND, t8, 0u, pir_op_val(ah_nz, t8), pir_op_val(bh_nz, t8), PIR_INVALID_ID);
    PirValueId hi_or   = w_bin(ctx, PIR_OP_OR, th, 0u, pir_op_val(m1h, th), pir_op_val(m2h, th), PIR_INVALID_ID);
    PirValueId hi_nz   = w_bin(ctx, PIR_OP_CMP_NE, th, 0u, pir_op_val(hi_or, th), pir_op_imm_i(0u, false, th), PIR_INVALID_ID);
    PirValueId cy_or   = w_bin(ctx, PIR_OP_OR, t8, 0u, pir_op_val(c1, t8), pir_op_val(c2, t8), PIR_INVALID_ID);
    PirValueId o1      = w_bin(ctx, PIR_OP_OR, t8, 0u, pir_op_val(both_hi, t8), pir_op_val(hi_nz, t8), PIR_INVALID_ID);
    return w_bin(ctx, PIR_OP_OR, t8, 0u, pir_op_val(o1, t8), pir_op_val(cy_or, t8), PIR_INVALID_ID);
}

static void emit_mul_wide_op(WideCtx *ctx, const PirInst *copy,
                             PirValueId rlo, PirValueId rhi) {
    PirType th = ctx->thalf;
    PirType t8 = ctx->t8;
    PirOperand alo, ahi, blo, bhi;
    operand_to_pair(ctx->spec, &copy->operands[0], ctx->map, &alo, &ahi);
    operand_to_pair(ctx->spec, &copy->operands[1], ctx->map, &blo, &bhi);

    bool need_ovf_u = (copy->op == PIR_OP_MUL_OVF_U) ||
                      (copy->op == PIR_OP_MUL && (copy->flags & PIR_FLAG_TRAP_U) != 0u);
    bool need_ovf_s = (copy->op == PIR_OP_MUL_OVF_S) ||
                      (copy->op == PIR_OP_MUL && (copy->flags & PIR_FLAG_TRAP_S) != 0u);

    if (need_ovf_u) {
        PirValueId ov = emit_mul_ovf_u(ctx, alo, ahi, blo, bhi, rlo, rhi);
        if (copy->op == PIR_OP_MUL_OVF_U) {
            PirAliasPair al = { copy->results[1], ov };
            PIR_VEC_PUSH(ctx->aliases, al);
        } else {
            w_trap_if(ctx, ov);
        }
        return;
    }

    if (need_ovf_s) {
        PirValueId na = w_bin(ctx, PIR_OP_CMP_LT_S, th, 0u, ahi, pir_op_imm_i(0u, false, th), PIR_INVALID_ID);
        PirValueId nb = w_bin(ctx, PIR_OP_CMP_LT_S, th, 0u, bhi, pir_op_imm_i(0u, false, th), PIR_INVALID_ID);
        PirValueId nr = w_bin(ctx, PIR_OP_XOR, t8, 0u, pir_op_val(na, t8), pir_op_val(nb, t8), PIR_INVALID_ID);
        PirValueId nalo = PIR_INVALID_ID, nahi = PIR_INVALID_ID;
        PirValueId nblo = PIR_INVALID_ID, nbhi = PIR_INVALID_ID;
        emit_neg_wide(ctx, alo, ahi, &nalo, &nahi);
        emit_neg_wide(ctx, blo, bhi, &nblo, &nbhi);
        PirValueId ual = w_sel(ctx, th, pir_op_val(na, t8), pir_op_val(nalo, th), alo, PIR_INVALID_ID);
        PirValueId uah = w_sel(ctx, th, pir_op_val(na, t8), pir_op_val(nahi, th), ahi, PIR_INVALID_ID);
        PirValueId ubl = w_sel(ctx, th, pir_op_val(nb, t8), pir_op_val(nblo, th), blo, PIR_INVALID_ID);
        PirValueId ubh = w_sel(ctx, th, pir_op_val(nb, t8), pir_op_val(nbhi, th), bhi, PIR_INVALID_ID);
        PirValueId plo = pir_fn_new_val(ctx->mod, ctx->fn, "plo", th, ctx->blk, PIR_INVALID_ID, 0u);
        PirValueId phi = pir_fn_new_val(ctx->mod, ctx->fn, "phi", th, ctx->blk, PIR_INVALID_ID, 0u);
        PirValueId uov = emit_mul_ovf_u(ctx, pir_op_val(ual, th), pir_op_val(uah, th),
                                        pir_op_val(ubl, th), pir_op_val(ubh, th), plo, phi);

        /* Signed magnitude fit: !nr => phi <= SMAX (phi >=s 0);
         * nr => phi < SIGN_BIT || (phi == SIGN_BIT && plo == 0). */
        PirValueId hi_msb   = w_bin(ctx, PIR_OP_CMP_LT_S, th, 0u, pir_op_val(phi, th), pir_op_imm_i(0u, false, th), PIR_INVALID_ID);
        PirValueId is_min_h = w_bin(ctx, PIR_OP_CMP_EQ, th, 0u, pir_op_val(phi, th), pir_op_imm_i(ctx->spec->half_sign_bit, false, th), PIR_INVALID_ID);
        PirValueId is_min_l = w_bin(ctx, PIR_OP_CMP_EQ, th, 0u, pir_op_val(plo, th), pir_op_imm_i(0u, false, th), PIR_INVALID_ID);
        PirValueId is_min   = w_bin(ctx, PIR_OP_AND, t8, 0u, pir_op_val(is_min_h, t8), pir_op_val(is_min_l, t8), PIR_INVALID_ID);
        PirValueId not_min  = w_bin(ctx, PIR_OP_XOR, t8, 0u, pir_op_val(is_min, t8), pir_op_imm_i(1u, false, t8), PIR_INVALID_ID);
        PirValueId neg_bad  = w_bin(ctx, PIR_OP_AND, t8, 0u, pir_op_val(hi_msb, t8), pir_op_val(not_min, t8), PIR_INVALID_ID);
        PirValueId rng_bad  = w_sel(ctx, t8, pir_op_val(nr, t8), pir_op_val(neg_bad, t8), pir_op_val(hi_msb, t8), PIR_INVALID_ID);
        PirValueId ov       = w_bin(ctx, PIR_OP_OR, t8, 0u, pir_op_val(uov, t8), pir_op_val(rng_bad, t8),
                                    (copy->op == PIR_OP_MUL_OVF_S) ? copy->results[1] : PIR_INVALID_ID);
        if (copy->op == PIR_OP_MUL) {
            w_trap_if(ctx, ov);
        }
        PirValueId npl = PIR_INVALID_ID, nph = PIR_INVALID_ID;
        emit_neg_wide(ctx, pir_op_val(plo, th), pir_op_val(phi, th), &npl, &nph);
        w_sel(ctx, th, pir_op_val(nr, t8), pir_op_val(npl, th), pir_op_val(plo, th), rlo);
        w_sel(ctx, th, pir_op_val(nr, t8), pir_op_val(nph, th), pir_op_val(phi, th), rhi);
        return;
    }

    /* Non-trapping MUL: narrow sext/zext operands -> single half-width widening multiply! */
    if (ctx->spec->kind != WIDE_KIND_I128) {
        uint64_t cv0 = 0u, cv1 = 0u;
        uint8_t inf0 = query_operand_info(ctx, &copy->operands[0], &cv0);
        uint8_t inf1 = query_operand_info(ctx, &copy->operands[1], &cv1);
        if ((inf0 & WIDE_INFO_CONST) != 0u) {
            alo = pir_op_imm_i(cv0 & ctx->spec->half_mask, false, th);
            ahi = pir_op_imm_i((cv0 >> ctx->spec->half_bits) & ctx->spec->half_mask, false, th);
        }
        if ((inf1 & WIDE_INFO_CONST) != 0u) {
            blo = pir_op_imm_i(cv1 & ctx->spec->half_mask, false, th);
            bhi = pir_op_imm_i((cv1 >> ctx->spec->half_bits) & ctx->spec->half_mask, false, th);
        }
        bool both_sext = ((inf0 & WIDE_INFO_SEXT) != 0u) && ((inf1 & WIDE_INFO_SEXT) != 0u);
        bool both_zext = ((inf0 & WIDE_INFO_ZEXT) != 0u) && ((inf1 & WIDE_INFO_ZEXT) != 0u);

        if (ctx->target->caps.has_mul_wide && (both_sext || both_zext)) {
            PirInst mw = pir_make_inst(both_sext ? PIR_OP_MUL_WIDE_S : PIR_OP_MUL_WIDE_U,
                                       th, ctx->ln, ctx->lc);
            mw.operand_count = 2u; mw.operands = pir_alloc_ops(ctx->mod, 2u);
            mw.operands[0] = alo; mw.operands[1] = blo;
            mw.results[0]  = rlo; mw.results[1]  = rhi;
            pir_fn_append_inst(ctx->fn, ctx->out, mw);
            return;
        }
        if (both_zext) {
            PirValueId m0l = PIR_INVALID_ID, m0h = PIR_INVALID_ID;
            emit_mul_half_wide_u(ctx, alo, blo, rlo, &m0l, &m0h);
            w_alias_or_const(ctx, rhi, pir_op_val(m0h, th), th);
            return;
        }
        if (both_sext) {
            /* Signed HxH->2H without extra multiplies: hi = umul_hi - (a<0 ? b : 0) - (b<0 ? a : 0). */
            PirValueId m0l = PIR_INVALID_ID, m0h = PIR_INVALID_ID;
            emit_mul_half_wide_u(ctx, alo, blo, rlo, &m0l, &m0h);
            PirValueId c1 = w_bin(ctx, PIR_OP_AND, th, 0u, ahi, blo, PIR_INVALID_ID);
            PirValueId c2 = w_bin(ctx, PIR_OP_AND, th, 0u, bhi, alo, PIR_INVALID_ID);
            PirValueId h1 = w_bin(ctx, PIR_OP_SUB, th, 0u, pir_op_val(m0h, th), pir_op_val(c1, th), PIR_INVALID_ID);
            w_bin(ctx, PIR_OP_SUB, th, 0u, pir_op_val(h1, th), pir_op_val(c2, th), rhi);
            return;
        }
    }

    PirValueId m0l = PIR_INVALID_ID, m0h = PIR_INVALID_ID;
    emit_mul_half_wide_u(ctx, alo, blo, rlo, &m0l, &m0h);
    PirValueId t1 = w_bin(ctx, PIR_OP_MUL, th, 0u, alo, bhi, PIR_INVALID_ID);
    PirValueId t2 = w_bin(ctx, PIR_OP_MUL, th, 0u, ahi, blo, PIR_INVALID_ID);
    PirValueId h0 = w_bin(ctx, PIR_OP_ADD, th, 0u, pir_op_val(m0h, th), pir_op_val(t1, th), PIR_INVALID_ID);
    w_bin(ctx, PIR_OP_ADD, th, 0u, pir_op_val(h0, th), pir_op_val(t2, th), rhi);
}

static PirValueId add_half_with_carry(WideCtx *ctx, PirOperand a, PirOperand b,
                                      PirValueId *acc_carry, PirValueId preset) {
    PirType th = ctx->thalf;
    PirType t8 = ctx->t8;
    PirValueId s = w_bin(ctx, PIR_OP_ADD, th, 0u, a, b, preset);
    if (acc_carry) {
        PirValueId c  = w_bin(ctx, PIR_OP_CMP_LT_U, th, 0u, pir_op_val(s, th), a, PIR_INVALID_ID);
        PirValueId ch = w_un(ctx, PIR_OP_ZEXT, th, pir_op_val(c, t8), PIR_INVALID_ID);
        if (*acc_carry == PIR_INVALID_ID) {
            *acc_carry = ch;
        } else {
            *acc_carry = w_bin(ctx, PIR_OP_ADD, th, 0u,
                               pir_op_val(*acc_carry, th), pir_op_val(ch, th), PIR_INVALID_ID);
        }
    }
    return s;
}

/* Split MUL_WIDE_U / MUL_WIDE_S (used for i32 -> 4x i16 wide multiply). */
static void emit_mul_wide_split(WideCtx *ctx, const PirInst *copy,
                                PirValueId rlo, PirValueId rhi) {
    PirType th = ctx->thalf;
    PirType t8 = ctx->t8;
    PirOperand alo, ahi, blo, bhi;
    operand_to_pair(ctx->spec, &copy->operands[0], ctx->map, &alo, &ahi);
    operand_to_pair(ctx->spec, &copy->operands[1], ctx->map, &blo, &bhi);
    PirValueId r1lo = ctx->map[copy->results[1]].lo;
    PirValueId r1hi = ctx->map[copy->results[1]].hi;
    bool is_s = (copy->op == PIR_OP_MUL_WIDE_S);

    PirValueId p00l = PIR_INVALID_ID, p00h = PIR_INVALID_ID;
    PirValueId p01l = PIR_INVALID_ID, p01h = PIR_INVALID_ID;
    PirValueId p10l = PIR_INVALID_ID, p10h = PIR_INVALID_ID;
    PirValueId p11l = PIR_INVALID_ID, p11h = PIR_INVALID_ID;
    emit_mul_half_wide_u(ctx, alo, blo, rlo, &p00l, &p00h);
    emit_mul_half_wide_u(ctx, alo, bhi, PIR_INVALID_ID, &p01l, &p01h);
    emit_mul_half_wide_u(ctx, ahi, blo, PIR_INVALID_ID, &p10l, &p10h);
    emit_mul_half_wide_u(ctx, ahi, bhi, PIR_INVALID_ID, &p11l, &p11h);

    /* Word 1 = p00h + p01l + p10l (carries -> c_w2) */
    PirValueId c_w2 = PIR_INVALID_ID;
    PirValueId w1a  = add_half_with_carry(ctx, pir_op_val(p00h, th), pir_op_val(p01l, th), &c_w2, PIR_INVALID_ID);
    (void)add_half_with_carry(ctx, pir_op_val(w1a, th), pir_op_val(p10l, th), &c_w2, rhi);

    /* Word 2 = p11l + p01h + p10h + c_w2 (carries -> c_w3) */
    PirValueId c_w3 = PIR_INVALID_ID;
    PirValueId w2a  = add_half_with_carry(ctx, pir_op_val(p11l, th), pir_op_val(p01h, th), &c_w3, PIR_INVALID_ID);
    PirValueId w2b  = add_half_with_carry(ctx, pir_op_val(w2a, th), pir_op_val(p10h, th), &c_w3, PIR_INVALID_ID);
    PirValueId u_r1lo = add_half_with_carry(ctx, pir_op_val(w2b, th), pir_op_val(c_w2, th), &c_w3,
                                            is_s ? PIR_INVALID_ID : r1lo);
    /* Word 3 = p11h + c_w3 */
    PirValueId u_r1hi = w_bin(ctx, PIR_OP_ADD, th, 0u,
                              pir_op_val(p11h, th), pir_op_val(c_w3, th),
                              is_s ? PIR_INVALID_ID : r1hi);
    if (is_s) {
        /* signed hi = unsigned hi - (a < 0 ? b : 0) - (b < 0 ? a : 0) */
        PirValueId a_neg = w_bin(ctx, PIR_OP_CMP_LT_S, th, 0u, ahi, pir_op_imm_i(0u, false, th), PIR_INVALID_ID);
        PirValueId b_neg = w_bin(ctx, PIR_OP_CMP_LT_S, th, 0u, bhi, pir_op_imm_i(0u, false, th), PIR_INVALID_ID);
        PirValueId c1l   = w_sel(ctx, th, pir_op_val(a_neg, t8), blo, pir_op_imm_i(0u, false, th), PIR_INVALID_ID);
        PirValueId c1h   = w_sel(ctx, th, pir_op_val(a_neg, t8), bhi, pir_op_imm_i(0u, false, th), PIR_INVALID_ID);
        PirValueId c2l   = w_sel(ctx, th, pir_op_val(b_neg, t8), alo, pir_op_imm_i(0u, false, th), PIR_INVALID_ID);
        PirValueId c2h   = w_sel(ctx, th, pir_op_val(b_neg, t8), ahi, pir_op_imm_i(0u, false, th), PIR_INVALID_ID);

        PirValueId s1l = PIR_INVALID_ID, s1h = PIR_INVALID_ID;
        emit_wide_addsub_pair(ctx, false, pir_op_val(u_r1lo, th), pir_op_val(u_r1hi, th),
                              pir_op_val(c1l, th), pir_op_val(c1h, th),
                              PIR_INVALID_ID, PIR_INVALID_ID, &s1l, &s1h, NULL);
        emit_wide_addsub_pair(ctx, false, pir_op_val(s1l, th), pir_op_val(s1h, th),
                              pir_op_val(c2l, th), pir_op_val(c2h, th),
                              r1lo, r1hi, NULL, NULL, NULL);
    }
}

static void emit_shift_wide(WideCtx *ctx, const PirInst *copy,
                            PirValueId rlo, PirValueId rhi) {
    PirType th = ctx->thalf;
    PirType t8 = ctx->t8;
    uint32_t wb = ctx->spec->wide_bits;
    uint32_t hb = ctx->spec->half_bits;
    PirOperand alo, ahi, slo, shi;
    operand_to_pair(ctx->spec, &copy->operands[0], ctx->map, &alo, &ahi);
    operand_to_pair(ctx->spec, &copy->operands[1], ctx->map, &slo, &shi);

    if (copy->flags & PIR_FLAG_TRAP) {
        PirValueId h_nz = w_bin(ctx, PIR_OP_CMP_NE, th, 0u, shi, pir_op_imm_i(0u, false, th), PIR_INVALID_ID);
        PirValueId l_ge = w_bin(ctx, PIR_OP_CMP_GE_U, th, 0u, slo, pir_op_imm_i(wb, false, th), PIR_INVALID_ID);
        PirValueId bad  = w_bin(ctx, PIR_OP_OR, t8, 0u, pir_op_val(h_nz, t8), pir_op_val(l_ge, t8), PIR_INVALID_ID);
        w_trap_if(ctx, bad);
    }

    bool shift_is_const = false;
    uint64_t shift_cv = 0u;
    if (slo.kind == PIR_OPER_IMM_INT) {
        shift_is_const = true;
        shift_cv = slo.u.imm_int.is_negative ? (UINT64_C(0) - slo.u.imm_int.lo) : slo.u.imm_int.lo;
    } else if (ctx->spec->kind != WIDE_KIND_I128) {
        uint8_t shift_inf = query_operand_info(ctx, &copy->operands[1], &shift_cv);
        if ((shift_inf & WIDE_INFO_CONST) != 0u) shift_is_const = true;
    }
    if (shift_is_const) {
        uint32_t c = (uint32_t)(shift_cv & (uint64_t)(wb - 1u));
        if (c == 0u) {
            w_alias_or_const(ctx, rlo, alo, th);
            w_alias_or_const(ctx, rhi, ahi, th);
            return;
        }
        if (copy->op == PIR_OP_SHL) {
            if (c < hb) {
                /* Emit rhi before rlo so ahi dies first (rhi reuses ahi's reg)
                 * and alo dies last (rlo reuses alo's reg), avoiding reg swaps! */
                PirValueId hi_s = w_bin(ctx, PIR_OP_SHL, th, 0u, ahi, pir_op_imm_i(c, false, th), PIR_INVALID_ID);
                PirValueId cy   = w_bin(ctx, PIR_OP_SHR, th, 0u, alo, pir_op_imm_i(hb - c, false, th), PIR_INVALID_ID);
                w_bin(ctx, PIR_OP_OR, th, 0u, pir_op_val(hi_s, th), pir_op_val(cy, th), rhi);
                w_bin(ctx, PIR_OP_SHL, th, 0u, alo, pir_op_imm_i(c, false, th), rlo);
            } else {
                uint32_t s = c - hb;
                w_alias_or_const(ctx, rlo, pir_op_imm_i(0u, false, th), th);
                if (s == 0u) w_alias_or_const(ctx, rhi, alo, th);
                else         w_bin(ctx, PIR_OP_SHL, th, 0u, alo, pir_op_imm_i(s, false, th), rhi);
            }
            return;
        } else {
            bool is_ar = (copy->op == PIR_OP_SAR);
            PirOpcode rsh = is_ar ? PIR_OP_SAR : PIR_OP_SHR;
            if (c < hb) {
                PirValueId lo_s = w_bin(ctx, PIR_OP_SHR, th, 0u, alo, pir_op_imm_i(c, false, th), PIR_INVALID_ID);
                PirValueId cy   = w_bin(ctx, PIR_OP_SHL, th, 0u, ahi, pir_op_imm_i(hb - c, false, th), PIR_INVALID_ID);
                w_bin(ctx, PIR_OP_OR, th, 0u, pir_op_val(lo_s, th), pir_op_val(cy, th), rlo);
                w_bin(ctx, rsh, th, 0u, ahi, pir_op_imm_i(c, false, th), rhi);
            } else {
                uint32_t s = c - hb;
                if (s == 0u) w_alias_or_const(ctx, rlo, ahi, th);
                else         w_bin(ctx, rsh, th, 0u, ahi, pir_op_imm_i(s, false, th), rlo);
                if (is_ar) w_bin(ctx, PIR_OP_SAR, th, 0u, ahi, pir_op_imm_i(hb - 1u, false, th), rhi);
                else       w_alias_or_const(ctx, rhi, pir_op_imm_i(0u, false, th), th);
            }
            return;
        }
    }

    PirValueId sw   = w_bin(ctx, PIR_OP_AND, th, 0u, slo, pir_op_imm_i(wb - 1u, false, th), PIR_INVALID_ID);
    PirValueId sh   = w_bin(ctx, PIR_OP_AND, th, 0u, pir_op_val(sw, th), pir_op_imm_i(hb - 1u, false, th), PIR_INVALID_ID);
    PirValueId ge_h = w_bin(ctx, PIR_OP_CMP_GE_U, th, 0u, pir_op_val(sw, th), pir_op_imm_i(hb, false, th), PIR_INVALID_ID);
    /* Use (x >> 1) >> (hb - 1 - sh) instead of x >> (hb - sh) so sh == 0 shifts by hb
     * total bits -> 0 without needing an explicit is_z == 0 check or select! */
    PirValueId inv  = w_bin(ctx, PIR_OP_SUB, th, 0u, pir_op_imm_i(hb - 1u, false, th), pir_op_val(sh, th), PIR_INVALID_ID);

    if (copy->op == PIR_OP_SHL) {
        PirValueId lo_s  = w_bin(ctx, PIR_OP_SHL, th, 0u, alo, pir_op_val(sh, th), PIR_INVALID_ID);
        PirValueId hi_s  = w_bin(ctx, PIR_OP_SHL, th, 0u, ahi, pir_op_val(sh, th), PIR_INVALID_ID);
        PirValueId alo1  = w_bin(ctx, PIR_OP_SHR, th, 0u, alo, pir_op_imm_i(1u, false, th), PIR_INVALID_ID);
        PirValueId cy    = w_bin(ctx, PIR_OP_SHR, th, 0u, pir_op_val(alo1, th), pir_op_val(inv, th), PIR_INVALID_ID);
        PirValueId hi_lt = w_bin(ctx, PIR_OP_OR, th, 0u, pir_op_val(hi_s, th), pir_op_val(cy, th), PIR_INVALID_ID);
        w_sel(ctx, th, pir_op_val(ge_h, t8), pir_op_imm_i(0u, false, th), pir_op_val(lo_s, th), rlo);
        w_sel(ctx, th, pir_op_val(ge_h, t8), pir_op_val(lo_s, th), pir_op_val(hi_lt, th), rhi);
    } else {
        bool is_ar = (copy->op == PIR_OP_SAR);
        PirOpcode rsh = is_ar ? PIR_OP_SAR : PIR_OP_SHR;
        PirValueId hi_s  = w_bin(ctx, rsh, th, 0u, ahi, pir_op_val(sh, th), PIR_INVALID_ID);
        PirValueId lo_s  = w_bin(ctx, PIR_OP_SHR, th, 0u, alo, pir_op_val(sh, th), PIR_INVALID_ID);
        PirValueId ahi1  = w_bin(ctx, PIR_OP_SHL, th, 0u, ahi, pir_op_imm_i(1u, false, th), PIR_INVALID_ID);
        PirValueId cy    = w_bin(ctx, PIR_OP_SHL, th, 0u, pir_op_val(ahi1, th), pir_op_val(inv, th), PIR_INVALID_ID);
        PirValueId lo_lt = w_bin(ctx, PIR_OP_OR, th, 0u, pir_op_val(lo_s, th), pir_op_val(cy, th), PIR_INVALID_ID);
        PirOperand hi_fill = pir_op_imm_i(0u, false, th);
        if (is_ar) {
            PirValueId sgn = w_bin(ctx, PIR_OP_SAR, th, 0u,
                                   ahi, pir_op_imm_i(hb - 1u, false, th), PIR_INVALID_ID);
            hi_fill = pir_op_val(sgn, th);
        }
        w_sel(ctx, th, pir_op_val(ge_h, t8), pir_op_val(hi_s, th), pir_op_val(lo_lt, th), rlo);
        w_sel(ctx, th, pir_op_val(ge_h, t8), hi_fill, pir_op_val(hi_s, th), rhi);
    }
}

static void emit_rot_wide(WideCtx *ctx, const PirInst *copy,
                          PirValueId rlo, PirValueId rhi) {
    PirType th = ctx->thalf;
    PirType t8 = ctx->t8;
    uint32_t wb = ctx->spec->wide_bits;
    uint32_t hb = ctx->spec->half_bits;
    bool is_rotl = (copy->op == PIR_OP_ROTL);
    PirOperand alo, ahi, slo, shi;
    operand_to_pair(ctx->spec, &copy->operands[0], ctx->map, &alo, &ahi);
    operand_to_pair(ctx->spec, &copy->operands[1], ctx->map, &slo, &shi);
    (void)shi;

    bool rot_is_const = false;
    uint64_t rot_cv = 0u;
    if (slo.kind == PIR_OPER_IMM_INT) {
        rot_is_const = true;
        rot_cv = slo.u.imm_int.is_negative ? (UINT64_C(0) - slo.u.imm_int.lo) : slo.u.imm_int.lo;
    } else if (ctx->spec->kind != WIDE_KIND_I128) {
        uint8_t rot_inf = query_operand_info(ctx, &copy->operands[1], &rot_cv);
        if ((rot_inf & WIDE_INFO_CONST) != 0u) rot_is_const = true;
    }

    if (rot_is_const) {
        uint32_t k = (uint32_t)(rot_cv & (uint64_t)(wb - 1u));
        if (is_rotl && k != 0u) k = wb - k; /* normalize rotl(x, k) -> rotr(x, wb - k) */
        if (k == 0u) {
            w_alias_or_const(ctx, rlo, alo, th);
            w_alias_or_const(ctx, rhi, ahi, th);
            return;
        }
        if (k == hb) {
            /* Half-width rotate (e.g. rotr.i64 by 32): zero-instruction word swap! */
            w_alias_or_const(ctx, rlo, ahi, th);
            w_alias_or_const(ctx, rhi, alo, th);
            return;
        }
        PirOperand xlo = alo, xhi = ahi;
        uint32_t s = k;
        if (k > hb) {
            xlo = ahi;
            xhi = alo;
            s   = k - hb;
        }
        /* Rotate right (xlo, xhi) by s in [1, hb - 1]:
         *   rlo = (xlo >> s) | (xhi << (hb - s))
         *   rhi = (xhi >> s) | (xlo << (hb - s)) */
        PirValueId lo_r = w_bin(ctx, PIR_OP_SHR, th, 0u, xlo, pir_op_imm_i(s, false, th), PIR_INVALID_ID);
        PirValueId hi_l = w_bin(ctx, PIR_OP_SHL, th, 0u, xhi, pir_op_imm_i(hb - s, false, th), PIR_INVALID_ID);
        w_bin(ctx, PIR_OP_OR, th, 0u, pir_op_val(lo_r, th), pir_op_val(hi_l, th), rlo);
        PirValueId hi_r = w_bin(ctx, PIR_OP_SHR, th, 0u, xhi, pir_op_imm_i(s, false, th), PIR_INVALID_ID);
        PirValueId lo_l = w_bin(ctx, PIR_OP_SHL, th, 0u, xlo, pir_op_imm_i(hb - s, false, th), PIR_INVALID_ID);
        w_bin(ctx, PIR_OP_OR, th, 0u, pir_op_val(hi_r, th), pir_op_val(lo_l, th), rhi);
        return;
    }

    /* Variable rotate: normalize rotl(x, k) -> rotr(x, -k mod wb), rotate by sh = sw & (hb-1),
     * then swap halves if sw >= hb. Note ((x << 1) << (hb-1-sh)) is 0 when sh == 0. */
    PirOperand rk = slo;
    if (is_rotl) {
        PirValueId nk = w_bin(ctx, PIR_OP_SUB, th, 0u, pir_op_imm_i(0u, false, th), slo, PIR_INVALID_ID);
        rk = pir_op_val(nk, th);
    }
    PirValueId sw   = w_bin(ctx, PIR_OP_AND, th, 0u, rk, pir_op_imm_i(wb - 1u, false, th), PIR_INVALID_ID);
    PirValueId sh   = w_bin(ctx, PIR_OP_AND, th, 0u, pir_op_val(sw, th), pir_op_imm_i(hb - 1u, false, th), PIR_INVALID_ID);
    PirValueId ge_h = w_bin(ctx, PIR_OP_CMP_GE_U, th, 0u, pir_op_val(sw, th), pir_op_imm_i(hb, false, th), PIR_INVALID_ID);
    PirValueId inv  = w_bin(ctx, PIR_OP_SUB, th, 0u, pir_op_imm_i(hb - 1u, false, th), pir_op_val(sh, th), PIR_INVALID_ID);

    PirValueId lo_r = w_bin(ctx, PIR_OP_SHR, th, 0u, alo, pir_op_val(sh, th), PIR_INVALID_ID);
    PirValueId hi1  = w_bin(ctx, PIR_OP_SHL, th, 0u, ahi, pir_op_imm_i(1u, false, th), PIR_INVALID_ID);
    PirValueId hi_l = w_bin(ctx, PIR_OP_SHL, th, 0u, pir_op_val(hi1, th), pir_op_val(inv, th), PIR_INVALID_ID);
    PirValueId lo0  = w_bin(ctx, PIR_OP_OR,  th, 0u, pir_op_val(lo_r, th), pir_op_val(hi_l, th), PIR_INVALID_ID);

    PirValueId hi_r = w_bin(ctx, PIR_OP_SHR, th, 0u, ahi, pir_op_val(sh, th), PIR_INVALID_ID);
    PirValueId lo1  = w_bin(ctx, PIR_OP_SHL, th, 0u, alo, pir_op_imm_i(1u, false, th), PIR_INVALID_ID);
    PirValueId lo_l = w_bin(ctx, PIR_OP_SHL, th, 0u, pir_op_val(lo1, th), pir_op_val(inv, th), PIR_INVALID_ID);
    PirValueId hi0  = w_bin(ctx, PIR_OP_OR,  th, 0u, pir_op_val(hi_r, th), pir_op_val(lo_l, th), PIR_INVALID_ID);

    w_sel(ctx, th, pir_op_val(ge_h, t8), pir_op_val(hi0, th), pir_op_val(lo0, th), rlo);
    w_sel(ctx, th, pir_op_val(ge_h, t8), pir_op_val(lo0, th), pir_op_val(hi0, th), rhi);
}

static void emit_cmp_wide(WideCtx *ctx, const PirInst *copy) {
    PirType th = ctx->thalf;
    PirType t8 = ctx->t8;
    PirOperand alo, ahi, blo, bhi;
    operand_to_pair(ctx->spec, &copy->operands[0], ctx->map, &alo, &ahi);
    operand_to_pair(ctx->spec, &copy->operands[1], ctx->map, &blo, &bhi);
    PirValueId dst = copy->results[0];

    /* Narrow i32/i64 comparisons on zext/sext values or against 0 to native half-width ops! */
    if (ctx->spec->kind != WIDE_KIND_I128) {
        uint64_t cv0 = 0u, cv1 = 0u;
        uint8_t inf0 = query_operand_info(ctx, &copy->operands[0], &cv0);
        uint8_t inf1 = query_operand_info(ctx, &copy->operands[1], &cv1);
        if (((inf0 & WIDE_INFO_ZEXT) != 0u) && ((inf1 & WIDE_INFO_ZEXT) != 0u)) {
            PirOpcode op_h = copy->op;
            if (op_h == PIR_OP_CMP_LT_S)      op_h = PIR_OP_CMP_LT_U;
            else if (op_h == PIR_OP_CMP_LE_S) op_h = PIR_OP_CMP_LE_U;
            else if (op_h == PIR_OP_CMP_GT_S) op_h = PIR_OP_CMP_GT_U;
            else if (op_h == PIR_OP_CMP_GE_S) op_h = PIR_OP_CMP_GE_U;
            w_bin(ctx, op_h, th, 0u, alo, blo, dst);
            return;
        }
        if (((inf0 & WIDE_INFO_SEXT) != 0u) && ((inf1 & WIDE_INFO_SEXT) != 0u)) {
            w_bin(ctx, copy->op, th, 0u, alo, blo, dst);
            return;
        }
        bool b_zero = ((inf1 & WIDE_INFO_CONST) != 0u) && (cv1 == 0u);
        bool a_zero = !b_zero && ((inf0 & WIDE_INFO_CONST) != 0u) && (cv0 == 0u);
        if (b_zero || a_zero) {
            PirOperand xlo = b_zero ? alo : blo;
            PirOperand xhi = b_zero ? ahi : bhi;
            PirOpcode op = copy->op;
            if (a_zero) {
                if (op == PIR_OP_CMP_LT_S)      op = PIR_OP_CMP_GT_S;
                else if (op == PIR_OP_CMP_LE_S) op = PIR_OP_CMP_GE_S;
                else if (op == PIR_OP_CMP_GT_S) op = PIR_OP_CMP_LT_S;
                else if (op == PIR_OP_CMP_GE_S) op = PIR_OP_CMP_LE_S;
                else if (op == PIR_OP_CMP_LT_U) op = PIR_OP_CMP_GT_U;
                else if (op == PIR_OP_CMP_LE_U) op = PIR_OP_CMP_GE_U;
                else if (op == PIR_OP_CMP_GT_U) op = PIR_OP_CMP_LT_U;
                else if (op == PIR_OP_CMP_GE_U) op = PIR_OP_CMP_LE_U;
            }
            if (op == PIR_OP_CMP_EQ || op == PIR_OP_CMP_LE_U) {
                PirValueId o = w_bin(ctx, PIR_OP_OR, th, 0u, xlo, xhi, PIR_INVALID_ID);
                w_bin(ctx, PIR_OP_CMP_EQ, th, 0u, pir_op_val(o, th), pir_op_imm_i(0u, false, th), dst);
                return;
            }
            if (op == PIR_OP_CMP_NE || op == PIR_OP_CMP_GT_U) {
                PirValueId o = w_bin(ctx, PIR_OP_OR, th, 0u, xlo, xhi, PIR_INVALID_ID);
                w_bin(ctx, PIR_OP_CMP_NE, th, 0u, pir_op_val(o, th), pir_op_imm_i(0u, false, th), dst);
                return;
            }
            if (op == PIR_OP_CMP_LT_U) {
                w_un(ctx, PIR_OP_CONST, t8, pir_op_imm_i(0u, false, t8), dst);
                return;
            }
            if (op == PIR_OP_CMP_GE_U) {
                w_un(ctx, PIR_OP_CONST, t8, pir_op_imm_i(1u, false, t8), dst);
                return;
            }
            if (op == PIR_OP_CMP_LT_S || op == PIR_OP_CMP_GE_S) {
                w_bin(ctx, op, th, 0u, xhi, pir_op_imm_i(0u, false, th), dst);
                return;
            }
        }
    }

    if (copy->op == PIR_OP_CMP_EQ) {
        PirValueId e0 = w_bin(ctx, PIR_OP_CMP_EQ, th, 0u, alo, blo, PIR_INVALID_ID);
        PirValueId e1 = w_bin(ctx, PIR_OP_CMP_EQ, th, 0u, ahi, bhi, PIR_INVALID_ID);
        w_bin(ctx, PIR_OP_AND, t8, 0u, pir_op_val(e0, t8), pir_op_val(e1, t8), dst);
    } else if (copy->op == PIR_OP_CMP_NE) {
        PirValueId n0 = w_bin(ctx, PIR_OP_CMP_NE, th, 0u, alo, blo, PIR_INVALID_ID);
        PirValueId n1 = w_bin(ctx, PIR_OP_CMP_NE, th, 0u, ahi, bhi, PIR_INVALID_ID);
        w_bin(ctx, PIR_OP_OR, t8, 0u, pir_op_val(n0, t8), pir_op_val(n1, t8), dst);
    } else {
        PirOpcode hi_op = (copy->op == PIR_OP_CMP_LT_S || copy->op == PIR_OP_CMP_LE_S) ? PIR_OP_CMP_LT_S
                        : (copy->op == PIR_OP_CMP_GT_S || copy->op == PIR_OP_CMP_GE_S) ? PIR_OP_CMP_GT_S
                        : (copy->op == PIR_OP_CMP_LT_U || copy->op == PIR_OP_CMP_LE_U) ? PIR_OP_CMP_LT_U
                        : PIR_OP_CMP_GT_U;
        PirOpcode lo_op = (copy->op == PIR_OP_CMP_LT_S || copy->op == PIR_OP_CMP_LT_U) ? PIR_OP_CMP_LT_U
                        : (copy->op == PIR_OP_CMP_LE_S || copy->op == PIR_OP_CMP_LE_U) ? PIR_OP_CMP_LE_U
                        : (copy->op == PIR_OP_CMP_GT_S || copy->op == PIR_OP_CMP_GT_U) ? PIR_OP_CMP_GT_U
                        : PIR_OP_CMP_GE_U;
        PirValueId hc   = w_bin(ctx, hi_op, th, 0u, ahi, bhi, PIR_INVALID_ID);
        PirValueId he   = w_bin(ctx, PIR_OP_CMP_EQ, th, 0u, ahi, bhi, PIR_INVALID_ID);
        PirValueId lc_v = w_bin(ctx, lo_op, th, 0u, alo, blo, PIR_INVALID_ID);
        PirValueId eq_l = w_bin(ctx, PIR_OP_AND, t8, 0u, pir_op_val(he, t8), pir_op_val(lc_v, t8), PIR_INVALID_ID);
        w_bin(ctx, PIR_OP_OR, t8, 0u, pir_op_val(hc, t8), pir_op_val(eq_l, t8), dst);
    }
}

static PirFuncId ensure_div_pair_helper(PirModule *mod, const PirTargetSpec *target,
                                        const WideIntSpec *spec,
                                        const char *name, uint32_t ln, PirDiag *diag) {
    PirType thalf = pir_type_scalar(spec->half_sc);
    PirType twide = pir_type_scalar(spec->wide_sc);
    PirType ptys[4] = { thalf, thalf, thalf, thalf };
    PirType rts[2]  = { thalf, thalf };

    for (uint32_t i = 0u; i < mod->funcs.len; ++i) {
        if (strcmp(mod->funcs.data[i].name, name) == 0) {
            const PirFunction *f = &mod->funcs.data[i];
            bool ok_base = (f->cc == PIR_CC_C &&
                            !f->is_variadic &&
                            f->linkage != PIR_LINK_INTERNAL);
            bool ok_post = ok_base &&
                           f->param_count == 4u &&
                           f->cabi_ret.kind == PIR_CABI_RET_NONE &&
                           pir_fn_ret_count(f) == 2u &&
                           pir_type_eq(pir_fn_ret_type(f, 0u), thalf) &&
                           pir_type_eq(pir_fn_ret_type(f, 1u), thalf);
            for (uint32_t k = 0u; ok_post && k < 4u; ++k) {
                if (!pir_type_eq(f->params[k].type, thalf)) ok_post = false;
            }
            bool ok_pre = ok_base &&
                          f->param_count == 2u &&
                          pir_fn_ret_count(f) == 1u &&
                          pir_type_eq(f->ret_type, twide) &&
                          pir_type_eq(f->params[0].type, twide) &&
                          pir_type_eq(f->params[1].type, twide);
            if (!ok_post && !ok_pre) {
                pir_diag_error(diag, ln, 0u,
                               "incompatible predeclaration of '%s' required by %s division legalization",
                               name, spec->pass_name);
                return PIR_INVALID_ID;
            }
            return i;
        }
    }
    PirFuncId id = pir_ensure_verified_extern_func(mod, name, ptys, 4u, thalf,
                                                   ln, "wide division legalization", diag);
    if (id == PIR_INVALID_ID) return PIR_INVALID_ID;
    PirFunction *h = &mod->funcs.data[id];
    pir_set_ret_types(mod, &h->ret_type, &h->ret_types, &h->ret_count, rts, 2u);
    if ((spec->kind == WIDE_KIND_I64 && is_16bit_mcu(target->arch)) ||
        (spec->kind == WIDE_KIND_I32 && target->arch == PIR_ARCH_AVR)) {
        h->params[0].abi_group_words = 2u;
        h->params[2].abi_group_words = 2u;
    }
    return id;
}

static bool emit_div_rem_wide(WideCtx *ctx, const PirInst *copy,
                              PirValueId rlo, PirValueId rhi) {
    PirType th = ctx->thalf;
    PirType t8 = ctx->t8;
    PirOperand alo, ahi, blo, bhi;
    operand_to_pair(ctx->spec, &copy->operands[0], ctx->map, &alo, &ahi);
    operand_to_pair(ctx->spec, &copy->operands[1], ctx->map, &blo, &bhi);
    bool is_s   = (copy->op == PIR_OP_DIV_S || copy->op == PIR_OP_REM_S);
    bool is_rem = (copy->op == PIR_OP_REM_S || copy->op == PIR_OP_REM_U);

    /* Narrow i32->i16 or i64->i32 div/rem for zext & safe sext operands, plus
     * constant power-of-2 div/rem strength reduction (eliminates __divdi3/__moddi3). */
    if (ctx->spec->kind == WIDE_KIND_I32 || ctx->spec->kind == WIDE_KIND_I64) {
        uint64_t cv0 = 0u, cv1 = 0u;
        uint8_t inf0 = query_operand_info(ctx, &copy->operands[0], &cv0);
        uint8_t inf1 = query_operand_info(ctx, &copy->operands[1], &cv1);
        uint32_t hbits = ctx->spec->half_bits;
        bool a_zext = (inf0 & WIDE_INFO_ZEXT) != 0u;
        bool b_zext = (inf1 & WIDE_INFO_ZEXT) != 0u;
        if (a_zext && b_zext) {
            PirOpcode oph = is_rem ? PIR_OP_REM_U : PIR_OP_DIV_U;
            w_bin(ctx, oph, th, copy->flags & ~(uint32_t)PIR_FLAG_WRAP, alo, blo, rlo);
            w_un(ctx, PIR_OP_CONST, th, pir_op_imm_i(0u, false, th), rhi);
            return true;
        }
        bool a_sext = (inf0 & WIDE_INFO_SEXT) != 0u;
        bool b_sext = (inf1 & WIDE_INFO_SEXT) != 0u;
        if (is_s && a_sext && b_sext) {
            /* Safe iff HALF_MIN / -1 cannot occur (which overflows in half_bits but not full). */
            int64_t hmin = (hbits == 16u) ? (int64_t)INT16_MIN : (int64_t)INT32_MIN;
            int64_t s0   = (hbits == 16u) ? (int64_t)(int32_t)(uint32_t)cv0 : (int64_t)cv0;
            int64_t s1   = (hbits == 16u) ? (int64_t)(int32_t)(uint32_t)cv1 : (int64_t)cv1;
            bool safe_no_ovf = a_zext || b_zext ||
                               (((inf0 & WIDE_INFO_CONST) != 0u) && s0 != hmin) ||
                               (((inf1 & WIDE_INFO_CONST) != 0u) && s1 != -1);
            if (safe_no_ovf) {
                PirOpcode oph = is_rem ? PIR_OP_REM_S : PIR_OP_DIV_S;
                w_bin(ctx, oph, th, copy->flags, alo, blo, rlo);
                w_bin(ctx, PIR_OP_SAR, th, 0u,
                      pir_op_val(rlo, th), pir_op_imm_i((uint64_t)(hbits - 1u), false, th), rhi);
                return true;
            }
        }
        /* Constant positive power-of-2 divisor 2^sh with 1 <= sh < half_bits. */
        if ((inf1 & WIDE_INFO_CONST) != 0u && cv1 >= 2u && (cv1 & (cv1 - 1u)) == 0u) {
            uint32_t sh = 0u;
            uint64_t tmp_d = cv1;
            while (tmp_d > 1u) { tmp_d >>= 1u; sh++; }
            if (sh >= 1u && sh < hbits) {
                uint64_t mask = (UINT64_C(1) << sh) - 1u;
                if (!is_s) {
                    if (is_rem) {
                        w_bin(ctx, PIR_OP_AND, th, 0u, alo, pir_op_imm_i(mask, false, th), rlo);
                        w_un(ctx, PIR_OP_CONST, th, pir_op_imm_i(0u, false, th), rhi);
                    } else {
                        PirValueId lsh = w_bin(ctx, PIR_OP_SHR, th, 0u, alo, pir_op_imm_i(sh, false, th), PIR_INVALID_ID);
                        PirValueId hcy = w_bin(ctx, PIR_OP_SHL, th, 0u, ahi, pir_op_imm_i((uint64_t)(hbits - sh), false, th), PIR_INVALID_ID);
                        w_bin(ctx, PIR_OP_OR, th, 0u, pir_op_val(lsh, th), pir_op_val(hcy, th), rlo);
                        w_bin(ctx, PIR_OP_SHR, th, 0u, ahi, pir_op_imm_i(sh, false, th), rhi);
                    }
                    return true;
                } else {
                    PirValueId sgn  = w_bin(ctx, PIR_OP_SAR, th, 0u, ahi, pir_op_imm_i((uint64_t)(hbits - 1u), false, th), PIR_INVALID_ID);
                    PirValueId bias = w_bin(ctx, PIR_OP_AND, th, 0u, pir_op_val(sgn, th), pir_op_imm_i(mask, false, th), PIR_INVALID_ID);
                    PirValueId adjl = w_bin(ctx, PIR_OP_ADD, th, 0u, alo, pir_op_val(bias, th), PIR_INVALID_ID);
                    if (is_rem) {
                        PirValueId rem_u = w_bin(ctx, PIR_OP_AND, th, 0u, pir_op_val(adjl, th), pir_op_imm_i(mask, false, th), PIR_INVALID_ID);
                        w_bin(ctx, PIR_OP_SUB, th, 0u, pir_op_val(rem_u, th), pir_op_val(bias, th), rlo);
                        w_bin(ctx, PIR_OP_SAR, th, 0u, pir_op_val(rlo, th), pir_op_imm_i((uint64_t)(hbits - 1u), false, th), rhi);
                    } else {
                        PirValueId cy8  = w_bin(ctx, PIR_OP_CMP_LT_U, th, 0u, pir_op_val(adjl, th), alo, PIR_INVALID_ID);
                        PirValueId cyh  = w_un(ctx, PIR_OP_ZEXT, th, pir_op_val(cy8, t8), PIR_INVALID_ID);
                        PirValueId adjh = w_bin(ctx, PIR_OP_ADD, th, 0u, ahi, pir_op_val(cyh, th), PIR_INVALID_ID);
                        PirValueId lsh  = w_bin(ctx, PIR_OP_SHR, th, 0u, pir_op_val(adjl, th), pir_op_imm_i(sh, false, th), PIR_INVALID_ID);
                        PirValueId hcy  = w_bin(ctx, PIR_OP_SHL, th, 0u, pir_op_val(adjh, th), pir_op_imm_i((uint64_t)(hbits - sh), false, th), PIR_INVALID_ID);
                        w_bin(ctx, PIR_OP_OR, th, 0u, pir_op_val(lsh, th), pir_op_val(hcy, th), rlo);
                        w_bin(ctx, PIR_OP_SAR, th, 0u, pir_op_val(adjh, th), pir_op_imm_i(sh, false, th), rhi);
                    }
                    return true;
                }
            }
        }
    }

    if ((copy->flags & PIR_FLAG_UNSAFE) == 0u) {
        PirValueId bor = w_bin(ctx, PIR_OP_OR, th, 0u, blo, bhi, PIR_INVALID_ID);
        PirValueId bz  = w_bin(ctx, PIR_OP_CMP_EQ, th, 0u, pir_op_val(bor, th),
                               pir_op_imm_i(0u, false, th), PIR_INVALID_ID);
        w_trap_if(ctx, bz);
    }

    PirValueId is_min_m1 = PIR_INVALID_ID;
    PirOperand call_blo = blo, call_bhi = bhi;
    if (is_s && (copy->flags & PIR_FLAG_UNSAFE) == 0u) {
        bool check_ovf = (ctx->spec->kind != WIDE_KIND_I128) || ((copy->flags & PIR_FLAG_WRAP) == 0u);
        if (check_ovf) {
            PirValueId a_ml = w_bin(ctx, PIR_OP_CMP_EQ, th, 0u, alo, pir_op_imm_i(0u, false, th), PIR_INVALID_ID);
            PirValueId a_mh = w_bin(ctx, PIR_OP_CMP_EQ, th, 0u, ahi, pir_op_imm_i(ctx->spec->half_sign_bit, false, th), PIR_INVALID_ID);
            PirValueId b_l1 = w_bin(ctx, PIR_OP_CMP_EQ, th, 0u, blo, pir_op_imm_i(ctx->spec->half_mask, false, th), PIR_INVALID_ID);
            PirValueId b_h1 = w_bin(ctx, PIR_OP_CMP_EQ, th, 0u, bhi, pir_op_imm_i(ctx->spec->half_mask, false, th), PIR_INVALID_ID);
            PirValueId c1   = w_bin(ctx, PIR_OP_AND, t8, 0u, pir_op_val(a_ml, t8), pir_op_val(a_mh, t8), PIR_INVALID_ID);
            PirValueId c2   = w_bin(ctx, PIR_OP_AND, t8, 0u, pir_op_val(b_l1, t8), pir_op_val(b_h1, t8), PIR_INVALID_ID);
            is_min_m1 = w_bin(ctx, PIR_OP_AND, t8, 0u, pir_op_val(c1, t8), pir_op_val(c2, t8), PIR_INVALID_ID);
            if (copy->flags & PIR_FLAG_WRAP) {
                PirValueId sbl = w_sel(ctx, th, pir_op_val(is_min_m1, t8), pir_op_imm_i(1u, false, th), blo, PIR_INVALID_ID);
                PirValueId sbh = w_sel(ctx, th, pir_op_val(is_min_m1, t8), pir_op_imm_i(0u, false, th), bhi, PIR_INVALID_ID);
                call_blo = pir_op_val(sbl, th);
                call_bhi = pir_op_val(sbh, th);
            } else {
                w_trap_if(ctx, is_min_m1);
            }
        }
    }

    const char *hname = (copy->op == PIR_OP_DIV_S) ? ctx->spec->div_s_fn
                      : (copy->op == PIR_OP_DIV_U) ? ctx->spec->div_u_fn
                      : (copy->op == PIR_OP_REM_S) ? ctx->spec->rem_s_fn
                      : ctx->spec->rem_u_fn;
    bool div_sret = (ctx->spec->kind == WIDE_KIND_I128) ||
                    (ctx->spec->kind == WIDE_KIND_I64 &&
                     !wide_ret_uses_multiret(ctx->target, ctx->spec, PIR_CC_C, 1u));
    PirFuncId hid = wide_cache_find(ctx->hcache, hname);
    if (hid == PIR_INVALID_ID) {
        if (div_sret) {
            PirType ptys[5] = { ctx->tptr, th, th, th, th };
            hid = pir_ensure_verified_extern_func(ctx->mod, hname, ptys, 5u, ctx->tvoid,
                                                  ctx->ln, "wide division lowering", ctx->diag);
            if (hid != PIR_INVALID_ID && ctx->spec->kind == WIDE_KIND_I64 &&
                is_16bit_mcu(ctx->target->arch)) {
                PirFunction *h = &ctx->mod->funcs.data[hid];
                h->params[1].abi_group_words = 2u;
                h->params[3].abi_group_words = 2u;
            }
        } else {
            hid = ensure_div_pair_helper(ctx->mod, ctx->target, ctx->spec, hname, ctx->ln, ctx->diag);
        }
        wide_cache_put(ctx->hcache, hname, hid);
    }
    if (hid == PIR_INVALID_ID) return false;
    ctx->fn = &ctx->mod->funcs.data[ctx->fi]; /* Re-fetch after potential realloc */

    bool wrap_sel = (is_s && (copy->flags & PIR_FLAG_WRAP) != 0u && is_min_m1 != PIR_INVALID_ID);
    PirValueId lres0 = wrap_sel ? pir_fn_new_val(ctx->mod, ctx->fn, "dvl", th, ctx->blk, PIR_INVALID_ID, 0u) : rlo;
    PirValueId lres1 = wrap_sel ? pir_fn_new_val(ctx->mod, ctx->fn, "dvh", th, ctx->blk, PIR_INVALID_ID, 1u) : rhi;

    if (div_sret) {
        /* sret div/rem runtime helpers take explicit (out, alo, ahi, blo, bhi). */
        PirValueId obuf = w_alloca(ctx, "div_out", ctx->spec->wide_bytes, ctx->def_al);
        PirInst hc = pir_make_inst(PIR_OP_CALL, ctx->tvoid, ctx->ln, ctx->lc);
        hc.flags         = PIR_FLAG_NOUNWIND;
        hc.operand_count = 6u;
        hc.operands      = pir_alloc_ops(ctx->mod, 6u);
        hc.operands[0]   = pir_op_sym_func(ctx->mod->funcs.data[hid].name, hid);
        hc.operands[1]   = pir_op_val(obuf, ctx->tptr);
        hc.operands[2]   = alo;
        hc.operands[3]   = ahi;
        hc.operands[4]   = call_blo;
        hc.operands[5]   = call_bhi;
        if (ctx->spec->kind == WIDE_KIND_I64 && is_16bit_mcu(ctx->target->arch)) {
            hc.operands[2].call_group_words = 2u;
            hc.operands[4].call_group_words = 2u;
        }
        pir_fn_append_inst(ctx->fn, ctx->out, hc);
        emit_pair_load(ctx, pir_op_val(obuf, ctx->tptr), ctx->def_al, 0u, lres0, lres1);
    } else {
        /* __divdi3/__divsi3 take 4 native-endianness half-words and return (thalf, thalf). */
        bool swap_be = ctx->target->is_big_endian;
        PirInst hc = pir_make_inst(PIR_OP_CALL, th, ctx->ln, ctx->lc);
        hc.flags         = PIR_FLAG_NOUNWIND;
        hc.operand_count = 5u;
        hc.operands      = pir_alloc_ops(ctx->mod, 5u);
        hc.operands[0]   = pir_op_sym_func(ctx->mod->funcs.data[hid].name, hid);
        hc.operands[1]   = swap_be ? ahi : alo;
        hc.operands[2]   = swap_be ? alo : ahi;
        hc.operands[3]   = swap_be ? call_bhi : call_blo;
        hc.operands[4]   = swap_be ? call_blo : call_bhi;
        if ((ctx->spec->kind == WIDE_KIND_I64 && is_16bit_mcu(ctx->target->arch)) ||
            (ctx->spec->kind == WIDE_KIND_I32 && ctx->target->arch == PIR_ARCH_AVR)) {
            hc.operands[1].call_group_words = 2u;
            hc.operands[3].call_group_words = 2u;
        }
        hc.results[0] = swap_be ? lres1 : lres0;
        hc.results[1] = swap_be ? lres0 : lres1;
        ctx->fn->values.data[hc.results[0]].def_block   = ctx->blk;
        ctx->fn->values.data[hc.results[0]].param_index = 0u;
        ctx->fn->values.data[hc.results[1]].def_block   = ctx->blk;
        ctx->fn->values.data[hc.results[1]].param_index = 1u;
        pir_fn_append_inst(ctx->fn, ctx->out, hc);
    }

    if (wrap_sel) {
        uint64_t whi = is_rem ? 0u : ctx->spec->half_sign_bit;
        w_sel(ctx, th, pir_op_val(is_min_m1, t8), pir_op_imm_i(0u, false, th), pir_op_val(lres0, th), rlo);
        w_sel(ctx, th, pir_op_val(is_min_m1, t8), pir_op_imm_i(whi, false, th), pir_op_val(lres1, th), rhi);
    }
    return true;
}

/* =========================================================================
 * Floating-Point Conversion Emitters (i128 & i64)
 * ========================================================================= */

static void emit_i128_to_fp(WideCtx *ctx, const PirInst *copy) {
    PirType t64    = ctx->thalf;
    PirType t8     = ctx->t8;
    PirType dst_ty = copy->ty;
    bool dst_f32   = (dst_ty.kind == PIR_TYPE_SCALAR && dst_ty.u.scalar == PIR_SCALAR_F32);
    PirOperand alo, ahi;
    operand_to_pair(ctx->spec, &copy->operands[0], ctx->map, &alo, &ahi);
    PirOperand ulo = alo, uhi = ahi;
    PirValueId is_neg = PIR_INVALID_ID;
    if (copy->op == PIR_OP_SITOFP) {
        is_neg = w_bin(ctx, PIR_OP_CMP_LT_S, t64, 0u, ahi, pir_op_imm_i(0u, false, t64), PIR_INVALID_ID);
        PirValueId nlo = PIR_INVALID_ID, nhi = PIR_INVALID_ID;
        emit_neg_wide(ctx, alo, ahi, &nlo, &nhi);
        PirValueId slo = w_sel(ctx, t64, pir_op_val(is_neg, t8), pir_op_val(nlo, t64), alo, PIR_INVALID_ID);
        PirValueId shi = w_sel(ctx, t64, pir_op_val(is_neg, t8), pir_op_val(nhi, t64), ahi, PIR_INVALID_ID);
        ulo = pir_op_val(slo, t64);
        uhi = pir_op_val(shi, t64);
    }
    PirValueId hi_z   = w_bin(ctx, PIR_OP_CMP_EQ, t64, 0u, uhi, pir_op_imm_i(0u, false, t64), PIR_INVALID_ID);
    PirValueId lz     = w_un(ctx, PIR_OP_CLZ, t64, w_ensure_val(ctx, uhi), PIR_INVALID_ID);
    PirValueId lz_z   = w_bin(ctx, PIR_OP_CMP_EQ, t64, 0u, pir_op_val(lz, t64), pir_op_imm_i(0u, false, t64), PIR_INVALID_ID);
    PirValueId sh_r   = w_bin(ctx, PIR_OP_SUB, t64, 0u, pir_op_imm_i(64u, false, t64), pir_op_val(lz, t64), PIR_INVALID_ID);
    PirValueId hi_shl = w_bin(ctx, PIR_OP_SHL, t64, 0u, uhi, pir_op_val(lz, t64), PIR_INVALID_ID);
    PirValueId lo_shr = w_bin(ctx, PIR_OP_SHR, t64, 0u, ulo, pir_op_val(sh_r, t64), PIR_INVALID_ID);
    PirValueId lo_top = w_sel(ctx, t64, pir_op_val(lz_z, t8), pir_op_imm_i(0u, false, t64), pir_op_val(lo_shr, t64), PIR_INVALID_ID);
    PirValueId top64  = w_bin(ctx, PIR_OP_OR, t64, 0u, pir_op_val(hi_shl, t64), pir_op_val(lo_top, t64), PIR_INVALID_ID);
    PirValueId lo_rem = w_bin(ctx, PIR_OP_SHL, t64, 0u, ulo, pir_op_val(lz, t64), PIR_INVALID_ID);
    PirValueId rem64  = w_sel(ctx, t64, pir_op_val(lz_z, t8), ulo, pir_op_val(lo_rem, t64), PIR_INVALID_ID);
    PirValueId has_st = w_bin(ctx, PIR_OP_CMP_NE, t64, 0u, pir_op_val(rem64, t64), pir_op_imm_i(0u, false, t64), PIR_INVALID_ID);
    PirValueId st64   = w_un(ctx, PIR_OP_ZEXT, t64, pir_op_val(has_st, t8), PIR_INVALID_ID);
    PirValueId mant64 = w_bin(ctx, PIR_OP_OR, t64, 0u, pir_op_val(top64, t64), pir_op_val(st64, t64), PIR_INVALID_ID);
    PirValueId lo_f   = w_un(ctx, PIR_OP_UITOFP, dst_ty, w_ensure_val(ctx, ulo), PIR_INVALID_ID);
    PirValueId mant_f = w_un(ctx, PIR_OP_UITOFP, dst_ty, pir_op_val(mant64, t64), PIR_INVALID_ID);
    PirValueId pow2_f;
    if (dst_f32) {
        PirType t32 = pir_type_scalar(PIR_SCALAR_I32);
        PirValueId exp64 = w_bin(ctx, PIR_OP_SUB, t64, 0u, pir_op_imm_i(191u, false, t64), pir_op_val(lz, t64), PIR_INVALID_ID);
        PirValueId exp32 = w_un(ctx, PIR_OP_TRUNC, t32, pir_op_val(exp64, t64), PIR_INVALID_ID);
        PirValueId fbits = w_bin(ctx, PIR_OP_SHL, t32, 0u, pir_op_val(exp32, t32), pir_op_imm_i(23u, false, t32), PIR_INVALID_ID);
        pow2_f = w_un(ctx, PIR_OP_BITCAST, dst_ty, pir_op_val(fbits, t32), PIR_INVALID_ID);
    } else {
        PirValueId exp64 = w_bin(ctx, PIR_OP_SUB, t64, 0u, pir_op_imm_i(1087u, false, t64), pir_op_val(lz, t64), PIR_INVALID_ID);
        PirValueId fbits = w_bin(ctx, PIR_OP_SHL, t64, 0u, pir_op_val(exp64, t64), pir_op_imm_i(52u, false, t64), PIR_INVALID_ID);
        pow2_f = w_un(ctx, PIR_OP_BITCAST, dst_ty, pir_op_val(fbits, t64), PIR_INVALID_ID);
    }
    PirValueId hi_f    = w_bin(ctx, PIR_OP_FMUL, dst_ty, 0u, pir_op_val(mant_f, dst_ty), pir_op_val(pow2_f, dst_ty), PIR_INVALID_ID);
    PirValueId mag_dst = (copy->op == PIR_OP_UITOFP) ? copy->results[0] : PIR_INVALID_ID;
    PirValueId mag_f   = w_sel(ctx, dst_ty, pir_op_val(hi_z, t8), pir_op_val(lo_f, dst_ty), pir_op_val(hi_f, dst_ty), mag_dst);
    if (copy->op == PIR_OP_SITOFP) {
        PirValueId nf = w_un(ctx, PIR_OP_FNEG, dst_ty, pir_op_val(mag_f, dst_ty), PIR_INVALID_ID);
        w_sel(ctx, dst_ty, pir_op_val(is_neg, t8), pir_op_val(nf, dst_ty), pir_op_val(mag_f, dst_ty), copy->results[0]);
    }
}

static void emit_i64_to_fp(WideCtx *ctx, const PirInst *copy) {
    PirType t32  = ctx->thalf;
    PirType t8   = ctx->t8;
    PirType tf32 = pir_type_scalar(PIR_SCALAR_F32);
    PirType tf64 = pir_type_scalar(PIR_SCALAR_F64);
    PirOperand xlo, xhi;
    operand_to_pair(ctx->spec, &copy->operands[0], ctx->map, &xlo, &xhi);
    bool is_s = (copy->op == PIR_OP_SITOFP);
    if (copy->ty.u.scalar == PIR_SCALAR_F64) {
        /* Exact IEEE-754: hi * 2^32 + (uint32_t)lo has only a single rounding. */
        PirValueId fh = w_un(ctx, is_s ? PIR_OP_SITOFP : PIR_OP_UITOFP, tf64, w_ensure_val(ctx, xhi), PIR_INVALID_ID);
        PirValueId fl = w_un(ctx, PIR_OP_UITOFP, tf64, w_ensure_val(ctx, xlo), PIR_INVALID_ID);
        PirValueId hs = w_bin(ctx, PIR_OP_FMUL, tf64, 0u, pir_op_val(fh, tf64),
                              pir_op_imm_f(UINT64_C(0x41F0000000000000), tf64), PIR_INVALID_ID);
        w_bin(ctx, PIR_OP_FADD, tf64, 0u, pir_op_val(hs, tf64), pir_op_val(fl, tf64), copy->results[0]);
        return;
    }
    /* i64 -> f32: fold sticky bit of low 11 bits into bit 11 when |x| >= 2^53. */
    PirOperand alo = xlo, ahi = xhi;
    PirValueId is_neg = PIR_INVALID_ID;
    if (is_s) {
        is_neg = w_bin(ctx, PIR_OP_CMP_LT_S, t32, 0u, xhi, pir_op_imm_i(0u, false, t32), PIR_INVALID_ID);
        PirValueId nlo = PIR_INVALID_ID, nhi = PIR_INVALID_ID;
        emit_neg_wide(ctx, xlo, xhi, &nlo, &nhi);
        PirValueId ml = w_sel(ctx, t32, pir_op_val(is_neg, t8), pir_op_val(nlo, t32), xlo, PIR_INVALID_ID);
        PirValueId mh = w_sel(ctx, t32, pir_op_val(is_neg, t8), pir_op_val(nhi, t32), xhi, PIR_INVALID_ID);
        alo = pir_op_val(ml, t32);
        ahi = pir_op_val(mh, t32);
    }
    PirValueId big    = w_bin(ctx, PIR_OP_CMP_GE_U, t32, 0u, ahi, pir_op_imm_i(0x00200000u, false, t32), PIR_INVALID_ID);
    PirValueId low11  = w_bin(ctx, PIR_OP_AND, t32, 0u, alo, pir_op_imm_i(0x7FFu, false, t32), PIR_INVALID_ID);
    PirValueId stk_b  = w_bin(ctx, PIR_OP_CMP_NE, t32, 0u, pir_op_val(low11, t32), pir_op_imm_i(0u, false, t32), PIR_INVALID_ID);
    PirValueId stk32  = w_un(ctx, PIR_OP_ZEXT, t32, pir_op_val(stk_b, t8), PIR_INVALID_ID);
    PirValueId stk_sh = w_bin(ctx, PIR_OP_SHL, t32, 0u, pir_op_val(stk32, t32), pir_op_imm_i(11u, false, t32), PIR_INVALID_ID);
    PirValueId hi21   = w_bin(ctx, PIR_OP_AND, t32, 0u, alo, pir_op_imm_i(0xFFFFF800u, false, t32), PIR_INVALID_ID);
    PirValueId adj_l  = w_bin(ctx, PIR_OP_OR, t32, 0u, pir_op_val(hi21, t32), pir_op_val(stk_sh, t32), PIR_INVALID_ID);
    PirValueId use_l  = w_sel(ctx, t32, pir_op_val(big, t8), pir_op_val(adj_l, t32), alo, PIR_INVALID_ID);
    PirValueId fh     = w_un(ctx, PIR_OP_UITOFP, tf64, w_ensure_val(ctx, ahi), PIR_INVALID_ID);
    PirValueId fl     = w_un(ctx, PIR_OP_UITOFP, tf64, pir_op_val(use_l, t32), PIR_INVALID_ID);
    PirValueId hs     = w_bin(ctx, PIR_OP_FMUL, tf64, 0u, pir_op_val(fh, tf64),
                              pir_op_imm_f(UINT64_C(0x41F0000000000000), tf64), PIR_INVALID_ID);
    PirValueId fd     = w_bin(ctx, PIR_OP_FADD, tf64, 0u, pir_op_val(hs, tf64), pir_op_val(fl, tf64), PIR_INVALID_ID);
    PirValueId f32v   = w_un(ctx, PIR_OP_FPTRUNC, tf32, pir_op_val(fd, tf64),
                             is_s ? PIR_INVALID_ID : copy->results[0]);
    if (is_s) {
        PirValueId nf = w_un(ctx, PIR_OP_FNEG, tf32, pir_op_val(f32v, tf32), PIR_INVALID_ID);
        w_sel(ctx, tf32, pir_op_val(is_neg, t8), pir_op_val(nf, tf32), pir_op_val(f32v, tf32), copy->results[0]);
    }
}

static void emit_fp_to_uwide_parts(WideCtx *ctx, PirValueId nonneg_f64,
                                   PirValueId *out_lo, PirValueId *out_hi) {
    PirType th   = ctx->thalf;
    PirType tf64 = pir_type_scalar(PIR_SCALAR_F64);
    const WideIntSpec *sp = ctx->spec;

    PirValueId q = w_bin(ctx, PIR_OP_FMUL, tf64, 0u, pir_op_val(nonneg_f64, tf64),
                         pir_op_imm_f(sp->f64_inv_half, tf64), PIR_INVALID_ID);
    PirInst hi_i = pir_make_inst(PIR_OP_FPTOUI, th, ctx->ln, ctx->lc);
    hi_i.flags = 0u; hi_i.operand_count = 1u; hi_i.operands = pir_alloc_ops(ctx->mod, 1u);
    hi_i.operands[0] = pir_op_val(q, tf64);
    hi_i.results[0]  = pir_fn_new_val(ctx->mod, ctx->fn, "fhi", th, ctx->blk, PIR_INVALID_ID, 0u);
    pir_fn_append_inst(ctx->fn, ctx->out, hi_i);

    PirValueId hf  = w_un(ctx, PIR_OP_UITOFP, tf64, pir_op_val(hi_i.results[0], th), PIR_INVALID_ID);
    PirValueId hs  = w_bin(ctx, PIR_OP_FMUL, tf64, 0u, pir_op_val(hf, tf64),
                           pir_op_imm_f(sp->f64_two_half, tf64), PIR_INVALID_ID);
    PirValueId rem = w_bin(ctx, PIR_OP_FSUB, tf64, 0u, pir_op_val(nonneg_f64, tf64),
                           pir_op_val(hs, tf64), PIR_INVALID_ID);

    PirInst lo_i = pir_make_inst(PIR_OP_FPTOUI, th, ctx->ln, ctx->lc);
    lo_i.flags = 0u; lo_i.operand_count = 1u; lo_i.operands = pir_alloc_ops(ctx->mod, 1u);
    lo_i.operands[0] = pir_op_val(rem, tf64);
    lo_i.results[0]  = pir_fn_new_val(ctx->mod, ctx->fn, "flo", th, ctx->blk, PIR_INVALID_ID, 0u);
    pir_fn_append_inst(ctx->fn, ctx->out, lo_i);

    *out_lo = lo_i.results[0];
    *out_hi = hi_i.results[0];
}

/* Unified FPTOSI / FPTOUI for both i128 and i64 via the 5 f64 constants in WideIntSpec! */
static void emit_fp_to_wide(WideCtx *ctx, const PirInst *copy,
                            PirValueId rlo, PirValueId rhi) {
    PirType th   = ctx->thalf;
    PirType t8   = ctx->t8;
    PirType tf64 = pir_type_scalar(PIR_SCALAR_F64);
    const WideIntSpec *sp = ctx->spec;

    PirOperand x = copy->operands[0];
    if (x.type.kind == PIR_TYPE_SCALAR && x.type.u.scalar == PIR_SCALAR_F32) {
        PirValueId x64 = w_un(ctx, PIR_OP_FPEXT, tf64, w_ensure_val(ctx, x), PIR_INVALID_ID);
        x = pir_op_val(x64, tf64);
    }
    PirValueId is_nan = w_bin(ctx, PIR_OP_FCMP_UNE, tf64, 0u, x, x, PIR_INVALID_ID);
    PirValueId ulo = PIR_INVALID_ID, uhi = PIR_INVALID_ID;

    if (copy->op == PIR_OP_FPTOUI) {
        PirValueId lt0    = w_bin(ctx, PIR_OP_FCMP_OLT, tf64, 0u, x, pir_op_imm_f(0u, tf64), PIR_INVALID_ID);
        PirValueId le_m1  = w_bin(ctx, PIR_OP_FCMP_OLE, tf64, 0u, x, pir_op_imm_f(UINT64_C(0xBFF0000000000000), tf64), PIR_INVALID_ID);
        PirValueId ge_max = w_bin(ctx, PIR_OP_FCMP_OGE, tf64, 0u, x, pir_op_imm_f(sp->f64_u_max, tf64), PIR_INVALID_ID);
        if (copy->flags & PIR_FLAG_TRAP) {
            PirValueId b1 = w_bin(ctx, PIR_OP_OR, t8, 0u, pir_op_val(is_nan, t8), pir_op_val(le_m1, t8), PIR_INVALID_ID);
            w_trap_if(ctx, w_bin(ctx, PIR_OP_OR, t8, 0u, pir_op_val(b1, t8), pir_op_val(ge_max, t8), PIR_INVALID_ID));
        }
        PirValueId zero_c = w_bin(ctx, PIR_OP_OR, t8, 0u, pir_op_val(is_nan, t8), pir_op_val(lt0, t8), PIR_INVALID_ID);
        PirValueId cx     = w_sel(ctx, tf64, pir_op_val(zero_c, t8), pir_op_imm_f(0u, tf64), x, PIR_INVALID_ID);
        emit_fp_to_uwide_parts(ctx, cx, &ulo, &uhi);
        w_sel(ctx, th, pir_op_val(ge_max, t8), pir_op_imm_i(sp->half_mask, false, th), pir_op_val(ulo, th), rlo);
        w_sel(ctx, th, pir_op_val(ge_max, t8), pir_op_imm_i(sp->half_mask, false, th), pir_op_val(uhi, th), rhi);
        return;
    }

    PirValueId too_lo = w_bin(ctx, PIR_OP_FCMP_OLT, tf64, 0u, x, pir_op_imm_f(sp->f64_s_min, tf64), PIR_INVALID_ID);
    PirValueId too_hi = w_bin(ctx, PIR_OP_FCMP_OGE, tf64, 0u, x, pir_op_imm_f(sp->f64_s_max, tf64), PIR_INVALID_ID);
    if (copy->flags & PIR_FLAG_TRAP) {
        PirValueId b1 = w_bin(ctx, PIR_OP_OR, t8, 0u, pir_op_val(is_nan, t8), pir_op_val(too_lo, t8), PIR_INVALID_ID);
        w_trap_if(ctx, w_bin(ctx, PIR_OP_OR, t8, 0u, pir_op_val(b1, t8), pir_op_val(too_hi, t8), PIR_INVALID_ID));
    }
    PirValueId is_neg = w_bin(ctx, PIR_OP_FCMP_OLT, tf64, 0u, x, pir_op_imm_f(0u, tf64), PIR_INVALID_ID);
    PirValueId nx     = w_un(ctx, PIR_OP_FNEG, tf64, x, PIR_INVALID_ID);
    PirValueId ax0    = w_sel(ctx, tf64, pir_op_val(is_neg, t8), pir_op_val(nx, tf64), x, PIR_INVALID_ID);
    PirValueId ax     = w_sel(ctx, tf64, pir_op_val(is_nan, t8), pir_op_imm_f(0u, tf64), pir_op_val(ax0, tf64), PIR_INVALID_ID);
    emit_fp_to_uwide_parts(ctx, ax, &ulo, &uhi);

    PirValueId nlo = PIR_INVALID_ID, nhi = PIR_INVALID_ID;
    emit_neg_wide(ctx, pir_op_val(ulo, th), pir_op_val(uhi, th), &nlo, &nhi);
    PirValueId s1l = w_sel(ctx, th, pir_op_val(is_neg, t8), pir_op_val(nlo, th), pir_op_val(ulo, th), PIR_INVALID_ID);
    PirValueId s1h = w_sel(ctx, th, pir_op_val(is_neg, t8), pir_op_val(nhi, th), pir_op_val(uhi, th), PIR_INVALID_ID);
    PirValueId s2l = w_sel(ctx, th, pir_op_val(too_lo, t8), pir_op_imm_i(0u, false, th), pir_op_val(s1l, th), PIR_INVALID_ID);
    PirValueId s2h = w_sel(ctx, th, pir_op_val(too_lo, t8), pir_op_imm_i(sp->half_sign_bit, false, th), pir_op_val(s1h, th), PIR_INVALID_ID);
    w_sel(ctx, th, pir_op_val(too_hi, t8), pir_op_imm_i(sp->half_mask, false, th), pir_op_val(s2l, th), rlo);
    w_sel(ctx, th, pir_op_val(too_hi, t8), pir_op_imm_i(sp->half_smax, false, th), pir_op_val(s2h, th), rhi);
}

/* =========================================================================
 * Atomic Lowering Emitters (i128 pointer-based vs i64/i32 value-pair)
 * ========================================================================= */

static bool emit_runtime_call(WideCtx *ctx, const char *name, const PirType *ptys,
                              uint32_t nparams, PirType ret_ty, const PirOperand *args,
                              PirValueId res_id, const char *pass_ctx) {
    PirFuncId cid = wide_cache_find(ctx->hcache, name);
    if (cid == PIR_INVALID_ID) {
        cid = pir_ensure_verified_extern_func(ctx->mod, name, ptys, nparams,
                                              ret_ty, ctx->ln, pass_ctx, ctx->diag);
        wide_cache_put(ctx->hcache, name, cid);
    }
    if (cid == PIR_INVALID_ID) return false;
    ctx->fn = &ctx->mod->funcs.data[ctx->fi];
    PirInst cl = pir_make_inst(PIR_OP_CALL, ret_ty, ctx->ln, ctx->lc);
    cl.flags         = PIR_FLAG_NOUNWIND;
    cl.operand_count = nparams + 1u;
    cl.operands      = pir_alloc_ops(ctx->mod, nparams + 1u);
    cl.operands[0]   = pir_op_sym_func(ctx->mod->funcs.data[cid].name, cid);
    for (uint32_t k = 0u; k < nparams; ++k) {
        cl.operands[k + 1u] = args[k];
    }
    cl.results[0] = res_id;
    pir_fn_append_inst(ctx->fn, ctx->out, cl);
    return true;
}

static bool emit_atomic_i128(WideCtx *ctx, const PirInst *copy,
                             PirValueId rlo, PirValueId rhi) {
    PirType t32   = pir_type_scalar(PIR_SCALAR_I32);
    PirType tptr  = ctx->tptr;
    PirType tvoid = ctx->tvoid;
    PirType t8    = ctx->t8;

    if (copy->op == PIR_OP_ATOMIC_LOAD) {
        PirValueId out_s = w_alloca(ctx, "a16o", 16u, 16u);
        PirType ptys[3] = { tptr, tptr, t32 };
        PirOperand args[3] = { copy->operands[0], pir_op_val(out_s, tptr),
                               pir_op_imm_i((uint64_t)copy->order, false, t32) };
        if (!emit_runtime_call(ctx, ctx->spec->atomic_load_fn, ptys, 3u, tvoid,
                               args, PIR_INVALID_ID, "i128 atomic")) return false;
        emit_pair_load(ctx, pir_op_val(out_s, tptr), 8u, 0u, rlo, rhi);
        return true;
    }

    if (copy->op == PIR_OP_ATOMIC_STORE) {
        PirOperand vlo, vhi;
        operand_to_pair(ctx->spec, &copy->operands[0], ctx->map, &vlo, &vhi);
        PirValueId val_s = w_alloca(ctx, "a16v", 16u, 16u);
        emit_pair_store(ctx, pir_op_val(val_s, tptr), vlo, vhi, 8u, 0u);
        PirType ptys[3] = { tptr, tptr, t32 };
        PirOperand args[3] = { copy->operands[1], pir_op_val(val_s, tptr),
                               pir_op_imm_i((uint64_t)copy->order, false, t32) };
        return emit_runtime_call(ctx, ctx->spec->atomic_store_fn, ptys, 3u, tvoid,
                                 args, PIR_INVALID_ID, "i128 atomic");
    }

    if (copy->op == PIR_OP_ATOMIC_RMW) {
        PirOperand vlo, vhi;
        operand_to_pair(ctx->spec, &copy->operands[1], ctx->map, &vlo, &vhi);
        PirValueId val_s = w_alloca(ctx, "a16v", 16u, 16u);
        PirValueId out_s = w_alloca(ctx, "a16o", 16u, 16u);
        emit_pair_store(ctx, pir_op_val(val_s, tptr), vlo, vhi, 8u, 0u);
        PirType ptys[5] = { t32, tptr, tptr, tptr, t32 };
        PirOperand args[5] = { pir_op_imm_i((uint64_t)copy->rmw_op, false, t32),
                               copy->operands[0], pir_op_val(val_s, tptr),
                               pir_op_val(out_s, tptr),
                               pir_op_imm_i((uint64_t)copy->order, false, t32) };
        if (!emit_runtime_call(ctx, ctx->spec->atomic_rmw_fn, ptys, 5u, tvoid,
                               args, PIR_INVALID_ID, "i128 atomic")) return false;
        emit_pair_load(ctx, pir_op_val(out_s, tptr), 8u, 0u, rlo, rhi);
        return true;
    }

    /* PIR_OP_ATOMIC_CMPXCHG on i128 */
    PirOperand elo, ehi, dlo, dhi;
    operand_to_pair(ctx->spec, &copy->operands[1], ctx->map, &elo, &ehi);
    operand_to_pair(ctx->spec, &copy->operands[2], ctx->map, &dlo, &dhi);
    PirValueId exp_s = w_alloca(ctx, "a16e", 16u, 16u);
    PirValueId des_s = w_alloca(ctx, "a16d", 16u, 16u);
    PirValueId out_s = w_alloca(ctx, "a16o", 16u, 16u);
    emit_pair_store(ctx, pir_op_val(exp_s, tptr), elo, ehi, 8u, 0u);
    emit_pair_store(ctx, pir_op_val(des_s, tptr), dlo, dhi, 8u, 0u);
    PirType ptys[6] = { tptr, tptr, tptr, tptr, t32, t32 };
    PirOperand args[6] = { copy->operands[0], pir_op_val(exp_s, tptr),
                           pir_op_val(des_s, tptr), pir_op_val(out_s, tptr),
                           pir_op_imm_i((uint64_t)copy->order, false, t32),
                           pir_op_imm_i((uint64_t)copy->fail_order, false, t32) };
    if (!emit_runtime_call(ctx, ctx->spec->atomic_cmpxchg_fn, ptys, 6u, t8,
                           args, copy->results[1], "i128 atomic")) return false;
    emit_pair_load(ctx, pir_op_val(out_s, tptr), 8u, 0u, rlo, rhi);
    return true;
}

static bool emit_atomic_pair(WideCtx *ctx, const PirInst *copy,
                             PirValueId rlo, PirValueId rhi) {
    PirType th    = ctx->thalf;
    PirType tptr  = ctx->tptr;
    PirType tvoid = ctx->tvoid;
    PirType t8    = ctx->t8;
    uint32_t buf_al = (ctx->spec->kind == WIDE_KIND_I64) ? 8u : ctx->def_al;

    if (copy->op == PIR_OP_ATOMIC_LOAD) {
        PirValueId obuf = w_alloca(ctx, "alw", ctx->spec->wide_bytes, buf_al);
        PirType ptys[2] = { tptr, tptr };
        PirOperand args[2] = { copy->operands[0], pir_op_val(obuf, tptr) };
        if (!emit_runtime_call(ctx, ctx->spec->atomic_load_fn, ptys, 2u, tvoid,
                               args, PIR_INVALID_ID, "wide atomic legalization")) return false;
        emit_pair_load(ctx, pir_op_val(obuf, tptr), ctx->def_al, 0u, rlo, rhi);
        return true;
    }

    if (copy->op == PIR_OP_ATOMIC_STORE) {
        PirOperand vlo, vhi;
        operand_to_pair(ctx->spec, &copy->operands[0], ctx->map, &vlo, &vhi);
        PirType ptys[3] = { tptr, th, th };
        PirOperand args[3] = { copy->operands[1], vlo, vhi };
        return emit_runtime_call(ctx, ctx->spec->atomic_store_fn, ptys, 3u, tvoid,
                                 args, PIR_INVALID_ID, "wide atomic legalization");
    }

    if (copy->op == PIR_OP_ATOMIC_RMW) {
        PirOperand vlo, vhi;
        operand_to_pair(ctx->spec, &copy->operands[1], ctx->map, &vlo, &vhi);
        PirValueId obuf = w_alloca(ctx, "arw", ctx->spec->wide_bytes, buf_al);
        PirType ptys[5] = { tptr, tptr, th, th, th };
        PirOperand args[5] = { copy->operands[0], pir_op_val(obuf, tptr),
                               pir_op_imm_i((uint64_t)copy->rmw_op, false, th), vlo, vhi };
        if (!emit_runtime_call(ctx, ctx->spec->atomic_rmw_fn, ptys, 5u, tvoid,
                               args, PIR_INVALID_ID, "wide atomic legalization")) return false;
        emit_pair_load(ctx, pir_op_val(obuf, tptr), ctx->def_al, 0u, rlo, rhi);
        return true;
    }

    /* PIR_OP_ATOMIC_CMPXCHG on i64 / i32 */
    PirOperand elo, ehi, nlo, nhi;
    operand_to_pair(ctx->spec, &copy->operands[1], ctx->map, &elo, &ehi);
    operand_to_pair(ctx->spec, &copy->operands[2], ctx->map, &nlo, &nhi);
    PirValueId obuf = w_alloca(ctx, "acw", ctx->spec->wide_bytes, buf_al);
    PirType ptys[6] = { tptr, tptr, th, th, th, th };
    PirOperand args[6] = { copy->operands[0], pir_op_val(obuf, tptr), elo, ehi, nlo, nhi };
    if (!emit_runtime_call(ctx, ctx->spec->atomic_cmpxchg_fn, ptys, 6u, t8,
                           args, copy->results[1], "wide atomic legalization")) return false;
    emit_pair_load(ctx, pir_op_val(obuf, tptr), ctx->def_al, 0u, rlo, rhi);
    return true;
}

/* =========================================================================
 * Per-Function Legalizer
 * ========================================================================= */

static void prescan_narrow_info(const WideIntSpec *spec, const PirFunction *fn,
                                uint32_t orig_vals, uint8_t *val_info, uint64_t *val_const) {
    for (uint32_t i = 0u; i < fn->insts.len; ++i) {
        const PirInst *ins = &fn->insts.data[i];
        if (!is_wide(spec, ins->ty) || ins->results[0] == PIR_INVALID_ID ||
            ins->results[0] >= orig_vals || ins->operand_count < 1u) {
            continue;
        }
        PirValueId rv = ins->results[0];
        if ((ins->op == PIR_OP_SEXT || ins->op == PIR_OP_ZEXT) &&
            ins->operands[0].type.kind == PIR_TYPE_SCALAR) {
            uint32_t sbits = scalar_int_bits(ins->operands[0].type.u.scalar);
            if (sbits > 0u && sbits <= spec->half_bits) {
                if (ins->op == PIR_OP_SEXT) {
                    val_info[rv] |= WIDE_INFO_SEXT;
                } else {
                    val_info[rv] |= WIDE_INFO_ZEXT;
                    if (sbits < spec->half_bits) val_info[rv] |= WIDE_INFO_SEXT;
                }
                const PirOperand *cop = NULL;
                if (ins->operands[0].kind == PIR_OPER_IMM_INT) {
                    cop = &ins->operands[0];
                } else if (ins->operands[0].kind == PIR_OPER_VAL &&
                           ins->operands[0].u.val < fn->values.len) {
                    PirInstId did = fn->values.data[ins->operands[0].u.val].def_inst;
                    if (did != PIR_INVALID_ID && did < fn->insts.len) {
                        const PirInst *dins = &fn->insts.data[did];
                        if (dins->op == PIR_OP_CONST && dins->operand_count >= 1u &&
                            dins->operands[0].kind == PIR_OPER_IMM_INT) {
                            cop = &dins->operands[0];
                        }
                    }
                }
                if (cop) {
                    uint64_t raw = cop->u.imm_int.is_negative
                                   ? (UINT64_C(0) - cop->u.imm_int.lo)
                                   : cop->u.imm_int.lo;
                    uint64_t smask = (sbits >= 64u) ? UINT64_MAX : ((UINT64_C(1) << sbits) - 1u);
                    uint64_t cv = raw & smask;
                    if (ins->op == PIR_OP_SEXT && sbits < 64u &&
                        (cv & (UINT64_C(1) << (sbits - 1u))) != 0u) {
                        cv |= ~smask;
                    }
                    uint64_t lo = cv & spec->half_mask;
                    uint64_t hi = (cv >> spec->half_bits) & spec->half_mask;
                    val_const[rv] = lo | (hi << spec->half_bits);
                    val_info[rv] |= classify_imm_halves(spec, lo, hi);
                }
            }
        } else if (ins->op == PIR_OP_CONST && ins->operands[0].kind == PIR_OPER_IMM_INT) {
            uint64_t lo = 0u, hi = 0u;
            split_wide_imm(spec, &ins->operands[0], &lo, &hi);
            val_const[rv] = lo | (hi << spec->half_bits);
            val_info[rv] |= classify_imm_halves(spec, lo, hi);
        }
    }
}

static bool func_uses_wide(const PirModule *mod, const WideIntSpec *spec,
                           const PirFunction *fn, bool ret_has_wide,
                           const WideRetSnapshot *fn_snaps, const WideRetSnapshot *sig_snaps,
                           uint32_t orig_funcs) {
    if (ret_has_wide) return true;
    for (uint32_t v = 0u; v < fn->values.len; ++v) {
        if (is_wide(spec, fn->values.data[v].type)) return true;
    }
    for (uint32_t i = 0u; i < fn->insts.len; ++i) {
        const PirInst *ins = &fn->insts.data[i];
        if (is_wide(spec, ins->ty)) return true;
        for (uint32_t k = 0u; k < ins->operand_count; ++k) {
            if (is_wide(spec, ins->operands[k].type)) return true;
        }
        if ((ins->op == PIR_OP_CALL || ins->op == PIR_OP_CALL_INDIRECT) &&
            ins->sig_id < mod->sigs.len) {
            if (sig_snaps[ins->sig_id].has_wide) return true;
        } else if (ins->op == PIR_OP_CALL && ins->operand_count >= 1u &&
                   ins->operands[0].kind == PIR_OPER_SYM &&
                   ins->operands[0].u.sym.is_func &&
                   ins->operands[0].u.sym.id < orig_funcs &&
                   fn_snaps[ins->operands[0].u.sym.id].has_wide) {
            return true;
        }
    }
    return false;
}

static PirValueId emit_wide_pair_cmp_ord(WideCtx *ctx, PirOpcode hi_op, PirOpcode lo_op,
                                         PirOperand alo, PirOperand ahi,
                                         PirOperand blo, PirOperand bhi) {
    PirType th = ctx->thalf;
    PirType t8 = ctx->t8;
    PirValueId hc   = w_bin(ctx, hi_op, th, 0u, ahi, bhi, PIR_INVALID_ID);
    PirValueId he   = w_bin(ctx, PIR_OP_CMP_EQ, th, 0u, ahi, bhi, PIR_INVALID_ID);
    PirValueId lc_v = w_bin(ctx, lo_op, th, 0u, alo, blo, PIR_INVALID_ID);
    PirValueId eq_l = w_bin(ctx, PIR_OP_AND, t8, 0u, pir_op_val(he, t8), pir_op_val(lc_v, t8), PIR_INVALID_ID);
    return w_bin(ctx, PIR_OP_OR, t8, 0u, pir_op_val(hc, t8), pir_op_val(eq_l, t8), PIR_INVALID_ID);
}

static void emit_wide_switch(WideCtx *ctx, PirInst sw_copy, PirInstIdVec *orig_out) {
    PirType th = ctx->thalf;
    PirType t8 = ctx->t8;
    PirOperand vlo, vhi;
    operand_to_pair(ctx->spec, &sw_copy.operands[0], ctx->map, &vlo, &vhi);
    if (sw_copy.switch_case_count == 0u) {
        pir_lower_emit_jmp_target(ctx->fn, ctx->out, sw_copy.targets[0], ctx->ln, ctx->lc);
        return;
    }
    PirBlockId orig_blk = ctx->blk;
    PirBlockId cur_blk  = orig_blk;
    PirInstIdVec *cur_out = orig_out;
    for (uint32_t c = 0u; c < sw_copy.switch_case_count; ++c) {
        const PirSwitchCase *sc = &sw_copy.switch_cases[c];
        PirOperand lo_lo, lo_hi;
        PirOperand lo_op = pir_op_imm_i(sc->lo_lo, sc->lo_neg, sw_copy.ty);
        lo_op.u.imm_int.hi = sc->lo_hi;
        operand_to_pair(ctx->spec, &lo_op, ctx->map, &lo_lo, &lo_hi);

        ctx->blk = cur_blk;
        ctx->out = cur_out;
        PirValueId matched;
        if (!sc->is_range) {
            PirValueId c0 = w_bin(ctx, PIR_OP_CMP_EQ, th, 0u, vlo, lo_lo, PIR_INVALID_ID);
            PirValueId c1 = w_bin(ctx, PIR_OP_CMP_EQ, th, 0u, vhi, lo_hi, PIR_INVALID_ID);
            matched = w_bin(ctx, PIR_OP_AND, t8, 0u, pir_op_val(c0, t8), pir_op_val(c1, t8), PIR_INVALID_ID);
        } else {
            PirOperand hi_lo, hi_hi;
            PirOperand hi_op = pir_op_imm_i(sc->hi_lo, sc->hi_neg, sw_copy.ty);
            hi_op.u.imm_int.hi = sc->hi_hi;
            operand_to_pair(ctx->spec, &hi_op, ctx->map, &hi_lo, &hi_hi);
            PirOpcode gt_hi = sc->is_signed_range ? PIR_OP_CMP_GT_S : PIR_OP_CMP_GT_U;
            PirOpcode lt_hi = sc->is_signed_range ? PIR_OP_CMP_LT_S : PIR_OP_CMP_LT_U;
            PirValueId ge_lo = emit_wide_pair_cmp_ord(ctx, gt_hi, PIR_OP_CMP_GE_U, vlo, vhi, lo_lo, lo_hi);
            PirValueId le_hi = emit_wide_pair_cmp_ord(ctx, lt_hi, PIR_OP_CMP_LE_U, vlo, vhi, hi_lo, hi_hi);
            matched = w_bin(ctx, PIR_OP_AND, t8, 0u, pir_op_val(ge_lo, t8), pir_op_val(le_hi, t8), PIR_INVALID_ID);
        }

        PirBranchTarget f_bt;
        memset(&f_bt, 0, sizeof(f_bt));
        if (c + 1u < sw_copy.switch_case_count) {
            PirBlockId next_b = pir_fn_new_block(ctx->mod, ctx->fn, "sww", ctx->ln);
            cur_out = (cur_blk == orig_blk) ? orig_out : &ctx->fn->blocks.data[cur_blk].insts;
            f_bt.target = next_b;
            pir_lower_emit_br_targets(ctx->mod, ctx->fn, cur_out,
                                      pir_op_val(matched, t8), sc->target, f_bt, ctx->ln, ctx->lc);
            cur_blk = next_b;
            cur_out = &ctx->fn->blocks.data[next_b].insts;
        } else {
            pir_lower_emit_br_targets(ctx->mod, ctx->fn, cur_out,
                                      pir_op_val(matched, t8), sc->target, sw_copy.targets[0],
                                      ctx->ln, ctx->lc);
        }
    }
    ctx->blk = orig_blk;
    ctx->out = orig_out;
}

static bool legalize_wide_func(PirModule *mod, const PirTargetSpec *target,
                               const WideIntSpec *spec, PirFuncId fi,
                               const WideRetSnapshot *fn_snaps, const WideRetSnapshot *sig_snaps,
                               uint32_t orig_funcs, WideHelperCache *hcache, PirDiag *diag) {
    PirFunction *fn = &mod->funcs.data[fi];
    if (!fn->is_defined) return true;

    const WideRetSnapshot *my_snap = &fn_snaps[fi];
    if (!func_uses_wide(mod, spec, fn, my_snap->has_wide, fn_snaps, sig_snaps, orig_funcs)) {
        return true;
    }

    PirType thalf  = pir_type_scalar(spec->half_sc);
    PirType t8     = pir_type_scalar(PIR_SCALAR_I8);
    PirType tptr   = pir_type_scalar(PIR_SCALAR_PTR);
    PirType tvoid  = pir_type_scalar(PIR_SCALAR_VOID);
    PirType idx_ty = pir_type_scalar(pir_ptr_int_scalar(target->ptr_bytes));
    uint32_t def_al = default_half_align(spec, target);

    uint32_t orig_vals = fn->values.len;
    WidePair *map = (WidePair *)malloc(((size_t)orig_vals + 1u) * sizeof(WidePair));
    uint8_t  *val_info  = NULL;
    uint64_t *val_const = NULL;
    if (!map) abort();
    if (spec->kind != WIDE_KIND_I128) {
        val_info  = (uint8_t *)calloc((size_t)orig_vals + 1u, sizeof(uint8_t));
        val_const = (uint64_t *)calloc((size_t)orig_vals + 1u, sizeof(uint64_t));
        if (!val_info || !val_const) abort();
        prescan_narrow_info(spec, fn, orig_vals, val_info, val_const);
    }

    for (uint32_t v = 0u; v < orig_vals; ++v) {
        map[v].lo = PIR_INVALID_ID;
        map[v].hi = PIR_INVALID_ID;
        if (is_wide(spec, fn->values.data[v].type)) {
            PirBlockId db = fn->values.data[v].def_block;
            uint32_t   pi = fn->values.data[v].param_index;
            /* Reuse original value slot as lo, allocate fresh value for hi. */
            fn->values.data[v].type = thalf;
            map[v].lo = v;
            map[v].hi = pir_fn_new_val(mod, fn, spec->hi_pfx, thalf, db, PIR_INVALID_ID, pi);
        }
    }

    /* Expand wide block parameters into (lo, hi) pairs. */
    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        PirValueIdVec nparams = {0};
        for (uint32_t k = 0u; k < fn->blocks.data[b].params.len; ++k) {
            PirValueId pv = fn->blocks.data[b].params.data[k];
            PIR_VEC_PUSH(&nparams, pv);
            if (pv < orig_vals && map[pv].hi != PIR_INVALID_ID) {
                PIR_VEC_PUSH(&nparams, map[pv].hi);
            }
        }
        for (uint32_t k = 0u; k < nparams.len; ++k) {
            fn->values.data[nparams.data[k]].param_index = k;
        }
        PIR_VEC_FREE(&fn->blocks.data[b].params);
        fn->blocks.data[b].params = nparams;
    }

    /* Expand wide function parameters and rewrite wide return (multi-ret or hidden ptr). */
    PirValueId ret_out_val = split_wide_signature(mod, target, spec, fn, map, fn->cc,
                                                  &fn->attrs, &fn->params, &fn->param_count,
                                                  &fn->ret_type, &fn->ret_types, &fn->ret_count,
                                                  &fn->cabi_ret);

    AliasPairVec aliases       = {0};
    PirInstIdVec entry_allocas = {0};

    WideCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.mod           = mod;
    ctx.target        = target;
    ctx.spec          = spec;
    ctx.diag          = diag;
    ctx.hcache        = hcache;
    ctx.fn            = fn;
    ctx.fi            = fi;
    ctx.entry_allocas = &entry_allocas;
    ctx.aliases       = &aliases;
    ctx.map           = map;
    ctx.orig_vals     = orig_vals;
    ctx.val_info      = val_info;
    ctx.val_const     = val_const;
    ctx.thalf         = thalf;
    ctx.t8            = t8;
    ctx.tptr          = tptr;
    ctx.tvoid         = tvoid;
    ctx.idx_ty        = idx_ty;
    ctx.def_al        = def_al;

    bool swap_call_be = target->is_big_endian;
    uint32_t call_out_al = (spec->kind == WIDE_KIND_I128) ? 16u : def_al;
    bool ok = true;

    uint32_t num_blocks = fn->blocks.len;
    for (uint32_t b = 0u; b < num_blocks && ok; ++b) {
        PirInstIdVec new_insts = {0};
        uint32_t old_len = mod->funcs.data[fi].blocks.data[b].insts.len;
        pir_inst_vec_reserve(&new_insts, old_len);
        ctx.blk = b;
        ctx.out = &new_insts;

        for (uint32_t j = 0u; j < old_len && ok; ++j) {
            PirInstId iid = mod->funcs.data[fi].blocks.data[b].insts.data[j];
            PirInst copy  = mod->funcs.data[fi].insts.data[iid];
            ctx.fn = &mod->funcs.data[fi];
            ctx.ln = copy.src_line;
            ctx.lc = copy.loc_idx;

            /* 1. Rewrite ret with wide return value(s): either store to hidden ret_out_val
             *    or expand wide slots in-place for C ABI multi-value return. */
            if (copy.op == PIR_OP_RET && ret_out_val != PIR_INVALID_ID && copy.operand_count == 1u) {
                PirOperand vlo, vhi;
                operand_to_pair(spec, &copy.operands[0], map, &vlo, &vhi);
                emit_pair_store(&ctx, pir_op_val(ret_out_val, tptr), vlo, vhi, def_al, 0u);
                PirInst rt = pir_make_inst(PIR_OP_RET, tvoid, ctx.ln, ctx.lc);
                pir_fn_append_inst(ctx.fn, &new_insts, rt);
                continue;
            }
            if (copy.op == PIR_OP_RET && my_snap->has_wide && my_snap->uses_multiret &&
                copy.operand_count > 0u) {
                PirOperand nops[WIDE_MAX_RET_SLOTS];
                uint32_t nn = 0u;
                for (uint32_t r = 0u; r < copy.operand_count; ++r) {
                    bool slot_wide = (r < my_snap->ret_count && is_wide(spec, my_snap->ret_types[r])) ||
                                     is_wide(spec, copy.operands[r].type);
                    if (slot_wide) {
                        PirOperand vlo, vhi;
                        operand_to_pair(spec, &copy.operands[r], map, &vlo, &vhi);
                        if (nn + 2u <= WIDE_MAX_RET_SLOTS) {
                            nops[nn++] = swap_call_be ? vhi : vlo;
                            nops[nn++] = swap_call_be ? vlo : vhi;
                        }
                    } else if (nn < WIDE_MAX_RET_SLOTS) {
                        nops[nn++] = copy.operands[r];
                    }
                }
                PirInst rt = pir_make_inst(PIR_OP_RET, pir_fn_ret_type(ctx.fn, 0u), ctx.ln, ctx.lc);
                rt.operand_count = nn;
                rt.operands      = pir_alloc_ops(mod, nn);
                memcpy(rt.operands, nops, nn * sizeof(PirOperand));
                pir_fn_append_inst(ctx.fn, &new_insts, rt);
                continue;
            }

            /* 2. Split wide arguments and returns at call / call_indirect sites. */
            if (copy.op == PIR_OP_CALL || copy.op == PIR_OP_CALL_INDIRECT) {
                const WideRetSnapshot *call_snap = NULL;
                bool call_is_var   = false;
                bool call_is_c     = false;
                uint32_t fixed_n   = 0u;
                if (copy.sig_id < mod->sigs.len) {
                    const PirSigDef *sig = &mod->sigs.data[copy.sig_id];
                    call_snap   = &sig_snaps[copy.sig_id];
                    call_is_var = sig->is_variadic;
                    call_is_c   = (sig->cc == PIR_CC_C);
                    fixed_n     = call_snap->orig_params;
                } else if (copy.op == PIR_OP_CALL && copy.operand_count >= 1u &&
                           copy.operands[0].kind == PIR_OPER_SYM &&
                           copy.operands[0].u.sym.is_func &&
                           copy.operands[0].u.sym.id < orig_funcs) {
                    const PirFunction *cal = &mod->funcs.data[copy.operands[0].u.sym.id];
                    call_snap   = &fn_snaps[copy.operands[0].u.sym.id];
                    call_is_var = cal->is_variadic;
                    call_is_c   = (cal->cc == PIR_CC_C);
                    fixed_n     = call_snap->orig_params;
                }
                bool call_ret_wide = (call_snap != NULL && call_snap->has_wide);
                bool call_ret_mret = (call_ret_wide && call_snap->uses_multiret);
                bool call_ret_sret = (call_ret_wide && !call_snap->uses_multiret);
                bool has_wide_arg  = false;
                for (uint32_t k = 1u; k < copy.operand_count; ++k) {
                    if (is_wide(spec, copy.operands[k].type)) { has_wide_arg = true; break; }
                }
                if (call_ret_wide || has_wide_arg) {
                    PirValueId rbuf = PIR_INVALID_ID;
                    if (call_ret_sret) {
                        rbuf = w_alloca(&ctx, spec->cout_pfx, spec->wide_bytes, call_out_al);
                    }
                    PIR_VEC(PirOperand) nargs = {0};
                    PIR_VEC_PUSH(&nargs, copy.operands[0]);
                    if (call_ret_sret) {
                        PIR_VEC_PUSH(&nargs, pir_op_val(rbuf, tptr));
                    }
                    uint32_t in_group_rem = 0u;
                    for (uint32_t k = 1u; k < copy.operand_count; ++k) {
                        if (is_wide(spec, copy.operands[k].type)) {
                            PirOperand lo, hi;
                            operand_to_pair(spec, &copy.operands[k], map, &lo, &hi);
                            PirOperand first  = swap_call_be ? hi : lo;
                            PirOperand second = swap_call_be ? lo : hi;
                            first.call_stack_align  = copy.operands[k].call_stack_align;
                            second.call_stack_align = 0u;
                            first.call_force_stack  = copy.operands[k].call_force_stack;
                            second.call_force_stack = copy.operands[k].call_force_stack;
                            first.has_explicit_type  = copy.operands[k].has_explicit_type;
                            second.has_explicit_type = copy.operands[k].has_explicit_type;
                            apply_split_param_abi(target, spec, call_is_c, &in_group_rem,
                                                  copy.operands[k].call_group_words,
                                                  &first.call_stack_align,
                                                  &first.call_group_words, &second.call_group_words);
                            if (spec->kind != WIDE_KIND_I128 && call_is_var && (k - 1u) >= fixed_n) {
                                first.has_explicit_type  = true;
                                second.has_explicit_type = true;
                                if (spec->kind == WIDE_KIND_I64 &&
                                    (target->arch == PIR_ARCH_RV32 || i64_needs_align8(target->arch)) &&
                                    first.call_stack_align < 8u) {
                                    first.call_stack_align = 8u;
                                }
                            }
                            PIR_VEC_PUSH(&nargs, first);
                            PIR_VEC_PUSH(&nargs, second);
                        } else {
                            if (in_group_rem > 0u) in_group_rem--;
                            PIR_VEC_PUSH(&nargs, copy.operands[k]);
                        }
                    }
                    PirInst *slot = &ctx.fn->insts.data[iid];
                    slot->operand_count = nargs.len;
                    slot->operands      = pir_alloc_ops(mod, nargs.len);
                    memcpy(slot->operands, nargs.data, nargs.len * sizeof(PirOperand));
                    PIR_VEC_FREE(&nargs);
                    if (call_ret_sret) {
                        PirValueId orig_res = copy.results[0];
                        slot->ty            = tvoid;
                        slot->results[0]    = PIR_INVALID_ID;
                        slot->results[1]    = PIR_INVALID_ID;
                        slot->extra_results = NULL;
                        slot->result_count  = 0u;
                        PIR_VEC_PUSH(&new_insts, iid);
                        if (orig_res != PIR_INVALID_ID && orig_res < orig_vals) {
                            emit_pair_load(&ctx, pir_op_val(rbuf, tptr), def_al, 0u,
                                           map[orig_res].lo, map[orig_res].hi);
                        }
                        continue;
                    }
                    if (call_ret_mret) {
                        slot->ty = is_wide(spec, call_snap->ret_types[0]) ? thalf : call_snap->ret_types[0];
                        uint32_t orig_rc = pir_inst_result_count(&copy);
                        if (orig_rc > 0u) {
                            PirValueId new_res[WIDE_MAX_RET_SLOTS];
                            uint32_t new_rc = 0u;
                            for (uint32_t r = 0u; r < orig_rc; ++r) {
                                PirValueId rv = pir_inst_result(&copy, r);
                                bool slot_wide = (r < call_snap->ret_count &&
                                                  is_wide(spec, call_snap->ret_types[r])) ||
                                                 (rv < orig_vals && map[rv].lo != PIR_INVALID_ID);
                                if (slot_wide) {
                                    PirValueId lo_v = (rv < orig_vals && map[rv].lo != PIR_INVALID_ID)
                                                      ? map[rv].lo
                                                      : pir_fn_new_val(mod, ctx.fn, "wcl", thalf, b, iid, 0u);
                                    PirValueId hi_v = (rv < orig_vals && map[rv].hi != PIR_INVALID_ID)
                                                      ? map[rv].hi
                                                      : pir_fn_new_val(mod, ctx.fn, "wch", thalf, b, iid, 0u);
                                    if (new_rc + 2u <= WIDE_MAX_RET_SLOTS) {
                                        new_res[new_rc++] = swap_call_be ? hi_v : lo_v;
                                        new_res[new_rc++] = swap_call_be ? lo_v : hi_v;
                                    }
                                } else if (new_rc < WIDE_MAX_RET_SLOTS) {
                                    new_res[new_rc++] = rv;
                                }
                            }
                            slot->results[0]    = PIR_INVALID_ID;
                            slot->results[1]    = PIR_INVALID_ID;
                            slot->extra_results = NULL;
                            slot->result_count  = 0u;
                            if (new_rc > 2u) {
                                pir_inst_alloc_results(mod, slot, new_rc);
                            }
                            for (uint32_t r = 0u; r < new_rc; ++r) {
                                pir_inst_set_result(slot, r, new_res[r]);
                                if (new_res[r] < ctx.fn->values.len) {
                                    ctx.fn->values.data[new_res[r]].def_block   = b;
                                    ctx.fn->values.data[new_res[r]].def_inst    = iid;
                                    ctx.fn->values.data[new_res[r]].param_index = r;
                                }
                            }
                        }
                        PIR_VEC_PUSH(&new_insts, iid);
                        continue;
                    }
                }
                PIR_VEC_PUSH(&new_insts, iid);
                continue;
            }

            /* 3. Expand branch targets carrying wide arguments (and lower wide switches). */
            if (copy.op == PIR_OP_JMP || copy.op == PIR_OP_BR || copy.op == PIR_OP_SWITCH) {
                PirInst *slot = &ctx.fn->insts.data[iid];
                expand_branch_target(mod, spec, &slot->targets[0], map);
                if (copy.op == PIR_OP_BR) {
                    expand_branch_target(mod, spec, &slot->targets[1], map);
                } else if (copy.op == PIR_OP_SWITCH) {
                    for (uint32_t c = 0u; c < slot->switch_case_count; ++c) {
                        expand_branch_target(mod, spec, &slot->switch_cases[c].target, map);
                    }
                    if (is_wide(spec, copy.ty)) {
                        emit_wide_switch(&ctx, *slot, &new_insts);
                        continue;
                    }
                }
                PIR_VEC_PUSH(&new_insts, iid);
                continue;
            }

            /* 4. Instructions whose operand is wide but result is non-wide. */
            if (copy.op == PIR_OP_PTR_ADD && is_wide(spec, copy.ty)) {
                PirOperand olo, ohi;
                operand_to_pair(spec, &copy.operands[1], map, &olo, &ohi);
                (void)ohi;
                PirOperand idx_op = olo;
                if (target->ptr_bytes < spec->half_bytes) {
                    uint64_t pmask = pir_ptr_int_mask(target->ptr_bytes);
                    if (olo.kind == PIR_OPER_IMM_INT) {
                        uint64_t iv = olo.u.imm_int.is_negative
                                      ? (UINT64_C(0) - olo.u.imm_int.lo) : olo.u.imm_int.lo;
                        idx_op = pir_op_imm_i(iv & pmask, false, idx_ty);
                    } else {
                        PirValueId tv = w_un(&ctx, PIR_OP_TRUNC, idx_ty, olo, PIR_INVALID_ID);
                        idx_op = pir_op_val(tv, idx_ty);
                    }
                }
                PirInst pa = pir_make_inst(PIR_OP_PTR_ADD, idx_ty, ctx.ln, ctx.lc);
                pa.flags = copy.flags; pa.operand_count = 2u; pa.operands = pir_alloc_ops(mod, 2u);
                pa.operands[0] = copy.operands[0];
                pa.operands[1] = idx_op;
                pa.results[0]  = copy.results[0];
                pir_fn_append_inst(ctx.fn, &new_insts, pa);
                continue;
            }
            if (copy.op == PIR_OP_ALLOCA_DYN && copy.operand_count == 1u &&
                is_wide(spec, copy.operands[0].type)) {
                PirOperand slo, shi;
                operand_to_pair(spec, &copy.operands[0], map, &slo, &shi);
                (void)shi;
                PirInst ad = copy;
                ad.operands = pir_alloc_ops(mod, 1u);
                ad.operands[0] = slo;
                pir_fn_append_inst(ctx.fn, &new_insts, ad);
                continue;
            }
            if (copy.op == PIR_OP_INTTOPTR && copy.operand_count == 1u &&
                is_wide(spec, copy.operands[0].type)) {
                PirOperand xlo, xhi;
                operand_to_pair(spec, &copy.operands[0], map, &xlo, &xhi);
                (void)xhi;
                w_un(&ctx, PIR_OP_INTTOPTR, copy.ty, w_ensure_val(&ctx, xlo), copy.results[0]);
                continue;
            }
            if (copy.op == PIR_OP_TRUNC && copy.operand_count == 1u &&
                is_wide(spec, copy.operands[0].type)) {
                PirOperand xlo, xhi;
                operand_to_pair(spec, &copy.operands[0], map, &xlo, &xhi);
                (void)xhi;
                if (copy.ty.u.scalar == spec->half_sc) {
                    w_alias_or_const(&ctx, copy.results[0], xlo, thalf);
                } else {
                    w_un(&ctx, PIR_OP_TRUNC, copy.ty, w_ensure_val(&ctx, xlo), copy.results[0]);
                }
                continue;
            }
            if ((copy.op == PIR_OP_SITOFP || copy.op == PIR_OP_UITOFP) &&
                copy.operand_count == 1u && is_wide(spec, copy.operands[0].type)) {
                if (spec->kind == WIDE_KIND_I128) {
                    emit_i128_to_fp(&ctx, &copy);
                } else if (spec->kind == WIDE_KIND_I64) {
                    emit_i64_to_fp(&ctx, &copy);
                }
                continue;
            }
            if (copy.op == PIR_OP_BITCAST && copy.operand_count == 1u && !is_wide(spec, copy.ty) &&
                (is_wide(spec, copy.operands[0].type) ||
                 (spec->kind == WIDE_KIND_I64 && copy.operands[0].kind == PIR_OPER_IMM_INT &&
                  copy.ty.kind == PIR_TYPE_SCALAR && copy.ty.u.scalar == PIR_SCALAR_F64))) {
                PirOperand vlo, vhi;
                operand_to_pair(spec, &copy.operands[0], map, &vlo, &vhi);
                PirValueId slot = w_alloca(&ctx, "bcw", spec->wide_bytes, spec->wide_bytes);
                emit_pair_store(&ctx, pir_op_val(slot, tptr), vlo, vhi, spec->half_bytes, 0u);
                (void)pir_lower_emit_load(mod, ctx.fn, b, &new_insts, copy.ty, slot,
                                          spec->wide_bytes, 0u, ctx.ln, ctx.lc, copy.results[0]);
                continue;
            }

            if (copy.op == PIR_OP_DBG_VALUE) {
                PirInst *slot = &ctx.fn->insts.data[iid];
                if (slot->operand_count == 1u) {
                    PirOperand *ao = &slot->operands[0];
                    bool dead_wide = (ao->kind == PIR_OPER_VAL && ao->u.val < orig_vals &&
                                      map[ao->u.val].lo != PIR_INVALID_ID) ||
                                     is_wide(spec, ao->type);
                    if (dead_wide) {
                        memset(ao, 0, sizeof(*ao));
                        ao->kind = PIR_OPER_UNDEF;
                        ao->type = thalf;
                    }
                }
                PIR_VEC_PUSH(&new_insts, iid);
                continue;
            }

            if (!is_wide(spec, copy.ty)) {
                PIR_VEC_PUSH(&new_insts, iid);
                continue;
            }

            /* 5. All remaining cases have copy.ty == wide! */
            PirValueId rlo = (copy.results[0] != PIR_INVALID_ID && copy.results[0] < orig_vals)
                             ? map[copy.results[0]].lo : PIR_INVALID_ID;
            PirValueId rhi = (copy.results[0] != PIR_INVALID_ID && copy.results[0] < orig_vals)
                             ? map[copy.results[0]].hi : PIR_INVALID_ID;

            if (copy.op == PIR_OP_CONST) {
                PirOperand clo, chi;
                operand_to_pair(spec, &copy.operands[0], map, &clo, &chi);
                w_un(&ctx, PIR_OP_CONST, thalf, clo, rlo);
                w_un(&ctx, PIR_OP_CONST, thalf, chi, rhi);
            } else if (copy.op == PIR_OP_COPY) {
                PirOperand clo, chi;
                operand_to_pair(spec, &copy.operands[0], map, &clo, &chi);
                w_un(&ctx, clo.kind == PIR_OPER_VAL ? PIR_OP_COPY : PIR_OP_CONST, thalf, clo, rlo);
                w_un(&ctx, chi.kind == PIR_OPER_VAL ? PIR_OP_COPY : PIR_OP_CONST, thalf, chi, rhi);
            } else if (copy.op == PIR_OP_LOAD) {
                emit_pair_load(&ctx, copy.operands[0], clamp_align(copy.align, def_al),
                               copy.flags, rlo, rhi);
            } else if (copy.op == PIR_OP_STORE) {
                PirOperand vlo, vhi;
                operand_to_pair(spec, &copy.operands[0], map, &vlo, &vhi);
                emit_pair_store(&ctx, copy.operands[1], vlo, vhi,
                                clamp_align(copy.align, def_al), copy.flags);
            } else if (copy.op == PIR_OP_ZEXT) {
                PirOperand src = copy.operands[0];
                if (src.type.kind == PIR_TYPE_SCALAR && src.type.u.scalar == spec->half_sc) {
                    w_alias_or_const(&ctx, rlo, src, thalf);
                } else {
                    w_un(&ctx, PIR_OP_ZEXT, thalf, w_ensure_val(&ctx, src), rlo);
                }
                w_un(&ctx, PIR_OP_CONST, thalf, pir_op_imm_i(0u, false, thalf), rhi);
            } else if (copy.op == PIR_OP_SEXT) {
                PirOperand src = copy.operands[0];
                PirOperand lo_op;
                if (src.type.kind == PIR_TYPE_SCALAR && src.type.u.scalar == spec->half_sc) {
                    w_alias_or_const(&ctx, rlo, src, thalf);
                    lo_op = (src.kind == PIR_OPER_VAL) ? src : pir_op_val(rlo, thalf);
                } else {
                    w_un(&ctx, PIR_OP_SEXT, thalf, w_ensure_val(&ctx, src), rlo);
                    lo_op = pir_op_val(rlo, thalf);
                }
                w_bin(&ctx, PIR_OP_SAR, thalf, 0u,
                      lo_op, pir_op_imm_i(spec->half_bits - 1u, false, thalf), rhi);
            } else if (copy.op == PIR_OP_PTRTOINT) {
                w_un(&ctx, PIR_OP_PTRTOINT, thalf, copy.operands[0], rlo);
                w_un(&ctx, PIR_OP_CONST, thalf, pir_op_imm_i(0u, false, thalf), rhi);
            } else if (copy.op == PIR_OP_ADD || copy.op == PIR_OP_SUB ||
                       copy.op == PIR_OP_ADD_CARRY || copy.op == PIR_OP_SUB_BORROW ||
                       copy.op == PIR_OP_ADD_OVF_U || copy.op == PIR_OP_SUB_OVF_U ||
                       copy.op == PIR_OP_ADD_OVF_S || copy.op == PIR_OP_SUB_OVF_S) {
                emit_add_sub_wide(&ctx, &copy, rlo, rhi);
            } else if (copy.op == PIR_OP_MUL ||
                       copy.op == PIR_OP_MUL_OVF_U || copy.op == PIR_OP_MUL_OVF_S) {
                emit_mul_wide_op(&ctx, &copy, rlo, rhi);
            } else if (copy.op == PIR_OP_MUL_WIDE_U || copy.op == PIR_OP_MUL_WIDE_S) {
                emit_mul_wide_split(&ctx, &copy, rlo, rhi);
            } else if (copy.op == PIR_OP_DIV_S || copy.op == PIR_OP_DIV_U ||
                       copy.op == PIR_OP_REM_S || copy.op == PIR_OP_REM_U) {
                if (!emit_div_rem_wide(&ctx, &copy, rlo, rhi)) { ok = false; break; }
            } else if (copy.op == PIR_OP_AND || copy.op == PIR_OP_OR || copy.op == PIR_OP_XOR) {
                PirOperand alo, ahi, blo, bhi;
                operand_to_pair(spec, &copy.operands[0], map, &alo, &ahi);
                operand_to_pair(spec, &copy.operands[1], map, &blo, &bhi);
                w_bin(&ctx, copy.op, thalf, 0u, alo, blo, rlo);
                w_bin(&ctx, copy.op, thalf, 0u, ahi, bhi, rhi);
            } else if (copy.op == PIR_OP_SHL || copy.op == PIR_OP_SHR || copy.op == PIR_OP_SAR) {
                emit_shift_wide(&ctx, &copy, rlo, rhi);
            } else if (copy.op == PIR_OP_ROTL || copy.op == PIR_OP_ROTR) {
                emit_rot_wide(&ctx, &copy, rlo, rhi);
            } else if (copy.op >= PIR_OP_CMP_EQ && copy.op <= PIR_OP_CMP_GE_U) {
                emit_cmp_wide(&ctx, &copy);
            } else if (copy.op == PIR_OP_SELECT) {
                PirOperand tlo, thi, flo, fhi;
                operand_to_pair(spec, &copy.operands[1], map, &tlo, &thi);
                operand_to_pair(spec, &copy.operands[2], map, &flo, &fhi);
                w_sel(&ctx, thalf, copy.operands[0], tlo, flo, rlo);
                w_sel(&ctx, thalf, copy.operands[0], thi, fhi, rhi);
            } else if (copy.op == PIR_OP_BSWAP) {
                PirOperand alo, ahi;
                operand_to_pair(spec, &copy.operands[0], map, &alo, &ahi);
                w_un(&ctx, PIR_OP_BSWAP, thalf, ahi, rlo);
                w_un(&ctx, PIR_OP_BSWAP, thalf, alo, rhi);
            } else if (copy.op == PIR_OP_POPCNT) {
                PirOperand alo, ahi;
                operand_to_pair(spec, &copy.operands[0], map, &alo, &ahi);
                PirValueId p0 = w_un(&ctx, PIR_OP_POPCNT, thalf, alo, PIR_INVALID_ID);
                PirValueId p1 = w_un(&ctx, PIR_OP_POPCNT, thalf, ahi, PIR_INVALID_ID);
                w_bin(&ctx, PIR_OP_ADD, thalf, 0u, pir_op_val(p0, thalf), pir_op_val(p1, thalf), rlo);
                w_un(&ctx, PIR_OP_CONST, thalf, pir_op_imm_i(0u, false, thalf), rhi);
            } else if (copy.op == PIR_OP_CLZ || copy.op == PIR_OP_CTZ) {
                PirOperand alo, ahi;
                operand_to_pair(spec, &copy.operands[0], map, &alo, &ahi);
                PirOperand primary = (copy.op == PIR_OP_CLZ) ? ahi : alo;
                PirOperand second  = (copy.op == PIR_OP_CLZ) ? alo : ahi;
                PirValueId pz  = w_bin(&ctx, PIR_OP_CMP_EQ, thalf, 0u, primary, pir_op_imm_i(0u, false, thalf), PIR_INVALID_ID);
                PirValueId c1  = w_un(&ctx, copy.op, thalf, primary, PIR_INVALID_ID);
                PirValueId c2  = w_un(&ctx, copy.op, thalf, second, PIR_INVALID_ID);
                PirValueId c2p = w_bin(&ctx, PIR_OP_ADD, thalf, 0u, pir_op_val(c2, thalf), pir_op_imm_i(spec->half_bits, false, thalf), PIR_INVALID_ID);
                w_sel(&ctx, thalf, pir_op_val(pz, t8), pir_op_val(c2p, thalf), pir_op_val(c1, thalf), rlo);
                w_un(&ctx, PIR_OP_CONST, thalf, pir_op_imm_i(0u, false, thalf), rhi);
            } else if (copy.op == PIR_OP_BITCAST) {
                if (is_wide(spec, copy.operands[0].type) || copy.operands[0].kind == PIR_OPER_IMM_INT) {
                    PirOperand alo, ahi;
                    operand_to_pair(spec, &copy.operands[0], map, &alo, &ahi);
                    w_alias_or_const(&ctx, rlo, alo, thalf);
                    w_alias_or_const(&ctx, rhi, ahi, thalf);
                } else {
                    PirValueId slot = w_alloca(&ctx, "bcwi", spec->wide_bytes, spec->wide_bytes);
                    PirOperand st_op = copy.operands[0];
                    st_op.has_explicit_type = false;
                    pir_lower_emit_store(mod, ctx.fn, &new_insts, copy.operands[0].type, st_op,
                                         slot, spec->wide_bytes, 0u, ctx.ln, ctx.lc);
                    emit_pair_load(&ctx, pir_op_val(slot, tptr), spec->half_bytes, 0u, rlo, rhi);
                }
            } else if (copy.op == PIR_OP_FPTOSI || copy.op == PIR_OP_FPTOUI) {
                emit_fp_to_wide(&ctx, &copy, rlo, rhi);
            } else if (copy.op == PIR_OP_ATOMIC_LOAD || copy.op == PIR_OP_ATOMIC_STORE ||
                       copy.op == PIR_OP_ATOMIC_RMW  || copy.op == PIR_OP_ATOMIC_CMPXCHG) {
                bool aok = (spec->kind == WIDE_KIND_I128)
                           ? emit_atomic_i128(&ctx, &copy, rlo, rhi)
                           : emit_atomic_pair(&ctx, &copy, rlo, rhi);
                if (!aok) { ok = false; break; }
            } else {
                PIR_VEC_PUSH(&new_insts, iid);
            }
        }

        if (!ok) {
            PIR_VEC_FREE(&new_insts);
            break;
        }
        PIR_VEC_FREE(&mod->funcs.data[fi].blocks.data[b].insts);
        mod->funcs.data[fi].blocks.data[b].insts = new_insts;
    }

    if (ok) {
        fn = &mod->funcs.data[fi];
        pir_fn_prepend_entry_insts(fn, &entry_allocas);
        pir_lower_apply_alias_pairs(fn, aliases.data, aliases.len);
    } else {
        PIR_VEC_FREE(&entry_allocas);
    }
    PIR_VEC_FREE(&aliases);
    free(val_const);
    free(val_info);
    free(map);
    return ok;
}

/* =========================================================================
 * Global Flattening & Module Driver
 * ========================================================================= */

static uint8_t *encode_wide_gitem_bytes(PirModule *mod, const PirTargetSpec *target,
                                        const WideIntSpec *spec, const PirGlobalItem *it) {
    uint32_t hb = spec->half_bytes;
    PirOperand tmp_op = pir_op_imm_i(it->int_lo, it->int_neg, pir_type_scalar(spec->wide_sc));
    tmp_op.u.imm_int.hi = it->int_hi;
    uint64_t lo = 0u, hi = 0u;
    split_wide_imm(spec, &tmp_op, &lo, &hi);
    uint64_t w0 = target->is_big_endian ? hi : lo;
    uint64_t w1 = target->is_big_endian ? lo : hi;
    uint8_t *buf = PIR_ARENA_NEW_ARRAY(&mod->arena, uint8_t, spec->wide_bytes);
    for (uint32_t k = 0u; k < hb; ++k) {
        uint32_t sh = target->is_big_endian ? ((hb - 1u - k) * 8u) : (k * 8u);
        buf[k]      = (uint8_t)((w0 >> sh) & 0xFFu);
        buf[hb + k] = (uint8_t)((w1 >> sh) & 0xFFu);
    }
    return buf;
}

static void flatten_wide_globals(PirModule *mod, const PirTargetSpec *target,
                                 const WideIntSpec *spec) {
    for (uint32_t gi = 0u; gi < mod->globals.len; ++gi) {
        PirGlobal *g = &mod->globals.data[gi];
        if (!g->has_type) {
            if (g->linkage == PIR_LINK_EXTERN) continue;
            for (uint32_t k = 0u; k < g->item_count; ++k) {
                PirGlobalItem *it = &g->items[k];
                if (it->kind == PIR_GITEM_INT && it->item_scalar == spec->wide_sc) {
                    it->bytes       = encode_wide_gitem_bytes(mod, target, spec, it);
                    it->kind        = PIR_GITEM_BYTES;
                    it->item_scalar = PIR_SCALAR_VOID;
                    it->len         = spec->wide_bytes;
                }
            }
            continue;
        }
        if (!is_wide(spec, g->type)) continue;
        uint32_t nat_align = pir_type_layout(mod, target, g->type).align;
        if (g->align < nat_align) g->align = nat_align;
        if (g->align == 0u) g->align = 1u;
        if (g->linkage == PIR_LINK_EXTERN) {
            g->has_type    = true;
            g->type        = pir_type_scalar(PIR_SCALAR_I8);
            g->is_zeroinit = false;
            g->is_braced   = false;
            g->item_count  = 0u;
            g->items       = NULL;
            continue;
        }
        g->has_type = false;
        g->type     = pir_type_scalar(PIR_SCALAR_VOID);
        if (g->is_zeroinit || g->item_count == 0u || g->items[0].kind == PIR_GITEM_ZERO) {
            g->is_zeroinit   = true;
            g->is_braced     = false;
            g->item_count    = 1u;
            g->items         = PIR_ARENA_NEW_ARRAY(&mod->arena, PirGlobalItem, 1u);
            g->items[0].kind = PIR_GITEM_ZERO;
            g->items[0].len  = spec->wide_bytes;
        } else if (g->items[0].kind == PIR_GITEM_INT) {
            uint8_t *buf = encode_wide_gitem_bytes(mod, target, spec, &g->items[0]);
            g->is_braced      = true;
            g->item_count     = 1u;
            g->items          = PIR_ARENA_NEW_ARRAY(&mod->arena, PirGlobalItem, 1u);
            g->items[0].kind  = PIR_GITEM_BYTES;
            g->items[0].bytes = buf;
            g->items[0].len   = spec->wide_bytes;
        }
    }
}

static bool pir_legalize_wide_int(PirModule *mod, const PirTargetSpec *target,
                                  const WideIntSpec *spec, PirDiag *diag) {
    if (spec->min_max_int > 0u &&
        (!target || target->caps.max_int_bits == 0u ||
         target->caps.max_int_bits >= spec->min_max_int)) {
        return true;
    }

    uint32_t orig_funcs = mod->funcs.len;
    uint32_t orig_sigs  = mod->sigs.len;
    WideRetSnapshot *fn_snaps  = (WideRetSnapshot *)calloc((size_t)orig_funcs + 1u, sizeof(WideRetSnapshot));
    WideRetSnapshot *sig_snaps = (WideRetSnapshot *)calloc((size_t)orig_sigs + 1u, sizeof(WideRetSnapshot));
    if (!fn_snaps || !sig_snaps) abort();

    for (uint32_t fi = 0u; fi < orig_funcs; ++fi) {
        const PirFunction *f = &mod->funcs.data[fi];
        uint32_t rc = pir_fn_ret_count(f);
        fn_snaps[fi].ret_count     = rc;
        fn_snaps[fi].orig_params   = f->param_count;
        fn_snaps[fi].uses_multiret = wide_ret_uses_multiret(target, spec, f->cc, rc);
        for (uint32_t r = 0u; r < rc && r < WIDE_MAX_RET_SLOTS; ++r) {
            PirType rt = pir_fn_ret_type(f, r);
            fn_snaps[fi].ret_types[r] = rt;
            if (is_wide(spec, rt)) fn_snaps[fi].has_wide = true;
        }
    }
    for (uint32_t si = 0u; si < orig_sigs; ++si) {
        const PirSigDef *s = &mod->sigs.data[si];
        uint32_t rc = pir_sig_ret_count(s);
        sig_snaps[si].ret_count     = rc;
        sig_snaps[si].orig_params   = s->param_count;
        sig_snaps[si].uses_multiret = wide_ret_uses_multiret(target, spec, s->cc, rc);
        for (uint32_t r = 0u; r < rc && r < WIDE_MAX_RET_SLOTS; ++r) {
            PirType rt = pir_sig_ret_type(s, r);
            sig_snaps[si].ret_types[r] = rt;
            if (is_wide(spec, rt)) sig_snaps[si].has_wide = true;
        }
    }

    WideHelperCache hcache;
    memset(&hcache, 0, sizeof(hcache));
    bool ok = true;
    for (uint32_t fi = 0u; fi < orig_funcs; ++fi) {
        if (mod->funcs.data[fi].is_defined && mod->funcs.data[fi].naked_asm == NULL) {
            if (!legalize_wide_func(mod, target, spec, fi, fn_snaps, sig_snaps, orig_funcs, &hcache, diag)) {
                ok = false;
            }
        } else {
            PirFunction *f = &mod->funcs.data[fi];
            (void)split_wide_signature(mod, target, spec, NULL, NULL, f->cc,
                                       &f->attrs, &f->params, &f->param_count,
                                       &f->ret_type, &f->ret_types, &f->ret_count,
                                       &f->cabi_ret);
        }
    }
    if (!ok) {
        free(fn_snaps);
        free(sig_snaps);
        return false;
    }

    for (uint32_t si = 0u; si < orig_sigs; ++si) {
        PirSigDef *s = &mod->sigs.data[si];
        (void)split_wide_signature(mod, target, spec, NULL, NULL, s->cc,
                                   &s->attrs, &s->params, &s->param_count,
                                   &s->ret_type, &s->ret_types, &s->ret_count,
                                   &s->cabi_ret);
    }

    flatten_wide_globals(mod, target, spec);

    free(fn_snaps);
    free(sig_snaps);
    return true;
}

/* =========================================================================
 * Public Entry Points (declared in src/lower/lower.h)
 * ========================================================================= */

bool pir_legalize_i128(PirModule *mod, const PirTargetSpec *target, PirDiag *diag) {
    return pir_legalize_wide_int(mod, target, &SPEC_I128, diag);
}

bool pir_legalize_i64(PirModule *mod, const PirTargetSpec *target, PirDiag *diag) {
    return pir_legalize_wide_int(mod, target, &SPEC_I64, diag);
}

bool pir_legalize_i32(PirModule *mod, const PirTargetSpec *target, PirDiag *diag) {
    return pir_legalize_wide_int(mod, target, &SPEC_I32, diag);
}

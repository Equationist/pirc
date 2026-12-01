/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "opt/opt.h"

#include <stdlib.h>
#include <string.h>

#include "analysis/cfg.h"
#include "analysis/dom.h"
#include "lower/lower.h"

typedef struct {
    bool       is_int;
    bool       is_float;
    uint64_t   bits;
    uint64_t   fbits;
} ConstVal;

typedef struct {
    PirOpcode  op;
    PirType    ty;
    uint32_t   flags;
    uint64_t   imm_u64;
    uint32_t   op_count;
    PirOperand ops[3];
    PirValueId val_id;
    uint32_t   hash;
    uint32_t   prev;
} GvnEntry;

typedef PIR_VEC(GvnEntry) GvnEntryVec;

typedef struct {
    PirModule           *mod;
    PirFunction         *fn;
    const PirTargetSpec *target;
    const PirDom        *dom;
    PirValueId          *alias;
    ConstVal            *consts;
    uint32_t             nvals;
    GvnEntryVec          table;
    uint32_t            *buckets;
    uint32_t             bucket_cap;
} GvnCtx;

static uint32_t gvn_mix(uint32_t h, uint64_t v) {
    h ^= (uint32_t)v;
    h *= 0x85ebca6bu;
    h ^= (uint32_t)(v >> 32u);
    h *= 0xc2b2ae35u;
    return h ^ (h >> 16u);
}

static uint32_t gvn_hash_inst(const PirInst *ins, const PirOperand *canon) {
    uint32_t h = 2166136261u;
    h = gvn_mix(h, (uint64_t)ins->op);
    h = gvn_mix(h, (uint64_t)ins->ty.kind);
    h = gvn_mix(h, (uint64_t)ins->ty.u.agg_id);
    h = gvn_mix(h, (uint64_t)ins->flags);
    h = gvn_mix(h, ins->imm_u64);
    h = gvn_mix(h, (uint64_t)ins->operand_count);
    for (uint32_t k = 0u; k < ins->operand_count; ++k) {
        const PirOperand *op = &canon[k];
        h = gvn_mix(h, (uint64_t)op->kind);
        switch (op->kind) {
            case PIR_OPER_VAL:
                h = gvn_mix(h, (uint64_t)op->u.val);
                break;
            case PIR_OPER_IMM_INT:
                h = gvn_mix(h, op->u.imm_int.lo);
                h = gvn_mix(h, op->u.imm_int.hi ^ (uint64_t)op->u.imm_int.is_negative);
                h = gvn_mix(h, (uint64_t)op->type.u.scalar);
                break;
            case PIR_OPER_IMM_FLOAT:
                h = gvn_mix(h, op->u.imm_float.bits);
                h = gvn_mix(h, (uint64_t)op->type.u.scalar);
                break;
            case PIR_OPER_SYM:
                h = gvn_mix(h, (uint64_t)op->u.sym.offset);
                if (op->u.sym.name) {
                    for (const unsigned char *s = (const unsigned char *)op->u.sym.name; *s; ++s) {
                        h = (h ^ (uint32_t)*s) * 16777619u;
                    }
                }
                break;
            case PIR_OPER_INVOKE_RET:
            case PIR_OPER_INVOKE_EXN:
                break;
            case PIR_OPER_UNDEF:
                h = gvn_mix(h, (uint64_t)op->type.kind);
                h = gvn_mix(h, (uint64_t)op->type.u.scalar);
                break;
        }
    }
    return h;
}

static void gvn_rehash(GvnCtx *ctx, uint32_t new_cap) {
    uint32_t *nb = (uint32_t *)malloc(new_cap * sizeof(uint32_t));
    if (!nb) abort();
    for (uint32_t i = 0u; i < new_cap; ++i) nb[i] = PIR_INVALID_ID;
    uint32_t mask = new_cap - 1u;
    for (uint32_t i = 0u; i < ctx->table.len; ++i) {
        uint32_t bi = ctx->table.data[i].hash & mask;
        ctx->table.data[i].prev = nb[bi];
        nb[bi] = i;
    }
    free(ctx->buckets);
    ctx->buckets    = nb;
    ctx->bucket_cap = new_cap;
}

static PirValueId resolve_alias(GvnCtx *ctx, PirValueId v) {
    return pir_val_alias_resolve(ctx->alias, ctx->nvals, v);
}

static void resolve_ops(GvnCtx *ctx, PirOperand *ops, uint32_t n) {
    pir_ops_resolve_alias(ctx->alias, ctx->nvals, ops, n);
}

static uint32_t scalar_int_bits(PirType ty) {
    if (ty.kind != PIR_TYPE_SCALAR || !pir_scalar_is_int(ty.u.scalar)) return 0u;
    uint32_t b = pir_scalar_bits(ty.u.scalar, 8u);
    return (b <= 64u) ? b : 0u;
}

static uint64_t mask_bits(uint32_t bits) {
    return (bits >= 64u) ? UINT64_MAX : ((1ULL << bits) - 1ULL);
}

static int64_t sext_bits(uint64_t v, uint32_t bits) {
    if (bits >= 64u) return (int64_t)v;
    uint64_t sign = 1ULL << (bits - 1u);
    v &= mask_bits(bits);
    if (v & sign) v |= ~mask_bits(bits);
    return (int64_t)v;
}

static bool get_int_const(const GvnCtx *ctx, PirOperand op, uint32_t bits, uint64_t *out) {
    uint64_t raw = 0u;
    if (op.kind == PIR_OPER_IMM_INT) {
        raw = op.u.imm_int.is_negative ? (0u - op.u.imm_int.lo) : op.u.imm_int.lo;
    } else if (op.kind == PIR_OPER_VAL && op.u.val < ctx->nvals && ctx->consts[op.u.val].is_int) {
        raw = ctx->consts[op.u.val].bits;
    } else {
        return false;
    }
    *out = raw & mask_bits(bits);
    return true;
}

static bool is_commutative(const PirInst *ins) {
    PirOpcode op = ins->op;
    if (op == PIR_OP_FADD || op == PIR_OP_FMUL) {
        /* IEEE-754 NaN payload propagation is order-dependent unless [fast] is set. */
        return (ins->flags & PIR_FLAG_FAST) != 0u;
    }
    return op == PIR_OP_ADD || op == PIR_OP_MUL || op == PIR_OP_AND || op == PIR_OP_OR ||
           op == PIR_OP_XOR ||
           op == PIR_OP_CMP_EQ || op == PIR_OP_CMP_NE ||
           op == PIR_OP_FCMP_OEQ || op == PIR_OP_FCMP_ONE ||
           op == PIR_OP_FCMP_UEQ || op == PIR_OP_FCMP_UNE;
}

static bool op_less(PirOperand a, PirOperand b) {
    if (a.kind != b.kind) return (int)a.kind < (int)b.kind;
    switch (a.kind) {
        case PIR_OPER_VAL:       return a.u.val < b.u.val;
        case PIR_OPER_IMM_INT:
            if (a.u.imm_int.is_negative != b.u.imm_int.is_negative) {
                return a.u.imm_int.is_negative < b.u.imm_int.is_negative;
            }
            if (a.u.imm_int.hi != b.u.imm_int.hi) return a.u.imm_int.hi < b.u.imm_int.hi;
            if (a.u.imm_int.lo != b.u.imm_int.lo) return a.u.imm_int.lo < b.u.imm_int.lo;
            return (int)a.type.u.scalar < (int)b.type.u.scalar;
        case PIR_OPER_IMM_FLOAT:
            if (a.u.imm_float.bits != b.u.imm_float.bits) {
                return a.u.imm_float.bits < b.u.imm_float.bits;
            }
            return (int)a.type.u.scalar < (int)b.type.u.scalar;
        case PIR_OPER_SYM:
            if (a.u.sym.offset != b.u.sym.offset) return a.u.sym.offset < b.u.sym.offset;
            return (a.u.sym.name && b.u.sym.name) ? (strcmp(a.u.sym.name, b.u.sym.name) < 0) : false;
        case PIR_OPER_INVOKE_RET:
        case PIR_OPER_INVOKE_EXN: return false;
        case PIR_OPER_UNDEF:
            if (a.type.kind != b.type.kind) return (int)a.type.kind < (int)b.type.kind;
            return (int)a.type.u.scalar < (int)b.type.u.scalar;
    }
    return false;
}

static bool is_gvn_eligible(const PirModule *mod, const PirFunction *fn, const PirInst *ins) {
    if (ins->results[0] == PIR_INVALID_ID || ins->results[1] != PIR_INVALID_ID) return false;
    if (ins->operand_count > 3u) return false;
    if ((ins->flags & (PIR_FLAG_UNSAFE_S | PIR_FLAG_UNSAFE_U)) != 0u) {
        return false;
    }
    if ((ins->flags & PIR_FLAG_INBOUNDS) != 0u && ins->op != PIR_OP_PTR_ADD) {
        return false;
    }
    if (ins->op == PIR_OP_INTTOPTR || ins->op == PIR_OP_SHUFFLE) return false;
    if (ins->op == PIR_OP_BITCAST &&
        ins->ty.kind == PIR_TYPE_SCALAR && ins->ty.u.scalar == PIR_SCALAR_PTR &&
        (ins->operand_count < 1u ||
         !(ins->operands[0].type.kind == PIR_TYPE_SCALAR &&
           ins->operands[0].type.u.scalar == PIR_SCALAR_PTR))) {
        return false;
    }
    /* Dominated CSE of ptr_add [inbounds] does not speculate (the dominating
     * ptr_add already executed) and enables DSE load-load forwarding on struct fields. */
    if (ins->op == PIR_OP_PTR_ADD && (ins->flags & PIR_FLAG_INBOUNDS) != 0u) {
        return true;
    }
    uint32_t eff = pir_inst_effects(mod, fn, ins);
    if ((eff & PIR_EFF_PURE_HOISTABLE) != 0u) return true;
    /* Dominated CSE of `select` does not speculate, so it needs only clean flags. */
    return ins->op == PIR_OP_SELECT &&
           (eff & (PIR_EFF_MAY_TRAP | PIR_EFF_HAS_UB_FLAG)) == 0u &&
           (ins->flags & PIR_FLAG_VOLATILE) == 0u;
}

static PirOperand make_float_imm(uint64_t bits, PirType ty) {
    PirOperand op;
    memset(&op, 0, sizeof(op));
    op.kind = PIR_OPER_IMM_FLOAT;
    op.type = ty;
    op.u.imm_float.bits = bits;
    if (ty.kind == PIR_TYPE_SCALAR && ty.u.scalar == PIR_SCALAR_F32) {
        uint32_t b32 = (uint32_t)(bits & 0xFFFFFFFFu);
        float f = 0.0f;
        memcpy(&f, &b32, sizeof(f));
        op.u.imm_float.raw_val      = (double)f;
        op.u.imm_float.f32_bits     = b32;
        op.u.imm_float.has_f32_bits = true;
    } else {
        double d = 0.0;
        memcpy(&d, &bits, sizeof(d));
        op.u.imm_float.raw_val = d;
    }
    return op;
}

static bool get_float_const(const GvnCtx *ctx, PirOperand op, PirScalarType sk, uint64_t *out) {
    if (op.kind == PIR_OPER_IMM_FLOAT) {
        if (sk == PIR_SCALAR_F32) {
            *out = op.u.imm_float.has_f32_bits ? (uint64_t)op.u.imm_float.f32_bits
                                               : (op.u.imm_float.bits & 0xFFFFFFFFu);
            return true;
        }
        if (sk == PIR_SCALAR_F64) {
            *out = op.u.imm_float.bits;
            return true;
        }
    }
    if (op.kind == PIR_OPER_VAL && op.u.val < ctx->nvals && ctx->consts[op.u.val].is_float) {
        *out = (sk == PIR_SCALAR_F32) ? (ctx->consts[op.u.val].fbits & 0xFFFFFFFFu)
                                      : ctx->consts[op.u.val].fbits;
        return true;
    }
    return false;
}

static void rewrite_to_const_float(GvnCtx *ctx, PirInst *ins, uint64_t fbits, PirType ty) {
    ins->op            = PIR_OP_CONST;
    ins->ty            = ty;
    ins->flags         = PIR_FLAG_NONE;
    ins->operands      = pir_alloc_ops(ctx->mod, 1u);
    ins->operands[0]   = make_float_imm(fbits, ty);
    ins->operand_count = 1u;
    if (ins->results[0] < ctx->nvals) {
        ctx->consts[ins->results[0]].is_float = true;
        ctx->consts[ins->results[0]].fbits    = fbits;
    }
}

static void rewrite_to_const_int(GvnCtx *ctx, PirInst *ins, uint64_t val, PirType ty) {
    ins->op            = PIR_OP_CONST;
    ins->ty            = ty;
    ins->flags         = PIR_FLAG_NONE;
    ins->operands      = pir_alloc_ops(ctx->mod, 1u);
    ins->operands[0]   = pir_op_imm_i(val, false, ty);
    ins->operand_count = 1u;
    if (ins->results[0] < ctx->nvals) {
        ctx->consts[ins->results[0]].is_int = true;
        ctx->consts[ins->results[0]].bits   = val;
    }
}

static bool has_ovf_flag(uint32_t f) {
    return (f & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U | PIR_FLAG_UNSAFE_S | PIR_FLAG_UNSAFE_U)) != 0u;
}

static bool try_fold_const_int_op(GvnCtx *ctx, PirInst *ins) {
    uint32_t bits = scalar_int_bits(ins->ty);
    if (bits == 0u) return false;
    uint64_t mask = mask_bits(bits);

    /* Unary integer casts on constants (zext/sext/trunc) */
    if (ins->operand_count == 1u &&
        (ins->op == PIR_OP_ZEXT || ins->op == PIR_OP_SEXT || ins->op == PIR_OP_TRUNC)) {
        uint32_t sbits = scalar_int_bits(ins->operands[0].type);
        uint64_t a = 0u;
        if (sbits > 0u && get_int_const(ctx, ins->operands[0], sbits, &a)) {
            uint64_t r = 0u;
            if (ins->op == PIR_OP_SEXT) {
                r = (uint64_t)sext_bits(a, sbits) & mask;
            } else {
                r = a & mask;
            }
            rewrite_to_const_int(ctx, ins, r, ins->ty);
            return true;
        }
        return false;
    }

    /* Binary scalar int ops */
    if (ins->operand_count == 2u) {
        uint64_t a = 0u, b = 0u;
        if (!get_int_const(ctx, ins->operands[0], bits, &a) ||
            !get_int_const(ctx, ins->operands[1], bits, &b)) {
            return false;
        }
        int64_t sa = sext_bits(a, bits);
        int64_t sb = sext_bits(b, bits);
        int64_t smin = (bits == 64u) ? INT64_MIN : -(1LL << (bits - 1u));
        int64_t smax = (bits == 64u) ? INT64_MAX : ((1LL << (bits - 1u)) - 1LL);

        if (ins->op == PIR_OP_ADD) {
            if (ins->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_UNSAFE_S)) {
                if ((sb > 0 && sa > smax - sb) || (sb < 0 && sa < smin - sb)) return false;
            }
            if (ins->flags & (PIR_FLAG_TRAP_U | PIR_FLAG_UNSAFE_U)) {
                if (a > mask - b) return false;
            }
            rewrite_to_const_int(ctx, ins, (a + b) & mask, ins->ty);
            return true;
        }
        if (ins->op == PIR_OP_SUB) {
            if (ins->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_UNSAFE_S)) {
                if ((sb < 0 && sa > smax + sb) || (sb > 0 && sa < smin + sb)) return false;
            }
            if (ins->flags & (PIR_FLAG_TRAP_U | PIR_FLAG_UNSAFE_U)) {
                if (a < b) return false;
            }
            rewrite_to_const_int(ctx, ins, (a - b) & mask, ins->ty);
            return true;
        }
        if (ins->op == PIR_OP_MUL) {
            if (has_ovf_flag(ins->flags)) {
                /* Conservative: only fold when no overflow (simple safe check via 64-bit for <64). */
                if (bits >= 64u && a != 0u && b != 0u) return false;
                if (ins->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_UNSAFE_S)) {
                    int64_t p = sa * sb;
                    if (p < smin || p > smax) return false;
                }
                if (ins->flags & (PIR_FLAG_TRAP_U | PIR_FLAG_UNSAFE_U)) {
                    if (a * b > mask) return false;
                }
            }
            rewrite_to_const_int(ctx, ins, (a * b) & mask, ins->ty);
            return true;
        }
        if (ins->op == PIR_OP_DIV_S || ins->op == PIR_OP_REM_S) {
            if (sb == 0 || (sa == smin && sb == -1)) return false; /* Preserve trap/UB */
            uint64_t r = (ins->op == PIR_OP_DIV_S) ? (uint64_t)(sa / sb) : (uint64_t)(sa % sb);
            rewrite_to_const_int(ctx, ins, r & mask, ins->ty);
            return true;
        }
        if (ins->op == PIR_OP_DIV_U || ins->op == PIR_OP_REM_U) {
            if (b == 0u) return false;
            uint64_t r = (ins->op == PIR_OP_DIV_U) ? (a / b) : (a % b);
            rewrite_to_const_int(ctx, ins, r & mask, ins->ty);
            return true;
        }
        if (ins->op == PIR_OP_AND) { rewrite_to_const_int(ctx, ins, (a & b) & mask, ins->ty); return true; }
        if (ins->op == PIR_OP_OR)  { rewrite_to_const_int(ctx, ins, (a | b) & mask, ins->ty); return true; }
        if (ins->op == PIR_OP_XOR) { rewrite_to_const_int(ctx, ins, (a ^ b) & mask, ins->ty); return true; }
        if (ins->op == PIR_OP_SHL || ins->op == PIR_OP_SHR || ins->op == PIR_OP_SAR) {
            if ((ins->flags & (PIR_FLAG_TRAP | PIR_FLAG_UNSAFE)) && b >= (uint64_t)bits) return false;
            uint32_t sh = (uint32_t)(b & (uint64_t)(bits - 1u));
            uint64_t r = 0u;
            if (ins->op == PIR_OP_SHL) {
                r = (a << sh) & mask;
            } else if (ins->op == PIR_OP_SHR) {
                r = (a & mask) >> sh;
            } else {
                r = (sa < 0) ? ((~((~a & mask) >> sh)) & mask) : ((a & mask) >> sh);
            }
            rewrite_to_const_int(ctx, ins, r, ins->ty);
            return true;
        }
        /* Integer comparisons produce i8 */
        PirType i8 = pir_type_scalar(PIR_SCALAR_I8);
        if (ins->op == PIR_OP_CMP_EQ)   { rewrite_to_const_int(ctx, ins, (a == b) ? 1u : 0u, i8); return true; }
        if (ins->op == PIR_OP_CMP_NE)   { rewrite_to_const_int(ctx, ins, (a != b) ? 1u : 0u, i8); return true; }
        if (ins->op == PIR_OP_CMP_LT_S) { rewrite_to_const_int(ctx, ins, (sa < sb) ? 1u : 0u, i8); return true; }
        if (ins->op == PIR_OP_CMP_LT_U) { rewrite_to_const_int(ctx, ins, (a < b) ? 1u : 0u, i8); return true; }
        if (ins->op == PIR_OP_CMP_LE_S) { rewrite_to_const_int(ctx, ins, (sa <= sb) ? 1u : 0u, i8); return true; }
        if (ins->op == PIR_OP_CMP_LE_U) { rewrite_to_const_int(ctx, ins, (a <= b) ? 1u : 0u, i8); return true; }
        if (ins->op == PIR_OP_CMP_GT_S) { rewrite_to_const_int(ctx, ins, (sa > sb) ? 1u : 0u, i8); return true; }
        if (ins->op == PIR_OP_CMP_GT_U) { rewrite_to_const_int(ctx, ins, (a > b) ? 1u : 0u, i8); return true; }
        if (ins->op == PIR_OP_CMP_GE_S) { rewrite_to_const_int(ctx, ins, (sa >= sb) ? 1u : 0u, i8); return true; }
        if (ins->op == PIR_OP_CMP_GE_U) { rewrite_to_const_int(ctx, ins, (a >= b) ? 1u : 0u, i8); return true; }
    }
    return false;
}

static bool is_bool_producing_op(PirOpcode op) {
    return (op >= PIR_OP_CMP_EQ && op <= PIR_OP_CMP_GE_U) ||
           (op >= PIR_OP_FCMP_OEQ && op <= PIR_OP_FCMP_UGE);
}

static bool invert_int_cmp(PirOpcode op, PirOpcode *out) {
    if (op == PIR_OP_CMP_EQ)   { *out = PIR_OP_CMP_NE;   return true; }
    if (op == PIR_OP_CMP_NE)   { *out = PIR_OP_CMP_EQ;   return true; }
    if (op == PIR_OP_CMP_LT_S) { *out = PIR_OP_CMP_GE_S; return true; }
    if (op == PIR_OP_CMP_LE_S) { *out = PIR_OP_CMP_GT_S; return true; }
    if (op == PIR_OP_CMP_GT_S) { *out = PIR_OP_CMP_LE_S; return true; }
    if (op == PIR_OP_CMP_GE_S) { *out = PIR_OP_CMP_LT_S; return true; }
    if (op == PIR_OP_CMP_LT_U) { *out = PIR_OP_CMP_GE_U; return true; }
    if (op == PIR_OP_CMP_LE_U) { *out = PIR_OP_CMP_GT_U; return true; }
    if (op == PIR_OP_CMP_GT_U) { *out = PIR_OP_CMP_LE_U; return true; }
    if (op == PIR_OP_CMP_GE_U) { *out = PIR_OP_CMP_LT_U; return true; }
    return false;
}

static bool swap_int_cmp(PirOpcode op, PirOpcode *out) {
    if (op == PIR_OP_CMP_EQ)   { *out = PIR_OP_CMP_EQ;   return true; }
    if (op == PIR_OP_CMP_NE)   { *out = PIR_OP_CMP_NE;   return true; }
    if (op == PIR_OP_CMP_LT_S) { *out = PIR_OP_CMP_GT_S; return true; }
    if (op == PIR_OP_CMP_LE_S) { *out = PIR_OP_CMP_GE_S; return true; }
    if (op == PIR_OP_CMP_GT_S) { *out = PIR_OP_CMP_LT_S; return true; }
    if (op == PIR_OP_CMP_GE_S) { *out = PIR_OP_CMP_LE_S; return true; }
    if (op == PIR_OP_CMP_LT_U) { *out = PIR_OP_CMP_GT_U; return true; }
    if (op == PIR_OP_CMP_LE_U) { *out = PIR_OP_CMP_GE_U; return true; }
    if (op == PIR_OP_CMP_GT_U) { *out = PIR_OP_CMP_LT_U; return true; }
    if (op == PIR_OP_CMP_GE_U) { *out = PIR_OP_CMP_LE_U; return true; }
    return false;
}

static PirOperand make_canon_imm(uint64_t v, uint32_t bits, PirType ty) {
    uint64_t mask = mask_bits(bits);
    uint64_t m = v & mask;
    return pir_op_imm_i(m, false, ty);
}

static bool gvn_t2_is_mod_imm(uint32_t v) {
    if (v <= 0xFFu) return true;
    if ((v & 0xFF00FF00u) == 0u && (v & 0xFFu) == ((v >> 16u) & 0xFFu)) return true;
    if ((v & 0x00FF00FFu) == 0u && ((v >> 8u) & 0xFFu) == ((v >> 24u) & 0xFFu)) return true;
    uint32_t b = v & 0xFFu;
    if (v == (b | (b << 8u) | (b << 16u) | (b << 24u))) return true;
    uint32_t clz = 0u;
    for (uint32_t bit = 31u; bit > 0u; --bit) {
        if ((v & (UINT32_C(1) << bit)) != 0u) break;
        clz++;
    }
    return clz <= 23u && (v & ~(UINT32_C(0xFF000000) >> clz)) == 0u;
}

static bool gvn_arm32_is_imm12(uint32_t v) {
    for (uint32_t rot = 0u; rot < 32u; rot += 2u) {
        uint32_t r = (rot == 0u) ? v : ((v << rot) | (v >> (32u - rot)));
        if (r <= 0xFFu) return true;
    }
    return false;
}

static bool fits_target_imm_for_op(const PirTargetSpec *target, PirOpcode op,
                                   uint64_t val, uint32_t bits) {
    uint64_t m = val & mask_bits(bits);
    if (target && target->arch == PIR_ARCH_X86_64) {
        if (op == PIR_OP_SHL || op == PIR_OP_SHR || op == PIR_OP_SAR) {
            return m < (uint64_t)bits;
        }
        if (op == PIR_OP_ADD || op == PIR_OP_SUB || op == PIR_OP_MUL ||
            op == PIR_OP_AND || op == PIR_OP_OR  || op == PIR_OP_XOR ||
            (op >= PIR_OP_CMP_EQ && op <= PIR_OP_CMP_GE_U)) {
            if (bits <= 32u) return true;
            int64_t sv = (int64_t)m;
            return sv >= INT32_MIN && sv <= INT32_MAX;
        }
        return false;
    }
    if (target && (target->arch == PIR_ARCH_RV32 || target->arch == PIR_ARCH_RV64 ||
                   target->arch == PIR_ARCH_LOONGARCH64)) {
        if (op == PIR_OP_SHL || op == PIR_OP_SHR || op == PIR_OP_SAR) {
            return m < (uint64_t)bits;
        }
        if (op == PIR_OP_ADD || op == PIR_OP_ADD_OVF_S || op == PIR_OP_ADD_OVF_U) {
            int64_t sv = sext_bits(m, bits);
            return sv >= -2048 && sv <= 2047;
        }
        if (op == PIR_OP_SUB || op == PIR_OP_SUB_OVF_S || op == PIR_OP_SUB_OVF_U) {
            int64_t sv = sext_bits(m, bits);
            return sv >= -2047 && sv <= 2048;
        }
        if (op == PIR_OP_AND || op == PIR_OP_OR || op == PIR_OP_XOR) {
            if (target->arch == PIR_ARCH_LOONGARCH64) {
                return m <= 4095u;
            }
            if (bits < 32u) return m <= 2047u;
            int64_t sv = sext_bits(m, bits);
            return sv >= -2048 && sv <= 2047;
        }
        if (op >= PIR_OP_CMP_EQ && op <= PIR_OP_CMP_GE_U) {
            /* Fold 0 so both cmp+br (x0/$zero) and standalone cmp (seqz/snez) need zero li,
             * while leaving nonzero loop bounds as PIR_OP_CONST so LICM hoists them! */
            return m == 0u;
        }
        return false;
    }
    if (target && target->arch == PIR_ARCH_THUMB2) {
        uint32_t v = (uint32_t)m;
        if (op == PIR_OP_SHL || op == PIR_OP_SHR || op == PIR_OP_SAR) {
            return m < (uint64_t)bits;
        }
        if (op == PIR_OP_ADD || op == PIR_OP_SUB ||
            op == PIR_OP_ADD_OVF_S || op == PIR_OP_ADD_OVF_U ||
            op == PIR_OP_SUB_OVF_S || op == PIR_OP_SUB_OVF_U) {
            return m <= 4095u || gvn_t2_is_mod_imm(v);
        }
        if (op >= PIR_OP_CMP_EQ && op <= PIR_OP_CMP_GE_U) {
            return gvn_t2_is_mod_imm(v) || (bits == 32u && gvn_t2_is_mod_imm(0u - v));
        }
        if (op == PIR_OP_AND) {
            return gvn_t2_is_mod_imm(v) || gvn_t2_is_mod_imm(~v) ||
                   v == 0xFFFFu || (v > 0u && (v & (v + 1u)) == 0u);
        }
        if (op == PIR_OP_OR) {
            return gvn_t2_is_mod_imm(v) || gvn_t2_is_mod_imm(~v);
        }
        if (op == PIR_OP_XOR) {
            return gvn_t2_is_mod_imm(v) || (bits == 32u && v == 0xFFFFFFFFu);
        }
        return false;
    }
    if (target && target->arch == PIR_ARCH_ARM32) {
        uint32_t v = (uint32_t)m;
        if (op == PIR_OP_SHL || op == PIR_OP_SHR || op == PIR_OP_SAR) {
            return m < (uint64_t)bits;
        }
        if (op == PIR_OP_ADD || op == PIR_OP_SUB ||
            op == PIR_OP_ADD_OVF_S || op == PIR_OP_ADD_OVF_U ||
            op == PIR_OP_SUB_OVF_S || op == PIR_OP_SUB_OVF_U ||
            (op >= PIR_OP_CMP_EQ && op <= PIR_OP_CMP_GE_U)) {
            return gvn_arm32_is_imm12(v) || (bits == 32u && gvn_arm32_is_imm12(0u - v));
        }
        if (op == PIR_OP_AND || op == PIR_OP_OR) {
            return gvn_arm32_is_imm12(v) || gvn_arm32_is_imm12(~v);
        }
        if (op == PIR_OP_XOR) {
            return gvn_arm32_is_imm12(v) || (bits == 32u && v == 0xFFFFFFFFu);
        }
        return false;
    }
    if (target && target->arch == PIR_ARCH_THUMB1) {
        if (op == PIR_OP_SHL || op == PIR_OP_SHR || op == PIR_OP_SAR) {
            return m < (uint64_t)bits;
        }
        if (op == PIR_OP_ADD || op == PIR_OP_SUB ||
            op == PIR_OP_ADD_OVF_S || op == PIR_OP_ADD_OVF_U ||
            op == PIR_OP_SUB_OVF_S || op == PIR_OP_SUB_OVF_U ||
            (op >= PIR_OP_CMP_EQ && op <= PIR_OP_CMP_GE_U)) {
            return m <= 255u;
        }
        if (op == PIR_OP_AND) return m == 0xFFu || m == 0xFFFFu;
        if (op == PIR_OP_XOR) return bits == 32u && (uint32_t)m == 0xFFFFFFFFu;
        return false;
    }
    if (op == PIR_OP_ADD || op == PIR_OP_SUB ||
        op == PIR_OP_ADD_OVF_S || op == PIR_OP_ADD_OVF_U ||
        op == PIR_OP_SUB_OVF_S || op == PIR_OP_SUB_OVF_U ||
        (op >= PIR_OP_CMP_EQ && op <= PIR_OP_CMP_GE_U)) {
        return m <= 4095u;
    }
    if (op == PIR_OP_SHL || op == PIR_OP_SHR || op == PIR_OP_SAR) {
        return m < (uint64_t)bits;
    }
    if (op == PIR_OP_AND || op == PIR_OP_OR || op == PIR_OP_XOR) {
        uint32_t wbits = (bits <= 32u) ? 32u : 64u;
        uint64_t full = (wbits == 64u) ? UINT64_MAX : ((1ULL << wbits) - 1ULL);
        uint64_t v = m & full;
        if (v == 0u || v == full) return false;
        uint64_t lowest = v & (0u - v);
        uint64_t sum = v + lowest;
        return (sum & (sum - 1u)) == 0u;
    }
    return false;
}

/* Fold constant %val operands directly into immediate operand slots when they fit
 * native target immediates (leaving large constants as PIR_OP_CONST so LICM hoists them!). */
static void propagate_int_imms(GvnCtx *ctx, PirInst *ins) {
    PirArch arch = ctx->target ? ctx->target->arch : PIR_ARCH_UNKNOWN;
    bool is_x64   = (arch == PIR_ARCH_X86_64);
    bool is_rv_la = (arch == PIR_ARCH_RV32 || arch == PIR_ARCH_RV64 || arch == PIR_ARCH_LOONGARCH64);
    bool is_t2    = (arch == PIR_ARCH_THUMB2);
    bool is_arm32 = (arch == PIR_ARCH_ARM32);
    bool is_t1    = (arch == PIR_ARCH_THUMB1);
    if (ins->operand_count != 2u) return;

    if (ins->op == PIR_OP_STORE && (is_x64 || is_rv_la)) {
        uint32_t sbits = scalar_int_bits(ins->ty);
        uint64_t sv = 0u;
        if (sbits > 0u && ins->operands[0].kind == PIR_OPER_VAL &&
            get_int_const(ctx, ins->operands[0], sbits, &sv)) {
            if (is_x64) {
                if (sbits <= 32u || ((int64_t)sv >= INT32_MIN && (int64_t)sv <= INT32_MAX)) {
                    ins->operands[0] = make_canon_imm(sv, sbits, ins->ty);
                }
            } else if ((sv & mask_bits(sbits)) == 0u) {
                ins->operands[0] = make_canon_imm(0u, sbits, ins->ty);
            }
        }
        return;
    }

    if (ins->op == PIR_OP_PTR_ADD) {
        uint32_t pbits = scalar_int_bits(ins->ty);
        if (pbits == 0u) pbits = (uint32_t)ctx->target->ptr_bytes * 8u;
        uint64_t off = 0u;
        if (ins->operands[1].kind == PIR_OPER_VAL &&
            get_int_const(ctx, ins->operands[1], pbits, &off)) {
            int64_t soff = sext_bits(off, pbits);
            bool fits = is_x64   ? (soff >= INT32_MIN && soff <= INT32_MAX)
                      : is_rv_la ? (soff >= -2048 && soff <= 2047)
                      : is_t2    ? (soff >= -255 && soff <= 4095)
                      : is_arm32 ? (soff >= -4095 && soff <= 4095)
                      : is_t1    ? (soff >= 0 && soff <= 124)
                                 : (soff >= -256 && soff <= 32760);
            if (fits) {
                if (soff < 0) {
                    ins->operands[1] = pir_op_imm_i((uint64_t)(-soff), true, ins->operands[1].type);
                } else {
                    ins->operands[1] = pir_op_imm_i(off, false, ins->operands[1].type);
                }
            }
        }
        return;
    }

    uint32_t bits = scalar_int_bits(ins->ty);
    if (bits == 0u) return;

    bool is_cmp = (ins->op >= PIR_OP_CMP_EQ && ins->op <= PIR_OP_CMP_GE_U);
    bool is_arith_imm = (ins->op == PIR_OP_ADD || ins->op == PIR_OP_SUB ||
                         (is_x64 && ins->op == PIR_OP_MUL) ||
                         ins->op == PIR_OP_ADD_OVF_S || ins->op == PIR_OP_ADD_OVF_U ||
                         ins->op == PIR_OP_SUB_OVF_S || ins->op == PIR_OP_SUB_OVF_U ||
                         ins->op == PIR_OP_AND || ins->op == PIR_OP_OR || ins->op == PIR_OP_XOR ||
                         ins->op == PIR_OP_SHL || ins->op == PIR_OP_SHR || ins->op == PIR_OP_SAR);
    if (!is_cmp && !is_arith_imm) return;

    uint64_t ca = 0u, cb = 0u;
    bool has_a = (ins->operands[0].kind == PIR_OPER_VAL) && get_int_const(ctx, ins->operands[0], bits, &ca);
    bool has_b = (ins->operands[1].kind == PIR_OPER_VAL) && get_int_const(ctx, ins->operands[1], bits, &cb);
    uint64_t imask = mask_bits(bits);

    /* Fold 0 into sub(0, x) so ISel emits unary `neg` / `rsb #0` / `sub zero, x`. */
    if ((is_x64 || is_rv_la || is_t2 || is_arm32 || is_t1) &&
        ins->op == PIR_OP_SUB && !has_ovf_flag(ins->flags) &&
        has_a && (ca & imask) == 0u && ins->operands[1].kind == PIR_OPER_VAL) {
        ins->operands[0] = make_canon_imm(0u, bits, ins->ty);
        return;
    }

    /* Rewrite wrap/unflagged add(x, -k) -> sub(x, k) and sub(x, -k) -> add(x, k)
     * when 1 <= k <= max_k so small negative offsets use positive immediate instructions. */
    if (!is_x64 && !is_rv_la && !has_ovf_flag(ins->flags) && (ins->op == PIR_OP_ADD || ins->op == PIR_OP_SUB)) {
        uint64_t max_k = is_t1 ? 255u : 4095u;
        uint64_t ib = 0u;
        bool got_b = get_int_const(ctx, ins->operands[1], bits, &ib);
        if (got_b && ib > max_k) {
            uint64_t neg_b = (0u - ib) & imask;
            if (neg_b >= 1u && neg_b <= max_k) {
                ins->op = (ins->op == PIR_OP_ADD) ? PIR_OP_SUB : PIR_OP_ADD;
                ins->operands[1] = make_canon_imm(neg_b, bits, ins->ty);
                return;
            }
        }
        if (ins->op == PIR_OP_ADD && ins->operands[1].kind == PIR_OPER_VAL) {
            uint64_t ia = 0u;
            if (get_int_const(ctx, ins->operands[0], bits, &ia) && ia > max_k) {
                uint64_t neg_a = (0u - ia) & imask;
                if (neg_a >= 1u && neg_a <= max_k) {
                    ins->op = PIR_OP_SUB;
                    ins->operands[0] = ins->operands[1];
                    ins->operands[1] = make_canon_imm(neg_a, bits, ins->ty);
                    return;
                }
            }
        }
    }

    if (has_b && fits_target_imm_for_op(ctx->target, ins->op, cb, bits)) {
        ins->operands[1] = make_canon_imm(cb, bits, ins->ty);
    } else if (has_a && ins->operands[1].kind == PIR_OPER_VAL &&
               fits_target_imm_for_op(ctx->target, ins->op, ca, bits)) {
        if (ins->op == PIR_OP_ADD || ins->op == PIR_OP_MUL ||
            ins->op == PIR_OP_ADD_OVF_S || ins->op == PIR_OP_ADD_OVF_U ||
            ins->op == PIR_OP_AND || ins->op == PIR_OP_OR  || ins->op == PIR_OP_XOR) {
            ins->operands[0] = ins->operands[1];
            ins->operands[1] = make_canon_imm(ca, bits, ins->ty);
        } else if (is_cmp) {
            PirOpcode flipped;
            if (swap_int_cmp(ins->op, &flipped)) {
                ins->op = flipped;
                ins->operands[0] = ins->operands[1];
                ins->operands[1] = make_canon_imm(ca, bits, ins->ty);
            }
        }
    }
}

static bool gvn_is_known_nonneg(const GvnCtx *ctx, const PirInst *d, uint32_t bits) {
    uint64_t sign_bit = UINT64_C(1) << (bits - 1u);
    if (d->op == PIR_OP_ZEXT && d->operand_count == 1u) {
        uint32_t xb = scalar_int_bits(d->operands[0].type);
        return xb > 0u && xb < bits;
    }
    if (d->op == PIR_OP_SHR && d->operand_count == 2u) {
        uint64_t sh = 0u;
        return get_int_const(ctx, d->operands[1], bits, &sh) && sh >= 1u && sh < bits;
    }
    if (d->op == PIR_OP_AND && d->operand_count == 2u) {
        uint64_t mc = 0u;
        return (get_int_const(ctx, d->operands[1], bits, &mc) && (mc & sign_bit) == 0u) ||
               (get_int_const(ctx, d->operands[0], bits, &mc) && (mc & sign_bit) == 0u);
    }
    return false;
}

/* Returns true if the instruction was completely replaced via alias[] or rewritten to const. */
static bool try_simplify_identity(GvnCtx *ctx, PirInst *ins) {
    PirValueId res = ins->results[0];
    if (res == PIR_INVALID_ID || ins->results[1] != PIR_INVALID_ID) return false;

    /* Redundant trunc(zext(x)) / trunc(sext(x)) -> x, zext(trunc(x)) -> x, and sext -> zext. */
    if ((ins->op == PIR_OP_TRUNC || ins->op == PIR_OP_ZEXT || ins->op == PIR_OP_SEXT) &&
        ins->operand_count == 1u && ins->operands[0].kind == PIR_OPER_VAL &&
        ins->ty.kind == PIR_TYPE_SCALAR) {
        uint32_t dst_bits = scalar_int_bits(ins->ty);
        uint32_t src_bits = scalar_int_bits(ins->operands[0].type);
        PirValueId sv = ins->operands[0].u.val;
        if (dst_bits > 0u && sv < ctx->nvals) {
            PirInstId did = ctx->fn->values.data[sv].def_inst;
            if (did != PIR_INVALID_ID) {
                const PirInst *d = &ctx->fn->insts.data[did];
                if (ins->op == PIR_OP_TRUNC &&
                    (d->op == PIR_OP_ZEXT || d->op == PIR_OP_SEXT) &&
                    d->operand_count == 1u && d->operands[0].kind == PIR_OPER_VAL &&
                    pir_type_eq(d->operands[0].type, ins->ty)) {
                    ctx->alias[res] = resolve_alias(ctx, d->operands[0].u.val);
                    return true;
                }
                /* trunc.iN(and.iM(x, C)) -> trunc.iN(x) when C preserves all low N bits. */
                if (ins->op == PIR_OP_TRUNC && d->op == PIR_OP_AND && d->operand_count == 2u) {
                    uint32_t sbits = scalar_int_bits(d->ty);
                    uint64_t dmask = mask_bits(dst_bits);
                    uint64_t mc = 0u;
                    if (sbits > dst_bits) {
                        if (get_int_const(ctx, d->operands[1], sbits, &mc) &&
                            (mc & dmask) == dmask && d->operands[0].kind == PIR_OPER_VAL) {
                            ins->operands[0] = d->operands[0];
                            ins->operands[0].u.val = resolve_alias(ctx, ins->operands[0].u.val);
                            return false;
                        }
                        if (get_int_const(ctx, d->operands[0], sbits, &mc) &&
                            (mc & dmask) == dmask && d->operands[1].kind == PIR_OPER_VAL) {
                            ins->operands[0] = d->operands[1];
                            ins->operands[0].u.val = resolve_alias(ctx, ins->operands[0].u.val);
                            return false;
                        }
                    }
                }
                if (ins->op == PIR_OP_ZEXT && d->op == PIR_OP_TRUNC &&
                    d->operand_count == 1u && d->operands[0].kind == PIR_OPER_VAL &&
                    pir_type_eq(d->operands[0].type, ins->ty)) {
                    uint32_t mid_bits = scalar_int_bits(d->ty);
                    PirValueId xv = resolve_alias(ctx, d->operands[0].u.val);
                    if (mid_bits > 0u && mid_bits < dst_bits && xv < ctx->nvals) {
                        PirInstId xid = ctx->fn->values.data[xv].def_inst;
                        if (xid != PIR_INVALID_ID) {
                            const PirInst *x = &ctx->fn->insts.data[xid];
                            uint64_t mid_mask = mask_bits(mid_bits);
                            bool fits = false;
                            if (x->op == PIR_OP_ZEXT && x->operand_count == 1u) {
                                uint32_t xb = scalar_int_bits(x->operands[0].type);
                                if (xb > 0u && xb <= mid_bits) fits = true;
                            } else if (x->op == PIR_OP_AND && x->operand_count == 2u) {
                                uint64_t mc = 0u;
                                if ((get_int_const(ctx, x->operands[1], dst_bits, &mc) && (mc & ~mid_mask) == 0u) ||
                                    (get_int_const(ctx, x->operands[0], dst_bits, &mc) && (mc & ~mid_mask) == 0u)) {
                                    fits = true;
                                }
                            } else if (x->op == PIR_OP_SHR && x->operand_count == 2u) {
                                uint64_t sh = 0u;
                                if (get_int_const(ctx, x->operands[1], dst_bits, &sh) &&
                                    sh >= (uint64_t)(dst_bits - mid_bits) && sh < (uint64_t)dst_bits) {
                                    fits = true;
                                } else if (x->operands[0].kind == PIR_OPER_VAL) {
                                    PirValueId shv = resolve_alias(ctx, x->operands[0].u.val);
                                    if (shv < ctx->nvals) {
                                        PirInstId shid = ctx->fn->values.data[shv].def_inst;
                                        if (shid != PIR_INVALID_ID) {
                                            const PirInst *sx = &ctx->fn->insts.data[shid];
                                            if (sx->op == PIR_OP_ZEXT && sx->operand_count == 1u) {
                                                uint32_t sb = scalar_int_bits(sx->operands[0].type);
                                                if (sb > 0u && sb <= mid_bits) fits = true;
                                            }
                                        }
                                    }
                                }
                            }
                            if (fits) {
                                ctx->alias[res] = xv;
                                return true;
                            }
                        }
                    }
                }
                /* sext(x) -> zext(x) when x is provably non-negative (MSB known 0). */
                if (ins->op == PIR_OP_SEXT && src_bits > 0u && src_bits < dst_bits &&
                    gvn_is_known_nonneg(ctx, d, src_bits)) {
                    ins->op = PIR_OP_ZEXT;
                    return false;
                }
            }
        }
    }

    /* Fold cmp_ne(zext(bool), 0) -> bool and cmp_eq(zext(cmp), 0) -> inverted cmp. */
    if ((ins->op == PIR_OP_CMP_NE || ins->op == PIR_OP_CMP_EQ) &&
        ins->operand_count == 2u && ins->ty.kind == PIR_TYPE_SCALAR) {
        uint32_t cbits = scalar_int_bits(ins->ty);
        if (cbits > 0u) {
            uint64_t zc = 0u;
            PirOperand var_op;
            bool has_zero = false;
            if (get_int_const(ctx, ins->operands[1], cbits, &zc) && zc == 0u &&
                ins->operands[0].kind == PIR_OPER_VAL) {
                var_op = ins->operands[0]; has_zero = true;
            } else if (get_int_const(ctx, ins->operands[0], cbits, &zc) && zc == 0u &&
                       ins->operands[1].kind == PIR_OPER_VAL) {
                var_op = ins->operands[1]; has_zero = true;
            }
            if (has_zero) {
                PirValueId bv = var_op.u.val;
                if (bv < ctx->nvals) {
                    PirInstId did = ctx->fn->values.data[bv].def_inst;
                    if (did != PIR_INVALID_ID) {
                        const PirInst *dins = &ctx->fn->insts.data[did];
                        /* Unwrap zext/sext from a 0/1 boolean comparison result */
                        if ((dins->op == PIR_OP_ZEXT || dins->op == PIR_OP_SEXT) &&
                            dins->operand_count == 1u && dins->operands[0].kind == PIR_OPER_VAL) {
                            PirValueId inner = resolve_alias(ctx, dins->operands[0].u.val);
                            if (inner < ctx->nvals) {
                                PirInstId idid = ctx->fn->values.data[inner].def_inst;
                                if (idid != PIR_INVALID_ID &&
                                    ctx->fn->insts.data[idid].ty.kind == PIR_TYPE_SCALAR &&
                                    is_bool_producing_op(ctx->fn->insts.data[idid].op)) {
                                    bv = inner;
                                    did = idid;
                                    dins = &ctx->fn->insts.data[did];
                                }
                            }
                        }
                        if (dins->ty.kind == PIR_TYPE_SCALAR && is_bool_producing_op(dins->op)) {
                            if (ins->op == PIR_OP_CMP_NE) {
                                ctx->alias[res] = bv;
                                return true;
                            }
                            PirOpcode inv;
                            if (invert_int_cmp(dins->op, &inv)) {
                                ins->op            = inv;
                                ins->ty            = dins->ty;
                                ins->flags         = dins->flags;
                                ins->operands      = pir_alloc_ops(ctx->mod, 2u);
                                ins->operands[0]   = dins->operands[0];
                                ins->operands[1]   = dins->operands[1];
                                ins->operand_count = 2u;
                                return false;
                            }
                        }
                    }
                }
            }
        }
    }

    /* select cond, t, f */
    if (ins->op == PIR_OP_SELECT && ins->operand_count == 3u) {
        uint64_t cv = 0u;
        PirOperand chosen;
        bool has_chosen = false;
        if (get_int_const(ctx, ins->operands[0], 8u, &cv) && cv <= 1u) {
            chosen = (cv != 0u) ? ins->operands[1] : ins->operands[2];
            has_chosen = true;
        } else if (pir_operand_eq_exact(ins->operands[1], ins->operands[2]) &&
                   pir_operand_is_proven_bool_i8(ctx->fn, ins->operands[0])) {
            chosen = ins->operands[1];
            has_chosen = true;
        }
        if (has_chosen) {
            if (chosen.kind == PIR_OPER_VAL) {
                ctx->alias[res] = chosen.u.val;
                return true;
            } else if (chosen.kind == PIR_OPER_IMM_INT) {
                uint32_t sbits = scalar_int_bits(ins->ty);
                if (sbits == 0u) return false;
                uint64_t v = (chosen.u.imm_int.is_negative ? (0u - chosen.u.imm_int.lo) : chosen.u.imm_int.lo)
                             & mask_bits(sbits);
                rewrite_to_const_int(ctx, ins, v, ins->ty);
                return true;
            }
        }
        return false;
    }

    /* ptr_add p, 0 -> p and ptr_add(ptr_add(base, c1), c2) -> ptr_add(base, c1+c2)
     * (on 64-bit targets, since 16/32-bit ptr_add wraps non-canonical 64-bit sym offsets). */
    if (ins->op == PIR_OP_PTR_ADD && ins->operand_count == 2u &&
        ctx->target->ptr_bytes == 8u) {
        uint32_t pbits = scalar_int_bits(ins->ty);
        if (pbits == 0u) pbits = (uint32_t)ctx->target->ptr_bytes * 8u;
        uint64_t off = 0u;
        if (ins->operands[0].kind == PIR_OPER_VAL &&
            get_int_const(ctx, ins->operands[1], pbits, &off)) {
            if (off == 0u && (ins->flags & PIR_FLAG_INBOUNDS) == 0u) {
                ctx->alias[res] = ins->operands[0].u.val;
                return true;
            }
            PirValueId bv = ins->operands[0].u.val;
            if (bv < ctx->nvals) {
                PirInstId did = ctx->fn->values.data[bv].def_inst;
                if (did != PIR_INVALID_ID) {
                    const PirInst *d = &ctx->fn->insts.data[did];
                    uint64_t c1 = 0u;
                    if (d->op == PIR_OP_PTR_ADD && d->operand_count == 2u &&
                        d->operands[0].kind == PIR_OPER_VAL &&
                        pir_type_eq(d->ty, ins->ty) &&
                        get_int_const(ctx, d->operands[1], pbits, &c1)) {
                        int64_t s1  = sext_bits(c1, pbits);
                        int64_t s2  = sext_bits(off, pbits);
                        int64_t sum = (int64_t)((uint64_t)s1 + (uint64_t)s2);
                        bool same_sign = ((s1 >= 0 && s2 >= 0) || (s1 <= 0 && s2 <= 0));
                        bool keep_ib = ((ins->flags & PIR_FLAG_INBOUNDS) != 0u &&
                                        (d->flags & PIR_FLAG_INBOUNDS) != 0u && same_sign);
                        if (sum == 0 && !keep_ib && (ins->flags & PIR_FLAG_INBOUNDS) == 0u &&
                            (d->flags & PIR_FLAG_INBOUNDS) == 0u) {
                            ctx->alias[res] = resolve_alias(ctx, d->operands[0].u.val);
                            return true;
                        }
                        if (sum >= -256 && sum <= 32760) {
                            ins->operands[0] = d->operands[0];
                            ins->operands[0].u.val = resolve_alias(ctx, ins->operands[0].u.val);
                            if (sum < 0) {
                                ins->operands[1] = pir_op_imm_i((uint64_t)(-sum), true, ins->operands[1].type);
                            } else {
                                ins->operands[1] = pir_op_imm_i((uint64_t)sum, false, ins->operands[1].type);
                            }
                            if (!keep_ib) ins->flags &= ~(uint32_t)PIR_FLAG_INBOUNDS;
                            return false;
                        }
                    }
                }
            }
        }
        return false;
    }

    /* Exact sitofp(const_int) -> const_float */
    if (ins->op == PIR_OP_SITOFP && ins->operand_count == 1u &&
        ins->ty.kind == PIR_TYPE_SCALAR &&
        (ins->ty.u.scalar == PIR_SCALAR_F32 || ins->ty.u.scalar == PIR_SCALAR_F64)) {
        uint32_t sbits = scalar_int_bits(ins->operands[0].type);
        uint64_t a = 0u;
        if (sbits > 0u && get_int_const(ctx, ins->operands[0], sbits, &a)) {
            int64_t sa = sext_bits(a, sbits);
            if (ins->ty.u.scalar == PIR_SCALAR_F64) {
                double d = (double)sa;
                uint64_t fb = 0u;
                memcpy(&fb, &d, sizeof(fb));
                rewrite_to_const_float(ctx, ins, fb, ins->ty);
                return true;
            } else {
                float f = (float)sa;
                uint32_t fb32 = 0u;
                memcpy(&fb32, &f, sizeof(fb32));
                rewrite_to_const_float(ctx, ins, (uint64_t)fb32, ins->ty);
                return true;
            }
        }
        return false;
    }

    /* IEEE-754 exact fdiv(x, +/-2^k) -> fmul(x, +/-2^-k) when both 2^k and 2^-k are normal. */
    if (ins->op == PIR_OP_FDIV && ins->operand_count == 2u &&
        ins->ty.kind == PIR_TYPE_SCALAR &&
        (ins->ty.u.scalar == PIR_SCALAR_F32 || ins->ty.u.scalar == PIR_SCALAR_F64)) {
        uint64_t fb = 0u;
        if (get_float_const(ctx, ins->operands[1], ins->ty.u.scalar, &fb)) {
            if (ins->ty.u.scalar == PIR_SCALAR_F64) {
                uint64_t mant = fb & UINT64_C(0x000FFFFFFFFFFFFF);
                uint64_t exp  = (fb >> 52u) & 0x7FFu;
                if (mant == 0u && exp >= 2u && exp <= 2044u) {
                    uint64_t new_exp = 2046u - exp;
                    uint64_t recip   = (fb & (UINT64_C(1) << 63u)) | (new_exp << 52u);
                    ins->op          = PIR_OP_FMUL;
                    ins->operands[1] = make_float_imm(recip, ins->ty);
                    return false;
                }
            } else {
                uint32_t fb32 = (uint32_t)fb;
                uint32_t mant = fb32 & 0x007FFFFFu;
                uint32_t exp  = (fb32 >> 23u) & 0xFFu;
                if (mant == 0u && exp >= 2u && exp <= 252u) {
                    uint32_t new_exp = 254u - exp;
                    uint32_t recip   = (fb32 & (1u << 31u)) | (new_exp << 23u);
                    ins->op          = PIR_OP_FMUL;
                    ins->operands[1] = make_float_imm((uint64_t)recip, ins->ty);
                    return false;
                }
            }
        }
        return false;
    }

    uint32_t bits = scalar_int_bits(ins->ty);
    if (bits == 0u || ins->operand_count != 2u) return false;

    PirOperand a = ins->operands[0];
    PirOperand b = ins->operands[1];
    uint64_t ca = 0u, cb = 0u;
    bool has_a = get_int_const(ctx, a, bits, &ca);
    bool has_b = get_int_const(ctx, b, bits, &cb);

    /* Same-operand identities */
    if (pir_operand_eq_exact(a, b)) {
        if (ins->op == PIR_OP_XOR || ins->op == PIR_OP_SUB) {
            rewrite_to_const_int(ctx, ins, 0u, ins->ty);
            return true;
        }
        if ((ins->op == PIR_OP_AND || ins->op == PIR_OP_OR) && a.kind == PIR_OPER_VAL) {
            ctx->alias[res] = a.u.val;
            return true;
        }
    }

    /* x op 0 / 0 op x */
    if (ins->op == PIR_OP_ADD || ins->op == PIR_OP_OR || ins->op == PIR_OP_XOR) {
        if (has_b && cb == 0u && a.kind == PIR_OPER_VAL) { ctx->alias[res] = a.u.val; return true; }
        if (has_a && ca == 0u && b.kind == PIR_OPER_VAL) { ctx->alias[res] = b.u.val; return true; }
    }
    if (ins->op == PIR_OP_SUB || ins->op == PIR_OP_SHL || ins->op == PIR_OP_SHR || ins->op == PIR_OP_SAR) {
        if (has_b && cb == 0u && a.kind == PIR_OPER_VAL) { ctx->alias[res] = a.u.val; return true; }
    }
    if (ins->op == PIR_OP_AND) {
        if ((has_b && cb == 0u) || (has_a && ca == 0u)) {
            rewrite_to_const_int(ctx, ins, 0u, ins->ty);
            return true;
        }
        /* Redundant mask after zext: and(zext.i8/i16(x), mask) -> zext when mask covers all low bits. */
        PirOperand vop = a;
        uint64_t mval = 0u;
        bool has_mask = false;
        if (has_b && a.kind == PIR_OPER_VAL) { vop = a; mval = cb; has_mask = true; }
        else if (has_a && b.kind == PIR_OPER_VAL) { vop = b; mval = ca; has_mask = true; }
        if (has_mask && vop.u.val < ctx->nvals) {
            PirInstId did = ctx->fn->values.data[vop.u.val].def_inst;
            if (did != PIR_INVALID_ID) {
                const PirInst *d = &ctx->fn->insts.data[did];
                if (d->op == PIR_OP_ZEXT && d->operand_count == 1u) {
                    uint32_t sb = scalar_int_bits(d->operands[0].type);
                    if (sb > 0u && sb < bits && (mval & mask_bits(sb)) == mask_bits(sb)) {
                        ctx->alias[res] = vop.u.val;
                        return true;
                    }
                }
                /* Redundant mask after logical right shift: and(shr(x, s), mask) -> shr
                 * when mask covers all remaining (bits - s) bits! */
                if (d->op == PIR_OP_SHR && d->operand_count == 2u) {
                    uint64_t sh = 0u;
                    if (get_int_const(ctx, d->operands[1], bits, &sh) && sh > 0u && sh < bits) {
                        uint64_t rem_mask = mask_bits((uint32_t)(bits - sh));
                        if ((mval & rem_mask) == rem_mask) {
                            ctx->alias[res] = vop.u.val;
                            return true;
                        }
                    }
                }
                /* Redundant outer mask: and(and(x, m1), m2) -> and(x, m1) when (m1 & m2) == m1. */
                if (d->op == PIR_OP_AND && d->operand_count == 2u) {
                    uint64_t m1 = 0u;
                    if ((get_int_const(ctx, d->operands[1], bits, &m1) && (m1 & mval) == m1) ||
                        (get_int_const(ctx, d->operands[0], bits, &m1) && (m1 & mval) == m1)) {
                        ctx->alias[res] = vop.u.val;
                        return true;
                    }
                }
            }
        }
    }
    if (ins->op == PIR_OP_MUL) {
        if ((has_b && cb == 0u) || (has_a && ca == 0u)) {
            rewrite_to_const_int(ctx, ins, 0u, ins->ty);
            return true;
        }
        if (has_b && cb == 1u && a.kind == PIR_OPER_VAL) { ctx->alias[res] = a.u.val; return true; }
        if (has_a && ca == 1u && b.kind == PIR_OPER_VAL) { ctx->alias[res] = b.u.val; return true; }

        /* Strength reduction: mul x, 2^k -> shl x, k [mask] (only when non-trapping/non-UB). */
        if (!has_ovf_flag(ins->flags)) {
            uint64_t pow_c = 0u;
            PirOperand var_op;
            bool ok = false;
            if (has_b && cb >= 2u && (cb & (cb - 1u)) == 0u && a.kind == PIR_OPER_VAL) {
                pow_c = cb; var_op = a; ok = true;
            } else if (has_a && ca >= 2u && (ca & (ca - 1u)) == 0u && b.kind == PIR_OPER_VAL) {
                pow_c = ca; var_op = b; ok = true;
            }
            if (ok) {
                uint32_t sh = 0u;
                while ((pow_c >> sh) > 1u) sh++;
                if (sh < bits) {
                    ins->op          = PIR_OP_SHL;
                    ins->flags       = PIR_FLAG_MASK;
                    ins->operands[0] = var_op;
                    ins->operands[1] = pir_op_imm_i(sh, false, ins->ty);
                    return false; /* Let GVN number the resulting shl! */
                }
            }
        }
    }
    /* Strength reduction: unsigned div_u/rem_u by non-zero power of 2 (never traps). */
    if ((ins->op == PIR_OP_DIV_U || ins->op == PIR_OP_REM_U) && has_b && cb != 0u) {
        if (cb == 1u) {
            if (ins->op == PIR_OP_DIV_U && a.kind == PIR_OPER_VAL) {
                ctx->alias[res] = a.u.val;
                return true;
            }
            if (ins->op == PIR_OP_REM_U) {
                rewrite_to_const_int(ctx, ins, 0u, ins->ty);
                return true;
            }
        }
        if (cb >= 2u && (cb & (cb - 1u)) == 0u && a.kind == PIR_OPER_VAL) {
            if (ins->op == PIR_OP_DIV_U) {
                uint32_t sh = 0u;
                while ((cb >> sh) > 1u) sh++;
                if (sh < bits) {
                    ins->op          = PIR_OP_SHR;
                    ins->flags       = PIR_FLAG_MASK;
                    ins->operands[0] = a;
                    ins->operands[1] = pir_op_imm_i(sh, false, ins->ty);
                    return false;
                }
            } else {
                ins->op          = PIR_OP_AND;
                ins->flags       = PIR_FLAG_NONE;
                ins->operands[0] = a;
                ins->operands[1] = pir_op_imm_i(cb - 1u, false, ins->ty);
                return false;
            }
        }
    }
    /* Signed div_s/rem_s by 1 (never traps), and non-negative div_s by 2^k -> shr. */
    if ((ins->op == PIR_OP_DIV_S || ins->op == PIR_OP_REM_S) && has_b) {
        int64_t sb = sext_bits(cb, bits);
        if (sb == 1) {
            if (ins->op == PIR_OP_DIV_S && a.kind == PIR_OPER_VAL) {
                ctx->alias[res] = a.u.val;
                return true;
            }
            if (ins->op == PIR_OP_REM_S) {
                rewrite_to_const_int(ctx, ins, 0u, ins->ty);
                return true;
            }
        }
        if (ins->op == PIR_OP_DIV_S && sb >= 2 && ((uint64_t)sb & ((uint64_t)sb - 1u)) == 0u &&
            a.kind == PIR_OPER_VAL && a.u.val < ctx->nvals) {
            PirInstId aid = ctx->fn->values.data[a.u.val].def_inst;
            if (aid != PIR_INVALID_ID && gvn_is_known_nonneg(ctx, &ctx->fn->insts.data[aid], bits)) {
                uint32_t sh = 0u;
                while (((uint64_t)sb >> sh) > 1u) sh++;
                if (sh < bits) {
                    ins->op          = PIR_OP_SHR;
                    ins->flags       = PIR_FLAG_MASK;
                    ins->operands[0] = a;
                    ins->operands[1] = pir_op_imm_i(sh, false, ins->ty);
                    return false;
                }
            }
        }
    }
    return false;
}

static bool entry_matches(const GvnEntry *e, const PirInst *ins, const PirOperand *canon_ops) {
    if (e->op != ins->op || !pir_type_eq(e->ty, ins->ty) || e->flags != ins->flags ||
        e->imm_u64 != ins->imm_u64 || e->op_count != ins->operand_count) {
        return false;
    }
    for (uint32_t i = 0u; i < e->op_count; ++i) {
        if (!pir_operand_eq_exact(e->ops[i], canon_ops[i])) return false;
    }
    return true;
}

static bool sig_matches_callee(const PirSigDef *sig, const PirFunction *callee) {
    if (sig->cc != callee->cc || sig->is_variadic != callee->is_variadic ||
        sig->param_count != callee->param_count) {
        return false;
    }
    if (sig->cabi_ret.kind != callee->cabi_ret.kind ||
        sig->cabi_ret.agg_size != callee->cabi_ret.agg_size ||
        sig->cabi_ret.agg_align != callee->cabi_ret.agg_align) {
        return false;
    }
    uint32_t srcnt = pir_sig_ret_count(sig);
    uint32_t crcnt = pir_fn_ret_count(callee);
    if (srcnt != crcnt) return false;
    for (uint32_t r = 0u; r < srcnt; ++r) {
        PirType st = pir_ret_list_type(sig->ret_type, sig->ret_types, srcnt, r);
        PirType ct = pir_ret_list_type(callee->ret_type, callee->ret_types, crcnt, r);
        if (!pir_type_eq(st, ct)) return false;
    }
    for (uint32_t i = 0u; i < sig->param_count; ++i) {
        if (!pir_type_eq(sig->params[i].type, callee->params[i].type) ||
            sig->params[i].attrs != callee->params[i].attrs ||
            sig->params[i].abi_kind != callee->params[i].abi_kind ||
            sig->params[i].abi_stack_align != callee->params[i].abi_stack_align ||
            sig->params[i].abi_byval_size != callee->params[i].abi_byval_size ||
            sig->params[i].abi_force_stack != callee->params[i].abi_force_stack) {
            return false;
        }
    }
    return true;
}

static void gvn_walk_dom_tree(GvnCtx *ctx, PirBlockId root_b) {
    typedef struct {
        PirBlockId b;
        uint32_t   next_child;
        uint32_t   saved_len;
        bool       entered;
    } GvnFrame;
    PIR_VEC(GvnFrame) stk = {0};
    GvnFrame init = { root_b, 0u, 0u, false };
    PIR_VEC_PUSH(&stk, init);

    while (stk.len > 0u) {
        GvnFrame *fr = &stk.data[stk.len - 1u];
        PirBlockId b = fr->b;
        if (!fr->entered) {
            fr->entered   = true;
            fr->saved_len = ctx->table.len;
            const PirBlock *blk = &ctx->fn->blocks.data[b];

            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                PirInst *ins = &ctx->fn->insts.data[blk->insts.data[j]];
                resolve_ops(ctx, ins->operands, ins->operand_count);

                /* Devirtualize direct call_indirect (addr @fn) -> call @fn when signature matches. */
                if (ins->op == PIR_OP_CALL_INDIRECT && ins->operand_count >= 1u &&
                    ins->operands[0].kind == PIR_OPER_VAL &&
                    ins->sig_id < ctx->mod->sigs.len) {
                    PirValueId fv = ins->operands[0].u.val;
                    if (fv < ctx->nvals) {
                        PirInstId fdid = ctx->fn->values.data[fv].def_inst;
                        if (fdid != PIR_INVALID_ID) {
                            const PirInst *fdef = &ctx->fn->insts.data[fdid];
                            if (fdef->op == PIR_OP_ADDR && fdef->operand_count == 1u &&
                                fdef->operands[0].kind == PIR_OPER_SYM &&
                                fdef->operands[0].u.sym.is_func &&
                                fdef->operands[0].u.sym.offset == 0 &&
                                fdef->operands[0].u.sym.id < ctx->mod->funcs.len) {
                                const PirFunction *callee = &ctx->mod->funcs.data[fdef->operands[0].u.sym.id];
                                const PirSigDef *sig = &ctx->mod->sigs.data[ins->sig_id];
                                if (sig_matches_callee(sig, callee)) {
                                    ins->op          = PIR_OP_CALL;
                                    ins->operands[0] = fdef->operands[0];
                                    ins->sig_id      = PIR_INVALID_ID;
                                }
                            }
                        }
                    }
                }

                /* Lower external C fabs/fabsf calls to hardware PIR_OP_FABS (100% IEEE-754 exact). */
                if (ins->op == PIR_OP_CALL && ctx->target && ctx->target->caps.has_hw_fabs_fsqrt &&
                    ins->operand_count == 2u && ins->sig_id == PIR_INVALID_ID &&
                    ins->results[0] != PIR_INVALID_ID && ins->results[1] == PIR_INVALID_ID &&
                    ins->operands[0].kind == PIR_OPER_SYM && ins->operands[0].u.sym.is_func &&
                    ins->operands[0].u.sym.offset == 0 &&
                    ins->operands[0].u.sym.id < ctx->mod->funcs.len) {
                    const PirFunction *callee = &ctx->mod->funcs.data[ins->operands[0].u.sym.id];
                    if (!callee->is_defined && callee->cc == PIR_CC_C && !callee->is_variadic &&
                        callee->param_count == 1u && pir_fn_ret_count(callee) == 1u && callee->name) {
                        bool is_f64 = (strcmp(callee->name, "fabs") == 0 &&
                                       pir_type_eq(callee->ret_type, pir_type_scalar(PIR_SCALAR_F64)) &&
                                       pir_type_eq(callee->params[0].type, pir_type_scalar(PIR_SCALAR_F64)));
                        bool is_f32 = (strcmp(callee->name, "fabsf") == 0 &&
                                       pir_type_eq(callee->ret_type, pir_type_scalar(PIR_SCALAR_F32)) &&
                                       pir_type_eq(callee->params[0].type, pir_type_scalar(PIR_SCALAR_F32)));
                        if (is_f64 || is_f32) {
                            ins->op            = PIR_OP_FABS;
                            ins->ty            = callee->ret_type;
                            ins->flags         = PIR_FLAG_NONE;
                            ins->operands[0]   = ins->operands[1];
                            ins->operand_count = 1u;
                        }
                    }
                }

                if (ins->op == PIR_OP_CONST && ins->results[0] < ctx->nvals) {
                    if (ins->operands[0].kind == PIR_OPER_IMM_INT) {
                        uint64_t v = ins->operands[0].u.imm_int.is_negative
                                     ? (0u - ins->operands[0].u.imm_int.lo)
                                     : ins->operands[0].u.imm_int.lo;
                        ctx->consts[ins->results[0]].is_int = true;
                        ctx->consts[ins->results[0]].bits   = v;
                    } else if (ins->operands[0].kind == PIR_OPER_IMM_FLOAT &&
                               ins->ty.kind == PIR_TYPE_SCALAR &&
                               (ins->ty.u.scalar == PIR_SCALAR_F32 || ins->ty.u.scalar == PIR_SCALAR_F64)) {
                        uint64_t fb = (ins->ty.u.scalar == PIR_SCALAR_F32 && ins->operands[0].u.imm_float.has_f32_bits)
                                      ? (uint64_t)ins->operands[0].u.imm_float.f32_bits
                                      : ins->operands[0].u.imm_float.bits;
                        ctx->consts[ins->results[0]].is_float = true;
                        ctx->consts[ins->results[0]].fbits    = fb;
                    }
                }

                if (try_fold_const_int_op(ctx, ins)) {
                    continue;
                }
                if (try_simplify_identity(ctx, ins)) {
                    continue;
                }
                propagate_int_imms(ctx, ins);

                if (!is_gvn_eligible(ctx->mod, ctx->fn, ins)) continue;

                PirOperand canon[3];
                for (uint32_t k = 0u; k < ins->operand_count; ++k) canon[k] = ins->operands[k];
                if (ins->operand_count == 2u && is_commutative(ins) && op_less(canon[1], canon[0])) {
                    PirOperand tmp = canon[0];
                    canon[0] = canon[1];
                    canon[1] = tmp;
                }

                uint32_t h = gvn_hash_inst(ins, canon);
                bool found = false;
                if (ctx->bucket_cap > 0u) {
                    uint32_t bi = h & (ctx->bucket_cap - 1u);
                    for (uint32_t idx = ctx->buckets[bi]; idx != PIR_INVALID_ID;
                         idx = ctx->table.data[idx].prev) {
                        if (ctx->table.data[idx].hash == h &&
                            entry_matches(&ctx->table.data[idx], ins, canon)) {
                            ctx->alias[ins->results[0]] = ctx->table.data[idx].val_id;
                            found = true;
                            break;
                        }
                    }
                }
                if (!found) {
                    if (ctx->bucket_cap == 0u) {
                        gvn_rehash(ctx, 256u);
                    } else if (ctx->table.len * 2u >= ctx->bucket_cap) {
                        gvn_rehash(ctx, ctx->bucket_cap * 2u);
                    }
                    uint32_t bi = h & (ctx->bucket_cap - 1u);
                    GvnEntry e;
                    memset(&e, 0, sizeof(e));
                    e.op       = ins->op;
                    e.ty       = ins->ty;
                    e.flags    = ins->flags;
                    e.imm_u64  = ins->imm_u64;
                    e.op_count = ins->operand_count;
                    for (uint32_t k = 0u; k < ins->operand_count; ++k) e.ops[k] = canon[k];
                    e.val_id   = ins->results[0];
                    e.hash     = h;
                    e.prev     = ctx->buckets[bi];
                    uint32_t new_idx = ctx->table.len;
                    PIR_VEC_PUSH(&ctx->table, e);
                    ctx->buckets[bi] = new_idx;
                }
            }
        }
        if (fr->next_child < ctx->dom->children[b].len) {
            PirBlockId child = ctx->dom->children[b].data[fr->next_child++];
            GvnFrame cf = { child, 0u, 0u, false };
            PIR_VEC_PUSH(&stk, cf);
        } else {
            uint32_t mask = ctx->bucket_cap > 0u ? (ctx->bucket_cap - 1u) : 0u;
            while (ctx->table.len > fr->saved_len) {
                ctx->table.len--;
                const GvnEntry *e = &ctx->table.data[ctx->table.len];
                if (ctx->bucket_cap > 0u) {
                    ctx->buckets[e->hash & mask] = e->prev;
                }
            }
            stk.len--;
        }
    }
    PIR_VEC_FREE(&stk);
}

void pir_opt_gvn(PirModule *mod, PirFunction *fn, const PirTargetSpec *target) {
    if (fn->blocks.len == 0u || fn->values.len == 0u) return;

    PirCfg cfg;
    PirDom dom;
    pir_cfg_build(&cfg, fn);
    pir_dom_build(&dom, &cfg);

    uint32_t nvals = fn->values.len;
    PirValueId *alias = (PirValueId *)malloc(nvals * sizeof(PirValueId));
    ConstVal *consts  = (ConstVal *)calloc(nvals, sizeof(ConstVal));
    if (!alias || !consts) abort();
    for (uint32_t v = 0u; v < nvals; ++v) alias[v] = PIR_INVALID_ID;

    GvnCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.mod    = mod;
    ctx.fn     = fn;
    ctx.target = target;
    ctx.dom    = &dom;
    ctx.alias  = alias;
    ctx.consts = consts;
    ctx.nvals  = nvals;

    gvn_walk_dom_tree(&ctx, 0u);

    /* Rewrite all remaining uses across all blocks (including branch target args). */
    pir_fn_apply_val_alias(fn, alias, nvals);

    free(ctx.buckets);
    PIR_VEC_FREE(&ctx.table);
    free(consts);
    free(alias);
    pir_dom_destroy(&dom);
    pir_cfg_destroy(&cfg);
}

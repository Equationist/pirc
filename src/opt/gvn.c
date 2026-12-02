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
    const PirCfg        *cfg;
    const PirDom        *dom;
    PirValueId          *alias;
    ConstVal            *consts;
    uint32_t             nvals;
    GvnEntryVec          table;
    uint32_t            *buckets;
    uint32_t             bucket_cap;
    bool                *val_non_addr_use;
    uint32_t             init_nvals;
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
    if (ins->op == PIR_OP_SHUFFLE) return false;
    if (ins->op == PIR_OP_INTTOPTR) {
        /* NULL (inttoptr 0) has no provenance and is safe to CSE everywhere. */
        return ins->operand_count == 1u &&
               ins->operands[0].kind == PIR_OPER_IMM_INT &&
               ins->operands[0].u.imm_int.lo == 0u &&
               ins->operands[0].u.imm_int.hi == 0u;
    }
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
    /* Dominated CSE of div/rem does not speculate: if the dominating op succeeded,
     * the same operands cannot trap at a dominated point. */
    if ((ins->op == PIR_OP_DIV_U || ins->op == PIR_OP_DIV_S ||
         ins->op == PIR_OP_REM_U || ins->op == PIR_OP_REM_S) &&
        (ins->flags & (PIR_FLAG_VOLATILE | PIR_FLAG_UNSAFE_S | PIR_FLAG_UNSAFE_U)) == 0u) {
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

static void gvn_mul_wide_const(uint64_t a, uint64_t b, uint32_t bits, bool is_signed,
                               uint64_t *out_lo, uint64_t *out_hi) {
    if (bits == 16u) {
        if (is_signed) {
            int32_t p = (int32_t)(int16_t)a * (int32_t)(int16_t)b;
            *out_lo = (uint16_t)(uint32_t)p;
            *out_hi = (uint16_t)((uint32_t)p >> 16u);
        } else {
            uint32_t p = (uint32_t)(uint16_t)a * (uint32_t)(uint16_t)b;
            *out_lo = (uint16_t)p;
            *out_hi = (uint16_t)(p >> 16u);
        }
        return;
    }
    if (bits == 32u) {
        if (is_signed) {
            int64_t p = (int64_t)(int32_t)a * (int64_t)(int32_t)b;
            *out_lo = (uint32_t)(uint64_t)p;
            *out_hi = (uint32_t)((uint64_t)p >> 32u);
        } else {
            uint64_t p = (uint64_t)(uint32_t)a * (uint64_t)(uint32_t)b;
            *out_lo = (uint32_t)p;
            *out_hi = (uint32_t)(p >> 32u);
        }
        return;
    }
    uint64_t a0 = (uint32_t)a, a1 = a >> 32u;
    uint64_t b0 = (uint32_t)b, b1 = b >> 32u;
    uint64_t p00 = a0 * b0;
    uint64_t p01 = a0 * b1;
    uint64_t p10 = a1 * b0;
    uint64_t p11 = a1 * b1;
    uint64_t mid = (p00 >> 32u) + (uint32_t)p01 + (uint32_t)p10;
    uint64_t lo = (p00 & 0xFFFFFFFFu) | (mid << 32u);
    uint64_t hi = p11 + (p01 >> 32u) + (p10 >> 32u) + (mid >> 32u);
    if (is_signed) {
        if ((int64_t)a < 0) hi -= b;
        if ((int64_t)b < 0) hi -= a;
    }
    *out_lo = lo;
    *out_hi = hi;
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
        if (ins->op == PIR_OP_MUL_WIDE_U || ins->op == PIR_OP_MUL_WIDE_S) {
            if (bits == 16u || bits == 32u || bits == 64u) {
                uint64_t lo = 0u, hi = 0u;
                gvn_mul_wide_const(a, b, bits, ins->op == PIR_OP_MUL_WIDE_S, &lo, &hi);
                if (ins->results[0] < ctx->nvals) {
                    ctx->consts[ins->results[0]].is_int = true;
                    ctx->consts[ins->results[0]].bits   = lo & mask;
                }
                if (ins->results[1] < ctx->nvals) {
                    ctx->consts[ins->results[1]].is_int = true;
                    ctx->consts[ins->results[1]].bits   = hi & mask;
                }
            }
            return false;
        }
        if (ins->op == PIR_OP_ROTL || ins->op == PIR_OP_ROTR) {
            uint32_t sh = (uint32_t)(b & (uint64_t)(bits - 1u));
            uint64_t r = a & mask;
            if (sh != 0u) {
                r = (ins->op == PIR_OP_ROTL)
                    ? (((r << sh) | (r >> (bits - sh))) & mask)
                    : (((r >> sh) | (r << (bits - sh))) & mask);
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

static bool eval_int_cmp_u64(PirOpcode op, uint64_t a, uint64_t b, uint32_t bits, uint64_t *out) {
    uint64_t m = mask_bits(bits);
    uint64_t ua = a & m, ub = b & m;
    int64_t sa = sext_bits(ua, bits), sb = sext_bits(ub, bits);
    if (op == PIR_OP_CMP_EQ)   { *out = (ua == ub) ? 1u : 0u; return true; }
    if (op == PIR_OP_CMP_NE)   { *out = (ua != ub) ? 1u : 0u; return true; }
    if (op == PIR_OP_CMP_LT_S) { *out = (sa < sb)  ? 1u : 0u; return true; }
    if (op == PIR_OP_CMP_LE_S) { *out = (sa <= sb) ? 1u : 0u; return true; }
    if (op == PIR_OP_CMP_GT_S) { *out = (sa > sb)  ? 1u : 0u; return true; }
    if (op == PIR_OP_CMP_GE_S) { *out = (sa >= sb) ? 1u : 0u; return true; }
    if (op == PIR_OP_CMP_LT_U) { *out = (ua < ub)  ? 1u : 0u; return true; }
    if (op == PIR_OP_CMP_LE_U) { *out = (ua <= ub) ? 1u : 0u; return true; }
    if (op == PIR_OP_CMP_GT_U) { *out = (ua > ub)  ? 1u : 0u; return true; }
    if (op == PIR_OP_CMP_GE_U) { *out = (ua >= ub) ? 1u : 0u; return true; }
    return false;
}

static bool gvn_cmps_mutually_exclusive(const PirInst *c1, const PirInst *c2) {
    if (c1->operand_count != 2u || c2->operand_count != 2u) return false;
    if (!pir_type_eq(c1->ty, c2->ty)) return false;
    PirOpcode op2 = c2->op;
    if (pir_operand_eq_exact(c1->operands[0], c2->operands[0]) &&
        pir_operand_eq_exact(c1->operands[1], c2->operands[1])) {
        /* same order */
    } else if (pir_operand_eq_exact(c1->operands[0], c2->operands[1]) &&
               pir_operand_eq_exact(c1->operands[1], c2->operands[0])) {
        if (!swap_int_cmp(c2->op, &op2)) return false;
    } else {
        return false;
    }
    PirOpcode op1 = c1->op;
    if ((op1 == PIR_OP_CMP_GT_S && (op2 == PIR_OP_CMP_LT_S || op2 == PIR_OP_CMP_LE_S || op2 == PIR_OP_CMP_EQ)) ||
        (op1 == PIR_OP_CMP_LT_S && (op2 == PIR_OP_CMP_GT_S || op2 == PIR_OP_CMP_GE_S || op2 == PIR_OP_CMP_EQ)) ||
        (op1 == PIR_OP_CMP_GT_U && (op2 == PIR_OP_CMP_LT_U || op2 == PIR_OP_CMP_LE_U || op2 == PIR_OP_CMP_EQ)) ||
        (op1 == PIR_OP_CMP_LT_U && (op2 == PIR_OP_CMP_GT_U || op2 == PIR_OP_CMP_GE_U || op2 == PIR_OP_CMP_EQ)) ||
        (op1 == PIR_OP_CMP_EQ   && (op2 == PIR_OP_CMP_NE || op2 == PIR_OP_CMP_LT_S || op2 == PIR_OP_CMP_GT_S ||
                                    op2 == PIR_OP_CMP_LT_U || op2 == PIR_OP_CMP_GT_U))) {
        return true;
    }
    return false;
}

static PirValueId gvn_lookup_expr(const GvnCtx *ctx, const PirInst *ins, const PirOperand *canon);

static bool gvn_strip_redundant_mask(GvnCtx *ctx, PirOperand op, PirType ty, uint32_t bits,
                                     uint64_t dem_mask, PirOperand *x_out) {
    if (op.kind != PIR_OPER_VAL || op.u.val >= ctx->fn->values.len) return false;
    PirValueId v = resolve_alias(ctx, op.u.val);
    PirInstId did = ctx->fn->values.data[v].def_inst;
    if (did == PIR_INVALID_ID || did >= ctx->fn->insts.len) return false;
    const PirInst *d = &ctx->fn->insts.data[did];
    if (d->op == PIR_OP_AND && d->operand_count == 2u && pir_type_eq(d->ty, ty)) {
        uint64_t mc = 0u;
        if (d->operands[0].kind == PIR_OPER_VAL && get_int_const(ctx, d->operands[1], bits, &mc) &&
            (dem_mask & (~mc)) == 0u) {
            *x_out = d->operands[0];
            x_out->u.val = resolve_alias(ctx, x_out->u.val);
            return true;
        }
        if (d->operands[1].kind == PIR_OPER_VAL && get_int_const(ctx, d->operands[0], bits, &mc) &&
            (dem_mask & (~mc)) == 0u) {
            *x_out = d->operands[1];
            x_out->u.val = resolve_alias(ctx, x_out->u.val);
            return true;
        }
    }
    if (d->op == PIR_OP_ZEXT && d->operand_count == 1u &&
        d->operands[0].kind == PIR_OPER_VAL && pir_type_eq(d->ty, ty)) {
        uint32_t sb = scalar_int_bits(d->operands[0].type);
        if (sb > 0u && sb < bits && (dem_mask & (~mask_bits(sb))) == 0u) {
            PirValueId sv = resolve_alias(ctx, d->operands[0].u.val);
            if (sv < ctx->fn->values.len) {
                PirInstId tdid = ctx->fn->values.data[sv].def_inst;
                if (tdid != PIR_INVALID_ID && tdid < ctx->fn->insts.len) {
                    const PirInst *td = &ctx->fn->insts.data[tdid];
                    if (td->op == PIR_OP_TRUNC && td->operand_count == 1u &&
                        td->operands[0].kind == PIR_OPER_VAL &&
                        pir_type_eq(td->operands[0].type, ty)) {
                        *x_out = td->operands[0];
                        x_out->u.val = resolve_alias(ctx, x_out->u.val);
                        return true;
                    }
                    /* zext.i32(trunc.i8(x:i16)) -> reuse existing zext.i32(x:i16) if already in GVN table. */
                    if (td->op == PIR_OP_TRUNC && td->operand_count == 1u &&
                        td->operands[0].kind == PIR_OPER_VAL) {
                        uint32_t tsb = scalar_int_bits(td->operands[0].type);
                        if (tsb > sb && tsb < bits) {
                            PirOperand zx_op = td->operands[0];
                            zx_op.u.val = resolve_alias(ctx, zx_op.u.val);
                            PirInst zp = pir_make_inst(PIR_OP_ZEXT, ty, 0u, 0u);
                            zp.operand_count = 1u;
                            PirValueId zv = gvn_lookup_expr(ctx, &zp, &zx_op);
                            if (zv != PIR_INVALID_ID) {
                                *x_out = pir_op_val(zv, ty);
                                return true;
                            }
                        }
                    }
                }
            }
        }
    }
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
    if (target && (target->arch == PIR_ARCH_X86_64 || target->arch == PIR_ARCH_I386)) {
        if (op == PIR_OP_SHL || op == PIR_OP_SHR || op == PIR_OP_SAR ||
            (target->caps.has_hw_rot && (op == PIR_OP_ROTL || op == PIR_OP_ROTR))) {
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
    if (target && (target->arch == PIR_ARCH_PPC32 || target->arch == PIR_ARCH_PPC64)) {
        if (op == PIR_OP_SHL || op == PIR_OP_SHR || op == PIR_OP_SAR) {
            return m < (uint64_t)bits;
        }
        if (op == PIR_OP_ADD || op == PIR_OP_ADD_OVF_S || op == PIR_OP_ADD_OVF_U ||
            op == PIR_OP_MUL) {
            int64_t sv = sext_bits(m, bits);
            return sv >= -32768 && sv <= 32767;
        }
        if (op == PIR_OP_SUB || op == PIR_OP_SUB_OVF_S || op == PIR_OP_SUB_OVF_U) {
            int64_t sv = sext_bits(m, bits);
            return sv >= -32767 && sv <= 32768;
        }
        if (op == PIR_OP_AND || op == PIR_OP_OR) {
            return m <= 65535u;
        }
        if (op == PIR_OP_XOR) {
            return m <= 65535u || m == mask_bits(bits);
        }
        if (op >= PIR_OP_CMP_EQ && op <= PIR_OP_CMP_GE_U) {
            if (op == PIR_OP_CMP_LT_U || op == PIR_OP_CMP_LE_U ||
                op == PIR_OP_CMP_GT_U || op == PIR_OP_CMP_GE_U) {
                return m <= 65535u;
            }
            int64_t sv = sext_bits(m, bits);
            return sv >= -32768 && sv <= 32767;
        }
        return false;
    }
    if (target && (target->arch == PIR_ARCH_MIPS32 || target->arch == PIR_ARCH_MIPS64)) {
        if (op == PIR_OP_SHL || op == PIR_OP_SHR || op == PIR_OP_SAR) {
            return m < (uint64_t)bits;
        }
        if (op == PIR_OP_ADD || op == PIR_OP_ADD_OVF_S || op == PIR_OP_ADD_OVF_U) {
            int64_t sv = sext_bits(m, bits);
            return sv >= -32768 && sv <= 32767;
        }
        if (op == PIR_OP_SUB || op == PIR_OP_SUB_OVF_S || op == PIR_OP_SUB_OVF_U) {
            int64_t sv = sext_bits(m, bits);
            return sv >= -32767 && sv <= 32768;
        }
        if (op == PIR_OP_AND || op == PIR_OP_OR || op == PIR_OP_XOR) {
            return m <= 65535u;
        }
        if (op >= PIR_OP_CMP_EQ && op <= PIR_OP_CMP_GE_U) {
            return m == 0u;
        }
        return false;
    }
    if (target && target->arch == PIR_ARCH_S390X) {
        if (op == PIR_OP_SHL || op == PIR_OP_SHR || op == PIR_OP_SAR) {
            return m < (uint64_t)bits;
        }
        if (op == PIR_OP_ADD || op == PIR_OP_SUB || op == PIR_OP_MUL ||
            op == PIR_OP_ADD_OVF_S || op == PIR_OP_ADD_OVF_U ||
            op == PIR_OP_SUB_OVF_S || op == PIR_OP_SUB_OVF_U) {
            int64_t sv = sext_bits(m, bits);
            return sv >= INT32_MIN && sv <= INT32_MAX;
        }
        if (op == PIR_OP_OR || op == PIR_OP_XOR) {
            return m <= 0xFFFFFFFFULL;
        }
        if (op == PIR_OP_AND) {
            if (bits <= 32u) return true;
            uint64_t hi = m >> 32u;
            return hi == 0u || hi == 0xFFFFFFFFULL;
        }
        if (op >= PIR_OP_CMP_EQ && op <= PIR_OP_CMP_GE_U) {
            if (op == PIR_OP_CMP_LT_U || op == PIR_OP_CMP_LE_U ||
                op == PIR_OP_CMP_GT_U || op == PIR_OP_CMP_GE_U) {
                return m <= 0xFFFFFFFFULL;
            }
            int64_t sv = sext_bits(m, bits);
            return sv >= INT32_MIN && sv <= INT32_MAX;
        }
        return false;
    }
    if (target && (target->arch == PIR_ARCH_SPARC32 || target->arch == PIR_ARCH_SPARC64)) {
        if (op == PIR_OP_SHL || op == PIR_OP_SHR || op == PIR_OP_SAR) {
            return m < (uint64_t)bits;
        }
        if (op == PIR_OP_ADD || op == PIR_OP_SUB ||
            op == PIR_OP_ADD_OVF_S || op == PIR_OP_ADD_OVF_U ||
            op == PIR_OP_SUB_OVF_S || op == PIR_OP_SUB_OVF_U ||
            op == PIR_OP_AND || op == PIR_OP_OR || op == PIR_OP_XOR ||
            (op >= PIR_OP_CMP_EQ && op <= PIR_OP_CMP_GE_U)) {
            if (bits < 32u && (op == PIR_OP_AND || op == PIR_OP_OR || op == PIR_OP_XOR)) {
                return m <= 4095u;
            }
            int64_t sv = sext_bits(m, bits);
            return sv >= -4096 && sv <= 4095;
        }
        return false;
    }
    if (target && target->arch == PIR_ARCH_M68K) {
        if (op == PIR_OP_SHL || op == PIR_OP_SHR || op == PIR_OP_SAR) {
            return m < (uint64_t)bits;
        }
        if (op == PIR_OP_ADD || op == PIR_OP_SUB ||
            op == PIR_OP_ADD_OVF_S || op == PIR_OP_ADD_OVF_U ||
            op == PIR_OP_SUB_OVF_S || op == PIR_OP_SUB_OVF_U ||
            op == PIR_OP_AND || op == PIR_OP_OR || op == PIR_OP_XOR ||
            (op >= PIR_OP_CMP_EQ && op <= PIR_OP_CMP_GE_U)) {
            return bits <= 32u;
        }
        return false;
    }
    if (target && target->arch == PIR_ARCH_XTENSA) {
        if (op == PIR_OP_SHL || op == PIR_OP_SHR || op == PIR_OP_SAR) {
            return m < (uint64_t)bits;
        }
        if (op == PIR_OP_ADD || op == PIR_OP_ADD_OVF_S || op == PIR_OP_ADD_OVF_U) {
            int64_t sv = sext_bits(m, bits);
            return (sv >= -128 && sv <= 127) ||
                   ((sv & 255) == 0 && sv >= -32768 && sv <= 32512);
        }
        if (op == PIR_OP_SUB || op == PIR_OP_SUB_OVF_S || op == PIR_OP_SUB_OVF_U) {
            int64_t sv = sext_bits(m, bits);
            return (sv >= -127 && sv <= 128) ||
                   ((sv & 255) == 0 && sv >= -32512 && sv <= 32768);
        }
        if (op == PIR_OP_AND) {
            return m >= 1u && m <= 65535u && (m & (m + 1u)) == 0u;
        }
        if (op >= PIR_OP_CMP_EQ && op <= PIR_OP_CMP_GE_U) {
            return m == 0u;
        }
        return false;
    }
    if (target && (target->arch == PIR_ARCH_MSP430 || target->arch == PIR_ARCH_AVR ||
                   target->arch == PIR_ARCH_PIC18 || target->arch == PIR_ARCH_PIC16 ||
                   target->arch == PIR_ARCH_I8051)) {
        if (op == PIR_OP_SHL || op == PIR_OP_SHR || op == PIR_OP_SAR) {
            return m < (uint64_t)bits;
        }
        if (op == PIR_OP_ADD || op == PIR_OP_SUB ||
            op == PIR_OP_ADD_OVF_S || op == PIR_OP_ADD_OVF_U ||
            op == PIR_OP_SUB_OVF_S || op == PIR_OP_SUB_OVF_U ||
            op == PIR_OP_AND || op == PIR_OP_OR || op == PIR_OP_XOR ||
            (op >= PIR_OP_CMP_EQ && op <= PIR_OP_CMP_GE_U)) {
            return bits <= 16u;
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
        if (op == PIR_OP_SHL || op == PIR_OP_SHR || op == PIR_OP_SAR ||
            (target->caps.has_hw_rot && (op == PIR_OP_ROTL || op == PIR_OP_ROTR))) {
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
    if (op == PIR_OP_SHL || op == PIR_OP_SHR || op == PIR_OP_SAR ||
        (target && target->caps.has_hw_rot && (op == PIR_OP_ROTL || op == PIR_OP_ROTR))) {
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
    bool is_i386  = (arch == PIR_ARCH_I386);
    bool is_rv_la = (arch == PIR_ARCH_RV32 || arch == PIR_ARCH_RV64 || arch == PIR_ARCH_LOONGARCH64);
    bool is_t2    = (arch == PIR_ARCH_THUMB2);
    bool is_arm32 = (arch == PIR_ARCH_ARM32);
    bool is_t1    = (arch == PIR_ARCH_THUMB1);
    bool is_ppc   = (arch == PIR_ARCH_PPC32 || arch == PIR_ARCH_PPC64);
    bool is_mips  = (arch == PIR_ARCH_MIPS32 || arch == PIR_ARCH_MIPS64);
    bool is_s390x = (arch == PIR_ARCH_S390X);
    bool is_sparc = (arch == PIR_ARCH_SPARC32 || arch == PIR_ARCH_SPARC64);
    bool is_m68k  = (arch == PIR_ARCH_M68K);
    bool is_xt    = (arch == PIR_ARCH_XTENSA);
    bool is_msp   = (arch == PIR_ARCH_MSP430 || arch == PIR_ARCH_I8051);
    bool is_avr   = (arch == PIR_ARCH_AVR || arch == PIR_ARCH_PIC18 || arch == PIR_ARCH_PIC16);
    if (ins->op == PIR_OP_INTTOPTR && ins->operand_count == 1u &&
        ins->operands[0].kind == PIR_OPER_VAL) {
        uint32_t sbits = scalar_int_bits(ins->operands[0].type);
        uint64_t cv = 0u;
        if (sbits > 0u && get_int_const(ctx, ins->operands[0], sbits, &cv) && (cv & mask_bits(sbits)) == 0u) {
            ins->operands[0] = make_canon_imm(0u, sbits, ins->operands[0].type);
        }
        return;
    }

    if (ins->operand_count != 2u) return;

    if (ins->op == PIR_OP_STORE &&
        (is_x64 || is_i386 || is_rv_la || is_mips || is_sparc || is_m68k || is_msp)) {
        uint32_t sbits = scalar_int_bits(ins->ty);
        uint64_t sv = 0u;
        if (sbits > 0u && ins->operands[0].kind == PIR_OPER_VAL &&
            get_int_const(ctx, ins->operands[0], sbits, &sv)) {
            if (is_x64 || is_i386 || is_m68k) {
                if (sbits <= 32u || ((int64_t)sv >= INT32_MIN && (int64_t)sv <= INT32_MAX)) {
                    ins->operands[0] = make_canon_imm(sv, sbits, ins->ty);
                }
            } else if (is_msp) {
                if (sbits <= 16u) {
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
            bool fits = (is_x64 || is_i386) ? (soff >= INT32_MIN && soff <= INT32_MAX)
                      : is_rv_la            ? (soff >= -2048 && soff <= 2047)
                      : is_t2               ? (soff >= -255 && soff <= 4095)
                      : is_arm32            ? (soff >= -4095 && soff <= 4095)
                      : is_t1               ? (soff >= 0 && soff <= 124)
                      : (is_ppc || is_mips || is_m68k || is_msp || is_avr)
                                            ? (soff >= -32768 && soff <= 32767)
                      : is_s390x            ? (soff >= -524288 && soff <= 524287)
                      : is_sparc            ? (soff >= -4096 && soff <= 4095)
                      : is_xt               ? (soff >= -128 && soff <= 1020)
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
                         ((is_x64 || is_i386 || is_ppc || is_s390x) && ins->op == PIR_OP_MUL) ||
                         ins->op == PIR_OP_ADD_OVF_S || ins->op == PIR_OP_ADD_OVF_U ||
                         ins->op == PIR_OP_SUB_OVF_S || ins->op == PIR_OP_SUB_OVF_U ||
                         ins->op == PIR_OP_AND || ins->op == PIR_OP_OR || ins->op == PIR_OP_XOR ||
                         ins->op == PIR_OP_SHL || ins->op == PIR_OP_SHR || ins->op == PIR_OP_SAR ||
                         ins->op == PIR_OP_ROTL || ins->op == PIR_OP_ROTR);
    if (!is_cmp && !is_arith_imm) return;

    uint64_t ca = 0u, cb = 0u;
    bool has_a = (ins->operands[0].kind == PIR_OPER_VAL) && get_int_const(ctx, ins->operands[0], bits, &ca);
    bool has_b = (ins->operands[1].kind == PIR_OPER_VAL) && get_int_const(ctx, ins->operands[1], bits, &cb);
    uint64_t imask = mask_bits(bits);

    /* Fold 0 into sub(0, x) so ISel emits unary `neg` / `rsb #0` / `sub zero, x`. */
    if ((is_x64 || is_i386 || is_rv_la || is_t2 || is_arm32 || is_t1 ||
         is_ppc || is_mips || is_s390x || is_sparc || is_m68k) &&
        ins->op == PIR_OP_SUB && !has_ovf_flag(ins->flags) &&
        has_a && (ca & imask) == 0u && ins->operands[1].kind == PIR_OPER_VAL) {
        ins->operands[0] = make_canon_imm(0u, bits, ins->ty);
        return;
    }

    /* Rewrite wrap/unflagged add(x, -k) -> sub(x, k) and sub(x, -k) -> add(x, k)
     * when 1 <= k <= max_k so small negative offsets use positive immediate instructions
     * on unsigned-immediate architectures (ARM64, Thumb-2, ARM32, Thumb-1). */
    if ((arch == PIR_ARCH_ARM64 || is_t2 || is_arm32 || is_t1) &&
        !has_ovf_flag(ins->flags) && (ins->op == PIR_OP_ADD || ins->op == PIR_OP_SUB)) {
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

static uint64_t gvn_known_zero_bits_rec(const GvnCtx *ctx, PirOperand op, uint32_t bits, int depth,
                                        PirValueId assume_v, uint64_t assume_kz) {
    if (bits == 0u || bits > 64u || depth > 5) return 0u;
    uint64_t tmask = mask_bits(bits);
    uint64_t cv = 0u;
    if (get_int_const(ctx, op, bits, &cv)) {
        return (~cv) & tmask;
    }
    if (op.kind != PIR_OPER_VAL) return 0u;

    PirValueId v = op.u.val;
    uint32_t steps = 0u;
    while (v < ctx->nvals && ctx->alias[v] != PIR_INVALID_ID && steps < 16u) {
        v = ctx->alias[v];
        steps++;
    }
    if (v == assume_v && assume_v != PIR_INVALID_ID) {
        return assume_kz & tmask;
    }
    if (v < ctx->nvals && ctx->consts[v].is_int) {
        return (~ctx->consts[v].bits) & tmask;
    }
    if (v >= ctx->fn->values.len) return 0u;
    PirInstId did = ctx->fn->values.data[v].def_inst;
    if (did == PIR_INVALID_ID) {
        /* 1-step inductive known-zero invariant for 2-predecessor block parameters. */
        PirBlockId db = ctx->fn->values.data[v].def_block;
        uint32_t pidx = ctx->fn->values.data[v].param_index;
        if (assume_v == PIR_INVALID_ID && depth <= 1 && ctx->cfg &&
            db < ctx->fn->blocks.len && pidx < ctx->fn->blocks.data[db].params.len &&
            ctx->fn->blocks.data[db].params.data[pidx] == v &&
            ctx->cfg->preds[db].len == 2u) {
            PirOperand incs[2];
            uint32_t found = 0u;
            bool bad = false;
            for (uint32_t pi = 0u; pi < 2u && !bad; ++pi) {
                PirBlockId pb = ctx->cfg->preds[db].data[pi];
                const PirBlock *pblk = &ctx->fn->blocks.data[pb];
                if (pblk->insts.len == 0u) { bad = true; break; }
                const PirInst *term = &ctx->fn->insts.data[pblk->insts.data[pblk->insts.len - 1u]];
                uint32_t nt = (term->op == PIR_OP_JMP) ? 1u
                            : (term->op == PIR_OP_BR || term->op == PIR_OP_INVOKE ||
                               term->op == PIR_OP_INVOKE_INDIRECT) ? 2u : 0u;
                for (uint32_t ti = 0u; ti < nt; ++ti) {
                    if (term->targets[ti].target == db) {
                        if (pidx < term->targets[ti].arg_count && found < 2u) {
                            incs[found++] = term->targets[ti].args[pidx];
                        } else {
                            bad = true;
                        }
                    }
                }
                if (term->op == PIR_OP_SWITCH) { bad = true; }
            }
            if (!bad && found == 2u) {
                for (uint32_t init_i = 0u; init_i < 2u; ++init_i) {
                    uint32_t back_i = 1u - init_i;
                    uint64_t m0 = gvn_known_zero_bits_rec(ctx, incs[init_i], bits, depth + 1, v, 0u);
                    if (m0 == 0u) continue;
                    uint64_t m1 = gvn_known_zero_bits_rec(ctx, incs[back_i], bits, depth + 1, v, m0);
                    uint64_t m = m0 & m1;
                    if (m == m0) return m & tmask;
                    if (m != 0u) {
                        uint64_t m2 = gvn_known_zero_bits_rec(ctx, incs[back_i], bits, depth + 1, v, m);
                        if ((m2 & m) == m) return m & tmask;
                    }
                }
            }
        }
        return 0u;
    }
    if (did >= ctx->fn->insts.len) return 0u;
    const PirInst *d = &ctx->fn->insts.data[did];

    if (d->op == PIR_OP_ZEXT && d->operand_count == 1u) {
        uint32_t sb = scalar_int_bits(d->operands[0].type);
        if (sb > 0u && sb < bits) {
            uint64_t hi = (~mask_bits(sb)) & tmask;
            uint64_t lo = gvn_known_zero_bits_rec(ctx, d->operands[0], sb, depth + 1, assume_v, assume_kz) & mask_bits(sb);
            return (hi | lo) & tmask;
        }
        return 0u;
    }
    if (d->op == PIR_OP_TRUNC && d->operand_count == 1u) {
        uint32_t sb = scalar_int_bits(d->operands[0].type);
        if (sb > bits && sb <= 64u) {
            return gvn_known_zero_bits_rec(ctx, d->operands[0], sb, depth + 1, assume_v, assume_kz) & tmask;
        }
        return 0u;
    }
    if (d->op == PIR_OP_AND && d->operand_count == 2u) {
        uint64_t z0 = gvn_known_zero_bits_rec(ctx, d->operands[0], bits, depth + 1, assume_v, assume_kz);
        uint64_t z1 = gvn_known_zero_bits_rec(ctx, d->operands[1], bits, depth + 1, assume_v, assume_kz);
        return (z0 | z1) & tmask;
    }
    if ((d->op == PIR_OP_OR || d->op == PIR_OP_XOR) && d->operand_count == 2u) {
        uint64_t z0 = gvn_known_zero_bits_rec(ctx, d->operands[0], bits, depth + 1, assume_v, assume_kz);
        uint64_t z1 = gvn_known_zero_bits_rec(ctx, d->operands[1], bits, depth + 1, assume_v, assume_kz);
        return (z0 & z1) & tmask;
    }
    if (d->op == PIR_OP_SHR && d->operand_count == 2u) {
        uint64_t sh = 0u;
        if (get_int_const(ctx, d->operands[1], bits, &sh)) {
            if (sh == 0u) {
                return gvn_known_zero_bits_rec(ctx, d->operands[0], bits, depth + 1, assume_v, assume_kz) & tmask;
            }
            if (sh < (uint64_t)bits) {
                uint64_t az = gvn_known_zero_bits_rec(ctx, d->operands[0], bits, depth + 1, assume_v, assume_kz);
                uint64_t top = (~mask_bits(bits - (uint32_t)sh)) & tmask;
                return ((az >> sh) | top) & tmask;
            }
        }
        return 0u;
    }
    if (d->op == PIR_OP_SHL && d->operand_count == 2u) {
        uint64_t sh = 0u;
        if (get_int_const(ctx, d->operands[1], bits, &sh)) {
            if (sh == 0u) {
                return gvn_known_zero_bits_rec(ctx, d->operands[0], bits, depth + 1, assume_v, assume_kz) & tmask;
            }
            if (sh < (uint64_t)bits) {
                uint64_t az = gvn_known_zero_bits_rec(ctx, d->operands[0], bits, depth + 1, assume_v, assume_kz);
                uint64_t bot = mask_bits((uint32_t)sh);
                return ((az << sh) | bot) & tmask;
            }
        }
        return 0u;
    }
    if (d->op == PIR_OP_SELECT && d->operand_count == 3u) {
        uint64_t z1 = gvn_known_zero_bits_rec(ctx, d->operands[1], bits, depth + 1, assume_v, assume_kz);
        uint64_t z2 = gvn_known_zero_bits_rec(ctx, d->operands[2], bits, depth + 1, assume_v, assume_kz);
        return (z1 & z2) & tmask;
    }
    if (d->ty.kind == PIR_TYPE_SCALAR && is_bool_producing_op(d->op)) {
        return (~UINT64_C(1)) & tmask;
    }
    return 0u;
}

static uint64_t gvn_known_zero_bits_op(const GvnCtx *ctx, PirOperand op, uint32_t bits, int depth) {
    return gvn_known_zero_bits_rec(ctx, op, bits, depth, PIR_INVALID_ID, 0u);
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

static void gvn_grow_vals(GvnCtx *ctx);
static PirValueId gvn_lookup_expr(const GvnCtx *ctx, const PirInst *ins, const PirOperand *canon);
static void gvn_insert_entry(GvnCtx *ctx, const PirInst *ins, const PirOperand *canon, PirValueId val_id);
static PirInstId gvn_insert_inst_before(GvnCtx *ctx, PirBlockId b, uint32_t *j_io, PirInst new_ins);

static bool gvn_extract_and_pow2(GvnCtx *ctx, PirValueId v, PirType ty, uint32_t bits,
                                 PirOperand *x_out, uint32_t *k_out) {
    v = resolve_alias(ctx, v);
    if (v >= ctx->fn->values.len) return false;
    PirInstId did = ctx->fn->values.data[v].def_inst;
    if (did == PIR_INVALID_ID || did >= ctx->fn->insts.len) return false;
    const PirInst *d = &ctx->fn->insts.data[did];
    if (d->op != PIR_OP_AND || d->operand_count != 2u || !pir_type_eq(d->ty, ty)) return false;
    PirOperand xop;
    uint64_t mc = 0u;
    if (d->operands[0].kind == PIR_OPER_VAL && get_int_const(ctx, d->operands[1], bits, &mc)) {
        xop = d->operands[0];
    } else if (d->operands[1].kind == PIR_OPER_VAL && get_int_const(ctx, d->operands[0], bits, &mc)) {
        xop = d->operands[1];
    } else {
        return false;
    }
    if (mc == 0u || (mc & (mc - 1u)) != 0u) return false;
    uint32_t k = 0u;
    while ((mc >> k) > 1u) k++;
    if (k >= bits) return false;
    xop.u.val = resolve_alias(ctx, xop.u.val);
    if (xop.u.val >= ctx->fn->values.len || !pir_type_eq(ctx->fn->values.data[xop.u.val].type, ty)) {
        return false;
    }
    xop.type = ty;
    *x_out = xop;
    *k_out = k;
    return true;
}

static bool gvn_extract_and_const(GvnCtx *ctx, PirValueId v, PirType ty, uint32_t bits,
                                  PirOperand *x_out, uint64_t *c_out, PirOperand *cop_out) {
    v = resolve_alias(ctx, v);
    if (v >= ctx->fn->values.len) return false;
    PirInstId did = ctx->fn->values.data[v].def_inst;
    if (did == PIR_INVALID_ID || did >= ctx->fn->insts.len) return false;
    const PirInst *d = &ctx->fn->insts.data[did];
    if (d->op != PIR_OP_AND || d->operand_count != 2u || !pir_type_eq(d->ty, ty)) return false;
    PirOperand xop, cop;
    uint64_t mc = 0u;
    if (d->operands[0].kind == PIR_OPER_VAL && get_int_const(ctx, d->operands[1], bits, &mc)) {
        xop = d->operands[0]; cop = d->operands[1];
    } else if (d->operands[1].kind == PIR_OPER_VAL && get_int_const(ctx, d->operands[0], bits, &mc)) {
        xop = d->operands[1]; cop = d->operands[0];
    } else {
        return false;
    }
    xop.u.val = resolve_alias(ctx, xop.u.val);
    if (xop.u.val >= ctx->fn->values.len) return false;
    if (cop.kind == PIR_OPER_VAL) cop.u.val = resolve_alias(ctx, cop.u.val);
    *x_out = xop;
    *c_out = mc;
    *cop_out = cop;
    return true;
}

static bool gvn_extract_range_bound(GvnCtx *ctx, const PirInst *c,
                                    PirOperand *x_out, PirType *ty_out, uint32_t *bits_out,
                                    uint64_t *bound_out, bool *is_lo_out, bool *is_signed_out) {
    if (c->operand_count != 2u || c->ty.kind != PIR_TYPE_SCALAR ||
        c->ty.u.scalar == PIR_SCALAR_IPTR) return false;
    uint32_t xb = scalar_int_bits(c->ty);
    if (xb != 8u && xb != 16u && xb != 32u && xb != 64u) return false;

    PirOpcode op = c->op;
    PirOperand xop;
    uint64_t kv = 0u;
    if (c->operands[0].kind == PIR_OPER_VAL && get_int_const(ctx, c->operands[1], xb, &kv)) {
        xop = c->operands[0];
    } else if (c->operands[1].kind == PIR_OPER_VAL && get_int_const(ctx, c->operands[0], xb, &kv) &&
               swap_int_cmp(c->op, &op)) {
        xop = c->operands[1];
    } else {
        return false;
    }
    xop.u.val = resolve_alias(ctx, xop.u.val);
    if (xop.u.val >= ctx->fn->values.len || !pir_type_eq(ctx->fn->values.data[xop.u.val].type, c->ty)) {
        return false;
    }
    xop.type = c->ty;

    uint64_t xm = mask_bits(xb);
    int64_t smin = (xb == 64u) ? INT64_MIN : -(INT64_C(1) << (xb - 1u));
    int64_t smax = (xb == 64u) ? INT64_MAX : ((INT64_C(1) << (xb - 1u)) - 1);
    int64_t sk = sext_bits(kv, xb);
    uint64_t uk = kv & xm;

    bool is_lo = false, is_signed = false;
    uint64_t bound = 0u;
    if (op == PIR_OP_CMP_GE_S) {
        is_lo = true; is_signed = true; bound = (uint64_t)sk & xm;
    } else if (op == PIR_OP_CMP_GT_S) {
        if (sk >= smax) return false;
        is_lo = true; is_signed = true; bound = (uint64_t)(sk + 1) & xm;
    } else if (op == PIR_OP_CMP_LE_S) {
        is_lo = false; is_signed = true; bound = (uint64_t)sk & xm;
    } else if (op == PIR_OP_CMP_LT_S) {
        if (sk <= smin) return false;
        is_lo = false; is_signed = true; bound = (uint64_t)(sk - 1) & xm;
    } else if (op == PIR_OP_CMP_GE_U) {
        is_lo = true; is_signed = false; bound = uk;
    } else if (op == PIR_OP_CMP_GT_U) {
        if (uk >= xm) return false;
        is_lo = true; is_signed = false; bound = uk + 1u;
    } else if (op == PIR_OP_CMP_LE_U) {
        is_lo = false; is_signed = false; bound = uk;
    } else if (op == PIR_OP_CMP_LT_U) {
        if (uk == 0u) return false;
        is_lo = false; is_signed = false; bound = uk - 1u;
    } else {
        return false;
    }

    *x_out = xop;
    *ty_out = c->ty;
    *bits_out = xb;
    *bound_out = bound;
    *is_lo_out = is_lo;
    *is_signed_out = is_signed;
    return true;
}

/* Returns true if the instruction was completely replaced via alias[] or rewritten to const. */
static bool try_simplify_identity(GvnCtx *ctx, PirBlockId blk_id, uint32_t *j_io, PirInstId iid) {
    PirInst *ins = &ctx->fn->insts.data[iid];
    PirValueId res = ins->results[0];
    if (res == PIR_INVALID_ID || ins->results[1] != PIR_INVALID_ID) return false;
    PirType i8_ty = pir_type_scalar(PIR_SCALAR_I8);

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
                /* trunc.iN(op(masked_x, y)) -> trunc.iN(op(x, y)) when mask preserves low N bits. */
                if (ins->op == PIR_OP_TRUNC &&
                    (d->op == PIR_OP_XOR || d->op == PIR_OP_OR || d->op == PIR_OP_AND ||
                     d->op == PIR_OP_ADD || d->op == PIR_OP_SUB || d->op == PIR_OP_MUL) &&
                    d->operand_count == 2u && !has_ovf_flag(d->flags) &&
                    d->ty.kind == PIR_TYPE_SCALAR && d->ty.u.scalar != PIR_SCALAR_IPTR) {
                    uint32_t sbits = scalar_int_bits(d->ty);
                    uint64_t dmask = mask_bits(dst_bits);
                    if (sbits > dst_bits) {
                        PirOperand n0 = d->operands[0], n1 = d->operands[1];
                        bool ch0 = gvn_strip_redundant_mask(ctx, n0, d->ty, sbits, dmask, &n0);
                        bool ch1 = gvn_strip_redundant_mask(ctx, n1, d->ty, sbits, dmask, &n1);
                        if (ch0 || ch1) {
                            PirType dty = d->ty;
                            PirOpcode dop = d->op;
                            uint32_t dflags = d->flags;
                            uint32_t sline = ins->src_line, sloc = ins->loc_idx;
                            PirInst np = pir_make_inst(dop, dty, sline, sloc);
                            np.flags = dflags;
                            np.operand_count = 2u;
                            PirOperand nops[2] = { n0, n1 };
                            if (is_commutative(&np) && op_less(nops[1], nops[0])) {
                                PirOperand t = nops[0]; nops[0] = nops[1]; nops[1] = t;
                            }
                            PirValueId nv = gvn_lookup_expr(ctx, &np, nops);
                            if (nv == PIR_INVALID_ID) {
                                nv = pir_fn_new_val(ctx->mod, ctx->fn, "dem_op", dty, blk_id, PIR_INVALID_ID, 0u);
                                gvn_grow_vals(ctx);
                                np.operands    = pir_alloc_ops(ctx->mod, 2u);
                                np.operands[0] = nops[0];
                                np.operands[1] = nops[1];
                                np.results[0]  = nv;
                                gvn_insert_inst_before(ctx, blk_id, j_io, np);
                                gvn_insert_entry(ctx, &np, nops, nv);
                            }
                            ins = &ctx->fn->insts.data[iid];
                            ins->operands[0] = pir_op_val(nv, dty);
                            return false;
                        }
                    }
                }
                /* zext.iM(select.iN(c, a, b)) -> select.iM(c, zext(a), zext(b)) when at least one arm
                 * is trunc.iN(wide_val_with_zero_hi) or const, exposing select-through-shift folds. */
                if (ins->op == PIR_OP_ZEXT && d->op == PIR_OP_SELECT && d->operand_count == 3u &&
                    src_bits > 0u && src_bits < dst_bits &&
                    ins->ty.u.scalar != PIR_SCALAR_IPTR) {
                    uint64_t smask = mask_bits(src_bits);
                    uint64_t dmask = mask_bits(dst_bits);
                    PirOperand zarms[2];
                    bool can_push = true;
                    bool simplifies = false;
                    for (int ai = 0; ai < 2; ++ai) {
                        PirOperand ao = d->operands[1 + ai];
                        uint64_t ac = 0u;
                        if (get_int_const(ctx, ao, src_bits, &ac)) {
                            zarms[ai] = make_canon_imm(ac & smask, dst_bits, ins->ty);
                            simplifies = true;
                        } else if (ao.kind == PIR_OPER_VAL && ao.u.val < ctx->fn->values.len) {
                            PirValueId av = resolve_alias(ctx, ao.u.val);
                            PirInstId adid = ctx->fn->values.data[av].def_inst;
                            if (adid != PIR_INVALID_ID && adid < ctx->fn->insts.len &&
                                ctx->fn->insts.data[adid].op == PIR_OP_TRUNC &&
                                ctx->fn->insts.data[adid].operand_count == 1u &&
                                ctx->fn->insts.data[adid].operands[0].kind == PIR_OPER_VAL &&
                                pir_type_eq(ctx->fn->insts.data[adid].operands[0].type, ins->ty)) {
                                PirOperand inner_op = ctx->fn->insts.data[adid].operands[0];
                                uint64_t kz = gvn_known_zero_bits_op(ctx, inner_op, dst_bits, 0);
                                if (((~smask) & dmask & (~kz)) == 0u) {
                                    inner_op.u.val = resolve_alias(ctx, inner_op.u.val);
                                    zarms[ai] = inner_op;
                                    simplifies = true;
                                    continue;
                                }
                            }
                            /* Otherwise reuse existing zext(av) or materialize zext(av). */
                            PirOperand a_val = pir_op_val(av, d->ty);
                            PirInst zp = pir_make_inst(PIR_OP_ZEXT, ins->ty, 0u, 0u);
                            zp.operand_count = 1u;
                            PirValueId zv = gvn_lookup_expr(ctx, &zp, &a_val);
                            if (zv != PIR_INVALID_ID) {
                                zarms[ai] = pir_op_val(zv, ins->ty);
                            } else {
                                zarms[ai] = a_val; /* marker: needs zext if we commit */
                            }
                        } else {
                            can_push = false;
                            break;
                        }
                    }
                    if (can_push && simplifies) {
                        PirType dty = ins->ty;
                        PirOperand cond_op = d->operands[0];
                        uint32_t sline = ins->src_line, sloc = ins->loc_idx;
                        for (int ai = 0; ai < 2; ++ai) {
                            if (zarms[ai].kind == PIR_OPER_VAL && !pir_type_eq(zarms[ai].type, dty)) {
                                PirValueId zv = pir_fn_new_val(ctx->mod, ctx->fn, "zsel", dty, blk_id, PIR_INVALID_ID, 0u);
                                gvn_grow_vals(ctx);
                                PirInst zi = pir_make_inst(PIR_OP_ZEXT, dty, sline, sloc);
                                zi.operand_count = 1u;
                                zi.operands = pir_alloc_ops(ctx->mod, 1u);
                                zi.operands[0] = zarms[ai];
                                zi.results[0] = zv;
                                gvn_insert_inst_before(ctx, blk_id, j_io, zi);
                                gvn_insert_entry(ctx, &zi, &zarms[ai], zv);
                                zarms[ai] = pir_op_val(zv, dty);
                            }
                        }
                        ins = &ctx->fn->insts.data[iid];
                        ins->op            = PIR_OP_SELECT;
                        ins->flags         = PIR_FLAG_NONE;
                        ins->operands      = pir_alloc_ops(ctx->mod, 3u);
                        ins->operands[0]   = cond_op;
                        ins->operands[1]   = zarms[0];
                        ins->operands[2]   = zarms[1];
                        ins->operand_count = 3u;
                        return false;
                    }
                }
                if (ins->op == PIR_OP_ZEXT && d->op == PIR_OP_TRUNC &&
                    d->operand_count == 1u && d->operands[0].kind == PIR_OPER_VAL &&
                    pir_type_eq(d->operands[0].type, ins->ty)) {
                    uint32_t mid_bits = scalar_int_bits(d->ty);
                    PirValueId xv = resolve_alias(ctx, d->operands[0].u.val);
                    if (mid_bits > 0u && mid_bits < dst_bits && xv < ctx->nvals) {
                        uint64_t mid_mask = mask_bits(mid_bits);
                        uint64_t dst_mask = mask_bits(dst_bits);
                        uint64_t kz = gvn_known_zero_bits_op(ctx, d->operands[0], dst_bits, 0);
                        if (((~mid_mask) & dst_mask & (~kz)) == 0u) {
                            ctx->alias[res] = xv;
                            return true;
                        }
                    }
                }
                /* zext.iN(cmp_ne.iN(and.iN(x, 1<<k), 0)) -> (x >> k) [& 1] */
                if (ins->op == PIR_OP_ZEXT && ins->ty.u.scalar != PIR_SCALAR_IPTR &&
                    d->op == PIR_OP_CMP_NE && d->operand_count == 2u && pir_type_eq(d->ty, ins->ty)) {
                    uint64_t zc = 0u;
                    PirValueId and_v = PIR_INVALID_ID;
                    if (d->operands[0].kind == PIR_OPER_VAL && get_int_const(ctx, d->operands[1], dst_bits, &zc) && zc == 0u) {
                        and_v = resolve_alias(ctx, d->operands[0].u.val);
                    } else if (d->operands[1].kind == PIR_OPER_VAL && get_int_const(ctx, d->operands[0], dst_bits, &zc) && zc == 0u) {
                        and_v = resolve_alias(ctx, d->operands[1].u.val);
                    }
                    PirOperand xop;
                    uint32_t k = 0u;
                    if (and_v != PIR_INVALID_ID && gvn_extract_and_pow2(ctx, and_v, ins->ty, dst_bits, &xop, &k)) {
                        if (k == 0u) {
                            ctx->alias[res] = and_v;
                            return true;
                        }
                        PirType dty = ins->ty;
                        uint32_t sline = ins->src_line, sloc = ins->loc_idx;
                        bool top_zero = ((((~gvn_known_zero_bits_op(ctx, xop, dst_bits, 0)) & mask_bits(dst_bits)) >> k) <= 1u);
                        if (top_zero) {
                            ins->op            = PIR_OP_SHR;
                            ins->flags         = PIR_FLAG_MASK;
                            ins->operands      = pir_alloc_ops(ctx->mod, 2u);
                            ins->operands[0]   = xop;
                            ins->operands[1]   = pir_op_imm_i(k, false, dty);
                            ins->operand_count = 2u;
                            return false;
                        }
                        PirValueId sh_v = pir_fn_new_val(ctx->mod, ctx->fn, "bit_sh", dty, blk_id, PIR_INVALID_ID, 0u);
                        gvn_grow_vals(ctx);
                        PirInst sh_ins = pir_make_inst(PIR_OP_SHR, dty, sline, sloc);
                        sh_ins.flags         = PIR_FLAG_MASK;
                        sh_ins.operand_count = 2u;
                        sh_ins.operands      = pir_alloc_ops(ctx->mod, 2u);
                        sh_ins.operands[0]   = xop;
                        sh_ins.operands[1]   = pir_op_imm_i(k, false, dty);
                        sh_ins.results[0]    = sh_v;
                        gvn_insert_inst_before(ctx, blk_id, j_io, sh_ins);
                        ins = &ctx->fn->insts.data[iid];
                        ins->op            = PIR_OP_AND;
                        ins->flags         = PIR_FLAG_NONE;
                        ins->operands      = pir_alloc_ops(ctx->mod, 2u);
                        ins->operands[0]   = pir_op_val(sh_v, dty);
                        ins->operands[1]   = pir_op_imm_i(1u, false, dty);
                        ins->operand_count = 2u;
                        return false;
                    }
                }
                /* sext(x) -> zext(x) when x is provably non-negative (MSB known 0). */
                if (ins->op == PIR_OP_SEXT && src_bits > 0u && src_bits < dst_bits &&
                    (gvn_is_known_nonneg(ctx, d, src_bits) ||
                     ((gvn_known_zero_bits_op(ctx, ins->operands[0], src_bits, 0) >> (src_bits - 1u)) & 1u) != 0u)) {
                    ins->op = PIR_OP_ZEXT;
                    return false;
                }
            }
        }
    }

    /* Signed-zero compare folding for provably non-negative operands (MSB known 0). */
    if ((ins->op == PIR_OP_CMP_LT_S || ins->op == PIR_OP_CMP_LE_S ||
         ins->op == PIR_OP_CMP_GT_S || ins->op == PIR_OP_CMP_GE_S) &&
        ins->operand_count == 2u && ins->ty.kind == PIR_TYPE_SCALAR &&
        ins->ty.u.scalar != PIR_SCALAR_IPTR) {
        uint32_t cbits = scalar_int_bits(ins->ty);
        if (cbits > 1u) {
            uint64_t sign_bit = UINT64_C(1) << (cbits - 1u);
            uint64_t zc = 0u;
            if (get_int_const(ctx, ins->operands[1], cbits, &zc) && zc == 0u &&
                (gvn_known_zero_bits_op(ctx, ins->operands[0], cbits, 0) & sign_bit) != 0u) {
                if (ins->op == PIR_OP_CMP_LT_S) { rewrite_to_const_int(ctx, ins, 0u, i8_ty); return true; }
                if (ins->op == PIR_OP_CMP_GE_S) { rewrite_to_const_int(ctx, ins, 1u, i8_ty); return true; }
                ins->op = (ins->op == PIR_OP_CMP_LE_S) ? PIR_OP_CMP_EQ : PIR_OP_CMP_NE;
            } else if (get_int_const(ctx, ins->operands[0], cbits, &zc) && zc == 0u &&
                       (gvn_known_zero_bits_op(ctx, ins->operands[1], cbits, 0) & sign_bit) != 0u) {
                if (ins->op == PIR_OP_CMP_GT_S) { rewrite_to_const_int(ctx, ins, 0u, i8_ty); return true; }
                if (ins->op == PIR_OP_CMP_LE_S) { rewrite_to_const_int(ctx, ins, 1u, i8_ty); return true; }
                ins->op = (ins->op == PIR_OP_CMP_GE_S) ? PIR_OP_CMP_EQ : PIR_OP_CMP_NE;
            }
        }
    }

    /* Unsigned-zero and known-bounds compare folding. */
    if ((ins->op == PIR_OP_CMP_LT_U || ins->op == PIR_OP_CMP_LE_U ||
         ins->op == PIR_OP_CMP_GT_U || ins->op == PIR_OP_CMP_GE_U) &&
        ins->operand_count == 2u && ins->ty.kind == PIR_TYPE_SCALAR) {
        uint32_t cbits = scalar_int_bits(ins->ty);
        if (cbits > 0u) {
            uint64_t ua = 0u, ub = 0u;
            bool has_ua = get_int_const(ctx, ins->operands[0], cbits, &ua);
            bool has_ub = get_int_const(ctx, ins->operands[1], cbits, &ub);
            if (has_ub && ub == 0u) {
                if (ins->op == PIR_OP_CMP_LT_U) { rewrite_to_const_int(ctx, ins, 0u, i8_ty); return true; }
                if (ins->op == PIR_OP_CMP_GE_U) { rewrite_to_const_int(ctx, ins, 1u, i8_ty); return true; }
                ins->op = (ins->op == PIR_OP_CMP_LE_U) ? PIR_OP_CMP_EQ : PIR_OP_CMP_NE;
            } else if (has_ua && ua == 0u) {
                if (ins->op == PIR_OP_CMP_GT_U) { rewrite_to_const_int(ctx, ins, 0u, i8_ty); return true; }
                if (ins->op == PIR_OP_CMP_LE_U) { rewrite_to_const_int(ctx, ins, 1u, i8_ty); return true; }
                ins->op = (ins->op == PIR_OP_CMP_GE_U) ? PIR_OP_CMP_EQ : PIR_OP_CMP_NE;
            } else if (ins->ty.u.scalar != PIR_SCALAR_IPTR) {
                uint64_t cmask = mask_bits(cbits);
                if (has_ub) {
                    uint64_t max_u = (~gvn_known_zero_bits_op(ctx, ins->operands[0], cbits, 0)) & cmask;
                    if (max_u < ub) {
                        uint64_t fv = (ins->op == PIR_OP_CMP_LT_U || ins->op == PIR_OP_CMP_LE_U) ? 1u : 0u;
                        rewrite_to_const_int(ctx, ins, fv, i8_ty);
                        return true;
                    }
                    if (max_u <= ub && (ins->op == PIR_OP_CMP_LE_U || ins->op == PIR_OP_CMP_GT_U)) {
                        rewrite_to_const_int(ctx, ins, (ins->op == PIR_OP_CMP_LE_U) ? 1u : 0u, i8_ty);
                        return true;
                    }
                } else if (has_ua) {
                    uint64_t max_u = (~gvn_known_zero_bits_op(ctx, ins->operands[1], cbits, 0)) & cmask;
                    if (max_u < ua) {
                        uint64_t fv = (ins->op == PIR_OP_CMP_GT_U || ins->op == PIR_OP_CMP_GE_U) ? 1u : 0u;
                        rewrite_to_const_int(ctx, ins, fv, i8_ty);
                        return true;
                    }
                    if (max_u <= ua && (ins->op == PIR_OP_CMP_GE_U || ins->op == PIR_OP_CMP_LT_U)) {
                        rewrite_to_const_int(ctx, ins, (ins->op == PIR_OP_CMP_GE_U) ? 1u : 0u, i8_ty);
                        return true;
                    }
                }
            }
        }
    }

    /* Fold cmp(select(c, K1, K2), K) and 3-way cmp(select(c1, K1, select(c2, K2, K3)), K). */
    if (ins->op >= PIR_OP_CMP_EQ && ins->op <= PIR_OP_CMP_GE_U &&
        ins->operand_count == 2u && ins->ty.kind == PIR_TYPE_SCALAR) {
        uint32_t cbits = scalar_int_bits(ins->ty);
        if (cbits > 0u) {
            PirOpcode cmp_op = ins->op;
            PirOperand sel_op;
            uint64_t rhs_k = 0u;
            bool ok_cmp = false;
            if (ins->operands[0].kind == PIR_OPER_VAL && get_int_const(ctx, ins->operands[1], cbits, &rhs_k)) {
                sel_op = ins->operands[0];
                ok_cmp = true;
            } else if (ins->operands[1].kind == PIR_OPER_VAL && get_int_const(ctx, ins->operands[0], cbits, &rhs_k)) {
                PirOpcode sw;
                if (swap_int_cmp(cmp_op, &sw)) {
                    cmp_op = sw;
                    sel_op = ins->operands[1];
                    ok_cmp = true;
                }
            }
            if (ok_cmp && sel_op.u.val < ctx->fn->values.len) {
                PirValueId sv = resolve_alias(ctx, sel_op.u.val);
                PirInstId sdid = ctx->fn->values.data[sv].def_inst;
                if (sdid != PIR_INVALID_ID && sdid < ctx->fn->insts.len &&
                    ctx->fn->insts.data[sdid].op == PIR_OP_SELECT &&
                    ctx->fn->insts.data[sdid].operand_count == 3u) {
                    const PirInst *sel = &ctx->fn->insts.data[sdid];
                    PirOperand c1_op = sel->operands[0];
                    if (c1_op.kind == PIR_OPER_VAL) c1_op.u.val = resolve_alias(ctx, c1_op.u.val);
                    bool c1_bool = (c1_op.kind == PIR_OPER_VAL && c1_op.u.val < ctx->fn->values.len &&
                                    pir_type_eq(ctx->fn->values.data[c1_op.u.val].type, i8_ty) &&
                                    ((~gvn_known_zero_bits_op(ctx, c1_op, 8u, 0)) & 0xFFu) <= 1u);
                    uint64_t k1 = 0u, k2 = 0u;
                    bool has_k1 = get_int_const(ctx, sel->operands[1], cbits, &k1);
                    bool has_k2 = get_int_const(ctx, sel->operands[2], cbits, &k2);
                    if (c1_bool && has_k1 && has_k2) {
                        uint64_t r1 = 0u, r2 = 0u;
                        if (eval_int_cmp_u64(cmp_op, k1, rhs_k, cbits, &r1) &&
                            eval_int_cmp_u64(cmp_op, k2, rhs_k, cbits, &r2)) {
                            if (r1 == r2) {
                                rewrite_to_const_int(ctx, ins, r1, i8_ty);
                                return true;
                            }
                            if (r1 == 1u && r2 == 0u) {
                                ctx->alias[res] = c1_op.u.val;
                                return true;
                            }
                            if (r1 == 0u && r2 == 1u) {
                                PirInstId cdid = ctx->fn->values.data[c1_op.u.val].def_inst;
                                PirOpcode inv;
                                if (cdid != PIR_INVALID_ID && cdid < ctx->fn->insts.len &&
                                    invert_int_cmp(ctx->fn->insts.data[cdid].op, &inv)) {
                                    const PirInst *c1i = &ctx->fn->insts.data[cdid];
                                    ins->op            = inv;
                                    ins->ty            = c1i->ty;
                                    ins->flags         = c1i->flags;
                                    ins->operands[0]   = c1i->operands[0];
                                    ins->operands[1]   = c1i->operands[1];
                                    return false;
                                }
                                ins->op          = PIR_OP_CMP_EQ;
                                ins->ty          = i8_ty;
                                ins->flags       = PIR_FLAG_NONE;
                                ins->operands[0] = c1_op;
                                ins->operands[1] = make_canon_imm(0u, 8u, i8_ty);
                                return false;
                            }
                        }
                    } else if (c1_bool && has_k1 && sel->operands[2].kind == PIR_OPER_VAL) {
                        PirValueId s2v = resolve_alias(ctx, sel->operands[2].u.val);
                        PirInstId s2did = (s2v < ctx->fn->values.len) ? ctx->fn->values.data[s2v].def_inst : PIR_INVALID_ID;
                        if (s2did != PIR_INVALID_ID && s2did < ctx->fn->insts.len &&
                            ctx->fn->insts.data[s2did].op == PIR_OP_SELECT &&
                            ctx->fn->insts.data[s2did].operand_count == 3u) {
                            const PirInst *sel2 = &ctx->fn->insts.data[s2did];
                            PirOperand c2_op = sel2->operands[0];
                            if (c2_op.kind == PIR_OPER_VAL) c2_op.u.val = resolve_alias(ctx, c2_op.u.val);
                            bool c2_bool = (c2_op.kind == PIR_OPER_VAL && c2_op.u.val < ctx->fn->values.len &&
                                            pir_type_eq(ctx->fn->values.data[c2_op.u.val].type, i8_ty) &&
                                            ((~gvn_known_zero_bits_op(ctx, c2_op, 8u, 0)) & 0xFFu) <= 1u);
                            uint64_t k2a = 0u, k2b = 0u, r1 = 0u, r2a = 0u, r2b = 0u;
                            if (c2_bool &&
                                get_int_const(ctx, sel2->operands[1], cbits, &k2a) &&
                                get_int_const(ctx, sel2->operands[2], cbits, &k2b) &&
                                eval_int_cmp_u64(cmp_op, k1, rhs_k, cbits, &r1) &&
                                eval_int_cmp_u64(cmp_op, k2a, rhs_k, cbits, &r2a) &&
                                eval_int_cmp_u64(cmp_op, k2b, rhs_k, cbits, &r2b)) {
                                PirValueId pick_v = PIR_INVALID_ID;
                                bool invert_pick = false;
                                if (r2a == r2b) {
                                    if (r1 == r2a) { rewrite_to_const_int(ctx, ins, r1, i8_ty); return true; }
                                    pick_v = c1_op.u.val;
                                    invert_pick = (r1 == 0u);
                                } else {
                                    PirInstId c1d = ctx->fn->values.data[c1_op.u.val].def_inst;
                                    PirInstId c2d = ctx->fn->values.data[c2_op.u.val].def_inst;
                                    if (c1d != PIR_INVALID_ID && c2d != PIR_INVALID_ID &&
                                        gvn_cmps_mutually_exclusive(&ctx->fn->insts.data[c1d], &ctx->fn->insts.data[c2d])) {
                                        if (r1 == r2b) {
                                            pick_v = c2_op.u.val;
                                            invert_pick = (r2a == 0u);
                                        }
                                    }
                                }
                                if (pick_v != PIR_INVALID_ID) {
                                    if (!invert_pick) {
                                        ctx->alias[res] = pick_v;
                                        return true;
                                    }
                                    PirInstId pdid = ctx->fn->values.data[pick_v].def_inst;
                                    PirOpcode inv;
                                    if (pdid != PIR_INVALID_ID && pdid < ctx->fn->insts.len &&
                                        invert_int_cmp(ctx->fn->insts.data[pdid].op, &inv)) {
                                        const PirInst *pi = &ctx->fn->insts.data[pdid];
                                        ins->op            = inv;
                                        ins->ty            = pi->ty;
                                        ins->flags         = pi->flags;
                                        ins->operands[0]   = pi->operands[0];
                                        ins->operands[1]   = pi->operands[1];
                                        return false;
                                    }
                                    ins->op          = PIR_OP_CMP_EQ;
                                    ins->ty          = i8_ty;
                                    ins->flags       = PIR_FLAG_NONE;
                                    ins->operands[0] = pir_op_val(pick_v, i8_ty);
                                    ins->operands[1] = make_canon_imm(0u, 8u, i8_ty);
                                    return false;
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    /* Fold cmp_ne/cmp_eq with 0/1 boolean operands and single-bit tests. */
    if ((ins->op == PIR_OP_CMP_NE || ins->op == PIR_OP_CMP_EQ) &&
        ins->operand_count == 2u && ins->ty.kind == PIR_TYPE_SCALAR) {
        uint32_t cbits = scalar_int_bits(ins->ty);
        if (cbits > 0u) {
            uint64_t zc = 0u;
            PirOperand var_op;
            bool has_zero = false;
            bool has_one  = false;
            if (get_int_const(ctx, ins->operands[1], cbits, &zc) &&
                ins->operands[0].kind == PIR_OPER_VAL) {
                var_op = ins->operands[0];
                has_zero = (zc == 0u);
                has_one  = (zc == 1u);
            } else if (get_int_const(ctx, ins->operands[0], cbits, &zc) &&
                       ins->operands[1].kind == PIR_OPER_VAL) {
                var_op = ins->operands[1];
                has_zero = (zc == 0u);
                has_one  = (zc == 1u);
            }
            if ((ins->op == PIR_OP_CMP_NE && has_zero) || (ins->op == PIR_OP_CMP_EQ && has_one)) {
                if (pir_type_eq(ins->ty, i8_ty) &&
                    ((~gvn_known_zero_bits_op(ctx, var_op, 8u, 0)) & 0xFFu) <= 1u) {
                    ctx->alias[res] = var_op.u.val;
                    return true;
                }
                if (var_op.u.val < ctx->nvals) {
                    PirInstId zdid = ctx->fn->values.data[var_op.u.val].def_inst;
                    if (zdid != PIR_INVALID_ID) {
                        const PirInst *zins = &ctx->fn->insts.data[zdid];
                        if (zins->op == PIR_OP_ZEXT && zins->operand_count == 1u &&
                            zins->operands[0].kind == PIR_OPER_VAL) {
                            PirValueId inner = resolve_alias(ctx, zins->operands[0].u.val);
                            if (inner < ctx->fn->values.len &&
                                pir_type_eq(ctx->fn->values.data[inner].type, i8_ty) &&
                                ((~gvn_known_zero_bits_op(ctx, pir_op_val(inner, i8_ty), 8u, 0)) & 0xFFu) <= 1u) {
                                ctx->alias[res] = inner;
                                return true;
                            }
                        }
                    }
                }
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
        /* select.iN cond, 1, 0 -> cond (same type) or zext.iN(cond) (wider int)
         * when cond is proven {0, 1}. */
        uint32_t sbits = scalar_int_bits(ins->ty);
        if (sbits > 0u && ins->operands[0].kind == PIR_OPER_VAL &&
            ins->operands[0].u.val < ctx->fn->values.len) {
            PirType cty = ctx->fn->values.data[ins->operands[0].u.val].type;
            uint32_t cbits = scalar_int_bits(cty);
            uint64_t c1 = 0u, c2 = 0u;
            if (cbits > 0u &&
                get_int_const(ctx, ins->operands[1], sbits, &c1) && c1 == 1u &&
                get_int_const(ctx, ins->operands[2], sbits, &c2) && c2 == 0u &&
                ((~gvn_known_zero_bits_op(ctx, ins->operands[0], cbits, 0)) & mask_bits(cbits)) <= 1u) {
                if (pir_type_eq(cty, ins->ty)) {
                    ctx->alias[res] = ins->operands[0].u.val;
                    return true;
                }
                if (sbits > cbits && ins->ty.u.scalar != PIR_SCALAR_IPTR &&
                    cty.u.scalar != PIR_SCALAR_IPTR) {
                    PirOperand cop = ins->operands[0];
                    cop.type = cty;
                    ins->op            = PIR_OP_ZEXT;
                    ins->flags         = PIR_FLAG_NONE;
                    ins->operands[0]   = cop;
                    ins->operand_count = 1u;
                    return false;
                }
            }
        }
        /* select.iN(c, trunc.iN(a:iM), trunc.iN(b:iM)) -> trunc.iN(select.iM(c, a, b))
         * so wide-type select simplifications (e.g. same-cond nested select collapse) fire. */
        if (sbits > 0u && sbits < 32u && ins->operands[0].kind == PIR_OPER_VAL &&
            ins->operands[1].kind == PIR_OPER_VAL && ins->operands[2].kind == PIR_OPER_VAL &&
            ins->ty.u.scalar != PIR_SCALAR_IPTR) {
            PirValueId v1 = resolve_alias(ctx, ins->operands[1].u.val);
            PirValueId v2 = resolve_alias(ctx, ins->operands[2].u.val);
            if (v1 < ctx->fn->values.len && v2 < ctx->fn->values.len) {
                PirInstId d1 = ctx->fn->values.data[v1].def_inst;
                PirInstId d2 = ctx->fn->values.data[v2].def_inst;
                if (d1 != PIR_INVALID_ID && d2 != PIR_INVALID_ID &&
                    ctx->fn->insts.data[d1].op == PIR_OP_TRUNC &&
                    ctx->fn->insts.data[d2].op == PIR_OP_TRUNC &&
                    ctx->fn->insts.data[d1].operand_count == 1u &&
                    ctx->fn->insts.data[d2].operand_count == 1u) {
                    PirOperand w1 = ctx->fn->insts.data[d1].operands[0];
                    PirOperand w2 = ctx->fn->insts.data[d2].operands[0];
                    if (pir_type_eq(w1.type, w2.type) && scalar_int_bits(w1.type) > sbits &&
                        w1.type.u.scalar != PIR_SCALAR_IPTR) {
                        PirType wty = w1.type;
                        PirOperand cop = ins->operands[0];
                        uint32_t sline = ins->src_line, sloc = ins->loc_idx;
                        if (w1.kind == PIR_OPER_VAL) w1.u.val = resolve_alias(ctx, w1.u.val);
                        if (w2.kind == PIR_OPER_VAL) w2.u.val = resolve_alias(ctx, w2.u.val);
                        PirValueId sv = pir_fn_new_val(ctx->mod, ctx->fn, "wsel", wty, blk_id, PIR_INVALID_ID, 0u);
                        gvn_grow_vals(ctx);
                        PirInst si = pir_make_inst(PIR_OP_SELECT, wty, sline, sloc);
                        si.operand_count = 3u;
                        si.operands = pir_alloc_ops(ctx->mod, 3u);
                        si.operands[0] = cop;
                        si.operands[1] = w1;
                        si.operands[2] = w2;
                        si.results[0]  = sv;
                        gvn_insert_inst_before(ctx, blk_id, j_io, si);
                        /* Re-visit the inserted wide select immediately via try_simplify_identity?
                         * Better: insert before and let the next GVN pass simplify, OR simplify it in-place right now! */
                        uint32_t ins_pos = *j_io - 1u;
                        PirInstId siid = ctx->fn->blocks.data[blk_id].insts.data[ins_pos];
                        if (try_simplify_identity(ctx, blk_id, &ins_pos, siid)) {
                            /* Adjust j_io for any instructions inserted before siid. */
                        }
                        /* Re-compute j_io cleanly by scanning forward from ins_pos to iid. */
                        uint32_t new_j = ins_pos;
                        while (new_j < ctx->fn->blocks.data[blk_id].insts.len &&
                               ctx->fn->blocks.data[blk_id].insts.data[new_j] != iid) {
                            new_j++;
                        }
                        *j_io = new_j;
                        PirValueId sv_res = resolve_alias(ctx, sv);
                        ins = &ctx->fn->insts.data[iid];
                        ins->op            = PIR_OP_TRUNC;
                        ins->flags         = PIR_FLAG_NONE;
                        ins->operands      = pir_alloc_ops(ctx->mod, 1u);
                        ins->operands[0]   = pir_op_val(sv_res, wty);
                        ins->operand_count = 1u;
                        return false;
                    }
                }
            }
        }
        /* Redundant outer guard around unsigned saturation clamp:
         * select(cmp_gt_u(zext(x), K), select(cmp_lt_s(sext(x), 0), 0, select(cmp_gt_s(sext(x), K), K, d)), d)
         * -> inner clamp select (enables Thumb-2 `usat rd, #8, rn` in 1 cycle). */
        if (sbits > 0u && ins->operands[0].kind == PIR_OPER_VAL &&
            ins->operands[1].kind == PIR_OPER_VAL && ins->operands[2].kind == PIR_OPER_VAL) {
            PirValueId cv_id = resolve_alias(ctx, ins->operands[0].u.val);
            PirValueId tv_id = resolve_alias(ctx, ins->operands[1].u.val);
            PirValueId fv_id = resolve_alias(ctx, ins->operands[2].u.val);
            PirInstId cdid = (cv_id < ctx->fn->values.len) ? ctx->fn->values.data[cv_id].def_inst : PIR_INVALID_ID;
            PirInstId tdid = (tv_id < ctx->fn->values.len) ? ctx->fn->values.data[tv_id].def_inst : PIR_INVALID_ID;
            if (cdid != PIR_INVALID_ID && tdid != PIR_INVALID_ID) {
                const PirInst *ci = &ctx->fn->insts.data[cdid];
                const PirInst *ti = &ctx->fn->insts.data[tdid];
                uint64_t k_lim = 0u;
                if (ci->op == PIR_OP_CMP_GT_U && ci->operand_count == 2u &&
                    ci->operands[0].kind == PIR_OPER_VAL &&
                    get_int_const(ctx, ci->operands[1], scalar_int_bits(ci->ty), &k_lim) &&
                    k_lim > 0u && k_lim <= mask_bits(sbits) &&
                    ti->op == PIR_OP_SELECT && ti->operand_count == 3u &&
                    ti->operands[0].kind == PIR_OPER_VAL && ti->operands[2].kind == PIR_OPER_VAL) {
                    /* Match inner: select(sext(x) < 0, 0, select(sext(x) > k_lim, k_lim, fv_id)) */
                    PirValueId c1v = resolve_alias(ctx, ti->operands[0].u.val);
                    PirValueId s2v = resolve_alias(ctx, ti->operands[2].u.val);
                    uint64_t z0 = 0u, k2 = 0u;
                    PirInstId c1d = (c1v < ctx->fn->values.len) ? ctx->fn->values.data[c1v].def_inst : PIR_INVALID_ID;
                    PirInstId s2d = (s2v < ctx->fn->values.len) ? ctx->fn->values.data[s2v].def_inst : PIR_INVALID_ID;
                    if (c1d != PIR_INVALID_ID && s2d != PIR_INVALID_ID &&
                        get_int_const(ctx, ti->operands[1], sbits, &z0) && z0 == 0u &&
                        ctx->fn->insts.data[s2d].op == PIR_OP_SELECT &&
                        ctx->fn->insts.data[s2d].operand_count == 3u) {
                        const PirInst *c1i = &ctx->fn->insts.data[c1d];
                        const PirInst *s2i = &ctx->fn->insts.data[s2d];
                        PirValueId c2v = (s2i->operands[0].kind == PIR_OPER_VAL) ? resolve_alias(ctx, s2i->operands[0].u.val) : PIR_INVALID_ID;
                        PirInstId c2d = (c2v < ctx->fn->values.len) ? ctx->fn->values.data[c2v].def_inst : PIR_INVALID_ID;
                        uint64_t c1_rhs = 0u, c2_rhs = 0u;
                        if (c2d != PIR_INVALID_ID &&
                            c1i->op == PIR_OP_CMP_LT_S && c1i->operand_count == 2u &&
                            c1i->operands[0].kind == PIR_OPER_VAL &&
                            get_int_const(ctx, c1i->operands[1], scalar_int_bits(c1i->ty), &c1_rhs) && c1_rhs == 0u &&
                            ctx->fn->insts.data[c2d].op == PIR_OP_CMP_GT_S &&
                            ctx->fn->insts.data[c2d].operand_count == 2u &&
                            ctx->fn->insts.data[c2d].operands[0].kind == PIR_OPER_VAL &&
                            resolve_alias(ctx, ctx->fn->insts.data[c2d].operands[0].u.val) == resolve_alias(ctx, c1i->operands[0].u.val) &&
                            get_int_const(ctx, ctx->fn->insts.data[c2d].operands[1], scalar_int_bits(c1i->ty), &c2_rhs) && c2_rhs == k_lim &&
                            get_int_const(ctx, s2i->operands[1], sbits, &k2) && k2 == k_lim &&
                            s2i->operands[2].kind == PIR_OPER_VAL &&
                            resolve_alias(ctx, s2i->operands[2].u.val) == fv_id) {
                            /* When zext(x) <= k_lim, sext(x) is in [0, k_lim], so inner already yields fv_id! */
                            PirValueId zx_v = resolve_alias(ctx, ci->operands[0].u.val);
                            PirValueId sx_v = resolve_alias(ctx, c1i->operands[0].u.val);
                            PirInstId zxd = (zx_v < ctx->fn->values.len) ? ctx->fn->values.data[zx_v].def_inst : PIR_INVALID_ID;
                            PirInstId sxd = (sx_v < ctx->fn->values.len) ? ctx->fn->values.data[sx_v].def_inst : PIR_INVALID_ID;
                            bool same_src = (zx_v == sx_v);
                            if (!same_src && zxd != PIR_INVALID_ID && sxd != PIR_INVALID_ID &&
                                ctx->fn->insts.data[zxd].op == PIR_OP_ZEXT &&
                                ctx->fn->insts.data[sxd].op == PIR_OP_SEXT &&
                                ctx->fn->insts.data[zxd].operand_count == 1u &&
                                ctx->fn->insts.data[sxd].operand_count == 1u &&
                                ctx->fn->insts.data[zxd].operands[0].kind == PIR_OPER_VAL &&
                                ctx->fn->insts.data[sxd].operands[0].kind == PIR_OPER_VAL &&
                                resolve_alias(ctx, ctx->fn->insts.data[zxd].operands[0].u.val) ==
                                resolve_alias(ctx, ctx->fn->insts.data[sxd].operands[0].u.val)) {
                                same_src = true;
                            }
                            if (same_src) {
                                ctx->alias[res] = tv_id;
                                return true;
                            }
                        }
                    }
                }
            }
        }
        /* Same-condition nested select collapse:
         * select(c, op(select(c, a, b), K), select(c, a, b)) -> select(c, op(a, K), b) */
        if (sbits > 0u && ins->operands[0].kind == PIR_OPER_VAL &&
            ins->operands[1].kind == PIR_OPER_VAL && ins->operands[2].kind == PIR_OPER_VAL) {
            PirValueId cv_id = resolve_alias(ctx, ins->operands[0].u.val);
            for (int side = 0; side < 2; ++side) {
                PirValueId op_v = resolve_alias(ctx, ins->operands[side == 0 ? 1 : 2].u.val);
                PirValueId s_v  = resolve_alias(ctx, ins->operands[side == 0 ? 2 : 1].u.val);
                if (op_v >= ctx->fn->values.len || s_v >= ctx->fn->values.len) continue;
                PirInstId op_did = ctx->fn->values.data[op_v].def_inst;
                PirInstId s_did  = ctx->fn->values.data[s_v].def_inst;
                if (op_did == PIR_INVALID_ID || s_did == PIR_INVALID_ID) continue;
                const PirInst *op_i = &ctx->fn->insts.data[op_did];
                const PirInst *s_i  = &ctx->fn->insts.data[s_did];
                if (s_i->op != PIR_OP_SELECT || s_i->operand_count != 3u ||
                    s_i->operands[0].kind != PIR_OPER_VAL ||
                    resolve_alias(ctx, s_i->operands[0].u.val) != cv_id) continue;
                if ((op_i->op == PIR_OP_OR || op_i->op == PIR_OP_XOR || op_i->op == PIR_OP_AND ||
                     op_i->op == PIR_OP_ADD || op_i->op == PIR_OP_SUB) &&
                    op_i->operand_count == 2u && !has_ovf_flag(op_i->flags) &&
                    pir_type_eq(op_i->ty, ins->ty)) {
                    int s_pos = -1;
                    if (op_i->operands[0].kind == PIR_OPER_VAL && resolve_alias(ctx, op_i->operands[0].u.val) == s_v)
                        s_pos = 0;
                    else if (op_i->operands[1].kind == PIR_OPER_VAL && resolve_alias(ctx, op_i->operands[1].u.val) == s_v &&
                             op_i->op != PIR_OP_SUB)
                        s_pos = 1;
                    if (s_pos >= 0) {
                        PirType dty = ins->ty;
                        PirOpcode dop = op_i->op;
                        uint32_t dflags = op_i->flags;
                        PirOperand other = op_i->operands[1 - s_pos];
                        PirOperand branch_a = s_i->operands[1];
                        PirOperand branch_b = s_i->operands[2];
                        PirOperand chosen_in = (side == 0) ? branch_a : branch_b;
                        uint32_t sline = ins->src_line, sloc = ins->loc_idx;
                        PirInst np = pir_make_inst(dop, dty, sline, sloc);
                        np.flags = dflags;
                        np.operand_count = 2u;
                        PirOperand nops[2];
                        nops[s_pos]     = chosen_in;
                        nops[1 - s_pos] = other;
                        if (is_commutative(&np) && op_less(nops[1], nops[0])) {
                            PirOperand t = nops[0]; nops[0] = nops[1]; nops[1] = t;
                        }
                        PirValueId nv = gvn_lookup_expr(ctx, &np, nops);
                        if (nv == PIR_INVALID_ID) {
                            nv = pir_fn_new_val(ctx->mod, ctx->fn, "sel_op", dty, blk_id, PIR_INVALID_ID, 0u);
                            gvn_grow_vals(ctx);
                            np.operands    = pir_alloc_ops(ctx->mod, 2u);
                            np.operands[0] = nops[0];
                            np.operands[1] = nops[1];
                            np.results[0]  = nv;
                            gvn_insert_inst_before(ctx, blk_id, j_io, np);
                            gvn_insert_entry(ctx, &np, nops, nv);
                        }
                        ins = &ctx->fn->insts.data[iid];
                        if (side == 0) {
                            ins->operands[1] = pir_op_val(nv, dty);
                            ins->operands[2] = branch_b;
                        } else {
                            ins->operands[1] = branch_a;
                            ins->operands[2] = pir_op_val(nv, dty);
                        }
                        return false;
                    }
                }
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
    /* Distribute shr over select(c, xor(x, K), x) -> select(c, xor(shr(x, s), K>>s), shr(x, s)) */
    if (ins->op == PIR_OP_SHR && has_b && cb > 0u && cb < (uint64_t)bits &&
        a.kind == PIR_OPER_VAL && a.u.val < ctx->fn->values.len &&
        ins->ty.u.scalar != PIR_SCALAR_IPTR) {
        PirInstId sdid = ctx->fn->values.data[a.u.val].def_inst;
        if (sdid != PIR_INVALID_ID && sdid < ctx->fn->insts.len &&
            ctx->fn->insts.data[sdid].op == PIR_OP_SELECT &&
            ctx->fn->insts.data[sdid].operand_count == 3u) {
            const PirInst *sel = &ctx->fn->insts.data[sdid];
            for (int side = 0; side < 2; ++side) {
                PirOperand x_op = sel->operands[side == 0 ? 2 : 1];
                PirOperand t_op = sel->operands[side == 0 ? 1 : 2];
                if (x_op.kind != PIR_OPER_VAL || t_op.kind != PIR_OPER_VAL) continue;
                PirValueId xv = resolve_alias(ctx, x_op.u.val);
                PirValueId tv = resolve_alias(ctx, t_op.u.val);
                if (tv >= ctx->fn->values.len) continue;
                PirInstId tdid = ctx->fn->values.data[tv].def_inst;
                if (tdid == PIR_INVALID_ID) continue;
                const PirInst *ti = &ctx->fn->insts.data[tdid];
                uint64_t kv = 0u;
                bool match = false;
                if (ti->op == PIR_OP_XOR && ti->operand_count == 2u) {
                    if (ti->operands[0].kind == PIR_OPER_VAL && resolve_alias(ctx, ti->operands[0].u.val) == xv &&
                        get_int_const(ctx, ti->operands[1], bits, &kv)) {
                        match = true;
                    } else if (ti->operands[1].kind == PIR_OPER_VAL && resolve_alias(ctx, ti->operands[1].u.val) == xv &&
                               get_int_const(ctx, ti->operands[0], bits, &kv)) {
                        match = true;
                    }
                }
                if (match) {
                    PirType dty = ins->ty;
                    PirOperand cond_op = sel->operands[0];
                    uint32_t sline = ins->src_line, sloc = ins->loc_idx;
                    uint64_t sh_k = (kv & mask_bits(bits)) >> cb;
                    PirOperand sh_ops[2] = { pir_op_val(xv, dty), make_canon_imm(cb, bits, dty) };
                    PirInst sh_i = pir_make_inst(PIR_OP_SHR, dty, sline, sloc);
                    sh_i.flags = PIR_FLAG_MASK;
                    sh_i.operand_count = 2u;
                    PirValueId sh_v = gvn_lookup_expr(ctx, &sh_i, sh_ops);
                    if (sh_v == PIR_INVALID_ID) {
                        sh_v = pir_fn_new_val(ctx->mod, ctx->fn, "sh_sel", dty, blk_id, PIR_INVALID_ID, 0u);
                        gvn_grow_vals(ctx);
                        sh_i.operands    = pir_alloc_ops(ctx->mod, 2u);
                        sh_i.operands[0] = sh_ops[0];
                        sh_i.operands[1] = sh_ops[1];
                        sh_i.results[0]  = sh_v;
                        gvn_insert_inst_before(ctx, blk_id, j_io, sh_i);
                        gvn_insert_entry(ctx, &sh_i, sh_ops, sh_v);
                    }
                    PirValueId xr_v = sh_v;
                    if (sh_k != 0u) {
                        PirOperand xr_ops[2] = { pir_op_val(sh_v, dty), make_canon_imm(sh_k, bits, dty) };
                        PirInst xr_i = pir_make_inst(PIR_OP_XOR, dty, sline, sloc);
                        xr_i.operand_count = 2u;
                        xr_v = gvn_lookup_expr(ctx, &xr_i, xr_ops);
                        if (xr_v == PIR_INVALID_ID) {
                            xr_v = pir_fn_new_val(ctx->mod, ctx->fn, "xr_sel", dty, blk_id, PIR_INVALID_ID, 0u);
                            gvn_grow_vals(ctx);
                            xr_i.operands    = pir_alloc_ops(ctx->mod, 2u);
                            xr_i.operands[0] = xr_ops[0];
                            xr_i.operands[1] = xr_ops[1];
                            xr_i.results[0]  = xr_v;
                            gvn_insert_inst_before(ctx, blk_id, j_io, xr_i);
                            gvn_insert_entry(ctx, &xr_i, xr_ops, xr_v);
                        }
                    }
                    ins = &ctx->fn->insts.data[iid];
                    ins->op            = PIR_OP_SELECT;
                    ins->flags         = PIR_FLAG_NONE;
                    ins->operands      = pir_alloc_ops(ctx->mod, 3u);
                    ins->operands[0]   = cond_op;
                    ins->operands[1]   = pir_op_val(side == 0 ? xr_v : sh_v, dty);
                    ins->operands[2]   = pir_op_val(side == 0 ? sh_v : xr_v, dty);
                    ins->operand_count = 3u;
                    return false;
                }
            }
        }
    }
    /* Disjoint-bits OR(XOR(x, K1), K2) -> XOR(x, K1 | K2) when (x & K2) == 0 and (K1 & K2) == 0. */
    if (ins->op == PIR_OP_OR && ins->ty.u.scalar != PIR_SCALAR_IPTR) {
        PirOperand vop;
        uint64_t k2 = 0u;
        bool has_k2 = false;
        if (has_b && a.kind == PIR_OPER_VAL) { vop = a; k2 = cb; has_k2 = true; }
        else if (has_a && b.kind == PIR_OPER_VAL) { vop = b; k2 = ca; has_k2 = true; }
        if (has_k2 && k2 != 0u && vop.u.val < ctx->fn->values.len) {
            PirInstId xdid = ctx->fn->values.data[vop.u.val].def_inst;
            if (xdid != PIR_INVALID_ID && xdid < ctx->fn->insts.len &&
                ctx->fn->insts.data[xdid].op == PIR_OP_XOR &&
                ctx->fn->insts.data[xdid].operand_count == 2u) {
                const PirInst *xi = &ctx->fn->insts.data[xdid];
                PirOperand xop;
                uint64_t k1 = 0u;
                bool has_k1 = false;
                if (xi->operands[0].kind == PIR_OPER_VAL && get_int_const(ctx, xi->operands[1], bits, &k1)) {
                    xop = xi->operands[0]; has_k1 = true;
                } else if (xi->operands[1].kind == PIR_OPER_VAL && get_int_const(ctx, xi->operands[0], bits, &k1)) {
                    xop = xi->operands[1]; has_k1 = true;
                }
                if (has_k1 && (k1 & k2) == 0u) {
                    uint64_t kz = gvn_known_zero_bits_op(ctx, xop, bits, 0);
                    if ((k2 & (~kz)) == 0u) {
                        xop.u.val = resolve_alias(ctx, xop.u.val);
                        ins->op          = PIR_OP_XOR;
                        ins->flags       = PIR_FLAG_NONE;
                        ins->operands[0] = xop;
                        ins->operands[1] = make_canon_imm((k1 | k2) & mask_bits(bits), bits, ins->ty);
                        return false;
                    }
                }
            }
        }
    }
    if (ins->op == PIR_OP_ROTL || ins->op == PIR_OP_ROTR) {
        if (has_b && (cb & (uint64_t)(bits - 1u)) == 0u && a.kind == PIR_OPER_VAL) {
            ctx->alias[res] = a.u.val;
            return true;
        }
    }
    /* Rotate idiom recognition: (x >> c1) | (x << c2) (or ^ / wrap +) -> rotr(x, c1)
     * when c1 + c2 == bits (32 or 64) and target supports native hardware rotate. */
    if ((ins->op == PIR_OP_OR || ins->op == PIR_OP_XOR ||
         (ins->op == PIR_OP_ADD && !has_ovf_flag(ins->flags))) &&
        ctx->target && ctx->target->caps.has_hw_rot &&
        (bits == 32u || bits == 64u) &&
        bits <= (ctx->target->caps.max_int_bits > 0u ? (uint32_t)ctx->target->caps.max_int_bits : 64u) &&
        a.kind == PIR_OPER_VAL && b.kind == PIR_OPER_VAL &&
        a.u.val < ctx->nvals && b.u.val < ctx->nvals) {
        PirInstId da_id = ctx->fn->values.data[a.u.val].def_inst;
        PirInstId db_id = ctx->fn->values.data[b.u.val].def_inst;
        if (da_id != PIR_INVALID_ID && db_id != PIR_INVALID_ID) {
            const PirInst *da = &ctx->fn->insts.data[da_id];
            const PirInst *db = &ctx->fn->insts.data[db_id];
            const PirInst *d_shr = NULL;
            const PirInst *d_shl = NULL;
            if (da->op == PIR_OP_SHR && db->op == PIR_OP_SHL) {
                d_shr = da;
                d_shl = db;
            } else if (da->op == PIR_OP_SHL && db->op == PIR_OP_SHR) {
                d_shr = db;
                d_shl = da;
            }
            if (d_shr && d_shl &&
                d_shr->operand_count == 2u && d_shl->operand_count == 2u &&
                pir_type_eq(d_shr->ty, ins->ty) && pir_type_eq(d_shl->ty, ins->ty) &&
                d_shr->operands[0].kind == PIR_OPER_VAL &&
                d_shl->operands[0].kind == PIR_OPER_VAL) {
                PirValueId x0 = resolve_alias(ctx, d_shr->operands[0].u.val);
                PirValueId x1 = resolve_alias(ctx, d_shl->operands[0].u.val);
                uint64_t c1 = 0u, c2 = 0u;
                if (x0 == x1 &&
                    get_int_const(ctx, d_shr->operands[1], bits, &c1) &&
                    get_int_const(ctx, d_shl->operands[1], bits, &c2) &&
                    c1 > 0u && c1 < (uint64_t)bits &&
                    c2 > 0u && c2 < (uint64_t)bits &&
                    c1 + c2 == (uint64_t)bits) {
                    PirOperand xop = d_shr->operands[0];
                    xop.u.val = x0;
                    xop.type  = ins->ty;
                    ins->op          = PIR_OP_ROTR;
                    ins->flags       = PIR_FLAG_NONE;
                    ins->operands[0] = xop;
                    ins->operands[1] = pir_op_imm_i(c1, false, ins->ty);
                    return false;
                }
            }
        }
    }
    if (ins->op == PIR_OP_XOR && ins->ty.u.scalar != PIR_SCALAR_IPTR &&
        a.kind == PIR_OPER_VAL && b.kind == PIR_OPER_VAL) {
        PirOperand va, vb, ca_op, cb_op;
        uint64_t ma = 0u, mb = 0u;
        if (gvn_extract_and_const(ctx, a.u.val, ins->ty, bits, &va, &ma, &ca_op) &&
            gvn_extract_and_const(ctx, b.u.val, ins->ty, bits, &vb, &mb, &cb_op) &&
            ma == mb) {
            if (va.u.val == vb.u.val) {
                rewrite_to_const_int(ctx, ins, 0u, ins->ty);
                return true;
            }
            PirType xty = ins->ty;
            uint32_t sline = ins->src_line, sloc = ins->loc_idx;
            PirInst xp = pir_make_inst(PIR_OP_XOR, xty, sline, sloc);
            xp.operand_count = 2u;
            PirOperand xops[2] = { va, vb };
            if (op_less(xops[1], xops[0])) { PirOperand t = xops[0]; xops[0] = xops[1]; xops[1] = t; }
            PirValueId xv = gvn_lookup_expr(ctx, &xp, xops);
            if (xv == PIR_INVALID_ID) {
                xv = pir_fn_new_val(ctx->mod, ctx->fn, "xa_x", xty, blk_id, PIR_INVALID_ID, 0u);
                gvn_grow_vals(ctx);
                xp.operands    = pir_alloc_ops(ctx->mod, 2u);
                xp.operands[0] = xops[0];
                xp.operands[1] = xops[1];
                xp.results[0]  = xv;
                gvn_insert_inst_before(ctx, blk_id, j_io, xp);
                gvn_insert_entry(ctx, &xp, xops, xv);
            }
            ins = &ctx->fn->insts.data[iid];
            ins->op          = PIR_OP_AND;
            ins->flags       = PIR_FLAG_NONE;
            ins->operands[0] = pir_op_val(xv, xty);
            ins->operands[1] = ca_op;
            return false;
        }
    }
    if (ins->op == PIR_OP_AND) {
        if ((has_b && cb == 0u) || (has_a && ca == 0u)) {
            rewrite_to_const_int(ctx, ins, 0u, ins->ty);
            return true;
        }
        /* Range-check fold: (x >= lo) & (x <= hi) -> (unsigned)(x - lo) <= (hi - lo). */
        if (ins->ty.u.scalar != PIR_SCALAR_IPTR &&
            a.kind == PIR_OPER_VAL && b.kind == PIR_OPER_VAL &&
            a.u.val < ctx->fn->values.len && b.u.val < ctx->fn->values.len) {
            bool is_i8_and = pir_type_eq(ins->ty, i8_ty);
            PirInstId da_id = ctx->fn->values.data[a.u.val].def_inst;
            PirInstId db_id = ctx->fn->values.data[b.u.val].def_inst;
            if (!is_i8_and && da_id != PIR_INVALID_ID && db_id != PIR_INVALID_ID) {
                const PirInst *za = &ctx->fn->insts.data[da_id];
                const PirInst *zb = &ctx->fn->insts.data[db_id];
                if (za->op == PIR_OP_ZEXT && zb->op == PIR_OP_ZEXT &&
                    za->operand_count == 1u && zb->operand_count == 1u &&
                    za->operands[0].kind == PIR_OPER_VAL && zb->operands[0].kind == PIR_OPER_VAL) {
                    PirValueId ua = resolve_alias(ctx, za->operands[0].u.val);
                    PirValueId ub = resolve_alias(ctx, zb->operands[0].u.val);
                    da_id = (ua < ctx->fn->values.len && pir_type_eq(ctx->fn->values.data[ua].type, i8_ty))
                            ? ctx->fn->values.data[ua].def_inst : PIR_INVALID_ID;
                    db_id = (ub < ctx->fn->values.len && pir_type_eq(ctx->fn->values.data[ub].type, i8_ty))
                            ? ctx->fn->values.data[ub].def_inst : PIR_INVALID_ID;
                } else {
                    da_id = PIR_INVALID_ID;
                }
            }
            if (da_id != PIR_INVALID_ID && db_id != PIR_INVALID_ID) {
                PirOperand x0, x1;
                PirType t0, t1;
                uint32_t xb0 = 0u, xb1 = 0u;
                uint64_t b0 = 0u, b1 = 0u;
                bool lo0 = false, lo1 = false, s0 = false, s1 = false;
                if (gvn_extract_range_bound(ctx, &ctx->fn->insts.data[da_id], &x0, &t0, &xb0, &b0, &lo0, &s0) &&
                    gvn_extract_range_bound(ctx, &ctx->fn->insts.data[db_id], &x1, &t1, &xb1, &b1, &lo1, &s1) &&
                    x0.u.val == x1.u.val && pir_type_eq(t0, t1) && s0 == s1 && lo0 != lo1) {
                    uint64_t lo_u = lo0 ? b0 : b1;
                    uint64_t hi_u = lo0 ? b1 : b0;
                    uint64_t xm = mask_bits(xb0);
                    bool ordered = s0 ? (sext_bits(lo_u, xb0) <= sext_bits(hi_u, xb0)) : (lo_u <= hi_u);
                    uint64_t span = (hi_u - lo_u) & xm;
                    if (ordered && span < xm) {
                        uint32_t sline = ins->src_line, sloc = ins->loc_idx;
                        PirOpcode cmp_op = PIR_OP_CMP_LE_U;
                        PirOperand cmp_lhs = x0;
                        uint64_t cmp_rhs = span;
                        if (span == 0u) {
                            cmp_op = PIR_OP_CMP_EQ;
                            cmp_rhs = lo_u;
                        } else if (lo_u != 0u) {
                            uint64_t neg_lo = (0u - lo_u) & xm;
                            bool use_add = (lo_u > 4095u && neg_lo >= 1u && neg_lo <= 4095u);
                            PirOpcode dop = use_add ? PIR_OP_ADD : PIR_OP_SUB;
                            PirOperand dops[2] = { x0, make_canon_imm(use_add ? neg_lo : lo_u, xb0, t0) };
                            PirOperand dcanon[2] = { dops[0], dops[1] };
                            if (use_add && op_less(dcanon[1], dcanon[0])) {
                                PirOperand t = dcanon[0]; dcanon[0] = dcanon[1]; dcanon[1] = t;
                            }
                            PirInst dp = pir_make_inst(dop, t0, sline, sloc);
                            dp.flags = PIR_FLAG_WRAP;
                            dp.operand_count = 2u;
                            PirValueId dv = gvn_lookup_expr(ctx, &dp, dcanon);
                            if (dv == PIR_INVALID_ID) {
                                dv = pir_fn_new_val(ctx->mod, ctx->fn, "rng", t0, blk_id, PIR_INVALID_ID, 0u);
                                gvn_grow_vals(ctx);
                                dp.operands    = pir_alloc_ops(ctx->mod, 2u);
                                dp.operands[0] = dops[0];
                                dp.operands[1] = dops[1];
                                dp.results[0]  = dv;
                                gvn_insert_inst_before(ctx, blk_id, j_io, dp);
                                gvn_insert_entry(ctx, &dp, dcanon, dv);
                            }
                            cmp_lhs = pir_op_val(dv, t0);
                        }
                        if (is_i8_and) {
                            ins = &ctx->fn->insts.data[iid];
                            ins->op          = cmp_op;
                            ins->ty          = t0;
                            ins->flags       = PIR_FLAG_NONE;
                            ins->operands[0] = cmp_lhs;
                            ins->operands[1] = make_canon_imm(cmp_rhs, xb0, t0);
                            return false;
                        }
                        PirValueId rv = pir_fn_new_val(ctx->mod, ctx->fn, "rngc", i8_ty, blk_id, PIR_INVALID_ID, 0u);
                        gvn_grow_vals(ctx);
                        PirInst rc = pir_make_inst(cmp_op, t0, sline, sloc);
                        rc.operand_count = 2u;
                        rc.operands      = pir_alloc_ops(ctx->mod, 2u);
                        rc.operands[0]   = cmp_lhs;
                        rc.operands[1]   = make_canon_imm(cmp_rhs, xb0, t0);
                        rc.results[0]    = rv;
                        gvn_insert_inst_before(ctx, blk_id, j_io, rc);
                        ins = &ctx->fn->insts.data[iid];
                        ins->op            = PIR_OP_ZEXT;
                        ins->flags         = PIR_FLAG_NONE;
                        ins->operands      = pir_alloc_ops(ctx->mod, 1u);
                        ins->operands[0]   = pir_op_val(rv, i8_ty);
                        ins->operand_count = 1u;
                        return false;
                    }
                }
            }
        }
        /* Redundant mask elimination via known-zero-bits analysis:
         * if every bit cleared by mval is already known zero in vop, replace with vop;
         * if every bit kept by mval is known zero in vop, fold to 0. */
        PirOperand vop = a;
        uint64_t mval = 0u;
        bool has_mask = false;
        if (has_b && a.kind == PIR_OPER_VAL) { vop = a; mval = cb; has_mask = true; }
        else if (has_a && b.kind == PIR_OPER_VAL) { vop = b; mval = ca; has_mask = true; }
        if (has_mask && vop.u.val < ctx->nvals) {
            uint64_t tmask = mask_bits(bits);
            uint64_t kz = gvn_known_zero_bits_op(ctx, vop, bits, 0);
            if (((~mval) & tmask & (~kz)) == 0u) {
                ctx->alias[res] = vop.u.val;
                return true;
            }
            if ((mval & tmask & (~kz)) == 0u) {
                rewrite_to_const_int(ctx, ins, 0u, ins->ty);
                return true;
            }
            /* Demanded-bits: and(op(masked_x, y), M2) -> and(op(x, y), M2) when mask preserves M2. */
            PirInstId vdid = ctx->fn->values.data[vop.u.val].def_inst;
            if (vdid != PIR_INVALID_ID && vdid < ctx->fn->insts.len &&
                ins->ty.u.scalar != PIR_SCALAR_IPTR) {
                const PirInst *vd = &ctx->fn->insts.data[vdid];
                if ((vd->op == PIR_OP_XOR || vd->op == PIR_OP_OR || vd->op == PIR_OP_AND ||
                     vd->op == PIR_OP_ADD || vd->op == PIR_OP_SUB || vd->op == PIR_OP_MUL) &&
                    vd->operand_count == 2u && !has_ovf_flag(vd->flags) && pir_type_eq(vd->ty, ins->ty)) {
                    uint64_t dem = mval & tmask;
                    if (vd->op == PIR_OP_ADD || vd->op == PIR_OP_SUB || vd->op == PIR_OP_MUL) {
                        uint64_t dm = dem;
                        dm |= dm >> 1u; dm |= dm >> 2u; dm |= dm >> 4u;
                        dm |= dm >> 8u; dm |= dm >> 16u; dm |= dm >> 32u;
                        dem = dm;
                    }
                    PirOperand n0 = vd->operands[0], n1 = vd->operands[1];
                    bool ch0 = gvn_strip_redundant_mask(ctx, n0, vd->ty, bits, dem, &n0);
                    bool ch1 = gvn_strip_redundant_mask(ctx, n1, vd->ty, bits, dem, &n1);
                    if (ch0 || ch1) {
                        PirType dty = vd->ty;
                        PirOpcode dop = vd->op;
                        uint32_t dflags = vd->flags;
                        uint32_t sline = ins->src_line, sloc = ins->loc_idx;
                        PirInst np = pir_make_inst(dop, dty, sline, sloc);
                        np.flags = dflags;
                        np.operand_count = 2u;
                        PirOperand nops[2] = { n0, n1 };
                        if (is_commutative(&np) && op_less(nops[1], nops[0])) {
                            PirOperand t = nops[0]; nops[0] = nops[1]; nops[1] = t;
                        }
                        PirValueId nv = gvn_lookup_expr(ctx, &np, nops);
                        if (nv == PIR_INVALID_ID) {
                            nv = pir_fn_new_val(ctx->mod, ctx->fn, "dem_op", dty, blk_id, PIR_INVALID_ID, 0u);
                            gvn_grow_vals(ctx);
                            np.operands    = pir_alloc_ops(ctx->mod, 2u);
                            np.operands[0] = nops[0];
                            np.operands[1] = nops[1];
                            np.results[0]  = nv;
                            gvn_insert_inst_before(ctx, blk_id, j_io, np);
                            gvn_insert_entry(ctx, &np, nops, nv);
                        }
                        ins = &ctx->fn->insts.data[iid];
                        ins->operands[0] = pir_op_val(nv, dty);
                        ins->operands[1] = make_canon_imm(mval & tmask, bits, dty);
                        return false;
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

static void gvn_grow_vals(GvnCtx *ctx) {
    uint32_t needed = ctx->fn->values.len;
    if (needed <= ctx->nvals) return;
    PirValueId *na = (PirValueId *)realloc(ctx->alias, needed * sizeof(PirValueId));
    ConstVal   *nc = (ConstVal *)realloc(ctx->consts, needed * sizeof(ConstVal));
    if (!na || !nc) abort();
    for (uint32_t v = ctx->nvals; v < needed; ++v) {
        na[v] = PIR_INVALID_ID;
        memset(&nc[v], 0, sizeof(ConstVal));
    }
    ctx->alias  = na;
    ctx->consts = nc;
    ctx->nvals  = needed;
}

static PirValueId gvn_lookup_expr(const GvnCtx *ctx, const PirInst *ins, const PirOperand *canon) {
    if (ctx->bucket_cap == 0u) return PIR_INVALID_ID;
    uint32_t h = gvn_hash_inst(ins, canon);
    uint32_t bi = h & (ctx->bucket_cap - 1u);
    for (uint32_t idx = ctx->buckets[bi]; idx != PIR_INVALID_ID;
         idx = ctx->table.data[idx].prev) {
        if (ctx->table.data[idx].hash == h &&
            entry_matches(&ctx->table.data[idx], ins, canon)) {
            return ctx->table.data[idx].val_id;
        }
    }
    return PIR_INVALID_ID;
}

static void gvn_insert_entry(GvnCtx *ctx, const PirInst *ins, const PirOperand *canon,
                             PirValueId val_id) {
    uint32_t h = gvn_hash_inst(ins, canon);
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
    e.val_id   = val_id;
    e.hash     = h;
    e.prev     = ctx->buckets[bi];
    uint32_t new_idx = ctx->table.len;
    PIR_VEC_PUSH(&ctx->table, e);
    ctx->buckets[bi] = new_idx;
}

static PirInstId gvn_insert_inst_before(GvnCtx *ctx, PirBlockId b, uint32_t *j_io, PirInst new_ins) {
    PirInstId new_iid = pir_fn_append_inst(ctx->fn, NULL, new_ins);
    PirInstIdVec *insts = &ctx->fn->blocks.data[b].insts;
    uint32_t pos = *j_io;
    PIR_VEC_PUSH(insts, new_iid);
    for (uint32_t k = insts->len - 1u; k > pos; --k) {
        insts->data[k] = insts->data[k - 1u];
    }
    insts->data[pos] = new_iid;
    *j_io = pos + 1u;
    return new_iid;
}

static bool gvn_extract_add_sub_const(GvnCtx *ctx, const PirInst *d, uint32_t pbits,
                                      PirOperand *idx_out, int64_t *off_out) {
    if ((d->op != PIR_OP_ADD && d->op != PIR_OP_SUB) || d->operand_count != 2u) return false;
    if ((d->flags & (PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) return false;

    PirOperand idx_op;
    uint64_t raw_c = 0u;
    bool matched = false;
    if (d->op == PIR_OP_ADD) {
        if (d->operands[0].kind == PIR_OPER_VAL && get_int_const(ctx, d->operands[1], pbits, &raw_c)) {
            idx_op = d->operands[0];
            matched = true;
        } else if (d->operands[1].kind == PIR_OPER_VAL && get_int_const(ctx, d->operands[0], pbits, &raw_c)) {
            idx_op = d->operands[1];
            matched = true;
        }
    } else {
        if (d->operands[0].kind == PIR_OPER_VAL && get_int_const(ctx, d->operands[1], pbits, &raw_c)) {
            idx_op = d->operands[0];
            matched = true;
        }
    }
    if (!matched || !pir_type_eq(idx_op.type, d->ty)) return false;

    int64_t sc = sext_bits(raw_c, pbits);
    if (sc < -255 || sc > 255) return false;
    int64_t signed_off = (d->op == PIR_OP_SUB) ? -sc : sc;
    if (signed_off == 0 || signed_off < -255 || signed_off > 255) return false;

    idx_op.u.val = resolve_alias(ctx, idx_op.u.val);
    uint64_t dummy = 0u;
    if (get_int_const(ctx, idx_op, pbits, &dummy)) return false;

    *idx_out = idx_op;
    *off_out = signed_off;
    return true;
}

/* Reassociate ptr_add(base, add/sub(idx, C)) and ptr_add(base, shl/mul(add/sub(idx, C), S))
 * into ptr_add(ptr_add(base, idx [<< k]), +/- C*S) so GVN CSEs the shared base+scaled_idx
 * and backends fold the small constant byte offset into [p, #off] addressing modes. */
static void try_reassoc_ptr_add(GvnCtx *ctx, PirBlockId b, uint32_t *j_io, PirInstId iid) {
    const PirInst *ins = &ctx->fn->insts.data[iid];
    if (ins->op != PIR_OP_PTR_ADD || ins->operand_count != 2u) return;
    if (ins->results[0] == PIR_INVALID_ID || ins->results[1] != PIR_INVALID_ID) return;
    if (ins->operands[0].kind != PIR_OPER_VAL || ins->operands[1].kind != PIR_OPER_VAL) return;

    uint32_t pbits = scalar_int_bits(ins->ty);
    if (!ctx->target || ctx->target->ptr_bytes > 4u || pbits == 0u ||
        pbits != (uint32_t)ctx->target->ptr_bytes * 8u) return;

    uint64_t dummy = 0u;
    if (get_int_const(ctx, ins->operands[1], pbits, &dummy)) return;

    PirValueId off_v = ins->operands[1].u.val;
    if (off_v >= ctx->fn->values.len) return;
    PirInstId def_id = ctx->fn->values.data[off_v].def_inst;
    if (def_id == PIR_INVALID_ID || def_id >= ctx->fn->insts.len) return;
    const PirInst *def = &ctx->fn->insts.data[def_id];
    if (!pir_type_eq(def->ty, ins->ty)) return;
    if ((def->flags & (PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) return;

    PirOperand idx_op;
    int64_t byte_off = 0;
    uint32_t shift_k = 0u;
    bool matched = false;
    PirValueId add_v = PIR_INVALID_ID;

    if (gvn_extract_add_sub_const(ctx, def, pbits, &idx_op, &byte_off)) {
        add_v = off_v;
        matched = true;
    } else if ((def->op == PIR_OP_SHL || def->op == PIR_OP_MUL) && def->operand_count == 2u) {
        PirOperand inner_op;
        bool has_scale = false;
        uint64_t sc_u = 0u;
        if (def->op == PIR_OP_SHL) {
            if (def->operands[0].kind == PIR_OPER_VAL &&
                get_int_const(ctx, def->operands[1], pbits, &sc_u) &&
                sc_u >= 1u && sc_u <= 3u) {
                inner_op = def->operands[0];
                shift_k = (uint32_t)sc_u;
                has_scale = true;
            }
        } else {
            if (def->operands[0].kind == PIR_OPER_VAL &&
                get_int_const(ctx, def->operands[1], pbits, &sc_u) &&
                (sc_u == 2u || sc_u == 4u || sc_u == 8u)) {
                inner_op = def->operands[0];
                shift_k = (sc_u == 2u) ? 1u : (sc_u == 4u) ? 2u : 3u;
                has_scale = true;
            } else if (def->operands[1].kind == PIR_OPER_VAL &&
                       get_int_const(ctx, def->operands[0], pbits, &sc_u) &&
                       (sc_u == 2u || sc_u == 4u || sc_u == 8u)) {
                inner_op = def->operands[1];
                shift_k = (sc_u == 2u) ? 1u : (sc_u == 4u) ? 2u : 3u;
                has_scale = true;
            }
        }
        if (has_scale) {
            PirValueId inner_v = resolve_alias(ctx, inner_op.u.val);
            if (inner_v < ctx->fn->values.len) {
                PirInstId idef_id = ctx->fn->values.data[inner_v].def_inst;
                if (idef_id != PIR_INVALID_ID && idef_id < ctx->fn->insts.len) {
                    const PirInst *idef = &ctx->fn->insts.data[idef_id];
                    int64_t inner_off = 0;
                    if (pir_type_eq(idef->ty, ins->ty) &&
                        gvn_extract_add_sub_const(ctx, idef, pbits, &idx_op, &inner_off)) {
                        int64_t scaled_off = inner_off * (INT64_C(1) << shift_k);
                        if (scaled_off != 0 && scaled_off >= -255 && scaled_off <= 255) {
                            byte_off = scaled_off;
                            add_v = inner_v;
                            matched = true;
                        }
                    }
                }
            }
        }
    }
    if (!matched) return;
    /* Only reassociate when the inner add/sub (and intermediate shift) are used exclusively
     * for pointer addressing; otherwise the add/sub stays live (e.g. csel in NumHeapSort) and
     * splitting breaks scaled-index loads like [base, idx, lsl #3]. */
    if (!ctx->val_non_addr_use ||
        off_v >= ctx->init_nvals || ctx->val_non_addr_use[off_v] ||
        add_v >= ctx->init_nvals || ctx->val_non_addr_use[add_v]) {
        return;
    }

    PirOperand base_op  = ins->operands[0];
    PirType    idx_ty   = ins->ty;
    PirType    ptr_ty   = ctx->fn->values.data[ins->results[0]].type;
    uint32_t   src_line = ins->src_line;
    uint32_t   loc_idx  = ins->loc_idx;

    PirOperand off_op = idx_op;
    if (shift_k > 0u) {
        PirInst sh_probe = pir_make_inst(PIR_OP_SHL, idx_ty, src_line, loc_idx);
        sh_probe.operand_count = 2u;
        PirOperand sh_ops[2];
        sh_ops[0] = idx_op;
        sh_ops[1] = pir_op_imm_i(shift_k, false, idx_ty);

        sh_probe.flags = PIR_FLAG_NONE;
        PirValueId scaled_v = gvn_lookup_expr(ctx, &sh_probe, sh_ops);
        if (scaled_v == PIR_INVALID_ID) {
            sh_probe.flags = PIR_FLAG_MASK;
            scaled_v = gvn_lookup_expr(ctx, &sh_probe, sh_ops);
        }
        if (scaled_v == PIR_INVALID_ID) {
            scaled_v = pir_fn_new_val(ctx->mod, ctx->fn, "pa_sh", idx_ty, b, PIR_INVALID_ID, 0u);
            gvn_grow_vals(ctx);
            sh_probe.flags       = PIR_FLAG_NONE;
            sh_probe.operands    = pir_alloc_ops(ctx->mod, 2u);
            sh_probe.operands[0] = sh_ops[0];
            sh_probe.operands[1] = sh_ops[1];
            sh_probe.results[0]  = scaled_v;
            gvn_insert_inst_before(ctx, b, j_io, sh_probe);
            gvn_insert_entry(ctx, &sh_probe, sh_ops, scaled_v);
        }
        off_op = pir_op_val(scaled_v, idx_ty);
    }

    PirInst pa_probe = pir_make_inst(PIR_OP_PTR_ADD, idx_ty, src_line, loc_idx);
    pa_probe.operand_count = 2u;
    PirOperand pa_ops[2];
    pa_ops[0] = base_op;
    pa_ops[1] = off_op;

    pa_probe.flags = PIR_FLAG_NONE;
    PirValueId tmp_v = gvn_lookup_expr(ctx, &pa_probe, pa_ops);
    if (tmp_v == PIR_INVALID_ID) {
        pa_probe.flags = PIR_FLAG_WRAP;
        tmp_v = gvn_lookup_expr(ctx, &pa_probe, pa_ops);
    }
    if (tmp_v == PIR_INVALID_ID) {
        pa_probe.flags = PIR_FLAG_INBOUNDS;
        tmp_v = gvn_lookup_expr(ctx, &pa_probe, pa_ops);
    }
    if (tmp_v == PIR_INVALID_ID) {
        tmp_v = pir_fn_new_val(ctx->mod, ctx->fn, "pa_base", ptr_ty, b, PIR_INVALID_ID, 0u);
        gvn_grow_vals(ctx);
        pa_probe.flags       = PIR_FLAG_NONE;
        pa_probe.operands    = pir_alloc_ops(ctx->mod, 2u);
        pa_probe.operands[0] = pa_ops[0];
        pa_probe.operands[1] = pa_ops[1];
        pa_probe.results[0]  = tmp_v;
        gvn_insert_inst_before(ctx, b, j_io, pa_probe);
        gvn_insert_entry(ctx, &pa_probe, pa_ops, tmp_v);
    }

    PirInst *mut_ins = &ctx->fn->insts.data[iid];
    mut_ins->flags &= ~(uint32_t)PIR_FLAG_INBOUNDS;
    mut_ins->operands[0] = pir_op_val(tmp_v, ptr_ty);
    if (byte_off < 0) {
        mut_ins->operands[1] = pir_op_imm_i((uint64_t)(-byte_off), true, idx_ty);
    } else {
        mut_ins->operands[1] = pir_op_imm_i((uint64_t)byte_off, false, idx_ty);
    }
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

            for (uint32_t j = 0u; j < ctx->fn->blocks.data[b].insts.len; ++j) {
                PirInstId iid = ctx->fn->blocks.data[b].insts.data[j];
                PirInst *ins = &ctx->fn->insts.data[iid];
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
                if (try_simplify_identity(ctx, b, &j, iid)) {
                    continue;
                }
                ins = &ctx->fn->insts.data[iid];
                propagate_int_imms(ctx, ins);
                try_reassoc_ptr_add(ctx, b, &j, iid);
                ins = &ctx->fn->insts.data[iid];

                if (!is_gvn_eligible(ctx->mod, ctx->fn, ins)) continue;

                PirOperand canon[3];
                for (uint32_t k = 0u; k < ins->operand_count; ++k) canon[k] = ins->operands[k];
                if (ins->operand_count == 2u && is_commutative(ins) && op_less(canon[1], canon[0])) {
                    PirOperand tmp = canon[0];
                    canon[0] = canon[1];
                    canon[1] = tmp;
                }

                PirValueId existing = gvn_lookup_expr(ctx, ins, canon);
                if (existing != PIR_INVALID_ID) {
                    ctx->alias[ins->results[0]] = existing;
                } else {
                    gvn_insert_entry(ctx, ins, canon, ins->results[0]);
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

static void gvn_mark_ops_used(bool *used, uint32_t nvals, const PirOperand *ops, uint32_t n) {
    for (uint32_t i = 0u; i < n; ++i) {
        if (ops[i].kind == PIR_OPER_VAL && ops[i].u.val < nvals) {
            used[ops[i].u.val] = true;
        }
    }
}

/* Narrow PIR_OP_MUL_WIDE_U/S to PIR_OP_MUL when the high-half result has zero uses
 * anywhere in the function so GVN immediately constant-folds, strength-reduces, and CSEs it. */
static void narrow_unused_mul_wide(PirFunction *fn) {
    bool has_mw = false;
    for (uint32_t b = 0u; b < fn->blocks.len && !has_mw; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirOpcode op = fn->insts.data[blk->insts.data[j]].op;
            if (op == PIR_OP_MUL_WIDE_U || op == PIR_OP_MUL_WIDE_S) {
                has_mw = true;
                break;
            }
        }
    }
    if (!has_mw) return;

    uint32_t nvals = fn->values.len;
    bool *used = (bool *)calloc(nvals, sizeof(bool));
    if (!used) abort();

    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            gvn_mark_ops_used(used, nvals, ins->operands, ins->operand_count);
            gvn_mark_ops_used(used, nvals, ins->targets[0].args, ins->targets[0].arg_count);
            gvn_mark_ops_used(used, nvals, ins->targets[1].args, ins->targets[1].arg_count);
            for (uint32_t c = 0u; c < ins->switch_case_count; ++c) {
                gvn_mark_ops_used(used, nvals, ins->switch_cases[c].target.args,
                                  ins->switch_cases[c].target.arg_count);
            }
        }
    }

    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            if ((ins->op == PIR_OP_MUL_WIDE_U || ins->op == PIR_OP_MUL_WIDE_S) &&
                ins->results[0] != PIR_INVALID_ID &&
                ins->results[1] != PIR_INVALID_ID &&
                ins->results[1] < nvals &&
                !used[ins->results[1]]) {
                PirValueId dead_hi = ins->results[1];
                ins->op           = PIR_OP_MUL;
                ins->flags        = PIR_FLAG_NONE;
                ins->results[1]   = PIR_INVALID_ID;
                ins->result_count = 0u;
                fn->values.data[dead_hi].def_inst  = PIR_INVALID_ID;
                fn->values.data[dead_hi].def_block = PIR_INVALID_ID;
            }
        }
    }
    free(used);
}

void pir_opt_gvn(PirModule *mod, PirFunction *fn, const PirTargetSpec *target) {
    if (fn->blocks.len == 0u || fn->values.len == 0u) return;

    narrow_unused_mul_wide(fn);

    PirCfg cfg;
    PirDom dom;
    pir_cfg_build(&cfg, fn);
    pir_dom_build(&dom, &cfg);

    uint32_t nvals = fn->values.len;
    PirValueId *alias = (PirValueId *)malloc(nvals * sizeof(PirValueId));
    ConstVal *consts  = (ConstVal *)calloc(nvals, sizeof(ConstVal));
    bool *non_addr    = (bool *)calloc(nvals, sizeof(bool));
    if (!alias || !consts || !non_addr) abort();
    for (uint32_t v = 0u; v < nvals; ++v) alias[v] = PIR_INVALID_ID;

    /* Mark values used outside pointer-offset addressing (used by try_reassoc_ptr_add). */
    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            gvn_mark_ops_used(non_addr, nvals, ins->targets[0].args, ins->targets[0].arg_count);
            gvn_mark_ops_used(non_addr, nvals, ins->targets[1].args, ins->targets[1].arg_count);
            for (uint32_t c = 0u; c < ins->switch_case_count; ++c) {
                gvn_mark_ops_used(non_addr, nvals, ins->switch_cases[c].target.args,
                                  ins->switch_cases[c].target.arg_count);
            }
            if (ins->op == PIR_OP_PTR_ADD && ins->operand_count == 2u) {
                if (ins->operands[0].kind == PIR_OPER_VAL && ins->operands[0].u.val < nvals) {
                    non_addr[ins->operands[0].u.val] = true;
                }
            } else if (ins->op != PIR_OP_SHL && ins->op != PIR_OP_MUL) {
                gvn_mark_ops_used(non_addr, nvals, ins->operands, ins->operand_count);
            }
        }
    }
    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            if ((ins->op == PIR_OP_SHL || ins->op == PIR_OP_MUL) &&
                ins->results[0] != PIR_INVALID_ID && ins->results[0] < nvals &&
                non_addr[ins->results[0]]) {
                gvn_mark_ops_used(non_addr, nvals, ins->operands, ins->operand_count);
            }
        }
    }

    GvnCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.mod    = mod;
    ctx.fn     = fn;
    ctx.target = target;
    ctx.cfg    = &cfg;
    ctx.dom    = &dom;
    ctx.alias  = alias;
    ctx.consts = consts;
    ctx.nvals  = nvals;
    ctx.val_non_addr_use = non_addr;
    ctx.init_nvals       = nvals;

    gvn_walk_dom_tree(&ctx, 0u);

    /* Rewrite all remaining uses across all blocks (including branch target args). */
    pir_fn_apply_val_alias(fn, ctx.alias, ctx.nvals);

    free(ctx.val_non_addr_use);
    free(ctx.buckets);
    PIR_VEC_FREE(&ctx.table);
    free(ctx.consts);
    free(ctx.alias);
    pir_dom_destroy(&dom);
    pir_cfg_destroy(&cfg);
}
